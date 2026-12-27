#ifndef MODERN_SQLITE_BASE_CODING_HPP_
#define MODERN_SQLITE_BASE_CODING_HPP_

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>

#include "modern_sqlite/base/bytes.hpp"

namespace modern_sqlite {

enum class CodingError {
  InputTooShort,
  OutputTooSmall,
  InvalidChecksumLength,
  Overflow,
};

template <typename T>
using CodingResult = std::expected<T, CodingError>;

template <typename T>
concept FixedWidthUnsignedInteger =
    std::same_as<T, std::uint16_t> || std::same_as<T, std::uint32_t> ||
    std::same_as<T, std::uint64_t>;

template <FixedWidthUnsignedInteger T>
[[nodiscard]] inline T LoadBigEndian(std::span<const std::byte, sizeof(T)> input) noexcept {
  if constexpr (std::endian::native == std::endian::little) {
    T value;
    std::memcpy(&value, input.data(), sizeof(value));
    return std::byteswap(value);
  } else if constexpr (std::endian::native == std::endian::big) {
    T value;
    std::memcpy(&value, input.data(), sizeof(value));
    return value;
  } else {
    T value = 0;
    for (const std::byte byte : input) {
      value = static_cast<T>((value << 8U) | std::to_integer<std::uint8_t>(byte));
    }
    return value;
  }
}

template <FixedWidthUnsignedInteger T>
inline void StoreBigEndian(std::span<std::byte, sizeof(T)> output, T value) noexcept {
  if constexpr (std::endian::native == std::endian::little) {
    const T encoded = std::byteswap(value);
    std::memcpy(output.data(), &encoded, sizeof(encoded));
  } else if constexpr (std::endian::native == std::endian::big) {
    std::memcpy(output.data(), &value, sizeof(value));
  } else {
    for (std::size_t index = sizeof(T); index > 0; --index) {
      output[index - 1] = static_cast<std::byte>(value & static_cast<T>(0xffU));
      value >>= 8U;
    }
  }
}

[[nodiscard]] inline std::uint16_t LoadBigEndian16(ByteView input, std::size_t offset) noexcept {
  return LoadBigEndian<std::uint16_t>(std::span<const std::byte, sizeof(std::uint16_t)>{
      input.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint16_t)});
}

[[nodiscard]] inline std::uint32_t LoadBigEndian32(ByteView input, std::size_t offset) noexcept {
  return LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      input.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint32_t)});
}

template <FixedWidthUnsignedInteger T>
[[nodiscard]] inline CodingResult<T> ReadBigEndian(ByteView input) noexcept {
  if (input.size() < sizeof(T)) {
    return std::unexpected(CodingError::InputTooShort);
  }
  return LoadBigEndian<T>(input.template first<sizeof(T)>());
}

template <FixedWidthUnsignedInteger T>
[[nodiscard]] inline CodingResult<void> WriteBigEndian(MutableByteView output, T value) noexcept {
  if (output.size() < sizeof(T)) {
    return std::unexpected(CodingError::OutputTooSmall);
  }
  StoreBigEndian<T>(output.template first<sizeof(T)>(), value);
  return {};
}

struct DecodedVarint {
  std::uint64_t value;
  ByteCount bytes_consumed;

  constexpr bool operator==(const DecodedVarint&) const noexcept = default;
};

[[nodiscard]] constexpr ByteCount SqliteVarintLength(std::uint64_t value) noexcept {
  if (value >= (std::uint64_t{1} << 56U)) {
    return ByteCount{9};
  }

  std::size_t length = 1;
  while (value > 0x7fU) {
    value >>= 7U;
    ++length;
  }
  return ByteCount{length};
}

[[nodiscard]] CodingResult<DecodedVarint> DecodeSqliteVarint(ByteView input) noexcept;

[[nodiscard]] inline CodingResult<DecodedVarint> DecodeSqliteVarintFast(ByteView input) noexcept {
  if (input.empty()) {
    return std::unexpected(CodingError::InputTooShort);
  }
  const auto first = std::to_integer<std::uint8_t>(input[0]);
  if (first < 0x80U) {
    return DecodedVarint{.value = first, .bytes_consumed = ByteCount{1}};
  }
  if (input.size() >= 2U) {
    const auto second = std::to_integer<std::uint8_t>(input[1]);
    if (second < 0x80U) {
      return DecodedVarint{
          .value = (static_cast<std::uint64_t>(first & 0x7fU) << 7U) | second,
          .bytes_consumed = ByteCount{2},
      };
    }
  }
  return DecodeSqliteVarint(input);
}

[[nodiscard]] CodingResult<ByteCount> EncodeSqliteVarint(std::uint64_t value,
                                                         MutableByteView output) noexcept;

[[nodiscard]] CodingResult<std::int64_t> CheckedAdd(std::int64_t lhs, std::int64_t rhs) noexcept;
[[nodiscard]] CodingResult<std::int64_t> CheckedSubtract(std::int64_t lhs,
                                                         std::int64_t rhs) noexcept;
[[nodiscard]] CodingResult<std::int64_t> CheckedMultiply(std::int64_t lhs,
                                                         std::int64_t rhs) noexcept;

[[nodiscard]] std::uint32_t ComputeRollbackJournalChecksum(ByteView page,
                                                           std::uint32_t seed) noexcept;

enum class WalChecksumByteOrder {
  LittleEndian,
  BigEndian,
};

struct WalChecksum {
  std::uint32_t first = 0;
  std::uint32_t second = 0;

  constexpr bool operator==(const WalChecksum&) const noexcept = default;
};

[[nodiscard]] CodingResult<WalChecksum> ComputeWalChecksum(ByteView input,
                                                           WalChecksumByteOrder byte_order,
                                                           WalChecksum initial = {}) noexcept;

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BASE_CODING_HPP_
