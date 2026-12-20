#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

namespace {

struct RestoreAggregateContext {
  ReadRegisterLayout*& registers;
  lowering_internal::AggregateExpressionSource previous_source;
  std::optional<bool> previous_output_phase{};

  ~RestoreAggregateContext() {
    registers->aggregate_expression_source = previous_source;
    if (previous_output_phase.has_value()) {
      registers->grouped_output_phase = *previous_output_phase;
    }
  }
};

}  // namespace

LoweringResult<void> PlanLowerer::EmitAggregateExpression(
    BoundExpressionId id, RegisterId destination,
    lowering_internal::AggregateExpressionSource source) {
  const RestoreAggregateContext restore{
      .registers = read_registers_,
      .previous_source = std::exchange(read_registers_->aggregate_expression_source, source),
  };
  return EmitExpression(id, destination);
}

LoweringResult<void> PlanLowerer::EmitAggregatePredicate(
    BoundExpressionId id, Label rejected, lowering_internal::AggregateExpressionSource source) {
  const RestoreAggregateContext restore{
      .registers = read_registers_,
      .previous_source = std::exchange(read_registers_->aggregate_expression_source, source),
  };
  return EmitPredicate(id, rejected);
}

LoweringResult<void> PlanLowerer::OpenGroupedAggregateInvocations() {
  return lowering_internal::EmitAggregateModifierOpen(MakeAggregateModifierInput());
}

LoweringResult<void> PlanLowerer::StepGroupedAggregateInvocations(
    lowering_internal::AggregateExpressionSource source, bool first_row) {
  return lowering_internal::EmitAggregateModifierSteps(
      MakeAggregateModifierInput(), *this, source,
      first_row ? lowering_internal::AggregateRowKind::FirstGroupRow
                : lowering_internal::AggregateRowKind::SubsequentGroupRow);
}

LoweringResult<void> PlanLowerer::FinalizeGroupedAggregateInvocations() {
  return lowering_internal::EmitAggregateModifierFinalization(MakeAggregateModifierInput());
}

LoweringResult<void> PlanLowerer::ResetGroupedAggregateInvocations() {
  return lowering_internal::EmitAggregateModifierReset(MakeAggregateModifierInput());
}

LoweringResult<void> PlanLowerer::CloseGroupedAggregateInvocations() {
  return lowering_internal::EmitAggregateModifierClose(MakeAggregateModifierInput());
}

LoweringResult<void> PlanLowerer::EmitPredicate(BoundExpressionId predicate, Label false_target) {
  return EmitConditionalBranch(predicate, false_target, ConditionalBranch::False, true);
}

LoweringResult<void> PlanLowerer::EmitReadConstantInitialization() {
  if (read_registers_->zero_register.has_value()) {
    auto zero = EnsureZeroConstant();
    if (!zero.has_value()) {
      return std::unexpected(zero.error());
    }
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = *zero,
            .output = *read_registers_->zero_register,
        });
        !loaded.has_value()) {
      return loaded;
    }
  }
  if (read_registers_->one_register.has_value()) {
    auto one = EnsureOneConstant();
    if (!one.has_value()) {
      return std::unexpected(one.error());
    }
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = *one,
            .output = *read_registers_->one_register,
        });
        !loaded.has_value()) {
      return loaded;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitLimitInitialization(std::optional<Label> completion) {
  if (read_registers_->limit_initialized ||
      (limit_ == nullptr && !read_registers_->limit_input.has_value()) ||
      (read_registers_->row_destination.has_value() && !HasLimit())) {
    return {};
  }
  if ((!read_registers_->limit_known_positive && !completion.has_value()) ||
      !read_registers_->limit_register.has_value()) {
    return std::unexpected(InternalFailure("LIMIT has no completion or counter register"));
  }
  if (read_registers_->limit_known_positive) {
    const auto known = KnownPositiveLiteralLimit();
    if (!known.has_value()) {
      return std::unexpected(InternalFailure("known-positive LIMIT has no constant value"));
    }
    auto constant = AddConstant(SqlValue::Integer(*known));
    if (!constant.has_value()) {
      return std::unexpected(constant.error());
    }
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = *constant,
            .output = *read_registers_->limit_register,
        });
        !loaded.has_value()) {
      return loaded;
    }
    if (auto constants = EmitReadConstantInitialization(); !constants.has_value()) {
      return constants;
    }
    read_registers_->limit_initialized = true;
    return {};
  }
  if (read_registers_->limit_input.has_value()) {
    if (auto copied = Append(CopyInstruction{.input = *read_registers_->limit_input,
                                             .output = *read_registers_->limit_register});
        !copied.has_value()) {
      return copied;
    }
  } else {
    if (auto emitted = EmitExpression(limit_->limit, *read_registers_->limit_register);
        !emitted.has_value()) {
      return emitted;
    }
    if (auto converted = Append(MustBeIntegerInstruction{
            .input = *read_registers_->limit_register,
            .output = *read_registers_->limit_register,
        });
        !converted.has_value()) {
      return converted;
    }
  }
  if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->limit_register), JumpCondition::IfFalse,
                               *completion);
      !jumped.has_value()) {
    return jumped;
  }

  const bool has_offset =
      !read_registers_->limit_input.has_value() && limit_ != nullptr && limit_->offset.has_value();
  if (has_offset) {
    if (!read_registers_->offset_register.has_value() ||
        !read_registers_->zero_register.has_value() || !read_registers_->one_register.has_value() ||
        !read_registers_->comparison_register.has_value()) {
      return std::unexpected(InternalFailure("OFFSET has no control registers"));
    }
    if (auto emitted =
            EmitExpression(*limit_->offset, AssumeValue(read_registers_->offset_register));
        !emitted.has_value()) {
      return emitted;
    }
    if (auto converted = Append(MustBeIntegerInstruction{
            .input = AssumeValue(read_registers_->offset_register),
            .output = AssumeValue(read_registers_->offset_register),
        });
        !converted.has_value()) {
      return converted;
    }
  }

  if (auto constants = EmitReadConstantInitialization(); !constants.has_value()) {
    return constants;
  }

  if (has_offset) {
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    if (auto compared = Append(CompareInstruction{
            .comparison = SqlComparison::Less,
            .affinity = TypeAffinity::Numeric,
            .collation = *binary,
            .left = AssumeValue(read_registers_->offset_register),
            .right = AssumeValue(read_registers_->zero_register),
            .output = AssumeValue(read_registers_->comparison_register),
        });
        !compared.has_value()) {
      return compared;
    }
    auto nonnegative = CreateLabel();
    if (!nonnegative.has_value()) {
      return std::unexpected(nonnegative.error());
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->comparison_register),
                                 JumpCondition::IfFalse, *nonnegative);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto copied = Append(CopyInstruction{
            .input = AssumeValue(read_registers_->zero_register),
            .output = AssumeValue(read_registers_->offset_register),
        });
        !copied.has_value()) {
      return copied;
    }
    if (auto bound = BindLabel(*nonnegative); !bound.has_value()) {
      return bound;
    }
  }

  if (read_registers_->negative_limit_register.has_value()) {
    if (!read_registers_->zero_register.has_value()) {
      return std::unexpected(InternalFailure("negative LIMIT has no zero register"));
    }
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    if (auto compared = Append(CompareInstruction{
            .comparison = SqlComparison::Less,
            .affinity = TypeAffinity::Numeric,
            .collation = *binary,
            .left = AssumeValue(read_registers_->limit_register),
            .right = AssumeValue(read_registers_->zero_register),
            .output = AssumeValue(read_registers_->negative_limit_register),
        });
        !compared.has_value()) {
      return compared;
    }
  }
  read_registers_->limit_initialized = true;
  return {};
}

LoweringResult<void> PlanLowerer::EmitGuards(std::optional<Label> completion) {
  if (guard_ != nullptr) {
    if (!completion.has_value()) {
      return std::unexpected(InternalFailure("physical guard has no completion label"));
    }
    for (const BoundExpressionId predicate : guard_->predicates) {
      if (auto emitted = EmitPredicate(predicate, *completion); !emitted.has_value()) {
        return emitted;
      }
    }
  }
  if (grouped_aggregate_query_ && filter_ != nullptr && !filter_->guards.empty()) {
    if (!completion.has_value()) {
      return std::unexpected(InternalFailure("grouped guard has no completion label"));
    }
    for (const BoundExpressionId predicate : filter_->guards) {
      if (auto emitted = EmitPredicate(predicate, *completion); !emitted.has_value()) {
        return emitted;
      }
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitFilters(Label rejected) {
  if (filter_ == nullptr) {
    return {};
  }
  for (const BoundExpressionId predicate : filter_->predicates) {
    if (auto emitted = EmitPredicate(predicate, rejected); !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitGlobalAggregateGuards(Label empty_input) {
  if (filter_ == nullptr) {
    return {};
  }
  for (const BoundExpressionId predicate : filter_->guards) {
    if (auto emitted = EmitPredicate(predicate, empty_input); !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::InitializeGlobalRepresentatives() {
  if (!global_representative_query_) {
    return {};
  }
  auto null_constant = EnsureNullConstant();
  if (!null_constant.has_value()) {
    return std::unexpected(null_constant.error());
  }
  if (read_registers_->rep_vecs != nullptr) {
    for (const RegisterId representative :
         read_registers_->rep_vecs->global_representative_registers) {
      if (auto loaded = Append(LoadConstantInstruction{
              .constant = *null_constant,
              .output = representative,
          });
          !loaded.has_value()) {
        return loaded;
      }
    }
  }
  if (HasAggregateRepresentativeController()) {
    if (!read_registers_->global_representative_replace_register.has_value()) {
      return std::unexpected(
          InternalFailure("global representative replacement register is unavailable"));
    }
    if (!global_representative_replace_constant_.has_value()) {
      auto replacement = AddConstant(SqlValue::Integer(
          static_cast<std::int64_t>(BytecodeAggregateStepEffect::ReplaceRepresentative)));
      if (!replacement.has_value()) {
        return std::unexpected(replacement.error());
      }
      global_representative_replace_constant_ = *replacement;
    }
    if (read_registers_->global_filtered_controller_defaults) {
      auto zero = EnsureZeroConstant();
      auto one = EnsureOneConstant();
      if (!zero.has_value()) {
        return std::unexpected(zero.error());
      }
      if (!one.has_value()) {
        return std::unexpected(one.error());
      }
    }
    return Append(LoadConstantInstruction{
        .constant = AssumeValue(global_representative_replace_constant_),
        .output = AssumeValue(read_registers_->global_representative_replace_register),
    });
  }
  if (!read_registers_->global_has_representative_row_register.has_value()) {
    return std::unexpected(InternalFailure("global representative row flag is unavailable"));
  }
  auto zero = EnsureZeroConstant();
  if (!zero.has_value()) {
    return std::unexpected(zero.error());
  }
  return Append(LoadConstantInstruction{
      .constant = *zero,
      .output = AssumeValue(read_registers_->global_has_representative_row_register),
  });
}

LoweringResult<void> PlanLowerer::CaptureGlobalRepresentatives() {
  if (global_representative_leaves_.empty()) {
    return {};
  }
  assert(read_registers_->rep_vecs != nullptr);
  const auto& rep_regs = read_registers_->rep_vecs->global_representative_registers;
  for (std::size_t index = 0; index < global_representative_leaves_.size(); ++index) {
    if (auto emitted =
            EmitAggregateExpression(global_representative_leaves_[index], rep_regs[index],
                                    lowering_internal::AggregateExpressionSource::AccessRow);
        !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::OpenGlobalAggregates() {
  if (aggregate_program_ == nullptr) {
    return std::unexpected(InternalFailure("global aggregate program is unavailable"));
  }
  if (auto initialized = InitializeGlobalRepresentatives(); !initialized.has_value()) {
    return initialized;
  }
  return lowering_internal::EmitAggregateModifierOpen(MakeAggregateModifierInput());
}

LoweringResult<void> PlanLowerer::StepGlobalAggregates() {
  if (auto stepped = lowering_internal::EmitAggregateModifierSteps(
          MakeAggregateModifierInput(), *this,
          lowering_internal::AggregateExpressionSource::AccessRow,
          lowering_internal::AggregateRowKind::Global);
      !stepped.has_value()) {
    return stepped;
  }
  return UpdateGlobalRepresentative();
}

LoweringResult<void> PlanLowerer::StepIndexedMinMaxAggregate(
    BoundAggregateInvocationId invocation_id, RegisterId argument) {
  if (!agg_state_.has_value() || invocation_id.value() >= aggregate_invocations_.size() ||
      invocation_id.value() >= agg_state_->descriptors.size() ||
      invocation_id.value() >= agg_state_->argument_blocks.size() ||
      !agg_state_->descriptors[invocation_id.value()].has_value() ||
      !agg_state_->argument_blocks[invocation_id.value()].has_value() ||
      AssumeValue(agg_state_->argument_blocks[invocation_id.value()]) != argument) {
    return std::unexpected(InternalFailure("indexed MIN/MAX step metadata is incomplete"));
  }
  const BoundAggregateInvocation& invocation = aggregate_invocations_[invocation_id.value()];
  if (invocation.function.value() >= aggregate_functions_.size() ||
      aggregate_functions_[invocation.function.value()].extremum ==
          BoundAggregateExtremumKind::None) {
    return std::unexpected(InternalFailure("indexed MIN/MAX step function is invalid"));
  }
  if (auto stepped = Append(StepAggregateInstruction{
          .aggregate = AssumeValue(agg_state_->descriptors[invocation_id.value()]),
          .first_argument = argument,
          .effect_output = global_representative_query_
                               ? read_registers_->global_representative_effect_register
                               : std::nullopt,
      });
      !stepped.has_value()) {
    return stepped;
  }
  return UpdateGlobalRepresentative();
}

LoweringResult<void> PlanLowerer::UpdateGlobalRepresentative() {
  if (!global_representative_query_) {
    return {};
  }
  auto keep = CreateLabel();
  if (!keep.has_value()) {
    return std::unexpected(keep.error());
  }
  if (HasAggregateRepresentativeController()) {
    if (!read_registers_->global_representative_effect_register.has_value() ||
        !read_registers_->global_representative_replace_register.has_value() ||
        !read_registers_->global_representative_comparison_register.has_value()) {
      return std::unexpected(
          InternalFailure("global representative effect metadata is unavailable"));
    }
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    if (auto compared = Append(CompareInstruction{
            .comparison = SqlComparison::Equal,
            .affinity = TypeAffinity::None,
            .collation = *binary,
            .left = AssumeValue(read_registers_->global_representative_effect_register),
            .right = AssumeValue(read_registers_->global_representative_replace_register),
            .output = AssumeValue(read_registers_->global_representative_comparison_register),
        });
        !compared.has_value()) {
      return compared;
    }
    if (auto jumped =
            EmitJumpIf(AssumeValue(read_registers_->global_representative_comparison_register),
                       JumpCondition::IfFalse, *keep);
        !jumped.has_value()) {
      return jumped;
    }
  } else {
    if (!read_registers_->global_has_representative_row_register.has_value()) {
      return std::unexpected(InternalFailure("global representative row flag is unavailable"));
    }
    if (auto jumped =
            EmitJumpIf(AssumeValue(read_registers_->global_has_representative_row_register),
                       JumpCondition::IfTrue, *keep);
        !jumped.has_value()) {
      return jumped;
    }
  }
  if (auto captured = CaptureGlobalRepresentatives(); !captured.has_value()) {
    return captured;
  }
  if (!HasAggregateRepresentativeController()) {
    auto one = EnsureOneConstant();
    if (!one.has_value()) {
      return std::unexpected(one.error());
    }
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = *one,
            .output = AssumeValue(read_registers_->global_has_representative_row_register),
        });
        !loaded.has_value()) {
      return loaded;
    }
  }
  if (auto bound = BindLabel(*keep); !bound.has_value()) {
    return bound;
  }
  return {};
}

LoweringResult<void> PlanLowerer::FinalizeAndCloseGlobalAggregates() {
  const auto input = MakeAggregateModifierInput();
  if (auto finalized = lowering_internal::EmitAggregateModifierFinalization(input);
      !finalized.has_value()) {
    return finalized;
  }
  return lowering_internal::EmitAggregateModifierClose(input);
}

LoweringResult<void> PlanLowerer::EmitGlobalAggregateOffset(Label rejected) {
  if (!HasLimit() || !read_registers_->offset_register.has_value()) {
    return {};
  }
  if (!read_registers_->offset_register.has_value() || !read_registers_->one_register.has_value()) {
    return std::unexpected(InternalFailure("global aggregate OFFSET has no registers"));
  }
  auto project = CreateLabel();
  if (!project.has_value()) {
    return std::unexpected(project.error());
  }
  if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->offset_register),
                               JumpCondition::IfFalse, *project);
      !jumped.has_value()) {
    return jumped;
  }
  if (auto decremented = Append(BinaryInstruction{
          .operation = BinaryOperation::Subtract,
          .left = AssumeValue(read_registers_->offset_register),
          .right = AssumeValue(read_registers_->one_register),
          .output = AssumeValue(read_registers_->offset_register),
      });
      !decremented.has_value()) {
    return decremented;
  }
  if (auto jumped = EmitJump(rejected); !jumped.has_value()) {
    return jumped;
  }
  return BindLabel(*project);
}

LoweringResult<void> PlanLowerer::EmitAggregateCoreProjection() {
  if (aggregate_core_ == nullptr ||
      aggregate_core_->result_columns.size() != bound_select_->result_columns().size()) {
    return std::unexpected(InternalFailure("aggregate core projection width is invalid"));
  }
  for (std::size_t index = 0; index < aggregate_core_->result_columns.size(); ++index) {
    if (auto emitted =
            EmitProjectionValue(aggregate_core_->result_columns[index].expression,
                                RegisterId{read_registers_->result_block_first.value() +
                                           static_cast<std::uint32_t>(index)},
                                read_registers_->active_aggregate_output.has_value()
                                    ? read_registers_->active_aggregate_output->output.mode()
                                    : SelectOutputMode::Streaming);
        !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitActiveAggregateOutput(Label rejected, Label stopped) {
  if (!read_registers_->active_aggregate_output.has_value() ||
      read_registers_->active_aggregate_output->output.core == nullptr) {
    return std::unexpected(InternalFailure("aggregate output context is unavailable"));
  }
  const SelectOutputContext& output = read_registers_->active_aggregate_output->output;
  const StreamingCorePlan& core = *output.core;
  if (const auto* ordered = std::get_if<OrderedOutputSink>(&output.sink); ordered != nullptr) {
    if (OrderedLayoutUsesInputFields(*ordered->layout)) {
      if (auto projected = EmitAggregateCoreProjection(); !projected.has_value()) {
        return projected;
      }
      if (auto membership = EmitStreamingMembership(core, rejected); !membership.has_value()) {
        return membership;
      }
    }
    return EmitOrderedCandidate(*ordered->layout, ordered->sorter, ordered->top_n,
                                ordered->record_first, rejected);
  }
  if (!core.relation.has_value()) {
    if (auto offset = EmitOffset(rejected); !offset.has_value()) {
      return offset;
    }
  }
  if (auto projected = EmitAggregateCoreProjection(); !projected.has_value()) {
    return projected;
  }
  if (auto membership = EmitStreamingMembership(core, rejected); !membership.has_value()) {
    return membership;
  }
  return EmitStreamingResult(rejected, stopped, core.relation.has_value());
}

LoweringResult<void> PlanLowerer::EmitGlobalAggregateProjection() {
  if (auto projected = EmitAggregateCoreProjection(); !projected.has_value()) {
    return projected;
  }
  return Append(ResultRowInstruction{
      .first = read_registers_->result_block_first,
      .count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
  });
}

LoweringResult<void> PlanLowerer::EmitGlobalAggregateCompletion() {
  if (auto finalized = FinalizeAndCloseGlobalAggregates(); !finalized.has_value()) {
    return finalized;
  }
  const RestoreAggregateContext restore{
      .registers = read_registers_,
      .previous_source =
          std::exchange(read_registers_->aggregate_expression_source,
                        lowering_internal::AggregateExpressionSource::Representative),
  };
  if (read_registers_->active_aggregate_output.has_value()) {
    const ActiveAggregateOutput& active = *read_registers_->active_aggregate_output;
    const Label completed = active.completion;
    const Label stopped = active.stopped;
    if (having_ != nullptr) {
      if (auto having = EmitPredicate(having_->predicate, completed); !having.has_value()) {
        return having;
      }
    }
    if (auto output = EmitActiveAggregateOutput(completed, stopped); !output.has_value()) {
      return output;
    }
    return EmitJump(completed);
  }
  const bool has_rejection =
      having_ != nullptr || (HasLimit() && read_registers_->offset_register.has_value());
  std::optional<Label> rejected;
  if (has_rejection) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    rejected = *label;
  }
  if (having_ != nullptr) {
    if (auto having = EmitPredicate(having_->predicate, AssumeValue(rejected));
        !having.has_value()) {
      return having;
    }
  }
  if (rejected.has_value()) {
    if (auto offset = EmitGlobalAggregateOffset(*rejected); !offset.has_value()) {
      return offset;
    }
  }
  if (auto projection = EmitGlobalAggregateProjection(); !projection.has_value()) {
    return projection;
  }
  if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
    return halted;
  }
  if (rejected.has_value()) {
    if (auto bound = BindLabel(*rejected); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitGlobalAggregateEarlyStopCompletion() {
  if (read_registers_->active_aggregate_output.has_value()) {
    return EmitJump(read_registers_->active_aggregate_output->stopped);
  }
  return Append(HaltInstruction{});
}

LoweringResult<void> PlanLowerer::EmitGroupedAggregateProjection() {
  if (auto projected = EmitAggregateCoreProjection(); !projected.has_value()) {
    return projected;
  }
  return Append(ResultRowInstruction{
      .first = read_registers_->result_block_first,
      .count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
  });
}

LoweringResult<void> PlanLowerer::EmitCompletedGroupedAggregate(
    lowering_internal::GroupedCompletionTargets targets) {
  if (!statement_.has_function_once_candidates) {
    return EmitCompletedGroupedAggregateBody(targets);
  }
  if (aggregate_program_ == nullptr || read_registers_ == nullptr) {
    return std::unexpected(InternalFailure("grouped output has no generation owner"));
  }
  auto& definitions = EnsureAgg().grouped_output_once_definitions;
  const auto found = std::ranges::find_if(definitions, [this](const auto& definition) {
    return definition->aggregate == aggregate_program_ &&
           definition->registers == read_registers_ &&
           definition->owner == statement_.expression_register_owner &&
           definition->factoring == statement_.constant_factoring;
  });
  const bool replay = found != definitions.end();
  GroupedOutputOnceDefinition* definition = nullptr;
  if (!replay) {
    definitions.push_back(std::make_unique<GroupedOutputOnceDefinition>(GroupedOutputOnceDefinition{
        .aggregate = aggregate_program_,
        .registers = read_registers_,
        .owner = statement_.expression_register_owner,
        .factoring = statement_.constant_factoring,
    }));
    definition = definitions.back().get();
  } else {
    definition = found->get();
  }
  return EmitOnceGeneration(definition->sites, replay, OnceEmissionForm::Inline,
                            [&] { return EmitCompletedGroupedAggregateBody(targets); });
}

LoweringResult<void> PlanLowerer::EmitCompletedGroupedAggregateBody(
    lowering_internal::GroupedCompletionTargets targets) {
  const RestoreAggregateContext restore{
      .registers = read_registers_,
      .previous_source =
          std::exchange(read_registers_->aggregate_expression_source,
                        lowering_internal::AggregateExpressionSource::Representative),
      .previous_output_phase = std::exchange(read_registers_->grouped_output_phase, true),
  };

  if (having_ != nullptr) {
    if (auto having = EmitPredicate(having_->predicate, targets.skipped); !having.has_value()) {
      return having;
    }
  }
  if (read_registers_->active_aggregate_output.has_value()) {
    return EmitActiveAggregateOutput(targets.skipped, targets.stopped);
  }
  if (HasOrdering()) {
    return EmitOrderedCandidate(targets.skipped);
  }
  if (HasLimit() && read_registers_->offset_register.has_value()) {
    if (auto offset = EmitOffset(targets.skipped); !offset.has_value()) {
      return offset;
    }
  }
  if (auto projection = EmitGroupedAggregateProjection(); !projection.has_value()) {
    return projection;
  }
  if (HasLimit()) {
    auto unlimited = CreateLabel();
    if (!unlimited.has_value()) {
      return std::unexpected(unlimited.error());
    }
    if (auto countdown = EmitLimitCountdown(
            {.continue_target = *unlimited, .exhausted_target = targets.stopped});
        !countdown.has_value()) {
      return countdown;
    }
    if (auto bound = BindLabel(*unlimited); !bound.has_value()) {
      return bound;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitGroupedOutputCompletion() {
  if (read_registers_->active_aggregate_output.has_value()) {
    return EmitJump(read_registers_->active_aggregate_output->completion);
  }
  if (HasOrdering()) {
    return EmitOrdinaryReadCompletion();
  }
  return Append(HaltInstruction{});
}

LoweringResult<void> PlanLowerer::EmitGroupedEarlyStopCompletion(bool source_row_active) {
  if (source_row_active && (read_registers_->active_aggregate_output.has_value() ||
                            bound_select_->query().destination != BoundQueryDestination::Client)) {
    if (auto closed = EmitCloseReadCursors(read_registers_->cursor, read_registers_->index_cursor);
        !closed.has_value()) {
      return closed;
    }
    if (read_registers_->in_relation.has_value()) {
      if (auto closed = Append(CloseRelationInstruction{.relation = *read_registers_->in_relation});
          !closed.has_value()) {
        return closed;
      }
    }
  }
  if (read_registers_->active_aggregate_output.has_value()) {
    return EmitJump(read_registers_->active_aggregate_output->stopped);
  }
  return Append(HaltInstruction{});
}

LoweringResult<void> PlanLowerer::EmitHashGroupAggregateInputs(RegisterId first_aggregate_input) {
  if (aggregate_program_ == nullptr) {
    return std::unexpected(InternalFailure("hash-group aggregate program is unavailable"));
  }
  std::uint32_t reg_index = first_aggregate_input.value();
  for (const BoundAggregateInvocationId inv_id : aggregate_program_->invocations) {
    const BoundAggregateInvocation& inv = aggregate_invocations_[inv_id.value()];
    if (inv.filter.has_value()) {
      if (!zero_constant_.has_value() || !one_constant_.has_value()) {
        return std::unexpected(InternalFailure("hash-group filter constants are unavailable"));
      }
      auto filter_false = CreateLabel();
      auto filter_done = CreateLabel();
      if (!filter_false.has_value()) {
        return std::unexpected(filter_false.error());
      }
      if (!filter_done.has_value()) {
        return std::unexpected(filter_done.error());
      }
      // Use conditional predicate lowering so OR/AND short-circuiting matches SQLite and
      // aggregate arguments are skipped whenever FILTER evaluates to false/NULL.
      if (auto predicated = EmitAggregatePredicate(
              *inv.filter, *filter_false, lowering_internal::AggregateExpressionSource::AccessRow);
          !predicated.has_value()) {
        return predicated;
      }
      const std::uint32_t filter_reg = reg_index;
      if (auto loaded = Append(LoadConstantInstruction{
              .constant = *one_constant_,
              .output = RegisterId{filter_reg},
          });
          !loaded.has_value()) {
        return loaded;
      }
      for (std::size_t i = 0U; i < inv.arguments.size(); ++i) {
        if (auto emitted = EmitAggregateExpression(
                inv.arguments[i], RegisterId{filter_reg + 1U + static_cast<std::uint32_t>(i)},
                lowering_internal::AggregateExpressionSource::AccessRow);
            !emitted.has_value()) {
          return emitted;
        }
      }
      if (auto jumped = EmitJump(*filter_done); !jumped.has_value()) {
        return jumped;
      }
      if (auto bound = BindLabel(*filter_false); !bound.has_value()) {
        return bound;
      }
      for (std::size_t i = 0U; i <= inv.arguments.size(); ++i) {
        if (auto loaded = Append(LoadConstantInstruction{
                .constant = *zero_constant_,
                .output = RegisterId{filter_reg + static_cast<std::uint32_t>(i)},
            });
            !loaded.has_value()) {
          return loaded;
        }
      }
      if (auto bound = BindLabel(*filter_done); !bound.has_value()) {
        return bound;
      }
      reg_index += 1U + static_cast<std::uint32_t>(inv.arguments.size());
      continue;
    }
    for (const BoundExpressionId arg : inv.arguments) {
      if (auto emitted = EmitAggregateExpression(
              arg, RegisterId{reg_index}, lowering_internal::AggregateExpressionSource::AccessRow);
          !emitted.has_value()) {
        return emitted;
      }
      ++reg_index;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitDistinctGuards(std::optional<Label> completion) {
  if (filter_ == nullptr || filter_->guards.empty()) {
    return {};
  }
  if (!completion.has_value()) {
    return std::unexpected(InternalFailure("DISTINCT guard has no completion label"));
  }
  for (const BoundExpressionId predicate : filter_->guards) {
    if (auto emitted = EmitPredicate(predicate, *completion); !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitOffset(Label skipped, bool ordered_drain) {
  if (grouped_aggregate_query_ && !read_registers_->grouped_output_phase && !ordered_drain) {
    return {};
  }
  if (!HasLimit() || !read_registers_->offset_register.has_value()) {
    return {};
  }
  if (sort_ != nullptr && !sort_->input_order_satisfied() && !ordered_drain) {
    return {};
  }
  if (!read_registers_->offset_register.has_value() || !read_registers_->one_register.has_value()) {
    return std::unexpected(InternalFailure("OFFSET has no row-loop registers"));
  }
  auto project = CreateLabel();
  if (!project.has_value()) {
    return std::unexpected(project.error());
  }
  if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->offset_register),
                               JumpCondition::IfFalse, *project);
      !jumped.has_value()) {
    return jumped;
  }
  if (auto decremented = Append(BinaryInstruction{
          .operation = BinaryOperation::Subtract,
          .left = AssumeValue(read_registers_->offset_register),
          .right = AssumeValue(read_registers_->one_register),
          .output = AssumeValue(read_registers_->offset_register),
      });
      !decremented.has_value()) {
    return decremented;
  }
  if (auto jumped = EmitJump(skipped); !jumped.has_value()) {
    return jumped;
  }
  return BindLabel(*project);
}

LoweringResult<void> PlanLowerer::EmitLimitCountdown(LimitCountdownTargets targets) {
  if ((!read_registers_->limit_known_positive &&
       !read_registers_->negative_limit_register.has_value()) ||
      !read_registers_->limit_register.has_value() || !read_registers_->one_register.has_value()) {
    return std::unexpected(InternalFailure("LIMIT countdown has no loop registers"));
  }
  if (read_registers_->negative_limit_register.has_value()) {
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                 JumpCondition::IfTrue, targets.continue_target);
        !jumped.has_value()) {
      return jumped;
    }
  }
  if (auto decremented = Append(BinaryInstruction{
          .operation = BinaryOperation::Subtract,
          .left = AssumeValue(read_registers_->limit_register),
          .right = AssumeValue(read_registers_->one_register),
          .output = AssumeValue(read_registers_->limit_register),
      });
      !decremented.has_value()) {
    return decremented;
  }
  return EmitJumpIf(AssumeValue(read_registers_->limit_register), JumpCondition::IfFalse,
                    targets.exhausted_target);
}

LoweringResult<void> PlanLowerer::InitializeOrderBlock() {
  if (!HasBlockOrdering()) {
    return {};
  }
  auto null = EnsureNullConstant();
  auto zero = EnsureZeroConstant();
  if (!null.has_value()) {
    return std::unexpected(null.error());
  }
  if (!zero.has_value()) {
    return std::unexpected(zero.error());
  }
  const OrderBlockRegisters& block_regs = AssumeValue(read_registers_->order_block_registers);
  for (std::uint32_t field = 0; field < OrderedPrefix(); ++field) {
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = *null,
            .output = RegisterId{block_regs.prefix_previous_first.value() + field},
        });
        !loaded.has_value()) {
      return loaded;
    }
  }
  return Append(LoadConstantInstruction{
      .constant = *zero,
      .output = block_regs.prefix_present,
  });
}

LoweringResult<void> PlanLowerer::EmitOrderBlockDrain() {
  if (!HasBlockOrdering() || read_registers_->ordering_runtime == OrderingRuntime::None) {
    return std::unexpected(InternalFailure("ordered block has no active sorting capability"));
  }
  auto empty = CreateLabel();
  auto row = CreateLabel();
  auto advance = CreateLabel();
  if (!empty.has_value()) {
    return std::unexpected(empty.error());
  }
  if (!row.has_value()) {
    return std::unexpected(row.error());
  }
  if (!advance.has_value()) {
    return std::unexpected(advance.error());
  }
  auto rewound =
      ConvertProgramResult(read_registers_->ordering_runtime == OrderingRuntime::Sorter
                               ? AssumeValue(builder_).EmitRewindSorter(BlockSorter(), *empty)
                               : AssumeValue(builder_).EmitRewindTopN(BlockTopN(), *empty),
                           "unable to rewind ordered block");
  if (!rewound.has_value()) {
    return std::unexpected(rewound.error());
  }
  if (auto bound = BindLabel(*row); !bound.has_value()) {
    return bound;
  }
  if (HasLimit()) {
    if (auto offset = EmitOffset(*advance, true); !offset.has_value()) {
      return offset;
    }
  }
  const auto fields = BlockOutputFields();
  const auto key_count = static_cast<std::uint32_t>(RequestedOrderTerms().size() - OrderedPrefix());
  for (std::size_t column = 0; column < fields.size(); ++column) {
    const auto& field = fields[column];
    const std::uint32_t position =
        field.kind == SortOutputFieldKind::Key ? field.field_index : key_count + field.field_index;
    const RegisterId output{read_registers_->result_block_first.value() +
                            static_cast<std::uint32_t>(column)};
    const Instruction read = read_registers_->ordering_runtime == OrderingRuntime::Sorter
                                 ? Instruction{ReadSorterFieldInstruction{
                                       .sorter = BlockSorter(),
                                       .field = position,
                                       .output = output,
                                   }}
                                 : Instruction{ReadTopNFieldInstruction{
                                       .top_n = BlockTopN(),
                                       .field = position,
                                       .output = output,
                                   }};
    if (auto emitted = Append(read); !emitted.has_value()) {
      return emitted;
    }
  }
  if (auto result = Append(ResultRowInstruction{
          .first = read_registers_->result_block_first,
          .count = static_cast<std::uint32_t>(fields.size()),
      });
      !result.has_value()) {
    return result;
  }
  if (HasLimit()) {
    if (read_registers_->negative_limit_register.has_value()) {
      if (auto unbounded = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                      JumpCondition::IfTrue, *advance);
          !unbounded.has_value()) {
        return unbounded;
      }
    }
    if (auto decremented = Append(BinaryInstruction{
            .operation = BinaryOperation::Subtract,
            .left = AssumeValue(read_registers_->limit_register),
            .right = AssumeValue(read_registers_->one_register),
            .output = AssumeValue(read_registers_->limit_register),
        });
        !decremented.has_value()) {
      return decremented;
    }
  }
  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  auto next = ConvertProgramResult(read_registers_->ordering_runtime == OrderingRuntime::Sorter
                                       ? AssumeValue(builder_).EmitNextSorter(BlockSorter(), *row)
                                       : AssumeValue(builder_).EmitNextTopN(BlockTopN(), *row),
                                   "unable to advance ordered block");
  if (!next.has_value()) {
    return std::unexpected(next.error());
  }
  return BindLabel(*empty);
}

LoweringResult<void> PlanLowerer::CloseOrderBlock() {
  return read_registers_->ordering_runtime == OrderingRuntime::Sorter
             ? Append(CloseSorterInstruction{.sorter = BlockSorter()})
             : Append(CloseTopNInstruction{.top_n = BlockTopN()});
}

LoweringResult<void> PlanLowerer::CloseOrderBlockSources() {
  if (sort_ != nullptr) {
    if (auto closed = EmitCloseReadCursors(read_registers_->cursor, read_registers_->index_cursor);
        !closed.has_value()) {
      return closed;
    }
    if (read_registers_->in_relation.has_value()) {
      return Append(CloseRelationInstruction{.relation = *read_registers_->in_relation});
    }
    return {};
  }
  const StreamingCorePlan& core = active_core_order_ != nullptr
                                      ? streaming_cores_[active_core_order_->layout.core_index]
                                      : streaming_cores_.front();
  return core.join != nullptr ? EmitJoinedSourceClose(core, core.relation)
                              : EmitStreamingClose(core, core.cursor.has_value());
}

LoweringResult<void> PlanLowerer::ResetOrderBlock() {
  if (read_registers_->ordering_runtime == OrderingRuntime::Sorter) {
    return Append(ResetSorterInstruction{.sorter = BlockSorter()});
  }
  const RegisterId bound = AssumeValue(read_registers_->top_n_bound_register);
  if (read_registers_->offset_register.has_value()) {
    if (auto added = Append(BinaryInstruction{
            .operation = BinaryOperation::Add,
            .left = AssumeValue(read_registers_->limit_register),
            .right = *read_registers_->offset_register,
            .output = bound,
        });
        !added.has_value()) {
      return added;
    }
  } else if (auto copied = Append(CopyInstruction{
                 .input = AssumeValue(read_registers_->limit_register), .output = bound});
             !copied.has_value()) {
    return copied;
  }
  return Append(ResetTopNInstruction{
      .top_n = BlockTopN(),
      .residual_bound = bound,
  });
}

LoweringResult<void> PlanLowerer::EmitOrderBlockLimitCheck() {
  if (!HasLimit()) {
    return {};
  }
  auto remaining = CreateLabel();
  if (!remaining.has_value()) {
    return std::unexpected(remaining.error());
  }
  if (read_registers_->negative_limit_register.has_value()) {
    if (auto unlimited = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                    JumpCondition::IfTrue, *remaining);
        !unlimited.has_value()) {
      return unlimited;
    }
  }
  if (auto more = EmitJumpIf(AssumeValue(read_registers_->limit_register), JumpCondition::IfTrue,
                             *remaining);
      !more.has_value()) {
    return more;
  }
  if (auto sources = CloseOrderBlockSources(); !sources.has_value()) {
    return sources;
  }
  if (auto closed = CloseOrderBlock(); !closed.has_value()) {
    return closed;
  }
  if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
    return halted;
  }
  return BindLabel(*remaining);
}

LoweringResult<void> PlanLowerer::EmitOrderBlockCandidate(RegisterId record_first,
                                                          std::uint32_t value_count,
                                                          Label rejected) {
  if (!HasBlockOrdering() || read_registers_->ordering_runtime == OrderingRuntime::None) {
    return std::unexpected(InternalFailure("ordered block candidate has no active capability"));
  }
  const OrderBlockRegisters& block_regs = AssumeValue(read_registers_->order_block_registers);
  const std::uint32_t prefix = OrderedPrefix();
  const RegisterId stored_first{record_first.value() + prefix};
  if (auto encoded = Append(EncodeRecordInstruction{
          .first_value = stored_first,
          .value_count = value_count - prefix,
          .output = block_regs.encoded_record,
      });
      !encoded.has_value()) {
    return encoded;
  }
  auto install = CreateLabel();
  auto admit = CreateLabel();
  if (!install.has_value()) {
    return std::unexpected(install.error());
  }
  if (!admit.has_value()) {
    return std::unexpected(admit.error());
  }
  if (auto first = EmitJumpIf(block_regs.prefix_present, JumpCondition::IfFalse, *install);
      !first.has_value()) {
    return first;
  }
  if (auto compared = Append(CompareRecordsInstruction{
          .comparison = AssumeValue(read_registers_->order_prefix_comparison),
          .left_first = block_regs.prefix_previous_first,
          .right_first = record_first,
          .output = block_regs.prefix_comparison,
      });
      !compared.has_value()) {
    return compared;
  }
  if (auto same = EmitJumpIf(block_regs.prefix_comparison, JumpCondition::IfFalse, *admit);
      !same.has_value()) {
    return same;
  }
  if (auto drained = EmitOrderBlockDrain(); !drained.has_value()) {
    return drained;
  }
  if (auto reset = ResetOrderBlock(); !reset.has_value()) {
    return reset;
  }
  if (auto limit = EmitOrderBlockLimitCheck(); !limit.has_value()) {
    return limit;
  }
  if (auto bound = BindLabel(*install); !bound.has_value()) {
    return bound;
  }
  if (auto moved = Append(MoveInstruction{
          .first_input = record_first,
          .first_output = block_regs.prefix_previous_first,
          .count = prefix,
      });
      !moved.has_value()) {
    return moved;
  }
  auto one = EnsureOneConstant();
  if (!one.has_value()) {
    return std::unexpected(one.error());
  }
  if (auto loaded = Append(LoadConstantInstruction{
          .constant = *one,
          .output = block_regs.prefix_present,
      });
      !loaded.has_value()) {
    return loaded;
  }
  if (auto bound = BindLabel(*admit); !bound.has_value()) {
    return bound;
  }
  if (read_registers_->ordering_runtime == OrderingRuntime::TopN) {
    const auto key_count = static_cast<std::uint32_t>(RequestedOrderTerms().size()) - prefix;
    auto checked = ConvertProgramResult(
        AssumeValue(builder_).EmitCheckTopN(BlockTopN(), stored_first, key_count, rejected),
        "unable to admit an ordered-block candidate");
    if (!checked.has_value()) {
      return std::unexpected(checked.error());
    }
    return Append(InsertEncodedTopNInstruction{
        .top_n = BlockTopN(),
        .record = block_regs.encoded_record,
    });
  }
  return Append(InsertEncodedSorterInstruction{
      .sorter = BlockSorter(),
      .record = block_regs.encoded_record,
  });
}

LoweringResult<void> PlanLowerer::EmitOrderingKeys() {
  if (sort_ == nullptr || !read_registers_->sorter_record_first.has_value()) {
    return std::unexpected(InternalFailure("ordering keys have no record registers"));
  }
  const RegisterId record_first = AssumeValue(read_registers_->sorter_record_first);
  for (std::size_t index = 0; index < sort_->terms.size(); ++index) {
    const BoundExpressionId expression = sort_->terms[index].expression;
    auto home = EmitExpressionAtHome(expression);
    if (!home.has_value()) {
      return std::unexpected(home.error());
    }
    if (auto copied = Append(CopyInstruction{
            .input = *home,
            .output = RegisterId{record_first.value() + static_cast<std::uint32_t>(index)},
        });
        !copied.has_value()) {
      return copied;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitOrderingPayload() {
  if (sort_ == nullptr || !read_registers_->sorter_record_first.has_value()) {
    return std::unexpected(InternalFailure("ordering payload has no record registers"));
  }
  const RegisterId record_first = AssumeValue(read_registers_->sorter_record_first);
  const auto key_count = static_cast<std::uint32_t>(sort_->terms.size());
  for (std::size_t index = 0; index < sort_->payload_expressions.size(); ++index) {
    const BoundExpressionId expression = sort_->payload_expressions[index];
    auto home = EmitExpressionAtHome(expression);
    if (!home.has_value()) {
      return std::unexpected(home.error());
    }
    if (auto copied = Append(CopyInstruction{
            .input = *home,
            .output =
                RegisterId{record_first.value() + key_count + static_cast<std::uint32_t>(index)},
        });
        !copied.has_value()) {
      return copied;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitOrderedCandidate(Label rejected) {
  if (sort_ == nullptr || !read_registers_->sorter_record_first.has_value()) {
    return std::unexpected(InternalFailure("ordered candidate has no record registers"));
  }
  const RegisterId record_first = AssumeValue(read_registers_->sorter_record_first);
  const auto key_count = static_cast<std::uint32_t>(sort_->terms.size());
  const auto value_count =
      static_cast<std::uint32_t>(sort_->terms.size() + sort_->payload_expressions.size());

  if (HasBlockOrdering()) {
    if (sort_->schedule == OrderEvaluationSchedule::PayloadThenKeys) {
      if (auto payload = EmitOrderingPayload(); !payload.has_value()) {
        return payload;
      }
      if (auto keys = EmitOrderingKeys(); !keys.has_value()) {
        return keys;
      }
    } else {
      if (auto keys = EmitOrderingKeys(); !keys.has_value()) {
        return keys;
      }
      if (auto payload = EmitOrderingPayload(); !payload.has_value()) {
        return payload;
      }
    }
    return EmitOrderBlockCandidate(record_first, value_count, rejected);
  }

  if (sort_->schedule == OrderEvaluationSchedule::PayloadThenKeys) {
    if (auto payload = EmitOrderingPayload(); !payload.has_value()) {
      return payload;
    }
    if (auto keys = EmitOrderingKeys(); !keys.has_value()) {
      return keys;
    }
  } else {
    if (auto keys = EmitOrderingKeys(); !keys.has_value()) {
      return keys;
    }
    if (read_registers_->ordering_runtime == OrderingRuntime::TopN) {
      if (!read_registers_->top_n.has_value()) {
        return std::unexpected(InternalFailure("top-N candidate has no descriptor"));
      }
      auto checked = ConvertProgramResult(
          AssumeValue(builder_).EmitCheckTopN(AssumeValue(read_registers_->top_n), record_first,
                                              key_count, rejected),
          "unable to emit top-N admission");
      if (!checked.has_value()) {
        return std::unexpected(checked.error());
      }
    }
    if (auto payload = EmitOrderingPayload(); !payload.has_value()) {
      return payload;
    }
  }

  if (read_registers_->ordering_runtime == OrderingRuntime::TopN) {
    return Append(InsertTopNInstruction{
        .top_n = AssumeValue(read_registers_->top_n),
        .first_value = record_first,
        .value_count = value_count,
    });
  }
  if (read_registers_->ordering_runtime != OrderingRuntime::Sorter ||
      !read_registers_->sorter.has_value()) {
    return std::unexpected(InternalFailure("ordered candidate has no active capability"));
  }
  return Append(InsertSorterInstruction{
      .sorter = AssumeValue(read_registers_->sorter),
      .first_value = record_first,
      .value_count = value_count,
  });
}

LoweringResult<void> PlanLowerer::EmitCloseReadCursors(std::optional<CursorId> cursor,
                                                       std::optional<CursorId> index_cursor) {
  if (cursor == index_cursor) {
    index_cursor.reset();
  }
  for (const std::optional<CursorId> open : {index_cursor, cursor}) {
    if (open.has_value()) {
      if (auto closed = Append(CloseCursorInstruction{.cursor = *open}); !closed.has_value()) {
        return closed;
      }
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitReadExitSites(std::span<const ReadExitSite> sites,
                                                    bool limit_already_initialized) {
  const auto can_share = [&](const ReadExitSite& site) noexcept -> bool {
    return !site.is_prelimit_closed || !HasLimit() || limit_already_initialized;
  };
  std::size_t shareable_count = 0U;
  std::size_t last_shareable = 0U;
  if (grouped_aggregate_query_ || HasOrdering()) {
    for (std::size_t index = 0; index < sites.size(); ++index) {
      if (can_share(sites[index])) {
        ++shareable_count;
        last_shareable = index;
      }
    }
  }
  if (shareable_count <= 1U) {
    for (const ReadExitSite& site : sites) {
      if (site.label.has_value()) {
        if (auto bound = BindLabel(*site.label); !bound.has_value()) {
          return bound;
        }
      }
      if (site.close_relation.has_value()) {
        if (auto closed = Append(CloseRelationInstruction{.relation = *site.close_relation});
            !closed.has_value()) {
          return closed;
        }
      }
      if (auto completed = EmitReadCompletion(site.cursor, site.index_cursor);
          !completed.has_value()) {
        return completed;
      }
    }
    return {};
  }

  auto shared_completion = CreateLabel();
  if (!shared_completion.has_value()) {
    return std::unexpected(shared_completion.error());
  }
  for (std::size_t index = 0; index < sites.size(); ++index) {
    const ReadExitSite& site = sites[index];
    if (!can_share(site)) {
      continue;
    }
    if (site.label.has_value()) {
      if (auto bound = BindLabel(*site.label); !bound.has_value()) {
        return bound;
      }
    }
    if (site.close_relation.has_value()) {
      if (auto closed = Append(CloseRelationInstruction{.relation = *site.close_relation});
          !closed.has_value()) {
        return closed;
      }
    }
    if (auto closed = EmitCloseReadCursors(site.cursor, site.index_cursor); !closed.has_value()) {
      return closed;
    }
    if (index != last_shareable) {
      if (auto jumped = EmitJump(*shared_completion); !jumped.has_value()) {
        return jumped;
      }
    }
  }
  if (auto bound = BindLabel(*shared_completion); !bound.has_value()) {
    return bound;
  }
  if (auto completed = EmitReadCompletion(); !completed.has_value()) {
    return completed;
  }
  for (const ReadExitSite& site : sites) {
    if (can_share(site)) {
      continue;
    }
    if (site.label.has_value()) {
      if (auto bound = BindLabel(*site.label); !bound.has_value()) {
        return bound;
      }
    }
    if (site.close_relation.has_value()) {
      if (auto closed = Append(CloseRelationInstruction{.relation = *site.close_relation});
          !closed.has_value()) {
        return closed;
      }
    }
    if (auto completed = EmitReadCompletion(site.cursor, site.index_cursor);
        !completed.has_value()) {
      return completed;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitReadCompletion(std::optional<CursorId> cursor,
                                                     std::optional<CursorId> index_cursor) {
  if ((grouped_aggregate_query_ && read_registers_->active_aggregate_output.has_value()) ||
      bound_select_->query().destination != BoundQueryDestination::Client) {
    if (auto closed = EmitCloseReadCursors(cursor, index_cursor); !closed.has_value()) {
      return closed;
    }
  }
  if (grouped_aggregate_query_) {
    return lowering_internal::EmitGroupedAggregateCompletion(MakeGroupedAggregateInput(), *this);
  }
  return EmitOrdinaryReadCompletion();
}

LoweringResult<void> PlanLowerer::EmitOrdinaryReadCompletion() {
  if (!HasOrdering()) {
    return Append(HaltInstruction{});
  }
  if (HasBlockOrdering()) {
    if (auto drained = EmitOrderBlockDrain(); !drained.has_value()) {
      return drained;
    }
    if (auto closed = CloseOrderBlock(); !closed.has_value()) {
      return closed;
    }
    return Append(HaltInstruction{});
  }
  const auto output_fields = BlockOutputFields();
  if ((active_core_order_ == nullptr && wrapper_order_layout_ == nullptr && output_ == nullptr) ||
      output_fields.size() != bound_select_->result_columns().size() ||
      read_registers_->ordering_runtime == OrderingRuntime::None) {
    return std::unexpected(InternalFailure("ordered completion has invalid output metadata"));
  }

  auto empty = CreateLabel();
  auto row = CreateLabel();
  auto advance = CreateLabel();
  std::optional<Label> positioned_completion;
  if (!empty.has_value()) {
    return std::unexpected(empty.error());
  }
  if (!row.has_value()) {
    return std::unexpected(row.error());
  }
  if (!advance.has_value()) {
    return std::unexpected(advance.error());
  }
  if (HasLimit()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    positioned_completion = *label;
  }
  const ProgramResult<InstructionAddress> rewind_result =
      read_registers_->ordering_runtime == OrderingRuntime::Sorter
          ? AssumeValue(builder_).EmitRewindSorter(AssumeValue(read_registers_->sorter), *empty)
          : AssumeValue(builder_).EmitRewindTopN(AssumeValue(read_registers_->top_n), *empty);
  auto rewound = ConvertProgramResult(rewind_result, "unable to emit ordering rewind");
  if (!rewound.has_value()) {
    return std::unexpected(rewound.error());
  }
  if (auto bound = BindLabel(*row); !bound.has_value()) {
    return bound;
  }
  if (HasLimit()) {
    if (auto offset = EmitOffset(*advance, true); !offset.has_value()) {
      return offset;
    }
  }
  for (std::size_t index = 0; index < output_fields.size(); ++index) {
    const SortOutputField& output = output_fields[index];
    const std::uint32_t field =
        output.kind == SortOutputFieldKind::Key
            ? output.field_index
            : static_cast<std::uint32_t>(RequestedOrderTerms().size()) + output.field_index;
    const Instruction read =
        read_registers_->ordering_runtime == OrderingRuntime::Sorter
            ? Instruction{ReadSorterFieldInstruction{
                  .sorter = AssumeValue(read_registers_->sorter),
                  .field = field,
                  .output = RegisterId{read_registers_->result_block_first.value() +
                                       static_cast<std::uint32_t>(index)},
              }}
            : Instruction{ReadTopNFieldInstruction{
                  .top_n = AssumeValue(read_registers_->top_n),
                  .field = field,
                  .output = RegisterId{read_registers_->result_block_first.value() +
                                       static_cast<std::uint32_t>(index)},
              }};
    if (auto read_result = Append(read); !read_result.has_value()) {
      return read_result;
    }
  }
  if (auto result = Append(ResultRowInstruction{
          .first = read_registers_->result_block_first,
          .count = static_cast<std::uint32_t>(output_fields.size()),
      });
      !result.has_value()) {
    return result;
  }
  if (HasLimit()) {
    if (auto countdown = EmitLimitCountdown(
            {.continue_target = *advance, .exhausted_target = AssumeValue(positioned_completion)});
        !countdown.has_value()) {
      return countdown;
    }
  }
  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  const ProgramResult<InstructionAddress> next_result =
      read_registers_->ordering_runtime == OrderingRuntime::Sorter
          ? AssumeValue(builder_).EmitNextSorter(AssumeValue(read_registers_->sorter), *row)
          : AssumeValue(builder_).EmitNextTopN(AssumeValue(read_registers_->top_n), *row);
  auto next = ConvertProgramResult(next_result, "unable to emit ordering advance");
  if (!next.has_value()) {
    return std::unexpected(next.error());
  }
  if (auto bound = BindLabel(*empty); !bound.has_value()) {
    return bound;
  }
  const Instruction close =
      read_registers_->ordering_runtime == OrderingRuntime::Sorter
          ? Instruction{CloseSorterInstruction{.sorter = AssumeValue(read_registers_->sorter)}}
          : Instruction{CloseTopNInstruction{.top_n = AssumeValue(read_registers_->top_n)}};
  if (auto closed = Append(close); !closed.has_value()) {
    return closed;
  }
  if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
    return halted;
  }
  if (positioned_completion.has_value()) {
    if (auto bound = BindLabel(*positioned_completion); !bound.has_value()) {
      return bound;
    }
    const Instruction positioned_close =
        read_registers_->ordering_runtime == OrderingRuntime::Sorter
            ? Instruction{CloseSorterInstruction{.sorter = AssumeValue(read_registers_->sorter)}}
            : Instruction{CloseTopNInstruction{.top_n = AssumeValue(read_registers_->top_n)}};
    if (auto closed = Append(positioned_close); !closed.has_value()) {
      return closed;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitProjection(Label rejected) {
  if (grouped_aggregate_query_) {
    return lowering_internal::EmitGroupedAggregateRow(MakeGroupedAggregateInput(), *this);
  }
  if (HasOrdering()) {
    return EmitOrderedCandidate(rejected);
  }
  if (sort_ != nullptr) {
    const auto* core = std::get_if<BoundSelectCore>(&bound_select_->query_cores().front());
    if (core == nullptr) {
      return std::unexpected(InternalFailure("input-ordered projection has no SELECT core"));
    }
    if (auto projected = EmitStreamingProjection(*core); !projected.has_value()) {
      return projected;
    }
  } else {
    const LogicalNode& logical_projection = logical_plan_->node(projection_->logical_projection);
    const auto* projection = std::get_if<LogicalProjectionNode>(&logical_projection.payload);
    if (projection == nullptr ||
        projection->expressions.size() != bound_select_->result_columns().size()) {
      return std::unexpected(InternalFailure("logical projection shape is invalid"));
    }
    for (std::size_t index = 0; index < projection->expressions.size(); ++index) {
      if (auto emitted =
              EmitProjectionValue(projection->expressions[index],
                                  RegisterId{read_registers_->result_block_first.value() +
                                             static_cast<std::uint32_t>(index)});
          !emitted.has_value()) {
        return emitted;
      }
    }
  }
  return Append(ResultRowInstruction{
      .first = read_registers_->result_block_first,
      .count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
  });
}

bool PlanLowerer::NeedsPreopenCompletion() const noexcept {
  return guard_ != nullptr ||
         (grouped_aggregate_query_ && filter_ != nullptr && !filter_->guards.empty()) ||
         (HasLimit() && !read_registers_->limit_initialized &&
          !read_registers_->limit_known_positive);
}

bool PlanLowerer::AppliesLimitToSourceRows() const noexcept {
  return !grouped_aggregate_query_ && HasLimit() && !HasOrdering();
}

}  // namespace modern_sqlite::lowering_detail
