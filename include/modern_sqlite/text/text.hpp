#ifndef MODERN_SQLITE_TEXT_TEXT_HPP_
#define MODERN_SQLITE_TEXT_TEXT_HPP_

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "modern_sqlite/base/bytes.hpp"

namespace modern_sqlite {

enum class SourceSpanError {
  ReversedBounds,
  OffsetOverflow,
  OutOfRange,
};

class SourceSpan {
 public:
  constexpr SourceSpan() noexcept = default;

  [[nodiscard]] static constexpr std::expected<SourceSpan, SourceSpanError> FromBounds(
      ByteOffset begin, ByteOffset end) noexcept {
    if (end < begin) {
      return std::unexpected(SourceSpanError::ReversedBounds);
    }
    return SourceSpan{begin, end};
  }

  [[nodiscard]] static constexpr std::expected<SourceSpan, SourceSpanError> FromOffsetAndLength(
      ByteOffset offset, ByteCount length) noexcept {
    if (length.value() > std::numeric_limits<std::size_t>::max() - offset.value()) {
      return std::unexpected(SourceSpanError::OffsetOverflow);
    }
    return SourceSpan{offset, ByteOffset{offset.value() + length.value()}};
  }

  [[nodiscard]] constexpr ByteOffset begin() const noexcept { return begin_; }
  [[nodiscard]] constexpr ByteOffset end() const noexcept { return end_; }
  [[nodiscard]] constexpr ByteCount length() const noexcept {
    return ByteCount{end_.value() - begin_.value()};
  }
  [[nodiscard]] constexpr bool empty() const noexcept { return begin_ == end_; }

  constexpr auto operator<=>(const SourceSpan&) const noexcept = default;

 private:
  constexpr SourceSpan(ByteOffset begin, ByteOffset end) noexcept : begin_(begin), end_(end) {}

  ByteOffset begin_;
  ByteOffset end_;
};

class Utf8View {
 public:
  constexpr Utf8View() noexcept = default;
  constexpr explicit Utf8View(std::string_view bytes) noexcept : bytes_(bytes) {}

  [[nodiscard]] constexpr const char* data() const noexcept { return bytes_.data(); }
  [[nodiscard]] constexpr std::size_t size_bytes() const noexcept { return bytes_.size(); }
  [[nodiscard]] constexpr bool empty() const noexcept { return bytes_.empty(); }
  [[nodiscard]] constexpr std::string_view bytes() const noexcept { return bytes_; }

  constexpr auto operator<=>(const Utf8View&) const noexcept = default;

 private:
  std::string_view bytes_;
};

[[nodiscard]] inline std::expected<Utf8View, SourceSpanError> Slice(Utf8View value,
                                                                    SourceSpan span) noexcept {
  if (span.end().value() > value.size_bytes()) {
    return std::unexpected(SourceSpanError::OutOfRange);
  }
  if (value.empty()) {
    return Utf8View{};
  }
  return Utf8View{std::string_view{value.data() + span.begin().value(), span.length().value()}};
}

enum class Utf8ErrorKind {
  EndOfInput,
  OffsetOutOfRange,
  UnexpectedContinuationByte,
  InvalidContinuationByte,
  TruncatedSequence,
  OverlongEncoding,
  SurrogateCodePoint,
  CodePointOutOfRange,
};

struct Utf8Error {
  Utf8ErrorKind kind;
  ByteOffset offset;

  constexpr auto operator<=>(const Utf8Error&) const noexcept = default;
};

struct DecodedUtf8 {
  char32_t code_point;
  ByteCount byte_count;

  constexpr auto operator<=>(const DecodedUtf8&) const noexcept = default;
};

using Utf8DecodeResult = std::expected<DecodedUtf8, Utf8Error>;
using Utf8ValidationResult = std::expected<void, Utf8Error>;
using Utf8CountResult = std::expected<std::size_t, Utf8Error>;

[[nodiscard]] Utf8DecodeResult DecodeUtf8(Utf8View value, ByteOffset offset) noexcept;
[[nodiscard]] Utf8ValidationResult ValidateUtf8(Utf8View value) noexcept;
[[nodiscard]] Utf8CountResult CountUtf8CodePoints(Utf8View value) noexcept;

enum class Utf16ByteOrder : std::uint8_t {
  Native,
  LittleEndian,
  BigEndian,
};

// Encodes UTF-8 bytes into 2-byte aligned, NUL-terminated UTF-16 code units with the requested
// byte order. Malformed UTF-8 bytes are replaced with U+FFFD.
[[nodiscard]] std::u16string Utf8ToUtf16(std::string_view utf8,
                                         Utf16ByteOrder order = Utf16ByteOrder::Native);

// Decodes raw UTF-16 bytes into UTF-8. An odd trailing byte is ignored per SQLite semantics.
// Leading BOM code units (0xFEFF / 0xFFFE) are stripped and honor BOM byte order when present.
// Unpaired surrogates are replaced with U+FFFD.
// If `out_bom_bytes` is non-null, receives the number of leading BOM bytes skipped (0 or 2).
[[nodiscard]] std::string Utf16ToUtf8(std::span<const std::byte> utf16_bytes,
                                      Utf16ByteOrder order = Utf16ByteOrder::Native,
                                      std::size_t* out_bom_bytes = nullptr);

// Returns the number of raw UTF-16 bytes (excluding any leading BOM) that correspond to a UTF-8
// prefix of `utf8_prefix_bytes` bytes produced by Utf16ToUtf8.
[[nodiscard]] std::size_t Utf16BytesForUtf8Prefix(std::string_view utf8,
                                                  std::size_t utf8_prefix_bytes) noexcept;

namespace text_detail {

inline constexpr std::uint8_t kSpace = 0x01;
inline constexpr std::uint8_t kAlpha = 0x02;
inline constexpr std::uint8_t kDigit = 0x04;
inline constexpr std::uint8_t kHexDigit = 0x08;
inline constexpr std::uint8_t kLowercase = 0x20;
inline constexpr std::uint8_t kIdentifierExtra = 0x40;
inline constexpr std::uint8_t kQuote = 0x80;

[[nodiscard]] consteval std::array<std::uint8_t, 256> BuildSqliteCharacterClasses() {
  std::array<std::uint8_t, 256> classes{};
  for (std::size_t value = 0; value < classes.size(); ++value) {
    const auto byte = static_cast<std::uint8_t>(value);
    std::uint8_t flags = 0;

    if (byte == static_cast<std::uint8_t>(' ') ||
        (byte >= static_cast<std::uint8_t>('\t') && byte <= static_cast<std::uint8_t>('\r'))) {
      flags |= kSpace;
    }
    if ((byte >= static_cast<std::uint8_t>('A') && byte <= static_cast<std::uint8_t>('Z')) ||
        (byte >= static_cast<std::uint8_t>('a') && byte <= static_cast<std::uint8_t>('z'))) {
      flags |= kAlpha;
    }
    if (byte >= static_cast<std::uint8_t>('0') && byte <= static_cast<std::uint8_t>('9')) {
      flags |= kDigit | kHexDigit;
    }
    if ((byte >= static_cast<std::uint8_t>('A') && byte <= static_cast<std::uint8_t>('F')) ||
        (byte >= static_cast<std::uint8_t>('a') && byte <= static_cast<std::uint8_t>('f'))) {
      flags |= kHexDigit;
    }
    if (byte >= static_cast<std::uint8_t>('a') && byte <= static_cast<std::uint8_t>('z')) {
      flags |= kLowercase;
    }
    if (byte == static_cast<std::uint8_t>('_') || byte == static_cast<std::uint8_t>('$') ||
        byte >= 0x80U) {
      flags |= kIdentifierExtra;
    }
    if (byte == static_cast<std::uint8_t>('"') || byte == static_cast<std::uint8_t>('\'') ||
        byte == static_cast<std::uint8_t>('[') || byte == static_cast<std::uint8_t>('`')) {
      flags |= kQuote;
    }

    classes[value] = flags;
  }
  return classes;
}

inline constexpr auto kSqliteCharacterClasses = BuildSqliteCharacterClasses();

[[nodiscard]] constexpr bool HasClass(std::uint8_t value, std::uint8_t mask) noexcept {
  return (kSqliteCharacterClasses[value] & mask) != 0U;
}

}  // namespace text_detail

[[nodiscard]] constexpr bool IsSqliteSpace(std::uint8_t value) noexcept {
  return text_detail::HasClass(value, text_detail::kSpace);
}

[[nodiscard]] constexpr bool IsSqliteAlpha(std::uint8_t value) noexcept {
  return text_detail::HasClass(value, text_detail::kAlpha);
}

[[nodiscard]] constexpr bool IsSqliteDigit(std::uint8_t value) noexcept {
  return text_detail::HasClass(value, text_detail::kDigit);
}

[[nodiscard]] constexpr bool IsSqliteAlnum(std::uint8_t value) noexcept {
  return text_detail::HasClass(
      value, static_cast<std::uint8_t>(text_detail::kAlpha | text_detail::kDigit));
}

[[nodiscard]] constexpr bool IsSqliteHexDigit(std::uint8_t value) noexcept {
  return text_detail::HasClass(value, text_detail::kHexDigit);
}

[[nodiscard]] constexpr bool IsSqliteIdentifierByte(std::uint8_t value) noexcept {
  return text_detail::HasClass(value,
                               static_cast<std::uint8_t>(text_detail::kAlpha | text_detail::kDigit |
                                                         text_detail::kIdentifierExtra));
}

[[nodiscard]] constexpr bool IsSqliteQuote(std::uint8_t value) noexcept {
  return text_detail::HasClass(value, text_detail::kQuote);
}

[[nodiscard]] constexpr std::uint8_t SqliteToLower(std::uint8_t value) noexcept {
  if (static_cast<std::uint8_t>(value - static_cast<std::uint8_t>('A')) <=
      static_cast<std::uint8_t>('Z' - 'A')) {
    return static_cast<std::uint8_t>(value | static_cast<std::uint8_t>(0x20U));
  }
  return value;
}

[[nodiscard]] constexpr std::uint8_t SqliteToUpper(std::uint8_t value) noexcept {
  if (text_detail::HasClass(value, text_detail::kLowercase)) {
    return static_cast<std::uint8_t>(value - static_cast<std::uint8_t>('a' - 'A'));
  }
  return value;
}

[[nodiscard]] constexpr bool IsAsciiSpace(char value) noexcept {
  return IsSqliteSpace(static_cast<std::uint8_t>(static_cast<unsigned char>(value)));
}

[[nodiscard]] constexpr bool IsAsciiAlpha(char value) noexcept {
  return IsSqliteAlpha(static_cast<std::uint8_t>(static_cast<unsigned char>(value)));
}

[[nodiscard]] constexpr bool IsAsciiDigit(char value) noexcept {
  return IsSqliteDigit(static_cast<std::uint8_t>(static_cast<unsigned char>(value)));
}

[[nodiscard]] constexpr bool IsAsciiAlnum(char value) noexcept {
  return IsSqliteAlnum(static_cast<std::uint8_t>(static_cast<unsigned char>(value)));
}

[[nodiscard]] constexpr bool IsAsciiHexDigit(char value) noexcept {
  return IsSqliteHexDigit(static_cast<std::uint8_t>(static_cast<unsigned char>(value)));
}

[[nodiscard]] constexpr char ToLowerAscii(char value) noexcept {
  return static_cast<char>(
      SqliteToLower(static_cast<std::uint8_t>(static_cast<unsigned char>(value))));
}

[[nodiscard]] constexpr char ToUpperAscii(char value) noexcept {
  return static_cast<char>(
      SqliteToUpper(static_cast<std::uint8_t>(static_cast<unsigned char>(value))));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] constexpr bool EqualAsciiCaseInsensitive(std::string_view left,
                                                       std::string_view right) noexcept {
  const std::size_t n = left.size();
  if (n != right.size()) {
    return false;
  }
  const char* const lp = left.data();
  const char* const rp = right.data();
  for (std::size_t index = 0U; index < n; ++index) {
    const auto a = static_cast<std::uint8_t>(static_cast<unsigned char>(lp[index]));
    const auto b = static_cast<std::uint8_t>(static_cast<unsigned char>(rp[index]));
    if (a != b) [[unlikely]] {
      if (static_cast<std::uint8_t>(a ^ b) != 0x20U ||
          static_cast<std::uint8_t>((a | 0x20U) - static_cast<std::uint8_t>('a')) >
              static_cast<std::uint8_t>('z' - 'a')) {
        return false;
      }
    }
  }
  return true;
}

[[nodiscard]] constexpr std::optional<std::uint8_t> TryAsciiHexDigitValue(char value) noexcept {
  if (value >= '0' && value <= '9') {
    return static_cast<std::uint8_t>(value - '0');
  }
  if (value >= 'a' && value <= 'f') {
    return static_cast<std::uint8_t>(10U + static_cast<unsigned>(value - 'a'));
  }
  if (value >= 'A' && value <= 'F') {
    return static_cast<std::uint8_t>(10U + static_cast<unsigned>(value - 'A'));
  }
  return std::nullopt;
}

[[nodiscard]] constexpr std::uint32_t AsciiHexDigitValue(char value) noexcept {
  const auto digit = TryAsciiHexDigitValue(value);
  return digit.has_value() ? static_cast<std::uint32_t>(*digit) : 0U;
}

[[nodiscard]] inline std::string StripNumericUnderscores(std::string_view token) {
  std::string stripped;
  stripped.reserve(token.size());
  for (const char byte : token) {
    if (byte != '_') {
      stripped.push_back(byte);
    }
  }
  return stripped;
}

// SQLite permissive UTF-8 character iteration (continuation-skipping, NUL-terminating for
// length()/substr()/instr() parity across runtime scalar functions and VM FastOp kernels).
[[nodiscard]] inline std::size_t AdvanceSqliteUtf8Char(std::string_view text,
                                                       std::size_t offset) noexcept {
  if (offset >= text.size()) {
    return text.size();
  }
  const auto first = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
  ++offset;
  if (first >= 0x80U) {
    while (offset < text.size()) {
      const auto cont = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
      if ((cont & 0xc0U) != 0x80U) {
        break;
      }
      ++offset;
    }
  }
  return offset;
}

[[nodiscard]] inline std::size_t CountSqliteUtf8Chars(std::string_view text) noexcept {
  std::size_t offset = 0;
  std::size_t count = 0;
  while (offset < text.size()) {
    if (text[offset] == '\0') {
      break;
    }
    offset = AdvanceSqliteUtf8Char(text, offset);
    ++count;
  }
  return count;
}

[[nodiscard]] inline std::string_view SliceSqliteSubstrPositive(
    std::string_view raw, std::int64_t start, std::optional<std::int64_t> length) noexcept {
  const auto skip = static_cast<std::uint64_t>(start - 1);
  const std::size_t n = raw.size();
  if (skip >= n) {
    return {};
  }
  const char* const p = raw.data();
  std::size_t offset = 0;
  for (std::uint64_t i = 0; i < skip; ++i) {
    if (offset >= n || p[offset] == '\0') {
      return {};
    }
    const auto first = static_cast<std::uint8_t>(static_cast<unsigned char>(p[offset]));
    ++offset;
    if (first >= 0x80U) [[unlikely]] {
      while (offset < n &&
             (static_cast<std::uint8_t>(static_cast<unsigned char>(p[offset])) & 0xc0U) == 0x80U) {
        ++offset;
      }
    }
  }
  if (offset >= n || p[offset] == '\0') {
    return {};
  }
  const std::size_t begin_byte = offset;
  if (!length.has_value()) {
    const void* const nul = std::memchr(p + begin_byte, '\0', n - begin_byte);
    const std::size_t end_byte =
        nul != nullptr ? static_cast<std::size_t>(static_cast<const char*>(nul) - p) : n;
    return std::string_view{p + begin_byte, end_byte - begin_byte};
  }
  const auto take = static_cast<std::uint64_t>(*length);
  for (std::uint64_t i = 0; i < take && offset < n && p[offset] != '\0'; ++i) {
    const auto first = static_cast<std::uint8_t>(static_cast<unsigned char>(p[offset]));
    ++offset;
    if (first >= 0x80U) [[unlikely]] {
      while (offset < n &&
             (static_cast<std::uint8_t>(static_cast<unsigned char>(p[offset])) & 0xc0U) == 0x80U) {
        ++offset;
      }
    }
  }
  return std::string_view{p + begin_byte, offset - begin_byte};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] inline std::int64_t FindSqliteInstrText(std::string_view haystack,
                                                      std::string_view needle) noexcept {
  if (needle.empty()) {
    return 1;
  }
  std::int64_t char_index = 1;
  std::size_t offset = 0;
  while (offset < haystack.size()) {
    const std::size_t found = haystack.find(needle, offset);
    if (found == std::string_view::npos) {
      return 0;
    }
    while (offset < found) {
      offset = AdvanceSqliteUtf8Char(haystack, offset);
      ++char_index;
    }
    if (offset == found) {
      return char_index;
    }
  }
  return 0;
}

inline void AppendUtf8CodePoint(std::string& out, std::uint32_t code_point) {
  if (code_point <= 0x7FU) {
    out.push_back(static_cast<char>(code_point));
  } else if (code_point <= 0x7FFU) {
    out.push_back(static_cast<char>(0xC0U | (code_point >> 6U)));
    out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
  } else if (code_point <= 0xFFFFU) {
    out.push_back(static_cast<char>(0xE0U | (code_point >> 12U)));
    out.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
  } else if (code_point <= 0x10FFFFU) {
    out.push_back(static_cast<char>(0xF0U | (code_point >> 18U)));
    out.push_back(static_cast<char>(0x80U | ((code_point >> 12U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
  } else {
    out.append("\xEF\xBF\xBD");
  }
}

[[nodiscard]] constexpr std::string_view TrimAsciiSpace(std::string_view value) noexcept {
  while (!value.empty() && IsAsciiSpace(value.front())) {
    value.remove_prefix(1U);
  }
  while (!value.empty() && IsAsciiSpace(value.back())) {
    value.remove_suffix(1U);
  }
  return value;
}

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_TEXT_TEXT_HPP_
