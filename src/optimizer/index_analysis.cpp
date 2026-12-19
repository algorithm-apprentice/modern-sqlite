#include "physical_plan_internal.hpp"

namespace modern_sqlite::optimizer_detail {

namespace {

[[nodiscard]] std::uint64_t AffinityWidthUnits(TypeAffinity affinity) noexcept {
  switch (affinity) {
    case TypeAffinity::None:
    case TypeAffinity::Text:
    case TypeAffinity::Blob:
      return 5;
    case TypeAffinity::Integer:
    case TypeAffinity::Real:
    case TypeAffinity::Numeric:
      return 1;
  }
  return 5;
}

[[nodiscard]] bool IsRegisteredCollation(const BoundQueryView& bound_select,
                                         std::string_view name) noexcept {
  if (bound_select.has_all_core_collations() &&
      (CatalogNamesEqual(name, "BINARY") || CatalogNamesEqual(name, "NOCASE") ||
       CatalogNamesEqual(name, "RTRIM"))) [[likely]] {
    return true;
  }
  return std::ranges::any_of(
      bound_select.registered_collations(),
      [name](const std::string& registered) { return CatalogNamesEqual(registered, name); });
}

[[nodiscard]] bool IsSubtypeProducingBuiltin(std::string_view name) noexcept {
  if (name.empty()) {
    return false;
  }
  const char c0 = name.front();
  if (c0 == '-') {
    return name == "->";
  }
  if (c0 != 'j' && c0 != 'J') {
    return false;
  }
  return CatalogNamesEqual(name, "json") || CatalogNamesEqual(name, "json_array") ||
         CatalogNamesEqual(name, "json_object") || CatalogNamesEqual(name, "json_quote") ||
         CatalogNamesEqual(name, "json_extract") || CatalogNamesEqual(name, "json_insert") ||
         CatalogNamesEqual(name, "json_replace") || CatalogNamesEqual(name, "json_set") ||
         CatalogNamesEqual(name, "json_array_insert") || CatalogNamesEqual(name, "json_remove") ||
         CatalogNamesEqual(name, "json_patch");
}

[[nodiscard]] bool ExpressionMightProduceSubtype(const BoundQueryView& bound_select,
                                                 BoundExpressionId root) {
  std::array<std::uint32_t, 32> inline_stack{};
  std::vector<BoundExpressionId> overflow_stack;
  std::size_t inline_size = 0U;
  const auto push = [&](BoundExpressionId id) {
    if (overflow_stack.empty() && inline_size < inline_stack.size()) {
      inline_stack[inline_size++] = id.value();
    } else {
      overflow_stack.push_back(id);
    }
  };
  const auto empty = [&]() noexcept { return overflow_stack.empty() && inline_size == 0U; };
  const auto pop = [&]() noexcept {
    if (!overflow_stack.empty()) {
      const BoundExpressionId id = overflow_stack.back();
      overflow_stack.pop_back();
      return id;
    }
    return BoundExpressionId{inline_stack[--inline_size]};
  };
  push(root);
  std::size_t visited = 0U;
  constexpr std::size_t kMaxSubtypeWalk = 128U;
  while (!empty()) {
    if (++visited > kMaxSubtypeWalk) {
      return true;
    }
    const BoundExpressionId id = pop();
    if (!IsValidExpressionId(bound_select, id)) {
      continue;
    }
    const auto& payload = bound_select.expression(id).payload;
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      push(alias->target);
    } else if (const auto* collate = std::get_if<BoundCollateExpression>(&payload);
               collate != nullptr) {
      push(collate->operand);
    } else if (const auto* like = std::get_if<BoundLikelihoodExpression>(&payload);
               like != nullptr) {
      push(like->operand);
    } else if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload);
               unary != nullptr && unary->operation == BoundUnaryOperation::Positive) {
      push(unary->operand);
    } else if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
      push(cast->operand);
    } else if (const auto* aff = std::get_if<BoundAffinityExpression>(&payload); aff != nullptr) {
      push(aff->operand);
    } else if (const auto* coal = std::get_if<BoundCoalesceExpression>(&payload); coal != nullptr) {
      for (const BoundExpressionId arg : coal->arguments) {
        push(arg);
      }
    } else if (const auto* cond = std::get_if<BoundConditionalExpression>(&payload);
               cond != nullptr) {
      for (std::size_t i = 1U; i < cond->arguments.size(); i += 2U) {
        push(cond->arguments[i]);
      }
      if (cond->arguments.size() % 2U == 1U) {
        push(cond->arguments.back());
      }
    } else if (const auto* cs = std::get_if<BoundCaseExpression>(&payload); cs != nullptr) {
      for (const BoundCaseBranch& branch : cs->branches) {
        push(branch.then);
      }
      if (cs->else_expression.has_value()) {
        push(*cs->else_expression);
      }
    } else if (const auto* call = std::get_if<BoundScalarCallExpression>(&payload);
               call != nullptr && call->function.value() < bound_select.functions().size()) {
      const BoundScalarFunction& fn = bound_select.functions()[call->function.value()];
      if (!fn.is_builtin || IsSubtypeProducingBuiltin(fn.name)) {
        return true;
      }
      if (CatalogNamesEqual(fn.name, "nullif")) {
        if (!call->arguments.empty()) {
          push(call->arguments.front());
        }
      } else if (CatalogNamesEqual(fn.name, "min") || CatalogNamesEqual(fn.name, "max")) {
        for (const BoundExpressionId arg : call->arguments) {
          push(arg);
        }
      }
    }
  }
  return false;
}

[[nodiscard]] bool ExpressionReferencesSource(const BoundQueryView& bound_select,
                                              BoundSourceId source_id, BoundExpressionId id) {
  bool depends = false;
  auto visitor = [&](BoundSourceId owner) {
    if (owner == source_id) {
      depends = true;
    }
  };
  if (!binder_detail::VisitSourceOwners(bound_select.expressions(), bound_select.source_columns(),
                                        id, CaptureLookup(bound_select), visitor)) {
    return false;
  }
  return depends;
}

void MarkRequiredSourceValues(
    const BoundQueryView& bound_select, BoundSourceId source_id, BoundExpressionId id,
    SmallBitset* columns, bool* rowid,
    std::optional<std::size_t> source_column_begin = std::nullopt,
    const CatalogIndex* covering_index = nullptr,
    std::vector<PhysicalCoveringIndexExpression>* covering_expressions = nullptr) {
  auto visitor = [&](const BoundSourceLeafIdentity& identity, std::optional<BoundExpressionId>) {
    if (identity.source != source_id) {
      return true;
    }
    if (!identity.column.has_value()) {
      *rowid = true;
    } else if (source_column_begin.has_value()) {
      if (identity.column->value() >= *source_column_begin) {
        const std::size_t local_col = identity.column->value() - *source_column_begin;
        if (local_col < columns->size()) {
          columns->Set(local_col);
        }
      }
    } else {
      const auto column = bound_select.source_columns()[identity.column->value()].catalog_column;
      if (column.has_value() && (*column).value < columns->size()) {
        columns->Set((*column).value);
      }
    }
    return true;
  };
  if (covering_index == nullptr) {
    if (!binder_detail::VisitSourceLeaves(bound_select.expressions(), bound_select.source_columns(),
                                          id, CaptureLookup(bound_select),
                                          BoundSourceDependency::Value, visitor)) {
      std::terminate();
    }
    return;
  }
  auto capture_visitor = [&](const BoundQueryCapture& capture) {
    const auto* leaf = std::get_if<BoundSourceCapture>(&capture);
    return leaf == nullptr || visitor(leaf->identity, leaf->value);
  };
  const auto node_visitor =
      [&](BoundExpressionId node_id,
          const BoundExpression& expr) -> binder_detail::ExpressionWalkControl {
    bool candidate_kind = true;
    switch (BoundExpressionKindOf(expr)) {
      case BoundExpressionKind::Literal:
      case BoundExpressionKind::LiteralToken:
      case BoundExpressionKind::Parameter:
      case BoundExpressionKind::CurrentTime:
      case BoundExpressionKind::Column:
      case BoundExpressionKind::RowId:
      case BoundExpressionKind::AliasReference:
      case BoundExpressionKind::Collate:
      case BoundExpressionKind::Subquery:
      case BoundExpressionKind::AggregateCall:
      case BoundExpressionKind::WindowCall:
        candidate_kind = false;
        break;
      default:
        break;
    }
    if (!candidate_kind || ExpressionMightProduceSubtype(bound_select, node_id) ||
        !ExpressionReferencesSource(bound_select, source_id, node_id)) {
      return binder_detail::ExpressionWalkControl::Continue;
    }
    for (std::size_t t = 0U; t < covering_index->key_term_count && t < covering_index->terms.size();
         ++t) {
      const auto* schema_expr = std::get_if<SchemaExpression>(&covering_index->terms[t].target);
      if (schema_expr == nullptr) {
        continue;
      }
      if (BoundExpressionMatchesIndexExpression(bound_select, source_id, covering_index->table,
                                                *schema_expr, node_id,
                                                /*strip_outer_collate=*/false)) {
        if (covering_expressions != nullptr) {
          covering_expressions->push_back(PhysicalCoveringIndexExpression{
              .expression = node_id,
              .field_index = static_cast<std::uint32_t>(t),
          });
        }
        return binder_detail::ExpressionWalkControl::Prune;
      }
    }
    return binder_detail::ExpressionWalkControl::Continue;
  };
  if (!binder_detail::VisitQueryDependencies(
          bound_select.expressions(), bound_select.source_columns(), id,
          CaptureLookup(bound_select), BoundSourceDependency::Value, capture_visitor,
          node_visitor)) {
    std::terminate();
  }
}

[[nodiscard]] LogEst EstimateEqualityPrefixLogEst(
    const BoundQueryView& bound_select, std::span<const PhysicalIndexEquality> equalities,
    std::uint64_t input_rows, std::span<const std::uint64_t> rows_per_prefix = {}) noexcept {
  LogEst estimate = ToLogEst(input_rows);
  LogEst previous_prefix = estimate;
  for (std::size_t equality = 0; equality < equalities.size(); ++equality) {
    const std::size_t prefix = equality + 1U;
    const LogEst next_prefix = prefix < rows_per_prefix.size() ? ToLogEst(rows_per_prefix[prefix])
                                                               : DefaultPrefixLogEst(prefix);
    estimate += next_prefix - previous_prefix;
    previous_prefix = next_prefix;
    if (!equalities[equality].reject_null &&
        IsNullLiteral(bound_select, equalities[equality].key)) {
      estimate += kLogEstScale;
    }
  }
  return estimate;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] LogEst EstimateRangeOutputLogEst(LogEst input, std::uint32_t bound_count) noexcept {
  const auto bounds = static_cast<LogEst>(bound_count);
  const LogEst reduction = (bounds + static_cast<LogEst>(bound_count == 2U)) * kRangeReduction;
  return std::min(input - bounds, std::max(input - reduction, kMinimumRangeOutput));
}

[[nodiscard]] LogEst EstimateIndexOutputLogEst(const BoundQueryView& bound_select,
                                               const CatalogIndex& index,
                                               const IndexCandidateNode& node,
                                               std::uint64_t index_rows) noexcept {
  const std::span<const std::uint64_t> prefixes =
      index.statistics.has_stat1 ? std::span<const std::uint64_t>{index.statistics.rows_per_prefix}
                                 : std::span<const std::uint64_t>{};
  LogEst estimate =
      EstimateEqualityPrefixLogEst(bound_select, node.equalities, index_rows, prefixes);
  if (node.equalities.size() == index.key_term_count && index.unique) {
    const bool only_ordinary_equalities = std::ranges::all_of(
        node.equalities,
        [](const PhysicalIndexEquality& equality) { return equality.reject_null; });
    if (only_ordinary_equalities || index.unique_not_null) {
      estimate = std::min<LogEst>(estimate, 0);
    }
  }

  if (node.range.has_value()) {
    const auto bounds = static_cast<std::uint32_t>(node.range->lower.has_value()) +
                        static_cast<std::uint32_t>(node.range->upper.has_value());
    estimate = EstimateRangeOutputLogEst(estimate, bounds);
  }
  return estimate;
}

[[nodiscard]] bool IsUniqueLookupShortcut(const BoundQueryView& bound_select,
                                          const IndexCandidateNode& node) noexcept {
  return bound_select.catalog()->index(node.index).key_term_count <= kShortcutIndexTermLimit &&
         IsOneRowIndexLookup(bound_select, node);
}

void ComputeIndexSubsetSummary(WhereLoopHeader& header, const IndexCandidatePlan& index) noexcept {
  header.set_flag(WhereLoopHeader::kFlagSubsetHasIn, IndexHasInSource(index.node));
  header.subset_term_mask = 0U;
  header.subset_term_count = 0U;
  header.set_flag(WhereLoopHeader::kFlagSubsetOverflow, false);
  if (index.selected_terms.size() <= 64U) [[likely]] {
    const std::uint64_t mask = index.selected_terms.inline_bits();
    header.subset_term_mask = mask;
    header.subset_term_count = static_cast<std::uint16_t>(std::popcount(mask));
  } else {
    bool overflow = false;
    index.selected_terms.ForEachSet([&](std::size_t term) noexcept {
      ++header.subset_term_count;
      if (term < 64U) {
        header.subset_term_mask |= (std::uint64_t{1} << term);
      } else {
        overflow = true;
      }
    });
    header.set_flag(WhereLoopHeader::kFlagSubsetOverflow, overflow);
  }
  header.set_flag(WhereLoopHeader::kFlagSubsetReady, true);
}

[[nodiscard]] bool LoopIsCheaperProperSubset(const WhereLoopHeader& left,
                                             const IndexCandidatePlan* left_index,
                                             const WhereLoopHeader& right,
                                             const IndexCandidatePlan* right_index) noexcept {
  if (left.subset_has_in_source() != right.subset_has_in_source()) {
    return false;
  }
  const auto& left_cost = left.cost;
  const auto& right_cost = right.cost;
  if (left_cost.run_log_est > right_cost.run_log_est &&
      left_cost.output_log_est > right_cost.output_log_est) {
    return false;
  }
  if (left.index_value == right.index_value &&
      left.equality_term_count < right.equality_term_count &&
      !(left.covering() && !right.covering())) {
    return true;
  }
  if (left.covering() && !right.covering()) {
    return false;
  }
  if (left.subset_summary_ready() && right.subset_summary_ready() &&
      !left.subset_summary_overflow() && !right.subset_summary_overflow()) [[likely]] {
    return left.subset_term_count < right.subset_term_count &&
           (left.subset_term_mask & right.subset_term_mask) == left.subset_term_mask;
  }
  if (LoopTermCount(left) >= LoopTermCount(right) || left_index == nullptr ||
      right_index == nullptr) {
    return false;
  }
  return left_index->selected_terms.SubsetOf(right_index->selected_terms);
}

void AdjustLoopSubsetCost(const WhereLoopTable& loops, WhereLoopHeader& candidate,
                          const IndexCandidatePlan* candidate_index) noexcept {
  if (candidate.kind != PhysicalAccessKind::IndexScan || candidate_index == nullptr) {
    return;
  }
  ComputeIndexSubsetSummary(candidate, *candidate_index);
  const std::size_t n = loops.size();
  const WhereLoopHeader* const hdrs = loops.headers.data();
  for (std::size_t i = 0U; i < n; ++i) {
    const WhereLoopHeader& loop = hdrs[i];
    if (loop.source_position != candidate.source_position ||
        loop.kind != PhysicalAccessKind::IndexScan) {
      continue;
    }
    const IndexCandidatePlan* loop_index = nullptr;
    if (loop.subset_summary_overflow() || candidate.subset_summary_overflow()) [[unlikely]] {
      loop_index = std::get_if<IndexCandidatePlan>(loops.payload_ptr(i));
    }
    auto& cost = candidate.cost;
    if (LoopIsCheaperProperSubset(loop, loop_index, candidate, candidate_index)) {
      cost.run_log_est = std::min(cost.run_log_est, loop.cost.run_log_est);
      cost.output_log_est = std::min(cost.output_log_est, loop.cost.output_log_est - 1);
    } else if (LoopIsCheaperProperSubset(candidate, candidate_index, loop, loop_index)) {
      cost.run_log_est = std::max(cost.run_log_est, loop.cost.run_log_est);
      cost.output_log_est = std::max(cost.output_log_est, loop.cost.output_log_est + 1);
    }
  }
}

[[nodiscard]] std::optional<std::size_t> FindLesserLoop(std::span<const WhereLoopHeader> loops,
                                                        const WhereLoopHeader& candidate,
                                                        std::size_t start = 0U) noexcept {
  const std::size_t n = loops.size();
  const WhereLoopHeader* const hdrs = loops.data();
  for (std::size_t index = start; index < n; ++index) {
    const WhereLoopHeader& loop = hdrs[index];
    if (loop.source_position != candidate.source_position ||
        loop.sort_index != candidate.sort_index) {
      continue;
    }
    const auto& old = loop.cost;
    const auto& next = candidate.cost;
    const bool candidate_dependencies =
        (loop.prerequisites & candidate.prerequisites) == candidate.prerequisites;
    if (loop.kind == PhysicalAccessKind::AutomaticIndex &&
        candidate.kind == PhysicalAccessKind::IndexScan && candidate.equality_term_count != 0U &&
        candidate_dependencies) {
      return index;
    }
    if ((loop.prerequisites & candidate.prerequisites) == loop.prerequisites &&
        old.setup_log_est <= next.setup_log_est && old.run_log_est <= next.run_log_est &&
        old.output_log_est <= next.output_log_est) {
      return std::nullopt;
    }
    if (candidate_dependencies && old.setup_log_est >= next.setup_log_est &&
        old.run_log_est >= next.run_log_est && old.output_log_est >= next.output_log_est) {
      return index;
    }
  }
  return n;
}

[[nodiscard]] RequiredSourceValues DiscoverRequiredSourceValuesImpl(
    const BoundQueryView& bound_select, BoundSourceId source_id, std::size_t column_count,
    std::optional<std::size_t> source_column_begin, std::span<const ReadPredicateTerm> predicates,
    const SmallBitset& selected_terms, const BoundSelectCore* select_core,
    const CatalogIndex* covering_index,
    std::vector<PhysicalCoveringIndexExpression>* covering_expressions) {
  RequiredSourceValues required{.columns = SmallBitset{column_count}};
  SmallBitset& required_columns = required.columns;
  bool& required_rowid = required.rowid;
  const auto mark = [&](BoundExpressionId expr) {
    MarkRequiredSourceValues(bound_select, source_id, expr, &required_columns, &required_rowid,
                             source_column_begin, covering_index, covering_expressions);
  };
  const bool joined = select_core != nullptr && select_core->table_sources.size() > 1U;
  for (std::size_t index_value = 0; index_value < predicates.size(); ++index_value) {
    if (index_value >= selected_terms.size() || !selected_terms.Test(index_value)) {
      mark(predicates[index_value].predicate);
    }
  }
  if (joined) {
    for (const BoundTableSource& source : select_core->table_sources) {
      for (const BoundVirtualArgument& arg : source.virtual_arguments()) {
        mark(arg.expression);
      }
      if (const std::optional<BoundExpressionId> on_expr = source.on; on_expr.has_value()) {
        mark(*on_expr);
      }
    }
    if (select_core->where.has_value()) {
      mark(*select_core->where);
    }
  }
  if (select_core != nullptr && select_core->aggregate.has_value()) {
    const BoundAggregateProgram& aggregate = *select_core->aggregate;
    if (aggregate.group_by.empty()) {
      for (const BoundAggregateInvocationId id : aggregate.invocations) {
        const BoundAggregateInvocation& invocation =
            bound_select.aggregate_invocations()[id.value()];
        for (const BoundExpressionId argument : invocation.arguments) {
          mark(argument);
        }
        if (invocation.filter.has_value()) {
          mark(*invocation.filter);
        }
        if (bound_select.aggregate_functions()[invocation.function.value()].extremum ==
            BoundAggregateExtremumKind::None) {
          for (const BoundOrderingTerm& term : invocation.order_by) {
            mark(term.expression);
          }
        }
      }
    } else {
      for (const BoundExpressionId expression : aggregate.source_leaves) {
        mark(expression);
      }
    }
    for (const BoundExpressionId expression : aggregate.representative_leaves) {
      mark(expression);
    }
  } else if (BoundQueryRequiresResultValues(bound_select.query(), bound_select.expressions())) {
    const std::span<const BoundResultColumn> results =
        select_core != nullptr ? std::span<const BoundResultColumn>{select_core->result_columns}
                               : bound_select.result_columns();
    for (const BoundResultColumn& result : results) {
      mark(result.expression);
    }
  }
  if (select_core == nullptr || !select_core->aggregate.has_value() || joined) {
    for (const BoundOrderingTerm& ordering : bound_select.order_by()) {
      mark(ordering.expression);
    }
  }
  return required;
}

}  // namespace

std::uint64_t DerivedTableRowSize(const CatalogTable& table) noexcept {
  if (table.derived_row_size != 0U) [[likely]] {
    return table.derived_row_size;
  }
  std::uint64_t units = 0;
  for (const CatalogColumn& column : table.columns) {
    units = SaturatingAdd(units, AffinityWidthUnits(column.affinity));
  }
  if (!table.rowid_alias.has_value()) {
    units = SaturatingAdd(units, 1);
  }
  return SaturatingMultiply(units, 4);
}

std::uint64_t DerivedIndexRowSize(const CatalogSnapshot& catalog,
                                  const CatalogIndex& index) noexcept {
  if (index.derived_row_size != 0U) [[likely]] {
    return index.derived_row_size;
  }
  const CatalogTable& table = catalog.table(index.table);
  std::uint64_t units = 0;
  for (const CatalogIndexTerm& term : index.terms) {
    if (const auto* column = std::get_if<ColumnId>(&term.target);
        column != nullptr && column->value < table.columns.size()) {
      units = SaturatingAdd(units, AffinityWidthUnits(table.columns[column->value].affinity));
    } else if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
      units = SaturatingAdd(units, 1);
    } else {
      units = SaturatingAdd(units, 5);
    }
  }
  return SaturatingMultiply(units, 4);
}

bool IsSupportedIndexShape(const BoundQueryView& bound_select, const CatalogTable& table,
                           const CatalogIndex& index) noexcept {
  if (index.standard_builtin_shape && bound_select.has_all_core_collations()) [[likely]] {
    return true;
  }
  if (index.key_term_count == 0U ||
      index.key_term_count > std::numeric_limits<std::uint32_t>::max() ||
      index.terms.size() > std::numeric_limits<std::uint32_t>::max()) {
    return false;
  }
  if (table.without_rowid) {
    if (index.key_term_count > index.terms.size()) {
      return false;
    }
  } else {
    if (index.key_term_count >= index.terms.size() ||
        index.terms.size() != index.key_term_count + 1U ||
        !std::holds_alternative<RowIdIndexTerm>(index.terms.back().target)) {
      return false;
    }
  }
  for (std::size_t term_index = 0; term_index < index.terms.size(); ++term_index) {
    const CatalogIndexTerm& term = index.terms[term_index];
    if (!IsRegisteredCollation(bound_select, term.collation_name)) {
      return false;
    }
    if (term_index < index.key_term_count) {
      if (const auto* column = std::get_if<ColumnId>(&term.target); column != nullptr) {
        if (column->value >= table.columns.size() || table.columns[column->value].is_virtual()) {
          return false;
        }
      } else if (!std::holds_alternative<SchemaExpression>(term.target)) {
        return false;
      }
    } else if (table.without_rowid) {
      const auto* column = std::get_if<ColumnId>(&term.target);
      if (column == nullptr || column->value >= table.columns.size() ||
          table.columns[column->value].is_virtual()) {
        return false;
      }
    }
  }
  return true;
}

RequiredSourceValues DiscoverRequiredSourceValues(const BoundQueryView& bound_select,
                                                  BoundSourceId source_id,
                                                  const CatalogTable& table,
                                                  std::span<const ReadPredicateTerm> predicates,
                                                  const SmallBitset& selected_terms,
                                                  const BoundSelectCore* select_core) {
  return DiscoverRequiredSourceValuesImpl(bound_select, source_id, table.columns.size(),
                                          std::nullopt, predicates, selected_terms, select_core,
                                          nullptr, nullptr);
}

RequiredSourceValues DiscoverRequiredSubqueryValues(const BoundQueryView& bound_select,
                                                    const BoundTableSource& source,
                                                    std::span<const ReadPredicateTerm> predicates,
                                                    const SmallBitset& selected_terms,
                                                    const BoundSelectCore* select_core) {
  return DiscoverRequiredSourceValuesImpl(bound_select, source.id, source.source_column_count,
                                          source.source_column_begin, predicates, selected_terms,
                                          select_core, nullptr, nullptr);
}

bool IsCoveringIndex(const BoundQueryView& bound_select, BoundSourceId source_id,
                     const CatalogTable& table, const CatalogIndex& index,
                     std::span<const ReadPredicateTerm> predicates,
                     const SmallBitset& selected_terms, const BoundSelectCore* select_core,
                     std::vector<PhysicalCoveringIndexExpression>* covering_expressions,
                     bool allow_expr_substitution,
                     const RequiredSourceValues* precomputed_required) {
  if (covering_expressions != nullptr) {
    covering_expressions->clear();
  }
  if (index.can_use_fast_cover_mask && precomputed_required != nullptr &&
      selected_terms.NoneSet()) {
    return (precomputed_required->columns.inline_bits() & ~index.covered_column_mask_64) == 0U &&
           (!precomputed_required->rowid || index.covers_rowid);
  }
  const bool has_expr_term =
      allow_expr_substitution &&
      (index.can_use_fast_cover_mask
           ? false
           : std::ranges::any_of(index.terms, [](const CatalogIndexTerm& term) {
               return std::holds_alternative<SchemaExpression>(term.target);
             }));
  std::vector<PhysicalCoveringIndexExpression> matched_exprs;
  std::optional<RequiredSourceValues> computed_required;
  const RequiredSourceValues* required_ptr =
      (!has_expr_term && precomputed_required != nullptr && selected_terms.NoneSet())
          ? precomputed_required
          : nullptr;
  if (required_ptr == nullptr) {
    computed_required = DiscoverRequiredSourceValuesImpl(
        bound_select, source_id, table.columns.size(), std::nullopt, predicates, selected_terms,
        select_core, has_expr_term ? &index : nullptr, has_expr_term ? &matched_exprs : nullptr);
    required_ptr = &*computed_required;
  }
  const RequiredSourceValues& required = *required_ptr;
  if (index.can_use_fast_cover_mask) {
    return (required.columns.inline_bits() & ~index.covered_column_mask_64) == 0U &&
           (!required.rowid || index.covers_rowid);
  }
  SmallBitset covered_columns{table.columns.size()};
  bool covered_rowid = false;
  for (const CatalogIndexTerm& term : index.terms) {
    if (const auto* column = std::get_if<ColumnId>(&term.target);
        column != nullptr && column->value < covered_columns.size()) {
      covered_columns.Set(column->value);
    } else if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
      covered_rowid = true;
    }
  }
  if (table.rowid_alias.has_value() && covered_rowid) {
    covered_columns.Set(table.rowid_alias->value);
  }
  if (!required.columns.SubsetOf(covered_columns)) {
    return false;
  }
  if (required.rowid && !covered_rowid) {
    return false;
  }
  if (covering_expressions != nullptr && !matched_exprs.empty()) {
    std::ranges::sort(matched_exprs);
    const auto dup = std::ranges::unique(matched_exprs);
    matched_exprs.erase(dup.begin(), dup.end());
    *covering_expressions = std::move(matched_exprs);
  }
  return true;
}

LogEst DefaultPrefixLogEst(std::size_t equality_count) noexcept {
  constexpr std::array<LogEst, 6> kDefaults{33, 32, 30, 28, 26, 23};
  return kDefaults[std::min(equality_count, kDefaults.size()) - 1U];
}

std::uint64_t IndexCardinality(const CatalogIndex& index, std::uint64_t table_rows) noexcept {
  if (index.statistics.has_stat1 && !index.statistics.rows_per_prefix.empty()) {
    return index.statistics.rows_per_prefix.front();
  }
  if (index.partial_predicate.has_value()) {
    return std::max<std::uint64_t>(1U, table_rows / 4U);
  }
  return table_rows;
}

AccessPathCost ScanCost(std::uint64_t rows) noexcept {
  const LogEst output = ToLogEst(rows);
  return AccessPathCost{
      .run_log_est = output + kTableScanCostBias,
      .output_log_est = output,
  };
}

AccessPathCost RowIdCost(std::uint64_t rows, bool shortcut) noexcept {
  return AccessPathCost{
      .run_log_est = shortcut ? kRowIdShortcutCost
                              : AddLogEst(LogEstLogarithm(ToLogEst(rows)), kTableScanCostBias),
      .output_log_est = shortcut ? kShortcutOutput : 0,
  };
}

bool IsOneRowIndexLookup(const BoundQueryView& bound_select,
                         const IndexCandidateNode& node) noexcept {
  if (IndexHasInSource(node)) {
    return false;
  }
  const CatalogIndex& index = bound_select.catalog()->index(node.index);
  return index.unique && node.equalities.size() == index.key_term_count &&
         std::ranges::all_of(node.equalities, [&](const PhysicalIndexEquality& equality) {
           return equality.reject_null ||
                  (index.unique_not_null && !IsNullLiteral(bound_select, equality.key));
         });
}

IndexCostContext MakeIndexCostContext(const CatalogSnapshot& catalog, const CatalogIndex& index,
                                      const SourceInfo& source) noexcept {
  const std::uint64_t index_rows = IndexCardinality(index, source.estimated_rows);
  const std::uint64_t row_size = index.statistics.average_row_size.value_or(
      index.derived_row_size != 0U ? index.derived_row_size : DerivedIndexRowSize(catalog, index));
  const LogEst table_width = source.estimated_row_size_log_est;
  return IndexCostContext{
      .index_rows = index_rows,
      .index_rows_log = ToLogEst(index_rows),
      .width_cost = kIndexScanCostBase + (kIndexWidthCostScale * ToLogEst(row_size)) / table_width,
  };
}

AccessPathCandidate PublishIndexCandidateWithContext(
    const BoundQueryView& bound_select, const CatalogIndex& index, const IndexCostContext& ctx,
    const IndexCandidatePlan& plan, bool allow_shortcut,
    std::optional<LogEst> output_estimate) noexcept {
  LogEst output = output_estimate.has_value()
                      ? *output_estimate
                      : EstimateIndexOutputLogEst(bound_select, index, plan.node, ctx.index_rows);
  LogEst in_keys_log = 0;
  bool has_in_source = false;
  for (const PhysicalIndexEquality& equality : plan.node.equalities) {
    if (equality.in_source.has_value()) {
      has_in_source = true;
      in_keys_log = EstimateInKeyCountLogEst(bound_select, *equality.in_source);
      break;
    }
  }
  const bool constrained = !plan.node.equalities.empty() || plan.node.range.has_value();
  if (has_in_source && !output_estimate.has_value()) {
    output = std::min(ctx.index_rows_log, output + in_keys_log);
  }
  LogEst setup = has_in_source ? (in_keys_log + kLogEstScale) : 0;
  LogEst run = output + ctx.width_cost;
  if (constrained) {
    run = AddLogEst(LogEstLogarithm(ctx.index_rows_log) + in_keys_log, run);
  }
  if (plan.node.like_blob_fallback) {
    run += 3;
  }
  if (!plan.node.covering) {
    run = AddLogEst(run, output + kTableScanCostBias);
  }
  if (allow_shortcut && !has_in_source && !plan.node.like_blob_fallback &&
      IsUniqueLookupShortcut(bound_select, plan.node)) {
    run = kUniqueShortcutCost;
    output = kShortcutOutput;
    setup = 0;
  }
  return AccessPathCandidate{
      .kind = PhysicalAccessKind::IndexScan,
      .cost =
          AccessPathCost{
              .setup_log_est = setup,
              .run_log_est = run,
              .output_log_est = output,
          },
      .index = plan.node.index,
      .covering = plan.node.covering,
      .equality_term_count = static_cast<std::uint32_t>(plan.node.equalities.size()),
      .range_bound_count = static_cast<std::uint32_t>(
          plan.node.range.has_value()
              ? static_cast<std::size_t>(plan.node.range->lower.has_value()) +
                    static_cast<std::size_t>(plan.node.range->upper.has_value())
              : 0U),
  };
}

AccessPathCandidate PublishIndexCandidate(const BoundQueryView& bound_select,
                                          const SourceInfo& source, const IndexCandidatePlan& plan,
                                          bool allow_shortcut,
                                          std::optional<LogEst> output_estimate) noexcept {
  const CatalogSnapshot& catalog = *bound_select.catalog();
  const CatalogIndex& index = catalog.index(plan.node.index);
  return PublishIndexCandidateWithContext(bound_select, index,
                                          MakeIndexCostContext(catalog, index, source), plan,
                                          allow_shortcut, output_estimate);
}

bool PreferCandidate(const AccessPathCandidate& candidate,
                     const AccessPathCandidate& selected) noexcept {
  return candidate.cost.run_log_est < selected.cost.run_log_est ||
         (candidate.cost.run_log_est == selected.cost.run_log_est &&
          candidate.cost.output_log_est < selected.cost.output_log_est);
}

bool PayloadUsesTerm(const ReadAccessPayload& payload, std::size_t term) noexcept {
  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&payload)) {
    return rowid->selected_term == term;
  }
  if (const auto* range = std::get_if<RowIdRangeCandidatePlan>(&payload)) {
    return term < range->selected_terms.size() && range->selected_terms.Test(term);
  }
  if (const auto* index = std::get_if<IndexCandidatePlan>(&payload)) {
    return term < index->selected_terms.size() && index->selected_terms.Test(term);
  }
  if (const auto* automatic = std::get_if<AutomaticCandidatePlan>(&payload)) {
    return term < automatic->selected_terms.size() && automatic->selected_terms.Test(term);
  }
  if (const auto* vtab = std::get_if<VirtualTableCandidatePlan>(&payload)) {
    return term < vtab->selected_terms.size() && vtab->selected_terms.Test(term);
  }
  return false;
}

bool LoopUsesTerm(const WhereLoopTable& loops, WhereLoopId loop, std::size_t term) noexcept {
  const ReadAccessPayload* payload = loops.payload_ptr(loop.value);
  return payload != nullptr && PayloadUsesTerm(*payload, term);
}

std::size_t LoopTermCount(const WhereLoopHeader& header) noexcept {
  return header.kind == PhysicalAccessKind::RowIdLookup
             ? 1U
             : static_cast<std::size_t>(header.equality_term_count) + header.range_bound_count;
}

WhereLoopAcceptance TryAcceptWhereLoop(WhereLoopState& plan, const WhereLoopTable& loops,
                                       WhereLoopHeader& candidate,
                                       const IndexCandidatePlan* candidate_index,
                                       std::size_t& budget) {
  if (budget == 0U) {
    plan.search_limited = true;
    return WhereLoopAcceptance{.status = WhereLoopAcceptStatus::BudgetExhausted};
  }
  --budget;
  AdjustLoopSubsetCost(loops, candidate, candidate_index);
  const auto slot = FindLesserLoop(loops.headers.span(), candidate);
  if (!slot.has_value()) {
    return WhereLoopAcceptance{.status = WhereLoopAcceptStatus::Dominated};
  }
  return WhereLoopAcceptance{.status = WhereLoopAcceptStatus::Accepted, .slot = *slot};
}

void CommitWhereLoop(WhereLoopTable& loops, std::size_t slot, const WhereLoopHeader& candidate) {
  if (slot == loops.headers.size()) {
    loops.headers.push_back(candidate);
    return;
  }
  loops.headers[slot] = candidate;
  std::size_t tail = slot + 1U;
  while (tail < loops.headers.size()) {
    const auto superseded = FindLesserLoop(loops.headers.span(), loops.headers[slot], tail);
    if (!superseded.has_value() || *superseded == loops.headers.size()) {
      break;
    }
    tail = *superseded;
    const std::size_t move_count = loops.headers.size() - tail - 1U;
    if (move_count != 0U) {
      std::memmove(loops.headers.data() + tail, loops.headers.data() + tail + 1U,
                   move_count * sizeof(WhereLoopHeader));
    }
    loops.headers.pop_back();
  }
}

bool InsertWhereLoopHeaderOnly(WhereLoopState& plan, WhereLoopTable& loops,
                               WhereLoopHeader candidate, std::size_t& budget) {
  const WhereLoopAcceptance accepted = TryAcceptWhereLoop(plan, loops, candidate, nullptr, budget);
  if (accepted.status == WhereLoopAcceptStatus::BudgetExhausted) {
    return false;
  }
  if (accepted.status == WhereLoopAcceptStatus::Dominated) {
    return true;
  }
  candidate.payload_index = WhereLoopHeader::kNoPayload;
  CommitWhereLoop(loops, accepted.slot, candidate);
  return true;
}

bool InsertWhereLoopPayload(WhereLoopState& plan, WhereLoopTable& loops, WhereLoopHeader candidate,
                            WhereLoopColdPayload&& payload, std::size_t& budget) {
  const auto* idx_plan = std::get_if<IndexCandidatePlan>(&payload.payload);
  const WhereLoopAcceptance accepted = TryAcceptWhereLoop(plan, loops, candidate, idx_plan, budget);
  if (accepted.status == WhereLoopAcceptStatus::BudgetExhausted) {
    return false;
  }
  if (accepted.status == WhereLoopAcceptStatus::Dominated) {
    return true;
  }
  if (accepted.slot < loops.headers.size() && loops.headers[accepted.slot].has_payload()) {
    const std::uint32_t reuse_idx = loops.headers[accepted.slot].payload_index;
    loops.payloads[reuse_idx] = std::move(payload);
    candidate.payload_index = reuse_idx;
  } else {
    candidate.payload_index = loops.StorePayload(std::move(payload));
  }
  CommitWhereLoop(loops, accepted.slot, candidate);
  return true;
}

bool InsertWhereLoopIndexCopy(WhereLoopState& plan, WhereLoopTable& loops,
                              WhereLoopHeader candidate, const IndexCandidatePlan& index_plan,
                              std::size_t& budget) {
  const WhereLoopAcceptance accepted =
      TryAcceptWhereLoop(plan, loops, candidate, &index_plan, budget);
  if (accepted.status == WhereLoopAcceptStatus::BudgetExhausted) {
    return false;
  }
  if (accepted.status == WhereLoopAcceptStatus::Dominated) {
    return true;
  }
  if (accepted.slot < loops.headers.size() && loops.headers[accepted.slot].has_payload()) {
    const std::uint32_t reuse_idx = loops.headers[accepted.slot].payload_index;
    WhereLoopColdPayload& dst = loops.payloads[reuse_idx];
    dst.virtual_table.reset();
    dst.payload.emplace<IndexCandidatePlan>(index_plan);
    candidate.payload_index = reuse_idx;
  } else {
    candidate.payload_index = loops.EmplacePayload<IndexCandidatePlan>(index_plan);
  }
  CommitWhereLoop(loops, accepted.slot, candidate);
  return true;
}

bool IsJoinBarrier(SourceJoinKind join) noexcept {
  return join == SourceJoinKind::Cross || SourceJoinPreservesLeft(join) ||
         SourceJoinPreservesRight(join);
}

std::size_t ComputePathWidth(WhereLoopState& plan, WhereLoopTable& loops,
                             const BoundSelectCore& core) {
  constexpr std::size_t kGeneralPaths = 12;
  constexpr std::size_t kStarPaths = 18;
  const std::size_t count = core.table_sources.size();
  const auto joins = plan.JoinKinds(count);
  if (count <= 1U) {
    return 1;
  }
  if (count == 2U) {
    return 5;
  }
  if (count == 3U) {
    return 6;
  }
  SourceMask self_joins = 0;
  std::size_t start = 0;
  for (std::size_t fact = 0; fact < count; ++fact) {
    const auto& fact_source = core.table_sources[fact];
    const SourceMask fact_mask = SourceBit(fact);
    if (IsJoinBarrier(joins[fact])) {
      if (fact + 3U > count) {
        break;
      }
      while (start < loops.size() && loops.headers[start].source_position <= fact) {
        ++start;
      }
    }
    SourceMask dimensions = 0;
    std::size_t dimension_count = 0;
    for (std::size_t index = start; index < loops.size(); ++index) {
      const WhereLoopHeader& loop = loops.headers[index];
      const auto& source = core.table_sources[loop.source_position];
      if (IsJoinBarrier(joins[loop.source_position])) {
        break;
      }
      const SourceMask mask = SourceBit(loop.source_position);
      if ((loop.prerequisites & fact_mask) != 0U && (mask & dimensions) == 0U &&
          (mask & self_joins) == 0U) {
        if (source.kind == fact_source.kind && source.table == fact_source.table &&
            source.subquery == fact_source.subquery) {
          self_joins |= fact_mask;
        } else {
          ++dimension_count;
          dimensions |= mask;
        }
      }
    }
    if (dimension_count <= 2U) {
      continue;
    }
    plan.star_used = true;
    LogEst maximum = std::numeric_limits<LogEst>::lowest();
    for (std::size_t index = start; index < loops.size(); ++index) {
      const WhereLoopHeader& loop = loops.headers[index];
      if (loop.source_position > fact) {
        break;
      }
      if (loop.source_position == fact) {
        maximum = std::max(maximum, loop.cost.run_log_est);
      }
    }
    if (maximum < std::numeric_limits<LogEst>::max()) {
      ++maximum;
    }
    for (std::size_t index = start; index < loops.size(); ++index) {
      WhereLoopHeader& loop = loops.headers[index];
      if ((SourceBit(loop.source_position) & dimensions) != 0U && LoopTermCount(loop) == 0U) {
        loop.cost.run_log_est = std::max(loop.cost.run_log_est, maximum);
      }
    }
  }
  return plan.star_used ? kStarPaths : kGeneralPaths;
}

bool LoopIsNoBetter(const BoundQueryView& bound, const WhereLoopHeader& candidate,
                    const WhereLoopHeader& baseline) noexcept {
  if (candidate.kind != PhysicalAccessKind::IndexScan ||
      baseline.kind != PhysicalAccessKind::IndexScan) {
    return true;
  }
  const auto width = [&](const WhereLoopHeader& loop) {
    const auto& index = bound.catalog()->index(IndexId{loop.index_value});
    return ToLogEst(index.statistics.average_row_size.value_or(
        index.derived_row_size != 0U ? index.derived_row_size
                                     : DerivedIndexRowSize(*bound.catalog(), index)));
  };
  return width(candidate) >= width(baseline);
}

bool IndexAffinityMatches(TypeAffinity comparison, TypeAffinity column) noexcept {
  if (comparison == TypeAffinity::Text) {
    return column == TypeAffinity::Text;
  }
  return !IsNumericIndexAffinity(comparison) || IsNumericIndexAffinity(column);
}

TypeAffinity IndexProbeAffinity(const BoundQueryView& bound, BoundExpressionId key,
                                TypeAffinity column) noexcept {
  const TypeAffinity operand = bound.expression(key).properties.affinity;
  if (operand != TypeAffinity::None && column != TypeAffinity::None) {
    return IsNumericIndexAffinity(operand) || IsNumericIndexAffinity(column) ? TypeAffinity::Numeric
                                                                             : TypeAffinity::Blob;
  }
  return operand == TypeAffinity::None ? column : operand;
}

bool IsSmallIntegerKey(const BoundQueryView& bound, BoundExpressionId key) {
  key = TransparentPredicateId(bound, key);
  if (const auto* unary = std::get_if<BoundUnaryExpression>(&bound.expression(key).payload);
      unary != nullptr && (unary->operation == BoundUnaryOperation::Positive ||
                           unary->operation == BoundUnaryOperation::Negative)) {
    key = TransparentPredicateId(bound, unary->operand);
  }
  if (std::holds_alternative<BoundLiteralTokenExpression>(bound.expression(key).payload)) {
    const auto value = BoundExpressionIntegerLiteralValue(bound.expressions(), key);
    return value.has_value() && *value >= -1 && *value <= 1;
  }
  const auto* literal = std::get_if<BoundLiteralExpression>(&bound.expression(key).payload);
  if (literal == nullptr || literal->value.type() != SqlValueType::Integer) {
    return false;
  }
  const auto integer = literal->value.integer_value();
  if (!integer.has_value()) {
    return false;
  }
  const auto value = *integer;
  return value >= -1 && value <= 1;
}

bool HasMinMaxOrder(const BoundQueryView& bound, const BoundSelectCore& core) {
  if (!core.aggregate.has_value()) {
    return false;
  }
  const auto& aggregate = *core.aggregate;
  if (!aggregate.group_by.empty()) {
    return true;
  }
  if (aggregate.having.has_value() || aggregate.invocations.size() != 1U) {
    return false;
  }
  const auto& invocation = bound.aggregate_invocations()[aggregate.invocations[0].value()];
  return !invocation.distinct && invocation.order_by.empty() && !invocation.filter.has_value() &&
         invocation.arguments.size() == 1U &&
         bound.aggregate_functions()[invocation.function.value()].extremum !=
             BoundAggregateExtremumKind::None;
}

bool RequestsInputDistinct(const BoundQueryView& bound, const BoundSelectCore& core,
                           std::size_t ordered_terms) noexcept {
  if (core.aggregate.has_value()) {
    const auto& invocations = core.aggregate->invocations;
    return invocations.size() == 1U &&
           bound.aggregate_invocations()[invocations[0].value()].distinct;
  }
  return core.quantifier == SelectQuantifier::Distinct && ordered_terms <= kMaximumOrderedTerms &&
         BoundQueryRequiresResultValues(bound.query(), bound.expressions());
}

namespace {

[[nodiscard]] std::optional<InListConstraint> ExtractExpressionInListConstraint(
    const BoundQueryView& bound, const BoundSelectCore& core, std::size_t source_position,
    TableId table_id, const SchemaExpression& schema_expr, BoundExpressionId predicate) {
  const BoundExpressionId transparent = TransparentPredicateId(bound, predicate);
  if (!IsValidExpressionId(bound, transparent)) {
    return std::nullopt;
  }
  const auto* in = std::get_if<BoundInExpression>(&bound.expression(transparent).payload);
  if (in == nullptr || in->negated) {
    return std::nullopt;
  }
  const BoundSourceId source_id = core.table_sources[source_position].id;
  if (!BoundExpressionMatchesIndexExpression(bound, source_id, table_id, schema_expr,
                                             in->operand)) {
    return std::nullopt;
  }
  auto built = BuildInListConstraintFromBoundIn(
      nullptr, bound, core,
      LoopColumnReference{.source_position = static_cast<std::uint32_t>(source_position)}, *in);
  return built.has_value() ? std::move(*built) : std::nullopt;
}

}  // namespace

std::vector<LoopConstraintMatch> CollectExpressionIndexMatches(
    const BoundQueryView& bound, const BoundSelectCore& core, std::span<const SourceJoinKind> joins,
    std::span<const ReadPredicateTerm> terms, std::size_t source_position,
    const CatalogIndexTerm& index_term, SourceMask available) {
  std::vector<LoopConstraintMatch> matches;
  const auto& decl = core.table_sources[source_position];
  const TableId table_id = AssumePresent(decl.table);
  const CatalogTable& table = bound.catalog()->table(table_id);
  const auto& schema_expr = std::get<SchemaExpression>(index_term.target);
  const TypeAffinity term_affinity = IndexTermAffinity(*bound.catalog(), table, index_term);
  const SourceMask self_bit = SourceBit(source_position);
  const auto try_cmp = [&](std::size_t term_index, bool commuted) {
    const auto& term = terms[term_index];
    const auto& comparison = *term.comparison;
    const BoundExpressionId lhs = commuted ? comparison.right : comparison.left;
    if (!BoundExpressionMatchesIndexExpression(bound, decl.id, table_id, schema_expr, lhs)) {
      return;
    }
    const auto operation =
        commuted ? ReverseComparison(comparison.comparison) : comparison.comparison;
    IndexConstraintMatch constraint{
        .key = commuted ? comparison.left : comparison.right,
        .predicate = term.predicate,
        .conjunct_position = term.conjunct_position,
    };
    switch (operation) {
      case SqlComparison::Equal:
        break;
      case SqlComparison::Is:
        constraint.reject_null = false;
        break;
      case SqlComparison::Greater:
      case SqlComparison::GreaterEqual:
        constraint.kind = IndexConstraintKind::Lower;
        constraint.inclusive = operation == SqlComparison::GreaterEqual;
        break;
      case SqlComparison::Less:
      case SqlComparison::LessEqual:
        constraint.kind = IndexConstraintKind::Upper;
        constraint.inclusive = operation == SqlComparison::LessEqual;
        break;
      case SqlComparison::NotEqual:
      case SqlComparison::IsNot:
        return;
    }
    const SourceMask prereqs =
        (commuted ? term.left_prerequisites : term.right_prerequisites) | term.key_floor;
    if ((prereqs & ~available) != 0U || (prereqs & self_bit) != 0U ||
        !ConstraintCompatibleWithSource(core, source_position, joins, term)) {
      return;
    }
    const bool null_test = !constraint.reject_null && IsNullLiteral(bound, constraint.key);
    if (!null_test && (!IndexAffinityMatches(comparison.affinity, term_affinity) ||
                       !CatalogNamesEqual(bound.collations()[comparison.collation.value()].name,
                                          index_term.collation_name))) {
      return;
    }
    matches.push_back(LoopConstraintMatch{
        .constraint = std::move(constraint),
        .term = term_index,
        .prerequisites = prereqs,
    });
  };
  const bool outer_in_barrier = SourceJoinPreservesLeft(joins[source_position]) ||
                                SourceJoinPreservesRight(joins[source_position]) ||
                                SourceIsLeftOfRightJoin(joins, source_position);
  for (std::size_t term_index = 0U; term_index < terms.size(); ++term_index) {
    const auto& term = terms[term_index];
    if (term.comparison != nullptr) {
      try_cmp(term_index, false);
      try_cmp(term_index, true);
      continue;
    }
    if (term.between != nullptr) {
      const BoundBetweenExpression& between = *term.between;
      const SourceMask prereqs =
          term.left_prerequisites | term.right_prerequisites | term.key_floor;
      if ((prereqs & ~available) != 0U || (prereqs & self_bit) != 0U ||
          !ConstraintCompatibleWithSource(core, source_position, joins, term) ||
          !BoundExpressionMatchesIndexExpression(bound, decl.id, table_id, schema_expr,
                                                 between.operand) ||
          !IndexAffinityMatches(between.low_affinity, term_affinity) ||
          !IndexAffinityMatches(between.high_affinity, term_affinity) ||
          !CatalogNamesEqual(bound.collations()[between.low_collation.value()].name,
                             index_term.collation_name) ||
          !CatalogNamesEqual(bound.collations()[between.high_collation.value()].name,
                             index_term.collation_name)) {
        continue;
      }
      matches.push_back(LoopConstraintMatch{
          .constraint =
              IndexConstraintMatch{
                  .kind = IndexConstraintKind::Between,
                  .key = between.low,
                  .upper_key = between.high,
                  .predicate = term.predicate,
                  .conjunct_position = term.conjunct_position,
                  .inclusive = true,
              },
          .term = term_index,
          .prerequisites = prereqs,
      });
      continue;
    }
    if (outer_in_barrier || !ConstraintCompatibleWithSource(core, source_position, joins, term)) {
      continue;
    }
    auto in = ExtractExpressionInListConstraint(bound, core, source_position, table_id, schema_expr,
                                                term.predicate);
    if (!in.has_value()) {
      continue;
    }
    const SourceMask prereqs = in->rhs_prerequisites | term.key_floor;
    const std::string_view coll_name =
        in->collation.value() < bound.collations().size()
            ? std::string_view{bound.collations()[in->collation.value()].name}
            : std::string_view{"BINARY"};
    if ((prereqs & ~available) != 0U || (prereqs & self_bit) != 0U ||
        !IndexAffinityMatches(in->affinity, term_affinity) ||
        !CatalogNamesEqual(coll_name, index_term.collation_name)) {
      continue;
    }
    matches.push_back(LoopConstraintMatch{
        .constraint =
            IndexConstraintMatch{
                .kind = IndexConstraintKind::InList,
                .predicate = term.predicate,
                .conjunct_position = term.conjunct_position,
                .reject_null = true,
                .in_source =
                    PhysicalInKeySource{
                        .values = std::move(in->values),
                        .subquery = in->subquery,
                        .affinity = in->affinity,
                        .collation_name = coll_name,
                    },
            },
        .term = term_index,
        .prerequisites = prereqs,
    });
  }
  return matches;
}

}  // namespace modern_sqlite::optimizer_detail
