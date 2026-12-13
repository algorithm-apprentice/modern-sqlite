#include "modern_sqlite/text/text.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace modern_sqlite {
namespace {

[[nodiscard]] std::uint8_t ByteAt(std::string_view value, std::size_t offset) noexcept {
  return static_cast<std::uint8_t>(static_cast<unsigned char>(value[offset]));
}

[[nodiscard]] std::unexpected<Utf8Error> Utf8Failure(Utf8ErrorKind kind,
                                                     std::size_t offset) noexcept {
  return std::unexpected(Utf8Error{.kind = kind, .offset = ByteOffset{offset}});
}

}  // namespace

Utf8DecodeResult DecodeUtf8(Utf8View value, ByteOffset offset) noexcept {
  const std::string_view bytes = value.bytes();
  if (offset.value() > bytes.size()) {
    return Utf8Failure(Utf8ErrorKind::OffsetOutOfRange, offset.value());
  }
  if (offset.value() == bytes.size()) {
    return Utf8Failure(Utf8ErrorKind::EndOfInput, offset.value());
  }

  const std::uint8_t first = ByteAt(bytes, offset.value());
  if (first < 0x80U) {
    return DecodedUtf8{
        .code_point = static_cast<char32_t>(first),
        .byte_count = ByteCount{1},
    };
  }
  if (first < 0xc0U) {
    return Utf8Failure(Utf8ErrorKind::UnexpectedContinuationByte, offset.value());
  }
  if (first < 0xc2U) {
    return Utf8Failure(Utf8ErrorKind::OverlongEncoding, offset.value());
  }
  if (first > 0xf4U) {
    return Utf8Failure(Utf8ErrorKind::CodePointOutOfRange, offset.value());
  }

  std::size_t width = 0;
  std::uint32_t code_point = 0;
  std::uint32_t minimum = 0;
  if (first <= 0xdfU) {
    width = 2;
    code_point = first & 0x1fU;
    minimum = 0x80U;
  } else if (first <= 0xefU) {
    width = 3;
    code_point = first & 0x0fU;
    minimum = 0x800U;
  } else {
    width = 4;
    code_point = first & 0x07U;
    minimum = 0x10000U;
  }

  const std::size_t remaining = bytes.size() - offset.value();
  for (std::size_t index = 1; index < width; ++index) {
    if (index >= remaining) {
      return Utf8Failure(Utf8ErrorKind::TruncatedSequence, bytes.size());
    }
    const std::size_t byte_offset = offset.value() + index;
    const std::uint8_t continuation = ByteAt(bytes, byte_offset);
    if ((continuation & 0xc0U) != 0x80U) {
      return Utf8Failure(Utf8ErrorKind::InvalidContinuationByte, byte_offset);
    }
    code_point = (code_point << 6U) | (continuation & 0x3fU);
  }

  if (code_point < minimum) {
    return Utf8Failure(Utf8ErrorKind::OverlongEncoding, offset.value());
  }
  if (code_point >= 0xd800U && code_point <= 0xdfffU) {
    return Utf8Failure(Utf8ErrorKind::SurrogateCodePoint, offset.value());
  }
  if (code_point > 0x10ffffU) {
    return Utf8Failure(Utf8ErrorKind::CodePointOutOfRange, offset.value());
  }

  return DecodedUtf8{
      .code_point = static_cast<char32_t>(code_point),
      .byte_count = ByteCount{width},
  };
}

Utf8ValidationResult ValidateUtf8(Utf8View value) noexcept {
  const std::string_view bytes = value.bytes();
  const std::size_t size = bytes.size();
  const char* const data = bytes.data();
  std::size_t offset = 0;
  while (offset < size) {
    while (offset + 8U <= size) {
      std::uint64_t chunk = 0;
      std::memcpy(&chunk, data + offset, sizeof(chunk));
      if ((chunk & 0x8080808080808080ULL) != 0ULL) {
        break;
      }
      offset += 8U;
    }
    while (offset < size &&
           static_cast<std::uint8_t>(static_cast<unsigned char>(data[offset])) < 0x80U) {
      ++offset;
    }
    if (offset >= size) {
      break;
    }
    const Utf8DecodeResult decoded = DecodeUtf8(value, ByteOffset{offset});
    if (!decoded.has_value()) {
      return std::unexpected(decoded.error());
    }
    offset += decoded->byte_count.value();
  }
  return {};
}

Utf8CountResult CountUtf8CodePoints(Utf8View value) noexcept {
  const std::string_view bytes = value.bytes();
  const std::size_t size = bytes.size();
  const char* const data = bytes.data();
  std::size_t offset = 0;
  std::size_t count = 0;
  while (offset < size) {
    while (offset + 8U <= size) {
      std::uint64_t chunk = 0;
      std::memcpy(&chunk, data + offset, sizeof(chunk));
      if ((chunk & 0x8080808080808080ULL) != 0ULL) {
        break;
      }
      offset += 8U;
      count += 8U;
    }
    while (offset < size &&
           static_cast<std::uint8_t>(static_cast<unsigned char>(data[offset])) < 0x80U) {
      ++offset;
      ++count;
    }
    if (offset >= size) {
      break;
    }
    const Utf8DecodeResult decoded = DecodeUtf8(value, ByteOffset{offset});
    if (!decoded.has_value()) {
      return std::unexpected(decoded.error());
    }
    offset += decoded->byte_count.value();
    ++count;
  }
  return count;
}

namespace {

[[nodiscard]] constexpr bool IsBigEndianOrder(Utf16ByteOrder order) noexcept {
  if (order == Utf16ByteOrder::LittleEndian) {
    return false;
  }
  if (order == Utf16ByteOrder::BigEndian) {
    return true;
  }
  return std::endian::native == std::endian::big;
}

[[nodiscard]] constexpr char16_t ToStoredCodeUnit(std::uint16_t unit, bool big_endian) noexcept {
  const bool native_big = (std::endian::native == std::endian::big);
  if (big_endian != native_big) {
    unit = std::byteswap(unit);
  }
  return static_cast<char16_t>(unit);
}

[[nodiscard]] constexpr std::uint16_t ReadCodeUnit(const std::byte* ptr, bool big_endian) noexcept {
  const auto b0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(ptr[0]));
  const auto b1 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(ptr[1]));
  return big_endian ? static_cast<std::uint16_t>((b0 << 8U) | b1)
                    : static_cast<std::uint16_t>(b0 | (b1 << 8U));
}

void AppendUtf8CodePoint(std::string& out, std::uint32_t cp) {
  if (cp <= 0x7FU) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFU) {
    out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else if (cp <= 0xFFFFU) {
    out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else {
    out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  }
}

}  // namespace

std::u16string Utf8ToUtf16(std::string_view utf8, Utf16ByteOrder order) {
  const bool big_endian = IsBigEndianOrder(order);
  std::u16string out;
  out.reserve(utf8.size());
  const Utf8View view{utf8};
  std::size_t offset = 0U;
  while (offset < utf8.size()) {
    const Utf8DecodeResult decoded = DecodeUtf8(view, ByteOffset{offset});
    if (!decoded.has_value()) {
      out.push_back(ToStoredCodeUnit(0xFFFDU, big_endian));
      ++offset;
      continue;
    }
    const auto cp = static_cast<std::uint32_t>(decoded->code_point);
    if (cp <= 0xFFFFU) {
      out.push_back(ToStoredCodeUnit(static_cast<std::uint16_t>(cp), big_endian));
    } else {
      const std::uint32_t adjusted = cp - 0x10000U;
      const auto high = static_cast<std::uint16_t>(0xD800U + (adjusted >> 10U));
      const auto low = static_cast<std::uint16_t>(0xDC00U + (adjusted & 0x3FFU));
      out.push_back(ToStoredCodeUnit(high, big_endian));
      out.push_back(ToStoredCodeUnit(low, big_endian));
    }
    offset += decoded->byte_count.value();
  }
  return out;
}

std::string Utf16ToUtf8(std::span<const std::byte> utf16_bytes, Utf16ByteOrder order,
                        std::size_t* out_bom_bytes) {
  const std::size_t even_len = utf16_bytes.size() & ~std::size_t{1U};
  bool big_endian = IsBigEndianOrder(order);
  std::size_t pos = 0U;
  std::size_t bom_bytes = 0U;
  if (even_len >= 2U) {
    const std::uint16_t first_native = ReadCodeUnit(utf16_bytes.data(), big_endian);
    if (first_native == 0xFEFFU) {
      pos = 2U;
      bom_bytes = 2U;
    } else if (first_native == 0xFFFEU) {
      big_endian = !big_endian;
      pos = 2U;
      bom_bytes = 2U;
    }
  }
  if (out_bom_bytes != nullptr) {
    *out_bom_bytes = bom_bytes;
  }

  std::string out;
  out.reserve(even_len - pos);
  while (pos + 2U <= even_len) {
    const std::uint16_t u1 = ReadCodeUnit(utf16_bytes.data() + pos, big_endian);
    pos += 2U;
    if (u1 >= 0xD800U && u1 <= 0xDBFFU) {
      if (pos + 2U <= even_len) {
        const std::uint16_t u2 = ReadCodeUnit(utf16_bytes.data() + pos, big_endian);
        if (u2 >= 0xDC00U && u2 <= 0xDFFFU) {
          pos += 2U;
          const std::uint32_t cp =
              0x10000U + ((static_cast<std::uint32_t>(u1 - 0xD800U) << 10U) | (u2 - 0xDC00U));
          AppendUtf8CodePoint(out, cp);
          continue;
        }
      }
      AppendUtf8CodePoint(out, 0xFFFDU);
    } else if (u1 >= 0xDC00U && u1 <= 0xDFFFU) {
      AppendUtf8CodePoint(out, 0xFFFDU);
    } else {
      AppendUtf8CodePoint(out, u1);
    }
  }
  return out;
}

std::size_t Utf16BytesForUtf8Prefix(std::string_view utf8, std::size_t utf8_prefix_bytes) noexcept {
  const std::size_t limit = std::min(utf8.size(), utf8_prefix_bytes);
  utf8.remove_suffix(utf8.size() - limit);
  const Utf8View view{utf8};
  std::size_t offset = 0U;
  std::size_t units = 0U;
  while (offset < limit) {
    const Utf8DecodeResult decoded = DecodeUtf8(view, ByteOffset{offset});
    if (!decoded.has_value()) {
      ++units;
      ++offset;
      continue;
    }
    const auto cp = static_cast<std::uint32_t>(decoded->code_point);
    units += (cp > 0xFFFFU) ? 2U : 1U;
    offset += decoded->byte_count.value();
  }
  return units * 2U;
}

}  // namespace modern_sqlite
