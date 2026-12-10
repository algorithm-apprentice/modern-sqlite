#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_STATEMENT_IMPL_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_STATEMENT_IMPL_HPP_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "prepared_statement_cache.hpp"
#include "session_internal.hpp"
#include "write_session_attached.hpp"
#include "write_session_drop_ctas.hpp"
#include "write_session_explain.hpp"
#include "write_session_state.hpp"
#include "write_session_triggers.hpp"
#include "write_session_vtab.hpp"

namespace modern_sqlite {

struct WriteStatement::Impl final {
  using StatementExecution = session_detail::PreparedStatementExecution;

  Impl(std::shared_ptr<WriteSession::State> shared_state, std::string retained_sql,
       session_detail::CompiledStatement compiled, bool allow_vtabs = true) noexcept;
  ~Impl();

  void RefreshFastStepEligible() noexcept {
    fast_step_eligible = lifecycle != session_detail::StatementState::Finalized &&
                         execution != nullptr && !execution->program->uses_extra_databases() &&
                         !refreshes_catalog && !pragma.has_value() && !transaction.has_value() &&
                         triggered == nullptr && !alter.has_value() && !create_vtab.has_value() &&
                         vtab_mutation == nullptr && !drop_object.has_value() &&
                         !temp_ddl.has_value() && !reindex.has_value() && !ctas.has_value() &&
                         !attach_detach.has_value() && !vacuum.has_value() && !authorized_noop;
  }

  [[nodiscard]] bool valid() const noexcept {
    return lifecycle != session_detail::StatementState::Finalized &&
           (execution != nullptr || triggered != nullptr || vtab_mutation != nullptr ||
            pragma.has_value() || alter.has_value() || create_vtab.has_value() ||
            drop_object.has_value() || temp_ddl.has_value() || reindex.has_value() ||
            ctas.has_value() || attach_detach.has_value() || vacuum.has_value() ||
            transaction.has_value() || explain.has_value() || authorized_noop);
  }

  [[nodiscard]] Result<void> Recompile();
  [[nodiscard]] Result<WriteStep> Fail(Error error);
  [[nodiscard]] bool HasActiveStatement() const noexcept;
  [[nodiscard]] std::size_t OwnMainWriteStatementCount() const noexcept;
  [[nodiscard]] bool HasOtherActiveWriteStatements() const noexcept;
  void DiscardPendingCompletion() noexcept;
  [[nodiscard]] Status RollbackActiveStatement(
      std::optional<ErrorCode> cause = std::nullopt,
      std::optional<StatementRollbackMode> mode_override = std::nullopt);
  [[nodiscard]] Result<WriteStep> FailAndRollback(
      Error error, std::optional<StatementRollbackMode> mode_override = std::nullopt);
  [[nodiscard]] Result<WriteStep> FailPreservingPriorWork(Error error);
  [[nodiscard]] Status CompletePendingSuccess();
  [[nodiscard]] Error FormatTransactionError(Error error) const;
  [[nodiscard]] Status ExecuteTransactionCommand();
  [[nodiscard]] Result<WriteStep> ContinueFailedRollback();
  [[nodiscard]] Result<WriteStep> Step();
  [[nodiscard]] Result<WriteStep> StepPragmaHeaderWrite();
  [[nodiscard]] Result<WriteStep> StepAlterTable(bool already_recompiled = false);
  [[nodiscard]] Result<WriteStep> StepDropObject(bool already_recompiled = false);
  [[nodiscard]] Result<WriteStep> StepTempSchemaDdl(bool already_recompiled = false);
  [[nodiscard]] Result<WriteStep> StepReindex(bool already_recompiled = false);
  [[nodiscard]] Result<WriteStep> StepCreateVirtualTable(bool already_recompiled = false);
  [[nodiscard]] Result<WriteStep> StepVirtualTableMutation(bool already_recompiled = false);
  [[nodiscard]] Result<WriteStep> StepCreateTableAsSelect(bool already_recompiled = false);
  [[nodiscard]] Result<WriteStep> StepTriggered(bool already_recompiled = false);
  [[nodiscard]] Status ReprepareAfterSchemaError(const Error& primary);
  [[nodiscard]] Result<WriteStep> StepExecution();
  [[nodiscard]] Result<WriteStep> FinishSteppedExecution(Result<VmStep> stepped);
  [[nodiscard]] Status ResetForReexecution(bool report_previous_error);
  [[nodiscard]] Status Reset();
  [[nodiscard]] Status Finalize();
  [[nodiscard]] Error FailForOutOfMemory(bool executing_statement) noexcept;
  void FinalizeNoThrow() noexcept;

  std::shared_ptr<WriteSession::State> state;
  std::string sql;
  std::vector<std::optional<std::string>> parameter_names;
  std::vector<SqlValue> triggered_parameters;
  std::vector<SqlValue> vtab_parameters;
  std::vector<SqlValue> ctas_parameters;
  std::unique_ptr<StatementExecution> execution;
  std::unique_ptr<session_detail::TriggeredMutation> triggered;
  std::unique_ptr<session_detail::PreparedVirtualTableMutation> vtab_mutation;
  std::optional<BoundPragma> pragma;
  std::vector<ResultColumnMetadata> pragma_columns;
  std::optional<BoundAlterTable> alter;
  std::optional<BoundCreateVirtualTable> create_vtab;
  std::optional<BoundDropObject> drop_object;
  std::optional<BoundSchemaDdl> temp_ddl;
  std::optional<std::string> dropped_main_view_name;
  std::optional<BoundReindex> reindex;
  std::optional<session_detail::CtasExecutionSpec> ctas;
  std::optional<session_detail::AttachDetachCommand> attach_detach;
  std::optional<session_detail::VacuumCommand> vacuum;
  std::vector<std::vector<SqlValue>> pragma_rows{};
  std::size_t pragma_row_index = 0U;
  std::vector<std::vector<SqlValue>> returning_rows{};
  std::size_t returning_row_index = 0U;
  std::optional<session_detail::TransactionCommand> transaction;
  std::optional<session_detail::ExplainPlanData> explain;
  std::size_t explain_row_index = 0U;
  std::optional<TransactionStatement> active_statement;
  std::optional<TransactionCoordinator::FastStatementToken> active_fast_statement;
  session_detail::ExtraStatementGroup extra_statements{};
  std::optional<std::uint64_t> pending_changes;
  std::optional<std::int64_t> pending_deferred_fk;
  std::optional<std::int64_t> pending_deferred_imm_fk;
  std::optional<std::uint64_t> candidate_generation;
  std::optional<Error> last_error;
  std::uint64_t compiled_fk_config_generation = 0;
  std::uint64_t compiled_registration_generation = 0;
  std::uint64_t metadata_version = 1U;
  std::uint64_t reprepare_count = 0U;
  std::size_t cache_slot = session_detail::PreparedReadCache::kNoSlot;
  session_detail::StatementState lifecycle = session_detail::StatementState::Ready;
  bool allow_virtual_tables = true;
  bool refreshes_catalog = false;
  bool authorized_noop = false;
  bool success_pending = false;
  bool deferred_done_after_fast_step = false;
  bool fast_step_eligible = false;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_STATEMENT_IMPL_HPP_
