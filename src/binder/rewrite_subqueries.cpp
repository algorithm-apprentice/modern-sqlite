#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/compiler_continuation.hpp"
#include "modern_sqlite/binder/bound_select.hpp"
#include "statement_binder_internal.hpp"

namespace modern_sqlite {

namespace binder_detail {

constexpr std::size_t kMaxRewriteDepth = 160U;
constexpr std::size_t kMaxPrecheckDepth = 64U;
constexpr std::size_t kMaxFlattenPassesPerCore = 32U;

struct OnOriginShift {
  std::uint8_t min_ordinal = 0U;
  std::uint8_t delta = 0U;
};

struct FlattenTarget {
  BoundQueryId outer_qid{0};
  std::size_t outer_core_idx = 0U;
  std::size_t source_pos = 0U;
};

// Stack-backed flat dense maps/sets for expression & CTE IDs (zero heap allocs for normal queries).
class SmallCountTable final {
 public:
  void Increment(std::uint32_t key) {
    if (key < kInline) {
      ++inline_[key];
      return;
    }
    if (overflow_.size() <= key) {
      overflow_.resize(static_cast<std::size_t>(key) + 1U, 0U);
    }
    ++overflow_[key];
  }

  [[nodiscard]] std::size_t Get(std::uint32_t key) const noexcept {
    if (key < kInline) {
      return inline_[key];
    }
    return key < overflow_.size() ? overflow_[key] : 0U;
  }

 private:
  static constexpr std::size_t kInline = 16U;
  std::array<std::size_t, kInline> inline_{};
  std::vector<std::size_t> overflow_;
};

class SmallExprMap final {
 public:
  explicit SmallExprMap(std::size_t initial_size) {
    if (initial_size <= kInline) {
      inline_limit_ = initial_size;
      std::fill_n(inline_.data(), inline_limit_, kEmpty);
    } else {
      overflow_.assign(initial_size, kEmpty);
    }
  }

  [[nodiscard]] std::optional<BoundExpressionId> Find(std::uint32_t key) const noexcept {
    if (overflow_.empty()) {
      if (key < inline_limit_ && inline_[key] != kEmpty) {
        return BoundExpressionId{inline_[key]};
      }
      return std::nullopt;
    }
    if (key < overflow_.size() && overflow_[key] != kEmpty) {
      return BoundExpressionId{overflow_[key]};
    }
    return std::nullopt;
  }

  void Insert(std::uint32_t key, BoundExpressionId value) {
    if (overflow_.empty()) {
      if (key < kInline) {
        if (key >= inline_limit_) {
          std::fill(inline_.data() + inline_limit_, inline_.data() + key + 1U, kEmpty);
          inline_limit_ = static_cast<std::size_t>(key) + 1U;
        }
        inline_[key] = value.value();
        return;
      }
      overflow_.assign(std::max<std::size_t>(static_cast<std::size_t>(key) + 1U, kInline * 2U),
                       kEmpty);
      std::copy_n(inline_.data(), inline_limit_, overflow_.data());
    }
    if (key >= overflow_.size()) {
      overflow_.resize(static_cast<std::size_t>(key) + 1U, kEmpty);
    }
    overflow_[key] = value.value();
  }

 private:
  static constexpr std::size_t kInline = 128U;
  static constexpr std::uint32_t kEmpty = std::numeric_limits<std::uint32_t>::max();
  std::array<std::uint32_t, kInline> inline_;
  std::size_t inline_limit_ = 0U;
  std::vector<std::uint32_t> overflow_;
};

class SmallExprSet final {
 public:
  [[nodiscard]] bool Insert(std::uint32_t key) {
    const std::size_t word = key / 64U;
    const std::uint64_t mask = std::uint64_t{1} << (key % 64U);
    if (word < kInlineWords) {
      if ((inline_[word] & mask) != 0U) {
        return false;
      }
      inline_[word] |= mask;
      return true;
    }
    const std::size_t ext_word = word - kInlineWords;
    if (ext_word >= overflow_.size()) {
      overflow_.resize(ext_word + 1U, 0U);
    }
    if ((overflow_[ext_word] & mask) != 0U) {
      return false;
    }
    overflow_[ext_word] |= mask;
    return true;
  }

 private:
  static constexpr std::size_t kInlineWords = 4U;  // 256 expressions inline.
  std::array<std::uint64_t, kInlineWords> inline_{};
  std::vector<std::uint64_t> overflow_;
};

struct SubqueryRewriter final : protected BindErrorContext {
  SubqueryRewriter(BindErrorSlot& slot, BoundSelect::Impl* impl_ptr) noexcept
      : BindErrorContext(slot), impl(impl_ptr) {}

  BoundSelect::Impl* impl = nullptr;
  SmallCountTable cte_ref_counts{};

  [[nodiscard]] BoundQuery& Query(BoundQueryId id) noexcept {
    return id.value() == 0U ? impl->root_query : impl->nested_queries[id.value() - 1U];
  }

  [[nodiscard]] const BoundQuery& Query(BoundQueryId id) const noexcept {
    return id.value() == 0U ? impl->root_query : impl->nested_queries[id.value() - 1U];
  }

  [[nodiscard]] std::size_t QueryCount() const noexcept { return impl->nested_queries.size() + 1U; }

  [[nodiscard]] bool SourceAllowsRewrite(const BoundTableSource& source) const noexcept {
    if (source.kind != BoundSourceKind::Subquery || !source.subquery.has_value()) {
      return false;
    }
    if (source.subquery_rewrite_policy == BoundSubqueryRewritePolicy::Materialized) {
      return false;
    }
    if (source.subquery_rewrite_policy == BoundSubqueryRewritePolicy::Default &&
        source.cte_group_id != 0U) {
      const std::size_t refs = cte_ref_counts.Get(source.cte_group_id);
      if (refs == 0U || refs > 1U) {
        return false;
      }
    }
    return true;
  }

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
    impl->expressions.push_back(BoundExpression{
        .span = span,
        .properties = props,
        .payload = std::move(payload),
    });
    impl->expression_origins.push_back(origin);
    return id;
  }

  [[nodiscard]] BindExpected<BoundExpressionId> AppendLogicalAnd(
      BoundExpressionId lhs, BoundExpressionId rhs,
      std::optional<BoundOnOrigin> on_origin = std::nullopt) {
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
        .on_origin = on_origin,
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

  // Iterative depth check so deep valid SQL expressions cleanly decline rewrite rather than
  // failing.
  [[nodiscard]] bool ExpressionExceedsDepth(BoundExpressionId root, std::size_t max_depth) const {
    if (root.value() >= impl->expressions.size()) {
      return true;
    }
    // Bound expressions form an acyclic DAG; depth cannot exceed the total arena size.
    if (impl->expressions.size() <= max_depth) [[likely]] {
      return false;
    }
    const auto& root_payload = impl->expressions[root.value()].payload;
    if (std::holds_alternative<BoundColumnExpression>(root_payload) ||
        std::holds_alternative<BoundLiteralExpression>(root_payload) ||
        std::holds_alternative<BoundLiteralTokenExpression>(root_payload) ||
        std::holds_alternative<BoundParameterExpression>(root_payload) ||
        std::holds_alternative<BoundRowIdExpression>(root_payload) ||
        std::holds_alternative<BoundCurrentTimeExpression>(root_payload) ||
        std::holds_alternative<BoundAggregateCallExpression>(root_payload)) {
      return false;
    }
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

  [[nodiscard]] bool IsDeterministicNoSubquery(BoundExpressionId root, bool allow_aggregates,
                                               bool allow_rowid) const {
    if (root.value() >= impl->expressions.size()) {
      return false;
    }
    const BoundExpression& root_expr = impl->expressions[root.value()];
    if (!root_expr.properties.contains_window &&
        (std::holds_alternative<BoundColumnExpression>(root_expr.payload) ||
         std::holds_alternative<BoundLiteralExpression>(root_expr.payload) ||
         std::holds_alternative<BoundLiteralTokenExpression>(root_expr.payload) ||
         std::holds_alternative<BoundParameterExpression>(root_expr.payload))) {
      return true;
    }
    struct Frame {
      BoundExpressionId id;
      std::size_t next_child = 0U;
    };
    compiler_detail::ContinuationStack<Frame, 8U> pending;
    Frame current{.id = root};
    while (true) {
      if (current.id.value() >= impl->expressions.size()) {
        return false;
      }
      const BoundExpression& expr = impl->expressions[current.id.value()];
      if (current.next_child == 0U) {
        if (expr.properties.contains_window) {
          return false;
        }
        const bool ok = std::visit(
            [&](const auto& payload) noexcept {
              using P = std::decay_t<decltype(payload)>;
              if constexpr (std::is_same_v<P, BoundLiteralExpression> ||
                            std::is_same_v<P, BoundLiteralTokenExpression> ||
                            std::is_same_v<P, BoundParameterExpression> ||
                            std::is_same_v<P, BoundColumnExpression> ||
                            std::is_same_v<P, BoundUnaryExpression> ||
                            std::is_same_v<P, BoundBinaryExpression> ||
                            std::is_same_v<P, BoundComparisonExpression> ||
                            std::is_same_v<P, BoundTruthTestExpression> ||
                            std::is_same_v<P, BoundAliasReferenceExpression> ||
                            std::is_same_v<P, BoundCoalesceExpression> ||
                            std::is_same_v<P, BoundConditionalExpression> ||
                            std::is_same_v<P, BoundLikelihoodExpression> ||
                            std::is_same_v<P, BoundCollateExpression> ||
                            std::is_same_v<P, BoundCastExpression> ||
                            std::is_same_v<P, BoundAffinityExpression> ||
                            std::is_same_v<P, BoundBetweenExpression> ||
                            std::is_same_v<P, BoundCaseExpression>) {
                return true;
              } else if constexpr (std::is_same_v<P, BoundRowIdExpression>) {
                return allow_rowid;
              } else if constexpr (std::is_same_v<P, BoundAggregateCallExpression>) {
                return allow_aggregates;
              } else if constexpr (std::is_same_v<P, BoundInExpression>) {
                return !payload.query.has_value();
              } else if constexpr (std::is_same_v<P, BoundScalarCallExpression>) {
                return payload.function.value() < impl->functions.size() &&
                       impl->functions[payload.function.value()].deterministic;
              } else {
                // Reject Subquery, WindowCall, CurrentTime, Raise.
                return false;
              }
            },
            expr.payload);
        if (!ok) {
          return false;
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
        return true;
      } else {
        current = pending.Pop();
      }
    }
  }

  [[nodiscard]] bool IsSimpleDirectSourceColumn(BoundExpressionId id,
                                                BoundSourceId expected_source) const noexcept {
    if (id.value() >= impl->expressions.size()) {
      return false;
    }
    const auto& payload = impl->expressions[id.value()].payload;
    if (const auto* col = std::get_if<BoundColumnExpression>(&payload); col != nullptr) {
      return col->column.value() < impl->source_columns.size() &&
             impl->source_columns[col->column.value()].source == expected_source;
    }
    if (const auto* rowid = std::get_if<BoundRowIdExpression>(&payload); rowid != nullptr) {
      return rowid->source == expected_source;
    }
    return false;
  }

  struct SourceRefScan {
    bool saw_target_rowid = false;
    bool saw_other_source = false;
    bool saw_subquery = false;
  };

  void ScanSourceRefs(BoundExpressionId root, const BoundTableSource& target,
                      std::span<std::size_t> local_col_counts, SourceRefScan* scan) const {
    if (root.value() >= impl->expressions.size()) {
      return;
    }
    const auto& root_payload = impl->expressions[root.value()].payload;
    if (const auto* col = std::get_if<BoundColumnExpression>(&root_payload); col != nullptr) {
      if (col->column.value() < impl->source_columns.size()) {
        const BoundSourceColumn& sc = impl->source_columns[col->column.value()];
        if (sc.source == target.id) {
          if (!local_col_counts.empty() && col->column.value() >= target.source_column_begin) {
            const std::size_t local = col->column.value() - target.source_column_begin;
            if (local < local_col_counts.size()) {
              ++local_col_counts[local];
            }
          }
        } else if (scan != nullptr) {
          scan->saw_other_source = true;
        }
      }
      return;
    }
    if (std::holds_alternative<BoundLiteralExpression>(root_payload) ||
        std::holds_alternative<BoundLiteralTokenExpression>(root_payload) ||
        std::holds_alternative<BoundParameterExpression>(root_payload) ||
        std::holds_alternative<BoundCurrentTimeExpression>(root_payload) ||
        std::holds_alternative<BoundAggregateCallExpression>(root_payload)) {
      return;
    }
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
      if (current.next_child == 0U) {
        if (const auto* col = std::get_if<BoundColumnExpression>(&expr.payload); col != nullptr) {
          if (col->column.value() < impl->source_columns.size()) {
            const BoundSourceColumn& sc = impl->source_columns[col->column.value()];
            if (sc.source == target.id) {
              if (!local_col_counts.empty() && col->column.value() >= target.source_column_begin) {
                const std::size_t local = col->column.value() - target.source_column_begin;
                if (local < local_col_counts.size()) {
                  ++local_col_counts[local];
                }
              }
            } else if (scan != nullptr) {
              scan->saw_other_source = true;
            }
          }
        } else if (const auto* rowid = std::get_if<BoundRowIdExpression>(&expr.payload);
                   rowid != nullptr) {
          if (scan != nullptr) {
            if (rowid->source == target.id) {
              scan->saw_target_rowid = true;
            } else {
              scan->saw_other_source = true;
            }
          }
        } else if (scan != nullptr) {
          const auto* in_expr = std::get_if<BoundInExpression>(&expr.payload);
          if (std::holds_alternative<BoundSubqueryExpression>(expr.payload) ||
              (in_expr != nullptr && in_expr->query.has_value())) {
            scan->saw_subquery = true;
          }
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

  template <typename OutBuffer>
  void CollectLeafExpressions(BoundExpressionId root, OutBuffer* out) const {
    if (root.value() >= impl->expressions.size()) {
      return;
    }
    const auto& root_payload = impl->expressions[root.value()].payload;
    if (std::holds_alternative<BoundColumnExpression>(root_payload) ||
        std::holds_alternative<BoundRowIdExpression>(root_payload)) [[likely]] {
      out->push_back(root);
      return;
    }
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
        out->push_back(current.id);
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

  enum class OnOriginMode : std::uint8_t {
    Keep,
    Clear,
    Stamp,
  };

  struct CloneOptions {
    OnOriginMode on_origin_mode = OnOriginMode::Keep;
    std::optional<BoundOnOrigin> stamp_on_origin{};
  };

  [[nodiscard]] BindExpected<BoundExpressionId> SubstituteColumns(
      BoundExpressionId id, const BoundTableSource& target,
      std::span<const BoundExpressionId> replacements, const CloneOptions& opts,
      SmallExprMap& cache, std::size_t depth = 0U) {
    if (depth > kMaxRewriteDepth) {
      return std::unexpected(BinderError(BindErrorCode::ExpressionDepthExceeded, {},
                                         "subquery rewrite expression depth exceeded"));
    }
    if (const auto cached = cache.Find(id.value()); cached.has_value()) {
      return *cached;
    }
    if (id.value() >= impl->expressions.size()) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, {}, "invalid expression id in rewrite"));
    }
    const SourceSpan expr_span = impl->expressions[id.value()].span;
    const BoundExpressionProperties orig_props = impl->expressions[id.value()].properties;

    if (const auto* col =
            std::get_if<BoundColumnExpression>(&impl->expressions[id.value()].payload);
        col != nullptr && col->column.value() < impl->source_columns.size() &&
        impl->source_columns[col->column.value()].source == target.id) {
      if (col->column.value() < target.source_column_begin) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, expr_span,
                                           "subquery column offset underflow"));
      }
      const std::size_t local = col->column.value() - target.source_column_begin;
      if (local >= replacements.size()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, expr_span,
                                           "subquery column offset out of bounds"));
      }
      BoundExpressionId rep = replacements[local];
      if (opts.on_origin_mode != OnOriginMode::Keep) {
        auto restamped = RestampOnOrigin(rep, opts, depth + 1U);
        if (!restamped.has_value()) {
          return std::unexpected(restamped.error());
        }
        rep = *restamped;
      }
      cache.Insert(id.value(), rep);
      return rep;
    }
    if (opts.on_origin_mode == OnOriginMode::Keep) {
      const auto& payload = impl->expressions[id.value()].payload;
      if (std::holds_alternative<BoundColumnExpression>(payload) ||
          std::holds_alternative<BoundLiteralExpression>(payload) ||
          std::holds_alternative<BoundLiteralTokenExpression>(payload) ||
          std::holds_alternative<BoundParameterExpression>(payload) ||
          std::holds_alternative<BoundRowIdExpression>(payload) ||
          std::holds_alternative<BoundCurrentTimeExpression>(payload) ||
          std::holds_alternative<BoundAggregateCallExpression>(payload)) {
        return id;
      }
      const auto merge_two_props = [&](BoundExpressionId a,
                                       BoundExpressionId b) noexcept -> BoundExpressionProperties {
        const BoundExpressionProperties& pa = impl->expressions[a.value()].properties;
        const BoundExpressionProperties& pb = impl->expressions[b.value()].properties;
        BoundExpressionProperties np = orig_props;
        np.has_subquery_flag =
            orig_props.has_subquery_flag || pa.has_subquery_flag || pb.has_subquery_flag;
        np.has_function_flag =
            orig_props.has_function_flag || pa.has_function_flag || pb.has_function_flag;
        np.contains_window = orig_props.contains_window || pa.contains_window || pb.contains_window;
        np.outer_trigger_row_ref = orig_props.outer_trigger_row_ref || pa.outer_trigger_row_ref ||
                                   pb.outer_trigger_row_ref;
        np.contains_aggregate =
            orig_props.contains_aggregate || pa.contains_aggregate || pb.contains_aggregate;
        np.references_aggregate =
            orig_props.references_aggregate || pa.references_aggregate || pb.references_aggregate;
        np.has_explicit_collation = orig_props.has_explicit_collation ||
                                    pa.has_explicit_collation || pb.has_explicit_collation;
        np.truth_hint = BoundTruthHint::None;
        return np;
      };
      if (const auto* cmp = std::get_if<BoundComparisonExpression>(&payload); cmp != nullptr) {
        const BoundExpressionId orig_l = cmp->left;
        const BoundExpressionId orig_r = cmp->right;
        auto nl = SubstituteColumns(orig_l, target, replacements, opts, cache, depth + 1U);
        if (!nl.has_value()) {
          return std::unexpected(nl.error());
        }
        auto nr = SubstituteColumns(orig_r, target, replacements, opts, cache, depth + 1U);
        if (!nr.has_value()) {
          return std::unexpected(nr.error());
        }
        if (*nl == orig_l && *nr == orig_r) {
          cache.Insert(id.value(), id);
          return id;
        }
        BoundComparisonExpression updated =
            std::get<BoundComparisonExpression>(impl->expressions[id.value()].payload);
        updated.left = *nl;
        updated.right = *nr;
        auto created =
            AppendExpression(expr_span, updated, merge_two_props(*nl, *nr), std::nullopt);
        if (!created.has_value()) {
          return std::unexpected(created.error());
        }
        cache.Insert(id.value(), *created);
        return *created;
      }
      if (const auto* bin = std::get_if<BoundBinaryExpression>(&payload); bin != nullptr) {
        const BoundExpressionId orig_l = bin->left;
        const BoundExpressionId orig_r = bin->right;
        auto nl = SubstituteColumns(orig_l, target, replacements, opts, cache, depth + 1U);
        if (!nl.has_value()) {
          return std::unexpected(nl.error());
        }
        auto nr = SubstituteColumns(orig_r, target, replacements, opts, cache, depth + 1U);
        if (!nr.has_value()) {
          return std::unexpected(nr.error());
        }
        if (*nl == orig_l && *nr == orig_r) {
          cache.Insert(id.value(), id);
          return id;
        }
        BoundBinaryExpression updated =
            std::get<BoundBinaryExpression>(impl->expressions[id.value()].payload);
        updated.left = *nl;
        updated.right = *nr;
        auto created =
            AppendExpression(expr_span, updated, merge_two_props(*nl, *nr), std::nullopt);
        if (!created.has_value()) {
          return std::unexpected(created.error());
        }
        cache.Insert(id.value(), *created);
        return *created;
      }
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
                        std::is_same_v<P, BoundInExpression> ||
                        std::is_same_v<P, BoundRaiseExpression>) {
            cloned_payload.emplace(node);
          }
        },
        impl->expressions[id.value()].payload);

    if (!cloned_payload.has_value()) {
      if (opts.on_origin_mode == OnOriginMode::Keep ||
          (opts.on_origin_mode == OnOriginMode::Clear && !orig_props.on_origin.has_value()) ||
          (opts.on_origin_mode == OnOriginMode::Stamp &&
           orig_props.on_origin == opts.stamp_on_origin)) {
        cache.Insert(id.value(), id);
        return id;
      }
      auto restamped = RestampOnOrigin(id, opts, depth + 1U);
      if (!restamped.has_value()) {
        return std::unexpected(restamped.error());
      }
      cache.Insert(id.value(), *restamped);
      return *restamped;
    }

    bool changed = false;
    bool child_has_subquery = false;
    bool child_has_function = false;
    bool child_contains_window = false;
    bool child_contains_agg = false;
    bool child_refs_agg = false;
    bool child_trigger_ref = false;
    bool child_has_explicit_collation = false;

    const auto rewrite_child = [&](BoundExpressionId& child) -> BindExpected<void> {
      auto next = SubstituteColumns(child, target, replacements, opts, cache, depth + 1U);
      if (!next.has_value()) {
        return std::unexpected(next.error());
      }
      if (*next != child) {
        child = *next;
        changed = true;
      }
      const BoundExpressionProperties& cp = impl->expressions[child.value()].properties;
      child_has_subquery = child_has_subquery || cp.has_subquery_flag;
      child_has_function = child_has_function || cp.has_function_flag;
      child_contains_window = child_contains_window || cp.contains_window;
      child_contains_agg = child_contains_agg || cp.contains_aggregate;
      child_refs_agg = child_refs_agg || cp.references_aggregate;
      child_trigger_ref = child_trigger_ref || cp.outer_trigger_row_ref;
      child_has_explicit_collation = child_has_explicit_collation || cp.has_explicit_collation;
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
            return rewrite_child(node.target);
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
          } else if constexpr (std::is_same_v<P, BoundRaiseExpression>) {
            if (node.message.has_value()) {
              return rewrite_child(*node.message);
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

    const bool on_origin_changed =
        (opts.on_origin_mode == OnOriginMode::Clear && orig_props.on_origin.has_value()) ||
        (opts.on_origin_mode == OnOriginMode::Stamp &&
         orig_props.on_origin != opts.stamp_on_origin);
    if (!changed && !on_origin_changed) {
      cache.Insert(id.value(), id);
      return id;
    }

    BoundExpressionProperties new_props = orig_props;
    new_props.has_subquery_flag = orig_props.has_subquery_flag || child_has_subquery;
    new_props.has_function_flag = orig_props.has_function_flag || child_has_function;
    new_props.contains_window = orig_props.contains_window || child_contains_window;
    new_props.outer_trigger_row_ref = orig_props.outer_trigger_row_ref || child_trigger_ref;
    new_props.contains_aggregate = orig_props.contains_aggregate || child_contains_agg;
    new_props.references_aggregate = orig_props.references_aggregate || child_refs_agg;
    new_props.has_explicit_collation =
        orig_props.has_explicit_collation || child_has_explicit_collation;
    if (changed) {
      new_props.truth_hint = BoundTruthHint::None;
    }
    if (opts.on_origin_mode == OnOriginMode::Clear) {
      new_props.on_origin.reset();
    } else if (opts.on_origin_mode == OnOriginMode::Stamp) {
      new_props.on_origin = opts.stamp_on_origin;
    }
    auto created = AppendExpression(expr_span, std::move(*cloned_payload), new_props, std::nullopt);
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    cache.Insert(id.value(), *created);
    return *created;
  }

  [[nodiscard]] BindExpected<BoundExpressionId> RestampOnOrigin(BoundExpressionId id,
                                                                const CloneOptions& opts,
                                                                std::size_t depth = 0U) {
    if (depth > kMaxRewriteDepth) {
      return std::unexpected(BinderError(BindErrorCode::ExpressionDepthExceeded, {},
                                         "subquery rewrite expression depth exceeded"));
    }
    if (id.value() >= impl->expressions.size()) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, {}, "invalid expression id in restamp"));
    }
    const SourceSpan expr_span = impl->expressions[id.value()].span;
    const BoundExpressionProperties orig_props = impl->expressions[id.value()].properties;
    const std::optional<ExpressionId> orig_origin = impl->expression_origins[id.value()];

    std::optional<BoundExpressionPayload> cloned_payload;
    std::visit(
        [&](const auto& node) {
          using P = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<P, BoundLiteralExpression>) {
            cloned_payload.emplace(BoundLiteralExpression{
                .value = node.value.Clone(),
                .boolean_keyword = node.boolean_keyword,
                .numeric_token_kind = node.numeric_token_kind,
            });
          } else {
            cloned_payload.emplace(node);
          }
        },
        impl->expressions[id.value()].payload);
    if (!cloned_payload.has_value()) {
      return id;
    }

    bool child_changed = false;
    const auto restamp_child = [&](BoundExpressionId& child) -> BindExpected<void> {
      auto next = RestampOnOrigin(child, opts, depth + 1U);
      if (!next.has_value()) {
        return std::unexpected(next.error());
      }
      if (*next != child) {
        child = *next;
        child_changed = true;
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
            return restamp_child(node.operand);
          } else if constexpr (std::is_same_v<P, BoundAliasReferenceExpression>) {
            return restamp_child(node.target);
          } else if constexpr (std::is_same_v<P, BoundBinaryExpression> ||
                               std::is_same_v<P, BoundComparisonExpression>) {
            if (auto r = restamp_child(node.left); !r.has_value()) {
              return r;
            }
            return restamp_child(node.right);
          } else if constexpr (std::is_same_v<P, BoundBetweenExpression>) {
            if (auto r = restamp_child(node.operand); !r.has_value()) {
              return r;
            }
            if (auto r = restamp_child(node.low); !r.has_value()) {
              return r;
            }
            return restamp_child(node.high);
          } else if constexpr (std::is_same_v<P, BoundCaseExpression>) {
            if (auto r = restamp_child(node.base); !r.has_value()) {
              return r;
            }
            for (BoundCaseBranch& branch : node.branches) {
              if (auto r = restamp_child(branch.when); !r.has_value()) {
                return r;
              }
              if (auto r = restamp_child(branch.then); !r.has_value()) {
                return r;
              }
            }
            if (node.else_expression.has_value()) {
              return restamp_child(*node.else_expression);
            }
            return {};
          } else if constexpr (std::is_same_v<P, BoundRaiseExpression>) {
            if (node.message.has_value()) {
              return restamp_child(*node.message);
            }
            return {};
          } else if constexpr (std::is_same_v<P, BoundScalarCallExpression> ||
                               std::is_same_v<P, BoundCoalesceExpression> ||
                               std::is_same_v<P, BoundConditionalExpression>) {
            for (BoundExpressionId& arg : node.arguments) {
              if (auto r = restamp_child(arg); !r.has_value()) {
                return r;
              }
            }
            return {};
          } else if constexpr (std::is_same_v<P, BoundInExpression>) {
            if (auto r = restamp_child(node.operand); !r.has_value()) {
              return r;
            }
            for (BoundExpressionId& val : node.values) {
              if (auto r = restamp_child(val); !r.has_value()) {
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

    const bool self_changed =
        (opts.on_origin_mode == OnOriginMode::Clear && orig_props.on_origin.has_value()) ||
        (opts.on_origin_mode == OnOriginMode::Stamp &&
         orig_props.on_origin != opts.stamp_on_origin);
    if (!self_changed && !child_changed) {
      return id;
    }
    BoundExpressionProperties new_props = orig_props;
    if (opts.on_origin_mode == OnOriginMode::Clear) {
      new_props.on_origin.reset();
    } else if (opts.on_origin_mode == OnOriginMode::Stamp) {
      new_props.on_origin = opts.stamp_on_origin;
    }
    return AppendExpression(expr_span, std::move(*cloned_payload), new_props, orig_origin);
  }

  void ShiftOnOriginInSubtree(BoundExpressionId root, OnOriginShift shift, SmallExprSet& visited) {
    if (shift.delta == 0U) {
      return;
    }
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
      if (current.next_child == 0U) {
        if (!visited.Insert(current.id.value())) {
          if (pending.empty()) {
            return;
          }
          current = pending.Pop();
          continue;
        }
        BoundExpressionProperties& props = impl->expressions[current.id.value()].properties;
        if (props.on_origin.has_value() && props.on_origin->source_ordinal() >= shift.min_ordinal) {
          const auto shifted =
              static_cast<std::uint8_t>(props.on_origin->source_ordinal() + shift.delta);
          BoundOnOrigin next{shifted};
          if (!props.on_origin->retirement_reachable()) {
            next = next.WithRetirementBlocked();
          }
          props.on_origin = next;
        }
      }
      const auto child =
          OrdinaryExpressionChild(impl->expressions[current.id.value()], current.next_child);
      if (child.has_value()) {
        ++current.next_child;
        if (OrdinaryExpressionChild(impl->expressions[current.id.value()], current.next_child)
                .has_value()) {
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

  [[nodiscard]] bool AnyNestedQueryCapturesSource(BoundSourceId source_id) const noexcept {
    for (const BoundQuery& nested : impl->nested_queries) {
      if (nested.elided) {
        continue;
      }
      for (const BoundQueryCapture& capture : nested.captures) {
        if (const auto* sc = std::get_if<BoundSourceCapture>(&capture);
            sc != nullptr && sc->identity.source == source_id) {
          return true;
        }
      }
    }
    return false;
  }

  [[nodiscard]] bool AnyNonElidedChildOf(BoundQueryId parent_id) const noexcept {
    for (const BoundQuery& nested : impl->nested_queries) {
      if (!nested.elided && nested.parent == parent_id) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool SourceIsNullableInCore(const BoundSelectCore& core,
                                            std::size_t pos) const noexcept {
    const BoundTableSource& s = core.table_sources[pos];
    if (SourceJoinPreservesLeft(s.join) || SourceJoinPreservesRight(s.join)) {
      return true;
    }
    for (std::size_t j = pos + 1U; j < core.table_sources.size(); ++j) {
      if (SourceJoinPreservesRight(core.table_sources[j].join)) {
        return true;
      }
    }
    for (std::size_t c = 0; c < s.source_column_count; ++c) {
      if (s.source_column_begin + c < impl->source_columns.size() &&
          impl->source_columns[s.source_column_begin + c].source_nullable) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] static bool SourceIsLeftOfRightJoin(const BoundSelectCore& core,
                                                    std::size_t pos) noexcept {
    for (std::size_t j = pos + 1U; j < core.table_sources.size(); ++j) {
      if (SourceJoinPreservesRight(core.table_sources[j].join)) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] static bool CoreHasRightOrFullJoin(const BoundSelectCore& core) noexcept {
    return std::ranges::any_of(core.table_sources, [](const BoundTableSource& s) {
      return SourceJoinPreservesRight(s.join);
    });
  }

  [[nodiscard]] static bool CoreHasAnyOuterJoin(const BoundSelectCore& core) noexcept {
    return std::ranges::any_of(core.table_sources, [](const BoundTableSource& s) {
      return SourceJoinPreservesLeft(s.join) || SourceJoinPreservesRight(s.join);
    });
  }

  // Pass 1: Attempt to flatten `outer_core.table_sources[source_pos]` into `outer_core`.
  [[nodiscard]] BindExpected<bool> TryFlattenSource(FlattenTarget target) {
    const BoundQueryId outer_qid = target.outer_qid;
    const std::size_t outer_core_idx = target.outer_core_idx;
    const std::size_t pos = target.source_pos;

    BoundQuery& outer_q = Query(outer_qid);
    auto* outer_core = std::get_if<BoundSelectCore>(&impl->query_cores[outer_core_idx]);
    if (outer_core == nullptr || pos >= outer_core->table_sources.size()) {
      return false;
    }
    const BoundTableSource S = outer_core->table_sources[pos];
    if (!SourceAllowsRewrite(S)) {
      return false;
    }
    const BoundQueryId sub_qid = *S.subquery;
    if (sub_qid.value() == 0U || sub_qid.value() >= QueryCount()) {
      return false;
    }
    BoundQuery& sub_q = Query(sub_qid);
    if (sub_q.elided || sub_q.destination != BoundQueryDestination::Materialized ||
        sub_q.recursive != nullptr || sub_q.window != nullptr || sub_q.limit.has_value() ||
        !sub_q.order_by.empty() || sub_q.core_count != 1U || !sub_q.compound_operators.empty() ||
        !sub_q.captures.empty() || sub_q.core_begin >= impl->query_cores.size()) {
      return false;
    }
    auto* sub_core = std::get_if<BoundSelectCore>(&impl->query_cores[sub_q.core_begin]);
    if (sub_core == nullptr || sub_core->aggregate.has_value() ||
        sub_core->quantifier == SelectQuantifier::Distinct || sub_core->table_sources.empty() ||
        sub_core->result_columns.size() != S.source_column_count) {
      return false;
    }
    if (outer_core->table_sources.size() - 1U + sub_core->table_sources.size() >
        kMaximumSelectSources) {
      return false;
    }
    for (const BoundTableSource& sub_src : sub_core->table_sources) {
      if (sub_src.kind == BoundSourceKind::RecursiveWorkingTable) {
        return false;
      }
      if (sub_src.kind == BoundSourceKind::VirtualTable && outer_core->table_sources.size() > 1U) {
        return false;
      }
    }
    if (AnyNestedQueryCapturesSource(S.id)) {
      return false;
    }
    const bool sub_has_children = AnyNonElidedChildOf(sub_qid);
    if (sub_has_children && outer_q.core_count != 1U) {
      return false;
    }
    if (outer_q.core_count != 1U) {
      compiler_detail::SmallBuffer<std::size_t, 16U> counts;
      for (const BoundOrderingTerm& term : outer_q.order_by) {
        counts.assign(S.source_column_count, 0U);
        SourceRefScan scan{};
        ScanSourceRefs(term.expression, S, counts.span(), &scan);
        if (scan.saw_target_rowid ||
            std::ranges::any_of(counts.span(), [](std::size_t n) { return n > 0U; })) {
          return false;
        }
      }
    }
    // Preserve compound set-op collations (`UNION` / `INTERSECT` / `EXCEPT`): flattening must not
    // replace an arm column whose BoundColumnExpression carried explicit BINARY collation with an
    // expression having nullopt collation (which would shift BoundCompoundResultCollation to a
    // later arm!).
    const bool outer_has_set_compound = std::ranges::any_of(
        outer_q.compound_operators,
        [](CompoundOperator op) noexcept { return op != CompoundOperator::UnionAll; });
    if (outer_has_set_compound) {
      for (const BoundResultColumn& rc : outer_core->result_columns) {
        const auto* col =
            std::get_if<BoundColumnExpression>(&impl->expressions[rc.expression.value()].payload);
        if (col != nullptr && col->column.value() < impl->source_columns.size() &&
            impl->source_columns[col->column.value()].source == S.id &&
            col->column.value() >= S.source_column_begin) {
          const std::size_t local = col->column.value() - S.source_column_begin;
          const auto orig_coll = impl->expressions[rc.expression.value()].properties.collation;
          const auto rep_coll =
              impl->expressions[sub_core->result_columns[local].expression.value()]
                  .properties.collation;
          if (orig_coll != rep_coll) {
            return false;
          }
        }
      }
    }

    const bool outer_has_right_or_full = CoreHasRightOrFullJoin(*outer_core);
    const bool sub_has_outer = CoreHasAnyOuterJoin(*sub_core);
    const bool s_is_left = SourceJoinPreservesLeft(S.join);
    const bool s_nullable = SourceIsNullableInCore(*outer_core, pos);

    bool left_join_flatten = false;
    if (!s_nullable && !s_is_left && !SourceJoinPreservesRight(S.join) &&
        !outer_has_right_or_full) {
      if (sub_core->table_sources.size() > 1U && outer_core->table_sources.size() > 1U &&
          (sub_has_outer || CoreHasAnyOuterJoin(*outer_core))) {
        return false;
      }
    } else if (s_is_left && !SourceJoinPreservesRight(S.join) && !outer_has_right_or_full &&
               sub_core->table_sources.size() == 1U && !sub_core->table_sources[0].on.has_value()) {
      left_join_flatten = true;
    } else {
      return false;
    }

    // Scan all references to S AND pre-check expression depths BEFORE any mutation so deep valid
    // SQL cleanly declines flattening instead of failing with ExpressionDepthExceeded.
    compiler_detail::SmallBuffer<std::size_t, 16U> ref_counts;
    ref_counts.assign(S.source_column_count, 0U);
    SourceRefScan outer_scan{};
    bool depth_exceeded = false;
    const auto scan_expr = [&](BoundExpressionId e) {
      if (ExpressionExceedsDepth(e, kMaxPrecheckDepth)) {
        depth_exceeded = true;
        return;
      }
      ScanSourceRefs(e, S, ref_counts.span(), &outer_scan);
    };
    for (const BoundTableSource& ts : outer_core->table_sources) {
      if (ts.on.has_value()) {
        scan_expr(*ts.on);
      }
      for (const BoundVirtualArgument& va : ts.virtual_arguments()) {
        scan_expr(va.expression);
      }
    }
    if (outer_core->where.has_value()) {
      scan_expr(*outer_core->where);
    }
    if (outer_core->pre_having_where.has_value()) {
      scan_expr(*outer_core->pre_having_where);
    }
    for (const BoundResultColumn& rc : outer_core->result_columns) {
      scan_expr(rc.expression);
    }
    if (outer_core->aggregate.has_value()) {
      const BoundAggregateProgram& agg = *outer_core->aggregate;
      for (const BoundAggregateInvocationId inv_id : agg.invocations) {
        const BoundAggregateInvocation& inv = impl->aggregate_invocations[inv_id.value()];
        for (const BoundExpressionId arg : inv.arguments) {
          scan_expr(arg);
        }
        if (inv.filter.has_value()) {
          scan_expr(*inv.filter);
        }
        for (const BoundOrderingTerm& ot : inv.order_by) {
          scan_expr(ot.expression);
        }
      }
      for (const BoundGroupingTerm& gt : agg.group_by) {
        scan_expr(gt.expression);
      }
      if (agg.having.has_value()) {
        scan_expr(*agg.having);
      }
      for (const BoundExpressionId leaf : agg.source_leaves) {
        scan_expr(leaf);
      }
      for (const BoundExpressionId leaf : agg.representative_leaves) {
        scan_expr(leaf);
      }
    }
    if (outer_q.core_count == 1U) {
      for (const BoundOrderingTerm& ot : outer_q.order_by) {
        scan_expr(ot.expression);
      }
    }
    if (left_join_flatten && sub_core->where.has_value() &&
        ExpressionExceedsDepth(*sub_core->where, kMaxPrecheckDepth)) {
      depth_exceeded = true;
    }
    if (depth_exceeded || outer_scan.saw_target_rowid) {
      return false;
    }

    // Validate projected columns of sub_core (checking subqueries even on unreferenced columns so
    // child queries are never orphaned!).
    compiler_detail::SmallBuffer<BoundExpressionId, 16U> replacements;
    replacements.reserve(sub_core->result_columns.size());
    for (std::size_t c = 0; c < sub_core->result_columns.size(); ++c) {
      const BoundExpressionId rep = sub_core->result_columns[c].expression;
      replacements.push_back(rep);
      const BoundExpression* rep_expr =
          rep.value() < impl->expressions.size() ? &impl->expressions[rep.value()] : nullptr;
      const bool simple_col = rep_expr != nullptr && !rep_expr->properties.contains_window &&
                              std::holds_alternative<BoundColumnExpression>(rep_expr->payload);
      if (!simple_col) {
        if (BoundExpressionContainsQuery(impl->expressions, rep)) {
          return false;
        }
        if (ref_counts[c] == 0U) {
          continue;
        }
        if (ExpressionExceedsDepth(rep, kMaxPrecheckDepth) ||
            !IsDeterministicNoSubquery(rep, false, true)) {
          return false;
        }
      } else if (ref_counts[c] == 0U) {
        continue;
      }
      if (left_join_flatten && !IsSimpleDirectSourceColumn(rep, sub_core->table_sources[0].id)) {
        return false;
      }
    }

    // Substitute S's columns across all expressions in outer_core & single-core outer_q.order_by.
    SmallExprMap subst_cache{impl->expressions.size()};
    const CloneOptions keep_opts{.on_origin_mode = OnOriginMode::Keep};
    const auto rewrite_id = [&](BoundExpressionId& id) -> BindExpected<void> {
      auto next = SubstituteColumns(id, S, replacements.span(), keep_opts, subst_cache);
      if (!next.has_value()) {
        return std::unexpected(next.error());
      }
      id = *next;
      return {};
    };
    for (BoundTableSource& ts : outer_core->table_sources) {
      if (ts.on.has_value()) {
        if (auto r = rewrite_id(*ts.on); !r.has_value()) {
          return std::unexpected(r.error());
        }
      }
      for (BoundVirtualArgument& va : ts.mutable_virtual_arguments()) {
        if (auto r = rewrite_id(va.expression); !r.has_value()) {
          return std::unexpected(r.error());
        }
      }
    }
    if (outer_core->where.has_value()) {
      if (auto r = rewrite_id(*outer_core->where); !r.has_value()) {
        return std::unexpected(r.error());
      }
    }
    if (outer_core->pre_having_where.has_value()) {
      if (auto r = rewrite_id(*outer_core->pre_having_where); !r.has_value()) {
        return std::unexpected(r.error());
      }
    }
    for (BoundResultColumn& rc : outer_core->result_columns) {
      if (auto r = rewrite_id(rc.expression); !r.has_value()) {
        return std::unexpected(r.error());
      }
    }
    if (outer_core_idx == outer_q.core_begin &&
        outer_q.output_columns.size() == outer_core->result_columns.size()) {
      for (std::size_t i = 0; i < outer_q.output_columns.size(); ++i) {
        outer_q.output_columns[i].expression = outer_core->result_columns[i].expression;
      }
    }
    if (outer_core->aggregate.has_value()) {
      BoundAggregateProgram& agg = *outer_core->aggregate;
      for (const BoundAggregateInvocationId inv_id : agg.invocations) {
        BoundAggregateInvocation& inv = impl->aggregate_invocations[inv_id.value()];
        for (BoundExpressionId& arg : inv.arguments) {
          if (auto r = rewrite_id(arg); !r.has_value()) {
            return std::unexpected(r.error());
          }
        }
        if (inv.filter.has_value()) {
          if (auto r = rewrite_id(*inv.filter); !r.has_value()) {
            return std::unexpected(r.error());
          }
        }
        for (BoundOrderingTerm& ot : inv.order_by) {
          if (auto r = rewrite_id(ot.expression); !r.has_value()) {
            return std::unexpected(r.error());
          }
        }
      }
      for (BoundGroupingTerm& gt : agg.group_by) {
        if (auto r = rewrite_id(gt.expression); !r.has_value()) {
          return std::unexpected(r.error());
        }
      }
      if (agg.having.has_value()) {
        if (auto r = rewrite_id(*agg.having); !r.has_value()) {
          return std::unexpected(r.error());
        }
      }
      const auto expand_leaves = [&](std::vector<BoundExpressionId>& leaves) -> BindExpected<void> {
        compiler_detail::SmallBuffer<BoundExpressionId, 16U> rebuilt;
        rebuilt.reserve(leaves.size());
        compiler_detail::SmallBuffer<BoundSourceLeafIdentity, 16U> seen_identities;
        seen_identities.reserve(leaves.size());
        compiler_detail::SmallBuffer<BoundExpressionId, 16U> extracted;
        const auto push_unique_leaf = [&](BoundExpressionId candidate) {
          if (candidate.value() >= impl->expressions.size()) {
            return;
          }
          const auto identity =
              BoundSourceLeafIdentityOf(impl->expressions[candidate.value()], impl->source_columns);
          if (!identity.has_value()) {
            return;
          }
          if (!std::ranges::contains(seen_identities.span(), *identity)) {
            seen_identities.push_back(*identity);
            rebuilt.push_back(candidate);
          }
        };
        for (const BoundExpressionId leaf : leaves) {
          BoundExpressionId next = leaf;
          if (auto r = rewrite_id(next); !r.has_value()) {
            return r;
          }
          if (next == leaf) {
            push_unique_leaf(leaf);
          } else {
            extracted.clear();
            CollectLeafExpressions(next, &extracted);
            for (const BoundExpressionId sub_leaf : extracted.span()) {
              push_unique_leaf(sub_leaf);
            }
          }
        }
        leaves.assign(rebuilt.begin(), rebuilt.end());
        return {};
      };
      if (!agg.source_leaves.empty()) {
        if (auto r = expand_leaves(agg.source_leaves); !r.has_value()) {
          return std::unexpected(r.error());
        }
      }
      if (!agg.representative_leaves.empty()) {
        if (auto r = expand_leaves(agg.representative_leaves); !r.has_value()) {
          return std::unexpected(r.error());
        }
      }
    }
    if (outer_q.core_count == 1U) {
      for (BoundOrderingTerm& ot : outer_q.order_by) {
        if (auto r = rewrite_id(ot.expression); !r.has_value()) {
          return std::unexpected(r.error());
        }
      }
    }

    // Shift on_origin ordinals AFTER all cloning succeeded.
    const std::size_t added_sources = sub_core->table_sources.size() - 1U;
    if (added_sources > 0U) {
      SmallExprSet shifted_outer;
      for (std::size_t j = pos + 1U; j < outer_core->table_sources.size(); ++j) {
        if (outer_core->table_sources[j].on.has_value()) {
          ShiftOnOriginInSubtree(*outer_core->table_sources[j].on,
                                 OnOriginShift{
                                     .min_ordinal = static_cast<std::uint8_t>(pos + 1U),
                                     .delta = static_cast<std::uint8_t>(added_sources),
                                 },
                                 shifted_outer);
        }
      }
      if (pos > 0U) {
        SmallExprSet shifted_sub;
        for (const BoundTableSource& sub_src : sub_core->table_sources) {
          if (sub_src.on.has_value()) {
            ShiftOnOriginInSubtree(*sub_src.on,
                                   OnOriginShift{
                                       .min_ordinal = 0U,
                                       .delta = static_cast<std::uint8_t>(pos),
                                   },
                                   shifted_sub);
          }
        }
      }
    }

    const std::optional<BoundExpressionId> outer_on = outer_core->table_sources[pos].on;

    const auto prepare_first_spliced = [&](BoundTableSource& first_spliced) -> BindExpected<void> {
      first_spliced.join = S.join;
      if (left_join_flatten) {
        std::optional<BoundExpressionId> combined_on = outer_on;
        if (sub_core->where.has_value()) {
          const CloneOptions stamp_opts{
              .on_origin_mode = OnOriginMode::Stamp,
              .stamp_on_origin = BoundOnOrigin{static_cast<std::uint8_t>(pos)},
          };
          auto stamped = RestampOnOrigin(*sub_core->where, stamp_opts);
          if (!stamped.has_value()) {
            return std::unexpected(stamped.error());
          }
          if (combined_on.has_value()) {
            auto merged = AppendLogicalAnd(*combined_on, *stamped,
                                           BoundOnOrigin{static_cast<std::uint8_t>(pos)});
            if (!merged.has_value()) {
              return std::unexpected(merged.error());
            }
            combined_on = *merged;
          } else {
            combined_on = *stamped;
          }
        }
        first_spliced.on = combined_on;
        for (std::size_t c = 0; c < first_spliced.source_column_count; ++c) {
          if (first_spliced.source_column_begin + c < impl->source_columns.size()) {
            impl->source_columns[first_spliced.source_column_begin + c].source_nullable = true;
          }
        }
      } else {
        if (outer_on.has_value()) {
          if (first_spliced.on.has_value()) {
            auto merged = AppendLogicalAnd(*outer_on, *first_spliced.on,
                                           BoundOnOrigin{static_cast<std::uint8_t>(pos)});
            if (!merged.has_value()) {
              return std::unexpected(merged.error());
            }
            first_spliced.on = *merged;
          } else {
            first_spliced.on = outer_on;
          }
        }
        if (sub_core->where.has_value()) {
          if (outer_core->where.has_value()) {
            auto merged = AppendLogicalAnd(*outer_core->where, *sub_core->where);
            if (!merged.has_value()) {
              return std::unexpected(merged.error());
            }
            outer_core->where = *merged;
          } else {
            outer_core->where = sub_core->where;
          }
        }
        if (sub_core->pre_having_where.has_value()) {
          if (outer_core->pre_having_where.has_value()) {
            auto merged =
                AppendLogicalAnd(*outer_core->pre_having_where, *sub_core->pre_having_where);
            if (!merged.has_value()) {
              return std::unexpected(merged.error());
            }
            outer_core->pre_having_where = *merged;
          } else {
            outer_core->pre_having_where = sub_core->pre_having_where;
          }
        }
      }
      return {};
    };

    if (sub_core->table_sources.size() == 1U) {
      BoundTableSource single = std::move(sub_core->table_sources[0]);
      if (auto prep = prepare_first_spliced(single); !prep.has_value()) {
        return std::unexpected(prep.error());
      }
      outer_core->table_sources[pos] = std::move(single);
    } else {
      std::vector<BoundTableSource> spliced = sub_core->table_sources;
      if (auto prep = prepare_first_spliced(spliced[0]); !prep.has_value()) {
        return std::unexpected(prep.error());
      }
      outer_core->table_sources.erase(outer_core->table_sources.begin() +
                                      static_cast<std::ptrdiff_t>(pos));
      outer_core->table_sources.insert(
          outer_core->table_sources.begin() + static_cast<std::ptrdiff_t>(pos), spliced.begin(),
          spliced.end());
    }
    if (outer_core->table_sources.size() == 1U) {
      outer_core->source_column_begin = outer_core->table_sources[0].source_column_begin;
      outer_core->source_column_count = outer_core->table_sources[0].source_column_count;
    }

    if (sub_has_children) {
      for (BoundQuery& nested : impl->nested_queries) {
        if (!nested.elided && nested.parent == sub_qid) {
          nested.parent = outer_qid;
        }
      }
    }
    sub_q.elided = true;
    return true;
  }

  // Iterative left-to-right LogicalAnd conjunct splitter (no C++ stack recursion on deep ANDs).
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

  [[nodiscard]] bool IsBinaryCollation(BoundCollationId coll) const noexcept {
    return coll.value() < impl->collations.size() &&
           NamesEqual(impl->collations[coll.value()].name, "BINARY");
  }

  [[nodiscard]] bool CanPushConjunctToGroupByWhere(BoundExpressionId root,
                                                   const BoundTableSource& target,
                                                   const BoundSelectCore& arm) const {
    if (!arm.aggregate.has_value() || arm.aggregate->group_by.empty()) {
      return false;
    }
    const auto matches_binary_group = [&](BoundExpressionId arm_expr) -> bool {
      for (const BoundGroupingTerm& gt : arm.aggregate->group_by) {
        if (!IsBinaryCollation(gt.collation)) {
          continue;
        }
        BindErrorSlot probe_slot{};
        auto eq = impl->NativeComparison(probe_slot)
                      .NativeExpressionsEquivalent(arm_expr, gt.expression, true);
        if (eq.has_value() && *eq) {
          return true;
        }
      }
      return false;
    };
    struct Frame {
      BoundExpressionId id;
      std::size_t next_child = 0U;
    };
    compiler_detail::ContinuationStack<Frame, 8U> pending;
    Frame current{.id = root};
    while (true) {
      if (current.id.value() >= impl->expressions.size()) {
        return false;
      }
      const BoundExpression& expr = impl->expressions[current.id.value()];
      if (current.next_child == 0U) {
        const bool ok = std::visit(
            [&](const auto& payload) -> bool {
              using P = std::decay_t<decltype(payload)>;
              if constexpr (std::is_same_v<P, BoundLiteralExpression> ||
                            std::is_same_v<P, BoundLiteralTokenExpression> ||
                            std::is_same_v<P, BoundParameterExpression> ||
                            std::is_same_v<P, BoundTruthTestExpression> ||
                            std::is_same_v<P, BoundLikelihoodExpression>) {
                return true;
              } else if constexpr (std::is_same_v<P, BoundUnaryExpression>) {
                return payload.operation == BoundUnaryOperation::LogicalNot;
              } else if constexpr (std::is_same_v<P, BoundBinaryExpression>) {
                return payload.operation == BoundBinaryOperation::LogicalAnd ||
                       payload.operation == BoundBinaryOperation::LogicalOr;
              } else if constexpr (std::is_same_v<P, BoundComparisonExpression>) {
                return IsBinaryCollation(payload.collation) &&
                       payload.affinity != TypeAffinity::Text;
              } else if constexpr (std::is_same_v<P, BoundBetweenExpression>) {
                return IsBinaryCollation(payload.low_collation) &&
                       IsBinaryCollation(payload.high_collation) &&
                       payload.low_affinity != TypeAffinity::Text &&
                       payload.high_affinity != TypeAffinity::Text;
              } else if constexpr (std::is_same_v<P, BoundInExpression>) {
                return !payload.query.has_value() && IsBinaryCollation(payload.collation) &&
                       payload.affinity != TypeAffinity::Text;
              } else if constexpr (std::is_same_v<P, BoundColumnExpression>) {
                if (payload.column.value() >= impl->source_columns.size() ||
                    impl->source_columns[payload.column.value()].source != target.id ||
                    payload.column.value() < target.source_column_begin) {
                  return false;
                }
                const std::size_t local = payload.column.value() - target.source_column_begin;
                if (local >= arm.result_columns.size()) {
                  return false;
                }
                const BoundExpressionId arm_expr = arm.result_columns[local].expression;
                return IsDeterministicNoSubquery(arm_expr, false, true) &&
                       matches_binary_group(arm_expr);
              } else {
                return false;
              }
            },
            expr.payload);
        if (!ok) {
          return false;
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
        return true;
      } else {
        current = pending.Pop();
      }
    }
  }

  [[nodiscard]] bool CanPushConjunctToDistinctWhere(BoundExpressionId root,
                                                    const BoundTableSource& target,
                                                    const BoundSelectCore& arm) const {
    struct Frame {
      BoundExpressionId id;
      std::size_t next_child = 0U;
    };
    compiler_detail::ContinuationStack<Frame, 8U> pending;
    Frame current{.id = root};
    while (true) {
      if (current.id.value() >= impl->expressions.size()) {
        return false;
      }
      const BoundExpression& expr = impl->expressions[current.id.value()];
      if (current.next_child == 0U) {
        const bool ok = std::visit(
            [&](const auto& payload) -> bool {
              using P = std::decay_t<decltype(payload)>;
              if constexpr (std::is_same_v<P, BoundLiteralExpression> ||
                            std::is_same_v<P, BoundLiteralTokenExpression> ||
                            std::is_same_v<P, BoundParameterExpression> ||
                            std::is_same_v<P, BoundTruthTestExpression> ||
                            std::is_same_v<P, BoundLikelihoodExpression>) {
                return true;
              } else if constexpr (std::is_same_v<P, BoundUnaryExpression>) {
                return payload.operation == BoundUnaryOperation::LogicalNot;
              } else if constexpr (std::is_same_v<P, BoundBinaryExpression>) {
                return payload.operation == BoundBinaryOperation::LogicalAnd ||
                       payload.operation == BoundBinaryOperation::LogicalOr;
              } else if constexpr (std::is_same_v<P, BoundComparisonExpression>) {
                return IsBinaryCollation(payload.collation) &&
                       payload.affinity != TypeAffinity::Text;
              } else if constexpr (std::is_same_v<P, BoundBetweenExpression>) {
                return IsBinaryCollation(payload.low_collation) &&
                       IsBinaryCollation(payload.high_collation) &&
                       payload.low_affinity != TypeAffinity::Text &&
                       payload.high_affinity != TypeAffinity::Text;
              } else if constexpr (std::is_same_v<P, BoundInExpression>) {
                return !payload.query.has_value() && IsBinaryCollation(payload.collation) &&
                       payload.affinity != TypeAffinity::Text;
              } else if constexpr (std::is_same_v<P, BoundColumnExpression>) {
                if (payload.column.value() >= impl->source_columns.size() ||
                    impl->source_columns[payload.column.value()].source != target.id ||
                    payload.column.value() < target.source_column_begin) {
                  return false;
                }
                const std::size_t local = payload.column.value() - target.source_column_begin;
                if (local >= arm.result_columns.size()) {
                  return false;
                }
                const BoundExpressionId arm_expr = arm.result_columns[local].expression;
                const auto coll = impl->expressions[arm_expr.value()].properties.collation;
                return (!coll.has_value() || IsBinaryCollation(*coll)) &&
                       IsDeterministicNoSubquery(arm_expr, false, true);
              } else {
                return false;
              }
            },
            expr.payload);
        if (!ok) {
          return false;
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
        return true;
      } else {
        current = pending.Pop();
      }
    }
  }

  enum class ArmPushTarget : std::uint8_t {
    None,
    Where,
    Having,
  };

  [[nodiscard]] ArmPushTarget ClassifyArmPushTarget(BoundExpressionId conjunct,
                                                    const BoundTableSource& target,
                                                    std::span<const std::size_t> col_counts,
                                                    const BoundSelectCore& arm) const {
    if (arm.table_sources.empty() || arm.result_columns.size() != target.source_column_count) {
      return ArmPushTarget::None;
    }
    // Every referenced arm column must match the subquery source's derived affinity and stay within
    // safe rewrite depth so mixed-affinity UNION ALL arms never violate optimizer index-affinity
    // invariants.
    for (std::size_t c = 0; c < col_counts.size(); ++c) {
      if (col_counts[c] == 0U) {
        continue;
      }
      const BoundExpressionId arm_expr = arm.result_columns[c].expression;
      if (ExpressionExceedsDepth(arm_expr, kMaxPrecheckDepth)) {
        return ArmPushTarget::None;
      }
      const TypeAffinity arm_aff = impl->expressions[arm_expr.value()].properties.affinity;
      const TypeAffinity sub_aff = impl->source_columns[target.source_column_begin + c].affinity;
      if (arm_aff != sub_aff) {
        return ArmPushTarget::None;
      }
      const auto arm_coll_id = impl->expressions[arm_expr.value()].properties.collation;
      const std::string_view arm_coll =
          arm_coll_id.has_value() && arm_coll_id->value() < impl->collations.size()
              ? std::string_view{impl->collations[arm_coll_id->value()].name}
              : std::string_view{"BINARY"};
      const std::string_view sub_coll =
          impl->source_columns[target.source_column_begin + c].collation_name;
      if (!NamesEqual(arm_coll, sub_coll)) {
        return ArmPushTarget::None;
      }
    }
    if (!arm.aggregate.has_value()) {
      for (std::size_t c = 0; c < col_counts.size(); ++c) {
        if (col_counts[c] == 0U) {
          continue;
        }
        if (!IsDeterministicNoSubquery(arm.result_columns[c].expression, false, true)) {
          return ArmPushTarget::None;
        }
      }
      if (arm.quantifier == SelectQuantifier::Distinct) {
        return CanPushConjunctToDistinctWhere(conjunct, target, arm) ? ArmPushTarget::Where
                                                                     : ArmPushTarget::None;
      }
      return ArmPushTarget::Where;
    }
    if (!arm.aggregate->group_by.empty() && CanPushConjunctToGroupByWhere(conjunct, target, arm)) {
      return ArmPushTarget::Where;
    }
    for (std::size_t c = 0; c < col_counts.size(); ++c) {
      if (col_counts[c] == 0U) {
        continue;
      }
      if (!IsDeterministicNoSubquery(arm.result_columns[c].expression, true, true)) {
        return ArmPushTarget::None;
      }
    }
    return ArmPushTarget::Having;
  }

  [[nodiscard]] BindExpected<void> PushPredicatesFromCore(std::size_t outer_core_idx) {
    auto* outer_core = std::get_if<BoundSelectCore>(&impl->query_cores[outer_core_idx]);
    if (outer_core == nullptr || outer_core->table_sources.empty() ||
        !std::ranges::any_of(outer_core->table_sources, [this](const BoundTableSource& s) {
          return SourceAllowsRewrite(s);
        })) {
      return {};
    }
    const bool single_source_outer = outer_core->table_sources.size() == 1U;

    const auto try_push_conjunct_to_source = [&](BoundExpressionId conjunct,
                                                 std::size_t pos) -> BindExpected<bool> {
      const BoundTableSource& S = outer_core->table_sources[pos];
      if (!SourceAllowsRewrite(S)) {
        return false;
      }
      const BoundQueryId sub_qid = *S.subquery;
      if (sub_qid.value() == 0U || sub_qid.value() >= QueryCount()) {
        return false;
      }
      const BoundQuery& sub_q = Query(sub_qid);
      if (sub_q.elided || sub_q.recursive != nullptr || sub_q.window != nullptr ||
          sub_q.limit.has_value() || sub_q.core_count == 0U ||
          sub_q.core_begin + sub_q.core_count > impl->query_cores.size()) {
        return false;
      }
      if (sub_q.core_count > 1U &&
          !std::ranges::all_of(sub_q.compound_operators, [](CompoundOperator op) {
            return op == CompoundOperator::UnionAll;
          })) {
        return false;
      }
      if (ExpressionExceedsDepth(conjunct, kMaxPrecheckDepth) ||
          !IsDeterministicNoSubquery(conjunct, false, false)) {
        return false;
      }
      compiler_detail::SmallBuffer<std::size_t, 16U> col_counts;
      col_counts.assign(S.source_column_count, 0U);
      SourceRefScan scan{};
      ScanSourceRefs(conjunct, S, col_counts.span(), &scan);
      if (scan.saw_other_source || scan.saw_target_rowid || scan.saw_subquery) {
        return false;
      }
      if (!std::ranges::any_of(col_counts.span(), [](std::size_t n) { return n > 0U; })) {
        return false;
      }

      compiler_detail::SmallBuffer<ArmPushTarget, 8U> arm_targets;
      arm_targets.assign(sub_q.core_count, ArmPushTarget::None);
      for (std::size_t a = 0; a < sub_q.core_count; ++a) {
        const auto* arm = std::get_if<BoundSelectCore>(&impl->query_cores[sub_q.core_begin + a]);
        if (arm == nullptr) {
          return false;
        }
        arm_targets[a] = ClassifyArmPushTarget(conjunct, S, col_counts.span(), *arm);
        if (arm_targets[a] == ArmPushTarget::None) {
          return false;
        }
      }

      const CloneOptions clear_opts{.on_origin_mode = OnOriginMode::Clear};
      for (std::size_t a = 0; a < sub_q.core_count; ++a) {
        auto& arm = std::get<BoundSelectCore>(impl->query_cores[sub_q.core_begin + a]);
        compiler_detail::SmallBuffer<BoundExpressionId, 16U> reps;
        reps.reserve(arm.result_columns.size());
        for (const BoundResultColumn& rc : arm.result_columns) {
          reps.push_back(rc.expression);
        }
        SmallExprMap cache{impl->expressions.size()};
        auto pushed = SubstituteColumns(conjunct, S, reps.span(), clear_opts, cache);
        if (!pushed.has_value()) {
          return std::unexpected(pushed.error());
        }
        if (arm_targets[a] == ArmPushTarget::Where) {
          if (arm.where.has_value()) {
            auto merged = AppendLogicalAnd(*arm.where, *pushed);
            if (!merged.has_value()) {
              return std::unexpected(merged.error());
            }
            arm.where = *merged;
          } else {
            arm.where = *pushed;
          }
          if (!arm.aggregate.has_value()) {
            if (arm.pre_having_where.has_value()) {
              auto merged = AppendLogicalAnd(*arm.pre_having_where, *pushed);
              if (!merged.has_value()) {
                return std::unexpected(merged.error());
              }
              arm.pre_having_where = *merged;
            } else {
              arm.pre_having_where = *pushed;
            }
          }
        } else {
          if (arm.aggregate->having.has_value()) {
            auto merged = AppendLogicalAnd(*arm.aggregate->having, *pushed);
            if (!merged.has_value()) {
              return std::unexpected(merged.error());
            }
            arm.aggregate->having = *merged;
          } else {
            arm.aggregate->having = *pushed;
          }
        }
      }
      return true;
    };

    if (outer_core->where.has_value()) {
      std::vector<BoundExpressionId> conjuncts;
      CollectAndConjuncts(*outer_core->where, &conjuncts);
      std::vector<BoundExpressionId> remaining;
      remaining.reserve(conjuncts.size());
      bool dropped_any = false;
      for (const BoundExpressionId conj : conjuncts) {
        bool pushed = false;
        for (std::size_t pos = 0; pos < outer_core->table_sources.size(); ++pos) {
          if (SourceIsNullableInCore(*outer_core, pos)) {
            continue;
          }
          auto ok = try_push_conjunct_to_source(conj, pos);
          if (!ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (*ok) {
            pushed = true;
            break;
          }
        }
        if (pushed && single_source_outer) {
          dropped_any = true;
        } else {
          remaining.push_back(conj);
        }
      }
      if (dropped_any) {
        if (remaining.empty()) {
          outer_core->where.reset();
        } else {
          BoundExpressionId rebuilt = remaining[0];
          for (std::size_t i = 1U; i < remaining.size(); ++i) {
            auto merged = AppendLogicalAnd(rebuilt, remaining[i]);
            if (!merged.has_value()) {
              return std::unexpected(merged.error());
            }
            rebuilt = *merged;
          }
          outer_core->where = rebuilt;
        }
        outer_core->pre_having_where = outer_core->where;
      }
    }

    for (std::size_t pos = 0; pos < outer_core->table_sources.size(); ++pos) {
      const BoundTableSource& S = outer_core->table_sources[pos];
      if (!S.on.has_value() || SourceJoinPreservesRight(S.join) ||
          SourceIsLeftOfRightJoin(*outer_core, pos)) {
        continue;
      }
      std::vector<BoundExpressionId> conjuncts;
      CollectAndConjuncts(*S.on, &conjuncts);
      for (const BoundExpressionId conj : conjuncts) {
        auto ok = try_push_conjunct_to_source(conj, pos);
        if (!ok.has_value()) {
          return std::unexpected(ok.error());
        }
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> Run() {
    for (const BoundQueryCore& core : impl->query_cores) {
      if (const auto* sel = std::get_if<BoundSelectCore>(&core); sel != nullptr) {
        for (const BoundTableSource& src : sel->table_sources) {
          if (src.kind == BoundSourceKind::Subquery && src.cte_group_id != 0U) {
            cte_ref_counts.Increment(src.cte_group_id);
          }
        }
      }
    }

    const std::size_t qcount = QueryCount();
    for (std::size_t rev = qcount; rev > 0U; --rev) {
      const BoundQueryId qid{static_cast<std::uint32_t>(rev - 1U)};
      const BoundQuery& q = Query(qid);
      if (q.elided || q.recursive != nullptr || q.window != nullptr || q.core_count == 0U ||
          q.core_begin + q.core_count > impl->query_cores.size()) {
        continue;
      }
      for (std::size_t ci = 0; ci < q.core_count; ++ci) {
        const std::size_t core_idx = q.core_begin + ci;
        std::size_t passes = 0U;
        bool progress = true;
        while (progress && passes < kMaxFlattenPassesPerCore) {
          progress = false;
          ++passes;
          const auto* sel = std::get_if<BoundSelectCore>(&impl->query_cores[core_idx]);
          if (sel == nullptr) {
            break;
          }
          const std::size_t source_count = sel->table_sources.size();
          for (std::size_t pos = 0; pos < source_count; ++pos) {
            if (sel->table_sources[pos].kind != BoundSourceKind::Subquery) {
              continue;
            }
            auto flattened = TryFlattenSource(FlattenTarget{
                .outer_qid = qid,
                .outer_core_idx = core_idx,
                .source_pos = pos,
            });
            if (!flattened.has_value()) {
              return std::unexpected(flattened.error());
            }
            if (*flattened) {
              progress = true;
              break;
            }
          }
        }
      }
    }

    const bool any_non_elided_nested = std::ranges::any_of(
        impl->nested_queries, [](const BoundQuery& q) noexcept { return !q.elided; });
    if (any_non_elided_nested) {
      for (std::size_t qi = 0; qi < qcount; ++qi) {
        const BoundQueryId qid{static_cast<std::uint32_t>(qi)};
        const BoundQuery& q = Query(qid);
        if (q.elided || q.recursive != nullptr || q.window != nullptr || q.core_count == 0U ||
            q.core_begin + q.core_count > impl->query_cores.size()) {
          continue;
        }
        for (std::size_t ci = 0; ci < q.core_count; ++ci) {
          if (auto pushed = PushPredicatesFromCore(q.core_begin + ci); !pushed.has_value()) {
            return pushed;
          }
        }
      }
    }

    if (impl->root_query.core_count == 1U &&
        impl->root_query.core_begin < impl->query_cores.size()) {
      if (const auto* root_core =
              std::get_if<BoundSelectCore>(&impl->query_cores[impl->root_query.core_begin]);
          root_core != nullptr) {
        impl->where = root_core->where;
      }
    }
    return {};
  }
};

}  // namespace binder_detail

namespace binder_detail {
[[nodiscard]] BindExpected<void> RunSubqueryDecorrelation(BindErrorSlot& error_slot,
                                                          BoundSelect& select);
}  // namespace binder_detail

std::expected<void, BindError> BoundSelect::RewriteSubqueries() {
  if (impl_ == nullptr || impl_->nested_queries.empty()) {
    return {};
  }
  struct RefreshGuard final {
    BoundSelect::Impl* impl;
    ~RefreshGuard() noexcept { impl->RefreshHotSpans(); }
  };
  const RefreshGuard refresh_guard{impl_.get()};
  binder_detail::BindErrorSlot error_slot{};
  binder_detail::SubqueryRewriter rewriter{error_slot, impl_.get()};
  if (const auto rewritten = rewriter.Run(); !rewritten.has_value()) {
    return std::unexpected(binder_detail::TakeRecordedBindFailure(error_slot));
  }
  const bool any_non_elided_nested = std::ranges::any_of(
      impl_->nested_queries, [](const BoundQuery& q) noexcept { return !q.elided; });
  if (!any_non_elided_nested) {
    return {};
  }
  if (const auto decorrelated = binder_detail::RunSubqueryDecorrelation(error_slot, *this);
      !decorrelated.has_value()) {
    return std::unexpected(binder_detail::TakeRecordedBindFailure(error_slot));
  }
  return {};
}

}  // namespace modern_sqlite
