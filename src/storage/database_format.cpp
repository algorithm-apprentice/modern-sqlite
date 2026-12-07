#include "modern_sqlite/storage/database_format.hpp"

#include <string>

namespace modern_sqlite {

Result<DatabaseSchemaFormat> NormalizeSchemaFormat(std::uint32_t raw) {
  switch (raw) {
    case 0:
    case 1:
      return DatabaseSchemaFormat::One;
    case 2:
      return DatabaseSchemaFormat::Two;
    case 3:
      return DatabaseSchemaFormat::Three;
    case 4:
      return DatabaseSchemaFormat::Four;
    default:
      return std::unexpected(
          Error::Create(ErrorCode::NotDatabase, "database has an invalid schema format"));
  }
}

Result<DatabaseTextEncoding> NormalizeTextEncoding(std::uint32_t raw) {
  switch (raw & 3U) {
    case 0:
    case 1:
      return DatabaseTextEncoding::Utf8;
    case 2:
      return DatabaseTextEncoding::Utf16LittleEndian;
    case 3:
      return DatabaseTextEncoding::Utf16BigEndian;
    default:
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "unreachable database text encoding"));
  }
}

}  // namespace modern_sqlite
