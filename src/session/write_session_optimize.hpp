#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_OPTIMIZE_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_OPTIMIZE_HPP_

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite {
class BtreeDatabase;
class Pager;
class TransactionCoordinator;
class WriteSession;
}  // namespace modern_sqlite

namespace modern_sqlite::session_detail {

struct OptimizeTarget {
  std::string schema_name;
  std::string table_name;
  std::string sql;
};

struct OptimizeContext {
  Pager* pager = nullptr;
  BtreeDatabase* database = nullptr;
  TransactionCoordinator* coordinator = nullptr;
  CatalogSnapshotPtr catalog{};
  std::span<const std::string> touched_tables{};
};

[[nodiscard]] bool IsPragmaOptimizeDebugOnly(const BoundPragma& pragma) noexcept;

[[nodiscard]] Result<std::vector<OptimizeTarget>> CollectOptimizeTargets(
    const BoundPragma& pragma, const OptimizeContext& ctx);

[[nodiscard]] std::vector<std::vector<SqlValue>> FormatOptimizeDebugRows(
    std::span<const OptimizeTarget> targets);

[[nodiscard]] Status RunOptimizeAnalyzeTargets(WriteSession& session,
                                               std::span<const OptimizeTarget> targets);

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_OPTIMIZE_HPP_
