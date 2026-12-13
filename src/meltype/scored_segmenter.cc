// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The Mozkey Authors

#include "meltype/scored_segmenter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "meltype/language_memory.h"

namespace mozkey {
namespace meltype {
namespace {

// --- 点数 (Meltype の ScoredSegmentation.cs と同じ値) -------------------------

/// 知っている英単語の区間の点の係数 (長さの LengthExponent 乗に掛ける)。
constexpr double kEnglishCharScore = 1.0;
/// 辞書に無い英字の並び (buglowers) の 1 文字あたりの点。知っている英単語
/// (glowers) より低くして、前の日本語を巻き込まないようにする。
constexpr double kUnknownCharScore = 0.5;
/// 英語の区間の長さを何乗して点にするか (1 より大きいと、長い 1 語を短い 2 語より
/// 優先する: mo|string、alcoholic)。
constexpr double kLengthExponent = 2.0;
/// 英語の区間を 1 つ置くたびの減点 (日本語との切り替え)。
constexpr double kSwitchPenalty = 0.5;
/// 英語の区間のすぐ後ろに英語の区間を続けるときの減点 (英字の並びを 2 語に分ける)。
constexpr double kAdjacentPenalty = 4.0;
/// 日本語の区間に、読めない英字が 1 文字残るたびの減点。
constexpr double kUnreadablePenalty = 1.0;

// 解析が x 綴り (xa, xi, xtu …) を使ってかなにしたか。
// 英単語の読みが x 綴りに頼っているか (taxi = たぃ) を見るために使う。
bool UsesXSpelling(const RomajiDetector::Analysis& analysis) {
  for (const RomajiDetector::Token& token : analysis.tokens) {
    if (token.romaji.find('x') != std::string_view::npos) return true;
  }
  return false;
}

// 助詞 (Meltype の Detection/DictionaryDetector.cs の Particles)。
constexpr std::string_view kParticles[] = {"no", "ga", "wo", "ni", "de", "to",
                                           "ha", "mo", "wa", "he", "ya"};

// 語尾につきうる助詞 (CompositionDetector.cs の TrailingParticles)。
constexpr std::string_view kTrailingParticles[] = {"kara", "made", "yori", "ga", "wo", "ni",
                                                   "de",   "no",   "to",   "mo", "ha", "wa",
                                                   "ya"};

// する の活用 (CompositionDetector.cs の SuruForms)。
constexpr std::string_view kSuruForms[] = {
    "する", "すれ", "した", "して", "しま", "しな",
    "しよ", "しと", "しちゃ", "しろ", "され", "させ", "せず",
};

bool IsAsciiLetter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool IsLowerAscii(char c) { return c >= 'a' && c <= 'z'; }

bool IsUpperAscii(char c) { return c >= 'A' && c <= 'Z'; }

// True when |c| is a UTF-8 continuation byte.  In a raw romaji buffer a kana or
// kanji character is three bytes long, so the byte just before an ASCII run
// being a continuation byte means "a non-ASCII character ends here".
bool IsUtf8ContinuationByte(char c) {
  const unsigned char b = static_cast<unsigned char>(c);
  return b >= 0x80 && b <= 0xBF;
}

// True when |c| starts a three-byte character (kana, kanji or CJK
// punctuation).  Half-width katakana and ASCII do not qualify.
bool IsUtf8ThreeByteLead(char c) {
  const unsigned char b = static_cast<unsigned char>(c);
  return b >= 0xE0 && b <= 0xEF;
}

bool IsDigit(char c) { return c >= '0' && c <= '9'; }

// 英単語のすぐ後ろに来たら日本語の頭とみなす文字。母音 (さ・し・す・せ・そ) と、
// そこから始まる拗音の 'h' (しゃ・しゅ・しょ)・'y' (しゃ)。
bool IsJapaneseOpener(char c) {
  switch (c) {
    case 'a':
    case 'i':
    case 'u':
    case 'e':
    case 'o':
    case 'h':
    case 'y':
      return true;
    default:
      return false;
  }
}

// 英単語の直後に来たときに、そこから日本語の助詞が始まる組み合わせか。
//
//   s + 母音 / h / y  … す・さ・し・せ・そ (Android|sumaho, Discord|saba)
//
// 「英単語の末尾 1 文字 + 母音」が 1 音として読めるため、辞書の最長一致が
// その 1 文字を英語側に取り込んでしまう。ここで英語区間の開始を禁じると、DP は
// その手前で切って英単語本体と助詞に分ける。
//
// 'd' はここでは扱わない。'd' + 母音は英語の中にも普通にある (goodday の day)
// ので、区間の開始を禁じると英単語の途中で切れてしまう。'd' の衝突は
// EndsWithParticleHead() が「区間の末尾」で判定する。
//
// 直前が英字であることだけを見るので、空白で区切られた英文の 2 語目
// ("Google search" の search) は今までどおり英語のまま。
bool StartsJapaneseParticleAt(std::string_view input, int i) {
  if (i <= 0 || i + 1 >= static_cast<int>(input.size())) return false;
  if (!IsAsciiLetter(input[static_cast<std::size_t>(i) - 1])) return false;
  const char c = input[static_cast<std::size_t>(i)];
  const char next = input[static_cast<std::size_t>(i) + 1];
  if (c == 's') return IsJapaneseOpener(next);
  return false;
}

// ドット付きの製品名・ファイル名の末尾として認める拡張子。ここを列挙するのは、
// 任意の末尾を許すと「Next.jsd」のような、後ろの日本語を飲み込んだ区間まで
// 英語になってしまうため。
bool IsKnownDotSuffix(std::string_view suffix) {
  for (const std::string_view known :
       {"js", "ts", "jsx", "tsx", "py", "go", "rs", "rb", "php", "kt",
        "css", "scss", "html", "json", "yaml", "yml", "toml", "md", "sh",
        "sql", "io", "ai", "app", "dev", "com", "net", "org",
        // 開発・システムで頻出のファイル拡張子 (file.exe, setup.bat)。
        "exe", "dll", "bat", "ps1", "log", "txt", "csv", "xml", "zip",
        "png", "jpg", "svg"}) {
    if (suffix.size() == known.size()) {
      bool same = true;
      for (std::size_t i = 0; i < suffix.size(); ++i) {
        const char a = suffix[i] >= 'A' && suffix[i] <= 'Z'
                           ? static_cast<char>(suffix[i] - 'A' + 'a')
                           : suffix[i];
        if (a != known[i]) same = false;
      }
      if (same) return true;
    }
  }
  return false;
}

// 全部大文字の頭字語 (WSL, CPU, GPU, API 等)。英単語辞書に無くても 1 語として
// 扱うための判定。2〜8 文字に限るのは、長い大文字の並び (英文の見出しなど) を
// 頭字語と誤認しないため。
bool IsAcronymSpan(std::string_view text) {
  if (text.size() < 2 || text.size() > 8) return false;
  for (char c : text) {
    if (!IsUpperAscii(c)) return false;
  }
  return true;
}

// 英文の中では半角のままにする記号。[ ] は日本語の入力では「」なので含めない。
// (Meltype の IsAsciiSymbol と同じ。空白は記号に数えない)
bool IsAsciiSymbol(char c) {
  return c >= '!' && c <= '~' && !IsAsciiLetter(c) && !IsDigit(c) && c != '[' && c != ']';
}

// 英語の区間の後ろにそのまま続けてよい文字 (, . ! ? - と空白)。
// Meltype は IsAsciiSymbol と同じ判定で、英文の中の空白は日本語の区間のまま通して
// 確定時に間を空ける (AutomaticEnglishSpacing)。このモジュールには確定時の層が無いので、
// 「hello world」を 1 つの英語の区間として返せるよう空白も英語側に付ける。
bool IsEnglishSymbol(char c) { return c == ' ' || IsAsciiSymbol(c); }

std::string ToLowerAscii(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

char ToLowerAscii(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool StartsWith(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(std::string_view text, std::string_view suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// 英単語の直後に続けて、たまたま実在の英単語と同じ綴りになる日本語の
// 助詞・助動詞・形式名詞 (made=まで, demo=でも, tame=ため, wake=わけ,
// toki=とき, node=ので, mono=もの, koto=こと, koso=こそ, dato=だと)。英語の区間の
// すぐ後ろなら英語同士の合体ではなく日本語に切り分ける。
// dato は外来語として英語辞書にあったが (IMEdato が 1 語の英語になっていた)、
// 英語の IME に続く「だと」の方がよく打つので日本語の側に寄せる。
constexpr std::string_view kJapaneseNominalTails[] = {
    "made", "demo", "tame", "wake", "toki",
    "node", "mono", "koto", "koso", "dato",
};

/// 区間が英字のみで、全綴りが上の日本語の助詞・形式名詞と一致するとき true。
bool IsJapaneseNominalTail(std::string_view raw) {
  if (raw.empty()) return false;
  for (char c : raw) {
    if (!IsAsciiLetter(c)) return false;
  }
  const std::string lower = ToLowerAscii(raw);
  for (std::string_view word : kJapaneseNominalTails) {
    if (lower == word) return true;
  }
  return false;
}

// 助詞 (の が を に で と は も わ へ や) で始まっていれば、その助詞。
std::optional<std::string_view> StartsWithParticle(std::string_view letters) {
  for (std::string_view particle : kParticles) {
    if (StartsWith(letters, particle)) return particle;
  }
  return std::nullopt;
}

// -pedia / -pedias 複合 (pedia / protopedia / wikipedias …)。
// ローマ字だと ぺぢあ になり、途中の to が助詞「と」に割れる。
bool IsPediaEnglishWord(std::string_view lower) {
  std::size_t stem = 0;
  if (EndsWith(lower, "pedias")) {
    stem = 6;
  } else if (EndsWith(lower, "pedia")) {
    stem = 5;
  }
  if (stem == 0 || lower.size() < stem) return false;
  return lower.size() == stem || lower.size() - stem >= 3;
}

// する の活用 (して・した・します …) だけでできたかなか。
// 英語区間の末尾 1 文字が、すぐ後ろの母音と 1 音を作って日本語の助詞の頭に
// なるか。区間 [i, end) の |end| 位置を見る。
//
//   's' + 母音 / h / y  -> さ・し・す・せ・そ
//   'd' + e / a         -> で・だ
//
// 直前が英字であることだけを見るので、空白で区切られた英文の 2 語目は
// 今までどおり英語のまま。
bool EndsWithParticleHead(std::string_view input, int end) {
  if (end <= 0 || end >= static_cast<int>(input.size())) return false;
  if (!IsAsciiLetter(input[static_cast<std::size_t>(end) - 1])) return false;
  const char c = input[static_cast<std::size_t>(end) - 1];
  const char next = input[static_cast<std::size_t>(end)];
  if (c == 's') return IsJapaneseOpener(next);
  if (c == 'd') return next == 'e' || next == 'a';
  return false;
}

bool IsSuruForm(std::string_view kana) {
  bool starts = false;
  for (std::string_view form : kSuruForms) {
    if (StartsWith(kana, form)) {
      starts = true;
      break;
    }
  }
  if (!starts) return false;
  // ひらがな (U+3041 - U+3096) と ー だけか。
  // UTF-8 の第 2 バイトで区切る: b2==0x81 は U+3040..U+307F、b2==0x82 は
  // U+3080..U+30BF。旧判定 (b2==0x81 && b3<=0x96) は し (E3 81 97) 以降を
  // 誤って非ひらがなにし、する活用がぜっと効かなかった。
  for (std::size_t i = 0; i < kana.size();) {
    const unsigned char c = static_cast<unsigned char>(kana[i]);
    if (c == 0xE3 && i + 2 < kana.size()) {
      const unsigned char b2 = static_cast<unsigned char>(kana[i + 1]);
      const unsigned char b3 = static_cast<unsigned char>(kana[i + 2]);
      const bool hiragana =
          (b2 == 0x81 && b3 >= 0x81 && b3 <= 0xBF) ||
          (b2 == 0x82 && b3 >= 0x80 && b3 <= 0x96);
      const bool prolonged = b2 == 0x83 && b3 == 0xBC;  // ー
      if (!hiragana && !prolonged) return false;
      i += 3;
      continue;
    }
    return false;
  }
  return true;
}

// 前の文脈の点数: 英文の続きなら +2、英語なら +1、日本語なら -1、分からなければ 0。
int Score(std::optional<bool> english) {
  if (!english) return 0;
  return *english ? 1 : -1;
}

// UTF-8 の 1 文字ぶんのバイト数。
std::size_t Utf8SequenceLength(std::string_view text, std::size_t i) {
  const unsigned char c = static_cast<unsigned char>(text[i]);
  std::size_t length = 1;
  if (c >= 0xF0) {
    length = 4;
  } else if (c >= 0xE0) {
    length = 3;
  } else if (c >= 0xC0) {
    length = 2;
  }
  return std::min(length, text.size() - i);
}

// ここまでの区切り方 (点・英語の区間・最後の日本語の区間の始まり)。
struct Path {
  double score = 0.0;
  std::vector<std::pair<int, int>> english;  // (始まり, 終わり) の半開区間、昇順
  int japanese_start = 0;
};

}  // namespace

bool IsIdentifierToken(const std::string_view token) {
  if (token.size() < 2 || token.size() > 24) return false;
  std::size_t letters = 0;
  std::size_t first_non_letter = std::string_view::npos;
  for (std::size_t i = 0; i < token.size(); ++i) {
    const char c = token[i];
    if (IsAsciiLetter(c)) {
      ++letters;
      continue;
    }
    if (first_non_letter == std::string_view::npos) first_non_letter = i;
    // 英字以外は、識別子に現れる記号だけを認める。空白・カンマ・スラッシュは
    // 英文の区切りなので、ここで英語区間にしてはいけない。
    if (!IsDigit(c) && c != '+' && c != '#' && c != '.') return false;
  }
  if (letters == 0) return false;  // 数字だけ (2024) は英語にしない
  if (first_non_letter == std::string_view::npos) return false;  // 英字だけ

  const char last = token.back();
  // node.js / vue.js / file.exe — 末尾の拡張子が既知のときだけ。任意の末尾を
  // 許すと「Next.jsd」のように後ろの日本語を飲み込んだ区間まで英語になってしまう。
  const std::size_t dot = token.rfind('.');
  if (dot != std::string_view::npos && dot + 1 < token.size() &&
      IsKnownDotSuffix(token.substr(dot + 1))) {
    return true;
  }

  // ここからは数字・記号で終わる形 (S3, N+1, ES6, C++, C#)。
  // 先頭の英字部分は 1〜3 文字で、先頭が大文字であること。これが無いと
  // 「AWSのS3」(AWSnoS3) や「あのN+1」(anoN+1) のように、前の日本語の
  // ローマ字ごと 1 つの識別子として飲み込んでしまう ("noS3" の "no" は の)。
  if (first_non_letter == 0 || first_non_letter > 3) return false;
  // 先頭は英字 (first_non_letter != 0) なので、大文字であることをここで見れば
  // 先頭の英字が大文字であることも同時に確定する。
  if (!IsUpperAscii(token.front())) return false;
  // C++ / C# — 記号で終わるので、続く英字は日本語の頭。
  if (last == '#') return true;
  if (last == '+') return token.size() >= 3 && token[token.size() - 2] == '+';
  // S3 / N+1 / ES6 / IPv4 — 数字で終わるので、続く英字は日本語の頭。
  return IsDigit(last);
}

// Segment は同名のメソッドに隠されるので、別名で扱う。
using Segment = ScoredSegmenter::Segment;

// 1 回の Segment() の中だけの状態。再入可能にするためメンバーには持たない。
class Context {
 public:
  Context(std::string_view input, const MeltypeDictionaries& dictionaries,
          const ScoredSegmenter::Options& options)
      : input_(input),
        dictionaries_(dictionaries),
        romaji_(),
        options_(options),
        n_(static_cast<int>(input.size())) {
    Prepare();
  }

  std::vector<Segment> Run();

 private:
  // 位置 i から読めるローマ字 1 音。読めない文字は 1 文字ぶん、kana は空。
  struct Syllable {
    int length = 1;
    std::string kana;
    bool readable = false;
  };

  // 入力の [start, end) / [start, 末尾) を指す。
  std::string_view Sub(int start, int end) const {
    return std::string_view(input_).substr(static_cast<std::size_t>(start),
                                           static_cast<std::size_t>(end - start));
  }
  std::string_view SubFrom(int start) const {
    return std::string_view(input_).substr(static_cast<std::size_t>(start));
  }

  Syllable NextSyllable(int i) const;

  // 区間 [start, end) にローマ字として読めなかった英字があるか。
  bool HasUnreadable(int start, int end) const;

  // 区間 [start, end) を日本語として読んだかな。
  std::string JapaneseKana(int start, int end) const;

  // 区間 [start, end) を英語の区間として認めるか (IsEnglishSpan の移植)。
  bool IsEnglishSpan(std::string_view span, bool at_end, int before,
                     std::optional<bool> after, bool start_of_input, bool unreadable,
                     std::optional<char> next, bool ends_word) const;

  // 重い解析の前に落とす、英語の根拠がまるで無い区間 (CanBeEnglishSpan の移植)。
  bool CanBeEnglishSpan(int start, int end, bool growing, std::optional<char> next) const;

  // 位置 at から始まる英字の並びが、4 文字以上の登録英単語で始まるか。
  // CamelCase の語の切れ目 (ChatGPT|Plus の Plus) を辞書で裏付けるために使う。
  bool StartsKnownCamelWord(int at) const;

  // 知っている英単語か (同梱の辞書・固有名詞・4 文字以上なら綴りの一覧)。
  bool IsKnownEnglishWord(const std::string& lower) const;

  // 同梱の英単語・固有名詞にある語か。
  bool IsListedEnglishWord(const std::string& lower) const;

  // 小文字の語の末尾が大文字 1 文字 (holoX) なら true。
  bool IsTrailingCapitalName(std::string_view span, std::optional<char> next) const;

  // 知らない英字の語 + 助詞 (grokga = grok + が) か。
  bool EndsWithParticleAfterUnknownWord(const std::string& lower) const;

  // 英語の区間を 1 つ伸ばす (得点と、そこまでの英語の区間を更新する)。
  Path Extend(const Path& path, int start, int end) const;

  // 位置 p から始まる 3 文字の綴りが [子音]ha (しゃ・てゃ …) か。
  bool IsConsonantHaSyllable(int p) const;

  // 区切り方を、最後の英語の区間までの区間の並びにする。
  std::vector<Segment> BuildSegments(const Path& path) const;

  // 英語の区間を CamelCase の語の切れ目 (ChatGPT|Plus, API|Gateway) で
  // 分ける。両側とも知っている英単語のときだけ分けるので、打った空白を含む
  // 英文 (hello world) や、たまたま大文字が並ぶ綴りはそのまま残る。
  std::vector<Segment> SplitCamelCasePieces(std::vector<Segment> segments) const;

  // 位置ごとに 1 音ぶんの情報を作っておく (Meltype の CompositionDetector.Prepare と同じ)。
  // 区間ごとに読み直すと O(n^3) になるので、ここで 1 回だけ計算する。
  void Prepare();

  std::string input_;
  const MeltypeDictionaries& dictionaries_;
  RomajiDetector romaji_;
  ScoredSegmenter::Options options_;
  const int n_;
  // 位置 i から始まる 1 音の長さ・かな・ローマ字として読めたか。
  std::vector<int> syllable_length_;
  std::vector<bool> syllable_readable_;
  std::string kana_text_;              // 位置ごとのかなを連結したもの
  std::vector<std::size_t> kana_offset_;  // kana_offset_[i] = 位置 i のかなの始まり
  std::vector<int> unreadable_prefix_;    // unreadable_prefix_[i] = 位置 i までに読めなかった文字数
  // 英単語の最後の子音と助詞の は が 1 音 (medals + ha = medal + sha) になっている位置。
  // そこだけを英単語 (sha) にすると「medalssha」になってしまうので、区間として認めない。
  std::vector<bool> split_particle_;
};

Context::Syllable Context::NextSyllable(int i) const {
  const unsigned char c = static_cast<unsigned char>(input_[static_cast<std::size_t>(i)]);
  const bool ascii_letter = IsAsciiLetter(static_cast<char>(c));
  if (c < 0x80 && !ascii_letter) {
    // ハイフンは日本語の長音記号「ー」として扱う (sa-ba -> さーば)。
    if (c == '-') {
      return {1, "ー", true};
    }
    // 空白・記号はそのまま 1 文字ぶん進む (読めない英字ではない)。
    return {1, std::string(Sub(i, i + 1)), true};
  }
  if (c >= 0x80) {
    // 既に確定している日本語などは、まとめてそのまま通す。
    const int length = static_cast<int>(Utf8SequenceLength(input_, static_cast<std::size_t>(i)));
    return {length, std::string(Sub(i, i + length)), true};
  }
  // 先頭の 1 音は、うしろをどれだけ読んでも変わらない (綴りは 4 文字まで、ん・っ の
  // 先読みは 2 文字)。なので窓で切って 1 音ぶんだけ解析する。
  constexpr int kWindow = 8;
  const RomajiDetector::Analysis analysis =
      romaji_.AnalyzeMidWord(Sub(i, std::min(n_, i + kWindow)));
  if (!analysis.tokens.empty()) {
    const RomajiDetector::Token& token = analysis.tokens.front();
    return {static_cast<int>(token.romaji.size()), token.kana, true};
  }
  if (analysis.is_valid && analysis.partial == "n") {
    // 末尾の「ん」だけが残っている (nihon → にほん)。
    return {1, "ん", true};
  }
  // 読めなかった英字。かなには打った文字をそのまま残す (Meltype の CompositionUnit と同じ)。
  return {1, std::string(Sub(i, i + 1)), false};
}

void Context::Prepare() {
  syllable_length_.assign(static_cast<std::size_t>(n_), 1);
  syllable_readable_.assign(static_cast<std::size_t>(n_), false);
  kana_offset_.assign(static_cast<std::size_t>(n_) + 1, 0);
  unreadable_prefix_.assign(static_cast<std::size_t>(n_) + 1, 0);

  // 1) 位置ごとの 1 音と、そのかな。日本語の区間は、その区間の始まりから読み直す
  // (英語の区間は音の境界で終わらないことがある: google の le のあとの d)。
  kana_text_.reserve(static_cast<std::size_t>(n_) * 3);
  for (int i = 0; i < n_; ++i) {
    const Syllable syllable = NextSyllable(i);
    const std::size_t at = static_cast<std::size_t>(i);
    syllable_length_[at] = syllable.length;
    syllable_readable_[at] = syllable.readable;
    kana_offset_[at] = kana_text_.size();
    kana_text_ += syllable.kana;
    unreadable_prefix_[at + 1] = unreadable_prefix_[at] + (syllable.readable ? 0 : 1);
  }
  kana_offset_[static_cast<std::size_t>(n_)] = kana_text_.size();

  // 3) 英単語 + は に分けられるところを探す (?ha の 1 音の前に、知っている英単語がある)。
  // 見に行くのは 16 文字ぶんまで (英単語の打ちかけの範囲)。
  split_particle_.assign(static_cast<std::size_t>(n_), false);
  for (int p = 0; p + 3 <= n_; ++p) {
    if (!IsConsonantHaSyllable(p)) continue;
    for (int k = p - 1; k >= 0 && k >= p - 16; --k) {
      if (!IsKnownEnglishWord(ToLowerAscii(Sub(k, p + 1)))) continue;
      // 日本語の語 (densha = でんしゃ) の中の しゃ は分けない。
      if (dictionaries_.japanese.ContainsWord(ToLowerAscii(Sub(k, p + 3)))) continue;
      split_particle_[static_cast<std::size_t>(p)] = true;
      break;
    }
  }
}

bool Context::HasUnreadable(int start, int end) const {
  return unreadable_prefix_[static_cast<std::size_t>(end)] >
         unreadable_prefix_[static_cast<std::size_t>(start)];
}

std::string Context::JapaneseKana(int start, int end) const {
  std::string kana;
  for (int i = start; i < end;) {
    const std::size_t at = static_cast<std::size_t>(i);
    kana.append(kana_text_, kana_offset_[at], kana_offset_[at + 1] - kana_offset_[at]);
    i += syllable_length_[at];
  }
  return kana;
}

bool Context::IsListedEnglishWord(const std::string& lower) const {
  return lower.size() >= 2 && dictionaries_.english.ContainsWord(lower);
}

bool Context::IsKnownEnglishWord(const std::string& lower) const {
  if (lower.size() < 3) return false;
  for (char c : lower) {
    if (!IsLowerAscii(c)) return false;
  }
  if (dictionaries_.english.ContainsWord(lower)) return true;
  // 4 文字以上なら、綴りの一覧 (スペルチェッカー代わり) も根拠にする。
  if (lower.size() >= 4 && dictionaries_.spell.ContainsWord(lower)) return true;
  // ローマ字として最後まで読めても日本語の語にならない語 (english-readable.txt)。
  if (lower.size() >= 4 && dictionaries_.readable.ContainsWord(lower)) return true;
  return IsPediaEnglishWord(lower);
}

bool Context::IsTrailingCapitalName(std::string_view span, std::optional<char> next) const {
  if (span.size() < 4 || !IsUpperAscii(span.back())) return false;
  // 大文字の後ろに英字が続く (English の E) ときは、途中の大文字として扱う。
  if (next && IsAsciiLetter(*next)) return false;
  const std::string_view stem = span.substr(0, span.size() - 1);
  if (stem.size() < 3) return false;
  for (char c : stem) {
    if (!IsLowerAscii(c)) return false;
  }
  // 小文字側がふつうの日本語 (kore) なら分けたまま。
  return !dictionaries_.japanese.ContainsWord(stem);
}

bool Context::EndsWithParticleAfterUnknownWord(const std::string& lower) const {
  // 同梱の辞書の語・固有名詞・読める語 (discode / opencode) は「知らない語 + 助詞」ではない。
  if (dictionaries_.english.ContainsWord(lower) || dictionaries_.proper.ContainsWord(lower) ||
      dictionaries_.readable.ContainsWord(lower) || dictionaries_.spell.ContainsWord(lower)) {
    return false;
  }
  for (std::string_view particle : kTrailingParticles) {
    if (!EndsWith(lower, particle)) continue;
    const std::string stem = lower.substr(0, lower.size() - particle.size());
    // 語の最後の子音と助詞の頭が同じ (lot + to = ろっと) なら っ の綴りなので除く。
    if (stem.size() < 3 || stem.back() == particle.front()) return false;
    return !romaji_.Analyze(stem).is_valid;
  }
  return false;
}

// 位置 at から始まる英字の並びが、4 文字以上の登録英単語で始まるか。
// 短い語 (pu, ka) は頭字語の途中 (GPU の PU) と同じ綴りになるので、
// CamelCase の切れ目の根拠にはしない。
bool Context::StartsKnownCamelWord(int at) const {
  for (int k = at + 4; k <= n_ && k <= at + 16; ++k) {
    if (k < n_ && !IsAsciiLetter(input_[static_cast<std::size_t>(k)])) break;
    const std::string head = ToLowerAscii(Sub(at, k));
    if (dictionaries_.english.ContainsWord(head) || dictionaries_.proper.ContainsWord(head)) {
      return true;
    }
  }
  return false;
}

bool Context::IsConsonantHaSyllable(int p) const {
  if (p + 3 > n_) return false;
  const char first = input_[static_cast<std::size_t>(p)];
  if (!IsLowerAscii(first)) return false;
  for (char vowel : {'a', 'i', 'u', 'e', 'o', 'n'}) {
    if (first == vowel) return false;
  }
  if (input_[static_cast<std::size_t>(p) + 1] != 'h' ||
      input_[static_cast<std::size_t>(p) + 2] != 'a') {
    return false;
  }
  // 綴りの表にある 3 文字の綴り (?ha) であること (cha・sha・tha・dha・wha)。
  const RomajiDetector::Analysis analysis =
      romaji_.AnalyzeMidWord(SubFrom(p));
  return analysis.tokens.size() == 1 && analysis.tokens.front().romaji.size() == 3;
}

Path Context::Extend(const Path& path, int start, int end) const {
  const std::string_view raw = Sub(start, end);
  // すぐ前も英語の区間 (cup|sha、most|ring) なら、切り替えの減点の代わりに、
  // 語を 2 つに分けた減点 (AdjacentPenalty)。英字どうしがくっついたときだけ
  // (空白・記号をはさむ Let's Think wow... のは語の自然な区切り)。
  const bool adjacent =
      !path.english.empty() && path.english.back().second == start &&
      path.japanese_start == start && start > 0 &&
      IsAsciiLetter(input_[static_cast<std::size_t>(start) - 1]) && !raw.empty() &&
      IsAsciiLetter(raw.front());
  bool letters = !raw.empty();
  for (char c : raw) {
    if (!IsAsciiLetter(c)) {
      letters = false;
      break;
    }
  }
  const std::string lower = ToLowerAscii(raw);
  // 知っている英単語・決まり文句と、記号・数字の入った区間 (v1.2、node.js) は長さの 2 乗。
  // 辞書に無い英字の並び (buglowers) は長さに比例するだけ (前後の日本語や知っている語を
  // 巻き込まない)。
  // 全部大文字の頭字語 (WSL, GPU, API) は辞書に無くても 1 語として扱う。
  // これが無いと GPU|kara が「G」+「PU」+「kara」に割れる (PU が辞書の語で
  // 点が高くなるため)。
  const bool known =
      !letters || IsKnownEnglishWord(lower) || IsListedEnglishWord(lower) || IsAcronymSpan(raw);
  const double score =
      known ? kEnglishCharScore * std::pow(static_cast<double>(raw.size()), kLengthExponent)
            : kUnknownCharScore * static_cast<double>(raw.size());
  Path out = path;
  out.score += score - (adjacent ? kAdjacentPenalty : kSwitchPenalty);
  out.english.push_back({start, end});
  out.japanese_start = end;
  return out;
}

bool Context::CanBeEnglishSpan(int start, int end, bool growing,
                               std::optional<char> next) const {
  const std::size_t length = static_cast<std::size_t>(end - start);
  bool has_upper = false;
  bool has_apostrophe = false;
  bool has_non_letter = false;
  bool has_separator = false;
  for (char c : Sub(start, end)) {
    if (IsUpperAscii(c)) has_upper = true;
    if (c == '\'') has_apostrophe = true;
    if (!IsAsciiLetter(c)) has_non_letter = true;
    // 空白とカンマは英文の区切り。英語区間の中に入れてはいけない
    // (hello world は 2 語として扱う)。
    if (c == ' ' || c == '\t' || c == ',' || c == ';' || c == ':' || c == '/' ||
        c == '\\') {
      has_separator = true;
    }
  }
  if (has_separator) return false;
  // 記号・数字を含む区間は、識別子の形 (S3, C++, N+1, node.js) か、辞書に
  // 載っている綴り (k8s, e2e, ipv4) のときだけ英語にする。形が自分で終わりを
  // 決めるので、後ろの日本語を飲み込むことはない。同梱の英単語の一覧は英字
  // だけなので、数字混じりの綴りがここを通るのは固有名詞に登録したものだけ。
  if (has_non_letter) {
    const std::string_view span = Sub(start, end);
    if (IsIdentifierToken(span)) return true;
    const std::string lower = ToLowerAscii(span);
    return dictionaries_.english.ContainsWord(lower) ||
           dictionaries_.proper.ContainsWord(lower);
  }

  // 大文字の連続 (アクロニム・頭字語) の途中でスパンを開始・終了しない。
  // これが無いと GPUkarakidoushite が「GP」+「Uからきどうして」のように
  // 塊の途中で割れ、日本語の側に大文字が残って全体が英語に化ける。
  // ただし CamelCase の語の切れ目 (ChatGPT|Plus, API|Gateway) は語の境界
  // なので通す。文字だけでは GPUkara と ChatGPTPlus の区別が付かないため、
  // 辞書を根拠にする:
  // - 区間そのものが登録語 (chatgpt, openai) か、4 文字以上の登録語
  // - 始まり側は、そこから始まる語が 4 文字以上の登録語 (plus, gateway)
  // 短い登録語 (pu) は頭字語の途中 (GPU の PU) と区別できないので除く。
  const std::string span_lower = ToLowerAscii(Sub(start, end));
  const bool span_known_word =
      length >= 4 && (dictionaries_.english.ContainsWord(span_lower) ||
                      dictionaries_.proper.ContainsWord(span_lower));
  if (start > 0 && IsUpperAscii(input_[start]) && IsUpperAscii(input_[start - 1]) &&
      !span_known_word && !StartsKnownCamelWord(start)) {
    return false;
  }
  if (end < n_ && IsUpperAscii(input_[end - 1]) && IsUpperAscii(input_[end]) &&
      !span_known_word && !StartsKnownCamelWord(end)) {
    return false;
  }
  if (length < 2) return true;
  // 大文字やアポストロフィが混じる区間は、IsEnglishSpan に任せる。
  if (has_upper || has_apostrophe) return true;
  if (length <= 6 && next && IsDigit(*next)) return true;
  const std::string lower = ToLowerAscii(Sub(start, end));
  if (dictionaries_.english.ContainsWord(lower) || dictionaries_.proper.ContainsWord(lower) ||
      dictionaries_.readable.ContainsWord(lower) || IsPediaEnglishWord(lower)) {
    return true;
  }
  if (growing &&
      (dictionaries_.english.HasPrefix(lower) || dictionaries_.proper.HasPrefix(lower))) {
    return true;
  }
  return dictionaries_.spell.ContainsWord(lower);
}

bool Context::IsEnglishSpan(std::string_view span, bool at_end, int before,
                            std::optional<bool> after, bool start_of_input, bool unreadable,
                            std::optional<char> next, bool ends_word) const {
  // まだ続きを打つかもしれない末尾の区間 (打ちかけの英単語を英語と見てよい)。
  const bool growing = at_end && !options_.final;
  if (span.empty()) return false;
  // 識別子 (S3, C++, N+1, node.js) は英字だけではないが 1 語として英語。
  if (IsIdentifierToken(span)) return true;
  const std::string lower = ToLowerAscii(span);
  // ユーザーが英字で確定した語 (Kasou など同梱辞書に無い語) は英語として扱う。
  // これが無いと、確定しても次の入力で日本語に戻ってしまう。
  if (SharedLanguageMemory().IsEnglish(lower)) return true;
  // 英字だけの区間はこの下の判定に任せる。数字や記号を含む区間は、辞書に
  // 載っている綴り (k8s, e2e, ipv4) だけを英語にする。同梱の英単語の一覧は
  // 英字だけなので、辞書に無い数字混じりの綴りは日本語のまま残る。
  bool letters_only = true;
  for (char c : span) {
    if (!IsAsciiLetter(c)) {
      letters_only = false;
      break;
    }
  }
  if (!letters_only) {
    return dictionaries_.english.ContainsWord(lower) ||
           dictionaries_.proper.ContainsWord(lower);
  }

  // A short Latin run wedged between kana is a broken reading, not an English
  // word.  "あidあ" and "にshtあ" used to keep `id` / `sht` as English because
  // a 2-3 letter dictionary entry matched the middle of a kana buffer, so the
  // run split the composition.  Genuine English inside Japanese keeps a kana
  // boundary on at most one side ("これtab", "TEXTです"); words the user has
  // already confirmed were handled above and still win.
  if (span.size() <= 3 && !IsAcronymSpan(span)) {
    const auto offset =
        static_cast<std::size_t>(span.data() - input_.data());
    const std::size_t after_offset = offset + span.size();
    const bool kana_before =
        offset > 0 && IsUtf8ContinuationByte(input_[offset - 1]);
    const bool kana_after =
        after_offset < input_.size() &&
        IsUtf8ThreeByteLead(input_[after_offset]);
    if (kana_before && kana_after) {
      return false;
    }
  }

  // 小文字の語の末尾が大文字 1 文字 (holoX → ほぉX になっていた)。
  if (IsTrailingCapitalName(span, next)) return true;
  // 大文字小文字の混在チェック:
  // - 小文字で始まって途中に大文字がある区間 (iPC, meteSNS)
  // - 大文字が複数続いた後に小文字が続く区間 (PUka, WSLkarakidoushite)
  // 許容されるのは TitleCase (先頭 1 文字だけ大文字: Google, Plus) または
  // 登録済みの固有名詞 (iPhone, ChatGPT, DLsite) だけ。
  // CamelCase の複合語 (ChatGPTPlus) をここで 1 語として認めてはいけない:
  // 認めると DP が長い区間を選んでしまい、「ChatGPT Plus」に分かれなくなる。
  bool has_upper = false;
  bool has_lower = false;
  for (char c : span) {
    if (IsUpperAscii(c)) has_upper = true;
    if (IsLowerAscii(c)) has_lower = true;
  }
  if (has_upper && has_lower) {
    const bool is_title_case =
        IsUpperAscii(span.front()) &&
        std::all_of(span.begin() + 1, span.end(), [](char c) { return IsLowerAscii(c); });
    if (!is_title_case && !dictionaries_.proper.ContainsWord(lower)) return false;
  }
  // 短い区間の最後の子音が、次の音と合わせて っ になる (u|lo|t + ti = ぉっち) なら、
  // 英単語 (lot) ではなく日本語の途中。
  if (lower.size() <= 4 && next && ToLowerAscii(*next) == lower.back() &&
      lower.back() != 'a' && lower.back() != 'i' && lower.back() != 'u' &&
      lower.back() != 'e' && lower.back() != 'o' && lower.back() != 'n' &&
      romaji_.AnalyzeFragment(lower.substr(0, lower.size() - 1)).is_valid &&
      // 日本語を打っている途中の区間だけが対象。入力の先頭や英文の途中
      // (goodday, meetthe) は、綴りが偶然 促音の形でも英単語のまま。
      before < 0 &&
      // 固有名詞として登録した語 (tab) は、その語自身が英語の根拠。
      // 辞書に無い綴り (teat のような短い一般語) だけを日本語に戻す。
      !dictionaries_.proper.ContainsWord(lower)) {
    return false;
  }
  // 促音の境界 (この区間の末尾の子音と、すぐ次の文字が同じ) は、英語の区間を
  // 日本語の促音「っ」に潰す結合をここで止める。英単語 (tab) の後ろに日本語
  // (botan) が続いても、tab + botan = たっぼたん にはしない。
  // ただし、重なりが日本語の語の続き (kitt + e = きって, bagg + u = ばっぐ のような
  // 日本語の促音) なら、日本語として読む。日本語の促音は有声子音 (b, d, g, z, j) でも
  // 生じる (バッグ・ベッド・グッズ) ので、子音の種類では判定しない。
  if (next && ToLowerAscii(*next) == lower.back() &&
      (dictionaries_.english.ContainsWord(lower) ||
       dictionaries_.proper.ContainsWord(lower)) &&
      !dictionaries_.japanese.HasPrefix(lower + ToLowerAscii(*next))) {
    return true;
  }
  // 数字のすぐ前の、ローマ字として読めない子音で始まる短い英字 (kaibunsho|rta|2026): 略語。
  if (next && IsDigit(*next) && span.size() >= 2 && span.size() <= 6 &&
      !romaji_.AnalyzeFragment(lower.substr(0, 2)).is_valid) {
    return true;
  }
  // 日本語のすぐ後ろで、助詞 + 英単語 (dochira|mo|user の mouser) は 助詞 + 英単語。
  if (before < 0) {
    if (std::optional<std::string_view> leading = StartsWithParticle(lower)) {
      if (lower.size() - leading->size() >= 3 && !dictionaries_.english.ContainsWord(lower) &&
          IsKnownEnglishWord(lower.substr(leading->size()))) {
        return false;
      }
    }
  }

  const bool in_dictionary = dictionaries_.english.ContainsWord(lower);
  const bool known_spelling = dictionaries_.spell.ContainsWord(lower);
  const bool readable_english =
      lower.size() >= 3 && dictionaries_.readable.ContainsWord(lower);
  // 英語とする根拠がまるで無い区間では、かなの全解析を繰り返さない。
  if (lower.size() >= 2 && !IsUpperAscii(span.front()) && !in_dictionary && !known_spelling &&
      !readable_english && !IsPediaEnglishWord(lower) &&
      !(growing && (dictionaries_.english.HasPrefix(lower) ||
                    dictionaries_.proper.HasPrefix(lower)))) {
    return false;
  }

  // 英語の末尾 's' で、後ろに母音が続く場合 (discordsa-ba -> discord + sa-ba):
  if (lower.size() >= 3 && lower.back() == 's' && next) {
    const char n = ToLowerAscii(*next);
    if (n == 'a' || n == 'i' || n == 'u' || n == 'e' || n == 'o') {
      const std::string without_s = lower.substr(0, lower.size() - 1);
      if (IsKnownEnglishWord(without_s)) {
        return false;
      }
    }
  }

  const RomajiDetector::Analysis analysis = romaji_.Analyze(lower);
  const RomajiDetector::Analysis fragment = romaji_.AnalyzeFragment(lower);
  // 知らない英字の語 + 助詞 (grok|ga、figma|de) は、助詞までを 1 語にしない。
  if (EndsWithParticleAfterUnknownWord(lower)) return false;
  // 小書き文字の綴り (mala = まぁ, xtu = っ) で最後まで読める語は、日本語をわざわざ
  // 打っている。同梱の辞書の英単語以外は日本語 (6 文字以上の綴り一覧の語は除く)。
  const bool small_kana_spelling = !analysis.is_valid && fragment.is_valid &&
                                   fragment.partial.empty() &&
                                   !(lower.size() >= 6 && known_spelling);
  const bool spell_word = !in_dictionary && !small_kana_spelling && known_spelling;
  const bool exact = in_dictionary || (spell_word && !analysis.is_valid);
  const bool prefix = growing && lower.size() >= 4 && !small_kana_spelling &&
                      dictionaries_.english.HasPrefix(lower);

  // 小書きかなの x 綴り (xi = ぃ, xa = ぁ) を含む読みになる既知の英単語は英語。
  // kStrictTable に x 系を入れたことで taxi が「たぃ」、examine が「えぁみね」と
  // ローマ字として読めるようになり、下の英語確定の経路 (!analysis.is_valid) を
  // 通らなくなっていた。英語の綴りとして知っている語は、x のせいで日本語に
  // 巻き込ませない (taxi, examine, mixture, axe, oxide …)。
  // ただし区間全体が x 綴り 1 音だけのとき (xi = ぃ, xu = ぅ) は、小書きかなを
  // 打っているので日本語のまま (単体の xi が「ぃ」になるのを守る)。
  if ((in_dictionary || known_spelling || readable_english) && analysis.tokens.size() > 1 &&
      UsesXSpelling(analysis)) {
    return true;
  }

  // 大文字で始まる語 (Shift を押して打った) は固有名詞や英文。
  // すべて大文字の頭字語 (WSL, CPU, GPU, API 等) は辞書に無くても英語。
  // ただし CamelCase の語の途中 (ChatGPTPlus の GPT) は頭字語ではない。
  // 見分け方は直前の英字の並び: そこに大文字が含まれていれば英単語の続き
  // (Chat|GPTPlus) で、すべて小文字なら日本語のローマ字の後 (kyouha|APIwo)
  // か文頭なので頭字語。
  const std::size_t acronym_at = static_cast<std::size_t>(span.data() - input_.data());
  bool inside_english_word = false;
  for (int k = static_cast<int>(acronym_at) - 1; k >= 0 && k >= static_cast<int>(acronym_at) - 16;
       --k) {
    const char c = input_[static_cast<std::size_t>(k)];
    if (!IsAsciiLetter(c)) break;
    if (IsUpperAscii(c)) inside_english_word = true;
  }
  const bool is_all_upper_acronym =
      !has_lower && span.size() >= 2 && span.size() <= 8 && !inside_english_word;
  if (is_all_upper_acronym) return true;
  if (IsUpperAscii(span.front()) && (exact || prefix || at_end)) return true;
  // readable_english の単語でも、日本語として最後まで読める語 (rose=ろせ, tenai=てない等) は
  // 強制英語化せず、後段の文脈判定 (ambiguous) に回す。
  // ローマ字として最後まで読めない語 (analysis.is_valid が false) のみ即英語とする。
  if (readable_english && (!analysis.is_valid || !analysis.partial.empty())) return true;
  // 5 文字以上の英単語で、ローマ字としても読めるもの:
  // - c 行の綴り (camera、coffee) は英語。日本語を打つときは k を使う。
  // - ローマ字として読むと ぢ・づ になる綴り (radio = らぢお) で、ふつうの日本語の語に
  //   ならないなら英語。日本語の語 (suzuki) と同じ綴りなら除く。
  if (lower.size() >= 5 && (in_dictionary || known_spelling) &&
      !dictionaries_.japanese.HasPrefix(lower) && fragment.is_valid &&
      fragment.partial.empty()) {
    if (lower.find('c') != std::string::npos && lower.find("ch") == std::string::npos) {
      return true;
    }
    const std::string fragment_kana = fragment.Kana();
    if (fragment_kana.find("ぢ") != std::string::npos ||
        fragment_kana.find("づ") != std::string::npos) {
      return true;
    }
  }
  // readable_english の単語でも、日本語として読める語 (rose=ろせ, tenai=てない等) は
  // 強制英語化せず文脈判定に回す。
  if (lower.size() >= 3 && readable_english && (!analysis.is_valid || !analysis.partial.empty())) return true;
  // -pedia (pedia / protopedia …)。ローマ字だと ぺぢあ になり、途中の to が割れる。
  if (IsPediaEnglishWord(lower)) return true;

  if (!(start_of_input && at_end)) {
    // c 行の綴りで読める語 (care = かれ) が日本語の途中にあるなら、日本語を打っている
    // (fucarete → ふかれて)。入力全体がその語だけのときは英語。
    const bool english_then_particle =
        (in_dictionary || known_spelling) && lower.size() >= 4 && before >= 0 && next &&
        StartsWithParticle(std::string(1, ToLowerAscii(*next))).has_value();
    if (lower.find('c') != std::string::npos && english_then_particle) return true;
    if (lower.find('c') != std::string::npos) {
      const RomajiDetector::Analysis c_row = romaji_.Analyze(RomajiDetector::ReadCRow(lower));
      // c 行を k 行に読み替えた結果が x 綴りに頼って読めるなら、それは英語の
      // 綴り (cortex, exec) であって日本語の途中ではない。x 綴りで日本語と
      // 判定して英語確定を落とさない。
      if (c_row.is_valid && (c_row.partial.empty() || c_row.partial == "n") &&
          !UsesXSpelling(c_row)) {
        return false;
      }
    }
    // v 行 (va = ゔぁ): 辞書の英単語 (video) でなければ日本語 (vanpaia → ゔぁんぱいあ)。
    if (lower.find('v') != std::string::npos && lower.find('l') == std::string::npos &&
        lower.find('x') == std::string::npos && !in_dictionary &&
        !(lower.size() >= 5 && known_spelling) && fragment.is_valid &&
        (fragment.partial.empty() || fragment.partial == "n")) {
      return false;
    }
  }

  // 1 文字は英文の中の a / i と、チャットの略し方の u (you)・r (are) だけ。
  // 前が英語の語なら英字。語として独立している (後ろが空白・記号・終わり) ときだけ。
  if (span.size() < 2) {
    if ((lower == "a" || lower == "i" || lower == "u" || lower == "r") && before >= 1 &&
        !(next && IsAsciiLetter(*next))) {
      return true;
    }
    return false;
  }

  // 英語の固有名詞 (amazon, adobe, netflix) は、ローマ字として読めても英語。
  // 日本語の語と同じ綴りなら除く。
  // ローマ字として最後まで読める固有名詞 (korea = これあ) の後ろに、助詞でない日本語が
  // 続くなら、日本語の語の途中 (korea|reka → これあれか)。
  if (lower.size() >= 4 && dictionaries_.proper.ContainsWord(lower) && next &&
      IsAsciiLetter(*next) && analysis.is_valid && analysis.partial.empty() &&
      !StartsWithParticle(std::string(1, ToLowerAscii(*next))).has_value()) {
    return false;
  }
  if (lower.size() >= 4 && dictionaries_.proper.ContainsWord(lower) &&
      !dictionaries_.japanese.ContainsWord(lower) &&
      ((at_end && before >= 0) || lower.size() >= 5 || !analysis.is_valid)) {
    return true;
  }
  if (growing && before >= 0 && lower.size() >= 4 && !small_kana_spelling &&
      dictionaries_.proper.HasPrefix(lower) && !dictionaries_.japanese.HasPrefix(lower)) {
    return true;
  }

  // 英単語で、ローマ字として読めない英字を含む (zoom + でかいぎ → m が読めない)。
  // 日本語の後ろで、助詞 + 読めない英字 (の + ts) は、英単語 (not) ではなく 助詞 + 英字。
  if (unreadable && before < 0) {
    if (std::optional<std::string_view> particle = StartsWithParticle(lower)) {
      if (lower.size() - particle->size() <= 2 &&
          romaji_.AnalyzeFragment(lower.substr(particle->size())).is_valid) {
        return false;
      }
    }
  }
  // 同梱の辞書の英単語で、ローマ字としては促音 (っ) を使わないと読めない語
  // (issue = いっすえ, apple) は英語。日本語の語 (の先頭) なら除く。
  if (in_dictionary && lower.size() >= 4 && analysis.is_valid && analysis.sokuon > 0 &&
      !dictionaries_.japanese.HasPrefix(lower)) {
    return true;
  }
  // 2 文字でも、同梱の辞書の語で読めない英字がある (ok + notasuku の k) なら英語。
  if (unreadable && (exact || spell_word) && (lower.size() >= 3 || in_dictionary)) return true;

  // 英語とも日本語とも読める語 (sushi, repo, make) は前後の両方で決める。前が英語なら
  // +1・日本語なら -1、後ろも同じように数え、合計が必要な点数に届けば英語
  // (どちらも分からない・食い違うときは日本語)。
  // 助詞などと同じ 2 文字の語 (no, to, ga) は、前後の両方が英語のときだけ。
  // 引用の「って」がそのまま続く英単語 (minuteっていう英語): 引用される語は
  // 前後の文脈が無くても英語として切り出す。日本語の綴り (きって・くって) は
  // japanese.txt の語の綴りなので (japanese.HasPrefix) ここで除かれる。
  if ((exact || spell_word) && !small_kana_spelling && lower.size() >= 4 &&
      !dictionaries_.japanese.HasPrefix(lower)) {
    const std::size_t begin =
        static_cast<std::size_t>(span.data() - input_.data());
    const std::size_t letters_end = begin + span.size();
    if (begin <= static_cast<std::size_t>(n_) &&
        letters_end + 2 < static_cast<std::size_t>(n_) &&
        input_[letters_end] == 't' && input_[letters_end + 1] == 't' &&
        input_[letters_end + 2] == 'e') {
      return true;
    }
  }

  const bool ambiguous =
      (start_of_input && ends_word)
          ? (exact || spell_word)
          : (start_of_input && at_end
                 ? (exact || spell_word || lower.size() == 1 ||
                    (!options_.final && !small_kana_spelling && dictionaries_.english.HasPrefix(lower)))
                 : ((exact || spell_word) && lower.size() >= 3));
  const int needed =
      (lower.size() <= 2 && analysis.is_valid &&
       (analysis.partial.empty() || analysis.partial == "n"))
          ? 2
          : 1;
  // 綴りの一覧だけが知っている、最後までローマ字として読める語 (shite, kore) は、
  // 前の英単語 1 つ (push) では足りない (pushshite → pushして)。
  int required = needed;
  if (spell_word && !in_dictionary && analysis.is_valid && analysis.partial.empty()) {
    required = std::max(required, 2);
  }
  // 英単語の末尾と、この区間の頭が同じ文字 (tab|botan の bb) なら、それは
  // 日本語の促音の綴り (っ) であって英語 2 語の並びではない。前が英語でも
  // 文脈として数えない (tab が botan を英語に引き込むのを防ぐ)。
  const std::size_t span_begin =
      static_cast<std::size_t>(span.data() - input_.data());
  const bool doubled_letter_junction =
      span_begin > 0 &&
      ToLowerAscii(input_[span_begin - 1]) == ToLowerAscii(span.front());
  const int before_context = doubled_letter_junction ? 0 : before;
  // 前が英文でも、後ろが日本語なら英文の強さは数えない (I love |sushi| が好き)。
  if (ambiguous &&
      (after.has_value() && !*after ? std::min(before_context, 1) : before_context) +
              Score(after) >=
          required) {
    return true;
  }
  if (!exact && !prefix && !spell_word) return false;

  if (!analysis.is_valid) {
    if (!exact && !prefix) return false;
    // 日本語のすぐ後ろの短い英単語 (thin) が、変換ボックスの綴り (thi = てぃ) では最後まで
    // 読めて、続き (gu) とも読めるなら、外来語のカタカナを打っている途中。
    // partial が "x" のときも同じ: strict の partial から x 系を外したので、
    // 末尾 x の英単語 (dex, box) は strict では読めないが、変換ボックスでは読める。
    if (before < 0 && !at_end && lower.size() <= 4 && next && IsAsciiLetter(*next) &&
        fragment.is_valid &&
        (fragment.partial.empty() || fragment.partial == "n" || fragment.partial == "x")) {
      const RomajiDetector::Analysis together =
          romaji_.AnalyzeFragment(lower + ToLowerAscii(*next));
      if (together.is_valid) return false;
    }
    if (!exact && small_kana_spelling) return false;
    // 日本語のすぐ後ろの 2 文字の語で、変換ボックスでは読める綴り (こ + we = こうぇ) は日本語。
    if (small_kana_spelling && lower.size() <= 2 && before < 0) return false;
    // ローマ字として読めない英単語。途中の区間は 3 文字以上だけ (短い語の偶然の一致を避ける)。
    // (Meltype の `atEnd && (exact || !conservative)`。conservative でないので atEnd で足りる)
    return at_end || span.size() >= 3;
  }
  // ローマ字として読めても、末尾が子音の英単語 (git, zoom, about) で、日本語の語の
  // 途中でもないなら英語。打ち終わっていれば、日本語の語の打ちかけ (it → itai) かどうかは
  // 気にしなくてよい。
  const bool not_japanese_prefix =
      options_.final || !dictionaries_.japanese.HasPrefix(lower);
  if (spell_word && at_end && before >= 0 && !analysis.partial.empty() &&
      analysis.partial != "n" && not_japanese_prefix) {
    return true;
  }
  return at_end && exact && analysis.partial.size() > 0 && analysis.partial != "n" &&
         not_japanese_prefix;
}

std::vector<Segment> Context::BuildSegments(const Path& path) const {
  std::vector<Segment> segments;
  int position = 0;
  for (const std::pair<int, int>& span : path.english) {
    if (span.first > position) {
      Segment japanese;
      japanese.is_english = false;
      japanese.raw = std::string(Sub(position, span.first));
      japanese.kana = JapaneseKana(position, span.first);
      segments.push_back(std::move(japanese));
    }
    Segment english;
    english.is_english = true;
    english.raw = std::string(Sub(span.first, span.second));
    // ローマ字として最後まで読める英単語 (fine, take) は日本語としても成立する。
    const std::string lower = ToLowerAscii(english.raw);
    const RomajiDetector::Analysis analysis = romaji_.Analyze(lower);
    english.ambiguous = analysis.is_valid && analysis.partial.empty() &&
                        IsKnownEnglishWord(lower);
    segments.push_back(std::move(english));
    position = span.second;
  }
  if (position < n_) {
    Segment japanese;
    japanese.is_english = false;
    japanese.raw = SubFrom(position);
    japanese.kana = JapaneseKana(position, n_);
    segments.push_back(std::move(japanese));
  }

  // 続いた日本語の区間を 1 つに、空白をはさんだ英語 (hello world) も 1 つにまとめる。
  // 英語を隣接のまま別ピースにすると、DP が内部で割っていた綴り (html の ht|ml など)
  // がそのまま表に出てしまう。CamelCase の複合語は下の SplitCamelCasePieces で
  // 「両側とも知っている英単語」のときだけ分ける。
  std::vector<Segment> merged;
  merged.reserve(segments.size());
  for (Segment& segment : segments) {
    if (!merged.empty() && merged.back().is_english == segment.is_english) {
      merged.back().raw += segment.raw;
      merged.back().kana += segment.kana;
      merged.back().ambiguous = merged.back().ambiguous || segment.ambiguous;
      continue;
    }
    merged.push_back(std::move(segment));
  }
  return SplitCamelCasePieces(std::move(merged));
}

std::vector<Segment> Context::SplitCamelCasePieces(std::vector<Segment> segments) const {
  std::vector<Segment> out;
  out.reserve(segments.size());
  for (Segment& segment : segments) {
    if (!segment.is_english) {
      out.push_back(std::move(segment));
      continue;
    }
    // 打った空白・記号を含む英文 (hello world) は 1 つの英文のまま。
    bool has_non_letter = false;
    for (char c : segment.raw) {
      if (!IsAsciiLetter(c)) has_non_letter = true;
    }
    if (has_non_letter) {
      out.push_back(std::move(segment));
      continue;
    }
    // 区間全体が登録済みの語 (YouTube, JavaScript, ChatGPT) なら 1 語のまま。
    // 辞書に無い複合語 (ChatGPTPlus, GoogleCloud) だけを分ける。
    const std::string whole = ToLowerAscii(segment.raw);
    if (dictionaries_.english.ContainsWord(whole) ||
        dictionaries_.proper.ContainsWord(whole)) {
      out.push_back(std::move(segment));
      continue;
    }
    // CamelCase の語の切れ目 (大文字 + 小文字) を探し、そこで分けた両側が
    // ともに知っている英単語なら分ける。片側でも知らない語なら、それは
    // ただの大文字の並び (McDonald の Mc|Donald) なので分けない。
    std::size_t cut = 0;
    for (std::size_t i = 1; i + 1 < segment.raw.size(); ++i) {
      if (!IsUpperAscii(segment.raw[i]) || !IsLowerAscii(segment.raw[i + 1])) continue;
      const std::string left = ToLowerAscii(segment.raw.substr(0, i));
      const std::string right = ToLowerAscii(segment.raw.substr(i));
      if (IsKnownEnglishWord(left) && IsKnownEnglishWord(right)) {
        cut = i;
        break;
      }
    }
    if (cut == 0) {
      out.push_back(std::move(segment));
      continue;
    }
    Segment head;
    head.is_english = true;
    head.ambiguous = segment.ambiguous;
    head.raw = segment.raw.substr(0, cut);
    Segment tail;
    tail.is_english = true;
    tail.ambiguous = segment.ambiguous;
    tail.raw = segment.raw.substr(cut);
    out.push_back(std::move(head));
    out.push_back(std::move(tail));
  }
  return out;
}

std::vector<Segment> Context::Run() {
  if (n_ == 0) return {};
  // best[i][e]: 位置 i まで区切ったときの一番良い区切り方。
  // e は「直前の区間が i で終わる英語の区間か」。
  std::vector<std::array<std::optional<Path>, 2>> best(static_cast<std::size_t>(n_) + 1);
  best[0][0] = Path{};

  auto offer = [&best, this](int position, bool english, Path path) {
    if (position < 0 || position > n_) {
      return;
    }
    const int e = english ? 1 : 0;
    // 同点なら先に見つけたもの (前から始まる区間) を残す。
    if (best[static_cast<std::size_t>(position)][static_cast<std::size_t>(e)].has_value() &&
        best[static_cast<std::size_t>(position)][static_cast<std::size_t>(e)]->score >=
            path.score) {
      return;
    }
    best[static_cast<std::size_t>(position)][static_cast<std::size_t>(e)] = std::move(path);
  };

  // 位置 j から後ろが記号だけか (末尾の語を「語がそこで終わっている」と見るため)。
  std::vector<bool> symbol_suffix(static_cast<std::size_t>(n_) + 1, false);
  symbol_suffix[static_cast<std::size_t>(n_)] = true;
  for (int i = n_ - 1; i >= 0; --i) {
    symbol_suffix[static_cast<std::size_t>(i)] =
        symbol_suffix[static_cast<std::size_t>(i) + 1] &&
        IsAsciiSymbol(input_[static_cast<std::size_t>(i)]);
  }

  for (int i = 0; i < n_; ++i) {
    for (int e = 0; e < 2; ++e) {
      const std::optional<Path>& current =
          best[static_cast<std::size_t>(i)][static_cast<std::size_t>(e)];
      if (!current.has_value()) continue;
      const Path& path = *current;
      // 区間の前が英語か: 先頭なら入力欄の確定済みの文字、途中なら直前の区間。
      const std::optional<bool> preceded =
          (i == 0) ? options_.preceding_english : std::optional<bool>(e == 1);
      const bool preceded_by_english = preceded.value_or(false);
      const int before =
          (i == 0 && options_.english_sentence) ? 2 : Score(preceded);

      // 英文の中の記号 (, . ! ? -) は半角のまま。日本語の文の中の英単語の後ろは
      // 日本語の記号にするので、日本語が前にあれば記号は日本語側に付く。
      // (ここまで英語の区間だけで敷き詰まっているときだけ英文の記号として扱う)
      if (IsEnglishSymbol(input_[static_cast<std::size_t>(i)]) && preceded_by_english &&
          !path.english.empty() && path.english.front().first == 0 &&
          path.english.back().second == i) {
        offer(i + 1, true, Extend(path, i, i + 1));
        continue;
      }

      // 日本語として 1 音進む。読めない英字があれば減点。
      const int length = syllable_length_[static_cast<std::size_t>(i)];
      Path japanese_path = path;
      if (!syllable_readable_[static_cast<std::size_t>(i)]) {
        japanese_path.score -= kUnreadablePenalty;
      }
      offer(i + length, false, std::move(japanese_path));

      // 英語の区間として i から j まで取る (IsEnglishSpan が英語と言える区間だけ)。
      //
      // 英単語のすぐ後ろの 's' + 母音は日本語の頭 (Discord|saba, Slack|sumaho,
      // Chrome|sa-ba)、'd' + e/a も同じ (Tauri|dekimasu)。ここから英語の区間を
      // 始めると、saba や sumaho のようにそれ自体が英単語としても登録されている
      // 綴りや、taurid のようなマイナー語が複数形・語尾の続きとして飲まれ、
      // 英単語ごと 1 語に化ける。判定は直前の 1 文字が英字かどうかだけを見る
      // (空白で区切られた英文の 2 語目、"Google search" の search は直前が空白
      // なので今までどおり英語のまま)。この位置ごとに決まるので、ループの外で
      // 判定して、該当するときは英語の区間を取るループごと飛ばす。
      const bool particle_starts_here = StartsJapaneseParticleAt(input_, i);
      for (int j = n_; j > i && !particle_starts_here; --j) {
        // 英単語 + は に分かれるところの 1 音 (medals の後の sha) は、それだけで
        // 英単語にしない (medalssha になってしまう)。
        if (j == i + 3 && split_particle_[static_cast<std::size_t>(i)]) continue;
        const bool at_end = (j == n_);
        const bool symbols_after =
            (i == 0 && j < n_ && symbol_suffix[static_cast<std::size_t>(j)]);
        const std::optional<bool> after =
            (j == n_ || symbols_after) ? options_.following_english
                                       : std::optional<bool>(false);
        const std::optional<char> next =
            (j < n_) ? std::optional<char>(input_[static_cast<std::size_t>(j)])
                     : std::nullopt;
        if (!CanBeEnglishSpan(i, j, at_end && !options_.final, next)) continue;
        // 英単語のすぐ後ろの する の活用 (push + site = して) は日本語。
        if (preceded_by_english && IsSuruForm(JapaneseKana(i, j))) continue;
        // 英単語のすぐ後ろの、たまたま実在の英単語と同じ綴りの日本語の
        // 助詞・形式名詞 (slack + made = まで) は日本語。英語同士の
        // 2 乗スコアでの合体を防ぐ (slackmade が全体英語に化けるのを防ぐ)。
        if (preceded_by_english && IsJapaneseNominalTail(Sub(i, j))) continue;
        // 英語の末尾 's' を日本語側に移すとすると活用の頭になるなら、その 's' は
        // 日本語の一部 (stopshita → stop + した。stops + ひた ではない)。
        // 辞書にある 's' 終わりの短い英単語 (stops) が長さの 2 乗で勝つのを防ぐ。
        if (j - i >= 3 && input_[static_cast<std::size_t>(j) - 1] == 's' &&
            IsSuruForm(JapaneseKana(j - 1, n_))) {
          continue;
        }
        // 英語の末尾 1 文字が後続の母音と 1 音を作って日本語の助詞の頭になるなら、
        // その文字は英単語の一部ではなく後ろに続く日本語の頭。
        //
        //   's' + 母音 → さ・し・す・せ・そ (Android|sumaho)
        //   'd' + e/a  → で・だ            (Tauri|dekimasu)
        //
        // 区間 [i, j) を却下すると DP は j-1 で切るので、英単語本体
        // (Android / Tauri) が英語、その 1 文字から先が日本語になる。
        // これが無いと、辞書にある長い綴り (Androids, Taurid) が長さの 2 乗で
        // 勝って、後続の日本語をごっそり英語側に飲み込む。
        if (j - i >= 3 && EndsWithParticleHead(input_, j) &&
            syllable_readable_[static_cast<std::size_t>(j) - 1] &&
            syllable_length_[static_cast<std::size_t>(j) - 1] >= 2) {
          continue;
        }
        // 打ちかけの「s」+「h」(し の 1 音目) も同じ扱い。まだ 1 音になって
        // いないので上の判定 (syllable_readable_) は効かず、'h' を押した瞬間だけ
        // DP が複数形の 's' を英語側に残す (Clonesh -> Clones|h)。そこを英語と
        // して確定させると、画面は Clones のまま「ひた」が続いて Clonesひた に
        // なる。's' を日本語の頭に譲れば、境界の判定 (meltype_bridge) が 's' を
        // ひらがなで入れ直して Clone した になる。
        // 全体が英単語 (...sh で終わる cash, push) のときは、この 1 文字手前で
        // 切る区間を却下しても、'h' まで含む区間が別に候補として残るので
        // 英語のまま変わらない。
        if (j - i >= 3 && j == n_ - 1 &&
            input_[static_cast<std::size_t>(j) - 1] == 's' &&
            input_[static_cast<std::size_t>(j)] == 'h') {
          continue;
        }
        if (!IsEnglishSpan(Sub(i, j),
                           at_end, before, after, /*start_of_input=*/i == 0,
                           /*unreadable=*/HasUnreadable(i, j), next,
                           /*ends_word=*/symbols_after)) {
          continue;
        }
        offer(j, true, Extend(path, i, j));
      }

      // 単位の途中で区切る: 英単語の最後の子音と、続く日本語の頭が 1 音になっているとき
      // (medals + ha が medal + sha (しゃ) になる)。1 文字目までを英語、残り (ha =
      // 助詞の は) を日本語にする。
      for (int p = n_ - 3; p > i; --p) {
        if (!IsConsonantHaSyllable(p)) continue;
        // その 1 音を含む日本語の語 (densha = でんしゃ) があれば区切らない。
        if (dictionaries_.japanese.ContainsWord(
                ToLowerAscii(Sub(i, p + 3)))) {
          continue;
        }
        if (preceded_by_english && IsSuruForm(JapaneseKana(i, p))) continue;
        const std::string_view word = Sub(i, p + 1);
        if (!IsKnownEnglishWord(ToLowerAscii(word))) continue;
        const char rest = input_[static_cast<std::size_t>(p) + 1];
        if (!IsEnglishSpan(word, /*at_end=*/false, before, /*after=*/false,
                           /*start_of_input=*/i == 0, /*unreadable=*/true, rest,
                           /*ends_word=*/false)) {
          continue;
        }
        offer(p + 1, false, Extend(path, i, p + 1));
      }
    }
  }

  // 末尾まで英語で終わる区切りと、日本語で終わる区切りのうち、点の高いほう。
  const std::optional<Path>& english =
      best[static_cast<std::size_t>(n_)][1];
  const std::optional<Path>& japanese =
      best[static_cast<std::size_t>(n_)][0];
  const std::optional<Path>* chosen = nullptr;
  if (english.has_value() &&
      (!japanese.has_value() || english->score >= japanese->score)) {
    chosen = &english;
  } else if (japanese.has_value()) {
    chosen = &japanese;
  } else {
    return {};
  }
  return BuildSegments(**chosen);
}

std::size_t MeltypeDictionaries::LoadFromDirectory(const std::string& directory,
                                                   MeltypeDictionaries& out) {
  auto join = [&directory](const char* name) -> std::string {
    if (directory.empty()) return std::string(name);
    const char last = directory.back();
    if (last == '/' || last == '\\') return directory + name;
    return directory + "/" + name;
  };
  auto read = [](const std::string& path) -> std::string {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
  };

  std::size_t total = 0;
  // 固有名詞は大文字小文字をそのまま持つので、小文字に直したものも登録する。
  // 同梱の英単語の辞書 (english) は、固有名詞もまとめて持つ (Meltype と同じ)。
  const std::string proper_nouns = read(join("propernouns.txt"));
  if (!proper_nouns.empty()) {
    total += out.proper.AddTextLowercased(proper_nouns);
    total += out.english.AddTextLowercased(proper_nouns);
  }
  total += out.english.AddFile(join("english.txt"));
  total += out.readable.AddFile(join("english-readable.txt"));
  total += out.spell.AddFile(join("english-words.txt"));
  // 日本語の語は、綴りの揺れ (si/shi, tu/tsu, ん の n/nn …) を展開して登録する。
  const RomajiDetector romaji;
  const std::string japanese = read(join("japanese.txt"));
  if (!japanese.empty()) {
    WordList scratch;
    scratch.AddText(japanese);
    for (const std::string& word : scratch.Words()) {
      for (const std::string& variant : romaji.SpellingVariants(word)) {
        if (out.japanese.AddWord(variant)) ++total;
      }
    }
  }
  // 前方一致列挙 (英語の語がまだ伸びるかを見る) 用の索引。読み込み完了後に 1 回だけ
  // 作る。遅延構築にするとキーフックのスレッドから複数セッションが同時に触って競合する。
  out.english.BuildIndex();
  out.proper.BuildIndex();
  out.spell.BuildIndex();
  out.readable.BuildIndex();

  // ライブ変換でかなのまま見せる読み。ひらがなを含むので WordList ではなく素の
  // 集合に入れる。1 行 1 読み、# 以降と空行はコメントとして読み飛ばす。
  const std::string prefer_kana = read(join("prefer_kana.txt"));
  if (!prefer_kana.empty()) {
    std::size_t begin = 0;
    while (begin <= prefer_kana.size()) {
      const std::size_t end = prefer_kana.find('\n', begin);
      const std::size_t stop =
          (end == std::string::npos) ? prefer_kana.size() : end;
      std::string line = prefer_kana.substr(begin, stop - begin);
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ' ||
                               line.back() == '\t')) {
        line.pop_back();
      }
      if (!line.empty() && line.front() != '#') {
        out.prefer_kana.insert(std::move(line));
        ++total;
      }
      if (end == std::string::npos) break;
      begin = end + 1;
    }
  }
  return total;
}

std::vector<Segment> ScoredSegmenter::SegmentInput(std::string_view input,
                                                   const Options& options) const {
  Context context(input, dictionaries_, options);
  return context.Run();
}

}  // namespace meltype
}  // namespace mozkey
