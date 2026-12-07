#include "fts5_tokenizer.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace modern_sqlite::fts5_detail {
namespace {

[[nodiscard]] bool IsAsciiSpace(char ch) noexcept {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

[[nodiscard]] char AsciiLower(char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

[[nodiscard]] bool AsciiEqualNoCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < a.size(); ++i) {
    if (AsciiLower(a[i]) != AsciiLower(b[i])) {
      return false;
    }
  }
  return true;
}

struct DecodedCodePoint {
  std::uint32_t cp = 0U;
  std::size_t bytes = 1U;
};

[[nodiscard]] DecodedCodePoint DecodeUtf8(std::string_view text, std::size_t pos) noexcept {
  const auto b0 = static_cast<unsigned char>(text[pos]);
  if (b0 < 0x80U) {
    return DecodedCodePoint{.cp = b0, .bytes = 1U};
  }
  if ((b0 & 0xE0U) == 0xC0U && pos + 1U < text.size()) {
    const auto b1 = static_cast<unsigned char>(text[pos + 1U]);
    if ((b1 & 0xC0U) == 0x80U) {
      const std::uint32_t cp =
          ((static_cast<std::uint32_t>(b0 & 0x1FU)) << 6U) | static_cast<std::uint32_t>(b1 & 0x3FU);
      if (cp >= 0x80U) {
        return DecodedCodePoint{.cp = cp, .bytes = 2U};
      }
    }
  }
  if ((b0 & 0xF0U) == 0xE0U && pos + 2U < text.size()) {
    const auto b1 = static_cast<unsigned char>(text[pos + 1U]);
    const auto b2 = static_cast<unsigned char>(text[pos + 2U]);
    if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U) {
      const std::uint32_t cp = ((static_cast<std::uint32_t>(b0 & 0x0FU)) << 12U) |
                               ((static_cast<std::uint32_t>(b1 & 0x3FU)) << 6U) |
                               static_cast<std::uint32_t>(b2 & 0x3FU);
      if (cp >= 0x800U) {
        return DecodedCodePoint{.cp = cp, .bytes = 3U};
      }
    }
  }
  if ((b0 & 0xF8U) == 0xF0U && pos + 3U < text.size()) {
    const auto b1 = static_cast<unsigned char>(text[pos + 1U]);
    const auto b2 = static_cast<unsigned char>(text[pos + 2U]);
    const auto b3 = static_cast<unsigned char>(text[pos + 3U]);
    if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U && (b3 & 0xC0U) == 0x80U) {
      const std::uint32_t cp = ((static_cast<std::uint32_t>(b0 & 0x07U)) << 18U) |
                               ((static_cast<std::uint32_t>(b1 & 0x3FU)) << 12U) |
                               ((static_cast<std::uint32_t>(b2 & 0x3FU)) << 6U) |
                               static_cast<std::uint32_t>(b3 & 0x3FU);
      if (cp >= 0x10000U && cp <= 0x10FFFFU) {
        return DecodedCodePoint{.cp = cp, .bytes = 4U};
      }
    }
  }
  // Invalid UTF-8 byte sequence: return U+FFFD (treated as separator, never mis-folded to ASCII).
  return DecodedCodePoint{.cp = 0xFFFDU, .bytes = 1U};
}

void AppendUtf8(std::string& out, std::uint32_t cp) {
  if (cp < 0x80U) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800U) {
    out.push_back(static_cast<char>(0xC0U | ((cp >> 6U) & 0x1FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else if (cp < 0x10000U) {
    out.push_back(static_cast<char>(0xE0U | ((cp >> 12U) & 0x0FU)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else {
    out.push_back(static_cast<char>(0xF0U | ((cp >> 18U) & 0x07U)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  }
}

[[nodiscard]] bool IsCombiningDiacritic(std::uint32_t cp) noexcept {
  return (cp >= 0x0300U && cp <= 0x036FU) || (cp >= 0x1AB0U && cp <= 0x1AFFU) ||
         (cp >= 0x1DC0U && cp <= 0x1DFFU) || (cp >= 0xFE20U && cp <= 0xFE2FU);
}

[[nodiscard]] std::uint32_t FoldUnicodeCodePoint(std::uint32_t cp,
                                                 bool remove_diacritics) noexcept {
  if (cp >= 'A' && cp <= 'Z') {
    return cp + ('a' - 'A');
  }
  // Latin-1 Supplement uppercase -> lowercase (U+00C0..U+00DE, excluding U+00D7 multiplication).
  if (cp >= 0x00C0U && cp <= 0x00DEU && cp != 0x00D7U) {
    cp += 0x20U;
  }
  if (remove_diacritics) {
    switch (cp) {
      case 0x00E0U:
      case 0x00E1U:
      case 0x00E2U:
      case 0x00E3U:
      case 0x00E4U:
      case 0x00E5U:
        return 'a';
      case 0x00E7U:
        return 'c';
      case 0x00E8U:
      case 0x00E9U:
      case 0x00EAU:
      case 0x00EBU:
        return 'e';
      case 0x00ECU:
      case 0x00EDU:
      case 0x00EEU:
      case 0x00EFU:
        return 'i';
      case 0x00F1U:
        return 'n';
      case 0x00F2U:
      case 0x00F3U:
      case 0x00F4U:
      case 0x00F5U:
      case 0x00F6U:
      case 0x00F8U:
        return 'o';
      case 0x00F9U:
      case 0x00FAU:
      case 0x00FBU:
      case 0x00FCU:
        return 'u';
      case 0x00FDU:
      case 0x00FFU:
        return 'y';
      default:
        break;
    }
  }
  // Greek & Cyrillic basic case fold.
  if (cp >= 0x0391U && cp <= 0x03ABU && cp != 0x03A2U) {
    return cp + 0x20U;
  }
  if (cp >= 0x0410U && cp <= 0x042FU) {
    return cp + 0x20U;
  }
  return cp;
}

[[nodiscard]] bool CodePointInList(std::string_view list, std::uint32_t target) noexcept {
  std::size_t i = 0U;
  while (i < list.size()) {
    const DecodedCodePoint d = DecodeUtf8(list, i);
    if (d.cp == target) {
      return true;
    }
    i += d.bytes;
  }
  return false;
}

[[nodiscard]] bool IsUnicode61TokenChar(const Fts5TokenizerConfig& cfg, std::uint32_t cp) noexcept {
  if (cp == 0xFFFDU) {
    return false;
  }
  if (!cfg.separators.empty() && CodePointInList(cfg.separators, cp)) {
    return false;
  }
  if (!cfg.tokenchars.empty() && CodePointInList(cfg.tokenchars, cp)) {
    return true;
  }
  if (cp < 0x80U) {
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9') ||
           cp == '_';
  }
  if (IsCombiningDiacritic(cp)) {
    return true;
  }
  // Exclude common Unicode whitespace & punctuation blocks.
  if (cp == 0x00A0U || (cp >= 0x2000U && cp <= 0x206FU) || (cp >= 0x3000U && cp <= 0x303FU) ||
      (cp >= 0xFF01U && cp <= 0xFF0FU) || (cp >= 0xFF1AU && cp <= 0xFF20U) ||
      (cp >= 0xFF3BU && cp <= 0xFF40U) || (cp >= 0xFF5BU && cp <= 0xFF65U)) {
    return false;
  }
  if (cp == 0x00D7U || cp == 0x00F7U || (cp >= 0x00A1U && cp <= 0x00BFU)) {
    return false;
  }
  return true;
}

[[nodiscard]] bool IsAsciiTokenChar(const Fts5TokenizerConfig& cfg, unsigned char ch) noexcept {
  // Per SQLite FTS5 ascii tokenizer semantics, all non-ASCII bytes (>= 0x80) are unconditionally
  // token characters so multi-byte UTF-8 code points are never split mid-sequence.
  if (ch >= 0x80U) {
    return true;
  }
  if (!cfg.separators.empty() && cfg.separators.find(static_cast<char>(ch)) != std::string::npos) {
    return false;
  }
  if (!cfg.tokenchars.empty() && cfg.tokenchars.find(static_cast<char>(ch)) != std::string::npos) {
    return true;
  }
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
         ch == '_';
}

// Canonical Porter Stemmer helpers (ASCII lowercase words).
// Iterative implementation guarantees O(1) stack space even on adversarial long runs of 'y'.
[[nodiscard]] bool IsConsonant(std::string_view s, std::size_t i) noexcept {
  bool flip = false;
  while (true) {
    const char c = s[i];
    if (c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u') {
      return flip;
    }
    if (c != 'y') {
      return !flip;
    }
    if (i == 0U) {
      return !flip;
    }
    flip = !flip;
    --i;
  }
}

[[nodiscard]] int MeasureM(std::string_view s) noexcept {
  int m = 0;
  bool prev_consonant = true;
  bool seen_vowel = false;
  bool in_vowel_run = false;
  for (std::size_t i = 0U; i < s.size(); ++i) {
    const char c = s[i];
    bool is_cons = true;
    if (c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u') {
      is_cons = false;
    } else if (c == 'y') {
      is_cons = (i == 0U) ? true : !prev_consonant;
    }
    prev_consonant = is_cons;
    if (!is_cons) {
      seen_vowel = true;
      in_vowel_run = true;
    } else if (seen_vowel && in_vowel_run) {
      ++m;
      in_vowel_run = false;
    }
  }
  return m;
}

[[nodiscard]] bool ContainsVowel(std::string_view s) noexcept {
  bool prev_consonant = true;
  for (std::size_t i = 0U; i < s.size(); ++i) {
    const char c = s[i];
    bool is_cons = true;
    if (c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u') {
      is_cons = false;
    } else if (c == 'y') {
      is_cons = (i == 0U) ? true : !prev_consonant;
    }
    prev_consonant = is_cons;
    if (!is_cons) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool EndsDoubleConsonant(std::string_view s) noexcept {
  if (s.size() < 2U) {
    return false;
  }
  return s[s.size() - 1U] == s[s.size() - 2U] && IsConsonant(s, s.size() - 1U);
}

[[nodiscard]] bool EndsCvc(std::string_view s) noexcept {
  if (s.size() < 3U) {
    return false;
  }
  const std::size_t n = s.size();
  const char last = s[n - 1U];
  if (last == 'w' || last == 'x' || last == 'y') {
    return false;
  }
  return IsConsonant(s, n - 1U) && !IsConsonant(s, n - 2U) && IsConsonant(s, n - 3U);
}

[[nodiscard]] bool EndsWith(std::string_view s, std::string_view suffix) noexcept {
  return s.ends_with(suffix);
}

void ReplaceSuffixIfM(std::string& word,
                      std::span<const std::pair<std::string_view, std::string_view>> rules,
                      int min_m) {
  for (const auto& [suffix, replacement] : rules) {
    if (EndsWith(word, suffix)) {
      const std::string_view stem = std::string_view{word}.substr(0U, word.size() - suffix.size());
      if (MeasureM(stem) > min_m) {
        word.resize(stem.size());
        word.append(replacement);
      }
      return;
    }
  }
}

[[nodiscard]] Result<std::vector<std::string>> SplitTokenizerArgs(std::string_view spec) {
  std::vector<std::string> args;
  std::size_t i = 0U;
  while (i < spec.size()) {
    while (i < spec.size() && IsAsciiSpace(spec[i])) {
      ++i;
    }
    if (i >= spec.size()) {
      break;
    }
    if (spec[i] == '\'' || spec[i] == '"') {
      const char quote = spec[i++];
      std::string token;
      bool closed = false;
      while (i < spec.size()) {
        if (spec[i] == quote) {
          ++i;
          if (i < spec.size() && spec[i] == quote) {
            token.push_back(quote);
            ++i;
            continue;
          }
          closed = true;
          break;
        }
        token.push_back(spec[i++]);
      }
      if (!closed) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "unterminated string in fts5 tokenizer spec"));
      }
      args.push_back(std::move(token));
    } else {
      const std::size_t start = i;
      while (i < spec.size() && !IsAsciiSpace(spec[i])) {
        ++i;
      }
      args.emplace_back(spec.substr(start, i - start));
    }
  }
  return args;
}

}  // namespace

Result<Fts5TokenizerConfig> ParseFts5TokenizerSpec(std::string_view spec) {
  auto args = SplitTokenizerArgs(spec);
  if (!args.has_value()) {
    return std::unexpected(std::move(args.error()));
  }
  Fts5TokenizerConfig cfg{};
  if (args->empty()) {
    return cfg;
  }

  std::size_t idx = 0U;
  if (AsciiEqualNoCase((*args)[idx], "porter")) {
    cfg.use_porter = true;
    ++idx;
  }
  if (idx < args->size()) {
    if (AsciiEqualNoCase((*args)[idx], "unicode61")) {
      cfg.base = Fts5BaseTokenizerKind::Unicode61;
      ++idx;
    } else if (AsciiEqualNoCase((*args)[idx], "ascii")) {
      cfg.base = Fts5BaseTokenizerKind::Ascii;
      ++idx;
    } else if (!cfg.use_porter) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "no such tokenizer: " + (*args)[idx]));
    }
  }

  while (idx < args->size()) {
    const std::string_view opt = (*args)[idx++];
    if (idx >= args->size()) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic, "fts5 tokenizer option missing value: " + std::string{opt}));
    }
    const std::string_view val = (*args)[idx++];
    if (AsciiEqualNoCase(opt, "remove_diacritics")) {
      if (val == "0") {
        cfg.remove_diacritics = 0;
      } else if (val == "1") {
        cfg.remove_diacritics = 1;
      } else if (val == "2") {
        cfg.remove_diacritics = 2;
      } else {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "invalid remove_diacritics value"));
      }
    } else if (AsciiEqualNoCase(opt, "tokenchars")) {
      cfg.tokenchars = std::string{val};
    } else if (AsciiEqualNoCase(opt, "separators")) {
      cfg.separators = std::string{val};
    } else {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "unknown fts5 tokenizer option: " + std::string{opt}));
    }
  }
  return cfg;
}

std::string PorterStem(std::string_view input) {
  std::string w{input};
  if (w.size() <= 2U) {
    return w;
  }
  for (const char c : w) {
    if (c < 'a' || c > 'z') {
      return w;
    }
  }

  // Step 1a
  if (EndsWith(w, "sses") || EndsWith(w, "ies")) {
    w.resize(w.size() - 2U);
  } else if (!EndsWith(w, "ss") && EndsWith(w, "s")) {
    w.pop_back();
  }

  // Step 1b
  bool step1b_extra = false;
  if (EndsWith(w, "eed")) {
    const std::string_view stem = std::string_view{w}.substr(0U, w.size() - 3U);
    if (MeasureM(stem) > 0) {
      w.pop_back();
    }
  } else if (EndsWith(w, "ed")) {
    const std::string_view stem = std::string_view{w}.substr(0U, w.size() - 2U);
    if (ContainsVowel(stem)) {
      w.resize(stem.size());
      step1b_extra = true;
    }
  } else if (EndsWith(w, "ing")) {
    const std::string_view stem = std::string_view{w}.substr(0U, w.size() - 3U);
    if (ContainsVowel(stem)) {
      w.resize(stem.size());
      step1b_extra = true;
    }
  }
  if (step1b_extra) {
    if (EndsWith(w, "at") || EndsWith(w, "bl") || EndsWith(w, "iz") ||
        (MeasureM(w) == 1 && EndsCvc(w))) {
      w.push_back('e');
    } else if (EndsDoubleConsonant(w) && w.back() != 'l' && w.back() != 's' && w.back() != 'z') {
      w.pop_back();
    }
  }

  // Step 1c
  if (EndsWith(w, "y") && ContainsVowel(std::string_view{w}.substr(0U, w.size() - 1U))) {
    w.back() = 'i';
  }

  // Step 2
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 20> kStep2 = {{
      {"ational", "ate"}, {"tional", "tion"}, {"enci", "ence"},   {"anci", "ance"},
      {"izer", "ize"},    {"bli", "ble"},     {"alli", "al"},     {"entli", "ent"},
      {"eli", "e"},       {"ousli", "ous"},   {"ization", "ize"}, {"ation", "ate"},
      {"ator", "ate"},    {"alism", "al"},    {"iveness", "ive"}, {"fulness", "ful"},
      {"ousness", "ous"}, {"aliti", "al"},    {"iviti", "ive"},   {"biliti", "ble"},
  }};
  ReplaceSuffixIfM(w, kStep2, 0);

  // Step 3
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 7> kStep3 = {{
      {"icate", "ic"},
      {"ative", ""},
      {"alize", "al"},
      {"iciti", "ic"},
      {"ical", "ic"},
      {"ful", ""},
      {"ness", ""},
  }};
  ReplaceSuffixIfM(w, kStep3, 0);

  // Step 4
  static constexpr std::array<std::string_view, 18> kStep4 = {
      "al",   "ance", "ence", "er",  "ic",  "able", "ible", "ant", "ement",
      "ment", "ent",  "ou",   "ism", "ate", "iti",  "ous",  "ive", "ize",
  };
  bool step4_matched = false;
  for (const std::string_view suf : kStep4) {
    if (EndsWith(w, suf)) {
      const std::string_view stem = std::string_view{w}.substr(0U, w.size() - suf.size());
      if (MeasureM(stem) > 1) {
        w.resize(stem.size());
      }
      step4_matched = true;
      break;
    }
  }
  if (!step4_matched && EndsWith(w, "ion") && w.size() >= 4U) {
    const std::string_view stem = std::string_view{w}.substr(0U, w.size() - 3U);
    if ((stem.back() == 's' || stem.back() == 't') && MeasureM(stem) > 1) {
      w.resize(stem.size());
    }
  }

  // Step 5a
  if (EndsWith(w, "e")) {
    const std::string_view stem = std::string_view{w}.substr(0U, w.size() - 1U);
    const int m = MeasureM(stem);
    if (m > 1 || (m == 1 && !EndsCvc(stem))) {
      w.pop_back();
    }
  }

  // Step 5b
  if (MeasureM(w) > 1 && EndsDoubleConsonant(w) && w.back() == 'l') {
    w.pop_back();
  }
  return w;
}

std::vector<Fts5Token> TokenizeFts5Text(const Fts5TokenizerConfig& config, std::string_view text) {
  std::vector<Fts5Token> tokens;
  std::uint32_t next_pos = 0U;

  if (config.base == Fts5BaseTokenizerKind::Ascii) {
    std::size_t i = 0U;
    while (i < text.size()) {
      while (i < text.size() && !IsAsciiTokenChar(config, static_cast<unsigned char>(text[i]))) {
        ++i;
      }
      if (i >= text.size()) {
        break;
      }
      const std::size_t start = i;
      std::string folded;
      while (i < text.size() && IsAsciiTokenChar(config, static_cast<unsigned char>(text[i]))) {
        folded.push_back(AsciiLower(text[i]));
        ++i;
      }
      if (config.use_porter) {
        folded = PorterStem(folded);
      }
      if (!folded.empty()) {
        tokens.push_back(Fts5Token{
            .term = std::move(folded),
            .byte_start = start,
            .byte_end = i,
            .position = next_pos++,
        });
      }
    }
    return tokens;
  }

  // unicode61 tokenizer
  std::size_t i = 0U;
  while (i < text.size()) {
    const DecodedCodePoint d = DecodeUtf8(text, i);
    if (!IsUnicode61TokenChar(config, d.cp)) {
      i += d.bytes;
      continue;
    }
    const std::size_t start = i;
    std::string folded;
    while (i < text.size()) {
      const DecodedCodePoint cur = DecodeUtf8(text, i);
      if (!IsUnicode61TokenChar(config, cur.cp)) {
        break;
      }
      if (config.remove_diacritics != 0 && IsCombiningDiacritic(cur.cp)) {
        i += cur.bytes;
        continue;
      }
      const std::uint32_t out_cp = FoldUnicodeCodePoint(cur.cp, config.remove_diacritics != 0);
      AppendUtf8(folded, out_cp);
      i += cur.bytes;
    }
    if (config.use_porter) {
      folded = PorterStem(folded);
    }
    if (!folded.empty()) {
      tokens.push_back(Fts5Token{
          .term = std::move(folded),
          .byte_start = start,
          .byte_end = i,
          .position = next_pos++,
      });
    }
  }
  return tokens;
}

}  // namespace modern_sqlite::fts5_detail
