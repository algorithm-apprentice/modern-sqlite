#ifndef MODERN_SQLITE_STORAGE_DATABASE_FORMAT_HPP_
#define MODERN_SQLITE_STORAGE_DATABASE_FORMAT_HPP_

#include <bit>
#include <cstddef>
#include <cstdint>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"

namespace modern_sqlite {

inline constexpr std::size_t kMinimumDatabasePageSize = 512U;
inline constexpr std::size_t kMaximumDatabasePageSize = 65536U;
inline constexpr std::uint32_t kMaximumDatabasePageNumber = 0xfffffffeU;
inline constexpr std::uint64_t kPendingByteOffset = 0x40000000ULL;
inline constexpr std::uint64_t kMaximumBtreePayloadSize = 0x7fffffffULL;

[[nodiscard]] constexpr bool IsValidDatabasePageSize(ByteCount page_size) noexcept {
  return page_size.value() >= kMinimumDatabasePageSize &&
         page_size.value() <= kMaximumDatabasePageSize && std::has_single_bit(page_size.value());
}

[[nodiscard]] constexpr std::uint32_t DatabaseLockingPage(ByteCount page_size) noexcept {
  return static_cast<std::uint32_t>(
      (kPendingByteOffset / static_cast<std::uint64_t>(page_size.value())) + 1U);
}

enum class DatabaseSchemaFormat : std::uint8_t {
  One = 1,
  Two = 2,
  Three = 3,
  Four = 4,
};

enum class DatabaseTextEncoding : std::uint8_t {
  Utf8 = 1,
  Utf16LittleEndian = 2,
  Utf16BigEndian = 3,
};

enum class AutoVacuumMode : std::uint8_t {
  None = 0,
  Full = 1,
  Incremental = 2,
};

[[nodiscard]] Result<DatabaseSchemaFormat> NormalizeSchemaFormat(std::uint32_t raw);
[[nodiscard]] Result<DatabaseTextEncoding> NormalizeTextEncoding(std::uint32_t raw);

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_STORAGE_DATABASE_FORMAT_HPP_
