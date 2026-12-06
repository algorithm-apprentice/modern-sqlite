#include "grouped_aggregate_lowering.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <variant>

namespace modern_sqlite::lowering_internal {
namespace {

class GroupedAggregateEmitter final {
 public:
  GroupedAggregateEmitter(const GroupedAggregateInput& input,
                          GroupedAggregateServices& services) noexcept
      : input_(input), services_(services) {
    assert(!input_.program.group_by.empty());
    assert(!input_.stops_after_output || input_.may_stop_early);
    assert(input_.representative_registers.size() == input_.program.representative_leaves.size());
    assert(input_.retained_leaves.size() == input_.retained_leaf_registers.size());
  }

  [[nodiscard]] LoweringResult<void> Initialize() {
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = input_.zero_constant,
            .output = input_.has_group_register,
        });
        !loaded.has_value()) {
      return loaded;
    }
    for (std::size_t index = 0; index < input_.program.group_by.size(); ++index) {
      if (auto loaded = Append(LoadConstantInstruction{
              .constant = input_.zero_constant,
              .output = PreviousGroup(index),
          });
          !loaded.has_value()) {
        return loaded;
      }
    }
    for (const RegisterId representative : input_.representative_registers) {
      if (auto loaded = Append(LoadConstantInstruction{
              .constant = input_.zero_constant,
              .output = representative,
          });
          !loaded.has_value()) {
        return loaded;
      }
    }
    if (input_.representative_controller.has_value()) {
      if (auto loaded = Append(LoadConstantInstruction{
              .constant = input_.representative_controller->replace_constant,
              .output = input_.representative_controller->replace_register,
          });
          !loaded.has_value()) {
        return loaded;
      }
    }
    if (const auto* sorted = std::get_if<SortedGroupMode>(&input_.mode); sorted != nullptr) {
      if (auto opened = Append(OpenSorterInstruction{.sorter = sorted->sorter});
          !opened.has_value()) {
        return opened;
      }
    }
    return services_.OpenGroupedAggregateInvocations();
  }

  [[nodiscard]] LoweringResult<void> EmitRow() {
    if (const auto* sorted = std::get_if<SortedGroupMode>(&input_.mode); sorted != nullptr) {
      return InsertSortedRow(*sorted);
    }
    if (auto keys = EmitGroupKeys(AggregateExpressionSource::AccessRow, input_.current_group_first);
        !keys.has_value()) {
      return keys;
    }
    return ConsumeCurrentRow(AggregateExpressionSource::AccessRow);
  }

  [[nodiscard]] LoweringResult<void> Complete() {
    if (const auto* sorted = std::get_if<SortedGroupMode>(&input_.mode); sorted != nullptr) {
      return DrainSortedRows(*sorted);
    }
    return FinishActiveGroup(std::nullopt);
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

  [[nodiscard]] RegisterId CurrentGroup(std::size_t index) const noexcept {
    return RegisterId{input_.current_group_first.value() + static_cast<std::uint32_t>(index)};
  }

  [[nodiscard]] RegisterId PreviousGroup(std::size_t index) const noexcept {
    return RegisterId{input_.previous_group_first.value() + static_cast<std::uint32_t>(index)};
  }

  [[nodiscard]] LoweringResult<void> EmitGroupKeys(AggregateExpressionSource source,
                                                   RegisterId first) {
    for (std::size_t index = 0; index < input_.program.group_by.size(); ++index) {
      if (auto emitted = services_.EmitAggregateExpression(
              input_.program.group_by[index].expression,
              RegisterId{first.value() + static_cast<std::uint32_t>(index)}, source);
          !emitted.has_value()) {
        return emitted;
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> CopyCurrentGroup() {
    for (std::size_t index = 0; index < input_.program.group_by.size(); ++index) {
      if (auto copied = Append(CopyInstruction{
              .input = CurrentGroup(index),
              .output = PreviousGroup(index),
          });
          !copied.has_value()) {
        return copied;
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> CompareCurrentGroup(Label changed) {
    for (std::size_t index = 0; index < input_.program.group_by.size(); ++index) {
      const BoundCollationId collation = input_.program.group_by[index].collation;
      assert(collation.value() < input_.collation_symbols.size());
      if (auto compared = Append(CompareInstruction{
              .comparison = SqlComparison::kIs,
              .affinity = TypeAffinity::kNone,
              .collation = input_.collation_symbols[collation.value()],
              .left = PreviousGroup(index),
              .right = CurrentGroup(index),
              .output = input_.comparison_register,
          });
          !compared.has_value()) {
        return compared;
      }
      if (auto jumped = EmitJumpIf(input_.comparison_register, JumpCondition::kIfFalse, changed);
          !jumped.has_value()) {
        return jumped;
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> CaptureRepresentative(AggregateExpressionSource source) {
    for (std::size_t index = 0; index < input_.program.representative_leaves.size(); ++index) {
      if (auto emitted =
              services_.EmitAggregateExpression(input_.program.representative_leaves[index],
                                                input_.representative_registers[index], source);
          !emitted.has_value()) {
        return emitted;
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> StepAggregates(AggregateExpressionSource source,
                                                    bool first_row) {
    if (auto stepped = services_.StepGroupedAggregateInvocations(source, first_row);
        !stepped.has_value()) {
      return stepped;
    }

    if (input_.program.representative_leaves.empty()) {
      return {};
    }
    if (!input_.representative_controller.has_value() ||
        !input_.representative_controller->active) {
      return first_row ? CaptureRepresentative(source) : LoweringResult<void>{};
    }

    auto keep = CreateLabel();
    if (!keep.has_value()) {
      return std::unexpected(std::move(keep.error()));
    }
    if (auto compared = Append(CompareInstruction{
            .comparison = SqlComparison::kEqual,
            .affinity = TypeAffinity::kNone,
            .collation = input_.binary_collation,
            .left = input_.representative_controller->effect_register,
            .right = input_.representative_controller->replace_register,
            .output = input_.comparison_register,
        });
        !compared.has_value()) {
      return compared;
    }
    if (auto jumped = EmitJumpIf(input_.comparison_register, JumpCondition::kIfFalse, *keep);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto captured = CaptureRepresentative(source); !captured.has_value()) {
      return captured;
    }
    return BindLabel(*keep);
  }

  [[nodiscard]] LoweringResult<void> StartFirstGroup(AggregateExpressionSource source) {
    if (auto copied = CopyCurrentGroup(); !copied.has_value()) {
      return copied;
    }
    if (auto stepped = StepAggregates(source, true); !stepped.has_value()) {
      return stepped;
    }
    return Append(LoadConstantInstruction{
        .constant = input_.one_constant,
        .output = input_.has_group_register,
    });
  }

  [[nodiscard]] bool OutputMayContinue() const noexcept {
    return !input_.stops_after_output || input_.program.having.has_value();
  }

  [[nodiscard]] LoweringResult<void> StopAtCompletedGroup(bool source_row_active) {
    if (auto closed = services_.CloseGroupedAggregateInvocations(); !closed.has_value()) {
      return closed;
    }
    if (const auto* sorted = std::get_if<SortedGroupMode>(&input_.mode); sorted != nullptr) {
      if (auto closed = Append(CloseSorterInstruction{.sorter = sorted->sorter});
          !closed.has_value()) {
        return closed;
      }
    }
    return services_.EmitGroupedEarlyStopCompletion(source_row_active);
  }

  [[nodiscard]] LoweringResult<void> ConsumeCurrentRow(AggregateExpressionSource source) {
    auto first = CreateLabel();
    auto changed = CreateLabel();
    auto continue_group = CreateLabel();
    auto done = CreateLabel();
    std::optional<Label> stopped;
    if (!first.has_value()) {
      return std::unexpected(std::move(first.error()));
    }
    if (!changed.has_value()) {
      return std::unexpected(std::move(changed.error()));
    }
    if (!continue_group.has_value()) {
      return std::unexpected(std::move(continue_group.error()));
    }
    if (!done.has_value()) {
      return std::unexpected(std::move(done.error()));
    }
    if (input_.may_stop_early) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      stopped = *label;
    }

    if (auto jumped = EmitJumpIf(input_.has_group_register, JumpCondition::kIfFalse, *first);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto compared = CompareCurrentGroup(*changed); !compared.has_value()) {
      return compared;
    }
    if (auto stepped = StepAggregates(source, false); !stepped.has_value()) {
      return stepped;
    }
    if (auto jumped = EmitJump(*done); !jumped.has_value()) {
      return jumped;
    }

    if (auto bound = BindLabel(*changed); !bound.has_value()) {
      return bound;
    }
    if (auto finalized = services_.FinalizeGroupedAggregateInvocations(); !finalized.has_value()) {
      return finalized;
    }
    if (auto output = services_.EmitCompletedGroupedAggregate(GroupedCompletionTargets{
            .skipped = *continue_group,
            .stopped = stopped.value_or(*continue_group),
        });
        !output.has_value()) {
      return output;
    }
    if (auto bound = BindLabel(*continue_group); !bound.has_value()) {
      return bound;
    }
    if (OutputMayContinue()) {
      if (auto reset = services_.ResetGroupedAggregateInvocations(); !reset.has_value()) {
        return reset;
      }
      if (auto copied = CopyCurrentGroup(); !copied.has_value()) {
        return copied;
      }
      if (auto stepped = StepAggregates(source, true); !stepped.has_value()) {
        return stepped;
      }
      if (auto jumped = EmitJump(*done); !jumped.has_value()) {
        return jumped;
      }
    }

    if (stopped.has_value()) {
      if (auto bound = BindLabel(*stopped); !bound.has_value()) {
        return bound;
      }
      if (auto stopped_result =
              StopAtCompletedGroup(source == AggregateExpressionSource::AccessRow);
          !stopped_result.has_value()) {
        return stopped_result;
      }
    }

    if (auto bound = BindLabel(*first); !bound.has_value()) {
      return bound;
    }
    if (auto started = StartFirstGroup(source); !started.has_value()) {
      return started;
    }
    return BindLabel(*done);
  }

  [[nodiscard]] LoweringResult<void> InsertSortedRow(const SortedGroupMode& sorted) {
    if (auto keys = EmitGroupKeys(AggregateExpressionSource::AccessRow, sorted.record_first);
        !keys.has_value()) {
      return keys;
    }
    const auto key_count = static_cast<std::uint32_t>(input_.program.group_by.size());
    for (std::size_t index = 0; index < input_.retained_leaves.size(); ++index) {
      if (auto emitted =
              services_.EmitAggregateExpression(input_.retained_leaves[index],
                                                RegisterId{sorted.record_first.value() + key_count +
                                                           static_cast<std::uint32_t>(index)},
                                                AggregateExpressionSource::AccessRow);
          !emitted.has_value()) {
        return emitted;
      }
    }
    return Append(InsertSorterInstruction{
        .sorter = sorted.sorter,
        .first_value = sorted.record_first,
        .value_count = static_cast<std::uint32_t>(input_.program.group_by.size() +
                                                  input_.retained_leaves.size()),
    });
  }

  [[nodiscard]] LoweringResult<void> ReadSortedRow(SorterId sorter) {
    for (std::size_t index = 0; index < input_.program.group_by.size(); ++index) {
      if (auto read = Append(ReadSorterFieldInstruction{
              .sorter = sorter,
              .field = static_cast<std::uint32_t>(index),
              .output = CurrentGroup(index),
          });
          !read.has_value()) {
        return read;
      }
    }
    const auto key_count = static_cast<std::uint32_t>(input_.program.group_by.size());
    for (std::size_t index = 0; index < input_.retained_leaf_registers.size(); ++index) {
      if (auto read = Append(ReadSorterFieldInstruction{
              .sorter = sorter,
              .field = key_count + static_cast<std::uint32_t>(index),
              .output = input_.retained_leaf_registers[index],
          });
          !read.has_value()) {
        return read;
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> FinishActiveGroup(std::optional<SorterId> close_sorter) {
    auto no_group = CreateLabel();
    auto close_active = CreateLabel();
    auto finish = CreateLabel();
    if (!no_group.has_value()) {
      return std::unexpected(std::move(no_group.error()));
    }
    if (!close_active.has_value()) {
      return std::unexpected(std::move(close_active.error()));
    }
    if (!finish.has_value()) {
      return std::unexpected(std::move(finish.error()));
    }
    std::optional<Label> stopped;
    if (input_.may_stop_early) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      stopped = *label;
    }

    if (auto jumped = EmitJumpIf(input_.has_group_register, JumpCondition::kIfFalse, *no_group);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto finalized = services_.FinalizeGroupedAggregateInvocations(); !finalized.has_value()) {
      return finalized;
    }
    if (auto output = services_.EmitCompletedGroupedAggregate(GroupedCompletionTargets{
            .skipped = *close_active,
            .stopped = stopped.value_or(*close_active),
        });
        !output.has_value()) {
      return output;
    }
    if (OutputMayContinue()) {
      if (auto bound = BindLabel(*close_active); !bound.has_value()) {
        return bound;
      }
      if (auto closed = services_.CloseGroupedAggregateInvocations(); !closed.has_value()) {
        return closed;
      }
      if (auto jumped = EmitJump(*finish); !jumped.has_value()) {
        return jumped;
      }
    }
    if (auto bound = BindLabel(*no_group); !bound.has_value()) {
      return bound;
    }
    if (auto finalized = services_.FinalizeGroupedAggregateInvocations(); !finalized.has_value()) {
      return finalized;
    }
    if (auto closed = services_.CloseGroupedAggregateInvocations(); !closed.has_value()) {
      return closed;
    }
    if (auto bound = BindLabel(*finish); !bound.has_value()) {
      return bound;
    }
    if (close_sorter.has_value()) {
      if (auto closed = Append(CloseSorterInstruction{.sorter = *close_sorter});
          !closed.has_value()) {
        return closed;
      }
    }
    if (auto completed = services_.EmitGroupedOutputCompletion(); !completed.has_value()) {
      return completed;
    }
    if (stopped.has_value()) {
      if (!OutputMayContinue()) {
        if (auto bound = BindLabel(*close_active); !bound.has_value()) {
          return bound;
        }
      }
      if (auto bound = BindLabel(*stopped); !bound.has_value()) {
        return bound;
      }
      return StopAtCompletedGroup(false);
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> DrainSortedRows(const SortedGroupMode& sorted) {
    auto empty = CreateLabel();
    auto row = CreateLabel();
    if (!empty.has_value()) {
      return std::unexpected(std::move(empty.error()));
    }
    if (!row.has_value()) {
      return std::unexpected(std::move(row.error()));
    }
    auto rewound = ConvertProgramResult(input_.builder.EmitRewindSorter(sorted.sorter, *empty),
                                        "unable to emit grouped sorter rewind");
    if (!rewound.has_value()) {
      return std::unexpected(std::move(rewound.error()));
    }
    if (auto bound = BindLabel(*row); !bound.has_value()) {
      return bound;
    }
    if (auto read = ReadSortedRow(sorted.sorter); !read.has_value()) {
      return read;
    }
    if (auto consumed = ConsumeCurrentRow(AggregateExpressionSource::SortedRow);
        !consumed.has_value()) {
      return consumed;
    }
    auto advanced = ConvertProgramResult(input_.builder.EmitNextSorter(sorted.sorter, *row),
                                         "unable to emit grouped sorter advance");
    if (!advanced.has_value()) {
      return std::unexpected(std::move(advanced.error()));
    }
    if (auto finished = FinishActiveGroup(sorted.sorter); !finished.has_value()) {
      return finished;
    }
    if (auto bound = BindLabel(*empty); !bound.has_value()) {
      return bound;
    }
    return FinishActiveGroup(sorted.sorter);
  }

  const GroupedAggregateInput& input_;
  GroupedAggregateServices& services_;
};

}  // namespace

LoweringResult<void> EmitGroupedAggregateInitialization(const GroupedAggregateInput& input,
                                                        GroupedAggregateServices& services) {
  return GroupedAggregateEmitter(input, services).Initialize();
}

LoweringResult<void> EmitGroupedAggregateRow(const GroupedAggregateInput& input,
                                             GroupedAggregateServices& services) {
  return GroupedAggregateEmitter(input, services).EmitRow();
}

LoweringResult<void> EmitGroupedAggregateCompletion(const GroupedAggregateInput& input,
                                                    GroupedAggregateServices& services) {
  return GroupedAggregateEmitter(input, services).Complete();
}

}  // namespace modern_sqlite::lowering_internal
