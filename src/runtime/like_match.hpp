#ifndef MODERN_SQLITE_SRC_RUNTIME_LIKE_MATCH_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_LIKE_MATCH_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

namespace modern_sqlite::runtime_detail {

inline constexpr std::array<std::uint8_t, 256> kAsciiLowerTable = []() constexpr {
  std::array<std::uint8_t, 256> table{};
  for (std::size_t i = 0U; i < 256U; ++i) {
    table[i] = (i >= 'A' && i <= 'Z') ? static_cast<std::uint8_t>(i + ('a' - 'A'))
                                      : static_cast<std::uint8_t>(i);
  }
  return table;
}();

[[nodiscard]] inline std::string_view TruncateAtNulFast(std::string_view text) noexcept {
  const std::size_t nul = text.find('\0');
  return nul == std::string_view::npos ? text : text.substr(0U, nul);
}

[[nodiscard]] inline std::uint32_t FoldAsciiCp(std::uint32_t cp) noexcept {
  return (cp >= 'A' && cp <= 'Z') ? (cp + ('a' - 'A')) : cp;
}

// Decodes one UTF-8 codepoint at `offset` and advances `offset`.
// Invalid UTF-8 bytes map to `0x110000U + raw_byte` (matching DecodeUtf8Codepoints).
[[nodiscard]] inline std::uint32_t NextPatternCodepoint(std::string_view text,
                                                        std::size_t& offset) noexcept {
  const auto b0 = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
  if (b0 < 0x80U) [[likely]] {
    ++offset;
    return b0;
  }
  std::uint32_t cp = 0U;
  std::size_t len = 1U;
  std::uint32_t min_cp = 0U;
  if ((b0 & 0xE0U) == 0xC0U) {
    cp = b0 & 0x1FU;
    len = 2U;
    min_cp = 0x80U;
  } else if ((b0 & 0xF0U) == 0xE0U) {
    cp = b0 & 0x0FU;
    len = 3U;
    min_cp = 0x800U;
  } else if ((b0 & 0xF8U) == 0xF0U) {
    cp = b0 & 0x07U;
    len = 4U;
    min_cp = 0x10000U;
  } else {
    ++offset;
    return 0x110000U + b0;
  }
  if (offset + len > text.size()) {
    ++offset;
    return 0x110000U + b0;
  }
  for (std::size_t i = 1U; i < len; ++i) {
    const auto bx = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset + i]));
    if ((bx & 0xC0U) != 0x80U) {
      ++offset;
      return 0x110000U + b0;
    }
    cp = (cp << 6U) | (bx & 0x3FU);
  }
  if (cp < min_cp || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
    ++offset;
    return 0x110000U + b0;
  }
  offset += len;
  return cp;
}

[[nodiscard]] inline bool MatchLikeUtf8(
    std::string_view pattern, std::string_view text,
    std::optional<std::uint32_t> escape = std::nullopt) noexcept {
  constexpr std::size_t kNoStar = std::numeric_limits<std::size_t>::max();
  std::size_t pi = 0U;
  std::size_t ti = 0U;

  // Fast ASCII literal-prefix scan (handles 'prefix%' and exact ASCII literals in ~4ns).
  if (!escape.has_value()) [[likely]] {
    const char* const pdata = pattern.data();
    const char* const tdata = text.data();
    const std::size_t plen = pattern.size();
    const std::size_t tlen = text.size();
    while (pi < plen) {
      const auto pc = static_cast<std::uint8_t>(static_cast<unsigned char>(pdata[pi]));
      if (pc == '%') {
        std::size_t after = pi + 1U;
        while (after < plen && pdata[after] == '%') {
          ++after;
        }
        if (after == plen) [[likely]] {
          return true;
        }
        break;
      }
      if (pc == '_') {
        if (ti >= tlen) {
          return false;
        }
        if (static_cast<std::uint8_t>(static_cast<unsigned char>(tdata[ti])) >= 0x80U) {
          break;
        }
        ++pi;
        ++ti;
        continue;
      }
      if (pc >= 0x80U) {
        break;
      }
      if (ti >= tlen) {
        return false;
      }
      const auto tc = static_cast<std::uint8_t>(static_cast<unsigned char>(tdata[ti]));
      if (kAsciiLowerTable[pc] != kAsciiLowerTable[tc]) {
        return false;
      }
      ++pi;
      ++ti;
    }
    if (pi == plen) {
      return ti == tlen;
    }
  }

  std::size_t star_pi = kNoStar;
  std::size_t star_ti = 0U;
  while (ti < text.size()) {
    if (pi < pattern.size()) {
      std::size_t next_pi = pi;
      const std::uint32_t pc = NextPatternCodepoint(pattern, next_pi);
      if (escape.has_value() && pc == *escape) {
        if (next_pi < pattern.size()) {
          std::size_t escaped_end = next_pi;
          const std::uint32_t escaped_cp = NextPatternCodepoint(pattern, escaped_end);
          std::size_t next_ti = ti;
          const std::uint32_t tc = NextPatternCodepoint(text, next_ti);
          if (FoldAsciiCp(escaped_cp) == FoldAsciiCp(tc)) {
            pi = escaped_end;
            ti = next_ti;
            continue;
          }
        }
      } else if (pc == '%') {
        star_pi = next_pi;
        star_ti = ti;
        pi = next_pi;
        continue;
      } else if (pc == '_') {
        pi = next_pi;
        (void)NextPatternCodepoint(text, ti);
        continue;
      } else {
        std::size_t next_ti = ti;
        const std::uint32_t tc = NextPatternCodepoint(text, next_ti);
        if (FoldAsciiCp(pc) == FoldAsciiCp(tc)) {
          pi = next_pi;
          ti = next_ti;
          continue;
        }
      }
    }
    if (star_pi != kNoStar) {
      pi = star_pi;
      (void)NextPatternCodepoint(text, star_ti);
      ti = star_ti;
      continue;
    }
    return false;
  }

  while (pi < pattern.size()) {
    std::size_t next_pi = pi;
    const std::uint32_t pc = NextPatternCodepoint(pattern, next_pi);
    if ((escape.has_value() && pc == *escape) || pc != '%') {
      break;
    }
    pi = next_pi;
  }
  return pi == pattern.size();
}

[[nodiscard]] inline bool MatchGlobClassUtf8(std::string_view pattern, std::size_t& pi,
                                             std::uint32_t ch) noexcept {
  std::size_t index = pi;
  if (index >= pattern.size()) {
    return false;
  }
  bool invert = false;
  if (pattern[index] == '^') {
    invert = true;
    ++index;
  }
  bool matched = false;
  std::uint32_t prev = 0U;
  bool has_prev = false;
  bool first = true;
  while (index < pattern.size()) {
    const std::uint32_t current = NextPatternCodepoint(pattern, index);
    if (current == ']' && !first) {
      pi = index;
      return invert ? !matched : matched;
    }
    if (current == '-' && has_prev && index < pattern.size() && pattern[index] != ']') {
      const std::uint32_t end = NextPatternCodepoint(pattern, index);
      if (ch >= prev && ch <= end) {
        matched = true;
      }
      has_prev = false;
    } else {
      if (ch == current) {
        matched = true;
      }
      if (first && current == ']') {
        has_prev = false;
      } else {
        prev = current;
        has_prev = true;
      }
    }
    first = false;
  }
  return false;
}

[[nodiscard]] inline bool MatchGlobUtf8(std::string_view pattern, std::string_view text) noexcept {
  constexpr std::size_t kNoStar = std::numeric_limits<std::size_t>::max();
  std::size_t pi = 0U;
  std::size_t ti = 0U;
  std::size_t star_pi = kNoStar;
  std::size_t star_ti = 0U;

  while (ti < text.size()) {
    if (pi < pattern.size()) {
      std::size_t next_pi = pi;
      const std::uint32_t pc = NextPatternCodepoint(pattern, next_pi);
      if (pc == '*') {
        star_pi = next_pi;
        star_ti = ti;
        pi = next_pi;
        continue;
      }
      if (pc == '?') {
        pi = next_pi;
        (void)NextPatternCodepoint(text, ti);
        continue;
      }
      if (pc == '[') {
        std::size_t class_pi = next_pi;
        std::size_t next_ti = ti;
        const std::uint32_t tc = NextPatternCodepoint(text, next_ti);
        if (MatchGlobClassUtf8(pattern, class_pi, tc)) {
          pi = class_pi;
          ti = next_ti;
          continue;
        }
      } else {
        std::size_t next_ti = ti;
        const std::uint32_t tc = NextPatternCodepoint(text, next_ti);
        if (pc == tc) {
          pi = next_pi;
          ti = next_ti;
          continue;
        }
      }
    }
    if (star_pi != kNoStar) {
      pi = star_pi;
      (void)NextPatternCodepoint(text, star_ti);
      ti = star_ti;
      continue;
    }
    return false;
  }

  while (pi < pattern.size() && pattern[pi] == '*') {
    ++pi;
  }
  return pi == pattern.size();
}

}  // namespace modern_sqlite::runtime_detail

#endif  // MODERN_SQLITE_SRC_RUNTIME_LIKE_MATCH_HPP_
