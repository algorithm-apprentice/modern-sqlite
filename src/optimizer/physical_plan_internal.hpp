#ifndef MODERN_SQLITE_SRC_OPTIMIZER_PHYSICAL_PLAN_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_OPTIMIZER_PHYSICAL_PLAN_INTERNAL_HPP_

#include "predicate_analysis_internal.hpp"
#include "where_loop_types_internal.hpp"

namespace modern_sqlite::optimizer_detail {

[[nodiscard]] ReadPredicateAnalysis AnalyzeReadPredicate(const BoundQueryView& bound_select,
                                                         const SourceInfo& source,
                                                         std::optional<BoundExpressionId> where);

[[nodiscard]] std::uint64_t DerivedIndexRowSize(const CatalogSnapshot& catalog,
                                                const CatalogIndex& index) noexcept;

[[nodiscard]] bool IsSupportedIndexShape(const BoundQueryView& bound_select,
                                         const CatalogTable& table,
                                         const CatalogIndex& index) noexcept;

struct PartialIndexImplicationContext {
  std::span<const BoundExpression> expressions{};
  std::span<const BoundSourceColumn> source_columns{};
  std::span<const BoundCollation> collations{};
  std::span<const BoundScalarFunction> scalar_functions{};
  const CatalogSnapshot* catalog = nullptr;
  BoundSourceId source_id{0};
  TableId table_id{};
};

[[nodiscard]] bool PartialIndexImpliedByTerms(const BoundQueryView& bound,
                                              const BoundSelectCore& core, std::size_t position,
                                              std::span<const SourceJoinKind> joins,
                                              std::span<const ReadPredicateTerm> terms,
                                              const CatalogIndex& index);

void CollectTermsImpliedByPartialIndex(const BoundQueryView& bound, const BoundSelectCore& core,
                                       std::size_t position, std::span<const SourceJoinKind> joins,
                                       std::span<const ReadPredicateTerm> terms,
                                       const CatalogIndex& index, SmallBitset& selected_terms);

[[nodiscard]] bool PartialIndexImpliedByExpression(const PartialIndexImplicationContext& ctx,
                                                   std::optional<BoundExpressionId> where,
                                                   const CatalogIndex& index);

[[nodiscard]] SqlComparison ReverseComparison(SqlComparison comparison) noexcept;

enum class IndexConstraintKind : std::uint8_t {
  Equality,
  Lower,
  Upper,
  Between,
  LikePrefix,
  InList,
};

struct IndexConstraintMatch {
  IndexConstraintKind kind = IndexConstraintKind::Equality;
  BoundExpressionId key{0};
  BoundExpressionId upper_key{0};
  BoundExpressionId predicate{0};
  std::size_t conjunct_position = 0;
  bool inclusive = false;
  bool reject_null = true;
  std::string_view lower_text{};
  std::string_view upper_text{};
  OptionalBox<PhysicalInKeySource> in_source{};
};

[[nodiscard]] std::uint64_t EstimateSubqueryRows(const BoundQueryView& bound_select,
                                                 BoundQueryId subquery_id) noexcept;

[[nodiscard]] LogEst EstimateInKeyCountLogEst(const BoundQueryView& bound_select,
                                              const PhysicalInKeySource& in_source) noexcept;

[[nodiscard]] inline bool IndexHasInSource(const IndexCandidateNode& node) noexcept {
  return std::ranges::any_of(node.equalities, [](const PhysicalIndexEquality& equality) noexcept {
    return equality.in_source.has_value();
  });
}

struct RequiredSourceValues {
  SmallBitset columns{};
  bool rowid = false;
};

[[nodiscard]] RequiredSourceValues DiscoverRequiredSourceValues(
    const BoundQueryView& bound_select, BoundSourceId source_id, const CatalogTable& table,
    std::span<const ReadPredicateTerm> predicates, const SmallBitset& selected_terms,
    const BoundSelectCore* select_core);

[[nodiscard]] RequiredSourceValues DiscoverRequiredSubqueryValues(
    const BoundQueryView& bound_select, const BoundTableSource& source,
    std::span<const ReadPredicateTerm> predicates, const SmallBitset& selected_terms,
    const BoundSelectCore* select_core);

[[nodiscard]] bool IsCoveringIndex(
    const BoundQueryView& bound_select, BoundSourceId source_id, const CatalogTable& table,
    const CatalogIndex& index, std::span<const ReadPredicateTerm> predicates,
    const SmallBitset& selected_terms, const BoundSelectCore* select_core = nullptr,
    std::vector<PhysicalCoveringIndexExpression>* covering_expressions = nullptr,
    bool allow_expr_substitution = true,
    const RequiredSourceValues* precomputed_required = nullptr);

[[nodiscard]] bool BoundExpressionMatchesIndexExpression(const BoundQueryView& bound,
                                                         BoundSourceId source_id, TableId table_id,
                                                         const SchemaExpression& schema_expr,
                                                         BoundExpressionId bound_id,
                                                         bool strip_outer_collate = true);

[[nodiscard]] TypeAffinity IndexTermAffinity(const CatalogSnapshot& catalog,
                                             const CatalogTable& table,
                                             const CatalogIndexTerm& term) noexcept;

struct LoopConstraintMatch {
  IndexConstraintMatch constraint{};
  std::size_t term = 0;
  SourceMask prerequisites = 0;
  bool transitive = false;
};

[[nodiscard]] std::vector<LoopConstraintMatch> CollectExpressionIndexMatches(
    const BoundQueryView& bound, const BoundSelectCore& core, std::span<const SourceJoinKind> joins,
    std::span<const ReadPredicateTerm> terms, std::size_t source_position,
    const CatalogIndexTerm& index_term, SourceMask available);

[[nodiscard]] LogEst DefaultPrefixLogEst(std::size_t equality_count) noexcept;

[[nodiscard]] std::uint64_t IndexCardinality(const CatalogIndex& index,
                                             std::uint64_t table_rows) noexcept;

[[nodiscard]] AccessPathCost ScanCost(std::uint64_t rows) noexcept;

[[nodiscard]] AccessPathCost RowIdCost(std::uint64_t rows, bool shortcut = false) noexcept;

[[nodiscard]] bool IsOneRowIndexLookup(const BoundQueryView& bound_select,
                                       const IndexCandidateNode& node) noexcept;

struct IndexCostContext {
  std::uint64_t index_rows = 0U;
  LogEst index_rows_log = 0;
  LogEst width_cost = 0;
};

[[nodiscard]] IndexCostContext MakeIndexCostContext(const CatalogSnapshot& catalog,
                                                    const CatalogIndex& index,
                                                    const SourceInfo& source) noexcept;

[[nodiscard]] AccessPathCandidate PublishIndexCandidateWithContext(
    const BoundQueryView& bound_select, const CatalogIndex& index, const IndexCostContext& ctx,
    const IndexCandidatePlan& plan, bool allow_shortcut = false,
    std::optional<LogEst> output_estimate = std::nullopt) noexcept;

[[nodiscard]] AccessPathCandidate PublishIndexCandidate(
    const BoundQueryView& bound_select, const SourceInfo& source, const IndexCandidatePlan& plan,
    bool allow_shortcut = false, std::optional<LogEst> output_estimate = std::nullopt) noexcept;

[[nodiscard]] bool PreferCandidate(const AccessPathCandidate& candidate,
                                   const AccessPathCandidate& selected) noexcept;

template <typename Visitor>
void VisitPayloadTerms(const ReadAccessPayload& payload, Visitor&& visitor) {
  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&payload)) {
    visitor(rowid->selected_term);
  } else if (const auto* range = std::get_if<RowIdRangeCandidatePlan>(&payload)) {
    range->selected_terms.ForEachSet(visitor);
  } else if (const auto* index = std::get_if<IndexCandidatePlan>(&payload)) {
    index->selected_terms.ForEachSet(visitor);
  } else if (const auto* automatic = std::get_if<AutomaticCandidatePlan>(&payload)) {
    automatic->selected_terms.ForEachSet(visitor);
  } else if (const auto* vtab = std::get_if<VirtualTableCandidatePlan>(&payload)) {
    vtab->selected_terms.ForEachSet(visitor);
  }
}

[[nodiscard]] bool PayloadUsesTerm(const ReadAccessPayload& payload, std::size_t term) noexcept;

struct WhereLoopId {
  std::uint16_t value = 0U;
};

[[nodiscard]] bool LoopUsesTerm(const WhereLoopTable& loops, WhereLoopId loop,
                                std::size_t term) noexcept;

[[nodiscard]] std::size_t LoopTermCount(const WhereLoopHeader& header) noexcept;

struct WhereLoopState {
  std::array<std::uint16_t, kMaximumSelectSources> selected{};
  std::array<SourceJoinKind, kMaximumSelectSources> effective_joins{};
  std::size_t level_count = 0;
  LogEst output_log_est = 0;
  bool search_limited = false;
  std::uint8_t ordered_prefix = 0;
  SourceMask reverse_mask = 0;
  SourceMask null_order_mask = 0;
  bool star_used = false;
  bool ordered_inner_loop = false;

  [[nodiscard]] std::span<const SourceJoinKind> JoinKinds(std::size_t count) const noexcept {
    return std::span{effective_joins}.first(count);
  }
};

struct WhereLoopPlan : WhereLoopState {
  WhereLoopTable loops{};
};

enum class WhereLoopAcceptStatus : std::uint8_t {
  BudgetExhausted,
  Dominated,
  Accepted,
};

struct WhereLoopAcceptance {
  WhereLoopAcceptStatus status = WhereLoopAcceptStatus::Dominated;
  std::size_t slot = 0U;
};

// Hot-header dominance check & budget accounting. Distinguishes budget exhaustion from
// dominance rejection so subsequent join sources that receive fresh budget increments
// continue accepting candidates cleanly even after plan.search_limited becomes true.
[[nodiscard]] WhereLoopAcceptance TryAcceptWhereLoop(WhereLoopState& plan,
                                                     const WhereLoopTable& loops,
                                                     WhereLoopHeader& candidate,
                                                     const IndexCandidatePlan* candidate_index,
                                                     std::size_t& budget);

void CommitWhereLoop(WhereLoopTable& loops, std::size_t slot, const WhereLoopHeader& candidate);

[[nodiscard]] bool InsertWhereLoopHeaderOnly(WhereLoopState& plan, WhereLoopTable& loops,
                                             WhereLoopHeader candidate, std::size_t& budget);

[[nodiscard]] bool InsertWhereLoopPayload(WhereLoopState& plan, WhereLoopTable& loops,
                                          WhereLoopHeader candidate, WhereLoopColdPayload&& payload,
                                          std::size_t& budget);

[[nodiscard]] bool InsertWhereLoopIndexCopy(WhereLoopState& plan, WhereLoopTable& loops,
                                            WhereLoopHeader candidate,
                                            const IndexCandidatePlan& index_plan,
                                            std::size_t& budget);

template <typename T, typename... Args>
[[nodiscard]] bool InsertWhereLoopEmplace(WhereLoopState& plan, WhereLoopTable& loops,
                                          WhereLoopHeader candidate, std::size_t& budget,
                                          Args&&... args) {
  const IndexCandidatePlan* idx_plan = nullptr;
  if constexpr (std::is_same_v<T, IndexCandidatePlan> && sizeof...(Args) == 1U) {
    const auto first_addr = [](const IndexCandidatePlan& v) noexcept { return &v; };
    idx_plan = first_addr(args...);
  }
  const WhereLoopAcceptance accepted = TryAcceptWhereLoop(plan, loops, candidate, idx_plan, budget);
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
    dst.payload.emplace<T>(std::forward<Args>(args)...);
    candidate.payload_index = reuse_idx;
  } else {
    candidate.payload_index = loops.EmplacePayload<T>(std::forward<Args>(args)...);
  }
  CommitWhereLoop(loops, accepted.slot, candidate);
  return true;
}

[[nodiscard]] bool IsJoinBarrier(SourceJoinKind join) noexcept;

[[nodiscard]] std::size_t ComputePathWidth(WhereLoopState& plan, WhereLoopTable& loops,
                                           const BoundSelectCore& core);

[[nodiscard]] bool LoopIsNoBetter(const BoundQueryView& bound, const WhereLoopHeader& candidate,
                                  const WhereLoopHeader& baseline) noexcept;

[[nodiscard]] bool IndexAffinityMatches(TypeAffinity comparison, TypeAffinity column) noexcept;

[[nodiscard]] TypeAffinity IndexProbeAffinity(const BoundQueryView& bound, BoundExpressionId key,
                                              TypeAffinity column) noexcept;

[[nodiscard]] bool IsSmallIntegerKey(const BoundQueryView& bound, BoundExpressionId key);

[[nodiscard]] bool HasMinMaxOrder(const BoundQueryView& bound, const BoundSelectCore& core);

[[nodiscard]] bool RequestsInputDistinct(const BoundQueryView& bound, const BoundSelectCore& core,
                                         std::size_t ordered_terms) noexcept;

struct CoreOrderRequest {
  std::span<const BoundOrderingTerm> terms;
  // An inherited coroutine row bound is not a syntactic LIMIT for path costing.
  const BoundLimit* syntax_limit;
  bool block_producer;
};

struct NonjoinedCoreAccessAnalysis {
  std::size_t core_index = 0;
  SourceInfo source{};
  ReadPredicateAnalysis predicates{};
  WhereLoopTable access_candidates{};
  std::size_t selected_access = 0;
  SmallBitset selected_terms{};
  std::vector<BoundExpressionId> residuals{};
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
  std::uint32_t ordered_prefix = 0;
  LogEst output_log_est = 0;
  bool search_limited = false;
  // These buffers remain stable when ownership moves into the published nodes.
  std::span<const BoundExpressionId> published_guards{};
  std::span<const BoundExpressionId> published_residuals{};
  std::span<const PhysicalIndexEquality> published_equalities{};
  std::span<const PhysicalCoveringIndexExpression> published_covering_expressions{};
};

[[nodiscard]] OptimizerExpected<void> AnalyzeNonjoinedCoreAccessInto(
    OptimizerErrorSlot& error_slot, NonjoinedCoreAccessAnalysis& analysis,
    const BoundQueryView& bound_select, std::size_t core_index, OptimizerOptions options = {},
    LogEst outer_loops = 0, std::optional<CoreOrderRequest> order = std::nullopt,
    WhereLoopTable* recycled_loops = nullptr);

[[nodiscard]] PhysicalCoreAccessPlan PublishCoreAccessPlan(
    const NonjoinedCoreAccessAnalysis& analysis, bool publish_candidates = true);

[[nodiscard]] PhysicalNodePayload BuildNonjoinedAccessLeaf(
    const NonjoinedCoreAccessAnalysis& analysis);

struct JoinedCoreAccessAnalysis {
  std::size_t core_index = 0;
  ReadPredicateTermList terms{};
  WhereLoopPlan plan{};
};

[[nodiscard]] OptimizerExpected<void> AnalyzeJoinedCoreAccessInto(
    OptimizerErrorSlot& error_slot, JoinedCoreAccessAnalysis& analysis, const BoundQueryView& bound,
    std::size_t core_index, OptimizerOptions options, LogEst outer_loops = 0,
    std::optional<CoreOrderRequest> order = std::nullopt, WhereLoopTable* recycled_loops = nullptr);

struct PhysicalPlanPool {
  std::vector<PhysicalIndexEquality> index_equalities{};
  std::array<std::vector<PhysicalJoinPredicatePlacement>, 4U> join_predicates{};
  std::size_t join_predicates_count = 0U;
  std::vector<BoundExpressionId> filter_predicates{};
  std::vector<BoundSourceId> filter_sources{};
  std::vector<LogicalOrderValue> order_key_values{};
  std::vector<LogicalOrderValue> order_payload_values{};
  std::vector<SortOutputField> order_output_fields{};
  std::array<std::vector<BoundOrderingTerm>, 2U> order_terms{};
  std::size_t order_terms_count = 0U;
  std::vector<BoundSourceId> source_order{};

  template <typename T, std::size_t I = 0U>
  static consteval std::size_t PayloadIndexOf() noexcept {
    using Payload = decltype(PhysicalNode::payload);
    if constexpr (I >= std::variant_size_v<Payload>) {
      return std::variant_size_v<Payload>;
    } else if constexpr (std::is_same_v<T, std::variant_alternative_t<I, Payload>>) {
      return I;
    } else {
      return PayloadIndexOf<T, I + 1U>();
    }
  }

  void HarvestQuery(PhysicalQueryPlan& query) noexcept;

  [[nodiscard]] std::vector<PhysicalJoinPredicatePlacement> TakeJoinPredicates() noexcept {
    if (join_predicates_count == 0U) {
      return {};
    }
    std::vector<PhysicalJoinPredicatePlacement> out =
        std::move(join_predicates[--join_predicates_count]);
    out.clear();
    return out;
  }

  [[nodiscard]] std::vector<BoundOrderingTerm> TakeOrderTerms() noexcept {
    if (order_terms_count == 0U) {
      return {};
    }
    std::vector<BoundOrderingTerm> out = std::move(order_terms[--order_terms_count]);
    out.clear();
    return out;
  }
};

[[nodiscard]] PhysicalCoreAccessPlan PublishJoinedCoreAccessPlan(
    const JoinedCoreAccessAnalysis& analysis, const BoundQueryView& bound,
    PhysicalPlanPool* pool = nullptr);

[[nodiscard]] OptimizerExpected<PhysicalNodePayload> BuildJoinedAccessLeaf(
    OptimizerErrorSlot& error_slot, const JoinedCoreAccessAnalysis& analysis,
    const BoundQueryView& bound, BoundSourceId source_id);

[[nodiscard]] OptimizerExpected<PhysicalNodePayload> TakeJoinedAccessLeaf(
    OptimizerErrorSlot& error_slot, JoinedCoreAccessAnalysis& analysis, const BoundQueryView& bound,
    BoundSourceId source_id, PhysicalPlanPool* pool = nullptr);

[[nodiscard]] std::vector<PhysicalJoinPredicatePlacement> PublishJoinedPredicates(
    const JoinedCoreAccessAnalysis& analysis, BoundSourceId owner,
    PhysicalPlanPool* pool = nullptr);

[[nodiscard]] OptimizerExpected<PhysicalFilterNode> PublishJoinedFilter(
    OptimizerErrorSlot& error_slot, const JoinedCoreAccessAnalysis& analysis,
    const BoundQueryView& bound, PhysicalNodeId input, PhysicalPlanPool* pool = nullptr);

[[nodiscard]] bool MatchesJoinedAccess(const PhysicalNode& actual,
                                       const PhysicalNodePayload& expected);

[[nodiscard]] bool MatchesNonjoinedAccess(const PhysicalNode& actual,
                                          const PhysicalNodePayload& expected);

[[nodiscard]] bool MatchesIndexScan(
    const PhysicalIndexScanNode& actual, const IndexCandidateNode& expected, std::size_t core_index,
    PhysicalScanDirection direction, std::span<const PhysicalIndexEquality> equalities,
    std::span<const PhysicalCoveringIndexExpression> covering_expressions) noexcept;

struct AggregateCorePlan {
  bool joined = false;
  SourceInfo source{};
  ReadPredicateAnalysis predicates{};
  WhereLoopTable access_candidates{};
  std::optional<std::size_t> selected_access{};
  std::vector<BoundExpressionId> residuals{};
  PhysicalAggregateStrategy strategy = PhysicalAggregateStrategy::Global;
  std::optional<PhysicalMinMaxPlan> min_max{};
  std::vector<PhysicalGroupingOrderTerm> grouping_order{};
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
  bool at_most_one_row = false;
  bool order_satisfied = false;
  LogEst output_log_est = 0;
  bool search_limited = false;
};

[[nodiscard]] OptimizerExpected<void> BuildAggregateCorePlanInto(
    OptimizerErrorSlot& error_slot, AggregateCorePlan& plan, const BoundQueryView& bound_select,
    std::size_t core_index, OptimizerOptions options = {}, LogEst outer_loops = 0,
    std::optional<CoreOrderRequest> order = std::nullopt, WhereLoopTable* recycled_loops = nullptr);

[[nodiscard]] std::uint32_t InputOrderedPrefix(
    const BoundQueryView& bound, std::span<const std::optional<AggregateCorePlan>> aggregate_plans,
    std::span<const std::optional<JoinedCoreAccessAnalysis>> joined_plans);

[[nodiscard]] PhysicalDistinctStrategy SelectDistinctStrategy(
    const BoundQueryView& bound_select, const LogicalDistinctNode& node,
    std::span<const std::optional<AggregateCorePlan>> aggregate_plans,
    std::span<const std::optional<NonjoinedCoreAccessAnalysis>> nonjoined_plans);

[[nodiscard]] OptimizerExpected<PhysicalSortNode> BuildPhysicalSortNode(
    OptimizerErrorSlot& error_slot, const LogicalOrderNode& logical, PhysicalNodeId input,
    const BoundQueryView& bound, std::uint32_t ordered_prefix);

[[nodiscard]] OptimizerExpected<LogicalCoreOrderLayout> BuildPhysicalOrderLayout(
    OptimizerErrorSlot& error_slot, const BoundQueryView& bound,
    const LogicalCoreOrderLayout& logical, std::uint32_t ordered_prefix,
    std::span<const BoundOrderingTerm> terms, PhysicalPlanPool* pool = nullptr);

struct NativeCompoundPlan {
  std::size_t first_compound = 0;
  std::vector<PhysicalCompoundNode> compounds;
  std::vector<PhysicalCoreOrderPlan> core_orders;

  [[nodiscard]] static OptimizerExpected<std::optional<NativeCompoundPlan>> Build(
      OptimizerErrorSlot& error_slot, const LogicalQueryView& logical);
};

[[nodiscard]] OptimizerExpected<void> QualifyNativeCoreOrders(
    OptimizerErrorSlot& error_slot, NativeCompoundPlan& native, const BoundQueryView& bound,
    std::span<const std::optional<AggregateCorePlan>> aggregates,
    std::span<const std::optional<NonjoinedCoreAccessAnalysis>> nonjoined,
    std::span<const std::optional<JoinedCoreAccessAnalysis>> joined);

[[nodiscard]] OptimizerExpected<void> ValidatePhysicalPlan(
    OptimizerErrorSlot& error_slot, const LogicalQueryView& logical_plan,
    std::span<const PhysicalNode> nodes, PhysicalNodeId root,
    std::span<const AccessPathCandidate> candidates, std::size_t selected_candidate_index,
    std::span<const PhysicalCoreAccessPlan> core_accesses,
    const NonjoinedCoreAccessAnalysis* root_analysis,
    std::span<const std::optional<AggregateCorePlan>> aggregate_plans = {},
    std::span<const std::optional<NonjoinedCoreAccessAnalysis>> nonjoined_plans = {},
    std::span<const std::optional<JoinedCoreAccessAnalysis>> joined_plans = {},
    std::span<const PhysicalCoreOrderPlan> core_orders = {});

}  // namespace modern_sqlite::optimizer_detail

#endif  // MODERN_SQLITE_SRC_OPTIMIZER_PHYSICAL_PLAN_INTERNAL_HPP_
