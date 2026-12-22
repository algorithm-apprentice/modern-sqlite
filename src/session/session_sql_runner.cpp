#include "session_sql_runner.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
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
  opts.publish_access_candidates = false;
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

[[nodiscard]] bool CanUseInternalSqlCache(const InternalSqlContext& ctx,
                                          std::string_view sql) noexcept {
  if (ctx.internal_sql_cache == nullptr || ctx.catalog == nullptr || sql.empty() ||
      sql.size() > InternalSqlCache::kMaxCachedSqlBytes) {
    return false;
  }
  if (ctx.check_authorizer && ctx.authorizer != nullptr && ctx.authorizer->callback != nullptr) {
    return false;
  }
  if (ctx.registrations != nullptr && ctx.registrations_owner == nullptr) {
    return false;
  }
  return true;
}

[[nodiscard]] InternalSqlCache::LookupKey MakeCacheLookupKey(const InternalSqlContext& ctx,
                                                             std::string_view sql,
                                                             bool expect_mutation) noexcept {
  const bool allow_auto_index =
      ctx.temporary_storage != nullptr && ctx.temporary_storage->file_spill_enabled();
  const bool limits_checked = ctx.check_limits && ctx.limits != nullptr;
  return InternalSqlCache::LookupKey{
      .sql = sql,
      .catalog_generation = ctx.catalog_generation,
      .catalog_version = ctx.catalog->version(),
      .registration_generation = ctx.registrations != nullptr ? ctx.registrations->generation : 0U,
      .vm_limits = ctx.vm_limits,
      .expect_mutation = expect_mutation,
      .allow_auto_index = allow_auto_index,
      .reverse_unordered_selects = ctx.reverse_unordered_selects,
      .limits_checked = limits_checked,
      .synthetic_parameter_count = limits_checked ? ctx.synthetic_parameter_count : 0U,
      .trigger_bind_context = ctx.trigger_bind_context,
  };
}

[[nodiscard]] const TriggerRowValues* ResolveTriggerSlotRow(
    const TriggerBindContext* trigger_ctx, const TriggerBoundValueSlot& slot) noexcept {
  if (trigger_ctx == nullptr) {
    return nullptr;
  }
  switch (slot.source) {
    case TriggerRowSource::Old:
      return trigger_ctx->old_row;
    case TriggerRowSource::New:
      return trigger_ctx->new_row;
    case TriggerRowSource::Excluded:
      return trigger_ctx->excluded_row;
    case TriggerRowSource::Returning:
      return trigger_ctx->returning_row;
    case TriggerRowSource::ExtraOuter:
      return slot.extra_index < trigger_ctx->extra_outer_rows.size()
                 ? trigger_ctx->extra_outer_rows[slot.extra_index].row
                 : nullptr;
  }
  return nullptr;
}

[[nodiscard]] Status BindInternalVmParameters(Vm& vm, const CompiledInternalProgram& compiled,
                                              std::span<const SqlValue> params,
                                              const TriggerBindContext* trigger_ctx) {
  const std::size_t user_count =
      std::min<std::size_t>(params.size(), static_cast<std::size_t>(compiled.user_parameter_count));
  for (std::size_t i = 0U; i < user_count; ++i) {
    if (auto bound = vm.Bind(ParameterId{static_cast<std::uint32_t>(i)}, params[i]);
        !bound.has_value()) {
      return bound;
    }
  }
  for (const TriggerBoundValueSlot& slot : compiled.trigger_slots) {
    const TriggerRowValues* const row = ResolveTriggerSlotRow(trigger_ctx, slot);
    if (row == nullptr) {
      return std::unexpected(
          RunnerError(ErrorCode::Internal, "missing trigger row for cached parameter slot"));
    }
    const ParameterId param{slot.parameter.value()};
    if (slot.is_rowid) {
      if (auto bound = vm.BindInt64(param, row->rowid); !bound.has_value()) {
        return bound;
      }
      continue;
    }
    const SqlValue* val_ptr = nullptr;
    if (slot.prefer_unqualified && slot.column_index < row->unqualified_values.size()) {
      const std::optional<SqlValue>& unqual = row->unqualified_values[slot.column_index];
      if (unqual.has_value()) {
        val_ptr = &*unqual;
      }
    }
    if (val_ptr == nullptr && slot.column_index < row->values.size()) {
      val_ptr = &row->values[slot.column_index];
    }
    const Status bound = val_ptr != nullptr ? vm.Bind(param, *val_ptr) : vm.Bind(param, SqlValue{});
    if (!bound.has_value()) {
      return bound;
    }
  }
  return {};
}

struct PreparedInternalVm final {
  PreparedInternalVm() noexcept = default;
  explicit PreparedInternalVm(bool is_ignored) noexcept : ignored(is_ignored) {}
  PreparedInternalVm(std::size_t slot,
                     std::shared_ptr<const CompiledInternalProgram> owned_compiled,
                     std::optional<Vm> owned_vm) noexcept
      : cache_slot(slot), compiled(std::move(owned_compiled)), vm(std::move(owned_vm)) {}
  PreparedInternalVm(const PreparedInternalVm&) = delete;
  PreparedInternalVm& operator=(const PreparedInternalVm&) = delete;
  PreparedInternalVm(PreparedInternalVm&&) noexcept = default;
  // Deleted so forward-order member move-assignment can never destroy compiled before vm.
  PreparedInternalVm& operator=(PreparedInternalVm&&) = delete;
  ~PreparedInternalVm() = default;

  bool ignored = false;
  std::size_t cache_slot = InternalSqlCache::kNoSlot;
  // compiled is declared before vm so vm always drops before program and registrations.
  std::shared_ptr<const CompiledInternalProgram> compiled{};
  std::optional<Vm> vm{};
};

[[nodiscard]] std::expected<PreparedInternalVm, InternalSqlFailure> BindAndAttachPreparedVm(
    const InternalSqlContext& ctx, std::size_t cache_slot,
    std::shared_ptr<const CompiledInternalProgram> compiled, std::optional<Vm> borrowed_vm,
    std::span<const SqlValue> params) {
  std::optional<Vm> vm = std::move(borrowed_vm);
  if (!vm.has_value()) {
    const SessionRegistrationSnapshot* const effective_regs =
        compiled->registrations != nullptr ? compiled->registrations.get() : ctx.registrations;
    auto created = Vm::Create(*compiled->program, VmEnvOrCore(effective_regs), ctx.vm_limits);
    if (!created.has_value()) {
      return std::unexpected(MakeSqlFailure(std::move(created.error())));
    }
    vm.emplace(std::move(*created));
  }
  if (auto bound = BindInternalVmParameters(*vm, *compiled, params, ctx.trigger_bind_context);
      !bound.has_value()) {
    return std::unexpected(MakeSqlFailure(std::move(bound.error())));
  }
  auto exec_ctx = MakeExecutionContext(ctx);
  if (!exec_ctx.has_value()) {
    return std::unexpected(MakeSqlFailure(std::move(exec_ctx.error())));
  }
  if (!vm->TryAttachExecutionContextFast(*exec_ctx)) {
    if (auto attached = vm->AttachExecutionContext(*exec_ctx); !attached.has_value()) {
      return std::unexpected(MakeSqlFailure(std::move(attached.error())));
    }
  }
  return PreparedInternalVm{cache_slot, std::move(compiled), std::move(vm)};
}

[[nodiscard]] std::expected<PreparedInternalVm, InternalSqlFailure> CompileAndAttachInternalVm(
    const InternalSqlContext& ctx, std::string_view sql, std::optional<SyntaxTree> pre_parsed,
    std::span<const SqlValue> params, bool expect_mutation) {
  const bool use_cache = CanUseInternalSqlCache(ctx, sql);
  std::optional<InternalSqlCache::LookupKey> cache_key;
  if (use_cache) {
    cache_key = MakeCacheLookupKey(ctx, sql, expect_mutation);
    if (auto hit = ctx.internal_sql_cache->TryBorrow(*cache_key); hit.has_value()) {
      return BindAndAttachPreparedVm(ctx, hit->slot, std::move(hit->compiled), std::move(hit->vm),
                                     params);
    }
  }

  std::optional<SyntaxTree> tree = std::move(pre_parsed);
  if (!tree.has_value()) {
    auto parsed = ParseOne(Utf8View{sql});
    if (!parsed.has_value()) {
      return std::unexpected(MakeSqlFailure(ParseFailure(parsed.error())));
    }
    if (!parsed->tree.has_value()) {
      if (!expect_mutation && ctx.allow_empty_sql) {
        return PreparedInternalVm{true};
      }
      return std::unexpected(MakeSqlFailure(
          RunnerError(expect_mutation ? ErrorCode::Internal : ErrorCode::Generic,
                      expect_mutation ? "internal trigger DML failed to parse"
                                      : ("unable to parse internal query: " + std::string{sql}))));
    }
    tree.emplace(std::move(*parsed->tree));
  }

  TriggerParameterSlots collected_slots;
  std::optional<TriggerBindContext> parameterized_trigger_ctx;
  const TriggerBindContext* effective_trigger_ctx = ctx.trigger_bind_context;
  if (use_cache && ctx.trigger_bind_context != nullptr) {
    parameterized_trigger_ctx.emplace(*ctx.trigger_bind_context);
    parameterized_trigger_ctx->parameter_slots = &collected_slots;
    effective_trigger_ctx = &*parameterized_trigger_ctx;
  }

  auto bound = BindStatement(std::move(*tree), ctx.catalog, BindEnvOrCore(ctx.registrations),
                             BindOptions{}, effective_trigger_ctx);
  if (!bound.has_value()) {
    return std::unexpected(MakeSqlFailure(
        RunnerError(bound.error().base_error_code(), std::string{bound.error().detail})));
  }
  if (ctx.check_limits && ctx.limits != nullptr) {
    const std::size_t total_synthetic =
        ctx.synthetic_parameter_count + collected_slots.slots.size();
    if (auto lim = ValidateStatementLimits(*ctx.limits, *bound, total_synthetic);
        !lim.has_value()) {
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
      return PreparedInternalVm{true};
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

  auto compiled = std::make_shared<CompiledInternalProgram>();
  compiled->registrations = ctx.registrations_owner;
  const std::uint32_t total_params = program->parameter_count();
  const std::size_t trigger_param_count = collected_slots.slots.size();
  compiled->user_parameter_count =
      total_params >= trigger_param_count
          ? static_cast<std::uint32_t>(total_params - trigger_param_count)
          : 0U;
  compiled->trigger_slots = std::move(collected_slots.slots);
  if (!expect_mutation) {
    compiled->column_names.reserve(program->result_columns().size());
    for (const ResultColumnMetadata& col : program->result_columns()) {
      compiled->column_names.push_back(col.name);
    }
  }
  compiled->program = std::move(program);

  std::size_t cache_slot = InternalSqlCache::kNoSlot;
  if (use_cache && cache_key.has_value() && !collected_slots.literal_fallback) {
    cache_slot = ctx.internal_sql_cache->Insert(*cache_key, compiled);
  }
  return BindAndAttachPreparedVm(ctx, cache_slot, std::move(compiled), std::nullopt, params);
}

void TryRecycleInternalVm(const InternalSqlContext& ctx, PreparedInternalVm& prepared) {
  if (prepared.cache_slot == InternalSqlCache::kNoSlot || ctx.internal_sql_cache == nullptr ||
      prepared.compiled == nullptr || !prepared.vm.has_value()) {
    return;
  }
  try {
    const bool reset_ok = prepared.vm->TryResetFast() || prepared.vm->Reset().has_value();
    if (reset_ok && prepared.vm->ClearBindings().has_value()) {
      ctx.internal_sql_cache->ReturnVm(prepared.cache_slot, prepared.compiled,
                                       std::move(*prepared.vm));
      prepared.vm.reset();
    }
  } catch (...) {
    prepared.vm.reset();
  }
}

[[nodiscard]] std::expected<InternalDmlResult, InternalSqlFailure> ExecutePreparedDml(
    const InternalSqlContext& ctx, PreparedInternalVm& prepared) {
  if (prepared.ignored || !prepared.vm.has_value()) {
    return InternalDmlResult{};
  }
  while (true) {
    auto stepped = prepared.vm->Step();
    if (!stepped.has_value()) {
      const VmFailureAction action = prepared.vm->failure_action();
      const std::uint64_t vm_changes = prepared.vm->change_count();
      const std::optional<std::int64_t> vm_lid = prepared.vm->last_insert_rowid_event();
      [[maybe_unused]] const Status detached = prepared.vm->DetachExecutionContext();
      return std::unexpected(
          MakeSqlFailure(std::move(stepped.error()), action, vm_changes, vm_lid));
    }
    if (*stepped == VmStep::Done) {
      break;
    }
  }
  InternalDmlResult out{
      .changes = prepared.vm->change_count(),
      .last_insert_rowid = prepared.vm->last_insert_rowid_event(),
  };
  if (!prepared.vm->TryDetachExecutionContextFast()) {
    if (auto detached = prepared.vm->DetachExecutionContext(); !detached.has_value()) {
      return std::unexpected(MakeSqlFailure(std::move(detached.error())));
    }
  }
  TryRecycleInternalVm(ctx, prepared);
  return out;
}

}  // namespace

std::expected<InternalQueryResult, InternalSqlFailure> RunInternalQuery(
    const InternalSqlContext& ctx, std::string_view sql, std::span<const SqlValue> params) {
  auto prepared = CompileAndAttachInternalVm(ctx, sql, std::nullopt, params, false);
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (prepared->ignored || prepared->compiled == nullptr || !prepared->vm.has_value()) {
    return InternalQueryResult{};
  }
  InternalQueryResult out;
  out.column_names = prepared->compiled->column_names;
  while (true) {
    auto stepped = prepared->vm->Step();
    if (!stepped.has_value()) {
      const VmFailureAction action = prepared->vm->failure_action();
      [[maybe_unused]] const Status detached = prepared->vm->DetachExecutionContext();
      return std::unexpected(MakeSqlFailure(std::move(stepped.error()), action));
    }
    if (*stepped == VmStep::Done) {
      break;
    }
    out.rows.push_back(CloneRowValues(prepared->vm->row()));
  }
  if (!prepared->vm->TryDetachExecutionContextFast()) {
    if (auto detached = prepared->vm->DetachExecutionContext(); !detached.has_value()) {
      return std::unexpected(MakeSqlFailure(std::move(detached.error())));
    }
  }
  TryRecycleInternalVm(ctx, *prepared);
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
  const std::string owned_sql{tree.source().bytes()};
  auto prepared = CompileAndAttachInternalVm(ctx, owned_sql, std::move(tree), params, true);
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  return ExecutePreparedDml(ctx, *prepared);
}

std::expected<InternalDmlResult, InternalSqlFailure> RunInternalDmlSql(
    const InternalSqlContext& ctx, std::string_view sql, std::span<const SqlValue> params) {
  auto prepared = CompileAndAttachInternalVm(ctx, sql, std::nullopt, params, true);
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  return ExecutePreparedDml(ctx, *prepared);
}

}  // namespace modern_sqlite::session_detail
