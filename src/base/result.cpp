#include "modern_sqlite/base/result.hpp"

#include <new>
#include <optional>
#include <stdexcept>
#include <utility>

namespace modern_sqlite {
namespace {

constexpr std::uint32_t kPrimaryCodeMask = 0xff;
constexpr int kSqliteOk = 0;
constexpr int kSqliteNotice = 27;
constexpr int kSqliteWarning = 28;
constexpr int kSqliteRow = 100;
constexpr int kSqliteDone = 101;

[[nodiscard]] constexpr int PrimaryCode(int sqlite_code) noexcept {
  const auto unsigned_code = static_cast<std::uint32_t>(sqlite_code);
  return static_cast<int>(unsigned_code & kPrimaryCodeMask);
}

[[nodiscard]] constexpr bool IsNonErrorCode(int primary_code) noexcept {
  return primary_code == kSqliteOk || primary_code == kSqliteNotice ||
         primary_code == kSqliteWarning || primary_code == kSqliteRow ||
         primary_code == kSqliteDone;
}

[[nodiscard]] constexpr std::optional<ErrorCode> ErrorCodeFromPrimary(int primary_code) noexcept {
  switch (primary_code) {
    case 1:
      return ErrorCode::Generic;
    case 2:
      return ErrorCode::Internal;
    case 3:
      return ErrorCode::PermissionDenied;
    case 4:
      return ErrorCode::Aborted;
    case 5:
      return ErrorCode::Busy;
    case 6:
      return ErrorCode::Locked;
    case 7:
      return ErrorCode::OutOfMemory;
    case 8:
      return ErrorCode::ReadOnly;
    case 9:
      return ErrorCode::Interrupted;
    case 10:
      return ErrorCode::Io;
    case 11:
      return ErrorCode::Corruption;
    case 12:
      return ErrorCode::NotFound;
    case 13:
      return ErrorCode::Full;
    case 14:
      return ErrorCode::CannotOpen;
    case 15:
      return ErrorCode::Protocol;
    case 16:
      return ErrorCode::Empty;
    case 17:
      return ErrorCode::SchemaChanged;
    case 18:
      return ErrorCode::TooLarge;
    case 19:
      return ErrorCode::Constraint;
    case 20:
      return ErrorCode::TypeMismatch;
    case 21:
      return ErrorCode::Misuse;
    case 22:
      return ErrorCode::NoLargeFileSupport;
    case 23:
      return ErrorCode::Authorization;
    case 24:
      return ErrorCode::Format;
    case 25:
      return ErrorCode::OutOfRange;
    case 26:
      return ErrorCode::NotDatabase;
    default:
      return std::nullopt;
  }
}

}  // namespace

Error::Error(const Error&) = default;
Error::Error(Error&&) noexcept = default;
Error& Error::operator=(const Error&) = default;
Error& Error::operator=(Error&&) noexcept = default;
Error::~Error() noexcept = default;

Error Error::WithErrorOffset(int offset) && noexcept {
  error_offset_ = offset;
  return std::move(*this);
}

Error Error::WithErrorOffset(int offset) const& {
  Error copy = *this;
  copy.error_offset_ = offset;
  return copy;
}

Error Error::Create(ErrorCode code, std::string message, std::source_location location) {
  return Error{
      code,
      ToSqlitePrimaryCode(code),
      std::move(message),
      location,
  };
}

Error Error::Make(ErrorCode code, std::string_view message,
                  std::source_location location) noexcept {
  try {
    return Error::Create(code, std::string{message}, location);
  } catch (const std::bad_alloc&) {
    return Error::OutOfMemory(location);
  } catch (const std::length_error&) {
    return Error::OutOfMemory(location);
  }
}

Error Error::OutOfMemory(std::source_location location) noexcept {
  return Error{
      ErrorCode::OutOfMemory,
      ToSqlitePrimaryCode(ErrorCode::OutOfMemory),
      {},
      location,
  };
}

Error Error::WithCleanupFailure(const Error& cleanup, std::string_view context,
                                std::source_location location) const noexcept {
  try {
    std::string combined{message_};
    combined.append("; ");
    combined.append(context);
    combined.append(" failed with ");
    combined.append(ErrorCodeName(cleanup.code()));
    combined.append(": ");
    combined.append(cleanup.message());
    return Error{code_, sqlite_code_, std::move(combined), location};
  } catch (const std::bad_alloc&) {
    return Error::OutOfMemory(location);
  } catch (const std::length_error&) {
    return Error::OutOfMemory(location);
  }
}

std::expected<Error, SqliteCodeMappingError> Error::FromSqliteCode(int sqlite_code,
                                                                   std::string message,
                                                                   std::source_location location) {
  if (sqlite_code < 0) {
    return std::unexpected(SqliteCodeMappingError::UnknownPrimaryCode);
  }

  const int primary_code = PrimaryCode(sqlite_code);
  const std::optional<ErrorCode> code = ErrorCodeFromPrimary(primary_code);
  if (!code.has_value()) {
    const SqliteCodeMappingError mapping_error = IsNonErrorCode(primary_code)
                                                     ? SqliteCodeMappingError::NotAnError
                                                     : SqliteCodeMappingError::UnknownPrimaryCode;
    return std::unexpected(mapping_error);
  }
  return Error{*code, sqlite_code, std::move(message), location};
}

std::string Error::ToString() const {
  std::string text{ErrorCodeName(code_)};
  if (is_extended()) {
    text.push_back('[');
    text.append(std::to_string(sqlite_code_));
    text.push_back(']');
  }
  if (!message_.empty()) {
    text.append(": ");
    text.append(message_);
  }
  return text;
}

}  // namespace modern_sqlite
