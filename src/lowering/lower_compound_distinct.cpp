#include <charconv>

#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LoweringResult<void> PlanLowerer::EmitNativeOutputRow(RegisterId row, Label skipped,
                                                      Label completion) {
  if (read_registers_->ordered_full_comparison.has_value()) {
    if (!read_registers_->compound_previous_first.has_value() ||
        !read_registers_->compound_has_previous.has_value() ||
        !read_registers_->ordered_comparison_register.has_value()) {
      return std::unexpected(InternalFailure("native duplicate output state is incomplete"));
    }
    auto unique = CreateLabel();
    if (!unique.has_value()) {
      return std::unexpected(unique.error());
    }
    if (auto first =
            EmitJumpIf(*read_registers_->compound_has_previous, JumpCondition::IfFalse, *unique);
        !first.has_value()) {
      return first;
    }
    if (auto compared = Append(CompareRecordsInstruction{
            .comparison = *read_registers_->ordered_full_comparison,
            .left_first = *read_registers_->compound_previous_first,
            .right_first = row,
            .output = *read_registers_->ordered_comparison_register,
        });
        !compared.has_value()) {
      return compared;
    }
    if (auto duplicate = EmitJumpIf(*read_registers_->ordered_comparison_register,
                                    JumpCondition::IfFalse, skipped);
        !duplicate.has_value()) {
      return duplicate;
    }
    if (auto bound = BindLabel(*unique); !bound.has_value()) {
      return bound;
    }
    for (std::size_t field = 0; field < bound_select_->result_columns().size(); ++field) {
      if (auto copied = Append(CopyInstruction{
              .input = RegisterId{row.value() + static_cast<std::uint32_t>(field)},
              .output = RegisterId{read_registers_->compound_previous_first->value() +
                                   static_cast<std::uint32_t>(field)},
          });
          !copied.has_value()) {
        return copied;
      }
    }
    auto one = EnsureOneConstant();
    if (!one.has_value()) {
      return std::unexpected(one.error());
    }
    if (auto remembered = Append(LoadConstantInstruction{
            .constant = *one, .output = *read_registers_->compound_has_previous});
        !remembered.has_value()) {
      return remembered;
    }
  }
  if (auto offset = EmitOffset(skipped); !offset.has_value()) {
    return offset;
  }
  if (auto output = Append(ResultRowInstruction{
          .first = row,
          .count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
      });
      !output.has_value()) {
    return output;
  }
  return EmitDistinctLimitAfterRow(
      DistinctLimitTargets{.advance = skipped, .completion = completion});
}

LoweringResult<void> PlanLowerer::EmitNativeComparisonBranch(SqlComparison condition,
                                                             Label target) {
  if (!read_registers_->ordered_comparison_register.has_value() ||
      !read_registers_->ordered_predicate_register.has_value() ||
      !read_registers_->zero_register.has_value()) {
    return std::unexpected(InternalFailure("native comparison branch has no control registers"));
  }
  auto binary = EnsureBinarySymbol();
  if (!binary.has_value()) {
    return std::unexpected(binary.error());
  }
  if (auto compared = Append(CompareInstruction{
          .comparison = condition,
          .affinity = TypeAffinity::Numeric,
          .collation = *binary,
          .left = *read_registers_->ordered_comparison_register,
          .right = *read_registers_->zero_register,
          .output = *read_registers_->ordered_predicate_register,
      });
      !compared.has_value()) {
    return compared;
  }
  return EmitJumpIf(*read_registers_->ordered_predicate_register, JumpCondition::IfTrue, target);
}

LoweringResult<void> PlanLowerer::EmitNativeDrain(Label loop, CoroutineId coroutine, RegisterId row,
                                                  Label completion) {
  auto advance = CreateLabel();
  if (!advance.has_value()) {
    return std::unexpected(advance.error());
  }
  if (auto bound = BindLabel(loop); !bound.has_value()) {
    return bound;
  }
  if (auto output = EmitNativeOutputRow(row, *advance, completion); !output.has_value()) {
    return output;
  }
  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  auto resumed =
      ConvertProgramResult(AssumeValue(builder_).EmitResumeCoroutine(coroutine, completion, row),
                           "unable to emit native drain resume");
  if (!resumed.has_value()) {
    return std::unexpected(resumed.error());
  }
  return EmitJump(loop);
}

LoweringResult<void> PlanLowerer::EmitNativeEndOnlyMerge(std::size_t index, CoroutineId a,
                                                         std::optional<CoroutineId> b) {
  const auto& producer = native_producers_[index];
  if (!producer.merge.has_value() || !producer.left.has_value() || !producer.right.has_value() ||
      !read_registers_->ordered_left_first.has_value() ||
      !read_registers_->ordered_right_first.has_value()) {
    return std::unexpected(InternalFailure("native end-only merge metadata is incomplete"));
  }
  const auto operation =
      std::get<PhysicalCompoundNode>(read_plan_->node(*producer.merge).payload).operation;
  const bool a_rows = native_producers_[*producer.left].emits_rows;
  const bool b_rows = native_producers_[*producer.right].emits_rows;
  const bool outputs_b =
      operation == CompoundOperator::UnionAll || operation == CompoundOperator::Union;
  const RegisterId row_a = *read_registers_->ordered_left_first;
  const RegisterId row_b = *read_registers_->ordered_right_first;
  auto a_eof = CreateLabel();
  auto done = CreateLabel();
  if (!a_eof.has_value()) {
    return std::unexpected(a_eof.error());
  }
  if (!done.has_value()) {
    return std::unexpected(done.error());
  }
  std::optional<Label> drain_a;
  std::optional<Label> drain_b;
  if (a_rows && operation != CompoundOperator::Intersect) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    drain_a = *label;
  }
  if (b_rows && outputs_b) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    drain_b = *label;
  }
  const auto resume = [&](CoroutineId coroutine, Label exhausted,
                          RegisterId row) -> LoweringResult<void> {
    auto resumed =
        ConvertProgramResult(AssumeValue(builder_).EmitResumeCoroutine(coroutine, exhausted, row),
                             "unable to emit native end-only producer resume");
    if (!resumed.has_value()) {
      return std::unexpected(resumed.error());
    }
    return {};
  };
  if (auto initialized = Append(InitCoroutineInstruction{.coroutine = a});
      !initialized.has_value()) {
    return initialized;
  }
  if (auto first = resume(a, *a_eof, row_a); !first.has_value()) {
    return first;
  }
  if (a_rows) {
    if (!b.has_value()) {
      return std::unexpected(InternalFailure("entered native right producer was not declared"));
    }
    auto b_eof = CreateLabel();
    if (!b_eof.has_value()) {
      return std::unexpected(b_eof.error());
    }
    if (auto initialized = Append(InitCoroutineInstruction{.coroutine = *b});
        !initialized.has_value()) {
      return initialized;
    }
    if (auto second = resume(*b, *b_eof, row_b); !second.has_value()) {
      return second;
    }
    if (auto bound = BindLabel(*b_eof); !bound.has_value()) {
      return bound;
    }
    if (auto next = EmitJump(drain_a.value_or(*done)); !next.has_value()) {
      return next;
    }
  }
  if (auto bound = BindLabel(*a_eof); !bound.has_value()) {
    return bound;
  }
  if (outputs_b) {
    if (!b.has_value()) {
      return std::unexpected(InternalFailure("native right drain was not declared"));
    }
    if (auto initialized = Append(InitCoroutineInstruction{.coroutine = *b});
        !initialized.has_value()) {
      return initialized;
    }
    if (auto second = resume(*b, *done, row_b); !second.has_value()) {
      return second;
    }
    if (drain_b.has_value()) {
      if (auto next = EmitJump(*drain_b); !next.has_value()) {
        return next;
      }
    }
  } else if (auto next = EmitJump(*done); !next.has_value()) {
    return next;
  }
  if (drain_a.has_value()) {
    if (auto drained = EmitNativeDrain(*drain_a, a, row_a, *done); !drained.has_value()) {
      return drained;
    }
  }
  if (drain_b.has_value()) {
    if (!b.has_value()) {
      return std::unexpected(InternalFailure("native right drain was not declared"));
    }
    if (auto drained = EmitNativeDrain(*drain_b, *b, row_b, *done); !drained.has_value()) {
      return drained;
    }
  }
  if (auto bound = BindLabel(*done); !bound.has_value()) {
    return bound;
  }
  if (auto cancelled = Append(CancelCoroutineInstruction{.coroutine = a}); !cancelled.has_value()) {
    return cancelled;
  }
  return b.has_value() ? Append(CancelCoroutineInstruction{.coroutine = *b})
                       : LoweringResult<void>{};
}

LoweringResult<void> PlanLowerer::EmitNativeMergeInitialization(std::size_t index) {
  const NativeProducer& producer = native_producers_[index];
  if (!producer.left.has_value()) {
    return std::unexpected(InternalFailure("native merge initialization has no left producer"));
  }
  if (!HasLimit()) {
    if (auto controls = EmitReadConstantInitialization(); !controls.has_value()) {
      return controls;
    }
  }
  if (read_registers_->compound_has_previous.has_value()) {
    if (!read_registers_->compound_previous_first.has_value()) {
      return std::unexpected(InternalFailure("native duplicate comparison has no previous row"));
    }
    auto zero = EnsureZeroConstant();
    auto null = EnsureNullConstant();
    if (!zero.has_value()) {
      return std::unexpected(zero.error());
    }
    if (!null.has_value()) {
      return std::unexpected(null.error());
    }
    for (std::size_t field = 0; field < bound_select_->result_columns().size(); ++field) {
      if (auto initialized = Append(LoadConstantInstruction{
              .constant = *null,
              .output = RegisterId{read_registers_->compound_previous_first->value() +
                                   static_cast<std::uint32_t>(field)}});
          !initialized.has_value()) {
        return initialized;
      }
    }
    if (auto initialized = Append(LoadConstantInstruction{
            .constant = *zero, .output = *read_registers_->compound_has_previous});
        !initialized.has_value()) {
      return initialized;
    }
  }
  if (native_producers_[*producer.left].has_input_limit) {
    if (auto bound = EmitNativeInputBound(); !bound.has_value()) {
      return bound;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitNativeMerge(std::size_t index) {
  const NativeProducer& producer = native_producers_[index];
  if (!producer.merge.has_value() || !producer.left.has_value() || !producer.right.has_value() ||
      !read_registers_->ordered_left_first.has_value() ||
      !read_registers_->ordered_right_first.has_value() ||
      !read_registers_->ordered_comparison.has_value() ||
      !read_registers_->ordered_comparison_register.has_value()) {
    return std::unexpected(InternalFailure("native merge has incomplete producer state"));
  }
  const auto& node = std::get<PhysicalCompoundNode>(read_plan_->node(*producer.merge).payload);
  const auto& left = NativeRegisters(*producer.left);
  const auto& right = NativeRegisters(*producer.right);
  if (!left.row_destination.has_value() || !left.row_destination->coroutine.has_value()) {
    return std::unexpected(InternalFailure("native merge has no declared left coroutine"));
  }
  const CoroutineId a = *left.row_destination->coroutine;
  const auto right_coroutine =
      right.row_destination.has_value() ? right.row_destination->coroutine : std::nullopt;
  if (auto initialized = EmitNativeMergeInitialization(index); !initialized.has_value()) {
    return initialized;
  }
  if (!native_producers_[*producer.left].emits_rows ||
      !native_producers_[*producer.right].emits_rows) {
    return EmitNativeEndOnlyMerge(index, a, right_coroutine);
  }
  if (!right_coroutine.has_value()) {
    return std::unexpected(InternalFailure("native merge has no declared right coroutine"));
  }
  const CoroutineId b = *right_coroutine;
  const RegisterId row_a = *read_registers_->ordered_left_first;
  const RegisterId row_b = *read_registers_->ordered_right_first;
  const bool outputs_b =
      node.operation == CompoundOperator::UnionAll || node.operation == CompoundOperator::Union;
  const bool drains_a = node.operation != CompoundOperator::Intersect;
  auto compare = CreateLabel();
  auto output_a = CreateLabel();
  auto next_a = CreateLabel();
  auto next_b = CreateLabel();
  auto eof_a_no_b = CreateLabel();
  auto eof_a = CreateLabel();
  auto eof_b = CreateLabel();
  auto done = CreateLabel();
  if (!compare.has_value()) {
    return std::unexpected(compare.error());
  }
  if (!output_a.has_value()) {
    return std::unexpected(output_a.error());
  }
  if (!next_a.has_value()) {
    return std::unexpected(next_a.error());
  }
  if (!next_b.has_value()) {
    return std::unexpected(next_b.error());
  }
  if (!eof_a_no_b.has_value()) {
    return std::unexpected(eof_a_no_b.error());
  }
  if (!eof_a.has_value()) {
    return std::unexpected(eof_a.error());
  }
  if (!eof_b.has_value()) {
    return std::unexpected(eof_b.error());
  }
  if (!done.has_value()) {
    return std::unexpected(done.error());
  }
  std::optional<Label> output_b;
  std::optional<Label> drain_a;
  std::optional<Label> drain_b;
  if (outputs_b) {
    auto output = CreateLabel();
    auto drain = CreateLabel();
    if (!output.has_value()) {
      return std::unexpected(output.error());
    }
    if (!drain.has_value()) {
      return std::unexpected(drain.error());
    }
    output_b = *output;
    drain_b = *drain;
  }
  if (drains_a) {
    auto drain = CreateLabel();
    if (!drain.has_value()) {
      return std::unexpected(drain.error());
    }
    drain_a = *drain;
  }
  const auto resume = [&](CoroutineId coroutine, Label exhausted,
                          RegisterId destination) -> LoweringResult<void> {
    auto emitted = ConvertProgramResult(
        AssumeValue(builder_).EmitResumeCoroutine(coroutine, exhausted, destination),
        "unable to emit native producer resume");
    if (!emitted.has_value()) {
      return std::unexpected(emitted.error());
    }
    return {};
  };
  if (auto initialized = Append(InitCoroutineInstruction{.coroutine = a});
      !initialized.has_value()) {
    return initialized;
  }
  if (auto row = resume(a, *eof_a_no_b, row_a); !row.has_value()) {
    return row;
  }
  if (auto initialized = Append(InitCoroutineInstruction{.coroutine = b});
      !initialized.has_value()) {
    return initialized;
  }
  if (auto row = resume(b, *eof_b, row_b); !row.has_value()) {
    return row;
  }
  if (auto bound = BindLabel(*compare); !bound.has_value()) {
    return bound;
  }
  if (auto compared = Append(CompareRecordsInstruction{
          .comparison = *read_registers_->ordered_comparison,
          .left_first = row_a,
          .right_first = row_b,
          .output = *read_registers_->ordered_comparison_register,
      });
      !compared.has_value()) {
    return compared;
  }
  const Label equal =
      node.operation == CompoundOperator::Union || node.operation == CompoundOperator::Except
          ? *next_a
          : *output_a;
  if (auto jumped =
          EmitJumpIf(*read_registers_->ordered_comparison_register, JumpCondition::IfFalse, equal);
      !jumped.has_value()) {
    return jumped;
  }
  if (auto less = EmitNativeComparisonBranch(
          SqlComparison::Less, node.operation == CompoundOperator::Intersect ? *next_a : *output_a);
      !less.has_value()) {
    return less;
  }
  if (auto greater = EmitJump(output_b.value_or(*next_b)); !greater.has_value()) {
    return greater;
  }
  if (auto bound = BindLabel(*output_a); !bound.has_value()) {
    return bound;
  }
  if (auto output = EmitNativeOutputRow(row_a, *next_a, *done); !output.has_value()) {
    return output;
  }
  if (auto advanced = EmitJump(*next_a); !advanced.has_value()) {
    return advanced;
  }
  if (output_b.has_value()) {
    if (auto bound = BindLabel(*output_b); !bound.has_value()) {
      return bound;
    }
    if (auto output = EmitNativeOutputRow(row_b, *next_b, *done); !output.has_value()) {
      return output;
    }
    if (auto advanced = EmitJump(*next_b); !advanced.has_value()) {
      return advanced;
    }
  }
  if (auto bound = BindLabel(*next_a); !bound.has_value()) {
    return bound;
  }
  if (auto row = resume(a, *eof_a, row_a); !row.has_value()) {
    return row;
  }
  if (auto jumped = EmitJump(*compare); !jumped.has_value()) {
    return jumped;
  }
  if (auto bound = BindLabel(*next_b); !bound.has_value()) {
    return bound;
  }
  if (auto row = resume(b, *eof_b, row_b); !row.has_value()) {
    return row;
  }
  if (auto jumped = EmitJump(*compare); !jumped.has_value()) {
    return jumped;
  }
  if (auto bound = BindLabel(*eof_a_no_b); !bound.has_value()) {
    return bound;
  }
  if (outputs_b) {
    if (auto initialized = Append(InitCoroutineInstruction{.coroutine = b});
        !initialized.has_value()) {
      return initialized;
    }
    if (auto row = resume(b, *done, row_b); !row.has_value()) {
      return row;
    }
    if (auto jumped = EmitJump(*drain_b); !jumped.has_value()) {
      return jumped;
    }
  } else if (auto jumped = EmitJump(*done); !jumped.has_value()) {
    return jumped;
  }
  if (auto bound = BindLabel(*eof_a); !bound.has_value()) {
    return bound;
  }
  if (auto jumped = EmitJump(drain_b.value_or(*done)); !jumped.has_value()) {
    return jumped;
  }
  if (auto bound = BindLabel(*eof_b); !bound.has_value()) {
    return bound;
  }
  if (auto jumped = EmitJump(drain_a.value_or(*done)); !jumped.has_value()) {
    return jumped;
  }
  if (drain_a.has_value()) {
    if (auto emitted = EmitNativeDrain(*drain_a, a, row_a, *done); !emitted.has_value()) {
      return emitted;
    }
  }
  if (drain_b.has_value()) {
    if (auto emitted = EmitNativeDrain(*drain_b, b, row_b, *done); !emitted.has_value()) {
      return emitted;
    }
  }
  if (auto bound = BindLabel(*done); !bound.has_value()) {
    return bound;
  }
  if (auto cancelled = Append(CancelCoroutineInstruction{.coroutine = a}); !cancelled.has_value()) {
    return cancelled;
  }
  return Append(CancelCoroutineInstruction{.coroutine = b});
}

LoweringResult<void> PlanLowerer::EmitNativeProducerBody(std::size_t index) {
  ReadRegisterLayout* previous = read_registers_;
  const PhysicalCoreOrderPlan* previous_order = active_core_order_;
  read_registers_ = &NativeRegisters(index);
  active_core_order_ = nullptr;
  ClearStreamingAggregateContext();
  std::vector<ReadEmissionBinding> restore;
  const auto emitted = [&]() -> LoweringResult<void> {
    const ReadEmissionBinding* binding = lexical_parent_.has_value() ? &*lexical_parent_ : nullptr;
    while (binding != nullptr) {
      PlanLowerer& frame = *binding->frame;
      restore.push_back(frame.CurrentReadEmissionBinding());
      if (auto applied = frame.ApplyReadEmissionBinding(*binding); !applied.has_value()) {
        return applied;
      }
      binding = frame.lexical_parent_.has_value() ? &*frame.lexical_parent_ : nullptr;
    }
    const NativeProducer& producer = native_producers_[index];
    if (!producer.merge.has_value() && producer.source_count == 1U) {
      active_core_order_ = &read_plan_->core_order_plan(producer.source_begin);
      SetStreamingCoreContext(streaming_cores_[producer.source_begin]);
      if (!read_registers_->row_destination.has_value() ||
          !read_registers_->row_destination->final_completion.has_value()) {
        return std::unexpected(InternalFailure("native source has no closed completion target"));
      }
      if (!HasOrdering() || active_core_order_->strategy != PhysicalSortStrategy::RuntimeLimit) {
        if (auto limit =
                EmitLimitInitialization(read_registers_->row_destination->final_completion);
            !limit.has_value()) {
          return limit;
        }
      }
      return EmitPlan();
    }
    auto completed = CreateLabel();
    if (!completed.has_value()) {
      return std::unexpected(completed.error());
    }
    if (auto initialized = EmitLimitInitialization(*completed); !initialized.has_value()) {
      return initialized;
    }
    if (producer.merge.has_value()) {
      if (auto merged = EmitNativeMerge(index); !merged.has_value()) {
        return merged;
      }
      if (producer.source_count != 0U && HasLimit()) {
        if (read_registers_->negative_limit_register.has_value()) {
          auto remaining = CreateLabel();
          if (!remaining.has_value()) {
            return std::unexpected(remaining.error());
          }
          if (auto unlimited = EmitJumpIf(*read_registers_->negative_limit_register,
                                          JumpCondition::IfTrue, *remaining);
              !unlimited.has_value()) {
            return unlimited;
          }
          if (auto exhausted =
                  EmitJumpIf(*read_registers_->limit_register, JumpCondition::IfFalse, *completed);
              !exhausted.has_value()) {
            return exhausted;
          }
          if (auto bound = BindLabel(*remaining); !bound.has_value()) {
            return bound;
          }
        } else if (auto exhausted = EmitJumpIf(*read_registers_->limit_register,
                                               JumpCondition::IfFalse, *completed);
                   !exhausted.has_value()) {
          return exhausted;
        }
      }
    }
    for (std::size_t source = producer.source_begin;
         source < producer.source_begin + producer.source_count; ++source) {
      if (!read_plan_->core_order_plan(source).terms.empty()) {
        return std::unexpected(
            InternalFailure("native concatenated source unexpectedly requires ordering"));
      }
      SetStreamingCoreContext(streaming_cores_[source]);
      if (auto rows = EmitStreamingCore(streaming_cores_[source], *completed); !rows.has_value()) {
        return rows;
      }
    }
    if (auto bound = BindLabel(*completed); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }();
  read_registers_ = previous;
  active_core_order_ = previous_order;
  ClearStreamingAggregateContext();
  for (const auto& binding : restore | std::views::reverse) {
    if (auto restored = binding.frame->ApplyReadEmissionBinding(binding); !restored.has_value()) {
      return restored;
    }
  }
  return emitted;
}

LoweringResult<void> PlanLowerer::EmitNativeCoroutineBodies() {
  for (std::size_t index = 1; index < native_producers_.size(); ++index) {
    const NativeProducer& producer = native_producers_[index];
    if (!producer.entry.has_value()) {
      continue;
    }
    const auto& destination = NativeRegisters(index).row_destination;
    if (!destination.has_value() || !destination->coroutine.has_value() ||
        !destination->final_completion.has_value()) {
      return std::unexpected(InternalFailure("native coroutine body lost its destination"));
    }
    const RestoreConstantFactoring restore_factoring{
        .mode = statement_.constant_factoring,
        .previous = std::exchange(statement_.constant_factoring, producer.factoring),
    };
    if (auto entered = BeginPrivateExpressionScope(*destination->coroutine); !entered.has_value()) {
      return entered;
    }
    const RestoreExpressionRegisterOwner restore{statement_};
    if (auto entry = BindLabel(*producer.entry); !entry.has_value()) {
      return entry;
    }
    if (auto body = EmitNativeProducerBody(index); !body.has_value()) {
      return body;
    }
    if (auto last = BindLabel(*destination->final_completion); !last.has_value()) {
      return last;
    }
    if (auto ended = Append(EndCoroutineInstruction{.coroutine = *destination->coroutine});
        !ended.has_value()) {
      return ended;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitNativeWrapperInput() {
  if (wrapper_order_layout_ == nullptr || read_registers_->row_destination.has_value() ||
      !read_registers_->sorter_record_first.has_value()) {
    return std::unexpected(InternalFailure("native outer ordering has invalid row destination"));
  }
  auto completed = CreateLabel();
  if (!completed.has_value()) {
    return std::unexpected(completed.error());
  }
  read_registers_->row_destination = SelectOutputContext{
      .sink =
          OrderedOutputSink{
              .layout = wrapper_order_layout_,
              .sorter = read_registers_->ordering_runtime == OrderingRuntime::Sorter
                            ? read_registers_->sorter
                            : std::nullopt,
              .top_n = read_registers_->ordering_runtime == OrderingRuntime::TopN
                           ? read_registers_->top_n
                           : std::nullopt,
              .record_first = *read_registers_->sorter_record_first,
          },
      .final_completion = *completed,
  };
  auto input = EmitNativeProducerBody(0);
  read_registers_->row_destination.reset();
  if (!input.has_value()) {
    return input;
  }
  if (auto bound = BindLabel(*completed); !bound.has_value()) {
    return bound;
  }
  return EmitOrdinaryReadCompletion();
}

LoweringResult<void> PlanLowerer::EmitNativeCompoundPlan() {
  if (!native_compound_root_.has_value() || native_producers_.empty()) {
    return std::unexpected(InternalFailure("native compound plan has no producer scopes"));
  }
  if (wrapper_order_layout_ != nullptr) {
    return EmitPlan();
  }
  const NativeProducer& root = native_producers_[0];
  const bool single_root_source = !root.merge.has_value() && root.source_count == 1U;
  std::optional<Label> completion;
  if (single_root_source) {
    auto last = CreateLabel();
    if (!last.has_value()) {
      return std::unexpected(last.error());
    }
    completion = *last;
    read_registers_->row_destination = SelectOutputContext{.final_completion = completion};
  }
  auto body = EmitNativeProducerBody(0);
  if (single_root_source) {
    read_registers_->row_destination.reset();
  }
  if (!body.has_value()) {
    return body;
  }
  if (completion.has_value()) {
    if (auto bound = BindLabel(*completion); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

bool PlanLowerer::OrderedLayoutUsesInputFields(
    const LogicalCoreOrderLayout& layout) const noexcept {
  const auto uses_input = [](const LogicalOrderValue& value) {
    return value.kind == LogicalOrderValueKind::InputField;
  };
  return std::ranges::any_of(layout.key_values, uses_input) ||
         std::ranges::any_of(layout.payload_values, uses_input);
}

LoweringResult<void> PlanLowerer::EmitOrderedLayoutValue(const LogicalOrderValue& value,
                                                         RegisterId destination) {
  if (value.kind == LogicalOrderValueKind::InputField) {
    if (value.expression.has_value() ||
        value.field_index >= bound_select_->result_columns().size()) {
      return std::unexpected(InternalFailure("ordered compound input field is invalid"));
    }
    return Append(CopyInstruction{
        .input = RegisterId{read_registers_->result_block_first.value() + value.field_index},
        .output = destination,
    });
  }
  if (!value.expression.has_value() || value.field_index != 0U) {
    return std::unexpected(InternalFailure("ordered compound expression value is invalid"));
  }
  const BoundExpressionId expression = *value.expression;
  auto home = EmitExpressionAtHome(expression);
  if (!home.has_value()) {
    return std::unexpected(home.error());
  }
  return Append(CopyInstruction{
      .input = *home,
      .output = destination,
  });
}

LoweringResult<void> PlanLowerer::EmitOrderedCandidate(const LogicalCoreOrderLayout& layout,
                                                       std::optional<SorterId> sorter,
                                                       std::optional<TopNId> top_n,
                                                       RegisterId record_first, Label rejected) {
  if (sorter.has_value() == top_n.has_value()) {
    return std::unexpected(InternalFailure("ordered compound candidate capability is invalid"));
  }
  const auto key_count = static_cast<std::uint32_t>(layout.key_values.size());
  const auto emit_payload = [&]() -> LoweringResult<void> {
    for (std::size_t index = 0; index < layout.payload_values.size(); ++index) {
      if (auto emitted = EmitOrderedLayoutValue(
              layout.payload_values[index],
              RegisterId{record_first.value() + key_count + static_cast<std::uint32_t>(index)});
          !emitted.has_value()) {
        return emitted;
      }
    }
    return {};
  };
  const auto emit_keys = [&]() -> LoweringResult<void> {
    for (std::size_t index = 0; index < layout.key_values.size(); ++index) {
      if (auto emitted = EmitOrderedLayoutValue(
              layout.key_values[index],
              RegisterId{record_first.value() + static_cast<std::uint32_t>(index)});
          !emitted.has_value()) {
        return emitted;
      }
    }
    return {};
  };
  if (HasBlockOrdering()) {
    if (layout.schedule == OrderEvaluationSchedule::PayloadThenKeys) {
      if (auto payload = emit_payload(); !payload.has_value()) {
        return payload;
      }
      if (auto keys = emit_keys(); !keys.has_value()) {
        return keys;
      }
    } else {
      if (auto keys = emit_keys(); !keys.has_value()) {
        return keys;
      }
      if (auto payload = emit_payload(); !payload.has_value()) {
        return payload;
      }
    }
    return EmitOrderBlockCandidate(
        record_first,
        static_cast<std::uint32_t>(layout.key_values.size() + layout.payload_values.size()),
        rejected);
  }
  if (layout.schedule == OrderEvaluationSchedule::PayloadThenKeys) {
    if (auto payload = emit_payload(); !payload.has_value()) {
      return payload;
    }
    if (auto keys = emit_keys(); !keys.has_value()) {
      return keys;
    }
    if (top_n.has_value()) {
      auto checked = ConvertProgramResult(
          AssumeValue(builder_).EmitCheckTopN(*top_n, record_first, key_count, rejected),
          "unable to emit ordered compound top-N admission");
      if (!checked.has_value()) {
        return std::unexpected(checked.error());
      }
    }
  } else {
    if (auto keys = emit_keys(); !keys.has_value()) {
      return keys;
    }
    if (top_n.has_value()) {
      auto checked = ConvertProgramResult(
          AssumeValue(builder_).EmitCheckTopN(*top_n, record_first, key_count, rejected),
          "unable to emit ordered compound top-N admission");
      if (!checked.has_value()) {
        return std::unexpected(checked.error());
      }
    }
    if (auto payload = emit_payload(); !payload.has_value()) {
      return payload;
    }
  }
  const auto value_count =
      static_cast<std::uint32_t>(layout.key_values.size() + layout.payload_values.size());
  if (sorter.has_value()) {
    return Append(InsertSorterInstruction{
        .sorter = *sorter,
        .first_value = record_first,
        .value_count = value_count,
    });
  }
  return Append(InsertTopNInstruction{
      .top_n = *top_n,
      .first_value = record_first,
      .value_count = value_count,
  });
}

LoweringResult<void> PlanLowerer::EmitOrderedSelectCore(const StreamingCorePlan& core,
                                                        const BoundSelectCore& select,
                                                        const LogicalCoreOrderLayout& layout,
                                                        std::optional<SorterId> sorter,
                                                        std::optional<TopNId> top_n,
                                                        RegisterId record_first) {
  if (core.join != nullptr) {
    return EmitJoinedCore(core, select,
                          SelectOutputContext{
                              .sink =
                                  OrderedOutputSink{
                                      .layout = &layout,
                                      .sorter = sorter,
                                      .top_n = top_n,
                                      .record_first = record_first,
                                  },
                              .core = &core,
                          });
  }
  SetStreamingCoreContext(core);
  auto skipped = CreateLabel();
  if (!skipped.has_value()) {
    return std::unexpected(skipped.error());
  }
  if (auto guards = EmitStreamingGuards(core, *skipped); !guards.has_value()) {
    return guards;
  }
  if (core.empty != nullptr) {
    return BindLabel(*skipped);
  }
  if (core.relation.has_value()) {
    if (auto opened = Append(OpenRelationInstruction{.relation = *core.relation});
        !opened.has_value()) {
      return opened;
    }
  }
  const bool complete_row = OrderedLayoutUsesInputFields(layout);
  if (IsCursorAccess()) {
    if (!core.cursor.has_value()) {
      return std::unexpected(InternalFailure("ordered compound cursor core has no cursor"));
    }
    auto done = CreateLabel();
    auto closed = CreateLabel();
    std::optional<Label> positioned_done;
    if (!done.has_value()) {
      return std::unexpected(done.error());
    }
    if (!closed.has_value()) {
      return std::unexpected(closed.error());
    }
    if ((core.rowid_lookup != nullptr && !core.rowid_lookup->in_source.has_value()) ||
        (core.rowid_range != nullptr && RowIdRangeHasEnd(*core.rowid_range))) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(label.error());
      }
      positioned_done = *label;
    }
    const auto consume = [&](Label advance) -> LoweringResult<void> {
      if (auto filters = EmitStreamingFilters(core, advance); !filters.has_value()) {
        return filters;
      }
      if (complete_row) {
        if (auto projected = EmitStreamingProjection(select, SelectOutputMode::Ordered);
            !projected.has_value()) {
          return projected;
        }
        if (auto membership = EmitStreamingMembership(core, advance); !membership.has_value()) {
          return membership;
        }
      }
      return EmitOrderedCandidate(layout, sorter, top_n, record_first, advance);
    };
    if (auto rows = EmitStreamingCursorRows(core, *done, positioned_done, std::nullopt, consume);
        !rows.has_value()) {
      return rows;
    }
    if (auto bound = BindLabel(*done); !bound.has_value()) {
      return bound;
    }
    if (auto close = EmitStreamingCursorClose(core); !close.has_value()) {
      return close;
    }
    if (auto jumped = EmitJump(*closed); !jumped.has_value()) {
      return jumped;
    }
    if (positioned_done.has_value()) {
      if (auto bound = BindLabel(*positioned_done); !bound.has_value()) {
        return bound;
      }
      if (auto close = EmitStreamingCursorClose(core); !close.has_value()) {
        return close;
      }
      if (auto jumped = EmitJump(*closed); !jumped.has_value()) {
        return jumped;
      }
    }
    if (auto bound = BindLabel(*closed); !bound.has_value()) {
      return bound;
    }
  } else {
    if (auto filters = EmitStreamingFilters(core, *skipped); !filters.has_value()) {
      return filters;
    }
    if (complete_row) {
      if (auto projected = EmitStreamingProjection(select, SelectOutputMode::Ordered);
          !projected.has_value()) {
        return projected;
      }
      if (auto membership = EmitStreamingMembership(core, *skipped); !membership.has_value()) {
        return membership;
      }
    }
    if (auto candidate = EmitOrderedCandidate(layout, sorter, top_n, record_first, *skipped);
        !candidate.has_value()) {
      return candidate;
    }
  }
  if (core.relation.has_value()) {
    if (auto closed = Append(CloseRelationInstruction{.relation = *core.relation});
        !closed.has_value()) {
      return closed;
    }
  }
  return BindLabel(*skipped);
}

LoweringResult<void> PlanLowerer::EmitOrderedValuesCore(const BoundValuesCore& values,
                                                        const LogicalCoreOrderLayout& layout,
                                                        std::optional<SorterId> sorter,
                                                        std::optional<TopNId> top_n,
                                                        RegisterId record_first) {
  return VisitValuesRows(
      values,
      [&](const std::vector<BoundExpressionId>& row,
          BoundValuesEvaluationSchedule schedule) -> LoweringResult<void> {
        auto rejected = CreateLabel();
        if (!rejected.has_value()) {
          return std::unexpected(rejected.error());
        }
        for (std::size_t index = 0; index < row.size(); ++index) {
          if (auto emitted =
                  EmitValuesExpression(row[index],
                                       RegisterId{read_registers_->result_block_first.value() +
                                                  static_cast<std::uint32_t>(index)},
                                       schedule, SelectOutputMode::Ordered);
              !emitted.has_value()) {
            return emitted;
          }
        }
        if (auto candidate = EmitOrderedCandidate(layout, sorter, top_n, record_first, *rejected);
            !candidate.has_value()) {
          return candidate;
        }
        return BindLabel(*rejected);
      });
}

LoweringResult<void> PlanLowerer::EmitOrderedCoreRows(const StreamingCorePlan& core,
                                                      std::optional<SorterId> sorter,
                                                      std::optional<TopNId> top_n) {
  const auto record_first = read_registers_->sorter_record_first;
  if (active_core_order_ == nullptr || !record_first.has_value() ||
      core.core_index >= read_plan_->core_order_plans().size()) {
    return std::unexpected(InternalFailure("ordered compound core resources are incomplete"));
  }
  const LogicalCoreOrderLayout& layout = read_plan_->core_order_plans()[core.core_index].layout;
  if (core.aggregate != nullptr) {
    return EmitAggregateCore(core, SelectOutputContext{
                                       .sink =
                                           OrderedOutputSink{
                                               .layout = &layout,
                                               .sorter = sorter,
                                               .top_n = top_n,
                                               .record_first = *record_first,
                                           },
                                       .core = &core,
                                   });
  }
  if (const auto* values = std::get_if<BoundValuesCore>(core.bound); values != nullptr) {
    if (auto emitted = EmitOrderedValuesCore(*values, layout, sorter, top_n, *record_first);
        !emitted.has_value()) {
      return emitted;
    }
  } else {
    const auto& select = std::get<BoundSelectCore>(*core.bound);
    if (auto emitted = EmitOrderedSelectCore(core, select, layout, sorter, top_n, *record_first);
        !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitDistinctProjection() {
  if (projection_ == nullptr) {
    return std::unexpected(InternalFailure("DISTINCT projection is unavailable"));
  }
  const LogicalNode& logical_projection = logical_plan_->node(projection_->logical_projection);
  const auto* projection = std::get_if<LogicalProjectionNode>(&logical_projection.payload);
  if (projection == nullptr || projection->core_index != 0U ||
      projection->expressions.size() != bound_select_->result_columns().size()) {
    return std::unexpected(InternalFailure("DISTINCT projection shape is invalid"));
  }
  for (std::size_t index = 0; index < projection->expressions.size(); ++index) {
    if (auto emitted = EmitExpression(projection->expressions[index],
                                      RegisterId{read_registers_->result_block_first.value() +
                                                 static_cast<std::uint32_t>(index)});
        !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitDistinctMembership(Label duplicate) {
  if (distinct_ != nullptr && distinct_->strategy == PhysicalDistinctStrategy::OrderedStream) {
    if (!read_registers_->distinct_comparison.has_value() ||
        !read_registers_->distinct_stream_registers.has_value()) {
      return std::unexpected(InternalFailure("DISTINCT ordered stream state is incomplete"));
    }
    const StreamingDistinctRegisters& stream_regs = *read_registers_->distinct_stream_registers;
    auto unique = CreateLabel();
    if (!unique.has_value()) {
      return std::unexpected(unique.error());
    }
    if (auto first = EmitJumpIf(stream_regs.has_previous, JumpCondition::IfFalse, *unique);
        !first.has_value()) {
      return first;
    }
    if (auto compared = Append(CompareRecordsInstruction{
            .comparison = *read_registers_->distinct_comparison,
            .left_first = stream_regs.previous_first,
            .right_first = read_registers_->result_block_first,
            .output = stream_regs.comparison,
        });
        !compared.has_value()) {
      return compared;
    }
    if (auto dup = EmitJumpIf(stream_regs.comparison, JumpCondition::IfFalse, duplicate);
        !dup.has_value()) {
      return dup;
    }
    if (auto bound = BindLabel(*unique); !bound.has_value()) {
      return bound;
    }
    for (std::size_t field = 0; field < bound_select_->result_columns().size(); ++field) {
      if (auto copied = Append(CopyInstruction{
              .input = RegisterId{read_registers_->result_block_first.value() +
                                  static_cast<std::uint32_t>(field)},
              .output = RegisterId{stream_regs.previous_first.value() +
                                   static_cast<std::uint32_t>(field)},
          });
          !copied.has_value()) {
        return copied;
      }
    }
    auto one = EnsureOneConstant();
    if (!one.has_value()) {
      return std::unexpected(one.error());
    }
    return Append(LoadConstantInstruction{
        .constant = *one,
        .output = stream_regs.has_previous,
    });
  }
  if (!read_registers_->distinct_relation.has_value()) {
    return std::unexpected(InternalFailure("DISTINCT relation descriptor is unavailable"));
  }
  auto inserted = ConvertProgramResult(
      AssumeValue(builder_).EmitInsertRelation(
          *read_registers_->distinct_relation, read_registers_->result_block_first,
          static_cast<std::uint32_t>(bound_select_->result_columns().size()),
          RelationInsertMode::KeepExisting, duplicate),
      "unable to emit DISTINCT membership insertion");
  if (!inserted.has_value()) {
    return std::unexpected(inserted.error());
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitDistinctOrderedCandidate() {
  if (advanced_order_ == nullptr || !read_registers_->sorter.has_value() ||
      !read_registers_->sorter_record_first.has_value() ||
      read_plan_->core_order_plans().size() != 1U) {
    return std::unexpected(InternalFailure("DISTINCT ordered candidate is incomplete"));
  }
  const LogicalCoreOrderLayout& layout = read_plan_->core_order_plans()[0].layout;
  if (layout.schedule != OrderEvaluationSchedule::PayloadThenKeys ||
      layout.key_values.size() != advanced_order_->terms.size()) {
    return std::unexpected(InternalFailure("DISTINCT order schedule is invalid"));
  }
  const RegisterId first = AssumeValue(read_registers_->sorter_record_first);
  const SorterId sorter = AssumeValue(read_registers_->sorter);
  const auto key_count = static_cast<std::uint32_t>(layout.key_values.size());
  for (std::size_t index = 0; index < layout.payload_values.size(); ++index) {
    if (auto emitted = EmitOrderedLayoutValue(
            layout.payload_values[index],
            RegisterId{first.value() + key_count + static_cast<std::uint32_t>(index)});
        !emitted.has_value()) {
      return emitted;
    }
  }
  for (std::size_t index = 0; index < layout.key_values.size(); ++index) {
    if (auto emitted =
            EmitOrderedLayoutValue(layout.key_values[index],
                                   RegisterId{first.value() + static_cast<std::uint32_t>(index)});
        !emitted.has_value()) {
      return emitted;
    }
  }
  return Append(InsertSorterInstruction{
      .sorter = sorter,
      .first_value = first,
      .value_count =
          static_cast<std::uint32_t>(layout.key_values.size() + layout.payload_values.size()),
  });
}

LoweringResult<void> PlanLowerer::EmitDistinctLimitAfterRow(DistinctLimitTargets targets) {
  if (!HasLimit()) {
    return {};
  }
  if ((!read_registers_->limit_known_positive &&
       !read_registers_->negative_limit_register.has_value()) ||
      !read_registers_->limit_register.has_value() || !read_registers_->one_register.has_value()) {
    return std::unexpected(InternalFailure("DISTINCT LIMIT has no row-loop counters"));
  }
  const RegisterId limit = AssumeValue(read_registers_->limit_register);
  const RegisterId one = AssumeValue(read_registers_->one_register);
  if (read_registers_->negative_limit_register.has_value()) {
    const RegisterId negative = AssumeValue(read_registers_->negative_limit_register);
    if (auto jumped = EmitJumpIf(negative, JumpCondition::IfTrue, targets.advance);
        !jumped.has_value()) {
      return jumped;
    }
  }
  if (auto decremented = Append(BinaryInstruction{
          .operation = BinaryOperation::Subtract,
          .left = limit,
          .right = one,
          .output = limit,
      });
      !decremented.has_value()) {
    return decremented;
  }
  return EmitJumpIf(limit, JumpCondition::IfFalse, targets.completion);
}

LoweringResult<void> PlanLowerer::EmitDistinctSorterDrain() {
  if (advanced_order_ == nullptr || !read_registers_->sorter.has_value() ||
      read_plan_->core_order_plans().size() != 1U) {
    return std::unexpected(InternalFailure("DISTINCT sorter drain is incomplete"));
  }
  const LogicalCoreOrderLayout& layout = read_plan_->core_order_plans()[0].layout;
  if (layout.output_fields.size() != bound_select_->result_columns().size()) {
    return std::unexpected(InternalFailure("DISTINCT sorter output shape is invalid"));
  }
  const SorterId sorter = AssumeValue(read_registers_->sorter);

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
  auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewindSorter(sorter, *empty),
                                      "unable to emit DISTINCT sorter rewind");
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
  for (std::size_t index = 0; index < layout.output_fields.size(); ++index) {
    const SortOutputField& output = layout.output_fields[index];
    const std::uint32_t field =
        output.kind == SortOutputFieldKind::Key
            ? output.field_index
            : static_cast<std::uint32_t>(layout.key_values.size()) + output.field_index;
    if (auto read = Append(ReadSorterFieldInstruction{
            .sorter = sorter,
            .field = field,
            .output = RegisterId{read_registers_->result_block_first.value() +
                                 static_cast<std::uint32_t>(index)},
        });
        !read.has_value()) {
      return read;
    }
  }
  if (auto result = Append(ResultRowInstruction{
          .first = read_registers_->result_block_first,
          .count = static_cast<std::uint32_t>(layout.output_fields.size()),
      });
      !result.has_value()) {
    return result;
  }
  if (HasLimit()) {
    if ((!read_registers_->limit_known_positive &&
         !read_registers_->negative_limit_register.has_value()) ||
        !read_registers_->limit_register.has_value() ||
        !read_registers_->one_register.has_value() || !positioned_completion.has_value()) {
      return std::unexpected(InternalFailure("DISTINCT ordered LIMIT has no counters"));
    }
    const RegisterId limit = AssumeValue(read_registers_->limit_register);
    const RegisterId one = AssumeValue(read_registers_->one_register);
    const Label completion = AssumeValue(positioned_completion);
    if (read_registers_->negative_limit_register.has_value()) {
      const RegisterId negative = AssumeValue(read_registers_->negative_limit_register);
      if (auto jumped = EmitJumpIf(negative, JumpCondition::IfTrue, *advance);
          !jumped.has_value()) {
        return jumped;
      }
    }
    if (auto decremented = Append(BinaryInstruction{
            .operation = BinaryOperation::Subtract,
            .left = limit,
            .right = one,
            .output = limit,
        });
        !decremented.has_value()) {
      return decremented;
    }
    if (auto jumped = EmitJumpIf(limit, JumpCondition::IfFalse, completion); !jumped.has_value()) {
      return jumped;
    }
  }
  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  auto next = ConvertProgramResult(AssumeValue(builder_).EmitNextSorter(sorter, *row),
                                   "unable to emit DISTINCT sorter advance");
  if (!next.has_value()) {
    return std::unexpected(next.error());
  }
  if (auto bound = BindLabel(*empty); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseSorterInstruction{.sorter = sorter}); !closed.has_value()) {
    return closed;
  }
  if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
    return halted;
  }
  if (positioned_completion.has_value()) {
    if (auto bound = BindLabel(*positioned_completion); !bound.has_value()) {
      return bound;
    }
    if (auto closed = Append(CloseSorterInstruction{.sorter = sorter}); !closed.has_value()) {
      return closed;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitDistinctOpenedCompletion(const StreamingCorePlan* access) {
  if (access != nullptr) {
    if (auto closed = EmitStreamingCursorClose(*access); !closed.has_value()) {
      return closed;
    }
  }
  if (distinct_ == nullptr || distinct_->strategy != PhysicalDistinctStrategy::OrderedStream) {
    if (!read_registers_->distinct_relation.has_value()) {
      return std::unexpected(InternalFailure("DISTINCT completion has no relation"));
    }
    if (auto closed = Append(
            CloseRelationInstruction{.relation = AssumeValue(read_registers_->distinct_relation)});
        !closed.has_value()) {
      return closed;
    }
  }
  return advanced_order_ == nullptr ? Append(HaltInstruction{}) : EmitDistinctSorterDrain();
}

LoweringResult<void> PlanLowerer::EmitDistinctEmpty() {
  auto completion = CreateLabel();
  if (!completion.has_value()) {
    return std::unexpected(completion.error());
  }
  if (auto limit = EmitLimitInitialization(*completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitDistinctGuards(*completion); !guards.has_value()) {
    return guards;
  }
  if (auto bound = BindLabel(*completion); !bound.has_value()) {
    return bound;
  }
  return Append(HaltInstruction{});
}

LoweringResult<void> PlanLowerer::EmitDistinctTableScan() {
  const bool ordered_stream =
      distinct_ != nullptr && distinct_->strategy == PhysicalDistinctStrategy::OrderedStream;
  if (!IsCursorAccess() || !read_registers_->cursor.has_value() ||
      (!ordered_stream && !read_registers_->distinct_relation.has_value()) ||
      (ordered_stream && (!read_registers_->distinct_comparison.has_value() ||
                          !read_registers_->distinct_stream_registers.has_value()))) {
    return std::unexpected(InternalFailure("DISTINCT cursor resources are incomplete"));
  }
  std::optional<Label> closed_completion;
  if ((HasLimit() && !read_registers_->limit_known_positive) ||
      (filter_ != nullptr && !filter_->guards.empty())) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    closed_completion = *label;
  }
  if (auto limit = EmitLimitInitialization(closed_completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitDistinctGuards(closed_completion); !guards.has_value()) {
    return guards;
  }
  if (ordered_stream) {
    auto zero = EnsureZeroConstant();
    auto null = EnsureNullConstant();
    if (!zero.has_value()) {
      return std::unexpected(zero.error());
    }
    if (!null.has_value()) {
      return std::unexpected(null.error());
    }
    const StreamingDistinctRegisters& stream_regs =
        AssumeValue(read_registers_->distinct_stream_registers);
    for (std::size_t field = 0; field < bound_select_->result_columns().size(); ++field) {
      if (auto initialized = Append(LoadConstantInstruction{
              .constant = *null,
              .output = RegisterId{stream_regs.previous_first.value() +
                                   static_cast<std::uint32_t>(field)},
          });
          !initialized.has_value()) {
        return initialized;
      }
    }
    if (auto initialized = Append(LoadConstantInstruction{
            .constant = *zero,
            .output = stream_regs.has_previous,
        });
        !initialized.has_value()) {
      return initialized;
    }
  } else {
    if (auto opened = Append(
            OpenRelationInstruction{.relation = AssumeValue(read_registers_->distinct_relation)});
        !opened.has_value()) {
      return opened;
    }
  }
  if (advanced_order_ != nullptr) {
    if (!read_registers_->sorter.has_value()) {
      return std::unexpected(InternalFailure("DISTINCT order has no sorter"));
    }
    if (auto opened = Append(OpenSorterInstruction{.sorter = AssumeValue(read_registers_->sorter)});
        !opened.has_value()) {
      return opened;
    }
  }
  auto unpositioned_completion = CreateLabel();
  std::optional<Label> positioned_completion;
  if (!unpositioned_completion.has_value()) {
    return std::unexpected(unpositioned_completion.error());
  }
  if ((HasLimit() && advanced_order_ == nullptr) ||
      (rowid_lookup_ != nullptr && !rowid_lookup_->in_source.has_value()) ||
      (rowid_range_ != nullptr && RowIdRangeHasEnd(*rowid_range_))) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    positioned_completion = *label;
  }
  StreamingCorePlan access;
  access.table_scan = table_scan_;
  access.rowid_lookup = rowid_lookup_;
  access.rowid_range = rowid_range_;
  access.index_scan = index_scan_;
  access.cursor = read_registers_->cursor;
  access.index_cursor = read_registers_->index_cursor;
  access.index_lookup_pk_count = read_registers_->index_lookup_pk_count;
  access.in_relation = read_registers_->in_relation;
  access.filter = filter_;
  const auto consume = [&](Label advance) -> LoweringResult<void> {
    if (auto filters = EmitFilters(advance); !filters.has_value()) {
      return filters;
    }
    if (auto projected = EmitDistinctProjection(); !projected.has_value()) {
      return projected;
    }
    if (auto inserted = EmitDistinctMembership(advance); !inserted.has_value()) {
      return inserted;
    }
    if (advanced_order_ != nullptr) {
      return EmitDistinctOrderedCandidate();
    }
    if (auto offset = EmitOffset(advance); !offset.has_value()) {
      return offset;
    }
    if (auto result = Append(ResultRowInstruction{
            .first = read_registers_->result_block_first,
            .count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
        });
        !result.has_value()) {
      return result;
    }
    if (!HasLimit()) {
      return {};
    }
    if (!positioned_completion.has_value()) {
      return std::unexpected(InternalFailure("DISTINCT LIMIT completion is unavailable"));
    }
    return EmitDistinctLimitAfterRow(DistinctLimitTargets{
        .advance = advance,
        .completion = AssumeValue(positioned_completion),
    });
  };
  if (auto rows = EmitStreamingCursorRows(access, *unpositioned_completion, positioned_completion,
                                          std::nullopt, consume);
      !rows.has_value()) {
    return rows;
  }
  if (auto bound = BindLabel(*unpositioned_completion); !bound.has_value()) {
    return bound;
  }
  if (auto completed = EmitDistinctOpenedCompletion(&access); !completed.has_value()) {
    return completed;
  }
  if (positioned_completion.has_value()) {
    if (auto bound = BindLabel(*positioned_completion); !bound.has_value()) {
      return bound;
    }
    if (auto completed = EmitDistinctOpenedCompletion(&access); !completed.has_value()) {
      return completed;
    }
  }
  if (closed_completion.has_value()) {
    if (auto bound = BindLabel(*closed_completion); !bound.has_value()) {
      return bound;
    }
    if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
      return halted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitDistinctSingleRow() {
  if (!read_registers_->distinct_relation.has_value()) {
    return std::unexpected(InternalFailure("DISTINCT single row has no relation"));
  }
  const RelationId relation = AssumeValue(read_registers_->distinct_relation);
  std::optional<Label> closed_completion;
  if ((HasLimit() && !read_registers_->limit_known_positive) ||
      (filter_ != nullptr && !filter_->guards.empty())) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    closed_completion = *label;
  }
  if (auto limit = EmitLimitInitialization(closed_completion); !limit.has_value()) {
    return limit;
  }
  if (auto guards = EmitDistinctGuards(closed_completion); !guards.has_value()) {
    return guards;
  }
  if (auto opened = Append(OpenRelationInstruction{.relation = relation}); !opened.has_value()) {
    return opened;
  }
  if (advanced_order_ != nullptr) {
    if (!read_registers_->sorter.has_value()) {
      return std::unexpected(InternalFailure("DISTINCT order has no sorter"));
    }
    if (auto opened = Append(OpenSorterInstruction{.sorter = AssumeValue(read_registers_->sorter)});
        !opened.has_value()) {
      return opened;
    }
  }
  auto completion = CreateLabel();
  if (!completion.has_value()) {
    return std::unexpected(completion.error());
  }
  if (auto filters = EmitFilters(*completion); !filters.has_value()) {
    return filters;
  }
  if (auto projected = EmitDistinctProjection(); !projected.has_value()) {
    return projected;
  }
  if (auto inserted = EmitDistinctMembership(*completion); !inserted.has_value()) {
    return inserted;
  }
  if (advanced_order_ != nullptr) {
    if (auto ordered = EmitDistinctOrderedCandidate(); !ordered.has_value()) {
      return ordered;
    }
  } else {
    if (auto offset = EmitOffset(*completion); !offset.has_value()) {
      return offset;
    }
    if (auto result = Append(ResultRowInstruction{
            .first = read_registers_->result_block_first,
            .count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
        });
        !result.has_value()) {
      return result;
    }
  }
  if (auto bound = BindLabel(*completion); !bound.has_value()) {
    return bound;
  }
  if (auto completed = EmitDistinctOpenedCompletion(nullptr); !completed.has_value()) {
    return completed;
  }
  if (closed_completion.has_value()) {
    if (auto bound = BindLabel(*closed_completion); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitDistinctPlan() {
  if (std::holds_alternative<PhysicalEmptyNode>(leaf_->payload)) {
    return EmitDistinctEmpty();
  }
  if (IsCursorAccess()) {
    return EmitDistinctTableScan();
  }
  if (std::holds_alternative<PhysicalSingleRowNode>(leaf_->payload)) {
    return EmitDistinctSingleRow();
  }
  return std::unexpected(UnsupportedFailure("DISTINCT access plan is not implemented"));
}

LoweringResult<void> PlanLowerer::EmitAccessPlan() {
  if (auto initialized = InitializeOrderBlock(); !initialized.has_value()) {
    return initialized;
  }
  if (native_compound_root_.has_value() && wrapper_order_layout_ != nullptr &&
      read_registers_ == &pooled_read_registers_ && active_core_order_ == nullptr &&
      !read_registers_->row_destination.has_value()) {
    return EmitNativeWrapperInput();
  }
  if (active_core_order_ != nullptr && !read_registers_->active_aggregate_output.has_value()) {
    const std::size_t core_index = active_core_order_->layout.core_index;
    if (core_index >= streaming_cores_.size()) {
      return std::unexpected(InternalFailure("active ordered producer has no source core"));
    }
    if (!read_registers_->row_destination.has_value() ||
        !read_registers_->row_destination->final_completion.has_value()) {
      return std::unexpected(InternalFailure("active source has no coroutine completion"));
    }
    const Label completion = *read_registers_->row_destination->final_completion;
    const StreamingCorePlan& core = streaming_cores_[core_index];
    if (HasOrdering()) {
      const auto sorter = read_registers_->ordering_runtime == OrderingRuntime::Sorter
                              ? read_registers_->sorter
                              : std::nullopt;
      const auto top_n = read_registers_->ordering_runtime == OrderingRuntime::TopN
                             ? read_registers_->top_n
                             : std::nullopt;
      if (auto rows = EmitOrderedCoreRows(core, sorter, top_n); !rows.has_value()) {
        return rows;
      }
      return EmitOrdinaryReadCompletion();
    } else if (auto rows = EmitStreamingCore(core, completion); !rows.has_value()) {
      return rows;
    }
    return Append(HaltInstruction{});
  }
  if (grouped_aggregate_query_) {
    if (auto initialized = lowering_internal::EmitGroupedAggregateInitialization(
            MakeGroupedAggregateInput(), *this);
        !initialized.has_value()) {
      return initialized;
    }
  }
  if (std::holds_alternative<PhysicalEmptyNode>(leaf_->payload)) {
    return EmitEmpty();
  }
  if (std::holds_alternative<PhysicalSingleRowNode>(leaf_->payload)) {
    return EmitSingleRow();
  }
  if (std::holds_alternative<PhysicalTableScanNode>(leaf_->payload)) {
    return EmitTableScan();
  }
  if (const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&leaf_->payload);
      lookup != nullptr) {
    return EmitRowIdLookup(*lookup);
  }
  if (const auto* range = std::get_if<PhysicalRowIdRangeNode>(&leaf_->payload); range != nullptr) {
    return EmitRowIdRange(*range);
  }
  if (const auto* index = std::get_if<PhysicalIndexScanNode>(&leaf_->payload); index != nullptr) {
    return index->covering ? EmitCoveringIndexScan(*index) : EmitNoncoveringIndexScan(*index);
  }
  return std::unexpected(InternalFailure("physical access node is unsupported"));
}

LoweringResult<void> PlanLowerer::EmitFiniteLimitBound(Label unbounded) {
  if (!HasLimit() ||
      (!read_registers_->limit_known_positive &&
       !read_registers_->negative_limit_register.has_value()) ||
      !read_registers_->top_n_bound_register.has_value()) {
    return std::unexpected(InternalFailure("finite row bound has incomplete counters"));
  }
  if (read_registers_->negative_limit_register.has_value()) {
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->negative_limit_register),
                                 JumpCondition::IfTrue, unbounded);
        !jumped.has_value()) {
      return jumped;
    }
  }

  if (read_registers_->offset_register.has_value()) {
    if (!read_registers_->offset_register.has_value() ||
        !read_registers_->maximum_integer_register.has_value() ||
        !read_registers_->bound_room_register.has_value() ||
        !read_registers_->comparison_register.has_value()) {
      return std::unexpected(InternalFailure("runtime LIMIT bound has incomplete registers"));
    }
    auto maximum = EnsureMaximumIntegerConstant();
    if (!maximum.has_value()) {
      return std::unexpected(maximum.error());
    }
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = *maximum,
            .output = AssumeValue(read_registers_->maximum_integer_register),
        });
        !loaded.has_value()) {
      return loaded;
    }
    if (auto room = Append(BinaryInstruction{
            .operation = BinaryOperation::Subtract,
            .left = AssumeValue(read_registers_->maximum_integer_register),
            .right = AssumeValue(read_registers_->offset_register),
            .output = AssumeValue(read_registers_->bound_room_register),
        });
        !room.has_value()) {
      return room;
    }
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    if (auto overflow = Append(CompareInstruction{
            .comparison = SqlComparison::Less,
            .affinity = TypeAffinity::Numeric,
            .collation = *binary,
            .left = AssumeValue(read_registers_->bound_room_register),
            .right = AssumeValue(read_registers_->limit_register),
            .output = AssumeValue(read_registers_->comparison_register),
        });
        !overflow.has_value()) {
      return overflow;
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->comparison_register),
                                 JumpCondition::IfTrue, unbounded);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = Append(BinaryInstruction{
            .operation = BinaryOperation::Add,
            .left = AssumeValue(read_registers_->limit_register),
            .right = AssumeValue(read_registers_->offset_register),
            .output = AssumeValue(read_registers_->top_n_bound_register),
        });
        !bound.has_value()) {
      return bound;
    }
  } else if (auto copied = Append(CopyInstruction{
                 .input = AssumeValue(read_registers_->limit_register),
                 .output = AssumeValue(read_registers_->top_n_bound_register),
             });
             !copied.has_value()) {
    return copied;
  }

  return {};
}

LoweringResult<void> PlanLowerer::EmitNativeInputBound() {
  if (!read_registers_->top_n_bound_register.has_value()) {
    return std::unexpected(InternalFailure("native input bound has no control constants"));
  }
  if (read_registers_->limit_known_positive) {
    if (!read_registers_->limit_register.has_value()) {
      return std::unexpected(InternalFailure("native input bound has no limit counter"));
    }
    return Append(CopyInstruction{
        .input = *read_registers_->limit_register,
        .output = *read_registers_->top_n_bound_register,
    });
  }
  if (!read_registers_->zero_register.has_value() || !read_registers_->one_register.has_value()) {
    return std::unexpected(InternalFailure("native input bound has no control constants"));
  }
  auto unbounded = CreateLabel();
  auto ready = CreateLabel();
  if (!unbounded.has_value()) {
    return std::unexpected(unbounded.error());
  }
  if (!ready.has_value()) {
    return std::unexpected(ready.error());
  }
  if (auto finite = EmitFiniteLimitBound(*unbounded); !finite.has_value()) {
    return finite;
  }
  if (auto jumped = EmitJump(*ready); !jumped.has_value()) {
    return jumped;
  }
  if (auto bound = BindLabel(*unbounded); !bound.has_value()) {
    return bound;
  }
  if (auto unlimited = Append(BinaryInstruction{
          .operation = BinaryOperation::Subtract,
          .left = *read_registers_->zero_register,
          .right = *read_registers_->one_register,
          .output = *read_registers_->top_n_bound_register,
      });
      !unlimited.has_value()) {
    return unlimited;
  }
  return BindLabel(*ready);
}

std::optional<std::int64_t> PlanLowerer::TryParseLiteralInteger(
    BoundExpressionId expr_id) const noexcept {
  if (expr_id.value() >= expressions_.size()) {
    return std::nullopt;
  }
  const BoundExpression& expr = expressions_[expr_id.value()];
  if (const auto* lit = std::get_if<BoundLiteralExpression>(&expr.payload); lit != nullptr) {
    return lit->value.integer_value();
  }
  if (const auto* tok = std::get_if<BoundLiteralTokenExpression>(&expr.payload);
      tok != nullptr && tok->kind == LiteralKind::Integer && !tok->token.bytes().empty()) {
    std::int64_t value = 0;
    const std::string_view text = tok->token.bytes();
    const char* const begin = text.data();
    const char* const end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec == std::errc{} && ptr == end) {
      return value;
    }
  }
  return std::nullopt;
}

std::optional<std::int64_t> PlanLowerer::KnownPositiveLiteralLimit() const noexcept {
  if (limit_ == nullptr || limit_->offset.has_value() || read_registers_->limit_input.has_value() ||
      bound_select_ == nullptr ||
      bound_select_->query().destination != BoundQueryDestination::Client) {
    return std::nullopt;
  }
  const auto lim = TryParseLiteralInteger(limit_->limit);
  if (!lim.has_value() || *lim <= 0) {
    return std::nullopt;
  }
  return lim;
}

std::optional<std::int64_t> PlanLowerer::KnownFiniteOrderingBound() const noexcept {
  if (!HasOrdering() || !HasLimit() || limit_ == nullptr ||
      read_registers_->limit_input.has_value() ||
      (read_registers_->row_destination.has_value() &&
       read_registers_->row_destination->coroutine.has_value())) {
    return std::nullopt;
  }
  const auto lim = TryParseLiteralInteger(limit_->limit);
  if (!lim.has_value() || *lim <= 0) {
    return std::nullopt;
  }
  std::int64_t effective_offset = 0;
  if (limit_->offset.has_value()) {
    const auto off = TryParseLiteralInteger(*limit_->offset);
    if (!off.has_value()) {
      return std::nullopt;
    }
    effective_offset = std::max<std::int64_t>(0, *off);
  }
  if (*lim > std::numeric_limits<std::int64_t>::max() - effective_offset) {
    return std::nullopt;
  }
  return *lim + effective_offset;
}

LoweringResult<void> PlanLowerer::EmitRuntimeLimitOrderedPlan() {
  const auto sorter = read_registers_->sorter;
  const auto top_n = read_registers_->top_n;
  const bool runtime_limit =
      active_core_order_ != nullptr
          ? active_core_order_->strategy == PhysicalSortStrategy::RuntimeLimit
      : wrapper_order_layout_ != nullptr
          ? advanced_order_->final_strategy == PhysicalSortStrategy::RuntimeLimit
          : sort_ != nullptr && sort_->strategy == PhysicalSortStrategy::RuntimeLimit;
  const std::optional<std::int64_t> known_bound = KnownFiniteOrderingBound();
  const bool known_top_n = known_bound.has_value() && *known_bound <= kMaxTopNOrderingBound;
  const bool known_sorter = known_bound.has_value() && *known_bound > kMaxTopNOrderingBound;
  if (!runtime_limit || !HasLimit() || (!known_top_n && !sorter.has_value()) ||
      (!known_sorter &&
       (!top_n.has_value() || !read_registers_->top_n_bound_register.has_value())) ||
      !read_registers_->limit_register.has_value() ||
      (!read_registers_->limit_known_positive &&
       !read_registers_->negative_limit_register.has_value())) {
    return std::unexpected(InternalFailure("runtime LIMIT ORDER BY resources are incomplete"));
  }

  std::optional<Label> completion;
  if (!read_registers_->limit_known_positive) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    completion = *label;
  }
  if (auto initialized = EmitLimitInitialization(completion); !initialized.has_value()) {
    return initialized;
  }
  if (known_bound.has_value()) {
    if (read_registers_->top_n_bound_register.has_value()) {
      if (read_registers_->offset_register.has_value()) {
        auto bound_const = AddConstant(SqlValue::Integer(*known_bound));
        if (!bound_const.has_value()) {
          return std::unexpected(bound_const.error());
        }
        if (auto loaded = Append(LoadConstantInstruction{
                .constant = *bound_const,
                .output = AssumeValue(read_registers_->top_n_bound_register),
            });
            !loaded.has_value()) {
          return loaded;
        }
      } else if (auto copied = Append(CopyInstruction{
                     .input = AssumeValue(read_registers_->limit_register),
                     .output = AssumeValue(read_registers_->top_n_bound_register),
                 });
                 !copied.has_value()) {
        return copied;
      }
    }
    if (known_sorter) {
      read_registers_->ordering_runtime = OrderingRuntime::Sorter;
      if (auto opened = Append(OpenSorterInstruction{.sorter = *sorter}); !opened.has_value()) {
        return opened;
      }
    } else {
      read_registers_->ordering_runtime = OrderingRuntime::TopN;
      if (auto opened = Append(OpenTopNInstruction{
              .top_n = *top_n,
              .bound = AssumeValue(read_registers_->top_n_bound_register),
          });
          !opened.has_value()) {
        return opened;
      }
    }
    if (auto emitted = EmitAccessPlan(); !emitted.has_value()) {
      return emitted;
    }
    if (completion.has_value()) {
      if (auto bound = BindLabel(*completion); !bound.has_value()) {
        return bound;
      }
      return Append(HaltInstruction{});
    }
    return {};
  }

  auto external = CreateLabel();
  if (!external.has_value()) {
    return std::unexpected(external.error());
  }
  if (auto bound = EmitFiniteLimitBound(*external); !bound.has_value()) {
    return bound;
  }
  if (read_registers_->comparison_register.has_value() &&
      read_registers_->maximum_integer_register.has_value()) {
    auto max_topn = AddConstant(SqlValue::Integer(kMaxTopNOrderingBound));
    if (!max_topn.has_value()) {
      return std::unexpected(max_topn.error());
    }
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = *max_topn,
            .output = AssumeValue(read_registers_->maximum_integer_register),
        });
        !loaded.has_value()) {
      return loaded;
    }
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    if (auto cmp = Append(CompareInstruction{
            .comparison = SqlComparison::Less,
            .affinity = TypeAffinity::Numeric,
            .collation = *binary,
            .left = AssumeValue(read_registers_->maximum_integer_register),
            .right = AssumeValue(read_registers_->top_n_bound_register),
            .output = AssumeValue(read_registers_->comparison_register),
        });
        !cmp.has_value()) {
      return cmp;
    }
    if (auto jumped = EmitJumpIf(AssumeValue(read_registers_->comparison_register),
                                 JumpCondition::IfTrue, *external);
        !jumped.has_value()) {
      return jumped;
    }
  }

  read_registers_->ordering_runtime = OrderingRuntime::TopN;
  if (auto opened = Append(OpenTopNInstruction{
          .top_n = *top_n,
          .bound = AssumeValue(read_registers_->top_n_bound_register),
      });
      !opened.has_value()) {
    return opened;
  }
  if (auto emitted = EmitAccessPlan(); !emitted.has_value()) {
    return emitted;
  }

  if (auto bound = BindLabel(*external); !bound.has_value()) {
    return bound;
  }
  read_registers_->ordering_runtime = OrderingRuntime::Sorter;
  if (auto opened = Append(OpenSorterInstruction{.sorter = *sorter}); !opened.has_value()) {
    return opened;
  }
  if (auto emitted = EmitAccessPlan(); !emitted.has_value()) {
    return emitted;
  }

  if (completion.has_value()) {
    if (auto bound = BindLabel(*completion); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitGlobalAggregatePlan() {
  assert(builder_.has_value() && bound_select_ != nullptr && leaf_ != nullptr &&
         aggregate_ != nullptr);
  const bool uses_in_or_like_fallback =
      (rowid_lookup_ != nullptr && rowid_lookup_->in_source.has_value()) ||
      (index_scan_ != nullptr &&
       (index_scan_->like_blob_fallback ||
        std::ranges::any_of(index_scan_->equalities, [](const PhysicalIndexEquality& eq) noexcept {
          return eq.in_source.has_value();
        })));
  if (uses_in_or_like_fallback) {
    const PhysicalLimitNode* const active_limit =
        read_registers_->active_aggregate_output.has_value() ? nullptr : limit_;
    std::optional<Label> preopen_completion;
    if (active_limit != nullptr) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(label.error());
      }
      preopen_completion = *label;
    }
    if (auto limit = EmitLimitInitialization(preopen_completion); !limit.has_value()) {
      return limit;
    }
    if (auto opened = OpenGlobalAggregates(); !opened.has_value()) {
      return opened;
    }
    std::optional<Label> guard_empty;
    if (filter_ != nullptr && !filter_->guards.empty()) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(label.error());
      }
      guard_empty = *label;
      if (auto guards = EmitGlobalAggregateGuards(*guard_empty); !guards.has_value()) {
        return guards;
      }
    }
    auto unpositioned = CreateLabel();
    if (!unpositioned.has_value()) {
      return std::unexpected(unpositioned.error());
    }
    StreamingCorePlan access;
    access.rowid_lookup = rowid_lookup_;
    access.index_scan = index_scan_;
    access.cursor = read_registers_->cursor;
    access.index_cursor = read_registers_->index_cursor;
    access.index_lookup_pk_count = read_registers_->index_lookup_pk_count;
    access.in_relation = read_registers_->in_relation;
    access.filter = filter_;
    const auto consume = [&](Label rejected) -> LoweringResult<void> {
      if (auto filters = EmitFilters(rejected); !filters.has_value()) {
        return filters;
      }
      return StepGlobalAggregates();
    };
    if (auto rows =
            EmitStreamingCursorRows(access, *unpositioned, std::nullopt, std::nullopt, consume);
        !rows.has_value()) {
      return rows;
    }
    if (auto bound = BindLabel(*unpositioned); !bound.has_value()) {
      return bound;
    }
    if (auto closed = EmitStreamingCursorClose(access); !closed.has_value()) {
      return closed;
    }
    if (auto completed = EmitGlobalAggregateCompletion(); !completed.has_value()) {
      return completed;
    }
    if (guard_empty.has_value()) {
      if (auto bound = BindLabel(*guard_empty); !bound.has_value()) {
        return bound;
      }
      if (auto completed = EmitGlobalAggregateCompletion(); !completed.has_value()) {
        return completed;
      }
    }
    if (preopen_completion.has_value()) {
      if (auto bound = BindLabel(*preopen_completion); !bound.has_value()) {
        return bound;
      }
      return EmitGlobalAggregateEarlyStopCompletion();
    }
    return {};
  }
  return lowering_internal::EmitGlobalAggregateAccess(
      lowering_internal::GlobalAggregateAccessInput{
          .builder = AssumeValue(builder_),
          .error_slot = statement_.error_slot,
          .bound_select = *bound_select_,
          .expressions = expressions_,
          .aggregate_functions = aggregate_functions_,
          .aggregate_invocations = aggregate_invocations_,
          .aggregate_descriptors =
              std::span<const std::optional<AggregateId>>{EnsureAgg().descriptors},
          .aggregate_argument_blocks =
              std::span<const std::optional<RegisterId>>{EnsureAgg().argument_blocks},
          .leaf = *leaf_,
          .table_scan = table_scan_,
          .rowid_lookup = rowid_lookup_,
          .rowid_range = rowid_range_,
          .index_scan = index_scan_,
          .filter = filter_,
          .limit = read_registers_->active_aggregate_output.has_value() ? nullptr : limit_,
          .aggregate = *aggregate_,
          .cursor = read_registers_->cursor,
          .index_cursor = read_registers_->index_cursor,
          .index_key_first = read_registers_->index_key_first,
          .index_key_capacity = read_registers_->index_key_capacity,
          .index_rowid_register = read_registers_->index_rowid_register,
          .index_lookup_pk_count = read_registers_->index_lookup_pk_count,
          .rowid_range_end = read_registers_->rowid_range_end,
          .indexed_min_max_null_constant = indexed_min_max_null_constant_,
      },
      *this);
}

lowering_internal::AggregateModifierInput PlanLowerer::MakeAggregateModifierInput() noexcept {
  assert(builder_.has_value() && aggregate_program_ != nullptr && agg_state_.has_value() &&
         agg_state_->modifier_runtimes.size() == aggregate_invocations_.size());
  const std::optional<RegisterId> representative_effect =
      grouped_aggregate_query_ ? read_registers_->grouped_representative_effect_register
                               : read_registers_->global_representative_effect_register;
  const std::optional<ConstantId> representative_replace =
      grouped_aggregate_query_ ? grouped_representative_replace_constant_
                               : global_representative_replace_constant_;
  std::optional<lowering_internal::AggregateRepresentativeConfig> representative;
  if (representative_effect.has_value()) {
    assert(representative_replace.has_value());
    representative = lowering_internal::AggregateRepresentativeConfig{
        .effect_register = *representative_effect,
        .replace_constant = AssumeValue(representative_replace),
        .keep_constant = one_constant_,
    };
  }
  std::optional<lowering_internal::GlobalSeenRowTracking> global_seen_row;
  if (read_registers_->global_modifier_seen_row_register.has_value()) {
    assert(zero_constant_.has_value() && one_constant_.has_value());
    global_seen_row = lowering_internal::GlobalSeenRowTracking{
        .seen_row_register = *read_registers_->global_modifier_seen_row_register,
        .zero_constant = AssumeValue(zero_constant_),
        .keep_constant = AssumeValue(one_constant_),
        .filtered_controller_defaults = read_registers_->global_filtered_controller_defaults,
    };
  }
  auto& agg = AssumeValue(agg_state_);
  return lowering_internal::AggregateModifierInput{
      .builder = AssumeValue(builder_),
      .error_slot = statement_.error_slot,
      .program = *aggregate_program_,
      .invocations = aggregate_invocations_,
      .aggregates = std::span<const std::optional<AggregateId>>{agg.descriptors},
      .argument_blocks = std::span<const std::optional<RegisterId>>{agg.argument_blocks},
      .result_registers = std::span<const std::optional<RegisterId>>{agg.result_registers},
      .runtimes =
          std::span<const std::optional<lowering_internal::AggregateModifierRuntime>>{
              agg.modifier_runtimes},
      .representative = representative,
      .global_seen_row = global_seen_row,
  };
}

LoweringResult<void> PlanLowerer::PrepareGroupedAggregateConstants() {
  auto zero = EnsureZeroConstant();
  auto one = EnsureOneConstant();
  auto binary = EnsureBinarySymbol();
  if (!zero.has_value()) {
    return std::unexpected(zero.error());
  }
  if (!one.has_value()) {
    return std::unexpected(one.error());
  }
  if (!binary.has_value()) {
    return std::unexpected(binary.error());
  }
  if (read_registers_->grouped_representative_replace_register.has_value() &&
      !grouped_representative_replace_constant_.has_value()) {
    auto replacement = AddConstant(SqlValue::Integer(
        static_cast<std::int64_t>(BytecodeAggregateStepEffect::ReplaceRepresentative)));
    if (!replacement.has_value()) {
      return std::unexpected(replacement.error());
    }
    grouped_representative_replace_constant_ = *replacement;
  }
  read_registers_->grouped_hash_agg_outputs.clear();
  if (read_registers_->grouped_hash_group.has_value() && aggregate_program_ != nullptr) {
    read_registers_->grouped_hash_agg_outputs.reserve(aggregate_program_->invocations.size());
    for (const BoundAggregateInvocationId inv_id : aggregate_program_->invocations) {
      read_registers_->grouped_hash_agg_outputs.push_back(
          AssumeValue(EnsureAgg().result_registers[inv_id.value()]));
    }
  }
  return {};
}

lowering_internal::GroupedAggregateInput PlanLowerer::MakeGroupedAggregateInput() noexcept {
  assert(builder_.has_value() && aggregate_program_ != nullptr && aggregate_ != nullptr &&
         read_registers_->grouped_current_group_first.has_value() &&
         read_registers_->grouped_previous_group_first.has_value() &&
         read_registers_->grouped_has_group_register.has_value() &&
         read_registers_->grouped_comparison_register.has_value() && zero_constant_.has_value() &&
         one_constant_.has_value() && binary_symbol_.has_value());
  lowering_internal::GroupedAggregateMode mode = lowering_internal::OrderedGroupMode{};
  if (aggregate_->strategy == PhysicalAggregateStrategy::SortedGroup) {
    if (read_registers_->grouped_hash_group.has_value()) {
      assert(read_registers_->grouped_sorter_record_first.has_value());
      mode = lowering_internal::HashGroupMode{
          .hash_group = AssumeValue(read_registers_->grouped_hash_group),
          .step_first = AssumeValue(read_registers_->grouped_sorter_record_first),
          .step_value_count = static_cast<std::uint32_t>(HashGroupStepValueCount()),
          .aggregate_output_registers = read_registers_->grouped_hash_agg_outputs,
      };
    } else {
      assert(read_registers_->grouped_sorter.has_value() &&
             read_registers_->grouped_sorter_record_first.has_value());
      mode = lowering_internal::SortedGroupMode{
          .sorter = AssumeValue(read_registers_->grouped_sorter),
          .record_first = AssumeValue(read_registers_->grouped_sorter_record_first),
      };
    }
  } else {
    assert(aggregate_->strategy == PhysicalAggregateStrategy::OrderedGroup);
  }
  std::optional<lowering_internal::GroupedRepresentativeController> representative_controller;
  if (read_registers_->grouped_representative_replace_register.has_value()) {
    assert(read_registers_->grouped_representative_effect_register.has_value() &&
           grouped_representative_replace_constant_.has_value());
    representative_controller = lowering_internal::GroupedRepresentativeController{
        .effect_register = AssumeValue(read_registers_->grouped_representative_effect_register),
        .replace_register = *read_registers_->grouped_representative_replace_register,
        .replace_constant = AssumeValue(grouped_representative_replace_constant_),
        .active = !aggregate_program_->representative_leaves.empty() &&
                  HasAggregateRepresentativeController(),
    };
  }
  const std::span<const RegisterId> retained_leaf_regs =
      read_registers_->rep_vecs != nullptr
          ? std::span<const RegisterId>{read_registers_->rep_vecs->grouped_retained_leaf_registers}
          : std::span<const RegisterId>{};
  const std::span<const RegisterId> representative_regs =
      read_registers_->rep_vecs != nullptr
          ? std::span<const RegisterId>{read_registers_->rep_vecs->grouped_representative_registers}
          : std::span<const RegisterId>{};
  return lowering_internal::GroupedAggregateInput{
      .builder = AssumeValue(builder_),
      .error_slot = statement_.error_slot,
      .program = *aggregate_program_,
      .mode = mode,
      .collation_symbols = collation_symbols_,
      .retained_leaves = EnsureAgg().grouped_retained_leaves,
      .retained_leaf_registers = retained_leaf_regs,
      .representative_registers = representative_regs,
      .current_group_first = AssumeValue(read_registers_->grouped_current_group_first),
      .previous_group_first = AssumeValue(read_registers_->grouped_previous_group_first),
      .has_group_register = AssumeValue(read_registers_->grouped_has_group_register),
      .comparison_register = AssumeValue(read_registers_->grouped_comparison_register),
      .representative_controller = representative_controller,
      .binary_collation = AssumeValue(binary_symbol_),
      .zero_constant = AssumeValue(zero_constant_),
      .one_constant = AssumeValue(one_constant_),
      .may_stop_early =
          read_registers_->active_aggregate_output.has_value()
              ? !read_registers_->active_aggregate_output->output.is_ordered() && HasLimit()
              : HasLimit() && !HasOrdering(),
      .stops_after_output = false,
      .at_most_one_group = aggregate_->at_most_one_row &&
                           aggregate_->strategy == PhysicalAggregateStrategy::OrderedGroup,
  };
}

LoweringResult<void> PlanLowerer::EmitGroupedAggregatePlan() {
  if (auto constants = PrepareGroupedAggregateConstants(); !constants.has_value()) {
    return constants;
  }
  if (read_registers_->active_aggregate_output.has_value()) {
    return EmitAccessPlan();
  }
  if (HasOrdering()) {
    if (sort_->strategy == PhysicalSortStrategy::RuntimeLimit) {
      return EmitRuntimeLimitOrderedPlan();
    }
    if (sort_->strategy != PhysicalSortStrategy::External || !read_registers_->sorter.has_value()) {
      return std::unexpected(InternalFailure("grouped external ordering resources are incomplete"));
    }
    read_registers_->ordering_runtime = OrderingRuntime::Sorter;
    if (auto opened = Append(OpenSorterInstruction{.sorter = *read_registers_->sorter});
        !opened.has_value()) {
      return opened;
    }
    return EmitAccessPlan();
  }

  std::optional<Label> limit_zero;
  if (HasLimit() && !read_registers_->limit_known_positive) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    limit_zero = *label;
  }
  if (auto initialized = EmitLimitInitialization(limit_zero); !initialized.has_value()) {
    return initialized;
  }
  if (auto emitted = EmitAccessPlan(); !emitted.has_value()) {
    return emitted;
  }
  if (limit_zero.has_value()) {
    if (auto bound = BindLabel(*limit_zero); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitPlan() {
  if (!HasOrdering()) {
    return EmitAccessPlan();
  }
  const auto strategy = active_core_order_ != nullptr ? active_core_order_->strategy
                        : sort_ != nullptr            ? sort_->strategy
                                                      : advanced_order_->final_strategy;
  if (strategy == PhysicalSortStrategy::RuntimeLimit) {
    return EmitRuntimeLimitOrderedPlan();
  }
  if (!read_registers_->sorter.has_value()) {
    return std::unexpected(InternalFailure("external ORDER BY has no sorter descriptor"));
  }
  read_registers_->ordering_runtime = OrderingRuntime::Sorter;
  if (auto opened = Append(OpenSorterInstruction{.sorter = AssumeValue(read_registers_->sorter)});
      !opened.has_value()) {
    return opened;
  }
  return EmitAccessPlan();
}

bool PlanLowerer::IsRowLoopAccess() const noexcept {
  return table_scan_ != nullptr || rowid_range_ != nullptr || index_scan_ != nullptr ||
         (rowid_lookup_ != nullptr && rowid_lookup_->in_source.has_value());
}

bool PlanLowerer::IsCursorAccess() const noexcept {
  return table_scan_ != nullptr || rowid_lookup_ != nullptr || rowid_range_ != nullptr ||
         index_scan_ != nullptr;
}

}  // namespace modern_sqlite::lowering_detail
