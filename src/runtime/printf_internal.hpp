#ifndef MODERN_SQLITE_SRC_RUNTIME_PRINTF_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_PRINTF_INTERNAL_HPP_

#include <span>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite::printf_fn {

[[nodiscard]] Result<SqlValue> PrintfFunction(const ScalarFunctionContext& context,
                                              std::span<const SqlValue> arguments);

}  // namespace modern_sqlite::printf_fn

#endif  // MODERN_SQLITE_SRC_RUNTIME_PRINTF_INTERNAL_HPP_
