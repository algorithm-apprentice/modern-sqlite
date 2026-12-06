#ifndef MODERN_SQLITE_SRC_RUNTIME_DATETIME_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_DATETIME_INTERNAL_HPP_

#include <span>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite::datetime {

[[nodiscard]] Result<SqlValue> DateFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> TimeFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> DateTimeFunction(const ScalarFunctionContext& context,
                                                std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> JulianDayFunction(const ScalarFunctionContext& context,
                                                 std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> UnixEpochFunction(const ScalarFunctionContext& context,
                                                 std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> StrftimeFunction(const ScalarFunctionContext& context,
                                                std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> TimeDiffFunction(const ScalarFunctionContext& context,
                                                std::span<const SqlValue> arguments);

}  // namespace modern_sqlite::datetime

#endif  // MODERN_SQLITE_SRC_RUNTIME_DATETIME_INTERNAL_HPP_
