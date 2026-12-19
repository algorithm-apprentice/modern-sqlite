#include "physical_plan_internal.hpp"

namespace modern_sqlite::optimizer_detail {

namespace {

struct DirectSourceIdentity {
  bool rowid = false;
  std::optional<ColumnId> column{};

  constexpr auto operator<=>(const DirectSourceIdentity&) const noexcept = default;
};

struct AggregateMinMaxChoice {
  PhysicalMinMaxPlan plan;
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
};

struct AggregateGroupingChoice {
  std::vector<PhysicalGroupingOrderTerm> order{};
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
  bool at_most_one_row = false;
};

[[nodiscard]] std::optional<DirectSourceIdentity> ResolveDirectSourceIdentity(
    const BoundQueryView& bound_select, const SourceInfo& source, BoundExpressionId id) noexcept {
  id = TransparentRowIdOperandId(bound_select, id);
  if (!IsValidExpressionId(bound_select, id)) {
    return std::nullopt;
  }
  const BoundExpression& expression = bound_select.expression(id);
  const auto identity = BoundSourceLeafIdentityOf(expression, bound_select.source_columns());
  if (!identity.has_value() || identity->source != source.id) {
    return std::nullopt;
  }
  if (!identity->column.has_value()) {
    return DirectSourceIdentity{.rowid = true, .column = std::nullopt};
  }
  const std::optional<ColumnId> catalog_column =
      bound_select.source_columns()[identity->column->value()].catalog_column;
  if (!catalog_column.has_value()) {
    return std::nullopt;
  }
  return DirectSourceIdentity{.rowid = false, .column = catalog_column};
}

[[nodiscard]] bool BoundExpressionsEquivalent(const BoundQueryView& bound_select,
                                              BoundExpressionId left_id,
                                              BoundExpressionId right_id);

[[nodiscard]] bool BoundArgumentListsEquivalent(const BoundQueryView& bound_select,
                                                std::span<const BoundExpressionId> left,
                                                std::span<const BoundExpressionId> right) {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t index = 0; index < left.size(); ++index) {
    if (!BoundExpressionsEquivalent(bound_select, left[index], right[index])) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool LiteralValuesEquivalent(const SqlValue& left, const SqlValue& right) {
  if (left.type() != right.type()) {
    return false;
  }
  switch (left.type()) {
    case SqlValueType::Null:
      return true;
    case SqlValueType::Integer:
      return left.integer_value() == right.integer_value();
    case SqlValueType::Real:
      return left.real_value() == right.real_value();
    case SqlValueType::Text:
      return left.text_value().value_or(Utf8View{}).bytes() ==
             right.text_value().value_or(Utf8View{}).bytes();
    case SqlValueType::Blob:
      return std::ranges::equal(left.blob_value().value_or(ByteView{}),
                                right.blob_value().value_or(ByteView{}));
  }
  return false;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
[[nodiscard]] bool BoundExpressionsEquivalent(const BoundQueryView& bound_select,
                                              BoundExpressionId left_id,
                                              BoundExpressionId right_id) {
  const BoundExpression& left = bound_select.expression(left_id);
  const BoundExpression& right = bound_select.expression(right_id);
  if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&left.payload);
      alias != nullptr) {
    return BoundExpressionsEquivalent(bound_select, alias->target, right_id);
  }
  if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&right.payload);
      alias != nullptr) {
    return BoundExpressionsEquivalent(bound_select, left_id, alias->target);
  }
  if (left.payload.index() != right.payload.index()) {
    return false;
  }
  if (const auto* literal = std::get_if<BoundLiteralTokenExpression>(&left.payload);
      literal != nullptr) {
    return *literal == std::get<BoundLiteralTokenExpression>(right.payload);
  }
  if (const auto* literal = std::get_if<BoundLiteralExpression>(&left.payload);
      literal != nullptr) {
    return LiteralValuesEquivalent(literal->value,
                                   std::get<BoundLiteralExpression>(right.payload).value);
  }
  if (const auto* rowid = std::get_if<BoundRowIdExpression>(&left.payload); rowid != nullptr) {
    return rowid->source == std::get<BoundRowIdExpression>(right.payload).source;
  }
  if (const auto* column = std::get_if<BoundColumnExpression>(&left.payload); column != nullptr) {
    return column->column == std::get<BoundColumnExpression>(right.payload).column;
  }
  if (const auto* parameter = std::get_if<BoundParameterExpression>(&left.payload);
      parameter != nullptr) {
    return parameter->parameter == std::get<BoundParameterExpression>(right.payload).parameter;
  }
  if (const auto* current_time = std::get_if<BoundCurrentTimeExpression>(&left.payload);
      current_time != nullptr) {
    return current_time->kind == std::get<BoundCurrentTimeExpression>(right.payload).kind;
  }
  if (const auto* raise = std::get_if<BoundRaiseExpression>(&left.payload); raise != nullptr) {
    const auto& other = std::get<BoundRaiseExpression>(right.payload);
    if (raise->action != other.action || raise->message.has_value() != other.message.has_value()) {
      return false;
    }
    return !raise->message.has_value() ||
           BoundExpressionsEquivalent(bound_select, *raise->message, *other.message);
  }
  if (const auto* unary = std::get_if<BoundUnaryExpression>(&left.payload); unary != nullptr) {
    const auto& other = std::get<BoundUnaryExpression>(right.payload);
    return unary->operation == other.operation &&
           BoundExpressionsEquivalent(bound_select, unary->operand, other.operand);
  }
  if (const auto* cast = std::get_if<BoundCastExpression>(&left.payload); cast != nullptr) {
    const auto& other = std::get<BoundCastExpression>(right.payload);
    return cast->target == other.target &&
           BoundExpressionsEquivalent(bound_select, cast->operand, other.operand);
  }
  if (const auto* aff = std::get_if<BoundAffinityExpression>(&left.payload); aff != nullptr) {
    const auto& other = std::get<BoundAffinityExpression>(right.payload);
    return aff->affinity == other.affinity && aff->check_strict == other.check_strict &&
           aff->catalog_table == other.catalog_table &&
           aff->catalog_column == other.catalog_column &&
           BoundExpressionsEquivalent(bound_select, aff->operand, other.operand);
  }
  if (const auto* between = std::get_if<BoundBetweenExpression>(&left.payload);
      between != nullptr) {
    const auto& other = std::get<BoundBetweenExpression>(right.payload);
    return between->negated == other.negated && between->low_affinity == other.low_affinity &&
           between->low_collation == other.low_collation &&
           between->high_affinity == other.high_affinity &&
           between->high_collation == other.high_collation &&
           BoundExpressionsEquivalent(bound_select, between->operand, other.operand) &&
           BoundExpressionsEquivalent(bound_select, between->low, other.low) &&
           BoundExpressionsEquivalent(bound_select, between->high, other.high);
  }
  if (const auto* case_expr = std::get_if<BoundCaseExpression>(&left.payload);
      case_expr != nullptr) {
    const auto& other = std::get<BoundCaseExpression>(right.payload);
    if (case_expr->branches.size() != other.branches.size() ||
        case_expr->else_expression.has_value() != other.else_expression.has_value() ||
        !BoundExpressionsEquivalent(bound_select, case_expr->base, other.base)) {
      return false;
    }
    for (std::size_t index = 0; index < case_expr->branches.size(); ++index) {
      const auto& lhs_branch = case_expr->branches[index];
      const auto& rhs_branch = other.branches[index];
      if (lhs_branch.affinity != rhs_branch.affinity ||
          lhs_branch.collation != rhs_branch.collation ||
          !BoundExpressionsEquivalent(bound_select, lhs_branch.when, rhs_branch.when) ||
          !BoundExpressionsEquivalent(bound_select, lhs_branch.then, rhs_branch.then)) {
        return false;
      }
    }
    return !case_expr->else_expression.has_value() ||
           BoundExpressionsEquivalent(bound_select, *case_expr->else_expression,
                                      *other.else_expression);
  }
  if (const auto* binary = std::get_if<BoundBinaryExpression>(&left.payload); binary != nullptr) {
    const auto& other = std::get<BoundBinaryExpression>(right.payload);
    return binary->operation == other.operation &&
           BoundExpressionsEquivalent(bound_select, binary->left, other.left) &&
           BoundExpressionsEquivalent(bound_select, binary->right, other.right);
  }
  if (const auto* comparison = std::get_if<BoundComparisonExpression>(&left.payload);
      comparison != nullptr) {
    const auto& other = std::get<BoundComparisonExpression>(right.payload);
    return comparison->comparison == other.comparison && comparison->collation == other.collation &&
           BoundExpressionsEquivalent(bound_select, comparison->left, other.left) &&
           BoundExpressionsEquivalent(bound_select, comparison->right, other.right);
  }
  if (const auto* truth = std::get_if<BoundTruthTestExpression>(&left.payload); truth != nullptr) {
    const auto& other = std::get<BoundTruthTestExpression>(right.payload);
    return truth->expected == other.expected && truth->negated == other.negated &&
           BoundExpressionsEquivalent(bound_select, truth->operand, other.operand);
  }
  if (const auto* call = std::get_if<BoundScalarCallExpression>(&left.payload); call != nullptr) {
    const auto& other = std::get<BoundScalarCallExpression>(right.payload);
    return call->function == other.function && call->collation == other.collation &&
           BoundArgumentListsEquivalent(bound_select, call->arguments, other.arguments);
  }
  if (const auto* call = std::get_if<BoundAggregateCallExpression>(&left.payload);
      call != nullptr) {
    return call->invocation == std::get<BoundAggregateCallExpression>(right.payload).invocation;
  }
  if (const auto* coalesce = std::get_if<BoundCoalesceExpression>(&left.payload);
      coalesce != nullptr) {
    return BoundArgumentListsEquivalent(bound_select, coalesce->arguments,
                                        std::get<BoundCoalesceExpression>(right.payload).arguments);
  }
  if (const auto* conditional = std::get_if<BoundConditionalExpression>(&left.payload);
      conditional != nullptr) {
    return BoundArgumentListsEquivalent(
        bound_select, conditional->arguments,
        std::get<BoundConditionalExpression>(right.payload).arguments);
  }
  if (const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&left.payload);
      likelihood != nullptr) {
    const auto& other = std::get<BoundLikelihoodExpression>(right.payload);
    return likelihood->probability == other.probability &&
           BoundExpressionsEquivalent(bound_select, likelihood->operand, other.operand);
  }
  if (const auto* subquery = std::get_if<BoundSubqueryExpression>(&left.payload);
      subquery != nullptr) {
    return subquery->query == std::get<BoundSubqueryExpression>(right.payload).query;
  }
  if (const auto* membership = std::get_if<BoundInExpression>(&left.payload);
      membership != nullptr) {
    const auto& other = std::get<BoundInExpression>(right.payload);
    return membership->negated == other.negated && membership->affinity == other.affinity &&
           membership->collation == other.collation &&
           membership->rhs_is_constant == other.rhs_is_constant &&
           membership->query == other.query &&
           BoundExpressionsEquivalent(bound_select, membership->operand, other.operand) &&
           BoundArgumentListsEquivalent(bound_select, membership->values, other.values);
  }
  const auto& collate = std::get<BoundCollateExpression>(left.payload);
  const auto& other = std::get<BoundCollateExpression>(right.payload);
  return collate.collation == other.collation &&
         BoundExpressionsEquivalent(bound_select, collate.operand, other.operand);
}
// NOLINTEND(bugprone-easily-swappable-parameters)

[[nodiscard]] bool UsesDefaultNullPlacement(const BoundOrderingTerm& term) noexcept {
  return term.null_placement == (term.order == SortOrder::Descending ? BoundNullPlacement::Last
                                                                     : BoundNullPlacement::First);
}

[[nodiscard]] bool OrderMatchesGrouping(const BoundQueryView& bound_select,
                                        const BoundAggregateProgram& aggregate,
                                        std::size_t core_index,
                                        std::span<const BoundOrderingTerm> terms,
                                        bool merge_collation) {
  if (terms.size() != aggregate.group_by.size()) {
    return false;
  }
  const SourceInfo source = ResolveCoreSource(bound_select, core_index);
  const auto without_alias = [&](BoundExpressionId expression) {
    while (const auto* alias = std::get_if<BoundAliasReferenceExpression>(
               &bound_select.expression(expression).payload)) {
      expression = alias->target;
    }
    return expression;
  };
  for (std::size_t term = 0; term < aggregate.group_by.size(); ++term) {
    const BoundOrderingTerm& ordering = terms[term];
    const BoundGroupingTerm& grouping = aggregate.group_by[term];
    bool equivalent = false;
    if (merge_collation) {
      // Native merge keys acquire COLLATE before each arm's alias resolution.
      BoundExpressionId grouped_value = grouping.expression;
      const auto* grouped_collation =
          std::get_if<BoundCollateExpression>(&bound_select.expression(grouped_value).payload);
      if (grouping.ordinal_reference && grouped_collation != nullptr) {
        BoundExpressionId target = grouped_collation->operand;
        while (const auto* nested =
                   std::get_if<BoundCollateExpression>(&bound_select.expression(target).payload)) {
          target = nested->operand;
        }
        const auto* reference =
            std::get_if<BoundAliasReferenceExpression>(&bound_select.expression(target).payload);
        if (reference == nullptr) {
          return false;
        }
        grouped_value = reference->target;
      } else {
        grouped_value = without_alias(grouped_value);
        grouped_collation =
            std::get_if<BoundCollateExpression>(&bound_select.expression(grouped_value).payload);
        if (grouped_collation == nullptr) {
          return false;
        }
        const bool resolves_result =
            !grouping.ordinal_reference &&
            std::ranges::any_of(BoundCoreResultColumns(bound_select.query_cores()[core_index]),
                                [&](const BoundResultColumn& result) {
                                  return BoundExpressionsEquivalent(bound_select, grouped_value,
                                                                    result.expression);
                                });
        if (!resolves_result) {
          grouped_value = grouped_collation->operand;
        }
      }
      equivalent = grouped_collation->collation == ordering.collation &&
                   BoundExpressionsEquivalent(bound_select, ordering.expression, grouped_value);
    } else {
      const std::optional<DirectSourceIdentity> ordering_identity =
          ResolveDirectSourceIdentity(bound_select, source, ordering.expression);
      const std::optional<DirectSourceIdentity> grouping_identity =
          ResolveDirectSourceIdentity(bound_select, source, grouping.expression);
      equivalent =
          ordering_identity.has_value() && grouping_identity.has_value()
              ? *ordering_identity == *grouping_identity
              : BoundExpressionsEquivalent(bound_select, ordering.expression, grouping.expression);
    }
    if (ordering.collation != grouping.collation || !UsesDefaultNullPlacement(ordering) ||
        !equivalent) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool GroupTermFixedByCandidate(const BoundQueryView& bound_select,
                                             const SourceInfo& source,
                                             const BoundGroupingTerm& group_term,
                                             const ReadAccessPayload* candidate_payload);

void ConfigureSortedGrouping(const BoundAggregateProgram& aggregate, AggregateCorePlan& plan) {
  plan.strategy = PhysicalAggregateStrategy::SortedGroup;
  plan.grouping_order.clear();
  plan.grouping_order.reserve(aggregate.group_by.size());
  for (std::size_t term = 0; term < aggregate.group_by.size(); ++term) {
    plan.grouping_order.push_back(PhysicalGroupingOrderTerm{
        .group_term_index = static_cast<std::uint32_t>(term),
        .order = SortOrder::Ascending,
        .null_placement = BoundNullPlacement::First,
    });
  }
}

void ConfigureAggregateOrder(const BoundQueryView& bound_select,
                             const BoundAggregateProgram& aggregate, std::size_t core_index,
                             std::optional<CoreOrderRequest> request, AggregateCorePlan* plan) {
  const auto terms = request.has_value() ? request->terms : bound_select.order_by();
  if ((!request.has_value() &&
       (bound_select.query_cores().size() != 1U || !bound_select.compound_operators().empty())) ||
      terms.empty()) {
    return;
  }
  if (plan->strategy == PhysicalAggregateStrategy::Global ||
      plan->strategy == PhysicalAggregateStrategy::IndexedMinMax) {
    plan->order_satisfied = true;
    return;
  }
  if (!OrderMatchesGrouping(bound_select, aggregate, core_index, terms, request.has_value())) {
    return;
  }
  if (plan->at_most_one_row) {
    plan->order_satisfied = true;
    return;
  }
  if (plan->strategy == PhysicalAggregateStrategy::SortedGroup) {
    plan->grouping_order.clear();
    plan->grouping_order.reserve(aggregate.group_by.size());
    for (std::size_t term = 0; term < aggregate.group_by.size(); ++term) {
      const BoundOrderingTerm& ordering = terms[term];
      plan->grouping_order.push_back(PhysicalGroupingOrderTerm{
          .group_term_index = static_cast<std::uint32_t>(term),
          .order = ordering.order,
          .null_placement = ordering.null_placement,
      });
    }
    plan->order_satisfied = true;
    return;
  }
  if (plan->strategy != PhysicalAggregateStrategy::OrderedGroup ||
      !plan->selected_access.has_value()) {
    return;
  }

  const ReadAccessPayload* const selected_payload =
      plan->access_candidates.payload_ptr(*plan->selected_access);
  std::vector<std::size_t> varying_terms;
  varying_terms.reserve(aggregate.group_by.size());
  for (std::size_t term = 0; term < aggregate.group_by.size(); ++term) {
    if (!GroupTermFixedByCandidate(bound_select, plan->source, aggregate.group_by[term],
                                   selected_payload)) {
      varying_terms.push_back(term);
    }
  }
  if (plan->grouping_order.size() != varying_terms.size()) {
    return;
  }
  bool forward = true;
  bool reverse = true;
  for (std::size_t order_index = 0; order_index < plan->grouping_order.size(); ++order_index) {
    const PhysicalGroupingOrderTerm& delivered = plan->grouping_order[order_index];
    const std::size_t group_term = varying_terms[order_index];
    const BoundOrderingTerm& requested = terms[group_term];
    if (delivered.group_term_index != group_term) {
      forward = false;
      reverse = false;
      break;
    }
    forward = forward && delivered.order == requested.order &&
              delivered.null_placement == requested.null_placement;
    const SortOrder reverse_order =
        delivered.order == SortOrder::Descending ? SortOrder::Ascending : SortOrder::Descending;
    const BoundNullPlacement reverse_nulls = reverse_order == SortOrder::Descending
                                                 ? BoundNullPlacement::Last
                                                 : BoundNullPlacement::First;
    reverse =
        reverse && reverse_order == requested.order && reverse_nulls == requested.null_placement;
  }
  if (forward) {
    plan->order_satisfied = true;
  } else if (reverse) {
    plan->direction = PhysicalScanDirection::Reverse;
    for (PhysicalGroupingOrderTerm& term : plan->grouping_order) {
      term.order =
          term.order == SortOrder::Descending ? SortOrder::Ascending : SortOrder::Descending;
      term.null_placement = term.order == SortOrder::Descending ? BoundNullPlacement::Last
                                                                : BoundNullPlacement::First;
    }
    plan->order_satisfied = true;
  }
}

[[nodiscard]] bool CandidateHasExactOneRow(const BoundQueryView& bound_select,
                                           const ReadAccessPayload* candidate_payload) noexcept {
  if (candidate_payload == nullptr) {
    return false;
  }
  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(candidate_payload); rowid != nullptr) {
    return !rowid->in_source.has_value();
  }
  const auto* index = std::get_if<IndexCandidatePlan>(candidate_payload);
  if (index == nullptr || (!index->node.range.has_value() && index->node.equalities.empty()) ||
      IndexHasInSource(index->node)) {
    return false;
  }
  const CatalogIndex& catalog_index = bound_select.catalog()->index(index->node.index);
  if (!catalog_index.unique || index->node.equalities.size() != catalog_index.key_term_count) {
    return false;
  }
  return catalog_index.unique_not_null ||
         std::ranges::all_of(index->node.equalities, [](const PhysicalIndexEquality& equality) {
           return equality.reject_null;
         });
}

[[nodiscard]] bool GroupTermFixedByCandidate(const BoundQueryView& bound_select,
                                             const SourceInfo& source,
                                             const BoundGroupingTerm& group_term,
                                             const ReadAccessPayload* candidate_payload) {
  if (!ExpressionDependsOnSource(bound_select, group_term.expression)) {
    return ExpressionIsDeterministic(bound_select, group_term.expression);
  }
  const std::optional<DirectSourceIdentity> identity =
      ResolveDirectSourceIdentity(bound_select, source, group_term.expression);
  const auto* index =
      candidate_payload != nullptr ? std::get_if<IndexCandidatePlan>(candidate_payload) : nullptr;
  const std::string& grouping_collation =
      bound_select.collations()[group_term.collation.value()].name;
  if (!identity.has_value()) {
    if (index == nullptr || !source.table.has_value()) {
      return false;
    }
    const CatalogIndex& catalog_index = bound_select.catalog()->index(index->node.index);
    for (std::size_t i = 0U; i < index->node.equalities.size() && i < catalog_index.terms.size();
         ++i) {
      const PhysicalIndexEquality& equality = index->node.equalities[i];
      if (!equality.is_expression || equality.in_source.has_value() ||
          !CatalogNamesEqual(equality.collation_name, grouping_collation)) {
        continue;
      }
      const auto* schema_expr = std::get_if<SchemaExpression>(&catalog_index.terms[i].target);
      if (schema_expr != nullptr &&
          BoundExpressionMatchesIndexExpression(bound_select, source.id, *source.table,
                                                *schema_expr, group_term.expression)) {
        return true;
      }
    }
    return false;
  }
  if (identity->rowid && candidate_payload != nullptr) {
    if (const auto* rowid = std::get_if<RowIdCandidatePlan>(candidate_payload); rowid != nullptr) {
      return !rowid->in_source.has_value();
    }
  }
  if (index == nullptr || !identity->column.has_value()) {
    return false;
  }
  return std::ranges::any_of(index->node.equalities, [&](const PhysicalIndexEquality& equality) {
    return !equality.is_expression && !equality.in_source.has_value() &&
           equality.column == *identity->column &&
           CatalogNamesEqual(equality.collation_name, grouping_collation);
  });
}

[[nodiscard]] std::optional<AggregateGroupingChoice> AnalyzeGroupingCandidate(
    const BoundQueryView& bound_select, const SourceInfo& source,
    const BoundAggregateProgram& aggregate, const WhereLoopHeader& header,
    const ReadAccessPayload* candidate_payload) {
  SmallBitset fixed{aggregate.group_by.size()};
  bool all_fixed = true;
  for (std::size_t term = 0; term < aggregate.group_by.size(); ++term) {
    const bool is_fixed = GroupTermFixedByCandidate(bound_select, source, aggregate.group_by[term],
                                                    candidate_payload);
    fixed.Set(term, is_fixed);
    all_fixed = all_fixed && is_fixed;
  }
  if (all_fixed || CandidateHasExactOneRow(bound_select, candidate_payload)) {
    return AggregateGroupingChoice{
        .order = {},
        .direction = PhysicalScanDirection::Forward,
        .at_most_one_row = true,
    };
  }

  constexpr std::size_t kInlineGroupTerms = 16U;
  std::array<std::size_t, kInlineGroupTerms> inline_remaining{};
  std::size_t inline_remaining_count = 0U;
  std::vector<std::size_t> overflow_remaining;
  std::span<const std::size_t> remaining;
  if (aggregate.group_by.size() <= kInlineGroupTerms) {
    for (std::size_t term = 0; term < fixed.size(); ++term) {
      if (!fixed.Test(term)) {
        inline_remaining[inline_remaining_count++] = term;
      }
    }
    remaining = std::span<const std::size_t>{inline_remaining.data(), inline_remaining_count};
  } else {
    overflow_remaining.reserve(fixed.CountFalse());
    for (std::size_t term = 0; term < fixed.size(); ++term) {
      if (!fixed.Test(term)) {
        overflow_remaining.push_back(term);
      }
    }
    remaining = overflow_remaining;
  }

  if (header.kind == PhysicalAccessKind::TableScan ||
      header.kind == PhysicalAccessKind::RowIdRange) {
    if (remaining.size() != 1U) {
      return std::nullopt;
    }
    const std::optional<DirectSourceIdentity> identity = ResolveDirectSourceIdentity(
        bound_select, source, aggregate.group_by[remaining.front()].expression);
    if (!identity.has_value() || !identity->rowid || !source.rowid_eligible) {
      return std::nullopt;
    }
    return AggregateGroupingChoice{
        .order =
            {
                PhysicalGroupingOrderTerm{
                    .group_term_index = static_cast<std::uint32_t>(remaining.front()),
                    .order = SortOrder::Ascending,
                    .null_placement = BoundNullPlacement::First,
                },
            },
        .direction = PhysicalScanDirection::Forward,
        .at_most_one_row = false,
    };
  }

  const auto* index_plan =
      candidate_payload != nullptr ? std::get_if<IndexCandidatePlan>(candidate_payload) : nullptr;
  if (index_plan == nullptr) {
    return std::nullopt;
  }
  const CatalogIndex& index = bound_select.catalog()->index(index_plan->node.index);
  if (index.statistics.unordered || index_plan->node.like_blob_fallback ||
      IndexHasInSource(index_plan->node)) {
    return std::nullopt;
  }
  const std::size_t prefix = index_plan->node.equalities.size();
  if (remaining.size() > index.key_term_count - std::min(prefix, index.key_term_count)) {
    return std::nullopt;
  }

  SmallBitset matched{aggregate.group_by.size()};
  std::array<PhysicalGroupingOrderTerm, kInlineGroupTerms> inline_order{};
  std::vector<PhysicalGroupingOrderTerm> overflow_order;
  const bool use_inline_order = remaining.size() <= kInlineGroupTerms;
  if (!use_inline_order) {
    overflow_order.reserve(remaining.size());
  }
  for (std::size_t offset = 0; offset < remaining.size(); ++offset) {
    const std::size_t index_term = prefix + offset;
    if (index_term >= index.key_term_count) {
      return std::nullopt;
    }
    const CatalogIndexTerm& catalog_term = index.terms[index_term];
    const auto* column = std::get_if<ColumnId>(&catalog_term.target);
    const auto* schema_expr = std::get_if<SchemaExpression>(&catalog_term.target);
    if (column == nullptr && schema_expr == nullptr) {
      return std::nullopt;
    }
    std::optional<std::size_t> selected_group;
    for (const std::size_t group_term : remaining) {
      if (matched.Test(group_term)) {
        continue;
      }
      const BoundGroupingTerm& grouping = aggregate.group_by[group_term];
      if (!CatalogNamesEqual(bound_select.collations()[grouping.collation.value()].name,
                             catalog_term.collation_name)) {
        continue;
      }
      if (column != nullptr) {
        const std::optional<DirectSourceIdentity> identity =
            ResolveDirectSourceIdentity(bound_select, source, grouping.expression);
        if (identity.has_value() && identity->column == *column) {
          selected_group = group_term;
          break;
        }
      } else if (source.table.has_value() &&
                 BoundExpressionMatchesIndexExpression(bound_select, source.id, *source.table,
                                                       *schema_expr, grouping.expression)) {
        selected_group = group_term;
        break;
      }
    }
    if (!selected_group.has_value()) {
      return std::nullopt;
    }
    matched.Set(*selected_group);
    const bool descending = catalog_term.order == SortOrder::Descending;
    const PhysicalGroupingOrderTerm term_desc{
        .group_term_index = static_cast<std::uint32_t>(*selected_group),
        .order = descending ? SortOrder::Descending : SortOrder::Ascending,
        .null_placement = descending ? BoundNullPlacement::Last : BoundNullPlacement::First,
    };
    if (use_inline_order) {
      inline_order[offset] = term_desc;
    } else {
      overflow_order.push_back(term_desc);
    }
  }
  std::vector<PhysicalGroupingOrderTerm> order;
  if (use_inline_order) {
    order.assign(inline_order.begin(),
                 inline_order.begin() + static_cast<std::ptrdiff_t>(remaining.size()));
  } else {
    order = std::move(overflow_order);
  }
  return AggregateGroupingChoice{
      .order = std::move(order),
      .direction = PhysicalScanDirection::Forward,
      .at_most_one_row = false,
  };
}

[[nodiscard]] std::optional<AggregateMinMaxChoice> AnalyzeMinMaxCandidate(
    const BoundQueryView& bound_select, const SourceInfo& source,
    const BoundAggregateProgram& aggregate, const WhereLoopHeader& header,
    const ReadAccessPayload* candidate_payload) {
  if (aggregate.having.has_value() || aggregate.invocations.size() != 1U) {
    return std::nullopt;
  }
  const BoundAggregateInvocationId invocation_id = aggregate.invocations.front();
  const BoundAggregateInvocation& invocation =
      bound_select.aggregate_invocations()[invocation_id.value()];
  const BoundAggregateFunction& function =
      bound_select.aggregate_functions()[invocation.function.value()];
  if (function.extremum == BoundAggregateExtremumKind::None || invocation.arguments.size() != 1U ||
      invocation.distinct || !invocation.order_by.empty() || invocation.filter.has_value()) {
    return std::nullopt;
  }
  const BoundExpressionId argument_expr = invocation.arguments.front();
  const std::optional<DirectSourceIdentity> identity =
      ResolveDirectSourceIdentity(bound_select, source, argument_expr);
  const bool minimum = function.extremum == BoundAggregateExtremumKind::Minimum;
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
  bool fixed = false;
  std::optional<std::uint32_t> fixed_equality_index;
  bool is_expression_arg = false;

  if (identity.has_value()) {
    if (const auto* rowid = candidate_payload != nullptr
                                ? std::get_if<RowIdCandidatePlan>(candidate_payload)
                                : nullptr;
        rowid != nullptr && !rowid->in_source.has_value() && identity->rowid) {
      fixed = true;
    } else if (identity->rowid &&
               (header.kind == PhysicalAccessKind::RowIdRange ||
                (header.kind == PhysicalAccessKind::TableScan && source.rowid_eligible))) {
      direction = minimum ? PhysicalScanDirection::Forward : PhysicalScanDirection::Reverse;
    } else {
      const auto* index_plan = candidate_payload != nullptr
                                   ? std::get_if<IndexCandidatePlan>(candidate_payload)
                                   : nullptr;
      if (index_plan == nullptr || !identity->column.has_value() ||
          index_plan->node.like_blob_fallback || IndexHasInSource(index_plan->node)) {
        return std::nullopt;
      }
      const CatalogIndex& index = bound_select.catalog()->index(index_plan->node.index);
      const std::string& invocation_collation =
          bound_select.collations()[invocation.collation.value()].name;
      for (std::size_t eq_idx = 0U; eq_idx < index_plan->node.equalities.size(); ++eq_idx) {
        const PhysicalIndexEquality& equality = index_plan->node.equalities[eq_idx];
        if (!equality.is_expression && equality.column == *identity->column &&
            CatalogNamesEqual(equality.collation_name, invocation_collation)) {
          fixed = true;
          fixed_equality_index = static_cast<std::uint32_t>(eq_idx);
          break;
        }
      }
      if (!fixed) {
        const std::size_t term_index = index_plan->node.equalities.size();
        if (term_index >= index.key_term_count || index.statistics.unordered) {
          return std::nullopt;
        }
        const CatalogIndexTerm& term = index.terms[term_index];
        const auto* column = std::get_if<ColumnId>(&term.target);
        if (column == nullptr || *column != *identity->column ||
            !CatalogNamesEqual(term.collation_name, invocation_collation)) {
          return std::nullopt;
        }
        const bool physical_descending = term.order == SortOrder::Descending;
        const bool desired_descending = !minimum;
        direction = physical_descending != desired_descending ? PhysicalScanDirection::Reverse
                                                              : PhysicalScanDirection::Forward;
      }
    }
  } else {
    const auto* index_plan =
        candidate_payload != nullptr ? std::get_if<IndexCandidatePlan>(candidate_payload) : nullptr;
    if (index_plan == nullptr || !source.table.has_value() || index_plan->node.like_blob_fallback ||
        IndexHasInSource(index_plan->node)) {
      return std::nullopt;
    }
    const CatalogIndex& index = bound_select.catalog()->index(index_plan->node.index);
    const std::string& invocation_collation =
        bound_select.collations()[invocation.collation.value()].name;
    for (std::size_t eq_idx = 0U;
         eq_idx < index_plan->node.equalities.size() && eq_idx < index.terms.size(); ++eq_idx) {
      const PhysicalIndexEquality& equality = index_plan->node.equalities[eq_idx];
      if (!equality.is_expression ||
          !CatalogNamesEqual(equality.collation_name, invocation_collation)) {
        continue;
      }
      const auto* schema_expr = std::get_if<SchemaExpression>(&index.terms[eq_idx].target);
      if (schema_expr != nullptr &&
          BoundExpressionMatchesIndexExpression(bound_select, source.id, *source.table,
                                                *schema_expr, argument_expr)) {
        fixed = true;
        fixed_equality_index = static_cast<std::uint32_t>(eq_idx);
        is_expression_arg = true;
        break;
      }
    }
    if (!fixed) {
      const std::size_t term_index = index_plan->node.equalities.size();
      if (term_index >= index.key_term_count || index.statistics.unordered) {
        return std::nullopt;
      }
      const CatalogIndexTerm& term = index.terms[term_index];
      const auto* schema_expr = std::get_if<SchemaExpression>(&term.target);
      if (schema_expr == nullptr || !CatalogNamesEqual(term.collation_name, invocation_collation) ||
          !BoundExpressionMatchesIndexExpression(bound_select, source.id, *source.table,
                                                 *schema_expr, argument_expr)) {
        return std::nullopt;
      }
      const bool physical_descending = term.order == SortOrder::Descending;
      const bool desired_descending = !minimum;
      direction = physical_descending != desired_descending ? PhysicalScanDirection::Reverse
                                                            : PhysicalScanDirection::Forward;
      is_expression_arg = true;
    }
  }

  PhysicalMinMaxNullStrategy null_strategy = PhysicalMinMaxNullStrategy::None;
  if (is_expression_arg) {
    null_strategy = PhysicalMinMaxNullStrategy::NonNullFirstWithSingleNullFallback;
  } else if (identity.has_value() && !identity->rowid && identity->column.has_value() &&
             source.table.has_value()) {
    const CatalogColumn& column =
        bound_select.catalog()->table(*source.table).columns[identity->column->value];
    if (!column.effective_not_null_conflict.has_value()) {
      null_strategy = PhysicalMinMaxNullStrategy::NonNullFirstWithSingleNullFallback;
    }
  }
  return AggregateMinMaxChoice{
      .plan =
          PhysicalMinMaxPlan{
              .invocation = invocation_id,
              .null_strategy = null_strategy,
              .argument_fixed_by_equality = fixed,
              .fixed_equality_index = fixed_equality_index,
          },
      .direction = direction,
  };
}

[[nodiscard]] PhysicalAccessKind AccessKindOf(const PhysicalNode& node) noexcept {
  switch (PhysicalNodeKindOf(node)) {
    case PhysicalNodeKind::SingleRow:
      return PhysicalAccessKind::SingleRow;
    case PhysicalNodeKind::Empty:
      return PhysicalAccessKind::Empty;
    case PhysicalNodeKind::TableScan:
      return PhysicalAccessKind::TableScan;
    case PhysicalNodeKind::RowIdLookup:
      return PhysicalAccessKind::RowIdLookup;
    case PhysicalNodeKind::RowIdRange:
      return PhysicalAccessKind::RowIdRange;
    case PhysicalNodeKind::IndexScan:
      return PhysicalAccessKind::IndexScan;
    case PhysicalNodeKind::AutomaticIndex:
      return PhysicalAccessKind::AutomaticIndex;
    case PhysicalNodeKind::Guard:
    case PhysicalNodeKind::Filter:
    case PhysicalNodeKind::Limit:
    case PhysicalNodeKind::Projection:
    case PhysicalNodeKind::Sort:
    case PhysicalNodeKind::Output:
    case PhysicalNodeKind::Values:
    case PhysicalNodeKind::Distinct:
    case PhysicalNodeKind::Compound:
    case PhysicalNodeKind::AdvancedOrder:
    case PhysicalNodeKind::Aggregate:
    case PhysicalNodeKind::Having:
    case PhysicalNodeKind::NestedLoopJoin:
    case PhysicalNodeKind::Recursive:
    case PhysicalNodeKind::Window:
      break;
  }
  return PhysicalAccessKind::Empty;
}

[[nodiscard]] OptimizerExpected<void> ValidateAdvancedPhysicalPlan(
    OptimizerErrorSlot& error_slot, const LogicalQueryView& logical_plan,
    std::span<const PhysicalNode> nodes, PhysicalNodeId root,
    std::span<const AccessPathCandidate> candidates, std::size_t selected_candidate_index,
    std::span<const PhysicalCoreAccessPlan> core_accesses,
    std::span<const std::optional<AggregateCorePlan>> aggregate_plans,
    std::span<const std::optional<NonjoinedCoreAccessAnalysis>> nonjoined_plans,
    std::span<const std::optional<JoinedCoreAccessAnalysis>> joined_plans,
    std::span<const PhysicalCoreOrderPlan> core_orders) {
  const auto cores = logical_plan.bound_select().query_cores();
  const std::size_t core_count = cores.size();
  if (nodes.size() != logical_plan.nodes().size() || root.value() != logical_plan.root().value() ||
      (!aggregate_plans.empty() && aggregate_plans.size() != core_count) ||
      (!nonjoined_plans.empty() && nonjoined_plans.size() != core_count) ||
      (!joined_plans.empty() && joined_plans.size() != core_count)) {
    return std::unexpected{
        RecordInvariantFailure(error_slot, "advanced physical plan arena is invalid")};
  }
  const auto has_agg = [&](std::size_t idx) noexcept {
    return idx < aggregate_plans.size() && aggregate_plans[idx].has_value();
  };
  const auto has_nonjoined = [&](std::size_t idx) noexcept {
    return idx < nonjoined_plans.size() && nonjoined_plans[idx].has_value();
  };
  auto native = NativeCompoundPlan::Build(error_slot, logical_plan);
  if (!native.has_value()) {
    return std::unexpected(native.error());
  }
  if (native->has_value()) {
    if (auto qualified = QualifyNativeCoreOrders(error_slot, **native, logical_plan.bound_select(),
                                                 aggregate_plans, nonjoined_plans, joined_plans);
        !qualified.has_value()) {
      return qualified;
    }
    if (!std::ranges::equal(core_orders, (**native).core_orders)) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "native core order publication is invalid"));
    }
  }
  std::vector<PhysicalCoreAccessPlan> expected_core_accesses;
  for (std::size_t core = 0; core < core_count; ++core) {
    if (has_nonjoined(core)) {
      expected_core_accesses.push_back(PublishCoreAccessPlan(AssumePresent(nonjoined_plans[core])));
    } else if (has_agg(core) && !AssumePresent(aggregate_plans[core]).joined) {
      const AggregateCorePlan& aggregate = AssumePresent(aggregate_plans[core]);
      PhysicalCoreAccessPlan published{
          .core_index = core,
          .candidates = {},
          .selected_candidate = aggregate.selected_access.value_or(0U),
          .search_limited = aggregate.search_limited,
      };
      published.candidates.reserve(aggregate.access_candidates.size());
      for (const WhereLoopHeader& candidate : aggregate.access_candidates.headers) {
        published.candidates.push_back(candidate.Published());
      }
      expected_core_accesses.push_back(std::move(published));
    } else if (!joined_plans.empty() && joined_plans[core].has_value()) {
      expected_core_accesses.push_back(PublishJoinedCoreAccessPlan(
          AssumePresent(joined_plans[core]), logical_plan.bound_select()));
    }
  }
  if (!std::ranges::equal(core_accesses, expected_core_accesses)) {
    return std::unexpected{
        RecordInvariantFailure(error_slot, "advanced core access publication is invalid")};
  }
  const std::span<const AccessPathCandidate> expected_root_candidates =
      !expected_core_accesses.empty() && expected_core_accesses.front().core_index == 0U
          ? std::span<const AccessPathCandidate>{expected_core_accesses.front().candidates}
          : std::span<const AccessPathCandidate>{};
  const std::size_t expected_selected =
      expected_root_candidates.empty() ? 0U : expected_core_accesses.front().selected_candidate;
  if (!std::ranges::equal(candidates, expected_root_candidates) ||
      selected_candidate_index != expected_selected) {
    return std::unexpected{RecordInvariantFailure(
        error_slot, "advanced compatibility access view does not match its root core")};
  }

  const LogicalAdvancedOrderNode* advanced_order = nullptr;
  for (const LogicalNode& node : logical_plan.nodes()) {
    if (const auto* order = std::get_if<LogicalAdvancedOrderNode>(&node.payload);
        order != nullptr) {
      advanced_order = order;
      break;
    }
  }
  const std::optional<std::size_t> ordered_union_limit_one_core =
      advanced_order != nullptr ? OrderedUnionLimitOneCoreStart(logical_plan.bound_select(),
                                                                advanced_order->set_then_order)
                                : std::nullopt;
  const bool ordered_union_all_runtime_limit =
      advanced_order != nullptr &&
      UsesOrderedUnionAllRuntimeLimit(logical_plan.bound_select(), advanced_order->set_then_order);

  std::size_t compound_index = 0;
  for (std::size_t index = 0; index < nodes.size(); ++index) {
    const LogicalNodePayload& logical = logical_plan.nodes()[index].payload;
    const PhysicalNodePayload& physical = nodes[index].payload;
    const bool valid = std::visit(
        [&](const auto& node) {
          using Node = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<Node, LogicalSingleRowNode>) {
            if (has_nonjoined(node.core_index)) {
              return MatchesNonjoinedAccess(
                  nodes[index],
                  BuildNonjoinedAccessLeaf(AssumePresent(nonjoined_plans[node.core_index])));
            }
            const auto* value = std::get_if<PhysicalSingleRowNode>(&physical);
            return value != nullptr && value->core_index == node.core_index;
          } else if constexpr (std::is_same_v<Node, LogicalScanNode>) {
            if (has_agg(node.core_index) && !aggregate_plans[node.core_index]->joined) {
              const AggregateCorePlan& aggregate = AssumePresent(aggregate_plans[node.core_index]);
              if (aggregate.selected_access.has_value()) {
                const ReadAccessPayload* const selected_payload =
                    aggregate.access_candidates.payload_ptr(*aggregate.selected_access);
                if (selected_payload != nullptr) {
                  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(selected_payload);
                      rowid != nullptr) {
                    const auto* value = std::get_if<PhysicalRowIdLookupNode>(&physical);
                    return value != nullptr && value->source == aggregate.source.id &&
                           value->source_kind == aggregate.source.source_kind &&
                           value->table == aggregate.source.table &&
                           value->root_page == aggregate.source.root_page &&
                           value->key == rowid->key &&
                           value->constraint ==
                               std::optional{PhysicalAccessPredicate{
                                   .predicate = rowid->constraint.predicate,
                                   .conjunct_position = rowid->constraint.conjunct_position,
                                   .origin = rowid->constraint.origin,
                               }} &&
                           value->in_source == rowid->in_source &&
                           value->direction == aggregate.direction;
                  }
                  if (const auto* range = std::get_if<RowIdRangeCandidatePlan>(selected_payload);
                      range != nullptr) {
                    PhysicalRowIdRangeNode expected_range = range->node;
                    expected_range.core_index = node.core_index;
                    expected_range.direction = aggregate.direction;
                    const auto* value = std::get_if<PhysicalRowIdRangeNode>(&physical);
                    return value != nullptr && *value == expected_range;
                  }
                  if (const auto* index_plan = std::get_if<IndexCandidatePlan>(selected_payload);
                      index_plan != nullptr) {
                    const auto* value = std::get_if<PhysicalIndexScanNode>(&physical);
                    return value != nullptr &&
                           MatchesIndexScan(*value, index_plan->node, node.core_index,
                                            aggregate.direction, index_plan->node.equalities,
                                            index_plan->node.covering_expressions_span());
                  }
                }
              }
              const auto* value = std::get_if<PhysicalTableScanNode>(&physical);
              return value != nullptr && value->core_index == node.core_index &&
                     value->source == aggregate.source.id &&
                     value->source_kind == aggregate.source.source_kind &&
                     value->table == aggregate.source.table &&
                     value->subquery == aggregate.source.subquery &&
                     value->root_page == aggregate.source.root_page &&
                     value->direction == aggregate.direction;
            }
            if (has_nonjoined(node.core_index)) {
              return MatchesNonjoinedAccess(
                  nodes[index],
                  BuildNonjoinedAccessLeaf(AssumePresent(nonjoined_plans[node.core_index])));
            }
            if (joined_plans.empty() || !joined_plans[node.core_index].has_value()) {
              return false;
            }
            OptimizerErrorSlot probe_slot{};
            const auto expected = BuildJoinedAccessLeaf(probe_slot, *joined_plans[node.core_index],
                                                        logical_plan.bound_select(), node.source);
            return expected.has_value() && MatchesJoinedAccess(nodes[index], *expected);
          } else if constexpr (std::is_same_v<Node, LogicalJoinNode>) {
            const auto* value = std::get_if<PhysicalNestedLoopJoinNode>(&physical);
            const auto* right =
                std::get_if<LogicalScanNode>(&logical_plan.node(node.right).payload);
            if (right == nullptr || joined_plans.empty() ||
                !joined_plans[node.core_index].has_value()) {
              return false;
            }
            const auto placements =
                PublishJoinedPredicates(*joined_plans[node.core_index], right->source);
            const auto& core = std::get<BoundSelectCore>(cores[node.core_index]);
            const auto position = SourcePosition(core.table_sources, right->source);
            return value != nullptr && value->core_index == node.core_index &&
                   value->left.value() == node.left.value() &&
                   value->right.value() == node.right.value() && position.has_value() &&
                   value->join == joined_plans[node.core_index]->plan.effective_joins[*position] &&
                   value->on == node.on && value->predicates == placements;
          } else if constexpr (std::is_same_v<Node, LogicalFilterNode>) {
            const auto* value = std::get_if<PhysicalFilterNode>(&physical);
            if (value == nullptr || value->input.value() != node.input.value()) {
              return false;
            }
            const LogicalNodePayload& source = logical_plan.nodes()[node.input.value()].payload;
            std::optional<std::size_t> core_index;
            if (const auto* scan = std::get_if<LogicalScanNode>(&source); scan != nullptr) {
              core_index = scan->core_index;
            } else if (const auto* single = std::get_if<LogicalSingleRowNode>(&source);
                       single != nullptr) {
              core_index = single->core_index;
            } else if (const auto* join = std::get_if<LogicalJoinNode>(&source); join != nullptr) {
              core_index = join->core_index;
            }
            if (core_index.has_value() && has_agg(*core_index) &&
                !aggregate_plans[*core_index]->joined) {
              const AggregateCorePlan& aggregate = AssumePresent(aggregate_plans[*core_index]);
              return value->predicates == aggregate.residuals &&
                     value->guards == aggregate.predicates.guards &&
                     value->predicate_sources.empty();
            }
            if (core_index.has_value() && has_nonjoined(*core_index)) {
              const NonjoinedCoreAccessAnalysis& access =
                  AssumePresent(nonjoined_plans[*core_index]);
              return value->predicates == access.residuals &&
                     value->guards == access.predicates.guards && value->predicate_sources.empty();
            }
            if (core_index.has_value() && !joined_plans.empty() &&
                joined_plans[*core_index].has_value()) {
              OptimizerErrorSlot probe_slot{};
              const auto expected = PublishJoinedFilter(probe_slot, *joined_plans[*core_index],
                                                        logical_plan.bound_select(), value->input);
              return expected.has_value() && value->predicates == expected->predicates &&
                     value->guards == expected->guards &&
                     value->predicate_sources == expected->predicate_sources;
            }
            return false;
          } else if constexpr (std::is_same_v<Node, LogicalLimitNode>) {
            const auto* value = std::get_if<PhysicalLimitNode>(&physical);
            return value != nullptr && value->input.value() == node.input.value() &&
                   value->limit == node.limit && value->offset == node.offset;
          } else if constexpr (std::is_same_v<Node, LogicalProjectionNode>) {
            const auto* value = std::get_if<PhysicalProjectionNode>(&physical);
            return value != nullptr && value->input.value() == node.input.value() &&
                   value->logical_projection.value() == index &&
                   value->core_index == node.core_index;
          } else if constexpr (std::is_same_v<Node, LogicalOrderNode>) {
            const auto* value = std::get_if<PhysicalSortNode>(&physical);
            const std::uint32_t ordered_prefix =
                InputOrderedPrefix(logical_plan.bound_select(), aggregate_plans, joined_plans);
            const PhysicalSortStrategy strategy = logical_plan.bound_select().limit() == nullptr
                                                      ? PhysicalSortStrategy::External
                                                      : PhysicalSortStrategy::RuntimeLimit;
            if (value == nullptr || value->input.value() != node.input.value() ||
                value->payload_expressions != node.payload_expressions ||
                value->output_fields != node.output_fields || value->schedule != node.schedule ||
                value->strategy != strategy || value->ordered_prefix != ordered_prefix ||
                value->terms.size() != node.terms.size()) {
              return false;
            }
            for (std::size_t term = 0; term < node.terms.size(); ++term) {
              if (!OrderingTermsEqual(value->terms[term], node.terms[term])) {
                return false;
              }
            }
            return true;
          } else if constexpr (std::is_same_v<Node, LogicalOutputNode>) {
            const auto* value = std::get_if<PhysicalOutputNode>(&physical);
            return value != nullptr && value->input.value() == node.input.value() &&
                   value->logical_output.value() == index;
          } else if constexpr (std::is_same_v<Node, LogicalValuesNode>) {
            const auto* value = std::get_if<PhysicalValuesNode>(&physical);
            return value != nullptr && value->core_index == node.core_index;
          } else if constexpr (std::is_same_v<Node, LogicalDistinctNode>) {
            const auto* value = std::get_if<PhysicalDistinctNode>(&physical);
            const PhysicalDistinctStrategy expected_strategy = SelectDistinctStrategy(
                logical_plan.bound_select(), node, aggregate_plans, nonjoined_plans);
            return value != nullptr && value->input.value() == node.input.value() &&
                   value->core_index == node.core_index && value->collations == node.collations &&
                   value->strategy == expected_strategy;
          } else if constexpr (std::is_same_v<Node, LogicalCompoundNode>) {
            const auto* value = std::get_if<PhysicalCompoundNode>(&physical);
            const std::size_t current_compound = compound_index++;
            if (native->has_value()) {
              const PhysicalCompoundNode& expected = (**native).compounds[current_compound];
              return value != nullptr && value->left == expected.left &&
                     value->right == expected.right && value->operation == expected.operation &&
                     value->collations == expected.collations &&
                     value->order_by == expected.order_by && value->strategy == expected.strategy;
            }
            if (value == nullptr || value->left.value() != node.left.value() ||
                value->right.value() != node.right.value() || value->operation != node.operation ||
                value->collations != node.collations) {
              return false;
            }
            const bool ephemeral_set = UsesEphemeralSetCompound(logical_plan.bound_select());
            if (node.operation != CompoundOperator::UnionAll && !ephemeral_set &&
                !UsesUnionLimitOne(logical_plan.bound_select(), current_compound)) {
              return false;
            }
            const PhysicalCompoundStrategy expected =
                node.operation == CompoundOperator::UnionAll
                    ? PhysicalCompoundStrategy::Concatenate
                    : (ephemeral_set ? PhysicalCompoundStrategy::EphemeralSet
                                     : PhysicalCompoundStrategy::UnionLimitOne);
            return value->strategy == expected;
          } else if constexpr (std::is_same_v<Node, LogicalAdvancedOrderNode>) {
            const auto* value = std::get_if<PhysicalAdvancedOrderNode>(&physical);
            const std::uint32_t ordered_prefix =
                InputOrderedPrefix(logical_plan.bound_select(), aggregate_plans, joined_plans);
            if (value == nullptr || value->input.value() != node.input.value() ||
                value->terms.size() != node.terms.size() ||
                core_orders.size() != node.core_layouts.size() ||
                value->set_then_order != node.set_then_order ||
                value->ordered_prefix != ordered_prefix) {
              return false;
            }
            for (std::size_t term = 0; term < node.terms.size(); ++term) {
              if (!OrderingTermsEqual(value->terms[term], node.terms[term])) {
                return false;
              }
            }
            for (std::size_t core = 0; !native->has_value() && core < node.core_layouts.size();
                 ++core) {
              const bool bounded = ordered_union_all_runtime_limit ||
                                   node.core_layouts[core].schedule ==
                                       OrderEvaluationSchedule::KeysThenAdmissionThenPayload ||
                                   (ordered_union_limit_one_core.has_value() &&
                                    core >= *ordered_union_limit_one_core);
              const auto& layout = node.core_layouts[core];
              if (ordered_prefix != 0U && ordered_prefix < node.terms.size()) {
                OptimizerErrorSlot probe_slot{};
                auto expected = BuildPhysicalOrderLayout(probe_slot, logical_plan.bound_select(),
                                                         layout, ordered_prefix,
                                                         logical_plan.bound_select().order_by());
                if (!expected.has_value() || core_orders[core].layout != *expected) {
                  return false;
                }
              } else if (core_orders[core].layout != layout) {
                return false;
              }
              if (core_orders[core].strategy !=
                  (bounded ? PhysicalSortStrategy::RuntimeLimit : PhysicalSortStrategy::External)) {
                return false;
              }
              const BoundLimit* limit = logical_plan.bound_select().limit();
              if (core_orders[core].ordered_prefix != ordered_prefix ||
                  !std::ranges::equal(core_orders[core].terms,
                                      logical_plan.bound_select().order_by()) ||
                  core_orders[core].syntax_limit !=
                      (limit == nullptr ? std::nullopt : std::optional{*limit})) {
                return false;
              }
            }
            const PhysicalSortStrategy final_strategy =
                node.set_then_order && logical_plan.bound_select().limit() != nullptr
                    ? PhysicalSortStrategy::RuntimeLimit
                    : PhysicalSortStrategy::External;
            return value->final_strategy == final_strategy;
          } else if constexpr (std::is_same_v<Node, LogicalAggregateNode>) {
            const auto* value = std::get_if<PhysicalAggregateNode>(&physical);
            if (value == nullptr || value->input.value() != node.input.value() ||
                value->core_index != node.core_index || node.core_index >= aggregate_plans.size() ||
                !aggregate_plans[node.core_index].has_value()) {
              return false;
            }
            const AggregateCorePlan& aggregate = AssumePresent(aggregate_plans[node.core_index]);
            return value->strategy == aggregate.strategy && value->min_max == aggregate.min_max &&
                   value->grouping_order == aggregate.grouping_order &&
                   value->at_most_one_row == aggregate.at_most_one_row;
          } else if constexpr (std::is_same_v<Node, LogicalHavingNode>) {
            const auto* value = std::get_if<PhysicalHavingNode>(&physical);
            if (value == nullptr || value->input.value() != node.input.value() ||
                value->core_index != node.core_index || value->predicate != node.predicate ||
                !IsValidExpressionId(logical_plan.bound_select(), value->predicate) ||
                node.core_index >= logical_plan.bound_select().query_cores().size()) {
              return false;
            }
            const auto* core = std::get_if<BoundSelectCore>(
                &logical_plan.bound_select().query_cores()[node.core_index]);
            return core != nullptr && core->aggregate.has_value() &&
                   core->aggregate->having == value->predicate;
          } else {
            return false;
          }
        },
        logical);
    if (!valid) {
      return std::unexpected{
          RecordInvariantFailure(error_slot, "advanced physical node is invalid")};
    }
  }
  return {};
}

}  // namespace

OptimizerExpected<void> BuildAggregateCorePlanInto(
    OptimizerErrorSlot& error_slot, AggregateCorePlan& plan, const BoundQueryView& bound_select,
    std::size_t core_index, OptimizerOptions options, LogEst outer_loops,
    std::optional<CoreOrderRequest> order, WhereLoopTable* recycled_loops) {
  const auto& core = std::get<BoundSelectCore>(bound_select.query_cores()[core_index]);
  const BoundAggregateProgram& aggregate = AssumePresent(core.aggregate);
  if (core.table_sources.size() > 1U) {
    plan.joined = true;
    if (aggregate.group_by.empty()) {
      plan.strategy = PhysicalAggregateStrategy::Global;
    } else {
      ConfigureSortedGrouping(aggregate, plan);
    }
    plan.at_most_one_row = aggregate.group_by.empty();
    ConfigureAggregateOrder(bound_select, aggregate, core_index, order, &plan);
    return {};
  }
  NonjoinedCoreAccessAnalysis access{};
  if (auto analyzed = AnalyzeNonjoinedCoreAccessInto(error_slot, access, bound_select, core_index,
                                                     options, outer_loops, order, recycled_loops);
      !analyzed.has_value()) {
    return std::unexpected(analyzed.error());
  }
  plan.source = access.source;
  plan.predicates = std::move(access.predicates);
  const std::size_t normal_access = access.selected_access;
  plan.output_log_est = access.output_log_est;
  plan.search_limited = access.search_limited;
  plan.access_candidates = std::move(access.access_candidates);
  if (plan.source.single_row) {
    plan.strategy = aggregate.group_by.empty() ? PhysicalAggregateStrategy::Global
                                               : PhysicalAggregateStrategy::OrderedGroup;
    plan.at_most_one_row = true;
    ConfigureAggregateOrder(bound_select, aggregate, core_index, order, &plan);
    return {};
  }
  std::optional<std::size_t> selected_ordered;
  std::optional<AggregateMinMaxChoice> min_max;
  const bool shortcut = plan.access_candidates.headers[normal_access].single_row_shortcut();
  const std::size_t first_candidate = shortcut ? normal_access : 0U;
  const std::size_t candidate_end = shortcut ? normal_access + 1U : plan.access_candidates.size();
  if (aggregate.group_by.empty()) {
    for (std::size_t candidate = first_candidate; candidate < candidate_end; ++candidate) {
      const WhereLoopHeader& hdr = plan.access_candidates.headers[candidate];
      const std::optional<AggregateMinMaxChoice> choice = AnalyzeMinMaxCandidate(
          bound_select, plan.source, aggregate, hdr, plan.access_candidates.payload_ptr(candidate));
      if (!choice.has_value()) {
        continue;
      }
      if (!selected_ordered.has_value() ||
          PreferCandidate(hdr.Published(),
                          plan.access_candidates.headers[*selected_ordered].Published())) {
        selected_ordered = candidate;
        min_max = choice;
      }
    }
    if (selected_ordered.has_value()) {
      plan.strategy = PhysicalAggregateStrategy::IndexedMinMax;
      const AggregateMinMaxChoice& selected_min_max = AssumePresent(min_max);
      plan.min_max = selected_min_max.plan;
      plan.direction = selected_min_max.direction;
      plan.at_most_one_row = true;
    } else {
      plan.strategy = PhysicalAggregateStrategy::Global;
      plan.direction = access.direction;
      plan.at_most_one_row = true;
    }
  } else {
    std::optional<AggregateGroupingChoice> grouping;
    for (std::size_t candidate = first_candidate; candidate < candidate_end; ++candidate) {
      const WhereLoopHeader& hdr = plan.access_candidates.headers[candidate];
      const ReadAccessPayload* const cand_payload = plan.access_candidates.payload_ptr(candidate);
      if (bound_select.query().decorrelation_helper && cand_payload != nullptr) {
        if (const auto* idx_plan = std::get_if<IndexCandidatePlan>(cand_payload);
            idx_plan != nullptr && !idx_plan->node.covering && idx_plan->node.equalities.empty()) {
          continue;
        }
      }
      std::optional<AggregateGroupingChoice> choice =
          AnalyzeGroupingCandidate(bound_select, plan.source, aggregate, hdr, cand_payload);
      if (!choice.has_value()) {
        continue;
      }
      if (!selected_ordered.has_value() ||
          PreferCandidate(hdr.Published(),
                          plan.access_candidates.headers[*selected_ordered].Published())) {
        selected_ordered = candidate;
        grouping = std::move(choice);
      }
    }
    if (selected_ordered.has_value()) {
      if (!grouping.has_value()) {
        std::terminate();
      }
      AggregateGroupingChoice& selected_grouping = *grouping;
      plan.strategy = PhysicalAggregateStrategy::OrderedGroup;
      plan.grouping_order = std::move(selected_grouping.order);
      plan.direction = selected_grouping.direction;
      plan.at_most_one_row = selected_grouping.at_most_one_row;
    } else {
      ConfigureSortedGrouping(aggregate, plan);
    }
  }

  plan.selected_access = selected_ordered.value_or(normal_access);
  const WhereLoopHeader& selected = plan.access_candidates.headers[*plan.selected_access];
  plan.output_log_est =
      selected.single_row_shortcut()
          ? kShortcutOutput
          : std::min(outer_loops, kMaximumOuterLoopEstimate) + selected.cost.output_log_est;
  if (!selected.single_row_shortcut() &&
      RequestsInputDistinct(
          bound_select, core,
          order.has_value() ? order->terms.size() : bound_select.order_by().size())) {
    plan.output_log_est -= kDistinctOutputReduction;
  }
  if (*plan.selected_access == normal_access) {
    plan.residuals = std::move(access.residuals);
  } else {
    SmallBitset selected_terms{plan.predicates.terms.size()};
    if (const ReadAccessPayload* sel_payload =
            plan.access_candidates.payload_ptr(*plan.selected_access);
        sel_payload != nullptr) {
      VisitPayloadTerms(*sel_payload, [&](std::size_t term) {
        selected_terms.Set(term,
                           !selected.transitive() || !plan.predicates.terms[term].equivalence);
      });
    }
    const std::size_t residual_count = selected_terms.CountFalse();
    if (residual_count > 0U) {
      plan.residuals.reserve(residual_count);
      for (std::size_t term = 0; term < plan.predicates.terms.size(); ++term) {
        if (!selected_terms.Test(term)) {
          plan.residuals.push_back(plan.predicates.terms[term].predicate);
        }
      }
    }
  }
  ConfigureAggregateOrder(bound_select, aggregate, core_index, order, &plan);
  return {};
}

std::uint32_t InputOrderedPrefix(
    const BoundQueryView& bound, std::span<const std::optional<AggregateCorePlan>> aggregate_plans,
    std::span<const std::optional<JoinedCoreAccessAnalysis>> joined_plans) {
  if (aggregate_plans.size() == 1U && aggregate_plans.front().has_value() &&
      aggregate_plans.front()->order_satisfied) {
    return static_cast<std::uint32_t>(bound.order_by().size());
  }
  if (bound.query_cores().size() != 1U || bound.order_by().empty() || joined_plans.size() != 1U ||
      !joined_plans.front().has_value()) {
    return 0;
  }
  const auto* core = std::get_if<BoundSelectCore>(&bound.query_cores().front());
  return core != nullptr && !core->aggregate.has_value() &&
                 core->quantifier != SelectQuantifier::Distinct
             ? AssumePresent(joined_plans.front()).plan.ordered_prefix
             : 0U;
}

PhysicalDistinctStrategy SelectDistinctStrategy(
    const BoundQueryView& bound_select, const LogicalDistinctNode& node,
    std::span<const std::optional<AggregateCorePlan>> aggregate_plans,
    std::span<const std::optional<NonjoinedCoreAccessAnalysis>> nonjoined_plans) {
  if (bound_select.query_cores().size() != 1U || !bound_select.compound_operators().empty() ||
      node.core_index != 0U || node.core_index >= nonjoined_plans.size() ||
      !nonjoined_plans[node.core_index].has_value() ||
      (node.core_index < aggregate_plans.size() && aggregate_plans[node.core_index].has_value())) {
    return PhysicalDistinctStrategy::EphemeralMembership;
  }
  const auto* core = std::get_if<BoundSelectCore>(&bound_select.query_cores()[node.core_index]);
  if (core == nullptr || core->aggregate.has_value() || core->table_sources.size() != 1U) {
    return PhysicalDistinctStrategy::EphemeralMembership;
  }
  const auto results = bound_select.result_columns();
  if (results.empty() || results.size() != node.collations.size()) {
    return PhysicalDistinctStrategy::EphemeralMembership;
  }
  const NonjoinedCoreAccessAnalysis& access = AssumePresent(nonjoined_plans[node.core_index]);
  if (access.source.single_row || access.selected_access >= access.access_candidates.size()) {
    return PhysicalDistinctStrategy::EphemeralMembership;
  }
  const WhereLoopHeader& selected = access.access_candidates.headers[access.selected_access];
  const PhysicalAccessKind kind = selected.kind;

  if (kind == PhysicalAccessKind::TableScan || kind == PhysicalAccessKind::RowIdRange) {
    if (!access.source.rowid_eligible) {
      return PhysicalDistinctStrategy::EphemeralMembership;
    }
    for (const BoundResultColumn& result : results) {
      const std::optional<DirectSourceIdentity> identity =
          ResolveDirectSourceIdentity(bound_select, access.source, result.expression);
      if (identity.has_value() && identity->rowid) {
        return PhysicalDistinctStrategy::OrderedStream;
      }
    }
    return PhysicalDistinctStrategy::EphemeralMembership;
  }

  const ReadAccessPayload* const sel_payload =
      access.access_candidates.payload_ptr(access.selected_access);
  const auto* index_plan =
      sel_payload != nullptr ? std::get_if<IndexCandidatePlan>(sel_payload) : nullptr;
  if (index_plan == nullptr) {
    return PhysicalDistinctStrategy::EphemeralMembership;
  }
  const CatalogIndex& index = bound_select.catalog()->index(index_plan->node.index);
  if (index.statistics.unordered || index_plan->node.two_pass_null_order ||
      index_plan->node.like_blob_fallback || IndexHasInSource(index_plan->node)) {
    return PhysicalDistinctStrategy::EphemeralMembership;
  }

  std::vector<ColumnId> column_ids(results.size());
  std::vector<bool> fixed(results.size(), false);
  bool fixed_by_equality = false;
  for (std::size_t i = 0; i < results.size(); ++i) {
    const BoundExpressionId expr = results[i].expression;
    if (!ExpressionDependsOnSource(bound_select, expr)) {
      if (!ExpressionIsDeterministic(bound_select, expr)) {
        return PhysicalDistinctStrategy::EphemeralMembership;
      }
      fixed[i] = true;
      continue;
    }
    const std::optional<DirectSourceIdentity> identity =
        ResolveDirectSourceIdentity(bound_select, access.source, expr);
    if (!identity.has_value()) {
      return PhysicalDistinctStrategy::EphemeralMembership;
    }
    if (identity->rowid) {
      if (access.source.rowid_eligible) {
        return PhysicalDistinctStrategy::OrderedStream;
      }
      return PhysicalDistinctStrategy::EphemeralMembership;
    }
    if (!identity->column.has_value()) {
      return PhysicalDistinctStrategy::EphemeralMembership;
    }
    const ColumnId col = *identity->column;
    column_ids[i] = col;
    const std::string& dist_collation = bound_select.collations()[node.collations[i].value()].name;
    const bool eq_fixed = std::ranges::any_of(
        index_plan->node.equalities, [&](const PhysicalIndexEquality& equality) {
          return !equality.is_expression && equality.column == col &&
                 CatalogNamesEqual(equality.collation_name, dist_collation);
        });
    if (eq_fixed) {
      fixed[i] = true;
      fixed_by_equality = true;
    }
  }

  std::vector<std::size_t> remaining;
  remaining.reserve(results.size());
  for (std::size_t i = 0; i < results.size(); ++i) {
    if (!fixed[i]) {
      remaining.push_back(i);
    }
  }
  if (remaining.empty()) {
    return fixed_by_equality ? PhysicalDistinctStrategy::OrderedStream
                             : PhysicalDistinctStrategy::EphemeralMembership;
  }

  const std::size_t prefix = index_plan->node.equalities.size();
  std::vector<bool> matched(results.size(), false);
  std::size_t matched_count = 0;
  for (std::size_t offset = 0; matched_count < remaining.size(); ++offset) {
    const std::size_t index_term = prefix + offset;
    if (index_term >= index.key_term_count) {
      return PhysicalDistinctStrategy::EphemeralMembership;
    }
    const CatalogIndexTerm& catalog_term = index.terms[index_term];
    const auto* column = std::get_if<ColumnId>(&catalog_term.target);
    if (column == nullptr) {
      return PhysicalDistinctStrategy::EphemeralMembership;
    }
    bool matched_this_term = false;
    for (const std::size_t col_idx : remaining) {
      if (matched[col_idx]) {
        continue;
      }
      const std::string& dist_collation =
          bound_select.collations()[node.collations[col_idx].value()].name;
      if (column_ids[col_idx] == *column &&
          CatalogNamesEqual(dist_collation, catalog_term.collation_name)) {
        matched[col_idx] = true;
        ++matched_count;
        matched_this_term = true;
      }
    }
    if (!matched_this_term) {
      return PhysicalDistinctStrategy::EphemeralMembership;
    }
  }
  return PhysicalDistinctStrategy::OrderedStream;
}

OptimizerExpected<PhysicalSortNode> BuildPhysicalSortNode(OptimizerErrorSlot& error_slot,
                                                          const LogicalOrderNode& logical,
                                                          PhysicalNodeId input,
                                                          const BoundQueryView& bound,
                                                          std::uint32_t ordered_prefix) {
  if (ordered_prefix > logical.terms.size()) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "ordered prefix exceeds the requested order"));
  }
  PhysicalSortNode node{
      .input = input,
      .terms = logical.terms,
      .schedule = logical.schedule,
      .strategy = bound.limit() == nullptr ? PhysicalSortStrategy::External
                                           : PhysicalSortStrategy::RuntimeLimit,
      .ordered_prefix = ordered_prefix,
  };
  if (ordered_prefix == 0U || node.input_order_satisfied()) {
    node.payload_expressions = logical.payload_expressions;
    node.output_fields = logical.output_fields;
    return node;
  }
  const auto results = bound.result_columns();
  auto fields = planner_detail::BuildSortOutputFields(node.terms, ordered_prefix, results);
  if (!fields.has_value()) {
    return std::unexpected(RecordInvariantFailure(error_slot, fields.error().detail));
  }
  node.output_fields = std::move(*fields);
  node.payload_expressions.reserve(results.size());
  for (std::size_t column = 0; column < results.size(); ++column) {
    if (node.output_fields[column].kind == SortOutputFieldKind::Payload) {
      node.payload_expressions.push_back(results[column].expression);
    }
  }
  return node;
}

OptimizerExpected<LogicalCoreOrderLayout> BuildPhysicalOrderLayout(
    OptimizerErrorSlot& error_slot, const BoundQueryView& bound,
    const LogicalCoreOrderLayout& logical, std::uint32_t ordered_prefix,
    std::span<const BoundOrderingTerm> terms, PhysicalPlanPool* pool) {
  if (ordered_prefix > logical.key_values.size()) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "ordered prefix exceeds the core key layout"));
  }
  if (ordered_prefix == 0U || ordered_prefix == logical.key_values.size()) {
    if (pool != nullptr) {
      LogicalCoreOrderLayout layout{
          .core_index = logical.core_index,
          .key_values = std::move(pool->order_key_values),
          .payload_values = std::move(pool->order_payload_values),
          .output_fields = std::move(pool->order_output_fields),
          .schedule = logical.schedule,
      };
      layout.key_values.assign(logical.key_values.begin(), logical.key_values.end());
      layout.payload_values.assign(logical.payload_values.begin(), logical.payload_values.end());
      layout.output_fields.assign(logical.output_fields.begin(), logical.output_fields.end());
      return layout;
    }
    return logical;
  }
  const auto* core = std::get_if<BoundSelectCore>(&bound.query_cores()[logical.core_index]);
  if (core == nullptr || core->aggregate.has_value()) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "partial order requires an ordinary query core"));
  }
  auto fields = planner_detail::BuildSortOutputFields(terms, ordered_prefix, core->result_columns);
  if (!fields.has_value()) {
    return std::unexpected(RecordInvariantFailure(error_slot, fields.error().detail));
  }
  LogicalCoreOrderLayout layout{
      .core_index = logical.core_index,
      .key_values = logical.key_values,
      .output_fields = std::move(*fields),
      .schedule = logical.schedule,
  };
  layout.payload_values.reserve(core->result_columns.size());
  for (std::size_t column = 0; column < core->result_columns.size(); ++column) {
    if (layout.output_fields[column].kind == SortOutputFieldKind::Payload) {
      const SortOutputField& original = logical.output_fields[column];
      layout.payload_values.push_back(original.kind == SortOutputFieldKind::Key
                                          ? logical.key_values[original.field_index]
                                          : logical.payload_values[original.field_index]);
    }
  }
  return layout;
}

bool UsesEphemeralSetCompound(const BoundQueryView& bound) noexcept {
  const auto operations = bound.compound_operators();
  const auto cores = bound.query_cores();
  if (operations.size() != 1U || cores.size() != 2U || !bound.order_by().empty()) {
    return false;
  }
  const CompoundOperator op = operations.front();
  if (op != CompoundOperator::Except && op != CompoundOperator::Intersect) {
    return false;
  }
  const auto has_table = [](const BoundQueryCore& core) noexcept {
    const auto* select = std::get_if<BoundSelectCore>(&core);
    return select != nullptr && !select->table_sources.empty();
  };
  return has_table(cores[0]) && has_table(cores[1]);
}

OptimizerExpected<std::optional<NativeCompoundPlan>> NativeCompoundPlan::Build(
    OptimizerErrorSlot& error_slot, const LogicalQueryView& logical) {
  const auto bound = logical.bound_select();
  const auto operations = bound.compound_operators();
  if (operations.empty() || UsesEphemeralSetCompound(bound)) {
    return std::nullopt;
  }
  const bool limit_one = BoundQueryHasSingleRowDemand(bound.query(), bound.expressions());
  if (bound.order_by().empty() && std::ranges::all_of(operations, [&](CompoundOperator operation) {
        return !BoundCompoundRequiresMerge(operation, false, limit_one);
      })) {
    return std::nullopt;
  }
  const auto cores = bound.query_cores();
  std::vector<PhysicalNodeId> core_roots(cores.size(), PhysicalNodeId{0});
  NativeCompoundPlan result;
  result.first_compound = logical.nodes().size();
  for (std::size_t index = 0; index < logical.nodes().size(); ++index) {
    const auto& payload = logical.nodes()[index].payload;
    const PhysicalNodeId id{static_cast<std::uint32_t>(index)};
    if (const auto* values = std::get_if<LogicalValuesNode>(&payload); values != nullptr) {
      core_roots[values->core_index] = id;
    } else if (const auto* projection = std::get_if<LogicalProjectionNode>(&payload);
               projection != nullptr) {
      core_roots[projection->core_index] = id;
    } else if (const auto* distinct = std::get_if<LogicalDistinctNode>(&payload);
               distinct != nullptr) {
      core_roots[distinct->core_index] = id;
    } else if (std::holds_alternative<LogicalCompoundNode>(payload)) {
      result.first_compound = std::min(result.first_compound, index);
    }
  }
  if (result.first_compound == logical.nodes().size()) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "compound query has no logical compound nodes"));
  }
  const auto local_collations =
      [&](std::size_t first, std::size_t last) -> OptimizerExpected<std::vector<BoundCollationId>> {
    const auto local = cores.subspan(first, last - first + 1U);
    const auto results = BoundCoreResultColumns(local.front());
    std::vector<BoundCollationId> collations;
    collations.reserve(results.size());
    for (std::size_t column = 0; column < results.size(); ++column) {
      const auto selected = BoundCompoundResultCollation(local, bound.expressions(), column);
      if (selected.has_value()) {
        collations.push_back(*selected);
        continue;
      }
      const auto binary = std::ranges::find_if(bound.collations(), [](const BoundCollation& value) {
        return CatalogNamesEqual(value.name, "BINARY");
      });
      if (binary == bound.collations().end()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "compound comparison has no BINARY collation"));
      }
      collations.emplace_back(static_cast<std::uint32_t>(binary - bound.collations().begin()));
    }
    return collations;
  };
  struct Frame {
    std::size_t first = 0;
    std::size_t last = 0;
    std::vector<BoundOrderingTerm> order{};
    std::optional<BoundLimit> syntax_limit{};
    bool runtime_bound = false;
    std::size_t phase = 0;
    std::size_t middle = 0;
    bool merge = false;
    CompoundOperator operation = CompoundOperator::UnionAll;
    PhysicalNodeId left{0};
    std::vector<BoundCollationId> collations{};
  };
  const bool wrapper = BoundQueryHasCompoundOrderWrapper(bound.query());
  const BoundLimit* const limit = bound.limit();
  Frame root{
      .last = cores.size() - 1U,
      .syntax_limit =
          !wrapper && limit != nullptr ? std::optional<BoundLimit>{*limit} : std::nullopt,
      .runtime_bound = !wrapper && limit != nullptr,
  };
  if (!wrapper) {
    root.order.assign(bound.order_by().begin(), bound.order_by().end());
  }
  std::vector<Frame> stack;
  stack.push_back(std::move(root));
  result.compounds.reserve(operations.size());
  result.core_orders.resize(cores.size());
  PhysicalNodeId completed{0};
  while (!stack.empty()) {
    Frame& frame = stack.back();
    if (frame.first == frame.last) {
      const std::size_t core = frame.first;
      PhysicalCoreOrderPlan& plan = result.core_orders[core];
      plan.layout.core_index = core;
      plan.terms = std::move(frame.order);
      plan.syntax_limit = frame.syntax_limit;
      plan.strategy =
          frame.runtime_bound ? PhysicalSortStrategy::RuntimeLimit : PhysicalSortStrategy::External;
      const auto results = BoundCoreResultColumns(cores[core]);
      for (BoundOrderingTerm& term : plan.terms) {
        if (!term.result_column.has_value() || *term.result_column >= results.size()) {
          return std::unexpected(
              RecordInvariantFailure(error_slot, "compound order has no result-field identity"));
        }
        term.expression = results[*term.result_column].expression;
      }
      if (!plan.terms.empty()) {
        const auto* select = std::get_if<BoundSelectCore>(&cores[core]);
        const bool complete_rows =
            select == nullptr || select->quantifier == SelectQuantifier::Distinct;
        auto layout = planner_detail::BuildCoreOrderLayout(
            core, results, plan.terms,
            frame.runtime_bound && !complete_rows
                ? OrderEvaluationSchedule::KeysThenAdmissionThenPayload
                : OrderEvaluationSchedule::PayloadThenKeys,
            complete_rows);
        if (!layout.has_value()) {
          return std::unexpected(RecordInvariantFailure(error_slot, layout.error().detail));
        }
        plan.layout = std::move(*layout);
      }
      completed = core_roots[core];
      stack.pop_back();
      continue;
    }
    if (frame.phase == 0U) {
      frame.operation = operations[frame.last - 1U];
      const bool one = frame.syntax_limit.has_value() && !frame.syntax_limit->offset.has_value() &&
                       BoundExpressionIsIntegerOne(bound.expressions(), frame.syntax_limit->limit);
      frame.merge = BoundCompoundRequiresMerge(frame.operation, !frame.order.empty(), one);
      if (frame.merge && frame.operation != CompoundOperator::UnionAll) {
        auto collations = local_collations(frame.first, frame.last);
        if (!collations.has_value()) {
          return std::unexpected(collations.error());
        }
        frame.collations = std::move(*collations);
        const auto results = BoundCoreResultColumns(cores[frame.last]);
        for (std::size_t column = 0; column < results.size(); ++column) {
          const bool present = std::ranges::any_of(frame.order, [&](const BoundOrderingTerm& term) {
            return term.result_column == column;
          });
          if (!present) {
            frame.order.push_back(BoundOrderingTerm{.expression = results[column].expression,
                                                    .collation = frame.collations[column],
                                                    .result_column = column});
          }
        }
      }
      const auto split = BoundCompoundSplit(
          operations.subspan(frame.first, frame.last - frame.first), frame.merge);
      if (!split.has_value()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "compound split lost a nonempty range"));
      }
      frame.middle = frame.first + *split;
      frame.phase = 1;
    } else if (frame.phase == 1U) {
      frame.left = completed;
      frame.phase = 2;
    } else {
      const PhysicalNodeId id{
          static_cast<std::uint32_t>(result.first_compound + result.compounds.size())};
      result.compounds.push_back(PhysicalCompoundNode{
          .left = frame.left,
          .right = completed,
          .operation = frame.operation,
          .collations = std::move(frame.collations),
          .order_by = std::move(frame.order),
          .strategy = frame.merge ? PhysicalCompoundStrategy::OrderedMerge
                      : frame.operation == CompoundOperator::Union
                          ? PhysicalCompoundStrategy::UnionLimitOne
                          : PhysicalCompoundStrategy::Concatenate,
      });
      completed = id;
      stack.pop_back();
      continue;
    }
    const bool one = frame.syntax_limit.has_value() && !frame.syntax_limit->offset.has_value() &&
                     BoundExpressionIsIntegerOne(bound.expressions(), frame.syntax_limit->limit);
    stack.push_back(Frame{
        .first = frame.phase == 1U ? frame.first : frame.middle,
        .last = frame.phase == 1U ? frame.middle - 1U : frame.last,
        .order = frame.merge ? frame.order : std::vector<BoundOrderingTerm>{},
        .syntax_limit = frame.merge ? std::nullopt : frame.syntax_limit,
        .runtime_bound =
            frame.runtime_bound && (!frame.merge || frame.operation == CompoundOperator::UnionAll ||
                                    (frame.operation == CompoundOperator::Union && one)),
    });
  }
  if (result.compounds.size() != operations.size()) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "native compound topology lost an operator"));
  }
  return std::optional<NativeCompoundPlan>{std::move(result)};
}

OptimizerExpected<void> QualifyNativeCoreOrders(
    OptimizerErrorSlot& error_slot, NativeCompoundPlan& native, const BoundQueryView& bound,
    std::span<const std::optional<AggregateCorePlan>> aggregates,
    std::span<const std::optional<NonjoinedCoreAccessAnalysis>> nonjoined,
    std::span<const std::optional<JoinedCoreAccessAnalysis>> joined) {
  if (native.core_orders.size() != bound.query_cores().size() ||
      (!aggregates.empty() && aggregates.size() != native.core_orders.size()) ||
      (!nonjoined.empty() && nonjoined.size() != native.core_orders.size()) ||
      (!joined.empty() && joined.size() != native.core_orders.size())) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "native core ordering has invalid access ownership"));
  }
  for (std::size_t core = 0; core < native.core_orders.size(); ++core) {
    PhysicalCoreOrderPlan& order = native.core_orders[core];
    std::uint32_t prefix = 0;
    if (!order.terms.empty()) {
      const auto& bound_core = bound.query_cores()[core];
      if (!aggregates.empty() && aggregates[core].has_value()) {
        const auto& aggregate = aggregates[core];
        if (aggregate.has_value() && aggregate->order_satisfied) {
          prefix = static_cast<std::uint32_t>(order.terms.size());
        }
      } else if (const auto* select = std::get_if<BoundSelectCore>(&bound_core)) {
        if (select->table_sources.empty()) {
          prefix = static_cast<std::uint32_t>(order.terms.size());
        } else if (!nonjoined.empty() && nonjoined[core].has_value()) {
          if (const auto& nonjoined_order = nonjoined[core]; nonjoined_order.has_value()) {
            prefix = nonjoined_order->ordered_prefix;
          }
        } else if (!joined.empty()) {
          if (const auto& joined_order = joined[core]; joined_order.has_value()) {
            prefix = joined_order->plan.ordered_prefix;
          }
        }
      } else if (std::get<BoundValuesCore>(bound_core).rows.size() == 1U) {
        prefix = static_cast<std::uint32_t>(order.terms.size());
      }
    }
    if (prefix > order.terms.size()) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "native input-order proof exceeds requested keys"));
    }
    order.ordered_prefix = prefix;
    if (prefix != 0U && prefix < order.terms.size()) {
      auto layout = BuildPhysicalOrderLayout(error_slot, bound, order.layout, prefix, order.terms);
      if (!layout.has_value()) {
        return std::unexpected(layout.error());
      }
      order.layout = std::move(*layout);
    }
  }
  return {};
}

OptimizerExpected<void> ValidatePhysicalPlan(
    OptimizerErrorSlot& error_slot, const LogicalQueryView& logical_plan,
    std::span<const PhysicalNode> nodes, PhysicalNodeId root,
    std::span<const AccessPathCandidate> candidates, std::size_t selected_candidate_index,
    std::span<const PhysicalCoreAccessPlan> core_accesses,
    const NonjoinedCoreAccessAnalysis* root_analysis,
    std::span<const std::optional<AggregateCorePlan>> aggregate_plans,
    std::span<const std::optional<NonjoinedCoreAccessAnalysis>> nonjoined_plans,
    std::span<const std::optional<JoinedCoreAccessAnalysis>> joined_plans,
    std::span<const PhysicalCoreOrderPlan> core_orders) {
  if (!logical_plan.valid()) {
    return std::unexpected{
        RecordInvariantFailure(error_slot, "physical plan retained an invalid logical plan")};
  }
  if (IsAdvancedLogicalPlan(logical_plan)) {
    return ValidateAdvancedPhysicalPlan(error_slot, logical_plan, nodes, root, candidates,
                                        selected_candidate_index, core_accesses, aggregate_plans,
                                        nonjoined_plans, joined_plans, core_orders);
  }
  if (nodes.size() < 2U || nodes.size() > 6U || root.value() != nodes.size() - 1U) {
    return std::unexpected{
        RecordInvariantFailure(error_slot, "physical plan node arena is invalid")};
  }
  if (candidates.empty() || selected_candidate_index >= candidates.size() ||
      AccessKindOf(nodes.front()) != candidates[selected_candidate_index].kind) {
    return std::unexpected{
        RecordInvariantFailure(error_slot, "physical access candidates are invalid")};
  }
  if (core_accesses.size() != 1U || core_accesses.front().core_index != 0U ||
      core_accesses.front().selected_candidate != selected_candidate_index ||
      !std::ranges::equal(core_accesses.front().candidates, candidates)) {
    return std::unexpected{
        RecordInvariantFailure(error_slot, "physical core access publication is invalid")};
  }

  const BoundQueryView& bound_select = logical_plan.bound_select();
  if (root_analysis == nullptr || root_analysis->selected_access != selected_candidate_index ||
      root_analysis->access_candidates.size() != candidates.size() ||
      core_accesses.front().search_limited != root_analysis->search_limited ||
      !core_accesses.front().source_order.empty()) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "physical validation has no matching core analysis"));
  }
  const SourceInfo& source = root_analysis->source;
  const PhysicalNode& leaf = nodes.front();
  const auto expected_candidates =
      root_analysis->access_candidates.headers |
      std::views::transform([](const WhereLoopHeader& loop) { return loop.Published(); });
  bool matches_leaf = false;
  const auto* index_leaf = std::get_if<PhysicalIndexScanNode>(&leaf.payload);
  const ReadAccessPayload* const sel_payload =
      root_analysis->access_candidates.payload_ptr(root_analysis->selected_access);
  const auto* index_expected =
      sel_payload != nullptr ? std::get_if<IndexCandidatePlan>(sel_payload) : nullptr;
  if (index_leaf != nullptr && index_expected != nullptr) {
    matches_leaf = MatchesIndexScan(*index_leaf, index_expected->node, root_analysis->core_index,
                                    root_analysis->direction, root_analysis->published_equalities,
                                    root_analysis->published_covering_expressions);
  } else {
    matches_leaf = MatchesNonjoinedAccess(leaf, BuildNonjoinedAccessLeaf(*root_analysis));
  }
  if (!std::ranges::equal(candidates, expected_candidates) || !matches_leaf) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "physical leaf differs from selected native loop"));
  }

  std::size_t index = 1;
  PhysicalNodeId input{0};
  std::span<const BoundExpressionId> guard_predicates{};
  std::span<const BoundExpressionId> filter_predicates{};
  if (index < nodes.size() && std::holds_alternative<PhysicalGuardNode>(nodes[index].payload)) {
    const auto& guard = std::get<PhysicalGuardNode>(nodes[index].payload);
    if (guard.input != input || guard.predicates.empty()) {
      return std::unexpected{RecordInvariantFailure(error_slot, "physical guard shape is invalid")};
    }
    for (const BoundExpressionId predicate : guard.predicates) {
      if (!IsValidExpressionId(bound_select, predicate) ||
          (source.single_row ? ExpressionDependsOnSource(bound_select, predicate)
                             : !IsStatementGuard(bound_select, predicate))) {
        return std::unexpected{
            RecordInvariantFailure(error_slot, "physical guard predicate is invalid")};
      }
    }
    guard_predicates = guard.predicates;
    input = PhysicalNodeId{static_cast<std::uint32_t>(index++)};
  }
  if (index < nodes.size() && std::holds_alternative<PhysicalFilterNode>(nodes[index].payload)) {
    const auto& filter = std::get<PhysicalFilterNode>(nodes[index].payload);
    if (filter.input != input || filter.predicates.empty() || !filter.guards.empty()) {
      return std::unexpected{
          RecordInvariantFailure(error_slot, "physical filter shape is invalid")};
    }
    for (const BoundExpressionId predicate : filter.predicates) {
      if (!IsValidExpressionId(bound_select, predicate)) {
        return std::unexpected{
            RecordInvariantFailure(error_slot, "physical filter predicate is invalid")};
      }
    }
    filter_predicates = filter.predicates;
    input = PhysicalNodeId{static_cast<std::uint32_t>(index++)};
  }

  const LogicalOrderNode* logical_order = LogicalOrderOf(logical_plan);
  if (logical_order != nullptr) {
    if (index >= nodes.size()) {
      return std::unexpected{RecordInvariantFailure(error_slot, "physical sort is missing")};
    }
    const auto* sort = std::get_if<PhysicalSortNode>(&nodes[index].payload);
    const PhysicalSortStrategy expected_strategy = bound_select.limit() == nullptr
                                                       ? PhysicalSortStrategy::External
                                                       : PhysicalSortStrategy::RuntimeLimit;
    if (sort == nullptr || sort->input != input ||
        sort->terms.size() != logical_order->terms.size() ||
        sort->schedule != logical_order->schedule || sort->strategy != expected_strategy ||
        sort->ordered_prefix != root_analysis->ordered_prefix) {
      return std::unexpected{
          RecordInvariantFailure(error_slot, "physical sort does not match logical ordering")};
    }
    if (sort->ordered_prefix != 0U && !sort->input_order_satisfied()) {
      auto expected = BuildPhysicalSortNode(error_slot, *logical_order, input, bound_select,
                                            sort->ordered_prefix);
      if (!expected.has_value()) {
        return std::unexpected(expected.error());
      }
      if (sort->payload_expressions != expected->payload_expressions ||
          sort->output_fields != expected->output_fields) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "partial order payload mapping is invalid"));
      }
    } else if (sort->payload_expressions != logical_order->payload_expressions ||
               sort->output_fields != logical_order->output_fields) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "physical sort output mapping is invalid"));
    }
    for (std::size_t term_index = 0; term_index < sort->terms.size(); ++term_index) {
      if (!OrderingTermsEqual(sort->terms[term_index], logical_order->terms[term_index])) {
        return std::unexpected{RecordInvariantFailure(
            error_slot, "physical sort term does not match logical ordering")};
      }
    }
    input = PhysicalNodeId{static_cast<std::uint32_t>(index++)};
  } else if (!bound_select.order_by().empty()) {
    return std::unexpected{RecordInvariantFailure(error_slot, "logical ordering shape is invalid")};
  }

  const BoundLimit* logical_limit = bound_select.limit();
  if (logical_limit != nullptr) {
    if (index >= nodes.size()) {
      return std::unexpected{RecordInvariantFailure(error_slot, "physical limit is missing")};
    }
    const auto* limit = std::get_if<PhysicalLimitNode>(&nodes[index].payload);
    if (limit == nullptr || limit->input != input || limit->limit != logical_limit->limit ||
        limit->offset != logical_limit->offset) {
      return std::unexpected{
          RecordInvariantFailure(error_slot, "physical limit does not match logical limit")};
    }
    input = PhysicalNodeId{static_cast<std::uint32_t>(index++)};
  }

  if (index + 1U != nodes.size()) {
    return std::unexpected{
        RecordInvariantFailure(error_slot, "physical plan contains unexpected nodes")};
  }
  if (logical_order != nullptr) {
    const auto* output = std::get_if<PhysicalOutputNode>(&nodes[index].payload);
    if (output == nullptr || output->input != input ||
        output->logical_output != logical_plan.root()) {
      return std::unexpected{RecordInvariantFailure(
          error_slot, "physical output does not match logical ordered output")};
    }
  } else {
    const auto* projection = std::get_if<PhysicalProjectionNode>(&nodes[index].payload);
    if (projection == nullptr || projection->input != input ||
        projection->logical_projection != logical_plan.root()) {
      return std::unexpected{
          RecordInvariantFailure(error_slot, "physical projection does not match logical root")};
    }
  }
  if (!std::ranges::equal(guard_predicates, root_analysis->published_guards) ||
      !std::ranges::equal(filter_predicates, root_analysis->published_residuals)) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "physical predicates differ from native term coding"));
  }
  return {};
}

}  // namespace modern_sqlite::optimizer_detail
