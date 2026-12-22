#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_STATE_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_STATE_HPP_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "internal_sql_cache.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/bytecode/program_pool.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "prepared_statement_cache.hpp"
#include "session_internal.hpp"
#include "session_registrations.hpp"
#include "write_session_attached.hpp"
#include "write_session_drop_ctas.hpp"
#include "write_session_explain.hpp"
#include "write_session_pragma_vtab.hpp"
#include "write_session_triggers.hpp"
#include "write_session_vacuum.hpp"
#include "write_session_vtab.hpp"

namespace modern_sqlite {

namespace session_detail {

using TransactionCommand =
    std::variant<BoundBeginTransaction, BoundCommitTransaction, BoundRollbackTransaction,
                 BoundSavepoint, BoundReleaseSavepoint, BoundRollbackToSavepoint>;

struct ColdCommandState {
  ColdCommandState();
  ~ColdCommandState();
  ColdCommandState(ColdCommandState&&) noexcept;
  ColdCommandState& operator=(ColdCommandState&&) noexcept;
  ColdCommandState(const ColdCommandState&) = delete;
  ColdCommandState& operator=(const ColdCommandState&) = delete;

  std::unique_ptr<TriggeredMutation> triggered{};
  std::vector<SqlValue> triggered_parameters{};
  std::unique_ptr<PreparedVirtualTableMutation> vtab_mutation{};
  std::vector<SqlValue> vtab_parameters{};
  std::vector<SqlValue> ctas_parameters{};
  std::optional<BoundPragma> pragma{};
  std::vector<ResultColumnMetadata> pragma_columns{};
  std::optional<BoundAlterTable> alter{};
  std::optional<BoundCreateVirtualTable> create_vtab{};
  std::optional<BoundDropObject> drop_object{};
  std::optional<BoundSchemaDdl> temp_ddl{};
  std::optional<std::string> dropped_main_view_name{};
  std::optional<BoundReindex> reindex{};
  std::optional<CtasExecutionSpec> ctas{};
  std::optional<AttachDetachCommand> attach_detach{};
  std::optional<VacuumCommand> vacuum{};
  std::optional<TransactionCommand> transaction{};
  std::optional<ExplainPlanData> explain{};
  std::vector<std::vector<SqlValue>> pragma_rows{};
  std::size_t pragma_row_index = 0U;
  std::vector<std::vector<SqlValue>> returning_rows{};
  std::size_t returning_row_index = 0U;
  bool returning_may_touch_shadow = true;
  std::size_t explain_row_index = 0U;

  [[nodiscard]] bool has_any_command() const noexcept {
    return triggered != nullptr || vtab_mutation != nullptr || pragma.has_value() ||
           alter.has_value() || create_vtab.has_value() || drop_object.has_value() ||
           temp_ddl.has_value() || reindex.has_value() || ctas.has_value() ||
           attach_detach.has_value() || vacuum.has_value() || transaction.has_value() ||
           explain.has_value();
  }

  [[nodiscard]] bool has_non_data_step_command() const noexcept {
    return pragma.has_value() || transaction.has_value() || triggered != nullptr ||
           alter.has_value() || create_vtab.has_value() || vtab_mutation != nullptr ||
           drop_object.has_value() || temp_ddl.has_value() || reindex.has_value() ||
           ctas.has_value() || attach_detach.has_value() || vacuum.has_value();
  }

  [[nodiscard]] bool has_non_data_row_command() const noexcept {
    return pragma.has_value() || triggered != nullptr || alter.has_value() ||
           create_vtab.has_value() || vtab_mutation != nullptr || drop_object.has_value() ||
           temp_ddl.has_value() || reindex.has_value() || ctas.has_value() ||
           attach_detach.has_value() || vacuum.has_value();
  }
};

struct CompiledStatement {
  PreparedStatementExecutionHandle execution{};
  std::unique_ptr<ColdCommandState> cold{};
  std::vector<std::optional<std::string>> parameter_names{};
  std::size_t cache_slot = PreparedReadCache::kNoSlot;
  bool refreshes_catalog = false;
  bool authorized_noop = false;

  [[nodiscard]] ColdCommandState& ensure_cold() {
    if (cold == nullptr) {
      cold = std::make_unique<ColdCommandState>();
    }
    return *cold;
  }
};

struct SessionLimitsState {
  static constexpr std::size_t kCount = 12U;
  static constexpr std::array<int, kCount> kDefaults = {
      1'000'000'000,  // kLength
      1'000'000'000,  // kSqlLength
      2000,           // kColumn
      1000,           // kExprDepth
      500,            // kCompoundSelect
      250'000'000,    // kVdbeOp
      127,            // kFunctionArg
      10,             // kAttached
      50'000,         // kLikePatternLength
      32'766,         // kVariableNumber
      1000,           // kTriggerDepth
      0,              // kWorkerThreads
  };
  static constexpr std::array<int, kCount> kMaximums = {
      1'000'000'000,  // kLength
      1'000'000'000,  // kSqlLength
      32'767,         // kColumn
      1000,           // kExprDepth
      500,            // kCompoundSelect
      250'000'000,    // kVdbeOp
      127,            // kFunctionArg
      125,            // kAttached
      50'000,         // kLikePatternLength
      32'766,         // kVariableNumber
      1000,           // kTriggerDepth
      8,              // kWorkerThreads
  };

  std::array<int, kCount> values = kDefaults;

  [[nodiscard]] int Get(WriteSession::LimitId id) const noexcept {
    const auto idx = static_cast<int>(id);
    if (idx < 0 || static_cast<std::size_t>(idx) >= kCount) {
      return -1;
    }
    return values[static_cast<std::size_t>(idx)];
  }

  [[nodiscard]] VmLimits vm_limits() const noexcept {
    const int len = Get(WriteSession::LimitId::Length);
    return VmLimits{
        .maximum_value_bytes = len > 0 ? static_cast<std::size_t>(len) : 0U,
    };
  }
};

struct SessionAuthorizerState {
  WriteSession::AuthorizerCallback callback = nullptr;
  void* user_data = nullptr;
};

struct SessionTransactionHooks {
  WriteSession::CommitHookCallback commit_callback = nullptr;
  void* commit_user_data = nullptr;
  WriteSession::RollbackHookCallback rollback_callback = nullptr;
  void* rollback_user_data = nullptr;
  VmUpdateHook update_hook{};
  WriteSession::WalHookCallback wal_callback = nullptr;
  void* wal_user_data = nullptr;

  [[nodiscard]] bool has_any_tx_hook() const noexcept {
    return commit_callback != nullptr || rollback_callback != nullptr ||
           update_hook.callback != nullptr || wal_callback != nullptr;
  }
};

}  // namespace session_detail

struct WriteSession::State final : public session_detail::PragmaVtabSessionHost {
  State(std::unique_ptr<Vfs> owned_vfs, BtreeDatabase& owned_database,
        TransactionCoordinator owned_coordinator,
        TemporaryStorageFactory owned_temporary_storage) noexcept;

  ~State() override;

  [[nodiscard]] session_detail::PragmaExecutionContext MakePragmaContext(
      const session_detail::SessionRegistrationSnapshot* reg_snap) noexcept;
  [[nodiscard]] Result<std::vector<std::vector<SqlValue>>> ExecutePragmaForVtab(
      BoundPragma pragma, std::optional<std::string_view> schema_name,
      bool null_arg_empty) override;

  [[nodiscard]] Status EnsureTempDatabase();
  [[nodiscard]] Status CleanupPreparation();
  [[nodiscard]] Status InitializePrepareCatalog();
  [[nodiscard]] Status RefreshCatalog();
  [[nodiscard]] Result<session_detail::CompiledStatement> CompileSelectFast(
      SyntaxTree& tree, bool* schema_check = nullptr);
  [[nodiscard]] Result<session_detail::CompiledStatement> CompileGeneral(
      SyntaxTree& tree, bool* schema_check = nullptr);
  [[nodiscard]] Result<session_detail::CompiledStatement> Compile(SyntaxTree& tree,
                                                                  bool* schema_check = nullptr);

  struct SavepointFkSnapshot {
    std::string name{};
    std::int64_t deferred_fk = 0;
    std::int64_t deferred_imm_fk = 0;
    std::vector<TempSchemaEntry> temp_schema_entries{};
    int vtab_savepoint_id = 0;
    std::size_t vtab_pending_created_count = 0U;
    std::size_t vtab_pending_dropped_count = 0U;
  };

  void ResetTransactionForeignKeyState(bool rolled_back = false) noexcept {
    explicit_transaction = false;
    deferred_fk_violations = 0;
    deferred_imm_fk_violations = 0;
    defer_foreign_keys = false;
    savepoint_fk_stack.clear();
    if (rolled_back && temp_tx_baseline.has_value()) {
      if (*temp_tx_baseline != temp_schema_entries) {
        temp_schema_entries = std::move(*temp_tx_baseline);
        expired_catalog_generation = catalog_generation;
        catalog_initialized = false;
      }
    }
    temp_tx_baseline.reset();
  }

  struct TargetDatabaseHandle {
    BtreeDatabase* database = nullptr;
    Pager* pager = nullptr;
    TransactionCoordinator* coordinator = nullptr;
    std::uint16_t database_index = kMainDatabaseIndex;
    bool read_only = false;
    bool is_main = false;
  };

  [[nodiscard]] std::optional<TargetDatabaseHandle> ResolveTargetSchema(std::string_view schema);

  [[nodiscard]] BindStatementResult BindWithCollationNeededRetry(
      SyntaxTree tree,
      std::shared_ptr<const session_detail::SessionRegistrationSnapshot>& reg_snap);

  std::unique_ptr<Vfs> vfs;
  BtreeDatabase* database;
  Pager* pager;
  TransactionCoordinator coordinator;
  TemporaryStorageFactory temporary_storage;
  session_detail::PrepareReadScope prepare_read;
  CatalogSnapshotPtr catalog;
  bool catalog_initialized = false;
  std::uint64_t catalog_generation = 0;
  std::uint64_t expired_catalog_generation = 0;
  std::uint64_t fk_config_generation = 0;
  std::uint64_t mutation_generation = 0;
  std::uint64_t shadow_vtab_mutation_generation = 0;
  std::uint64_t blob_invalidation_generation = 0;
  std::uint64_t changes = 0;
  std::uint64_t total_changes = 0;
  std::int64_t last_insert_rowid = 0;
  bool in_memory = false;
  bool read_only = false;
  std::string display_path{};
  session_detail::SessionRegistrationTable registrations{};
  session_detail::VirtualTableTransactionState vtab_tx{};
  bool recursive_triggers = false;
  bool foreign_keys = false;
  bool defer_foreign_keys = false;
  bool reverse_unordered_selects = false;
  bool explicit_transaction = false;
  bool compile_allow_virtual_tables = true;
  std::int64_t deferred_fk_violations = 0;
  std::int64_t deferred_imm_fk_violations = 0;
  std::int64_t configured_cache_size = -2000;
  std::int64_t busy_timeout_ms = 0;
  BusyHandler custom_busy_handler{};
  std::vector<SavepointFkSnapshot> savepoint_fk_stack{};
  std::vector<TempSchemaEntry> temp_schema_entries{};
  std::optional<std::vector<TempSchemaEntry>> temp_tx_baseline{};
  bool temp_schema_ever_opened = false;
  std::atomic<bool> interrupted{false};
  session_detail::AttachedDatabaseManager attached_dbs{};
  session_detail::PreparedReadCache prepared_cache{};
  session_detail::InternalSqlCache internal_sql_cache{};
  session_detail::SessionLimitsState limits{};
  VmProgressHandler progress_handler{};
  session_detail::SessionAuthorizerState authorizer{};
  session_detail::SessionTransactionHooks tx_hooks{};
  WriteSession::CollationNeededCallback collation_needed_callback = nullptr;
  void* collation_needed_user_data = nullptr;
  std::optional<Error> pending_deserialized_error{};
  void ClearRecycledPools() noexcept;
  void ClearStatementCaches() noexcept {
    prepared_cache.Clear();
    internal_sql_cache.Clear();
  }

  std::vector<std::string> touched_tables{};
  std::uint64_t touched_roots_generation = 0U;
  std::uint64_t touched_main_roots_mask = 0U;
  Vm::RecycledStorage recycled_vm{};
  std::unique_ptr<WriteStatement::Impl> recycled_statement{};
  SyntaxTree::RecycledStorage recycled_syntax_tree{};
  BoundSelect::RecycledStorage recycled_bound_select{};
  LogicalPlan::RecycledStorage recycled_logical_plan{};
  PhysicalPlan::RecycledStorage recycled_physical_plan{};
  RecycledProgramStorage recycled_program{};

  void NoteTouchedTable(std::string_view table_name) noexcept {
    if (table_name.empty() || touched_tables.size() >= 512U) {
      return;
    }
    for (const std::string& existing : touched_tables) {
      if (CatalogNamesEqual(existing, table_name)) {
        return;
      }
    }
    try {
      touched_tables.emplace_back(table_name);
    } catch (...) {
      // Best-effort tracking for PRAGMA optimize.
    }
  }

  void RecordProgramTouchedTables(const BytecodeProgram& program) noexcept {
    if (catalog == nullptr) {
      return;
    }
    if (touched_roots_generation != catalog_generation) {
      touched_roots_generation = catalog_generation;
      touched_main_roots_mask = 0U;
    }
    const auto note_root = [&](std::uint32_t root_val) noexcept {
      if (root_val < 2U) {
        return;
      }
      if (root_val < 64U) {
        const std::uint64_t bit = std::uint64_t{1} << root_val;
        if ((touched_main_roots_mask & bit) != 0U) {
          return;
        }
        touched_main_roots_mask |= bit;
      }
      for (const CatalogTable& tbl : catalog->tables()) {
        if (tbl.database_index == kMainDatabaseIndex && tbl.root_page.value == root_val) {
          NoteTouchedTable(tbl.name);
          return;
        }
      }
      for (const CatalogIndex& idx : catalog->indexes()) {
        if (idx.root_page.value == root_val && idx.table.value < catalog->tables().size()) {
          const CatalogTable& owner = catalog->table(idx.table);
          if (owner.database_index == kMainDatabaseIndex) {
            NoteTouchedTable(owner.name);
          }
          return;
        }
      }
    };
    for (const ReadCursorDescriptor& c : program.cursors()) {
      if (c.database_index == kMainDatabaseIndex) [[likely]] {
        note_root(c.root_page.value());
      }
    }
    if (!program.write_cursors().empty()) [[unlikely]] {
      for (const WriteCursorDescriptor& wc : program.write_cursors()) {
        if (wc.database_index == kMainDatabaseIndex) {
          note_root(wc.root_page.value());
        }
      }
    }
    if (!program.mutation_result().target_table_name.empty()) [[unlikely]] {
      if (program.mutation_result().target_schema_name.empty() ||
          CatalogNamesEqual(program.mutation_result().target_schema_name, "main")) {
        NoteTouchedTable(program.mutation_result().target_table_name);
      }
    }
  }
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_STATE_HPP_
