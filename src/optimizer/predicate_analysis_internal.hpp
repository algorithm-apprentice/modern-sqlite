#ifndef MODERN_SQLITE_SRC_OPTIMIZER_PREDICATE_ANALYSIS_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_OPTIMIZER_PREDICATE_ANALYSIS_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/small_vector.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "where_loop_types_internal.hpp"

namespace modern_sqlite::optimizer_detail {

template <typename Bound>
[[nodiscard]] bool IsValidExpressionId(const Bound& bound, BoundExpressionId id) noexcept {
  return id.value() < bound.expressions().size();
}

template <typename Bound>
[[nodiscard]] BoundExpressionId TransparentPredicateId(const Bound& bound_select,
                                                       BoundExpressionId id) noexcept {
  while (IsValidExpressionId(bound_select, id)) {
    const BoundExpression& expression = bound_select.expression(id);
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&expression.payload);
        alias != nullptr) {
      id = alias->target;
      continue;
    }
    if (const auto* collate = std::get_if<BoundCollateExpression>(&expression.payload);
        collate != nullptr) {
      id = collate->operand;
      continue;
    }
    if (const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&expression.payload);
        likelihood != nullptr && likelihood->probability.has_value()) {
      id = likelihood->operand;
      continue;
    }
    break;
  }
  return id;
}

template <typename Bound>
[[nodiscard]] BoundExpressionId TransparentRowIdOperandId(const Bound& bound_select,
                                                          BoundExpressionId id) noexcept {
  while (IsValidExpressionId(bound_select, id)) {
    const BoundExpression& expression = bound_select.expression(id);
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&expression.payload);
        alias != nullptr) {
      id = alias->target;
      continue;
    }
    if (const auto* collate = std::get_if<BoundCollateExpression>(&expression.payload);
        collate != nullptr) {
      id = collate->operand;
      continue;
    }
    break;
  }
  return id;
}

template <typename Bound>
void CollectConjuncts(const Bound& bound_select, BoundExpressionId id,
                      std::vector<BoundExpressionId>* output) {
  const BoundExpressionId transparent = TransparentPredicateId(bound_select, id);
  if (IsValidExpressionId(bound_select, transparent)) {
    const BoundExpression& expression = bound_select.expression(transparent);
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&expression.payload);
        binary != nullptr && binary->operation == BoundBinaryOperation::LogicalAnd) {
      CollectConjuncts(bound_select, binary->left, output);
      CollectConjuncts(bound_select, binary->right, output);
      return;
    }
  }
  output->push_back(id);
}

template <typename Bound>
[[nodiscard]] std::size_t CountConjuncts(const Bound& bound_select, BoundExpressionId id) noexcept {
  const BoundExpressionId transparent = TransparentPredicateId(bound_select, id);
  if (IsValidExpressionId(bound_select, transparent)) {
    const BoundExpression& expression = bound_select.expression(transparent);
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&expression.payload);
        binary != nullptr && binary->operation == BoundBinaryOperation::LogicalAnd) {
      return CountConjuncts(bound_select, binary->left) +
             CountConjuncts(bound_select, binary->right);
    }
  }
  return 1;
}

template <typename Bound, typename Visitor>
[[nodiscard]] bool VisitConjuncts(const Bound& bound_select, BoundExpressionId id,
                                  Visitor* visitor) {
  const BoundExpressionId transparent = TransparentPredicateId(bound_select, id);
  if (IsValidExpressionId(bound_select, transparent)) {
    const BoundExpression& expression = bound_select.expression(transparent);
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&expression.payload);
        binary != nullptr && binary->operation == BoundBinaryOperation::LogicalAnd) {
      return VisitConjuncts(bound_select, binary->left, visitor) &&
             VisitConjuncts(bound_select, binary->right, visitor);
    }
  }
  return (*visitor)(id);
}

[[nodiscard]] SqlTruthValue LogicalNot(SqlTruthValue value) noexcept;

[[nodiscard]] SqlTruthValue LogicalAnd(SqlTruthValue left, SqlTruthValue right) noexcept;

[[nodiscard]] SqlTruthValue LogicalOr(SqlTruthValue left, SqlTruthValue right) noexcept;

template <typename Bound>
[[nodiscard]] std::optional<SqlTruthValue> ConstantTruth(const Bound& bound_select,
                                                         BoundExpressionId id) noexcept {
  if (id.value() < bound_select.expressions().size()) [[likely]] {
    const auto& fast_payload = bound_select.expression(id).payload;
    if (std::holds_alternative<BoundComparisonExpression>(fast_payload) ||
        std::holds_alternative<BoundColumnExpression>(fast_payload) ||
        std::holds_alternative<BoundParameterExpression>(fast_payload)) [[likely]] {
      return std::nullopt;
    }
  }
  id = TransparentPredicateId(bound_select, id);
  if (!IsValidExpressionId(bound_select, id)) {
    return std::nullopt;
  }
  const BoundExpression& expression = bound_select.expression(id);
  if (const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
      literal != nullptr) {
    return EvaluateSqlTruth(literal->value);
  }
  if (const auto* unary = std::get_if<BoundUnaryExpression>(&expression.payload);
      unary != nullptr && unary->operation == BoundUnaryOperation::LogicalNot) {
    const std::optional<SqlTruthValue> operand = ConstantTruth(bound_select, unary->operand);
    return operand.has_value() ? std::optional<SqlTruthValue>{LogicalNot(*operand)} : std::nullopt;
  }
  if (const auto* binary = std::get_if<BoundBinaryExpression>(&expression.payload);
      binary != nullptr) {
    const std::optional<SqlTruthValue> left = ConstantTruth(bound_select, binary->left);
    const std::optional<SqlTruthValue> right = ConstantTruth(bound_select, binary->right);
    if (binary->operation == BoundBinaryOperation::LogicalAnd) {
      if ((left.has_value() && *left == SqlTruthValue::False) ||
          (right.has_value() && *right == SqlTruthValue::False)) {
        return SqlTruthValue::False;
      }
      if (left.has_value() && right.has_value()) {
        return LogicalAnd(*left, *right);
      }
    }
    if (binary->operation == BoundBinaryOperation::LogicalOr && left.has_value() &&
        right.has_value()) {
      return LogicalOr(*left, *right);
    }
    return std::nullopt;
  }
  if (const auto* truth = std::get_if<BoundTruthTestExpression>(&expression.payload);
      truth != nullptr) {
    const std::optional<SqlTruthValue> operand = ConstantTruth(bound_select, truth->operand);
    if (!operand.has_value()) {
      return std::nullopt;
    }
    const bool expected = truth->expected == BoundTruthValue::True
                              ? *operand == SqlTruthValue::True
                              : *operand == SqlTruthValue::False;
    const bool result = truth->negated ? !expected : expected;
    return result ? SqlTruthValue::True : SqlTruthValue::False;
  }
  return std::nullopt;
}

template <typename Bound>
[[nodiscard]] const BoundSelect* BoundQueryOwnerOf(const Bound& bound_select) noexcept {
  if constexpr (requires { bound_select.owner().query_count(); }) {
    return &bound_select.owner();
  } else if constexpr (requires { bound_select.query_owner(); }) {
    return bound_select.query_owner();
  } else {
    return nullptr;
  }
}

template <typename Bound>
[[nodiscard]] auto CaptureLookup(const Bound& bound_select) noexcept {
  return [owner = BoundQueryOwnerOf(bound_select)](
             BoundQueryId query) -> std::optional<std::span<const BoundQueryCapture>> {
    if (owner != nullptr && query.value() < owner->query_count()) {
      return std::span<const BoundQueryCapture>{owner->query(query).captures};
    }
    return std::nullopt;
  };
}

template <typename Bound>
[[nodiscard]] bool IsCapturedSource(const Bound& bound_select, BoundSourceId source) noexcept {
  if constexpr (requires { bound_select.query().captures; }) {
    const auto& captures = bound_select.query().captures;
    if (captures.empty()) [[likely]] {
      return false;
    }
    for (const BoundQueryCapture& dependency : captures) {
      const auto* capture = std::get_if<BoundSourceCapture>(&dependency);
      if (capture != nullptr && capture->identity.source == source) {
        return true;
      }
    }
  }
  return false;
}

[[nodiscard]] bool ExpressionDependsOnSourceSlow(std::span<const BoundExpression> expressions,
                                                 std::span<const BoundSourceColumn> source_columns,
                                                 const BoundSelect* owner,
                                                 std::span<const BoundQueryCapture> captures,
                                                 BoundExpressionId id);

[[nodiscard]] std::optional<SourceMask> ExpressionSourceMaskSlow(
    std::span<const BoundExpression> expressions, std::span<const BoundSourceColumn> source_columns,
    const BoundSelect* owner, std::span<const BoundQueryCapture> captures,
    std::span<const BoundTableSource> sources, BoundExpressionId id);

[[nodiscard]] bool ExpressionIsDeterministicSlow(std::span<const BoundExpression> expressions,
                                                 std::span<const BoundScalarFunction> functions,
                                                 BoundExpressionId id);

template <typename Bound, typename Visitor>
[[nodiscard]] bool VisitExpressionSources(const Bound& bound_select, BoundExpressionId id,
                                          Visitor& visitor) {
  return binder_detail::VisitSourceOwners(bound_select.expressions(), bound_select.source_columns(),
                                          id, CaptureLookup(bound_select), visitor);
}

template <typename Bound>
[[nodiscard]] bool ExpressionDependsOnSource(const Bound& bound_select, BoundExpressionId id) {
  const auto expressions = bound_select.expressions();
  const auto columns = bound_select.source_columns();
  const auto leaf_depends = [&](BoundExpressionId leaf_id) noexcept -> std::optional<bool> {
    if (leaf_id.value() >= expressions.size()) [[unlikely]] {
      return true;
    }
    const BoundExpression& expr = expressions[leaf_id.value()];
    switch (BoundExpressionKindOf(expr)) {
      case BoundExpressionKind::Literal:
      case BoundExpressionKind::LiteralToken:
      case BoundExpressionKind::Parameter:
      case BoundExpressionKind::CurrentTime:
      case BoundExpressionKind::WindowCall:
        return false;
      case BoundExpressionKind::Column: {
        const auto* col = std::get_if<BoundColumnExpression>(&expr.payload);
        if (col == nullptr || col->column.value() >= columns.size()) [[unlikely]] {
          return true;
        }
        return !IsCapturedSource(bound_select, columns[col->column.value()].source);
      }
      case BoundExpressionKind::RowId: {
        const auto* rowid = std::get_if<BoundRowIdExpression>(&expr.payload);
        return rowid == nullptr || !IsCapturedSource(bound_select, rowid->source);
      }
      default:
        return std::nullopt;
    }
  };
  if (const auto direct = leaf_depends(id); direct.has_value()) {
    return *direct;
  }
  const BoundExpression& root = expressions[id.value()];
  if (BoundExpressionKindOf(root) == BoundExpressionKind::Comparison) [[likely]] {
    const auto& cmp = std::get<BoundComparisonExpression>(root.payload);
    const auto left = leaf_depends(cmp.left);
    if (left.has_value() && *left) {
      return true;
    }
    const auto right = leaf_depends(cmp.right);
    if (right.has_value() && *right) {
      return true;
    }
    if (left.has_value() && right.has_value()) {
      return false;
    }
  }
  const BoundSelect* const owner = BoundQueryOwnerOf(bound_select);
  std::span<const BoundQueryCapture> captures{};
  if constexpr (requires { bound_select.query().captures; }) {
    captures = bound_select.query().captures;
  }
  return ExpressionDependsOnSourceSlow(expressions, columns, owner, captures, id);
}

template <typename Bound>
[[nodiscard]] std::optional<SourceMask> ExpressionSourceMask(
    const Bound& bound_select, std::span<const BoundTableSource> sources, BoundExpressionId id) {
  const auto expressions = bound_select.expressions();
  const auto columns = bound_select.source_columns();
  enum class LeafMaskState : std::uint8_t { NotLeaf, Invalid, Valid };
  const auto leaf_mask = [&](BoundExpressionId leaf_id, SourceMask& out) noexcept -> LeafMaskState {
    if (leaf_id.value() >= expressions.size()) [[unlikely]] {
      return LeafMaskState::Invalid;
    }
    const BoundExpression& expr = expressions[leaf_id.value()];
    switch (BoundExpressionKindOf(expr)) {
      case BoundExpressionKind::Literal:
      case BoundExpressionKind::LiteralToken:
      case BoundExpressionKind::Parameter:
      case BoundExpressionKind::CurrentTime:
      case BoundExpressionKind::WindowCall:
        out = SourceMask{0};
        return LeafMaskState::Valid;
      case BoundExpressionKind::Column: {
        const auto* col = std::get_if<BoundColumnExpression>(&expr.payload);
        if (col == nullptr || col->column.value() >= columns.size()) [[unlikely]] {
          return LeafMaskState::Invalid;
        }
        const BoundSourceId source = columns[col->column.value()].source;
        if (IsCapturedSource(bound_select, source)) {
          out = SourceMask{0};
          return LeafMaskState::Valid;
        }
        const auto position = SourcePosition(sources, source);
        if (!position.has_value()) {
          return LeafMaskState::Invalid;
        }
        out = SourceBit(*position);
        return LeafMaskState::Valid;
      }
      case BoundExpressionKind::RowId: {
        const auto* rowid = std::get_if<BoundRowIdExpression>(&expr.payload);
        if (rowid == nullptr) [[unlikely]] {
          return LeafMaskState::Invalid;
        }
        const BoundSourceId source = rowid->source;
        if (IsCapturedSource(bound_select, source)) {
          out = SourceMask{0};
          return LeafMaskState::Valid;
        }
        const auto position = SourcePosition(sources, source);
        if (!position.has_value()) {
          return LeafMaskState::Invalid;
        }
        out = SourceBit(*position);
        return LeafMaskState::Valid;
      }
      default:
        return LeafMaskState::NotLeaf;
    }
  };
  SourceMask direct_mask = 0;
  const LeafMaskState direct = leaf_mask(id, direct_mask);
  if (direct == LeafMaskState::Valid) {
    return direct_mask;
  }
  if (direct == LeafMaskState::Invalid) {
    return std::nullopt;
  }
  const BoundExpression& root = expressions[id.value()];
  if (BoundExpressionKindOf(root) == BoundExpressionKind::Comparison) [[likely]] {
    const auto& cmp = std::get<BoundComparisonExpression>(root.payload);
    SourceMask left_mask = 0;
    SourceMask right_mask = 0;
    const LeafMaskState ls = leaf_mask(cmp.left, left_mask);
    const LeafMaskState rs = leaf_mask(cmp.right, right_mask);
    if (ls == LeafMaskState::Valid && rs == LeafMaskState::Valid) [[likely]] {
      return left_mask | right_mask;
    }
    if (ls == LeafMaskState::Invalid || rs == LeafMaskState::Invalid) {
      return std::nullopt;
    }
  }
  const BoundSelect* const owner = BoundQueryOwnerOf(bound_select);
  std::span<const BoundQueryCapture> captures{};
  if constexpr (requires { bound_select.query().captures; }) {
    captures = bound_select.query().captures;
  }
  return ExpressionSourceMaskSlow(expressions, columns, owner, captures, sources, id);
}

[[nodiscard]] LogEst PredicateTruthProbability(const BoundQueryView& bound,
                                               BoundExpressionId id) noexcept;

[[nodiscard]] bool SourceIsLeftOfRightJoin(std::span<const SourceJoinKind> joins,
                                           std::size_t position) noexcept;

[[nodiscard]] OptimizerExpected<void> ReduceNativeJoins(OptimizerErrorSlot& error_slot,
                                                        const BoundQueryView& bound,
                                                        const BoundSelectCore& core,
                                                        std::span<SourceJoinKind> joins);

[[nodiscard]] bool ConstraintCompatibleWithSource(const BoundSelectCore& core, std::size_t position,
                                                  std::span<const SourceJoinKind> joins,
                                                  const ReadPredicateTerm& term) noexcept;

[[nodiscard]] std::optional<LoopColumnReference> LoopColumnOf(const BoundQueryView& bound,
                                                              const BoundSelectCore& core,
                                                              BoundExpressionId expression);

[[nodiscard]] OptimizerExpected<void> PrepareLoopTerms(OptimizerErrorSlot& error_slot,
                                                       const BoundQueryView& bound,
                                                       const BoundSelectCore& core,
                                                       std::span<const SourceJoinKind> joins,
                                                       std::span<ReadPredicateTerm> terms);

[[nodiscard]] ReadPredicateTermList CollectLoopTerms(const BoundQueryView& bound,
                                                     const BoundSelectCore& core);

[[nodiscard]] OptimizerExpected<std::optional<InListConstraint>> BuildInListConstraintFromBoundIn(
    OptimizerErrorSlot* error_slot, const BoundQueryView& bound, const BoundSelectCore& core,
    LoopColumnReference column, const BoundInExpression& in);

template <typename Bound>
[[nodiscard]] bool ExpressionIsDeterministic(const Bound& bound_select, BoundExpressionId id) {
  const auto expressions = bound_select.expressions();
  if (id.value() >= expressions.size()) [[unlikely]] {
    return false;
  }
  switch (BoundExpressionKindOf(expressions[id.value()])) {
    case BoundExpressionKind::Literal:
    case BoundExpressionKind::LiteralToken:
    case BoundExpressionKind::Column:
    case BoundExpressionKind::RowId:
    case BoundExpressionKind::Parameter:
      return true;
    case BoundExpressionKind::AggregateCall:
    case BoundExpressionKind::WindowCall:
    case BoundExpressionKind::Subquery:
    case BoundExpressionKind::CurrentTime:
    case BoundExpressionKind::Raise:
      return false;
    default:
      return ExpressionIsDeterministicSlow(expressions, bound_select.functions(), id);
  }
}

template <typename Bound>
[[nodiscard]] bool IsStatementGuard(const Bound& bound_select, BoundExpressionId id) {
  return !ExpressionDependsOnSource(bound_select, id) &&
         ExpressionIsDeterministic(bound_select, id);
}

template <typename Bound>
[[nodiscard]] bool IsOrderingConstant(const Bound& bound_select, BoundExpressionId id) {
  bool has_source = false;
  auto visitor = [&](BoundSourceId) { has_source = true; };
  // Captures are stable for a WHERE invocation, not ORDER BY elimination.
  return VisitExpressionSources(bound_select, id, visitor) && !has_source &&
         ExpressionIsDeterministic(bound_select, id);
}

[[nodiscard]] bool CanFilterAutomaticIndex(const BoundQueryView& bound, const BoundSelectCore& core,
                                           std::span<const SourceJoinKind> joins,
                                           std::size_t position, const ReadPredicateTerm& term);

template <typename Bound>
[[nodiscard]] bool IsRowIdReference(const Bound& bound_select, const SourceInfo& source,
                                    BoundExpressionId id) noexcept {
  if (!source.rowid_eligible) {
    return false;
  }
  id = TransparentRowIdOperandId(bound_select, id);
  if (!IsValidExpressionId(bound_select, id)) {
    return false;
  }
  const BoundExpression& expression = bound_select.expression(id);
  const auto identity = BoundSourceLeafIdentityOf(expression, bound_select.source_columns());
  return identity.has_value() && identity->source == source.id && identity->is_rowid();
}

template <typename Bound>
[[nodiscard]] std::optional<BoundExpressionId> RowIdEqualityKey(const Bound& bound_select,
                                                                const SourceInfo& source,
                                                                BoundExpressionId predicate) {
  const BoundExpressionId transparent = TransparentPredicateId(bound_select, predicate);
  if (!IsValidExpressionId(bound_select, transparent)) {
    return std::nullopt;
  }
  const auto* comparison =
      std::get_if<BoundComparisonExpression>(&bound_select.expression(transparent).payload);
  if (comparison == nullptr || (comparison->comparison != SqlComparison::Equal &&
                                comparison->comparison != SqlComparison::Is)) {
    return std::nullopt;
  }
  const bool left_rowid = IsRowIdReference(bound_select, source, comparison->left);
  const bool right_rowid = IsRowIdReference(bound_select, source, comparison->right);
  if (left_rowid == right_rowid) {
    return std::nullopt;
  }
  return left_rowid ? comparison->right : comparison->left;
}

template <typename Bound>
[[nodiscard]] std::optional<BoundExpressionId> RowIdLookupKey(const Bound& bound_select,
                                                              const SourceInfo& source,
                                                              BoundExpressionId predicate) {
  const auto key = RowIdEqualityKey(bound_select, source, predicate);
  if (!key.has_value() || ExpressionDependsOnSource(bound_select, *key)) {
    return std::nullopt;
  }
  return key;
}

[[nodiscard]] SourceInfo ResolveTableSource(const BoundQueryView& bound_select,
                                            const BoundTableSource& source);

[[nodiscard]] SourceInfo ResolveCoreSource(const BoundQueryView& bound_select,
                                           std::size_t core_index);

[[nodiscard]] bool IsAdvancedLogicalPlan(const LogicalQueryView& logical_plan);

[[nodiscard]] bool UsesUnionLimitOne(const BoundQueryView& bound_select,
                                     std::size_t compound_index);
[[nodiscard]] bool UsesEphemeralSetCompound(const BoundQueryView& bound_select) noexcept;

[[nodiscard]] std::optional<std::size_t> OrderedUnionLimitOneCoreStart(
    const BoundQueryView& bound_select, bool set_then_order);

[[nodiscard]] bool UsesOrderedUnionAllRuntimeLimit(const BoundQueryView& bound_select,
                                                   bool set_then_order);

[[nodiscard]] const LogicalOrderNode* LogicalOrderOf(const LogicalQueryView& logical_plan) noexcept;

template <typename Bound>
[[nodiscard]] PredicateAnalysis AnalyzePredicate(const Bound& bound_select,
                                                 const SourceInfo& source,
                                                 std::optional<BoundExpressionId> where) {
  PredicateAnalysis analysis;
  if (!where.has_value()) {
    return analysis;
  }

  std::vector<BoundExpressionId> terms;
  terms.reserve(CountConjuncts(bound_select, *where));
  CollectConjuncts(bound_select, *where, &terms);

  if (source.single_row) {
    analysis.guards.reserve(terms.size());
    for (const BoundExpressionId term : terms) {
      const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, term);
      if (truth.has_value() && *truth == SqlTruthValue::True) {
        continue;
      }
      analysis.guards.push_back(term);
    }
    return analysis;
  }

  std::size_t guard_count = 0;
  std::size_t unknown_count = 0;
  for (const BoundExpressionId term : terms) {
    const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, term);
    if (truth.has_value() && *truth == SqlTruthValue::True) {
      continue;
    }
    if (IsStatementGuard(bound_select, term)) {
      ++guard_count;
    } else {
      ++unknown_count;
    }
  }

  std::optional<std::size_t> selected_term;
  std::optional<std::size_t> lower_term;
  std::optional<std::size_t> upper_term;
  if (source.rowid_eligible) {
    for (std::size_t index = 0; index < terms.size(); ++index) {
      const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, terms[index]);
      if (truth.has_value() || IsStatementGuard(bound_select, terms[index])) {
        continue;
      }
      const std::optional<BoundExpressionId> key =
          RowIdLookupKey(bound_select, source, terms[index]);
      if (key.has_value()) {
        selected_term = index;
        analysis.rowid_key = *key;
        --unknown_count;
        break;
      }
    }
    if (!selected_term.has_value()) {
      const auto is_numeric_affinity = [](TypeAffinity aff) noexcept {
        return aff == TypeAffinity::Integer || aff == TypeAffinity::Numeric;
      };
      for (std::size_t index = 0; index < terms.size(); ++index) {
        const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, terms[index]);
        if (truth.has_value() || IsStatementGuard(bound_select, terms[index])) {
          continue;
        }
        const BoundExpressionId transparent = TransparentPredicateId(bound_select, terms[index]);
        if (!IsValidExpressionId(bound_select, transparent)) {
          continue;
        }
        const auto& payload = bound_select.expression(transparent).payload;
        if (const auto* cmp = std::get_if<BoundComparisonExpression>(&payload); cmp != nullptr) {
          if (!is_numeric_affinity(cmp->affinity)) {
            continue;
          }
          const bool left_rowid = IsRowIdReference(bound_select, source, cmp->left);
          const bool right_rowid = IsRowIdReference(bound_select, source, cmp->right);
          if (left_rowid == right_rowid) {
            continue;
          }
          const BoundExpressionId rhs = left_rowid ? cmp->right : cmp->left;
          if (ExpressionDependsOnSource(bound_select, rhs) ||
              !ExpressionIsDeterministic(bound_select, rhs)) {
            continue;
          }
          SqlComparison op = cmp->comparison;
          if (right_rowid) {
            switch (op) {
              case SqlComparison::Less:
                op = SqlComparison::Greater;
                break;
              case SqlComparison::LessEqual:
                op = SqlComparison::GreaterEqual;
                break;
              case SqlComparison::Greater:
                op = SqlComparison::Less;
                break;
              case SqlComparison::GreaterEqual:
                op = SqlComparison::LessEqual;
                break;
              default:
                continue;
            }
          }
          if ((op == SqlComparison::Greater || op == SqlComparison::GreaterEqual) &&
              !analysis.rowid_lower.has_value()) {
            analysis.rowid_lower = PhysicalRangeBound{
                .key = rhs,
                .predicate = terms[index],
                .conjunct_position = index,
                .origin = PhysicalPredicateOrigin::Where,
                .inclusive = (op == SqlComparison::GreaterEqual),
            };
            lower_term = index;
            --unknown_count;
          } else if ((op == SqlComparison::Less || op == SqlComparison::LessEqual) &&
                     !analysis.rowid_upper.has_value()) {
            analysis.rowid_upper = PhysicalRangeBound{
                .key = rhs,
                .predicate = terms[index],
                .conjunct_position = index,
                .origin = PhysicalPredicateOrigin::Where,
                .inclusive = (op == SqlComparison::LessEqual),
            };
            upper_term = index;
            --unknown_count;
          }
        } else if (const auto* between = std::get_if<BoundBetweenExpression>(&payload);
                   between != nullptr && !between->negated && !analysis.rowid_lower.has_value() &&
                   !analysis.rowid_upper.has_value() &&
                   is_numeric_affinity(between->low_affinity) &&
                   is_numeric_affinity(between->high_affinity) &&
                   IsRowIdReference(bound_select, source, between->operand) &&
                   !ExpressionDependsOnSource(bound_select, between->low) &&
                   !ExpressionDependsOnSource(bound_select, between->high) &&
                   ExpressionIsDeterministic(bound_select, between->low) &&
                   ExpressionIsDeterministic(bound_select, between->high)) {
          analysis.rowid_lower = PhysicalRangeBound{
              .key = between->low,
              .predicate = terms[index],
              .conjunct_position = index,
              .origin = PhysicalPredicateOrigin::Where,
              .inclusive = true,
          };
          analysis.rowid_upper = PhysicalRangeBound{
              .key = between->high,
              .predicate = terms[index],
              .conjunct_position = index,
              .origin = PhysicalPredicateOrigin::Where,
              .inclusive = true,
          };
          lower_term = index;
          upper_term = index;
          --unknown_count;
        }
      }
    }
  }
  const auto is_consumed = [&](std::size_t index) noexcept {
    return (selected_term.has_value() && index == *selected_term) ||
           (lower_term.has_value() && index == *lower_term) ||
           (upper_term.has_value() && index == *upper_term);
  };

  if (guard_count > 0U && unknown_count > 0U) {
    analysis.guards.reserve(guard_count);
    std::size_t residual_write = 0;
    for (std::size_t index = 0; index < terms.size(); ++index) {
      if (const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, terms[index]);
          truth.has_value() && *truth == SqlTruthValue::True) {
        continue;
      }
      if (IsStatementGuard(bound_select, terms[index])) {
        analysis.guards.push_back(terms[index]);
      } else if (!is_consumed(index)) {
        terms[residual_write++] = terms[index];
      }
    }
    terms.erase(terms.begin() + static_cast<std::ptrdiff_t>(residual_write), terms.end());
    analysis.residuals = std::move(terms);
  } else if (guard_count > 0U) {
    std::size_t guard_write = 0;
    for (std::size_t index = 0; index < terms.size(); ++index) {
      if (const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, terms[index]);
          truth.has_value() && *truth == SqlTruthValue::True) {
        continue;
      }
      if (IsStatementGuard(bound_select, terms[index])) {
        terms[guard_write++] = terms[index];
      }
    }
    terms.erase(terms.begin() + static_cast<std::ptrdiff_t>(guard_write), terms.end());
    analysis.guards = std::move(terms);
  } else if (unknown_count > 0U) {
    std::size_t residual_write = 0;
    for (std::size_t index = 0; index < terms.size(); ++index) {
      const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, terms[index]);
      if ((truth.has_value() && *truth == SqlTruthValue::True) || is_consumed(index)) {
        continue;
      }
      terms[residual_write++] = terms[index];
    }
    terms.erase(terms.begin() + static_cast<std::ptrdiff_t>(residual_write), terms.end());
    analysis.residuals = std::move(terms);
  }
  return analysis;
}

}  // namespace modern_sqlite::optimizer_detail

#endif  // MODERN_SQLITE_SRC_OPTIMIZER_PREDICATE_ANALYSIS_INTERNAL_HPP_
