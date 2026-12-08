#include "session_sql_runner.hpp"

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "session_internal.hpp"

namespace modern_sqlite::session_detail {
namespace {

[[nodiscard]] Error RunnerError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] InternalSqlFailure MakeSqlFailure(
    Error error, VmFailureAction action = VmFailureAction::Abort,
    std::uint64_t partial_changes = 0U,
    std::optional<std::int64_t> last_insert_rowid = std::nullopt) noexcept {
  return InternalSqlFailure{
      .error = std::move(error),
      .action = action,
      .partial_changes = partial_changes,
      .last_insert_rowid = last_insert_rowid,
  };
}

[[nodiscard]] std::vector<SqlValue> CloneRowValues(std::span<const SqlValue> row) {
  std::vector<SqlValue> out;
  out.reserve(row.size());
  for (const SqlValue& val : row) {
    out.push_back(val.Clone());
  }
  return out;
}

[[nodiscard]] OptimizerOptions MakeInternalOptimizerOptions(
    const InternalSqlContext& ctx) noexcept {
  OptimizerOptions opts = OptimizerOptionsOrCore(ctx.registrations);
  opts.allow_file_backed_automatic_indexes =
      ctx.temporary_storage != nullptr && ctx.temporary_storage->file_spill_enabled();
  opts.reverse_unordered_selects = ctx.reverse_unordered_selects;
  return opts;
}

[[nodiscard]] Result<VmExecutionContext> MakeExecutionContext(const InternalSqlContext& ctx) {
  if (ctx.writer != nullptr) {
    VmExecutionContext exec_ctx =
        ctx.temporary_storage != nullptr
            ? VmExecutionContext{*ctx.writer, ctx.catalog_generation, *ctx.temporary_storage,
                                 ctx.interrupted}
            : VmExecutionContext{*ctx.writer, ctx.catalog_generation, ctx.interrupted};
    if (!ctx.extra_databases.empty()) {
      exec_ctx.WithExtraDatabases(ctx.extra_databases);
    }
    if (ctx.update_hook != nullptr && ctx.update_hook->callback != nullptr) {
      exec_ctx.WithUpdateHook(ctx.update_hook);
    }
    return exec_ctx;
  }
  if (ctx.database == nullptr) {
    return std::unexpected(
        RunnerError(ErrorCode::Internal, "internal SQL runner requires database or writer"));
  }
  VmExecutionContext exec_ctx =
      ctx.temporary_storage != nullptr
          ? VmExecutionContext{*ctx.database, ctx.catalog_generation, *ctx.temporary_storage,
                               ctx.interrupted}
          : VmExecutionContext{*ctx.database, ctx.catalog_generation, ctx.interrupted};
  if (!ctx.extra_databases.empty()) {
    exec_ctx.WithExtraDatabases(ctx.extra_databases);
  }
  if (ctx.update_hook != nullptr && ctx.update_hook->callback != nullptr) {
    exec_ctx.WithUpdateHook(ctx.update_hook);
  }
  return exec_ctx;
}

struct CompiledInternalVm {
  bool ignored = false;
  // Heap-allocated so BytecodeProgram address stays stable across moves while Vm holds a pointer
  // to it; declared before vm so vm is destroyed first.
  std::unique_ptr<BytecodeProgram> program{};
  std::optional<Vm> vm{};
};

[[nodiscard]] std::expected<CompiledInternalVm, InternalSqlFailure> CompileAndAttachInternalVm(
    const InternalSqlContext& ctx, SyntaxTree tree, std::span<const SqlValue> params,
    bool expect_mutation) {
  auto bound = BindStatement(std::move(tree), ctx.catalog, BindEnvOrCore(ctx.registrations),
                             BindOptions{}, ctx.trigger_bind_context);
  if (!bound.has_value()) {
    return std::unexpected(MakeSqlFailure(
        RunnerError(bound.error().base_error_code(), std::string{bound.error().detail})));
  }
  if (ctx.check_limits && ctx.limits != nullptr) {
    if (auto lim = ValidateStatementLimits(*ctx.limits, *bound); !lim.has_value()) {
      return std::unexpected(MakeSqlFailure(std::move(lim.error())));
    }
  }
  if (ctx.check_authorizer && ctx.authorizer != nullptr && ctx.authorizer->callback != nullptr &&
      ctx.catalog != nullptr) {
    auto auth = AuthorizeBoundStatement(*ctx.authorizer, *bound, *ctx.catalog, ctx.auth_options);
    if (!auth.has_value()) {
      return std::unexpected(MakeSqlFailure(std::move(auth.error())));
    }
    if (*auth == AuthorizationOutcome::IgnoreStatement) {
      return CompiledInternalVm{.ignored = true};
    }
  }
  auto logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    return std::unexpected(MakeSqlFailure(
        RunnerError(logical.error().base_error_code(), std::string{logical.error().detail})));
  }
  auto physical =
      OptimizeLogicalStatementPlan(std::move(*logical), MakeInternalOptimizerOptions(ctx));
  if (!physical.has_value()) {
    return std::unexpected(MakeSqlFailure(
        RunnerError(physical.error().base_error_code(), std::string{physical.error().detail})));
  }
  std::unique_ptr<BytecodeProgram> program;
  if (expect_mutation) {
    const auto* mutation_plan = std::get_if<PhysicalMutationPlan>(&*physical);
    if (mutation_plan == nullptr) {
      return std::unexpected(
          MakeSqlFailure(RunnerError(ErrorCode::Internal, "expected mutation physical plan")));
    }
    auto lowered = LowerPlan(*mutation_plan);
    if (!lowered.has_value()) {
      return std::unexpected(MakeSqlFailure(
          RunnerError(lowered.error().base_error_code(), std::string{lowered.error().detail})));
    }
    program = std::make_unique<BytecodeProgram>(std::move(*lowered));
  } else {
    const auto* read_plan = std::get_if<PhysicalPlan>(&*physical);
    if (read_plan == nullptr) {
      return std::unexpected(
          MakeSqlFailure(RunnerError(ErrorCode::Internal, "expected SELECT physical plan")));
    }
    auto lowered = LowerPlan(*read_plan);
    if (!lowered.has_value()) {
      return std::unexpected(MakeSqlFailure(
          RunnerError(lowered.error().base_error_code(), std::string{lowered.error().detail})));
    }
    program = std::make_unique<BytecodeProgram>(std::move(*lowered));
  }

  auto vm = Vm::Create(*program, VmEnvOrCore(ctx.registrations), ctx.vm_limits);
  if (!vm.has_value()) {
    return std::unexpected(MakeSqlFailure(std::move(vm.error())));
  }
  for (std::size_t i = 0U; i < params.size() && i < program->parameter_count(); ++i) {
    if (auto bound_param = vm->Bind(ParameterId{static_cast<std::uint32_t>(i)}, params[i]);
        !bound_param.has_value()) {
      return std::unexpected(MakeSqlFailure(std::move(bound_param.error())));
    }
  }
  auto exec_ctx = MakeExecutionContext(ctx);
  if (!exec_ctx.has_value()) {
    return std::unexpected(MakeSqlFailure(std::move(exec_ctx.error())));
  }
  if (auto attached = vm->AttachExecutionContext(*exec_ctx); !attached.has_value()) {
    return std::unexpected(MakeSqlFailure(std::move(attached.error())));
  }
  return CompiledInternalVm{
      .ignored = false,
      .program = std::move(program),
      .vm = std::move(*vm),
  };
}

}  // namespace

std::expected<InternalQueryResult, InternalSqlFailure> RunInternalQuery(
    const InternalSqlContext& ctx, std::string_view sql, std::span<const SqlValue> params) {
  auto parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value()) {
    return std::unexpected(MakeSqlFailure(ParseFailure(parsed.error())));
  }
  if (!parsed->tree.has_value()) {
    if (ctx.allow_empty_sql) {
      return InternalQueryResult{};
    }
    return std::unexpected(MakeSqlFailure(
        RunnerError(ErrorCode::Generic, "unable to parse internal query: " + std::string{sql})));
  }
  auto compiled = CompileAndAttachInternalVm(ctx, std::move(*parsed->tree), params, false);
  if (!compiled.has_value()) {
    return std::unexpected(std::move(compiled.error()));
  }
  if (compiled->ignored || compiled->program == nullptr || !compiled->vm.has_value()) {
    return InternalQueryResult{};
  }
  InternalQueryResult out;
  for (const ResultColumnMetadata& col : compiled->program->result_columns()) {
    out.column_names.push_back(col.name);
  }
  while (true) {
    auto stepped = compiled->vm->Step();
    if (!stepped.has_value()) {
      const VmFailureAction action = compiled->vm->failure_action();
      [[maybe_unused]] const Status detached = compiled->vm->DetachExecutionContext();
      return std::unexpected(MakeSqlFailure(std::move(stepped.error()), action));
    }
    if (*stepped == VmStep::Done) {
      break;
    }
    out.rows.push_back(CloneRowValues(compiled->vm->row()));
  }
  if (auto detached = compiled->vm->DetachExecutionContext(); !detached.has_value()) {
    return std::unexpected(MakeSqlFailure(std::move(detached.error())));
  }
  return out;
}

Result<InternalQueryResult> RunInternalReadOnlyQuery(const InternalSqlContext& ctx,
                                                     std::string_view sql,
                                                     std::span<const SqlValue> params) {
  auto res = RunInternalQuery(ctx, sql, params);
  if (!res.has_value()) {
    return std::unexpected(std::move(res.error().error));
  }
  return std::move(*res);
}

std::expected<InternalDmlResult, InternalSqlFailure> RunInternalDml(
    const InternalSqlContext& ctx, SyntaxTree tree, std::span<const SqlValue> params) {
  auto compiled = CompileAndAttachInternalVm(ctx, std::move(tree), params, true);
  if (!compiled.has_value()) {
    return std::unexpected(std::move(compiled.error()));
  }
  if (compiled->ignored || !compiled->vm.has_value()) {
    return InternalDmlResult{};
  }
  while (true) {
    auto stepped = compiled->vm->Step();
    if (!stepped.has_value()) {
      const VmFailureAction action = compiled->vm->failure_action();
      const std::uint64_t vm_changes = compiled->vm->change_count();
      const std::optional<std::int64_t> vm_lid = compiled->vm->last_insert_rowid_event();
      [[maybe_unused]] const Status detached = compiled->vm->DetachExecutionContext();
      return std::unexpected(
          MakeSqlFailure(std::move(stepped.error()), action, vm_changes, vm_lid));
    }
    if (*stepped == VmStep::Done) {
      break;
    }
  }
  InternalDmlResult out{
      .changes = compiled->vm->change_count(),
      .last_insert_rowid = compiled->vm->last_insert_rowid_event(),
  };
  if (auto detached = compiled->vm->DetachExecutionContext(); !detached.has_value()) {
    return std::unexpected(MakeSqlFailure(std::move(detached.error())));
  }
  return out;
}

}  // namespace modern_sqlite::session_detail
