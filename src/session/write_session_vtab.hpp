#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_VTAB_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_VTAB_HPP_

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "internal_sql_cache.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "session_registrations.hpp"

namespace modern_sqlite::session_detail {

struct SessionAuthorizerState;
struct SessionLimitsState;

struct PendingVirtualTableEntry {
  ConnectedVirtualTableEntry entry{};
  std::uint64_t synced_data_version = 0U;
  std::uint64_t synced_mutation_generation = 0U;
  RootPageId shadow_root_page{};
  std::vector<RootPageId> shadow_root_pages{};
};

struct VirtualTableTransactionState {
  std::vector<std::shared_ptr<VirtualTable>> touched{};
  std::vector<PendingVirtualTableEntry> pending_created{};
  std::vector<PendingVirtualTableEntry> pending_dropped{};
  std::vector<int> active_savepoints{};
};

struct CreateVirtualTableContext {
  Pager* pager = nullptr;
  BtreeDatabase* database = nullptr;
  TransactionWriter* writer = nullptr;
  std::uint32_t schema_format = 4U;
  std::uint64_t mutation_generation = 0U;
  CatalogSnapshotPtr catalog{};
  SessionRegistrationTable* registrations = nullptr;
};

struct CreatedVirtualTableResult {
  std::shared_ptr<VirtualTable> instance{};
  std::uint64_t synced_data_version = 0U;
  std::uint64_t synced_mutation_generation = 0U;
  RootPageId shadow_root_page{};
  std::vector<RootPageId> shadow_root_pages{};
};

[[nodiscard]] Result<CreatedVirtualTableResult> ExecuteCreateVirtualTable(
    const BoundCreateVirtualTable& vtab, const CreateVirtualTableContext& ctx);

struct PreparedVirtualTableMutation {
  enum class Kind : std::uint8_t {
    Insert,
    Update,
    Delete,
  };

  Kind kind = Kind::Insert;
  std::string table_name{};
  std::string sql_text{};
  std::optional<SyntaxTree> parsed_tree{};
  CatalogVersion required_catalog_version{};
  std::vector<std::optional<std::string>> parameter_names{};
  ConflictAction conflict_action = ConflictAction::Abort;
};

[[nodiscard]] Result<std::unique_ptr<PreparedVirtualTableMutation>>
MaybePrepareVirtualTableMutation(const SyntaxTree& tree, const CatalogSnapshotPtr& catalog,
                                 const SessionRegistrationSnapshot* registrations,
                                 const TriggerBindContext* trigger_bind_ctx = nullptr);

struct VirtualTableMutationContext {
  BtreeDatabase* database = nullptr;
  TransactionWriter* writer = nullptr;
  std::uint32_t schema_format = 4U;
  CatalogSnapshotPtr catalog{};
  std::uint64_t catalog_generation = 0U;
  TemporaryStorageFactory* temporary_storage = nullptr;
  const std::atomic<bool>* interrupted = nullptr;
  const SessionRegistrationSnapshot* registrations = nullptr;
  std::shared_ptr<const SessionRegistrationSnapshot> registrations_owner{};
  InternalSqlCache* internal_sql_cache = nullptr;
  std::span<const VmAttachedDatabase> extra_databases{};
  VirtualTableTransactionState* tx_state = nullptr;
  const SessionAuthorizerState* authorizer = nullptr;
  const SessionLimitsState* limits = nullptr;
  VmLimits vm_limits{};
  bool reverse_unordered_selects = false;
  const TriggerBindContext* trigger_bind_context = nullptr;
  const char* trigger_or_view = nullptr;
  std::optional<ConflictAction> conflict_override{};
};

struct VirtualTableMutationResult {
  std::uint64_t changes = 0U;
  std::optional<std::int64_t> last_insert_rowid{};
};

[[nodiscard]] Result<VirtualTableMutationResult> ExecuteVirtualTableMutation(
    const PreparedVirtualTableMutation& mutation, std::span<const SqlValue> parameters,
    const VirtualTableMutationContext& ctx, VirtualTableMutationResult* partial_on_fail = nullptr,
    VmFailureAction* failure_action_out = nullptr, const SyntaxTree* tree_override = nullptr);

struct TriggeredVirtualTableDmlFailure {
  Error error;
  VmFailureAction action = VmFailureAction::Abort;
};

[[nodiscard]] std::expected<std::optional<VirtualTableMutationResult>,
                            TriggeredVirtualTableDmlFailure>
TryExecuteTriggeredVirtualTableDml(const SyntaxTree& tree, std::span<const SqlValue> parameters,
                                   const VirtualTableMutationContext& ctx, bool check_authorizer);

struct VirtualTableSavepointRestore {
  int savepoint_id = 0;
  std::size_t created_watermark = 0U;
  std::size_t dropped_watermark = 0U;
};

[[nodiscard]] Status SavepointVirtualTableTransaction(VirtualTableTransactionState& tx,
                                                      int savepoint_id);
[[nodiscard]] Status ReleaseVirtualTableTransaction(VirtualTableTransactionState& tx,
                                                    int savepoint_id);
[[nodiscard]] Status RollbackToVirtualTableTransaction(VirtualTableTransactionState& tx,
                                                       VirtualTableSavepointRestore restore,
                                                       SessionRegistrationTable& registrations);

struct VirtualTableShadowFlushContext {
  BtreeDatabase* database = nullptr;
  TransactionWriter* writer = nullptr;
  std::uint32_t schema_format = 4U;
  CatalogSnapshotPtr catalog{};
  const SessionRegistrationSnapshot* registrations = nullptr;
};

[[nodiscard]] Status SyncVirtualTableTransaction(const VirtualTableTransactionState& tx,
                                                 const VirtualTableShadowFlushContext& flush_ctx);
void CommitVirtualTableTransaction(VirtualTableTransactionState& tx,
                                   SessionRegistrationTable& registrations) noexcept;
void RollbackVirtualTableTransaction(VirtualTableTransactionState& tx,
                                     SessionRegistrationTable& registrations) noexcept;

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_VTAB_HPP_
