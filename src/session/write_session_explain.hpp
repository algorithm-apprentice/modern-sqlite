#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_EXPLAIN_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_EXPLAIN_HPP_

#include <string_view>
#include <vector>

#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/runtime/result_column_metadata.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/ast.hpp"

namespace modern_sqlite::session_detail {

struct CompiledStatement;

struct ExplainPlanData {
  ExplainMode mode = ExplainMode::None;
  bool inner_read_only = true;
  CatalogVersion required_catalog_version{};
  std::vector<ResultColumnMetadata> columns{};
  std::vector<std::vector<SqlValue>> rows{};
  std::vector<SqlValue> parameters{};
};

[[nodiscard]] std::vector<ResultColumnMetadata> ExplainResultColumns(ExplainMode mode);

[[nodiscard]] std::vector<std::vector<SqlValue>> BuildExplainBytecodeRows(
    const BytecodeProgram& program);

[[nodiscard]] std::vector<std::vector<SqlValue>> BuildExplainQueryPlanRows(
    const std::vector<ExplainQueryPlanRow>& plan_rows);

[[nodiscard]] CompiledStatement ConvertCompiledToExplain(
    ExplainMode mode, CompiledStatement compiled,
    const std::vector<ExplainQueryPlanRow>& query_plan_rows);

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_EXPLAIN_HPP_
