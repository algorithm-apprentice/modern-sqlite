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

  void Reinitialize(std::shared_ptr<WriteSession::State> shared_state,
                    std::string_view retained_sql, session_detail::CompiledStatement compiled,
                    bool allow_vtabs = true);

  void RefreshFastStepEligible() noexcept {
    fast_step_eligible =
        lifecycle != session_detail::StatementState::Finalized && execution != nullptr &&
        !execution->program->uses_extra_databases() && !refreshes_catalog &&
        (cold == nullptr || !cold->has_non_data_step_command()) && !authorized_noop;
  }

  [[nodiscard]] bool valid() const noexcept {
    return lifecycle != session_detail::StatementState::Finalized &&
           (execution != nullptr || (cold != nullptr && cold->has_any_command()) ||
            authorized_noop);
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
  [[nodiscard]] Status Finalize(std::shared_ptr<WriteSession::State>* released_state = nullptr);
  [[nodiscard]] Error FailForOutOfMemory(bool executing_statement) noexcept;
  void FinalizeNoThrow(std::shared_ptr<WriteSession::State>* released_state = nullptr) noexcept;
  static void TryRecycle(std::shared_ptr<WriteSession::State>& pool_state,
                         std::unique_ptr<WriteStatement::Impl>& impl) noexcept;

  std::shared_ptr<WriteSession::State> state;
  std::string sql;
  std::vector<std::optional<std::string>> parameter_names;
  session_detail::PreparedStatementExecutionHandle execution;
  std::unique_ptr<session_detail::ColdCommandState> cold;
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
