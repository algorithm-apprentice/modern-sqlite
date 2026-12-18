#ifndef MODERN_SQLITE_SRC_RUNTIME_CORE_SCALAR_FUNCTIONS_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_CORE_SCALAR_FUNCTIONS_HPP_

#include <span>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite::core_scalar {

[[nodiscard]] Result<SqlValue> TypeofFunction(const ScalarFunctionContext& context,
                                              std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> LengthFunction(const ScalarFunctionContext& context,
                                              std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> AbsFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> LowerFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> UpperFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> SignFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> NullifFunction(const ScalarFunctionContext& context,
                                              std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> MinFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> MaxFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> SubstrFunction(const ScalarFunctionContext& context,
                                              std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> TrimFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> LtrimFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> RtrimFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> ReplaceFunction(const ScalarFunctionContext& context,
                                               std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> InstrFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> RoundFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> HexFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> QuoteFunction(const ScalarFunctionContext& context,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> ZeroblobFunction(const ScalarFunctionContext& context,
                                                std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> UnicodeFunction(const ScalarFunctionContext& context,
                                               std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> CharFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> OctetLengthFunction(const ScalarFunctionContext& context,
                                                   std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> LikeFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> GlobFunction(const ScalarFunctionContext& context,
                                            std::span<const SqlValue> arguments);

}  // namespace modern_sqlite::core_scalar

#endif  // MODERN_SQLITE_SRC_RUNTIME_CORE_SCALAR_FUNCTIONS_HPP_
