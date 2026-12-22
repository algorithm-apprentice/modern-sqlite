#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LoweringResult<RegisterId> PlanLowerer::AllocateRegisters(std::size_t count) {
  if (count >
      static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) - next_register_) {
    return std::unexpected(
        ProgramFailure(ProgramError{.code = ProgramErrorCode::RegisterLimitExceeded},
                       "lowering register count exceeds the bytecode identity range"));
  }
  const RegisterId first{static_cast<std::uint32_t>(next_register_)};
  next_register_ += count;
  return first;
}

LoweringResult<void> PlanLowerer::BeginExpressionRegisterLayout() {
  if (statement_.expression_layout_initialized) {
    return {};
  }
  const std::size_t expression_count = expressions_.size();
  if (expression_count > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        ProgramFailure(ProgramError{.code = ProgramErrorCode::RegisterLimitExceeded},
                       "bound expression count exceeds the bytecode identity range"));
  }
  next_register_ = expression_count;
  expression_register_blocks_.resize(expression_count);
  literal_constants_.resize(expression_count);

  for (std::size_t index = 0; index < expression_count; ++index) {
    if (std::holds_alternative<BoundScalarCallExpression>(expressions_[index].payload)) {
      continue;
    }
    const auto count = ExpressionArgumentCount(expressions_[index]);
    if (!count.has_value()) {
      continue;
    }
    auto block = AllocateRegisters(*count);
    if (!block.has_value()) {
      return std::unexpected(block.error());
    }
    expression_register_blocks_[index] = *block;
  }
  statement_.expression_layout_initialized = true;
  return {};
}

LoweringResult<void> PlanLowerer::FinishRegisterLayout() {
  if (next_register_ > limits_.maximum_registers) {
    return std::unexpected(
        ProgramFailure(ProgramError{.code = ProgramErrorCode::RegisterLimitExceeded},
                       "lowering register count exceeds the configured limit"));
  }
  if (parameters_.size() > std::numeric_limits<std::uint32_t>::max() ||
      parameters_.size() > limits_.maximum_parameters) {
    return std::unexpected(
        ProgramFailure(ProgramError{.code = ProgramErrorCode::ParameterLimitExceeded},
                       "lowering parameter count exceeds the configured limit"));
  }

  register_count_ = static_cast<std::uint32_t>(next_register_);
  parameter_count_ = static_cast<std::uint32_t>(parameters_.size());
  return {};
}

LoweringResult<void> PlanLowerer::AllocateAggregateInvocationRegisters() {
  if (aggregate_program_ == nullptr) {
    return std::unexpected(InternalFailure("aggregate program is unavailable"));
  }
  auto& agg = EnsureAgg();
  agg.argument_blocks.resize(aggregate_invocations_.size());
  agg.result_registers.resize(aggregate_invocations_.size());
  agg.descriptors.resize(aggregate_invocations_.size());
  for (const BoundAggregateInvocationId invocation_id : aggregate_program_->invocations) {
    const BoundAggregateInvocation& invocation = aggregate_invocations_[invocation_id.value()];
    auto arguments = AllocateRegisters(invocation.arguments.size());
    auto result = AllocateRegisters(1);
    if (!arguments.has_value()) {
      return std::unexpected(arguments.error());
    }
    if (!result.has_value()) {
      return std::unexpected(result.error());
    }
    agg.argument_blocks[invocation_id.value()] = *arguments;
    agg.result_registers[invocation_id.value()] = *result;
  }
  return {};
}

LoweringResult<void> PlanLowerer::AllocateQueryAggregateInvocationRegisters() {
  auto& agg = EnsureAgg();
  agg.argument_blocks.resize(aggregate_invocations_.size());
  agg.result_registers.resize(aggregate_invocations_.size());
  agg.descriptors.resize(aggregate_invocations_.size());
  for (const BoundQueryCore& query_core : bound_select_->query_cores()) {
    const auto* core = std::get_if<BoundSelectCore>(&query_core);
    if (core == nullptr || !core->aggregate.has_value()) {
      continue;
    }
    for (const BoundAggregateInvocationId id : core->aggregate->invocations) {
      const BoundAggregateInvocation& invocation = aggregate_invocations_[id.value()];
      auto arguments = AllocateRegisters(invocation.arguments.size());
      auto result = AllocateRegisters(1);
      if (!arguments.has_value()) {
        return std::unexpected(arguments.error());
      }
      if (!result.has_value()) {
        return std::unexpected(result.error());
      }
      agg.argument_blocks[id.value()] = *arguments;
      agg.result_registers[id.value()] = *result;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::AllocateAggregateResultRegisters() {
  auto result_block = AllocateRegisters(bound_select_->result_columns().size());
  if (!result_block.has_value()) {
    return std::unexpected(result_block.error());
  }
  read_registers_->result_block_first = *result_block;
  return {};
}

LoweringResult<void> PlanLowerer::AllocateGlobalRepresentativeRegisters() {
  if (!global_representative_query_) {
    return {};
  }
  auto representative = AllocateRegisters(global_representative_leaves_.size());
  if (!representative.has_value()) {
    return std::unexpected(representative.error());
  }
  auto& rv = EnsureRepVecs();
  rv.global_representative_registers.reserve(global_representative_leaves_.size());
  for (std::size_t index = 0; index < global_representative_leaves_.size(); ++index) {
    rv.global_representative_registers.emplace_back(representative->value() +
                                                    static_cast<std::uint32_t>(index));
  }
  if (auto mapped = MapAggregateLeafRegisters(global_representative_leaves_,
                                              rv.global_representative_registers,
                                              rv.global_representative_register_map);
      !mapped.has_value()) {
    return mapped;
  }
  if (HasAggregateRepresentativeController()) {
    auto comparison = AllocateRegisters(1);
    auto effect = AllocateRegisters(1);
    auto replacement = AllocateRegisters(1);
    if (!comparison.has_value()) {
      return std::unexpected(comparison.error());
    }
    if (!effect.has_value()) {
      return std::unexpected(effect.error());
    }
    if (!replacement.has_value()) {
      return std::unexpected(replacement.error());
    }
    read_registers_->global_representative_comparison_register = *comparison;
    read_registers_->global_representative_effect_register = *effect;
    read_registers_->global_representative_replace_register = *replacement;
    return {};
  }
  auto has_row = AllocateRegisters(1);
  if (!has_row.has_value()) {
    return std::unexpected(has_row.error());
  }
  read_registers_->global_has_representative_row_register = *has_row;
  return {};
}

LoweringResult<void> PlanLowerer::AllocateGlobalLimitRegisters() {
  if (limit_ == nullptr) {
    return {};
  }
  auto limit_register = AllocateRegisters(1);
  if (!limit_register.has_value()) {
    return std::unexpected(limit_register.error());
  }
  read_registers_->limit_register = *limit_register;
  if (!limit_->offset.has_value()) {
    return {};
  }
  auto offset_register = AllocateRegisters(1);
  auto zero_register = AllocateRegisters(1);
  auto one_register = AllocateRegisters(1);
  auto comparison_register = AllocateRegisters(1);
  if (!offset_register.has_value()) {
    return std::unexpected(offset_register.error());
  }
  if (!zero_register.has_value()) {
    return std::unexpected(zero_register.error());
  }
  if (!one_register.has_value()) {
    return std::unexpected(one_register.error());
  }
  if (!comparison_register.has_value()) {
    return std::unexpected(comparison_register.error());
  }
  read_registers_->offset_register = *offset_register;
  read_registers_->zero_register = *zero_register;
  read_registers_->one_register = *one_register;
  read_registers_->comparison_register = *comparison_register;
  return {};
}

LoweringResult<void> PlanLowerer::AllocateIndexAccessRegisters(
    std::size_t key_count, bool table_lookup, bool two_pass_null_order,
    std::uint32_t minimum_lookup_registers) {
  if (key_count != 0U) {
    auto key = AllocateRegisters(key_count);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    read_registers_->index_key_first = *key;
    read_registers_->index_key_capacity = static_cast<std::uint32_t>(key_count);
  }
  if (two_pass_null_order) {
    auto pass = AllocateRegisters(1);
    if (!pass.has_value()) {
      return std::unexpected(pass.error());
    }
    read_registers_->index_null_pass = *pass;
  }
  if (table_lookup) {
    std::uint32_t needed_regs = std::max<std::uint32_t>(1U, minimum_lookup_registers);
    if (index_scan_ != nullptr && bound_select_ != nullptr && bound_select_->catalog() != nullptr &&
        index_scan_->table.value < bound_select_->catalog()->tables().size()) {
      const CatalogTable& tbl = bound_select_->catalog()->table(index_scan_->table);
      if (tbl.without_rowid) {
        if (const auto pk_id = bound_select_->catalog()->primary_key_index(index_scan_->table);
            pk_id.has_value()) {
          needed_regs = std::max(
              needed_regs,
              static_cast<std::uint32_t>(bound_select_->catalog()->index(*pk_id).key_term_count));
        }
      }
    }
    if (!read_registers_->index_rowid_register.has_value() ||
        needed_regs > read_registers_->index_lookup_register_capacity) {
      auto rowid = AllocateRegisters(needed_regs);
      if (!rowid.has_value()) {
        return std::unexpected(rowid.error());
      }
      read_registers_->index_rowid_register = *rowid;
      read_registers_->index_lookup_register_capacity = needed_regs;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::AllocateAccessRegisters(bool nullable_indexed_min_max) {
  if (rowid_lookup_ != nullptr && rowid_lookup_->in_source.has_value()) {
    auto in_key = AllocateRegisters(1);
    if (!in_key.has_value()) {
      return std::unexpected(in_key.error());
    }
    read_registers_->in_key_register = *in_key;
    return {};
  }
  if (index_scan_ == nullptr) {
    return {};
  }
  const bool has_in_source = std::ranges::any_of(
      index_scan_->equalities,
      [](const PhysicalIndexEquality& eq) noexcept { return eq.in_source.has_value(); });
  if (has_in_source) {
    auto in_key = AllocateRegisters(1);
    if (!in_key.has_value()) {
      return std::unexpected(in_key.error());
    }
    read_registers_->in_key_register = *in_key;
  }
  std::size_t key_count =
      index_scan_->equalities.size() + static_cast<std::size_t>(index_scan_->range.has_value() ||
                                                                index_scan_->two_pass_null_order ||
                                                                index_scan_->like_blob_fallback);
  if (nullable_indexed_min_max) {
    key_count = std::max(key_count, index_scan_->equalities.size() + 1U);
  }
  return AllocateIndexAccessRegisters(
      key_count, !index_scan_->covering,
      index_scan_->two_pass_null_order || index_scan_->like_blob_fallback);
}

LoweringResult<void> PlanLowerer::AllocateStreamingAccessRegisters(
    std::span<const StreamingCorePlan> cores) {
  std::size_t maximum_keys = 0;
  bool table_lookup = false;
  std::uint32_t max_lookup_regs = 1U;
  bool two_pass_null_order = false;
  bool needs_in_key = false;
  for (const StreamingCorePlan& core : cores) {
    if (core.rowid_lookup != nullptr && core.rowid_lookup->in_source.has_value()) {
      needs_in_key = true;
    }
    if (core.index_scan == nullptr) {
      continue;
    }
    if (std::ranges::any_of(
            core.index_scan->equalities,
            [](const PhysicalIndexEquality& eq) noexcept { return eq.in_source.has_value(); })) {
      needs_in_key = true;
    }
    std::size_t key_count = core.index_scan->equalities.size() +
                            static_cast<std::size_t>(core.index_scan->range.has_value() ||
                                                     core.index_scan->two_pass_null_order ||
                                                     core.index_scan->like_blob_fallback);
    if (core.aggregate != nullptr &&
        core.aggregate->strategy == PhysicalAggregateStrategy::IndexedMinMax &&
        core.aggregate->min_max.has_value() &&
        AssumeValue(core.aggregate->min_max).null_strategy ==
            PhysicalMinMaxNullStrategy::NonNullFirstWithSingleNullFallback) {
      key_count = std::max(key_count, core.index_scan->equalities.size() + 1U);
    }
    maximum_keys = std::max(maximum_keys, key_count);
    if (!core.index_scan->covering) {
      table_lookup = true;
      if (bound_select_ != nullptr && bound_select_->catalog() != nullptr &&
          core.index_scan->table.value < bound_select_->catalog()->tables().size()) {
        const CatalogTable& tbl = bound_select_->catalog()->table(core.index_scan->table);
        if (tbl.without_rowid) {
          if (const auto pk_id =
                  bound_select_->catalog()->primary_key_index(core.index_scan->table);
              pk_id.has_value()) {
            max_lookup_regs = std::max(
                max_lookup_regs,
                static_cast<std::uint32_t>(bound_select_->catalog()->index(*pk_id).key_term_count));
          }
        }
      }
    }
    two_pass_null_order = two_pass_null_order || core.index_scan->two_pass_null_order ||
                          core.index_scan->like_blob_fallback;
  }
  if (needs_in_key && !read_registers_->in_key_register.has_value()) {
    auto in_key = AllocateRegisters(1);
    if (!in_key.has_value()) {
      return std::unexpected(in_key.error());
    }
    read_registers_->in_key_register = *in_key;
  }
  return AllocateIndexAccessRegisters(maximum_keys, table_lookup, two_pass_null_order,
                                      max_lookup_regs);
}

bool PlanLowerer::RowIdRangeHasEnd(const PhysicalRowIdRangeNode& range) noexcept {
  return range.direction == PhysicalScanDirection::Forward ? range.upper.has_value()
                                                           : range.lower.has_value();
}

bool PlanLowerer::HasRowIdRangeEndAccess(std::span<const StreamingCorePlan> cores) const noexcept {
  return (rowid_range_ != nullptr && RowIdRangeHasEnd(*rowid_range_)) ||
         std::ranges::any_of(cores, [](const StreamingCorePlan& core) {
           return (core.rowid_range != nullptr && RowIdRangeHasEnd(*core.rowid_range)) ||
                  std::ranges::any_of(core.joined_sources, [](const JoinedSourcePlan& source) {
                    const auto* range =
                        source.access != nullptr
                            ? std::get_if<PhysicalRowIdRangeNode>(&source.access->payload)
                            : nullptr;
                    return range != nullptr && RowIdRangeHasEnd(*range);
                  });
         });
}

LoweringResult<void> PlanLowerer::AllocateRowIdRangeRegisters(
    std::span<const StreamingCorePlan> cores) {
  if (!HasRowIdRangeEndAccess(cores)) {
    return {};
  }
  auto rowid = AllocateRegisters(1);
  auto comparison = AllocateRegisters(1);
  if (!rowid.has_value()) {
    return std::unexpected(rowid.error());
  }
  if (!comparison.has_value()) {
    return std::unexpected(comparison.error());
  }
  read_registers_->rowid_range_end = lowering_internal::RowIdRangeEndRegisters{
      .rowid = *rowid,
      .comparison = *comparison,
  };
  return {};
}

LoweringResult<void> PlanLowerer::BuildGlobalAggregateRegisterLayout() {
  if (aggregate_program_ == nullptr) {
    return std::unexpected(InternalFailure("global aggregate metadata is unavailable"));
  }
  if (auto expressions = BeginExpressionRegisterLayout(); !expressions.has_value()) {
    return expressions;
  }
  if (auto invocations = AllocateAggregateInvocationRegisters(); !invocations.has_value()) {
    return invocations;
  }
  if (auto representative = AllocateGlobalRepresentativeRegisters(); !representative.has_value()) {
    return representative;
  }
  if (auto modifiers = BuildAggregateModifierRegisterLayout(); !modifiers.has_value()) {
    return modifiers;
  }
  if (auto result = AllocateAggregateResultRegisters(); !result.has_value()) {
    return result;
  }
  if (auto limit = AllocateGlobalLimitRegisters(); !limit.has_value()) {
    return limit;
  }
  const bool nullable_indexed_min_max =
      aggregate_ != nullptr && aggregate_->strategy == PhysicalAggregateStrategy::IndexedMinMax &&
      aggregate_->min_max.has_value() &&
      aggregate_->min_max->null_strategy ==
          PhysicalMinMaxNullStrategy::NonNullFirstWithSingleNullFallback;
  if (auto access = AllocateAccessRegisters(nullable_indexed_min_max); !access.has_value()) {
    return access;
  }
  if (auto range = AllocateRowIdRangeRegisters(streaming_cores_); !range.has_value()) {
    return range;
  }
  return FinishRegisterLayout();
}

std::optional<BoundSourceLeafIdentity> PlanLowerer::AggregateIdentity(
    BoundExpressionId id) const noexcept {
  return BoundSourceLeafIdentityOf(expressions_[id.value()], bound_select_->source_columns());
}

LoweringResult<void> PlanLowerer::BuildGroupedRetainedLeaves() {
  if (aggregate_program_ == nullptr) {
    return std::unexpected(InternalFailure("grouped aggregate program is unavailable"));
  }
  auto& retained = EnsureAgg().grouped_retained_leaves;
  retained.assign_range(aggregate_program_->source_leaves);
  std::vector<BoundSourceLeafIdentity> identities;
  identities.reserve(retained.size() + aggregate_program_->representative_leaves.size());
  for (const BoundExpressionId leaf : retained) {
    const std::optional<BoundSourceLeafIdentity> identity = AggregateIdentity(leaf);
    if (!identity.has_value()) {
      return std::unexpected(InternalFailure("grouped source leaf is not a source identity"));
    }
    identities.push_back(*identity);
  }
  for (const BoundExpressionId leaf : aggregate_program_->representative_leaves) {
    const std::optional<BoundSourceLeafIdentity> identity = AggregateIdentity(leaf);
    if (!identity.has_value()) {
      return std::unexpected(
          InternalFailure("grouped representative leaf is not a source identity"));
    }
    if (!std::ranges::contains(identities, *identity)) {
      identities.push_back(*identity);
      retained.push_back(leaf);
    }
  }
  return {};
}

namespace {

template <typename OutList>
LoweringResult<void> MapAggregateLeafRegistersImpl(std::span<const BoundExpressionId> leaves,
                                                   std::span<const RegisterId> registers,
                                                   OutList& mapping, auto&& resolve_identity,
                                                   auto&& fail_internal) {
  if (leaves.size() != registers.size()) {
    return std::unexpected(fail_internal("grouped leaf register map is invalid"));
  }
  mapping.clear();
  mapping.reserve(leaves.size());
  for (std::size_t index = 0; index < leaves.size(); ++index) {
    const std::optional<BoundSourceLeafIdentity> identity = resolve_identity(leaves[index]);
    if (!identity.has_value()) {
      return std::unexpected(fail_internal("grouped retained leaf identity is invalid"));
    }
    if (std::ranges::find(mapping, *identity, &AggregateLeafRegister::leaf) != mapping.end()) {
      return std::unexpected(fail_internal("grouped retained leaf has duplicate bindings"));
    }
    mapping.push_back(AggregateLeafRegister{.leaf = *identity, .reg = registers[index]});
  }
  return {};
}

}  // namespace

LoweringResult<void> PlanLowerer::MapAggregateLeafRegisters(
    std::span<const BoundExpressionId> leaves, std::span<const RegisterId> registers,
    AggregateLeafRegisterList& mapping) {
  return MapAggregateLeafRegistersImpl(
      leaves, registers, mapping, [this](BoundExpressionId id) { return AggregateIdentity(id); },
      [this](std::string_view msg) { return InternalFailure(msg); });
}

LoweringResult<void> PlanLowerer::MapAggregateLeafRegisters(
    std::span<const BoundExpressionId> leaves, std::span<const RegisterId> registers,
    std::vector<AggregateLeafRegister>& mapping) {
  return MapAggregateLeafRegistersImpl(
      leaves, registers, mapping, [this](BoundExpressionId id) { return AggregateIdentity(id); },
      [this](std::string_view msg) { return InternalFailure(msg); });
}

bool PlanLowerer::HasAggregateRepresentativeController() const {
  if (aggregate_program_ == nullptr) {
    return false;
  }
  return std::ranges::any_of(
      aggregate_program_->invocations, [this](BoundAggregateInvocationId invocation_id) {
        const BoundAggregateInvocation& invocation = aggregate_invocations_[invocation_id.value()];
        return aggregate_functions_[invocation.function.value()].extremum !=
               BoundAggregateExtremumKind::None;
      });
}

bool PlanLowerer::ExpressionIsHashGroupSafe(BoundExpressionId root) const {
  std::array<std::uint32_t, 64> inline_stack{};
  std::size_t inline_size = 0U;
  std::vector<std::uint32_t> overflow_stack;
  const auto push = [&](BoundExpressionId id) {
    if (overflow_stack.empty() && inline_size < inline_stack.size()) {
      inline_stack[inline_size++] = id.value();
    } else {
      overflow_stack.push_back(id.value());
    }
  };
  push(root);
  while (inline_size > 0U || !overflow_stack.empty()) {
    std::uint32_t cur_value = 0U;
    if (!overflow_stack.empty()) {
      cur_value = overflow_stack.back();
      overflow_stack.pop_back();
    } else {
      cur_value = inline_stack[--inline_size];
    }
    if (cur_value >= expressions_.size()) {
      return false;
    }
    const BoundExpression& expr = expressions_[cur_value];
    if (expr.properties.has_subquery_flag || expr.properties.contains_window) {
      return false;
    }
    bool ok = true;
    switch (BoundExpressionKindOf(expr)) {
      case BoundExpressionKind::Subquery:
      case BoundExpressionKind::Raise:
      case BoundExpressionKind::WindowCall:
      case BoundExpressionKind::AggregateCall:
        ok = false;
        break;
      case BoundExpressionKind::In:
        ok = !std::get<BoundInExpression>(expr.payload).query.has_value();
        break;
      case BoundExpressionKind::ScalarCall: {
        const auto& call = std::get<BoundScalarCallExpression>(expr.payload);
        if (call.function.value() >= functions_.size()) {
          ok = false;
        } else {
          const BoundScalarFunction& fn = functions_[call.function.value()];
          ok = fn.is_builtin && fn.deterministic;
        }
        break;
      }
      default:
        break;
    }
    if (!ok) {
      return false;
    }
    for (std::size_t child_idx = 0U;; ++child_idx) {
      const auto child = binder_detail::OrdinaryExpressionChild(expr, child_idx);
      if (!child.has_value()) {
        break;
      }
      push(*child);
    }
  }
  return true;
}

bool PlanLowerer::CanUseHashGroupMode() const {
  if (aggregate_ == nullptr || aggregate_->strategy != PhysicalAggregateStrategy::SortedGroup ||
      aggregate_program_ == nullptr || aggregate_program_->group_by.empty()) {
    return false;
  }
  if (!aggregate_program_->representative_leaves.empty() &&
      HasAggregateRepresentativeController()) {
    return false;
  }
  // When output can short-circuit after fewer than all groups (EXISTS, scalar subquery, or LIMIT
  // without a non-streaming outer ORDER BY that forces full materialization), fall back to
  // SortedGroupMode so eager scan-time evaluation never raises errors (such as SUM overflow,
  // JSON BLOB rejection, or TooLarge) on later groups that SQLite 3.54.0 never reaches.
  const bool single_row_destination =
      bound_select_ != nullptr &&
      (bound_select_->query().destination == BoundQueryDestination::Exists ||
       bound_select_->query().destination == BoundQueryDestination::Scalar);
  const bool has_limit = limit_ != nullptr || read_registers_->limit_input.has_value() ||
                         (bound_select_ != nullptr && bound_select_->limit() != nullptr);
  const bool outer_order_forces_full_drain =
      !streaming_aggregate_query_ && HasOrdering() && !single_row_destination;
  if (single_row_destination || (has_limit && !outer_order_forces_full_drain)) {
    return false;
  }
  for (const BoundGroupingTerm& term : aggregate_program_->group_by) {
    if (term.collation.value() >= collations_.size()) {
      return false;
    }
    const std::string_view cname = collations_[term.collation.value()].name;
    if (!EqualAsciiCaseInsensitive(cname, "BINARY") &&
        !EqualAsciiCaseInsensitive(cname, "NOCASE") && !EqualAsciiCaseInsensitive(cname, "RTRIM")) {
      return false;
    }
  }
  for (const BoundAggregateInvocationId inv_id : aggregate_program_->invocations) {
    const BoundAggregateInvocation& inv = aggregate_invocations_[inv_id.value()];
    if (inv.distinct || !inv.order_by.empty()) {
      return false;
    }
    if (inv.function.value() >= aggregate_functions_.size()) {
      return false;
    }
    const BoundAggregateFunction& agg_fn = aggregate_functions_[inv.function.value()];
    if (!agg_fn.is_builtin) {
      return false;
    }
    const std::string_view fname = agg_fn.name;
    const bool known_builtin_agg =
        EqualAsciiCaseInsensitive(fname, "count") || EqualAsciiCaseInsensitive(fname, "sum") ||
        EqualAsciiCaseInsensitive(fname, "total") || EqualAsciiCaseInsensitive(fname, "avg") ||
        EqualAsciiCaseInsensitive(fname, "min") || EqualAsciiCaseInsensitive(fname, "max") ||
        EqualAsciiCaseInsensitive(fname, "group_concat") ||
        EqualAsciiCaseInsensitive(fname, "string_agg") ||
        EqualAsciiCaseInsensitive(fname, "json_group_array") ||
        EqualAsciiCaseInsensitive(fname, "json_group_object") ||
        EqualAsciiCaseInsensitive(fname, "jsonb_group_array") ||
        EqualAsciiCaseInsensitive(fname, "jsonb_group_object");
    if (!known_builtin_agg) {
      return false;
    }
  }
  for (const BoundExpressionId rep : aggregate_program_->representative_leaves) {
    if (!ExpressionIsHashGroupSafe(rep)) {
      return false;
    }
  }
  for (const BoundAggregateInvocationId inv_id : aggregate_program_->invocations) {
    const BoundAggregateInvocation& inv = aggregate_invocations_[inv_id.value()];
    if (inv.filter.has_value() && !ExpressionIsHashGroupSafe(*inv.filter)) {
      return false;
    }
    for (const BoundExpressionId arg : inv.arguments) {
      if (!ExpressionIsHashGroupSafe(arg)) {
        return false;
      }
    }
  }
  return true;
}

std::size_t PlanLowerer::HashGroupStepValueCount() const noexcept {
  if (aggregate_program_ == nullptr) {
    return 0U;
  }
  std::size_t count =
      aggregate_program_->group_by.size() + aggregate_program_->representative_leaves.size();
  for (const BoundAggregateInvocationId inv_id : aggregate_program_->invocations) {
    const BoundAggregateInvocation& inv = aggregate_invocations_[inv_id.value()];
    if (inv.filter.has_value()) {
      ++count;
    }
    count += inv.arguments.size();
  }
  return count;
}

LoweringResult<void> PlanLowerer::BuildAggregateModifierRegisterLayout() {
  if (aggregate_program_ == nullptr) {
    return std::unexpected(InternalFailure("aggregate modifier program is unavailable"));
  }
  auto& runtimes = EnsureAgg().modifier_runtimes;
  runtimes.resize(aggregate_invocations_.size());
  bool has_filtered_controller = false;
  bool has_unfiltered_controller = false;
  const bool uses_representatives =
      global_representative_query_ ||
      (grouped_aggregate_query_ && !aggregate_program_->representative_leaves.empty());

  for (const BoundAggregateInvocationId invocation_id : aggregate_program_->invocations) {
    const BoundAggregateInvocation& invocation = aggregate_invocations_[invocation_id.value()];
    if (invocation.function.value() >= aggregate_functions_.size()) {
      return std::unexpected(InternalFailure("aggregate modifier function is unavailable"));
    }
    const BoundAggregateFunction& function = aggregate_functions_[invocation.function.value()];
    const bool controller =
        uses_representatives && function.extremum != BoundAggregateExtremumKind::None;
    const bool has_effective_order =
        function.extremum == BoundAggregateExtremumKind::None && !invocation.order_by.empty();
    if (invocation.argument_reuses_single_order_key &&
        (invocation.arguments.size() != 1U || invocation.order_by.size() != 1U)) {
      return std::unexpected(InternalFailure("aggregate argument/order reuse metadata is invalid"));
    }

    const bool unique_ordered =
        invocation.distinct && has_effective_order && invocation.argument_reuses_single_order_key;
    const bool distinct_ordered = invocation.distinct && has_effective_order && !unique_ordered;
    const bool ordered_only = !invocation.distinct && has_effective_order;
    const bool distinct_only = invocation.distinct && !has_effective_order;

    lowering_internal::AggregateModifierStorage storage =
        lowering_internal::DirectAggregateModifier{};
    if (unique_ordered || distinct_ordered || ordered_only) {
      const std::size_t field_count =
          invocation.argument_reuses_single_order_key
              ? 1U
              : invocation.order_by.size() + invocation.arguments.size();
      if (invocation.order_by.size() > std::numeric_limits<std::uint32_t>::max() ||
          field_count > std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(
            ProgramFailure(ProgramError{.code = ProgramErrorCode::OwnedBytesLimitExceeded},
                           "aggregate modifier record exceeds bytecode field identities"));
      }
      auto record = AllocateRegisters(field_count);
      if (!record.has_value()) {
        return std::unexpected(record.error());
      }
      const auto order_key_count = static_cast<std::uint32_t>(invocation.order_by.size());
      const auto record_field_count = static_cast<std::uint32_t>(field_count);
      if (unique_ordered) {
        storage = lowering_internal::UniqueOrderedAggregateModifier{
            .record_first = *record,
            .order_key_count = order_key_count,
            .record_field_count = record_field_count,
        };
      } else if (distinct_ordered) {
        storage = lowering_internal::DistinctOrderedAggregateModifier{
            .record_first = *record,
            .order_key_count = order_key_count,
            .record_field_count = record_field_count,
        };
      } else {
        storage = lowering_internal::OrderedAggregateModifier{
            .record_first = *record,
            .order_key_count = order_key_count,
            .record_field_count = record_field_count,
            .argument_reuses_single_order_key = invocation.argument_reuses_single_order_key,
        };
      }
    } else if (distinct_only) {
      storage = lowering_internal::DistinctAggregateModifier{};
    }

    runtimes[invocation_id.value()] = lowering_internal::AggregateModifierRuntime{
        .storage = storage,
        .representative_controller = controller,
    };
    if (controller && invocation.filter.has_value()) {
      has_filtered_controller = true;
    } else if (controller) {
      has_unfiltered_controller = true;
    }
  }

  read_registers_->global_filtered_controller_defaults =
      global_aggregate_query_ && has_filtered_controller && !has_unfiltered_controller;
  if (read_registers_->global_filtered_controller_defaults &&
      !read_registers_->global_modifier_seen_row_register.has_value()) {
    auto seen = AllocateRegisters(1);
    if (!seen.has_value()) {
      return std::unexpected(seen.error());
    }
    read_registers_->global_modifier_seen_row_register = *seen;
  }
  return {};
}

bool PlanLowerer::HasOrdering() const noexcept {
  if (read_registers_->active_aggregate_output.has_value()) {
    return false;
  }
  if (active_core_order_ != nullptr) {
    return !active_core_order_->terms.empty() &&
           active_core_order_->ordered_prefix != active_core_order_->terms.size();
  }
  if (wrapper_order_layout_ != nullptr && read_registers_ == &pooled_read_registers_ &&
      (!read_registers_->row_destination.has_value() ||
       !read_registers_->row_destination->is_ordered())) {
    return true;
  }
  return sort_ != nullptr && !sort_->input_order_satisfied();
}

bool PlanLowerer::HasLimit() const noexcept {
  return read_registers_->limit_register.has_value() &&
         (!read_registers_->row_destination.has_value() ||
          !read_registers_->row_destination->suppresses_limit());
}

std::span<const BoundOrderingTerm> PlanLowerer::RequestedOrderTerms() const noexcept {
  if (active_core_order_ != nullptr) {
    return active_core_order_->terms;
  }
  if (sort_ != nullptr) {
    return sort_->terms;
  }
  return advanced_order_ != nullptr ? std::span<const BoundOrderingTerm>{advanced_order_->terms}
                                    : std::span<const BoundOrderingTerm>{};
}

std::uint32_t PlanLowerer::OrderedPrefix() const noexcept {
  if (active_core_order_ != nullptr) {
    return active_core_order_->ordered_prefix;
  }
  return sort_ != nullptr ? sort_->ordered_prefix
                          : (advanced_order_ != nullptr ? advanced_order_->ordered_prefix : 0U);
}

bool PlanLowerer::HasBlockOrdering() const noexcept {
  return OrderedPrefix() != 0U && OrderedPrefix() < RequestedOrderTerms().size();
}

std::span<const SortOutputField> PlanLowerer::BlockOutputFields() const noexcept {
  if (active_core_order_ != nullptr) {
    return active_core_order_->layout.output_fields;
  }
  if (wrapper_order_layout_ != nullptr && read_registers_ == &pooled_read_registers_) {
    return wrapper_order_layout_->output_fields;
  }
  if (sort_ != nullptr) {
    return sort_->output_fields;
  }
  return read_plan_->core_order_plan(0).layout.output_fields;
}

RegisterId PlanLowerer::BlockRecordFirst() const noexcept {
  return AssumeValue(read_registers_->sorter_record_first);
}

SorterId PlanLowerer::BlockSorter() const noexcept { return AssumeValue(read_registers_->sorter); }

TopNId PlanLowerer::BlockTopN() const noexcept { return AssumeValue(read_registers_->top_n); }

LoweringResult<void> PlanLowerer::AllocateOrderBlockRegisters() {
  if (!HasBlockOrdering()) {
    return {};
  }
  auto previous = AllocateRegisters(OrderedPrefix());
  auto present = AllocateRegisters(1);
  auto comparison = AllocateRegisters(1);
  auto record = AllocateRegisters(1);
  if (!previous.has_value()) {
    return std::unexpected(previous.error());
  }
  if (!present.has_value()) {
    return std::unexpected(present.error());
  }
  if (!comparison.has_value()) {
    return std::unexpected(comparison.error());
  }
  if (!record.has_value()) {
    return std::unexpected(record.error());
  }
  read_registers_->order_block_registers = OrderBlockRegisters{
      .prefix_previous_first = *previous,
      .prefix_present = *present,
      .prefix_comparison = *comparison,
      .encoded_record = *record,
  };
  return {};
}

LoweringResult<void> PlanLowerer::AllocateGroupedOutputRegisters() {
  if (auto result = AllocateAggregateResultRegisters(); !result.has_value()) {
    return result;
  }
  if (!HasOrdering()) {
    return {};
  }
  const std::size_t field_count = sort_->terms.size() + sort_->payload_expressions.size();
  auto sorter_record = AllocateRegisters(field_count);
  if (!sorter_record.has_value()) {
    return std::unexpected(sorter_record.error());
  }
  read_registers_->sorter_record_first = *sorter_record;
  return {};
}

LoweringResult<void> PlanLowerer::AllocateGroupedLimitRegisters() {
  if (limit_ == nullptr) {
    return {};
  }
  const bool known_positive = KnownPositiveLiteralLimit().has_value();
  auto limit_register = AllocateRegisters(1);
  auto one_register = AllocateRegisters(1);
  if (!limit_register.has_value()) {
    return std::unexpected(limit_register.error());
  }
  if (!one_register.has_value()) {
    return std::unexpected(one_register.error());
  }
  read_registers_->limit_register = *limit_register;
  read_registers_->one_register = *one_register;
  if (known_positive) {
    read_registers_->limit_known_positive = true;
  } else {
    auto zero_register = AllocateRegisters(1);
    auto negative_register = AllocateRegisters(1);
    if (!zero_register.has_value()) {
      return std::unexpected(zero_register.error());
    }
    if (!negative_register.has_value()) {
      return std::unexpected(negative_register.error());
    }
    read_registers_->zero_register = *zero_register;
    read_registers_->negative_limit_register = *negative_register;
  }

  if (limit_->offset.has_value()) {
    auto offset_register = AllocateRegisters(1);
    auto comparison_register = AllocateRegisters(1);
    if (!offset_register.has_value()) {
      return std::unexpected(offset_register.error());
    }
    if (!comparison_register.has_value()) {
      return std::unexpected(comparison_register.error());
    }
    read_registers_->offset_register = *offset_register;
    read_registers_->comparison_register = *comparison_register;
  }

  if (!HasOrdering() || sort_->strategy != PhysicalSortStrategy::RuntimeLimit) {
    return {};
  }
  auto top_n_bound = AllocateRegisters(1);
  if (!top_n_bound.has_value()) {
    return std::unexpected(top_n_bound.error());
  }
  read_registers_->top_n_bound_register = *top_n_bound;
  if (!limit_->offset.has_value()) {
    return {};
  }
  auto maximum_integer = AllocateRegisters(1);
  auto bound_room = AllocateRegisters(1);
  if (!maximum_integer.has_value()) {
    return std::unexpected(maximum_integer.error());
  }
  if (!bound_room.has_value()) {
    return std::unexpected(bound_room.error());
  }
  read_registers_->maximum_integer_register = *maximum_integer;
  read_registers_->bound_room_register = *bound_room;
  return {};
}

LoweringResult<void> PlanLowerer::AllocateGroupedStateRegisters() {
  auto current_group = AllocateRegisters(aggregate_program_->group_by.size());
  auto previous_group = AllocateRegisters(aggregate_program_->group_by.size());
  auto has_group = AllocateRegisters(1);
  auto group_comparison = AllocateRegisters(1);
  if (!current_group.has_value()) {
    return std::unexpected(current_group.error());
  }
  if (!previous_group.has_value()) {
    return std::unexpected(previous_group.error());
  }
  if (!has_group.has_value()) {
    return std::unexpected(has_group.error());
  }
  if (!group_comparison.has_value()) {
    return std::unexpected(group_comparison.error());
  }
  read_registers_->grouped_current_group_first = *current_group;
  read_registers_->grouped_previous_group_first = *previous_group;
  read_registers_->grouped_has_group_register = *has_group;
  read_registers_->grouped_comparison_register = *group_comparison;
  return {};
}

LoweringResult<void> PlanLowerer::AllocateGroupedRepresentativeRegisters() {
  if (aggregate_program_->representative_leaves.empty()) {
    return {};
  }
  auto representative = AllocateRegisters(aggregate_program_->representative_leaves.size());
  if (!representative.has_value()) {
    return std::unexpected(representative.error());
  }
  auto& rv = EnsureRepVecs();
  rv.grouped_representative_registers.reserve(aggregate_program_->representative_leaves.size());
  for (std::size_t index = 0; index < aggregate_program_->representative_leaves.size(); ++index) {
    rv.grouped_representative_registers.emplace_back(representative->value() +
                                                     static_cast<std::uint32_t>(index));
  }
  if (auto mapped = MapAggregateLeafRegisters(aggregate_program_->representative_leaves,
                                              rv.grouped_representative_registers,
                                              rv.grouped_representative_register_map);
      !mapped.has_value()) {
    return mapped;
  }
  if (!HasAggregateRepresentativeController()) {
    return {};
  }
  auto effect = AllocateRegisters(1);
  auto replacement = AllocateRegisters(1);
  if (!effect.has_value()) {
    return std::unexpected(effect.error());
  }
  if (!replacement.has_value()) {
    return std::unexpected(replacement.error());
  }
  read_registers_->grouped_representative_effect_register = *effect;
  read_registers_->grouped_representative_replace_register = *replacement;
  return {};
}

LoweringResult<void> PlanLowerer::AllocateGroupedSortedRegisters() {
  if (aggregate_->strategy != PhysicalAggregateStrategy::SortedGroup) {
    return {};
  }
  if (CanUseHashGroupMode()) {
    auto step_record = AllocateRegisters(HashGroupStepValueCount());
    if (!step_record.has_value()) {
      return std::unexpected(step_record.error());
    }
    read_registers_->grouped_sorter_record_first = *step_record;
    return {};
  }
  if (auto retained = BuildGroupedRetainedLeaves(); !retained.has_value()) {
    return retained;
  }
  const auto& retained = EnsureAgg().grouped_retained_leaves;
  auto retained_registers = AllocateRegisters(retained.size());
  auto sorter_record = AllocateRegisters(aggregate_program_->group_by.size() + retained.size());
  if (!retained_registers.has_value()) {
    return std::unexpected(retained_registers.error());
  }
  if (!sorter_record.has_value()) {
    return std::unexpected(sorter_record.error());
  }
  read_registers_->grouped_sorter_record_first = *sorter_record;
  if (retained.empty()) {
    return {};
  }
  auto& rv = EnsureRepVecs();
  rv.grouped_retained_leaf_registers.reserve(retained.size());
  for (std::size_t index = 0; index < retained.size(); ++index) {
    rv.grouped_retained_leaf_registers.emplace_back(retained_registers->value() +
                                                    static_cast<std::uint32_t>(index));
  }
  return MapAggregateLeafRegisters(retained, rv.grouped_retained_leaf_registers,
                                   rv.grouped_sorted_register_map);
}

void PlanLowerer::BuildGroupedKeyRegisterMap() {
  auto& key_regs = EnsureAgg().grouped_key_expression_registers;
  key_regs.assign(expressions_.size(), std::nullopt);
  for (std::size_t term_index = 0; term_index < aggregate_program_->group_by.size(); ++term_index) {
    const BoundGroupingTerm& term = aggregate_program_->group_by[term_index];
    if (!term.result_column.has_value() ||
        *term.result_column >= aggregate_core_->result_columns.size()) {
      continue;
    }
    const BoundExpressionId result =
        aggregate_core_->result_columns[*term.result_column].expression;
    if (key_regs[result.value()].has_value() || ExpressionIsDirectGroupedRepresentative(result)) {
      continue;
    }
    key_regs[result.value()] =
        RegisterId{AssumeValue(read_registers_->grouped_previous_group_first).value() +
                   static_cast<std::uint32_t>(term_index)};
  }
}

LoweringResult<void> PlanLowerer::BuildGroupedAggregateRegisterLayout() {
  if (aggregate_program_ == nullptr || aggregate_ == nullptr) {
    return std::unexpected(InternalFailure("grouped aggregate metadata is unavailable"));
  }
  if (auto expressions = BeginExpressionRegisterLayout(); !expressions.has_value()) {
    return expressions;
  }

  if (auto invocations = AllocateAggregateInvocationRegisters(); !invocations.has_value()) {
    return invocations;
  }
  if (auto output = AllocateGroupedOutputRegisters(); !output.has_value()) {
    return output;
  }
  if (auto limit = AllocateGroupedLimitRegisters(); !limit.has_value()) {
    return limit;
  }
  if (auto state = AllocateGroupedStateRegisters(); !state.has_value()) {
    return state;
  }
  if (auto representative = AllocateGroupedRepresentativeRegisters(); !representative.has_value()) {
    return representative;
  }
  if (auto modifiers = BuildAggregateModifierRegisterLayout(); !modifiers.has_value()) {
    return modifiers;
  }
  if (auto sorted = AllocateGroupedSortedRegisters(); !sorted.has_value()) {
    return sorted;
  }
  BuildGroupedKeyRegisterMap();
  if (auto access = AllocateAccessRegisters(false); !access.has_value()) {
    return access;
  }
  if (auto range = AllocateRowIdRangeRegisters(streaming_cores_); !range.has_value()) {
    return range;
  }
  return FinishRegisterLayout();
}

LoweringResult<void> PlanLowerer::BuildReadRegisterLayout() {
  if (auto expressions = BeginExpressionRegisterLayout(); !expressions.has_value()) {
    return expressions;
  }

  auto result_block = AllocateRegisters(bound_select_->result_columns().size());
  if (!result_block.has_value()) {
    return std::unexpected(result_block.error());
  }
  read_registers_->result_block_first = *result_block;

  if (HasOrdering()) {
    const std::size_t field_count = sort_->terms.size() + sort_->payload_expressions.size();
    auto sorter_record = AllocateRegisters(field_count);
    if (!sorter_record.has_value()) {
      return std::unexpected(sorter_record.error());
    }
    read_registers_->sorter_record_first = *sorter_record;
  }
  if (auto block = AllocateOrderBlockRegisters(); !block.has_value()) {
    return block;
  }

  if (limit_ != nullptr) {
    auto limit_register = AllocateRegisters(1);
    if (!limit_register.has_value()) {
      return std::unexpected(limit_register.error());
    }
    read_registers_->limit_register = *limit_register;

    if (limit_->offset.has_value()) {
      auto offset_register = AllocateRegisters(1);
      auto zero_register = AllocateRegisters(1);
      auto one_register = AllocateRegisters(1);
      auto comparison_register = AllocateRegisters(1);
      if (!offset_register.has_value()) {
        return std::unexpected(offset_register.error());
      }
      if (!zero_register.has_value()) {
        return std::unexpected(zero_register.error());
      }
      if (!one_register.has_value()) {
        return std::unexpected(one_register.error());
      }
      if (!comparison_register.has_value()) {
        return std::unexpected(comparison_register.error());
      }
      read_registers_->offset_register = *offset_register;
      read_registers_->zero_register = *zero_register;
      read_registers_->one_register = *one_register;
      read_registers_->comparison_register = *comparison_register;
    }

    if (IsRowLoopAccess() || sort_ != nullptr) {
      const bool known_positive =
          !limit_->offset.has_value() && KnownPositiveLiteralLimit().has_value();
      if (!read_registers_->one_register.has_value()) {
        auto one_register = AllocateRegisters(1);
        if (!one_register.has_value()) {
          return std::unexpected(one_register.error());
        }
        read_registers_->one_register = *one_register;
      }
      if (known_positive) {
        read_registers_->limit_known_positive = true;
      } else {
        if (!read_registers_->zero_register.has_value()) {
          auto zero_register = AllocateRegisters(1);
          if (!zero_register.has_value()) {
            return std::unexpected(zero_register.error());
          }
          read_registers_->zero_register = *zero_register;
        }
        auto negative_register = AllocateRegisters(1);
        if (!negative_register.has_value()) {
          return std::unexpected(negative_register.error());
        }
        read_registers_->negative_limit_register = *negative_register;
      }
    }

    if (HasOrdering() && sort_ != nullptr &&
        sort_->strategy == PhysicalSortStrategy::RuntimeLimit) {
      auto top_n_bound = AllocateRegisters(1);
      if (!top_n_bound.has_value()) {
        return std::unexpected(top_n_bound.error());
      }
      read_registers_->top_n_bound_register = *top_n_bound;
      if (limit_->offset.has_value()) {
        auto maximum_integer = AllocateRegisters(1);
        auto bound_room = AllocateRegisters(1);
        if (!maximum_integer.has_value()) {
          return std::unexpected(maximum_integer.error());
        }
        if (!bound_room.has_value()) {
          return std::unexpected(bound_room.error());
        }
        read_registers_->maximum_integer_register = *maximum_integer;
        read_registers_->bound_room_register = *bound_room;
      }
    }
  }

  if (auto access = AllocateAccessRegisters(false); !access.has_value()) {
    return access;
  }
  if (auto range = AllocateRowIdRangeRegisters(streaming_cores_); !range.has_value()) {
    return range;
  }

  return FinishRegisterLayout();
}

LoweringResult<void> PlanLowerer::BuildDistinctRegisterLayout() {
  if (distinct_ == nullptr || projection_ == nullptr) {
    return std::unexpected(InternalFailure("DISTINCT register layout has no plan metadata"));
  }
  if (auto expressions = BeginExpressionRegisterLayout(); !expressions.has_value()) {
    return expressions;
  }

  auto result_block = AllocateRegisters(bound_select_->result_columns().size());
  if (!result_block.has_value()) {
    return std::unexpected(result_block.error());
  }
  read_registers_->result_block_first = *result_block;

  if (distinct_->strategy == PhysicalDistinctStrategy::OrderedStream) {
    auto previous_block = AllocateRegisters(bound_select_->result_columns().size());
    if (!previous_block.has_value()) {
      return std::unexpected(previous_block.error());
    }
    auto has_previous = AllocateRegisters(1);
    if (!has_previous.has_value()) {
      return std::unexpected(has_previous.error());
    }
    auto comparison_register = AllocateRegisters(1);
    if (!comparison_register.has_value()) {
      return std::unexpected(comparison_register.error());
    }
    read_registers_->distinct_stream_registers = StreamingDistinctRegisters{
        .previous_first = *previous_block,
        .has_previous = *has_previous,
        .comparison = *comparison_register,
    };
  }

  if (advanced_order_ != nullptr) {
    const LogicalCoreOrderLayout& layout = read_plan_->core_order_plans()[0].layout;
    const std::size_t field_count = layout.key_values.size() + layout.payload_values.size();
    auto sorter_record = AllocateRegisters(field_count);
    if (!sorter_record.has_value()) {
      return std::unexpected(sorter_record.error());
    }
    read_registers_->sorter_record_first = *sorter_record;
  }

  if (limit_ != nullptr) {
    auto limit_register = AllocateRegisters(1);
    if (!limit_register.has_value()) {
      return std::unexpected(limit_register.error());
    }
    read_registers_->limit_register = *limit_register;

    if (limit_->offset.has_value()) {
      auto offset_register = AllocateRegisters(1);
      auto zero_register = AllocateRegisters(1);
      auto one_register = AllocateRegisters(1);
      auto comparison_register = AllocateRegisters(1);
      if (!offset_register.has_value()) {
        return std::unexpected(offset_register.error());
      }
      if (!zero_register.has_value()) {
        return std::unexpected(zero_register.error());
      }
      if (!one_register.has_value()) {
        return std::unexpected(one_register.error());
      }
      if (!comparison_register.has_value()) {
        return std::unexpected(comparison_register.error());
      }
      read_registers_->offset_register = *offset_register;
      read_registers_->zero_register = *zero_register;
      read_registers_->one_register = *one_register;
      read_registers_->comparison_register = *comparison_register;
    }

    if (IsCursorAccess() || advanced_order_ != nullptr) {
      const bool known_positive =
          !limit_->offset.has_value() && KnownPositiveLiteralLimit().has_value();
      if (!read_registers_->one_register.has_value()) {
        auto one_register = AllocateRegisters(1);
        if (!one_register.has_value()) {
          return std::unexpected(one_register.error());
        }
        read_registers_->one_register = *one_register;
      }
      if (known_positive) {
        read_registers_->limit_known_positive = true;
      } else {
        if (!read_registers_->zero_register.has_value()) {
          auto zero_register = AllocateRegisters(1);
          if (!zero_register.has_value()) {
            return std::unexpected(zero_register.error());
          }
          read_registers_->zero_register = *zero_register;
        }
        auto negative_register = AllocateRegisters(1);
        if (!negative_register.has_value()) {
          return std::unexpected(negative_register.error());
        }
        read_registers_->negative_limit_register = *negative_register;
      }
    }
  }

  if (auto access = AllocateAccessRegisters(false); !access.has_value()) {
    return access;
  }
  if (auto range = AllocateRowIdRangeRegisters(streaming_cores_); !range.has_value()) {
    return range;
  }
  return FinishRegisterLayout();
}

LoweringResult<void> PlanLowerer::AllocateStreamingCoreRegisters(
    std::span<StreamingCorePlan> cores) {
  for (StreamingCorePlan& core : cores) {
    for (JoinedSourcePlan& source : core.joined_sources) {
      if (source.access == nullptr || source.declaration == nullptr) {
        return std::unexpected(InternalFailure("joined source has no register-layout access"));
      }
      if (const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&source.access->payload);
          lookup != nullptr && lookup->in_source.has_value()) {
        auto in_key = AllocateRegisters(1);
        if (!in_key.has_value()) {
          return std::unexpected(in_key.error());
        }
        source.in_key_register = *in_key;
      } else if (const auto* scan = std::get_if<PhysicalIndexScanNode>(&source.access->payload);
                 scan != nullptr) {
        const std::size_t capacity =
            scan->equalities.size() + static_cast<std::size_t>(scan->range.has_value() ||
                                                               scan->two_pass_null_order ||
                                                               scan->like_blob_fallback);
        if (capacity != 0U) {
          auto keys = AllocateRegisters(capacity);
          if (!keys.has_value()) {
            return std::unexpected(keys.error());
          }
          source.access_key_first = *keys;
          source.access_key_capacity = static_cast<std::uint32_t>(capacity);
        }
        if (scan->two_pass_null_order || scan->like_blob_fallback) {
          auto pass = AllocateRegisters(1);
          if (!pass.has_value()) {
            return std::unexpected(pass.error());
          }
          source.index_null_pass = *pass;
        }
        if (std::ranges::any_of(scan->equalities, [](const PhysicalIndexEquality& eq) noexcept {
              return eq.in_source.has_value();
            })) {
          auto in_key = AllocateRegisters(1);
          if (!in_key.has_value()) {
            return std::unexpected(in_key.error());
          }
          source.in_key_register = *in_key;
        }
        if (!scan->covering) {
          std::uint32_t needed_regs = 1U;
          if (bound_select_ != nullptr && bound_select_->catalog() != nullptr &&
              scan->table.value < bound_select_->catalog()->tables().size()) {
            const CatalogTable& tbl = bound_select_->catalog()->table(scan->table);
            if (tbl.without_rowid) {
              if (const auto pk_id = bound_select_->catalog()->primary_key_index(scan->table);
                  pk_id.has_value()) {
                needed_regs = static_cast<std::uint32_t>(
                    bound_select_->catalog()->index(*pk_id).key_term_count);
              }
            }
          }
          if (!read_registers_->index_rowid_register.has_value() ||
              needed_regs > read_registers_->index_lookup_register_capacity) {
            auto rowid = AllocateRegisters(needed_regs);
            if (!rowid.has_value()) {
              return std::unexpected(rowid.error());
            }
            read_registers_->index_rowid_register = *rowid;
            read_registers_->index_lookup_register_capacity = needed_regs;
          }
        }
      } else if (const auto* range = std::get_if<PhysicalRowIdRangeNode>(&source.access->payload);
                 range != nullptr && RowIdRangeHasEnd(*range)) {
        auto key = AllocateRegisters(1);
        if (!key.has_value()) {
          return std::unexpected(key.error());
        }
        source.access_key_first = *key;
        source.access_key_capacity = 1U;
      } else if (const auto* automatic =
                     std::get_if<PhysicalAutomaticIndexNode>(&source.access->payload);
                 automatic != nullptr) {
        if (automatic->equalities.empty() && !automatic->range.has_value()) {
          return std::unexpected(InternalFailure("automatic index prefix metadata is invalid"));
        }
        const std::size_t extra_rowid =
            automatic->source_kind == BoundSourceKind::CatalogTable ? 1U : 0U;
        const std::size_t key_cols =
            automatic->range.has_value() ? 1U : automatic->equalities.size();
        const std::size_t key_regs =
            automatic->range.has_value() ? 2U : automatic->equalities.size();
        auto keys = AllocateRegisters(key_regs);
        auto record =
            AllocateRegisters(key_cols + automatic->covering_columns.size() + extra_rowid);
        if (!keys.has_value()) {
          return std::unexpected(keys.error());
        }
        if (!record.has_value()) {
          return std::unexpected(record.error());
        }
        source.access_key_first = *keys;
        source.access_key_capacity = static_cast<std::uint32_t>(key_regs);
        source.construction_record_first = *record;
      }
      if (source.join != nullptr && SourceJoinPreservesLeft(source.join->join)) {
        auto matched = AllocateRegisters(1);
        if (!matched.has_value()) {
          return std::unexpected(matched.error());
        }
        source.matched = *matched;
      }
      if (source.join != nullptr && SourceJoinPreservesRight(source.join->join)) {
        const BoundTableSource& bound_source = *source.declaration;
        std::size_t key_count = 1;
        if (bound_source.table.has_value()) {
          const CatalogSnapshot& catalog = *bound_select_->catalog();
          if (catalog.table(*bound_source.table).without_rowid) {
            const auto primary = catalog.primary_key_index(*bound_source.table);
            if (!primary.has_value()) {
              return std::unexpected(InternalFailure("RIGHT source has no primary key"));
            }
            key_count = catalog.index(*primary).key_term_count;
          }
        }
        if (key_count == 0U || key_count > std::numeric_limits<std::uint32_t>::max()) {
          return std::unexpected(InternalFailure("RIGHT source identity width is invalid"));
        }
        auto mode = AllocateRegisters(1);
        auto keys = AllocateRegisters(key_count);
        if (!mode.has_value()) {
          return std::unexpected(mode.error());
        }
        if (!keys.has_value()) {
          return std::unexpected(keys.error());
        }
        source.replay_mode = *mode;
        source.right_key_first = *keys;
        source.right_key_count = static_cast<std::uint32_t>(key_count);
      }
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::AllocateStreamingLimitRegisters(bool offset,
                                                                  bool allow_known_positive) {
  const bool known_positive =
      allow_known_positive && !offset && KnownPositiveLiteralLimit().has_value();
  auto limit = AllocateRegisters(1);
  auto one = AllocateRegisters(1);
  if (!limit.has_value()) {
    return std::unexpected(limit.error());
  }
  if (!one.has_value()) {
    return std::unexpected(one.error());
  }
  read_registers_->limit_register = *limit;
  read_registers_->one_register = *one;
  if (known_positive) {
    read_registers_->limit_known_positive = true;
  } else {
    auto zero = AllocateRegisters(1);
    auto negative = AllocateRegisters(1);
    if (!zero.has_value()) {
      return std::unexpected(zero.error());
    }
    if (!negative.has_value()) {
      return std::unexpected(negative.error());
    }
    read_registers_->zero_register = *zero;
    read_registers_->negative_limit_register = *negative;
  }
  if (offset) {
    auto count = AllocateRegisters(1);
    auto comparison = AllocateRegisters(1);
    if (!count.has_value()) {
      return std::unexpected(count.error());
    }
    if (!comparison.has_value()) {
      return std::unexpected(comparison.error());
    }
    read_registers_->offset_register = *count;
    read_registers_->comparison_register = *comparison;
  }
  return {};
}

ReadRegisterLayout& PlanLowerer::NativeRegisters(std::size_t producer) noexcept {
  auto& registers = native_producers_[producer].registers;
  return registers != nullptr ? *registers : pooled_read_registers_;
}

LoweringResult<std::size_t> PlanLowerer::NativeBoundaryCore(PhysicalNodeId node, bool last) const {
  while (const auto* compound =
             std::get_if<PhysicalCompoundNode>(&read_plan_->node(node).payload)) {
    node = last ? compound->right : compound->left;
  }
  const auto& payload = read_plan_->node(node).payload;
  if (const auto* projection = std::get_if<PhysicalProjectionNode>(&payload)) {
    return projection->core_index;
  }
  if (const auto* distinct = std::get_if<PhysicalDistinctNode>(&payload)) {
    return distinct->core_index;
  }
  if (const auto* values = std::get_if<PhysicalValuesNode>(&payload)) {
    return values->core_index;
  }
  return std::unexpected(InternalFailure("native compound leaf has no query-core identity"));
}

LoweringResult<void> PlanLowerer::PrepareNativeProducerScopes() {
  if (!native_compound_root_.has_value() || !native_producers_.empty()) {
    return std::unexpected(InternalFailure("native producer scopes have invalid preparation"));
  }
  native_producers_.reserve(streaming_cores_.size() * 2U - 1U);
  native_producers_.push_back(NativeProducer{.root = *native_compound_root_});
  const bool wrapper = advanced_order_ != nullptr && advanced_order_->set_then_order;
  const bool one = !wrapper && BoundQueryHasSingleRowDemand(bound_select_->query(), expressions_);
  for (std::size_t index = 0; index < native_producers_.size(); ++index) {
    const PhysicalNodeId root = native_producers_[index].root;
    auto last = NativeBoundaryCore(root, true);
    if (!last.has_value()) {
      return std::unexpected(last.error());
    }
    PhysicalNodeId node = root;
    const PhysicalCompoundNode* merge = nullptr;
    while (const auto* compound =
               std::get_if<PhysicalCompoundNode>(&read_plan_->node(node).payload)) {
      if (compound->strategy == PhysicalCompoundStrategy::OrderedMerge) {
        merge = compound;
        break;
      }
      if (compound->strategy != PhysicalCompoundStrategy::Concatenate &&
          compound->strategy != PhysicalCompoundStrategy::UnionLimitOne) {
        return std::unexpected(InternalFailure("native producer contains an eager compound"));
      }
      if (std::holds_alternative<PhysicalCompoundNode>(read_plan_->node(compound->right).payload)) {
        return std::unexpected(InternalFailure("native concatenation has a compound right arm"));
      }
      node = compound->left;
    }
    auto first = NativeBoundaryCore(root, false);
    if (!first.has_value()) {
      return std::unexpected(first.error());
    }
    if (merge != nullptr) {
      auto merge_last = NativeBoundaryCore(node, true);
      if (!merge_last.has_value()) {
        return std::unexpected(merge_last.error());
      }
      native_producers_[index].merge = node;
      first = *merge_last + 1U;
      const bool bounded =
          index == 0U ? !wrapper && limit_ != nullptr : native_producers_[index].has_input_limit;
      const bool share =
          bounded && (merge->operation == CompoundOperator::UnionAll ||
                      (merge->operation == CompoundOperator::Union && index == 0U && one));
      const std::size_t left = native_producers_.size();
      NativeProducer left_producer{.root = merge->left, .parent = index, .has_input_limit = share};
      NativeProducer right_producer{
          .root = merge->right, .parent = index, .has_input_limit = share};
      left_producer.registers = std::make_unique<ReadRegisterLayout>();
      right_producer.registers = std::make_unique<ReadRegisterLayout>();
      native_producers_.push_back(std::move(left_producer));
      native_producers_.push_back(std::move(right_producer));
      native_producers_[index].left = left;
      native_producers_[index].right = left + 1U;
    }
    native_producers_[index].source_begin = *first;
    native_producers_[index].source_count = *first <= *last ? *last - *first + 1U : 0U;
  }
  for (std::size_t remaining = native_producers_.size(); remaining != 0U; --remaining) {
    NativeProducer& producer = native_producers_[remaining - 1U];
    bool rows = false;
    for (std::size_t core = producer.source_begin;
         core < producer.source_begin + producer.source_count; ++core) {
      rows = rows || streaming_cores_[core].empty == nullptr ||
             streaming_cores_[core].aggregate != nullptr;
    }
    if (producer.merge.has_value()) {
      const auto operation =
          std::get<PhysicalCompoundNode>(read_plan_->node(*producer.merge).payload).operation;
      const bool left = native_producers_[*producer.left].emits_rows;
      const bool right = native_producers_[*producer.right].emits_rows;
      rows = rows || (operation == CompoundOperator::Intersect ? left && right
                      : operation == CompoundOperator::Except  ? left
                                                               : left || right);
    }
    producer.emits_rows = rows;
  }
  for (const auto& producer : native_producers_) {
    if (producer.merge.has_value()) {
      const auto operation =
          std::get<PhysicalCompoundNode>(read_plan_->node(*producer.merge).payload).operation;
      native_producers_[*producer.left].required = producer.required;
      native_producers_[*producer.right].required =
          producer.required &&
          (native_producers_[*producer.left].emits_rows ||
           operation == CompoundOperator::UnionAll || operation == CompoundOperator::Union);
    }
  }
  for (std::size_t index = 0; index < native_producers_.size(); ++index) {
    const auto& producer = native_producers_[index];
    if (!producer.required) {
      continue;
    }
    for (std::size_t core = producer.source_begin;
         core < producer.source_begin + producer.source_count; ++core) {
      if (streaming_cores_[core].native_scope.has_value()) {
        return std::unexpected(InternalFailure("native source core has more than one workspace"));
      }
      streaming_cores_[core].native_scope = index;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::BuildNativeRegisterLayout() {
  if (auto expressions = BeginExpressionRegisterLayout(); !expressions.has_value()) {
    return expressions;
  }
  if (auto scopes = PrepareNativeProducerScopes(); !scopes.has_value()) {
    return scopes;
  }
  if (streaming_aggregate_query_) {
    if (auto invocations = AllocateQueryAggregateInvocationRegisters(); !invocations.has_value()) {
      return invocations;
    }
  }
  if (advanced_order_ != nullptr && advanced_order_->set_then_order) {
    for (const auto& node : logical_plan_->nodes()) {
      if (const auto* order = std::get_if<LogicalAdvancedOrderNode>(&node.payload)) {
        if (order->core_layouts.empty()) {
          return std::unexpected(InternalFailure("native outer ordering has no row layout"));
        }
        wrapper_order_layout_ = &order->core_layouts.front();
        break;
      }
    }
    if (wrapper_order_layout_ == nullptr) {
      return std::unexpected(InternalFailure("native outer ordering lost its logical layout"));
    }
  }
  ReadRegisterLayout* previous = read_registers_;
  const PhysicalCoreOrderPlan* previous_order = active_core_order_;
  for (std::size_t index = 0; index < native_producers_.size(); ++index) {
    if (!native_producers_[index].required) {
      continue;
    }
    read_registers_ = &NativeRegisters(index);
    active_core_order_ = nullptr;
    ClearStreamingAggregateContext();
    const auto allocate = [&]() -> LoweringResult<void> {
      const auto assign = [&](CompactOptionalBytecodeId<RegisterId>& slot,
                              std::size_t count = 1U) -> LoweringResult<void> {
        auto registers = AllocateRegisters(count);
        if (!registers.has_value()) {
          return std::unexpected(registers.error());
        }
        slot = *registers;
        return {};
      };
      auto result = AllocateRegisters(bound_select_->result_columns().size());
      if (!result.has_value()) {
        return std::unexpected(result.error());
      }
      read_registers_->result_block_first = *result;
      const auto& producer = native_producers_[index];
      const auto cores =
          std::span{streaming_cores_}.subspan(producer.source_begin, producer.source_count);
      if (auto sources = AllocateStreamingCoreRegisters(cores); !sources.has_value()) {
        return sources;
      }
      const bool bounded = index == 0U ? limit_ != nullptr : producer.has_input_limit;
      if (bounded) {
        if (auto counters = AllocateStreamingLimitRegisters(
                index == 0U && limit_->offset.has_value(), index == 0U);
            !counters.has_value()) {
          return counters;
        }
        if (index != 0U) {
          const auto& parent = NativeRegisters(*producer.parent);
          if (!parent.top_n_bound_register.has_value()) {
            return std::unexpected(InternalFailure("native child has no parent row bound"));
          }
          read_registers_->limit_input = parent.top_n_bound_register;
        }
      }
      if (auto access = AllocateStreamingAccessRegisters(cores); !access.has_value()) {
        return access;
      }
      if (auto range = AllocateRowIdRangeRegisters(cores); !range.has_value()) {
        return range;
      }
      if (auto aggregates = AllocateStreamingAggregateWorkspace(cores); !aggregates.has_value()) {
        return aggregates;
      }
      if (producer.merge.has_value()) {
        const auto& merge =
            std::get<PhysicalCompoundNode>(read_plan_->node(*producer.merge).payload);
        for (auto* row :
             {&read_registers_->ordered_left_first, &read_registers_->ordered_right_first}) {
          if (auto assigned = assign(*row, bound_select_->result_columns().size());
              !assigned.has_value()) {
            return assigned;
          }
        }
        for (auto* control : {&read_registers_->ordered_comparison_register,
                              &read_registers_->ordered_predicate_register}) {
          if (auto assigned = assign(*control); !assigned.has_value()) {
            return assigned;
          }
        }
        if (auto constants = AllocateReadConstantRegisters(); !constants.has_value()) {
          return constants;
        }
        if (merge.operation != CompoundOperator::UnionAll) {
          if (auto row = assign(read_registers_->compound_previous_first,
                                bound_select_->result_columns().size());
              !row.has_value()) {
            return row;
          }
          if (auto flag = assign(read_registers_->compound_has_previous); !flag.has_value()) {
            return flag;
          }
        }
      } else if (producer.source_count == 1U) {
        active_core_order_ = &read_plan_->core_order_plan(producer.source_begin);
      }
      const bool ordered = active_core_order_ != nullptr && HasOrdering();
      const bool outer_order = index == 0U && wrapper_order_layout_ != nullptr;
      if (ordered || outer_order) {
        const auto& layout = ordered ? active_core_order_->layout : *wrapper_order_layout_;
        if (auto record = assign(read_registers_->sorter_record_first,
                                 layout.key_values.size() + layout.payload_values.size());
            !record.has_value()) {
          return record;
        }
        if (auto block = AllocateOrderBlockRegisters(); !block.has_value()) {
          return block;
        }
      }
      const bool sort_bound =
          (ordered && active_core_order_->strategy == PhysicalSortStrategy::RuntimeLimit) ||
          (outer_order && advanced_order_->final_strategy == PhysicalSortStrategy::RuntimeLimit);
      const bool shared_bound =
          producer.left.has_value() && native_producers_[*producer.left].has_input_limit;
      if (sort_bound || shared_bound) {
        if (auto bound = assign(read_registers_->top_n_bound_register); !bound.has_value()) {
          return bound;
        }
        if (read_registers_->offset_register.has_value()) {
          for (auto* scratch : {&read_registers_->maximum_integer_register,
                                &read_registers_->bound_room_register}) {
            if (auto reg = assign(*scratch); !reg.has_value()) {
              return reg;
            }
          }
        }
      }
      return {};
    }();
    read_registers_ = previous;
    active_core_order_ = previous_order;
    ClearStreamingAggregateContext();
    if (!allocate.has_value()) {
      return allocate;
    }
  }
  return FinishRegisterLayout();
}

LoweringResult<void> PlanLowerer::BuildStreamingRegisterLayout() {
  if (!streaming_query_ || streaming_cores_.empty()) {
    return std::unexpected(InternalFailure("streaming register layout has no cores"));
  }
  if (auto expressions = BeginExpressionRegisterLayout(); !expressions.has_value()) {
    return expressions;
  }
  auto result_block = AllocateRegisters(bound_select_->result_columns().size());
  if (!result_block.has_value()) {
    return std::unexpected(result_block.error());
  }
  read_registers_->result_block_first = *result_block;
  if (auto sources = AllocateStreamingCoreRegisters(streaming_cores_); !sources.has_value()) {
    return sources;
  }

  if (limit_ != nullptr) {
    if (auto counters = AllocateStreamingLimitRegisters(limit_->offset.has_value());
        !counters.has_value()) {
      return counters;
    }
  }
  if (auto access = AllocateStreamingAccessRegisters(streaming_cores_); !access.has_value()) {
    return access;
  }
  if (auto range = AllocateRowIdRangeRegisters(streaming_cores_); !range.has_value()) {
    return range;
  }
  if (ephemeral_set_compound_ != nullptr &&
      ephemeral_set_compound_->operation != CompoundOperator::Union) {
    auto flag = AllocateRegisters(1);
    if (!flag.has_value()) {
      return std::unexpected(flag.error());
    }
    read_registers_->ephemeral_set_has_left = *flag;
  }
  return FinishRegisterLayout();
}

LoweringResult<void> PlanLowerer::AllocateReadConstantRegisters() {
  for (auto* slot : {&read_registers_->zero_register, &read_registers_->one_register}) {
    if (slot->has_value()) {
      continue;
    }
    auto allocated = AllocateRegisters(1);
    if (!allocated.has_value()) {
      return std::unexpected(allocated.error());
    }
    *slot = *allocated;
  }
  return {};
}

LoweringResult<void> PlanLowerer::AllocateRegisterPool(std::size_t count,
                                                       std::vector<RegisterId>* output) {
  output->clear();
  if (count == 0U) {
    return {};
  }
  auto first = AllocateRegisters(count);
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }
  output->reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    output->emplace_back(first->value() + static_cast<std::uint32_t>(index));
  }
  return {};
}

LoweringResult<void> PlanLowerer::PrepareStreamingAggregateCoreMetadata(StreamingCorePlan* core) {
  if (core == nullptr || core->aggregate == nullptr) {
    return std::unexpected(InternalFailure("streaming aggregate core metadata is unavailable"));
  }
  const auto* select = std::get_if<BoundSelectCore>(core->bound);
  if (select == nullptr || !select->aggregate.has_value()) {
    return std::unexpected(InternalFailure("streaming bound aggregate core is unavailable"));
  }
  SetStreamingAggregateCoreBasics(*core);
  if (select->aggregate->group_by.empty()) {
    core->global_representative_leaves = select->aggregate->representative_leaves;
    global_representative_query_ = !core->global_representative_leaves.empty();
  } else {
    if (auto retained = BuildGroupedRetainedLeaves(); !retained.has_value()) {
      return retained;
    }
    core->grouped_retained_leaves = EnsureAgg().grouped_retained_leaves;
  }
  if (auto modifiers = BuildAggregateModifierRegisterLayout(); !modifiers.has_value()) {
    return modifiers;
  }
  core->global_filtered_controller_defaults = read_registers_->global_filtered_controller_defaults;
  return {};
}

LoweringResult<void> PlanLowerer::AllocateStreamingAggregateWorkspace(
    std::span<StreamingCorePlan> cores) {
  if (!streaming_aggregate_query_) {
    return {};
  }
  std::size_t maximum_global_representatives = 0;
  std::size_t maximum_group_terms = 0;
  std::size_t maximum_grouped_representatives = 0;
  std::size_t maximum_grouped_retained = 0;
  std::size_t maximum_grouped_sorter_fields = 0;
  bool has_global_representatives = false;
  bool has_global_controller = false;
  bool has_grouped_controller = false;

  for (StreamingCorePlan& core : cores) {
    if (core.aggregate == nullptr) {
      continue;
    }
    if (auto prepared = PrepareStreamingAggregateCoreMetadata(&core); !prepared.has_value()) {
      return prepared;
    }
    const auto& select = std::get<BoundSelectCore>(*core.bound);
    const BoundAggregateProgram& program = AssumeValue(select.aggregate);
    if (program.group_by.empty()) {
      maximum_global_representatives =
          std::max(maximum_global_representatives, core.global_representative_leaves.size());
      has_global_representatives =
          has_global_representatives || !core.global_representative_leaves.empty();
      has_global_controller =
          has_global_controller ||
          (!core.global_representative_leaves.empty() && HasAggregateRepresentativeController());
    } else {
      maximum_group_terms = std::max(maximum_group_terms, program.group_by.size());
      maximum_grouped_representatives =
          std::max(maximum_grouped_representatives, program.representative_leaves.size());
      maximum_grouped_retained =
          std::max(maximum_grouped_retained, core.grouped_retained_leaves.size());
      if (core.aggregate->strategy == PhysicalAggregateStrategy::SortedGroup) {
        const std::size_t fields =
            CanUseHashGroupMode() ? HashGroupStepValueCount()
                                  : (program.group_by.size() + core.grouped_retained_leaves.size());
        maximum_grouped_sorter_fields = std::max(maximum_grouped_sorter_fields, fields);
      }
      has_grouped_controller = has_grouped_controller || (!program.representative_leaves.empty() &&
                                                          HasAggregateRepresentativeController());
    }
  }

  if (maximum_global_representatives != 0U) {
    if (auto allocated =
            AllocateRegisterPool(maximum_global_representatives,
                                 &EnsureRepVecs().streaming_global_representative_registers);
        !allocated.has_value()) {
      return allocated;
    }
  }
  if (has_global_representatives) {
    auto has_row = AllocateRegisters(1);
    if (!has_row.has_value()) {
      return std::unexpected(has_row.error());
    }
    read_registers_->global_has_representative_row_register = *has_row;
  }
  if (has_global_controller) {
    auto comparison = AllocateRegisters(1);
    auto effect = AllocateRegisters(1);
    auto replacement = AllocateRegisters(1);
    if (!comparison.has_value()) {
      return std::unexpected(comparison.error());
    }
    if (!effect.has_value()) {
      return std::unexpected(effect.error());
    }
    if (!replacement.has_value()) {
      return std::unexpected(replacement.error());
    }
    read_registers_->global_representative_comparison_register = *comparison;
    read_registers_->global_representative_effect_register = *effect;
    read_registers_->global_representative_replace_register = *replacement;
  }

  if (maximum_group_terms != 0U) {
    auto current = AllocateRegisters(maximum_group_terms);
    auto previous = AllocateRegisters(maximum_group_terms);
    auto has_group = AllocateRegisters(1);
    auto comparison = AllocateRegisters(1);
    if (!current.has_value()) {
      return std::unexpected(current.error());
    }
    if (!previous.has_value()) {
      return std::unexpected(previous.error());
    }
    if (!has_group.has_value()) {
      return std::unexpected(has_group.error());
    }
    if (!comparison.has_value()) {
      return std::unexpected(comparison.error());
    }
    read_registers_->grouped_current_group_first = *current;
    read_registers_->grouped_previous_group_first = *previous;
    read_registers_->grouped_has_group_register = *has_group;
    read_registers_->grouped_comparison_register = *comparison;
  }
  if (maximum_grouped_representatives != 0U) {
    if (auto allocated =
            AllocateRegisterPool(maximum_grouped_representatives,
                                 &EnsureRepVecs().streaming_grouped_representative_registers);
        !allocated.has_value()) {
      return allocated;
    }
  }
  if (has_grouped_controller) {
    auto effect = AllocateRegisters(1);
    auto replacement = AllocateRegisters(1);
    if (!effect.has_value()) {
      return std::unexpected(effect.error());
    }
    if (!replacement.has_value()) {
      return std::unexpected(replacement.error());
    }
    read_registers_->grouped_representative_effect_register = *effect;
    read_registers_->grouped_representative_replace_register = *replacement;
  }
  if (maximum_grouped_retained != 0U) {
    if (auto allocated = AllocateRegisterPool(
            maximum_grouped_retained, &EnsureRepVecs().streaming_grouped_retained_registers);
        !allocated.has_value()) {
      return allocated;
    }
  }
  if (maximum_grouped_sorter_fields != 0U) {
    auto record = AllocateRegisters(maximum_grouped_sorter_fields);
    if (!record.has_value()) {
      return std::unexpected(record.error());
    }
    read_registers_->grouped_sorter_record_first = *record;
  }
  ClearStreamingAggregateContext();
  return {};
}

LoweringResult<void> PlanLowerer::BuildStreamingAggregateRegisterLayout() {
  LoweringResult<void> base = BuildStreamingRegisterLayout();
  if (!base.has_value()) {
    return base;
  }
  if (auto invocations = AllocateQueryAggregateInvocationRegisters(); !invocations.has_value()) {
    return invocations;
  }
  if (auto aggregate = AllocateStreamingAggregateWorkspace(streaming_cores_);
      !aggregate.has_value()) {
    return aggregate;
  }
  return FinishRegisterLayout();
}

LoweringResult<void> PlanLowerer::BuildInsertRegisterLayout() {
  if (auto expressions = BeginExpressionRegisterLayout(); !expressions.has_value()) {
    return expressions;
  }
  const BoundMutationTarget& target = bound_insert_->target();
  auto values = AllocateRegisters(target.columns.size());
  if (!values.has_value()) {
    return std::unexpected(values.error());
  }
  mut_->insert_values_first = *values;
  auto rowid = AllocateRegisters(1);
  if (!rowid.has_value()) {
    return std::unexpected(rowid.error());
  }
  mut_->insert_rowid_register = *rowid;
  auto record = AllocateRegisters(1);
  if (!record.has_value()) {
    return std::unexpected(record.error());
  }
  mut_->insert_record_register = *record;
  if (auto index_key = AllocateMutationIndexKeyRegisters(target); !index_key.has_value()) {
    return index_key;
  }
  const auto upserts = bound_insert_->upserts();
  const bool has_upserts = !upserts.empty();
  const bool has_do_update = std::ranges::any_of(
      upserts, [](const BoundUpsertClause& clause) noexcept { return clause.is_do_update; });
  if (has_upserts || std::ranges::any_of(target.indexes, [](const BoundIndexMaintenance& index) {
        return index.unique;
      })) {
    auto conflict_reg = AllocateRegisters(1);
    if (!conflict_reg.has_value()) {
      return std::unexpected(conflict_reg.error());
    }
    mut_->mutation_conflict_rowid_register = *conflict_reg;
  }
  if (has_do_update) {
    auto target_row = AllocateRegisters(target.columns.size());
    if (!target_row.has_value()) {
      return std::unexpected(target_row.error());
    }
    mut_->upsert_target_row_first = *target_row;
    auto new_values = AllocateRegisters(target.columns.size());
    if (!new_values.has_value()) {
      return std::unexpected(new_values.error());
    }
    mut_->upsert_new_values_first = *new_values;
    auto new_rowid = AllocateRegisters(1);
    if (!new_rowid.has_value()) {
      return std::unexpected(new_rowid.error());
    }
    mut_->upsert_new_rowid_register = *new_rowid;
  }
  if (HasAnyReplaceConflict(target, bound_insert_->conflict_action(), true) &&
      TargetNeedsDynamicConflictDelete(target)) {
    auto conflict_row = AllocateRegisters(target.columns.size());
    if (!conflict_row.has_value()) {
      return std::unexpected(conflict_row.error());
    }
    mut_->conflict_row_first = *conflict_row;
  }
  if (target.autoincrement) {
    auto autoinc_regs = AllocateRegisters(3);
    if (!autoinc_regs.has_value()) {
      return std::unexpected(autoinc_regs.error());
    }
    mut_->autoinc_state_first = *autoinc_regs;
  }
  return FinishRegisterLayout();
}

LoweringResult<void> PlanLowerer::AllocateMutationIndexKeyRegisters(
    const BoundMutationTarget& target) {
  std::size_t maximum_index_terms = 0;
  for (const BoundIndexMaintenance& index : target.indexes) {
    maximum_index_terms = std::max(maximum_index_terms, index.terms.size());
  }
  if (maximum_index_terms > 0U) {
    auto index_key = AllocateRegisters(maximum_index_terms);
    if (!index_key.has_value()) {
      return std::unexpected(index_key.error());
    }
    mut_->mutation_index_key_first = *index_key;
    mut_->mutation_index_key_capacity = static_cast<std::uint32_t>(maximum_index_terms);
  }
  return {};
}

LoweringResult<void> PlanLowerer::AllocateSourceSnapshotRegisters() {
  auto source = AllocateRegisters(source_columns_.size());
  if (!source.has_value()) {
    return std::unexpected(source.error());
  }
  source_snapshot_registers_.reserve(source_columns_.size());
  for (std::size_t index = 0; index < source_columns_.size(); ++index) {
    source_snapshot_registers_.emplace_back(source->value() + static_cast<std::uint32_t>(index));
  }
  auto rowid = AllocateRegisters(1);
  if (!rowid.has_value()) {
    return std::unexpected(rowid.error());
  }
  source_rowid_register_ = *rowid;
  return {};
}

LoweringResult<void> PlanLowerer::BuildDeleteRegisterLayout(
    const PhysicalDeleteMutation& delete_plan) {
  if (auto expressions = BeginExpressionRegisterLayout(); !expressions.has_value()) {
    return expressions;
  }
  if (delete_plan.access.kind == MutationAccessKind::Empty) {
    return FinishRegisterLayout();
  }
  if (auto snapshot = AllocateSourceSnapshotRegisters(); !snapshot.has_value()) {
    return snapshot;
  }
  if (auto index_key = AllocateMutationIndexKeyRegisters(bound_delete_->target());
      !index_key.has_value()) {
    return index_key;
  }
  if (delete_plan.access.kind == MutationAccessKind::RowIdRange &&
      delete_plan.access.upper_bound.has_value()) {
    auto end_regs = AllocateRegisters(2);
    if (!end_regs.has_value()) {
      return std::unexpected(end_regs.error());
    }
    read_registers_->rowid_range_end = lowering_internal::RowIdRangeEndRegisters{
        .rowid = *end_regs,
        .comparison = RegisterId{end_regs->value() + 1U},
    };
  }
  return FinishRegisterLayout();
}

LoweringResult<void> PlanLowerer::BuildUpdateRegisterLayout(const PhysicalUpdateMutation& update) {
  if (auto expressions = BeginExpressionRegisterLayout(); !expressions.has_value()) {
    return expressions;
  }
  if (update.access.kind == MutationAccessKind::Empty) {
    return FinishRegisterLayout();
  }
  if (auto snapshot = AllocateSourceSnapshotRegisters(); !snapshot.has_value()) {
    return snapshot;
  }
  const BoundMutationTarget& target = bound_update_->target();
  const auto assignments = bound_update_->assignments();
  const bool rowid_assigned =
      EffectiveMutationExpression(assignments,
                                  BoundMutationField{.column = target.rowid_alias, .rowid = true})
          .has_value();

  const auto is_leaf_expr = [&](BoundExpressionId id) -> bool {
    const auto& p = Expression(id).payload;
    return std::holds_alternative<BoundLiteralExpression>(p) ||
           std::holds_alternative<BoundParameterExpression>(p) ||
           std::holds_alternative<BoundColumnExpression>(p);
  };
  const auto is_single_write_expr = [&](BoundExpressionId id) -> bool {
    if (is_leaf_expr(id)) {
      return true;
    }
    const auto& p = Expression(id).payload;
    if (const auto* u = std::get_if<BoundUnaryExpression>(&p); u != nullptr) {
      return is_leaf_expr(u->operand);
    }
    if (const auto* b = std::get_if<BoundBinaryExpression>(&p); b != nullptr) {
      return b->operation != BoundBinaryOperation::LogicalAnd &&
             b->operation != BoundBinaryOperation::LogicalOr && is_leaf_expr(b->left) &&
             is_leaf_expr(b->right);
    }
    return false;
  };

  bool can_update_in_place =
      !rowid_assigned && bound_update_->conflict_action() != ConflictAction::Replace &&
      target.generated_columns.empty() && !source_snapshot_registers_.empty() &&
      source_snapshot_registers_.size() == target.columns.size() && !assignments.empty();
  for (std::size_t i = 0; can_update_in_place && i < target.columns.size(); ++i) {
    if (source_columns_[i].catalog_column != target.columns[i].column) {
      can_update_in_place = false;
    }
  }
  if (can_update_in_place) {
    std::vector<std::uint8_t> assigned_in_place(target.columns.size(), 0U);
    std::vector<std::uint8_t> expr_cols;
    for (std::size_t i = 0U; can_update_in_place && i < target.columns.size(); ++i) {
      const BoundMutationColumn& col = target.columns[i];
      if (col.rowid_alias) {
        continue;
      }
      const auto expr =
          EffectiveMutationExpression(assignments, BoundMutationField{.column = col.column});
      if (!expr.has_value()) {
        continue;
      }
      if (!is_single_write_expr(*expr) ||
          !TryCollectMutationExpressionColumns(std::span<const BoundExpressionId>{&*expr, 1U},
                                               expr_cols)) {
        can_update_in_place = false;
        break;
      }
      for (std::size_t prev = 0U; prev < i; ++prev) {
        if (assigned_in_place[prev] != 0U && expr_cols[prev] != 0U) {
          can_update_in_place = false;
          break;
        }
      }
      assigned_in_place[i] = 1U;
    }
  }
  if (can_update_in_place) {
    for (const BoundIndexMaintenance& index : target.indexes) {
      auto affected = UpdateAffectsIndex(*bound_update_, index);
      if (!affected.has_value() || *affected) {
        can_update_in_place = false;
        break;
      }
    }
  }

  if (can_update_in_place) {
    mut_->update_values_first = source_snapshot_registers_.front();
  } else {
    auto values = AllocateRegisters(target.columns.size());
    if (!values.has_value()) {
      return std::unexpected(values.error());
    }
    mut_->update_values_first = *values;
  }
  if (!rowid_assigned) {
    mut_->update_new_rowid_register = source_rowid_register_;
  } else {
    auto new_rowid = AllocateRegisters(1);
    if (!new_rowid.has_value()) {
      return std::unexpected(new_rowid.error());
    }
    mut_->update_new_rowid_register = *new_rowid;
  }
  auto record = AllocateRegisters(1);
  if (!record.has_value()) {
    return std::unexpected(record.error());
  }
  mut_->update_record_register = *record;
  if (auto index_key = AllocateMutationIndexKeyRegisters(bound_update_->target());
      !index_key.has_value()) {
    return index_key;
  }
  if (std::ranges::any_of(bound_update_->target().indexes,
                          [](const BoundIndexMaintenance& index) { return index.unique; })) {
    auto conflict_reg = AllocateRegisters(1);
    if (!conflict_reg.has_value()) {
      return std::unexpected(conflict_reg.error());
    }
    mut_->mutation_conflict_rowid_register = *conflict_reg;
  }
  if (TargetNeedsDynamicConflictDelete(target)) {
    auto has_replace = HasUpdateReplaceConflict(target, *bound_update_);
    if (!has_replace.has_value()) {
      return std::unexpected(has_replace.error());
    }
    if (*has_replace) {
      auto conflict_row = AllocateRegisters(target.columns.size());
      if (!conflict_row.has_value()) {
        return std::unexpected(conflict_row.error());
      }
      mut_->conflict_row_first = *conflict_row;
    }
  }
  if (update.access.kind == MutationAccessKind::RowIdRange &&
      update.access.upper_bound.has_value()) {
    auto end_regs = AllocateRegisters(2);
    if (!end_regs.has_value()) {
      return std::unexpected(end_regs.error());
    }
    read_registers_->rowid_range_end = lowering_internal::RowIdRangeEndRegisters{
        .rowid = *end_regs,
        .comparison = RegisterId{end_regs->value() + 1U},
    };
  }
  return FinishRegisterLayout();
}

}  // namespace modern_sqlite::lowering_detail
