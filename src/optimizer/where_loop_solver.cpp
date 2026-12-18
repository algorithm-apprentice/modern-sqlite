#include "where_loop_builder.hpp"

namespace modern_sqlite::optimizer_detail {

namespace {

void DiscoverAllCatalogRequiredSourceValues(const BoundQueryView& bound_select,
                                            const BoundSelectCore& select_core,
                                            std::span<const ReadPredicateTerm> predicates,
                                            std::span<RequiredSourceValues> out) {
  const std::size_t source_count = select_core.table_sources.size();
  const auto exprs = bound_select.expressions();
  const auto src_cols = bound_select.source_columns();
  const auto captures = CaptureLookup(bound_select);
  auto visitor = [&](const BoundSourceLeafIdentity& identity, std::optional<BoundExpressionId>) {
    for (std::size_t pos = 0U; pos < source_count; ++pos) {
      if (select_core.table_sources[pos].id != identity.source) {
        continue;
      }
      if (!select_core.table_sources[pos].table.has_value()) {
        return true;
      }
      if (!identity.column.has_value()) {
        out[pos].rowid = true;
      } else {
        const auto column = src_cols[identity.column->value()].catalog_column;
        if (column.has_value() && column->value < out[pos].columns.size()) {
          out[pos].columns.Set(column->value);
        }
      }
      return true;
    }
    return true;
  };
  const auto mark_leaf = [&](const BoundExpression& expr) noexcept -> bool {
    const auto& payload = expr.payload;
    if (const auto* col = std::get_if<BoundColumnExpression>(&payload); col != nullptr) {
      if (col->column.value() < src_cols.size()) {
        const BoundSourceColumn& sc = src_cols[col->column.value()];
        for (std::size_t pos = 0U; pos < source_count; ++pos) {
          if (select_core.table_sources[pos].id == sc.source) {
            if (select_core.table_sources[pos].table.has_value()) {
              if (sc.rowid_alias) {
                out[pos].rowid = true;
              } else if (sc.catalog_column.has_value() &&
                         sc.catalog_column->value < out[pos].columns.size()) {
                out[pos].columns.Set(sc.catalog_column->value);
              }
            }
            break;
          }
        }
      }
      return true;
    }
    if (const auto* rowid = std::get_if<BoundRowIdExpression>(&payload); rowid != nullptr) {
      for (std::size_t pos = 0U; pos < source_count; ++pos) {
        if (select_core.table_sources[pos].id == rowid->source) {
          if (select_core.table_sources[pos].table.has_value()) {
            out[pos].rowid = true;
          }
          break;
        }
      }
      return true;
    }
    return std::holds_alternative<BoundLiteralExpression>(payload) ||
           std::holds_alternative<BoundLiteralTokenExpression>(payload) ||
           std::holds_alternative<BoundParameterExpression>(payload) ||
           std::holds_alternative<BoundCurrentTimeExpression>(payload) ||
           std::holds_alternative<BoundAggregateCallExpression>(payload);
  };
  const auto mark = [&](BoundExpressionId expr) {
    if (expr.value() < exprs.size()) [[likely]] {
      const BoundExpression& node = exprs[expr.value()];
      if (mark_leaf(node)) [[likely]] {
        return;
      }
      if (const auto* cmp = std::get_if<BoundComparisonExpression>(&node.payload); cmp != nullptr) {
        if (cmp->left.value() < exprs.size() && cmp->right.value() < exprs.size() &&
            mark_leaf(exprs[cmp->left.value()]) && mark_leaf(exprs[cmp->right.value()])) {
          return;
        }
      }
    }
    if (!binder_detail::VisitSourceLeaves(exprs, src_cols, expr, captures,
                                          BoundSourceDependency::Value, visitor)) {
      std::terminate();
    }
  };
  for (const ReadPredicateTerm& term : predicates) {
    mark(term.predicate);
  }
  const bool joined = source_count > 1U;
  if (joined) {
    for (const BoundTableSource& source : select_core.table_sources) {
      for (const BoundVirtualArgument& arg : source.virtual_arguments) {
        mark(arg.expression);
      }
      if (const std::optional<BoundExpressionId> on_expr = source.on; on_expr.has_value()) {
        mark(*on_expr);
      }
    }
    if (select_core.where.has_value()) {
      mark(*select_core.where);
    }
  }
  if (select_core.aggregate.has_value()) {
    const BoundAggregateProgram& aggregate = *select_core.aggregate;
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
  } else if (BoundQueryRequiresResultValues(bound_select.query(), exprs)) {
    for (const BoundResultColumn& result : select_core.result_columns) {
      mark(result.expression);
    }
  }
  if (!select_core.aggregate.has_value() || joined) {
    for (const BoundOrderingTerm& ordering : bound_select.order_by()) {
      mark(ordering.expression);
    }
  }
}

struct SolverPath {
  SourceMask visited = 0;
  LogEst rows = 0;
  LogEst cost = 0;
  LogEst unsorted = 0;
  WherePathOrder order{};
  std::span<std::uint16_t> loops{};
};

struct SolverLoop {
  SourceMask self;
  SourceMask prerequisites;
  SourceMask req_or_self;
  LogEst run_log_est;
  LogEst setup_log_est;
  LogEst output_log_est;
  std::uint16_t choice;
  bool is_auto_index;
};

template <typename OrderEvaluator, typename SortCost>
[[nodiscard]] OptimizerExpected<void> SolveWherePathImpl(
    OptimizerErrorSlot& error_slot, WhereLoopPlan& plan, const BoundQueryView& bound,
    const BoundSelectCore& core, LogEst outer_loops,
    std::span<const BoundOrderingTerm> requested_order, std::size_t width,
    OrderEvaluator& evaluate_order, SortCost& sort_cost, std::span<SolverPath> headers,
    std::span<std::uint16_t> inline_sequences, std::span<SolverLoop> inline_solver_loops,
    bool* pruned_out = nullptr) {
  const std::size_t count = core.table_sources.size();
  const bool ordered = !requested_order.empty();
  const std::size_t order_terms = ordered ? requested_order.size() : 0U;
  std::array<LogEst, kMaximumOrderedTerms> sorting_costs{};
  // NOLINTNEXTLINE(modernize-avoid-c-arrays)
  std::unique_ptr<std::uint16_t[]> storage;
  const std::size_t needed_sequences = 2U * width * count;
  std::span<std::uint16_t> sequences;
  if (needed_sequences <= inline_sequences.size()) {
    sequences = inline_sequences.first(needed_sequences);
  } else {
    // NOLINTNEXTLINE(modernize-avoid-c-arrays)
    storage = std::make_unique_for_overwrite<std::uint16_t[]>(needed_sequences);
    sequences = std::span{storage.get(), needed_sequences};
  }
  for (std::size_t index = 0; index < 2U * width; ++index) {
    headers[index].loops = sequences.subspan(index * count, count);
  }
  // NOLINTNEXTLINE(modernize-avoid-c-arrays)
  std::unique_ptr<SolverLoop[]> heap_solver_loops;
  const std::size_t raw_loop_count = plan.loops.size();
  if (raw_loop_count > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "optimizer loop count exceeds solver index capacity"));
  }
  std::span<SolverLoop> solver_loops;
  if (raw_loop_count <= inline_solver_loops.size()) {
    solver_loops = inline_solver_loops.first(raw_loop_count);
  } else {
    // NOLINTNEXTLINE(modernize-avoid-c-arrays)
    heap_solver_loops = std::make_unique_for_overwrite<SolverLoop[]>(raw_loop_count);
    solver_loops = std::span{heap_solver_loops.get(), raw_loop_count};
  }
  std::size_t loop_count = 0U;
  bool has_auto_index = false;
  for (std::size_t i = 0; i < raw_loop_count; ++i) {
    const ReadAccessCandidate& candidate = plan.loops[i];
    const SourceMask self = SourceBit(candidate.source_position);
    if ((candidate.prerequisites & self) != 0U) {
      continue;
    }
    const bool is_auto_index = candidate.published.kind == PhysicalAccessKind::AutomaticIndex;
    has_auto_index = has_auto_index || is_auto_index;
    solver_loops[loop_count++] = SolverLoop{
        .self = self,
        .prerequisites = candidate.prerequisites,
        .req_or_self = candidate.prerequisites | self,
        .run_log_est = candidate.published.cost.run_log_est,
        .setup_log_est = candidate.published.cost.setup_log_est,
        .output_log_est = candidate.published.cost.output_log_est,
        .choice = static_cast<std::uint16_t>(i),
        .is_auto_index = is_auto_index,
    };
  }
  std::span<SolverPath> from{headers.data() + width, width};
  std::span<SolverPath> to{headers.data(), width};
  from[0].visited = 0;
  from[0].rows = std::min(outer_loops, kMaximumOuterLoopEstimate);
  from[0].cost = 0;
  from[0].unsorted = 0;
  from[0].order = WherePathOrder{};
  if (ordered) {
    from[0].order.prefix.reset();
  }
  std::size_t from_count = 1;
  std::size_t worst = 0;
  LogEst maximum_cost = 0;
  LogEst maximum_unsorted = 0;
  for (std::size_t level = 0; level < count; ++level) {
    const bool last_level = (level + 1U == count);
    std::size_t to_count = 0;
    for (const SolverPath& prefix : from.first(from_count)) {
      const SourceMask prefix_visited = prefix.visited;
      const LogEst prefix_rows = prefix.rows;
      const LogEst prefix_unsorted = prefix.unsorted;
      for (std::size_t idx = 0; idx < loop_count; ++idx) {
        const SolverLoop& sloop = solver_loops[idx];
        if ((prefix_visited & sloop.req_or_self) != sloop.prerequisites ||
            (sloop.is_auto_index && prefix_rows < 3)) {
          continue;
        }
        LogEst unsorted = sloop.run_log_est + prefix_rows;
        if (sloop.setup_log_est != 0) {
          unsorted = AddLogEst(sloop.setup_log_est, unsorted);
        }
        unsorted = AddLogEst(unsorted, prefix_unsorted);
        if (last_level ? (to_count != 0U && unsorted > to[0].cost)
                       : (to_count >= width && unsorted > maximum_cost)) {
          if (!last_level && pruned_out != nullptr) {
            *pruned_out = true;
          }
          continue;
        }
        const std::uint16_t choice = sloop.choice;
        WherePathOrder order = prefix.order;
        LogEst cost = unsorted;
        if (ordered) {
          if (!order.prefix.has_value()) {
            order = evaluate_order(prefix.loops.first(level), choice);
          }
          if (order.prefix.has_value() && *order.prefix < order_terms) {
            const std::size_t sorted_prefix = *order.prefix;
            if (sorting_costs[sorted_prefix] == 0) {
              sorting_costs[sorted_prefix] = sort_cost(sorted_prefix);
            }
            cost = AddLogEst(unsorted, sorting_costs[sorted_prefix]) + 3;
          } else {
            unsorted -= 2;
          }
        } else {
          unsorted -= 2;
        }
        const LogEst rows = prefix_rows + sloop.output_log_est;
        const SourceMask visited = prefix_visited | sloop.self;
        std::size_t target = 0;
        if (last_level) {
          if (to_count == 0U) {
            to_count = 1U;
          } else {
            const SolverPath& previous = to[0];
            if (previous.cost < cost || (previous.cost == cost && previous.rows < rows) ||
                (previous.cost == cost && previous.rows == rows && previous.unsorted < unsorted) ||
                (previous.cost == cost && previous.rows == rows && previous.unsorted == unsorted &&
                 LoopIsNoBetter(bound, plan.loops[choice], plan.loops[previous.loops[level]]))) {
              continue;
            }
          }
        } else {
          if (ordered) {
            const bool order_known = order.prefix.has_value();
            while (target < to_count && (to[target].visited != visited ||
                                         to[target].order.prefix.has_value() != order_known)) {
              ++target;
            }
          } else {
            while (target < to_count && to[target].visited != visited) {
              ++target;
            }
          }
          if (target == to_count) {
            if (to_count >= width) {
              if (pruned_out != nullptr) {
                *pruned_out = true;
              }
              if (cost > maximum_cost || (cost == maximum_cost && unsorted >= maximum_unsorted)) {
                continue;
              }
            }
            target = to_count < width ? to_count++ : worst;
          } else {
            const SolverPath& previous = to[target];
            if (previous.cost < cost || (previous.cost == cost && previous.rows < rows) ||
                (previous.cost == cost && previous.rows == rows && previous.unsorted < unsorted) ||
                (previous.cost == cost && previous.rows == rows && previous.unsorted == unsorted &&
                 LoopIsNoBetter(bound, plan.loops[choice], plan.loops[previous.loops[level]]))) {
              if (pruned_out != nullptr &&
                  (rows < previous.rows || (has_auto_index && previous.rows < 3 && rows >= 3))) {
                *pruned_out = true;
              }
              continue;
            }
            if (pruned_out != nullptr &&
                (previous.rows < rows || (has_auto_index && rows < 3 && previous.rows >= 3))) {
              *pruned_out = true;
            }
          }
        }
        SolverPath& next = to[target];
        next.visited = visited;
        next.rows = rows;
        next.cost = cost;
        next.unsorted = unsorted;
        next.order = order;
        if (level != 0U) {
          std::copy_n(prefix.loops.begin(), level, next.loops.begin());
        }
        next.loops[level] = choice;
        if (!last_level && to_count >= width) {
          worst = 0;
          maximum_cost = to[0].cost;
          maximum_unsorted = to[0].unsorted;
          for (std::size_t index = 1; index < width; ++index) {
            if (to[index].cost > maximum_cost ||
                (to[index].cost == maximum_cost && to[index].unsorted > maximum_unsorted)) {
              worst = index;
              maximum_cost = to[index].cost;
              maximum_unsorted = to[index].unsorted;
            }
          }
        }
      }
    }
    std::swap(from, to);
    from_count = to_count;
  }
  if (from_count != 1U) {
    return std::unexpected(RecordInvariantFailure(error_slot, "optimizer found no query solution"));
  }
  plan.level_count = count;
  plan.output_log_est = from[0].rows;
  plan.ordered_prefix = from[0].order.prefix.value_or(0);
  plan.reverse_mask = from[0].order.reverse_mask;
  plan.null_order_mask = from[0].order.null_order_mask;
  std::copy_n(from[0].loops.begin(), count, plan.selected.begin());
  return {};
}

template <bool kOrdered, typename OrderEvaluator, typename SortCost>
[[nodiscard]] OptimizerExpected<void> SolveSingleSourceWherePath(
    OptimizerErrorSlot& error_slot, WhereLoopPlan& plan, const BoundQueryView& bound,
    LogEst outer_loops, std::span<const BoundOrderingTerm> requested_order,
    OrderEvaluator& evaluate_order, SortCost& sort_cost) {
  const std::size_t raw_loop_count = plan.loops.size();
  if (raw_loop_count > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "optimizer loop count exceeds solver index capacity"));
  }
  const LogEst init_rows = std::min(outer_loops, kMaximumOuterLoopEstimate);
  const std::size_t order_terms = kOrdered ? requested_order.size() : 0U;
  std::conditional_t<kOrdered, std::array<LogEst, kMaximumOrderedTerms>, const int> sorting_costs{};
  if constexpr (kOrdered) {
    std::fill_n(sorting_costs.begin(), order_terms, LogEst{0});
  } else {
    (void)requested_order;
    (void)evaluate_order;
    (void)sort_cost;
    (void)sorting_costs;
  }
  bool has_best = false;
  LogEst best_cost = 0;
  LogEst best_rows = 0;
  LogEst best_unsorted = 0;
  WherePathOrder best_order{};
  std::uint16_t best_choice = 0U;
  for (std::size_t i = 0U; i < raw_loop_count; ++i) {
    const ReadAccessCandidate& candidate = plan.loops[i];
    if (candidate.prerequisites != 0U) {
      continue;
    }
    if (candidate.published.kind == PhysicalAccessKind::AutomaticIndex && init_rows < 3) {
      continue;
    }
    LogEst unsorted = candidate.published.cost.run_log_est + init_rows;
    if (candidate.published.cost.setup_log_est != 0) {
      unsorted = AddLogEst(candidate.published.cost.setup_log_est, unsorted);
    }
    unsorted = AddLogEst(unsorted, 0);
    if (has_best && unsorted > best_cost) {
      continue;
    }
    const auto [order, cost] = [&]() -> std::pair<WherePathOrder, LogEst> {
      if constexpr (kOrdered) {
        const WherePathOrder ord = evaluate_order(std::span<const std::uint16_t>{}, i);
        if (ord.prefix.has_value() && *ord.prefix < order_terms) {
          const std::size_t sorted_prefix = *ord.prefix;
          if (sorting_costs[sorted_prefix] == 0) {
            sorting_costs[sorted_prefix] = sort_cost(sorted_prefix);
          }
          return {ord, AddLogEst(unsorted, sorting_costs[sorted_prefix]) + 3};
        }
        const LogEst base_cost = unsorted;
        unsorted -= 2;
        return {ord, base_cost};
      } else {
        const LogEst base_cost = unsorted;
        unsorted -= 2;
        return {WherePathOrder{}, base_cost};
      }
    }();
    const LogEst rows = init_rows + candidate.published.cost.output_log_est;
    if (has_best) {
      if (best_cost < cost || (best_cost == cost && best_rows < rows) ||
          (best_cost == cost && best_rows == rows && best_unsorted < unsorted) ||
          (best_cost == cost && best_rows == rows && best_unsorted == unsorted &&
           LoopIsNoBetter(bound, candidate, plan.loops[best_choice]))) {
        continue;
      }
    }
    has_best = true;
    best_cost = cost;
    best_rows = rows;
    best_unsorted = unsorted;
    best_order = order;
    best_choice = static_cast<std::uint16_t>(i);
  }
  if (!has_best) {
    return std::unexpected(RecordInvariantFailure(error_slot, "optimizer found no query solution"));
  }
  plan.level_count = 1U;
  plan.output_log_est = best_rows;
  plan.ordered_prefix = best_order.prefix.value_or(0);
  plan.reverse_mask = best_order.reverse_mask;
  plan.null_order_mask = best_order.null_order_mask;
  plan.selected[0] = best_choice;
  return {};
}

template <typename OrderEvaluator, typename SortCost>
[[nodiscard]] OptimizerExpected<void> SolveWherePath(
    OptimizerErrorSlot& error_slot, WhereLoopPlan& plan, const BoundQueryView& bound,
    const BoundSelectCore& core, LogEst outer_loops,
    std::span<const BoundOrderingTerm> requested_order, std::size_t width,
    OrderEvaluator& evaluate_order, SortCost& sort_cost, bool* pruned_out = nullptr) {
  if (core.table_sources.size() == 1U) {
    if (requested_order.empty()) {
      return SolveSingleSourceWherePath<false>(error_slot, plan, bound, outer_loops,
                                               requested_order, evaluate_order, sort_cost);
    }
    return SolveSingleSourceWherePath<true>(error_slot, plan, bound, outer_loops, requested_order,
                                            evaluate_order, sort_cost);
  }
  if (width <= 6U) [[likely]] {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    std::array<SolverPath, 12U> headers;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    std::array<std::uint16_t, 72U> inline_sequences;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    std::array<SolverLoop, 24U> inline_solver_loops;
    return SolveWherePathImpl(error_slot, plan, bound, core, outer_loops, requested_order, width,
                              evaluate_order, sort_cost, headers, inline_sequences,
                              inline_solver_loops, pruned_out);
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<SolverPath, 36U> headers;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint16_t, 288U> inline_sequences;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<SolverLoop, 32U> inline_solver_loops;
  return SolveWherePathImpl(error_slot, plan, bound, core, outer_loops, requested_order, width,
                            evaluate_order, sort_cost, headers, inline_sequences,
                            inline_solver_loops, pruned_out);
}

}  // namespace

WhereLoopBuilder::WhereLoopBuilder(OptimizerErrorSlot& error_slot, WhereLoopPlan& plan,
                                   const BoundQueryView& bound, std::size_t core_index,
                                   std::span<ReadPredicateTerm> terms, OptimizerOptions options,
                                   LogEst outer_loops, std::optional<CoreOrderRequest> order,
                                   ReadAccessCandidateList* recycled_loops)
    : bound_(bound),
      catalog_(bound.catalog()),
      collations_(bound.collations()),
      core_(std::get<BoundSelectCore>(bound.query_cores()[core_index])),
      core_index_(core_index),
      terms_(terms),
      options_(options),
      outer_loops_(outer_loops),
      order_request_(order.value_or(CoreOrderRequest{
          .terms = bound.order_by(),
          .syntax_limit = bound.limit(),
          .block_producer = bound.query_cores().size() == 1U &&
                            core_.quantifier != SelectQuantifier::Distinct &&
                            !core_.aggregate.has_value(),
      })),
      order_terms_(!core_.aggregate.has_value() &&
                           order_request_.terms.size() <= kMaximumOrderedTerms
                       ? order_request_.terms
                       : std::span<const BoundOrderingTerm>{}),
      order_candidates_(
          HasMinMaxOrder(bound, core_) ||
          (!order_request_.terms.empty() && order_request_.terms.size() <= kMaximumOrderedTerms)),
      adjust_output_(order_candidates_),
      plan_(plan),
      error_slot_(error_slot) {
  if (recycled_loops != nullptr) {
    plan_.loops = std::move(*recycled_loops);
    plan_.loops.clear();
  }
}

OptimizerExpected<void> WhereLoopBuilder::Run() {
  if (core_.table_sources.empty() || core_.table_sources.size() > kMaximumSelectSources) {
    return std::unexpected(
        RecordInvariantFailure(error_slot_, "loop builder has an invalid source count"));
  }
  const std::size_t source_count = core_.table_sources.size();
  if (source_count == 1U) {
    plan_.effective_joins[0] = core_.table_sources[0].join;
  } else if (auto reduced = ReduceNativeJoins(error_slot_, bound_, core_,
                                              std::span{plan_.effective_joins}.first(source_count));
             !reduced.has_value()) {
    return std::unexpected(reduced.error());
  }
  const auto joins = plan_.JoinKinds(source_count);
  joins_ = joins;
  any_join_preserves_right_ =
      source_count > 1U && std::ranges::any_of(joins, SourceJoinPreservesRight);
  if (auto prepared = PrepareLoopTerms(error_slot_, bound_, core_, joins, terms_);
      !prepared.has_value()) {
    return std::unexpected(prepared.error());
  }
  source_constrained_cols_.assign(source_count, 0ULL);
  source_constrained_rowid_mask_ = 0U;
  const auto note_constrained_col = [&](const LoopColumnReference& col) noexcept {
    if (col.source_position >= source_count) {
      return;
    }
    if (!col.column.has_value()) {
      source_constrained_rowid_mask_ |= SourceBit(col.source_position);
    } else if (col.column->value < 63U) {
      source_constrained_cols_[col.source_position] |= (std::uint64_t{1} << col.column->value);
    } else {
      source_constrained_cols_[col.source_position] |= kColumnMaskWildcard;
    }
  };
  const bool cache_comparisons = terms_.size() <= std::numeric_limits<std::uint16_t>::max();
  bool has_any_comparison = false;
  for (std::size_t index = 0U; index < terms_.size(); ++index) {
    const ReadPredicateTerm& term = terms_[index];
    if (term.comparison != nullptr) {
      has_any_comparison = true;
    }
    if (term.comparison != nullptr && (term.left_is_column || term.right_is_column)) {
      has_comparison_terms_ = true;
      const SqlComparison op = term.comparison->comparison;
      if (op == SqlComparison::Less || op == SqlComparison::LessEqual ||
          op == SqlComparison::Greater || op == SqlComparison::GreaterEqual) {
        has_range_comparison_terms_ = true;
      }
      const bool usable_cmp = op != SqlComparison::NotEqual && op != SqlComparison::IsNot;
      if (cache_comparisons) {
        const bool commuted = !term.left_is_column;
        const auto col = commuted ? term.right_column : term.left_column;
        if (col.has_value()) {
          comparison_entries_.push_back(ComparisonEntry{
              .term_index = static_cast<std::uint16_t>(index),
              .source_position = static_cast<std::uint8_t>(col->source_position),
              .commuted = commuted,
          });
          if (usable_cmp) {
            note_constrained_col(*col);
          }
        }
      } else if (usable_cmp) {
        if (term.left_column.has_value()) {
          note_constrained_col(*term.left_column);
        }
        if (term.right_column.has_value()) {
          note_constrained_col(*term.right_column);
        }
      }
      if (term.left_is_column && term.right_is_column) {
        has_both_col_comparisons_ = true;
      }
    }
    if (term.between != nullptr && term.left_is_column) {
      has_between_terms_ = true;
      if (term.left_column.has_value()) {
        note_constrained_col(*term.left_column);
      }
    }
    if (term.like_prefix.has_value()) {
      has_like_prefix_terms_ = true;
      note_constrained_col(term.like_prefix->column);
    }
    if (term.in_list.has_value()) {
      has_in_list_terms_ = true;
      note_constrained_col(term.in_list->column);
    }
  }
  if (has_both_col_comparisons_ && cache_comparisons) {
    for (std::size_t index = terms_.size(); index > 0U;) {
      const ReadPredicateTerm& term = terms_[--index];
      if (term.left_is_column && term.right_is_column && term.right_column.has_value()) {
        comparison_entries_.push_back(ComparisonEntry{
            .term_index = static_cast<std::uint16_t>(index),
            .source_position = static_cast<std::uint8_t>(term.right_column->source_position),
            .commuted = true,
        });
        const SqlComparison op = term.comparison->comparison;
        if (op != SqlComparison::NotEqual && op != SqlComparison::IsNot) {
          note_constrained_col(*term.right_column);
        }
      }
    }
  }
  std::optional<SourceInfo> single_source_info;
  bool shortcut = false;
  if (source_count == 1U && has_any_comparison) {
    single_source_info.emplace(ResolveTableSource(bound_, core_.table_sources[0]));
    bool may_shortcut = (source_constrained_rowid_mask_ & SourceBit(0U)) != 0U;
    if (!may_shortcut && single_source_info->table.has_value() &&
        !core_.table_sources[0].not_indexed) {
      for (const IndexId id : catalog_->table_indexes(*single_source_info->table)) {
        if (catalog_->index(id).unique) {
          may_shortcut = true;
          break;
        }
      }
    }
    if (may_shortcut) {
      shortcut = TryShortcut(&*single_source_info);
    }
  }
  if (error_slot_.error.has_value()) {
    return std::unexpected(OptimizeFailure{});
  }
  if (shortcut) {
    plan_.level_count = 1U;
    plan_.selected[0] = 0U;
    plan_.output_log_est = kShortcutOutput;
    plan_.ordered_prefix = static_cast<std::uint8_t>(order_terms_.size());
    return {};
  }
  source_infos_.reserve(source_count);
  std::size_t estimated_loops = 0U;
  std::size_t indexed_catalog_sources = 0U;
  for (std::size_t pos = 0U; pos < source_count; ++pos) {
    source_infos_.push_back((pos == 0U && single_source_info.has_value())
                                ? *single_source_info
                                : ResolveTableSource(bound_, core_.table_sources[pos]));
    const SourceInfo& si = source_infos_[pos];
    estimated_loops += 2U;
    if (si.table.has_value() && !core_.table_sources[pos].not_indexed) {
      const std::size_t idx_cnt = catalog_->table_indexes(*si.table).size();
      estimated_loops += idx_cnt * 2U;
      if (idx_cnt != 0U) {
        ++indexed_catalog_sources;
      }
    }
  }
  if (indexed_catalog_sources != 0U &&
      (source_count > 1U || (source_infos_[0].table.has_value() &&
                             catalog_->table_indexes(*source_infos_[0].table).size() >= 2U))) {
    base_required_.reserve(source_count);
    for (std::size_t pos = 0U; pos < source_count; ++pos) {
      const std::size_t col_cnt = source_infos_[pos].table.has_value()
                                      ? catalog_->table(*source_infos_[pos].table).columns.size()
                                      : 0U;
      base_required_.push_back(RequiredSourceValues{.columns = SmallBitset{col_cnt}});
    }
    DiscoverAllCatalogRequiredSourceValues(bound_, core_, terms_, base_required_);
    has_base_required_ = true;
  }
  if (order_candidates_) {
    source_order_cols_.assign(source_count, 0ULL);
  }
  const auto note_order_expr = [&](BoundExpressionId expr_id) {
    const auto col = LoopColumnOf(bound_, core_, expr_id);
    if (col.has_value() && col->source_position < source_count && col->column.has_value() &&
        col->column->value < 63U) {
      source_order_cols_[col->source_position] |= (std::uint64_t{1} << col->column->value);
    } else {
      for (std::size_t p = 0U; p < source_count; ++p) {
        source_order_cols_[p] |= kColumnMaskWildcard;
      }
    }
  };
  if (!order_terms_.empty()) {
    order_expr_ids_.reserve(order_terms_.size());
    order_columns_.reserve(order_terms_.size());
    order_fixed_.resize(order_terms_.size());
    order_dep_masks_.reserve(order_terms_.size());
    order_const_mask_ = 0U;
    for (std::size_t term_idx = 0U; term_idx < order_terms_.size(); ++term_idx) {
      const BoundOrderingTerm& order_term = order_terms_[term_idx];
      const BoundExpressionId expr_id = OrderExpression(order_term);
      order_expr_ids_.push_back(expr_id.value());
      const auto col = LoopColumnOf(bound_, core_, expr_id);
      order_columns_.push_back(col);
      if (order_candidates_) {
        if (col.has_value() && col->source_position < source_count && col->column.has_value() &&
            col->column->value < 63U) {
          source_order_cols_[col->source_position] |= (std::uint64_t{1} << col->column->value);
        } else {
          for (std::size_t p = 0U; p < source_count; ++p) {
            source_order_cols_[p] |= kColumnMaskWildcard;
          }
        }
      }
      if (col.has_value() && ColumnMayBeConstrained(*col)) {
        PrecomputeOrderTermFixedPrereqs(term_idx);
      }
      const auto deps = ExpressionSourceMask(bound_, core_.table_sources, expr_id);
      order_dep_masks_.push_back(deps);
      if (deps.has_value() && *deps == 0U && IsOrderingConstant(bound_, expr_id)) {
        order_const_mask_ |= SourceBit(term_idx);
      }
    }
  } else if (order_candidates_ && core_.aggregate.has_value()) {
    const BoundAggregateProgram& agg = *core_.aggregate;
    if (!agg.group_by.empty()) {
      for (const BoundGroupingTerm& gt : agg.group_by) {
        note_order_expr(gt.expression);
      }
    } else {
      for (const BoundAggregateInvocationId inv_id : agg.invocations) {
        const BoundAggregateInvocation& inv = bound_.aggregate_invocations()[inv_id.value()];
        for (const BoundExpressionId arg : inv.arguments) {
          note_order_expr(arg);
        }
      }
    }
  }
  plan_.loops.reserve(std::min<std::size_t>(estimated_loops, 32U));
  SourceMask prerequisites = 0;
  SourceMask prior = 0;
  bool first_past_right = false;
  bool right_or_cross = false;
  for (std::size_t position = 0; position < core_.table_sources.size(); ++position) {
    budget_ += kPlannerSearchLimitIncrement;
    const auto join = joins[position];
    const bool left_of_right = SourceIsLeftOfRightJoin(joins, position);
    if (first_past_right || left_of_right || IsJoinBarrier(join)) {
      right_or_cross = right_or_cross || left_of_right || join == SourceJoinKind::Cross;
      prerequisites |= prior;
      first_past_right = SourceJoinPreservesRight(join);
    } else if (!right_or_cross) {
      prerequisites = 0;
    }
    static_cast<void>(AddSource(position, prerequisites));
    if (error_slot_.error.has_value()) {
      return std::unexpected(OptimizeFailure{});
    }
    prior |= SourceBit(position);
  }
  const std::size_t width = ComputePathWidth(plan_, core_);
  auto evaluate_order = [&](std::span<const std::uint16_t> prefix, std::size_t last) {
    return PathSatisfiesOrder(prefix, last, PathOrderScope::FullPath);
  };
  LogEst row_estimate = 0;
  auto sorting_cost = [&](std::size_t prefix) {
    return SortingCost(order_terms_.subspan(order_request_.block_producer ? prefix : 0U),
                       row_estimate);
  };
  bool pass1_pruned = false;
  if (auto solved = SolveWherePath(error_slot_, plan_, bound_, core_, outer_loops_, {}, width,
                                   evaluate_order, sorting_cost, &pass1_pruned);
      !solved.has_value()) {
    return std::unexpected(solved.error());
  }
  if (!order_terms_.empty()) {
    bool pass1_already_ordered = false;
    if (!pass1_pruned && plan_.level_count != 0U) {
      const auto u_order = PathSatisfiesOrder(
          std::span<const std::uint16_t>{plan_.selected}.first(plan_.level_count - 1U),
          plan_.selected[plan_.level_count - 1U], PathOrderScope::FullPath);
      if (u_order.prefix.has_value() && *u_order.prefix == order_terms_.size()) {
        plan_.ordered_prefix = *u_order.prefix;
        plan_.reverse_mask = u_order.reverse_mask;
        plan_.null_order_mask = u_order.null_order_mask;
        pass1_already_ordered = true;
      }
    }
    if (!pass1_already_ordered) {
      ProtectSelectedSearches();
      row_estimate = plan_.output_log_est < 0 ? 1 : plan_.output_log_est + 1;
      if (auto solved = SolveWherePath(error_slot_, plan_, bound_, core_, outer_loops_,
                                       order_terms_, width, evaluate_order, sorting_cost);
          !solved.has_value()) {
        return std::unexpected(solved.error());
      }
      if (plan_.ordered_prefix == 0U && plan_.level_count != 0U) {
        const std::size_t last = plan_.selected[plan_.level_count - 1U];
        if (!IsOneRowLoop(plan_.loops[last])) {
          const auto inner_order = PathSatisfiesOrder(
              std::span<const std::uint16_t>{plan_.selected}.first(plan_.level_count - 1U), last,
              PathOrderScope::InnermostLoop);
          if (inner_order.prefix.has_value() && *inner_order.prefix == order_terms_.size()) {
            plan_.ordered_inner_loop = true;
            plan_.reverse_mask = inner_order.reverse_mask;
            plan_.null_order_mask = inner_order.null_order_mask;
          }
        }
      }
    }
    if (std::ranges::any_of(joins, SourceJoinPreservesRight)) {
      plan_.ordered_prefix = 0;
    }
  }
  const bool reverse_unordered =
      options_.reverse_unordered_selects && order_request_.terms.empty() &&
      bound_.order_by().empty() && core_.quantifier != SelectQuantifier::Distinct &&
      (!core_.aggregate.has_value() || core_.aggregate->group_by.empty());
  SourceMask ready = 0;
  for (std::size_t level = 0; level < plan_.level_count; ++level) {
    auto& loop = plan_.loops[plan_.selected[level]];
    const BoundSourceKind source_kind = core_.table_sources[loop.source_position].kind;
    auto* index = std::get_if<IndexCandidatePlan>(&loop.payload);
    const bool reverse_loop = (plan_.reverse_mask & SourceBit(level)) != 0U ||
                              (reverse_unordered &&
                               (source_kind == BoundSourceKind::CatalogTable ||
                                source_kind == BoundSourceKind::SchemaTable) &&
                               (index == nullptr || !index->node.like_blob_fallback));
    loop.direction = reverse_loop ? PhysicalScanDirection::Reverse : PhysicalScanDirection::Forward;
    if (index != nullptr) {
      index->node.two_pass_null_order =
          (plan_.null_order_mask & SourceBit(level)) != 0U && !index->node.range.has_value() &&
          !index->node.like_blob_fallback && !IndexHasInSource(index->node);
    }
    if (loop.published.kind == PhysicalAccessKind::AutomaticIndex) {
      if (auto finalized = CompleteAutomatic(loop, ready); !finalized.has_value()) {
        return std::unexpected(finalized.error());
      }
    }
    if (core_.table_sources[loop.source_position].kind == BoundSourceKind::VirtualTable) {
      if (auto finalized = CompleteVirtualTable(loop, ready); !finalized.has_value()) {
        return std::unexpected(finalized.error());
      }
      if (core_.table_sources.size() == 1U && loop.virtual_table.has_value() &&
          loop.virtual_table->order_by_consumed && !order_terms_.empty()) {
        plan_.ordered_prefix = static_cast<std::uint8_t>(
            std::min<std::size_t>(order_terms_.size(), std::numeric_limits<std::uint8_t>::max()));
      }
    }
    ready |= SourceBit(loop.source_position);
  }
  if (RequestsInputDistinct(bound_, core_, order_request_.terms.size())) {
    plan_.output_log_est -= kDistinctOutputReduction;
  }
  return {};
}

LoopColumnReference WhereLoopBuilder::IndexColumn(std::size_t position,
                                                  const CatalogIndexTerm& term) const {
  const auto* column = std::get_if<ColumnId>(&term.target);
  const auto& source = core_.table_sources[position];
  const auto& table = catalog_->table(AssumePresent(source.table));
  return LoopColumnReference{
      .source_position = position,
      .column =
          column == nullptr || table.rowid_alias == *column ? std::nullopt : std::optional{*column},
  };
}

BoundExpressionId WhereLoopBuilder::OrderExpression(const BoundOrderingTerm& term) const {
  return term.result_column.has_value() && *term.result_column < core_.result_columns.size()
             ? core_.result_columns[*term.result_column].expression
             : term.expression;
}

bool WhereLoopBuilder::IsOneRowLoop(const ReadAccessCandidate& loop) const {
  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&loop.payload); rowid != nullptr) {
    return !rowid->in_source.has_value();
  }
  const auto* index = std::get_if<IndexCandidatePlan>(&loop.payload);
  return index != nullptr && IsOneRowIndexLookup(bound_, index->node);
}

WherePathOrder WhereLoopBuilder::PathSatisfiesOrder(std::span<const std::uint16_t> prefix,
                                                    std::size_t last, PathOrderScope scope) {
  WherePathOrder result{.prefix = std::nullopt};
  SourceMask satisfied = 0;
  const SourceMask complete = (SourceMask{1} << order_terms_.size()) - 1U;
  SourceMask distinct_sources = 0;
  SourceMask ready = 0;
  bool order_distinct = true;
  for (std::size_t depth = 0; order_distinct && satisfied != complete && depth <= prefix.size();
       ++depth) {
    const auto& loop = plan_.loops[depth == prefix.size() ? last : prefix[depth]];
    if (scope == PathOrderScope::InnermostLoop && depth < prefix.size()) {
      ready |= SourceBit(loop.source_position);
      continue;
    }
    for (std::size_t term = 0; term < order_terms_.size(); ++term) {
      const SourceMask bit = SourceMask{1} << term;
      if ((satisfied & bit) != 0U) {
        continue;
      }
      if (const auto& col = order_columns_[term]; col.has_value()) {
        if (col->source_position == loop.source_position) {
          for (const SourceMask prereq : order_fixed_[term].prereqs) {
            if ((prereq & ~ready) == 0U) {
              satisfied |= bit;
              break;
            }
          }
        }
      } else if (OrderTermFixed(order_terms_[term], loop, ready)) {
        satisfied |= bit;
      }
    }
    const auto* index_plan = std::get_if<IndexCandidatePlan>(&loop.payload);
    if (!IsOneRowLoop(loop)) {
      const SourceInfo& source = source_infos_[loop.source_position];
      const CatalogIndex* index =
          index_plan != nullptr ? &catalog_->index(index_plan->node.index) : nullptr;
      if (loop.published.kind == PhysicalAccessKind::AutomaticIndex ||
          (index == nullptr && !source.rowid_eligible) ||
          (index != nullptr && index->statistics.unordered)) {
        result.prefix = std::uint8_t{0};
        return result;
      }
      const std::size_t columns = index != nullptr ? index->terms.size() : 1U;
      const std::size_t equalities =
          index_plan != nullptr ? index_plan->node.equalities.size() : 0U;
      if (index != nullptr) {
        order_distinct = index->unique;
      }
      const CatalogTable* const catalog_table =
          source.table.has_value() ? &catalog_->table(*source.table) : nullptr;
      std::optional<bool> reverse;
      bool matched_rowid = false;
      for (std::size_t position = 0; position < columns; ++position) {
        if (position < equalities && !index_plan->node.equalities[position].in_source.has_value()) {
          if (!index_plan->node.equalities[position].reject_null) {
            order_distinct = false;
          }
          continue;
        }
        const bool is_expr_term = index != nullptr && std::holds_alternative<SchemaExpression>(
                                                          index->terms[position].target);
        const LoopColumnReference available =
            index != nullptr ? IndexColumn(loop.source_position, index->terms[position])
                             : LoopColumnReference{.source_position = loop.source_position};
        const CatalogColumn* column = !is_expr_term && available.column.has_value()
                                          ? &catalog_table->columns[available.column->value]
                                          : nullptr;
        if (is_expr_term ||
            (column != nullptr && !column->effective_not_null_conflict.has_value())) {
          order_distinct = false;
        }
        std::size_t requested = 0;
        while (requested < order_terms_.size() &&
               (satisfied & (SourceMask{1} << requested)) != 0U) {
          ++requested;
        }
        bool match = requested < order_terms_.size();
        if (match) {
          const auto& order = order_terms_[requested];
          if (is_expr_term) {
            const auto& schema_expr = std::get<SchemaExpression>(index->terms[position].target);
            match = BoundExpressionMatchesIndexExpression(
                        bound_, source.id, *source.table, schema_expr,
                        BoundExpressionId{order_expr_ids_[requested]}) &&
                    CatalogNamesEqual(collations_[order.collation.value()].name,
                                      index->terms[position].collation_name);
          } else {
            const auto& needed = order_columns_[requested];
            match = needed.has_value() && *needed == available;
            if (match && column != nullptr) {
              match = CatalogNamesEqual(collations_[order.collation.value()].name,
                                        index->terms[position].collation_name);
            }
          }
          if (match) {
            const bool backwards =
                (index != nullptr && index->terms[position].order == SortOrder::Descending) !=
                (order.order == SortOrder::Descending);
            if (backwards && index_plan != nullptr && index_plan->node.like_blob_fallback) {
              match = false;
            } else if (reverse.has_value()) {
              match = *reverse == backwards;
            } else {
              reverse = backwards;
              if (backwards) {
                result.reverse_mask |= SourceBit(depth);
              }
            }
          }
          if (match && index != nullptr) {
            const auto natural = order.order == SortOrder::Descending ? BoundNullPlacement::Last
                                                                      : BoundNullPlacement::First;
            if (order.null_placement != natural) {
              match = position == equalities && !index_plan->node.like_blob_fallback &&
                      !IndexHasInSource(index_plan->node);
              if (match) {
                result.null_order_mask |= SourceBit(depth);
              }
            }
          }
        }
        if (!match) {
          if (position == 0U || (index != nullptr && position < index->key_term_count)) {
            order_distinct = false;
          }
          break;
        }
        matched_rowid = matched_rowid || (!is_expr_term && !available.column.has_value());
        satisfied |= SourceMask{1} << requested;
      }
      order_distinct = order_distinct || matched_rowid;
    }
    if (order_distinct) {
      distinct_sources |= SourceBit(loop.source_position);
      for (std::size_t term = 0; term < order_terms_.size(); ++term) {
        const SourceMask bit = SourceMask{1} << term;
        if ((satisfied & bit) != 0U) {
          continue;
        }
        const auto dependencies = order_dep_masks_[term];
        if (dependencies.has_value() && (*dependencies & ~distinct_sources) == 0U &&
            (*dependencies != 0U || (order_const_mask_ & bit) != 0U)) {
          satisfied |= bit;
        }
      }
    }
    ready |= SourceBit(loop.source_position);
  }
  if (satisfied == complete) {
    result.prefix = static_cast<std::uint8_t>(order_terms_.size());
  } else if (!order_distinct) {
    std::uint8_t count = 0;
    while (count < order_terms_.size() && (satisfied & (SourceMask{1} << count)) != 0U) {
      ++count;
    }
    result.prefix = count;
  }
  return result;
}

std::optional<LogEst> WhereLoopBuilder::FixedLimitEstimate() const {
  const BoundLimit* limit = order_request_.syntax_limit;
  if (limit == nullptr) {
    return std::nullopt;
  }
  const auto count = BoundExpressionIntegerLiteralValue(bound_.expressions(), limit->limit);
  if (!count.has_value() || *count <= 0) {
    return std::nullopt;
  }
  const LogEst estimate = ToLogEst(static_cast<std::uint64_t>(*count));
  return estimate < kDefaultSelectRows ? std::optional{estimate} : std::nullopt;
}

LogEst WhereLoopBuilder::SortingCost(std::span<const BoundOrderingTerm> unsorted_order,
                                     LogEst rows) const {
  constexpr std::size_t kColumnWidthPadding = 59;
  constexpr std::size_t kColumnsPerWidthUnit = 30;
  LogEst cost =
      rows + ToLogEst((core_.result_columns.size() + kColumnWidthPadding) / kColumnsPerWidthUnit);
  const std::size_t prefix = order_terms_.size() - unsorted_order.size();
  if (prefix != 0U) {
    constexpr std::size_t kPercent = 100;
    cost += ToLogEst((order_terms_.size() - prefix) * kPercent / order_terms_.size()) -
            kPartialSortPercentScale;
  }
  if (const auto limit = FixedLimitEstimate(); limit.has_value()) {
    cost += kLogEstScale;
    if (prefix != 0U) {
      constexpr LogEst kPartialLimitSortBias = 6;
      cost += kPartialLimitSortBias;
    }
    rows = std::min(rows, *limit);
  } else if (RequestsInputDistinct(bound_, core_, order_request_.terms.size()) &&
             rows > kLogEstScale) {
    rows -= kLogEstScale;
  }
  return cost + LogEstLogarithm(rows);
}

void WhereLoopBuilder::ProtectSelectedSearches() {
  for (std::size_t level = 0; level < plan_.level_count; ++level) {
    const auto& selected = plan_.loops[plan_.selected[level]];
    if (selected.published.kind != PhysicalAccessKind::RowIdLookup &&
        !(selected.published.kind == PhysicalAccessKind::IndexScan &&
          selected.published.equality_term_count != 0U)) {
      break;
    }
    for (auto& loop : plan_.loops) {
      if (loop.source_position == selected.source_position &&
          loop.published.kind != PhysicalAccessKind::AutomaticIndex && LoopTermCount(loop) == 0U) {
        loop.prerequisites = std::numeric_limits<SourceMask>::max();
      }
    }
  }
}

namespace {

[[nodiscard]] std::optional<std::size_t> JoinedSourceLevel(const JoinedCoreAccessAnalysis& analysis,
                                                           std::size_t source_position) noexcept {
  for (std::size_t level = 0; level < analysis.plan.level_count; ++level) {
    if (analysis.plan.loops[analysis.plan.selected[level]].source_position == source_position) {
      return level;
    }
  }
  return std::nullopt;
}

[[nodiscard]] OptimizerExpected<void> AssignJoinedTermPhases(OptimizerErrorSlot& error_slot,
                                                             JoinedCoreAccessAnalysis& analysis,
                                                             const BoundQueryView& bound) {
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[analysis.core_index]);
  const auto& plan = analysis.plan;
  const auto joins = plan.JoinKinds(core.table_sources.size());
  const bool has_right = std::ranges::any_of(joins, SourceJoinPreservesRight);
  for (ReadPredicateTerm& term : analysis.terms) {
    std::size_t floor = 0;
    std::optional<std::size_t> owner;
    if (term.constraint_owner.has_value()) {
      owner = SourcePosition(core.table_sources, *term.constraint_owner);
      if (!owner.has_value()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "joined term has no native ON owner"));
      }
    }
    for (std::size_t position = 0; position < core.table_sources.size(); ++position) {
      if (SourceJoinPreservesRight(joins[position]) && (!owner.has_value() || position <= *owner)) {
        const auto level = JoinedSourceLevel(analysis, position);
        if (!level.has_value()) {
          return std::unexpected(
              RecordInvariantFailure(error_slot, "RIGHT source is absent from selected levels"));
        }
        floor = std::max(floor, *level);
      }
    }
    SourceMask ready = 0;
    std::optional<std::size_t> evaluation;
    for (std::size_t level = 0; level < plan.level_count; ++level) {
      ready |= SourceBit(plan.loops[plan.selected[level]].source_position);
      if (level >= floor && (term.prerequisites & ~ready) == 0U) {
        evaluation = level;
        break;
      }
    }
    if (!evaluation.has_value()) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "joined predicate has no available evaluation level"));
    }
    if (owner.has_value()) {
      const auto owner_level = JoinedSourceLevel(analysis, *owner);
      if (!owner_level.has_value()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "ON owner is absent from selected levels"));
      }
      if (term.outer_on ||
          (SourceIsLeftOfRightJoin(joins, *owner) && *evaluation <= *owner_level)) {
        evaluation = owner_level;
      }
    }
    const bool preopen = term.on_source.has_value() && term.prerequisites == 0U &&
                         IsStatementGuard(bound, term.predicate) &&
                         (!owner.has_value() || !has_right);
    if (!preopen) {
      term.evaluation_source =
          core.table_sources[plan.loops[plan.selected[*evaluation]].source_position].id;
    }
    if (preopen) {
      continue;
    }
    ready = 0;
    for (std::size_t level = 0; level <= *evaluation; ++level) {
      const auto& loop = plan.loops[plan.selected[level]];
      ready |= SourceBit(loop.source_position);
      if ((term.prerequisites & ~ready) == 0U &&
          (!SourceJoinPreservesLeft(joins[loop.source_position]) || term.outer_on) &&
          (!loop.transitive || !term.equivalence)) {
        const auto term_index = static_cast<std::size_t>(&term - analysis.terms.data());
        term.consumed_by_access = term.consumed_by_access || LoopUsesTerm(loop, term_index);
      }
    }
  }
  return {};
}

}  // namespace

OptimizerExpected<void> AnalyzeNonjoinedCoreAccessInto(OptimizerErrorSlot& error_slot,
                                                       NonjoinedCoreAccessAnalysis& analysis,
                                                       const BoundQueryView& bound_select,
                                                       std::size_t core_index,
                                                       OptimizerOptions options, LogEst outer_loops,
                                                       std::optional<CoreOrderRequest> order,
                                                       ReadAccessCandidateList* recycled_loops) {
  const auto& core = std::get<BoundSelectCore>(bound_select.query_cores()[core_index]);
  analysis.core_index = core_index;
  analysis.source = ResolveCoreSource(bound_select, core_index);
  analysis.predicates = AnalyzeReadPredicate(bound_select, analysis.source, core.where);
  if (analysis.source.single_row) {
    ReadAccessCandidate& entry = analysis.access_candidates.emplace_back();
    entry.published = AccessPathCandidate{
        .kind = PhysicalAccessKind::SingleRow,
        .cost = AccessPathCost{},
    };
    analysis.output_log_est =
        RequestsInputDistinct(
            bound_select, core,
            order.has_value() ? order->terms.size() : bound_select.order_by().size())
            ? -kDistinctOutputReduction
            : 0;
    return {};
  }

  WhereLoopPlan planned{};
  if (auto ran = WhereLoopBuilder{error_slot, planned, bound_select, core_index,
                                  analysis.predicates.terms.span(), options, outer_loops, order,
                                  recycled_loops}
                     .Run();
      !ran.has_value()) {
    return std::unexpected(ran.error());
  }
  analysis.selected_access = planned.selected[0];
  analysis.direction = planned.loops[analysis.selected_access].direction;
  analysis.ordered_prefix = planned.ordered_prefix;
  analysis.output_log_est = planned.output_log_est;
  analysis.search_limited = planned.search_limited;
  analysis.access_candidates = std::move(planned.loops);

  analysis.selected_terms.AssignFalse(analysis.predicates.terms.size());
  const ReadAccessCandidate& selected = analysis.access_candidates[analysis.selected_access];
  VisitLoopTerms(selected, [&](std::size_t term) {
    analysis.selected_terms.Set(
        term, !selected.transitive || !analysis.predicates.terms[term].equivalence);
  });
  const std::size_t residual_count = analysis.selected_terms.CountFalse();
  if (residual_count > 0U) {
    analysis.residuals.reserve(residual_count);
    for (std::size_t term = 0; term < analysis.predicates.terms.size(); ++term) {
      if (!analysis.selected_terms.Test(term)) {
        analysis.residuals.push_back(analysis.predicates.terms[term].predicate);
      }
    }
  }
  return {};
}

PhysicalCoreAccessPlan PublishCoreAccessPlan(const NonjoinedCoreAccessAnalysis& analysis,
                                             bool publish_candidates) {
  PhysicalCoreAccessPlan published{
      .core_index = analysis.core_index,
      .candidates = {},
      .selected_candidate = analysis.selected_access,
      .search_limited = analysis.search_limited,
  };
  if (publish_candidates) {
    published.candidates.reserve(analysis.access_candidates.size());
    for (const ReadAccessCandidate& candidate : analysis.access_candidates) {
      published.candidates.push_back(candidate.published);
    }
  }
  return published;
}

PhysicalNodePayload BuildNonjoinedAccessLeaf(const NonjoinedCoreAccessAnalysis& analysis) {
  if (analysis.source.single_row) {
    return PhysicalSingleRowNode{.core_index = analysis.core_index};
  }
  const ReadAccessCandidate& selected = analysis.access_candidates[analysis.selected_access];
  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&selected.payload); rowid != nullptr) {
    return PhysicalRowIdLookupNode{
        .core_index = analysis.core_index,
        .source = analysis.source.id,
        .source_kind = analysis.source.source_kind,
        .table = analysis.source.table,
        .root_page = analysis.source.root_page,
        .key = rowid->key,
        .constraint =
            PhysicalAccessPredicate{
                .predicate = rowid->constraint.predicate,
                .conjunct_position = rowid->constraint.conjunct_position,
                .origin = rowid->constraint.origin,
            },
        .in_source = rowid->in_source,
        .direction = analysis.direction,
    };
  }
  if (const auto* range = std::get_if<RowIdRangeCandidatePlan>(&selected.payload);
      range != nullptr) {
    PhysicalRowIdRangeNode node = range->node;
    node.core_index = analysis.core_index;
    node.direction = analysis.direction;
    return node;
  }
  if (const auto* index = std::get_if<IndexCandidatePlan>(&selected.payload); index != nullptr) {
    PhysicalIndexScanNode node = index->node.ToPhysicalNode();
    node.core_index = analysis.core_index;
    node.direction = analysis.direction;
    return node;
  }
  return PhysicalTableScanNode{
      .core_index = analysis.core_index,
      .source = analysis.source.id,
      .source_kind = analysis.source.source_kind,
      .table = analysis.source.table,
      .subquery = analysis.source.subquery,
      .root_page = analysis.source.root_page,
      .direction = analysis.direction,
      .virtual_table = selected.virtual_table,
  };
}

OptimizerExpected<void> AnalyzeJoinedCoreAccessInto(
    OptimizerErrorSlot& error_slot, JoinedCoreAccessAnalysis& analysis, const BoundQueryView& bound,
    std::size_t core_index, OptimizerOptions options, LogEst outer_loops,
    std::optional<CoreOrderRequest> order, ReadAccessCandidateList* recycled_loops) {
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[core_index]);
  analysis.core_index = core_index;
  analysis.terms = CollectLoopTerms(bound, core);
  if (auto ran =
          WhereLoopBuilder{error_slot, analysis.plan, bound, core_index, analysis.terms.span(),
                           options, outer_loops, order, recycled_loops}
              .Run();
      !ran.has_value()) {
    return std::unexpected(ran.error());
  }
  if (auto assigned = AssignJoinedTermPhases(error_slot, analysis, bound); !assigned.has_value()) {
    return std::unexpected(assigned.error());
  }
  return {};
}

PhysicalCoreAccessPlan PublishJoinedCoreAccessPlan(const JoinedCoreAccessAnalysis& analysis,
                                                   const BoundQueryView& bound,
                                                   PhysicalPlanPool* pool) {
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[analysis.core_index]);
  PhysicalCoreAccessPlan published{
      .core_index = analysis.core_index,
      .candidates = {},
      .search_limited = analysis.plan.search_limited,
      .ordered_inner_loop = analysis.plan.ordered_inner_loop,
  };
  for (std::size_t position = 0; position < core.table_sources.size(); ++position) {
    const auto join = analysis.plan.effective_joins[position];
    if (SourceJoinPreservesLeft(join) || SourceJoinPreservesRight(join)) {
      published.outer_on_owners |= SourceBit(position);
    }
  }
  if (pool != nullptr && pool->source_order.capacity() != 0U) {
    published.source_order = std::move(pool->source_order);
    published.source_order.clear();
  }
  published.source_order.reserve(analysis.plan.level_count);
  for (std::size_t level = 0; level < analysis.plan.level_count; ++level) {
    published.source_order.push_back(
        core.table_sources[analysis.plan.loops[analysis.plan.selected[level]].source_position].id);
  }
  return published;
}

OptimizerExpected<PhysicalNodePayload> BuildJoinedAccessLeaf(
    OptimizerErrorSlot& error_slot, const JoinedCoreAccessAnalysis& analysis,
    const BoundQueryView& bound, BoundSourceId source_id) {
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[analysis.core_index]);
  const auto position = SourcePosition(core.table_sources, source_id);
  const auto level = position.has_value() ? JoinedSourceLevel(analysis, *position) : std::nullopt;
  if (!level.has_value()) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "joined leaf has no selected access"));
  }
  const auto& selected = analysis.plan.loops[analysis.plan.selected[*level]];
  const SourceInfo source = ResolveTableSource(bound, core.table_sources[*position]);
  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&selected.payload); rowid != nullptr) {
    return PhysicalRowIdLookupNode{
        .core_index = analysis.core_index,
        .source = source_id,
        .source_kind = source.source_kind,
        .table = source.table,
        .root_page = source.root_page,
        .key = rowid->key,
        .constraint =
            PhysicalAccessPredicate{.predicate = rowid->constraint.predicate,
                                    .conjunct_position = rowid->constraint.conjunct_position,
                                    .origin = rowid->constraint.origin},
        .in_source = rowid->in_source,
        .direction = selected.direction,
    };
  }
  if (const auto* range = std::get_if<RowIdRangeCandidatePlan>(&selected.payload);
      range != nullptr) {
    PhysicalRowIdRangeNode node = range->node;
    node.direction = selected.direction;
    return node;
  }
  if (const auto* index = std::get_if<IndexCandidatePlan>(&selected.payload); index != nullptr) {
    PhysicalIndexScanNode node = index->node.ToPhysicalNode();
    node.direction = selected.direction;
    return node;
  }
  if (const auto* automatic = std::get_if<AutomaticCandidatePlan>(&selected.payload);
      automatic != nullptr) {
    if (!automatic->completed.has_value()) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "selected automatic loop was not completed"));
    }
    PhysicalAutomaticIndexNode node = *automatic->completed;
    node.direction = selected.direction;
    return node;
  }
  if (selected.published.kind != PhysicalAccessKind::TableScan) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "joined selected access has an unsupported payload"));
  }
  return PhysicalTableScanNode{
      .core_index = analysis.core_index,
      .source = source_id,
      .source_kind = source.source_kind,
      .table = source.table,
      .subquery = source.subquery,
      .root_page = source.root_page,
      .direction = selected.direction,
      .virtual_table = selected.virtual_table,
  };
}

OptimizerExpected<PhysicalNodePayload> TakeJoinedAccessLeaf(OptimizerErrorSlot& error_slot,
                                                            JoinedCoreAccessAnalysis& analysis,
                                                            const BoundQueryView& bound,
                                                            BoundSourceId source_id,
                                                            PhysicalPlanPool* pool) {
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[analysis.core_index]);
  const auto position = SourcePosition(core.table_sources, source_id);
  const auto level = position.has_value() ? JoinedSourceLevel(analysis, *position) : std::nullopt;
  if (!level.has_value()) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "joined leaf has no selected access"));
  }
  auto& selected = analysis.plan.loops[analysis.plan.selected[*level]];
  const SourceInfo source = ResolveTableSource(bound, core.table_sources[*position]);
  if (auto* rowid = std::get_if<RowIdCandidatePlan>(&selected.payload); rowid != nullptr) {
    return PhysicalRowIdLookupNode{
        .core_index = analysis.core_index,
        .source = source_id,
        .source_kind = source.source_kind,
        .table = source.table,
        .root_page = source.root_page,
        .key = rowid->key,
        .constraint =
            PhysicalAccessPredicate{.predicate = rowid->constraint.predicate,
                                    .conjunct_position = rowid->constraint.conjunct_position,
                                    .origin = rowid->constraint.origin},
        .in_source = std::move(rowid->in_source),
        .direction = selected.direction,
    };
  }
  if (auto* range = std::get_if<RowIdRangeCandidatePlan>(&selected.payload); range != nullptr) {
    PhysicalRowIdRangeNode node = std::move(range->node);
    node.direction = selected.direction;
    return node;
  }
  if (auto* index = std::get_if<IndexCandidatePlan>(&selected.payload); index != nullptr) {
    PhysicalIndexScanNode node =
        index->node.TakePhysicalNode(pool != nullptr ? &pool->index_equalities : nullptr);
    node.direction = selected.direction;
    return node;
  }
  if (auto* automatic = std::get_if<AutomaticCandidatePlan>(&selected.payload);
      automatic != nullptr) {
    if (!automatic->completed.has_value()) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "selected automatic loop was not completed"));
    }
    PhysicalAutomaticIndexNode node = std::move(*automatic->completed);
    node.direction = selected.direction;
    return node;
  }
  if (selected.published.kind != PhysicalAccessKind::TableScan) {
    return std::unexpected(
        RecordInvariantFailure(error_slot, "joined selected access has an unsupported payload"));
  }
  return PhysicalTableScanNode{
      .core_index = analysis.core_index,
      .source = source_id,
      .source_kind = source.source_kind,
      .table = source.table,
      .subquery = source.subquery,
      .root_page = source.root_page,
      .direction = selected.direction,
      .virtual_table = std::move(selected.virtual_table),
  };
}

std::vector<PhysicalJoinPredicatePlacement> PublishJoinedPredicates(
    const JoinedCoreAccessAnalysis& analysis, BoundSourceId owner, PhysicalPlanPool* pool) {
  std::size_t count = 0U;
  for (const ReadPredicateTerm& term : analysis.terms) {
    if (term.on_source == owner) {
      ++count;
    }
  }
  std::vector<PhysicalJoinPredicatePlacement> predicates;
  if (count == 0U) {
    return predicates;
  }
  if (pool != nullptr) {
    predicates = pool->TakeJoinPredicates();
  }
  predicates.reserve(count);
  for (const ReadPredicateTerm& term : analysis.terms) {
    if (term.on_source == owner) {
      predicates.push_back(PhysicalJoinPredicatePlacement{
          .predicate = term.predicate,
          .conjunct_position = term.conjunct_position,
          .source = term.evaluation_source,
          .consumed_by_access = term.consumed_by_access,
          .outer_on = term.outer_on,
      });
    }
  }
  return predicates;
}

OptimizerExpected<PhysicalFilterNode> PublishJoinedFilter(OptimizerErrorSlot& error_slot,
                                                          const JoinedCoreAccessAnalysis& analysis,
                                                          const BoundQueryView& bound,
                                                          PhysicalNodeId input,
                                                          PhysicalPlanPool* pool) {
  PhysicalFilterNode filter{.input = input};
  if (pool != nullptr) {
    if (pool->filter_predicates.capacity() != 0U) {
      filter.predicates = std::move(pool->filter_predicates);
      filter.predicates.clear();
    }
    if (pool->filter_sources.capacity() != 0U) {
      filter.predicate_sources = std::move(pool->filter_sources);
      filter.predicate_sources.clear();
    }
  }
  for (const ReadPredicateTerm& term : analysis.terms) {
    if (term.origin != PhysicalPredicateOrigin::Where) {
      continue;
    }
    if (IsStatementGuard(bound, term.predicate)) {
      filter.guards.push_back(term.predicate);
    } else if (!term.consumed_by_access) {
      if (!term.evaluation_source.has_value()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "joined WHERE term has no evaluation source"));
      }
      filter.predicates.push_back(term.predicate);
      filter.predicate_sources.push_back(*term.evaluation_source);
    }
  }
  return filter;
}

bool MatchesJoinedAccess(const PhysicalNode& actual, const PhysicalNodePayload& expected) {
  return std::visit(
      [&](const auto& node) {
        using Node = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<Node, PhysicalTableScanNode> ||
                      std::is_same_v<Node, PhysicalRowIdLookupNode> ||
                      std::is_same_v<Node, PhysicalRowIdRangeNode> ||
                      std::is_same_v<Node, PhysicalIndexScanNode> ||
                      std::is_same_v<Node, PhysicalAutomaticIndexNode>) {
          const auto* value = std::get_if<Node>(&actual.payload);
          return value != nullptr && *value == node;
        } else {
          return false;
        }
      },
      expected);
}

bool MatchesNonjoinedAccess(const PhysicalNode& actual, const PhysicalNodePayload& expected) {
  return std::visit(
      [&](const auto& node) {
        using Node = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<Node, PhysicalEmptyNode> ||
                      std::is_same_v<Node, PhysicalSingleRowNode> ||
                      std::is_same_v<Node, PhysicalTableScanNode> ||
                      std::is_same_v<Node, PhysicalRowIdLookupNode> ||
                      std::is_same_v<Node, PhysicalRowIdRangeNode> ||
                      std::is_same_v<Node, PhysicalIndexScanNode>) {
          const auto* value = std::get_if<Node>(&actual.payload);
          return value != nullptr && *value == node;
        } else {
          return false;
        }
      },
      expected);
}

bool MatchesIndexScan(
    const PhysicalIndexScanNode& actual, const IndexCandidateNode& expected, std::size_t core_index,
    PhysicalScanDirection direction, std::span<const PhysicalIndexEquality> equalities,
    std::span<const PhysicalCoveringIndexExpression> covering_expressions) noexcept {
  const bool range_matches = actual.range.has_value() == expected.range.has_value() &&
                             (!actual.range.has_value() || *actual.range == *expected.range);
  return actual.core_index == core_index && actual.source == expected.source &&
         actual.table == expected.table && actual.table_root_page == expected.table_root_page &&
         actual.index == expected.index && actual.index_root_page == expected.index_root_page &&
         std::ranges::equal(actual.equalities, equalities) && range_matches &&
         actual.covering == expected.covering &&
         std::ranges::equal(actual.covering_expressions, covering_expressions) &&
         actual.direction == direction &&
         actual.two_pass_null_order == expected.two_pass_null_order &&
         actual.like_blob_fallback == expected.like_blob_fallback;
}

std::optional<std::size_t> SourcePosition(std::span<const BoundTableSource> sources,
                                          BoundSourceId source) noexcept {
  const auto found = std::ranges::find(sources, source, &BoundTableSource::id);
  return found == sources.end() ? std::nullopt
                                : std::optional{static_cast<std::size_t>(found - sources.begin())};
}

OptimizerError OptimizerFailure(OptimizerErrorCode code, std::string_view detail) {
  return OptimizerError{.code = code, .detail = std::string{detail}};
}

OptimizerError InvariantFailure(std::string_view detail) {
  return OptimizerFailure(OptimizerErrorCode::InternalInvariant, detail);
}

OptimizeFailure RecordOptimizerFailure(OptimizerErrorSlot& slot, OptimizerErrorCode code,
                                       std::string_view detail) {
  slot.error = OptimizerError{.code = code, .detail = std::string{detail}};
  return OptimizeFailure{};
}

OptimizeFailure RecordOptimizerFailureOwned(OptimizerErrorSlot& slot, OptimizerErrorCode code,
                                            std::string detail) {
  slot.error = OptimizerError{.code = code, .detail = std::move(detail)};
  return OptimizeFailure{};
}

OptimizeFailure RecordOptimizerError(OptimizerErrorSlot& slot, OptimizerError error) noexcept {
  slot.error = std::move(error);
  return OptimizeFailure{};
}

OptimizeFailure RecordInvariantFailure(OptimizerErrorSlot& slot, std::string_view detail) {
  return RecordOptimizerFailure(slot, OptimizerErrorCode::InternalInvariant, detail);
}

OptimizerError TakeRecordedOptimizerFailure(OptimizerErrorSlot& slot) noexcept {
  assert(slot.error.has_value());
  if (slot.error.has_value()) {
    OptimizerError out = std::move(*slot.error);
    slot.error.reset();
    return out;
  }
  return OptimizerError{.code = OptimizerErrorCode::InternalInvariant};
}

OptimizerErrorCode CurrentOptimizerErrorCode(const OptimizerErrorSlot& slot) noexcept {
  assert(slot.error.has_value());
  return slot.error.has_value() ? slot.error->code : OptimizerErrorCode::InternalInvariant;
}

bool OrderingTermsEqual(const BoundOrderingTerm& left, const BoundOrderingTerm& right) noexcept {
  return left.expression == right.expression && left.collation == right.collation &&
         left.order == right.order && left.null_placement == right.null_placement &&
         left.result_column == right.result_column &&
         left.explicit_collation == right.explicit_collation;
}

}  // namespace modern_sqlite::optimizer_detail
