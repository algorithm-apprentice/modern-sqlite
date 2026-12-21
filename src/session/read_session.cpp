#include "modern_sqlite/session/read_session.hpp"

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
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/bytecode/program_pool.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_internal.hpp"

namespace modern_sqlite {
namespace {

using session_detail::BindFailure;
using session_detail::CombineErrors;
using session_detail::LogicalFailure;
using session_detail::OptimizerFailure;
using session_detail::ParseFailure;
using session_detail::StatementState;

[[nodiscard]] Error LoweringFailure(const PlanLoweringError& error) {
  return session_detail::LoweringFailure(error, "read lowering failed with ");
}

[[nodiscard]] Error Misuse(std::string_view message) noexcept { return Error::Misuse(message); }

[[nodiscard]] Error Internal(std::string_view message) noexcept { return Error::Internal(message); }

[[nodiscard]] Error TooLarge(std::string_view message) noexcept { return Error::TooLarge(message); }

struct StatementExecution {
  StatementExecution(std::shared_ptr<BytecodeProgram> owned_program, Vm owned_vm) noexcept
      : program(std::move(owned_program)), vm(std::move(owned_vm)) {}

  std::shared_ptr<BytecodeProgram> program;
  Vm vm;
};

struct CompiledStatement {
  std::optional<StatementExecution> execution;
  std::vector<std::optional<std::string>> parameter_names;
};

}  // namespace

struct ReadSession::State final {
  State(std::unique_ptr<Vfs> owned_vfs, std::unique_ptr<BtreeDatabase> owned_database,
        TemporaryStorageFactory owned_temporary_storage) noexcept;
  ~State();

  [[nodiscard]] Status CleanupBarrier() {
    if (active_readers != 0U) {
      return {};
    }
    auto prepared = prepare_read.Finish(*pager);
    if (!prepared.has_value()) {
      return prepared;
    }
    return pager->CleanupReadState();
  }

  [[nodiscard]] Status CleanupPreparation() { return CleanupBarrier(); }

  [[nodiscard]] Status RefreshCatalog() {
    return session_detail::RefreshCatalogSnapshot(*database, catalog, catalog_initialized,
                                                  catalog_generation);
  }

  [[nodiscard]] Status InitializePrepareCatalog() {
    if (catalog_initialized) {
      return {};
    }
    auto begun = prepare_read.Begin(*pager);
    if (!begun.has_value()) {
      return begun;
    }
    return RefreshCatalog();
  }

  [[nodiscard]] Status AcquireReadReference() {
    if (active_readers == std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(TooLarge("active read statement count is exhausted"));
    }
    if (active_readers == 0U) {
      auto cleanup = CleanupBarrier();
      if (!cleanup.has_value()) {
        return cleanup;
      }
      auto begun = pager->BeginRead();
      if (!begun.has_value()) {
        return begun;
      }
    }
    ++active_readers;
    return {};
  }

  [[nodiscard]] Status ReleaseReadReference() {
    if (active_readers == 0U) {
      return std::unexpected(Internal("read transaction reference count underflow"));
    }
    --active_readers;
    if (active_readers != 0U) {
      return {};
    }
    interrupted.store(false, std::memory_order_release);
    return pager->EndRead();
  }

  [[nodiscard]] Result<CompiledStatement> Compile(SyntaxTree& tree, bool* schema_check = nullptr) {
    if (schema_check != nullptr) {
      *schema_check = false;
    }
    if (catalog == nullptr) {
      return std::unexpected(Internal("statement compilation requires a catalog"));
    }

    const ByteOffset source_offset = tree.source_offset();
    auto bound = BindSelectStatementReusing(recycled_bound_select, std::move(tree), catalog);
    if (!bound.has_value()) {
      if (schema_check != nullptr) {
        *schema_check = bound.error().requires_schema_check;
      }
      return std::unexpected(BindFailure(bound.error(), source_offset));
    }

    std::vector<std::optional<std::string>> parameter_names = std::move(recycled_parameter_names);
    parameter_names.clear();
    if (!bound->parameters().empty()) {
      parameter_names.reserve(bound->parameters().size());
      for (const BoundParameter& parameter : bound->parameters()) {
        parameter_names.push_back(parameter.name);
      }
    }

    auto logical = BuildLogicalPlanReusing(recycled_logical_plan, std::move(*bound));
    if (!logical.has_value()) {
      return std::unexpected(LogicalFailure(logical.error()));
    }
    auto physical = OptimizeLogicalPlanReusing(
        recycled_physical_plan, std::move(*logical),
        OptimizerOptions{
            .allow_file_backed_automatic_indexes = temporary_storage.file_spill_enabled(),
            .publish_access_candidates = false,
        });
    if (!physical.has_value()) {
      return std::unexpected(OptimizerFailure(physical.error()));
    }
    auto lowered = LowerPlanSharedReusing(recycled_program, *physical, {},
                                          ProgramVerificationMode::TrustedInternalRelease);
    std::move(*physical).ReleaseForReuse(recycled_physical_plan, recycled_logical_plan,
                                         recycled_bound_select, &recycled_syntax_tree);
    if (!lowered.has_value()) {
      return std::unexpected(LoweringFailure(lowered.error()));
    }

    std::shared_ptr<BytecodeProgram> program = std::move(*lowered);
    auto vm = Vm::CreateReusing(recycled_vm, *program, VmEnvironment::Core());
    if (!vm.has_value()) {
      return std::unexpected(std::move(vm.error()));
    }
    CompiledStatement out;
    out.execution.emplace(std::move(program), std::move(*vm));
    out.parameter_names = std::move(parameter_names);
    return out;
  }

  std::unique_ptr<Vfs> vfs;
  std::unique_ptr<BtreeDatabase> database;
  Pager* pager;
  TemporaryStorageFactory temporary_storage;
  session_detail::PrepareReadScope prepare_read;
  CatalogSnapshotPtr catalog;
  bool catalog_initialized = false;
  std::uint64_t catalog_generation = 0;
  std::size_t active_readers = 0;
  std::atomic<bool> interrupted{false};
  Vm::RecycledStorage recycled_vm{};
  SyntaxTree::RecycledStorage recycled_syntax_tree{};
  BoundSelect::RecycledStorage recycled_bound_select{};
  LogicalPlan::RecycledStorage recycled_logical_plan{};
  PhysicalPlan::RecycledStorage recycled_physical_plan{};
  RecycledProgramStorage recycled_program{};
  std::vector<std::optional<std::string>> recycled_parameter_names{};
  std::unique_ptr<ReadStatement::Impl> recycled_statement{};
};

struct ReadStatement::Impl final {
  Impl(std::shared_ptr<ReadSession::State> shared_state, std::string retained_sql,
       CompiledStatement compiled) noexcept
      : state(std::move(shared_state)),
        sql(std::move(retained_sql)),
        parameter_names(std::move(compiled.parameter_names)),
        execution(std::move(compiled.execution)) {}

  void Reinitialize(std::shared_ptr<ReadSession::State> shared_state, std::string_view retained_sql,
                    CompiledStatement compiled) {
    sql.assign(retained_sql);
    state = std::move(shared_state);
    parameter_names = std::move(compiled.parameter_names);
    execution = std::move(compiled.execution);
    last_error.reset();
    lifecycle = StatementState::Ready;
    holds_read_reference = false;
  }

  void RecycleExecution(bool recycle_parameter_names = true) noexcept {
    if (!execution.has_value()) {
      return;
    }
    if (state != nullptr) {
      if (state->recycled_vm.empty()) {
        state->recycled_vm = std::move(execution->vm).ReleaseStorageForReuse();
      }
      std::shared_ptr<BytecodeProgram> program = std::move(execution->program);
      execution.reset();
      if (state->recycled_program.empty() && program != nullptr) {
        state->recycled_program.TryRecycle(program);
      }
      if (recycle_parameter_names && state->recycled_parameter_names.capacity() == 0U &&
          parameter_names.capacity() != 0U && parameter_names.capacity() <= 64U) {
        parameter_names.clear();
        state->recycled_parameter_names = std::move(parameter_names);
      }
      return;
    }
    execution.reset();
  }

  static void TryRecycle(const std::shared_ptr<ReadSession::State>& owner,
                         std::unique_ptr<ReadStatement::Impl>& impl) noexcept {
    if (owner != nullptr && impl != nullptr && owner->recycled_statement == nullptr &&
        impl->lifecycle == StatementState::Finalized && impl->state == nullptr &&
        !impl->execution.has_value() && impl->sql.capacity() <= 4096U &&
        impl->parameter_names.capacity() <= 64U) {
      owner->recycled_statement = std::move(impl);
    }
  }

  ~Impl() { FinalizeNoThrow(); }

  [[nodiscard]] StatementExecution& Exec() noexcept {
    if (!execution.has_value()) {
      std::terminate();
    }
    return *execution;
  }

  [[nodiscard]] const StatementExecution& Exec() const noexcept {
    if (!execution.has_value()) {
      std::terminate();
    }
    return *execution;
  }

  [[nodiscard]] bool valid() const noexcept {
    return lifecycle != StatementState::Finalized && execution.has_value();
  }

  [[nodiscard]] Result<void> Recompile() {
    ParseResult parsed = ParseOneReusing(state->recycled_syntax_tree, Utf8View{sql});
    if (!parsed.has_value()) {
      return std::unexpected(ParseFailure(parsed.error()));
    }
    if (!parsed->tree.has_value() || parsed->next_offset.value() != sql.size()) {
      if (parsed->tree.has_value()) {
        std::move(*parsed->tree).ReleaseStorageForReuse(state->recycled_syntax_tree);
      }
      return std::unexpected(Internal("retained statement SQL did not reparse exactly"));
    }

    auto compiled = session_detail::CompilePreparedStatement(*state, *parsed->tree, Utf8View{sql});
    if (!compiled.has_value()) {
      return std::unexpected(std::move(compiled.error()));
    }
    if (!compiled->execution.has_value() || compiled->parameter_names != parameter_names ||
        compiled->execution->vm.bindings().size() != Exec().vm.bindings().size()) {
      return std::unexpected(Internal("automatic reprepare changed parameter metadata"));
    }

    auto transferred = compiled->execution->vm.TransferBindingsFrom(Exec().vm);
    if (!transferred.has_value()) {
      return std::unexpected(std::move(transferred.error()));
    }
    RecycleExecution(false);
    if (state->recycled_parameter_names.capacity() == 0U &&
        compiled->parameter_names.capacity() != 0U && compiled->parameter_names.capacity() <= 64U) {
      compiled->parameter_names.clear();
      state->recycled_parameter_names = std::move(compiled->parameter_names);
    }
    execution = std::move(compiled->execution);
    return {};
  }

  [[nodiscard]] Result<ReadStep> Fail(Error error) {
    if (error.code() == ErrorCode::Interrupted && state->active_readers == 0U) {
      state->interrupted.store(false, std::memory_order_release);
    }
    last_error = error;
    lifecycle = StatementState::Error;
    return std::unexpected(std::move(error));
  }

  [[nodiscard]] Result<ReadStep> FailAndRelease(Error error) {
    if (execution.has_value() && execution->vm.has_execution_context()) {
      auto detached = execution->vm.DetachExecutionContext();
      if (!detached.has_value()) {
        error = CombineErrors(error, detached.error(), "VM execution-context cleanup");
      }
    }
    if (holds_read_reference) {
      auto released = state->ReleaseReadReference();
      holds_read_reference = false;
      if (!released.has_value()) {
        error = CombineErrors(error, released.error(), "read transaction cleanup");
      }
    }
    return Fail(std::move(error));
  }

  [[nodiscard]] Result<ReadStep> Step() {
    if (!valid()) {
      return std::unexpected(Misuse("cannot step a finalized statement"));
    }

    auto cleanup = state->CleanupBarrier();
    if (!cleanup.has_value()) {
      return std::unexpected(std::move(cleanup.error()));
    }
    if (lifecycle != StatementState::Row) {
      if (lifecycle == StatementState::Done || lifecycle == StatementState::Error) {
        auto reset = Exec().vm.Reset();
        if (!reset.has_value()) {
          return Fail(std::move(reset.error()));
        }
        last_error.reset();
        lifecycle = StatementState::Ready;
      }
    }

    bool prepared_before_entry = false;
    if (lifecycle == StatementState::Ready && Exec().vm.schema_expired()) {
      auto recompiled = Recompile();
      if (!recompiled.has_value()) {
        return Fail(std::move(recompiled.error()));
      }
      prepared_before_entry = true;
    }
    return session_detail::StepDataStatement(*this, prepared_before_entry);
  }

  [[nodiscard]] Status ReprepareAfterSchemaError(const Error& primary) {
    if (state->active_readers == 0U && state->pager->in_read_transaction()) {
      return std::unexpected(primary);
    }
    auto reset = Exec().vm.Reset();
    if (!reset.has_value()) {
      return std::unexpected(CombineErrors(primary, reset.error(), "runtime VM reset"));
    }
    auto cleanup = state->CleanupBarrier();
    if (!cleanup.has_value()) {
      return std::unexpected(CombineErrors(primary, cleanup.error(), "runtime read-state cleanup"));
    }
    last_error.reset();
    lifecycle = StatementState::Ready;
    return Recompile();
  }

  [[nodiscard]] Result<ReadStep> StepExecution() {
    if (lifecycle == StatementState::Ready) {
      if (Exec().program->requires_database_snapshot()) {
        auto acquired = state->AcquireReadReference();
        if (!acquired.has_value()) {
          if (acquired.error().code() == ErrorCode::Interrupted && state->active_readers == 0U) {
            state->interrupted.store(false, std::memory_order_release);
          }
          return Fail(std::move(acquired.error()));
        }
        holds_read_reference = true;
      }
      const auto generation = state->catalog_initialized
                                  ? std::optional<std::uint64_t>{state->catalog_generation}
                                  : std::nullopt;
      auto attached = Exec().vm.AttachExecutionContext(VmExecutionContext{
          *state->database, generation, state->temporary_storage, &state->interrupted});
      if (!attached.has_value()) {
        Error error = session_detail::ReconcileSchemaGuardFailure(
            *state, Exec().vm.schema_expired(), std::move(attached.error()));
        if (error.code() == ErrorCode::OutOfMemory) {
          FailForOutOfMemory();
          return std::unexpected(Error::OutOfMemory());
        }
        return FailAndRelease(std::move(error));
      }
    }

    auto stepped = Exec().vm.Step();
    if (!stepped.has_value()) {
      Error error = session_detail::ReconcileSchemaGuardFailure(*state, Exec().vm.schema_expired(),
                                                                std::move(stepped.error()));
      return FailAndRelease(std::move(error));
    }
    if (*stepped == VmStep::Row) {
      lifecycle = StatementState::Row;
      return ReadStep::Row;
    }

    auto detached = Exec().vm.DetachExecutionContext();
    if (!detached.has_value()) {
      return FailAndRelease(std::move(detached.error()));
    }
    if (holds_read_reference) {
      auto released = state->ReleaseReadReference();
      holds_read_reference = false;
      if (!released.has_value()) {
        return Fail(std::move(released.error()));
      }
    }
    lifecycle = StatementState::Done;
    return ReadStep::Done;
  }

  [[nodiscard]] Status Reset() {
    if (!valid()) {
      return std::unexpected(Misuse("cannot reset a finalized statement"));
    }

    auto cleanup = state->CleanupBarrier();
    if (!cleanup.has_value()) {
      if (last_error.has_value()) {
        return std::unexpected(
            CombineErrors(*last_error, cleanup.error(), "pending read-state cleanup"));
      }
      return cleanup;
    }

    std::optional<Error> previous;
    if (lifecycle == StatementState::Error && last_error.has_value()) {
      previous = std::move(last_error);
      last_error.reset();
    }
    auto reset = Exec().vm.Reset();
    if (!reset.has_value()) {
      return std::unexpected(std::move(reset.error()));
    }
    if (holds_read_reference) {
      auto released = state->ReleaseReadReference();
      holds_read_reference = false;
      if (!released.has_value()) {
        Error error = previous.has_value()
                          ? CombineErrors(*previous, released.error(), "read transaction cleanup")
                          : std::move(released.error());
        last_error = error;
        lifecycle = StatementState::Error;
        return std::unexpected(std::move(error));
      }
    }
    const bool was_running = lifecycle == StatementState::Row;
    lifecycle = StatementState::Ready;
    if (was_running && state->active_readers == 0U) {
      state->interrupted.store(false, std::memory_order_release);
    }
    if (previous.has_value()) {
      return std::unexpected(std::move(*previous));
    }
    return {};
  }

  [[nodiscard]] Status Finalize() {
    if (lifecycle == StatementState::Finalized) {
      return {};
    }

    std::optional<Error> primary;
    if (lifecycle == StatementState::Error && last_error.has_value()) {
      primary = std::move(last_error);
    }
    if (execution.has_value()) {
      auto reset = execution->vm.Reset();
      if (!reset.has_value() && !primary.has_value()) {
        primary = std::move(reset.error());
      }
    }
    if (holds_read_reference) {
      auto released = state->ReleaseReadReference();
      holds_read_reference = false;
      if (!released.has_value()) {
        primary = primary.has_value() ? std::optional<Error>{CombineErrors(
                                            *primary, released.error(), "read transaction cleanup")}
                                      : std::optional<Error>{std::move(released.error())};
      }
    } else if (state != nullptr) {
      auto cleanup = state->CleanupBarrier();
      if (!cleanup.has_value()) {
        primary = primary.has_value()
                      ? std::optional<Error>{CombineErrors(*primary, cleanup.error(),
                                                           "pending read-state cleanup")}
                      : std::optional<Error>{std::move(cleanup.error())};
      }
    }

    if (lifecycle == StatementState::Row && state != nullptr && state->active_readers == 0U) {
      state->interrupted.store(false, std::memory_order_release);
    }
    RecycleExecution();
    parameter_names.clear();
    sql.clear();
    last_error.reset();
    lifecycle = StatementState::Finalized;
    state.reset();
    if (primary.has_value()) {
      return std::unexpected(std::move(*primary));
    }
    return {};
  }

  void FailForOutOfMemory() noexcept {
    if (!valid()) {
      return;
    }
    if (state != nullptr) {
      session_detail::CleanupPreparationAfterAllocationFailure(*state);
    }
    try {
      if (execution.has_value()) {
        [[maybe_unused]] const auto reset = execution->vm.Reset();
      }
      if (holds_read_reference && state != nullptr) {
        holds_read_reference = false;
        [[maybe_unused]] const auto released = state->ReleaseReadReference();
      }
      last_error = Error::OutOfMemory();
      lifecycle = StatementState::Error;
    } catch (const std::bad_alloc&) {
      last_error.reset();
      lifecycle = StatementState::Error;
    } catch (const std::length_error&) {
      last_error.reset();
      lifecycle = StatementState::Error;
    }
  }

  void FinalizeNoThrow() noexcept {
    if (lifecycle == StatementState::Finalized) {
      return;
    }
    try {
      if (execution.has_value()) {
        [[maybe_unused]] const auto reset = execution->vm.Reset();
      }
      if (holds_read_reference && state != nullptr) {
        holds_read_reference = false;
        [[maybe_unused]] const auto released = state->ReleaseReadReference();
      } else if (state != nullptr) {
        [[maybe_unused]] const auto cleanup = state->CleanupBarrier();
      }
    } catch (const std::bad_alloc&) {
      holds_read_reference = false;
    } catch (const std::length_error&) {
      holds_read_reference = false;
    }
    if (lifecycle == StatementState::Row && state != nullptr && state->active_readers == 0U) {
      state->interrupted.store(false, std::memory_order_release);
    }
    holds_read_reference = false;
    RecycleExecution();
    parameter_names.clear();
    sql.clear();
    last_error.reset();
    lifecycle = StatementState::Finalized;
    state.reset();
  }

  std::shared_ptr<ReadSession::State> state;
  std::string sql;
  std::vector<std::optional<std::string>> parameter_names;
  std::optional<StatementExecution> execution;
  std::optional<Error> last_error;
  StatementState lifecycle = StatementState::Ready;
  bool holds_read_reference = false;
};

ReadSession::State::State(std::unique_ptr<Vfs> owned_vfs,
                          std::unique_ptr<BtreeDatabase> owned_database,
                          TemporaryStorageFactory owned_temporary_storage) noexcept
    : vfs(std::move(owned_vfs)),
      database(std::move(owned_database)),
      pager(&database->pager()),
      temporary_storage(std::move(owned_temporary_storage)) {
  pager->SetInterruptFlag(&interrupted);
}

ReadSession::State::~State() {
  recycled_statement.reset();
  recycled_parameter_names.clear();
  recycled_vm.Reset();
  recycled_program.Reset();
  recycled_physical_plan.Reset();
  recycled_logical_plan.Reset();
  recycled_bound_select.Reset();
  recycled_syntax_tree.Reset();
  if (pager != nullptr) {
    pager->SetInterruptFlag(nullptr);
  }
}

ReadStatement::ReadStatement(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

ReadStatement::ReadStatement(ReadStatement&& other) noexcept
    : impl_(std::move(other.impl_)), finalized_(std::exchange(other.finalized_, false)) {}

ReadStatement& ReadStatement::operator=(ReadStatement&& other) noexcept {
  if (this != &other) {
    if (impl_ != nullptr) {
      const std::shared_ptr<ReadSession::State> owner = impl_->state;
      impl_->FinalizeNoThrow();
      Impl::TryRecycle(owner, impl_);
      impl_.reset();
    }
    impl_ = std::move(other.impl_);
    finalized_ = std::exchange(other.finalized_, false);
  }
  return *this;
}

ReadStatement::~ReadStatement() {
  if (impl_ != nullptr) {
    const std::shared_ptr<ReadSession::State> owner = impl_->state;
    impl_->FinalizeNoThrow();
    Impl::TryRecycle(owner, impl_);
  }
}

bool ReadStatement::valid() const noexcept { return impl_ != nullptr && impl_->valid(); }

std::size_t ReadStatement::parameter_count() const noexcept {
  return valid() ? impl_->parameter_names.size() : 0U;
}

std::optional<std::string_view> ReadStatement::parameter_name(
    std::size_t parameter_index_value) const noexcept {
  if (!valid() || parameter_index_value == 0U ||
      parameter_index_value > impl_->parameter_names.size()) {
    return std::nullopt;
  }
  const auto& name = impl_->parameter_names[parameter_index_value - 1U];
  if (!name.has_value()) {
    return std::nullopt;
  }
  return *name;
}

std::size_t ReadStatement::parameter_index(std::string_view name) const noexcept {
  if (!valid()) {
    return 0U;
  }
  for (std::size_t index = 0; index < impl_->parameter_names.size(); ++index) {
    const auto& parameter_name = impl_->parameter_names[index];
    if (parameter_name == name) {
      return index + 1U;
    }
  }
  return 0U;
}

std::span<const ResultColumnMetadata> ReadStatement::result_columns() const noexcept {
  if (!valid()) {
    return {};
  }
  return impl_->Exec().program->result_columns();
}

std::span<const SqlValue> ReadStatement::row() const noexcept {
  return valid() ? impl_->Exec().vm.row() : std::span<const SqlValue>{};
}

Status ReadStatement::Bind(std::size_t parameter_index_value, const SqlValue& value) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot bind a finalized statement"));
    }
    if (impl_->lifecycle != StatementState::Ready) {
      return std::unexpected(Misuse("parameters can only be bound while a statement is ready"));
    }
    if (parameter_index_value == 0U || parameter_index_value > impl_->parameter_names.size()) {
      return std::unexpected(
          Error::Create(ErrorCode::OutOfRange, "parameter index is out of range"));
    }
    return impl_->Exec().vm.Bind(
        ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<ReadStep> ReadStatement::Step() {
  if (impl_ != nullptr && impl_->lifecycle == StatementState::Row && impl_->execution.has_value() &&
      impl_->state != nullptr && impl_->state->active_readers != 0U &&
      !impl_->execution->vm.has_pending_fast_error()) [[likely]] {
    VmStep vm_step = VmStep::Done;
    if (impl_->execution->vm.TryStepFast(vm_step)) {
      if (vm_step == VmStep::Row) [[likely]] {
        return ReadStep::Row;
      }
      try {
        auto detached = impl_->execution->vm.DetachExecutionContext();
        if (!detached.has_value()) {
          return impl_->FailAndRelease(std::move(detached.error()));
        }
        if (impl_->holds_read_reference) {
          auto released = impl_->state->ReleaseReadReference();
          impl_->holds_read_reference = false;
          if (!released.has_value()) {
            return impl_->Fail(std::move(released.error()));
          }
        }
        impl_->lifecycle = StatementState::Done;
        return ReadStep::Done;
      } catch (const std::bad_alloc&) {
        impl_->FailForOutOfMemory();
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::length_error&) {
        impl_->FailForOutOfMemory();
        return std::unexpected(Error::OutOfMemory());
      }
    }
    if (impl_->execution->vm.has_pending_fast_error()) {
      try {
        Error error = session_detail::ReconcileSchemaGuardFailure(
            *impl_->state, impl_->execution->vm.schema_expired(),
            impl_->execution->vm.TakePendingFastError());
        return impl_->FailAndRelease(std::move(error));
      } catch (const std::bad_alloc&) {
        impl_->FailForOutOfMemory();
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::length_error&) {
        impl_->FailForOutOfMemory();
        return std::unexpected(Error::OutOfMemory());
      }
    }
  }
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Misuse(finalized_ ? "cannot step a finalized statement"
                                               : "cannot step a moved-from statement"));
    }
    return impl_->Step();
  } catch (const std::bad_alloc&) {
    if (impl_ != nullptr) {
      impl_->FailForOutOfMemory();
    }
    return std::unexpected(Error::OutOfMemory());
  }
}

Status ReadStatement::Reset() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Misuse(finalized_ ? "cannot reset a finalized statement"
                                               : "cannot reset a moved-from statement"));
    }
    return impl_->Reset();
  } catch (const std::bad_alloc&) {
    if (impl_ != nullptr) {
      impl_->FailForOutOfMemory();
    }
    return std::unexpected(Error::OutOfMemory());
  }
}

Status ReadStatement::Finalize() {
  if (impl_ == nullptr) {
    return {};
  }
  const std::shared_ptr<ReadSession::State> owner = impl_->state;
  try {
    Status result = impl_->Finalize();
    finalized_ = true;
    Impl::TryRecycle(owner, impl_);
    return result;
  } catch (const std::bad_alloc&) {
    impl_->FinalizeNoThrow();
    finalized_ = true;
    Impl::TryRecycle(owner, impl_);
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<ReadSession> ReadSession::Open(std::string_view path, ReadSessionOptions options) {
  try {
    return Open(std::make_unique<NativeVfs>(), path, options);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<ReadSession> ReadSession::Open(std::unique_ptr<Vfs> vfs, std::string_view path,
                                      ReadSessionOptions options) {
  try {
    if (vfs == nullptr) {
      return std::unexpected(Misuse("read session requires an owned VFS"));
    }
    auto valid_options = ValidateTemporaryStorageOptions(options.temporary_storage);
    if (!valid_options.has_value()) {
      return std::unexpected(std::move(valid_options.error()));
    }
    auto database = BtreeDatabase::Open(*vfs, path);
    if (!database.has_value()) {
      return std::unexpected(std::move(database.error()));
    }
    auto temporary_storage =
        TemporaryStorageFactory::Create(*vfs, (*database)->pager(), options.temporary_storage);
    if (!temporary_storage.has_value()) {
      return std::unexpected(std::move(temporary_storage.error()));
    }
    auto state = std::make_shared<State>(std::move(vfs), std::move(*database),
                                         std::move(*temporary_storage));
    return ReadSession(std::move(state));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

ReadSession::ReadSession(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}

ReadSession::ReadSession(ReadSession&&) noexcept = default;

ReadSession& ReadSession::operator=(ReadSession&&) noexcept = default;

ReadSession::~ReadSession() = default;

bool ReadSession::valid() const noexcept { return state_ != nullptr; }

Result<ReadPrepareOutput> ReadSession::Prepare(Utf8View source) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot prepare on a moved-from read session"));
    }

    ParseResult parsed = ParseOneReusing(state_->recycled_syntax_tree, source);
    if (!parsed.has_value()) {
      return std::unexpected(ParseFailure(parsed.error()));
    }
    if (!parsed->tree.has_value()) {
      return ReadPrepareOutput{
          .statement = std::nullopt,
          .next_offset = parsed->next_offset,
      };
    }
    if (parsed->tree->explain_mode() != ExplainMode::None ||
        !std::holds_alternative<SelectStatement>(parsed->tree->statement())) {
      std::move(*parsed->tree).ReleaseStorageForReuse(state_->recycled_syntax_tree);
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "read session only supports SELECT statements"));
    }

    const std::size_t consumed = parsed->next_offset.value();
    if (consumed > source.size_bytes()) {
      std::move(*parsed->tree).ReleaseStorageForReuse(state_->recycled_syntax_tree);
      return std::unexpected(Internal("parser returned an out-of-range tail offset"));
    }
    const std::string_view consumed_sql = source.bytes().substr(0, consumed);

    if (state_->active_readers == 0U) {
      auto cleanup = state_->CleanupBarrier();
      if (!cleanup.has_value()) {
        std::move(*parsed->tree).ReleaseStorageForReuse(state_->recycled_syntax_tree);
        return std::unexpected(std::move(cleanup.error()));
      }
    }

    auto compiled =
        session_detail::CompilePreparedStatement(*state_, *parsed->tree, Utf8View{consumed_sql});
    if (!compiled.has_value()) {
      if (compiled.error().code() == ErrorCode::Interrupted && state_->active_readers == 0U) {
        state_->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(std::move(compiled.error()));
    }
    std::unique_ptr<ReadStatement::Impl> impl;
    if (state_->recycled_statement != nullptr) {
      impl = std::move(state_->recycled_statement);
      impl->Reinitialize(state_, consumed_sql, std::move(*compiled));
    } else {
      impl = std::make_unique<ReadStatement::Impl>(state_, std::string{consumed_sql},
                                                   std::move(*compiled));
    }
    ReadPrepareOutput output{
        .statement = std::nullopt,
        .next_offset = ByteOffset{consumed},
    };
    output.statement.emplace(ReadStatement(std::move(impl)));
    return output;
  } catch (const std::bad_alloc&) {
    if (state_ != nullptr) {
      session_detail::CleanupPreparationAfterAllocationFailure(*state_);
    }
    return std::unexpected(Error::OutOfMemory());
  }
}

void ReadSession::SetBusyHandler(BusyHandler handler) {
  if (valid()) {
    state_->pager->SetBusyHandler(std::move(handler));
  }
}

void ReadSession::SetBusyTimeout(std::chrono::milliseconds timeout) {
  if (valid()) {
    state_->pager->SetBusyTimeout(timeout);
  }
}

void ReadSession::Interrupt() noexcept {
  if (state_ != nullptr) {
    state_->interrupted.store(true, std::memory_order_release);
  }
}

bool ReadSession::is_interrupted() const noexcept {
  return state_ != nullptr && state_->interrupted.load(std::memory_order_acquire);
}

DatabaseLock ReadSession::database_lock() const noexcept {
  return valid() ? state_->pager->database_lock() : DatabaseLock::None;
}

bool ReadSession::wal_mode() const noexcept {
  return valid() && state_->pager->journal_mode() == JournalMode::Wal;
}

}  // namespace modern_sqlite
