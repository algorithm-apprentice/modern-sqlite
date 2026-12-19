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
  if (start == WindowFrameBoundKind::UnboundedFollowing ||
      end == WindowFrameBoundKind::UnboundedPreceding) {
    return false;
  }
  if (start == WindowFrameBoundKind::CurrentRow && end == WindowFrameBoundKind::Preceding) {
    return false;
  }
  if (start == WindowFrameBoundKind::Following &&
      (end == WindowFrameBoundKind::Preceding || end == WindowFrameBoundKind::CurrentRow)) {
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
    const Expression& expr = tree.expression(stack.back());
    stack.pop_back();
    const bool ok = std::visit(
        [](const auto& payload) -> bool {
          using Payload = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<Payload, LiteralExpression>) {
            return payload.kind != LiteralKind::CurrentDate &&
                   payload.kind != LiteralKind::CurrentTime &&
                   payload.kind != LiteralKind::CurrentTimestamp;
          } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
            return !IsPatternOperation(payload.op);
          } else {
            return std::is_same_v<Payload, VariableExpression> ||
                   std::is_same_v<Payload, ParenthesizedExpression> ||
                   std::is_same_v<Payload, UnaryExpression> ||
                   std::is_same_v<Payload, CastExpression> ||
                   std::is_same_v<Payload, CollateExpression> ||
                   std::is_same_v<Payload, NullTestExpression> ||
                   std::is_same_v<Payload, BetweenExpression> ||
                   std::is_same_v<Payload, CaseExpression> || std::is_same_v<Payload, InExpression>;
          }
        },
        expr.payload);
    if (!ok) {
      return false;
    }
    ForEachDirectExpressionChild(expr, [&](ExpressionId child) { stack.push_back(child); });
  }
  return true;
}

}  // namespace

std::optional<BoundWindowFunctionKind> StatementBinder::LookupBuiltinWindowFunction(
    std::string_view name) noexcept {
  if (NamesEqual(name, "row_number")) {
    return BoundWindowFunctionKind::RowNumber;
  }
  if (NamesEqual(name, "rank")) {
    return BoundWindowFunctionKind::Rank;
  }
  if (NamesEqual(name, "dense_rank")) {
    return BoundWindowFunctionKind::DenseRank;
  }
  if (NamesEqual(name, "percent_rank")) {
    return BoundWindowFunctionKind::PercentRank;
  }
  if (NamesEqual(name, "cume_dist")) {
    return BoundWindowFunctionKind::CumeDist;
  }
  if (NamesEqual(name, "ntile")) {
    return BoundWindowFunctionKind::Ntile;
  }
  if (NamesEqual(name, "first_value")) {
    return BoundWindowFunctionKind::FirstValue;
  }
  if (NamesEqual(name, "last_value")) {
    return BoundWindowFunctionKind::LastValue;
  }
  if (NamesEqual(name, "nth_value")) {
    return BoundWindowFunctionKind::NthValue;
  }
  if (NamesEqual(name, "lag")) {
    return BoundWindowFunctionKind::Lag;
  }
  if (NamesEqual(name, "lead")) {
    return BoundWindowFunctionKind::Lead;
  }
  return std::nullopt;
}

bool StatementBinder::BuiltinWindowFunctionAcceptsArity(BoundWindowFunctionKind kind,
                                                        std::size_t arity) noexcept {
  switch (kind) {
    case BoundWindowFunctionKind::RowNumber:
    case BoundWindowFunctionKind::Rank:
    case BoundWindowFunctionKind::DenseRank:
    case BoundWindowFunctionKind::PercentRank:
    case BoundWindowFunctionKind::CumeDist:
      return arity == 0U;
    case BoundWindowFunctionKind::Ntile:
    case BoundWindowFunctionKind::FirstValue:
    case BoundWindowFunctionKind::LastValue:
      return arity == 1U;
    case BoundWindowFunctionKind::NthValue:
      return arity == 2U;
    case BoundWindowFunctionKind::Lag:
    case BoundWindowFunctionKind::Lead:
      return arity >= 1U && arity <= 3U;
    case BoundWindowFunctionKind::Aggregate:
      return false;
  }
  return false;
}

BindExpected<void> StatementBinder::PrepareNamedWindows(const SelectCore& core) {
  auto& named_windows = EnsureCold().active_named_windows;
  named_windows.clear();
  named_windows.reserve(core.windows.size());
  for (const NamedWindowDefinition& def : core.windows) {
    auto name = Dequote(def.name);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    const WindowSpecification& spec = def.specification;
    if (spec.frame.has_value() && !IsSupportedFrameBoundOrder(*spec.frame)) {
      return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, spec.frame->span,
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
        return std::unexpected(base_name.error());
      }
      const ResolvedNamedWindow* base = FindResolvedWindow(named_windows, *base_name);
      if (base == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, *spec.base_name,
                                           "no such window: " + *base_name));
      }
      if (!resolved.partition_by.empty()) {
        return std::unexpected(
            BinderError(BindErrorCode::AggregateMisuse, spec.span,
                        "cannot override PARTITION clause of window: " + *base_name));
      }
      if (!base->order_by.empty() && !resolved.order_by.empty()) {
        return std::unexpected(
            BinderError(BindErrorCode::AggregateMisuse, spec.span,
                        "cannot override ORDER BY clause of window: " + *base_name));
      }
      if (base->has_explicit_frame) {
        return std::unexpected(
            BinderError(BindErrorCode::AggregateMisuse, spec.span,
                        "cannot override frame specification of window: " + *base_name));
      }
      resolved.partition_by = base->partition_by;
      if (resolved.order_by.empty()) {
        resolved.order_by = base->order_by;
      }
    }
    named_windows.push_back(std::move(resolved));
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
    return std::unexpected(admitted.error());
  }
  if (call.distinct) {
    return RejectExpression(BindErrorCode::AggregateMisuse, span,
                            "DISTINCT is not supported for window functions");
  }
  if (!call.order_by.empty() && argument_count != 0U) {
    return RejectExpression(
        BindErrorCode::AggregateMisuse, span,
        "ORDER BY may not be used with non-aggregate " + std::string{name} + "()");
  }

  BoundWindowFunctionKind kind = BoundWindowFunctionKind::Aggregate;
  const AggregateFunction* aggregate_fn = nullptr;
  if (const auto builtin = LookupBuiltinWindowFunction(name); builtin.has_value()) {
    if (!BuiltinWindowFunctionAcceptsArity(*builtin, argument_count)) {
      return WrongArity(call.name.span, name);
    }
    if (call.filter.has_value()) {
      return RejectExpression(BindErrorCode::AggregateMisuse, span,
                              "FILTER clause may only be used with aggregate window functions");
    }
    kind = *builtin;
  } else if (const AggregateFunction* resolved_agg = FindRegisteredAggregate(name, argument_count);
             resolved_agg != nullptr) {
    if (!resolved_agg->supports_window()) {
      return RejectExpression(BindErrorCode::AggregateMisuse, span,
                              std::string{name} + "() may not be used as a window function");
    }
    aggregate_fn = resolved_agg;
  } else if (FindRegisteredScalar(name, argument_count) != nullptr ||
             SpecialScalarAcceptsArgumentCount(SelectSpecialScalar(name), name, argument_count)) {
    return RejectExpression(BindErrorCode::AggregateMisuse, span,
                            std::string{name} + "() may not be used as a window function");
  } else if (AggregateFunctionNameExists(name) || FunctionNameExists(name) ||
             SelectSpecialScalar(name) != SpecialScalarKind::None) {
    return WrongArity(call.name.span, name);
  } else {
    return NoSuchFunction(call.name.span, name);
  }

  if (scope.windows != WindowPermission::Allowed) {
    return RejectExpression(BindErrorCode::AggregateMisuse, span,
                            "misuse of window function " + std::string{name} + "()");
  }

  // Resolve OVER specification (and optional base window chaining).
  if (!call.over.has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "window call missing OVER clause"));
  }
  const WindowSpecification& over = *call.over;
  std::vector<ExpressionId> partition_syntax;
  std::vector<OrderingTerm> order_syntax;
  WindowFrameUnits frame_units = WindowFrameUnits::Range;
  WindowFrameBoundKind start_kind = WindowFrameBoundKind::UnboundedPreceding;
  std::optional<ExpressionId> start_offset_syntax{};
  WindowFrameBoundKind end_kind = WindowFrameBoundKind::CurrentRow;
  std::optional<ExpressionId> end_offset_syntax{};
  WindowFrameExclude exclude = WindowFrameExclude::NoOthers;

  if (over.bare_name) {
    if (!over.base_name.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, span, "bare OVER missing window name"));
    }
    const SourceSpan base_span = *over.base_name;
    auto win_name = Dequote(base_span);
    if (!win_name.has_value()) {
      return std::unexpected(win_name.error());
    }
    const ResolvedNamedWindow* found =
        cold_.has_value() ? FindResolvedWindow(cold_->active_named_windows, *win_name) : nullptr;
    if (found == nullptr) {
      return RejectExpression(BindErrorCode::AggregateMisuse, base_span,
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
      return RejectExpression(BindErrorCode::AggregateMisuse, over.frame->span,
                              "unsupported frame specification");
    }
    partition_syntax = over.partition_by;
    order_syntax = over.order_by;
    if (over.base_name.has_value()) {
      auto base_name = Dequote(*over.base_name);
      if (!base_name.has_value()) {
        return std::unexpected(base_name.error());
      }
      const ResolvedNamedWindow* base =
          cold_.has_value() ? FindResolvedWindow(cold_->active_named_windows, *base_name) : nullptr;
      if (base == nullptr) {
        return RejectExpression(BindErrorCode::AggregateMisuse, *over.base_name,
                                "no such window: " + *base_name);
      }
      if (!partition_syntax.empty()) {
        return RejectExpression(BindErrorCode::AggregateMisuse, over.span,
                                "cannot override PARTITION clause of window: " + *base_name);
      }
      if (!base->order_by.empty() && !order_syntax.empty()) {
        return RejectExpression(BindErrorCode::AggregateMisuse, over.span,
                                "cannot override ORDER BY clause of window: " + *base_name);
      }
      if (base->has_explicit_frame) {
        return RejectExpression(BindErrorCode::AggregateMisuse, over.span,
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

  if (frame_units == WindowFrameUnits::Range &&
      (start_offset_syntax.has_value() || end_offset_syntax.has_value()) &&
      order_syntax.size() != 1U) {
    return RejectExpression(
        BindErrorCode::AggregateMisuse, over.span,
        "RANGE with offset PRECEDING/FOLLOWING requires one ORDER BY expression");
  }

  // Coerce frame specification for ranking/navigation built-in window functions (SQLite window.c).
  const bool coerce_frame =
      kind == BoundWindowFunctionKind::RowNumber || kind == BoundWindowFunctionKind::Rank ||
      kind == BoundWindowFunctionKind::DenseRank || kind == BoundWindowFunctionKind::PercentRank ||
      kind == BoundWindowFunctionKind::CumeDist || kind == BoundWindowFunctionKind::Ntile ||
      kind == BoundWindowFunctionKind::Lag || kind == BoundWindowFunctionKind::Lead;
  if (coerce_frame) {
    start_offset_syntax.reset();
    end_offset_syntax.reset();
    exclude = WindowFrameExclude::NoOthers;
    frame_units = WindowFrameUnits::Rows;
    start_kind = WindowFrameBoundKind::UnboundedPreceding;
    end_kind = WindowFrameBoundKind::UnboundedFollowing;
  }

  // Bind inner expressions: aggregates allowed, nested windows prohibited.
  BindScope inner_scope = scope;
  inner_scope.windows = WindowPermission::Prohibited;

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
        return std::unexpected(bound.error());
      }
      absorb_aggregate_flags(*bound);
      bound_arguments.push_back(*bound);
    }
  }

  std::optional<BoundAggregateFunctionId> bound_aggregate_fn;
  BindExpected<BoundCollationId> aggregate_collation = InternCollation("BINARY", span);
  if (!aggregate_collation.has_value()) {
    return std::unexpected(aggregate_collation.error());
  }
  if (aggregate_fn != nullptr) {
    auto interned = InternAggregateFunction(*aggregate_fn, span);
    if (!interned.has_value()) {
      return std::unexpected(interned.error());
    }
    bound_aggregate_fn = *interned;
    if (aggregate_fn->uses_collation() && !bound_arguments.empty()) {
      aggregate_collation = SelectFunctionCollation(bound_arguments, span);
      if (!aggregate_collation.has_value()) {
        return std::unexpected(aggregate_collation.error());
      }
    }
  }

  std::vector<PendingWindowPartitionTerm> bound_partition;
  bound_partition.reserve(partition_syntax.size());
  for (const ExpressionId part_expr : partition_syntax) {
    auto bound = BindExpression(part_expr, inner_scope);
    if (!bound.has_value()) {
      return std::unexpected(bound.error());
    }
    absorb_aggregate_flags(*bound);
    const ExpressionProperties props = Properties(*bound);
    auto collation = props.collation.has_value()
                         ? BindExpected<BoundCollationId>{*props.collation}
                         : InternCollation("BINARY", tree_.expression(part_expr).span);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    if (auto required = RequireCollation(*collation, tree_.expression(part_expr).span);
        !required.has_value()) {
      return std::unexpected(required.error());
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
      return std::unexpected(bound.error());
    }
    absorb_aggregate_flags(*bound);
    const ExpressionProperties props = Properties(*bound);
    auto collation = props.collation.has_value() ? BindExpected<BoundCollationId>{*props.collation}
                                                 : InternCollation("BINARY", term.span);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    if (auto required = RequireCollation(*collation, term.span); !required.has_value()) {
      return std::unexpected(required.error());
    }
    const SortOrder effective_order =
        term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending;
    const BoundNullPlacement null_placement =
        term.null_order == NullOrder::First        ? BoundNullPlacement::First
        : term.null_order == NullOrder::Last       ? BoundNullPlacement::Last
        : effective_order == SortOrder::Descending ? BoundNullPlacement::Last
                                                   : BoundNullPlacement::First;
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
      return std::unexpected(bound.error());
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
        return std::unexpected(null_expr.error());
      }
      return std::optional<BoundExpressionId>{*null_expr};
    }
    const BindScope offset_scope{
        .source_columns = false,
        .result_aliases = false,
        .outer_names = false,
        .aggregates = AggregatePermission::Prohibited,
        .windows = WindowPermission::Prohibited,
        .requires_value = scope.requires_value,
    };
    auto bound = BindExpression(*offset_syntax, offset_scope);
    if (!bound.has_value()) {
      return std::unexpected(bound.error());
    }
    return std::optional<BoundExpressionId>{*bound};
  };

  auto bound_start_offset = bind_frame_offset(start_offset_syntax);
  if (!bound_start_offset.has_value()) {
    return std::unexpected(bound_start_offset.error());
  }
  auto bound_end_offset = bind_frame_offset(end_offset_syntax);
  if (!bound_end_offset.has_value()) {
    return std::unexpected(bound_end_offset.error());
  }

  auto& windows = EnsureCold().active_windows;
  if (windows.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "window invocation count overflow"));
  }
  const auto window_index = static_cast<std::uint32_t>(windows.size());
  ExpressionProperties properties = PropagatedExplicitProperties(bound_arguments);
  properties.contains_window = true;
  properties.contains_aggregate = properties.contains_aggregate || contains_aggregate;
  properties.references_aggregate = properties.references_aggregate || references_aggregate;
  windows.push_back(PendingWindowInvocation{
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

class StatementBinder::WindowSelectCoreRewriter final {
 public:
  struct Ids {
    BoundQueryId window_query;
    BoundQueryId input_query;
    std::size_t input_core_index = 0U;
  };

  WindowSelectCoreRewriter(StatementBinder& binder, SelectQuantifier quantifier,
                           std::optional<BoundExpressionId> pre_having_where,
                           std::optional<BoundAggregateProgram> aggregate,
                           std::vector<PendingWindowInvocation> pending_windows, Ids ids)
      : binder_(binder),
        quantifier_(quantifier),
        pre_having_where_(pre_having_where),
        aggregate_(std::move(aggregate)),
        pending_windows_(std::move(pending_windows)),
        outer_query_id_(binder.active_query_),
        outer_core_index_(binder.active_core_),
        has_single_core_order_(binder.ActiveQuery().core_count == 1U &&
                               !binder.ActiveQuery().order_by.empty()),
        window_query_id_(ids.window_query),
        input_query_id_(ids.input_query),
        input_core_index_(ids.input_core_index) {}

  WindowSelectCoreRewriter(const WindowSelectCoreRewriter&) = delete;
  WindowSelectCoreRewriter& operator=(const WindowSelectCoreRewriter&) = delete;
  WindowSelectCoreRewriter(WindowSelectCoreRewriter&&) = delete;
  WindowSelectCoreRewriter& operator=(WindowSelectCoreRewriter&&) = delete;

  [[nodiscard]] BindExpected<void> Run() {
    RehomeLocalAggregates();
    if (auto ok = CollectOuterPassthroughs(); !ok.has_value()) {
      return ok;
    }
    if (auto ok = BuildInputQueryColumns(); !ok.has_value()) {
      return ok;
    }
    if (auto ok = FinalizeInputQueryAndReparent(); !ok.has_value()) {
      return ok;
    }
    if (auto ok = RecordAndFinalizeInputCaptures(); !ok.has_value()) {
      return ok;
    }
    if (auto ok = PopulateWindowQueryAndSource(); !ok.has_value()) {
      return ok;
    }
    if (auto ok = RewriteOuterExpressionsAndSubqueries(); !ok.has_value()) {
      return ok;
    }
    FinalizeOuterCore();
    return {};
  }

 private:
  class ScopedInputQueryState final {
   public:
    ScopedInputQueryState(StatementBinder& binder, BoundQueryId input_query_id,
                          std::size_t input_core_index, const SourceStateList& input_source_states)
        : binder_(binder), saved_query_(binder.active_query_), saved_core_(binder.active_core_) {
      binder_.source_scope_.states = input_source_states;
      binder_.active_query_ = input_query_id;
      binder_.active_core_ = input_core_index;
    }

    ScopedInputQueryState(const ScopedInputQueryState&) = delete;
    ScopedInputQueryState& operator=(const ScopedInputQueryState&) = delete;
    ScopedInputQueryState(ScopedInputQueryState&&) = delete;
    ScopedInputQueryState& operator=(ScopedInputQueryState&&) = delete;

    ~ScopedInputQueryState() {
      binder_.active_query_ = saved_query_;
      binder_.active_core_ = saved_core_;
      binder_.source_scope_.states.clear();
      binder_.source_scope_.ResetFlags();
    }

   private:
    StatementBinder& binder_;
    BoundQueryId saved_query_;
    std::size_t saved_core_;
  };

  template <typename OnSubquery, typename OnExpr>
  [[nodiscard]] BindExpected<void> ForEachSelectCoreEntry(const BoundSelectCore& core,
                                                          OnSubquery&& on_subquery,
                                                          OnExpr&& on_expr) {
    for (const BoundTableSource& src : core.table_sources) {
      if (const std::optional<BoundQueryId> sub_q = src.subquery; sub_q.has_value()) {
        if (auto r = on_subquery(*sub_q); !r.has_value()) {
          return r;
        }
      }
      for (const BoundVirtualArgument& arg : src.virtual_arguments()) {
        if (auto r = on_expr(arg.expression); !r.has_value()) {
          return r;
        }
      }
      if (const std::optional<BoundExpressionId> on_expr_id = src.on; on_expr_id.has_value()) {
        if (auto r = on_expr(*on_expr_id); !r.has_value()) {
          return r;
        }
      }
    }
    if (const std::optional<BoundExpressionId> where_id = core.where; where_id.has_value()) {
      if (auto r = on_expr(*where_id); !r.has_value()) {
        return r;
      }
    }
    for (const BoundResultColumn& col : core.result_columns) {
      if (auto r = on_expr(col.expression); !r.has_value()) {
        return r;
      }
    }
    if (core.aggregate.has_value()) {
      const BoundAggregateProgram& agg = *core.aggregate;
      for (const BoundGroupingTerm& grp : agg.group_by) {
        if (auto r = on_expr(grp.expression); !r.has_value()) {
          return r;
        }
      }
      if (const std::optional<BoundExpressionId> having_id = agg.having; having_id.has_value()) {
        if (auto r = on_expr(*having_id); !r.has_value()) {
          return r;
        }
      }
      for (const BoundAggregateInvocationId inv_id : agg.invocations) {
        const BoundAggregateInvocation& inv = binder_.impl_->aggregate_invocations[inv_id.value()];
        for (const BoundExpressionId arg : inv.arguments) {
          if (auto r = on_expr(arg); !r.has_value()) {
            return r;
          }
        }
        for (const BoundOrderingTerm& ord : inv.order_by) {
          if (auto r = on_expr(ord.expression); !r.has_value()) {
            return r;
          }
        }
        if (const std::optional<BoundExpressionId> filter_id = inv.filter; filter_id.has_value()) {
          if (auto r = on_expr(*filter_id); !r.has_value()) {
            return r;
          }
        }
      }
    }
    return {};
  }

  // Identify local aggregate invocations and re-home them to input_query_id_.
  void RehomeLocalAggregates() {
    if (!aggregate_.has_value()) {
      return;
    }
    local_aggregates_.reserve(aggregate_->invocations.size());
    for (const BoundAggregateInvocationId inv_id : aggregate_->invocations) {
      local_aggregates_.insert(inv_id.value());
      binder_.impl_->aggregate_invocations[inv_id.value()].owner = input_query_id_;
    }
    for (BoundExpression& expr : binder_.impl_->expressions) {
      if (auto* call = std::get_if<BoundAggregateCallExpression>(&expr.payload);
          call != nullptr && local_aggregates_.contains(call->invocation.value())) {
        call->owner = input_query_id_;
      }
    }
  }

  [[nodiscard]] BindExpected<std::uint32_t> FindOrAddLeaf(
      const BoundSourceLeafIdentity& identity, std::optional<BoundExpressionId> sample_expr) {
    for (std::size_t i = 0; i < passthroughs_.size(); ++i) {
      if (const std::optional<BoundSourceLeafIdentity> existing = passthroughs_[i].leaf;
          existing.has_value() && *existing == identity) {
        return static_cast<std::uint32_t>(i);
      }
    }
    BoundExpressionId expr_id{0};
    if (sample_expr.has_value()) {
      expr_id = *sample_expr;
    } else if (const std::optional<BoundSourceColumnId> col_id = identity.column;
               col_id.has_value()) {
      const BoundSourceColumn& col = binder_.impl_->source_columns[col_id->value()];
      ExpressionProperties props{};
      props.affinity = col.affinity;
      if (!col.collation_name.empty()) {
        auto coll = binder_.InternCollation(col.collation_name, {});
        if (!coll.has_value()) {
          return std::unexpected(coll.error());
        }
        props.collation = *coll;
      }
      auto created = binder_.AppendExpression({}, BoundColumnExpression{.column = *col_id}, props,
                                              ExpressionFlagSource::ExplicitProperties);
      if (!created.has_value()) {
        return std::unexpected(created.error());
      }
      expr_id = *created;
    } else {
      ExpressionProperties rowid_props{};
      rowid_props.affinity = TypeAffinity::Integer;
      auto created =
          binder_.AppendExpression({}, BoundRowIdExpression{.source = identity.source}, rowid_props,
                                   ExpressionFlagSource::ExplicitProperties);
      if (!created.has_value()) {
        return std::unexpected(created.error());
      }
      expr_id = *created;
    }
    const auto slot = static_cast<std::uint32_t>(passthroughs_.size());
    passthroughs_.push_back(PassThroughSlot{.leaf = identity, .expression = expr_id});
    return slot;
  }

  [[nodiscard]] std::uint32_t FindOrAddAggregate(BoundAggregateInvocationId inv_id,
                                                 BoundExpressionId sample_expr) {
    for (std::size_t i = 0; i < passthroughs_.size(); ++i) {
      if (const std::optional<BoundAggregateInvocationId> existing = passthroughs_[i].aggregate;
          existing.has_value() && *existing == inv_id) {
        return static_cast<std::uint32_t>(i);
      }
    }
    const auto slot = static_cast<std::uint32_t>(passthroughs_.size());
    passthroughs_.push_back(PassThroughSlot{.aggregate = inv_id, .expression = sample_expr});
    return slot;
  }

  [[nodiscard]] BindExpected<void> CollectSubqueryTree(BoundQueryId sub_id) {
    if (!visited_outer_subqueries_.insert(sub_id.value()).second) {
      return {};
    }
    outer_subqueries_.push_back(sub_id);
    const BoundQuery& sub = binder_.Query(sub_id);
    if (sub.recursive != nullptr) {
      if (auto r = CollectSubqueryTree(sub.recursive->base_query); !r.has_value()) {
        return r;
      }
      for (const BoundQueryId step_id : sub.recursive->step_queries) {
        if (auto r = CollectSubqueryTree(step_id); !r.has_value()) {
          return r;
        }
      }
    }
    if (sub.window != nullptr) {
      if (auto r = CollectSubqueryTree(sub.window->input_query); !r.has_value()) {
        return r;
      }
    }
    for (std::size_t c = 0; c < sub.core_count; ++c) {
      const BoundQueryCore& core = binder_.impl_->query_cores[sub.core_begin + c];
      if (const auto* sel = std::get_if<BoundSelectCore>(&core); sel != nullptr) {
        if (auto r = ForEachSelectCoreEntry(
                *sel, [this](BoundQueryId child_q) { return CollectSubqueryTree(child_q); },
                [this](BoundExpressionId expr_id) { return CollectOuterExpression(expr_id); });
            !r.has_value()) {
          return r;
        }
      } else if (const auto* vals = std::get_if<BoundValuesCore>(&core); vals != nullptr) {
        for (const auto& row : vals->rows) {
          for (const BoundExpressionId cell : row) {
            if (auto r = CollectOuterExpression(cell); !r.has_value()) {
              return r;
            }
          }
        }
      }
    }
    for (const BoundOrderingTerm& ord : sub.order_by) {
      if (auto r = CollectOuterExpression(ord.expression); !r.has_value()) {
        return r;
      }
    }
    if (sub.limit.has_value()) {
      const BoundLimit& lim = *sub.limit;
      if (auto r = CollectOuterExpression(lim.limit); !r.has_value()) {
        return r;
      }
      if (const std::optional<BoundExpressionId> off = lim.offset; off.has_value()) {
        if (auto r = CollectOuterExpression(*off); !r.has_value()) {
          return r;
        }
      }
    }
    const std::vector<BoundQueryCapture> captures = binder_.Query(sub_id).captures;
    for (const BoundQueryCapture& capture : captures) {
      if (const auto* leaf = std::get_if<BoundSourceCapture>(&capture); leaf != nullptr) {
        if (binder_.OwnsActiveSource(leaf->identity.source)) {
          auto added = FindOrAddLeaf(leaf->identity, leaf->value);
          if (!added.has_value()) {
            return std::unexpected(added.error());
          }
        }
      } else if (const auto* agg_cap = std::get_if<BoundAggregateContextCapture>(&capture);
                 agg_cap != nullptr && agg_cap->query == outer_query_id_) {
        if (const auto* call = std::get_if<BoundAggregateCallExpression>(
                &binder_.impl_->expressions[agg_cap->expression.value()].payload);
            call != nullptr && local_aggregates_.contains(call->invocation.value())) {
          static_cast<void>(FindOrAddAggregate(call->invocation, agg_cap->expression));
        }
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> CollectOuterExpression(BoundExpressionId root_id) {
    std::vector<BoundExpressionId> worklist{root_id};
    while (!worklist.empty()) {
      const BoundExpressionId cur_id = worklist.back();
      worklist.pop_back();
      if (!collected_exprs_.insert(cur_id.value()).second) {
        continue;
      }
      const BoundExpression& expr = binder_.impl_->expressions[cur_id.value()];
      if (std::holds_alternative<BoundWindowCallExpression>(expr.payload)) {
        continue;
      }
      if (const auto identity = BoundSourceLeafIdentityOf(expr, binder_.impl_->source_columns);
          identity.has_value()) {
        if (binder_.OwnsActiveSource(identity->source)) {
          auto added = FindOrAddLeaf(*identity, cur_id);
          if (!added.has_value()) {
            return std::unexpected(added.error());
          }
        }
        continue;
      }
      if (const auto* agg_call = std::get_if<BoundAggregateCallExpression>(&expr.payload);
          agg_call != nullptr) {
        if (local_aggregates_.contains(agg_call->invocation.value())) {
          static_cast<void>(FindOrAddAggregate(agg_call->invocation, cur_id));
        }
        continue;
      }
      if (const auto* sub = std::get_if<BoundSubqueryExpression>(&expr.payload); sub != nullptr) {
        const BoundQueryId sub_query_id = sub->query;
        if (auto captured = CollectSubqueryTree(sub_query_id); !captured.has_value()) {
          return captured;
        }
        continue;
      }
      if (const auto* in_expr = std::get_if<BoundInExpression>(&expr.payload);
          in_expr != nullptr && in_expr->query.has_value()) {
        const BoundQueryId in_query_id = *in_expr->query;
        if (auto captured = CollectSubqueryTree(in_query_id); !captured.has_value()) {
          return captured;
        }
      }
      // Re-index impl_->expressions[cur_id.value()] on every step because CollectSubqueryTree
      // may append synthetic expressions and reallocate impl_->expressions.
      for (std::size_t child_idx = 0;; ++child_idx) {
        const auto child =
            OrdinaryExpressionChild(binder_.impl_->expressions[cur_id.value()], child_idx);
        if (!child.has_value()) {
          break;
        }
        worklist.push_back(*child);
      }
    }
    return {};
  }

  // Pass A: collect deduplicated pass-through terminals referenced by outer expressions
  // (result_columns, single-core ORDER BY, and outer correlated subqueries).
  [[nodiscard]] BindExpected<void> CollectOuterPassthroughs() {
    for (const BoundResultColumn& col : binder_.impl_->result_columns) {
      if (auto collected = CollectOuterExpression(col.expression); !collected.has_value()) {
        return collected;
      }
    }
    if (has_single_core_order_) {
      for (const BoundOrderingTerm& term : binder_.ActiveQuery().order_by) {
        if (auto collected = CollectOuterExpression(term.expression); !collected.has_value()) {
          return collected;
        }
      }
    }
    return {};
  }

  [[nodiscard]] std::uint32_t AppendPassthroughColumn(BoundExpressionId expr_id) {
    const auto col_index = static_cast<std::uint32_t>(input_columns_.size());
    input_columns_.push_back(BoundResultColumn{
        .expression = expr_id,
        .affinity = binder_.Properties(expr_id).affinity,
        .declared_type = binder_.ExpressionDeclaredType(expr_id),
    });
    expr_to_input_col_.try_emplace(expr_id.value(), col_index);
    if (const auto leaf = BoundSourceLeafIdentityOf(binder_.impl_->expressions[expr_id.value()],
                                                    binder_.impl_->source_columns);
        leaf.has_value()) {
      leaf_to_input_col_.emplace_back(*leaf, col_index);
    }
    return col_index;
  }

  [[nodiscard]] std::uint32_t AppendInputColumn(BoundExpressionId expr_id) {
    if (const auto it = expr_to_input_col_.find(expr_id.value()); it != expr_to_input_col_.end()) {
      return it->second;
    }
    if (const auto leaf = BoundSourceLeafIdentityOf(binder_.impl_->expressions[expr_id.value()],
                                                    binder_.impl_->source_columns);
        leaf.has_value()) {
      for (const auto& [existing_leaf, existing_col] : leaf_to_input_col_) {
        if (existing_leaf == *leaf) {
          expr_to_input_col_.try_emplace(expr_id.value(), existing_col);
          return existing_col;
        }
      }
    }
    return AppendPassthroughColumn(expr_id);
  }

  // Build input_query output columns: [passthroughs..., window inputs...].
  // Deduplicate window key/arg/filter input columns by BoundExpressionId or source leaf identity
  // so multiple invocations sharing a named WINDOW reuse identical field_index values and merge
  // into a single VM sort group.
  [[nodiscard]] BindExpected<void> BuildInputQueryColumns() {
    for (const PassThroughSlot& slot : passthroughs_) {
      static_cast<void>(AppendPassthroughColumn(slot.expression));
    }

    bound_invocations_.reserve(pending_windows_.size());
    for (const PendingWindowInvocation& pending : pending_windows_) {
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
            .field_index = AppendInputColumn(part.expression),
            .collation = part.collation,
            .order = SortOrder::Ascending,
            .null_placement = BoundNullPlacement::First,
        });
      }
      inv.order_by.reserve(pending.order_by.size());
      for (const PendingWindowOrderTerm& ord : pending.order_by) {
        inv.order_by.push_back(BoundWindowColumnKey{
            .field_index = AppendInputColumn(ord.expression),
            .collation = ord.collation,
            .order = ord.order,
            .null_placement = ord.null_placement,
        });
      }
      inv.argument_fields.reserve(pending.arguments.size());
      for (const BoundExpressionId arg : pending.arguments) {
        inv.argument_fields.push_back(AppendInputColumn(arg));
      }
      if (const std::optional<BoundExpressionId> filter = pending.filter; filter.has_value()) {
        inv.filter_field = AppendInputColumn(*filter);
      }
      bound_invocations_.push_back(std::move(inv));
    }

    if (input_columns_.empty()) {
      ExpressionProperties zero_props{};
      zero_props.affinity = TypeAffinity::Integer;
      auto zero =
          binder_.AppendExpression({}, BoundLiteralExpression{.value = SqlValue::Integer(0)},
                                   zero_props, ExpressionFlagSource::ExplicitProperties);
      if (!zero.has_value()) {
        return std::unexpected(zero.error());
      }
      static_cast<void>(AppendInputColumn(*zero));
    }
    return {};
  }

  // Run aggregate leaf analysis on input_query (which now owns the original FROM/WHERE/GROUP BY),
  // finalize input_query's BoundSelectCore, and reparent subqueries belonging to input_query.
  [[nodiscard]] BindExpected<void> FinalizeInputQueryAndReparent() {
    if (aggregate_.has_value()) {
      BindExpected<void> analyzed = binder_.AnalyzeAggregateLeaves(
          *aggregate_, AggregateLeafAnalysisView{
                           .table_sources = binder_.source_scope_.table_sources,
                           .result_columns = input_columns_,
                           .where = binder_.impl_->where,
                           .order_by = {},
                       });
      if (!analyzed.has_value()) {
        return analyzed;
      }
    }

    input_source_states_ = std::move(binder_.source_scope_.states);
    const std::size_t input_col_begin = binder_.source_scope_.column_begin;
    const std::size_t input_col_count = binder_.source_scope_.column_count;

    binder_.core_metadata_[input_core_index_] = CoreBindingMetadata{
        .source_states = input_source_states_,
        .source_column_begin = input_col_begin,
        .source_column_count = input_col_count,
    };
    binder_.impl_->query_cores[input_core_index_] = BoundSelectCore{
        .quantifier = SelectQuantifier::Default,
        .table_sources = std::move(binder_.source_scope_.table_sources),
        .source_column_begin = input_col_begin,
        .source_column_count = input_col_count,
        .result_columns = input_columns_,
        .where = binder_.impl_->where,
        .pre_having_where = pre_having_where_,
        .aggregate = std::move(aggregate_),
    };
    binder_.Query(input_query_id_).output_columns = input_columns_;

    const auto& input_core =
        std::get<BoundSelectCore>(binder_.impl_->query_cores[input_core_index_]);
    return ForEachSelectCoreEntry(
        input_core,
        [this](BoundQueryId sub_q) -> BindExpected<void> {
          if (binder_.Query(sub_q).parent == outer_query_id_) {
            binder_.Query(sub_q).parent = input_query_id_;
          }
          return {};
        },
        [this](BoundExpressionId expr_id) {
          return binder_.ReparentExpressionQueries(expr_id, outer_query_id_, input_query_id_);
        });
  }

  // Record & finalize captures on input_query_id_, then propagate them to window_query_id_.
  [[nodiscard]] BindExpected<void> RecordAndFinalizeInputCaptures() {
    const ScopedInputQueryState scoped_state{binder_, input_query_id_, input_core_index_,
                                             input_source_states_};
    const auto& icore = std::get<BoundSelectCore>(binder_.impl_->query_cores[input_core_index_]);
    if (auto recorded = ForEachSelectCoreEntry(
            icore,
            [this](BoundQueryId sub_q) -> BindExpected<void> {
              for (const BoundQueryCapture& cap : binder_.Query(sub_q).captures) {
                if (const auto* leaf = std::get_if<BoundSourceCapture>(&cap); leaf != nullptr) {
                  if (!binder_.OwnsActiveSource(leaf->identity.source) &&
                      FindSourceCapture(std::span{binder_.ActiveQuery().captures},
                                        leaf->identity) == nullptr) {
                    binder_.ActiveQuery().captures.emplace_back(
                        BoundSourceCapture{.identity = leaf->identity, .value = leaf->value});
                  }
                } else if (const auto* ctx = std::get_if<BoundQueryContextCapture>(&cap);
                           ctx != nullptr && ctx->query != input_query_id_) {
                  binder_.ActiveQuery().captures.emplace_back(*ctx);
                } else if (const auto* agg = std::get_if<BoundAggregateContextCapture>(&cap);
                           agg != nullptr && agg->query != input_query_id_) {
                  if (auto m = binder_.MergeAggregateContextCapture(binder_.ActiveQuery().captures,
                                                                    *agg);
                      !m.has_value()) {
                    return m;
                  }
                }
              }
              return {};
            },
            [this](BoundExpressionId expr_id) { return binder_.RecordQueryCaptures(expr_id); });
        !recorded.has_value()) {
      return recorded;
    }
    // Erase stale context captures referencing the rewritten outer core so uncorrelated window
    // queries remain uncorrelated after alias references move into input_query.
    std::erase_if(binder_.ActiveQuery().captures, [this](const BoundQueryCapture& cap) {
      const auto* ctx = std::get_if<BoundQueryContextCapture>(&cap);
      return ctx != nullptr && ctx->query == outer_query_id_;
    });
    return binder_.FinalizeQueryCaptures();
  }

  // Populate window_query_id_ and allocate synthetic window_source_id_.
  [[nodiscard]] BindExpected<void> PopulateWindowQueryAndSource() {
    const std::size_t passthrough_count = passthroughs_.size();
    const std::size_t window_count = bound_invocations_.size();
    output_width_ = passthrough_count + window_count;

    auto allocated_window_source = binder_.AllocateSourceId({});
    if (!allocated_window_source.has_value()) {
      return std::unexpected(allocated_window_source.error());
    }
    window_source_id_ = *allocated_window_source;
    win_col_begin_ = binder_.impl_->source_columns.size();

    std::vector<BoundResultColumn> window_output_columns;
    window_output_columns.reserve(output_width_);
    for (std::size_t p = 0; p < passthrough_count; ++p) {
      const PassThroughSlot& slot = passthroughs_[p];
      const BoundExpression& sample = binder_.impl_->expressions[slot.expression.value()];
      std::string_view col_name{};
      OptionalStringView declared_type{};
      TypeAffinity affinity = sample.properties.affinity;
      std::string_view collation_name = "BINARY";
      bool is_bin = true;
      OptionalStringView origin_db{};
      OptionalStringView origin_tbl{};
      OptionalStringView origin_col{};
      if (const std::optional<BoundSourceLeafIdentity> slot_leaf = slot.leaf;
          slot_leaf.has_value() && slot_leaf->column.has_value()) {
        const BoundSourceColumnId orig_col_id = *slot_leaf->column;
        const BoundSourceColumn& orig = binder_.impl_->source_columns[orig_col_id.value()];
        const ResolvedSourceColumnMetadata orig_meta =
            binder_.ResolveSourceColumnMetadata(orig_col_id);
        col_name = orig.name;
        declared_type = orig_meta.declared_type;
        affinity = orig.affinity;
        if (orig.collation_name.empty() || orig.is_binary_collation) {
          collation_name = "BINARY";
          is_bin = true;
        } else {
          collation_name = orig.collation_name;
          is_bin = false;
        }
        origin_db = orig_meta.origin_database;
        origin_tbl = orig_meta.origin_table;
        origin_col = orig_meta.origin_column;
      } else if (const auto coll = sample.properties.collation; coll.has_value()) {
        const std::string& coll_str = binder_.impl_->collations[coll->value()].name;
        if (coll_str != "BINARY") {
          collation_name = binder_.InternSourceString(coll_str);
          is_bin = false;
        }
      }
      const BoundSourceColumnId new_col_id{
          static_cast<std::uint32_t>(binder_.impl_->source_columns.size())};
      binder_.impl_->source_columns.push_back(BoundSourceColumn{
          .name = col_name,
          .collation_name = collation_name,
          .source = window_source_id_,
          .source_column_begin = static_cast<std::uint32_t>(win_col_begin_),
          .affinity = affinity,
          .is_binary_collation = is_bin,
      });
      if (declared_type.has_value() || origin_db.has_value() || origin_tbl.has_value() ||
          origin_col.has_value()) {
        binder_.RecordNonCatalogColumnMeta(NonCatalogColumnMeta{
            .column = new_col_id,
            .declared_type = declared_type,
            .origin_database = origin_db,
            .origin_table = origin_tbl,
            .origin_column = origin_col,
        });
      }
      window_output_columns.push_back(BoundResultColumn{
          .expression = slot.expression,
          .affinity = affinity,
          .name = col_name,
          .declared_type = declared_type,
          .database_name = origin_db,
          .table_name = origin_tbl,
          .origin_name = origin_col,
      });
    }
    for (std::size_t w = 0; w < window_count; ++w) {
      binder_.impl_->source_columns.push_back(BoundSourceColumn{
          .name = {},
          .collation_name = "BINARY",
          .source = window_source_id_,
          .source_column_begin = static_cast<std::uint32_t>(win_col_begin_),
          .affinity = TypeAffinity::None,
          .is_binary_collation = true,
      });
      window_output_columns.push_back(BoundResultColumn{
          .expression = input_columns_.front().expression,
          .affinity = TypeAffinity::None,
          .name = {},
          .declared_type = std::nullopt,
      });
    }

    binder_.Query(window_query_id_).output_columns = std::move(window_output_columns);
    binder_.Query(window_query_id_).captures = binder_.Query(input_query_id_).captures;
    binder_.Query(window_query_id_).window = std::make_unique<BoundWindowQuery>(BoundWindowQuery{
        .input_query = input_query_id_,
        .input_column_count = static_cast<std::uint32_t>(input_columns_.size()),
        .passthrough_count = static_cast<std::uint32_t>(passthrough_count),
        .invocations = std::move(bound_invocations_),
    });
    return {};
  }

  [[nodiscard]] bool OwnsInputSource(BoundSourceId source) const noexcept {
    return std::ranges::find(input_source_states_, source, &SourceState::id) !=
           input_source_states_.end();
  }

  [[nodiscard]] std::optional<BoundSourceColumnId> FindPassthroughLeaf(
      const BoundSourceLeafIdentity& leaf) const noexcept {
    for (std::size_t p = 0; p < passthroughs_.size(); ++p) {
      if (const std::optional<BoundSourceLeafIdentity> existing = passthroughs_[p].leaf;
          existing.has_value() && *existing == leaf) {
        return BoundSourceColumnId{static_cast<std::uint32_t>(win_col_begin_ + p)};
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<BoundSourceColumnId> FindPassthroughAggregate(
      BoundAggregateInvocationId agg) const noexcept {
    for (std::size_t p = 0; p < passthroughs_.size(); ++p) {
      if (const std::optional<BoundAggregateInvocationId> existing = passthroughs_[p].aggregate;
          existing.has_value() && *existing == agg) {
        return BoundSourceColumnId{static_cast<std::uint32_t>(win_col_begin_ + p)};
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] BindExpected<BoundExpressionId> MakeWindowColumnExpr(BoundExpressionId orig_id,
                                                                     SourceSpan expr_span,
                                                                     BoundSourceColumnId col_id,
                                                                     ExpressionProperties props) {
    props.contains_window = false;
    props.contains_aggregate = false;
    props.references_aggregate = false;
    auto created = binder_.AppendExpression(expr_span, BoundColumnExpression{.column = col_id},
                                            props, ExpressionFlagSource::ExplicitProperties);
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    rewritten_cache_.emplace(orig_id.value(), *created);
    return *created;
  }

  [[nodiscard]] BindExpected<BoundExpressionId> RewriteExpression(BoundExpressionId id) {
    if (const auto it = rewritten_cache_.find(id.value()); it != rewritten_cache_.end()) {
      return it->second;
    }
    const SourceSpan expr_span = binder_.impl_->expressions[id.value()].span;
    const ExpressionProperties orig_props = binder_.Properties(id);

    if (const auto* win_call =
            std::get_if<BoundWindowCallExpression>(&binder_.impl_->expressions[id.value()].payload);
        win_call != nullptr && win_call->owner == outer_query_id_) {
      const BoundSourceColumnId col_id{
          static_cast<std::uint32_t>(win_col_begin_ + passthroughs_.size() + win_call->invocation)};
      return MakeWindowColumnExpr(id, expr_span, col_id, orig_props);
    }
    if (const auto identity = BoundSourceLeafIdentityOf(binder_.impl_->expressions[id.value()],
                                                        binder_.impl_->source_columns);
        identity.has_value() && OwnsInputSource(identity->source)) {
      const auto col_id = FindPassthroughLeaf(*identity);
      if (!col_id.has_value()) {
        return std::unexpected(binder_.BinderError(BindErrorCode::InternalInvariant, expr_span,
                                                   "window pass-through source leaf is missing"));
      }
      return MakeWindowColumnExpr(id, expr_span, *col_id, orig_props);
    }
    if (const auto* agg_call = std::get_if<BoundAggregateCallExpression>(
            &binder_.impl_->expressions[id.value()].payload);
        agg_call != nullptr && local_aggregates_.contains(agg_call->invocation.value())) {
      const auto col_id = FindPassthroughAggregate(agg_call->invocation);
      if (!col_id.has_value()) {
        return std::unexpected(binder_.BinderError(BindErrorCode::InternalInvariant, expr_span,
                                                   "window pass-through aggregate is missing"));
      }
      return MakeWindowColumnExpr(id, expr_span, *col_id, orig_props);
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
        binder_.impl_->expressions[id.value()].payload);
    if (!cloned_payload.has_value()) {
      rewritten_cache_.emplace(id.value(), id);
      return id;
    }

    bool changed = orig_props.contains_window || orig_props.contains_aggregate ||
                   orig_props.references_aggregate;
    const auto rewrite_child = [&](BoundExpressionId& child) -> BindExpected<void> {
      auto next = RewriteExpression(child);
      if (!next.has_value()) {
        return std::unexpected(next.error());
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
      return std::unexpected(child_status.error());
    }
    if (!changed) {
      rewritten_cache_.emplace(id.value(), id);
      return id;
    }
    ExpressionProperties new_props = orig_props;
    new_props.contains_window = false;
    new_props.contains_aggregate = false;
    new_props.references_aggregate = false;
    auto created = binder_.AppendExpression(expr_span, std::move(*cloned_payload), new_props,
                                            ExpressionFlagSource::ExplicitProperties);
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    rewritten_cache_.emplace(id.value(), *created);
    return *created;
  }

  [[nodiscard]] BindExpected<void> RewriteExprInPlace(BoundExpressionId& id) {
    auto rewritten = RewriteExpression(id);
    if (!rewritten.has_value()) {
      return std::unexpected(rewritten.error());
    }
    id = *rewritten;
    return {};
  }

  [[nodiscard]] BindExpected<void> RewriteOptionalExpr(std::optional<BoundExpressionId>& id) {
    if (!id.has_value()) {
      return {};
    }
    return RewriteExprInPlace(*id);
  }

  [[nodiscard]] BindExpected<void> RewriteSelectCore(BoundSelectCore& sel) {
    for (BoundTableSource& src : sel.table_sources) {
      if (const std::optional<BoundQueryId> sub_q = src.subquery; sub_q.has_value()) {
        if (auto r = RewriteSubqueryTree(*sub_q); !r.has_value()) {
          return r;
        }
      }
      for (BoundVirtualArgument& arg : src.mutable_virtual_arguments()) {
        if (auto r = RewriteExprInPlace(arg.expression); !r.has_value()) {
          return r;
        }
      }
      if (src.on.has_value()) {
        if (auto r = RewriteExprInPlace(*src.on); !r.has_value()) {
          return r;
        }
      }
    }
    if (auto r = RewriteOptionalExpr(sel.where); !r.has_value()) {
      return r;
    }
    if (auto r = RewriteOptionalExpr(sel.pre_having_where); !r.has_value()) {
      return r;
    }
    for (BoundResultColumn& col : sel.result_columns) {
      if (auto r = RewriteExprInPlace(col.expression); !r.has_value()) {
        return r;
      }
    }
    if (sel.aggregate.has_value()) {
      BoundAggregateProgram& agg = *sel.aggregate;
      for (BoundGroupingTerm& grp : agg.group_by) {
        if (auto r = RewriteExprInPlace(grp.expression); !r.has_value()) {
          return r;
        }
      }
      if (auto r = RewriteOptionalExpr(agg.having); !r.has_value()) {
        return r;
      }
      for (const BoundAggregateInvocationId inv_id : agg.invocations) {
        BoundAggregateInvocation& inv = binder_.impl_->aggregate_invocations[inv_id.value()];
        for (BoundExpressionId& arg : inv.arguments) {
          if (auto r = RewriteExprInPlace(arg); !r.has_value()) {
            return r;
          }
        }
        for (BoundOrderingTerm& ord : inv.order_by) {
          if (auto r = RewriteExprInPlace(ord.expression); !r.has_value()) {
            return r;
          }
        }
        if (auto r = RewriteOptionalExpr(inv.filter); !r.has_value()) {
          return r;
        }
      }
      for (BoundExpressionId& leaf : agg.source_leaves) {
        if (auto r = RewriteExprInPlace(leaf); !r.has_value()) {
          return r;
        }
      }
      for (BoundExpressionId& leaf : agg.representative_leaves) {
        if (auto r = RewriteExprInPlace(leaf); !r.has_value()) {
          return r;
        }
      }
    }
    return {};
  }

  // Rewrite captures on a correlated subquery to point to window_source_id_.
  [[nodiscard]] BindExpected<void> RewriteSubqueryCaptures(BoundQuery& sub) {
    std::vector<BoundQueryCapture> updated_captures;
    updated_captures.reserve(sub.captures.size());
    for (const BoundQueryCapture& cap : sub.captures) {
      if (const auto* leaf = std::get_if<BoundSourceCapture>(&cap);
          leaf != nullptr && OwnsInputSource(leaf->identity.source)) {
        const auto col_id = FindPassthroughLeaf(leaf->identity);
        if (col_id.has_value()) {
          const BoundSourceLeafIdentity new_id{.source = window_source_id_, .column = col_id};
          std::optional<BoundExpressionId> new_val;
          if (const std::optional<BoundExpressionId> orig_val = leaf->value; orig_val.has_value()) {
            auto r = RewriteExpression(*orig_val);
            if (!r.has_value()) {
              return std::unexpected(r.error());
            }
            new_val = *r;
          }
          if (FindSourceCapture(std::span{updated_captures}, new_id) == nullptr) {
            updated_captures.emplace_back(BoundSourceCapture{.identity = new_id, .value = new_val});
          }
          continue;
        }
      } else if (const auto* agg_cap = std::get_if<BoundAggregateContextCapture>(&cap);
                 agg_cap != nullptr && agg_cap->query == outer_query_id_) {
        if (const auto* call = std::get_if<BoundAggregateCallExpression>(
                &binder_.impl_->expressions[agg_cap->expression.value()].payload);
            call != nullptr && local_aggregates_.contains(call->invocation.value())) {
          const auto col_id = FindPassthroughAggregate(call->invocation);
          if (col_id.has_value()) {
            auto r = RewriteExpression(agg_cap->expression);
            if (!r.has_value()) {
              return std::unexpected(r.error());
            }
            const BoundSourceLeafIdentity new_id{.source = window_source_id_, .column = col_id};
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
  }

  [[nodiscard]] BindExpected<void> RewriteSubqueryTree(BoundQueryId sub_id) {
    if (!rewritten_subqueries_.insert(sub_id.value()).second) {
      return {};
    }
    BoundQuery& sub = binder_.Query(sub_id);
    if (sub.recursive != nullptr) {
      if (auto r = RewriteSubqueryTree(sub.recursive->base_query); !r.has_value()) {
        return r;
      }
      for (const BoundQueryId step_id : sub.recursive->step_queries) {
        if (auto r = RewriteSubqueryTree(step_id); !r.has_value()) {
          return r;
        }
      }
    }
    if (sub.window != nullptr) {
      if (auto r = RewriteSubqueryTree(sub.window->input_query); !r.has_value()) {
        return r;
      }
    }
    for (std::size_t c = 0; c < sub.core_count; ++c) {
      BoundQueryCore& core = binder_.impl_->query_cores[sub.core_begin + c];
      if (auto* sel = std::get_if<BoundSelectCore>(&core); sel != nullptr) {
        if (auto r = RewriteSelectCore(*sel); !r.has_value()) {
          return r;
        }
      } else if (auto* vals = std::get_if<BoundValuesCore>(&core); vals != nullptr) {
        for (auto& row : vals->rows) {
          for (BoundExpressionId& cell : row) {
            if (auto r = RewriteExprInPlace(cell); !r.has_value()) {
              return r;
            }
          }
        }
      }
    }
    for (BoundOrderingTerm& ord : sub.order_by) {
      if (auto r = RewriteExprInPlace(ord.expression); !r.has_value()) {
        return r;
      }
    }
    if (sub.limit.has_value()) {
      BoundLimit& lim = *sub.limit;
      if (auto r = RewriteExprInPlace(lim.limit); !r.has_value()) {
        return r;
      }
      if (auto r = RewriteOptionalExpr(lim.offset); !r.has_value()) {
        return r;
      }
    }
    for (BoundResultColumn& col : sub.output_columns) {
      if (auto r = RewriteExprInPlace(col.expression); !r.has_value()) {
        return r;
      }
    }
    return RewriteSubqueryCaptures(sub);
  }

  // Pass B: rewrite outer expressions and correlated subqueries so local leaves, local aggregates,
  // and window calls read directly from window_source_id_ columns.
  [[nodiscard]] BindExpected<void> RewriteOuterExpressionsAndSubqueries() {
    for (BoundResultColumn& col : binder_.impl_->result_columns) {
      if (auto r = RewriteExprInPlace(col.expression); !r.has_value()) {
        return r;
      }
    }
    if (has_single_core_order_) {
      for (BoundOrderingTerm& term : binder_.ActiveQuery().order_by) {
        if (auto r = RewriteExprInPlace(term.expression); !r.has_value()) {
          return r;
        }
      }
    }
    for (const BoundQueryId sub_id : outer_subqueries_) {
      if (auto r = RewriteSubqueryTree(sub_id); !r.has_value()) {
        return r;
      }
    }
    return {};
  }

  // Finalize the outer SelectCore with the single synthetic window_source_id_ table source.
  void FinalizeOuterCore() {
    SourceStateList outer_source_states;
    outer_source_states.push_back(SourceState{
        .id = window_source_id_,
        .name = {},
        .alias = std::nullopt,
        .table = std::nullopt,
        .schema_table = false,
        .subquery = true,
        .source_column_begin = win_col_begin_,
        .source_column_count = output_width_,
    });
    std::vector<BoundTableSource> outer_table_sources;
    outer_table_sources.push_back(BoundTableSource{
        .span = {},
        .id = window_source_id_,
        .table = std::nullopt,
        .subquery = window_query_id_,
        .on = std::nullopt,
        .source_column_begin = static_cast<std::uint32_t>(win_col_begin_),
        .source_column_count = static_cast<std::uint32_t>(output_width_),
        .kind = BoundSourceKind::Subquery,
        .join = SourceJoinKind::First,
    });

    binder_.core_metadata_[outer_core_index_] = CoreBindingMetadata{
        .source_states = std::move(outer_source_states),
        .source_column_begin = win_col_begin_,
        .source_column_count = output_width_,
        .result_definitions = std::move(binder_.impl_->result_definitions),
    };
    binder_.impl_->query_cores[outer_core_index_] = BoundSelectCore{
        .quantifier = binder_.ActiveQuery().destination == BoundQueryDestination::Exists
                          ? SelectQuantifier::Default
                          : quantifier_,
        .table_sources = std::move(outer_table_sources),
        .source_column_begin = win_col_begin_,
        .source_column_count = output_width_,
        .result_columns = std::move(binder_.impl_->result_columns),
        .where = std::nullopt,
        .pre_having_where = std::nullopt,
        .aggregate = std::nullopt,
    };
    binder_.impl_->where.reset();
  }

  StatementBinder& binder_;
  SelectQuantifier quantifier_;
  std::optional<BoundExpressionId> pre_having_where_;
  std::optional<BoundAggregateProgram> aggregate_;
  std::vector<PendingWindowInvocation> pending_windows_;
  BoundQueryId outer_query_id_;
  std::size_t outer_core_index_;
  bool has_single_core_order_;
  BoundQueryId window_query_id_;
  BoundQueryId input_query_id_;
  std::size_t input_core_index_;
  std::unordered_set<std::uint32_t> local_aggregates_;
  std::vector<PassThroughSlot> passthroughs_;
  std::vector<BoundQueryId> outer_subqueries_;
  std::unordered_set<std::uint32_t> visited_outer_subqueries_;
  std::unordered_set<std::uint32_t> collected_exprs_;
  std::vector<BoundResultColumn> input_columns_;
  std::unordered_map<std::uint32_t, std::uint32_t> expr_to_input_col_;
  std::vector<std::pair<BoundSourceLeafIdentity, std::uint32_t>> leaf_to_input_col_;
  std::vector<BoundWindowInvocation> bound_invocations_;
  SourceStateList input_source_states_;
  BoundSourceId window_source_id_{0};
  std::size_t win_col_begin_ = 0U;
  std::size_t output_width_ = 0U;
  std::unordered_map<std::uint32_t, BoundExpressionId> rewritten_cache_;
  std::unordered_set<std::uint32_t> rewritten_subqueries_;
};

BindExpected<void> StatementBinder::RewriteWindowSelectCore(
    SelectQuantifier quantifier, std::optional<BoundExpressionId> pre_having_where,
    std::optional<BoundAggregateProgram> aggregate) {
  if (ActiveQuery().destination == BoundQueryDestination::Exists && !binding_only_ &&
      active_query_has_set_compound_) {
    const NameScopeView names = CurrentNameScope(BindScope{
        .source_columns = true,
        .result_aliases = false,
        .aggregates = AggregatePermission::Allowed,
        .windows = WindowPermission::Allowed,
        .requires_value = true,
    });
    if (auto validated = ValidateResultDefinitionsInSyntaxOrder(names); !validated.has_value()) {
      return validated;
    }
  }

  auto& cold = EnsureCold();
  std::vector<PendingWindowInvocation> pending_windows = std::move(cold.active_windows);
  cold.active_windows.clear();
  cold.active_named_windows.clear();

  if (impl_->nested_queries.size() + 2U >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, {}, "bound query identity overflow"));
  }
  const BoundQueryId outer_query_id = active_query_;
  const BoundQueryId window_query_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = window_query_id,
      .parent = outer_query_id,
      .destination = BoundQueryDestination::Materialized,
  });
  const BoundQueryId input_query_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = input_query_id,
      .parent = window_query_id,
      .destination = BoundQueryDestination::Materialized,
  });

  const std::size_t input_core_index = impl_->query_cores.size();
  impl_->query_cores.emplace_back();
  core_metadata_.emplace_back();
  Query(input_query_id).core_begin = input_core_index;
  Query(input_query_id).core_count = 1U;

  WindowSelectCoreRewriter rewriter{
      *this,
      quantifier,
      pre_having_where,
      std::move(aggregate),
      std::move(pending_windows),
      WindowSelectCoreRewriter::Ids{
          .window_query = window_query_id,
          .input_query = input_query_id,
          .input_core_index = input_core_index,
      },
  };
  return rewriter.Run();
}

}  // namespace modern_sqlite::binder_detail
