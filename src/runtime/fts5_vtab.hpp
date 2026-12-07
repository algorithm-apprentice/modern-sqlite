#ifndef MODERN_SQLITE_SRC_RUNTIME_FTS5_VTAB_HPP_
#define MODERN_SQLITE_SRC_RUNTIME_FTS5_VTAB_HPP_

#include <memory>
#include <span>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"

namespace modern_sqlite::fts5_detail {

[[nodiscard]] std::shared_ptr<VirtualTableModule> CreateFts5Module();

[[nodiscard]] Result<SqlValue> Fts5MatchFallbackFunction(const ScalarFunctionContext& context,
                                                         std::span<const SqlValue> args);
[[nodiscard]] Result<SqlValue> Fts5Bm25Function(const ScalarFunctionContext& context,
                                                std::span<const SqlValue> args);
[[nodiscard]] Result<SqlValue> Fts5HighlightFunction(const ScalarFunctionContext& context,
                                                     std::span<const SqlValue> args);
[[nodiscard]] Result<SqlValue> Fts5SnippetFunction(const ScalarFunctionContext& context,
                                                   std::span<const SqlValue> args);
[[nodiscard]] Result<SqlValue> Fts5SourceIdFunction(const ScalarFunctionContext& context,
                                                    std::span<const SqlValue> args);

}  // namespace modern_sqlite::fts5_detail

#endif  // MODERN_SQLITE_SRC_RUNTIME_FTS5_VTAB_HPP_
