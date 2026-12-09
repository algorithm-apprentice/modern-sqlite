#ifndef MODERN_SQLITE_SRC_RUNTIME_MATH_STRING_FUNCTIONS_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_MATH_STRING_FUNCTIONS_HPP_

#include <span>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite::math_string {

// SQLITE_ENABLE_MATH_FUNCTIONS (SQLite 3.54.0 parity)
[[nodiscard]] Result<SqlValue> CeilFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> FloorFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> TruncFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> LnFunction(const ScalarFunctionContext& context,
                                          std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> Log10Function(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> Log2Function(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> LogBaseFunction(const ScalarFunctionContext& context,
                                               std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> ExpFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> PowFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> ModFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> AcosFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> AsinFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> AtanFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> Atan2Function(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> CosFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> SinFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> TanFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> CoshFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> SinhFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> TanhFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> AcoshFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> AsinhFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> AtanhFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> SqrtFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> RadiansFunction(const ScalarFunctionContext& context,
                                               std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> DegreesFunction(const ScalarFunctionContext& context,
                                               std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> PiFunction(const ScalarFunctionContext& context,
                                          std::span<const SqlValue> arguments);

// Modern SQLite string / hex scalar functions
[[nodiscard]] Result<SqlValue> ConcatFunction(const ScalarFunctionContext& context,
                                              std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> ConcatWsFunction(const ScalarFunctionContext& context,
                                                std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> UnhexFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);

// SQLite core metadata & RNG scalar functions
[[nodiscard]] Result<SqlValue> SqliteVersionFunction(const ScalarFunctionContext& context,
                                                     std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> SqliteSourceIdFunction(const ScalarFunctionContext& context,
                                                      std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> SqliteCompileOptionUsedFunction(const ScalarFunctionContext& context,
                                                               std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> SqliteCompileOptionGetFunction(const ScalarFunctionContext& context,
                                                              std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> RandomFunction(const ScalarFunctionContext& context,
                                              std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> RandomBlobFunction(const ScalarFunctionContext& context,
                                                  std::span<const SqlValue> arguments);

}  // namespace modern_sqlite::math_string

#endif  // MODERN_SQLITE_SRC_RUNTIME_MATH_STRING_FUNCTIONS_HPP_
