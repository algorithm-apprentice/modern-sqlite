#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {
namespace {

[[nodiscard]] bool IsSupportedFrameBoundOrder(const WindowFrameSpec& frame) noexcept {
  const WindowFrameBoundKind start = frame.start.kind;
  const WindowFrameBoundKind end = frame.end.kind;
  if (start == WindowFrameBoundKind::kUnboundedFollowing ||
      end == WindowFrameBoundKind::kUnboundedPreceding) {
    return false;
  }
  if (start == WindowFrameBoundKind::kCurrentRow && end == WindowFrameBoundKind::kPreceding) {
    return false;
  }
  if (start == WindowFrameBoundKind::kFollowing &&
      (end == WindowFrameBoundKind::kPreceding || end == WindowFrameBoundKind::kCurrentRow)) {
    return false;
  }
  return true;
}

[[nodiscard]] const ResolvedNamedWindow* FindResolvedWindow(
    std::span<const ResolvedNamedWindow> windows, std::string_view name) noexcept {
  for (std::size_t index = windows.size(); index > 0U; --index) {
    if (CatalogNamesEqual(windows[index - 1U].name, name)) {
      return &windows[index - 1U];
    }
  }
  return nullptr;
}

struct PassThroughSlot {
  std::optional<BoundSourceLeafIdentity> leaf{};
  std::optional<BoundAggregateInvocationId> aggregate{};
  BoundExpressionId expression{0};
};

// Matches SQLite's pre-binding constant check (pParse == nullptr) for window frame offsets:
// accepts literals (excluding CURRENT_DATE/TIME/TIMESTAMP), bind parameters, and pure
// operator/CAST/COLLATE/BETWEEN/CASE/IN-list combinations; rejects functions, subqueries,
// and column identifiers.
[[nodiscard]] bool IsSyntaxConstantWindowOffset(const SyntaxTree& tree, ExpressionId root) {
  std::vector<ExpressionId> stack{root};
  while (!stack.empty()) {
    const ExpressionId current = stack.back();
    stack.pop_back();
    const bool ok = std::visit(
        [&](const auto& payload) -> bool {
          using Payload = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<Payload, LiteralExpression>) {
            return payload.kind != LiteralKind::kCurrentDate &&
                   payload.kind != LiteralKind::kCurrentTime &&
                   payload.kind != LiteralKind::kCurrentTimestamp;
          } else if constexpr (std::is_same_v<Payload, VariableExpression>) {
            return true;
          } else if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
            stack.push_back(payload.inner);
            return true;
          } else if constexpr (std::is_same_v<Payload, UnaryExpression> ||
                               std::is_same_v<Payload, CastExpression> ||
                               std::is_same_v<Payload, CollateExpression> ||
                               std::is_same_v<Payload, NullTestExpression>) {
            stack.push_back(payload.operand);
            return true;
          } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
            if (IsPatternOperation(payload.op)) {
              return false;
            }
            stack.push_back(payload.left);
            stack.push_back(payload.right);
            return true;
          } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
            stack.push_back(payload.operand);
            stack.push_back(payload.low);
            stack.push_back(payload.high);
            return true;
          } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
            if (payload.base.has_value()) {
              stack.push_back(*payload.base);
            }
            for (const CaseWhenClause& branch : payload.branches) {
              stack.push_back(branch.when);
              stack.push_back(branch.then);
            }
            if (payload.else_expression.has_value()) {
              stack.push_back(*payload.else_expression);
            }
            return true;
          } else if constexpr (std::is_same_v<Payload, InExpression>) {
            stack.push_back(payload.operand);
            for (const ExpressionId val : payload.values) {
              stack.push_back(val);
            }
            return true;
          } else {
            return false;
          }
        },
        tree.expression(current).payload);
    if (!ok) {
      return false;
    }
  }
  return true;
}

}  // namespace

std::optional<BoundWindowFunctionKind> StatementBinder::LookupBuiltinWindowFunction(
    std::string_view name) noexcept {
  if (NamesEqual(name, "row_number")) {
    return BoundWindowFunctionKind::kRowNumber;
  }
  if (NamesEqual(name, "rank")) {
    return BoundWindowFunctionKind::kRank;
  }
  if (NamesEqual(name, "dense_rank")) {
    return BoundWindowFunctionKind::kDenseRank;
  }
  if (NamesEqual(name, "percent_rank")) {
    return BoundWindowFunctionKind::kPercentRank;
  }
  if (NamesEqual(name, "cume_dist")) {
    return BoundWindowFunctionKind::kCumeDist;
  }
  if (NamesEqual(name, "ntile")) {
    return BoundWindowFunctionKind::kNtile;
  }
  if (NamesEqual(name, "first_value")) {
    return BoundWindowFunctionKind::kFirstValue;
  }
  if (NamesEqual(name, "last_value")) {
    return BoundWindowFunctionKind::kLastValue;
  }
  if (NamesEqual(name, "nth_value")) {
    return BoundWindowFunctionKind::kNthValue;
  }
  if (NamesEqual(name, "lag")) {
    return BoundWindowFunctionKind::kLag;
  }
  if (NamesEqual(name, "lead")) {
    return BoundWindowFunctionKind::kLead;
  }
  return std::nullopt;
}

bool StatementBinder::BuiltinWindowFunctionAcceptsArity(BoundWindowFunctionKind kind,
                                                        std::size_t arity) noexcept {
  switch (kind) {
    case BoundWindowFunctionKind::kRowNumber:
    case BoundWindowFunctionKind::kRank:
    case BoundWindowFunctionKind::kDenseRank:
    case BoundWindowFunctionKind::kPercentRank:
    case BoundWindowFunctionKind::kCumeDist:
      return arity == 0U;
    case BoundWindowFunctionKind::kNtile:
    case BoundWindowFunctionKind::kFirstValue:
    case BoundWindowFunctionKind::kLastValue:
      return arity == 1U;
    case BoundWindowFunctionKind::kNthValue:
      return arity == 2U;
    case BoundWindowFunctionKind::kLag:
    case BoundWindowFunctionKind::kLead:
      return arity >= 1U && arity <= 3U;
    case BoundWindowFunctionKind::kAggregate:
      return false;
  }
  return false;
}

BindExpected<void> StatementBinder::PrepareNamedWindows(const SelectCore& core) {
  active_named_windows_.clear();
  active_named_windows_.reserve(core.windows.size());
  for (const NamedWindowDefinition& def : core.windows) {
    auto name = Dequote(def.name);
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    const WindowSpecification& spec = def.specification;
    if (spec.frame.has_value() && !IsSupportedFrameBoundOrder(*spec.frame)) {
      return std::unexpected(BinderError(BindErrorCode::kAggregateMisuse, spec.frame->span,
                                         "unsupported frame specification"));
    }
    ResolvedNamedWindow resolved{
        .name = std::move(*name),
        .partition_by = spec.partition_by,
        .order_by = spec.order_by,
        .frame = spec.frame,
        .has_explicit_frame = spec.frame.has_value(),
    };
    if (spec.base_name.has_value()) {
      auto base_name = Dequote(*spec.base_name);
      if (!base_name.has_value()) {
        return std::unexpected(std::move(base_name.error()));
      }
      const ResolvedNamedWindow* base = FindResolvedWindow(active_named_windows_, *base_name);
      if (base == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::kAggregateMisuse, *spec.base_name,
                                           "no such window: " + *base_name));
      }
      if (!resolved.partition_by.empty()) {
        return std::unexpected(
            BinderError(BindErrorCode::kAggregateMisuse, spec.span,
                        "cannot override PARTITION clause of window: " + *base_name));
      }
      if (!base->order_by.empty() && !resolved.order_by.empty()) {
        return std::unexpected(
            BinderError(BindErrorCode::kAggregateMisuse, spec.span,
                        "cannot override ORDER BY clause of window: " + *base_name));
      }
      if (base->has_explicit_frame) {
        return std::unexpected(
            BinderError(BindErrorCode::kAggregateMisuse, spec.span,
                        "cannot override frame specification of window: " + *base_name));
      }
      resolved.partition_by = base->partition_by;
      if (resolved.order_by.empty()) {
        resolved.order_by = base->order_by;
      }
    }
    active_named_windows_.push_back(std::move(resolved));
  }
  return {};
}

BindExpected<BoundExpressionId> StatementBinder::BindWindowFunctionCall(
    const FunctionCallExpression& call, SourceSpan span, std::string_view name, BindScope scope) {
  assert(call.over.has_value());
  const bool has_wildcard = HasWildcardArgument(call);
  if (has_wildcard && (call.arguments.size() != 1U || !NamesEqual(name, "count"))) {
    return WrongArity(call.name.span, name);
  }
  const std::size_t argument_count = has_wildcard ? 0U : call.arguments.size();
  if (auto admitted = ValidateFunctionArgumentCount(argument_count, span, name);
      !admitted.has_value()) {
    return std::unexpected(std::move(admitted.error()));
  }
  if (call.distinct) {
    return RejectExpression(BindErrorCode::kAggregateMisuse, span,
                            "DISTINCT is not supported for window functions");
  }
  if (!call.order_by.empty() && argument_count != 0U) {
    return RejectExpression(
        BindErrorCode::kAggregateMisuse, span,
        "ORDER BY may not be used with non-aggregate " + std::string{name} + "()");
  }

  BoundWindowFunctionKind kind = BoundWindowFunctionKind::kAggregate;
  const AggregateFunction* aggregate_fn = nullptr;
  if (const auto builtin = LookupBuiltinWindowFunction(name); builtin.has_value()) {
    if (!BuiltinWindowFunctionAcceptsArity(*builtin, argument_count)) {
      return WrongArity(call.name.span, name);
    }
    if (call.filter.has_value()) {
      return RejectExpression(BindErrorCode::kAggregateMisuse, span,
                              "FILTER clause may only be used with aggregate window functions");
    }
    kind = *builtin;
  } else if (const AggregateFunction* resolved_agg = FindRegisteredAggregate(name, argument_count);
             resolved_agg != nullptr) {
    if (!resolved_agg->supports_window()) {
      return RejectExpression(BindErrorCode::kAggregateMisuse, span,
                              std::string{name} + "() may not be used as a window function");
    }
    aggregate_fn = resolved_agg;
  } else if (FindRegisteredScalar(name, argument_count) != nullptr ||
             SpecialScalarAcceptsArgumentCount(SelectSpecialScalar(name), name, argument_count)) {
    return RejectExpression(BindErrorCode::kAggregateMisuse, span,
                            std::string{name} + "() may not be used as a window function");
  } else if (AggregateFunctionNameExists(name) || FunctionNameExists(name) ||
             SelectSpecialScalar(name) != SpecialScalarKind::None) {
    return WrongArity(call.name.span, name);
  } else {
    return NoSuchFunction(call.name.span, name);
  }

  if (scope.windows != WindowPermission::kAllowed) {
    return RejectExpression(BindErrorCode::kAggregateMisuse, span,
                            "misuse of window function " + std::string{name} + "()");
  }

  // Resolve OVER specification (and optional base window chaining).
  if (!call.over.has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "window call missing OVER clause"));
  }
  const WindowSpecification& over = *call.over;
  std::vector<ExpressionId> partition_syntax;
  std::vector<OrderingTerm> order_syntax;
  WindowFrameUnits frame_units = WindowFrameUnits::kRange;
  WindowFrameBoundKind start_kind = WindowFrameBoundKind::kUnboundedPreceding;
  std::optional<ExpressionId> start_offset_syntax{};
  WindowFrameBoundKind end_kind = WindowFrameBoundKind::kCurrentRow;
  std::optional<ExpressionId> end_offset_syntax{};
  WindowFrameExclude exclude = WindowFrameExclude::kNoOthers;

  if (over.bare_name) {
    if (!over.base_name.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, span, "bare OVER missing window name"));
    }
    const SourceSpan base_span = *over.base_name;
    auto win_name = Dequote(base_span);
    if (!win_name.has_value()) {
      return std::unexpected(std::move(win_name.error()));
    }
    const ResolvedNamedWindow* found = FindResolvedWindow(active_named_windows_, *win_name);
    if (found == nullptr) {
      return RejectExpression(BindErrorCode::kAggregateMisuse, base_span,
                              "no such window: " + *win_name);
    }
    partition_syntax = found->partition_by;
    order_syntax = found->order_by;
    if (found->frame.has_value()) {
      frame_units = found->frame->units;
      start_kind = found->frame->start.kind;
      start_offset_syntax = found->frame->start.offset;
      end_kind = found->frame->end.kind;
      end_offset_syntax = found->frame->end.offset;
      exclude = found->frame->exclude;
    }
  } else {
    if (over.frame.has_value() && !IsSupportedFrameBoundOrder(*over.frame)) {
      return RejectExpression(BindErrorCode::kAggregateMisuse, over.frame->span,
                              "unsupported frame specification");
    }
    partition_syntax = over.partition_by;
    order_syntax = over.order_by;
    if (over.base_name.has_value()) {
      auto base_name = Dequote(*over.base_name);
      if (!base_name.has_value()) {
        return std::unexpected(std::move(base_name.error()));
      }
      const ResolvedNamedWindow* base = FindResolvedWindow(active_named_windows_, *base_name);
      if (base == nullptr) {
        return RejectExpression(BindErrorCode::kAggregateMisuse, *over.base_name,
                                "no such window: " + *base_name);
      }
      if (!partition_syntax.empty()) {
        return RejectExpression(BindErrorCode::kAggregateMisuse, over.span,
                                "cannot override PARTITION clause of window: " + *base_name);
      }
      if (!base->order_by.empty() && !order_syntax.empty()) {
        return RejectExpression(BindErrorCode::kAggregateMisuse, over.span,
                                "cannot override ORDER BY clause of window: " + *base_name);
      }
      if (base->has_explicit_frame) {
        return RejectExpression(BindErrorCode::kAggregateMisuse, over.span,
                                "cannot override frame specification of window: " + *base_name);
      }
      partition_syntax = base->partition_by;
      if (order_syntax.empty()) {
        order_syntax = base->order_by;
      }
    }
    if (over.frame.has_value()) {
      frame_units = over.frame->units;
      start_kind = over.frame->start.kind;
      start_offset_syntax = over.frame->start.offset;
      end_kind = over.frame->end.kind;
      end_offset_syntax = over.frame->end.offset;
      exclude = over.frame->exclude;
    }
  }

  if (frame_units == WindowFrameUnits::kRange &&
      (start_offset_syntax.has_value() || end_offset_syntax.has_value()) &&
      order_syntax.size() != 1U) {
    return RejectExpression(
        BindErrorCode::kAggregateMisuse, over.span,
        "RANGE with offset PRECEDING/FOLLOWING requires one ORDER BY expression");
  }

  // Coerce frame specification for ranking/navigation built-in window functions (SQLite window.c).
  const bool coerce_frame =
      kind == BoundWindowFunctionKind::kRowNumber || kind == BoundWindowFunctionKind::kRank ||
      kind == BoundWindowFunctionKind::kDenseRank ||
      kind == BoundWindowFunctionKind::kPercentRank || kind == BoundWindowFunctionKind::kCumeDist ||
      kind == BoundWindowFunctionKind::kNtile || kind == BoundWindowFunctionKind::kLag ||
      kind == BoundWindowFunctionKind::kLead;
  if (coerce_frame) {
    start_offset_syntax.reset();
    end_offset_syntax.reset();
    exclude = WindowFrameExclude::kNoOthers;
    frame_units = WindowFrameUnits::kRows;
    start_kind = WindowFrameBoundKind::kUnboundedPreceding;
    end_kind = WindowFrameBoundKind::kUnboundedFollowing;
  }

  // Bind inner expressions: aggregates allowed, nested windows prohibited.
  BindScope inner_scope = scope;
  inner_scope.windows = WindowPermission::kProhibited;

  bool contains_aggregate = false;
  bool references_aggregate = false;
  const auto absorb_aggregate_flags = [&](BoundExpressionId bound_id) {
    const ExpressionProperties props = Properties(bound_id);
    contains_aggregate = contains_aggregate || props.contains_aggregate;
    references_aggregate = references_aggregate || props.references_aggregate;
  };

  std::vector<BoundExpressionId> bound_arguments;
  if (!has_wildcard) {
    bound_arguments.reserve(call.arguments.size());
    for (const ExpressionId arg : call.arguments) {
      auto bound = BindExpression(arg, inner_scope);
      if (!bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      absorb_aggregate_flags(*bound);
      bound_arguments.push_back(*bound);
    }
  }

  std::optional<BoundAggregateFunctionId> bound_aggregate_fn;
  BindExpected<BoundCollationId> aggregate_collation = InternCollation("BINARY", span);
  if (!aggregate_collation.has_value()) {
    return std::unexpected(std::move(aggregate_collation.error()));
  }
  if (aggregate_fn != nullptr) {
    auto interned = InternAggregateFunction(*aggregate_fn, span);
    if (!interned.has_value()) {
      return std::unexpected(std::move(interned.error()));
    }
    bound_aggregate_fn = *interned;
    if (aggregate_fn->uses_collation() && !bound_arguments.empty()) {
      aggregate_collation = SelectFunctionCollation(bound_arguments, span);
      if (!aggregate_collation.has_value()) {
        return std::unexpected(std::move(aggregate_collation.error()));
      }
    }
  }

  std::vector<PendingWindowPartitionTerm> bound_partition;
  bound_partition.reserve(partition_syntax.size());
  for (const ExpressionId part_expr : partition_syntax) {
    auto bound = BindExpression(part_expr, inner_scope);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    absorb_aggregate_flags(*bound);
    const ExpressionProperties props = Properties(*bound);
    auto collation = props.collation.has_value()
                         ? BindExpected<BoundCollationId>{*props.collation}
                         : InternCollation("BINARY", tree_.expression(part_expr).span);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    if (auto required = RequireCollation(*collation, tree_.expression(part_expr).span);
        !required.has_value()) {
      return std::unexpected(std::move(required.error()));
    }
    bound_partition.push_back(PendingWindowPartitionTerm{
        .expression = *bound,
        .collation = *collation,
    });
  }

  std::vector<PendingWindowOrderTerm> bound_order;
  bound_order.reserve(order_syntax.size());
  for (const OrderingTerm& term : order_syntax) {
    auto bound = BindExpression(term.expression, inner_scope);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    absorb_aggregate_flags(*bound);
    const ExpressionProperties props = Properties(*bound);
    auto collation = props.collation.has_value() ? BindExpected<BoundCollationId>{*props.collation}
                                                 : InternCollation("BINARY", term.span);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    if (auto required = RequireCollation(*collation, term.span); !required.has_value()) {
      return std::unexpected(std::move(required.error()));
    }
    const SortOrder effective_order =
        term.order == SortOrder::kDescending ? SortOrder::kDescending : SortOrder::kAscending;
    const BoundNullPlacement null_placement =
        term.null_order == NullOrder::kFirst        ? BoundNullPlacement::kFirst
        : term.null_order == NullOrder::kLast       ? BoundNullPlacement::kLast
        : effective_order == SortOrder::kDescending ? BoundNullPlacement::kLast
                                                    : BoundNullPlacement::kFirst;
    bound_order.push_back(PendingWindowOrderTerm{
        .expression = *bound,
        .collation = *collation,
        .order = effective_order,
        .null_placement = null_placement,
    });
  }

  std::optional<BoundExpressionId> bound_filter;
  if (call.filter.has_value()) {
    auto bound = BindExpression(*call.filter, inner_scope);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    absorb_aggregate_flags(*bound);
    bound_filter = *bound;
  }

  const auto bind_frame_offset = [&](std::optional<ExpressionId> offset_syntax)
      -> BindExpected<std::optional<BoundExpressionId>> {
    if (!offset_syntax.has_value()) {
      return std::optional<BoundExpressionId>{};
    }
    const SourceSpan offset_span = tree_.expression(*offset_syntax).span;
    // Match SQLite window frame offset handling: non-constant frame offset expressions (including
    // column references, subqueries, and function calls) are replaced syntactically with NULL
    // before binding so empty inputs succeed and non-empty partitions raise the standard frame
    // offset error without touching parameter slots or name resolution.
    if (!IsSyntaxConstantWindowOffset(tree_, *offset_syntax)) {
      auto null_expr =
          AppendExpression(offset_span, BoundLiteralExpression{.value = SqlValue{}},
                           ExpressionProperties{}, ExpressionFlagSource::ExplicitProperties);
      if (!null_expr.has_value()) {
        return std::unexpected(std::move(null_expr.error()));
      }
      return std::optional<BoundExpressionId>{*null_expr};
    }
    const BindScope offset_scope{
        .source_columns = false,
        .result_aliases = false,
        .outer_names = false,
        .aggregates = AggregatePermission::kProhibited,
        .windows = WindowPermission::kProhibited,
        .requires_value = scope.requires_value,
    };
    auto bound = BindExpression(*offset_syntax, offset_scope);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    return std::optional<BoundExpressionId>{*bound};
  };

  auto bound_start_offset = bind_frame_offset(start_offset_syntax);
  if (!bound_start_offset.has_value()) {
    return std::unexpected(std::move(bound_start_offset.error()));
  }
  auto bound_end_offset = bind_frame_offset(end_offset_syntax);
  if (!bound_end_offset.has_value()) {
    return std::unexpected(std::move(bound_end_offset.error()));
  }

  if (active_windows_.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "window invocation count overflow"));
  }
  const auto window_index = static_cast<std::uint32_t>(active_windows_.size());
  ExpressionProperties properties = PropagatedExplicitProperties(bound_arguments);
  properties.contains_window = true;
  properties.contains_aggregate = properties.contains_aggregate || contains_aggregate;
  properties.references_aggregate = properties.references_aggregate || references_aggregate;
  active_windows_.push_back(PendingWindowInvocation{
      .span = span,
      .kind = kind,
      .aggregate_function = bound_aggregate_fn,
      .aggregate_collation = *aggregate_collation,
      .partition_by = std::move(bound_partition),
      .order_by = std::move(bound_order),
      .arguments = std::move(bound_arguments),
      .filter = bound_filter,
      .frame_units = frame_units,
      .start_kind = start_kind,
      .start_offset = *bound_start_offset,
      .end_kind = end_kind,
      .end_offset = *bound_end_offset,
      .exclude = exclude,
  });

  return AppendExpression(span,
                          BoundWindowCallExpression{
                              .invocation = window_index,
                              .owner = active_query_,
                          },
                          properties, ExpressionFlagSource::Syntax);
}

BindExpected<void> StatementBinder::RewriteWindowSelectCore(
    SelectQuantifier quantifier, std::optional<BoundExpressionId> pre_having_where,
    std::optional<BoundAggregateProgram> aggregate) {
  if (ActiveQuery().destination == BoundQueryDestination::kExists && !binding_only_ &&
      active_query_has_set_compound_) {
    const NameScopeView names = CurrentNameScope(BindScope{
        .source_columns = true,
        .result_aliases = false,
        .aggregates = AggregatePermission::kAllowed,
        .windows = WindowPermission::kAllowed,
        .requires_value = true,
    });
    if (auto validated = ValidateResultDefinitionsInSyntaxOrder(names); !validated.has_value()) {
      return validated;
    }
  }
  const BoundQueryId outer_query_id = active_query_;
  const std::size_t outer_core_index = active_core_;
  const bool has_single_core_order =
      ActiveQuery().core_count == 1U && !ActiveQuery().order_by.empty();

  const std::vector<PendingWindowInvocation> pending_windows = std::move(active_windows_);
  active_windows_.clear();
  active_named_windows_.clear();

  if (impl_->nested_queries.size() + 2U >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, {}, "bound query identity overflow"));
  }
  const BoundQueryId window_query_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = window_query_id,
      .parent = outer_query_id,
      .destination = BoundQueryDestination::kMaterialized,
  });
  const BoundQueryId input_query_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = input_query_id,
      .parent = window_query_id,
      .destination = BoundQueryDestination::kMaterialized,
  });

  const std::size_t input_core_index = impl_->query_cores.size();
  impl_->query_cores.emplace_back();
  core_metadata_.emplace_back();
  Query(input_query_id).core_begin = input_core_index;
  Query(input_query_id).core_count = 1U;

  // Identify local aggregate invocations and re-home them to input_query_id.
  std::unordered_set<std::uint32_t> local_aggregates;
  if (aggregate.has_value()) {
    local_aggregates.reserve(aggregate->invocations.size());
    for (const BoundAggregateInvocationId inv_id : aggregate->invocations) {
      local_aggregates.insert(inv_id.value());
      impl_->aggregate_invocations[inv_id.value()].owner = input_query_id;
    }
    for (BoundExpression& expr : impl_->expressions) {
      if (auto* call = std::get_if<BoundAggregateCallExpression>(&expr.payload);
          call != nullptr && local_aggregates.contains(call->invocation.value())) {
        call->owner = input_query_id;
      }
    }
  }

  // Pass A: collect deduplicated pass-through terminals referenced by outer expressions
  // (result_columns, single-core ORDER BY, and outer correlated subqueries).
  std::vector<PassThroughSlot> passthroughs;
  std::vector<BoundQueryId> outer_subqueries;
  std::unordered_set<std::uint32_t> visited_outer_subqueries;

  const auto find_or_add_leaf =
      [&](const BoundSourceLeafIdentity& identity,
          std::optional<BoundExpressionId> sample_expr) -> BindExpected<std::uint32_t> {
    for (std::size_t i = 0; i < passthroughs.size(); ++i) {
      if (passthroughs[i].leaf.has_value() && *passthroughs[i].leaf == identity) {
        return static_cast<std::uint32_t>(i);
      }
    }
    BoundExpressionId expr_id{0};
    if (sample_expr.has_value()) {
      expr_id = *sample_expr;
    } else if (identity.column.has_value()) {
      const BoundSourceColumn& col = impl_->source_columns[identity.column->value()];
      ExpressionProperties props{};
      props.affinity = col.affinity;
      if (!col.collation_name.empty()) {
        auto coll = InternCollation(col.collation_name, {});
        if (!coll.has_value()) {
          return std::unexpected(std::move(coll.error()));
        }
        props.collation = *coll;
      }
      auto created = AppendExpression({}, BoundColumnExpression{.column = *identity.column}, props,
                                      ExpressionFlagSource::ExplicitProperties);
      if (!created.has_value()) {
        return std::unexpected(std::move(created.error()));
      }
      expr_id = *created;
    } else {
      ExpressionProperties rowid_props{};
      rowid_props.affinity = TypeAffinity::kInteger;
      auto created = AppendExpression({}, BoundRowIdExpression{.source = identity.source},
                                      rowid_props, ExpressionFlagSource::ExplicitProperties);
      if (!created.has_value()) {
        return std::unexpected(std::move(created.error()));
      }
      expr_id = *created;
    }
    const auto slot = static_cast<std::uint32_t>(passthroughs.size());
    passthroughs.push_back(PassThroughSlot{.leaf = identity, .expression = expr_id});
    return slot;
  };

  const auto find_or_add_aggregate = [&](BoundAggregateInvocationId inv_id,
                                         BoundExpressionId sample_expr) -> std::uint32_t {
    for (std::size_t i = 0; i < passthroughs.size(); ++i) {
      if (passthroughs[i].aggregate.has_value() && *passthroughs[i].aggregate == inv_id) {
        return static_cast<std::uint32_t>(i);
      }
    }
    const auto slot = static_cast<std::uint32_t>(passthroughs.size());
    passthroughs.push_back(PassThroughSlot{.aggregate = inv_id, .expression = sample_expr});
    return slot;
  };

  std::unordered_set<std::uint32_t> collected_exprs;
  auto collect_outer_expression = [&](auto& self, BoundExpressionId root_id) -> BindExpected<void> {
    std::vector<BoundExpressionId> worklist{root_id};
    while (!worklist.empty()) {
      const BoundExpressionId cur_id = worklist.back();
      worklist.pop_back();
      if (!collected_exprs.insert(cur_id.value()).second) {
        continue;
      }
      const BoundExpression& expr = impl_->expressions[cur_id.value()];
      if (std::holds_alternative<BoundWindowCallExpression>(expr.payload)) {
        continue;
      }
      if (const auto identity = BoundSourceLeafIdentityOf(expr, impl_->source_columns);
          identity.has_value()) {
        if (OwnsActiveSource(identity->source)) {
          auto added = find_or_add_leaf(*identity, cur_id);
          if (!added.has_value()) {
            return std::unexpected(std::move(added.error()));
          }
        }
        continue;
      }
      if (const auto* agg_call = std::get_if<BoundAggregateCallExpression>(&expr.payload);
          agg_call != nullptr) {
        if (local_aggregates.contains(agg_call->invocation.value())) {
          static_cast<void>(find_or_add_aggregate(agg_call->invocation, cur_id));
        }
        continue;
      }
      const auto collect_subquery_tree = [&](auto& sub_self,
                                             BoundQueryId sub_id) -> BindExpected<void> {
        if (!visited_outer_subqueries.insert(sub_id.value()).second) {
          return {};
        }
        outer_subqueries.push_back(sub_id);
        const BoundQuery& sub = Query(sub_id);
        if (sub.recursive != nullptr) {
          if (auto r = sub_self(sub_self, sub.recursive->base_query); !r.has_value()) {
            return r;
          }
          if (auto r = sub_self(sub_self, sub.recursive->step_query); !r.has_value()) {
            return r;
          }
        }
        if (sub.window != nullptr) {
          if (auto r = sub_self(sub_self, sub.window->input_query); !r.has_value()) {
            return r;
          }
        }
        for (std::size_t c = 0; c < sub.core_count; ++c) {
          const BoundQueryCore& core = impl_->query_cores[sub.core_begin + c];
          if (const auto* sel = std::get_if<BoundSelectCore>(&core); sel != nullptr) {
            for (const BoundTableSource& src : sel->table_sources) {
              if (src.subquery.has_value()) {
                if (auto r = sub_self(sub_self, *src.subquery); !r.has_value()) {
                  return r;
                }
              }
              for (const BoundVirtualArgument& arg : src.virtual_arguments) {
                if (auto r = self(self, arg.expression); !r.has_value()) {
                  return r;
                }
              }
              if (src.on.has_value()) {
                if (auto r = self(self, *src.on); !r.has_value()) {
                  return r;
                }
              }
            }
            if (sel->where.has_value()) {
              if (auto r = self(self, *sel->where); !r.has_value()) {
                return r;
              }
            }
            for (const BoundResultColumn& col : sel->result_columns) {
              if (auto r = self(self, col.expression); !r.has_value()) {
                return r;
              }
            }
            if (sel->aggregate.has_value()) {
              for (const BoundGroupingTerm& grp : sel->aggregate->group_by) {
                if (auto r = self(self, grp.expression); !r.has_value()) {
                  return r;
                }
              }
              if (sel->aggregate->having.has_value()) {
                if (auto r = self(self, *sel->aggregate->having); !r.has_value()) {
                  return r;
                }
              }
              for (const BoundAggregateInvocationId inv_id : sel->aggregate->invocations) {
                const BoundAggregateInvocation& inv = impl_->aggregate_invocations[inv_id.value()];
                for (const BoundExpressionId arg : inv.arguments) {
                  if (auto r = self(self, arg); !r.has_value()) {
                    return r;
                  }
                }
                for (const BoundOrderingTerm& ord : inv.order_by) {
                  if (auto r = self(self, ord.expression); !r.has_value()) {
                    return r;
                  }
                }
                if (inv.filter.has_value()) {
                  if (auto r = self(self, *inv.filter); !r.has_value()) {
                    return r;
                  }
                }
              }
            }
          } else {
            const auto& vals = std::get<BoundValuesCore>(core);
            for (const auto& row : vals.rows) {
              for (const BoundExpressionId cell : row) {
                if (auto r = self(self, cell); !r.has_value()) {
                  return r;
                }
              }
            }
          }
        }
        for (const BoundOrderingTerm& ord : sub.order_by) {
          if (auto r = self(self, ord.expression); !r.has_value()) {
            return r;
          }
        }
        if (sub.limit.has_value()) {
          if (auto r = self(self, sub.limit->limit); !r.has_value()) {
            return r;
          }
          if (sub.limit->offset.has_value()) {
            if (auto r = self(self, *sub.limit->offset); !r.has_value()) {
              return r;
            }
          }
        }
        const std::vector<BoundQueryCapture> captures = Query(sub_id).captures;
        for (const BoundQueryCapture& capture : captures) {
          if (const auto* leaf = std::get_if<BoundSourceCapture>(&capture); leaf != nullptr) {
            if (OwnsActiveSource(leaf->identity.source)) {
              auto added = find_or_add_leaf(leaf->identity, leaf->value);
              if (!added.has_value()) {
                return std::unexpected(std::move(added.error()));
              }
            }
          } else if (const auto* agg_cap = std::get_if<BoundAggregateContextCapture>(&capture);
                     agg_cap != nullptr && agg_cap->query == outer_query_id) {
            if (const auto* call = std::get_if<BoundAggregateCallExpression>(
                    &impl_->expressions[agg_cap->expression.value()].payload);
                call != nullptr && local_aggregates.contains(call->invocation.value())) {
              static_cast<void>(find_or_add_aggregate(call->invocation, agg_cap->expression));
            }
          }
        }
        return {};
      };
      if (const auto* sub = std::get_if<BoundSubqueryExpression>(&expr.payload); sub != nullptr) {
        const BoundQueryId sub_query_id = sub->query;
        if (auto captured = collect_subquery_tree(collect_subquery_tree, sub_query_id);
            !captured.has_value()) {
          return captured;
        }
        continue;
      }
      if (const auto* in_expr = std::get_if<BoundInExpression>(&expr.payload);
          in_expr != nullptr && in_expr->query.has_value()) {
        const BoundQueryId in_query_id = *in_expr->query;
        if (auto captured = collect_subquery_tree(collect_subquery_tree, in_query_id);
            !captured.has_value()) {
          return captured;
        }
      }
      // Re-index impl_->expressions[cur_id.value()] on every step because collect_subquery_tree
      // may append synthetic expressions and reallocate impl_->expressions.
      for (std::size_t child_idx = 0;; ++child_idx) {
        const auto child = OrdinaryExpressionChild(impl_->expressions[cur_id.value()], child_idx);
        if (!child.has_value()) {
          break;
        }
        worklist.push_back(*child);
      }
    }
    return {};
  };

  for (const BoundResultColumn& col : impl_->result_columns) {
    if (auto collected = collect_outer_expression(collect_outer_expression, col.expression);
        !collected.has_value()) {
      return collected;
    }
  }
  if (has_single_core_order) {
    for (const BoundOrderingTerm& term : ActiveQuery().order_by) {
      if (auto collected = collect_outer_expression(collect_outer_expression, term.expression);
          !collected.has_value()) {
        return collected;
      }
    }
  }

  // Build input_query output columns: [passthroughs..., window inputs...].
  // Deduplicate window key/arg/filter input columns by BoundExpressionId or source leaf identity
  // so multiple invocations sharing a named WINDOW reuse identical field_index values and merge
  // into a single VM sort group.
  std::vector<BoundResultColumn> input_columns;
  std::unordered_map<std::uint32_t, std::uint32_t> expr_to_input_col;
  std::vector<std::pair<BoundSourceLeafIdentity, std::uint32_t>> leaf_to_input_col;

  const auto append_passthrough_column = [&](BoundExpressionId expr_id) -> std::uint32_t {
    const auto col_index = static_cast<std::uint32_t>(input_columns.size());
    input_columns.push_back(BoundResultColumn{
        .expression = expr_id,
        .declared_type = ExpressionDeclaredType(expr_id),
        .affinity = Properties(expr_id).affinity,
    });
    expr_to_input_col.try_emplace(expr_id.value(), col_index);
    if (const auto leaf =
            BoundSourceLeafIdentityOf(impl_->expressions[expr_id.value()], impl_->source_columns);
        leaf.has_value()) {
      leaf_to_input_col.emplace_back(*leaf, col_index);
    }
    return col_index;
  };

  const auto append_input_column = [&](BoundExpressionId expr_id) -> std::uint32_t {
    if (const auto it = expr_to_input_col.find(expr_id.value()); it != expr_to_input_col.end()) {
      return it->second;
    }
    if (const auto leaf =
            BoundSourceLeafIdentityOf(impl_->expressions[expr_id.value()], impl_->source_columns);
        leaf.has_value()) {
      for (const auto& [existing_leaf, existing_col] : leaf_to_input_col) {
        if (existing_leaf == *leaf) {
          expr_to_input_col.try_emplace(expr_id.value(), existing_col);
          return existing_col;
        }
      }
    }
    return append_passthrough_column(expr_id);
  };

  for (const PassThroughSlot& slot : passthroughs) {
    static_cast<void>(append_passthrough_column(slot.expression));
  }

  std::vector<BoundWindowInvocation> bound_invocations;
  bound_invocations.reserve(pending_windows.size());
  for (const PendingWindowInvocation& pending : pending_windows) {
    BoundWindowInvocation inv{
        .kind = pending.kind,
        .aggregate_function = pending.aggregate_function,
        .aggregate_collation = pending.aggregate_collation,
        .frame_units = pending.frame_units,
        .start_kind = pending.start_kind,
        .start_offset = pending.start_offset,
        .end_kind = pending.end_kind,
        .end_offset = pending.end_offset,
        .exclude = pending.exclude,
    };
    inv.partition_by.reserve(pending.partition_by.size());
    for (const PendingWindowPartitionTerm& part : pending.partition_by) {
      inv.partition_by.push_back(BoundWindowColumnKey{
          .field_index = append_input_column(part.expression),
          .collation = part.collation,
          .order = SortOrder::kAscending,
          .null_placement = BoundNullPlacement::kFirst,
      });
    }
    inv.order_by.reserve(pending.order_by.size());
    for (const PendingWindowOrderTerm& ord : pending.order_by) {
      inv.order_by.push_back(BoundWindowColumnKey{
          .field_index = append_input_column(ord.expression),
          .collation = ord.collation,
          .order = ord.order,
          .null_placement = ord.null_placement,
      });
    }
    inv.argument_fields.reserve(pending.arguments.size());
    for (const BoundExpressionId arg : pending.arguments) {
      inv.argument_fields.push_back(append_input_column(arg));
    }
    if (pending.filter.has_value()) {
      inv.filter_field = append_input_column(*pending.filter);
    }
    bound_invocations.push_back(std::move(inv));
  }

  if (input_columns.empty()) {
    ExpressionProperties zero_props{};
    zero_props.affinity = TypeAffinity::kInteger;
    auto zero = AppendExpression({}, BoundLiteralExpression{.value = SqlValue::Integer(0)},
                                 zero_props, ExpressionFlagSource::ExplicitProperties);
    if (!zero.has_value()) {
      return std::unexpected(std::move(zero.error()));
    }
    static_cast<void>(append_input_column(*zero));
  }

  // Run aggregate leaf analysis on input_query (which now owns the original FROM/WHERE/GROUP BY).
  if (aggregate.has_value()) {
    BindExpected<void> analyzed =
        AnalyzeAggregateLeaves(*aggregate, AggregateLeafAnalysisView{
                                               .table_sources = source_scope_.table_sources,
                                               .result_columns = input_columns,
                                               .where = impl_->where,
                                               .order_by = {},
                                           });
    if (!analyzed.has_value()) {
      return analyzed;
    }
  }

  // Finalize input_query's BoundSelectCore and reparent subqueries belonging to input_query.
  std::vector<SourceState> input_source_states = std::move(source_scope_.states);
  const std::size_t input_col_begin = source_scope_.column_begin;
  const std::size_t input_col_count = source_scope_.column_count;

  core_metadata_[input_core_index] = CoreBindingMetadata{
      .source_states = input_source_states,
      .source_column_begin = input_col_begin,
      .source_column_count = input_col_count,
  };
  impl_->query_cores[input_core_index] = BoundSelectCore{
      .quantifier = SelectQuantifier::kDefault,
      .table_sources = std::move(source_scope_.table_sources),
      .source_column_begin = input_col_begin,
      .source_column_count = input_col_count,
      .result_columns = input_columns,
      .where = impl_->where,
      .pre_having_where = pre_having_where,
      .aggregate = std::move(aggregate),
  };
  Query(input_query_id).output_columns = input_columns;

  // Reparent subqueries inside input_query from outer_query_id -> input_query_id.
  const auto& input_core = std::get<BoundSelectCore>(impl_->query_cores[input_core_index]);
  for (const BoundTableSource& src : input_core.table_sources) {
    if (src.subquery.has_value() && Query(*src.subquery).parent == outer_query_id) {
      Query(*src.subquery).parent = input_query_id;
    }
    for (const BoundVirtualArgument& arg : src.virtual_arguments) {
      if (auto r = ReparentExpressionQueries(arg.expression, outer_query_id, input_query_id);
          !r.has_value()) {
        return r;
      }
    }
    if (src.on.has_value()) {
      if (auto r = ReparentExpressionQueries(*src.on, outer_query_id, input_query_id);
          !r.has_value()) {
        return r;
      }
    }
  }
  if (input_core.where.has_value()) {
    if (auto r = ReparentExpressionQueries(*input_core.where, outer_query_id, input_query_id);
        !r.has_value()) {
      return r;
    }
  }
  for (const BoundResultColumn& col : input_core.result_columns) {
    if (auto r = ReparentExpressionQueries(col.expression, outer_query_id, input_query_id);
        !r.has_value()) {
      return r;
    }
  }
  if (input_core.aggregate.has_value()) {
    for (const BoundGroupingTerm& grp : input_core.aggregate->group_by) {
      if (auto r = ReparentExpressionQueries(grp.expression, outer_query_id, input_query_id);
          !r.has_value()) {
        return r;
      }
    }
    if (input_core.aggregate->having.has_value()) {
      if (auto r = ReparentExpressionQueries(*input_core.aggregate->having, outer_query_id,
                                             input_query_id);
          !r.has_value()) {
        return r;
      }
    }
    for (const BoundAggregateInvocationId inv_id : input_core.aggregate->invocations) {
      const BoundAggregateInvocation& inv = impl_->aggregate_invocations[inv_id.value()];
      for (const BoundExpressionId arg : inv.arguments) {
        if (auto r = ReparentExpressionQueries(arg, outer_query_id, input_query_id);
            !r.has_value()) {
          return r;
        }
      }
      for (const BoundOrderingTerm& ord : inv.order_by) {
        if (auto r = ReparentExpressionQueries(ord.expression, outer_query_id, input_query_id);
            !r.has_value()) {
          return r;
        }
      }
      if (inv.filter.has_value()) {
        if (auto r = ReparentExpressionQueries(*inv.filter, outer_query_id, input_query_id);
            !r.has_value()) {
          return r;
        }
      }
    }
  }

  // Record & finalize captures on input_query_id, then propagate them to window_query_id.
  {
    const BoundQueryId saved_query = active_query_;
    const std::size_t saved_core = active_core_;
    source_scope_.states = input_source_states;
    active_query_ = input_query_id;
    active_core_ = input_core_index;
    const auto restore = [&]() {
      active_query_ = saved_query;
      active_core_ = saved_core;
      source_scope_.states.clear();
    };

    const auto& icore = std::get<BoundSelectCore>(impl_->query_cores[input_core_index]);
    for (const BoundTableSource& src : icore.table_sources) {
      if (src.subquery.has_value()) {
        for (const BoundQueryCapture& cap : Query(*src.subquery).captures) {
          if (const auto* leaf = std::get_if<BoundSourceCapture>(&cap); leaf != nullptr) {
            if (!OwnsActiveSource(leaf->identity.source) &&
                FindSourceCapture(std::span{ActiveQuery().captures}, leaf->identity) == nullptr) {
              ActiveQuery().captures.emplace_back(
                  BoundSourceCapture{.identity = leaf->identity, .value = leaf->value});
            }
          } else if (const auto* ctx = std::get_if<BoundQueryContextCapture>(&cap);
                     ctx != nullptr && ctx->query != input_query_id) {
            ActiveQuery().captures.emplace_back(*ctx);
          } else if (const auto* agg = std::get_if<BoundAggregateContextCapture>(&cap);
                     agg != nullptr && agg->query != input_query_id) {
            if (auto m = MergeAggregateContextCapture(ActiveQuery().captures, *agg);
                !m.has_value()) {
              restore();
              return m;
            }
          }
        }
      }
      for (const BoundVirtualArgument& arg : src.virtual_arguments) {
        if (auto c = RecordQueryCaptures(arg.expression); !c.has_value()) {
          restore();
          return c;
        }
      }
      if (src.on.has_value()) {
        if (auto c = RecordQueryCaptures(*src.on); !c.has_value()) {
          restore();
          return c;
        }
      }
    }
    if (icore.where.has_value()) {
      if (auto c = RecordQueryCaptures(*icore.where); !c.has_value()) {
        restore();
        return c;
      }
    }
    for (const BoundResultColumn& col : icore.result_columns) {
      if (auto c = RecordQueryCaptures(col.expression); !c.has_value()) {
        restore();
        return c;
      }
    }
    if (icore.aggregate.has_value()) {
      for (const BoundGroupingTerm& grp : icore.aggregate->group_by) {
        if (auto c = RecordQueryCaptures(grp.expression); !c.has_value()) {
          restore();
          return c;
        }
      }
      if (icore.aggregate->having.has_value()) {
        if (auto c = RecordQueryCaptures(*icore.aggregate->having); !c.has_value()) {
          restore();
          return c;
        }
      }
      for (const BoundAggregateInvocationId inv_id : icore.aggregate->invocations) {
        const BoundAggregateInvocation& inv = impl_->aggregate_invocations[inv_id.value()];
        for (const BoundExpressionId arg : inv.arguments) {
          if (auto c = RecordQueryCaptures(arg); !c.has_value()) {
            restore();
            return c;
          }
        }
        for (const BoundOrderingTerm& ord : inv.order_by) {
          if (auto c = RecordQueryCaptures(ord.expression); !c.has_value()) {
            restore();
            return c;
          }
        }
        if (inv.filter.has_value()) {
          if (auto c = RecordQueryCaptures(*inv.filter); !c.has_value()) {
            restore();
            return c;
          }
        }
      }
    }
    // Erase stale context captures referencing the rewritten outer core so uncorrelated window
    // queries remain uncorrelated after alias references move into input_query.
    std::erase_if(ActiveQuery().captures, [&](const BoundQueryCapture& cap) {
      const auto* ctx = std::get_if<BoundQueryContextCapture>(&cap);
      return ctx != nullptr && ctx->query == outer_query_id;
    });
    if (auto fin = FinalizeQueryCaptures(); !fin.has_value()) {
      restore();
      return fin;
    }
    restore();
  }

  // Populate window_query_id and allocate synthetic window_source.
  const std::size_t passthrough_count = passthroughs.size();
  const std::size_t window_count = bound_invocations.size();
  const std::size_t output_width = passthrough_count + window_count;

  auto allocated_window_source = AllocateSourceId({});
  if (!allocated_window_source.has_value()) {
    return std::unexpected(std::move(allocated_window_source.error()));
  }
  const BoundSourceId window_source_id = *allocated_window_source;
  const std::size_t win_col_begin = impl_->source_columns.size();

  std::vector<BoundResultColumn> window_output_columns;
  window_output_columns.reserve(output_width);
  for (std::size_t p = 0; p < passthrough_count; ++p) {
    const PassThroughSlot& slot = passthroughs[p];
    const BoundExpression& sample = impl_->expressions[slot.expression.value()];
    std::string_view col_name{};
    std::optional<std::string_view> declared_type{};
    TypeAffinity affinity = sample.properties.affinity;
    std::string_view collation_name = "BINARY";
    if (slot.leaf.has_value() && slot.leaf->column.has_value()) {
      const BoundSourceColumn& orig = impl_->source_columns[slot.leaf->column->value()];
      col_name = orig.name;
      declared_type = orig.declared_type;
      affinity = orig.affinity;
      collation_name =
          orig.collation_name.empty() ? std::string_view{"BINARY"} : orig.collation_name;
    } else if (sample.properties.collation.has_value()) {
      collation_name =
          InternSourceString(impl_->collations[sample.properties.collation->value()].name);
    }
    impl_->source_columns.push_back(BoundSourceColumn{
        .source = window_source_id,
        .rowid_alias = false,
        .name = col_name,
        .declared_type = declared_type,
        .affinity = affinity,
        .collation_name = collation_name,
    });
    window_output_columns.push_back(BoundResultColumn{
        .expression = slot.expression,
        .name = std::string{col_name},
        .declared_type = declared_type.has_value()
                             ? std::optional<std::string>{std::string{*declared_type}}
                             : std::nullopt,
        .affinity = affinity,
    });
  }
  for (std::size_t w = 0; w < window_count; ++w) {
    impl_->source_columns.push_back(BoundSourceColumn{
        .source = window_source_id,
        .rowid_alias = false,
        .name = {},
        .declared_type = std::nullopt,
        .affinity = TypeAffinity::kNone,
        .collation_name = "BINARY",
    });
    window_output_columns.push_back(BoundResultColumn{
        .expression = input_columns.front().expression,
        .name = {},
        .declared_type = std::nullopt,
        .affinity = TypeAffinity::kNone,
    });
  }

  Query(window_query_id).output_columns = std::move(window_output_columns);
  Query(window_query_id).captures = Query(input_query_id).captures;
  Query(window_query_id).window = std::make_unique<BoundWindowQuery>(BoundWindowQuery{
      .input_query = input_query_id,
      .input_column_count = static_cast<std::uint32_t>(input_columns.size()),
      .passthrough_count = static_cast<std::uint32_t>(passthrough_count),
      .invocations = std::move(bound_invocations),
  });

  // Pass B: rewrite outer expressions so local leaves, local aggregates, and window calls
  // read directly from window_source_id columns.
  const auto owns_input_source = [&](BoundSourceId source) noexcept {
    return std::ranges::find(input_source_states, source, &SourceState::id) !=
           input_source_states.end();
  };
  const auto find_passthrough_col = [&](const std::optional<BoundSourceLeafIdentity>& leaf,
                                        const std::optional<BoundAggregateInvocationId>& agg)
      -> std::optional<BoundSourceColumnId> {
    for (std::size_t p = 0; p < passthroughs.size(); ++p) {
      if (leaf.has_value() && passthroughs[p].leaf.has_value() && *passthroughs[p].leaf == *leaf) {
        return BoundSourceColumnId{static_cast<std::uint32_t>(win_col_begin + p)};
      }
      if (agg.has_value() && passthroughs[p].aggregate.has_value() &&
          *passthroughs[p].aggregate == *agg) {
        return BoundSourceColumnId{static_cast<std::uint32_t>(win_col_begin + p)};
      }
    }
    return std::nullopt;
  };

  std::unordered_map<std::uint32_t, BoundExpressionId> rewritten_cache;
  auto rewrite_expr = [&](auto& self, BoundExpressionId id) -> BindExpected<BoundExpressionId> {
    if (const auto it = rewritten_cache.find(id.value()); it != rewritten_cache.end()) {
      return it->second;
    }
    const SourceSpan expr_span = impl_->expressions[id.value()].span;
    const ExpressionProperties orig_props = Properties(id);

    const auto make_window_col =
        [&](BoundSourceColumnId col_id,
            ExpressionProperties props) -> BindExpected<BoundExpressionId> {
      props.contains_window = false;
      props.contains_aggregate = false;
      props.references_aggregate = false;
      auto created = AppendExpression(expr_span, BoundColumnExpression{.column = col_id}, props,
                                      ExpressionFlagSource::ExplicitProperties);
      if (!created.has_value()) {
        return std::unexpected(std::move(created.error()));
      }
      rewritten_cache.emplace(id.value(), *created);
      return *created;
    };

    if (const auto* win_call =
            std::get_if<BoundWindowCallExpression>(&impl_->expressions[id.value()].payload);
        win_call != nullptr && win_call->owner == outer_query_id) {
      const BoundSourceColumnId col_id{
          static_cast<std::uint32_t>(win_col_begin + passthrough_count + win_call->invocation)};
      return make_window_col(col_id, orig_props);
    }
    if (const auto identity =
            BoundSourceLeafIdentityOf(impl_->expressions[id.value()], impl_->source_columns);
        identity.has_value() && owns_input_source(identity->source)) {
      const auto col_id = find_passthrough_col(identity, std::nullopt);
      if (!col_id.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, expr_span,
                                           "window pass-through source leaf is missing"));
      }
      return make_window_col(*col_id, orig_props);
    }
    if (const auto* agg_call =
            std::get_if<BoundAggregateCallExpression>(&impl_->expressions[id.value()].payload);
        agg_call != nullptr && local_aggregates.contains(agg_call->invocation.value())) {
      const auto col_id = find_passthrough_col(std::nullopt, agg_call->invocation);
      if (!col_id.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, expr_span,
                                           "window pass-through aggregate is missing"));
      }
      return make_window_col(*col_id, orig_props);
    }

    // Clone compound payload (copyable types only; leaves with no children return id unchanged).
    std::optional<BoundExpressionPayload> cloned_payload;
    std::visit(
        [&](const auto& node) {
          using Payload = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<Payload, BoundUnaryExpression> ||
                        std::is_same_v<Payload, BoundTruthTestExpression> ||
                        std::is_same_v<Payload, BoundLikelihoodExpression> ||
                        std::is_same_v<Payload, BoundCollateExpression> ||
                        std::is_same_v<Payload, BoundCastExpression> ||
                        std::is_same_v<Payload, BoundAffinityExpression> ||
                        std::is_same_v<Payload, BoundAliasReferenceExpression> ||
                        std::is_same_v<Payload, BoundBinaryExpression> ||
                        std::is_same_v<Payload, BoundComparisonExpression> ||
                        std::is_same_v<Payload, BoundBetweenExpression> ||
                        std::is_same_v<Payload, BoundCaseExpression> ||
                        std::is_same_v<Payload, BoundScalarCallExpression> ||
                        std::is_same_v<Payload, BoundCoalesceExpression> ||
                        std::is_same_v<Payload, BoundConditionalExpression> ||
                        std::is_same_v<Payload, BoundInExpression> ||
                        std::is_same_v<Payload, BoundRaiseExpression>) {
            cloned_payload.emplace(node);
          }
        },
        impl_->expressions[id.value()].payload);
    if (!cloned_payload.has_value()) {
      rewritten_cache.emplace(id.value(), id);
      return id;
    }

    bool changed = orig_props.contains_window || orig_props.contains_aggregate ||
                   orig_props.references_aggregate;
    const auto rewrite_child = [&](BoundExpressionId& child) -> BindExpected<void> {
      auto next = self(self, child);
      if (!next.has_value()) {
        return std::unexpected(std::move(next.error()));
      }
      if (*next != child) {
        child = *next;
        changed = true;
      }
      return {};
    };

    BindExpected<void> child_status = std::visit(
        [&](auto& node) -> BindExpected<void> {
          using Payload = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<Payload, BoundUnaryExpression> ||
                        std::is_same_v<Payload, BoundTruthTestExpression> ||
                        std::is_same_v<Payload, BoundLikelihoodExpression> ||
                        std::is_same_v<Payload, BoundCollateExpression> ||
                        std::is_same_v<Payload, BoundCastExpression> ||
                        std::is_same_v<Payload, BoundAffinityExpression>) {
            return rewrite_child(node.operand);
          } else if constexpr (std::is_same_v<Payload, BoundAliasReferenceExpression>) {
            return rewrite_child(node.target);
          } else if constexpr (std::is_same_v<Payload, BoundBinaryExpression> ||
                               std::is_same_v<Payload, BoundComparisonExpression>) {
            if (auto r = rewrite_child(node.left); !r.has_value()) {
              return r;
            }
            return rewrite_child(node.right);
          } else if constexpr (std::is_same_v<Payload, BoundBetweenExpression>) {
            if (auto r = rewrite_child(node.operand); !r.has_value()) {
              return r;
            }
            if (auto r = rewrite_child(node.low); !r.has_value()) {
              return r;
            }
            return rewrite_child(node.high);
          } else if constexpr (std::is_same_v<Payload, BoundCaseExpression>) {
            if (auto r = rewrite_child(node.base); !r.has_value()) {
              return r;
            }
            for (BoundCaseBranch& branch : node.branches) {
              if (auto r = rewrite_child(branch.when); !r.has_value()) {
                return r;
              }
              if (auto r = rewrite_child(branch.then); !r.has_value()) {
                return r;
              }
            }
            if (node.else_expression.has_value()) {
              return rewrite_child(*node.else_expression);
            }
            return {};
          } else if constexpr (std::is_same_v<Payload, BoundRaiseExpression>) {
            if (node.message.has_value()) {
              return rewrite_child(*node.message);
            }
            return {};
          } else if constexpr (std::is_same_v<Payload, BoundScalarCallExpression> ||
                               std::is_same_v<Payload, BoundCoalesceExpression> ||
                               std::is_same_v<Payload, BoundConditionalExpression>) {
            for (BoundExpressionId& arg : node.arguments) {
              if (auto r = rewrite_child(arg); !r.has_value()) {
                return r;
              }
            }
            return {};
          } else if constexpr (std::is_same_v<Payload, BoundInExpression>) {
            if (auto r = rewrite_child(node.operand); !r.has_value()) {
              return r;
            }
            for (BoundExpressionId& val : node.values) {
              if (auto r = rewrite_child(val); !r.has_value()) {
                return r;
              }
            }
            return {};
          } else {
            return {};
          }
        },
        *cloned_payload);
    if (!child_status.has_value()) {
      return std::unexpected(std::move(child_status.error()));
    }
    if (!changed) {
      rewritten_cache.emplace(id.value(), id);
      return id;
    }
    ExpressionProperties new_props = orig_props;
    new_props.contains_window = false;
    new_props.contains_aggregate = false;
    new_props.references_aggregate = false;
    auto created = AppendExpression(expr_span, std::move(*cloned_payload), new_props,
                                    ExpressionFlagSource::ExplicitProperties);
    if (!created.has_value()) {
      return std::unexpected(std::move(created.error()));
    }
    rewritten_cache.emplace(id.value(), *created);
    return *created;
  };

  for (BoundResultColumn& col : impl_->result_columns) {
    auto rewritten = rewrite_expr(rewrite_expr, col.expression);
    if (!rewritten.has_value()) {
      return std::unexpected(std::move(rewritten.error()));
    }
    col.expression = *rewritten;
  }
  if (has_single_core_order) {
    for (BoundOrderingTerm& term : ActiveQuery().order_by) {
      auto rewritten = rewrite_expr(rewrite_expr, term.expression);
      if (!rewritten.has_value()) {
        return std::unexpected(std::move(rewritten.error()));
      }
      term.expression = *rewritten;
    }
  }

  // Rewrite any outer correlated subqueries referencing original local sources/aggregates so
  // they read from window_source_id instead.
  std::unordered_set<std::uint32_t> rewritten_subqueries;
  auto rewrite_subquery_tree = [&](auto& self, BoundQueryId sub_id) -> BindExpected<void> {
    if (!rewritten_subqueries.insert(sub_id.value()).second) {
      return {};
    }
    BoundQuery& sub = Query(sub_id);
    if (sub.recursive != nullptr) {
      if (auto r = self(self, sub.recursive->base_query); !r.has_value()) {
        return r;
      }
      if (auto r = self(self, sub.recursive->step_query); !r.has_value()) {
        return r;
      }
    }
    if (sub.window != nullptr) {
      if (auto r = self(self, sub.window->input_query); !r.has_value()) {
        return r;
      }
    }
    for (std::size_t c = 0; c < sub.core_count; ++c) {
      BoundQueryCore& core = impl_->query_cores[sub.core_begin + c];
      if (auto* sel = std::get_if<BoundSelectCore>(&core); sel != nullptr) {
        for (BoundTableSource& src : sel->table_sources) {
          if (src.subquery.has_value()) {
            if (auto r = self(self, *src.subquery); !r.has_value()) {
              return r;
            }
          }
          for (BoundVirtualArgument& arg : src.virtual_arguments) {
            auto r = rewrite_expr(rewrite_expr, arg.expression);
            if (!r.has_value()) {
              return std::unexpected(std::move(r.error()));
            }
            arg.expression = *r;
          }
          if (src.on.has_value()) {
            auto r = rewrite_expr(rewrite_expr, *src.on);
            if (!r.has_value()) {
              return std::unexpected(std::move(r.error()));
            }
            src.on = *r;
          }
        }
        if (sel->where.has_value()) {
          auto r = rewrite_expr(rewrite_expr, *sel->where);
          if (!r.has_value()) {
            return std::unexpected(std::move(r.error()));
          }
          sel->where = *r;
        }
        if (sel->pre_having_where.has_value()) {
          auto r = rewrite_expr(rewrite_expr, *sel->pre_having_where);
          if (!r.has_value()) {
            return std::unexpected(std::move(r.error()));
          }
          sel->pre_having_where = *r;
        }
        for (BoundResultColumn& col : sel->result_columns) {
          auto r = rewrite_expr(rewrite_expr, col.expression);
          if (!r.has_value()) {
            return std::unexpected(std::move(r.error()));
          }
          col.expression = *r;
        }
        if (sel->aggregate.has_value()) {
          for (BoundGroupingTerm& grp : sel->aggregate->group_by) {
            auto r = rewrite_expr(rewrite_expr, grp.expression);
            if (!r.has_value()) {
              return std::unexpected(std::move(r.error()));
            }
            grp.expression = *r;
          }
          if (sel->aggregate->having.has_value()) {
            auto r = rewrite_expr(rewrite_expr, *sel->aggregate->having);
            if (!r.has_value()) {
              return std::unexpected(std::move(r.error()));
            }
            sel->aggregate->having = *r;
          }
          for (const BoundAggregateInvocationId inv_id : sel->aggregate->invocations) {
            BoundAggregateInvocation& inv = impl_->aggregate_invocations[inv_id.value()];
            for (BoundExpressionId& arg : inv.arguments) {
              auto r = rewrite_expr(rewrite_expr, arg);
              if (!r.has_value()) {
                return std::unexpected(std::move(r.error()));
              }
              arg = *r;
            }
            for (BoundOrderingTerm& ord : inv.order_by) {
              auto r = rewrite_expr(rewrite_expr, ord.expression);
              if (!r.has_value()) {
                return std::unexpected(std::move(r.error()));
              }
              ord.expression = *r;
            }
            if (inv.filter.has_value()) {
              auto r = rewrite_expr(rewrite_expr, *inv.filter);
              if (!r.has_value()) {
                return std::unexpected(std::move(r.error()));
              }
              inv.filter = *r;
            }
          }
          for (BoundExpressionId& leaf : sel->aggregate->source_leaves) {
            auto r = rewrite_expr(rewrite_expr, leaf);
            if (!r.has_value()) {
              return std::unexpected(std::move(r.error()));
            }
            leaf = *r;
          }
          for (BoundExpressionId& leaf : sel->aggregate->representative_leaves) {
            auto r = rewrite_expr(rewrite_expr, leaf);
            if (!r.has_value()) {
              return std::unexpected(std::move(r.error()));
            }
            leaf = *r;
          }
        }
      } else {
        auto& vals = std::get<BoundValuesCore>(core);
        for (auto& row : vals.rows) {
          for (BoundExpressionId& cell : row) {
            auto r = rewrite_expr(rewrite_expr, cell);
            if (!r.has_value()) {
              return std::unexpected(std::move(r.error()));
            }
            cell = *r;
          }
        }
      }
    }
    for (BoundOrderingTerm& ord : sub.order_by) {
      auto r = rewrite_expr(rewrite_expr, ord.expression);
      if (!r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
      ord.expression = *r;
    }
    if (sub.limit.has_value()) {
      auto r = rewrite_expr(rewrite_expr, sub.limit->limit);
      if (!r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
      sub.limit->limit = *r;
      if (sub.limit->offset.has_value()) {
        auto ro = rewrite_expr(rewrite_expr, *sub.limit->offset);
        if (!ro.has_value()) {
          return std::unexpected(std::move(ro.error()));
        }
        sub.limit->offset = *ro;
      }
    }
    for (BoundResultColumn& col : sub.output_columns) {
      auto r = rewrite_expr(rewrite_expr, col.expression);
      if (!r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
      col.expression = *r;
    }
    // Rewrite captures on this subquery to point to window_source_id.
    std::vector<BoundQueryCapture> updated_captures;
    updated_captures.reserve(sub.captures.size());
    for (BoundQueryCapture& cap : sub.captures) {
      if (auto* leaf = std::get_if<BoundSourceCapture>(&cap);
          leaf != nullptr && owns_input_source(leaf->identity.source)) {
        const auto col_id = find_passthrough_col(leaf->identity, std::nullopt);
        if (col_id.has_value()) {
          const BoundSourceLeafIdentity new_id{.source = window_source_id, .column = col_id};
          std::optional<BoundExpressionId> new_val;
          if (leaf->value.has_value()) {
            auto r = rewrite_expr(rewrite_expr, *leaf->value);
            if (!r.has_value()) {
              return std::unexpected(std::move(r.error()));
            }
            new_val = *r;
          }
          if (FindSourceCapture(std::span{updated_captures}, new_id) == nullptr) {
            updated_captures.emplace_back(BoundSourceCapture{.identity = new_id, .value = new_val});
          }
          continue;
        }
      } else if (const auto* agg_cap = std::get_if<BoundAggregateContextCapture>(&cap);
                 agg_cap != nullptr && agg_cap->query == outer_query_id) {
        if (const auto* call = std::get_if<BoundAggregateCallExpression>(
                &impl_->expressions[agg_cap->expression.value()].payload);
            call != nullptr && local_aggregates.contains(call->invocation.value())) {
          const auto col_id = find_passthrough_col(std::nullopt, call->invocation);
          if (col_id.has_value()) {
            auto r = rewrite_expr(rewrite_expr, agg_cap->expression);
            if (!r.has_value()) {
              return std::unexpected(std::move(r.error()));
            }
            const BoundSourceLeafIdentity new_id{.source = window_source_id, .column = col_id};
            if (FindSourceCapture(std::span{updated_captures}, new_id) == nullptr) {
              updated_captures.emplace_back(BoundSourceCapture{.identity = new_id, .value = *r});
            }
            continue;
          }
        }
      }
      updated_captures.push_back(cap);
    }
    sub.captures = std::move(updated_captures);
    return {};
  };

  for (const BoundQueryId sub_id : outer_subqueries) {
    if (auto r = rewrite_subquery_tree(rewrite_subquery_tree, sub_id); !r.has_value()) {
      return r;
    }
  }

  // Finalize the outer SelectCore with the single synthetic window_source_id table source.
  std::vector<SourceState> outer_source_states;
  outer_source_states.push_back(SourceState{
      .id = window_source_id,
      .name = {},
      .alias = std::nullopt,
      .table = std::nullopt,
      .schema_table = false,
      .subquery = true,
      .source_column_begin = win_col_begin,
      .source_column_count = output_width,
  });
  std::vector<BoundTableSource> outer_table_sources;
  outer_table_sources.push_back(BoundTableSource{
      .id = window_source_id,
      .kind = BoundSourceKind::kSubquery,
      .table = std::nullopt,
      .subquery = window_query_id,
      .span = {},
      .join = SourceJoinKind::kFirst,
      .source_column_begin = win_col_begin,
      .source_column_count = output_width,
      .on = std::nullopt,
  });

  core_metadata_[outer_core_index] = CoreBindingMetadata{
      .source_states = std::move(outer_source_states),
      .source_column_begin = win_col_begin,
      .source_column_count = output_width,
      .result_definitions = std::move(impl_->result_definitions),
  };
  impl_->query_cores[outer_core_index] = BoundSelectCore{
      .quantifier = ActiveQuery().destination == BoundQueryDestination::kExists
                        ? SelectQuantifier::kDefault
                        : quantifier,
      .table_sources = std::move(outer_table_sources),
      .source_column_begin = win_col_begin,
      .source_column_count = output_width,
      .result_columns = std::move(impl_->result_columns),
      .where = std::nullopt,
      .pre_having_where = std::nullopt,
      .aggregate = std::nullopt,
  };
  impl_->where.reset();
  return {};
}

}  // namespace modern_sqlite::binder_detail
