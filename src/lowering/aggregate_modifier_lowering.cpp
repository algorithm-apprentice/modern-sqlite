#include "aggregate_modifier_lowering.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace modern_sqlite::lowering_internal {
namespace {

[[nodiscard]] std::optional<RelationId> RelationOf(
    const AggregateModifierStorage& storage) noexcept {
  if (const auto* d = std::get_if<DistinctAggregateModifier>(&storage); d != nullptr) {
    return d->relation;
  }
  if (const auto* d = std::get_if<DistinctOrderedAggregateModifier>(&storage); d != nullptr) {
    return d->relation;
  }
  if (const auto* d = std::get_if<UniqueOrderedAggregateModifier>(&storage); d != nullptr) {
    return d->relation;
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<SorterId> SorterOf(const AggregateModifierStorage& storage) noexcept {
  if (const auto* o = std::get_if<OrderedAggregateModifier>(&storage); o != nullptr) {
    return o->sorter;
  }
  if (const auto* o = std::get_if<DistinctOrderedAggregateModifier>(&storage); o != nullptr) {
    return o->sorter;
  }
  return std::nullopt;
}

class AggregateModifierEmitter final {
 public:
  explicit AggregateModifierEmitter(const AggregateModifierInput& input) noexcept : input_(input) {
    assert(input_.runtimes.size() == input_.invocations.size());
  }

  [[nodiscard]] LoweringResult<void> Open() {
    for (const BoundAggregateInvocationId invocation_id : input_.program.invocations) {
      if (auto opened = Append(OpenAggregateInstruction{
              .aggregate = Aggregate(invocation_id),
          });
          !opened.has_value()) {
        return opened;
      }
    }
    for (const BoundAggregateInvocationId invocation_id : input_.program.invocations) {
      const AggregateModifierRuntime& runtime = Runtime(invocation_id);
      if (const auto relation = RelationOf(runtime.storage); relation.has_value()) {
        if (auto opened = Append(OpenRelationInstruction{.relation = *relation});
            !opened.has_value()) {
          return opened;
        }
      }
      if (const auto sorter = SorterOf(runtime.storage); sorter.has_value()) {
        if (auto opened = Append(OpenSorterInstruction{.sorter = *sorter}); !opened.has_value()) {
          return opened;
        }
      }
    }
    if (input_.representative.has_value()) {
      if (auto loaded = Append(LoadConstantInstruction{
              .constant = input_.representative->replace_constant,
              .output = input_.representative->effect_register,
          });
          !loaded.has_value()) {
        return loaded;
      }
    }
    if (input_.global_seen_row.has_value()) {
      return Append(LoadConstantInstruction{
          .constant = input_.global_seen_row->zero_constant,
          .output = input_.global_seen_row->seen_row_register,
      });
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> Steps(AggregateModifierServices& services,
                                           AggregateExpressionSource source,
                                           AggregateRowKind row_kind) {
    for (const BoundAggregateInvocationId invocation_id : input_.program.invocations) {
      if (auto stepped = EmitInvocation(services, invocation_id, source, row_kind);
          !stepped.has_value()) {
        return stepped;
      }
    }
    if (row_kind == AggregateRowKind::Global && input_.global_seen_row.has_value()) {
      return Append(LoadConstantInstruction{
          .constant = input_.global_seen_row->keep_constant,
          .output = input_.global_seen_row->seen_row_register,
      });
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> Finalize() {
    for (const BoundAggregateInvocationId invocation_id : input_.program.invocations) {
      const AggregateModifierRuntime& runtime = Runtime(invocation_id);
      if (const auto* ordered = std::get_if<OrderedAggregateModifier>(&runtime.storage);
          ordered != nullptr) {
        if (auto drained =
                DrainSorter(invocation_id, AssumeValue(ordered->sorter), ordered->order_key_count,
                            ordered->argument_reuses_single_order_key);
            !drained.has_value()) {
          return drained;
        }
      } else if (const auto* distinct_ordered =
                     std::get_if<DistinctOrderedAggregateModifier>(&runtime.storage);
                 distinct_ordered != nullptr) {
        if (auto drained = DrainSorter(invocation_id, AssumeValue(distinct_ordered->sorter),
                                       distinct_ordered->order_key_count, false);
            !drained.has_value()) {
          return drained;
        }
      } else if (const auto* unique_ordered =
                     std::get_if<UniqueOrderedAggregateModifier>(&runtime.storage);
                 unique_ordered != nullptr) {
        if (auto drained = DrainRelation(invocation_id, AssumeValue(unique_ordered->relation));
            !drained.has_value()) {
          return drained;
        }
      }
      if (auto finalized = Append(FinalizeAggregateInstruction{
              .aggregate = Aggregate(invocation_id),
              .output = ResultRegister(invocation_id),
          });
          !finalized.has_value()) {
        return finalized;
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> Reset() {
    for (const BoundAggregateInvocationId invocation_id : input_.program.invocations) {
      if (auto reset = Append(ResetAggregateInstruction{
              .aggregate = Aggregate(invocation_id),
          });
          !reset.has_value()) {
        return reset;
      }
    }
    for (const BoundAggregateInvocationId invocation_id : input_.program.invocations) {
      const AggregateModifierRuntime& runtime = Runtime(invocation_id);
      if (const auto relation = RelationOf(runtime.storage); relation.has_value()) {
        if (auto reset = Append(ResetRelationInstruction{.relation = *relation});
            !reset.has_value()) {
          return reset;
        }
      }
      if (const auto sorter = SorterOf(runtime.storage); sorter.has_value()) {
        if (auto reset = Append(ResetSorterInstruction{.sorter = *sorter}); !reset.has_value()) {
          return reset;
        }
      }
    }
    if (input_.representative.has_value()) {
      return Append(LoadConstantInstruction{
          .constant = input_.representative->replace_constant,
          .output = input_.representative->effect_register,
      });
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> Close() {
    for (const BoundAggregateInvocationId invocation_id : input_.program.invocations) {
      const AggregateModifierRuntime& runtime = Runtime(invocation_id);
      if (const auto relation = RelationOf(runtime.storage); relation.has_value()) {
        if (auto closed = Append(CloseRelationInstruction{.relation = *relation});
            !closed.has_value()) {
          return closed;
        }
      }
      if (const auto sorter = SorterOf(runtime.storage); sorter.has_value()) {
        if (auto closed = Append(CloseSorterInstruction{.sorter = *sorter}); !closed.has_value()) {
          return closed;
        }
      }
      if (auto closed = Append(CloseAggregateInstruction{
              .aggregate = Aggregate(invocation_id),
          });
          !closed.has_value()) {
        return closed;
      }
    }
    return {};
  }

 private:
  [[nodiscard]] LoweringResult<void> Append(Instruction instruction) {
    auto appended = ConvertProgramResult(input_.builder.Append(instruction),
                                         "unable to append a bytecode instruction");
    if (!appended.has_value()) {
      return std::unexpected(std::move(appended.error()));
    }
    return {};
  }

  [[nodiscard]] LoweringResult<Label> CreateLabel() {
    return ConvertProgramResult(input_.builder.CreateLabel(), "unable to create a bytecode label");
  }

  [[nodiscard]] LoweringResult<void> BindLabel(Label label) {
    auto bound =
        ConvertProgramResult(input_.builder.BindLabel(label), "unable to bind a bytecode label");
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> EmitJump(Label target) {
    auto emitted = ConvertProgramResult(input_.builder.EmitJump(target), kEmitJumpFailureDetail);
    if (!emitted.has_value()) {
      return std::unexpected(std::move(emitted.error()));
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> EmitJumpIf(RegisterId input, JumpCondition condition,
                                                Label target) {
    auto emitted = ConvertProgramResult(input_.builder.EmitJumpIf(input, condition, target),
                                        kEmitConditionalJumpFailureDetail);
    if (!emitted.has_value()) {
      return std::unexpected(std::move(emitted.error()));
    }
    return {};
  }

  [[nodiscard]] const AggregateModifierRuntime& Runtime(
      BoundAggregateInvocationId invocation_id) const noexcept {
    assert(invocation_id.value() < input_.runtimes.size());
    return AssumeValue(input_.runtimes[invocation_id.value()]);
  }

  [[nodiscard]] AggregateId Aggregate(BoundAggregateInvocationId invocation_id) const noexcept {
    assert(invocation_id.value() < input_.aggregates.size());
    return AssumeValue(input_.aggregates[invocation_id.value()]);
  }

  [[nodiscard]] RegisterId ArgumentBlock(BoundAggregateInvocationId invocation_id) const noexcept {
    assert(invocation_id.value() < input_.argument_blocks.size());
    return AssumeValue(input_.argument_blocks[invocation_id.value()]);
  }

  [[nodiscard]] RegisterId ResultRegister(BoundAggregateInvocationId invocation_id) const noexcept {
    assert(invocation_id.value() < input_.result_registers.size());
    return AssumeValue(input_.result_registers[invocation_id.value()]);
  }

  [[nodiscard]] LoweringResult<void> PrepareFilteredRepresentativeGate(
      const BoundAggregateInvocation& invocation, const AggregateModifierRuntime& runtime,
      AggregateRowKind row_kind) {
    if (!runtime.representative_controller || !invocation.filter.has_value() ||
        !input_.representative.has_value()) {
      return {};
    }
    const AggregateRepresentativeConfig& rep = *input_.representative;
    if (row_kind == AggregateRowKind::Global &&
        (!input_.global_seen_row.has_value() ||
         !input_.global_seen_row->filtered_controller_defaults)) {
      return {};
    }
    if (row_kind == AggregateRowKind::FirstGroupRow) {
      return Append(LoadConstantInstruction{
          .constant = rep.replace_constant,
          .output = rep.effect_register,
      });
    }
    if (row_kind == AggregateRowKind::SubsequentGroupRow) {
      return Append(LoadConstantInstruction{
          .constant = AssumeValue(rep.keep_constant),
          .output = rep.effect_register,
      });
    }
    const GlobalSeenRowTracking& seen = AssumeValue(input_.global_seen_row);
    auto first = CreateLabel();
    auto ready = CreateLabel();
    if (!first.has_value()) {
      return std::unexpected(std::move(first.error()));
    }
    if (!ready.has_value()) {
      return std::unexpected(std::move(ready.error()));
    }
    if (auto jumped = EmitJumpIf(seen.seen_row_register, JumpCondition::kIfFalse, *first);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = seen.keep_constant,
            .output = rep.effect_register,
        });
        !loaded.has_value()) {
      return loaded;
    }
    if (auto jumped = EmitJump(*ready); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(*first); !bound.has_value()) {
      return bound;
    }
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = rep.replace_constant,
            .output = rep.effect_register,
        });
        !loaded.has_value()) {
      return loaded;
    }
    return BindLabel(*ready);
  }

  [[nodiscard]] static LoweringResult<void> EmitArguments(
      AggregateModifierServices& services, const BoundAggregateInvocation& invocation,
      RegisterId first, AggregateExpressionSource source) {
    for (std::size_t index = 0; index < invocation.arguments.size(); ++index) {
      if (auto emitted = services.EmitAggregateExpression(
              invocation.arguments[index],
              RegisterId{first.value() + static_cast<std::uint32_t>(index)}, source);
          !emitted.has_value()) {
        return emitted;
      }
    }
    return {};
  }

  [[nodiscard]] static LoweringResult<void> EmitOrderedRecord(
      AggregateModifierServices& services, const BoundAggregateInvocation& invocation,
      RegisterId record_first, bool argument_reuses_single_order_key,
      AggregateExpressionSource source) {
    if (argument_reuses_single_order_key) {
      return services.EmitAggregateExpression(invocation.arguments.front(), record_first, source);
    }
    for (std::size_t index = 0; index < invocation.order_by.size(); ++index) {
      if (auto emitted = services.EmitAggregateExpression(
              invocation.order_by[index].expression,
              RegisterId{record_first.value() + static_cast<std::uint32_t>(index)}, source);
          !emitted.has_value()) {
        return emitted;
      }
    }
    return EmitArguments(
        services, invocation,
        RegisterId{record_first.value() + static_cast<std::uint32_t>(invocation.order_by.size())},
        source);
  }

  [[nodiscard]] LoweringResult<void> StepDirect(BoundAggregateInvocationId invocation_id,
                                                const AggregateModifierRuntime& runtime,
                                                RegisterId first_argument) {
    std::optional<RegisterId> effect_output;
    if (runtime.representative_controller && input_.representative.has_value()) {
      effect_output = input_.representative->effect_register;
    }
    return Append(StepAggregateInstruction{
        .aggregate = Aggregate(invocation_id),
        .first_argument = first_argument,
        .effect_output = effect_output,
    });
  }

  [[nodiscard]] LoweringResult<void> EmitInvocation(AggregateModifierServices& services,
                                                    BoundAggregateInvocationId invocation_id,
                                                    AggregateExpressionSource source,
                                                    AggregateRowKind row_kind) {
    const BoundAggregateInvocation& invocation = input_.invocations[invocation_id.value()];
    const AggregateModifierRuntime& runtime = Runtime(invocation_id);
    if (auto prepared = PrepareFilteredRepresentativeGate(invocation, runtime, row_kind);
        !prepared.has_value()) {
      return prepared;
    }

    const bool needs_next =
        invocation.filter.has_value() || RelationOf(runtime.storage).has_value();
    std::optional<Label> next;
    if (needs_next) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      next = *label;
    }
    if (invocation.filter.has_value()) {
      if (auto filtered =
              services.EmitAggregatePredicate(*invocation.filter, AssumeValue(next), source);
          !filtered.has_value()) {
        return filtered;
      }
    }

    auto emitted_storage = std::visit(
        [&](const auto& state) -> LoweringResult<void> {
          using T = std::remove_cvref_t<decltype(state)>;
          if constexpr (std::is_same_v<T, DirectAggregateModifier>) {
            const RegisterId arguments = ArgumentBlock(invocation_id);
            if (auto emitted = EmitArguments(services, invocation, arguments, source);
                !emitted.has_value()) {
              return emitted;
            }
            return StepDirect(invocation_id, runtime, arguments);
          } else if constexpr (std::is_same_v<T, DistinctAggregateModifier>) {
            const RegisterId arguments = ArgumentBlock(invocation_id);
            if (auto emitted = EmitArguments(services, invocation, arguments, source);
                !emitted.has_value()) {
              return emitted;
            }
            auto inserted =
                ConvertProgramResult(input_.builder.EmitInsertRelation(
                                         AssumeValue(state.relation), arguments, 1,
                                         RelationInsertMode::kKeepExisting, AssumeValue(next)),
                                     "unable to emit aggregate DISTINCT membership");
            if (!inserted.has_value()) {
              return std::unexpected(std::move(inserted.error()));
            }
            return StepDirect(invocation_id, runtime, arguments);
          } else if constexpr (std::is_same_v<T, OrderedAggregateModifier>) {
            if (auto emitted = EmitOrderedRecord(services, invocation, state.record_first,
                                                 state.argument_reuses_single_order_key, source);
                !emitted.has_value()) {
              return emitted;
            }
            return Append(InsertSorterInstruction{
                .sorter = AssumeValue(state.sorter),
                .first_value = state.record_first,
                .value_count = state.record_field_count,
            });
          } else if constexpr (std::is_same_v<T, DistinctOrderedAggregateModifier>) {
            if (auto emitted =
                    EmitOrderedRecord(services, invocation, state.record_first, false, source);
                !emitted.has_value()) {
              return emitted;
            }
            const RegisterId argument{state.record_first.value() + state.order_key_count};
            auto inserted =
                ConvertProgramResult(input_.builder.EmitInsertRelation(
                                         AssumeValue(state.relation), argument, 1,
                                         RelationInsertMode::kKeepExisting, AssumeValue(next)),
                                     "unable to emit ordered aggregate DISTINCT membership");
            if (!inserted.has_value()) {
              return std::unexpected(std::move(inserted.error()));
            }
            return Append(InsertSorterInstruction{
                .sorter = AssumeValue(state.sorter),
                .first_value = state.record_first,
                .value_count = state.record_field_count,
            });
          } else {
            static_assert(std::is_same_v<T, UniqueOrderedAggregateModifier>);
            if (auto emitted =
                    EmitOrderedRecord(services, invocation, state.record_first, true, source);
                !emitted.has_value()) {
              return emitted;
            }
            auto inserted =
                ConvertProgramResult(input_.builder.EmitInsertRelation(
                                         AssumeValue(state.relation), state.record_first, 1,
                                         RelationInsertMode::kReplaceExisting, AssumeValue(next)),
                                     "unable to emit unique ordered aggregate insertion");
            if (!inserted.has_value()) {
              return std::unexpected(std::move(inserted.error()));
            }
            return {};
          }
        },
        runtime.storage);
    if (!emitted_storage.has_value()) {
      return emitted_storage;
    }

    if (next.has_value()) {
      return BindLabel(*next);
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> ReadSorterArguments(BoundAggregateInvocationId invocation_id,
                                                         SorterId sorter,
                                                         std::uint32_t order_key_count,
                                                         bool argument_reuses_single_order_key) {
    const BoundAggregateInvocation& invocation = input_.invocations[invocation_id.value()];
    const RegisterId arguments = ArgumentBlock(invocation_id);
    for (std::size_t index = 0; index < invocation.arguments.size(); ++index) {
      const std::uint32_t field = argument_reuses_single_order_key
                                      ? 0U
                                      : order_key_count + static_cast<std::uint32_t>(index);
      if (auto read = Append(ReadSorterFieldInstruction{
              .sorter = sorter,
              .field = field,
              .output = RegisterId{arguments.value() + static_cast<std::uint32_t>(index)},
          });
          !read.has_value()) {
        return read;
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> DrainSorter(BoundAggregateInvocationId invocation_id,
                                                 SorterId sorter, std::uint32_t order_key_count,
                                                 bool argument_reuses_single_order_key) {
    auto empty = CreateLabel();
    auto row = CreateLabel();
    if (!empty.has_value()) {
      return std::unexpected(std::move(empty.error()));
    }
    if (!row.has_value()) {
      return std::unexpected(std::move(row.error()));
    }
    auto rewound = ConvertProgramResult(input_.builder.EmitRewindSorter(sorter, *empty),
                                        "unable to emit aggregate ordering rewind");
    if (!rewound.has_value()) {
      return std::unexpected(std::move(rewound.error()));
    }
    if (auto bound = BindLabel(*row); !bound.has_value()) {
      return bound;
    }
    if (auto read = ReadSorterArguments(invocation_id, sorter, order_key_count,
                                        argument_reuses_single_order_key);
        !read.has_value()) {
      return read;
    }
    if (auto stepped = Append(StepAggregateInstruction{
            .aggregate = Aggregate(invocation_id),
            .first_argument = ArgumentBlock(invocation_id),
            .effect_output = std::nullopt,
        });
        !stepped.has_value()) {
      return stepped;
    }
    auto advanced = ConvertProgramResult(input_.builder.EmitNextSorter(sorter, *row),
                                         "unable to emit aggregate ordering advance");
    if (!advanced.has_value()) {
      return std::unexpected(std::move(advanced.error()));
    }
    return BindLabel(*empty);
  }

  [[nodiscard]] LoweringResult<void> DrainRelation(BoundAggregateInvocationId invocation_id,
                                                   RelationId relation) {
    auto empty = CreateLabel();
    auto row = CreateLabel();
    if (!empty.has_value()) {
      return std::unexpected(std::move(empty.error()));
    }
    if (!row.has_value()) {
      return std::unexpected(std::move(row.error()));
    }
    auto rewound = ConvertProgramResult(input_.builder.EmitRewindRelation(relation, *empty),
                                        "unable to emit unique aggregate ordering rewind");
    if (!rewound.has_value()) {
      return std::unexpected(std::move(rewound.error()));
    }
    if (auto bound = BindLabel(*row); !bound.has_value()) {
      return bound;
    }
    if (auto read = Append(ReadRelationFieldInstruction{
            .relation = relation,
            .field = 0,
            .output = ArgumentBlock(invocation_id),
        });
        !read.has_value()) {
      return read;
    }
    if (auto stepped = Append(StepAggregateInstruction{
            .aggregate = Aggregate(invocation_id),
            .first_argument = ArgumentBlock(invocation_id),
            .effect_output = std::nullopt,
        });
        !stepped.has_value()) {
      return stepped;
    }
    auto advanced = ConvertProgramResult(input_.builder.EmitNextRelation(relation, *row),
                                         "unable to emit unique aggregate ordering advance");
    if (!advanced.has_value()) {
      return std::unexpected(std::move(advanced.error()));
    }
    return BindLabel(*empty);
  }

  const AggregateModifierInput& input_;
};

}  // namespace

LoweringResult<void> EmitAggregateModifierOpen(const AggregateModifierInput& input) {
  return AggregateModifierEmitter(input).Open();
}

LoweringResult<void> EmitAggregateModifierSteps(const AggregateModifierInput& input,
                                                AggregateModifierServices& services,
                                                AggregateExpressionSource source,
                                                AggregateRowKind row_kind) {
  return AggregateModifierEmitter(input).Steps(services, source, row_kind);
}

LoweringResult<void> EmitAggregateModifierFinalization(const AggregateModifierInput& input) {
  return AggregateModifierEmitter(input).Finalize();
}

LoweringResult<void> EmitAggregateModifierReset(const AggregateModifierInput& input) {
  return AggregateModifierEmitter(input).Reset();
}

LoweringResult<void> EmitAggregateModifierClose(const AggregateModifierInput& input) {
  return AggregateModifierEmitter(input).Close();
}

}  // namespace modern_sqlite::lowering_internal
