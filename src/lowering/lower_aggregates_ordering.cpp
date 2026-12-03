#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LoweringResult<void> PlanLowerer::EmitAggregateExpression(
    BoundExpressionId id, RegisterId destination,
    lowering_internal::AggregateExpressionSource source) {
  const RestoreAggregateContext restore{
      .lowerer = *this,
      .previous_source = std::exchange(read_registers_->aggregate_expression_source, source),
  };
  return EmitExpression(id, destination);
}

LoweringResult<void> PlanLowerer::EmitAggregatePredicate(
    BoundExpressionId id, Label rejected, lowering_internal::AggregateExpressionSource source) {
  const RestoreAggregateContext restore{
      .lowerer = *this,
      .previous_source = std::exchange(read_registers_->aggregate_expression_source, source),
  };
  return EmitPredicate(id, rejected);
}

LoweringResult<void> PlanLowerer::OpenGroupedAggregateInvocations() {
  auto input = MakeAggregateModifierInput();
  if (!input.has_value()) {
    return std::unexpected(std::move(input.error()));
  }
  return lowering_internal::EmitAggregateModifierOpen(*input);
}

LoweringResult<void> PlanLowerer::StepGroupedAggregateInvocations(
    lowering_internal::AggregateExpressionSource source, bool first_row) {
  auto input = MakeAggregateModifierInput();
  if (!input.has_value()) {
    return std::unexpected(std::move(input.error()));
  }
  return lowering_internal::EmitAggregateModifierSteps(
      *input, *this, source,
      first_row ? lowering_internal::AggregateRowKind::FirstGroupRow
                : lowering_internal::AggregateRowKind::SubsequentGroupRow);
}

LoweringResult<void> PlanLowerer::FinalizeGroupedAggregateInvocations() {
  auto input = MakeAggregateModifierInput();
  if (!input.has_value()) {
    return std::unexpected(std::move(input.error()));
  }
  return lowering_internal::EmitAggregateModifierFinalization(*input);
}

LoweringResult<void> PlanLowerer::ResetGroupedAggregateInvocations() {
  auto input = MakeAggregateModifierInput();
  if (!input.has_value()) {
    return std::unexpected(std::move(input.error()));
  }
  return lowering_internal::EmitAggregateModifierReset(*input);
}

LoweringResult<void> PlanLowerer::CloseGroupedAggregateInvocations() {
  auto input = MakeAggregateModifierInput();
  if (!input.has_value()) {
    return std::unexpected(std::move(input.error()));
  }
  return lowering_internal::EmitAggregateModifierClose(*input);
}

LoweringResult<void> PlanLowerer::EmitPredicate(BoundExpressionId predicate, Label false_target) {
  return EmitConditionalBranch(predicate, false_target, ConditionalBranch::kFalse, true);
}

LoweringResult<void> PlanLowerer::EmitReadConstantInitialization() {
  if (read_registers_->zero_register.has_value()) {
    auto zero = EnsureZeroConstant();
    if (!zero.has_value()) {
      return std::unexpected(std::move(zero.error()));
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
      return std::unexpected(std::move(one.error()));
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
  if (!completion.has_value() || !read_registers_->limit_register.has_value()) {
    return std::unexpected(InternalFailure("LIMIT has no completion or counter register"));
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
  if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->limit_register),
                               JumpCondition::kIfFalse, *completion);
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
      return std::unexpected(std::move(binary.error()));
    }
    if (auto compared = Append(CompareInstruction{
            .comparison = SqlComparison::kLess,
            .affinity = TypeAffinity::kNumeric,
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
      return std::unexpected(std::move(nonnegative.error()));
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->comparison_register),
                                 JumpCondition::kIfFalse, *nonnegative);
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
      return std::unexpected(std::move(binary.error()));
    }
    if (auto compared = Append(CompareInstruction{
            .comparison = SqlComparison::kLess,
            .affinity = TypeAffinity::kNumeric,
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
    return std::unexpected(std::move(null_constant.error()));
  }
  for (const RegisterId representative : read_registers_->global_representative_registers) {
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = *null_constant,
            .output = representative,
        });
        !loaded.has_value()) {
      return loaded;
    }
  }
  if (HasAggregateRepresentativeController()) {
    if (!read_registers_->global_representative_replace_register.has_value()) {
      return std::unexpected(
          InternalFailure("global representative replacement register is unavailable"));
    }
    if (!global_representative_replace_constant_.has_value()) {
      auto replacement = AddConstant(SqlValue::Integer(
          static_cast<std::int64_t>(BytecodeAggregateStepEffect::kReplaceRepresentative)));
      if (!replacement.has_value()) {
        return std::unexpected(std::move(replacement.error()));
      }
      global_representative_replace_constant_ = *replacement;
    }
    if (read_registers_->global_filtered_controller_defaults) {
      auto zero = EnsureZeroConstant();
      auto one = EnsureOneConstant();
      if (!zero.has_value()) {
        return std::unexpected(std::move(zero.error()));
      }
      if (!one.has_value()) {
        return std::unexpected(std::move(one.error()));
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
    return std::unexpected(std::move(zero.error()));
  }
  return Append(LoadConstantInstruction{
      .constant = *zero,
      .output = AssumeValue(read_registers_->global_has_representative_row_register),
  });
}

LoweringResult<void> PlanLowerer::CaptureGlobalRepresentatives() {
  for (std::size_t index = 0; index < global_representative_leaves_.size(); ++index) {
    if (auto emitted =
            EmitAggregateExpression(global_representative_leaves_[index],
                                    read_registers_->global_representative_registers[index],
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
  auto input = MakeAggregateModifierInput();
  if (!input.has_value()) {
    return std::unexpected(std::move(input.error()));
  }
  return lowering_internal::EmitAggregateModifierOpen(*input);
}

LoweringResult<void> PlanLowerer::StepGlobalAggregates() {
  auto input = MakeAggregateModifierInput();
  if (!input.has_value()) {
    return std::unexpected(std::move(input.error()));
  }
  if (auto stepped = lowering_internal::EmitAggregateModifierSteps(
          *input, *this, lowering_internal::AggregateExpressionSource::AccessRow,
          lowering_internal::AggregateRowKind::Global);
      !stepped.has_value()) {
    return stepped;
  }
  return UpdateGlobalRepresentative();
}

LoweringResult<void> PlanLowerer::StepIndexedMinMaxAggregate(
    BoundAggregateInvocationId invocation_id, RegisterId argument) {
  if (invocation_id.value() >= aggregate_invocations_.size() ||
      invocation_id.value() >= aggregate_descriptors_.size() ||
      invocation_id.value() >= aggregate_argument_blocks_.size() ||
      !aggregate_descriptors_[invocation_id.value()].has_value() ||
      !aggregate_argument_blocks_[invocation_id.value()].has_value() ||
      AssumeValue(aggregate_argument_blocks_[invocation_id.value()]) != argument) {
    return std::unexpected(InternalFailure("indexed MIN/MAX step metadata is incomplete"));
  }
  const BoundAggregateInvocation& invocation = aggregate_invocations_[invocation_id.value()];
  if (invocation.function.value() >= aggregate_functions_.size() ||
      aggregate_functions_[invocation.function.value()].extremum ==
          BoundAggregateExtremumKind::kNone) {
    return std::unexpected(InternalFailure("indexed MIN/MAX step function is invalid"));
  }
  if (auto stepped = Append(StepAggregateInstruction{
          .aggregate = AssumeValue(aggregate_descriptors_[invocation_id.value()]),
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
    return std::unexpected(std::move(keep.error()));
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
      return std::unexpected(std::move(binary.error()));
    }
    if (auto compared = Append(CompareInstruction{
            .comparison = SqlComparison::kEqual,
            .affinity = TypeAffinity::kNone,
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
                       JumpCondition::kIfFalse, *keep);
        !jumped.has_value()) {
      return jumped;
    }
  } else {
    if (!read_registers_->global_has_representative_row_register.has_value()) {
      return std::unexpected(InternalFailure("global representative row flag is unavailable"));
    }
    if (auto jumped =
            EmitJumpIf(AssumeValue(read_registers_->global_has_representative_row_register),
                       JumpCondition::kIfTrue, *keep);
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
      return std::unexpected(std::move(one.error()));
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
  auto input = MakeAggregateModifierInput();
  if (!input.has_value()) {
    return std::unexpected(std::move(input.error()));
  }
  if (auto finalized = lowering_internal::EmitAggregateModifierFinalization(*input);
      !finalized.has_value()) {
    return finalized;
  }
  return lowering_internal::EmitAggregateModifierClose(*input);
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
    return std::unexpected(std::move(project.error()));
  }
  if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->offset_register),
                               JumpCondition::kIfFalse, *project);
      !jumped.has_value()) {
    return jumped;
  }
  if (auto decremented = Append(BinaryInstruction{
          .operation = BinaryOperation::kSubtract,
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
    if (auto emitted = EmitProjectionValue(aggregate_core_->result_columns[index].expression,
                                           RegisterId{read_registers_->result_block_first.value() +
                                                      static_cast<std::uint32_t>(index)},
                                           read_registers_->active_aggregate_output.has_value()
                                               ? read_registers_->active_aggregate_output->mode
                                               : SelectOutputMode::Streaming);
        !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitActiveAggregateOutput(Label rejected, Label stopped) {
  if (!read_registers_->active_aggregate_output.has_value() ||
      read_registers_->active_aggregate_output->core == nullptr) {
    return std::unexpected(InternalFailure("aggregate output context is unavailable"));
  }
  const SelectOutputContext& output = *read_registers_->active_aggregate_output;
  const StreamingCorePlan& core = *output.core;
  switch (output.mode) {
    case SelectOutputMode::Streaming:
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
    case SelectOutputMode::Ordered:
      if (output.ordered_layout == nullptr || !output.ordered_record_first.has_value()) {
        return std::unexpected(InternalFailure("ordered aggregate output is incomplete"));
      }
      if (OrderedLayoutUsesInputFields(*output.ordered_layout)) {
        if (auto projected = EmitAggregateCoreProjection(); !projected.has_value()) {
          return projected;
        }
        if (auto membership = EmitStreamingMembership(core, rejected); !membership.has_value()) {
          return membership;
        }
      }
      return EmitOrderedCandidate(*output.ordered_layout, output.ordered_sorter,
                                  output.ordered_top_n, *output.ordered_record_first, rejected);
  }
  return std::unexpected(InternalFailure("aggregate output mode is invalid"));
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
      .lowerer = *this,
      .previous_source =
          std::exchange(read_registers_->aggregate_expression_source,
                        lowering_internal::AggregateExpressionSource::Representative),
  };
  if (read_registers_->active_aggregate_output.has_value()) {
    if (!read_registers_->aggregate_core_completion_label.has_value() ||
        !read_registers_->aggregate_core_stopped_label.has_value()) {
      return std::unexpected(InternalFailure("active aggregate output labels are unavailable"));
    }
    const Label completed = *read_registers_->aggregate_core_completion_label;
    const Label stopped = *read_registers_->aggregate_core_stopped_label;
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
      return std::unexpected(std::move(label.error()));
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
    if (!read_registers_->aggregate_core_stopped_label.has_value()) {
      return std::unexpected(InternalFailure("active aggregate early-stop label is unavailable"));
    }
    return EmitJump(*read_registers_->aggregate_core_stopped_label);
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
  auto& definitions = grouped_output_once_definitions_;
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
      .lowerer = *this,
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
    if (!read_registers_->negative_limit_register.has_value() ||
        !read_registers_->limit_register.has_value() ||
        !read_registers_->one_register.has_value()) {
      return std::unexpected(InternalFailure("grouped aggregate LIMIT counters are unavailable"));
    }
    auto unlimited = CreateLabel();
    if (!unlimited.has_value()) {
      return std::unexpected(std::move(unlimited.error()));
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                 JumpCondition::kIfTrue, *unlimited);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto decremented = Append(BinaryInstruction{
            .operation = BinaryOperation::kSubtract,
            .left = AssumeValue(read_registers_->limit_register),
            .right = AssumeValue(read_registers_->one_register),
            .output = AssumeValue(read_registers_->limit_register),
        });
        !decremented.has_value()) {
      return decremented;
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->limit_register),
                                 JumpCondition::kIfFalse, targets.stopped);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(*unlimited); !bound.has_value()) {
      return bound;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitGroupedOutputCompletion() {
  if (read_registers_->active_aggregate_output.has_value()) {
    if (!read_registers_->aggregate_core_completion_label.has_value()) {
      return std::unexpected(InternalFailure("active grouped completion label is unavailable"));
    }
    return EmitJump(*read_registers_->aggregate_core_completion_label);
  }
  if (HasOrdering()) {
    return EmitOrdinaryReadCompletion();
  }
  return Append(HaltInstruction{});
}

LoweringResult<void> PlanLowerer::EmitGroupedEarlyStopCompletion(bool source_row_active) {
  if (source_row_active && (read_registers_->active_aggregate_output.has_value() ||
                            bound_select_->query().destination != BoundQueryDestination::kClient)) {
    if (auto closed = EmitCloseReadCursors(read_registers_->cursor, read_registers_->index_cursor);
        !closed.has_value()) {
      return closed;
    }
  }
  if (read_registers_->active_aggregate_output.has_value()) {
    if (!read_registers_->aggregate_core_stopped_label.has_value()) {
      return std::unexpected(InternalFailure("active grouped early-stop label is unavailable"));
    }
    const Label stopped = *read_registers_->aggregate_core_stopped_label;
    return EmitJump(stopped);
  }
  return Append(HaltInstruction{});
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
    return std::unexpected(std::move(project.error()));
  }
  if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->offset_register),
                               JumpCondition::kIfFalse, *project);
      !jumped.has_value()) {
    return jumped;
  }
  if (auto decremented = Append(BinaryInstruction{
          .operation = BinaryOperation::kSubtract,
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

LoweringResult<void> PlanLowerer::InitializeOrderBlock() {
  if (!HasBlockOrdering()) {
    return {};
  }
  auto null = EnsureNullConstant();
  auto zero = EnsureZeroConstant();
  if (!null.has_value()) {
    return std::unexpected(std::move(null.error()));
  }
  if (!zero.has_value()) {
    return std::unexpected(std::move(zero.error()));
  }
  for (std::uint32_t field = 0; field < OrderedPrefix(); ++field) {
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = *null,
            .output = RegisterId{AssumeValue(read_registers_->order_prefix_previous_first).value() +
                                 field},
        });
        !loaded.has_value()) {
      return loaded;
    }
  }
  return Append(LoadConstantInstruction{
      .constant = *zero,
      .output = AssumeValue(read_registers_->order_prefix_present),
  });
}

LoweringResult<void> PlanLowerer::EmitOrderBlockDrain() {
  if (!HasBlockOrdering() || read_registers_->ordering_runtime == OrderingRuntime::kNone) {
    return std::unexpected(InternalFailure("ordered block has no active sorting capability"));
  }
  auto empty = CreateLabel();
  auto row = CreateLabel();
  auto advance = CreateLabel();
  if (!empty.has_value()) {
    return std::unexpected(std::move(empty.error()));
  }
  if (!row.has_value()) {
    return std::unexpected(std::move(row.error()));
  }
  if (!advance.has_value()) {
    return std::unexpected(std::move(advance.error()));
  }
  auto rewound =
      ConvertProgramResult(read_registers_->ordering_runtime == OrderingRuntime::kSorter
                               ? AssumeValue(builder_).EmitRewindSorter(BlockSorter(), *empty)
                               : AssumeValue(builder_).EmitRewindTopN(BlockTopN(), *empty),
                           "unable to rewind ordered block");
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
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
        field.kind == SortOutputFieldKind::kKey ? field.field_index : key_count + field.field_index;
    const RegisterId output{read_registers_->result_block_first.value() +
                            static_cast<std::uint32_t>(column)};
    const Instruction read = read_registers_->ordering_runtime == OrderingRuntime::kSorter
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
    if (auto unbounded = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                    JumpCondition::kIfTrue, *advance);
        !unbounded.has_value()) {
      return unbounded;
    }
    if (auto decremented = Append(BinaryInstruction{
            .operation = BinaryOperation::kSubtract,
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
  auto next = ConvertProgramResult(read_registers_->ordering_runtime == OrderingRuntime::kSorter
                                       ? AssumeValue(builder_).EmitNextSorter(BlockSorter(), *row)
                                       : AssumeValue(builder_).EmitNextTopN(BlockTopN(), *row),
                                   "unable to advance ordered block");
  if (!next.has_value()) {
    return std::unexpected(std::move(next.error()));
  }
  return BindLabel(*empty);
}

LoweringResult<void> PlanLowerer::CloseOrderBlock() {
  return read_registers_->ordering_runtime == OrderingRuntime::kSorter
             ? Append(CloseSorterInstruction{.sorter = BlockSorter()})
             : Append(CloseTopNInstruction{.top_n = BlockTopN()});
}

LoweringResult<void> PlanLowerer::CloseOrderBlockSources() {
  if (sort_ != nullptr) {
    return EmitCloseReadCursors(read_registers_->cursor, read_registers_->index_cursor);
  }
  const StreamingCorePlan& core = active_core_order_ != nullptr
                                      ? streaming_cores_[active_core_order_->layout.core_index]
                                      : streaming_cores_.front();
  return core.join != nullptr ? EmitJoinedSourceClose(core, core.relation)
                              : EmitStreamingClose(core, core.cursor.has_value());
}

LoweringResult<void> PlanLowerer::ResetOrderBlock() {
  if (read_registers_->ordering_runtime == OrderingRuntime::kSorter) {
    return Append(ResetSorterInstruction{.sorter = BlockSorter()});
  }
  const RegisterId bound = AssumeValue(read_registers_->top_n_bound_register);
  if (read_registers_->offset_register.has_value()) {
    if (auto added = Append(BinaryInstruction{
            .operation = BinaryOperation::kAdd,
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
    return std::unexpected(std::move(remaining.error()));
  }
  if (auto unlimited = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                  JumpCondition::kIfTrue, *remaining);
      !unlimited.has_value()) {
    return unlimited;
  }
  if (auto more = EmitJumpIf(AssumeValue(read_registers_->limit_register), JumpCondition::kIfTrue,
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
  if (!HasBlockOrdering() || read_registers_->ordering_runtime == OrderingRuntime::kNone) {
    return std::unexpected(InternalFailure("ordered block candidate has no active capability"));
  }
  const std::uint32_t prefix = OrderedPrefix();
  const RegisterId stored_first{record_first.value() + prefix};
  if (auto encoded = Append(EncodeRecordInstruction{
          .first_value = stored_first,
          .value_count = value_count - prefix,
          .output = AssumeValue(read_registers_->encoded_order_record),
      });
      !encoded.has_value()) {
    return encoded;
  }
  auto install = CreateLabel();
  auto admit = CreateLabel();
  if (!install.has_value()) {
    return std::unexpected(std::move(install.error()));
  }
  if (!admit.has_value()) {
    return std::unexpected(std::move(admit.error()));
  }
  if (auto first = EmitJumpIf(AssumeValue(read_registers_->order_prefix_present),
                              JumpCondition::kIfFalse, *install);
      !first.has_value()) {
    return first;
  }
  if (auto compared = Append(CompareRecordsInstruction{
          .comparison = AssumeValue(read_registers_->order_prefix_comparison),
          .left_first = AssumeValue(read_registers_->order_prefix_previous_first),
          .right_first = record_first,
          .output = AssumeValue(read_registers_->order_prefix_comparison_register),
      });
      !compared.has_value()) {
    return compared;
  }
  if (auto same = EmitJumpIf(AssumeValue(read_registers_->order_prefix_comparison_register),
                             JumpCondition::kIfFalse, *admit);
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
          .first_output = AssumeValue(read_registers_->order_prefix_previous_first),
          .count = prefix,
      });
      !moved.has_value()) {
    return moved;
  }
  auto one = EnsureOneConstant();
  if (!one.has_value()) {
    return std::unexpected(std::move(one.error()));
  }
  if (auto loaded = Append(LoadConstantInstruction{
          .constant = *one,
          .output = AssumeValue(read_registers_->order_prefix_present),
      });
      !loaded.has_value()) {
    return loaded;
  }
  if (auto bound = BindLabel(*admit); !bound.has_value()) {
    return bound;
  }
  if (read_registers_->ordering_runtime == OrderingRuntime::kTopN) {
    const auto key_count = static_cast<std::uint32_t>(RequestedOrderTerms().size()) - prefix;
    auto checked = ConvertProgramResult(
        AssumeValue(builder_).EmitCheckTopN(BlockTopN(), stored_first, key_count, rejected),
        "unable to admit an ordered-block candidate");
    if (!checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
    }
    return Append(InsertEncodedTopNInstruction{
        .top_n = BlockTopN(),
        .record = AssumeValue(read_registers_->encoded_order_record),
    });
  }
  return Append(InsertEncodedSorterInstruction{
      .sorter = BlockSorter(),
      .record = AssumeValue(read_registers_->encoded_order_record),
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
      return std::unexpected(std::move(home.error()));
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
      return std::unexpected(std::move(home.error()));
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
    if (sort_->schedule == OrderEvaluationSchedule::kPayloadThenKeys) {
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

  if (sort_->schedule == OrderEvaluationSchedule::kPayloadThenKeys) {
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
    if (read_registers_->ordering_runtime == OrderingRuntime::kTopN) {
      if (!read_registers_->top_n.has_value()) {
        return std::unexpected(InternalFailure("top-N candidate has no descriptor"));
      }
      auto checked = ConvertProgramResult(
          AssumeValue(builder_).EmitCheckTopN(AssumeValue(read_registers_->top_n), record_first,
                                              key_count, rejected),
          "unable to emit top-N admission");
      if (!checked.has_value()) {
        return std::unexpected(std::move(checked.error()));
      }
    }
    if (auto payload = EmitOrderingPayload(); !payload.has_value()) {
      return payload;
    }
  }

  if (read_registers_->ordering_runtime == OrderingRuntime::kTopN) {
    return Append(InsertTopNInstruction{
        .top_n = AssumeValue(read_registers_->top_n),
        .first_value = record_first,
        .value_count = value_count,
    });
  }
  if (read_registers_->ordering_runtime != OrderingRuntime::kSorter ||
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

LoweringResult<void> PlanLowerer::EmitReadCompletion(std::optional<CursorId> cursor,
                                                     std::optional<CursorId> index_cursor) {
  if ((grouped_aggregate_query_ && read_registers_->active_aggregate_output.has_value()) ||
      bound_select_->query().destination != BoundQueryDestination::kClient) {
    if (auto closed = EmitCloseReadCursors(cursor, index_cursor); !closed.has_value()) {
      return closed;
    }
  }
  if (grouped_aggregate_query_) {
    auto input = MakeGroupedAggregateInput();
    if (!input.has_value()) {
      return std::unexpected(std::move(input.error()));
    }
    return lowering_internal::EmitGroupedAggregateCompletion(*input, *this);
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
      read_registers_->ordering_runtime == OrderingRuntime::kNone) {
    return std::unexpected(InternalFailure("ordered completion has invalid output metadata"));
  }

  auto empty = CreateLabel();
  auto row = CreateLabel();
  auto advance = CreateLabel();
  std::optional<Label> positioned_completion;
  if (!empty.has_value()) {
    return std::unexpected(std::move(empty.error()));
  }
  if (!row.has_value()) {
    return std::unexpected(std::move(row.error()));
  }
  if (!advance.has_value()) {
    return std::unexpected(std::move(advance.error()));
  }
  if (HasLimit()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
    }
    positioned_completion = *label;
  }
  const ProgramResult<InstructionAddress> rewind_result =
      read_registers_->ordering_runtime == OrderingRuntime::kSorter
          ? AssumeValue(builder_).EmitRewindSorter(AssumeValue(read_registers_->sorter), *empty)
          : AssumeValue(builder_).EmitRewindTopN(AssumeValue(read_registers_->top_n), *empty);
  auto rewound = ConvertProgramResult(rewind_result, "unable to emit ordering rewind");
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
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
        output.kind == SortOutputFieldKind::kKey
            ? output.field_index
            : static_cast<std::uint32_t>(RequestedOrderTerms().size()) + output.field_index;
    const Instruction read =
        read_registers_->ordering_runtime == OrderingRuntime::kSorter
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
    if (!read_registers_->negative_limit_register.has_value() ||
        !read_registers_->limit_register.has_value() ||
        !read_registers_->one_register.has_value()) {
      return std::unexpected(InternalFailure("ordered LIMIT drain has no counters"));
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                 JumpCondition::kIfTrue, *advance);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto decremented = Append(BinaryInstruction{
            .operation = BinaryOperation::kSubtract,
            .left = AssumeValue(read_registers_->limit_register),
            .right = AssumeValue(read_registers_->one_register),
            .output = AssumeValue(read_registers_->limit_register),
        });
        !decremented.has_value()) {
      return decremented;
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->limit_register),
                                 JumpCondition::kIfFalse, AssumeValue(positioned_completion));
        !jumped.has_value()) {
      return jumped;
    }
  }
  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  const ProgramResult<InstructionAddress> next_result =
      read_registers_->ordering_runtime == OrderingRuntime::kSorter
          ? AssumeValue(builder_).EmitNextSorter(AssumeValue(read_registers_->sorter), *row)
          : AssumeValue(builder_).EmitNextTopN(AssumeValue(read_registers_->top_n), *row);
  auto next = ConvertProgramResult(next_result, "unable to emit ordering advance");
  if (!next.has_value()) {
    return std::unexpected(std::move(next.error()));
  }
  if (auto bound = BindLabel(*empty); !bound.has_value()) {
    return bound;
  }
  const Instruction close =
      read_registers_->ordering_runtime == OrderingRuntime::kSorter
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
        read_registers_->ordering_runtime == OrderingRuntime::kSorter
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
    auto input = MakeGroupedAggregateInput();
    if (!input.has_value()) {
      return std::unexpected(std::move(input.error()));
    }
    return lowering_internal::EmitGroupedAggregateRow(*input, *this);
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
         (HasLimit() && !read_registers_->limit_initialized);
}

bool PlanLowerer::AppliesLimitToSourceRows() const noexcept {
  return !grouped_aggregate_query_ && HasLimit() && !HasOrdering();
}

}  // namespace modern_sqlite::lowering_detail
