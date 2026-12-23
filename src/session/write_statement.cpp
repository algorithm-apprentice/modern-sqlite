#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/platform/memory_vfs.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "prepared_statement_cache.hpp"
#include "session_internal.hpp"
#include "session_registrations.hpp"
#include "write_session_alter.hpp"
#include "write_session_attached.hpp"
#include "write_session_ddl_helpers.hpp"
#include "write_session_drop_ctas.hpp"
#include "write_session_explain.hpp"
#include "write_session_ext.hpp"
#include "write_session_optimize.hpp"
#include "write_session_pragma.hpp"
#include "write_session_pragma_vtab.hpp"
#include "write_session_state.hpp"
#include "write_session_triggers.hpp"
#include "write_session_vtab.hpp"
#include "write_statement_impl.hpp"

namespace modern_sqlite {
namespace {

using session_detail::BindFailure;
using session_detail::CombineErrors;
using session_detail::LogicalFailure;
using session_detail::LoweringFailure;
using session_detail::OptimizerFailure;
using session_detail::ParseFailure;
using session_detail::StatementState;

using session_detail::CompiledStatement;
using session_detail::TransactionCommand;
using StatementExecution = session_detail::PreparedStatementExecution;

using session_detail::ToRollbackMode;
using session_detail::ToStatementAccess;

[[nodiscard]] Error SqlTransactionError(Error error) {
  if (error.code() != ErrorCode::Misuse) {
    return error;
  }
  return Error::Create(ErrorCode::Generic, std::string{error.message()});
}

[[nodiscard]] bool ColdMetadataMatches(const session_detail::ColdCommandState* cur,
                                       const session_detail::ColdCommandState* next) noexcept {
  const auto has_flag = [](const session_detail::ColdCommandState* c, auto pred) noexcept {
    return c != nullptr && pred(*c);
  };
  if (has_flag(cur, [](const auto& c) { return c.pragma.has_value(); }) !=
          has_flag(next, [](const auto& c) { return c.pragma.has_value(); }) ||
      has_flag(cur, [](const auto& c) { return c.alter.has_value(); }) !=
          has_flag(next, [](const auto& c) { return c.alter.has_value(); }) ||
      has_flag(cur, [](const auto& c) { return c.create_vtab.has_value(); }) !=
          has_flag(next, [](const auto& c) { return c.create_vtab.has_value(); }) ||
      has_flag(cur, [](const auto& c) { return c.drop_object.has_value(); }) !=
          has_flag(next, [](const auto& c) { return c.drop_object.has_value(); }) ||
      has_flag(cur, [](const auto& c) { return c.reindex.has_value(); }) !=
          has_flag(next, [](const auto& c) { return c.reindex.has_value(); }) ||
      has_flag(cur, [](const auto& c) { return c.ctas.has_value(); }) !=
          has_flag(next, [](const auto& c) { return c.ctas.has_value(); }) ||
      has_flag(cur, [](const auto& c) { return c.attach_detach.has_value(); }) !=
          has_flag(next, [](const auto& c) { return c.attach_detach.has_value(); }) ||
      has_flag(cur, [](const auto& c) { return c.vacuum.has_value(); }) !=
          has_flag(next, [](const auto& c) { return c.vacuum.has_value(); }) ||
      has_flag(cur, [](const auto& c) { return c.vtab_mutation != nullptr; }) !=
          has_flag(next, [](const auto& c) { return c.vtab_mutation != nullptr; }) ||
      has_flag(cur, [](const auto& c) { return c.transaction.has_value(); }) !=
          has_flag(next, [](const auto& c) { return c.transaction.has_value(); }) ||
      has_flag(cur, [](const auto& c) { return c.explain.has_value(); }) !=
          has_flag(next, [](const auto& c) { return c.explain.has_value(); })) {
    return false;
  }
  if (cur != nullptr && next != nullptr && cur->explain.has_value() && next->explain.has_value() &&
      cur->explain->mode != next->explain->mode) {
    return false;
  }
  return true;
}

}  // namespace

WriteStatement::Impl::Impl(std::shared_ptr<WriteSession::State> shared_state,
                           std::string retained_sql, CompiledStatement compiled,
                           bool allow_vtabs) noexcept
    : state(std::move(shared_state)),
      sql(std::move(retained_sql)),
      parameter_names(std::move(compiled.parameter_names)),
      execution(std::move(compiled.execution)),
      cold(std::move(compiled.cold)),
      compiled_fk_config_generation(state != nullptr ? state->fk_config_generation : 0U),
      compiled_registration_generation(state != nullptr ? state->registrations.generation() : 0U),
      cache_slot(compiled.cache_slot),
      allow_virtual_tables(allow_vtabs),
      refreshes_catalog(compiled.refreshes_catalog),
      authorized_noop(compiled.authorized_noop) {
  RefreshFastStepEligible();
}

WriteStatement::Impl::~Impl() { FinalizeNoThrow(); }

void WriteStatement::Impl::Reinitialize(std::shared_ptr<WriteSession::State> shared_state,
                                        std::string_view retained_sql, CompiledStatement compiled,
                                        bool allow_vtabs) {
  sql.assign(retained_sql);
  state = std::move(shared_state);
  parameter_names = std::move(compiled.parameter_names);
  execution = std::move(compiled.execution);
  cold = std::move(compiled.cold);
  active_statement.reset();
  active_fast_statement.reset();
  if (!extra_statements.empty()) [[unlikely]] {
    extra_statements.Discard();
  }
  pending_changes.reset();
  pending_deferred_fk.reset();
  pending_deferred_imm_fk.reset();
  candidate_generation.reset();
  if (last_error.has_value()) [[unlikely]] {
    last_error.reset();
  }
  compiled_fk_config_generation = state != nullptr ? state->fk_config_generation : 0U;
  compiled_registration_generation = state != nullptr ? state->registrations.generation() : 0U;
  metadata_version = 1U;
  reprepare_count = 0U;
  cache_slot = compiled.cache_slot;
  lifecycle = StatementState::Ready;
  allow_virtual_tables = allow_vtabs;
  refreshes_catalog = compiled.refreshes_catalog;
  authorized_noop = compiled.authorized_noop;
  success_pending = false;
  deferred_done_after_fast_step = false;
  RefreshFastStepEligible();
}

Result<void> WriteStatement::Impl::Recompile() {
  if (state->pending_deserialized_error.has_value()) {
    return std::unexpected(*state->pending_deserialized_error);
  }
  ParseResult parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value()) {
    return std::unexpected(ParseFailure(parsed.error()));
  }
  if (!parsed->tree.has_value() || parsed->next_offset.value() != sql.size()) {
    return std::unexpected(Error::Internal("retained writable statement did not reparse exactly"));
  }
  struct CompileVtabScope final {
    bool& flag;
    bool prev;
    CompileVtabScope(bool& target, bool value) noexcept : flag(target), prev(target) {
      flag = value;
    }
    ~CompileVtabScope() { flag = prev; }
  };
  const CompileVtabScope vtab_scope{state->compile_allow_virtual_tables, allow_virtual_tables};
  auto compiled = session_detail::CompilePreparedStatement(*state, *parsed->tree, Utf8View{sql});
  if (!compiled.has_value()) {
    return std::unexpected(std::move(compiled.error()));
  }
  auto* const cur_cold = cold.get();
  auto* const next_cold = compiled->cold.get();
  if (compiled->parameter_names != parameter_names ||
      ((cur_cold != nullptr || next_cold != nullptr) &&
       !ColdMetadataMatches(cur_cold, next_cold))) {
    return std::unexpected(Error::Internal("automatic reprepare changed statement metadata"));
  }
  if (cur_cold != nullptr && cur_cold->ctas.has_value()) {
    if (compiled->execution != nullptr) {
      for (std::size_t idx = 0; idx < cur_cold->ctas_parameters.size(); ++idx) {
        auto bound = compiled->execution->vm.Bind(ParameterId{static_cast<std::uint32_t>(idx)},
                                                  cur_cold->ctas_parameters[idx]);
        if (!bound.has_value()) {
          return std::unexpected(std::move(bound.error()));
        }
      }
    }
    if (next_cold != nullptr) {
      next_cold->ctas_parameters = std::move(cur_cold->ctas_parameters);
    }
  } else if (execution != nullptr && compiled->execution != nullptr) {
    auto transferred = compiled->execution->vm.TransferBindingsFrom(execution->vm);
    if (!transferred.has_value()) {
      return std::unexpected(std::move(transferred.error()));
    }
  } else if (cur_cold != nullptr && cur_cold->triggered != nullptr &&
             compiled->execution != nullptr) {
    for (std::size_t idx = 0; idx < cur_cold->triggered_parameters.size(); ++idx) {
      auto bound = compiled->execution->vm.Bind(ParameterId{static_cast<std::uint32_t>(idx)},
                                                cur_cold->triggered_parameters[idx]);
      if (!bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
    }
  } else if (execution != nullptr && next_cold != nullptr && next_cold->triggered != nullptr) {
    const std::span<const SqlValue> prev_bindings = execution->vm.bindings();
    std::vector<SqlValue> copied;
    copied.reserve(prev_bindings.size());
    for (const SqlValue& val : prev_bindings) {
      copied.push_back(val.Clone());
    }
    next_cold->triggered_parameters = std::move(copied);
  } else if (cur_cold != nullptr && next_cold != nullptr) {
    if (cur_cold->triggered != nullptr && next_cold->triggered != nullptr) {
      next_cold->triggered_parameters = std::move(cur_cold->triggered_parameters);
    }
    if (cur_cold->vtab_mutation != nullptr && next_cold->vtab_mutation != nullptr) {
      next_cold->vtab_parameters = std::move(cur_cold->vtab_parameters);
    }
  }
  if (cur_cold != nullptr && next_cold != nullptr && cur_cold->explain.has_value() &&
      next_cold->explain.has_value() &&
      cur_cold->explain->parameters.size() == next_cold->explain->parameters.size()) {
    next_cold->explain->parameters = std::move(cur_cold->explain->parameters);
  }
  execution = std::move(compiled->execution);
  cache_slot = session_detail::PreparedReadCache::kNoSlot;
  cold = std::move(compiled->cold);
  compiled_fk_config_generation = state->fk_config_generation;
  compiled_registration_generation = state->registrations.generation();
  refreshes_catalog = compiled->refreshes_catalog;
  RefreshFastStepEligible();
  ++metadata_version;
  ++reprepare_count;
  return {};
}

Result<WriteStep> WriteStatement::Impl::Fail(Error error) {
  if (error.code() == ErrorCode::Interrupted && !state->coordinator.statement_active()) {
    state->interrupted.store(false, std::memory_order_release);
  }
  last_error = error;
  lifecycle = StatementState::Error;
  return std::unexpected(std::move(error));
}

bool WriteStatement::Impl::HasActiveStatement() const noexcept {
  return active_statement.has_value() || active_fast_statement.has_value() ||
         !extra_statements.empty();
}

std::size_t WriteStatement::Impl::OwnMainWriteStatementCount() const noexcept {
  if (active_fast_statement.has_value() &&
      state->coordinator.FastStatementValid(active_fast_statement->token) &&
      active_fast_statement->access == StatementAccess::Write) {
    return 1U;
  }
  if (active_statement.has_value() && active_statement->valid() &&
      active_statement->access() == StatementAccess::Write) {
    return 1U;
  }
  return 0U;
}

bool WriteStatement::Impl::HasOtherActiveWriteStatements() const noexcept {
  return state->coordinator.active_write_statement_count() > OwnMainWriteStatementCount() ||
         state->attached_dbs.TotalActiveWriteStatementCount() >
             extra_statements.ActiveWriteStatementCount();
}

void WriteStatement::Impl::DiscardPendingCompletion() noexcept {
  active_statement.reset();
  active_fast_statement.reset();
  extra_statements.Discard();
  success_pending = false;
  pending_changes.reset();
  pending_deferred_fk.reset();
  pending_deferred_imm_fk.reset();
}

Status WriteStatement::Impl::RollbackActiveStatement(
    std::optional<ErrorCode> cause, std::optional<StatementRollbackMode> mode_override) {
  if (!HasActiveStatement()) {
    if (cold == nullptr || !cold->transaction.has_value() ||
        (cause != ErrorCode::OutOfMemory && cause != ErrorCode::Full && cause != ErrorCode::Io &&
         cause != ErrorCode::Interrupted)) {
      return {};
    }
    const auto completion = state->coordinator.pending_completion();
    const auto pager_state = state->coordinator.pager_state();
    if (completion == TransactionCompletionKind::Rollback ||
        (completion == TransactionCompletionKind::Commit &&
         (pager_state == PagerState::WriterFinished || pager_state == PagerState::Reader ||
          pager_state == PagerState::Open))) {
      return {};
    }
    if (!completion.has_value() && state->coordinator.autocommit() &&
        !state->coordinator.statement_active() && pager_state == PagerState::Open) {
      return {};
    }
    Status rolled = state->coordinator.Rollback();
    [[maybe_unused]] const Status ex_rb = state->attached_dbs.RollbackTransaction();
    if (state->coordinator.autocommit()) {
      session_detail::RollbackVirtualTableTransaction(state->vtab_tx, state->registrations);
      state->ResetTransactionForeignKeyState(true);
      ++state->shadow_vtab_mutation_generation;
    }
    return rolled;
  }
  const bool was_autocommit = state->coordinator.autocommit();
  const std::uint64_t commits_before = state->coordinator.work_counters().pager_commits;
  const std::size_t total_writers_before = state->coordinator.active_write_statement_count() +
                                           state->attached_dbs.TotalActiveWriteStatementCount();
  const bool might_commit_surviving = was_autocommit && total_writers_before == 1U &&
                                      mode_override != StatementRollbackMode::TransactionScope &&
                                      cause != ErrorCode::Io && cause != ErrorCode::Interrupted &&
                                      active_statement.has_value() && active_statement->valid() &&
                                      active_statement->access() == StatementAccess::Write &&
                                      active_statement->has_statement_savepoint();
  if (might_commit_surviving) {
    const bool fk_violated =
        (state->deferred_fk_violations + state->deferred_imm_fk_violations) != 0;
    const bool hook_rejected =
        !fk_violated && !session_detail::InvokeCommitHookIfSet(state->tx_hooks).has_value();
    if (fk_violated || hook_rejected) {
      mode_override = StatementRollbackMode::TransactionScope;
      if (hook_rejected) {
        session_detail::InvokeRollbackHookIfSet(state->tx_hooks);
      }
    }
  }
  Status ex_rolled = extra_statements.Rollback(cause.value_or(ErrorCode::Generic), mode_override);
  Status rolled_back;
  bool still_valid = false;
  if (active_fast_statement.has_value()) {
    if (!state->coordinator.FastStatementValid(active_fast_statement->token)) {
      DiscardPendingCompletion();
      return ex_rolled;
    }
    rolled_back = state->coordinator.RollbackFastStatement(active_fast_statement->token, cause,
                                                           mode_override);
    still_valid = state->coordinator.FastStatementValid(active_fast_statement->token);
  } else if (active_statement.has_value()) {
    if (!active_statement->valid()) {
      DiscardPendingCompletion();
      return ex_rolled;
    }
    rolled_back = active_statement->Rollback(cause, mode_override);
    still_valid = active_statement->valid();
  }
  if (!still_valid) {
    if (pending_changes.has_value()) {
      state->changes = 0;
    }
    DiscardPendingCompletion();
  }
  if (mode_override == StatementRollbackMode::TransactionScope ||
      (!was_autocommit && state->coordinator.autocommit())) {
    if (!state->coordinator.autocommit()) {
      Status tx_main_rb = state->coordinator.Rollback();
      if (!tx_main_rb.has_value() && rolled_back.has_value()) {
        rolled_back = std::move(tx_main_rb);
      }
    }
    Status tx_ex_rb = state->attached_dbs.RollbackTransaction();
    if (!tx_ex_rb.has_value() && ex_rolled.has_value()) {
      ex_rolled = std::move(tx_ex_rb);
    }
    ++state->shadow_vtab_mutation_generation;
  }
  const bool committed_surviving =
      was_autocommit && state->coordinator.work_counters().pager_commits > commits_before;
  const bool no_active_writers = state->coordinator.active_write_statement_count() == 0U &&
                                 !state->attached_dbs.HasAnyActiveWriteStatement();
  if (committed_surviving && state->coordinator.autocommit() && no_active_writers) {
    if (!state->vtab_tx.touched.empty()) {
      ++state->shadow_vtab_mutation_generation;
    }
    session_detail::CommitVirtualTableTransaction(state->vtab_tx, state->registrations);
    state->ResetTransactionForeignKeyState(false);
    if (state->pager->journal_mode() == JournalMode::Wal) {
      session_detail::InvokeWalHookIfSet(state->tx_hooks, "main",
                                         static_cast<int>(state->pager->page_count()));
    }
  } else if (state->coordinator.autocommit() && no_active_writers) {
    session_detail::RollbackVirtualTableTransaction(state->vtab_tx, state->registrations);
    if (state->explicit_transaction || !state->savepoint_fk_stack.empty() ||
        state->deferred_fk_violations != 0 || state->deferred_imm_fk_violations != 0 ||
        mode_override == StatementRollbackMode::TransactionScope ||
        (execution != nullptr && !execution->program->read_only()) ||
        (cold != nullptr &&
         (cold->triggered != nullptr || cold->vtab_mutation != nullptr || cold->alter.has_value() ||
          cold->create_vtab.has_value() || cold->drop_object.has_value() ||
          cold->temp_ddl.has_value() || cold->reindex.has_value() || cold->ctas.has_value() ||
          (cold->pragma.has_value() && cold->pragma->has_argument)))) {
      state->ResetTransactionForeignKeyState(true);
      ++state->shadow_vtab_mutation_generation;
    }
  }
  if (!rolled_back.has_value()) {
    return rolled_back;
  }
  return ex_rolled;
}

Result<WriteStep> WriteStatement::Impl::FailAndRollback(
    Error error, std::optional<StatementRollbackMode> mode_override) {
  if (execution != nullptr && execution->vm.has_execution_context()) {
    auto detached = execution->vm.DetachExecutionContext();
    if (!detached.has_value()) {
      error = CombineErrors(error, detached.error(), "VM execution-context cleanup");
    }
  }
  auto rolled_back = RollbackActiveStatement(error.code(), mode_override);
  if (!rolled_back.has_value()) {
    error = CombineErrors(error, rolled_back.error(), "statement rollback");
  }
  if (execution != nullptr && execution->program->mutation_result().publishes_changes &&
      !execution->vm.schema_expired()) {
    state->changes = 0;
  }
  return Fail(std::move(error));
}

Result<WriteStep> WriteStatement::Impl::FailPreservingPriorWork(Error error) {
  if (execution != nullptr && execution->vm.has_execution_context()) {
    auto detached = execution->vm.DetachExecutionContext();
    if (!detached.has_value()) {
      error = CombineErrors(error, detached.error(), "VM execution-context cleanup");
      return FailAndRollback(std::move(error));
    }
  }
  if (execution != nullptr && execution->program->mutation_result().publishes_changes) {
    pending_changes = execution->vm.change_count();
  }
  success_pending = true;
  auto completed = CompletePendingSuccess();
  if (!completed.has_value()) {
    error = CombineErrors(error, completed.error(), "OR FAIL statement completion");
  }
  return Fail(std::move(error));
}

Status WriteStatement::Impl::CompletePendingSuccess(std::optional<bool> shadow_mutation_override) {
  if (!success_pending) {
    return {};
  }
  if (!HasActiveStatement()) {
    if (execution == nullptr || execution->program->requires_database_snapshot() ||
        pending_changes.has_value()) {
      return std::unexpected(
          Error::Internal("database statement completion requires a transaction"));
    }
    DiscardPendingCompletion();
    return {};
  }
  if (state->coordinator.pending_completion() == TransactionCompletionKind::Rollback) {
    return RollbackActiveStatement();
  }
  if ((active_fast_statement.has_value() &&
       !state->coordinator.FastStatementValid(active_fast_statement->token)) ||
      (active_statement.has_value() && !active_statement->valid()) ||
      (!extra_statements.empty() && !extra_statements.AllValid())) {
    [[maybe_unused]] const Status rb = RollbackActiveStatement();
    DiscardPendingCompletion();
    return {};
  }
  const bool is_write_commit =
      pending_changes.has_value() || refreshes_catalog ||
      (cold != nullptr &&
       (cold->triggered != nullptr || (cold->pragma.has_value() && cold->pragma->has_argument))) ||
      (execution != nullptr && !execution->program->read_only());
  const bool has_other_writers = HasOtherActiveWriteStatements();
  const std::int64_t final_deferred_fk =
      state->deferred_fk_violations + pending_deferred_fk.value_or(0);
  const std::int64_t final_deferred_imm_fk =
      state->deferred_imm_fk_violations + pending_deferred_imm_fk.value_or(0);
  if (is_write_commit && state->coordinator.autocommit() && !has_other_writers) {
    if ((final_deferred_fk + final_deferred_imm_fk) != 0) {
      [[maybe_unused]] const Status rb =
          RollbackActiveStatement(ErrorCode::Constraint, StatementRollbackMode::TransactionScope);
      state->ResetTransactionForeignKeyState(true);
      state->changes = 0;
      return std::unexpected(Error::Constraint("FOREIGN KEY constraint failed"));
    }
    if (auto commit_ok = session_detail::InvokeCommitHookIfSet(state->tx_hooks);
        !commit_ok.has_value()) {
      [[maybe_unused]] const Status rb =
          RollbackActiveStatement(ErrorCode::Constraint, StatementRollbackMode::TransactionScope);
      session_detail::InvokeRollbackHookIfSet(state->tx_hooks);
      return commit_ok;
    }
  }
  const bool sync_commit_vtab =
      is_write_commit && state->coordinator.autocommit() && !has_other_writers &&
      (cold == nullptr || cold->vtab_mutation == nullptr) && !state->vtab_tx.touched.empty();
  if (sync_commit_vtab) {
    TransactionWriter* const main_writer =
        active_fast_statement.has_value()
            ? active_fast_statement->writer
            : (active_statement.has_value() ? active_statement->writer() : nullptr);
    if (main_writer != nullptr) {
      const std::uint32_t current_schema_format =
          state->pager != nullptr && state->pager->header() != nullptr
              ? state->pager->header()->schema_format()
              : 4U;
      const auto reg_snap = state->registrations.snapshot();
      if (auto synced = session_detail::SyncVirtualTableTransaction(
              state->vtab_tx,
              session_detail::VirtualTableShadowFlushContext{
                  .database = state->database,
                  .writer = main_writer,
                  .schema_format = current_schema_format,
                  .catalog = state->catalog,
                  .registrations = reg_snap.get(),
              });
          !synced.has_value()) {
        [[maybe_unused]] const Status rb =
            RollbackActiveStatement(synced.error().code(), StatementRollbackMode::TransactionScope);
        return synced;
      }
    }
  }
  if (!extra_statements.empty()) {
    Status ex_succeeded = extra_statements.Succeed();
    if (!ex_succeeded.has_value()) {
      [[maybe_unused]] const Status rb = RollbackActiveStatement(ex_succeeded.error().code());
      return ex_succeeded;
    }
  }
  Status succeeded;
  bool still_valid = false;
  if (active_fast_statement.has_value()) {
    succeeded = state->coordinator.SucceedFastStatement(active_fast_statement->token);
    if (!succeeded.has_value()) {
      still_valid = state->coordinator.FastStatementValid(active_fast_statement->token);
    }
  } else if (active_statement.has_value()) {
    succeeded = active_statement->Succeed();
    if (!succeeded.has_value()) {
      still_valid = active_statement->valid();
    }
  }
  if (!succeeded.has_value()) {
    if (sync_commit_vtab && !still_valid && state->coordinator.autocommit() &&
        state->coordinator.pending_completion() != TransactionCompletionKind::Commit) {
      session_detail::RollbackVirtualTableTransaction(state->vtab_tx, state->registrations);
    }
    if (!still_valid) {
      if (pending_changes.has_value()) {
        state->changes = 0;
      }
      DiscardPendingCompletion();
    }
    return succeeded;
  }
  if (is_write_commit) {
    ++state->mutation_generation;
    const bool may_touch_shadow = sync_commit_vtab || [&]() noexcept {
      if (shadow_mutation_override.has_value()) {
        return *shadow_mutation_override;
      }
      if (cold != nullptr && !cold->returning_rows.empty()) {
        return cold->returning_may_touch_shadow;
      }
      return execution == nullptr || (cold != nullptr && cold->has_any_command()) ||
             state->foreign_keys || state->registrations.MayTouchShadowTables(*execution->program);
    }();
    if (may_touch_shadow) {
      ++state->shadow_vtab_mutation_generation;
    }
  }
  if (pending_changes.has_value()) {
    state->changes = *pending_changes;
    state->total_changes += *pending_changes;
  }
  if (!state->coordinator.autocommit() || state->coordinator.active_write_statement_count() > 0U ||
      state->attached_dbs.HasAnyActiveWriteStatement()) {
    if (pending_deferred_fk.has_value()) {
      state->deferred_fk_violations += *pending_deferred_fk;
    }
    if (pending_deferred_imm_fk.has_value()) {
      state->deferred_imm_fk_violations += *pending_deferred_imm_fk;
    }
  }
  if (is_write_commit && state->coordinator.autocommit() &&
      state->coordinator.active_write_statement_count() == 0U &&
      !state->attached_dbs.HasAnyActiveWriteStatement()) {
    if (sync_commit_vtab) {
      session_detail::CommitVirtualTableTransaction(state->vtab_tx, state->registrations);
    }
    state->ResetTransactionForeignKeyState();
    if (state->pager->journal_mode() == JournalMode::Wal) {
      session_detail::InvokeWalHookIfSet(state->tx_hooks, "main",
                                         static_cast<int>(state->pager->page_count()));
    }
  }
  DiscardPendingCompletion();
  return {};
}

Error WriteStatement::Impl::FormatTransactionError(Error error) const {
  return SqlTransactionError(std::move(error));
}

Result<WriteStep> WriteStatement::Impl::ContinueFailedRollback() {
  auto continued = HasActiveStatement() ? RollbackActiveStatement() : state->coordinator.Rollback();
  if (state != nullptr && state->coordinator.autocommit()) {
    state->ResetTransactionForeignKeyState(true);
    ++state->shadow_vtab_mutation_generation;
  }
  if (!continued.has_value()) {
    return last_error.has_value()
               ? Result<WriteStep>{std::unexpected(
                     CombineErrors(*last_error, continued.error(), "transaction rollback cleanup"))}
               : Result<WriteStep>{std::unexpected(std::move(continued.error()))};
  }
  return std::unexpected(last_error.has_value() ? *last_error : Error::OutOfMemory());
}

Result<WriteStep> WriteStatement::Impl::Step() {
  if (!valid()) {
    return std::unexpected(Error::Misuse("cannot step a finalized writable statement"));
  }
  if (lifecycle == StatementState::Row && execution != nullptr &&
      (cold == nullptr || !cold->has_non_data_row_command())) {
    return session_detail::StepDataStatement(*this, false);
  }
  if (lifecycle == StatementState::Ready && execution != nullptr &&
      (cold == nullptr || !cold->has_non_data_step_command())) {
    auto cleaned = state->CleanupPreparation();
    if (!cleaned.has_value()) {
      return Fail(std::move(cleaned.error()));
    }
    bool prepared_fast = false;
    if (execution->vm.schema_expired() ||
        execution->program->schema_version().generation <= state->expired_catalog_generation ||
        compiled_fk_config_generation != state->fk_config_generation ||
        compiled_registration_generation != state->registrations.generation()) {
      if (!state->coordinator.pending_completion().has_value()) {
        auto recompiled = Recompile();
        if (!recompiled.has_value()) {
          return Fail(std::move(recompiled.error()));
        }
        prepared_fast = true;
      }
    }
    return session_detail::StepDataStatement(*this, prepared_fast);
  }
  bool retrying_transaction_cleanup = false;
  bool prepared_before_entry = false;
  if (lifecycle != StatementState::Row &&
      (lifecycle == StatementState::Done || lifecycle == StatementState::Error)) {
    const auto completion = state->coordinator.pending_completion();
    const bool has_tx = cold != nullptr && cold->transaction.has_value();
    if (lifecycle == StatementState::Error && completion == TransactionCompletionKind::Rollback &&
        (cold == nullptr || !cold->transaction.has_value() ||
         !std::holds_alternative<BoundRollbackTransaction>(*cold->transaction))) {
      return ContinueFailedRollback();
    }
    if (lifecycle == StatementState::Error && has_tx && completion.has_value()) {
      last_error.reset();
      lifecycle = StatementState::Ready;
      retrying_transaction_cleanup = true;
    } else {
      auto reset = ResetForReexecution(false);
      if (!reset.has_value()) {
        return Fail(std::move(reset.error()));
      }
    }
  }
  if (lifecycle == StatementState::Ready) {
    if (!retrying_transaction_cleanup) {
      auto cleaned = state->CleanupPreparation();
      if (!cleaned.has_value()) {
        return Fail(std::move(cleaned.error()));
      }
      if (execution != nullptr) {
        if (!state->coordinator.pending_completion().has_value() &&
            (execution->vm.schema_expired() ||
             execution->program->schema_version().generation <= state->expired_catalog_generation ||
             compiled_fk_config_generation != state->fk_config_generation ||
             compiled_registration_generation != state->registrations.generation())) {
          auto recompiled = Recompile();
          if (!recompiled.has_value()) {
            return Fail(std::move(recompiled.error()));
          }
          prepared_before_entry = true;
        }
      } else if (cold != nullptr) {
        const auto required_version = [&]() -> std::optional<CatalogVersion> {
          if (cold->triggered != nullptr) {
            return cold->triggered->required_catalog_version;
          }
          if (cold->alter.has_value()) {
            return cold->alter->required_catalog_version;
          }
          if (cold->create_vtab.has_value()) {
            return cold->create_vtab->required_catalog_version;
          }
          if (cold->vtab_mutation != nullptr) {
            return cold->vtab_mutation->required_catalog_version;
          }
          if (cold->drop_object.has_value()) {
            return cold->drop_object->required_catalog_version;
          }
          if (cold->reindex.has_value()) {
            return cold->reindex->required_catalog_version;
          }
          if (cold->ctas.has_value()) {
            return cold->ctas->required_catalog_version;
          }
          if (cold->explain.has_value()) {
            return cold->explain->required_catalog_version;
          }
          return std::nullopt;
        }();
        if (cold->explain.has_value() && !state->coordinator.pending_completion().has_value() &&
            state->catalog_initialized && state->catalog != nullptr) {
          auto changed = session_detail::CheckPrepareSchema(
              *state->pager, state->catalog, state->catalog_initialized, state->prepare_read);
          if (!changed.has_value()) {
            return Fail(std::move(changed.error()));
          }
          if (!state->attached_dbs.empty() && state->catalog_initialized) {
            if (auto ex_begun = state->attached_dbs.BeginPrepareReads(); !ex_begun.has_value()) {
              return Fail(std::move(ex_begun.error()));
            }
            const bool ex_changed = state->attached_dbs.NeedsCatalogReload();
            if (auto ex_done = state->attached_dbs.FinishPrepareReads(); !ex_done.has_value()) {
              return Fail(std::move(ex_done.error()));
            }
            if (ex_changed) {
              state->catalog_initialized = false;
            }
          }
        }
        if (required_version.has_value() && !state->coordinator.pending_completion().has_value() &&
            (!state->catalog_initialized || state->catalog == nullptr ||
             *required_version != state->catalog->version() ||
             ((cold->triggered != nullptr || cold->ctas.has_value() ||
               cold->vtab_mutation != nullptr || cold->explain.has_value()) &&
              compiled_fk_config_generation != state->fk_config_generation) ||
             compiled_registration_generation != state->registrations.generation())) {
          auto recompiled = Recompile();
          if (!recompiled.has_value()) {
            return Fail(std::move(recompiled.error()));
          }
          prepared_before_entry = true;
        }
      }
      if (cold != nullptr && cold->transaction.has_value()) {
        const auto pending = state->coordinator.pending_completion();
        const bool completes_transaction =
            std::holds_alternative<BoundCommitTransaction>(*cold->transaction) ||
            std::holds_alternative<BoundRollbackTransaction>(*cold->transaction) ||
            std::holds_alternative<BoundReleaseSavepoint>(*cold->transaction) ||
            (pending == TransactionCompletionKind::Commit &&
             std::holds_alternative<BoundRollbackToSavepoint>(*cold->transaction));
        if (!completes_transaction && pending.has_value()) {
          auto refreshed = state->RefreshCatalog();
          if (!refreshed.has_value()) {
            return Fail(std::move(refreshed.error()));
          }
        }
      }
    }
    if (authorized_noop) {
      lifecycle = StatementState::Done;
      return WriteStep::Done;
    }
    if (cold != nullptr && cold->explain.has_value()) {
      cold->explain_row_index = 0U;
      if (cold->explain->rows.empty()) {
        lifecycle = StatementState::Done;
        return WriteStep::Done;
      }
      lifecycle = StatementState::Row;
      return WriteStep::Row;
    }
    if (execution == nullptr) {
      if (auto prog = session_detail::CheckNonVmProgressHook(state->progress_handler);
          !prog.has_value()) {
        return Fail(std::move(prog.error()));
      }
    }
    if (cold != nullptr && cold->pragma.has_value()) {
      cold->pragma_rows.clear();
      cold->pragma_row_index = 0U;
      if (cold->pragma->has_argument && (cold->pragma->kind == BoundPragmaKind::UserVersion ||
                                         cold->pragma->kind == BoundPragmaKind::SchemaVersion ||
                                         cold->pragma->kind == BoundPragmaKind::ApplicationId)) {
        return StepPragmaHeaderWrite();
      }
      if ((cold->pragma->has_argument && cold->pragma->kind == BoundPragmaKind::AutoVacuum) ||
          cold->pragma->kind == BoundPragmaKind::IncrementalVacuum) {
        return StepPragmaAutoVacuumWrite();
      }
      if (cold->pragma->kind == BoundPragmaKind::Optimize) {
        if (auto refreshed = state->RefreshCatalog(); !refreshed.has_value()) {
          return Fail(std::move(refreshed.error()));
        }
        auto targets = session_detail::CollectOptimizeTargets(
            *cold->pragma, session_detail::OptimizeContext{
                               .pager = state->pager,
                               .database = state->database,
                               .coordinator = &state->coordinator,
                               .catalog = state->catalog,
                               .touched_tables = state->touched_tables,
                           });
        if (!targets.has_value()) {
          return Fail(std::move(targets.error()));
        }
        if (session_detail::IsPragmaOptimizeDebugOnly(*cold->pragma)) {
          cold->pragma_rows = session_detail::FormatOptimizeDebugRows(*targets);
          lifecycle = cold->pragma_rows.empty() ? StatementState::Done : StatementState::Row;
          return cold->pragma_rows.empty() ? WriteStep::Done : WriteStep::Row;
        }
        if (!state->read_only) {
          WriteSession self{state};
          if (auto st = session_detail::RunOptimizeAnalyzeTargets(self, *targets);
              !st.has_value()) {
            return Fail(std::move(st.error()));
          }
        }
        lifecycle = StatementState::Done;
        return WriteStep::Done;
      }
      const auto reg_snap = state->registrations.snapshot();
      const session_detail::PragmaExecutionContext pragma_ctx =
          state->MakePragmaContext(reg_snap.get());
      auto executed = session_detail::ExecutePragma(*cold->pragma, pragma_ctx);
      if (!executed.has_value()) {
        return Fail(std::move(executed.error()));
      }
      cold->pragma_rows = std::move(*executed);
      if (cold->pragma_rows.empty()) {
        lifecycle = StatementState::Done;
        return WriteStep::Done;
      }
      lifecycle = StatementState::Row;
      return WriteStep::Row;
    }
    if (cold != nullptr && cold->transaction.has_value()) {
      const bool is_rollback = std::holds_alternative<BoundRollbackTransaction>(*cold->transaction);
      if (!is_rollback && state->interrupted.load(std::memory_order_acquire)) {
        return Fail(Error::Create(ErrorCode::Interrupted, "transaction command was interrupted"));
      }
      auto executed = ExecuteTransactionCommand();
      if (!executed.has_value()) {
        return FailAndRollback(std::move(executed.error()));
      }
      if (is_rollback && !state->coordinator.statement_active() &&
          !state->attached_dbs.HasAnyActiveStatement()) {
        state->interrupted.store(false, std::memory_order_release);
      }
      lifecycle = StatementState::Done;
      return WriteStep::Done;
    }
  }

  if (cold != nullptr) {
    if (cold->explain.has_value() && lifecycle == StatementState::Row) {
      ++cold->explain_row_index;
      if (cold->explain_row_index < cold->explain->rows.size()) {
        return WriteStep::Row;
      }
      lifecycle = StatementState::Done;
      return WriteStep::Done;
    }
    if (cold->pragma.has_value() && lifecycle == StatementState::Row) {
      ++cold->pragma_row_index;
      if (cold->pragma_row_index < cold->pragma_rows.size()) {
        return WriteStep::Row;
      }
      lifecycle = StatementState::Done;
      return WriteStep::Done;
    }
    if (cold->triggered != nullptr) {
      if (lifecycle == StatementState::Row) {
        ++cold->returning_row_index;
        if (cold->returning_row_index < cold->returning_rows.size()) {
          return WriteStep::Row;
        }
        if (success_pending) {
          auto completed = CompletePendingSuccess();
          if (!completed.has_value()) {
            return Fail(std::move(completed.error()));
          }
        }
        lifecycle = StatementState::Done;
        return WriteStep::Done;
      }
      return StepTriggered(prepared_before_entry);
    }
    if (cold->alter.has_value()) {
      return StepAlterTable(prepared_before_entry);
    }
    if (cold->create_vtab.has_value()) {
      return StepCreateVirtualTable(prepared_before_entry);
    }
    if (cold->vtab_mutation != nullptr) {
      return StepVirtualTableMutation(prepared_before_entry);
    }
    if (cold->drop_object.has_value()) {
      return StepDropObject(prepared_before_entry);
    }
    if (cold->temp_ddl.has_value()) {
      return StepTempSchemaDdl(prepared_before_entry);
    }
    if (cold->reindex.has_value()) {
      return StepReindex(prepared_before_entry);
    }
    if (cold->ctas.has_value()) {
      return StepCreateTableAsSelect(prepared_before_entry);
    }
    if (cold->attach_detach.has_value()) {
      return StepAttachDetach();
    }
    if (cold->vacuum.has_value()) {
      return StepVacuum();
    }
  }

  return session_detail::StepDataStatement(*this, prepared_before_entry);
}

Status WriteStatement::Impl::ReprepareAfterSchemaError(const Error& primary) {
  if (HasActiveStatement() || state->coordinator.pending_completion().has_value()) {
    return std::unexpected(primary);
  }
  auto reset = ResetForReexecution(false);
  if (!reset.has_value()) {
    return std::unexpected(CombineErrors(primary, reset.error(), "runtime execution reset"));
  }
  auto cleanup = state->CleanupPreparation();
  if (!cleanup.has_value()) {
    return std::unexpected(CombineErrors(primary, cleanup.error(), "runtime preparation cleanup"));
  }
  return Recompile();
}

Status WriteStatement::Impl::ResetForReexecution(bool report_previous_error) {
  if (lifecycle == StatementState::Done && !HasActiveStatement() && !success_pending &&
      execution != nullptr &&
      (cold == nullptr || (cold->pragma_rows.empty() && cold->returning_rows.empty()))) {
    if (!execution->vm.TryResetFast()) {
      auto reset = execution->vm.Reset();
      if (!reset.has_value()) {
        return reset;
      }
    }
    lifecycle = StatementState::Ready;
    candidate_generation.reset();
    return {};
  }
  const bool had_active = HasActiveStatement() || lifecycle == StatementState::Row;
  deferred_done_after_fast_step = false;
  std::optional<Error> previous;
  if (lifecycle == StatementState::Error && last_error.has_value()) {
    previous = std::move(last_error);
    last_error.reset();
  }
  if (execution != nullptr) {
    auto reset = execution->vm.Reset();
    if (!reset.has_value()) {
      return previous.has_value()
                 ? Status{std::unexpected(CombineErrors(*previous, reset.error(), "VM reset"))}
                 : reset;
    }
  }
  if (success_pending) {
    auto completed = CompletePendingSuccess();
    if (!completed.has_value()) {
      return previous.has_value()
                 ? Status{std::unexpected(
                       CombineErrors(*previous, completed.error(), "statement completion retry"))}
                 : completed;
    }
  } else {
    auto rolled_back = RollbackActiveStatement();
    if (!rolled_back.has_value()) {
      return previous.has_value()
                 ? Status{std::unexpected(
                       CombineErrors(*previous, rolled_back.error(), "statement reset rollback"))}
                 : rolled_back;
    }
  }
  if (had_active && !state->coordinator.statement_active()) {
    state->interrupted.store(false, std::memory_order_release);
  }
  lifecycle = StatementState::Ready;
  candidate_generation.reset();
  if (cold != nullptr) {
    cold->pragma_rows.clear();
    cold->pragma_row_index = 0U;
    cold->explain_row_index = 0U;
    cold->returning_rows.clear();
    cold->returning_row_index = 0U;
    cold->returning_may_touch_shadow = true;
  }
  if (report_previous_error && previous.has_value()) {
    return std::unexpected(std::move(*previous));
  }
  return {};
}

Status WriteStatement::Impl::Reset() {
  if (!valid()) {
    return std::unexpected(Error::Misuse("cannot reset a finalized writable statement"));
  }
  return ResetForReexecution(true);
}

Status WriteStatement::Impl::Finalize(std::shared_ptr<WriteSession::State>* released_state) {
  if (lifecycle == StatementState::Finalized) {
    return {};
  }
  if (lifecycle == StatementState::Done && fast_step_eligible && !HasActiveStatement() &&
      !success_pending && execution != nullptr && cold == nullptr &&
      cache_slot == session_detail::PreparedReadCache::kNoSlot && !deferred_done_after_fast_step) {
    if (state != nullptr && state->recycled_vm.empty()) {
      state->recycled_vm = std::move(execution->vm).ReleaseStorageForReuse();
    }
    std::shared_ptr<BytecodeProgram> program_to_recycle;
    if (state != nullptr && state->recycled_program.empty()) {
      program_to_recycle = std::move(execution->program);
    }
    execution.reset();
    if (program_to_recycle != nullptr) {
      state->recycled_program.TryRecycle(program_to_recycle);
    }
    parameter_names.clear();
    sql.clear();
    lifecycle = StatementState::Finalized;
    fast_step_eligible = false;
    if (released_state != nullptr) {
      *released_state = std::move(state);
    } else {
      state.reset();
    }
    return {};
  }
  const bool had_active = HasActiveStatement() || lifecycle == StatementState::Row;
  deferred_done_after_fast_step = false;
  std::optional<Error> error;
  if (lifecycle == StatementState::Error && last_error.has_value()) {
    error = std::move(last_error);
    last_error.reset();
  }
  if (execution != nullptr) {
    auto reset = execution->vm.Reset();
    if (!reset.has_value()) {
      error = error.has_value()
                  ? std::optional<Error>{CombineErrors(*error, reset.error(), "VM reset")}
                  : std::optional<Error>{std::move(reset.error())};
    }
  }
  if (success_pending) {
    auto completed = CompletePendingSuccess();
    if (!completed.has_value()) {
      error = error.has_value() ? std::optional<Error>{CombineErrors(*error, completed.error(),
                                                                     "statement completion retry")}
                                : std::optional<Error>{std::move(completed.error())};
    }
  } else {
    auto rolled_back = RollbackActiveStatement();
    if (!rolled_back.has_value()) {
      error = error.has_value() ? std::optional<Error>{CombineErrors(*error, rolled_back.error(),
                                                                     "finalize rollback")}
                                : std::optional<Error>{std::move(rolled_back.error())};
    }
  }
  if (had_active && state != nullptr && !state->coordinator.statement_active()) {
    state->interrupted.store(false, std::memory_order_release);
  }
  if (!error.has_value() && execution != nullptr && state != nullptr &&
      cache_slot != session_detail::PreparedReadCache::kNoSlot) {
    state->prepared_cache.TryRecycle(cache_slot, std::move(execution), state->catalog_generation,
                                     state->registrations.generation());
  }
  if (!error.has_value() && execution != nullptr && state != nullptr &&
      state->recycled_vm.empty()) {
    state->recycled_vm = std::move(execution->vm).ReleaseStorageForReuse();
  }
  std::shared_ptr<BytecodeProgram> program_to_recycle;
  if (!error.has_value() && execution != nullptr && state != nullptr &&
      cache_slot == session_detail::PreparedReadCache::kNoSlot && state->recycled_program.empty()) {
    program_to_recycle = std::move(execution->program);
  }
  cache_slot = session_detail::PreparedReadCache::kNoSlot;
  execution.reset();
  if (program_to_recycle != nullptr) {
    state->recycled_program.TryRecycle(program_to_recycle);
  }
  cold.reset();
  extra_statements.Discard();
  parameter_names.clear();
  sql.clear();
  lifecycle = StatementState::Finalized;
  fast_step_eligible = false;
  if (released_state != nullptr && !error.has_value()) {
    *released_state = std::move(state);
  } else {
    state.reset();
  }
  if (error.has_value()) {
    return std::unexpected(std::move(*error));
  }
  return {};
}

Error WriteStatement::Impl::FailForOutOfMemory(bool executing_statement) noexcept {
  Error error = Error::OutOfMemory();
  if (executing_statement &&
      ((execution != nullptr && execution->program->mutation_result().publishes_changes &&
        !execution->vm.schema_expired()) ||
       (cold != nullptr && cold->triggered != nullptr))) {
    state->changes = 0;
  }
  if (state != nullptr) {
    session_detail::CleanupPreparationAfterAllocationFailure(*state);
  }
  try {
    if (execution != nullptr) {
      [[maybe_unused]] const Status reset = execution->vm.Reset();
    }
    if (HasActiveStatement() ||
        (executing_statement && cold != nullptr && cold->transaction.has_value())) {
      const Status rolled_back = RollbackActiveStatement(ErrorCode::OutOfMemory);
      if (!rolled_back.has_value()) {
        error = CombineErrors(error, rolled_back.error(), "statement rollback");
      }
      active_statement.reset();
      active_fast_statement.reset();
    }
    last_error = error;
  } catch (const std::bad_alloc&) {
    error = Error::OutOfMemory();
    last_error = Error::OutOfMemory();
  } catch (const std::length_error&) {
    error = Error::OutOfMemory();
    last_error = Error::OutOfMemory();
  }
  if (cold != nullptr) {
    cold->returning_rows.clear();
    cold->returning_row_index = 0U;
    cold->returning_may_touch_shadow = true;
  }
  lifecycle = StatementState::Error;
  return error;
}

void WriteStatement::Impl::FinalizeNoThrow(
    std::shared_ptr<WriteSession::State>* released_state) noexcept {
  if (lifecycle == StatementState::Finalized) {
    return;
  }
  const bool had_active = HasActiveStatement() || lifecycle == StatementState::Row;
  deferred_done_after_fast_step = false;
  try {
    if (execution != nullptr && (had_active || execution->vm.state() != VmState::Ready)) {
      [[maybe_unused]] const Status reset = execution->vm.Reset();
    }
    if (success_pending) {
      [[maybe_unused]] const Status completed = CompletePendingSuccess();
    } else {
      if (!extra_statements.empty()) [[unlikely]] {
        [[maybe_unused]] const Status ex_rb = extra_statements.Rollback(ErrorCode::Generic);
      }
      if (active_fast_statement.has_value()) {
        [[maybe_unused]] const Status rolled_back =
            state->coordinator.RollbackFastStatement(active_fast_statement->token);
      } else if (active_statement.has_value()) {
        [[maybe_unused]] const Status rolled_back = active_statement->Rollback();
      }
    }
  } catch (const std::bad_alloc&) {
    return;
  } catch (const std::length_error&) {
    return;
  }
  if (had_active && state != nullptr && !state->coordinator.statement_active()) {
    state->interrupted.store(false, std::memory_order_release);
  }
  active_statement.reset();
  active_fast_statement.reset();
  if (execution != nullptr && state != nullptr &&
      cache_slot != session_detail::PreparedReadCache::kNoSlot) {
    state->prepared_cache.TryRecycle(cache_slot, std::move(execution), state->catalog_generation,
                                     state->registrations.generation());
  }
  if (execution != nullptr && state != nullptr && state->recycled_vm.empty()) {
    state->recycled_vm = std::move(execution->vm).ReleaseStorageForReuse();
  }
  std::shared_ptr<BytecodeProgram> program_to_recycle;
  if (execution != nullptr && state != nullptr &&
      cache_slot == session_detail::PreparedReadCache::kNoSlot && state->recycled_program.empty()) {
    program_to_recycle = std::move(execution->program);
  }
  cache_slot = session_detail::PreparedReadCache::kNoSlot;
  execution.reset();
  if (program_to_recycle != nullptr) {
    state->recycled_program.TryRecycle(program_to_recycle);
  }
  if (cold != nullptr) [[unlikely]] {
    cold.reset();
  }
  if (!extra_statements.empty()) [[unlikely]] {
    extra_statements.Discard();
  }
  if (!parameter_names.empty()) {
    parameter_names.clear();
  }
  sql.clear();
  if (last_error.has_value()) [[unlikely]] {
    last_error.reset();
  }
  lifecycle = StatementState::Finalized;
  fast_step_eligible = false;
  if (released_state != nullptr) {
    *released_state = std::move(state);
  } else {
    state.reset();
  }
}

void WriteStatement::Impl::TryRecycle(std::shared_ptr<WriteSession::State>& pool_state,
                                      std::unique_ptr<WriteStatement::Impl>& impl) noexcept {
  if (pool_state != nullptr && impl != nullptr && pool_state->recycled_statement == nullptr &&
      impl->lifecycle == StatementState::Finalized && impl->state == nullptr &&
      impl->execution == nullptr && impl->cold == nullptr && impl->sql.capacity() <= 4096U &&
      impl->parameter_names.capacity() <= 64U) {
    pool_state->recycled_statement = std::move(impl);
  }
}

WriteStatement::WriteStatement(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

WriteStatement::WriteStatement(WriteStatement&& other) noexcept
    : impl_(std::move(other.impl_)), finalized_(std::exchange(other.finalized_, false)) {}

WriteStatement& WriteStatement::operator=(WriteStatement&& other) noexcept {
  if (this != &other) {
    if (impl_ != nullptr) {
      std::shared_ptr<WriteSession::State> pool_state;
      impl_->FinalizeNoThrow(&pool_state);
      Impl::TryRecycle(pool_state, impl_);
      impl_.reset();
    }
    impl_ = std::move(other.impl_);
    finalized_ = std::exchange(other.finalized_, false);
  }
  return *this;
}

WriteStatement::~WriteStatement() {
  if (impl_ != nullptr) {
    std::shared_ptr<WriteSession::State> pool_state;
    impl_->FinalizeNoThrow(&pool_state);
    Impl::TryRecycle(pool_state, impl_);
  }
}

bool WriteStatement::valid() const noexcept { return impl_ != nullptr && impl_->valid(); }

Utf8View WriteStatement::sql() const noexcept {
  return valid() ? Utf8View{impl_->sql} : Utf8View{};
}

Result<std::string> WriteStatement::ExpandedSql(bool treat_bindings_as_null) const {
  if (!valid()) {
    return std::unexpected(Error::Misuse("cannot expand SQL for a finalized writable statement"));
  }
  std::span<const SqlValue> bindings{};
  if (!treat_bindings_as_null) {
    if (impl_->execution != nullptr) {
      bindings = impl_->execution->vm.bindings();
    } else if (impl_->cold != nullptr) {
      if (impl_->cold->triggered != nullptr) {
        bindings = impl_->cold->triggered_parameters;
      } else if (impl_->cold->vtab_mutation != nullptr) {
        bindings = impl_->cold->vtab_parameters;
      } else if (impl_->cold->ctas.has_value()) {
        bindings = impl_->cold->ctas_parameters;
      } else if (impl_->cold->explain.has_value()) {
        bindings = impl_->cold->explain->parameters;
      }
    }
  }
  return session_detail::ExpandStatementSql(impl_->sql, impl_->parameter_names, bindings);
}

int WriteStatement::explain_mode() const noexcept {
  if (!valid()) {
    return 0;
  }
  if (impl_->cold != nullptr && impl_->cold->explain.has_value()) {
    return static_cast<int>(impl_->cold->explain->mode);
  }
  return session_detail::DetectExplainMode(impl_->sql);
}

bool WriteStatement::read_only() const noexcept {
  if (!valid()) {
    return true;
  }
  const auto* const cold = impl_->cold.get();
  if (cold != nullptr) {
    if (cold->explain.has_value()) {
      return cold->explain->inner_read_only;
    }
    if (cold->triggered != nullptr || cold->vtab_mutation != nullptr || cold->alter.has_value() ||
        cold->create_vtab.has_value() || cold->drop_object.has_value() ||
        cold->temp_ddl.has_value() || cold->reindex.has_value() || cold->ctas.has_value() ||
        cold->vacuum.has_value()) {
      return false;
    }
  }
  if (impl_->execution != nullptr) {
    return impl_->execution->program->read_only();
  }
  if (cold != nullptr && cold->pragma.has_value()) {
    const BoundPragmaKind kind = cold->pragma->kind;
    if (kind == BoundPragmaKind::WalCheckpoint || kind == BoundPragmaKind::IncrementalVacuum) {
      return false;
    }
    if (kind == BoundPragmaKind::Optimize) {
      return session_detail::IsPragmaOptimizeDebugOnly(*cold->pragma);
    }
    if (!cold->pragma->has_argument) {
      return true;
    }
    return kind != BoundPragmaKind::UserVersion && kind != BoundPragmaKind::SchemaVersion &&
           kind != BoundPragmaKind::ApplicationId && kind != BoundPragmaKind::JournalMode &&
           kind != BoundPragmaKind::AutoVacuum;
  }
  return true;
}

bool WriteStatement::busy() const noexcept {
  return valid() && impl_->lifecycle == StatementState::Row;
}

std::size_t WriteStatement::parameter_count() const noexcept {
  return valid() ? impl_->parameter_names.size() : 0U;
}

std::optional<std::string_view> WriteStatement::parameter_name(
    std::size_t parameter_index_value) const noexcept {
  if (!valid() || parameter_index_value == 0U ||
      parameter_index_value > impl_->parameter_names.size()) {
    return std::nullopt;
  }
  const auto& name = impl_->parameter_names[parameter_index_value - 1U];
  return name.has_value() ? std::optional<std::string_view>{*name} : std::nullopt;
}

std::size_t WriteStatement::parameter_index(std::string_view name) const noexcept {
  if (!valid()) {
    return 0U;
  }
  for (std::size_t index = 0; index < impl_->parameter_names.size(); ++index) {
    if (impl_->parameter_names[index] == name) {
      return index + 1U;
    }
  }
  return 0U;
}

std::span<const ResultColumnMetadata> WriteStatement::result_columns() const noexcept {
  if (!valid()) {
    return {};
  }
  const auto* const cold = impl_->cold.get();
  if (cold != nullptr &&
      (cold->ctas.has_value() || cold->attach_detach.has_value() || cold->vacuum.has_value())) {
    return {};
  }
  if (impl_->execution != nullptr) {
    return impl_->execution->program->result_columns();
  }
  if (cold != nullptr) {
    if (cold->triggered != nullptr && !cold->triggered->returning_columns.empty()) {
      return cold->triggered->returning_columns;
    }
    if (cold->pragma.has_value() && !cold->pragma_columns.empty()) {
      return cold->pragma_columns;
    }
    if (cold->explain.has_value()) {
      return cold->explain->columns;
    }
  }
  return {};
}

std::uint64_t WriteStatement::metadata_version() const noexcept {
  return valid() ? impl_->metadata_version : 0U;
}

std::uint64_t WriteStatement::reprepare_count() const noexcept {
  return valid() ? impl_->reprepare_count : 0U;
}

std::size_t WriteStatement::memory_used_bytes() const noexcept {
  if (!valid()) {
    return 0U;
  }
  std::size_t bytes = sizeof(Impl) + impl_->sql.capacity();
  if (impl_->cold != nullptr) {
    bytes += sizeof(session_detail::ColdCommandState);
  }
  if (impl_->execution != nullptr && impl_->execution->program != nullptr) {
    bytes += impl_->execution->program->verification_metrics().owned_bytes;
  }
  return bytes;
}

std::span<const SqlValue> WriteStatement::row() const noexcept {
  if (!valid()) {
    return {};
  }
  const auto* const cold = impl_->cold.get();
  if (cold != nullptr &&
      (cold->ctas.has_value() || cold->attach_detach.has_value() || cold->vacuum.has_value())) {
    return {};
  }
  if (impl_->execution != nullptr) {
    return impl_->execution->vm.row();
  }
  if (cold != nullptr && impl_->lifecycle == StatementState::Row) {
    if (cold->triggered != nullptr && cold->returning_row_index < cold->returning_rows.size()) {
      return cold->returning_rows[cold->returning_row_index];
    }
    if (cold->pragma.has_value() && cold->pragma_row_index < cold->pragma_rows.size()) {
      return cold->pragma_rows[cold->pragma_row_index];
    }
    if (cold->explain.has_value() && cold->explain_row_index < cold->explain->rows.size()) {
      return cold->explain->rows[cold->explain_row_index];
    }
  }
  return {};
}

Status WriteStatement::BindInt64(std::size_t parameter_index_value, std::int64_t value) {
  if (TryBindInt64Fast(parameter_index_value, value)) {
    return {};
  }
  try {
    if (!valid()) {
      return std::unexpected(Error::Misuse("cannot bind a finalized writable statement"));
    }
    if (impl_->lifecycle != StatementState::Ready) {
      return std::unexpected(
          Error::Misuse("parameters can only be bound while a statement is ready"));
    }
    if (parameter_index_value == 0U || parameter_index_value > impl_->parameter_names.size()) {
      return std::unexpected(
          Error::Create(ErrorCode::OutOfRange, "parameter index is out of range"));
    }
    if (impl_->execution != nullptr && (impl_->cold == nullptr || !impl_->cold->ctas.has_value())) {
      return impl_->execution->vm.BindInt64(
          ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
    }
    return Bind(parameter_index_value, SqlValue::Integer(value));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

bool WriteStatement::TryBindInt64Fast(std::size_t parameter_index_value,
                                      std::int64_t value) noexcept {
  if (impl_ == nullptr || !impl_->valid() || impl_->lifecycle != StatementState::Ready ||
      impl_->execution == nullptr || (impl_->cold != nullptr && impl_->cold->ctas.has_value()) ||
      parameter_index_value == 0U || parameter_index_value > impl_->parameter_names.size()) {
    return false;
  }
  return impl_->execution->vm.TryBindInt64Fast(
      ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
}

bool WriteStatement::TryBindTextFast(std::size_t parameter_index_value,
                                     std::string_view text) noexcept {
  if (impl_ == nullptr || !impl_->valid() || impl_->lifecycle != StatementState::Ready ||
      impl_->execution == nullptr || (impl_->cold != nullptr && impl_->cold->ctas.has_value()) ||
      parameter_index_value == 0U || parameter_index_value > impl_->parameter_names.size()) {
    return false;
  }
  const int max_len = impl_->state->limits.Get(WriteSession::LimitId::Length);
  if (max_len < 0 || text.size() > static_cast<std::size_t>(max_len)) [[unlikely]] {
    return false;
  }
  return impl_->execution->vm.TryBindTextFast(
      ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), text);
}

Status WriteStatement::Bind(std::size_t parameter_index_value, const SqlValue& value) {
  if (impl_ != nullptr && impl_->lifecycle == StatementState::Ready && impl_->cold == nullptr &&
      impl_->execution != nullptr && parameter_index_value > 0U &&
      parameter_index_value <= impl_->parameter_names.size()) [[likely]] {
    const ParameterId pid(static_cast<std::uint32_t>(parameter_index_value - 1U));
    if (const auto iv = value.integer_value(); iv.has_value()) [[likely]] {
      if (impl_->execution->vm.TryBindInt64Fast(pid, *iv)) [[likely]] {
        return {};
      }
    } else if (value.subtype() == 0U) {
      if (const auto tv = value.text_value();
          tv.has_value() && impl_->execution->vm.TryBindTextFast(pid, tv->bytes())) [[likely]] {
        return {};
      }
    }
  }
  try {
    if (!valid()) {
      return std::unexpected(Error::Misuse("cannot bind a finalized writable statement"));
    }
    if (impl_->lifecycle != StatementState::Ready) {
      return std::unexpected(
          Error::Misuse("parameters can only be bound while a statement is ready"));
    }
    if (parameter_index_value == 0U || parameter_index_value > impl_->parameter_names.size()) {
      return std::unexpected(
          Error::Create(ErrorCode::OutOfRange, "parameter index is out of range"));
    }
    auto* const cold = impl_->cold.get();
    if (cold == nullptr && impl_->execution != nullptr) [[likely]] {
      return impl_->execution->vm.Bind(
          ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
    }
    if (impl_->execution == nullptr &&
        (cold == nullptr || (cold->triggered == nullptr && cold->vtab_mutation == nullptr &&
                             !cold->ctas.has_value() && !cold->explain.has_value()))) {
      return std::unexpected(Error::Misuse("statement does not accept parameter bindings"));
    }
    if (cold != nullptr) {
      if (cold->explain.has_value()) {
        if (parameter_index_value - 1U < cold->explain->parameters.size()) {
          cold->explain->parameters[parameter_index_value - 1U] = value.Clone();
        }
        return {};
      }
      if (cold->vtab_mutation != nullptr) {
        if (parameter_index_value - 1U < cold->vtab_parameters.size()) {
          cold->vtab_parameters[parameter_index_value - 1U] = value.Clone();
        }
        return {};
      }
      if (cold->ctas.has_value()) {
        if (parameter_index_value - 1U < cold->ctas_parameters.size()) {
          cold->ctas_parameters[parameter_index_value - 1U] = value.Clone();
        }
        if (impl_->execution != nullptr) {
          return impl_->execution->vm.Bind(
              ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
        }
        return {};
      }
    }
    if (impl_->execution != nullptr) {
      return impl_->execution->vm.Bind(
          ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
    }
    if (cold != nullptr && parameter_index_value - 1U < cold->triggered_parameters.size()) {
      cold->triggered_parameters[parameter_index_value - 1U] = value.Clone();
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status WriteStatement::ClearBindings() {
  try {
    if (!valid()) {
      return std::unexpected(
          Error::Misuse("cannot clear bindings on a finalized writable statement"));
    }
    if (impl_->lifecycle != StatementState::Ready) {
      return std::unexpected(
          Error::Misuse("parameters can only be cleared while a statement is ready"));
    }
    auto* const cold = impl_->cold.get();
    if (cold != nullptr) {
      if (cold->vtab_mutation != nullptr) {
        for (SqlValue& val : cold->vtab_parameters) {
          val = SqlValue{};
        }
        return {};
      }
      if (cold->explain.has_value()) {
        for (SqlValue& val : cold->explain->parameters) {
          val = SqlValue{};
        }
        return {};
      }
      if (cold->ctas.has_value()) {
        for (SqlValue& val : cold->ctas_parameters) {
          val = SqlValue{};
        }
        if (impl_->execution != nullptr) {
          return impl_->execution->vm.ClearBindings();
        }
        return {};
      }
    }
    if (impl_->execution != nullptr) {
      return impl_->execution->vm.ClearBindings();
    }
    if (cold != nullptr) {
      for (SqlValue& val : cold->triggered_parameters) {
        val = SqlValue{};
      }
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

bool WriteStatement::Impl::TryStepFast(WriteStep& out, std::span<const SqlValue>* row_out,
                                       FastStepError* fast_err) noexcept {
  Impl& stmt = *this;
  if (!stmt.fast_step_eligible || stmt.deferred_done_after_fast_step ||
      stmt.active_statement.has_value() || stmt.pending_deferred_fk.has_value() ||
      stmt.pending_deferred_imm_fk.has_value() || stmt.execution->vm.has_pending_fast_error()) {
    return false;
  }
  auto& session = *stmt.state;
  if (session.progress_handler.callback != nullptr || session.tx_hooks.has_any_tx_hook()) {
    return false;
  }
  const BytecodeProgram& program = *stmt.execution->program;
  if (stmt.lifecycle == StatementState::Row) {
    VmStep vm_step = VmStep::Done;
    if (!stmt.execution->vm.TryStepFast(vm_step, row_out)) {
      return false;
    }
    if (vm_step == VmStep::Row) {
      out = WriteStep::Row;
      return true;
    }
    if (const auto event = stmt.execution->vm.last_insert_rowid_event(); event.has_value()) {
      session.last_insert_rowid = *event;
    }
    if (!stmt.execution->vm.TryDetachExecutionContextFast()) {
      stmt.deferred_done_after_fast_step = true;
      return false;
    }
    std::optional<Error>* const end_err = fast_err != nullptr ? &fast_err->end_error : nullptr;
    if (!stmt.active_fast_statement.has_value() ||
        (!session.coordinator.pending_completion().has_value() &&
         session.coordinator.TrySucceedStatementFast(stmt.active_fast_statement->token, end_err))) {
      if (program.mutation_result().publishes_changes) {
        const std::uint64_t ch = stmt.execution->vm.change_count();
        session.changes = ch;
        session.total_changes += ch;
      }
      if (program.transaction_access() == ProgramTransactionAccess::Write) {
        ++session.mutation_generation;
        if (session.foreign_keys || session.registrations.MayTouchShadowTables(program)) {
          ++session.shadow_vtab_mutation_generation;
        }
      }
      stmt.active_fast_statement.reset();
      stmt.lifecycle = StatementState::Done;
      out = WriteStep::Done;
      return true;
    }
    if (end_err != nullptr && end_err->has_value()) {
      stmt.success_pending = true;
      return false;
    }
    stmt.deferred_done_after_fast_step = true;
    return false;
  }
  if (stmt.lifecycle != StatementState::Ready) {
    return false;
  }
  if (session.prepare_read.active()) {
    return false;
  }
  if (session.coordinator.TakeSchemaResetRequest()) {
    session.expired_catalog_generation = session.catalog_generation;
    session.catalog_initialized = false;
  }
  if (stmt.execution->vm.schema_expired() ||
      program.schema_version().generation <= session.expired_catalog_generation ||
      stmt.compiled_fk_config_generation != session.fk_config_generation ||
      stmt.compiled_registration_generation != session.registrations.generation() ||
      session.coordinator.pending_completion().has_value() || !session.catalog_initialized) {
    return false;
  }
  const StatementAccess access = program.transaction_access() == ProgramTransactionAccess::Write
                                     ? StatementAccess::Write
                                     : StatementAccess::Read;
  const bool needs_txn = program.requires_database_snapshot() || access == StatementAccess::Write;
  if ((stmt.execution->uses_virtual_tables && session.registrations.has_shadow_tables()) ||
      (access == StatementAccess::Write && !session.vtab_tx.touched.empty())) {
    return false;
  }
  TransactionCoordinator::FastStatementToken fast_token{};
  if (needs_txn) {
    const StatementRollbackMode rollback_mode =
        (access == StatementAccess::Read ||
         program.rollback_mode() == ProgramRollbackMode::StatementScope)
            ? StatementRollbackMode::StatementScope
            : StatementRollbackMode::TransactionScope;
    const TransactionStatementOptions stmt_options{
        .access = access,
        .rollback = rollback_mode,
        .uses_statement_journal = program.uses_statement_journal(),
        .read_only = program.read_only(),
    };
    std::optional<Error>* const begin_err = fast_err != nullptr ? &fast_err->begin_error : nullptr;
    if (!session.coordinator.TryBeginStatementFast(stmt_options, fast_token, begin_err)) {
      return false;
    }
    stmt.active_fast_statement = fast_token;
  }
  const std::optional<std::uint64_t> generation{session.catalog_generation};
  bool attached_fast = false;
  if (access == StatementAccess::Write) {
    if (!stmt.active_fast_statement.has_value() || stmt.active_fast_statement->writer == nullptr) {
      return false;
    }
    const VmExecutionContext ctx = VmExecutionContext::ForWriteFast(
        *session.database, session.database->pager(), *stmt.active_fast_statement->writer,
        generation, session.temporary_storage, &session.interrupted);
    attached_fast = stmt.execution->vm.TryAttachExecutionContextFast(ctx);
  } else {
    const VmExecutionContext ctx =
        VmExecutionContext::ForReadFast(*session.database, session.database->pager(), generation,
                                        session.temporary_storage, &session.interrupted);
    attached_fast = stmt.execution->vm.TryAttachExecutionContextFast(ctx);
  }
  if (!attached_fast) {
    if (stmt.active_fast_statement.has_value()) {
      if (!session.coordinator.TrySucceedStatementFast(stmt.active_fast_statement->token)) {
        [[maybe_unused]] const Status finished =
            session.coordinator.SucceedFastStatement(stmt.active_fast_statement->token);
      }
      stmt.active_fast_statement.reset();
    }
    return false;
  }
  VmStep vm_step = VmStep::Done;
  if (!stmt.execution->vm.TryStepFast(vm_step, row_out)) {
    return false;
  }
  if (vm_step == VmStep::Row) {
    stmt.lifecycle = StatementState::Row;
    out = WriteStep::Row;
    return true;
  }
  if (const auto event = stmt.execution->vm.last_insert_rowid_event(); event.has_value()) {
    session.last_insert_rowid = *event;
  }
  if (!stmt.execution->vm.TryDetachExecutionContextFast()) {
    stmt.deferred_done_after_fast_step = true;
    return false;
  }
  std::optional<Error>* const end_err = fast_err != nullptr ? &fast_err->end_error : nullptr;
  if (!stmt.active_fast_statement.has_value() ||
      session.coordinator.TrySucceedStatementFast(stmt.active_fast_statement->token, end_err)) {
    if (program.mutation_result().publishes_changes) {
      const std::uint64_t ch = stmt.execution->vm.change_count();
      session.changes = ch;
      session.total_changes += ch;
    }
    if (access == StatementAccess::Write) {
      ++session.mutation_generation;
      if (session.foreign_keys || session.registrations.MayTouchShadowTables(program)) {
        ++session.shadow_vtab_mutation_generation;
      }
    }
    stmt.active_fast_statement.reset();
    stmt.lifecycle = StatementState::Done;
    out = WriteStep::Done;
    return true;
  }
  if (end_err != nullptr && end_err->has_value()) {
    stmt.success_pending = true;
    return false;
  }
  stmt.deferred_done_after_fast_step = true;
  return false;
}

bool WriteStatement::TryStepFast(WriteStep& out, std::span<const SqlValue>* row_out) noexcept {
  return impl_ != nullptr && impl_->TryStepFast(out, row_out);
}

Result<WriteStep> WriteStatement::Step() {
  WriteStatement::Impl::FastStepError fast_err{};
  if (impl_ != nullptr) {
    WriteStep fast_out = WriteStep::Done;
    if (impl_->TryStepFast(fast_out, nullptr, &fast_err)) {
      return fast_out;
    }
  }
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Error::Misuse(finalized_
                                               ? "cannot step a finalized writable statement"
                                               : "cannot step a moved-from writable statement"));
    }
    if (fast_err.begin_error.has_value()) {
      if (fast_err.begin_error->code() == ErrorCode::Interrupted) {
        if (!impl_->state->coordinator.statement_active() &&
            !impl_->state->attached_dbs.HasAnyActiveStatement()) {
          impl_->state->interrupted.store(false, std::memory_order_release);
        }
        return impl_->Fail(std::move(*fast_err.begin_error));
      }
      if (fast_err.begin_error->code() == ErrorCode::Busy) {
        return impl_->Fail(std::move(*fast_err.begin_error));
      }
      return impl_->FailAndRollback(std::move(*fast_err.begin_error));
    }
    if (fast_err.end_error.has_value()) {
      return impl_->Fail(std::move(*fast_err.end_error));
    }
    if (impl_->execution != nullptr && impl_->execution->vm.has_pending_fast_error()) {
      auto finished = impl_->FinishSteppedExecution(
          std::unexpected(impl_->execution->vm.TakePendingFastError()));
      if (!finished.has_value() && finished.error().code() == ErrorCode::SchemaChanged) {
        auto prepared = impl_->ReprepareAfterSchemaError(finished.error());
        if (!prepared.has_value()) {
          return impl_->Fail(std::move(prepared.error()));
        }
        return session_detail::StepDataStatement(*impl_, true);
      }
      return finished;
    }
    if (impl_->deferred_done_after_fast_step) {
      impl_->deferred_done_after_fast_step = false;
      return impl_->FinishSteppedExecution(VmStep::Done);
    }
    if (impl_->valid() && impl_->lifecycle == StatementState::Row && impl_->execution != nullptr &&
        (impl_->cold == nullptr || !impl_->cold->has_non_data_row_command())) {
      auto stepped = impl_->execution->vm.Step();
      if (stepped.has_value() && *stepped == VmStep::Row) {
        return WriteStep::Row;
      }
      auto finished = impl_->FinishSteppedExecution(std::move(stepped));
      if (!finished.has_value() && finished.error().code() == ErrorCode::SchemaChanged) {
        auto prepared = impl_->ReprepareAfterSchemaError(finished.error());
        if (!prepared.has_value()) {
          return impl_->Fail(std::move(prepared.error()));
        }
        return session_detail::StepDataStatement(*impl_, true);
      }
      return finished;
    }
    return impl_->Step();
  } catch (const std::bad_alloc&) {
    return std::unexpected(impl_ != nullptr
                               ? impl_->FailForOutOfMemory(impl_->cold != nullptr &&
                                                           impl_->cold->transaction.has_value())
                               : Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(impl_ != nullptr
                               ? impl_->FailForOutOfMemory(impl_->cold != nullptr &&
                                                           impl_->cold->transaction.has_value())
                               : Error::OutOfMemory());
  }
}

Status WriteStatement::Reset() {
  if (TryResetFast()) {
    return {};
  }
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Error::Misuse(finalized_
                                               ? "cannot reset a finalized writable statement"
                                               : "cannot reset a moved-from writable statement"));
    }
    return impl_->Reset();
  } catch (const std::bad_alloc&) {
    return std::unexpected(impl_ != nullptr ? impl_->FailForOutOfMemory(false)
                                            : Error::OutOfMemory());
  }
}

bool WriteStatement::TryResetFast() noexcept {
  if (impl_ == nullptr || !impl_->valid() || impl_->success_pending ||
      impl_->deferred_done_after_fast_step || impl_->execution == nullptr ||
      (impl_->cold != nullptr &&
       (!impl_->cold->pragma_rows.empty() || !impl_->cold->returning_rows.empty()))) {
    return false;
  }
  if (impl_->lifecycle == StatementState::Ready) {
    if (impl_->HasActiveStatement() || impl_->last_error.has_value() || impl_->cold != nullptr) {
      return false;
    }
    return impl_->execution->vm.TryResetFast();
  }
  if (impl_->lifecycle == StatementState::Done) {
    if (impl_->HasActiveStatement() || !impl_->execution->vm.TryResetFast()) {
      return false;
    }
    impl_->lifecycle = StatementState::Ready;
    impl_->candidate_generation.reset();
    return true;
  }
  if (impl_->lifecycle == StatementState::Row && impl_->fast_step_eligible &&
      !impl_->execution->uses_virtual_tables && impl_->cold == nullptr &&
      impl_->execution->program->read_only() && !impl_->active_statement.has_value() &&
      impl_->extra_statements.empty() &&
      !impl_->state->coordinator.pending_completion().has_value() &&
      !impl_->state->interrupted.load(std::memory_order_acquire)) {
    if (!impl_->execution->vm.TryResetFast()) {
      return false;
    }
    if (impl_->active_fast_statement.has_value()) {
      std::optional<Error> end_err;
      if (!impl_->state->coordinator.TrySucceedStatementFast(impl_->active_fast_statement->token,
                                                             &end_err)) {
        return false;
      }
      impl_->active_fast_statement.reset();
    }
    impl_->lifecycle = StatementState::Ready;
    impl_->candidate_generation.reset();
    return true;
  }
  return false;
}

Status WriteStatement::Finalize() {
  try {
    if (impl_ == nullptr) {
      return {};
    }
    std::shared_ptr<WriteSession::State> pool_state;
    Status st = impl_->Finalize(&pool_state);
    if (st.has_value()) {
      finalized_ = true;
      Impl::TryRecycle(pool_state, impl_);
    }
    return st;
  } catch (const std::bad_alloc&) {
    impl_->FinalizeNoThrow();
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
