#ifndef MODERN_SQLITE_SRC_LOWERING_GROUPED_AGGREGATE_LOWERING_HPP_
#define MODERN_SQLITE_SRC_LOWERING_GROUPED_AGGREGATE_LOWERING_HPP_

#include <optional>
#include <span>
#include <variant>

#include "aggregate_modifier_lowering.hpp"
#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "plan_lowering_internal.hpp"

namespace modern_sqlite::lowering_internal {

struct GroupedCompletionTargets {
  Label skipped;
  Label stopped;
};

struct OrderedGroupMode {};

struct SortedGroupMode {
  SorterId sorter{0};
  RegisterId record_first{0};
};

struct HashGroupMode {
  HashGroupId hash_group{0};
  RegisterId step_first{0};
  std::uint32_t step_value_count = 0;
  std::span<const RegisterId> aggregate_output_registers{};
};

using GroupedAggregateMode = std::variant<OrderedGroupMode, SortedGroupMode, HashGroupMode>;

struct GroupedRepresentativeController {
  RegisterId effect_register{0};
  RegisterId replace_register{0};
  ConstantId replace_constant{0};
  bool active = false;
};

class GroupedAggregateServices : public AggregateModifierServices {
 public:
  virtual ~GroupedAggregateServices() = default;

  [[nodiscard]] virtual LoweringResult<void> OpenGroupedAggregateInvocations() = 0;
  [[nodiscard]] virtual LoweringResult<void> StepGroupedAggregateInvocations(
      AggregateExpressionSource source, bool first_row) = 0;
  [[nodiscard]] virtual LoweringResult<void> FinalizeGroupedAggregateInvocations() = 0;
  [[nodiscard]] virtual LoweringResult<void> ResetGroupedAggregateInvocations() = 0;
  [[nodiscard]] virtual LoweringResult<void> CloseGroupedAggregateInvocations() = 0;
  [[nodiscard]] virtual LoweringResult<void> EmitCompletedGroupedAggregate(
      GroupedCompletionTargets targets) = 0;
  [[nodiscard]] virtual LoweringResult<void> EmitGroupedOutputCompletion() = 0;
  [[nodiscard]] virtual LoweringResult<void> EmitGroupedEarlyStopCompletion(
      bool source_row_active) = 0;
  [[nodiscard]] virtual LoweringResult<void> EmitHashGroupAggregateInputs(
      RegisterId first_aggregate_input) = 0;
};

struct GroupedAggregateInput {
  ProgramBuilder& builder;
  LoweringErrorSlot& error_slot;
  const BoundAggregateProgram& program;
  GroupedAggregateMode mode = OrderedGroupMode{};
  std::span<const SymbolId> collation_symbols{};
  std::span<const BoundExpressionId> retained_leaves{};
  std::span<const RegisterId> retained_leaf_registers{};
  std::span<const RegisterId> representative_registers{};
  RegisterId current_group_first{0};
  RegisterId previous_group_first{0};
  RegisterId has_group_register{0};
  RegisterId comparison_register{0};
  std::optional<GroupedRepresentativeController> representative_controller{};
  SymbolId binary_collation{0};
  ConstantId zero_constant{0};
  ConstantId one_constant{0};
  bool may_stop_early = false;
  bool stops_after_output = false;
  bool at_most_one_group = false;
};

[[nodiscard]] LoweringResult<void> EmitGroupedAggregateInitialization(
    const GroupedAggregateInput& input, GroupedAggregateServices& services);
[[nodiscard]] LoweringResult<void> EmitGroupedAggregateRow(const GroupedAggregateInput& input,
                                                           GroupedAggregateServices& services);
[[nodiscard]] LoweringResult<void> EmitGroupedAggregateCompletion(
    const GroupedAggregateInput& input, GroupedAggregateServices& services);

}  // namespace modern_sqlite::lowering_internal

#endif  // MODERN_SQLITE_SRC_LOWERING_GROUPED_AGGREGATE_LOWERING_HPP_
