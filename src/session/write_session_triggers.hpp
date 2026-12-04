#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_TRIGGERS_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_TRIGGERS_HPP_

#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"

namespace modern_sqlite::session_detail {

struct TriggeredParameterOccurrence {
  SourceSpan span{};
  std::size_t index = 0;  // 1-based parameter index
};

struct TriggeredMutation {
  CatalogSnapshotPtr catalog{};
  CatalogVersion required_catalog_version{};
  std::string sql{};
  std::vector<std::optional<std::string>> parameter_names{};
  std::vector<TriggeredParameterOccurrence> parameter_occurrences{};
  bool targets_view = false;
  bool publishes_changes = true;
  bool publishes_last_insert_rowid = false;
};

struct TriggeredExecutionContext {
  CatalogSnapshotPtr catalog{};
  std::uint64_t catalog_generation = 0;
  BtreeDatabase* database = nullptr;
  TransactionWriter* writer = nullptr;
  TemporaryStorageFactory* temporary_storage = nullptr;
  std::atomic<bool>* interrupted = nullptr;
  bool recursive_triggers = false;
};

struct TriggeredExecutionOutcome {
  std::uint64_t top_level_changes = 0;
  std::optional<std::int64_t> last_insert_rowid{};
};

struct TriggeredExecutionFailure {
  Error error;
  VmFailureAction action = VmFailureAction::kAbort;
  std::uint64_t partial_changes = 0;
  std::optional<std::int64_t> last_insert_rowid{};
};

// Returns a non-null TriggeredMutation when the statement targets a view with
// matching INSTEAD OF triggers or a table with matching BEFORE/AFTER triggers
// (including DELETE triggers on ON CONFLICT REPLACE when recursive_triggers is ON).
// Returns nullptr when the statement should use the standard fast-path compiler.
[[nodiscard]] Result<std::unique_ptr<TriggeredMutation>> MaybePrepareTriggeredMutation(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog, bool recursive_triggers,
    bool* schema_check = nullptr);

[[nodiscard]] std::expected<TriggeredExecutionOutcome, TriggeredExecutionFailure>
ExecuteTriggeredMutation(const TriggeredExecutionContext& context,
                         const TriggeredMutation& mutation,
                         std::span<const SqlValue> bound_parameters);

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_TRIGGERS_HPP_
