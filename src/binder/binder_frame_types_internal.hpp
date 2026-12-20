#ifndef MODERN_SQLITE_SRC_BINDER_BINDER_FRAME_TYPES_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_BINDER_BINDER_FRAME_TYPES_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "binder_types_internal.hpp"

namespace modern_sqlite::binder_detail {

enum class ConstantSyntaxOrigin : std::uint8_t { Statement, Schema };

struct ScopedCteRestore {
  std::optional<std::size_t>& active;
  std::optional<std::size_t> previous;
  ~ScopedCteRestore() { active = previous; }
};

struct RecursiveCteAnalysis {
  std::size_t recursive_arm_count = 0;
  bool has_multi_ref_arm = false;
};

struct SourceQueryPreparation {
  const SelectStatement* syntax;
  PreparedQuerySources* prepared;
  std::size_t next_core = 0;
  std::size_t next_child = 0;
  std::optional<CteRef> cte{};
  bool entered = false;
  bool converted = false;
  bool wrapper_started = false;
  bool has_cte_state = false;
};

struct SourceCorePreparation {
  const QueryCore* syntax;
  PreparedSelectCore* prepared;
  const SelectStatement* tail = nullptr;
  const NativeValuesConstruction* values = nullptr;
  std::size_t next_from_subquery = 0;
  std::size_t next_chunk = 0;
  std::size_t next_child = 0;
  bool entered = false;
  bool omit_group = false;
  bool chunk_entered = false;
  bool allow_recursive_from = false;
};

struct SourceExpressionPreparation {
  ExpressionId syntax;
  std::size_t next_child = 0;
};

struct SourceRowPreparation {
  std::span<const ExpressionId> expressions;
  std::size_t next_child = 0;
};

using SourcePreparationFrame = std::variant<SourceQueryPreparation, SourceCorePreparation,
                                            SourceExpressionPreparation, SourceRowPreparation>;

using SourcePreparationStep = BindExpected<std::optional<SourcePreparationFrame>>;

struct RestoreMode {
  bool& mode;
  bool previous;
  ~RestoreMode() { mode = previous; }
};

struct HavingTransfer {
  BoundExpressionId expression{0};
  bool replaced_with_one = false;
};

enum class BindingPhase : std::uint8_t {
  Enter,
  Parenthesized,
  UnaryOperand,
  BinaryLeft,
  BinaryRight,
  BinaryEscape,
  NameNullOperand,
  NameIsRight,
  NameIsLeft,
  CollationOperand,
  CastOperand,
  NullTestOperand,
  BetweenOperand,
  BetweenLow,
  BetweenHigh,
  CaseChildren,
  RaiseMessage,
  MembershipOperand,
  MembershipValues,
  ScalarArguments,
  LazyArguments,
  LikelihoodOperand,
  LikelihoodArguments,
  InvalidArguments,
  AggregateArguments,
  AggregateOrdering,
  AggregateFilter,
};

struct AggregateBindingWork {
  BindingArenaCheckpoint checkpoint{};
  std::size_t capture_prefix = 0;
  BindScope argument_scope{};
  BindScope modifier_scope{};
  bool discarded_local_order = false;
  std::vector<BoundOrderingTerm> order_by{};
  std::optional<BoundExpressionId> filter{};
};

inline constexpr std::uint32_t kNoAggregateWork = std::numeric_limits<std::uint32_t>::max();

struct BindingFrame {
  ExpressionId syntax;
  BindScope scope;
  BindingPhase phase = BindingPhase::Enter;
  BoundExpressionId left{0};
  std::size_t next_argument = 0;
  std::vector<BoundExpressionId> arguments{};
  DecodedNamePart name{};
  const ScalarFunction* scalar = nullptr;
  SpecialScalarKind special = SpecialScalarKind::None;
  InSyntaxForm membership = InSyntaxForm::List;
  std::optional<double> probability{};
  bool wrong_arity = false;
  bool children_have_function = false;
  bool nonvalue_child = false;
  const AggregateFunction* aggregate = nullptr;
  std::uint32_t aggregate_work_index = kNoAggregateWork;
};

struct AggregateWorkStorage {
  std::optional<AggregateBindingWork> primary{};
  std::vector<AggregateBindingWork> overflow{};

  [[nodiscard]] std::uint32_t depth() const noexcept {
    return primary.has_value() ? static_cast<std::uint32_t>(1U + overflow.size()) : 0U;
  }

  [[nodiscard]] std::pair<std::uint32_t, AggregateBindingWork&> Push() {
    if (!primary.has_value()) {
      return {0U, primary.emplace(AggregateBindingWork{})};
    }
    const auto index = static_cast<std::uint32_t>(1U + overflow.size());
    overflow.push_back(AggregateBindingWork{});
    return {index, overflow.back()};
  }

  [[nodiscard]] AggregateBindingWork* Lookup(std::uint32_t index) noexcept {
    if (index == kNoAggregateWork) {
      return nullptr;
    }
    if (index == 0U) {
      return primary.has_value() ? &*primary : nullptr;
    }
    const std::size_t slot = static_cast<std::size_t>(index) - 1U;
    return slot < overflow.size() ? &overflow[slot] : nullptr;
  }

  void Truncate(std::uint32_t saved_depth) noexcept {
    if (saved_depth == 0U) {
      overflow.clear();
      primary.reset();
      return;
    }
    const std::size_t keep_overflow = static_cast<std::size_t>(saved_depth) - 1U;
    if (overflow.size() > keep_overflow) {
      overflow.resize(keep_overflow);
    }
  }
};

struct BindingChild {
  ExpressionId syntax;
  BindScope scope;
};

struct UnmaterializedQuery {};

struct SuppressedNameFailure {};

struct AbortedNameWalk {};

struct ColdBinderState {
  std::vector<ResolvedNamedWindow> active_named_windows;
  std::vector<PendingWindowInvocation> active_windows;
  std::vector<DeferredAggregateReplay> deferred_aggregate_replays;
  std::vector<DiscardedOrderBinding> discarded_order_bindings;
  std::vector<NativeValuesConstruction> values_constructions;
  std::vector<ValuesTypeInfoWork> values_type_info_work;
  std::vector<std::pair<TableId, ColumnId>> active_virtual_columns;
};

}  // namespace modern_sqlite::binder_detail

#endif  // MODERN_SQLITE_SRC_BINDER_BINDER_FRAME_TYPES_INTERNAL_HPP_
