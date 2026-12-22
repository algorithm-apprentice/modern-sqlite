#ifndef MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_STATE_HPP_
#define MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_STATE_HPP_

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "aggregate_modifier_lowering.hpp"
#include "modern_sqlite/base/small_vector.hpp"
#include "modern_sqlite/bytecode/program_pool.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "plan_lowerer_mutation_state.hpp"
#include "plan_lowering_internal.hpp"

namespace modern_sqlite::lowering_detail {

template <typename T>
using LoweringResult = lowering_internal::LoweringResult<T>;

class PlanLowerer;

enum class ConstantFactoring : std::uint8_t { Enabled, Disabled };

struct RestoreConstantFactoring {
  ConstantFactoring& mode;
  ConstantFactoring previous;
  ~RestoreConstantFactoring() { mode = previous; }
};

struct DecorrelatedSubqueryBinding {
  BoundQueryId build_query{0};
  HashJoinId hash_join{0};
  RegisterId probe_key_first{0};
  RegisterId build_record_first{0};
  bool hash_join_added = false;
  bool eager_build = false;
};

struct SubqueryCallBinding {
  RegisterId result{0};
  std::optional<OnceId> once_site;
  std::optional<Label> entry;
  std::optional<Label> last;
  std::optional<SubroutineId> subroutine;
  ConstantFactoring factoring = ConstantFactoring::Enabled;
  std::optional<DecorrelatedSubqueryBinding> decorrelated{};
};

enum class ConditionalBranch : std::uint8_t {
  True,
  False,
};

inline constexpr std::size_t kMembershipScratchRegisters = 3;
inline constexpr std::size_t kMaximumLinearMembershipTerms = 2;

using ExpressionRegisterOwner = std::variant<std::monostate, SubroutineId, CoroutineId>;

template <typename Id>
class CompactOptionalBytecodeId final {
  static constexpr std::uint32_t kEmpty = std::numeric_limits<std::uint32_t>::max();

 public:
  constexpr CompactOptionalBytecodeId() noexcept = default;
  constexpr CompactOptionalBytecodeId(std::nullopt_t) noexcept {}
  constexpr CompactOptionalBytecodeId(Id id) noexcept : raw_(id.value()) { assert(raw_ != kEmpty); }
  constexpr CompactOptionalBytecodeId(std::optional<Id> opt) noexcept
      : raw_(opt.has_value() ? opt->value() : kEmpty) {
    assert(!opt.has_value() || raw_ != kEmpty);
  }

  constexpr CompactOptionalBytecodeId& operator=(std::nullopt_t) noexcept {
    raw_ = kEmpty;
    return *this;
  }
  constexpr CompactOptionalBytecodeId& operator=(Id id) noexcept {
    assert(id.value() != kEmpty);
    raw_ = id.value();
    return *this;
  }
  constexpr CompactOptionalBytecodeId& operator=(std::optional<Id> opt) noexcept {
    raw_ = opt.has_value() ? opt->value() : kEmpty;
    assert(!opt.has_value() || raw_ != kEmpty);
    return *this;
  }

  struct ArrowProxy {
    Id id;
    [[nodiscard]] constexpr const Id* operator->() const noexcept { return &id; }
  };

  [[nodiscard]] constexpr bool has_value() const noexcept { return raw_ != kEmpty; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return has_value(); }
  [[nodiscard]] constexpr Id operator*() const noexcept {
    assert(has_value());
    return Id{raw_};
  }
  [[nodiscard]] constexpr ArrowProxy operator->() const noexcept {
    assert(has_value());
    return ArrowProxy{Id{raw_}};
  }
  [[nodiscard]] constexpr Id value() const noexcept {
    assert(has_value());
    return Id{raw_};
  }
  [[nodiscard]] constexpr Id value_or(Id fallback) const noexcept {
    return has_value() ? Id{raw_} : fallback;
  }
  [[nodiscard]] constexpr operator std::optional<Id>() const noexcept {
    return has_value() ? std::optional<Id>{Id{raw_}} : std::nullopt;
  }
  constexpr void reset() noexcept { raw_ = kEmpty; }
  template <typename... Args>
  constexpr Id emplace(Args&&... args) noexcept {
    Id v{std::forward<Args>(args)...};
    assert(v.value() != kEmpty);
    raw_ = v.value();
    return v;
  }

  friend constexpr bool operator==(CompactOptionalBytecodeId lhs,
                                   CompactOptionalBytecodeId rhs) noexcept {
    return lhs.raw_ == rhs.raw_;
  }
  friend constexpr bool operator==(CompactOptionalBytecodeId lhs, std::nullopt_t) noexcept {
    return !lhs.has_value();
  }
  friend constexpr bool operator==(CompactOptionalBytecodeId lhs, Id rhs) noexcept {
    return lhs.has_value() && lhs.raw_ == rhs.value();
  }
  friend constexpr bool operator==(CompactOptionalBytecodeId lhs, std::optional<Id> rhs) noexcept {
    return lhs.has_value() == rhs.has_value() && (!lhs.has_value() || lhs.raw_ == rhs->value());
  }

 private:
  std::uint32_t raw_ = kEmpty;
};
static_assert(sizeof(CompactOptionalBytecodeId<RegisterId>) == 4U);
static_assert(std::is_trivially_copyable_v<CompactOptionalBytecodeId<RegisterId>>);
static_assert(std::is_trivially_destructible_v<CompactOptionalBytecodeId<RegisterId>>);

struct PrivateExpressionRegisters {
  ExpressionRegisterOwner owner{};
  CompactOptionalBytecodeId<RegisterId> home{};
  CompactOptionalBytecodeId<RegisterId> arguments{};
};

struct OnceCallable {
  // Borrows a prepared frame until its private definition has been emitted.
  PlanLowerer* frame;
  SubroutineId subroutine;
  Label entry;
  Label last;
};

struct OnceExpressionSite {
  BoundExpressionId expression;
  RegisterId result;
  OnceId site;
  std::optional<OnceCallable> callable{};
};

enum class OnceEmissionForm : std::uint8_t { Inline, Callable };

struct OnceGenerationTraversal {
  std::vector<OnceExpressionSite>& sites;
  OnceGenerationTraversal* parent = nullptr;
  std::size_t next_site = 0;
  bool replay = false;
  OnceEmissionForm form = OnceEmissionForm::Inline;
};

struct OriginalValuesOnceDefinition {
  const BoundValuesGenerationRoot* root;
  std::vector<OnceExpressionSite> sites{};
  bool emitted = false;
};

struct StatementLoweringState {
  std::size_t next_register = 0;
  bool expression_layout_initialized = false;
  bool write_statement = false;
  compiler_detail::SmallVector<CompactOptionalBytecodeId<RegisterId>, 32U>
      expression_register_blocks;
  ExpressionRegisterOwner expression_register_owner{};
  std::vector<PrivateExpressionRegisters> private_expression_registers;
  std::optional<ProgramBuilder> builder;
  compiler_detail::SmallVector<CompactOptionalBytecodeId<ConstantId>, 32U> literal_constants;
  std::optional<ConstantId> null_constant;
  std::optional<ConstantId> zero_constant;
  std::optional<ConstantId> one_constant;
  std::optional<ConstantId> maximum_integer_constant;
  compiler_detail::SmallVector<SymbolId, 8U> collation_symbols;
  compiler_detail::SmallVector<SymbolId, 8U> function_symbols;
  compiler_detail::SmallVector<SymbolId, 8U> aggregate_function_symbols;
  std::optional<SymbolId> binary_symbol;
  lowering_internal::LoweringErrorSlot error_slot{};
  std::vector<SubqueryCallBinding> subqueries;
  std::vector<std::unique_ptr<PlanLowerer>> query_frames;
  ConstantFactoring constant_factoring = ConstantFactoring::Enabled;
  bool has_function_once_candidates = false;
  std::vector<RegisterId> once_expression_results;
  std::optional<std::map<BoundExpressionId, OriginalValuesOnceDefinition>> original_values_once;
  // Borrows the active logical definition's stack-local traversal.
  OnceGenerationTraversal* once_generation = nullptr;
  RecycledProgramStorage* program_pool = nullptr;
  ProgramVerificationMode verification = ProgramVerificationMode::Full;
};

struct RestoreExpressionRegisterOwner {
  StatementLoweringState& statement;
  ~RestoreExpressionRegisterOwner() { statement.expression_register_owner = std::monostate{}; }
};

enum class ReadPlanKind : std::uint8_t {
  Ordinary,
  Distinct,
  Streaming,
  GlobalAggregate,
  GroupedAggregate,
  NativeCompound,
};

struct EntryConstantLabels {
  Label construction;
  Label body;
};

struct MembershipTarget {
  RelationId relation{0};
  TypeAffinity affinity = TypeAffinity::None;
};

struct MaterializedCursorBinding {
  CursorId cursor{0};
  RelationId relation{0};
  BoundQueryId query{0};
};

struct RecursiveQueueTarget {
  RelationId queue_relation{0};
  std::optional<RelationId> seen_relation{};
  std::span<const BoundRecursiveOrderTerm> order_by{};
  std::optional<RegisterId> enqueue_base{};
};

struct RecursiveRegisters {
  RegisterId row_base{0};
  std::optional<RegisterId> enqueue_base{};
  std::optional<RegisterId> limit_reg{};
  std::optional<RegisterId> offset_reg{};
  std::optional<RegisterId> zero_reg{};
  std::optional<RegisterId> one_reg{};
  std::optional<RegisterId> cmp_reg{};
  std::optional<RegisterId> neg_limit_reg{};
};

struct RecursiveRelations {
  RelationId queue_relation{0};
  std::vector<RelationId> cur_relations{};
  std::optional<RelationId> seen_relation{};
};

struct WindowRegisters {
  std::optional<RegisterId> first_bound{};
  std::uint32_t bound_count = 0;
};

struct WindowResources {
  RelationId input_relation{0};
  WindowId window_id{0};
};

struct HashJoinBuildTarget {
  PlanLowerer* parent = nullptr;
  const PhysicalAutomaticIndexNode* automatic = nullptr;
  HashJoinId hash_join{0};
  RegisterId record_first{0};
  std::size_t source_column_begin = 0;
  std::size_t source_column_count = 0;
};

struct DecorrelatedBuildTarget {
  HashJoinId hash_join{0};
  RegisterId record_first{0};
  const BoundDecorrelatedSubquery* plan = nullptr;
};

struct IndexNullScan {
  RegisterId pass;
  Label second_pass;
  Label exhausted;
  bool nulls_first = false;
  bool like_blob_fallback = false;
};

struct JoinedSourcePlan {
  const PhysicalNode* access = nullptr;
  BoundSourceId source{0};
  const BoundTableSource* declaration = nullptr;
  CompactOptionalBytecodeId<CursorId> cursor{};
  CompactOptionalBytecodeId<CursorId> table_cursor{};
  std::uint32_t table_lookup_pk_count = 0;
  CompactOptionalBytecodeId<RegisterId> access_key_first{};
  std::uint32_t access_key_capacity = 0;
  CompactOptionalBytecodeId<RegisterId> index_null_pass{};
  CompactOptionalBytecodeId<RelationId> in_relation{};
  CompactOptionalBytecodeId<RegisterId> in_key_register{};
  CompactOptionalBytecodeId<RelationId> automatic_relation{};
  CompactOptionalBytecodeId<HashJoinId> hash_join{};
  std::optional<BoundQueryId> hash_join_subquery{};
  CompactOptionalBytecodeId<CursorId> construction_cursor{};
  CompactOptionalBytecodeId<RegisterId> construction_record_first{};
  const PhysicalNestedLoopJoinNode* join = nullptr;
  CompactOptionalBytecodeId<RegisterId> matched{};
  CompactOptionalBytecodeId<RegisterId> replay_mode{};
  CompactOptionalBytecodeId<RegisterId> right_key_first{};
  std::uint32_t right_key_count = 0;
  CompactOptionalBytecodeId<RelationId> right_matches{};
  bool has_unconsumed_on = false;
  bool has_unconsumed_inner_on = false;
  bool has_filter_predicate = false;
};

struct RightJoinContinuation {
  std::size_t depth;
  Label published;
  Label replay_candidate;
  Label replay_done;
  std::optional<Label> replay_exhausted{};
};

struct JoinedLoopFrame {
  const PhysicalRowIdLookupNode* lookup;
  const PhysicalIndexScanNode* index_scan;
  const PhysicalAutomaticIndexNode* automatic;
  const RightJoinContinuation* replay;
  bool reverse;
  bool has_inner;
  bool left;
  bool right;
  bool unique_index_lookup;
  Label row;
  Label done;
  std::optional<Label> advance;
  std::optional<Label> published;
  std::optional<Label> ordered_rejected;
  std::optional<Label> positioned_end;
  std::optional<IndexNullScan> null_scan;
  std::optional<Label> in_loop;
  std::optional<Label> in_advance;
  std::optional<Label> in_done_reset;
};

struct SourceCursorBinding {
  CursorId cursor{0};
  CompactOptionalBytecodeId<CursorFieldId> rowid_field{};
  CompactOptionalBytecodeId<HashJoinId> hash_join{};
  bool is_recursive_working = false;
};

struct AggregateLeafRegister {
  BoundSourceLeafIdentity leaf;
  RegisterId reg;
};

using AggregateLeafRegisterList = compiler_detail::SmallVector<AggregateLeafRegister, 4U>;

struct StreamingCorePlan {
  std::size_t core_index = 0;
  const BoundQueryCore* bound = nullptr;
  const PhysicalNode* leaf = nullptr;
  const PhysicalEmptyNode* empty = nullptr;
  const PhysicalSingleRowNode* single_row = nullptr;
  const PhysicalTableScanNode* table_scan = nullptr;
  const PhysicalRowIdLookupNode* rowid_lookup = nullptr;
  const PhysicalRowIdRangeNode* rowid_range = nullptr;
  const PhysicalIndexScanNode* index_scan = nullptr;
  const PhysicalNestedLoopJoinNode* join = nullptr;
  const PhysicalCoreAccessPlan* access_plan = nullptr;
  compiler_detail::SmallVector<JoinedSourcePlan, 3U> joined_sources{};
  std::span<const PhysicalNode> source_nodes{};
  const PhysicalValuesNode* values = nullptr;
  const PhysicalFilterNode* filter = nullptr;
  const PhysicalAggregateNode* aggregate = nullptr;
  const PhysicalHavingNode* having = nullptr;
  const PhysicalProjectionNode* projection = nullptr;
  const PhysicalDistinctNode* distinct = nullptr;
  CompactOptionalBytecodeId<CursorId> cursor{};
  CompactOptionalBytecodeId<CursorId> index_cursor{};
  std::uint32_t index_lookup_pk_count = 0;
  CompactOptionalBytecodeId<RelationId> in_relation{};
  CompactOptionalBytecodeId<RegisterId> in_key_register{};
  CompactOptionalBytecodeId<RelationId> relation{};
  CompactOptionalBytecodeId<SorterId> group_sorter{};
  CompactOptionalBytecodeId<HashGroupId> group_hash_group{};
  std::span<const BoundExpressionId> global_representative_leaves{};
  compiler_detail::SmallVector<BoundExpressionId, 4U> grouped_retained_leaves{};
  bool global_filtered_controller_defaults = false;
  std::optional<std::size_t> native_scope{};
};

enum class SelectOutputMode : std::uint8_t {
  Streaming,
  Ordered,
};

struct OrderedOutputSink {
  const LogicalCoreOrderLayout* layout;
  std::optional<SorterId> sorter{};
  std::optional<TopNId> top_n{};
  RegisterId record_first{0};
};

struct StreamingOutputSink {};

struct SetRelationOutputSink {
  RelationId target{0};
  std::optional<RelationId> intersect_probe{};
  std::optional<RegisterId> mark_nonempty{};
  bool delete_mode = false;
};

using SelectOutputSink =
    std::variant<StreamingOutputSink, OrderedOutputSink, SetRelationOutputSink>;

struct SelectOutputContext {
  SelectOutputSink sink = StreamingOutputSink{};
  const StreamingCorePlan* core = nullptr;
  std::optional<Label> final_completion{};
  std::optional<CoroutineId> coroutine{};

  [[nodiscard]] SelectOutputMode mode() const noexcept {
    return std::holds_alternative<OrderedOutputSink>(sink) ? SelectOutputMode::Ordered
                                                           : SelectOutputMode::Streaming;
  }

  [[nodiscard]] bool is_ordered() const noexcept {
    return std::holds_alternative<OrderedOutputSink>(sink);
  }

  [[nodiscard]] bool suppresses_limit() const noexcept {
    return std::holds_alternative<OrderedOutputSink>(sink) ||
           std::holds_alternative<SetRelationOutputSink>(sink);
  }
};

struct ActiveAggregateOutput {
  SelectOutputContext output;
  Label stopped;
  Label completion;
};

struct OrderBlockRegisters {
  RegisterId prefix_previous_first{0};
  RegisterId prefix_present{0};
  RegisterId prefix_comparison{0};
  RegisterId encoded_record{0};
};

struct StreamingDistinctRegisters {
  RegisterId previous_first{0};
  RegisterId has_previous{0};
  RegisterId comparison{0};
};

enum class OrderingRuntime : std::uint8_t {
  None,
  Sorter,
  TopN,
};

struct ReadRepresentativeVectors {
  compiler_detail::SmallVector<RegisterId, 2U> grouped_retained_leaf_registers;
  compiler_detail::SmallVector<RegisterId, 2U> grouped_representative_registers;
  AggregateLeafRegisterList grouped_sorted_register_map;
  AggregateLeafRegisterList grouped_representative_register_map;
  std::vector<RegisterId> streaming_global_representative_registers;
  std::vector<RegisterId> streaming_grouped_representative_registers;
  std::vector<RegisterId> streaming_grouped_retained_registers;
  std::vector<RegisterId> global_representative_registers;
  std::vector<AggregateLeafRegister> global_representative_register_map;
};

struct ReadRegisterLayout {
  ReadRegisterLayout() noexcept = default;
  [[nodiscard]] ReadRepresentativeVectors& EnsureOwnedRepVecs() {
    if (rep_vecs == nullptr) {
      owned_rep_vecs = std::make_unique<ReadRepresentativeVectors>();
      rep_vecs = owned_rep_vecs.get();
    }
    return *rep_vecs;
  }
  RegisterId result_block_first{0};
  std::optional<SelectOutputContext> row_destination;
  CompactOptionalBytecodeId<RegisterId> limit_input;
  CompactOptionalBytecodeId<RegisterId> limit_register;
  CompactOptionalBytecodeId<RegisterId> offset_register;
  CompactOptionalBytecodeId<RegisterId> zero_register;
  CompactOptionalBytecodeId<RegisterId> one_register;
  CompactOptionalBytecodeId<RegisterId> comparison_register;
  CompactOptionalBytecodeId<RegisterId> negative_limit_register;
  CompactOptionalBytecodeId<RegisterId> index_key_first;
  std::uint32_t index_key_capacity = 0;
  CompactOptionalBytecodeId<RegisterId> index_null_pass;
  CompactOptionalBytecodeId<RelationId> in_relation;
  CompactOptionalBytecodeId<RegisterId> in_key_register;
  CompactOptionalBytecodeId<RegisterId> index_rowid_register;
  std::uint32_t index_lookup_pk_count = 0;
  std::uint32_t index_lookup_register_capacity = 0;
  std::optional<lowering_internal::RowIdRangeEndRegisters> rowid_range_end;
  CompactOptionalBytecodeId<RegisterId> sorter_record_first;
  CompactOptionalBytecodeId<RegisterId> top_n_bound_register;
  CompactOptionalBytecodeId<RegisterId> maximum_integer_register;
  CompactOptionalBytecodeId<RegisterId> bound_room_register;
  CompactOptionalBytecodeId<RegisterId> ordered_left_first;
  CompactOptionalBytecodeId<RegisterId> ordered_right_first;
  CompactOptionalBytecodeId<RegisterId> ordered_comparison_register;
  CompactOptionalBytecodeId<RegisterId> ordered_predicate_register;
  CompactOptionalBytecodeId<RegisterId> ephemeral_set_has_left;
  CompactOptionalBytecodeId<RegisterId> compound_previous_first;
  CompactOptionalBytecodeId<RegisterId> compound_has_previous;
  CompactOptionalBytecodeId<RegisterId> grouped_current_group_first;
  CompactOptionalBytecodeId<RegisterId> grouped_previous_group_first;
  CompactOptionalBytecodeId<RegisterId> grouped_has_group_register;
  CompactOptionalBytecodeId<RegisterId> grouped_comparison_register;
  CompactOptionalBytecodeId<RegisterId> grouped_sorter_record_first;
  CompactOptionalBytecodeId<RegisterId> grouped_representative_effect_register;
  CompactOptionalBytecodeId<RegisterId> grouped_representative_replace_register;
  CompactOptionalBytecodeId<RegisterId> global_has_representative_row_register;
  CompactOptionalBytecodeId<RegisterId> global_representative_effect_register;
  CompactOptionalBytecodeId<RegisterId> global_representative_replace_register;
  CompactOptionalBytecodeId<RegisterId> global_representative_comparison_register;
  CompactOptionalBytecodeId<RegisterId> global_modifier_seen_row_register;
  ReadRepresentativeVectors* rep_vecs = nullptr;
  std::unique_ptr<ReadRepresentativeVectors> owned_rep_vecs;
  CompactOptionalBytecodeId<CursorId> cursor;
  CompactOptionalBytecodeId<CursorId> index_cursor;
  CompactOptionalBytecodeId<SorterId> sorter;
  CompactOptionalBytecodeId<SorterId> grouped_sorter;
  CompactOptionalBytecodeId<HashGroupId> grouped_hash_group;
  compiler_detail::SmallVector<RegisterId, 4U> grouped_hash_agg_outputs;
  CompactOptionalBytecodeId<TopNId> top_n;
  std::optional<OrderBlockRegisters> order_block_registers;
  CompactOptionalBytecodeId<RecordComparisonId> order_prefix_comparison;
  CompactOptionalBytecodeId<RelationId> distinct_relation;
  std::optional<StreamingDistinctRegisters> distinct_stream_registers;
  CompactOptionalBytecodeId<RecordComparisonId> distinct_comparison;
  CompactOptionalBytecodeId<RecordComparisonId> ordered_comparison;
  CompactOptionalBytecodeId<RecordComparisonId> ordered_full_comparison;
  std::optional<ActiveAggregateOutput> active_aggregate_output{};
  OrderingRuntime ordering_runtime = OrderingRuntime::None;
  lowering_internal::AggregateExpressionSource aggregate_expression_source =
      lowering_internal::AggregateExpressionSource::AccessRow;
  bool grouped_output_phase = false;
  bool global_filtered_controller_defaults = false;
  bool limit_initialized = false;
  bool limit_known_positive = false;
};

struct GroupedOutputOnceDefinition {
  const BoundAggregateProgram* aggregate;
  const ReadRegisterLayout* registers;
  ExpressionRegisterOwner owner;
  ConstantFactoring factoring;
  std::vector<OnceExpressionSite> sites{};
};

struct AggregateLoweringState {
  compiler_detail::SmallVector<std::optional<RegisterId>, 4U> argument_blocks;
  compiler_detail::SmallVector<std::optional<RegisterId>, 4U> result_registers;
  compiler_detail::SmallVector<std::optional<AggregateId>, 4U> descriptors;
  compiler_detail::SmallVector<std::optional<lowering_internal::AggregateModifierRuntime>, 2U>
      modifier_runtimes;
  compiler_detail::SmallVector<BoundExpressionId, 4U> grouped_retained_leaves;
  compiler_detail::SmallVector<CompactOptionalBytecodeId<RegisterId>, 32U>
      grouped_key_expression_registers;
  std::optional<ReadRepresentativeVectors> rep_vecs;
  std::vector<std::unique_ptr<GroupedOutputOnceDefinition>> grouped_output_once_definitions;
};

struct NativeProducer {
  PhysicalNodeId root{0};
  std::optional<PhysicalNodeId> merge{};
  std::size_t source_begin = 0;
  std::size_t source_count = 0;
  std::optional<std::size_t> left{};
  std::optional<std::size_t> right{};
  std::optional<std::size_t> parent{};
  bool has_input_limit = false;
  // Whether this emitter has a Yield edge, not whether its table contains rows.
  bool emits_rows = true;
  bool required = true;
  std::unique_ptr<ReadRegisterLayout> registers{};
  std::optional<Label> entry{};
  ConstantFactoring factoring = ConstantFactoring::Enabled;
};

struct ReadEmissionBinding {
  PlanLowerer* frame;
  ReadRegisterLayout* registers;
  const StreamingCorePlan* core;
  const PhysicalCoreOrderPlan* order;
  lowering_internal::AggregateExpressionSource source;
  bool grouped_output;

  constexpr bool operator==(const ReadEmissionBinding&) const noexcept = default;
};

struct JoinedRowTargets {
  Label rejected;
  std::optional<Label> stopped{};
  std::optional<Label> ordered_rejected{};
};

struct DirectColumnSource {
  CursorId cursor;
  CursorFieldId field;
  bool real_affinity;
};

struct LimitCountdownTargets {
  Label continue_target;
  Label exhausted_target;
};

struct ReadExitSite {
  std::optional<Label> label{};
  std::optional<CursorId> cursor{};
  std::optional<CursorId> index_cursor{};
  std::optional<RelationId> close_relation{};
  bool is_prelimit_closed = false;
};

struct DistinctLimitTargets {
  Label advance;
  Label completion;
};

template <typename Arg>
struct ConsumerRef {
  void* context = nullptr;
  LoweringResult<void> (*invoke)(void*, Arg) = nullptr;
  [[nodiscard]] LoweringResult<void> operator()(Arg arg) const { return invoke(context, arg); }
};

using JoinedRowConsumer = ConsumerRef<const JoinedRowTargets&>;
using StreamingCursorConsumer = ConsumerRef<Label>;

struct JoinedInLoopLabels {
  Label loop;
  Label advance;
  Label done_reset;
  RegisterId key_register;
};

}  // namespace modern_sqlite::lowering_detail

#endif  // MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_STATE_HPP_
