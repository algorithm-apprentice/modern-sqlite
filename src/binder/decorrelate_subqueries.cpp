#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/compiler_continuation.hpp"
#include "modern_sqlite/binder/bound_select.hpp"
#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

namespace {

constexpr std::size_t kMaxDecorrelateDepth = 64U;
constexpr std::size_t kMaxDecorrelateCloneDepth = 160U;

[[nodiscard]] constexpr bool IsNumericAffinity(TypeAffinity affinity) noexcept {
  return affinity == TypeAffinity::Numeric || affinity == TypeAffinity::Integer ||
         affinity == TypeAffinity::Real;
}

[[nodiscard]] bool IsBuiltinHashJoinCollation(std::string_view name) noexcept {
  return NamesEqual(name, "BINARY") || NamesEqual(name, "NOCASE") || NamesEqual(name, "RTRIM");
}

enum class EmptyGroupAggregateDefault : std::uint8_t {
  Unsupported,
  IntegerZero,
  RealZero,
  NullValue,
};

[[nodiscard]] EmptyGroupAggregateDefault ClassifyEmptyGroupAggregate(
    const BoundAggregateFunction& fn) noexcept {
  if (!fn.is_builtin) {
    return EmptyGroupAggregateDefault::Unsupported;
  }
  if (NamesEqual(fn.name, "count")) {
    return EmptyGroupAggregateDefault::IntegerZero;
  }
  if (NamesEqual(fn.name, "total")) {
    return EmptyGroupAggregateDefault::RealZero;
  }
  // Exclude group_concat/string_agg because an unmatched inner group could exceed
  // maximum_value_bytes (TooLarge), breaking SQLite 3.54.0 error parity.
  if (NamesEqual(fn.name, "sum") || NamesEqual(fn.name, "avg") || NamesEqual(fn.name, "min") ||
      NamesEqual(fn.name, "max")) {
    return EmptyGroupAggregateDefault::NullValue;
  }
  return EmptyGroupAggregateDefault::Unsupported;
}

// Built-in scalar functions that are mathematically total (never raise runtime errors on any
// SqlValue input and never produce non-zero subtypes). Eager evaluation over unmatched inner rows
// is guaranteed to preserve exact SQLite 3.54.0 accept/reject parity.
[[nodiscard]] bool IsTotalNonFallibleBuiltinScalar(const BoundScalarFunction& fn) noexcept {
  if (!fn.is_builtin || !fn.deterministic) {
    return false;
  }
  return NamesEqual(fn.name, "nullif") || NamesEqual(fn.name, "typeof") ||
         NamesEqual(fn.name, "length") || NamesEqual(fn.name, "octet_length") ||
         NamesEqual(fn.name, "lower") || NamesEqual(fn.name, "upper") ||
         NamesEqual(fn.name, "trim") || NamesEqual(fn.name, "ltrim") ||
         NamesEqual(fn.name, "rtrim") || NamesEqual(fn.name, "instr") ||
         NamesEqual(fn.name, "substr") || NamesEqual(fn.name, "substring") ||
         NamesEqual(fn.name, "unicode") || NamesEqual(fn.name, "sign") ||
         NamesEqual(fn.name, "round") || NamesEqual(fn.name, "min") || NamesEqual(fn.name, "max") ||
         NamesEqual(fn.name, "likelihood") || NamesEqual(fn.name, "likely") ||
         NamesEqual(fn.name, "unlikely");
}

}  // namespace

struct SubqueryDecorrelator final : protected BindErrorContext {
  SubqueryDecorrelator(BindErrorSlot& slot, BoundSelect::Impl* impl_ptr) noexcept
      : BindErrorContext(slot), impl(impl_ptr) {}

  BoundSelect::Impl* impl = nullptr;

  [[nodiscard]] BoundQuery& Query(BoundQueryId id) noexcept {
    return id.value() == 0U ? impl->root_query : impl->nested_queries[id.value() - 1U];
  }

  [[nodiscard]] const BoundQuery& Query(BoundQueryId id) const noexcept {
    return id.value() == 0U ? impl->root_query : impl->nested_queries[id.value() - 1U];
  }

  [[nodiscard]] std::size_t QueryCount() const noexcept { return impl->nested_queries.size() + 1U; }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendExpression(
      SourceSpan span, BoundExpressionPayload payload, BoundExpressionProperties props,
      std::optional<ExpressionId> origin = std::nullopt) {
    if (impl->expressions.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, span, "bound expression arena overflow"));
    }
    const std::size_t next_size = impl->expressions.size() + 1U;
    if (impl->expressions.capacity() < next_size) {
      const std::size_t cap = impl->expressions.capacity();
      const std::size_t grown =
          cap <= (std::numeric_limits<std::size_t>::max() / 2U) ? cap * 2U : next_size;
      impl->expressions.reserve(std::max(next_size, grown));
    }
    if (impl->expression_origins.capacity() < next_size) {
      const std::size_t cap = impl->expression_origins.capacity();
      const std::size_t grown =
          cap <= (std::numeric_limits<std::size_t>::max() / 2U) ? cap * 2U : next_size;
      impl->expression_origins.reserve(std::max(next_size, grown));
    }
    const BoundExpressionId id{static_cast<std::uint32_t>(impl->expressions.size())};
    if (const auto* call = std::get_if<BoundScalarCallExpression>(&payload); call != nullptr) {
      impl->max_scalar_arg_count = std::max(impl->max_scalar_arg_count, call->arguments.size());
    } else if (const auto* coal = std::get_if<BoundCoalesceExpression>(&payload); coal != nullptr) {
      impl->max_scalar_arg_count = std::max(impl->max_scalar_arg_count, coal->arguments.size());
    } else if (const auto* cond = std::get_if<BoundConditionalExpression>(&payload);
               cond != nullptr) {
      impl->max_scalar_arg_count = std::max(impl->max_scalar_arg_count, cond->arguments.size());
    }
    impl->expressions.push_back(BoundExpression{
        .span = span,
        .properties = props,
        .payload = std::move(payload),
    });
    impl->expression_origins.push_back(origin);
    return id;
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendLogicalAnd(BoundExpressionId lhs,
                                                                 BoundExpressionId rhs) {
    const BoundExpression& left_expr = impl->expressions[lhs.value()];
    const BoundExpression& right_expr = impl->expressions[rhs.value()];
    const SourceSpan span =
        SourceSpan::FromBounds(std::min(left_expr.span.begin(), right_expr.span.begin()),
                               std::max(left_expr.span.end(), right_expr.span.end()))
            .value_or(left_expr.span);
    const BoundExpressionProperties props{
        .affinity = TypeAffinity::None,
        .has_subquery_flag =
            left_expr.properties.has_subquery_flag || right_expr.properties.has_subquery_flag,
        .has_function_flag =
            left_expr.properties.has_function_flag || right_expr.properties.has_function_flag,
        .contains_window =
            left_expr.properties.contains_window || right_expr.properties.contains_window,
        .outer_trigger_row_ref = left_expr.properties.outer_trigger_row_ref ||
                                 right_expr.properties.outer_trigger_row_ref,
        .on_origin = std::nullopt,
        .collation = std::nullopt,
        .has_explicit_collation = false,
        .truth_hint = BoundTruthHint::None,
        .contains_aggregate =
            left_expr.properties.contains_aggregate || right_expr.properties.contains_aggregate,
        .references_aggregate =
            left_expr.properties.references_aggregate || right_expr.properties.references_aggregate,
    };
    return AppendExpression(span,
                            BoundBinaryExpression{
                                .operation = BoundBinaryOperation::LogicalAnd,
                                .left = lhs,
                                .right = rhs,
                            },
                            props);
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendIsNotNull(BoundExpressionId operand,
                                                                BoundCollationId collation) {
    // Copy by value BEFORE AppendExpression, which may reallocate impl->expressions!
    const SourceSpan op_span = impl->expressions[operand.value()].span;
    const BoundExpressionProperties op_props = impl->expressions[operand.value()].properties;
    auto null_lit =
        AppendExpression(op_span, BoundLiteralExpression{}, BoundExpressionProperties{});
    if (!null_lit.has_value()) {
      return std::unexpected(null_lit.error());
    }
    const BoundExpressionProperties props{
        .affinity = TypeAffinity::None,
        .has_subquery_flag = op_props.has_subquery_flag,
        .has_function_flag = op_props.has_function_flag,
        .contains_window = op_props.contains_window,
        .outer_trigger_row_ref = op_props.outer_trigger_row_ref,
        .on_origin = std::nullopt,
        .collation = std::nullopt,
        .has_explicit_collation = false,
        .truth_hint = BoundTruthHint::None,
        .contains_aggregate = op_props.contains_aggregate,
        .references_aggregate = op_props.references_aggregate,
    };
    return AppendExpression(op_span,
                            BoundComparisonExpression{
                                .comparison = SqlComparison::IsNot,
                                .affinity = TypeAffinity::None,
                                .collation = collation,
                                .left = operand,
                                .right = *null_lit,
                            },
                            props);
  }

  [[nodiscard]] bool ExpressionExceedsDepth(BoundExpressionId root, std::size_t max_depth) const {
    struct Frame {
      BoundExpressionId id;
      std::size_t depth = 0U;
      std::size_t next_child = 0U;
    };
    compiler_detail::ContinuationStack<Frame, 8U> pending;
    Frame current{.id = root, .depth = 0U};
    while (true) {
      if (current.depth > max_depth || current.id.value() >= impl->expressions.size()) {
        return true;
      }
      const BoundExpression& expr = impl->expressions[current.id.value()];
      const auto child = OrdinaryExpressionChild(expr, current.next_child);
      if (child.has_value()) {
        ++current.next_child;
        if (OrdinaryExpressionChild(expr, current.next_child).has_value()) {
          pending.Push(Frame{current});
        }
        current = Frame{.id = *child, .depth = current.depth + 1U};
      } else if (pending.empty()) {
        return false;
      } else {
        current = pending.Pop();
      }
    }
  }

  [[nodiscard]] BoundExpressionId UnwrapTransparent(BoundExpressionId expr) const noexcept {
    for (std::size_t depth = 0U; depth < 16U && expr.value() < impl->expressions.size(); ++depth) {
      const auto& payload = impl->expressions[expr.value()].payload;
      if (const auto* collate = std::get_if<BoundCollateExpression>(&payload); collate != nullptr) {
        expr = collate->operand;
        continue;
      }
      if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
          alias != nullptr) {
        expr = alias->target;
        continue;
      }
      break;
    }
    return expr;
  }

  [[nodiscard]] bool IsProvablyStoredNumericExpr(BoundExpressionId expr) const noexcept {
    expr = UnwrapTransparent(expr);
    if (expr.value() >= impl->expressions.size()) {
      return false;
    }
    const auto& payload = impl->expressions[expr.value()].payload;
    if (std::holds_alternative<BoundRowIdExpression>(payload)) {
      return true;
    }
    if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
      return cast->target == CastTarget::Integer || cast->target == CastTarget::Real ||
             cast->target == CastTarget::Numeric;
    }
    if (const auto* col = std::get_if<BoundColumnExpression>(&payload); col != nullptr) {
      if (col->column.value() < impl->source_columns.size()) {
        const BoundSourceColumn& sc = impl->source_columns[col->column.value()];
        return sc.catalog_column.has_value() && IsNumericAffinity(sc.affinity);
      }
    }
    return false;
  }

  [[nodiscard]] bool IsProvablyNonNumericExpr(BoundExpressionId expr) const noexcept {
    expr = UnwrapTransparent(expr);
    if (expr.value() >= impl->expressions.size()) {
      return false;
    }
    const auto& payload = impl->expressions[expr.value()].payload;
    if (const auto* lit = std::get_if<BoundLiteralExpression>(&payload); lit != nullptr) {
      const SqlValueType t = lit->value.type();
      return t == SqlValueType::Text || t == SqlValueType::Blob || t == SqlValueType::Null;
    }
    if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
      return cast->target == CastTarget::Text || cast->target == CastTarget::Blob;
    }
    if (const auto* col = std::get_if<BoundColumnExpression>(&payload); col != nullptr) {
      if (col->column.value() < impl->source_columns.size()) {
        const BoundSourceColumn& sc = impl->source_columns[col->column.value()];
        return sc.catalog_column.has_value() && sc.affinity == TypeAffinity::Text;
      }
    }
    return false;
  }

  struct KeyAffinities {
    TypeAffinity build = TypeAffinity::None;
    TypeAffinity probe = TypeAffinity::None;
  };

  struct KeyExprPair {
    BoundExpressionId inner{0};
    BoundExpressionId outer{0};
  };

  [[nodiscard]] std::optional<KeyAffinities> ResolveKeyAffinities(
      const BoundComparisonExpression& comparison, KeyExprPair keys) const noexcept {
    if (comparison.affinity == TypeAffinity::None || comparison.affinity == TypeAffinity::Blob) {
      return KeyAffinities{.build = TypeAffinity::None, .probe = TypeAffinity::None};
    }
    if (IsNumericAffinity(comparison.affinity)) {
      const TypeAffinity build =
          IsProvablyStoredNumericExpr(keys.inner) ? TypeAffinity::None : TypeAffinity::Numeric;
      return KeyAffinities{.build = build, .probe = TypeAffinity::Numeric};
    }
    if (comparison.affinity == TypeAffinity::Text) {
      const bool inner_non_num = IsProvablyNonNumericExpr(keys.inner);
      const bool outer_non_num = IsProvablyNonNumericExpr(keys.outer);
      if (inner_non_num && outer_non_num) {
        return KeyAffinities{.build = TypeAffinity::None, .probe = TypeAffinity::None};
      }
      if (outer_non_num) {
        return KeyAffinities{.build = TypeAffinity::Text, .probe = TypeAffinity::None};
      }
      if (inner_non_num) {
        return KeyAffinities{.build = TypeAffinity::None, .probe = TypeAffinity::Text};
      }
      return std::nullopt;
    }
    return std::nullopt;
  }

  struct ExprInspect {
    bool deterministic_no_subquery = true;
    bool non_fallible_for_build = true;
    bool has_inner_source = false;
    bool has_parent_source = false;
    bool has_other_source = false;
    bool has_inner_aggregate = false;
    bool has_parent_aggregate = false;
    bool has_other_aggregate = false;
  };

  [[nodiscard]] ExprInspect InspectExpr(BoundExpressionId root,
                                        const std::unordered_set<std::uint32_t>& inner_sources,
                                        const std::unordered_set<std::uint32_t>& parent_sources,
                                        BoundQueryId inner_qid, BoundQueryId parent_qid) const {
    ExprInspect out{};
    struct Frame {
      BoundExpressionId id;
      std::size_t next_child = 0U;
    };
    compiler_detail::ContinuationStack<Frame, 8U> pending;
    Frame current{.id = root};
    while (true) {
      if (current.id.value() >= impl->expressions.size()) {
        out.deterministic_no_subquery = false;
        return out;
      }
      const BoundExpression& expr = impl->expressions[current.id.value()];
      if (current.next_child == 0U) {
        if (expr.properties.contains_window || expr.properties.outer_trigger_row_ref) {
          out.deterministic_no_subquery = false;
        }
        std::visit(
            [&](const auto& payload) {
              using P = std::decay_t<decltype(payload)>;
              if constexpr (std::is_same_v<P, BoundColumnExpression>) {
                if (payload.column.value() >= impl->source_columns.size()) {
                  out.deterministic_no_subquery = false;
                  return;
                }
                const std::uint32_t sid =
                    impl->source_columns[payload.column.value()].source.value();
                if (inner_sources.contains(sid)) {
                  out.has_inner_source = true;
                } else if (parent_sources.contains(sid)) {
                  out.has_parent_source = true;
                } else {
                  out.has_other_source = true;
                }
              } else if constexpr (std::is_same_v<P, BoundRowIdExpression>) {
                const std::uint32_t sid = payload.source.value();
                if (inner_sources.contains(sid)) {
                  out.has_inner_source = true;
                } else if (parent_sources.contains(sid)) {
                  out.has_parent_source = true;
                } else {
                  out.has_other_source = true;
                }
              } else if constexpr (std::is_same_v<P, BoundAggregateCallExpression>) {
                if (payload.invocation.value() >= impl->aggregate_invocations.size()) {
                  out.has_other_aggregate = true;
                } else {
                  const BoundQueryId owner =
                      impl->aggregate_invocations[payload.invocation.value()].owner;
                  if (owner == inner_qid) {
                    out.has_inner_aggregate = true;
                  } else if (owner == parent_qid) {
                    out.has_parent_aggregate = true;
                  } else {
                    out.has_other_aggregate = true;
                  }
                }
              } else if constexpr (std::is_same_v<P, BoundAffinityExpression>) {
                if (payload.check_strict) {
                  out.non_fallible_for_build = false;
                }
              } else if constexpr (std::is_same_v<P, BoundBinaryExpression>) {
                if (payload.operation == BoundBinaryOperation::Concatenate) {
                  out.non_fallible_for_build = false;
                }
              } else if constexpr (std::is_same_v<P, BoundScalarCallExpression>) {
                if (payload.function.value() >= impl->functions.size() ||
                    !impl->functions[payload.function.value()].deterministic) {
                  out.deterministic_no_subquery = false;
                  out.non_fallible_for_build = false;
                } else if (!IsTotalNonFallibleBuiltinScalar(
                               impl->functions[payload.function.value()])) {
                  out.non_fallible_for_build = false;
                }
              } else if constexpr (std::is_same_v<P, BoundInExpression>) {
                if (payload.query.has_value()) {
                  out.deterministic_no_subquery = false;
                  out.non_fallible_for_build = false;
                }
              } else if constexpr (std::is_same_v<P, BoundSubqueryExpression> ||
                                   std::is_same_v<P, BoundWindowCallExpression> ||
                                   std::is_same_v<P, BoundCurrentTimeExpression> ||
                                   std::is_same_v<P, BoundRaiseExpression>) {
                out.deterministic_no_subquery = false;
                out.non_fallible_for_build = false;
              }
            },
            expr.payload);
      }
      const auto child = OrdinaryExpressionChild(expr, current.next_child);
      if (child.has_value()) {
        ++current.next_child;
        if (OrdinaryExpressionChild(expr, current.next_child).has_value()) {
          pending.Push(Frame{current});
        }
        current = Frame{.id = *child};
      } else if (pending.empty()) {
        return out;
      } else {
        current = pending.Pop();
      }
    }
  }

  void CollectAndConjuncts(BoundExpressionId root, std::vector<BoundExpressionId>* out) const {
    std::vector<BoundExpressionId> worklist;
    worklist.push_back(root);
    while (!worklist.empty()) {
      const BoundExpressionId id = worklist.back();
      worklist.pop_back();
      if (id.value() >= impl->expressions.size()) {
        continue;
      }
      if (const auto* bin =
              std::get_if<BoundBinaryExpression>(&impl->expressions[id.value()].payload);
          bin != nullptr && bin->operation == BoundBinaryOperation::LogicalAnd) {
        worklist.push_back(bin->right);
        worklist.push_back(bin->left);
        continue;
      }
      out->push_back(id);
    }
  }

  void CollectUniqueLeaves(BoundExpressionId root, std::vector<BoundExpressionId>* out,
                           std::vector<BoundSourceLeafIdentity>* seen) const {
    struct Frame {
      BoundExpressionId id;
      std::size_t next_child = 0U;
    };
    compiler_detail::ContinuationStack<Frame, 8U> pending;
    Frame current{.id = root};
    while (true) {
      if (current.id.value() >= impl->expressions.size()) {
        return;
      }
      const BoundExpression& expr = impl->expressions[current.id.value()];
      if (current.next_child == 0U &&
          (std::holds_alternative<BoundColumnExpression>(expr.payload) ||
           std::holds_alternative<BoundRowIdExpression>(expr.payload))) {
        const auto identity = BoundSourceLeafIdentityOf(expr, impl->source_columns);
        if (identity.has_value() && std::ranges::find(*seen, *identity) == seen->end()) {
          seen->push_back(*identity);
          out->push_back(current.id);
        }
      }
      const auto child = OrdinaryExpressionChild(expr, current.next_child);
      if (child.has_value()) {
        ++current.next_child;
        if (OrdinaryExpressionChild(expr, current.next_child).has_value()) {
          pending.Push(Frame{current});
        }
        current = Frame{.id = *child};
      } else if (pending.empty()) {
        return;
      } else {
        current = pending.Pop();
      }
    }
  }

  // Clones `id`, replacing every `BoundAggregateCallExpression` according to `agg_remap` (mapping
  // old BoundAggregateInvocationId -> replacement BoundExpressionId).
  [[nodiscard]] BindExpected<BoundExpressionId> CloneWithAggregateRemap(
      BoundExpressionId id, const std::unordered_map<std::uint32_t, BoundExpressionId>& agg_remap,
      bool clear_aggregate_flags, std::optional<BoundQueryId> alias_context,
      std::unordered_map<std::uint32_t, BoundExpressionId>& cache, std::size_t depth = 0U) {
    if (depth > kMaxDecorrelateCloneDepth) {
      return std::unexpected(BinderError(BindErrorCode::ExpressionDepthExceeded, {},
                                         "decorrelation expression depth exceeded"));
    }
    if (const auto it = cache.find(id.value()); it != cache.end()) {
      return it->second;
    }
    if (id.value() >= impl->expressions.size()) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, {}, "invalid expression id in remap"));
    }
    const SourceSpan expr_span = impl->expressions[id.value()].span;
    const BoundExpressionProperties orig_props = impl->expressions[id.value()].properties;

    if (const auto* agg =
            std::get_if<BoundAggregateCallExpression>(&impl->expressions[id.value()].payload);
        agg != nullptr) {
      const auto it = agg_remap.find(agg->invocation.value());
      if (it == agg_remap.end()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, expr_span,
                                           "unmapped aggregate invocation in decorrelation"));
      }
      cache.emplace(id.value(), it->second);
      return it->second;
    }

    std::optional<BoundExpressionPayload> cloned_payload;
    std::visit(
        [&](const auto& node) {
          using P = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<P, BoundUnaryExpression> ||
                        std::is_same_v<P, BoundTruthTestExpression> ||
                        std::is_same_v<P, BoundLikelihoodExpression> ||
                        std::is_same_v<P, BoundCollateExpression> ||
                        std::is_same_v<P, BoundCastExpression> ||
                        std::is_same_v<P, BoundAffinityExpression> ||
                        std::is_same_v<P, BoundAliasReferenceExpression> ||
                        std::is_same_v<P, BoundBinaryExpression> ||
                        std::is_same_v<P, BoundComparisonExpression> ||
                        std::is_same_v<P, BoundBetweenExpression> ||
                        std::is_same_v<P, BoundCaseExpression> ||
                        std::is_same_v<P, BoundScalarCallExpression> ||
                        std::is_same_v<P, BoundCoalesceExpression> ||
                        std::is_same_v<P, BoundConditionalExpression> ||
                        std::is_same_v<P, BoundInExpression>) {
            cloned_payload.emplace(node);
          }
        },
        impl->expressions[id.value()].payload);

    if (!cloned_payload.has_value()) {
      cache.emplace(id.value(), id);
      return id;
    }

    bool changed = false;
    const auto rewrite_child = [&](BoundExpressionId& child) -> BindExpected<void> {
      auto next = CloneWithAggregateRemap(child, agg_remap, clear_aggregate_flags, alias_context,
                                          cache, depth + 1U);
      if (!next.has_value()) {
        return std::unexpected(next.error());
      }
      if (*next != child) {
        child = *next;
        changed = true;
      }
      return {};
    };

    BindExpected<void> status = std::visit(
        [&](auto& node) -> BindExpected<void> {
          using P = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<P, BoundUnaryExpression> ||
                        std::is_same_v<P, BoundTruthTestExpression> ||
                        std::is_same_v<P, BoundLikelihoodExpression> ||
                        std::is_same_v<P, BoundCollateExpression> ||
                        std::is_same_v<P, BoundCastExpression> ||
                        std::is_same_v<P, BoundAffinityExpression>) {
            return rewrite_child(node.operand);
          } else if constexpr (std::is_same_v<P, BoundAliasReferenceExpression>) {
            if (auto r = rewrite_child(node.target); !r.has_value()) {
              return r;
            }
            if (node.context != alias_context) {
              node.context = alias_context;
              changed = true;
            }
            return {};
          } else if constexpr (std::is_same_v<P, BoundBinaryExpression> ||
                               std::is_same_v<P, BoundComparisonExpression>) {
            if (auto r = rewrite_child(node.left); !r.has_value()) {
              return r;
            }
            return rewrite_child(node.right);
          } else if constexpr (std::is_same_v<P, BoundBetweenExpression>) {
            if (auto r = rewrite_child(node.operand); !r.has_value()) {
              return r;
            }
            if (auto r = rewrite_child(node.low); !r.has_value()) {
              return r;
            }
            return rewrite_child(node.high);
          } else if constexpr (std::is_same_v<P, BoundCaseExpression>) {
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
          } else if constexpr (std::is_same_v<P, BoundScalarCallExpression> ||
                               std::is_same_v<P, BoundCoalesceExpression> ||
                               std::is_same_v<P, BoundConditionalExpression>) {
            for (BoundExpressionId& arg : node.arguments) {
              if (auto r = rewrite_child(arg); !r.has_value()) {
                return r;
              }
            }
            return {};
          } else if constexpr (std::is_same_v<P, BoundInExpression>) {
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
    if (!status.has_value()) {
      return std::unexpected(status.error());
    }
    if (!changed && !clear_aggregate_flags) {
      cache.emplace(id.value(), id);
      return id;
    }
    BoundExpressionProperties new_props = orig_props;
    if (clear_aggregate_flags) {
      new_props.contains_aggregate = false;
      new_props.references_aggregate = false;
    }
    new_props.truth_hint = BoundTruthHint::None;
    new_props.on_origin.reset();
    auto created = AppendExpression(expr_span, std::move(*cloned_payload), new_props, std::nullopt);
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    cache.emplace(id.value(), *created);
    return *created;
  }

  [[nodiscard]] bool AnyChildQueryHasParent(BoundQueryId parent_id) const noexcept {
    for (const BoundQuery& q : impl->nested_queries) {
      if (!q.elided && q.parent == parent_id) {
        return true;
      }
    }
    return false;
  }

  struct ExtractedKey {
    BoundExpressionId inner_expr{0};
    BoundExpressionId outer_expr{0};
    BoundCollationId collation{0};
    TypeAffinity build_affinity = TypeAffinity::None;
    TypeAffinity probe_affinity = TypeAffinity::None;
    bool reject_null = true;
  };

  struct DecorrelationPlan {
    BoundQueryId parent_qid{0};
    BoundDecorrelationKind kind = BoundDecorrelationKind::Exists;
    std::unordered_set<std::uint32_t> inner_sources{};
    std::unordered_set<std::uint32_t> parent_sources{};
    std::vector<ExtractedKey> extracted_keys{};
    std::vector<BoundExpressionId> residual_where{};
  };

  [[nodiscard]] std::optional<DecorrelationPlan> ValidateAndPlanDecorrelation(
      BoundQueryId qid, const std::unordered_set<std::uint32_t>& recursive_step_queries) {
    if (qid.value() == 0U || qid.value() >= QueryCount()) {
      return std::nullopt;
    }
    const BoundQuery& q = Query(qid);
    if (q.elided || q.decorrelation_helper || q.decorrelated.has_value() || q.captures.empty() ||
        !q.parent.has_value() || q.parent->value() >= QueryCount() || q.recursive != nullptr ||
        q.window != nullptr || q.core_count != 1U || !q.compound_operators.empty() ||
        q.references_outer_trigger_row || q.core_begin >= impl->query_cores.size()) {
      return std::nullopt;
    }
    if (q.destination != BoundQueryDestination::Exists &&
        q.destination != BoundQueryDestination::Scalar) {
      return std::nullopt;
    }
    if (!BoundQueryHasSingleRowDemand(q, impl->expressions)) {
      return std::nullopt;
    }
    const BoundQueryId parent_qid = *q.parent;
    if (recursive_step_queries.contains(parent_qid.value())) {
      return std::nullopt;
    }
    const BoundQuery& parent = Query(parent_qid);
    if (parent.elided || !parent.captures.empty() || parent.recursive != nullptr ||
        parent.window != nullptr || parent.core_count != 1U || !parent.compound_operators.empty() ||
        parent.core_begin >= impl->query_cores.size()) {
      return std::nullopt;
    }
    const auto* parent_core = std::get_if<BoundSelectCore>(&impl->query_cores[parent.core_begin]);
    const auto* inner_core = std::get_if<BoundSelectCore>(&impl->query_cores[q.core_begin]);
    if (parent_core == nullptr || inner_core == nullptr || inner_core->table_sources.empty() ||
        !inner_core->where.has_value()) {
      return std::nullopt;
    }
    if (AnyChildQueryHasParent(qid)) {
      return std::nullopt;
    }
    for (const BoundTableSource& ts : inner_core->table_sources) {
      if (ts.kind == BoundSourceKind::RecursiveWorkingTable ||
          ts.kind == BoundSourceKind::VirtualTable || ts.kind == BoundSourceKind::Subquery) {
        return std::nullopt;
      }
    }

    // Determine decorrelation kind and validate inner core shape.
    BoundDecorrelationKind kind = BoundDecorrelationKind::Exists;
    if (q.destination == BoundQueryDestination::Exists) {
      if (inner_core->aggregate.has_value()) {
        return std::nullopt;
      }
      kind = BoundDecorrelationKind::Exists;
    } else {
      if (inner_core->result_columns.size() != 1U || q.output_columns.size() != 1U) {
        return std::nullopt;
      }
      if (inner_core->aggregate.has_value()) {
        const BoundAggregateProgram& agg = *inner_core->aggregate;
        if (!agg.group_by.empty() || !agg.representative_leaves.empty() ||
            agg.invocations.empty() || !q.order_by.empty()) {
          return std::nullopt;
        }
        for (const BoundAggregateInvocationId inv_id : agg.invocations) {
          if (inv_id.value() >= impl->aggregate_invocations.size()) {
            return std::nullopt;
          }
          const BoundAggregateInvocation& inv = impl->aggregate_invocations[inv_id.value()];
          if (inv.function.value() >= impl->aggregate_functions.size() ||
              ClassifyEmptyGroupAggregate(impl->aggregate_functions[inv.function.value()]) ==
                  EmptyGroupAggregateDefault::Unsupported) {
            return std::nullopt;
          }
        }
        kind = BoundDecorrelationKind::ScalarAggregate;
      } else {
        if (inner_core->quantifier == SelectQuantifier::Distinct) {
          return std::nullopt;
        }
        kind = BoundDecorrelationKind::ScalarFirstRow;
      }
    }

    // Collect inner and parent BoundSourceIds.
    std::unordered_set<std::uint32_t> inner_sources;
    inner_sources.reserve(inner_core->table_sources.size());
    for (const BoundTableSource& ts : inner_core->table_sources) {
      inner_sources.insert(ts.id.value());
    }
    std::unordered_set<std::uint32_t> parent_sources;
    parent_sources.reserve(parent_core->table_sources.size());
    for (const BoundTableSource& ts : parent_core->table_sources) {
      parent_sources.insert(ts.id.value());
    }

    // Verify all captures belong strictly to `parent` (no grandparent captures!).
    for (const BoundQueryCapture& capture : q.captures) {
      if (const auto* sc = std::get_if<BoundSourceCapture>(&capture); sc != nullptr) {
        if (!parent_sources.contains(sc->identity.source.value())) {
          return std::nullopt;
        }
      } else if (const auto* ac = std::get_if<BoundAggregateContextCapture>(&capture);
                 ac != nullptr) {
        if (ac->query != parent_qid) {
          return std::nullopt;
        }
      } else {
        return std::nullopt;
      }
    }

    // Split inner WHERE conjuncts and extract equi-correlation keys.
    std::vector<BoundExpressionId> conjuncts;
    CollectAndConjuncts(*inner_core->where, &conjuncts);
    std::vector<ExtractedKey> extracted_keys;
    std::vector<BoundExpressionId> residual_where;
    residual_where.reserve(conjuncts.size());

    for (const BoundExpressionId conj : conjuncts) {
      if (conj.value() >= impl->expressions.size()) {
        return std::nullopt;
      }
      const auto* cmp =
          std::get_if<BoundComparisonExpression>(&impl->expressions[conj.value()].payload);
      bool extracted = false;
      if (cmp != nullptr &&
          (cmp->comparison == SqlComparison::Equal || cmp->comparison == SqlComparison::Is) &&
          cmp->collation.value() < impl->collations.size() &&
          IsBuiltinHashJoinCollation(impl->collations[cmp->collation.value()].name)) {
        const ExprInspect li =
            InspectExpr(cmp->left, inner_sources, parent_sources, qid, parent_qid);
        const ExprInspect ri =
            InspectExpr(cmp->right, inner_sources, parent_sources, qid, parent_qid);
        const auto is_inner_only = [](const ExprInspect& i) noexcept {
          return i.deterministic_no_subquery && i.non_fallible_for_build && i.has_inner_source &&
                 !i.has_parent_source && !i.has_other_source && !i.has_inner_aggregate &&
                 !i.has_parent_aggregate && !i.has_other_aggregate;
        };
        const auto is_outer_only = [](const ExprInspect& i) noexcept {
          return i.deterministic_no_subquery && !i.has_inner_source && !i.has_other_source &&
                 !i.has_inner_aggregate && !i.has_other_aggregate &&
                 (i.has_parent_source || i.has_parent_aggregate);
        };
        std::optional<KeyExprPair> pair;
        if (is_inner_only(li) && is_outer_only(ri)) {
          pair = KeyExprPair{.inner = cmp->left, .outer = cmp->right};
        } else if (is_inner_only(ri) && is_outer_only(li)) {
          pair = KeyExprPair{.inner = cmp->right, .outer = cmp->left};
        }
        if (pair.has_value()) {
          const auto aff = ResolveKeyAffinities(*cmp, *pair);
          if (aff.has_value() && !ExpressionExceedsDepth(pair->inner, kMaxDecorrelateDepth) &&
              !ExpressionExceedsDepth(pair->outer, kMaxDecorrelateDepth)) {
            extracted_keys.push_back(ExtractedKey{
                .inner_expr = pair->inner,
                .outer_expr = pair->outer,
                .collation = cmp->collation,
                .build_affinity = aff->build,
                .probe_affinity = aff->probe,
                .reject_null = (cmp->comparison == SqlComparison::Equal),
            });
            extracted = true;
          }
        }
      }
      if (!extracted) {
        residual_where.push_back(conj);
      }
    }

    // Leave room for up to 1 payload column + 2 disk-spill columns (seq + subtype/overflow marker).
    if (extracted_keys.empty() || extracted_keys.size() + 3U > kMaximumRecordFieldCount) {
      return std::nullopt;
    }

    // Verify ZERO outer captures and ZERO non-deterministic / fallible / subquery / deep
    // expressions remain in the companion build query!
    const auto verify_inner_only = [&](BoundExpressionId e, bool allow_agg) -> bool {
      if (ExpressionExceedsDepth(e, kMaxDecorrelateDepth)) {
        return false;
      }
      const ExprInspect info = InspectExpr(e, inner_sources, parent_sources, qid, parent_qid);
      return info.deterministic_no_subquery && info.non_fallible_for_build &&
             !info.has_parent_source && !info.has_other_source && !info.has_parent_aggregate &&
             !info.has_other_aggregate && (allow_agg || !info.has_inner_aggregate);
    };
    for (const BoundExpressionId r : residual_where) {
      if (!verify_inner_only(r, false)) {
        return std::nullopt;
      }
    }
    for (const BoundTableSource& ts : inner_core->table_sources) {
      if (ts.on.has_value() && !verify_inner_only(*ts.on, false)) {
        return std::nullopt;
      }
      for (const BoundVirtualArgument& va : ts.virtual_arguments()) {
        if (!verify_inner_only(va.expression, false)) {
          return std::nullopt;
        }
      }
    }
    if (kind == BoundDecorrelationKind::ScalarFirstRow) {
      if (!verify_inner_only(inner_core->result_columns[0].expression, false)) {
        return std::nullopt;
      }
      for (const BoundOrderingTerm& ot : q.order_by) {
        if (!verify_inner_only(ot.expression, false)) {
          return std::nullopt;
        }
      }
    } else if (kind == BoundDecorrelationKind::ScalarAggregate) {
      if (!verify_inner_only(inner_core->result_columns[0].expression, true)) {
        return std::nullopt;
      }
      const BoundAggregateProgram& agg = *inner_core->aggregate;
      if (agg.having.has_value() && !verify_inner_only(*agg.having, true)) {
        return std::nullopt;
      }
      for (const BoundAggregateInvocationId inv_id : agg.invocations) {
        const BoundAggregateInvocation& inv = impl->aggregate_invocations[inv_id.value()];
        for (const BoundExpressionId arg : inv.arguments) {
          if (!verify_inner_only(arg, false)) {
            return std::nullopt;
          }
        }
        if (inv.filter.has_value() && !verify_inner_only(*inv.filter, false)) {
          return std::nullopt;
        }
        for (const BoundOrderingTerm& ot : inv.order_by) {
          if (!verify_inner_only(ot.expression, false)) {
            return std::nullopt;
          }
        }
      }
    }
    return DecorrelationPlan{
        .parent_qid = parent_qid,
        .kind = kind,
        .inner_sources = std::move(inner_sources),
        .parent_sources = std::move(parent_sources),
        .extracted_keys = std::move(extracted_keys),
        .residual_where = std::move(residual_where),
    };
  }

  [[nodiscard]] BindExpected<bool> SynthesizeDecorrelatedCompanionQuery(
      BoundQueryId qid, const DecorrelationPlan& plan) {
    const BoundQuery& q = Query(qid);
    const BoundQueryId parent_qid = plan.parent_qid;
    const BoundDecorrelationKind kind = plan.kind;
    const auto& inner_sources = plan.inner_sources;
    const auto& parent_sources = plan.parent_sources;
    const auto& extracted_keys = plan.extracted_keys;
    const auto& residual_where = plan.residual_where;
    const auto* inner_core = std::get_if<BoundSelectCore>(&impl->query_cores[q.core_begin]);
    if (inner_core == nullptr) {
      return false;
    }
    // All checks passed — synthesize uncorrelated companion `build_query`!
    if (impl->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max() - 1U) {
      return false;
    }
    const BoundQueryId build_qid{static_cast<std::uint32_t>(impl->nested_queries.size() + 1U)};

    // Re-read inner_core by value before mutating impl->expressions/query_cores/nested_queries.
    const BoundSelectCore inner_copy = std::get<BoundSelectCore>(impl->query_cores[q.core_begin]);
    const std::vector<BoundOrderingTerm> q_order_by = q.order_by;

    struct ArenaRollbackGuard {
      BoundSelect::Impl* owner = nullptr;
      std::size_t expr_size = 0U;
      std::size_t origin_size = 0U;
      std::size_t agg_inv_size = 0U;
      bool committed = false;
      ~ArenaRollbackGuard() {
        if (!committed && owner != nullptr) {
          owner->expressions.erase(
              owner->expressions.begin() + static_cast<std::ptrdiff_t>(expr_size),
              owner->expressions.end());
          owner->expression_origins.erase(
              owner->expression_origins.begin() + static_cast<std::ptrdiff_t>(origin_size),
              owner->expression_origins.end());
          owner->aggregate_invocations.erase(
              owner->aggregate_invocations.begin() + static_cast<std::ptrdiff_t>(agg_inv_size),
              owner->aggregate_invocations.end());
        }
      }
    };
    ArenaRollbackGuard rollback{
        .owner = impl,
        .expr_size = impl->expressions.size(),
        .origin_size = impl->expression_origins.size(),
        .agg_inv_size = impl->aggregate_invocations.size(),
    };

    // Assemble build_core.where = residual_where AND (key_i IS NOT NULL for reject_null keys).
    std::optional<BoundExpressionId> build_where;
    const auto append_where = [&](BoundExpressionId cond) -> BindExpected<void> {
      if (!build_where.has_value()) {
        build_where = cond;
        return {};
      }
      auto merged = AppendLogicalAnd(*build_where, cond);
      if (!merged.has_value()) {
        return std::unexpected(merged.error());
      }
      build_where = *merged;
      return {};
    };
    for (const BoundExpressionId r : residual_where) {
      if (auto added = append_where(r); !added.has_value()) {
        return std::unexpected(added.error());
      }
    }
    for (const ExtractedKey& k : extracted_keys) {
      if (k.reject_null) {
        auto nn = AppendIsNotNull(k.inner_expr, k.collation);
        if (!nn.has_value()) {
          return std::unexpected(nn.error());
        }
        if (auto added = append_where(*nn); !added.has_value()) {
          return std::unexpected(added.error());
        }
      }
    }

    BoundSelectCore build_core{
        .quantifier = SelectQuantifier::Default,
        .table_sources = inner_copy.table_sources,
        .source_column_begin = inner_copy.source_column_begin,
        .source_column_count = inner_copy.source_column_count,
        .result_columns = {},
        .where = build_where,
        .pre_having_where = build_where,
        .aggregate = std::nullopt,
    };

    std::vector<BoundDecorrelatedKey> plan_keys;
    plan_keys.reserve(extracted_keys.size());
    build_core.result_columns.reserve(extracted_keys.size() +
                                      (kind == BoundDecorrelationKind::Exists ? 0U : 1U));

    for (const ExtractedKey& k : extracted_keys) {
      BoundExpressionId key_out_expr = k.inner_expr;
      TypeAffinity runtime_build_aff = k.build_affinity;
      if (kind == BoundDecorrelationKind::ScalarAggregate &&
          k.build_affinity != TypeAffinity::None && k.build_affinity != TypeAffinity::Blob) {
        // Coerce GROUP BY key inside build_query so e.g. '1' and 1 merge into the same group!
        const BoundExpression& inner_e = impl->expressions[k.inner_expr.value()];
        BoundExpressionProperties aff_props = inner_e.properties;
        aff_props.affinity = k.build_affinity;
        aff_props.truth_hint = BoundTruthHint::None;
        aff_props.on_origin.reset();
        auto wrapped = AppendExpression(inner_e.span,
                                        BoundAffinityExpression{
                                            .operand = k.inner_expr,
                                            .affinity = k.build_affinity,
                                            .check_strict = false,
                                        },
                                        aff_props);
        if (!wrapped.has_value()) {
          return std::unexpected(wrapped.error());
        }
        key_out_expr = *wrapped;
        runtime_build_aff = TypeAffinity::None;
      }
      build_core.result_columns.push_back(BoundResultColumn{
          .expression = key_out_expr,
          .affinity = impl->expressions[key_out_expr.value()].properties.affinity,
          .name = "",
      });
      plan_keys.push_back(BoundDecorrelatedKey{
          .outer_expression = k.outer_expr,
          .collation = k.collation,
          .build_affinity = runtime_build_aff,
          .probe_affinity = k.probe_affinity,
          .reject_null = k.reject_null,
      });
    }

    std::vector<BoundOrderingTerm> build_order_by;
    std::optional<BoundExpressionId> empty_group_expr;
    std::optional<BoundExpressionId> empty_group_having;
    bool check_deferred_overflow = false;

    if (kind == BoundDecorrelationKind::ScalarFirstRow) {
      build_core.result_columns.push_back(inner_copy.result_columns[0]);
      build_order_by = q_order_by;
      for (BoundOrderingTerm& ot : build_order_by) {
        if (ot.result_column.has_value()) {
          *ot.result_column += extracted_keys.size();
        }
      }
    } else if (kind == BoundDecorrelationKind::ScalarAggregate) {
      if (!inner_copy.aggregate.has_value()) {
        return false;
      }
      const BoundAggregateProgram& old_agg = *inner_copy.aggregate;
      std::unordered_map<std::uint32_t, BoundExpressionId> new_agg_calls;
      std::unordered_map<std::uint32_t, BoundExpressionId> empty_agg_lits;
      std::vector<BoundAggregateInvocationId> new_inv_ids;
      new_inv_ids.reserve(old_agg.invocations.size());

      for (const BoundAggregateInvocationId old_inv_id : old_agg.invocations) {
        BoundAggregateInvocation cloned_inv = impl->aggregate_invocations[old_inv_id.value()];
        cloned_inv.owner = build_qid;
        const BoundAggregateFunction& fn = impl->aggregate_functions[cloned_inv.function.value()];
        if (NamesEqual(fn.name, "sum")) {
          cloned_inv.defer_integer_overflow = true;
          check_deferred_overflow = true;
        }
        if (impl->aggregate_invocations.size() >= std::numeric_limits<std::uint32_t>::max()) {
          return false;
        }
        const BoundAggregateInvocationId new_inv_id{
            static_cast<std::uint32_t>(impl->aggregate_invocations.size())};
        const SourceSpan inv_span = cloned_inv.span;
        const EmptyGroupAggregateDefault def = ClassifyEmptyGroupAggregate(fn);
        impl->max_aggregate_arg_count =
            std::max(impl->max_aggregate_arg_count, cloned_inv.arguments.size());
        impl->aggregate_invocations.push_back(std::move(cloned_inv));
        new_inv_ids.push_back(new_inv_id);

        const BoundExpressionProperties call_props{
            .affinity = TypeAffinity::None,
            .contains_aggregate = true,
            .references_aggregate = true,
        };
        auto call_expr = AppendExpression(
            inv_span, BoundAggregateCallExpression{.invocation = new_inv_id, .owner = build_qid},
            call_props);
        if (!call_expr.has_value()) {
          return std::unexpected(call_expr.error());
        }
        new_agg_calls.emplace(old_inv_id.value(), *call_expr);

        SqlValue empty_val{};
        TypeAffinity empty_aff = TypeAffinity::None;
        if (def == EmptyGroupAggregateDefault::IntegerZero) {
          empty_val = SqlValue::Integer(0);
          empty_aff = TypeAffinity::Integer;
        } else if (def == EmptyGroupAggregateDefault::RealZero) {
          empty_val = SqlValue::Real(0.0);
          empty_aff = TypeAffinity::Real;
        }
        auto lit_expr =
            AppendExpression(inv_span, BoundLiteralExpression{.value = std::move(empty_val)},
                             BoundExpressionProperties{.affinity = empty_aff});
        if (!lit_expr.has_value()) {
          return std::unexpected(lit_expr.error());
        }
        empty_agg_lits.emplace(old_inv_id.value(), *lit_expr);
      }

      std::unordered_map<std::uint32_t, BoundExpressionId> remap_cache;
      auto remapped_res = CloneWithAggregateRemap(inner_copy.result_columns[0].expression,
                                                  new_agg_calls, false, build_qid, remap_cache);
      if (!remapped_res.has_value()) {
        return std::unexpected(remapped_res.error());
      }
      std::optional<BoundExpressionId> remapped_having;
      if (old_agg.having.has_value()) {
        auto rh =
            CloneWithAggregateRemap(*old_agg.having, new_agg_calls, false, build_qid, remap_cache);
        if (!rh.has_value()) {
          return std::unexpected(rh.error());
        }
        remapped_having = *rh;
      }

      BoundResultColumn val_col = inner_copy.result_columns[0];
      if (remapped_having.has_value()) {
        // Evaluate HAVING inside the payload expression rather than filtering the group out: a
        // non-empty group failing HAVING must stay in the HashJoin with NULL payload so probes
        // distinguish it from a genuinely empty (0-row) group whose empty_group_having may pass!
        const SourceSpan res_span = impl->expressions[remapped_res->value()].span;
        const BoundExpressionProperties res_props =
            impl->expressions[remapped_res->value()].properties;
        const BoundExpressionProperties hav_props =
            impl->expressions[remapped_having->value()].properties;
        const BoundExpressionProperties cond_props{
            .affinity = res_props.affinity,
            .has_subquery_flag = res_props.has_subquery_flag || hav_props.has_subquery_flag,
            .has_function_flag = res_props.has_function_flag || hav_props.has_function_flag,
            .contains_window = res_props.contains_window || hav_props.contains_window,
            .outer_trigger_row_ref =
                res_props.outer_trigger_row_ref || hav_props.outer_trigger_row_ref,
            .on_origin = std::nullopt,
            .collation = res_props.collation,
            .has_explicit_collation = res_props.has_explicit_collation,
            .truth_hint = BoundTruthHint::None,
            .contains_aggregate = res_props.contains_aggregate || hav_props.contains_aggregate,
            .references_aggregate =
                res_props.references_aggregate || hav_props.references_aggregate,
        };
        auto guarded = AppendExpression(
            res_span, BoundConditionalExpression{.arguments = {*remapped_having, *remapped_res}},
            cond_props);
        if (!guarded.has_value()) {
          return std::unexpected(guarded.error());
        }
        val_col.expression = *guarded;
      } else {
        val_col.expression = *remapped_res;
      }
      build_core.result_columns.push_back(val_col);

      std::unordered_map<std::uint32_t, BoundExpressionId> empty_cache;
      auto eg_expr = CloneWithAggregateRemap(inner_copy.result_columns[0].expression,
                                             empty_agg_lits, true, std::nullopt, empty_cache);
      if (!eg_expr.has_value()) {
        return std::unexpected(eg_expr.error());
      }
      const auto is_pure_constant = [&](BoundExpressionId e) -> bool {
        const ExprInspect info = InspectExpr(e, inner_sources, parent_sources, qid, parent_qid);
        return info.deterministic_no_subquery && info.non_fallible_for_build &&
               !info.has_inner_source && !info.has_parent_source && !info.has_other_source &&
               !info.has_inner_aggregate && !info.has_parent_aggregate && !info.has_other_aggregate;
      };
      if (!is_pure_constant(*eg_expr)) {
        return false;
      }
      empty_group_expr = *eg_expr;
      if (old_agg.having.has_value()) {
        auto eg_hav = CloneWithAggregateRemap(*old_agg.having, empty_agg_lits, true, std::nullopt,
                                              empty_cache);
        if (!eg_hav.has_value()) {
          return std::unexpected(eg_hav.error());
        }
        if (!is_pure_constant(*eg_hav)) {
          return false;
        }
        empty_group_having = *eg_hav;
      }

      BoundAggregateProgram build_agg{};
      build_agg.invocations = std::move(new_inv_ids);
      build_agg.having_invocation_begin = build_agg.invocations.size();
      build_agg.having = std::nullopt;
      build_agg.group_by.reserve(extracted_keys.size());
      std::vector<BoundSourceLeafIdentity> seen_leaves;
      std::vector<BoundSourceLeafIdentity> seen_rep_leaves;
      for (std::size_t k = 0U; k < extracted_keys.size(); ++k) {
        const BoundExpressionId g_expr = build_core.result_columns[k].expression;
        build_agg.group_by.push_back(BoundGroupingTerm{
            .expression = g_expr,
            .collation = plan_keys[k].collation,
            .result_column = k,
            .ordinal_reference = false,
        });
        CollectUniqueLeaves(g_expr, &build_agg.source_leaves, &seen_leaves);
        CollectUniqueLeaves(g_expr, &build_agg.representative_leaves, &seen_rep_leaves);
      }
      std::size_t agg_step_fields = extracted_keys.size() + build_agg.representative_leaves.size();
      for (const BoundAggregateInvocationId inv_id : build_agg.invocations) {
        const BoundAggregateInvocation& inv = impl->aggregate_invocations[inv_id.value()];
        agg_step_fields += inv.arguments.size() + (inv.filter.has_value() ? 1U : 0U);
        for (const BoundExpressionId arg : inv.arguments) {
          CollectUniqueLeaves(arg, &build_agg.source_leaves, &seen_leaves);
        }
        if (inv.filter.has_value()) {
          CollectUniqueLeaves(*inv.filter, &build_agg.source_leaves, &seen_leaves);
        }
        for (const BoundOrderingTerm& ot : inv.order_by) {
          CollectUniqueLeaves(ot.expression, &build_agg.source_leaves, &seen_leaves);
        }
      }
      if (agg_step_fields + 1U > kMaximumRecordFieldCount ||
          extracted_keys.size() + build_agg.source_leaves.size() > kMaximumRecordFieldCount ||
          extracted_keys.size() + build_agg.representative_leaves.size() +
                  build_agg.invocations.size() >
              kMaximumRecordFieldCount) {
        return false;
      }
      build_core.aggregate = std::move(build_agg);
    }

    const std::size_t build_core_idx = impl->query_cores.size();
    std::vector<BoundResultColumn> build_outputs = build_core.result_columns;
    impl->query_cores.emplace_back(std::move(build_core));
    impl->nested_queries.push_back(BoundQuery{
        .id = build_qid,
        .parent = parent_qid,
        .destination = BoundQueryDestination::Materialized,
        .captures = {},
        .core_begin = build_core_idx,
        .core_count = 1U,
        .output_columns = std::move(build_outputs),
        .order_by = std::move(build_order_by),
        .decorrelation_helper = true,
    });

    Query(qid).decorrelated = BoundDecorrelatedSubquery{
        .build_query = build_qid,
        .kind = kind,
        .keys = std::move(plan_keys),
        .empty_group_expression = empty_group_expr,
        .empty_group_having = empty_group_having,
        .check_deferred_overflow = check_deferred_overflow,
    };
    rollback.committed = true;
    return true;
  }

  [[nodiscard]] BindExpected<bool> TryDecorrelateQuery(
      BoundQueryId qid, const std::unordered_set<std::uint32_t>& recursive_step_queries) {
    auto plan = ValidateAndPlanDecorrelation(qid, recursive_step_queries);
    if (!plan.has_value()) {
      return false;
    }
    return SynthesizeDecorrelatedCompanionQuery(qid, *plan);
  }

  [[nodiscard]] BindExpected<void> Run() {
    const std::size_t initial_count = QueryCount();
    std::unordered_set<std::uint32_t> recursive_step_queries;
    for (std::size_t qi = 0U; qi < initial_count; ++qi) {
      const BoundQuery& q = Query(BoundQueryId{static_cast<std::uint32_t>(qi)});
      if (q.recursive != nullptr) {
        for (const BoundQueryId step_qid : q.recursive->step_queries) {
          recursive_step_queries.insert(step_qid.value());
        }
      }
    }
    for (std::size_t qi = 1U; qi < initial_count; ++qi) {
      const BoundQueryId qid{static_cast<std::uint32_t>(qi)};
      auto dec = TryDecorrelateQuery(qid, recursive_step_queries);
      if (!dec.has_value()) {
        return std::unexpected(dec.error());
      }
    }
    return {};
  }
  [[nodiscard]] static BindExpected<void> RunFor(BindErrorSlot& error_slot, BoundSelect& select) {
    if (select.impl_ == nullptr || select.impl_->nested_queries.empty()) {
      return {};
    }
    const bool any_candidate =
        std::ranges::any_of(select.impl_->nested_queries, [](const BoundQuery& q) noexcept {
          return !q.elided && !q.decorrelation_helper && !q.decorrelated.has_value() &&
                 !q.captures.empty();
        });
    if (!any_candidate) {
      return {};
    }
    SubqueryDecorrelator decorrelator{error_slot, select.impl_.get()};
    return decorrelator.Run();
  }
};

BindExpected<void> RunSubqueryDecorrelation(BindErrorSlot& error_slot, BoundSelect& select) {
  return SubqueryDecorrelator::RunFor(error_slot, select);
}

}  // namespace modern_sqlite::binder_detail
