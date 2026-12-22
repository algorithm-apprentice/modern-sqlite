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

#include "internal_sql_cache.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/read_session.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_registrations.hpp"

namespace modern_sqlite::session_detail {

struct SessionAuthorizerState;
struct SessionLimitsState;
struct VirtualTableTransactionState;

struct TriggeredParameterOccurrence {
  SourceSpan span{};
  std::size_t index = 0;  // 1-based parameter index
};

struct TriggeredMutation {
  CatalogSnapshotPtr catalog{};
  CatalogVersion required_catalog_version{};
  std::uint16_t target_database_index = kMainDatabaseIndex;
  std::optional<RootPageId> target_table_root_page{};
  std::string sql{};
  std::optional<SyntaxTree> parsed_tree{};
  std::vector<std::optional<std::string>> parameter_names{};
  std::vector<TriggeredParameterOccurrence> parameter_occurrences{};
  std::vector<ResultColumnMetadata> returning_columns{};
  bool targets_view = false;
  bool publishes_changes = true;
  bool publishes_last_insert_rowid = false;
};

struct TriggeredExecutionContext {
  CatalogSnapshotPtr catalog{};
  std::uint64_t catalog_generation = 0;
  BtreeDatabase* database = nullptr;
  TransactionWriter* writer = nullptr;
  std::span<const VmAttachedDatabase> extra_databases{};
  std::uint32_t schema_format = 4U;
  TemporaryStorageFactory* temporary_storage = nullptr;
  std::atomic<bool>* interrupted = nullptr;
  bool recursive_triggers = false;
  bool foreign_keys = false;
  bool defer_foreign_keys = false;
  bool reverse_unordered_selects = false;
  std::int64_t initial_deferred_fk = 0;
  std::int64_t initial_deferred_imm_fk = 0;
  bool suppress_top_level_triggers = false;
  const SessionRegistrationSnapshot* registrations = nullptr;
  std::shared_ptr<const SessionRegistrationSnapshot> registrations_owner{};
  InternalSqlCache* internal_sql_cache = nullptr;
  const SessionAuthorizerState* authorizer = nullptr;
  const SessionLimitsState* limits = nullptr;
  const VmUpdateHook* update_hook = nullptr;
  VmLimits vm_limits{};
  VirtualTableTransactionState* vtab_tx_state = nullptr;
};

struct TriggeredExecutionOutcome {
  std::uint64_t top_level_changes = 0;
  std::optional<std::int64_t> last_insert_rowid{};
  std::int64_t delta_deferred_fk = 0;
  std::int64_t delta_deferred_imm_fk = 0;
  std::vector<std::vector<SqlValue>> returning_rows{};
  bool executed_nested_dml = false;
};

struct TriggeredExecutionFailure {
  Error error;
  VmFailureAction action = VmFailureAction::Abort;
  std::uint64_t partial_changes = 0;
  std::optional<std::int64_t> last_insert_rowid{};
  std::int64_t delta_deferred_fk = 0;
  std::int64_t delta_deferred_imm_fk = 0;
};

struct TriggerPrepareOptions {
  bool recursive_triggers = false;
  bool foreign_keys = false;
  const SessionRegistrationSnapshot* registrations = nullptr;
};

struct ForeignKeyCheckViolation {
  std::string table{};
  std::optional<std::int64_t> rowid{};
  std::string parent{};
  std::int64_t fkid = 0;
};

// Returns a non-null TriggeredMutation when the statement targets a view with
// matching INSTEAD OF triggers, a table with matching BEFORE/AFTER triggers
// (including DELETE triggers on ON CONFLICT REPLACE when recursive_triggers is ON),
// or a table participating in foreign key constraints when foreign_keys is ON.
// Returns nullptr when the statement should use the standard fast-path compiler.
[[nodiscard]] Result<std::unique_ptr<TriggeredMutation>> MaybePrepareTriggeredMutation(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog, TriggerPrepareOptions options,
    bool* schema_check = nullptr);

[[nodiscard]] std::expected<TriggeredExecutionOutcome, TriggeredExecutionFailure>
ExecuteTriggeredMutation(const TriggeredExecutionContext& context,
                         const TriggeredMutation& mutation,
                         std::span<const SqlValue> bound_parameters);

[[nodiscard]] Result<std::vector<ForeignKeyCheckViolation>> ExecuteForeignKeyCheck(
    const CatalogSnapshotPtr& catalog, std::uint64_t catalog_generation, BtreeDatabase& database,
    const TemporaryStorageFactory* temporary_storage, const std::atomic<bool>* interrupted,
    const std::optional<std::string>& target_table,
    const SessionRegistrationSnapshot* registrations = nullptr,
    std::span<const VmAttachedDatabase> extra_databases = {},
    std::optional<std::uint16_t> target_database_index = std::nullopt);

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_TRIGGERS_HPP_
