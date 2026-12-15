#ifndef MODERN_SQLITE_SRC_RUNTIME_LIKE_MATCH_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_LIKE_MATCH_HPP_

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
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

struct CompiledLikePattern {
  enum class Kind : std::uint8_t {
    Uncompiled = 0,
    MatchAll,
    Exact,
    Prefix,
    Contains,
    Fallback,
  };

  std::array<char, 64> raw_pat{};
  std::array<std::uint8_t, 64> lit_lower{};
  std::uint64_t wildcard_mask = 0U;
  std::uint8_t raw_len = 0U;
  std::uint8_t lit_len = 0U;
  bool first_is_alpha = false;
  Kind kind = Kind::Uncompiled;

  [[nodiscard]] bool MatchesCacheKey(std::string_view raw) const noexcept {
    if (kind == Kind::Uncompiled || raw_len > raw_pat.size() || raw.size() != raw_len) {
      return false;
    }
    if (raw_len == 0U) {
      return true;
    }
    if (raw_len <= 16U) [[likely]] {
      const char* const p = raw.data();
      const char* const q = raw_pat.data();
      if (p[0] != q[0] || p[raw_len - 1U] != q[raw_len - 1U]) {
        return false;
      }
      for (std::size_t i = 1U; i + 1U < raw_len; ++i) {
        if (p[i] != q[i]) {
          return false;
        }
      }
      return true;
    }
    return std::memcmp(raw.data(), raw_pat.data(), raw_len) == 0;
  }
};

[[nodiscard]] inline CompiledLikePattern CompileLikePattern(std::string_view raw) noexcept {
  CompiledLikePattern out{};
  if (raw.size() > out.raw_pat.size()) {
    out.raw_len = 255U;
    out.kind = CompiledLikePattern::Kind::Fallback;
    return out;
  }
  out.raw_len = static_cast<std::uint8_t>(raw.size());
  if (!raw.empty()) {
    std::memcpy(out.raw_pat.data(), raw.data(), raw.size());
  }
  const std::string_view pat = TruncateAtNulFast(raw);
  if (pat.empty()) {
    out.lit_len = 0U;
    out.kind = CompiledLikePattern::Kind::Exact;
    return out;
  }
  bool all_pct = true;
  for (const char ch : pat) {
    if (ch != '%') {
      all_pct = false;
      break;
    }
  }
  if (all_pct) {
    out.kind = CompiledLikePattern::Kind::MatchAll;
    return out;
  }
  if (pat.front() == '%' && pat.back() == '%') {
    std::size_t lo = 0U;
    while (lo < pat.size() && pat[lo] == '%') {
      ++lo;
    }
    std::size_t hi = pat.size();
    while (hi > lo && pat[hi - 1U] == '%') {
      --hi;
    }
    const std::size_t mlen = hi - lo;
    if (mlen > 0U && mlen <= out.lit_lower.size()) {
      bool ok = true;
      for (std::size_t i = 0U; i < mlen; ++i) {
        const auto ch = static_cast<std::uint8_t>(static_cast<unsigned char>(pat[lo + i]));
        if (ch >= 0x80U || ch == '%' || ch == '_') {
          ok = false;
          break;
        }
        out.lit_lower[i] = kAsciiLowerTable[ch];
      }
      if (ok) {
        out.lit_len = static_cast<std::uint8_t>(mlen);
        const std::uint8_t f0 = out.lit_lower[0];
        out.first_is_alpha = (f0 >= 'a' && f0 <= 'z');
        out.kind = CompiledLikePattern::Kind::Contains;
        return out;
      }
    }
  }
  if (pat.back() == '%') {
    std::size_t plen = pat.size() - 1U;
    while (plen > 0U && pat[plen - 1U] == '%') {
      --plen;
    }
    if (plen <= out.lit_lower.size()) {
      bool all_ascii = true;
      std::uint64_t wmask = 0U;
      for (std::size_t i = 0U; i < plen; ++i) {
        const auto ch = static_cast<std::uint8_t>(static_cast<unsigned char>(pat[i]));
        if (ch >= 0x80U || ch == '%') {
          all_ascii = false;
          break;
        }
        if (ch == '_') {
          wmask |= (std::uint64_t{1U} << i);
        } else {
          out.lit_lower[i] = kAsciiLowerTable[ch];
        }
      }
      if (all_ascii) {
        out.lit_len = static_cast<std::uint8_t>(plen);
        out.wildcard_mask = wmask;
        out.kind = CompiledLikePattern::Kind::Prefix;
        return out;
      }
    }
  }
  if (pat.size() <= out.lit_lower.size()) {
    bool exact_ascii = true;
    for (std::size_t i = 0U; i < pat.size(); ++i) {
      const auto ch = static_cast<std::uint8_t>(static_cast<unsigned char>(pat[i]));
      if (ch >= 0x80U || ch == '%' || ch == '_') {
        exact_ascii = false;
        break;
      }
      out.lit_lower[i] = kAsciiLowerTable[ch];
    }
    if (exact_ascii) {
      out.lit_len = static_cast<std::uint8_t>(pat.size());
      out.kind = CompiledLikePattern::Kind::Exact;
      return out;
    }
  }
  out.kind = CompiledLikePattern::Kind::Fallback;
  return out;
}

[[nodiscard]] inline bool EvalCompiledLike(const CompiledLikePattern& cp,
                                           std::string_view full_raw_pat,
                                           std::string_view raw_target) noexcept {
  switch (cp.kind) {
    case CompiledLikePattern::Kind::MatchAll:
      return true;
    case CompiledLikePattern::Kind::Exact: {
      const std::string_view txt = TruncateAtNulFast(raw_target);
      const std::size_t n = cp.lit_len;
      if (txt.size() != n) {
        return false;
      }
      const auto* const data = reinterpret_cast<const std::uint8_t*>(txt.data());
      for (std::size_t i = 0U; i < n; ++i) {
        if (kAsciiLowerTable[data[i]] != cp.lit_lower[i]) {
          return false;
        }
      }
      return true;
    }
    case CompiledLikePattern::Kind::Prefix: {
      const std::size_t plen = cp.lit_len;
      if (raw_target.size() < plen) {
        return false;
      }
      const auto* const data = reinterpret_cast<const std::uint8_t*>(raw_target.data());
      if (cp.wildcard_mask == 0U) {
        if (kAsciiLowerTable[data[plen - 1U]] != cp.lit_lower[plen - 1U]) {
          return false;
        }
        for (std::size_t i = 0U; i + 1U < plen; ++i) {
          if (kAsciiLowerTable[data[i]] != cp.lit_lower[i]) {
            return false;
          }
        }
        return true;
      }
      for (std::size_t i = 0U; i < plen; ++i) {
        const std::uint8_t c = data[i];
        if (((cp.wildcard_mask >> i) & 1U) != 0U) {
          if (c == 0U) {
            return false;
          }
          if (c >= 0x80U) [[unlikely]] {
            return MatchLikeUtf8(TruncateAtNulFast(full_raw_pat), TruncateAtNulFast(raw_target));
          }
        } else if (kAsciiLowerTable[c] != cp.lit_lower[i]) {
          return false;
        }
      }
      return true;
    }
    case CompiledLikePattern::Kind::Contains: {
      const std::size_t n = cp.lit_len;
      if (raw_target.size() < n) {
        return false;
      }
      const auto* const data = reinterpret_cast<const std::uint8_t*>(raw_target.data());
      const std::uint8_t f0 = cp.lit_lower[0];
      const auto match_tail = [n, &cp](const std::uint8_t* p) noexcept -> bool {
        for (std::size_t j = 1U; j < n; ++j) {
          if (kAsciiLowerTable[p[j]] != cp.lit_lower[j]) {
            return false;
          }
        }
        return true;
      };
      if (!cp.first_is_alpha) {
        const std::size_t limit = raw_target.size() - n;
        const char* cur = raw_target.data();
        const char* const stop = raw_target.data() + limit + 1U;
        while (cur < stop) {
          const void* hit =
              std::memchr(cur, static_cast<int>(f0), static_cast<std::size_t>(stop - cur));
          if (hit == nullptr) {
            return false;
          }
          const auto* const hp = static_cast<const std::uint8_t*>(hit);
          if (match_tail(hp)) {
            const auto pos =
                static_cast<std::size_t>(static_cast<const char*>(hit) - raw_target.data());
            return pos == 0U || std::memchr(raw_target.data(), 0, pos) == nullptr;
          }
          cur = static_cast<const char*>(hit) + 1;
        }
        return false;
      }
      std::size_t limit = raw_target.size() - n;
      std::size_t i = 0U;
      if constexpr (std::endian::native == std::endian::little) {
        constexpr std::uint64_t kCaseMask = 0x2020202020202020ULL;
        constexpr std::uint64_t kOnes = 0x0101010101010101ULL;
        constexpr std::uint64_t kHigh = 0x8080808080808080ULL;
        const std::uint64_t f0_mask = static_cast<std::uint64_t>(f0) * kOnes;
        const std::size_t scan_end = limit + 1U;
        for (; i + 8U <= scan_end; i += 8U) {
          std::uint64_t word = 0U;
          std::memcpy(&word, data + i, 8U);
          const std::uint64_t has_nul = (word - kOnes) & ~word & kHigh;
          const std::uint64_t x = (word | kCaseMask) ^ f0_mask;
          std::uint64_t has_f0 = (x - kOnes) & ~x & kHigh;
          if ((has_nul | has_f0) != 0U) {
            if (has_nul != 0U) {
              const std::string_view txt = TruncateAtNulFast(raw_target);
              if (txt.size() < n) {
                return false;
              }
              limit = txt.size() - n;
              break;
            }
            while (has_f0 != 0U) {
              const std::size_t b = static_cast<std::size_t>(std::countr_zero(has_f0)) >> 3U;
              has_f0 &= (has_f0 - 1U);
              if ((data[i + b] | 0x20U) == f0 && match_tail(data + i + b)) {
                return true;
              }
            }
          }
        }
      }
      for (; i <= limit; ++i) {
        const std::uint8_t c = data[i];
        if (c == 0U) {
          return false;
        }
        if ((c | 0x20U) == f0 && match_tail(data + i)) {
          return true;
        }
      }
      return false;
    }
    case CompiledLikePattern::Kind::Uncompiled:
    case CompiledLikePattern::Kind::Fallback:
      break;
  }
  return MatchLikeUtf8(TruncateAtNulFast(full_raw_pat), TruncateAtNulFast(raw_target));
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
