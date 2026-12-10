#ifndef MODERN_SQLITE_STORAGE_DATABASE_FORMAT_HPP_
#define MODERN_SQLITE_STORAGE_DATABASE_FORMAT_HPP_

#include <cstdint>

#include "modern_sqlite/base/result.hpp"

namespace modern_sqlite {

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
