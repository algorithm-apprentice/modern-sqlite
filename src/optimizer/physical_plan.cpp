#include "physical_plan_internal.hpp"

namespace modern_sqlite {

struct PhysicalPlan::Impl {
  Impl(LogicalPlan input, OptimizerOptions configuration) noexcept
      : logical_plan(std::move(input)), options(configuration) {}

  void ResetForPool() noexcept {
    if (pooled_reset_) {
      return;
    }
    logical_plan.reset();
    options = {};
    if (!root_query.nodes.empty() || root_query.root_core_access.has_value() ||
        !root_query.core_orders.empty() || !root_query.core_accesses.empty()) {
      pool.HarvestQuery(root_query);
    }
    root_query.query = BoundQueryId{0};
    if (!root_query.nodes.empty()) {
      root_query.nodes.clear();
    }
    if (root_query.nodes.capacity() > 64U) {
      std::vector<PhysicalNode>{}.swap(root_query.nodes);
    }
    root_query.root_core_access.reset();
    if (!root_query.core_accesses.empty()) {
      root_query.core_accesses.clear();
    }
    if (root_query.core_accesses.capacity() > 8U) {
      std::vector<PhysicalCoreAccessPlan>{}.swap(root_query.core_accesses);
    }
    if (!root_query.core_orders.empty()) {
      root_query.core_orders.clear();
    }
    if (root_query.core_orders.capacity() > 8U) {
      std::vector<PhysicalCoreOrderPlan>{}.swap(root_query.core_orders);
    }
    root_query.root = PhysicalNodeId{0};
    root_query.use_decorrelated = false;
    if (!nested_queries.empty()) {
      nested_queries.clear();
    }
    if (nested_queries.capacity() > 8U) {
      std::vector<PhysicalQueryPlan>{}.swap(nested_queries);
    }
    recycled_where_loops.clear_and_trim(32U);
    pooled_reset_ = true;
  }

  void Reinitialize(LogicalPlan input, OptimizerOptions configuration) noexcept {
    if (!pooled_reset_) {
      ResetForPool();
    }
    pooled_reset_ = false;
    logical_plan.emplace(std::move(input));
    options = configuration;
  }

  std::optional<LogicalPlan> logical_plan;
  OptimizerOptions options;
  PhysicalQueryPlan root_query;
  std::vector<PhysicalQueryPlan> nested_queries;
  optimizer_detail::ReadAccessCandidateList recycled_where_loops;
  optimizer_detail::PhysicalPlanPool pool;
  bool pooled_reset_ = false;
};

struct PhysicalMutationPlan::Impl {
  Impl(LogicalMutationPlan input, PhysicalMutationPayload mutation,
       OptimizerOptions configuration) noexcept
      : logical_plan(std::move(input)), payload(std::move(mutation)), options(configuration) {}

  LogicalMutationPlan logical_plan;
  PhysicalMutationPayload payload;
  OptimizerOptions options;
  std::vector<PhysicalQueryPlan> nested_queries;
};

[[nodiscard]] std::span<const PhysicalCoreAccessPlan> CoreAccessPlans(
    const PhysicalQueryPlan& plan) noexcept {
  if (!plan.core_accesses.empty()) {
    return plan.core_accesses;
  }
  return plan.root_core_access.has_value()
             ? std::span<const PhysicalCoreAccessPlan>{&*plan.root_core_access, 1U}
             : std::span<const PhysicalCoreAccessPlan>{};
}

namespace optimizer_detail {

class PhysicalPlanBuilder final {
  friend class PhysicalStatementPlanBuilder;

 public:
  [[nodiscard]] static OptimizerExpected<std::optional<std::vector<std::size_t>>>
  ComputeTopologicalQueryOrder(OptimizerErrorSlot& error_slot, const BoundSelect& bound,
                               std::size_t first_index) {
    const std::size_t count = bound.query_count();
    if (first_index >= count) {
      return std::optional<std::vector<std::size_t>>{};
    }
    bool needs_reorder = false;
    for (std::size_t index = first_index; index < count; ++index) {
      const BoundQuery& declaration = bound.query(BoundQueryId{static_cast<std::uint32_t>(index)});
      if (first_index > 0U && !declaration.parent.has_value()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "mutation query has an invalid lexical parent"));
      }
      if (declaration.parent.has_value()) {
        const std::size_t parent = declaration.parent->value();
        if (parent >= count || parent == index) {
          return std::unexpected(
              RecordInvariantFailure(error_slot, "query parent is out of range"));
        }
        if (parent >= index) {
          needs_reorder = true;
        }
      }
    }
    if (!needs_reorder) {
      return std::optional<std::vector<std::size_t>>{};
    }
    const std::size_t needed = count - first_index;
    std::vector<std::size_t> order;
    order.reserve(needed);
    std::vector<std::vector<std::size_t>> children(count);
    std::vector<std::size_t> ready;
    ready.reserve(needed);
    for (std::size_t index = first_index; index < count; ++index) {
      const BoundQuery& declaration = bound.query(BoundQueryId{static_cast<std::uint32_t>(index)});
      if (!declaration.parent.has_value() || declaration.parent->value() < first_index) {
        ready.push_back(index);
      } else {
        children[declaration.parent->value()].push_back(index);
      }
    }
    for (std::size_t head = 0; head < ready.size(); ++head) {
      const std::size_t current = ready[head];
      order.push_back(current);
      for (const std::size_t child : children[current]) {
        ready.push_back(child);
      }
    }
    if (order.size() != needed) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "query parent hierarchy contains a cycle"));
    }
    return std::optional<std::vector<std::size_t>>{std::move(order)};
  }

  [[nodiscard]] static OptimizeLogicalPlanResult Build(
      LogicalPlan logical_plan, OptimizerOptions options,
      std::unique_ptr<PhysicalPlan::Impl>* recycled_storage = nullptr) {
    if (!logical_plan.valid()) {
      return std::unexpected{
          OptimizerFailure(OptimizerErrorCode::InvalidInput, "logical plan is invalid")};
    }
    std::unique_ptr<PhysicalPlan::Impl> impl;
    if (recycled_storage != nullptr && *recycled_storage != nullptr) {
      impl = std::move(*recycled_storage);
      impl->Reinitialize(std::move(logical_plan), options);
    } else {
      impl = std::make_unique<PhysicalPlan::Impl>(std::move(logical_plan), options);
    }
    OptimizerErrorSlot error_slot{};
    const auto fail = [&]() -> OptimizeLogicalPlanResult {
      if (recycled_storage != nullptr) {
        impl->ResetForPool();
        *recycled_storage = std::move(impl);
      }
      return std::unexpected(TakeRecordedOptimizerFailure(error_slot));
    };
    const LogicalPlan& logical_ref = AssumePresent(impl->logical_plan);
    const BoundSelect& bound = logical_ref.bound_select();
    const std::size_t count = bound.query_count();
    if (count > 1U) {
      impl->nested_queries.resize(count - 1U);
    }
    std::optional<std::vector<std::size_t>> plan_order_val;
    if (count > 1U) {
      auto plan_order = ComputeTopologicalQueryOrder(error_slot, bound, 0U);
      if (!plan_order.has_value()) {
        return fail();
      }
      plan_order_val = std::move(*plan_order);
    }
    std::vector<std::optional<LogEst>> invocation_estimates;
    bool has_live_nested = false;
    for (std::size_t idx = 1U; idx < count; ++idx) {
      if (!bound.query(BoundQueryId{static_cast<std::uint32_t>(idx)}).elided) {
        has_live_nested = true;
        break;
      }
    }
    if (has_live_nested) {
      invocation_estimates.resize(count);
    }
    const auto build_one = [&](std::size_t index) -> OptimizerExpected<void> {
      const BoundQueryId id{static_cast<std::uint32_t>(index)};
      PhysicalQueryPlan& query = index == 0U ? impl->root_query : impl->nested_queries[index - 1U];
      query.query = id;
      if (index > 0U && bound.query(id).elided) {
        return {};
      }
      // Unemitted binding-only owners retain the native initial context.
      const LogEst outer_loops =
          invocation_estimates.empty() ? 0 : invocation_estimates[index].value_or(0);
      return BuildQuery(error_slot, LogicalQueryView{logical_ref, id}, &query, impl->options,
                        outer_loops, invocation_estimates, &impl->recycled_where_loops,
                        index == 0U ? &impl->pool : nullptr);
    };
    if (plan_order_val.has_value()) {
      for (const std::size_t index : *plan_order_val) {
        if (const auto built = build_one(index); !built.has_value()) {
          return fail();
        }
      }
    } else if (!has_live_nested) {
      if (const auto built = build_one(0U); !built.has_value()) {
        return fail();
      }
      for (std::size_t index = 1U; index < count; ++index) {
        impl->nested_queries[index - 1U].query = BoundQueryId{static_cast<std::uint32_t>(index)};
      }
    } else {
      for (std::size_t index = 0; index < count; ++index) {
        if (const auto built = build_one(index); !built.has_value()) {
          return fail();
        }
      }
    }
    // Cost-based gate for correlated subquery decorrelation.
    for (std::size_t idx = 1U; has_live_nested && idx < count; ++idx) {
      const BoundQueryId id{static_cast<std::uint32_t>(idx)};
      const BoundQuery& q = bound.query(id);
      if (q.elided || !q.decorrelated.has_value() || !q.parent.has_value()) {
        continue;
      }
      const BoundQueryId bq_id = q.decorrelated->build_query;
      if (bq_id.value() == 0U || bq_id.value() >= count) {
        continue;
      }
      LogEst effective_loops =
          idx < invocation_estimates.size() ? invocation_estimates[idx].value_or(0) : 0;
      const BoundQuery& parent_q = bound.query(*q.parent);
      const auto* parent_core =
          parent_q.core_begin < bound.query_cores().size()
              ? std::get_if<BoundSelectCore>(&bound.query_cores()[parent_q.core_begin])
              : nullptr;
      if (parent_q.order_by.empty() && parent_q.limit.has_value() &&
          !parent_q.limit->offset.has_value() &&
          (parent_core == nullptr ||
           (!parent_core->where.has_value() && !parent_core->aggregate.has_value()))) {
        if (const auto lim =
                BoundExpressionIntegerLiteralValue(bound.expressions(), parent_q.limit->limit);
            lim.has_value() && *lim >= 0) {
          effective_loops = std::min(effective_loops, ToLogEst(static_cast<std::uint64_t>(*lim)));
        }
      }
      if (effective_loops <= 10) {
        continue;
      }
      const PhysicalQueryPlan& corr_plan = impl->nested_queries[idx - 1U];
      const bool corr_has_table_scan =
          std::ranges::any_of(corr_plan.nodes, [](const PhysicalNode& node) noexcept {
            return std::holds_alternative<PhysicalTableScanNode>(node.payload);
          });
      const bool corr_has_selective_seek =
          !corr_has_table_scan &&
          std::ranges::any_of(corr_plan.nodes, [](const PhysicalNode& node) noexcept {
            if (std::holds_alternative<PhysicalRowIdLookupNode>(node.payload) ||
                std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload)) {
              return true;
            }
            if (const auto* iscan = std::get_if<PhysicalIndexScanNode>(&node.payload);
                iscan != nullptr) {
              return !iscan->equalities.empty();
            }
            return false;
          });
      if (!corr_has_selective_seek) {
        impl->nested_queries[idx - 1U].use_decorrelated = true;
      } else {
        const LogEst build_rows =
            ToLogEst(EstimateSubqueryRows(BoundQueryView{bound, bq_id}, bq_id));
        const LogEst build_bias =
            q.decorrelated->kind == BoundDecorrelationKind::ScalarAggregate ? 15 : 10;
        const LogEst decorrelated_cost = AddLogEst(build_rows + build_bias, effective_loops + 5);
        const LogEst correlated_cost = effective_loops + 40;
        if (decorrelated_cost < correlated_cost) {
          impl->nested_queries[idx - 1U].use_decorrelated = true;
        }
      }
    }
    return PhysicalPlan{std::move(impl)};
  }

 private:
  [[nodiscard]] static bool RecordExpressionLoops(const BoundQueryView& bound,
                                                  BoundExpressionId expression, LogEst loops,
                                                  std::span<std::optional<LogEst>> invocations) {
    if (invocations.empty()) {
      return true;
    }
    const auto query = [&](BoundQueryId id) -> std::optional<std::span<const BoundQueryCapture>> {
      if (id.value() >= invocations.size()) {
        return std::nullopt;
      }
      if (bound.owner().query(id).parent == bound.query().id &&
          !invocations[id.value()].has_value()) {
        invocations[id.value()] = loops;
      }
      return std::span<const BoundQueryCapture>{};
    };
    auto dependency = [](const BoundQueryCapture&) { return true; };
    return binder_detail::VisitQueryDependencies(bound.expressions(), bound.source_columns(),
                                                 expression, query, BoundSourceDependency::Value,
                                                 dependency);
  }

  [[nodiscard]] static OptimizerExpected<void> RecordCoreLoops(
      OptimizerErrorSlot& error_slot, const BoundQueryView& bound, std::size_t core_index,
      std::optional<PhysicalAggregateStrategy> strategy, LogEst outer_loops, LogEst output,
      std::span<std::optional<LogEst>> invocations) {
    if (invocations.empty()) {
      return {};
    }
    const auto record = [&](BoundExpressionId expression, LogEst loops) {
      return RecordExpressionLoops(bound, expression, loops, invocations);
    };
    bool valid = true;
    if (const auto* core = std::get_if<BoundSelectCore>(&bound.query_cores()[core_index]);
        core != nullptr) {
      const LogEst active = outer_loops + output;
      if (core->where.has_value()) {
        valid &= record(*core->where, active);
      }
      for (const auto& source : core->table_sources) {
        if (source.subquery.has_value() && source.subquery->value() < invocations.size() &&
            !invocations[source.subquery->value()].has_value()) {
          invocations[source.subquery->value()] = outer_loops;
        }
        for (const BoundVirtualArgument& arg : source.virtual_arguments) {
          valid &= record(arg.expression, active);
        }
        if (const std::optional<BoundExpressionId> on_expr = source.on; on_expr.has_value()) {
          valid &= record(*on_expr, active);
        }
      }
      const LogEst group_output_loops =
          (core->aggregate.has_value() && !core->aggregate->group_by.empty())
              ? std::max<LogEst>(outer_loops, active > 20 ? active - 20 : active)
              : outer_loops;
      if (core->aggregate.has_value()) {
        const auto& aggregate = *core->aggregate;
        for (const auto& term : aggregate.group_by) {
          valid &= record(term.expression, active);
        }
        const LogEst input =
            strategy == PhysicalAggregateStrategy::SortedGroup ? outer_loops : active;
        for (const auto id : aggregate.invocations) {
          const auto& invocation = bound.aggregate_invocations()[id.value()];
          if (invocation.filter.has_value()) {
            valid &= record(*invocation.filter, input);
          }
          for (const auto& term : invocation.order_by) {
            valid &= record(term.expression, input);
          }
          for (const auto argument : invocation.arguments) {
            valid &= record(argument, input);
          }
        }
        if (aggregate.having.has_value()) {
          valid &= record(*aggregate.having, group_output_loops);
        }
      }
      const LogEst result = !BoundQueryRequiresResultValues(bound.query(), bound.expressions())
                                ? 0
                                : (core->aggregate.has_value() ? group_output_loops : active);
      for (const auto& column : core->result_columns) {
        valid &= record(column.expression, result);
      }
      for (const auto& term : bound.order_by()) {
        valid &= record(term.expression, result);
      }
    } else {
      const auto& values = std::get<BoundValuesCore>(bound.query_cores()[core_index]);
      const bool first_only =
          BoundValuesGenerateOnlyFirstRow(bound.query(), values.schedule, values.chunks);
      const std::size_t row_count = first_only ? 1U : values.rows.size();
      const LogEst generation_loops =
          first_only && !BoundQueryRequiresResultValues(bound.query(), bound.expressions())
              ? 0
              : outer_loops;
      for (std::size_t row = 0; row < row_count; ++row) {
        for (const auto expression : values.rows[row]) {
          valid &= record(expression, generation_loops);
        }
      }
    }
    if (!valid) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "nested query context has invalid dependencies"));
    }
    return {};
  }

  [[nodiscard]] static OptimizerExpected<void> BuildQuery(
      OptimizerErrorSlot& error_slot, const LogicalQueryView& logical_plan, PhysicalQueryPlan* impl,
      OptimizerOptions options, LogEst outer_loops, std::span<std::optional<LogEst>> invocations,
      ReadAccessCandidateList* recycled_loops = nullptr, PhysicalPlanPool* pool = nullptr) {
    if (const auto& recursive = logical_plan.bound_select().query().recursive;
        recursive != nullptr) {
      if (!invocations.empty()) {
        if (recursive->base_query.value() < invocations.size() &&
            !invocations[recursive->base_query.value()].has_value()) {
          invocations[recursive->base_query.value()] = outer_loops;
        }
        for (const BoundQueryId step_query : recursive->step_queries) {
          if (step_query.value() < invocations.size() &&
              !invocations[step_query.value()].has_value()) {
            invocations[step_query.value()] = outer_loops;
          }
        }
      }
      if (recursive->limit.has_value() &&
          (!RecordExpressionLoops(logical_plan.bound_select(), recursive->limit->limit, outer_loops,
                                  invocations) ||
           (recursive->limit->offset.has_value() &&
            !RecordExpressionLoops(logical_plan.bound_select(), *recursive->limit->offset,
                                   outer_loops, invocations)))) {
        return std::unexpected(RecordInvariantFailure(
            error_slot, "recursive query limit has invalid nested dependencies"));
      }
      impl->nodes.reserve(2U);
      impl->nodes.push_back(PhysicalNode{
          .payload =
              PhysicalRecursiveNode{
                  .base_query = recursive->base_query,
                  .step_queries = recursive->step_queries,
              },
      });
      impl->nodes.push_back(PhysicalNode{
          .payload =
              PhysicalOutputNode{.input = PhysicalNodeId{0}, .logical_output = logical_plan.root()},
      });
      impl->root = PhysicalNodeId{1};
      return {};
    }
    if (const auto& window = logical_plan.bound_select().query().window; window != nullptr) {
      if (!invocations.empty() && window->input_query.value() < invocations.size() &&
          !invocations[window->input_query.value()].has_value()) {
        invocations[window->input_query.value()] = outer_loops;
      }
      for (const BoundWindowInvocation& inv : window->invocations) {
        if ((inv.start_offset.has_value() &&
             !RecordExpressionLoops(logical_plan.bound_select(), *inv.start_offset, outer_loops,
                                    invocations)) ||
            (inv.end_offset.has_value() &&
             !RecordExpressionLoops(logical_plan.bound_select(), *inv.end_offset, outer_loops,
                                    invocations))) {
          return std::unexpected(RecordInvariantFailure(
              error_slot, "window frame offset has invalid nested dependencies"));
        }
      }
      impl->nodes.reserve(2U);
      impl->nodes.push_back(PhysicalNode{
          .payload = PhysicalWindowNode{.input_query = window->input_query},
      });
      impl->nodes.push_back(PhysicalNode{
          .payload =
              PhysicalOutputNode{.input = PhysicalNodeId{0}, .logical_output = logical_plan.root()},
      });
      impl->root = PhysicalNodeId{1};
      return {};
    }
    if (const auto* limit = logical_plan.bound_select().limit();
        limit != nullptr && (!RecordExpressionLoops(logical_plan.bound_select(), limit->limit,
                                                    outer_loops, invocations) ||
                             (limit->offset.has_value() &&
                              !RecordExpressionLoops(logical_plan.bound_select(), *limit->offset,
                                                     outer_loops, invocations)))) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "query limit has invalid nested dependencies"));
    }
    if (IsAdvancedLogicalPlan(logical_plan)) {
      return BuildAdvanced(error_slot, logical_plan, impl, options, outer_loops, invocations,
                           recycled_loops, pool);
    }

    NonjoinedCoreAccessAnalysis access{};
    if (auto analyzed =
            AnalyzeNonjoinedCoreAccessInto(error_slot, access, logical_plan.bound_select(), 0U,
                                           options, outer_loops, std::nullopt, recycled_loops);
        !analyzed.has_value()) {
      return std::unexpected(analyzed.error());
    }
    if (auto recorded = RecordCoreLoops(error_slot, logical_plan.bound_select(), 0U, std::nullopt,
                                        outer_loops, access.output_log_est, invocations);
        !recorded.has_value()) {
      return recorded;
    }
    ReadPredicateAnalysis& predicates = access.predicates;
    std::vector<BoundExpressionId>& residuals = access.residuals;
#ifndef NDEBUG
    access.published_guards = predicates.guards;
    access.published_residuals = residuals;
#endif

    const bool ordered = !logical_plan.bound_select().order_by().empty();
    const std::size_t node_count =
        2U + static_cast<std::size_t>(!predicates.guards.empty()) +
        static_cast<std::size_t>(!residuals.empty()) +
        static_cast<std::size_t>(logical_plan.bound_select().limit() != nullptr) +
        static_cast<std::size_t>(ordered);
    impl->nodes.reserve(node_count);

    impl->root_core_access.emplace(
        PublishCoreAccessPlan(access, options.publish_access_candidates));
    auto* index =
        std::get_if<IndexCandidatePlan>(&access.access_candidates[access.selected_access].payload);
    if (index != nullptr) {
      index->node.direction = access.direction;
#ifndef NDEBUG
      const bool preserve_range =
          options.publish_access_candidates && index->node.range.has_value();
      OptionalBox<PhysicalIndexRange> saved_range;
      if (preserve_range) {
        saved_range = index->node.range;
      }
      impl->nodes.push_back(PhysicalNode{
          .payload =
              index->node.TakePhysicalNode(pool != nullptr ? &pool->index_equalities : nullptr),
      });
      const auto& moved_scan = std::get<PhysicalIndexScanNode>(impl->nodes.back().payload);
      access.published_equalities = moved_scan.equalities;
      access.published_covering_expressions = moved_scan.covering_expressions;
      if (preserve_range) {
        index->node.range = std::move(saved_range);
      }
#else
      impl->nodes.push_back(PhysicalNode{
          .payload =
              index->node.TakePhysicalNode(pool != nullptr ? &pool->index_equalities : nullptr),
      });
#endif
    } else {
      impl->nodes.push_back(PhysicalNode{.payload = BuildNonjoinedAccessLeaf(access)});
    }

    PhysicalNodeId input{0};
    if (!predicates.guards.empty()) {
      impl->nodes.push_back(PhysicalNode{
          .payload =
              PhysicalGuardNode{
                  .input = input,
                  .predicates = std::move(predicates.guards),
              },
      });
      input = PhysicalNodeId{static_cast<std::uint32_t>(impl->nodes.size() - 1U)};
    }
    if (!residuals.empty()) {
      impl->nodes.push_back(PhysicalNode{
          .payload =
              PhysicalFilterNode{
                  .input = input,
                  .predicates = std::move(residuals),
                  .guards = {},
              },
      });
      input = PhysicalNodeId{static_cast<std::uint32_t>(impl->nodes.size() - 1U)};
    }
    if (ordered) {
      const LogicalOrderNode* logical_order = LogicalOrderOf(logical_plan);
      if (logical_order == nullptr) {
        return std::unexpected{
            RecordInvariantFailure(error_slot, "ordered logical plan has no order node")};
      }
      auto physical_order = BuildPhysicalSortNode(
          error_slot, *logical_order, input, logical_plan.bound_select(), access.ordered_prefix);
      if (!physical_order.has_value()) {
        return std::unexpected(physical_order.error());
      }
      impl->nodes.push_back(PhysicalNode{.payload = std::move(*physical_order)});
      input = PhysicalNodeId{static_cast<std::uint32_t>(impl->nodes.size() - 1U)};
    }
    if (const BoundLimit* limit = logical_plan.bound_select().limit(); limit != nullptr) {
      impl->nodes.push_back(PhysicalNode{
          .payload =
              PhysicalLimitNode{
                  .input = input,
                  .limit = limit->limit,
                  .offset = limit->offset,
              },
      });
      input = PhysicalNodeId{static_cast<std::uint32_t>(impl->nodes.size() - 1U)};
    }
    if (ordered) {
      impl->nodes.push_back(PhysicalNode{
          .payload =
              PhysicalOutputNode{
                  .input = input,
                  .logical_output = logical_plan.root(),
              },
      });
    } else {
      impl->nodes.push_back(PhysicalNode{
          .payload =
              PhysicalProjectionNode{
                  .input = input,
                  .logical_projection = logical_plan.root(),
              },
      });
    }
    impl->root = PhysicalNodeId{static_cast<std::uint32_t>(impl->nodes.size() - 1U)};
#ifndef NDEBUG
    if (options.publish_access_candidates) {
      const PhysicalCoreAccessPlan& root_access = AssumePresent(impl->root_core_access);
      const std::span<const AccessPathCandidate> candidates{root_access.candidates};
      const std::span<const PhysicalCoreAccessPlan> core_accesses = CoreAccessPlans(*impl);
      if (OptimizerExpected<void> validated =
              ValidatePhysicalPlan(error_slot, logical_plan, impl->nodes, impl->root, candidates,
                                   root_access.selected_candidate, core_accesses, &access);
          !validated.has_value()) {
        return std::unexpected{validated.error()};
      }
    }
#endif
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::PlannerWork,
                                 1U + access.access_candidates.size());
    if (recycled_loops != nullptr &&
        access.access_candidates.capacity() > recycled_loops->capacity()) {
      *recycled_loops = std::move(access.access_candidates);
      recycled_loops->clear_and_trim(32U);
    }
    return {};
  }

  [[nodiscard]] static OptimizerExpected<void> BuildAdvanced(
      OptimizerErrorSlot& error_slot, const LogicalQueryView& logical_plan, PhysicalQueryPlan* impl,
      OptimizerOptions options, LogEst outer_loops, std::span<std::optional<LogEst>> invocations,
      ReadAccessCandidateList* recycled_loops = nullptr, PhysicalPlanPool* pool = nullptr) {
    const auto cores = logical_plan.bound_select().query_cores();
    auto native = NativeCompoundPlan::Build(error_slot, logical_plan);
    if (!native.has_value()) {
      return std::unexpected(native.error());
    }
    impl->nodes.reserve(logical_plan.nodes().size());
    constexpr std::size_t kInlineMapped = 32U;
    std::array<std::uint32_t, kInlineMapped> inline_mapped{};
    std::vector<std::uint32_t> overflow_mapped;
    const std::size_t logical_node_count = logical_plan.nodes().size();
    std::span<std::uint32_t> mapped_raw;
    if (logical_node_count <= kInlineMapped) {
      mapped_raw = std::span{inline_mapped}.first(logical_node_count);
    } else {
      overflow_mapped.resize(logical_node_count, 0U);
      mapped_raw = overflow_mapped;
    }
    struct MappedNodes {
      std::span<std::uint32_t> raw;
      [[nodiscard]] PhysicalNodeId operator[](std::size_t idx) const noexcept {
        return PhysicalNodeId{raw[idx]};
      }
    };
    const MappedNodes mapped{mapped_raw};
    const std::size_t core_count = cores.size();
    std::variant<std::monostate, std::optional<AggregateCorePlan>,
                 std::optional<NonjoinedCoreAccessAnalysis>,
                 std::optional<JoinedCoreAccessAnalysis>>
        single_core_slot;
    std::vector<std::optional<AggregateCorePlan>> multi_agg;
    std::vector<std::optional<NonjoinedCoreAccessAnalysis>> multi_nonjoined;
    std::vector<std::optional<JoinedCoreAccessAnalysis>> multi_joined;
    std::span<std::optional<AggregateCorePlan>> aggregate_plans;
    std::span<std::optional<NonjoinedCoreAccessAnalysis>> nonjoined_plans;
    std::span<std::optional<JoinedCoreAccessAnalysis>> joined_plans;
    const auto* single_select =
        core_count == 1U ? std::get_if<BoundSelectCore>(&cores[0]) : nullptr;
    if (core_count == 1U && single_select != nullptr &&
        !(single_select->aggregate.has_value() && single_select->table_sources.size() > 1U)) {
      if (single_select->aggregate.has_value()) {
        aggregate_plans =
            std::span{&single_core_slot.emplace<std::optional<AggregateCorePlan>>(), 1U};
      } else if (single_select->table_sources.size() > 1U) {
        joined_plans =
            std::span{&single_core_slot.emplace<std::optional<JoinedCoreAccessAnalysis>>(), 1U};
      } else {
        nonjoined_plans =
            std::span{&single_core_slot.emplace<std::optional<NonjoinedCoreAccessAnalysis>>(), 1U};
      }
    } else if (core_count == 1U && single_select == nullptr) {
      // Single VALUES core needs no access analysis slot.
    } else {
      multi_agg.resize(core_count);
      aggregate_plans = multi_agg;
      multi_nonjoined.resize(core_count);
      nonjoined_plans = multi_nonjoined;
      if (std::ranges::any_of(cores, [](const auto& core) {
            const auto* select = std::get_if<BoundSelectCore>(&core);
            return select != nullptr && select->table_sources.size() > 1U;
          })) {
        multi_joined.resize(core_count);
        joined_plans = multi_joined;
      }
    }
    const auto has_agg = [&](std::size_t idx) noexcept {
      return idx < aggregate_plans.size() && aggregate_plans[idx].has_value();
    };
    const auto has_nonjoined = [&](std::size_t idx) noexcept {
      return idx < nonjoined_plans.size() && nonjoined_plans[idx].has_value();
    };
    const auto has_joined = [&](std::size_t idx) noexcept {
      return idx < joined_plans.size() && joined_plans[idx].has_value();
    };
    for (std::size_t core = 0; core < core_count; ++core) {
      const auto* select =
          std::get_if<BoundSelectCore>(&logical_plan.bound_select().query_cores()[core]);
      std::optional<CoreOrderRequest> order;
      if (native->has_value()) {
        const PhysicalCoreOrderPlan& requested = (**native).core_orders[core];
        order = CoreOrderRequest{
            .terms = requested.terms,
            .syntax_limit = requested.syntax_limit.has_value() ? &*requested.syntax_limit : nullptr,
            .block_producer = select != nullptr && !select->aggregate.has_value() &&
                              select->quantifier != SelectQuantifier::Distinct,
        };
      }
      if (select != nullptr && select->aggregate.has_value()) {
        if (auto aggregate = BuildAggregateCorePlanInto(error_slot, aggregate_plans[core].emplace(),
                                                        logical_plan.bound_select(), core, options,
                                                        outer_loops, order, recycled_loops);
            !aggregate.has_value()) {
          return std::unexpected(aggregate.error());
        }
      } else if (select != nullptr && select->table_sources.size() <= 1U) {
        if (auto access = AnalyzeNonjoinedCoreAccessInto(
                error_slot, nonjoined_plans[core].emplace(), logical_plan.bound_select(), core,
                options, outer_loops, order, recycled_loops);
            !access.has_value()) {
          return std::unexpected(access.error());
        }
      }
      if (select != nullptr && select->table_sources.size() > 1U) {
        if (auto joined = AnalyzeJoinedCoreAccessInto(error_slot, joined_plans[core].emplace(),
                                                      logical_plan.bound_select(), core, options,
                                                      outer_loops, order, recycled_loops);
            !joined.has_value()) {
          return std::unexpected(joined.error());
        }
      }
      LogEst output = 0;
      if (has_joined(core)) {
        output = AssumePresent(joined_plans[core]).plan.output_log_est;
      } else if (has_agg(core)) {
        output = AssumePresent(aggregate_plans[core]).output_log_est;
      } else if (has_nonjoined(core)) {
        output = AssumePresent(nonjoined_plans[core]).output_log_est;
      }
      if (auto recorded = RecordCoreLoops(
              error_slot, logical_plan.bound_select(), core,
              has_agg(core) ? std::optional{AssumePresent(aggregate_plans[core]).strategy}
                            : std::nullopt,
              outer_loops, output, invocations);
          !recorded.has_value()) {
        return recorded;
      }
    }

    if (native->has_value()) {
      if (auto qualified =
              QualifyNativeCoreOrders(error_slot, **native, logical_plan.bound_select(),
                                      aggregate_plans, nonjoined_plans, joined_plans);
          !qualified.has_value()) {
        return qualified;
      }
      impl->core_orders = std::move((**native).core_orders);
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
        UsesOrderedUnionAllRuntimeLimit(logical_plan.bound_select(),
                                        advanced_order->set_then_order);

    const std::uint32_t ordered_prefix =
        InputOrderedPrefix(logical_plan.bound_select(), aggregate_plans, joined_plans);
    std::size_t compound_index = 0;
    const auto logical_nodes = logical_plan.nodes();
    const auto push_node = [&](PhysicalNodePayload payload) -> OptimizerExpected<void> {
      impl->nodes.push_back(PhysicalNode{.payload = std::move(payload)});
      return {};
    };
    for (std::size_t logical_index = 0; logical_index < logical_nodes.size(); ++logical_index) {
      const LogicalNode& logical = logical_nodes[logical_index];
      auto emitted = std::visit(
          [&](const auto& node) -> OptimizerExpected<void> {
            using Node = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<Node, LogicalSingleRowNode>) {
              if (has_nonjoined(node.core_index)) {
                return push_node(
                    BuildNonjoinedAccessLeaf(AssumePresent(nonjoined_plans[node.core_index])));
              }
              return push_node(PhysicalSingleRowNode{.core_index = node.core_index});
            } else if constexpr (std::is_same_v<Node, LogicalScanNode>) {
              if (has_agg(node.core_index) && !aggregate_plans[node.core_index]->joined) {
#ifdef NDEBUG
                AggregateCorePlan& aggregate = AssumePresent(aggregate_plans[node.core_index]);
                if (aggregate.selected_access.has_value()) {
                  ReadAccessCandidate& selected =
                      aggregate.access_candidates[*aggregate.selected_access];
#else
                const AggregateCorePlan& aggregate =
                    AssumePresent(aggregate_plans[node.core_index]);
                if (aggregate.selected_access.has_value()) {
                  const ReadAccessCandidate& selected =
                      aggregate.access_candidates[*aggregate.selected_access];
#endif
                  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&selected.payload);
                      rowid != nullptr) {
                    return push_node(PhysicalRowIdLookupNode{
                        .core_index = node.core_index,
                        .source = aggregate.source.id,
                        .source_kind = aggregate.source.source_kind,
                        .table = aggregate.source.table,
                        .root_page = aggregate.source.root_page,
                        .key = rowid->key,
                        .constraint =
                            PhysicalAccessPredicate{
                                .predicate = rowid->constraint.predicate,
                                .conjunct_position = rowid->constraint.conjunct_position,
                                .origin = rowid->constraint.origin,
                            },
                        .in_source = rowid->in_source,
                        .direction = aggregate.direction,
                    });
                  }
#ifdef NDEBUG
                  if (auto* range = std::get_if<RowIdRangeCandidatePlan>(&selected.payload);
                      range != nullptr) {
                    PhysicalRowIdRangeNode scan = std::move(range->node);
                    scan.core_index = node.core_index;
                    scan.direction = aggregate.direction;
                    return push_node(std::move(scan));
                  }
                  if (auto* index = std::get_if<IndexCandidatePlan>(&selected.payload);
                      index != nullptr) {
                    PhysicalIndexScanNode scan = index->node.TakePhysicalNode(
                        pool != nullptr ? &pool->index_equalities : nullptr);
                    scan.core_index = node.core_index;
                    scan.direction = aggregate.direction;
                    return push_node(std::move(scan));
                  }
#else
                  if (const auto* range = std::get_if<RowIdRangeCandidatePlan>(&selected.payload);
                      range != nullptr) {
                    PhysicalRowIdRangeNode scan = range->node;
                    scan.core_index = node.core_index;
                    scan.direction = aggregate.direction;
                    return push_node(std::move(scan));
                  }
                  if (const auto* index = std::get_if<IndexCandidatePlan>(&selected.payload);
                      index != nullptr) {
                    PhysicalIndexScanNode scan = index->node.ToPhysicalNode();
                    scan.core_index = node.core_index;
                    scan.direction = aggregate.direction;
                    return push_node(std::move(scan));
                  }
#endif
                }
                OptionalBox<PhysicalVirtualTablePlan> vtab_plan;
                if (aggregate.selected_access.has_value()) {
                  vtab_plan = aggregate.access_candidates[*aggregate.selected_access].virtual_table;
                }
                return push_node(PhysicalTableScanNode{
                    .core_index = node.core_index,
                    .source = aggregate.source.id,
                    .source_kind = aggregate.source.source_kind,
                    .table = aggregate.source.table,
                    .subquery = aggregate.source.subquery,
                    .root_page = aggregate.source.root_page,
                    .direction = aggregate.direction,
                    .virtual_table = std::move(vtab_plan),
                });
              }
              if (has_nonjoined(node.core_index)) {
                return push_node(
                    BuildNonjoinedAccessLeaf(AssumePresent(nonjoined_plans[node.core_index])));
              }
              if (!has_joined(node.core_index)) {
                return std::unexpected(
                    RecordInvariantFailure(error_slot, "joined scan has no core access analysis"));
              }
#ifdef NDEBUG
              auto selected = TakeJoinedAccessLeaf(error_slot, *joined_plans[node.core_index],
                                                   logical_plan.bound_select(), node.source, pool);
#else
              auto selected = BuildJoinedAccessLeaf(error_slot, *joined_plans[node.core_index],
                                                    logical_plan.bound_select(), node.source);
#endif
              if (!selected.has_value()) {
                return std::unexpected(selected.error());
              }
              return push_node(std::move(*selected));
            } else if constexpr (std::is_same_v<Node, LogicalJoinNode>) {
              const auto* right =
                  std::get_if<LogicalScanNode>(&logical_nodes[node.right.value()].payload);
              if (right == nullptr || joined_plans.empty() ||
                  !joined_plans[node.core_index].has_value()) {
                return std::unexpected(
                    RecordInvariantFailure(error_slot, "join has no selected source analysis"));
              }
              std::vector<PhysicalJoinPredicatePlacement> join_predicates =
                  PublishJoinedPredicates(*joined_plans[node.core_index], right->source, pool);
              const auto& core = std::get<BoundSelectCore>(cores[node.core_index]);
              const auto position = SourcePosition(core.table_sources, right->source);
              if (!position.has_value()) {
                return std::unexpected(
                    RecordInvariantFailure(error_slot, "join has no declared right source"));
              }
              return push_node(PhysicalNestedLoopJoinNode{
                  .left = mapped[node.left.value()],
                  .right = mapped[node.right.value()],
                  .core_index = node.core_index,
                  .join = joined_plans[node.core_index]->plan.effective_joins[*position],
                  .on = node.on,
                  .predicates = std::move(join_predicates),
              });
            } else if constexpr (std::is_same_v<Node, LogicalFilterNode>) {
              const LogicalNodePayload& source = logical_nodes[node.input.value()].payload;
              if (const auto* join = std::get_if<LogicalJoinNode>(&source); join != nullptr) {
                auto published = PublishJoinedFilter(error_slot, *joined_plans[join->core_index],
                                                     logical_plan.bound_select(),
                                                     mapped[node.input.value()], pool);
                if (!published.has_value()) {
                  return std::unexpected(published.error());
                }
                return push_node(std::move(*published));
              }
              std::optional<std::size_t> core_index;
              if (const auto* scan = std::get_if<LogicalScanNode>(&source); scan != nullptr) {
                core_index = scan->core_index;
              } else if (const auto* single = std::get_if<LogicalSingleRowNode>(&source);
                         single != nullptr) {
                core_index = single->core_index;
              }
              if (core_index.has_value() && has_agg(*core_index) &&
                  !aggregate_plans[*core_index]->joined) {
                const AggregateCorePlan& aggregate = AssumePresent(aggregate_plans[*core_index]);
                return push_node(PhysicalFilterNode{
                    .input = mapped[node.input.value()],
                    .predicates = aggregate.residuals,
                    .guards = aggregate.predicates.guards,
                });
              }
              if (core_index.has_value() && has_nonjoined(*core_index)) {
                const NonjoinedCoreAccessAnalysis& access =
                    AssumePresent(nonjoined_plans[*core_index]);
                return push_node(PhysicalFilterNode{
                    .input = mapped[node.input.value()],
                    .predicates = access.residuals,
                    .guards = access.predicates.guards,
                });
              }
              std::terminate();
            } else if constexpr (std::is_same_v<Node, LogicalLimitNode>) {
              return push_node(PhysicalLimitNode{
                  .input = mapped[node.input.value()],
                  .limit = node.limit,
                  .offset = node.offset,
              });
            } else if constexpr (std::is_same_v<Node, LogicalProjectionNode>) {
              return push_node(PhysicalProjectionNode{
                  .input = mapped[node.input.value()],
                  .logical_projection = LogicalNodeId{static_cast<std::uint32_t>(logical_index)},
                  .core_index = node.core_index,
              });
            } else if constexpr (std::is_same_v<Node, LogicalOrderNode>) {
              auto selected = BuildPhysicalSortNode(error_slot, node, mapped[node.input.value()],
                                                    logical_plan.bound_select(), ordered_prefix);
              if (!selected.has_value()) {
                return std::unexpected(selected.error());
              }
              return push_node(std::move(*selected));
            } else if constexpr (std::is_same_v<Node, LogicalOutputNode>) {
              return push_node(PhysicalOutputNode{
                  .input = mapped[node.input.value()],
                  .logical_output = LogicalNodeId{static_cast<std::uint32_t>(logical_index)},
              });
            } else if constexpr (std::is_same_v<Node, LogicalValuesNode>) {
              return push_node(PhysicalValuesNode{.core_index = node.core_index});
            } else if constexpr (std::is_same_v<Node, LogicalDistinctNode>) {
              return push_node(PhysicalDistinctNode{
                  .input = mapped[node.input.value()],
                  .core_index = node.core_index,
                  .collations = node.collations,
                  .strategy = SelectDistinctStrategy(logical_plan.bound_select(), node,
                                                     aggregate_plans, nonjoined_plans),
              });
            } else if constexpr (std::is_same_v<Node, LogicalCompoundNode>) {
              const std::size_t current_compound = compound_index++;
              if (native->has_value()) {
                return push_node(std::move((**native).compounds[current_compound]));
              }
              const PhysicalCompoundStrategy strategy =
                  node.operation == CompoundOperator::UnionAll
                      ? PhysicalCompoundStrategy::Concatenate
                      : (UsesEphemeralSetCompound(logical_plan.bound_select())
                             ? PhysicalCompoundStrategy::EphemeralSet
                             : PhysicalCompoundStrategy::UnionLimitOne);
              return push_node(PhysicalCompoundNode{
                  .left = mapped[node.left.value()],
                  .right = mapped[node.right.value()],
                  .operation = node.operation,
                  .collations = node.collations,
                  .strategy = strategy,
              });
            } else if constexpr (std::is_same_v<Node, LogicalAdvancedOrderNode>) {
              if (!native->has_value()) {
                impl->core_orders.reserve(node.core_layouts.size());
                for (std::size_t core = 0; core < node.core_layouts.size(); ++core) {
                  const auto& layout = node.core_layouts[core];
                  auto selected = BuildPhysicalOrderLayout(
                      error_slot, logical_plan.bound_select(), layout, ordered_prefix,
                      logical_plan.bound_select().order_by(), core == 0U ? pool : nullptr);
                  if (!selected.has_value()) {
                    return std::unexpected(selected.error());
                  }
                  const bool bounded =
                      ordered_union_all_runtime_limit ||
                      layout.schedule == OrderEvaluationSchedule::KeysThenAdmissionThenPayload ||
                      (ordered_union_limit_one_core.has_value() &&
                       core >= *ordered_union_limit_one_core);
                  const BoundLimit* const limit = logical_plan.bound_select().limit();
                  std::vector<BoundOrderingTerm> core_terms =
                      pool != nullptr ? pool->TakeOrderTerms() : std::vector<BoundOrderingTerm>{};
                  const auto ob = logical_plan.bound_select().order_by();
                  core_terms.assign(ob.begin(), ob.end());
                  impl->core_orders.push_back(PhysicalCoreOrderPlan{
                      .layout = std::move(*selected),
                      .terms = std::move(core_terms),
                      .syntax_limit = limit == nullptr ? std::nullopt : std::optional{*limit},
                      .strategy = bounded ? PhysicalSortStrategy::RuntimeLimit
                                          : PhysicalSortStrategy::External,
                      .ordered_prefix = ordered_prefix,
                  });
                }
              }
              std::vector<BoundOrderingTerm> adv_terms =
                  pool != nullptr ? pool->TakeOrderTerms() : std::vector<BoundOrderingTerm>{};
              adv_terms.assign(node.terms.begin(), node.terms.end());
              return push_node(PhysicalAdvancedOrderNode{
                  .input = mapped[node.input.value()],
                  .terms = std::move(adv_terms),
                  .set_then_order = node.set_then_order,
                  .final_strategy =
                      node.set_then_order && logical_plan.bound_select().limit() != nullptr
                          ? PhysicalSortStrategy::RuntimeLimit
                          : PhysicalSortStrategy::External,
                  .ordered_prefix = ordered_prefix,
              });
            } else if constexpr (std::is_same_v<Node, LogicalAggregateNode>) {
              const AggregateCorePlan& aggregate = AssumePresent(aggregate_plans[node.core_index]);
              return push_node(PhysicalAggregateNode{
                  .input = mapped[node.input.value()],
                  .core_index = node.core_index,
                  .strategy = aggregate.strategy,
                  .min_max = aggregate.min_max,
                  .grouping_order = aggregate.grouping_order,
                  .at_most_one_row = aggregate.at_most_one_row,
              });
            } else if constexpr (std::is_same_v<Node, LogicalHavingNode>) {
              return push_node(PhysicalHavingNode{
                  .input = mapped[node.input.value()],
                  .core_index = node.core_index,
                  .predicate = node.predicate,
              });
            } else {
              return push_node(PhysicalEmptyNode{});
            }
          },
          logical.payload);
      if (!emitted.has_value()) {
        return std::unexpected(emitted.error());
      }
      mapped_raw[logical_index] = static_cast<std::uint32_t>(impl->nodes.size() - 1U);
    }

    impl->root = mapped[logical_plan.root().value()];
    std::optional<PhysicalCoreAccessPlan> single_access;
    std::vector<PhysicalCoreAccessPlan> multiple_accesses;
    const auto append_access = [&](PhysicalCoreAccessPlan access) {
      if (!single_access.has_value() && multiple_accesses.empty()) {
        single_access.emplace(std::move(access));
        return;
      }
      if (multiple_accesses.empty()) {
        multiple_accesses.reserve(core_count);
        multiple_accesses.push_back(std::move(*single_access));
        single_access.reset();
      }
      multiple_accesses.push_back(std::move(access));
    };
    for (std::size_t core = 0; core < core_count; ++core) {
      if (has_nonjoined(core)) {
        append_access(PublishCoreAccessPlan(AssumePresent(nonjoined_plans[core]),
                                            options.publish_access_candidates));
      } else if (has_agg(core) && !AssumePresent(aggregate_plans[core]).joined) {
        const AggregateCorePlan& aggregate = AssumePresent(aggregate_plans[core]);
        PhysicalCoreAccessPlan published{
            .core_index = core,
            .candidates = {},
            .selected_candidate = aggregate.selected_access.value_or(0U),
            .search_limited = aggregate.search_limited,
        };
        if (options.publish_access_candidates) {
          published.candidates.reserve(aggregate.access_candidates.size());
          for (const ReadAccessCandidate& candidate : aggregate.access_candidates) {
            published.candidates.push_back(candidate.published);
          }
        }
        append_access(std::move(published));
      } else if (has_joined(core)) {
        append_access(PublishJoinedCoreAccessPlan(AssumePresent(joined_plans[core]),
                                                  logical_plan.bound_select(),
                                                  core == 0U ? pool : nullptr));
      }
    }
    if (multiple_accesses.empty()) {
      impl->root_core_access = std::move(single_access);
    } else {
      impl->core_accesses = std::move(multiple_accesses);
    }
#ifndef NDEBUG
    if (options.publish_access_candidates) {
      const std::span<const PhysicalCoreAccessPlan> core_accesses = CoreAccessPlans(*impl);
      std::span<const AccessPathCandidate> candidates;
      std::size_t selected_candidate = 0;
      if (!core_accesses.empty() && core_accesses.front().core_index == 0U) {
        candidates = core_accesses.front().candidates;
        selected_candidate = core_accesses.front().selected_candidate;
      }
      OptimizerExpected<void> validated =
          ValidatePhysicalPlan(error_slot, logical_plan, impl->nodes, impl->root, candidates,
                               selected_candidate, core_accesses, nullptr, aggregate_plans,
                               nonjoined_plans, joined_plans, impl->core_orders);
      if (!validated.has_value()) {
        return std::unexpected{validated.error()};
      }
    }
#endif
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::PlannerWork, impl->nodes.size());
    if (recycled_loops != nullptr) {
      const auto keep_best = [&](ReadAccessCandidateList& candidate_loops) noexcept {
        if (candidate_loops.capacity() > recycled_loops->capacity()) {
          *recycled_loops = std::move(candidate_loops);
          recycled_loops->clear_and_trim(32U);
        }
      };
      for (auto& jp : joined_plans) {
        if (jp.has_value()) {
          keep_best(jp->plan.loops);
        }
      }
      for (auto& ap : aggregate_plans) {
        if (ap.has_value()) {
          keep_best(ap->access_candidates);
        }
      }
      for (auto& np : nonjoined_plans) {
        if (np.has_value()) {
          keep_best(np->access_candidates);
        }
      }
    }
    return {};
  }
};

class PhysicalStatementPlanBuilder final {
 public:
  [[nodiscard]] static OptimizeLogicalStatementPlanResult Build(LogicalStatementPlan logical_plan,
                                                                OptimizerOptions options) {
    if (!LogicalStatementIsValid(logical_plan)) {
      return std::unexpected{
          OptimizerFailure(OptimizerErrorCode::InvalidInput, "logical statement plan is invalid")};
    }
    if (std::holds_alternative<LogicalPlan>(logical_plan)) {
      OptimizeLogicalPlanResult select =
          OptimizeLogicalPlan(std::get<LogicalPlan>(std::move(logical_plan)), options);
      if (!select.has_value()) {
        return std::unexpected{std::move(select.error())};
      }
      return PhysicalStatementPlan{std::in_place_type<PhysicalPlan>, std::move(*select)};
    }
    if (std::holds_alternative<LogicalMutationPlan>(logical_plan)) {
      return BuildMutation(std::get<LogicalMutationPlan>(std::move(logical_plan)), options);
    }
    if (std::holds_alternative<LogicalCreateTableAsSelectPlan>(logical_plan)) {
      auto ctas = std::get<LogicalCreateTableAsSelectPlan>(std::move(logical_plan));
      std::optional<PhysicalPlan> query_plan;
      if (ctas.query_plan.has_value()) {
        OptimizeLogicalPlanResult optimized =
            OptimizeLogicalPlan(std::move(*ctas.query_plan), options);
        if (!optimized.has_value()) {
          return std::unexpected{std::move(optimized.error())};
        }
        query_plan.emplace(std::move(*optimized));
      }
      return PhysicalStatementPlan{
          std::in_place_type<PhysicalCreateTableAsSelectPlan>,
          PhysicalCreateTableAsSelectPlan{
              .catalog = std::move(ctas.catalog),
              .required_catalog_version = ctas.required_catalog_version,
              .database_index = ctas.database_index,
              .schema_name = std::move(ctas.schema_name),
              .table_name = std::move(ctas.table_name),
              .canonical_sql = std::move(ctas.canonical_sql),
              .columns = std::move(ctas.columns),
              .parameter_names = std::move(ctas.parameter_names),
              .query_plan = std::move(query_plan),
              .no_op = ctas.no_op,
          },
      };
    }
    if (std::holds_alternative<BoundCreateVirtualTable>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundCreateVirtualTable>,
          std::get<BoundCreateVirtualTable>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundDropObject>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundDropObject>,
          std::get<BoundDropObject>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundReindex>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundReindex>,
          std::get<BoundReindex>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundPragma>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundPragma>,
          std::get<BoundPragma>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundAlterTable>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundAlterTable>,
          std::get<BoundAlterTable>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundBeginTransaction>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundBeginTransaction>,
          std::get<BoundBeginTransaction>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundCommitTransaction>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundCommitTransaction>,
          std::get<BoundCommitTransaction>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundRollbackTransaction>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundRollbackTransaction>,
          std::get<BoundRollbackTransaction>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundSavepoint>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundSavepoint>,
          std::get<BoundSavepoint>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundReleaseSavepoint>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundReleaseSavepoint>,
          std::get<BoundReleaseSavepoint>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundRollbackToSavepoint>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundRollbackToSavepoint>,
          std::get<BoundRollbackToSavepoint>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundAttachDatabase>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundAttachDatabase>,
          std::get<BoundAttachDatabase>(std::move(logical_plan)),
      };
    }
    if (std::holds_alternative<BoundDetachDatabase>(logical_plan)) {
      return PhysicalStatementPlan{
          std::in_place_type<BoundDetachDatabase>,
          std::get<BoundDetachDatabase>(std::move(logical_plan)),
      };
    }
    return PhysicalStatementPlan{
        std::in_place_type<BoundVacuum>,
        std::get<BoundVacuum>(std::move(logical_plan)),
    };
  }

 private:
  [[nodiscard]] static bool LogicalStatementIsValid(const LogicalStatementPlan& plan) {
    if (plan.valueless_by_exception()) {
      return false;
    }
    return std::visit(
        [](const auto& value) noexcept {
          if constexpr (requires { value.valid(); }) {
            return value.valid();
          } else {
            return true;
          }
        },
        plan);
  }

  template <typename Bound>
  [[nodiscard]] static PhysicalMutationAccess ChooseAccess(
      const Bound& bound, const BoundMutationTarget& target,
      std::optional<BoundExpressionId> predicate) {
    const CatalogTable& table = bound.catalog()->table(target.table);
    const SourceInfo source{
        .single_row = false,
        .source_kind = BoundSourceKind::CatalogTable,
        .table = target.table,
        .root_page = target.root_page,
        .estimated_rows = table.statistics.estimated_rows.value_or(kDefaultEstimatedRows),
        .estimated_row_size =
            table.statistics.average_row_size.value_or(DerivedTableRowSize(table)),
        .rowid_eligible = true,
    };
    PredicateAnalysis analysis = AnalyzePredicate(bound, source, predicate);
    const MutationAccessKind kind =
        analysis.rowid_key.has_value()
            ? MutationAccessKind::RowIdLookup
            : ((analysis.rowid_lower.has_value() || analysis.rowid_upper.has_value())
                   ? MutationAccessKind::RowIdRange
                   : MutationAccessKind::TableScan);
    PhysicalMutationAccess access{
        .kind = kind,
        .root_page = target.root_page,
        .key = analysis.rowid_key,
        .lower_bound = std::move(analysis.rowid_lower),
        .upper_bound = std::move(analysis.rowid_upper),
        .guards = std::move(analysis.guards),
        .residuals = std::move(analysis.residuals),
    };
    return access;
  }

  [[nodiscard]] static OptimizeLogicalStatementPlanResult BuildMutation(
      LogicalMutationPlan logical_plan, OptimizerOptions options) {
    const BoundStatement& statement = logical_plan.bound_statement();
    PhysicalMutationPayload payload;
    if (std::holds_alternative<BoundInsert>(statement)) {
      payload = PhysicalInsertMutation{
          .atomicity = MutationAtomicity::StatementScope,
      };
    } else if (const auto* update = std::get_if<BoundUpdate>(&statement); update != nullptr) {
      if (update->target().indexed_by.has_value()) {
        const auto& idx = update->catalog()->index(*update->target().indexed_by);
        if (idx.partial_predicate.has_value()) {
          const PartialIndexImplicationContext ctx{
              .expressions = update->expressions(),
              .source_columns = update->source_columns(),
              .collations = update->collations(),
              .scalar_functions = update->functions(),
              .catalog = update->catalog(),
              .source_id = update->target().check_source_id.value_or(BoundSourceId{0}),
              .table_id = update->target().table,
          };
          if (!PartialIndexImpliedByExpression(ctx, update->where_expression(), idx)) {
            return std::unexpected(OptimizerFailure(OptimizerErrorCode::InvalidInput,
                                                    "cannot use index: " + idx.name));
          }
        }
      }
      PhysicalMutationAccess access =
          ChooseAccess(*update, update->target(), update->where_expression());
      const bool scan = access.kind == MutationAccessKind::TableScan ||
                        access.kind == MutationAccessKind::RowIdRange;
      const bool has_replace =
          update->conflict_action() == ConflictAction::Replace ||
          (update->changes_rowid() &&
           update->target().rowid_primary_key_conflict == ConflictAction::Replace) ||
          std::ranges::any_of(update->target().indexes, [](const BoundIndexMaintenance& index) {
            return index.unique && index.conflict_action == ConflictAction::Replace;
          });
      payload = PhysicalUpdateMutation{
          .access = std::move(access),
          .atomicity = MutationAtomicity::StatementScope,
          .collect_original_rowids =
              scan &&
              (update->changes_rowid() || has_replace ||
               (update->where_expression().has_value() &&
                BoundExpressionContainsQuery(update->expressions(), *update->where_expression()))),
      };
    } else if (const auto* delete_statement = std::get_if<BoundDelete>(&statement);
               delete_statement != nullptr) {
      if (delete_statement->target().indexed_by.has_value()) {
        const auto& idx =
            delete_statement->catalog()->index(*delete_statement->target().indexed_by);
        if (idx.partial_predicate.has_value()) {
          const PartialIndexImplicationContext ctx{
              .expressions = delete_statement->expressions(),
              .source_columns = delete_statement->source_columns(),
              .collations = delete_statement->collations(),
              .scalar_functions = delete_statement->functions(),
              .catalog = delete_statement->catalog(),
              .source_id = delete_statement->target().check_source_id.value_or(BoundSourceId{0}),
              .table_id = delete_statement->target().table,
          };
          if (!PartialIndexImpliedByExpression(ctx, delete_statement->where_expression(), idx)) {
            return std::unexpected(OptimizerFailure(OptimizerErrorCode::InvalidInput,
                                                    "cannot use index: " + idx.name));
          }
        }
      }
      PhysicalMutationAccess access = ChooseAccess(*delete_statement, delete_statement->target(),
                                                   delete_statement->where_expression());
      const bool scan = access.kind == MutationAccessKind::TableScan ||
                        access.kind == MutationAccessKind::RowIdRange;
      payload = PhysicalDeleteMutation{
          .access = std::move(access),
          .atomicity = MutationAtomicity::StatementScope,
          .collect_original_rowids =
              scan && (delete_statement->where_expression().has_value() &&
                       BoundExpressionContainsQuery(delete_statement->expressions(),
                                                    *delete_statement->where_expression())),
      };
    } else if (const auto* create = std::get_if<BoundCreateTable>(&statement); create != nullptr) {
      payload = PhysicalCreateTableMutation{
          .no_op = create->no_op(),
          .atomicity = MutationAtomicity::StatementScope,
      };
    } else if (const auto* create_index = std::get_if<BoundCreateIndex>(&statement);
               create_index != nullptr) {
      payload = PhysicalCreateIndexMutation{
          .no_op = create_index->no_op(),
          .atomicity = MutationAtomicity::StatementScope,
      };
    } else if (const auto* ddl = std::get_if<BoundSchemaDdl>(&statement); ddl != nullptr) {
      payload = PhysicalSchemaDdlMutation{
          .no_op = ddl->no_op,
          .atomicity = MutationAtomicity::StatementScope,
      };
    } else {
      const auto& analyze = std::get<BoundAnalyze>(statement);
      payload = PhysicalAnalyzeMutation{
          .creates_stat1 = !analyze.stat1_root_page().has_value(),
          .atomicity = MutationAtomicity::StatementScope,
      };
    }

    auto impl = std::make_unique<PhysicalMutationPlan::Impl>(std::move(logical_plan),
                                                             std::move(payload), options);
    OptimizerErrorSlot error_slot{};
    if (const auto queries = BuildMutationQueries(error_slot, *impl); !queries.has_value()) {
      return std::unexpected(TakeRecordedOptimizerFailure(error_slot));
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::PlannerWork, 1U);
    return PhysicalStatementPlan{
        std::in_place_type<PhysicalMutationPlan>,
        PhysicalMutationPlan{std::move(impl)},
    };
  }

  [[nodiscard]] static OptimizerExpected<void> BuildMutationQueries(
      OptimizerErrorSlot& error_slot, PhysicalMutationPlan::Impl& impl) {
    const BoundSelect* owner = impl.logical_plan.query_owner();
    if (owner == nullptr || owner->query_count() <= 1U) {
      return {};
    }
    const BoundQueryView scope{*owner};
    std::vector<std::optional<LogEst>> invocations(owner->query_count());
    const auto record = [&](BoundExpressionId expression, LogEst loops) {
      return PhysicalPlanBuilder::RecordExpressionLoops(scope, expression, loops, invocations);
    };
    const auto active_loops = [&](const BoundMutationTarget& target,
                                  const PhysicalMutationAccess& access) {
      if (access.kind == MutationAccessKind::RowIdLookup) {
        return kShortcutOutput;
      }
      if (access.kind == MutationAccessKind::TableScan ||
          access.kind == MutationAccessKind::RowIdRange) {
        return ToLogEst(owner->catalog()
                            ->table(target.table)
                            .statistics.estimated_rows.value_or(kDefaultEstimatedRows));
      }
      return LogEst{0};
    };
    bool valid = true;
    const BoundStatement& statement = impl.logical_plan.bound_statement();
    if (const auto* insert = std::get_if<BoundInsert>(&statement); insert != nullptr) {
      if (insert->source_query().has_value()) {
        const std::size_t idx = insert->source_query()->value();
        if (idx >= invocations.size()) {
          valid = false;
        } else {
          invocations[idx] = 0;
        }
      }
      for (const BoundInsertValue& value : insert->values()) {
        if (value.effective) {
          valid &= record(value.expression, 0);
        }
      }
    } else if (const auto* update = std::get_if<BoundUpdate>(&statement); update != nullptr) {
      const auto& physical = std::get<PhysicalUpdateMutation>(impl.payload);
      const LogEst active = active_loops(update->target(), physical.access);
      if (update->where_expression().has_value()) {
        valid &= record(*update->where_expression(), active);
      }
      const LogEst assignment = !physical.collect_original_rowids &&
                                        (physical.access.kind == MutationAccessKind::TableScan ||
                                         physical.access.kind == MutationAccessKind::RowIdRange)
                                    ? active
                                    : 0;
      for (const BoundUpdateAssignment& value : update->assignments()) {
        if (value.effective) {
          valid &= record(value.expression, assignment);
        }
      }
    } else if (const auto* deletion = std::get_if<BoundDelete>(&statement); deletion != nullptr) {
      if (deletion->where_expression().has_value()) {
        valid &= record(*deletion->where_expression(),
                        active_loops(deletion->target(),
                                     std::get<PhysicalDeleteMutation>(impl.payload).access));
      }
    }
    if (!valid) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "mutation has invalid nested query dependencies"));
    }
    impl.nested_queries.resize(owner->query_count() - 1U);
    auto plan_order = PhysicalPlanBuilder::ComputeTopologicalQueryOrder(error_slot, *owner, 1U);
    if (!plan_order.has_value()) {
      return std::unexpected(plan_order.error());
    }
    const auto build_nested = [&](std::size_t query_index) -> OptimizerExpected<void> {
      const BoundQueryId id{static_cast<std::uint32_t>(query_index)};
      PhysicalQueryPlan& query = impl.nested_queries[query_index - 1U];
      query.query = id;
      if (owner->query(id).elided) {
        return {};
      }
      return PhysicalPlanBuilder::BuildQuery(
          error_slot, LogicalQueryView{*owner, impl.logical_plan.query_plan(id)}, &query,
          impl.options, invocations[id.value()].value_or(0), invocations);
    };
    if (plan_order->has_value()) {
      for (const std::size_t query_index : **plan_order) {
        if (auto built = build_nested(query_index); !built.has_value()) {
          return built;
        }
      }
    } else {
      for (std::size_t query_index = 1U; query_index < owner->query_count(); ++query_index) {
        if (auto built = build_nested(query_index); !built.has_value()) {
          return built;
        }
      }
    }
    return {};
  }
};

}  // namespace optimizer_detail

std::string_view PhysicalAccessKindName(PhysicalAccessKind kind) noexcept {
  switch (kind) {
    case PhysicalAccessKind::SingleRow:
      return "single_row";
    case PhysicalAccessKind::Empty:
      return "empty";
    case PhysicalAccessKind::TableScan:
      return "table_scan";
    case PhysicalAccessKind::RowIdLookup:
      return "rowid_lookup";
    case PhysicalAccessKind::RowIdRange:
      return "rowid_range";
    case PhysicalAccessKind::IndexScan:
      return "index_scan";
    case PhysicalAccessKind::AutomaticIndex:
      return "automatic_index";
  }
  return "unknown";
}

std::string_view MutationAccessKindName(MutationAccessKind kind) noexcept {
  switch (kind) {
    case MutationAccessKind::Empty:
      return "empty";
    case MutationAccessKind::TableScan:
      return "table_scan";
    case MutationAccessKind::RowIdLookup:
      return "rowid_lookup";
    case MutationAccessKind::RowIdRange:
      return "rowid_range";
  }
  return "unknown";
}

std::string_view MutationAtomicityName(MutationAtomicity atomicity) noexcept {
  switch (atomicity) {
    case MutationAtomicity::TransactionScope:
      return "transaction";
    case MutationAtomicity::StatementScope:
      return "statement";
  }
  return "unknown";
}

PhysicalNodeKind PhysicalNodeKindOf(const PhysicalNode& node) noexcept {
  return static_cast<PhysicalNodeKind>(node.payload.index());
}

std::string_view PhysicalNodeKindName(PhysicalNodeKind kind) noexcept {
  switch (kind) {
    case PhysicalNodeKind::SingleRow:
      return "single_row";
    case PhysicalNodeKind::Empty:
      return "empty";
    case PhysicalNodeKind::TableScan:
      return "table_scan";
    case PhysicalNodeKind::RowIdLookup:
      return "rowid_lookup";
    case PhysicalNodeKind::RowIdRange:
      return "rowid_range";
    case PhysicalNodeKind::IndexScan:
      return "index_scan";
    case PhysicalNodeKind::Guard:
      return "guard";
    case PhysicalNodeKind::Filter:
      return "filter";
    case PhysicalNodeKind::Limit:
      return "limit";
    case PhysicalNodeKind::Projection:
      return "projection";
    case PhysicalNodeKind::Sort:
      return "sort";
    case PhysicalNodeKind::Output:
      return "output";
    case PhysicalNodeKind::Values:
      return "values";
    case PhysicalNodeKind::Distinct:
      return "distinct";
    case PhysicalNodeKind::Compound:
      return "compound";
    case PhysicalNodeKind::AdvancedOrder:
      return "advanced_order";
    case PhysicalNodeKind::Aggregate:
      return "aggregate";
    case PhysicalNodeKind::Having:
      return "having";
    case PhysicalNodeKind::NestedLoopJoin:
      return "nested_loop_join";
    case PhysicalNodeKind::AutomaticIndex:
      return "automatic_index";
    case PhysicalNodeKind::Recursive:
      return "recursive";
    case PhysicalNodeKind::Window:
      return "window";
  }
  return "unknown";
}

std::string_view OptimizerErrorCodeName(OptimizerErrorCode code) noexcept {
  switch (code) {
    case OptimizerErrorCode::InvalidInput:
      return "invalid_input";
    case OptimizerErrorCode::UnsupportedFeature:
      return "unsupported_feature";
    case OptimizerErrorCode::InternalInvariant:
      return "internal_invariant";
  }
  return "unknown";
}

ErrorCode OptimizerError::base_error_code() const noexcept {
  switch (code) {
    case OptimizerErrorCode::InvalidInput:
      return ErrorCode::Misuse;
    case OptimizerErrorCode::UnsupportedFeature:
      return ErrorCode::Generic;
    case OptimizerErrorCode::InternalInvariant:
      return ErrorCode::Internal;
  }
  return ErrorCode::Internal;
}

PhysicalPlan::RecycledStorage::RecycledStorage() noexcept = default;

PhysicalPlan::RecycledStorage::RecycledStorage(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

PhysicalPlan::RecycledStorage::RecycledStorage(RecycledStorage&&) noexcept = default;

PhysicalPlan::RecycledStorage& PhysicalPlan::RecycledStorage::operator=(
    RecycledStorage&&) noexcept = default;

PhysicalPlan::RecycledStorage::~RecycledStorage() = default;

void PhysicalPlan::RecycledStorage::Reset() noexcept { impl_.reset(); }

PhysicalPlan::PhysicalPlan(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

PhysicalPlan::PhysicalPlan(PhysicalPlan&&) noexcept = default;

PhysicalPlan& PhysicalPlan::operator=(PhysicalPlan&&) noexcept = default;

PhysicalPlan::~PhysicalPlan() = default;

void PhysicalPlan::ReleaseForReuse(RecycledStorage& physical_storage,
                                   LogicalPlan::RecycledStorage& logical_storage,
                                   BoundSelect::RecycledStorage& bound_storage,
                                   SyntaxTree::RecycledStorage* syntax_storage) && noexcept {
  if (impl_ == nullptr) {
    return;
  }
  if (impl_->logical_plan.has_value()) {
    std::move(*impl_->logical_plan).ReleaseForReuse(logical_storage, bound_storage, syntax_storage);
  }
  impl_->ResetForPool();
  physical_storage.impl_ = std::move(impl_);
}

bool PhysicalPlan::valid() const noexcept {
  return impl_ != nullptr && impl_->logical_plan.has_value();
}

const LogicalPlan& PhysicalPlan::logical_plan() const noexcept {
  return optimizer_detail::AssumePresent(impl_->logical_plan);
}

OptimizerOptions PhysicalPlan::options() const noexcept { return impl_->options; }

std::span<const PhysicalNode> PhysicalPlan::nodes() const noexcept {
  return impl_ != nullptr ? std::span<const PhysicalNode>{impl_->root_query.nodes}
                          : std::span<const PhysicalNode>{};
}

const PhysicalNode& PhysicalPlan::node(PhysicalNodeId id) const noexcept {
  return impl_->root_query.nodes[id.value()];
}

PhysicalNodeId PhysicalPlan::root() const noexcept { return impl_->root_query.root; }

std::span<const AccessPathCandidate> PhysicalPlan::candidates() const noexcept {
  if (impl_ == nullptr) {
    return {};
  }
  const PhysicalQueryPlan& plan = impl_->root_query;
  const PhysicalCoreAccessPlan* root_access =
      !plan.core_accesses.empty()
          ? &plan.core_accesses.front()
          : (plan.root_core_access.has_value() ? &*plan.root_core_access : nullptr);
  return root_access != nullptr && root_access->core_index == 0U
             ? std::span<const AccessPathCandidate>{root_access->candidates}
             : std::span<const AccessPathCandidate>{};
}

std::optional<std::size_t> PhysicalPlan::selected_candidate_index() const noexcept {
  const auto candidates_view = candidates();
  const auto plans = core_access_plans();
  if (candidates_view.empty() || plans.empty() ||
      plans.front().selected_candidate >= candidates_view.size()) {
    return std::nullopt;
  }
  return plans.front().selected_candidate;
}

const AccessPathCandidate* PhysicalPlan::selected_candidate() const noexcept {
  const auto selected = selected_candidate_index();
  if (!selected.has_value()) {
    return nullptr;
  }
  return &candidates()[*selected];
}

std::span<const PhysicalCoreAccessPlan> PhysicalPlan::core_access_plans() const noexcept {
  return impl_ != nullptr ? CoreAccessPlans(impl_->root_query)
                          : std::span<const PhysicalCoreAccessPlan>{};
}

std::span<const PhysicalCoreOrderPlan> PhysicalPlan::core_order_plans() const noexcept {
  return impl_ != nullptr ? std::span<const PhysicalCoreOrderPlan>{impl_->root_query.core_orders}
                          : std::span<const PhysicalCoreOrderPlan>{};
}

const PhysicalQueryPlan& PhysicalPlan::query_plan(BoundQueryId id) const noexcept {
  if (impl_ == nullptr || !impl_->logical_plan.has_value() ||
      id.value() >= impl_->logical_plan->bound_select().query_count()) {
    std::terminate();
  }
  return id.value() == 0U ? impl_->root_query : impl_->nested_queries[id.value() - 1U];
}

OptimizeLogicalPlanResult OptimizeLogicalPlan(LogicalPlan logical_plan, OptimizerOptions options) {
  return optimizer_detail::PhysicalPlanBuilder::Build(std::move(logical_plan), options);
}

OptimizeLogicalPlanResult OptimizeLogicalPlanReusing(PhysicalPlan::RecycledStorage& storage,
                                                     LogicalPlan logical_plan,
                                                     OptimizerOptions options) {
  return optimizer_detail::PhysicalPlanBuilder::Build(std::move(logical_plan), options,
                                                      &storage.impl_);
}

PhysicalMutationPlan::PhysicalMutationPlan(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

PhysicalMutationPlan::PhysicalMutationPlan(PhysicalMutationPlan&&) noexcept = default;

PhysicalMutationPlan& PhysicalMutationPlan::operator=(PhysicalMutationPlan&&) noexcept = default;

PhysicalMutationPlan::~PhysicalMutationPlan() = default;

bool PhysicalMutationPlan::valid() const noexcept { return impl_ != nullptr; }

const LogicalMutationPlan& PhysicalMutationPlan::logical_plan() const noexcept {
  return impl_->logical_plan;
}

OptimizerOptions PhysicalMutationPlan::options() const noexcept { return impl_->options; }

const PhysicalQueryPlan& PhysicalMutationPlan::query_plan(BoundQueryId id) const noexcept {
  if (impl_ == nullptr || id.value() == 0U || id.value() > impl_->nested_queries.size()) {
    std::terminate();
  }
  return impl_->nested_queries[id.value() - 1U];
}

const PhysicalMutationPayload& PhysicalMutationPlan::payload() const noexcept {
  return impl_->payload;
}

OptimizeLogicalStatementPlanResult OptimizeLogicalStatementPlan(LogicalStatementPlan logical_plan,
                                                                OptimizerOptions options) {
  return optimizer_detail::PhysicalStatementPlanBuilder::Build(std::move(logical_plan), options);
}

namespace {

[[nodiscard]] std::string_view SourceName(const PhysicalQueryView& plan,
                                          BoundSourceKind source_kind,
                                          std::optional<TableId> table) {
  if (source_kind == BoundSourceKind::SchemaTable) {
    return "sqlite_schema";
  }
  if (source_kind == BoundSourceKind::Subquery) {
    return "SUBQUERY";
  }
  if (source_kind == BoundSourceKind::RecursiveWorkingTable) {
    return "RECURSIVE";
  }
  if (source_kind == BoundSourceKind::VirtualTable) {
    return "VIRTUAL";
  }
  return plan.logical_plan().bound_select().catalog()->table(table.value_or(TableId{})).name;
}

void AppendExplainIdentifier(std::string_view name, std::string* output) {
  constexpr std::string_view kHex{"0123456789ABCDEF"};
  output->push_back('"');
  for (const char value : name) {
    const auto byte = static_cast<unsigned char>(value);
    if (byte == static_cast<unsigned char>('"') || byte == static_cast<unsigned char>('\\')) {
      output->push_back('\\');
      output->push_back(static_cast<char>(byte));
    } else if (byte >= 0x20U && byte <= 0x7EU) {
      output->push_back(static_cast<char>(byte));
    } else {
      output->append("\\x");
      output->push_back(kHex[byte >> 4U]);
      output->push_back(kHex[byte & 0x0FU]);
    }
  }
  output->push_back('"');
}

[[nodiscard]] std::string ExplainPhysicalQueryNodes(const PhysicalQueryView& plan) {
  const std::span<const PhysicalNode> nodes = plan.nodes();
  if (nodes.empty()) {
    return {};
  }
  if (const auto* recursive = std::get_if<PhysicalRecursiveNode>(&nodes.front().payload);
      recursive != nullptr) {
    std::string out = "RECURSIVE BASE " + std::to_string(recursive->base_query.value()) + " STEP ";
    for (std::size_t i = 0U; i < recursive->step_queries.size(); ++i) {
      if (i > 0U) {
        out.push_back(',');
      }
      out.append(std::to_string(recursive->step_queries[i].value()));
    }
    return out;
  }
  if (const auto* window = std::get_if<PhysicalWindowNode>(&nodes.front().payload);
      window != nullptr) {
    return "WINDOW INPUT " + std::to_string(window->input_query.value());
  }
  if (optimizer_detail::IsAdvancedLogicalPlan(plan.logical_plan())) {
    std::string explain;
    const auto append_line = [&explain](std::string_view line) {
      if (!explain.empty()) {
        explain.push_back('\n');
      }
      explain.append(line);
    };
    for (const PhysicalNode& node : nodes) {
      if (const auto* values = std::get_if<PhysicalValuesNode>(&node.payload); values != nullptr) {
        append_line("VALUES CORE " + std::to_string(values->core_index));
      } else if (const auto* single = std::get_if<PhysicalSingleRowNode>(&node.payload);
                 single != nullptr) {
        append_line("CORE " + std::to_string(single->core_index) + " SCAN CONSTANT ROW");
      } else if (const auto* scan = std::get_if<PhysicalTableScanNode>(&node.payload);
                 scan != nullptr) {
        std::string line = "CORE " + std::to_string(scan->core_index) + " SCAN ";
        AppendExplainIdentifier(SourceName(plan, scan->source_kind, scan->table), &line);
        const auto query_cores = plan.logical_plan().bound_select().query_cores();
        const auto& core = std::get<BoundSelectCore>(query_cores[scan->core_index]);
        if (core.table_sources.size() > 1U) {
          line.append(" SOURCE ").append(std::to_string(scan->source.value()));
        }
        if (scan->direction == PhysicalScanDirection::Reverse) {
          line.append(" REVERSE");
        }
        append_line(line);
      } else if (const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
                 join != nullptr) {
        append_line("CORE " + std::to_string(join->core_index) + " NESTED LOOP " +
                    (join->join == SourceJoinKind::Comma   ? "COMMA"
                     : join->join == SourceJoinKind::Cross ? "CROSS JOIN"
                     : join->join == SourceJoinKind::Left  ? "LEFT JOIN"
                     : join->join == SourceJoinKind::Right ? "RIGHT JOIN"
                     : join->join == SourceJoinKind::Full  ? "FULL JOIN"
                                                           : "INNER JOIN"));
      } else if (std::holds_alternative<PhysicalEmptyNode>(node.payload)) {
        append_line("EMPTY INPUT");
      } else if (const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
                 lookup != nullptr) {
        std::string line = "SEARCH ";
        AppendExplainIdentifier(SourceName(plan, lookup->source_kind, lookup->table), &line);
        line.append(" USING INTEGER PRIMARY KEY (rowid=?)");
        if (lookup->direction == PhysicalScanDirection::Reverse) {
          line.append(" REVERSE");
        }
        append_line(line);
      } else if (const auto* range = std::get_if<PhysicalRowIdRangeNode>(&node.payload);
                 range != nullptr) {
        std::string line = "SEARCH ";
        AppendExplainIdentifier(SourceName(plan, range->source_kind, range->table), &line);
        line.append(" USING INTEGER PRIMARY KEY (");
        if (range->lower.has_value()) {
          line.append(range->lower->inclusive ? "rowid>=?" : "rowid>?");
        }
        if (range->lower.has_value() && range->upper.has_value()) {
          line.append(" AND ");
        }
        if (range->upper.has_value()) {
          line.append(range->upper->inclusive ? "rowid<=?" : "rowid<?");
        }
        line.push_back(')');
        if (range->direction == PhysicalScanDirection::Reverse) {
          line.append(" REVERSE");
        }
        append_line(line);
      } else if (const auto* index_scan = std::get_if<PhysicalIndexScanNode>(&node.payload);
                 index_scan != nullptr) {
        const CatalogSnapshot& catalog = *plan.logical_plan().bound_select().catalog();
        const CatalogTable& table = catalog.table(index_scan->table);
        const CatalogIndex& index = catalog.index(index_scan->index);
        std::string line =
            index_scan->equalities.empty() && !index_scan->range.has_value() ? "SCAN " : "SEARCH ";
        AppendExplainIdentifier(table.name, &line);
        line.append(index_scan->covering ? " USING COVERING INDEX " : " USING INDEX ");
        AppendExplainIdentifier(index.name, &line);
        if (index_scan->direction == PhysicalScanDirection::Reverse) {
          line.append(" REVERSE");
        }
        if (index_scan->two_pass_null_order) {
          line.append(optimizer_detail::kTwoPassNullOrderExplanation);
        }
        append_line(line);
      } else if (const auto* automatic = std::get_if<PhysicalAutomaticIndexNode>(&node.payload);
                 automatic != nullptr) {
        std::string line = "CORE " + std::to_string(automatic->core_index) + " SEARCH ";
        AppendExplainIdentifier(SourceName(plan, automatic->source_kind, automatic->table), &line);
        line.append(" SOURCE ").append(std::to_string(automatic->source.value()));
        line.append(automatic->construction_predicates.empty()
                        ? " USING AUTOMATIC COVERING INDEX"
                        : " USING AUTOMATIC PARTIAL COVERING INDEX");
        append_line(line);
      } else if (const auto* aggregate = std::get_if<PhysicalAggregateNode>(&node.payload);
                 aggregate != nullptr) {
        std::string line = "AGGREGATE CORE " + std::to_string(aggregate->core_index) + " ";
        switch (aggregate->strategy) {
          case PhysicalAggregateStrategy::Global:
            line.append("GLOBAL");
            break;
          case PhysicalAggregateStrategy::IndexedMinMax:
            line.append("INDEXED MIN/MAX");
            break;
          case PhysicalAggregateStrategy::OrderedGroup:
            line.append("GROUPS USING INPUT ORDER");
            break;
          case PhysicalAggregateStrategy::SortedGroup:
            line.append("GROUPS USING TEMP SORTER");
            break;
        }
        append_line(line);
      } else if (const auto* having = std::get_if<PhysicalHavingNode>(&node.payload);
                 having != nullptr) {
        append_line("HAVING CORE " + std::to_string(having->core_index));
      } else if (const auto* sort = std::get_if<PhysicalSortNode>(&node.payload); sort != nullptr) {
        if (sort->input_order_satisfied()) {
          append_line("ORDER USING INPUT ORDER");
        } else if (sort->ordered_prefix != 0U) {
          append_line("ORDER USING INPUT PREFIX " + std::to_string(sort->ordered_prefix));
        } else {
          append_line("ORDER USING SORTER");
        }
      } else if (const auto* distinct = std::get_if<PhysicalDistinctNode>(&node.payload);
                 distinct != nullptr) {
        append_line("DISTINCT CORE " + std::to_string(distinct->core_index) +
                    (distinct->strategy == PhysicalDistinctStrategy::OrderedStream
                         ? " USING INPUT ORDER"
                         : " USING EPHEMERAL RELATION"));
      } else if (const auto* compound = std::get_if<PhysicalCompoundNode>(&node.payload);
                 compound != nullptr) {
        std::string strategy;
        switch (compound->strategy) {
          case PhysicalCompoundStrategy::Concatenate:
            strategy = "CONCATENATE";
            break;
          case PhysicalCompoundStrategy::UnionLimitOne:
            strategy = "UNION LIMIT ONE";
            break;
          case PhysicalCompoundStrategy::OrderedMerge:
            strategy = "ORDERED MERGE";
            break;
          case PhysicalCompoundStrategy::EphemeralSet:
            strategy = "EPHEMERAL SET";
            break;
        }
        append_line("COMPOUND USING " + strategy);
      } else if (const auto* order = std::get_if<PhysicalAdvancedOrderNode>(&node.payload);
                 order != nullptr) {
        if (order->input_order_satisfied()) {
          append_line("ORDER USING INPUT ORDER");
        } else if (order->ordered_prefix != 0U) {
          append_line("ORDER USING INPUT PREFIX " + std::to_string(order->ordered_prefix));
        } else {
          append_line(order->set_then_order ? "ORDER SET RESULT" : "ORDER ARM STREAMS");
        }
      }
    }
    return explain;
  }
  const PhysicalNode& access = nodes[0];
  std::string explain;
  if (std::holds_alternative<PhysicalSingleRowNode>(access.payload)) {
    explain = "SCAN CONSTANT ROW";
  } else if (std::holds_alternative<PhysicalEmptyNode>(access.payload)) {
    explain = "EMPTY RESULT";
  } else if (const auto* scan = std::get_if<PhysicalTableScanNode>(&access.payload);
             scan != nullptr) {
    explain = "SCAN ";
    AppendExplainIdentifier(SourceName(plan, scan->source_kind, scan->table), &explain);
  } else if (const auto* range = std::get_if<PhysicalRowIdRangeNode>(&access.payload);
             range != nullptr) {
    explain = "SEARCH ";
    AppendExplainIdentifier(SourceName(plan, range->source_kind, range->table), &explain);
    explain.append(" USING INTEGER PRIMARY KEY (");
    if (range->lower.has_value()) {
      explain.append(range->lower->inclusive ? "rowid>=?" : "rowid>?");
    }
    if (range->lower.has_value() && range->upper.has_value()) {
      explain.append(" AND ");
    }
    if (range->upper.has_value()) {
      explain.append(range->upper->inclusive ? "rowid<=?" : "rowid<?");
    }
    explain.push_back(')');
    if (range->direction == PhysicalScanDirection::Reverse) {
      explain.append(" REVERSE");
    }
  } else if (const auto* index_scan = std::get_if<PhysicalIndexScanNode>(&access.payload);
             index_scan != nullptr) {
    const BoundQueryView bound_select = plan.logical_plan().bound_select();
    const CatalogSnapshot& catalog = *bound_select.catalog();
    const CatalogTable& table = catalog.table(index_scan->table);
    const CatalogIndex& index = catalog.index(index_scan->index);
    const bool constrained = !index_scan->equalities.empty() || index_scan->range.has_value();
    explain = constrained ? "SEARCH " : "SCAN ";
    AppendExplainIdentifier(table.name, &explain);
    explain.append(index_scan->covering ? " USING COVERING INDEX " : " USING INDEX ");
    AppendExplainIdentifier(index.name, &explain);
    if (constrained) {
      explain.append(" (");
      bool first = true;
      const auto append_constraint = [&](ColumnId column, bool is_expression,
                                         std::string_view operation) {
        if (!first) {
          explain.append(" AND ");
        }
        first = false;
        if (is_expression) {
          explain.append("<expr>");
        } else {
          AppendExplainIdentifier(table.columns[column.value].name, &explain);
        }
        explain.append(operation);
      };
      for (const PhysicalIndexEquality& equality : index_scan->equalities) {
        append_constraint(equality.column, equality.is_expression,
                          equality.reject_null ? "=?" : " IS ?");
      }
      if (index_scan->range.has_value() && index_scan->range->lower.has_value()) {
        append_constraint(index_scan->range->column, index_scan->range->is_expression,
                          index_scan->range->lower->inclusive ? ">=?" : ">?");
      }
      if (index_scan->range.has_value() && index_scan->range->upper.has_value()) {
        append_constraint(index_scan->range->column, index_scan->range->is_expression,
                          index_scan->range->upper->inclusive ? "<=?" : "<?");
      }
      explain.push_back(')');
    }
    if (index_scan->two_pass_null_order) {
      explain.append(optimizer_detail::kTwoPassNullOrderExplanation);
    }
  } else {
    const auto& lookup = std::get<PhysicalRowIdLookupNode>(access.payload);
    explain = "SEARCH ";
    AppendExplainIdentifier(SourceName(plan, lookup.source_kind, lookup.table), &explain);
    explain.append(" USING INTEGER PRIMARY KEY (rowid=?)");
    if (lookup.direction == PhysicalScanDirection::Reverse) {
      explain.append(" REVERSE");
    }
  }

  const BoundQueryView bound_select = plan.logical_plan().bound_select();
  for (const PhysicalNode& node : nodes) {
    const auto* sort = std::get_if<PhysicalSortNode>(&node.payload);
    if (sort == nullptr) {
      continue;
    }
    explain.append("\nSORT ");
    explain.append(std::to_string(sort->terms.size()));
    explain.append(sort->terms.size() == 1U ? " TERM (" : " TERMS (");
    for (std::size_t index = 0; index < sort->terms.size(); ++index) {
      if (index != 0U) {
        explain.append(", ");
      }
      const BoundOrderingTerm& term = sort->terms[index];
      explain.append("COLLATE ");
      AppendExplainIdentifier(bound_select.collations()[term.collation.value()].name, &explain);
      explain.append(term.order == SortOrder::Descending ? " DESC " : " ASC ");
      explain.append(term.null_placement == BoundNullPlacement::Last ? "NULLS LAST"
                                                                     : "NULLS FIRST");
    }
    if (sort->input_order_satisfied()) {
      explain.append(") USING INPUT ORDER");
    } else if (sort->ordered_prefix != 0U) {
      explain.append(") USING INPUT PREFIX ").append(std::to_string(sort->ordered_prefix));
    } else {
      explain.append(") USING SORTER");
    }
    break;
  }
  return explain;
}

[[nodiscard]] std::string ExplainPhysicalQuery(const PhysicalQueryView& plan) {
  if (!plan.valid()) {
    return {};
  }
  std::string explain = ExplainPhysicalQueryNodes(plan);
  const auto cores = plan.logical_plan().bound_select().query_cores();
  for (const PhysicalCoreAccessPlan& access : plan.core_access_plans()) {
    if (access.search_limited) {
      explain.append("\nCORE ").append(std::to_string(access.core_index)).append(" SEARCH LIMITED");
    }
    if (access.ordered_inner_loop) {
      explain.append("\nCORE ")
          .append(std::to_string(access.core_index))
          .append(" ORDERED INNER LOOP");
    }
    if (access.source_order.empty()) {
      continue;
    }
    const auto& core = std::get<BoundSelectCore>(cores[access.core_index]);
    const bool declared_order = std::ranges::equal(
        access.source_order,
        core.table_sources |
            std::views::transform([](const BoundTableSource& source) { return source.id; }));
    if (!declared_order) {
      explain.append("\nCORE ").append(std::to_string(access.core_index)).append(" LOOP ORDER");
      for (const BoundSourceId source : access.source_order) {
        explain.push_back(' ');
        explain.append(std::to_string(source.value()));
      }
    }
  }
  return explain;
}

}  // namespace

std::string ExplainPhysicalPlan(const PhysicalPlan& plan) {
  if (!plan.valid()) {
    return {};
  }
  std::string explain = ExplainPhysicalQuery(PhysicalQueryView{plan});
  const BoundSelect& bound = plan.logical_plan().bound_select();
  for (std::size_t index = 1; index < bound.query_count(); ++index) {
    const BoundQueryId id{static_cast<std::uint32_t>(index)};
    const BoundQuery& q = bound.query(id);
    if (q.elided || q.decorrelation_helper) {
      continue;
    }
    const bool decorr = q.decorrelated.has_value() && plan.query_plan(id).use_decorrelated;
    const BoundQueryDestination dest = q.destination;
    explain.append(decorr
                       ? (dest == BoundQueryDestination::Exists ? "\nDECORRELATED EXISTS SUBQUERY "
                                                                : "\nDECORRELATED SCALAR SUBQUERY ")
                       : (dest == BoundQueryDestination::Exists         ? "\nEXISTS SUBQUERY "
                          : dest == BoundQueryDestination::Membership   ? "\nIN SUBQUERY "
                          : dest == BoundQueryDestination::Materialized ? "\nMATERIALIZE "
                                                                        : "\nSCALAR SUBQUERY "));
    explain.append(std::to_string(index)).push_back('\n');
    const BoundQueryId shown_id = decorr ? q.decorrelated->build_query : id;
    explain.append(ExplainPhysicalQuery(PhysicalQueryView{plan, shown_id}));
  }
  return explain;
}

[[nodiscard]] bool IsSimpleSqlIdent(std::string_view text) noexcept {
  if (text.empty()) {
    return false;
  }
  for (const char ch : text) {
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '_';
    if (!ok) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::string FormatQueryPlanDetailLine(std::string_view line) {
  std::string out;
  out.reserve(line.size());
  std::size_t i = 0U;
  while (i < line.size()) {
    if (line[i] == '"') {
      const std::size_t close = line.find('"', i + 1U);
      if (close != std::string_view::npos) {
        const std::string_view inner = line.substr(i + 1U, close - i - 1U);
        if (IsSimpleSqlIdent(inner)) {
          out.append(inner);
          i = close + 1U;
          continue;
        }
      }
    }
    out.push_back(line[i]);
    ++i;
  }
  return out;
}

std::vector<ExplainQueryPlanRow> ExplainQueryPlanRows(const PhysicalPlan& plan) {
  if (!plan.valid()) {
    return {};
  }
  std::vector<ExplainQueryPlanRow> rows;
  std::int64_t next_id = 1;
  const auto emit_lines = [&](std::string_view text, std::int64_t parent_id) {
    std::size_t pos = 0U;
    while (pos <= text.size()) {
      const std::size_t nl = text.find('\n', pos);
      const std::string_view line =
          nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, nl - pos);
      if (!line.empty()) {
        rows.push_back(ExplainQueryPlanRow{
            .id = next_id++,
            .parent = parent_id,
            .notused = 0,
            .detail = FormatQueryPlanDetailLine(line),
        });
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1U;
    }
  };

  emit_lines(ExplainPhysicalQueryNodes(PhysicalQueryView{plan}), 0);
  const BoundSelect& bound = plan.logical_plan().bound_select();
  for (std::size_t index = 1U; index < bound.query_count(); ++index) {
    const BoundQueryId qid{static_cast<std::uint32_t>(index)};
    const BoundQuery& q = bound.query(qid);
    if (q.elided || q.decorrelation_helper) {
      continue;
    }
    const bool decorr = q.decorrelated.has_value() && plan.query_plan(qid).use_decorrelated;
    const BoundQueryDestination dest = q.destination;
    std::string header =
        decorr ? (dest == BoundQueryDestination::Exists ? "DECORRELATED EXISTS SUBQUERY "
                                                        : "DECORRELATED SCALAR SUBQUERY ")
               : (dest == BoundQueryDestination::Exists         ? "EXISTS SUBQUERY "
                  : dest == BoundQueryDestination::Membership   ? "IN SUBQUERY "
                  : dest == BoundQueryDestination::Materialized ? "MATERIALIZE "
                                                                : "SCALAR SUBQUERY ");
    header.append(std::to_string(index));
    const std::int64_t sub_parent = next_id++;
    rows.push_back(ExplainQueryPlanRow{
        .id = sub_parent,
        .parent = 0,
        .notused = 0,
        .detail = std::move(header),
    });
    const BoundQueryId shown_id = decorr ? q.decorrelated->build_query : qid;
    emit_lines(ExplainPhysicalQueryNodes(PhysicalQueryView{plan, shown_id}), sub_parent);
  }
  return rows;
}

std::vector<ExplainQueryPlanRow> ExplainMutationQueryPlanRows(
    const PhysicalMutationPlan& mutation) {
  std::vector<ExplainQueryPlanRow> rows;
  if (!mutation.valid()) {
    return rows;
  }
  std::int64_t next_id = 1;
  const auto emit_lines = [&](std::string_view text, std::int64_t parent_id) {
    std::size_t pos = 0U;
    while (pos <= text.size()) {
      const std::size_t nl = text.find('\n', pos);
      const std::string_view line =
          nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, nl - pos);
      if (!line.empty()) {
        rows.push_back(ExplainQueryPlanRow{
            .id = next_id++,
            .parent = parent_id,
            .notused = 0,
            .detail = FormatQueryPlanDetailLine(line),
        });
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1U;
    }
  };
  const BoundStatement& bound_stmt = mutation.logical_plan().bound_statement();
  const auto emit_access = [&](std::string_view table_name, const PhysicalMutationAccess& access) {
    if (access.kind == MutationAccessKind::Empty) {
      return;
    }
    std::string detail;
    if (access.kind == MutationAccessKind::RowIdLookup) {
      detail = "SEARCH ";
      if (IsSimpleSqlIdent(table_name)) {
        detail.append(table_name);
      } else {
        AppendExplainIdentifier(table_name, &detail);
      }
      detail.append(" USING INTEGER PRIMARY KEY (rowid=?)");
    } else if (access.kind == MutationAccessKind::RowIdRange) {
      detail = "SEARCH ";
      if (IsSimpleSqlIdent(table_name)) {
        detail.append(table_name);
      } else {
        AppendExplainIdentifier(table_name, &detail);
      }
      detail.append(" USING INTEGER PRIMARY KEY (");
      if (access.lower_bound.has_value()) {
        detail.append(access.lower_bound->inclusive ? "rowid>=?" : "rowid>?");
      }
      if (access.lower_bound.has_value() && access.upper_bound.has_value()) {
        detail.append(" AND ");
      }
      if (access.upper_bound.has_value()) {
        detail.append(access.upper_bound->inclusive ? "rowid<=?" : "rowid<?");
      }
      detail.push_back(')');
    } else {
      detail = "SCAN ";
      if (IsSimpleSqlIdent(table_name)) {
        detail.append(table_name);
      } else {
        AppendExplainIdentifier(table_name, &detail);
      }
    }
    rows.push_back(ExplainQueryPlanRow{
        .id = next_id++,
        .parent = 0,
        .notused = 0,
        .detail = std::move(detail),
    });
  };
  std::optional<BoundQueryId> insert_source_qid;
  if (const auto* upd = std::get_if<PhysicalUpdateMutation>(&mutation.payload()); upd != nullptr) {
    if (const auto* bound_upd = std::get_if<BoundUpdate>(&bound_stmt); bound_upd != nullptr) {
      emit_access(bound_upd->target().table_name, upd->access);
    }
  } else if (const auto* del = std::get_if<PhysicalDeleteMutation>(&mutation.payload());
             del != nullptr) {
    if (const auto* bound_del = std::get_if<BoundDelete>(&bound_stmt); bound_del != nullptr) {
      emit_access(bound_del->target().table_name, del->access);
    }
  } else if (std::holds_alternative<PhysicalInsertMutation>(mutation.payload())) {
    if (const auto* bound_ins = std::get_if<BoundInsert>(&bound_stmt); bound_ins != nullptr) {
      insert_source_qid = bound_ins->source_query();
    }
  }

  if (const BoundSelect* owner = mutation.logical_plan().query_owner();
      owner != nullptr && owner->query_count() > 1U) {
    for (std::size_t idx = 1U; idx < owner->query_count(); ++idx) {
      const BoundQueryId qid{static_cast<std::uint32_t>(idx)};
      if (owner->query(qid).elided) {
        continue;
      }
      const PhysicalQueryView view{
          LogicalQueryView{*owner, mutation.logical_plan().query_plan(qid)},
          mutation.query_plan(qid), mutation.options()};
      if (!view.valid() || view.nodes().empty()) {
        continue;
      }
      if (insert_source_qid.has_value() && *insert_source_qid == qid) {
        emit_lines(ExplainPhysicalQueryNodes(view), 0);
      } else {
        const BoundQueryDestination dest = owner->query(qid).destination;
        std::string header = dest == BoundQueryDestination::Exists         ? "EXISTS SUBQUERY "
                             : dest == BoundQueryDestination::Membership   ? "IN SUBQUERY "
                             : dest == BoundQueryDestination::Materialized ? "MATERIALIZE "
                                                                           : "SCALAR SUBQUERY ";
        header.append(std::to_string(idx));
        const std::int64_t sub_parent = next_id++;
        rows.push_back(ExplainQueryPlanRow{
            .id = sub_parent,
            .parent = 0,
            .notused = 0,
            .detail = std::move(header),
        });
        emit_lines(ExplainPhysicalQueryNodes(view), sub_parent);
      }
    }
  }
  return rows;
}

}  // namespace modern_sqlite
