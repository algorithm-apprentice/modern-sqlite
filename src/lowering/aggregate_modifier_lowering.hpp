#ifndef MODERN_SQLITE_SRC_LOWERING_AGGREGATE_MODIFIER_LOWERING_HPP_
#define MODERN_SQLITE_SRC_LOWERING_AGGREGATE_MODIFIER_LOWERING_HPP_

#include <cstdint>
#include <optional>
#include <span>
#include <variant>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "plan_lowering_internal.hpp"

namespace modern_sqlite::lowering_internal {

enum class AggregateRowKind : std::uint8_t {
  Global,
  FirstGroupRow,
  SubsequentGroupRow,
};

struct DirectAggregateModifier {};

struct DistinctAggregateModifier {
  std::optional<RelationId> relation{};
};

struct OrderedAggregateModifier {
  RegisterId record_first{0};
  std::uint32_t order_key_count = 0;
  std::uint32_t record_field_count = 0;
  bool argument_reuses_single_order_key = false;
  std::optional<SorterId> sorter{};
};

struct DistinctOrderedAggregateModifier {
  RegisterId record_first{0};
  std::uint32_t order_key_count = 0;
  std::uint32_t record_field_count = 0;
  std::optional<RelationId> relation{};
  std::optional<SorterId> sorter{};
};

struct UniqueOrderedAggregateModifier {
  RegisterId record_first{0};
  std::uint32_t order_key_count = 0;
  std::uint32_t record_field_count = 0;
  std::optional<RelationId> relation{};
};

using AggregateModifierStorage =
    std::variant<DirectAggregateModifier, DistinctAggregateModifier, OrderedAggregateModifier,
                 DistinctOrderedAggregateModifier, UniqueOrderedAggregateModifier>;

struct AggregateModifierRuntime {
  AggregateModifierStorage storage = DirectAggregateModifier{};
  bool representative_controller = false;
};

struct GlobalSeenRowTracking {
  RegisterId seen_row_register{0};
  ConstantId zero_constant{0};
  ConstantId keep_constant{0};
  bool filtered_controller_defaults = false;
};

struct AggregateRepresentativeConfig {
  RegisterId effect_register{0};
  ConstantId replace_constant{0};
  std::optional<ConstantId> keep_constant{};
};

class AggregateModifierServices {
 public:
  virtual ~AggregateModifierServices() = default;

  [[nodiscard]] virtual LoweringResult<void> EmitAggregateExpression(
      BoundExpressionId id, RegisterId destination, AggregateExpressionSource source) = 0;
  [[nodiscard]] virtual LoweringResult<void> EmitAggregatePredicate(
      BoundExpressionId id, Label rejected, AggregateExpressionSource source) = 0;
};

struct AggregateModifierInput {
  ProgramBuilder& builder;
  LoweringErrorSlot& error_slot;
  const BoundAggregateProgram& program;
  std::span<const BoundAggregateInvocation> invocations{};
  std::span<const std::optional<AggregateId>> aggregates{};
  std::span<const std::optional<RegisterId>> argument_blocks{};
  std::span<const std::optional<RegisterId>> result_registers{};
  std::span<const std::optional<AggregateModifierRuntime>> runtimes{};
  std::optional<AggregateRepresentativeConfig> representative{};
  std::optional<GlobalSeenRowTracking> global_seen_row{};
};

[[nodiscard]] LoweringResult<void> EmitAggregateModifierOpen(const AggregateModifierInput& input);
[[nodiscard]] LoweringResult<void> EmitAggregateModifierSteps(const AggregateModifierInput& input,
                                                              AggregateModifierServices& services,
                                                              AggregateExpressionSource source,
                                                              AggregateRowKind row_kind);
[[nodiscard]] LoweringResult<void> EmitAggregateModifierFinalization(
    const AggregateModifierInput& input);
[[nodiscard]] LoweringResult<void> EmitAggregateModifierReset(const AggregateModifierInput& input);
[[nodiscard]] LoweringResult<void> EmitAggregateModifierClose(const AggregateModifierInput& input);

}  // namespace modern_sqlite::lowering_internal

#endif  // MODERN_SQLITE_SRC_LOWERING_AGGREGATE_MODIFIER_LOWERING_HPP_
