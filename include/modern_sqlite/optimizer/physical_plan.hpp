#ifndef MODERN_SQLITE_OPTIMIZER_PHYSICAL_PLAN_HPP_
#define MODERN_SQLITE_OPTIMIZER_PHYSICAL_PLAN_HPP_

#include <compare>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"

namespace modern_sqlite {

class VirtualTableRegistry;

namespace optimizer_detail {
class PhysicalPlanBuilder;
class PhysicalStatementPlanBuilder;
}  // namespace optimizer_detail

class PhysicalNodeId final {
 public:
  constexpr explicit PhysicalNodeId(std::uint32_t value) noexcept : value_(value) {}

  [[nodiscard]] constexpr std::uint32_t value() const noexcept { return value_; }

  constexpr auto operator<=>(const PhysicalNodeId&) const noexcept = default;

 private:
  std::uint32_t value_;
};

enum class PhysicalAccessKind : std::uint8_t {
  SingleRow,
  Empty,
  TableScan,
  RowIdLookup,
  RowIdRange,
  IndexScan,
  AutomaticIndex,
};

struct OptimizerOptions {
  bool allow_file_backed_automatic_indexes = false;
  bool reverse_unordered_selects = false;
  const VirtualTableRegistry* virtual_tables = nullptr;
  bool publish_access_candidates = true;

  constexpr auto operator<=>(const OptimizerOptions&) const noexcept = default;
};

[[nodiscard]] std::string_view PhysicalAccessKindName(PhysicalAccessKind kind) noexcept;

struct AccessPathCost {
  std::int32_t setup_log_est = 0;
  std::int32_t run_log_est = 0;
  std::int32_t output_log_est = 0;

  constexpr auto operator<=>(const AccessPathCost&) const noexcept = default;
};

struct AccessPathCandidate {
  PhysicalAccessKind kind = PhysicalAccessKind::SingleRow;
  AccessPathCost cost{};
  std::optional<IndexId> index{};
  bool covering = false;
  std::uint32_t equality_term_count = 0;
  std::uint32_t range_bound_count = 0;

  constexpr auto operator<=>(const AccessPathCandidate&) const noexcept = default;
};

enum class PhysicalScanDirection : std::uint8_t {
  Forward,
  Reverse,
};

enum class PhysicalPredicateOrigin : std::uint8_t {
  On,
  Where,
};

struct PhysicalAccessPredicate {
  BoundExpressionId predicate{0};
  std::size_t conjunct_position = 0;
  PhysicalPredicateOrigin origin = PhysicalPredicateOrigin::Where;

  constexpr auto operator<=>(const PhysicalAccessPredicate&) const noexcept = default;
};

struct PhysicalSingleRowNode {
  std::size_t core_index = 0;

  constexpr bool operator==(const PhysicalSingleRowNode&) const noexcept = default;
};

struct PhysicalEmptyNode {
  std::size_t core_index = 0;

  constexpr bool operator==(const PhysicalEmptyNode&) const noexcept = default;
};

struct PhysicalVirtualTablePlan {
  std::string table_name{};
  std::string module_name{};
  bool eponymous = false;
  int idx_num = 0;
  std::string idx_str{};
  std::vector<BoundExpressionId> filter_arguments{};
  bool order_by_consumed = false;
  double estimated_cost = 1'000'000.0;
  std::int64_t estimated_rows = 1'000'000;

  bool operator==(const PhysicalVirtualTablePlan&) const noexcept = default;
};

struct PhysicalTableScanNode {
  std::size_t core_index = 0;
  BoundSourceId source{0};
  BoundSourceKind source_kind = BoundSourceKind::CatalogTable;
  std::optional<TableId> table{};
  std::optional<BoundQueryId> subquery{};
  RootPageId root_page{};
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
  OptionalBox<PhysicalVirtualTablePlan> virtual_table{};

  bool operator==(const PhysicalTableScanNode&) const noexcept = default;
};

struct PhysicalInKeySource {
  std::vector<BoundExpressionId> values{};
  std::optional<BoundQueryId> subquery{};
  TypeAffinity affinity = TypeAffinity::None;
  std::string_view collation_name = "BINARY";

  bool operator==(const PhysicalInKeySource&) const noexcept = default;
  auto operator<=>(const PhysicalInKeySource&) const noexcept = default;
};

struct PhysicalRowIdLookupNode {
  std::size_t core_index = 0;
  BoundSourceId source{0};
  BoundSourceKind source_kind = BoundSourceKind::CatalogTable;
  std::optional<TableId> table{};
  RootPageId root_page{};
  BoundExpressionId key;
  std::optional<PhysicalAccessPredicate> constraint{};
  OptionalBox<PhysicalInKeySource> in_source{};
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;

  bool operator==(const PhysicalRowIdLookupNode&) const noexcept = default;
};

struct PhysicalRangeBound {
  BoundExpressionId key{0};
  BoundExpressionId predicate{0};
  std::size_t conjunct_position = 0;
  PhysicalPredicateOrigin origin = PhysicalPredicateOrigin::Where;
  bool inclusive = false;
  TypeAffinity probe_affinity = TypeAffinity::None;
  OptionalBox<std::string> synthetic_text_key{};

  auto operator<=>(const PhysicalRangeBound&) const noexcept = default;
};

struct PhysicalRowIdRangeNode {
  std::size_t core_index = 0;
  BoundSourceId source{0};
  BoundSourceKind source_kind = BoundSourceKind::CatalogTable;
  std::optional<TableId> table{};
  RootPageId root_page{};
  std::optional<PhysicalRangeBound> lower{};
  std::optional<PhysicalRangeBound> upper{};
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;

  bool operator==(const PhysicalRowIdRangeNode&) const noexcept = default;
};

struct PhysicalIndexEquality {
  ColumnId column{};
  std::size_t conjunct_position = 0;
  std::string_view collation_name = "BINARY";
  OptionalBox<PhysicalInKeySource> in_source{};
  BoundExpressionId key{0};
  BoundExpressionId predicate{0};
  PhysicalPredicateOrigin origin = PhysicalPredicateOrigin::Where;
  TypeAffinity affinity = TypeAffinity::None;
  SortOrder order = SortOrder::Ascending;
  TypeAffinity probe_affinity = TypeAffinity::None;
  TypeAffinity build_key_affinity = TypeAffinity::None;
  bool is_expression = false;
  bool reject_null = true;

  auto operator<=>(const PhysicalIndexEquality&) const noexcept = default;
};

struct PhysicalIndexRange {
  ColumnId column{};
  bool is_expression = false;
  TypeAffinity affinity = TypeAffinity::None;
  std::string_view collation_name = "BINARY";
  SortOrder order = SortOrder::Ascending;
  std::optional<PhysicalRangeBound> lower{};
  std::optional<PhysicalRangeBound> upper{};

  auto operator<=>(const PhysicalIndexRange&) const noexcept = default;
};

struct PhysicalCoveringIndexExpression {
  BoundExpressionId expression{0};
  std::uint32_t field_index = 0;

  constexpr auto operator<=>(const PhysicalCoveringIndexExpression&) const noexcept = default;
};

struct PhysicalIndexScanNode {
  std::size_t core_index = 0;
  TableId table{};
  IndexId index{};
  std::vector<PhysicalIndexEquality> equalities{};
  std::vector<PhysicalCoveringIndexExpression> covering_expressions{};
  OptionalBox<PhysicalIndexRange> range{};
  BoundSourceId source{0};
  RootPageId table_root_page{};
  RootPageId index_root_page{};
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;
  bool covering = false;
  bool two_pass_null_order = false;
  bool like_blob_fallback = false;

  bool operator==(const PhysicalIndexScanNode&) const noexcept = default;
};
static_assert(sizeof(PhysicalIndexScanNode) <= 96U);

struct PhysicalAutomaticRange {
  ColumnId column{0};
  std::string collation_name{};
  TypeAffinity affinity = TypeAffinity::None;
  PhysicalRangeBound lower_bound{};
  PhysicalRangeBound upper_bound{};

  bool operator==(const PhysicalAutomaticRange&) const noexcept = default;
};

struct PhysicalAutomaticIndexNode {
  std::size_t core_index = 0;
  std::vector<PhysicalIndexEquality> equalities{};
  std::vector<ColumnId> covering_columns{};
  std::vector<BoundExpressionId> construction_predicates{};
  OptionalBox<PhysicalAutomaticRange> range{};
  BoundSourceId source{0};
  RootPageId table_root_page{};
  CompactOptionalCatalogId<TableId> table{};
  CompactOptionalBoundId<BoundQueryIdTag> subquery{};
  BoundSourceKind source_kind = BoundSourceKind::CatalogTable;
  PhysicalScanDirection direction = PhysicalScanDirection::Forward;

  bool operator==(const PhysicalAutomaticIndexNode&) const noexcept = default;
};
static_assert(sizeof(PhysicalAutomaticIndexNode) <= 112U);

struct PhysicalGuardNode {
  PhysicalNodeId input;
  std::vector<BoundExpressionId> predicates{};
};

struct PhysicalFilterNode {
  PhysicalNodeId input;
  std::vector<BoundExpressionId> predicates{};
  std::vector<BoundExpressionId> guards{};
  std::vector<BoundSourceId> predicate_sources{};
};

struct PhysicalLimitNode {
  PhysicalNodeId input;
  BoundExpressionId limit;
  std::optional<BoundExpressionId> offset{};
};

struct PhysicalProjectionNode {
  PhysicalNodeId input;
  LogicalNodeId logical_projection;
  std::size_t core_index = 0;
};

enum class PhysicalSortStrategy : std::uint8_t {
  External,
  RuntimeLimit,
};

struct PhysicalSortNode {
  PhysicalNodeId input;
  std::vector<BoundOrderingTerm> terms{};
  std::vector<BoundExpressionId> payload_expressions{};
  std::vector<SortOutputField> output_fields{};
  OrderEvaluationSchedule schedule = OrderEvaluationSchedule::PayloadThenKeys;
  PhysicalSortStrategy strategy = PhysicalSortStrategy::External;
  std::uint32_t ordered_prefix = 0;

  [[nodiscard]] bool input_order_satisfied() const noexcept {
    return !terms.empty() && ordered_prefix == terms.size();
  }
};

struct PhysicalOutputNode {
  PhysicalNodeId input;
  LogicalNodeId logical_output;
};

struct PhysicalValuesNode {
  std::size_t core_index = 0;
};

enum class PhysicalDistinctStrategy : std::uint8_t {
  EphemeralMembership,
  OrderedStream,
};

struct PhysicalDistinctNode {
  PhysicalNodeId input;
  std::size_t core_index = 0;
  std::vector<BoundCollationId> collations{};
  PhysicalDistinctStrategy strategy = PhysicalDistinctStrategy::EphemeralMembership;
};

enum class PhysicalCompoundStrategy : std::uint8_t {
  Concatenate,
  UnionLimitOne,
  OrderedMerge,
  EphemeralSet,
};

struct PhysicalCompoundNode {
  PhysicalNodeId left;
  PhysicalNodeId right;
  CompoundOperator operation = CompoundOperator::Union;
  std::vector<BoundCollationId> collations{};
  std::vector<BoundOrderingTerm> order_by{};
  PhysicalCompoundStrategy strategy = PhysicalCompoundStrategy::Concatenate;
};

struct PhysicalCoreOrderPlan {
  LogicalCoreOrderLayout layout{};
  std::vector<BoundOrderingTerm> terms{};
  std::optional<BoundLimit> syntax_limit{};
  PhysicalSortStrategy strategy = PhysicalSortStrategy::External;
  std::uint32_t ordered_prefix = 0;

  constexpr auto operator<=>(const PhysicalCoreOrderPlan&) const noexcept = default;
};

struct PhysicalAdvancedOrderNode {
  PhysicalNodeId input;
  std::vector<BoundOrderingTerm> terms{};
  bool set_then_order = false;
  PhysicalSortStrategy final_strategy = PhysicalSortStrategy::External;
  std::uint32_t ordered_prefix = 0;

  [[nodiscard]] bool input_order_satisfied() const noexcept {
    return !terms.empty() && ordered_prefix == terms.size();
  }
};

enum class PhysicalAggregateStrategy : std::uint8_t {
  Global,
  IndexedMinMax,
  OrderedGroup,
  SortedGroup,
};

enum class PhysicalMinMaxNullStrategy : std::uint8_t {
  None,
  NonNullFirstWithSingleNullFallback,
};

struct PhysicalMinMaxPlan {
  BoundAggregateInvocationId invocation;
  PhysicalMinMaxNullStrategy null_strategy = PhysicalMinMaxNullStrategy::None;
  bool argument_fixed_by_equality = false;
  std::optional<std::uint32_t> fixed_equality_index{};

  constexpr auto operator<=>(const PhysicalMinMaxPlan&) const noexcept = default;
};

struct PhysicalGroupingOrderTerm {
  std::uint32_t group_term_index = 0;
  SortOrder order = SortOrder::Ascending;
  BoundNullPlacement null_placement = BoundNullPlacement::First;

  constexpr auto operator<=>(const PhysicalGroupingOrderTerm&) const noexcept = default;
};

struct PhysicalAggregateNode {
  PhysicalNodeId input;
  std::size_t core_index = 0;
  PhysicalAggregateStrategy strategy = PhysicalAggregateStrategy::Global;
  std::optional<PhysicalMinMaxPlan> min_max{};
  std::vector<PhysicalGroupingOrderTerm> grouping_order{};
  bool at_most_one_row = false;
};

struct PhysicalHavingNode {
  PhysicalNodeId input;
  std::size_t core_index = 0;
  BoundExpressionId predicate;
};

struct PhysicalJoinPredicatePlacement {
  BoundExpressionId predicate{0};
  std::size_t conjunct_position = 0;
  std::optional<BoundSourceId> source{};
  bool consumed_by_access = false;
  bool outer_on = false;

  constexpr auto operator<=>(const PhysicalJoinPredicatePlacement&) const noexcept = default;
};

struct PhysicalNestedLoopJoinNode {
  PhysicalNodeId left;
  PhysicalNodeId right;
  std::size_t core_index = 0;
  SourceJoinKind join = SourceJoinKind::Cross;
  std::optional<BoundExpressionId> on{};
  std::vector<PhysicalJoinPredicatePlacement> predicates{};
};

struct PhysicalRecursiveNode {
  BoundQueryId base_query{0};
  std::vector<BoundQueryId> step_queries{};
};

struct PhysicalWindowNode {
  BoundQueryId input_query{0};
};

using PhysicalNodePayload =
    std::variant<PhysicalSingleRowNode, PhysicalEmptyNode, PhysicalTableScanNode,
                 PhysicalRowIdLookupNode, PhysicalRowIdRangeNode, PhysicalIndexScanNode,
                 PhysicalGuardNode, PhysicalFilterNode, PhysicalLimitNode, PhysicalProjectionNode,
                 PhysicalSortNode, PhysicalOutputNode, PhysicalValuesNode, PhysicalDistinctNode,
                 PhysicalCompoundNode, PhysicalAdvancedOrderNode, PhysicalAggregateNode,
                 PhysicalHavingNode, PhysicalNestedLoopJoinNode, PhysicalAutomaticIndexNode,
                 PhysicalRecursiveNode, PhysicalWindowNode>;

struct PhysicalNode {
  PhysicalNodePayload payload;
};

enum class PhysicalNodeKind : std::uint8_t {
  SingleRow,
  Empty,
  TableScan,
  RowIdLookup,
  RowIdRange,
  IndexScan,
  Guard,
  Filter,
  Limit,
  Projection,
  Sort,
  Output,
  Values,
  Distinct,
  Compound,
  AdvancedOrder,
  Aggregate,
  Having,
  NestedLoopJoin,
  AutomaticIndex,
  Recursive,
  Window,
};

[[nodiscard]] PhysicalNodeKind PhysicalNodeKindOf(const PhysicalNode& node) noexcept;
[[nodiscard]] std::string_view PhysicalNodeKindName(PhysicalNodeKind kind) noexcept;

enum class OptimizerErrorCode : std::uint8_t {
  InvalidInput,
  UnsupportedFeature,
  InternalInvariant,
};

struct OptimizerError {
  OptimizerErrorCode code = OptimizerErrorCode::InternalInvariant;
  std::string detail{};

  [[nodiscard]] ErrorCode base_error_code() const noexcept;
};

[[nodiscard]] std::string_view OptimizerErrorCodeName(OptimizerErrorCode code) noexcept;

struct PhysicalCoreAccessPlan {
  std::size_t core_index = 0;
  std::vector<AccessPathCandidate> candidates;
  std::size_t selected_candidate = 0;
  std::vector<BoundSourceId> source_order{};
  bool search_limited = false;
  // Orders one invocation of the innermost loop, not the complete joined stream.
  bool ordered_inner_loop = false;
  std::uint64_t outer_on_owners = 0;

  constexpr bool operator==(const PhysicalCoreAccessPlan&) const noexcept = default;
};

struct PhysicalQueryPlan {
  BoundQueryId query{0};
  std::vector<PhysicalNode> nodes;
  std::optional<PhysicalCoreAccessPlan> root_core_access{};
  std::vector<PhysicalCoreAccessPlan> core_accesses;
  std::vector<PhysicalCoreOrderPlan> core_orders;
  PhysicalNodeId root{0};
  bool use_decorrelated = false;
};

class PhysicalPlan final {
 private:
  struct Impl;

 public:
  // Opaque reusable physical-plan allocation detached from any LogicalPlan or OptimizerOptions.
  class RecycledStorage final {
   public:
    RecycledStorage() noexcept;
    RecycledStorage(const RecycledStorage&) = delete;
    RecycledStorage& operator=(const RecycledStorage&) = delete;
    RecycledStorage(RecycledStorage&&) noexcept;
    RecycledStorage& operator=(RecycledStorage&&) noexcept;
    ~RecycledStorage();

    [[nodiscard]] bool empty() const noexcept { return impl_ == nullptr; }
    void Reset() noexcept;

   private:
    friend class PhysicalPlan;
    friend class optimizer_detail::PhysicalPlanBuilder;
    friend std::expected<PhysicalPlan, OptimizerError> OptimizeLogicalPlanReusing(
        RecycledStorage& storage, LogicalPlan logical_plan, OptimizerOptions options);

    explicit RecycledStorage(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_{};
  };

  PhysicalPlan(const PhysicalPlan&) = delete;
  PhysicalPlan& operator=(const PhysicalPlan&) = delete;
  PhysicalPlan(PhysicalPlan&&) noexcept;
  PhysicalPlan& operator=(PhysicalPlan&&) noexcept;
  ~PhysicalPlan();

  void ReleaseForReuse(RecycledStorage& physical_storage,
                       LogicalPlan::RecycledStorage& logical_storage,
                       BoundSelect::RecycledStorage& bound_storage,
                       SyntaxTree::RecycledStorage* syntax_storage = nullptr) && noexcept;

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] const LogicalPlan& logical_plan() const noexcept;
  [[nodiscard]] OptimizerOptions options() const noexcept;
  [[nodiscard]] std::span<const PhysicalNode> nodes() const noexcept;
  [[nodiscard]] const PhysicalNode& node(PhysicalNodeId id) const noexcept;
  [[nodiscard]] PhysicalNodeId root() const noexcept;
  [[nodiscard]] std::span<const AccessPathCandidate> candidates() const noexcept;
  [[nodiscard]] std::optional<std::size_t> selected_candidate_index() const noexcept;
  [[nodiscard]] const AccessPathCandidate* selected_candidate() const noexcept;
  [[nodiscard]] std::span<const PhysicalCoreAccessPlan> core_access_plans() const noexcept;
  [[nodiscard]] std::span<const PhysicalCoreOrderPlan> core_order_plans() const noexcept;
  [[nodiscard]] const PhysicalQueryPlan& query_plan(BoundQueryId id) const noexcept;

 private:
  friend class optimizer_detail::PhysicalPlanBuilder;

  explicit PhysicalPlan(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

class PhysicalQueryView final {
 public:
  explicit PhysicalQueryView(const PhysicalPlan& owner,
                             BoundQueryId query = BoundQueryId{0}) noexcept {
    if (owner.valid()) {
      logical_ = LogicalQueryView{owner.logical_plan(), query};
      options_ = owner.options();
      if (logical_.valid()) {
        query_ = &owner.query_plan(query);
        query_matches_ = query_ != nullptr && logical_.bound_select().query().id == query_->query;
      }
    }
  }

  PhysicalQueryView(LogicalQueryView logical, const PhysicalQueryPlan& query,
                    OptimizerOptions options) noexcept
      : logical_(logical),
        query_(&query),
        options_(options),
        query_matches_(logical_.valid() && logical_.bound_select().query().id == query.query) {}

  [[nodiscard]] bool valid() const noexcept {
    return query_matches_ && query_ != nullptr && logical_.valid();
  }
  [[nodiscard]] LogicalQueryView logical_plan() const noexcept {
    RequireValid();
    return logical_;
  }
  [[nodiscard]] OptimizerOptions options() const noexcept {
    RequireValid();
    return options_;
  }
  [[nodiscard]] std::span<const PhysicalNode> nodes() const noexcept {
    RequireValid();
    return query_->nodes;
  }
  [[nodiscard]] const PhysicalNode& node(PhysicalNodeId id) const noexcept {
    return nodes()[id.value()];
  }
  [[nodiscard]] PhysicalNodeId root() const noexcept {
    RequireValid();
    return query_->root;
  }
  [[nodiscard]] bool use_decorrelated() const noexcept {
    RequireValid();
    return query_->use_decorrelated;
  }
  [[nodiscard]] std::span<const PhysicalCoreOrderPlan> core_order_plans() const noexcept {
    RequireValid();
    return query_->core_orders;
  }
  [[nodiscard]] const PhysicalCoreOrderPlan& core_order_plan(std::size_t core) const noexcept {
    return core_order_plans()[core];
  }
  [[nodiscard]] std::span<const AccessPathCandidate> candidates() const noexcept {
    RequireValid();
    const PhysicalQueryPlan& plan = *query_;
    const PhysicalCoreAccessPlan* root_access =
        !plan.core_accesses.empty()
            ? &plan.core_accesses.front()
            : (plan.root_core_access.has_value() ? &*plan.root_core_access : nullptr);
    return root_access != nullptr && root_access->core_index == 0U
               ? std::span<const AccessPathCandidate>{root_access->candidates}
               : std::span<const AccessPathCandidate>{};
  }
  [[nodiscard]] std::optional<std::size_t> selected_candidate_index() const noexcept {
    const auto plans = core_access_plans();
    return !plans.empty() && plans.front().core_index == 0U && !plans.front().candidates.empty()
               ? std::optional<std::size_t>{plans.front().selected_candidate}
               : std::nullopt;
  }
  [[nodiscard]] const AccessPathCandidate* selected_candidate() const noexcept {
    const auto selected = selected_candidate_index();
    return selected.has_value() ? &candidates()[*selected] : nullptr;
  }
  [[nodiscard]] std::span<const PhysicalCoreAccessPlan> core_access_plans() const noexcept {
    RequireValid();
    const PhysicalQueryPlan& plan = *query_;
    if (!plan.core_accesses.empty()) {
      return plan.core_accesses;
    }
    return plan.root_core_access.has_value()
               ? std::span<const PhysicalCoreAccessPlan>{&*plan.root_core_access, 1U}
               : std::span<const PhysicalCoreAccessPlan>{};
  }

 private:
  void RequireValid() const noexcept {
    if (!valid()) {
      std::terminate();
    }
  }

  LogicalQueryView logical_;
  const PhysicalQueryPlan* query_ = nullptr;
  OptimizerOptions options_{};
  bool query_matches_ = false;
};

using OptimizeLogicalPlanResult = std::expected<PhysicalPlan, OptimizerError>;

[[nodiscard]] OptimizeLogicalPlanResult OptimizeLogicalPlan(LogicalPlan logical_plan,
                                                            OptimizerOptions options = {});

[[nodiscard]] OptimizeLogicalPlanResult OptimizeLogicalPlanReusing(
    PhysicalPlan::RecycledStorage& storage, LogicalPlan logical_plan,
    OptimizerOptions options = {});
struct ExplainQueryPlanRow {
  std::int64_t id = 0;
  std::int64_t parent = 0;
  std::int64_t notused = 0;
  std::string detail{};
};

[[nodiscard]] std::string ExplainPhysicalPlan(const PhysicalPlan& plan);
[[nodiscard]] std::vector<ExplainQueryPlanRow> ExplainQueryPlanRows(const PhysicalPlan& plan);
class PhysicalMutationPlan;
[[nodiscard]] std::vector<ExplainQueryPlanRow> ExplainMutationQueryPlanRows(
    const PhysicalMutationPlan& mutation);

enum class MutationAccessKind : std::uint8_t {
  Empty,
  TableScan,
  RowIdLookup,
  RowIdRange,
};

[[nodiscard]] std::string_view MutationAccessKindName(MutationAccessKind kind) noexcept;

enum class MutationAtomicity : std::uint8_t {
  TransactionScope,
  StatementScope,
};

[[nodiscard]] std::string_view MutationAtomicityName(MutationAtomicity atomicity) noexcept;

struct PhysicalMutationAccess {
  MutationAccessKind kind = MutationAccessKind::TableScan;
  RootPageId root_page{};
  std::optional<BoundExpressionId> key{};
  std::optional<PhysicalRangeBound> lower_bound{};
  std::optional<PhysicalRangeBound> upper_bound{};
  std::vector<BoundExpressionId> guards{};
  std::vector<BoundExpressionId> residuals{};
};

struct PhysicalInsertMutation {
  MutationAtomicity atomicity = MutationAtomicity::StatementScope;
};

struct PhysicalUpdateMutation {
  PhysicalMutationAccess access{};
  MutationAtomicity atomicity = MutationAtomicity::StatementScope;
  bool collect_original_rowids = false;
};

struct PhysicalDeleteMutation {
  PhysicalMutationAccess access{};
  MutationAtomicity atomicity = MutationAtomicity::StatementScope;
  bool collect_original_rowids = false;
};

struct PhysicalCreateTableMutation {
  bool no_op = false;
  MutationAtomicity atomicity = MutationAtomicity::StatementScope;
};

struct PhysicalCreateIndexMutation {
  bool no_op = false;
  MutationAtomicity atomicity = MutationAtomicity::StatementScope;
};

struct PhysicalSchemaDdlMutation {
  bool no_op = false;
  MutationAtomicity atomicity = MutationAtomicity::StatementScope;
};

struct PhysicalAnalyzeMutation {
  bool creates_stat1 = false;
  MutationAtomicity atomicity = MutationAtomicity::StatementScope;
};

using PhysicalMutationPayload =
    std::variant<PhysicalInsertMutation, PhysicalUpdateMutation, PhysicalDeleteMutation,
                 PhysicalCreateTableMutation, PhysicalCreateIndexMutation,
                 PhysicalSchemaDdlMutation, PhysicalAnalyzeMutation>;

class PhysicalMutationPlan final {
 public:
  PhysicalMutationPlan(const PhysicalMutationPlan&) = delete;
  PhysicalMutationPlan& operator=(const PhysicalMutationPlan&) = delete;
  PhysicalMutationPlan(PhysicalMutationPlan&&) noexcept;
  PhysicalMutationPlan& operator=(PhysicalMutationPlan&&) noexcept;
  ~PhysicalMutationPlan();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] const LogicalMutationPlan& logical_plan() const noexcept;
  [[nodiscard]] OptimizerOptions options() const noexcept;
  [[nodiscard]] const PhysicalQueryPlan& query_plan(BoundQueryId id) const noexcept;
  [[nodiscard]] const PhysicalMutationPayload& payload() const noexcept;

 private:
  friend class optimizer_detail::PhysicalStatementPlanBuilder;

  struct Impl;

  explicit PhysicalMutationPlan(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

struct PhysicalCreateTableAsSelectPlan {
  CatalogSnapshotPtr catalog{};
  CatalogVersion required_catalog_version{};
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  std::string table_name{};
  std::string canonical_sql{};
  std::vector<BoundCreateTableAsSelectColumn> columns{};
  std::vector<std::optional<std::string>> parameter_names{};
  std::optional<PhysicalPlan> query_plan{};
  bool no_op = false;

  [[nodiscard]] bool valid() const noexcept {
    return catalog != nullptr && !table_name.empty() &&
           (no_op || (query_plan.has_value() && query_plan->valid()));
  }
};

using PhysicalStatementPlan =
    std::variant<PhysicalPlan, PhysicalMutationPlan, PhysicalCreateTableAsSelectPlan,
                 BoundCreateVirtualTable, BoundDropObject, BoundReindex, BoundPragma,
                 BoundAlterTable, BoundBeginTransaction, BoundCommitTransaction,
                 BoundRollbackTransaction, BoundSavepoint, BoundReleaseSavepoint,
                 BoundRollbackToSavepoint, BoundAttachDatabase, BoundDetachDatabase, BoundVacuum>;

using OptimizeLogicalStatementPlanResult = std::expected<PhysicalStatementPlan, OptimizerError>;

[[nodiscard]] OptimizeLogicalStatementPlanResult OptimizeLogicalStatementPlan(
    LogicalStatementPlan logical_plan, OptimizerOptions options = {});

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_OPTIMIZER_PHYSICAL_PLAN_HPP_
