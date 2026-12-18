#ifndef MODERN_SQLITE_SRC_RUNTIME_FUNCTION_REGISTRY_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_FUNCTION_REGISTRY_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "sql_value_access.hpp"

namespace modern_sqlite::runtime_detail {

[[nodiscard]] inline Error WrongArityError(std::string_view name) {
  std::string message;
  constexpr std::string_view kPrefix = "wrong number of arguments to function ";
  constexpr std::string_view kSuffix = "()";
  message.reserve(kPrefix.size() + name.size() + kSuffix.size());
  message.append(kPrefix);
  message.append(name);
  message.append(kSuffix);
  return Error::Create(ErrorCode::Generic, std::move(message));
}

[[nodiscard]] inline Result<SqlValue> LengthResult(std::size_t length) {
  constexpr auto kMaximumLength =
      static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max());
  if (length > kMaximumLength) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  return SqlValue::Integer(static_cast<std::int64_t>(length));
}

[[nodiscard]] inline Result<SqlValue> TypeofResult(SqlValueType type) {
  std::string_view type_name;
  switch (type) {
    case SqlValueType::Null:
      type_name = "null";
      break;
    case SqlValueType::Integer:
      type_name = "integer";
      break;
    case SqlValueType::Real:
      type_name = "real";
      break;
    case SqlValueType::Text:
      type_name = "text";
      break;
    case SqlValueType::Blob:
      type_name = "blob";
      break;
  }
  return SqlValue::Text(std::string{type_name});
}

[[nodiscard]] inline std::string TextRepresentation(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return {};
    case SqlValueType::Integer:
    case SqlValueType::Real: {
      const SqlValue text = CastValue(value.Clone(), CastTarget::Text);
      return std::string{SqlValueAccess::Text(text).bytes()};
    }
    case SqlValueType::Text:
      return std::string{SqlValueAccess::Text(value).bytes()};
    case SqlValueType::Blob:
      return std::string{AsStringView(SqlValueAccess::Blob(value))};
  }
  std::terminate();
}

struct BorrowedSqlText {
  const SqlValue* borrowed = nullptr;
  std::optional<std::string> owned;

  [[nodiscard]] std::string_view bytes() const noexcept {
    if (owned.has_value()) {
      return *owned;
    }
    if (borrowed == nullptr || borrowed->type() == SqlValueType::Null) {
      return {};
    }
    if (borrowed->type() == SqlValueType::Text) {
      return SqlValueAccess::Text(*borrowed).bytes();
    }
    if (borrowed->type() == SqlValueType::Blob) {
      return AsStringView(SqlValueAccess::Blob(*borrowed));
    }
    std::terminate();
  }
};

[[nodiscard]] inline BorrowedSqlText BorrowSqlText(const SqlValue& value) {
  if (value.type() == SqlValueType::Text || value.type() == SqlValueType::Blob ||
      value.type() == SqlValueType::Null) {
    return BorrowedSqlText{
        .borrowed = &value,
        .owned = std::nullopt,
    };
  }
  return BorrowedSqlText{
      .borrowed = nullptr,
      .owned = TextRepresentation(value),
  };
}

}  // namespace modern_sqlite::runtime_detail

#endif  // MODERN_SQLITE_SRC_RUNTIME_FUNCTION_REGISTRY_INTERNAL_HPP_
