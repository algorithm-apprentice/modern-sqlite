#ifndef MODERN_SQLITE_BASE_RESULT_HPP_
#define MODERN_SQLITE_BASE_RESULT_HPP_

#include <cstdint>
#include <expected>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>

namespace modern_sqlite {

enum class ErrorCode : std::int32_t {
  Generic = 1,
  Internal = 2,
  PermissionDenied = 3,
  Aborted = 4,
  Busy = 5,
  Locked = 6,
  OutOfMemory = 7,
  ReadOnly = 8,
  Interrupted = 9,
  Io = 10,
  Corruption = 11,
  NotFound = 12,
  Full = 13,
  CannotOpen = 14,
  Protocol = 15,
  Empty = 16,
  SchemaChanged = 17,
  TooLarge = 18,
  Constraint = 19,
  TypeMismatch = 20,
  Misuse = 21,
  NoLargeFileSupport = 22,
  Authorization = 23,
  Format = 24,
  OutOfRange = 25,
  NotDatabase = 26,
};

[[nodiscard]] constexpr std::string_view ErrorCodeName(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::Generic:
      return "generic";
    case ErrorCode::Internal:
      return "internal";
    case ErrorCode::PermissionDenied:
      return "permission_denied";
    case ErrorCode::Aborted:
      return "aborted";
    case ErrorCode::Busy:
      return "busy";
    case ErrorCode::Locked:
      return "locked";
    case ErrorCode::OutOfMemory:
      return "out_of_memory";
    case ErrorCode::ReadOnly:
      return "read_only";
    case ErrorCode::Interrupted:
      return "interrupted";
    case ErrorCode::Io:
      return "io";
    case ErrorCode::Corruption:
      return "corruption";
    case ErrorCode::NotFound:
      return "not_found";
    case ErrorCode::Full:
      return "full";
    case ErrorCode::CannotOpen:
      return "cannot_open";
    case ErrorCode::Protocol:
      return "protocol";
    case ErrorCode::Empty:
      return "empty";
    case ErrorCode::SchemaChanged:
      return "schema_changed";
    case ErrorCode::TooLarge:
      return "too_large";
    case ErrorCode::Constraint:
      return "constraint";
    case ErrorCode::TypeMismatch:
      return "type_mismatch";
    case ErrorCode::Misuse:
      return "misuse";
    case ErrorCode::NoLargeFileSupport:
      return "no_large_file_support";
    case ErrorCode::Authorization:
      return "authorization";
    case ErrorCode::Format:
      return "format";
    case ErrorCode::OutOfRange:
      return "out_of_range";
    case ErrorCode::NotDatabase:
      return "not_database";
  }
  return "unknown";
}

[[nodiscard]] constexpr int ToSqlitePrimaryCode(ErrorCode code) noexcept {
  return static_cast<int>(code);
}

enum class SqliteCodeMappingError {
  NotAnError,
  UnknownPrimaryCode,
};

class Error final {
 public:
  Error(const Error& other);
  Error(Error&& other) noexcept;
  Error& operator=(const Error& other);
  Error& operator=(Error&& other) noexcept;
  ~Error() noexcept;

  [[nodiscard]] static Error Create(
      ErrorCode code, std::string message,
      std::source_location location = std::source_location::current());
  [[nodiscard]] static Error Make(
      ErrorCode code, std::string_view message,
      std::source_location location = std::source_location::current()) noexcept;
  [[nodiscard]] static Error OutOfMemory(
      std::source_location location = std::source_location::current()) noexcept;

  [[nodiscard]] static Error Generic(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Generic, message, location);
  }
  [[nodiscard]] static Error Internal(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Internal, message, location);
  }
  [[nodiscard]] static Error Busy(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Busy, message, location);
  }
  [[nodiscard]] static Error Locked(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Locked, message, location);
  }
  [[nodiscard]] static Error ReadOnly(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::ReadOnly, message, location);
  }
  [[nodiscard]] static Error Interrupted(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Interrupted, message, location);
  }
  [[nodiscard]] static Error Io(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Io, message, location);
  }
  [[nodiscard]] static Error Corruption(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Corruption, message, location);
  }
  [[nodiscard]] static Error NotFound(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::NotFound, message, location);
  }
  [[nodiscard]] static Error Full(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Full, message, location);
  }
  [[nodiscard]] static Error CannotOpen(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::CannotOpen, message, location);
  }
  [[nodiscard]] static Error Protocol(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Protocol, message, location);
  }
  [[nodiscard]] static Error SchemaChanged(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::SchemaChanged, message, location);
  }
  [[nodiscard]] static Error TooLarge(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::TooLarge, message, location);
  }
  [[nodiscard]] static Error Constraint(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Constraint, message, location);
  }
  [[nodiscard]] static Error Misuse(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Misuse, message, location);
  }
  [[nodiscard]] static Error Format(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::Format, message, location);
  }
  [[nodiscard]] static Error OutOfRange(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::OutOfRange, message, location);
  }
  [[nodiscard]] static Error NotDatabase(
      std::string_view message,
      std::source_location location = std::source_location::current()) noexcept {
    return Make(ErrorCode::NotDatabase, message, location);
  }

  [[nodiscard]] static std::expected<Error, SqliteCodeMappingError> FromSqliteCode(
      int sqlite_code, std::string message,
      std::source_location location = std::source_location::current());

  [[nodiscard]] Error WithCleanupFailure(
      const Error& cleanup, std::string_view context,
      std::source_location location = std::source_location::current()) const noexcept;

  [[nodiscard]] Error WithErrorOffset(int offset) && noexcept;
  [[nodiscard]] Error WithErrorOffset(int offset) const&;

  [[nodiscard]] ErrorCode code() const noexcept { return code_; }
  [[nodiscard]] int primary_sqlite_code() const noexcept { return ToSqlitePrimaryCode(code_); }
  [[nodiscard]] int sqlite_code() const noexcept { return sqlite_code_; }
  [[nodiscard]] bool is_extended() const noexcept { return sqlite_code_ != primary_sqlite_code(); }
  [[nodiscard]] int error_offset() const noexcept { return error_offset_; }
  [[nodiscard]] std::string_view message() const noexcept { return message_; }
  [[nodiscard]] const std::source_location& location() const noexcept { return location_; }
  [[nodiscard]] std::string ToString() const;

 private:
  Error(ErrorCode code, int sqlite_code, std::string message,
        std::source_location location) noexcept
      : code_(code), sqlite_code_(sqlite_code), message_(std::move(message)), location_(location) {}

  ErrorCode code_;
  int sqlite_code_;
  int error_offset_ = -1;
  std::string message_;
  std::source_location location_;
};

template <typename T>
using Result = std::expected<T, Error>;

using Status = Result<void>;

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BASE_RESULT_HPP_
