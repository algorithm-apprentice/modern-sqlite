#include "modern_sqlite/session/write_session.hpp"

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
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_internal.hpp"

namespace modern_sqlite {
namespace {

using session_detail::CombineErrors;
using session_detail::ParseFailure;

enum class StatementState : std::uint8_t {
  kReady,
  kRow,
  kDone,
  kError,
  kFinalized,
};

[[nodiscard]] Error SessionError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] Error Misuse(std::string message) {
  return SessionError(ErrorCode::kMisuse, std::move(message));
}

[[nodiscard]] Error Internal(std::string message) {
  return SessionError(ErrorCode::kInternal, std::move(message));
}

[[nodiscard]] Error TooLarge(std::string message) {
  return SessionError(ErrorCode::kTooLarge, std::move(message));
}

[[nodiscard]] Error BindFailure(const BindError& error) {
  std::string message{"bind failed with "};
  message.append(BindErrorCodeName(error.code));
  message.append(" at byte ");
  message.append(std::to_string(error.span.begin().value()));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return SessionError(error.base_error_code(), std::move(message));
}

[[nodiscard]] Error LogicalFailure(const LogicalPlanError& error) {
  std::string message{"logical planning failed with "};
  message.append(LogicalPlanErrorCodeName(error.code));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return SessionError(error.base_error_code(), std::move(message));
}

[[nodiscard]] Error OptimizerFailure(const OptimizerError& error) {
  std::string message{"physical optimization failed with "};
  message.append(OptimizerErrorCodeName(error.code));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return SessionError(error.base_error_code(), std::move(message));
}

[[nodiscard]] Error LoweringFailure(const PlanLoweringError& error) {
  std::string message{"plan lowering failed with "};
  message.append(PlanLoweringErrorCodeName(error.code));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return SessionError(error.base_error_code(), std::move(message));
}

using TransactionCommand =
    std::variant<BoundBeginTransaction, BoundCommitTransaction, BoundRollbackTransaction,
                 BoundSavepoint, BoundReleaseSavepoint, BoundRollbackToSavepoint>;

struct StatementExecution {
  StatementExecution(std::unique_ptr<BytecodeProgram> owned_program, Vm owned_vm) noexcept
      : program(std::move(owned_program)), vm(std::move(owned_vm)) {}

  std::unique_ptr<BytecodeProgram> program;
  Vm vm;
};

struct CompiledStatement {
  std::unique_ptr<StatementExecution> execution;
  std::optional<TransactionCommand> transaction;
  std::vector<std::optional<std::string>> parameter_names;
  bool refreshes_catalog = false;
};

template <typename Statement>
void CopyParameterNames(const Statement& statement,
                        std::vector<std::optional<std::string>>& output) {
  output.reserve(statement.parameters().size());
  for (const BoundParameter& parameter : statement.parameters()) {
    output.push_back(parameter.name);
  }
}

[[nodiscard]] std::vector<std::optional<std::string>> ParameterNames(
    const BoundStatement& statement) {
  std::vector<std::optional<std::string>> result;
  std::visit(
      [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, BoundSelect> || std::is_same_v<T, BoundInsert> ||
                      std::is_same_v<T, BoundUpdate> || std::is_same_v<T, BoundDelete>) {
          CopyParameterNames(value, result);
        }
      },
      statement);
  return result;
}

[[nodiscard]] StatementAccess ToStatementAccess(ProgramTransactionAccess access) noexcept {
  return access == ProgramTransactionAccess::kWrite ? StatementAccess::kWrite
                                                    : StatementAccess::kRead;
}

[[nodiscard]] StatementRollbackMode ToRollbackMode(ProgramRollbackMode mode) noexcept {
  return mode == ProgramRollbackMode::kStatement ? StatementRollbackMode::kStatement
                                                 : StatementRollbackMode::kTransaction;
}

[[nodiscard]] Error SqlTransactionError(Error error) {
  if (error.code() != ErrorCode::kMisuse) {
    return error;
  }
  return SessionError(ErrorCode::kGeneric, std::string{error.message()});
}

}  // namespace

struct WriteSession::State final {
  State(std::unique_ptr<Vfs> owned_vfs, BtreeDatabase& owned_database,
        TransactionCoordinator owned_coordinator,
        TemporaryStorageFactory owned_temporary_storage) noexcept
      : vfs(std::move(owned_vfs)),
        database(&owned_database),
        pager(&owned_database.pager()),
        coordinator(std::move(owned_coordinator)),
        temporary_storage(std::move(owned_temporary_storage)) {
    coordinator.SetInterruptFlag(&interrupted);
  }

  ~State() {
    if (coordinator.valid()) {
      coordinator.SetInterruptFlag(nullptr);
    }
    if (coordinator.valid() && (!coordinator.autocommit() || coordinator.statement_active())) {
      try {
        [[maybe_unused]] const Status rolled_back = coordinator.Rollback();
      } catch (const std::bad_alloc&) {
        return;
      } catch (const std::length_error&) {
        return;
      }
    }
  }

  [[nodiscard]] Status CleanupPreparation() {
    if (coordinator.TakeSchemaResetRequest()) {
      expired_catalog_generation = catalog_generation;
      catalog_initialized = false;
    }
    return prepare_read.Finish(*pager);
  }

  [[nodiscard]] Status InitializePrepareCatalog() {
    if (coordinator.pending_completion().has_value() && !coordinator.statement_active()) {
      return RefreshCatalog();
    }
    if (catalog_initialized) {
      return {};
    }
    if (coordinator.statement_active()) {
      return std::unexpected(
          SessionError(ErrorCode::kBusy, "catalog load is blocked by an active statement"));
    }
    auto begun = prepare_read.Begin(*pager);
    if (!begun.has_value()) {
      return begun;
    }
    return session_detail::RefreshCatalogSnapshot(*database, catalog, catalog_initialized,
                                                  catalog_generation);
  }

  [[nodiscard]] Status RefreshCatalog() {
    auto cleaned = CleanupPreparation();
    if (!cleaned.has_value()) {
      return cleaned;
    }
    if (coordinator.statement_active()) {
      return catalog_initialized && catalog != nullptr
                 ? Status{}
                 : Status{std::unexpected(SessionError(
                       ErrorCode::kBusy, "catalog load is blocked by an active statement"))};
    }
    auto statement =
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::kRead});
    if (!statement.has_value()) {
      return std::unexpected(std::move(statement.error()));
    }

    auto refreshed = session_detail::RefreshCatalogSnapshot(*database, catalog, catalog_initialized,
                                                            catalog_generation);
    if (!refreshed.has_value()) {
      auto rolled_back = statement->Rollback(refreshed.error().code());
      return !rolled_back.has_value()
                 ? Status{std::unexpected(CombineErrors(refreshed.error(), rolled_back.error(),
                                                        "catalog load rollback"))}
                 : Status{std::unexpected(std::move(refreshed.error()))};
    }
    return statement->Succeed();
  }

  [[nodiscard]] Result<CompiledStatement> Compile(SyntaxTree tree, bool* schema_check = nullptr) {
    if (schema_check != nullptr) {
      *schema_check = false;
    }
    if (catalog == nullptr) {
      return std::unexpected(Internal("statement compilation requires a catalog"));
    }
    auto bound = BindStatement(std::move(tree), catalog);
    if (!bound.has_value()) {
      if (schema_check != nullptr) {
        *schema_check = bound.error().requires_schema_check;
      }
      return std::unexpected(BindFailure(bound.error()));
    }
    std::vector<std::optional<std::string>> parameter_names = ParameterNames(*bound);
    auto logical = BuildLogicalStatementPlan(std::move(*bound));
    if (!logical.has_value()) {
      return std::unexpected(LogicalFailure(logical.error()));
    }
    auto physical = OptimizeLogicalStatementPlan(
        std::move(*logical),
        OptimizerOptions{
            .allow_file_backed_automatic_indexes = temporary_storage.file_spill_enabled(),
        });
    if (!physical.has_value()) {
      return std::unexpected(OptimizerFailure(physical.error()));
    }

    CompiledStatement output{
        .execution = nullptr,
        .transaction = std::nullopt,
        .parameter_names = std::move(parameter_names),
        .refreshes_catalog = false,
    };
    if (const auto* read = std::get_if<PhysicalPlan>(&*physical); read != nullptr) {
      auto lowered = LowerPlan(*read);
      if (!lowered.has_value()) {
        return std::unexpected(LoweringFailure(lowered.error()));
      }
      auto program = std::make_unique<BytecodeProgram>(std::move(*lowered));
      auto vm = Vm::Create(*program, VmEnvironment::Core());
      if (!vm.has_value()) {
        return std::unexpected(std::move(vm.error()));
      }
      output.execution = std::make_unique<StatementExecution>(std::move(program), std::move(*vm));
      return output;
    }
    if (const auto* mutation = std::get_if<PhysicalMutationPlan>(&*physical); mutation != nullptr) {
      if (const auto* create = std::get_if<PhysicalCreateTableMutation>(&mutation->payload());
          create != nullptr) {
        output.refreshes_catalog = !create->no_op;
      } else if (const auto* create_index =
                     std::get_if<PhysicalCreateIndexMutation>(&mutation->payload());
                 create_index != nullptr) {
        output.refreshes_catalog = !create_index->no_op;
      } else if (std::holds_alternative<PhysicalAnalyzeMutation>(mutation->payload())) {
        output.refreshes_catalog = true;
      }
      auto lowered = LowerPlan(*mutation);
      if (!lowered.has_value()) {
        return std::unexpected(LoweringFailure(lowered.error()));
      }
      auto program = std::make_unique<BytecodeProgram>(std::move(*lowered));
      auto vm = Vm::Create(*program, VmEnvironment::Core());
      if (!vm.has_value()) {
        return std::unexpected(std::move(vm.error()));
      }
      output.execution = std::make_unique<StatementExecution>(std::move(program), std::move(*vm));
      return output;
    }
    std::visit(
        [&](auto&& command) {
          using T = std::decay_t<decltype(command)>;
          if constexpr (!std::is_same_v<T, PhysicalPlan> &&
                        !std::is_same_v<T, PhysicalMutationPlan>) {
            output.transaction.emplace(std::forward<decltype(command)>(command));
          }
        },
        std::move(*physical));
    if (!output.transaction.has_value()) {
      return std::unexpected(Internal("physical statement plan has no executable payload"));
    }
    return output;
  }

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
  std::uint64_t changes = 0;
  std::int64_t last_insert_rowid = 0;
  std::atomic<bool> interrupted{false};
};

struct WriteStatement::Impl final {
  Impl(std::shared_ptr<WriteSession::State> shared_state, std::string retained_sql,
       CompiledStatement compiled) noexcept
      : state(std::move(shared_state)),
        sql(std::move(retained_sql)),
        parameter_names(std::move(compiled.parameter_names)),
        execution(std::move(compiled.execution)),
        transaction(std::move(compiled.transaction)),
        refreshes_catalog(compiled.refreshes_catalog) {}

  ~Impl() { FinalizeNoThrow(); }

  [[nodiscard]] bool valid() const noexcept {
    return lifecycle != StatementState::kFinalized &&
           (execution != nullptr || transaction.has_value());
  }

  [[nodiscard]] Result<void> Recompile() {
    ParseResult parsed = ParseOne(Utf8View{sql});
    if (!parsed.has_value()) {
      return std::unexpected(ParseFailure(parsed.error()));
    }
    if (!parsed->tree.has_value() || parsed->next_offset.value() != sql.size()) {
      return std::unexpected(Internal("retained writable statement did not reparse exactly"));
    }
    auto compiled =
        session_detail::CompilePreparedStatement(*state, std::move(*parsed->tree), Utf8View{sql});
    if (!compiled.has_value()) {
      return std::unexpected(std::move(compiled.error()));
    }
    if (compiled->parameter_names != parameter_names ||
        (execution == nullptr) != (compiled->execution == nullptr) ||
        transaction.has_value() != compiled->transaction.has_value()) {
      return std::unexpected(Internal("automatic reprepare changed statement metadata"));
    }
    if (execution != nullptr) {
      auto transferred = compiled->execution->vm.TransferBindingsFrom(execution->vm);
      if (!transferred.has_value()) {
        return std::unexpected(std::move(transferred.error()));
      }
    }
    execution = std::move(compiled->execution);
    transaction = std::move(compiled->transaction);
    refreshes_catalog = compiled->refreshes_catalog;
    return {};
  }

  [[nodiscard]] Result<WriteStep> Fail(Error error) {
    if (error.code() == ErrorCode::kInterrupted && !state->coordinator.statement_active()) {
      state->interrupted.store(false, std::memory_order_release);
    }
    last_error = error;
    lifecycle = StatementState::kError;
    return std::unexpected(std::move(error));
  }

  void DiscardPendingCompletion() noexcept {
    active_statement.reset();
    success_pending = false;
    pending_changes.reset();
  }

  [[nodiscard]] Status RollbackActiveStatement(
      std::optional<ErrorCode> cause = std::nullopt,
      std::optional<StatementRollbackMode> mode_override = std::nullopt) {
    if (!active_statement.has_value()) {
      if (!transaction.has_value() ||
          (cause != ErrorCode::kOutOfMemory && cause != ErrorCode::kFull &&
           cause != ErrorCode::kIo && cause != ErrorCode::kInterrupted)) {
        return {};
      }
      const auto completion = state->coordinator.pending_completion();
      const auto pager_state = state->coordinator.pager_state();
      if (completion == TransactionCompletionKind::Rollback ||
          (completion == TransactionCompletionKind::Commit &&
           (pager_state == PagerState::kWriterFinished || pager_state == PagerState::kReader ||
            pager_state == PagerState::kOpen))) {
        return {};
      }
      if (!completion.has_value() && state->coordinator.autocommit() &&
          !state->coordinator.statement_active() && pager_state == PagerState::kOpen) {
        return {};
      }
      return state->coordinator.Rollback();
    }
    Status rolled_back = active_statement->Rollback(cause, mode_override);
    if (!active_statement->valid()) {
      if (pending_changes.has_value()) {
        state->changes = 0;
      }
      DiscardPendingCompletion();
    }
    return rolled_back;
  }

  [[nodiscard]] Result<WriteStep> FailAndRollback(
      Error error, std::optional<StatementRollbackMode> mode_override = std::nullopt) {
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

  [[nodiscard]] Result<WriteStep> FailPreservingPriorWork(Error error) {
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

  [[nodiscard]] Status CompletePendingSuccess() {
    if (!success_pending) {
      return {};
    }
    if (!active_statement.has_value()) {
      if (execution == nullptr || execution->program->requires_database_snapshot() ||
          pending_changes.has_value()) {
        return std::unexpected(Internal("database statement completion requires a transaction"));
      }
      DiscardPendingCompletion();
      return {};
    }
    if (state->coordinator.pending_completion() == TransactionCompletionKind::Rollback) {
      return RollbackActiveStatement();
    }
    auto succeeded = active_statement->Succeed();
    if (!succeeded.has_value()) {
      if (!active_statement->valid()) {
        if (pending_changes.has_value()) {
          state->changes = 0;
        }
        DiscardPendingCompletion();
      }
      return succeeded;
    }
    if (pending_changes.has_value()) {
      state->changes = *pending_changes;
    }
    DiscardPendingCompletion();
    return {};
  }

  [[nodiscard]] Status ExecuteTransactionCommand() {
    if (!transaction.has_value()) {
      return std::unexpected(Internal("transaction command is missing"));
    }
    Status status = std::visit(
        [&](const auto& command) -> Status {
          using T = std::decay_t<decltype(command)>;
          if constexpr (std::is_same_v<T, BoundBeginTransaction>) {
            TransactionMode mode = TransactionMode::kDeferred;
            if (command.mode == BeginTransactionMode::kImmediate) {
              mode = TransactionMode::kImmediate;
            } else if (command.mode == BeginTransactionMode::kExclusive) {
              mode = TransactionMode::kExclusive;
            }
            return state->coordinator.Begin(mode);
          } else if constexpr (std::is_same_v<T, BoundCommitTransaction>) {
            return state->coordinator.Commit();
          } else if constexpr (std::is_same_v<T, BoundRollbackTransaction>) {
            return state->coordinator.Rollback();
          } else if constexpr (std::is_same_v<T, BoundSavepoint>) {
            return state->coordinator.Savepoint(Utf8View{command.name});
          } else if constexpr (std::is_same_v<T, BoundReleaseSavepoint>) {
            return state->coordinator.Release(Utf8View{command.name});
          } else {
            static_assert(std::is_same_v<T, BoundRollbackToSavepoint>);
            return state->coordinator.RollbackTo(Utf8View{command.name});
          }
        },
        *transaction);
    if (!status.has_value()) {
      return std::unexpected(SqlTransactionError(std::move(status.error())));
    }
    return {};
  }

  [[nodiscard]] Result<WriteStep> ContinueFailedRollback() {
    auto continued =
        active_statement.has_value() ? RollbackActiveStatement() : state->coordinator.Rollback();
    if (!continued.has_value()) {
      return last_error.has_value()
                 ? Result<WriteStep>{std::unexpected(CombineErrors(*last_error, continued.error(),
                                                                   "transaction rollback cleanup"))}
                 : Result<WriteStep>{std::unexpected(std::move(continued.error()))};
    }
    return std::unexpected(last_error.has_value() ? *last_error : Error::OutOfMemory());
  }

  [[nodiscard]] Result<WriteStep> Step() {
    if (!valid()) {
      return std::unexpected(Misuse("cannot step a finalized writable statement"));
    }
    bool retrying_transaction_cleanup = false;
    bool prepared_before_entry = false;
    if (lifecycle != StatementState::kRow &&
        (lifecycle == StatementState::kDone || lifecycle == StatementState::kError)) {
      const auto completion = state->coordinator.pending_completion();
      if (lifecycle == StatementState::kError &&
          completion == TransactionCompletionKind::Rollback &&
          (!transaction.has_value() ||
           !std::holds_alternative<BoundRollbackTransaction>(*transaction))) {
        return ContinueFailedRollback();
      }
      if (lifecycle == StatementState::kError && transaction.has_value() &&
          completion.has_value()) {
        last_error.reset();
        lifecycle = StatementState::kReady;
        retrying_transaction_cleanup = true;
      } else {
        auto reset = ResetForReexecution(false);
        if (!reset.has_value()) {
          return Fail(std::move(reset.error()));
        }
      }
    }
    if (lifecycle == StatementState::kReady) {
      if (!retrying_transaction_cleanup) {
        auto cleaned = state->CleanupPreparation();
        if (!cleaned.has_value()) {
          return Fail(std::move(cleaned.error()));
        }
        if (execution != nullptr && !state->coordinator.pending_completion().has_value() &&
            (execution->vm.schema_expired() || execution->program->schema_version().generation <=
                                                   state->expired_catalog_generation)) {
          auto recompiled = Recompile();
          if (!recompiled.has_value()) {
            return Fail(std::move(recompiled.error()));
          }
          prepared_before_entry = true;
        }
        const auto pending = state->coordinator.pending_completion();
        const bool completes_transaction =
            transaction.has_value() &&
            (std::holds_alternative<BoundCommitTransaction>(*transaction) ||
             std::holds_alternative<BoundRollbackTransaction>(*transaction) ||
             std::holds_alternative<BoundReleaseSavepoint>(*transaction) ||
             (pending == TransactionCompletionKind::Commit &&
              std::holds_alternative<BoundRollbackToSavepoint>(*transaction)));
        if (transaction.has_value() && !completes_transaction && pending.has_value()) {
          auto refreshed = state->RefreshCatalog();
          if (!refreshed.has_value()) {
            return Fail(std::move(refreshed.error()));
          }
        }
      }
      if (transaction.has_value()) {
        const bool is_rollback = std::holds_alternative<BoundRollbackTransaction>(*transaction);
        if (!is_rollback && state->interrupted.load(std::memory_order_acquire)) {
          return Fail(SessionError(ErrorCode::kInterrupted, "transaction command was interrupted"));
        }
        auto executed = ExecuteTransactionCommand();
        if (!executed.has_value()) {
          return FailAndRollback(std::move(executed.error()));
        }
        if (is_rollback) {
          state->interrupted.store(false, std::memory_order_release);
        }
        lifecycle = StatementState::kDone;
        return WriteStep::kDone;
      }
    }

    return session_detail::StepDataStatement(*this, prepared_before_entry);
  }

  [[nodiscard]] Status ReprepareAfterSchemaError(const Error& primary) {
    if (active_statement.has_value() || state->coordinator.pending_completion().has_value()) {
      return std::unexpected(primary);
    }
    auto reset = ResetForReexecution(false);
    if (!reset.has_value()) {
      return std::unexpected(CombineErrors(primary, reset.error(), "runtime execution reset"));
    }
    auto cleanup = state->CleanupPreparation();
    if (!cleanup.has_value()) {
      return std::unexpected(
          CombineErrors(primary, cleanup.error(), "runtime preparation cleanup"));
    }
    return Recompile();
  }

  [[nodiscard]] Result<WriteStep> StepExecution() try {
    if (lifecycle == StatementState::kReady) {
      if (refreshes_catalog) {
        const auto next = session_detail::NextCatalogGeneration(state->catalog_generation);
        if (!next.has_value()) {
          return Fail(TooLarge("catalog generation is exhausted"));
        }
        candidate_generation = *next;
      }
      const BytecodeProgram& program = *execution->program;
      const StatementAccess access = ToStatementAccess(program.transaction_access());
      if (program.requires_database_snapshot() || access == StatementAccess::kWrite ||
          state->coordinator.pending_completion().has_value()) {
        auto statement = state->coordinator.BeginStatement(TransactionStatementOptions{
            .access = access,
            .rollback = access == StatementAccess::kRead ? StatementRollbackMode::kStatement
                                                         : ToRollbackMode(program.rollback_mode()),
            .uses_statement_journal = program.uses_statement_journal(),
            .read_only = program.read_only(),
        });
        if (!statement.has_value()) {
          if (statement.error().code() == ErrorCode::kInterrupted) {
            state->interrupted.store(false, std::memory_order_release);
            return Fail(std::move(statement.error()));
          }
          return statement.error().code() == ErrorCode::kBusy
                     ? Fail(std::move(statement.error()))
                     : FailAndRollback(std::move(statement.error()));
        }
        active_statement.emplace(std::move(*statement));
      }
      const auto generation = state->catalog_initialized
                                  ? std::optional<std::uint64_t>{state->catalog_generation}
                                  : std::nullopt;
      Status attached;
      if (access == StatementAccess::kWrite) {
        if (!active_statement.has_value()) {
          return FailAndRollback(Internal("write execution requires an active transaction"));
        }
        TransactionWriter* const writer = active_statement->writer();
        if (writer == nullptr) {
          return FailAndRollback(Internal("write execution requires a transaction writer"));
        }
        attached = execution->vm.AttachExecutionContext(
            VmExecutionContext{*writer, generation, state->temporary_storage, &state->interrupted});
      } else {
        attached = execution->vm.AttachExecutionContext(VmExecutionContext{
            *state->database, generation, state->temporary_storage, &state->interrupted});
      }
      if (!attached.has_value()) {
        Error error = session_detail::ReconcileSchemaGuardFailure(
            *state, execution->vm.schema_expired(), std::move(attached.error()));
        if (error.code() == ErrorCode::kOutOfMemory) {
          return std::unexpected(FailForOutOfMemory(true));
        }
        return FailAndRollback(std::move(error));
      }
    }

    auto stepped = execution->vm.Step();
    if (!stepped.has_value()) {
      if (const auto event = execution->vm.last_insert_rowid_event(); event.has_value()) {
        state->last_insert_rowid = *event;
      }
      const VmFailureAction failure_action = execution->vm.failure_action();
      Error error = session_detail::ReconcileSchemaGuardFailure(
          *state, execution->vm.schema_expired(), std::move(stepped.error()));
      if (!execution->vm.schema_expired() && error.code() == ErrorCode::kConstraint) {
        if (failure_action == VmFailureAction::kFail) {
          return FailPreservingPriorWork(std::move(error));
        }
        if (failure_action == VmFailureAction::kRollback) {
          return FailAndRollback(std::move(error), StatementRollbackMode::kTransaction);
        }
      }
      return FailAndRollback(std::move(error));
    }
    if (*stepped == VmStep::kRow) {
      lifecycle = StatementState::kRow;
      return WriteStep::kRow;
    }

    if (const auto event = execution->vm.last_insert_rowid_event(); event.has_value()) {
      state->last_insert_rowid = *event;
    }
    auto detached = execution->vm.DetachExecutionContext();
    if (!detached.has_value()) {
      return FailAndRollback(std::move(detached.error()));
    }
    if (refreshes_catalog) {
      if (!candidate_generation.has_value()) {
        return FailAndRollback(Internal("schema candidate generation is missing"));
      }
      state->catalog_initialized = false;
      auto loaded =
          LoadCatalog(*state->database, CatalogLoadOptions{.generation = *candidate_generation});
      if (!loaded.has_value()) {
        return FailAndRollback(std::move(loaded.error()));
      }
      state->catalog = std::move(*loaded);
      state->catalog_generation = *candidate_generation;
      state->catalog_initialized = true;
    }
    if (execution->program->mutation_result().publishes_changes) {
      pending_changes = execution->vm.change_count();
    }
    success_pending = true;
    auto completed = CompletePendingSuccess();
    if (!completed.has_value()) {
      return Fail(std::move(completed.error()));
    }
    lifecycle = StatementState::kDone;
    return WriteStep::kDone;
  } catch (const std::bad_alloc&) {
    return std::unexpected(FailForOutOfMemory(true));
  }

  [[nodiscard]] Status ResetForReexecution(bool report_previous_error) {
    const bool had_active = active_statement.has_value() || lifecycle == StatementState::kRow;
    std::optional<Error> previous;
    if (lifecycle == StatementState::kError && last_error.has_value()) {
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
    lifecycle = StatementState::kReady;
    candidate_generation.reset();
    if (report_previous_error && previous.has_value()) {
      return std::unexpected(std::move(*previous));
    }
    return {};
  }

  [[nodiscard]] Status Reset() {
    if (!valid()) {
      return std::unexpected(Misuse("cannot reset a finalized writable statement"));
    }
    return ResetForReexecution(true);
  }

  [[nodiscard]] Status Finalize() {
    if (lifecycle == StatementState::kFinalized) {
      return {};
    }
    const bool had_active = active_statement.has_value() || lifecycle == StatementState::kRow;
    std::optional<Error> error;
    if (lifecycle == StatementState::kError && last_error.has_value()) {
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
        error = error.has_value() ? std::optional<Error>{CombineErrors(
                                        *error, completed.error(), "statement completion retry")}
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
    execution.reset();
    transaction.reset();
    parameter_names.clear();
    sql.clear();
    lifecycle = StatementState::kFinalized;
    state.reset();
    if (error.has_value()) {
      return std::unexpected(std::move(*error));
    }
    return {};
  }

  [[nodiscard]] Error FailForOutOfMemory(bool executing_statement) noexcept {
    Error error = Error::OutOfMemory();
    if (executing_statement && execution != nullptr &&
        execution->program->mutation_result().publishes_changes &&
        !execution->vm.schema_expired()) {
      state->changes = 0;
    }
    if (state != nullptr) {
      session_detail::CleanupPreparationAfterAllocationFailure(*state);
    }
    try {
      if (execution != nullptr) {
        [[maybe_unused]] const Status reset = execution->vm.Reset();
      }
      if (active_statement.has_value() || (executing_statement && transaction.has_value())) {
        const Status rolled_back = RollbackActiveStatement(ErrorCode::kOutOfMemory);
        if (!rolled_back.has_value()) {
          error = CombineErrors(error, rolled_back.error(), "statement rollback");
        }
        active_statement.reset();
      }
      last_error = error;
    } catch (const std::bad_alloc&) {
      error = Error::OutOfMemory();
      last_error = Error::OutOfMemory();
    } catch (const std::length_error&) {
      error = Error::OutOfMemory();
      last_error = Error::OutOfMemory();
    }
    lifecycle = StatementState::kError;
    return error;
  }

  void FinalizeNoThrow() noexcept {
    if (lifecycle == StatementState::kFinalized) {
      return;
    }
    const bool had_active = active_statement.has_value() || lifecycle == StatementState::kRow;
    try {
      if (execution != nullptr) {
        [[maybe_unused]] const Status reset = execution->vm.Reset();
      }
      if (active_statement.has_value()) {
        [[maybe_unused]] const Status rolled_back = active_statement->Rollback();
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
    execution.reset();
    transaction.reset();
    parameter_names.clear();
    sql.clear();
    last_error.reset();
    lifecycle = StatementState::kFinalized;
    state.reset();
  }

  std::shared_ptr<WriteSession::State> state;
  std::string sql;
  std::vector<std::optional<std::string>> parameter_names;
  std::unique_ptr<StatementExecution> execution;
  std::optional<TransactionCommand> transaction;
  std::optional<TransactionStatement> active_statement;
  std::optional<std::uint64_t> pending_changes;
  std::optional<std::uint64_t> candidate_generation;
  std::optional<Error> last_error;
  StatementState lifecycle = StatementState::kReady;
  bool refreshes_catalog = false;
  bool success_pending = false;
};

WriteStatement::WriteStatement(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
WriteStatement::WriteStatement(WriteStatement&&) noexcept = default;
WriteStatement& WriteStatement::operator=(WriteStatement&&) noexcept = default;
WriteStatement::~WriteStatement() = default;

bool WriteStatement::valid() const noexcept { return impl_ != nullptr && impl_->valid(); }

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
  return valid() && impl_->execution != nullptr ? impl_->execution->program->result_columns()
                                                : std::span<const ResultColumnMetadata>{};
}

std::span<const SqlValue> WriteStatement::row() const noexcept {
  return valid() && impl_->execution != nullptr ? impl_->execution->vm.row()
                                                : std::span<const SqlValue>{};
}

Status WriteStatement::Bind(std::size_t parameter_index_value, const SqlValue& value) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot bind a finalized writable statement"));
    }
    if (impl_->execution == nullptr || impl_->lifecycle != StatementState::kReady) {
      return std::unexpected(Misuse("parameters can only be bound while a statement is ready"));
    }
    if (parameter_index_value == 0U || parameter_index_value > impl_->parameter_names.size()) {
      return std::unexpected(
          SessionError(ErrorCode::kOutOfRange, "parameter index is out of range"));
    }
    return impl_->execution->vm.Bind(
        ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WriteStep> WriteStatement::Step() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Misuse("cannot step a moved-from writable statement"));
    }
    return impl_->Step();
  } catch (const std::bad_alloc&) {
    return std::unexpected(impl_ != nullptr
                               ? impl_->FailForOutOfMemory(impl_->transaction.has_value())
                               : Error::OutOfMemory());
  }
}

Status WriteStatement::Reset() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Misuse("cannot reset a moved-from writable statement"));
    }
    return impl_->Reset();
  } catch (const std::bad_alloc&) {
    return std::unexpected(impl_ != nullptr ? impl_->FailForOutOfMemory(false)
                                            : Error::OutOfMemory());
  }
}

Status WriteStatement::Finalize() {
  try {
    if (impl_ == nullptr) {
      return {};
    }
    return impl_->Finalize();
  } catch (const std::bad_alloc&) {
    impl_->FinalizeNoThrow();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WriteSession> WriteSession::Open(std::string_view path, WriteSessionOptions options) {
  try {
    return Open(std::make_unique<NativeVfs>(), path, options);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WriteSession> WriteSession::Open(std::unique_ptr<Vfs> vfs, std::string_view path,
                                        WriteSessionOptions options) {
  try {
    if (vfs == nullptr) {
      return std::unexpected(Misuse("write session requires an owned VFS"));
    }
    auto valid_options = ValidateTemporaryStorageOptions(options.temporary_storage);
    if (!valid_options.has_value()) {
      return std::unexpected(std::move(valid_options.error()));
    }
    RollbackJournalOptions journal_options;
    if (options.temporary_storage.mode == TemporaryStoreMode::kMemory) {
      journal_options.statement_journal_spill_threshold = std::nullopt;
    }
    auto database = BtreeDatabase::OpenWritable(*vfs, path,
                                                WritablePagerOptions{
                                                    .pager = {},
                                                    .journal = journal_options,
                                                });
    if (!database.has_value()) {
      return std::unexpected(std::move(database.error()));
    }
    BtreeDatabase* const database_identity = database->get();
    auto temporary_storage = TemporaryStorageFactory::Create(*vfs, database_identity->pager(),
                                                             options.temporary_storage);
    if (!temporary_storage.has_value()) {
      return std::unexpected(std::move(temporary_storage.error()));
    }
    auto coordinator = TransactionCoordinator::Open(std::move(*database));
    if (!coordinator.has_value()) {
      return std::unexpected(std::move(coordinator.error()));
    }
    auto state = std::make_shared<State>(std::move(vfs), *database_identity,
                                         std::move(*coordinator), std::move(*temporary_storage));
    return WriteSession(std::move(state));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

WriteSession::WriteSession(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
WriteSession::WriteSession(WriteSession&&) noexcept = default;
WriteSession& WriteSession::operator=(WriteSession&&) noexcept = default;
WriteSession::~WriteSession() = default;

bool WriteSession::valid() const noexcept { return state_ != nullptr; }

Result<WritePrepareOutput> WriteSession::Prepare(Utf8View source) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot prepare on a moved-from write session"));
    }
    ParseResult parsed = ParseOne(source);
    if (!parsed.has_value()) {
      return std::unexpected(ParseFailure(parsed.error()));
    }
    if (!parsed->tree.has_value()) {
      return WritePrepareOutput{
          .statement = std::nullopt,
          .next_offset = parsed->next_offset,
      };
    }
    const std::size_t consumed = parsed->next_offset.value();
    if (consumed > source.size_bytes()) {
      return std::unexpected(Internal("parser returned an out-of-range tail offset"));
    }
    std::string retained_sql{source.bytes().substr(0, consumed)};

    auto cleaned = state_->CleanupPreparation();
    if (!cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto pending = state_->coordinator.pending_completion();
    const bool completes_transaction =
        std::holds_alternative<CommitTransactionStatement>(parsed->tree->statement()) ||
        std::holds_alternative<RollbackTransactionStatement>(parsed->tree->statement()) ||
        std::holds_alternative<ReleaseSavepointStatement>(parsed->tree->statement()) ||
        (pending == TransactionCompletionKind::Commit &&
         std::holds_alternative<RollbackToSavepointStatement>(parsed->tree->statement()));
    auto compiled = completes_transaction && pending.has_value() && state_->catalog != nullptr
                        ? state_->Compile(std::move(*parsed->tree))
                        : session_detail::CompilePreparedStatement(
                              *state_, std::move(*parsed->tree), Utf8View{retained_sql});
    if (!compiled.has_value()) {
      if (compiled.error().code() == ErrorCode::kInterrupted &&
          !state_->coordinator.statement_active()) {
        state_->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(std::move(compiled.error()));
    }
    auto impl = std::make_unique<WriteStatement::Impl>(state_, std::move(retained_sql),
                                                       std::move(*compiled));
    WritePrepareOutput output{
        .statement = std::nullopt,
        .next_offset = parsed->next_offset,
    };
    output.statement.emplace(WriteStatement(std::move(impl)));
    return output;
  } catch (const std::bad_alloc&) {
    if (state_ != nullptr) {
      session_detail::CleanupPreparationAfterAllocationFailure(*state_);
    }
    return std::unexpected(Error::OutOfMemory());
  }
}

std::uint64_t WriteSession::changes() const noexcept { return valid() ? state_->changes : 0U; }

std::int64_t WriteSession::last_insert_rowid() const noexcept {
  return valid() ? state_->last_insert_rowid : 0;
}

bool WriteSession::autocommit() const noexcept {
  return valid() && state_->coordinator.autocommit();
}

void WriteSession::SetBusyHandler(BusyHandler handler) {
  if (valid()) {
    state_->coordinator.SetBusyHandler(std::move(handler));
  }
}

void WriteSession::SetBusyTimeout(std::chrono::milliseconds timeout) {
  if (valid()) {
    state_->coordinator.SetBusyTimeout(timeout);
  }
}

void WriteSession::Interrupt() noexcept {
  if (state_ != nullptr) {
    state_->interrupted.store(true, std::memory_order_release);
  }
}

bool WriteSession::is_interrupted() const noexcept {
  return state_ != nullptr && state_->interrupted.load(std::memory_order_acquire);
}

DatabaseLock WriteSession::database_lock() const noexcept {
  return valid() ? state_->coordinator.database_lock() : DatabaseLock::kNone;
}

bool WriteSession::wal_mode() const noexcept {
  return valid() && state_->coordinator.journal_mode() == JournalMode::kWal;
}

Result<bool> WriteSession::SetWalMode(bool enabled) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot change WAL mode on a moved-from write session"));
    }
    auto cleaned = state_->CleanupPreparation();
    if (!cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    auto switched =
        state_->coordinator.SetJournalMode(enabled ? JournalMode::kWal : JournalMode::kDelete);
    if (!switched.has_value()) {
      if (switched.error().code() == ErrorCode::kInterrupted &&
          !state_->coordinator.statement_active()) {
        state_->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(std::move(switched.error()));
    }
    return *switched == JournalMode::kWal;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WriteSession::CheckpointResult> WriteSession::CheckpointWal(CheckpointMode mode) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot checkpoint WAL on a moved-from write session"));
    }
    auto cleaned = state_->CleanupPreparation();
    if (!cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    WalCheckpointMode internal_mode = WalCheckpointMode::kPassive;
    switch (mode) {
      case CheckpointMode::kPassive:
        internal_mode = WalCheckpointMode::kPassive;
        break;
      case CheckpointMode::kFull:
        internal_mode = WalCheckpointMode::kFull;
        break;
      case CheckpointMode::kRestart:
        internal_mode = WalCheckpointMode::kRestart;
        break;
      case CheckpointMode::kTruncate:
        internal_mode = WalCheckpointMode::kTruncate;
        break;
    }
    auto result = state_->coordinator.CheckpointWal(internal_mode);
    if (!result.has_value()) {
      if (result.error().code() == ErrorCode::kInterrupted &&
          !state_->coordinator.statement_active()) {
        state_->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(std::move(result.error()));
    }
    return CheckpointResult{
        .busy = result->busy,
        .log_frames = result->log_frames,
        .checkpointed_frames = result->checkpointed_frames,
    };
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

void WriteSession::SetWalAutoCheckpoint(std::uint32_t frame_threshold) noexcept {
  if (valid()) {
    state_->coordinator.SetWalAutoCheckpoint(frame_threshold);
  }
}

std::uint32_t WriteSession::wal_auto_checkpoint() const noexcept {
  return valid() ? state_->coordinator.wal_auto_checkpoint() : 0U;
}

}  // namespace modern_sqlite
