#ifndef MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "../binder/constant_expression.hpp"
#include "aggregate_modifier_lowering.hpp"
#include "global_aggregate_access.hpp"
#include "grouped_aggregate_lowering.hpp"
#include "modern_sqlite/base/compiler_continuation.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/text/text.hpp"
#include "native_truth.hpp"
#include "plan_lowering_internal.hpp"

namespace modern_sqlite::lowering_detail {

template <typename T>
using LoweringResult = lowering_internal::LoweringResult<T>;

using lowering_internal::AssumeValue;
using lowering_internal::ConvertProgramResult;
using lowering_internal::EmitIndexTableLookup;
using lowering_internal::EmitIndexTraversalEndCheck;
using lowering_internal::EmitIndexTraversalSeek;
using lowering_internal::EmitRowIdTraversalEndCheck;
using lowering_internal::IndexKeyPhase;
using lowering_internal::IndexTraversal;
using lowering_internal::IndexTraversalBound;
using lowering_internal::InternalFailure;
using lowering_internal::ProgramFailure;
using lowering_internal::ResolveIndexTraversal;
using lowering_internal::UnsupportedFailure;

[[nodiscard]] inline bool NamesEqual(std::string_view left, std::string_view right) noexcept {
  return CatalogNamesEqual(left, right);
}

struct NamedSymbol {
  std::string name;
  SymbolId id;
};

enum class ConstantFactoring : std::uint8_t { Enabled, Disabled };

struct RestoreConstantFactoring {
  ConstantFactoring& mode;
  ConstantFactoring previous;
  ~RestoreConstantFactoring() { mode = previous; }
};

struct SubqueryCallBinding {
  RegisterId result{0};
  std::optional<OnceId> once_site;
  std::optional<Label> entry;
  std::optional<Label> last;
  std::optional<SubroutineId> subroutine;
  ConstantFactoring factoring = ConstantFactoring::Enabled;
};

class PlanLowerer;

enum class ConditionalBranch : std::uint8_t {
  True,
  False,
};

inline constexpr std::size_t kMembershipScratchRegisters = 3;
inline constexpr std::size_t kMaximumLinearMembershipTerms = 2;

using ExpressionRegisterOwner = std::variant<std::monostate, SubroutineId, CoroutineId>;

struct PrivateExpressionRegisters {
  ExpressionRegisterOwner owner{};
  std::optional<RegisterId> home{};
  std::optional<RegisterId> arguments{};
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
  std::vector<std::optional<RegisterId>> expression_register_blocks;
  ExpressionRegisterOwner expression_register_owner{};
  std::vector<PrivateExpressionRegisters> private_expression_registers;
  std::optional<ProgramBuilder> builder;
  std::vector<std::optional<ConstantId>> literal_constants;
  std::optional<ConstantId> null_constant;
  std::optional<ConstantId> zero_constant;
  std::optional<ConstantId> one_constant;
  std::optional<ConstantId> maximum_integer_constant;
  std::vector<SymbolId> collation_symbols;
  std::vector<SymbolId> function_symbols;
  std::vector<SymbolId> aggregate_function_symbols;
  std::vector<NamedSymbol> symbol_names;
  std::optional<SymbolId> binary_symbol;
  std::vector<SubqueryCallBinding> subqueries;
  std::vector<std::unique_ptr<PlanLowerer>> query_frames;
  ConstantFactoring constant_factoring = ConstantFactoring::Enabled;
  bool has_function_once_candidates = false;
  std::vector<RegisterId> once_expression_results;
  std::optional<std::map<BoundExpressionId, OriginalValuesOnceDefinition>> original_values_once;
  // Borrows the active logical definition's stack-local traversal.
  OnceGenerationTraversal* once_generation = nullptr;
};

struct RestoreExpressionRegisterOwner {
  StatementLoweringState& statement;
  ~RestoreExpressionRegisterOwner() { statement.expression_register_owner = std::monostate{}; }
};

class PlanLowerer final : private lowering_internal::GlobalAggregateAccessServices,
                          private lowering_internal::GroupedAggregateServices {
 public:
  PlanLowerer(const PlanLowerer&) = delete;

  PlanLowerer& operator=(const PlanLowerer&) = delete;

  PlanLowerer(PlanLowerer&&) = delete;

  PlanLowerer& operator=(PlanLowerer&&) = delete;

  PlanLowerer(const PhysicalPlan& plan, ProgramLimits limits, StatementLoweringState& state,
              BoundQueryId query = BoundQueryId{0}) noexcept;

  PlanLowerer(PhysicalQueryView plan, ProgramLimits limits, StatementLoweringState& state) noexcept;

  PlanLowerer(const PhysicalMutationPlan& plan, ProgramLimits limits,
              StatementLoweringState& state) noexcept;

  [[nodiscard]] LowerPlanResult Run();

 private:
  enum class ReadPlanKind : std::uint8_t {
    Ordinary,
    Distinct,
    Streaming,
    GlobalAggregate,
    GroupedAggregate,
    NativeCompound,
  };

  [[nodiscard]] LoweringResult<void> PrepareReadLayout();

  [[nodiscard]] bool RequiresReadSnapshot() const noexcept;

  [[nodiscard]] const BoundSelect* QueryOwner() const noexcept;

  [[nodiscard]] LoweringResult<bool> PrepareSubqueryFrames();

  [[nodiscard]] LoweringResult<void> PrepareMutationQueries();

  [[nodiscard]] LoweringResult<void> CreateStatementBuilder(CatalogVersion version);

  [[nodiscard]] LowerPlanResult RunRead();

  [[nodiscard]] LoweringResult<void> AddReadDescriptors();

  [[nodiscard]] LoweringResult<void> BuildReadDescriptors();

  [[nodiscard]] LoweringResult<void> EmitReadPlan();

  struct EntryConstantLabels {
    Label construction;
    Label body;
  };

  [[nodiscard]] static bool IsReachedFunctionRoot(const BoundExpression& expression) noexcept;

  [[nodiscard]] LoweringResult<std::optional<EntryConstantLabels>>
  BeginInvocationValueInitialization();

  [[nodiscard]] LoweringResult<void> EmitInvocationValueInitialization(
      const std::optional<EntryConstantLabels>& labels);

  [[nodiscard]] LoweringResult<void> EmitReadSubroutine();

  [[nodiscard]] LoweringResult<void> EmitSubqueryBodies();

  [[nodiscard]] LoweringResult<void> EmitOriginalValuesOnceBody(const OnceExpressionSite& site);

  [[nodiscard]] LoweringResult<void> EmitOriginalValuesOnceBodies();

  template <typename Emitter>
  [[nodiscard]] LoweringResult<void> EmitOnceGeneration(std::vector<OnceExpressionSite>& sites,
                                                        bool replay, OnceEmissionForm form,
                                                        Emitter&& emit) {
    for (auto* active = statement_.once_generation; active != nullptr; active = active->parent) {
      if (&active->sites == &sites) {
        return std::unexpected(InternalFailure("once definition is recursively emitted"));
      }
    }
    OnceGenerationTraversal traversal{
        .sites = sites, .parent = statement_.once_generation, .replay = replay, .form = form};
    struct RestoreTraversal {
      OnceGenerationTraversal*& current;
      OnceGenerationTraversal* previous;
      ~RestoreTraversal() { current = previous; }
    };
    const RestoreTraversal restore{
        .current = statement_.once_generation,
        .previous = std::exchange(statement_.once_generation, &traversal),
    };
    if (auto emitted = emit(); !emitted.has_value()) {
      return emitted;
    }
    if (traversal.next_site != traversal.sites.size()) {
      return std::unexpected(InternalFailure("once generation count differs"));
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> EmitNestedQueryBody();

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

  [[nodiscard]] LoweringResult<void> PrepareWindowLayout();

  [[nodiscard]] LoweringResult<void> EmitWindowMaterialization(PlanLowerer& parent,
                                                               RelationId output_relation);

  [[nodiscard]] LoweringResult<void> EmitQueueQuery(PlanLowerer& parent,
                                                    RecursiveQueueTarget queue_target,
                                                    std::optional<RelationId> working_relation);

  [[nodiscard]] LoweringResult<void> EmitRecursiveMaterialization(PlanLowerer& parent,
                                                                  RelationId output_relation);

  [[nodiscard]] LoweringResult<void> EmitMaterializedQuery(PlanLowerer& parent,
                                                           RelationId relation);

  [[nodiscard]] LoweringResult<void> EmitMembershipQuery(PlanLowerer& parent, RelationId relation,
                                                         TypeAffinity affinity);

  [[nodiscard]] LoweringResult<void> EmitInlineQuery(PlanLowerer& parent);

  [[nodiscard]] LowerPlanResult RunMutation();

  [[nodiscard]] LowerPlanResult RunInsert(const PhysicalInsertMutation& insert);

  [[nodiscard]] LowerPlanResult RunDelete(const PhysicalDeleteMutation& delete_plan);

  [[nodiscard]] LowerPlanResult RunUpdate(const PhysicalUpdateMutation& update);

  [[nodiscard]] LowerPlanResult RunCreateTable(const PhysicalCreateTableMutation& create);

  [[nodiscard]] LowerPlanResult RunCreateIndex(const PhysicalCreateIndexMutation& create);

  [[nodiscard]] LowerPlanResult RunSchemaDdl(const PhysicalSchemaDdlMutation& ddl);

  [[nodiscard]] LowerPlanResult RunAnalyze(const PhysicalAnalyzeMutation& analyze);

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
    std::optional<CursorId> cursor{};
    std::optional<CursorId> table_cursor{};
    std::uint32_t table_lookup_pk_count = 0;
    std::optional<RegisterId> access_key_first{};
    std::uint32_t access_key_capacity = 0;
    std::optional<RegisterId> index_null_pass{};
    std::optional<RelationId> in_relation{};
    std::optional<RegisterId> in_key_register{};
    std::optional<RelationId> automatic_relation{};
    std::optional<CursorId> construction_cursor{};
    std::optional<RegisterId> construction_record_first{};
    const PhysicalNestedLoopJoinNode* join = nullptr;
    std::optional<RegisterId> matched{};
    std::optional<RegisterId> replay_mode{};
    std::optional<RegisterId> right_key_first{};
    std::uint32_t right_key_count = 0;
    std::optional<RelationId> right_matches{};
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
    CursorId cursor;
    std::optional<CursorFieldId> rowid_field{};
  };

  struct AggregateLeafRegister {
    BoundSourceLeafIdentity leaf;
    RegisterId reg;
  };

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
    std::vector<JoinedSourcePlan> joined_sources{};
    std::span<const PhysicalNode> source_nodes{};
    const PhysicalValuesNode* values = nullptr;
    const PhysicalFilterNode* filter = nullptr;
    const PhysicalAggregateNode* aggregate = nullptr;
    const PhysicalHavingNode* having = nullptr;
    const PhysicalProjectionNode* projection = nullptr;
    const PhysicalDistinctNode* distinct = nullptr;
    std::optional<CursorId> cursor{};
    std::optional<CursorId> index_cursor{};
    std::uint32_t index_lookup_pk_count = 0;
    std::optional<RelationId> in_relation{};
    std::optional<RegisterId> in_key_register{};
    std::optional<RelationId> relation{};
    std::optional<SorterId> group_sorter{};
    std::span<const BoundExpressionId> global_representative_leaves{};
    std::vector<BoundExpressionId> grouped_retained_leaves{};
    bool global_filtered_controller_defaults = false;
    std::optional<std::size_t> native_scope{};
  };

  [[nodiscard]] LoweringResult<bool> InspectJoinedAccess(const PhysicalNode& access,
                                                         std::size_t core_index,
                                                         BoundSourceId source);

  enum class SelectOutputMode : std::uint8_t {
    Streaming,
    Ordered,
  };

  [[nodiscard]] LoweringResult<void> EmitProjectionValue(
      BoundExpressionId expression, RegisterId destination,
      SelectOutputMode mode = SelectOutputMode::Streaming);

  struct OrderedOutputSink {
    const LogicalCoreOrderLayout* layout;
    std::optional<SorterId> sorter{};
    std::optional<TopNId> top_n{};
    RegisterId record_first{0};
  };

  struct StreamingOutputSink {};

  using SelectOutputSink = std::variant<StreamingOutputSink, OrderedOutputSink>;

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

  struct ReadRegisterLayout {
    RegisterId result_block_first{0};
    std::optional<SelectOutputContext> row_destination;
    std::optional<RegisterId> limit_input;
    std::optional<RegisterId> limit_register;
    std::optional<RegisterId> offset_register;
    std::optional<RegisterId> zero_register;
    std::optional<RegisterId> one_register;
    std::optional<RegisterId> comparison_register;
    std::optional<RegisterId> negative_limit_register;
    std::optional<RegisterId> index_key_first;
    std::uint32_t index_key_capacity = 0;
    std::optional<RegisterId> index_null_pass;
    std::optional<RelationId> in_relation;
    std::optional<RegisterId> in_key_register;
    std::optional<RegisterId> index_rowid_register;
    std::uint32_t index_lookup_pk_count = 0;
    std::uint32_t index_lookup_register_capacity = 0;
    std::optional<lowering_internal::RowIdRangeEndRegisters> rowid_range_end;
    std::optional<RegisterId> sorter_record_first;
    std::optional<RegisterId> top_n_bound_register;
    std::optional<RegisterId> maximum_integer_register;
    std::optional<RegisterId> bound_room_register;
    std::optional<RegisterId> ordered_left_first;
    std::optional<RegisterId> ordered_right_first;
    std::optional<RegisterId> ordered_comparison_register;
    std::optional<RegisterId> ordered_predicate_register;
    std::optional<RegisterId> compound_previous_first;
    std::optional<RegisterId> compound_has_previous;
    std::optional<RegisterId> grouped_current_group_first;
    std::optional<RegisterId> grouped_previous_group_first;
    std::optional<RegisterId> grouped_has_group_register;
    std::optional<RegisterId> grouped_comparison_register;
    std::optional<RegisterId> grouped_sorter_record_first;
    std::optional<RegisterId> grouped_representative_effect_register;
    std::optional<RegisterId> grouped_representative_replace_register;
    std::vector<RegisterId> grouped_retained_leaf_registers;
    std::vector<RegisterId> grouped_representative_registers;
    std::vector<AggregateLeafRegister> grouped_sorted_register_map;
    std::vector<AggregateLeafRegister> grouped_representative_register_map;
    std::optional<RegisterId> global_has_representative_row_register;
    std::optional<RegisterId> global_representative_effect_register;
    std::optional<RegisterId> global_representative_replace_register;
    std::optional<RegisterId> global_representative_comparison_register;
    std::optional<RegisterId> global_modifier_seen_row_register;
    std::vector<RegisterId> streaming_global_representative_registers;
    std::vector<RegisterId> streaming_grouped_representative_registers;
    std::vector<RegisterId> streaming_grouped_retained_registers;
    std::vector<RegisterId> global_representative_registers;
    std::vector<AggregateLeafRegister> global_representative_register_map;
    std::optional<CursorId> cursor;
    std::optional<CursorId> index_cursor;
    std::optional<SorterId> sorter;
    std::optional<SorterId> grouped_sorter;
    std::optional<TopNId> top_n;
    std::optional<OrderBlockRegisters> order_block_registers;
    std::optional<RecordComparisonId> order_prefix_comparison;
    std::optional<RelationId> distinct_relation;
    std::optional<StreamingDistinctRegisters> distinct_stream_registers;
    std::optional<RecordComparisonId> distinct_comparison;
    std::optional<RecordComparisonId> ordered_comparison;
    std::optional<RecordComparisonId> ordered_full_comparison;
    std::optional<ActiveAggregateOutput> active_aggregate_output{};
    OrderingRuntime ordering_runtime = OrderingRuntime::None;
    lowering_internal::AggregateExpressionSource aggregate_expression_source =
        lowering_internal::AggregateExpressionSource::AccessRow;
    bool grouped_output_phase = false;
    bool global_filtered_controller_defaults = false;
    bool limit_initialized = false;
  };

  struct GroupedOutputOnceDefinition {
    const BoundAggregateProgram* aggregate;
    const ReadRegisterLayout* registers;
    ExpressionRegisterOwner owner;
    ConstantFactoring factoring;
    std::vector<OnceExpressionSite> sites{};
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
    std::optional<ReadRegisterLayout> registers{};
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

  [[nodiscard]] ReadEmissionBinding CurrentReadEmissionBinding() noexcept;

  [[nodiscard]] LoweringResult<void> ApplyReadEmissionBinding(const ReadEmissionBinding& binding);

  struct JoinedRowTargets {
    Label rejected;
    std::optional<Label> stopped{};
    std::optional<Label> ordered_rejected{};
  };

  [[nodiscard]] LoweringResult<void> InspectStreamingPlan();

  [[nodiscard]] LoweringResult<void> InspectDistinctPlan();

  [[nodiscard]] bool ExpressionIsDirectGroupedRepresentative(BoundExpressionId id) const;

  [[nodiscard]] LoweringResult<void> InspectGlobalAggregatePlan();

  [[nodiscard]] LoweringResult<void> InspectGroupedAggregatePlan();

  [[nodiscard]] LoweringResult<void> InspectAggregatePlan();

  [[nodiscard]] LoweringResult<void> InspectPlan();

  [[nodiscard]] LoweringResult<RegisterId> AllocateRegisters(std::size_t count);

  [[nodiscard]] LoweringResult<void> BeginExpressionRegisterLayout();

  [[nodiscard]] LoweringResult<void> FinishRegisterLayout();

  [[nodiscard]] LoweringResult<void> AllocateAggregateInvocationRegisters();

  [[nodiscard]] LoweringResult<void> AllocateQueryAggregateInvocationRegisters();

  [[nodiscard]] LoweringResult<void> AllocateAggregateResultRegisters();

  [[nodiscard]] LoweringResult<void> AllocateGlobalRepresentativeRegisters();

  [[nodiscard]] LoweringResult<void> AllocateGlobalLimitRegisters();

  [[nodiscard]] LoweringResult<void> AllocateIndexAccessRegisters(
      std::size_t key_count, bool table_lookup, bool two_pass_null_order,
      std::uint32_t minimum_lookup_registers = 1U);

  [[nodiscard]] LoweringResult<void> AllocateAccessRegisters(bool nullable_indexed_min_max);

  [[nodiscard]] LoweringResult<void> AllocateStreamingAccessRegisters(
      std::span<const StreamingCorePlan> cores);

  [[nodiscard]] static bool RowIdRangeHasEnd(const PhysicalRowIdRangeNode& range) noexcept;

  [[nodiscard]] bool HasRowIdRangeEndAccess(
      std::span<const StreamingCorePlan> cores) const noexcept;

  [[nodiscard]] LoweringResult<void> AllocateRowIdRangeRegisters(
      std::span<const StreamingCorePlan> cores);

  [[nodiscard]] LoweringResult<void> BuildGlobalAggregateRegisterLayout();

  [[nodiscard]] std::optional<BoundSourceLeafIdentity> AggregateIdentity(
      BoundExpressionId id) const noexcept;

  [[nodiscard]] LoweringResult<void> BuildGroupedRetainedLeaves();

  [[nodiscard]] LoweringResult<void> MapAggregateLeafRegisters(
      std::span<const BoundExpressionId> leaves, std::span<const RegisterId> registers,
      std::vector<AggregateLeafRegister>& mapping);

  [[nodiscard]] bool HasAggregateRepresentativeController() const;

  [[nodiscard]] LoweringResult<void> BuildAggregateModifierRegisterLayout();

  [[nodiscard]] bool HasOrdering() const noexcept;

  [[nodiscard]] bool HasLimit() const noexcept;

  [[nodiscard]] std::span<const BoundOrderingTerm> RequestedOrderTerms() const noexcept;

  [[nodiscard]] std::uint32_t OrderedPrefix() const noexcept;

  [[nodiscard]] bool HasBlockOrdering() const noexcept;

  [[nodiscard]] std::span<const SortOutputField> BlockOutputFields() const noexcept;

  [[nodiscard]] RegisterId BlockRecordFirst() const noexcept;

  [[nodiscard]] SorterId BlockSorter() const noexcept;

  [[nodiscard]] TopNId BlockTopN() const noexcept;

  [[nodiscard]] LoweringResult<void> AllocateOrderBlockRegisters();

  [[nodiscard]] LoweringResult<void> AllocateGroupedOutputRegisters();

  [[nodiscard]] LoweringResult<void> AllocateGroupedLimitRegisters();

  [[nodiscard]] LoweringResult<void> AllocateGroupedStateRegisters();

  [[nodiscard]] LoweringResult<void> AllocateGroupedRepresentativeRegisters();

  [[nodiscard]] LoweringResult<void> AllocateGroupedSortedRegisters();

  void BuildGroupedKeyRegisterMap();

  [[nodiscard]] LoweringResult<void> BuildGroupedAggregateRegisterLayout();

  [[nodiscard]] LoweringResult<void> BuildReadRegisterLayout();

  [[nodiscard]] LoweringResult<void> BuildDistinctRegisterLayout();

  [[nodiscard]] LoweringResult<void> AllocateStreamingCoreRegisters(
      std::span<StreamingCorePlan> cores);

  [[nodiscard]] LoweringResult<void> AllocateStreamingLimitRegisters(bool offset);

  [[nodiscard]] ReadRegisterLayout& NativeRegisters(std::size_t producer) noexcept;

  [[nodiscard]] LoweringResult<std::size_t> NativeBoundaryCore(PhysicalNodeId node,
                                                               bool last) const;

  [[nodiscard]] LoweringResult<void> PrepareNativeProducerScopes();

  [[nodiscard]] LoweringResult<void> BuildNativeRegisterLayout();

  [[nodiscard]] LoweringResult<void> BuildStreamingRegisterLayout();

  [[nodiscard]] LoweringResult<void> AllocateReadConstantRegisters();

  [[nodiscard]] LoweringResult<void> AllocateRegisterPool(std::size_t count,
                                                          std::vector<RegisterId>* output);

  [[nodiscard]] LoweringResult<void> PrepareStreamingAggregateCoreMetadata(StreamingCorePlan* core);

  [[nodiscard]] LoweringResult<void> AllocateStreamingAggregateWorkspace(
      std::span<StreamingCorePlan> cores);

  [[nodiscard]] LoweringResult<void> BuildStreamingAggregateRegisterLayout();

  [[nodiscard]] LoweringResult<void> BuildInsertRegisterLayout();

  [[nodiscard]] LoweringResult<void> AllocateMutationIndexKeyRegisters(
      const BoundMutationTarget& target);

  [[nodiscard]] LoweringResult<void> AllocateSourceSnapshotRegisters();

  [[nodiscard]] LoweringResult<void> BuildDeleteRegisterLayout(
      const PhysicalDeleteMutation& delete_plan);

  [[nodiscard]] LoweringResult<void> BuildUpdateRegisterLayout(
      const PhysicalUpdateMutation& update);

  [[nodiscard]] LoweringResult<void> AddBoundConstants();

  [[nodiscard]] LoweringResult<SymbolId> AddNamedSymbol(std::string_view name);

  [[nodiscard]] LoweringResult<void> AddBoundSymbols();

  [[nodiscard]] LoweringResult<void> AddGlobalAggregateDescriptors();

  [[nodiscard]] LoweringResult<OrderingRecordDescriptor> BuildAggregateDistinctDescriptor(
      const BoundAggregateInvocation& invocation);

  [[nodiscard]] LoweringResult<OrderingRecordDescriptor> BuildAggregateOrderDescriptor(
      const BoundAggregateInvocation& invocation, std::uint32_t order_key_count,
      std::uint32_t record_field_count);

  [[nodiscard]] LoweringResult<void> AddAggregateModifierDescriptors();

  [[nodiscard]] LoweringResult<void> AddGroupedAggregateDescriptors();

  static void AppendOrderingColumn(std::vector<OrderingColumnMetadata>& columns,
                                   OrderingColumnMetadata column);

  static void AppendOrderingColumn(std::vector<RecordComparisonColumnMetadata>& columns,
                                   OrderingColumnMetadata column);

  [[nodiscard]] LoweringResult<OrderingColumnMetadata> OrderingColumnFor(
      BoundCollationId collation, SortOrder order, BoundNullPlacement nulls) const;

  template <typename Column>
  [[nodiscard]] LoweringResult<void> AppendOrderKeyColumns(std::span<const BoundOrderingTerm> terms,
                                                           std::vector<Column>& columns) {
    for (const BoundOrderingTerm& term : terms) {
      auto column = OrderingColumnFor(term.collation, term.order, term.null_placement);
      if (!column.has_value()) {
        return std::unexpected(std::move(column.error()));
      }
      AppendOrderingColumn(columns, *column);
    }
    return {};
  }

  [[nodiscard]] LoweringResult<OrderingRecordDescriptor> BuildOrderKeyDescriptor(
      std::span<const BoundOrderingTerm> terms, std::size_t payload_count);

  [[nodiscard]] LoweringResult<OrderingRecordDescriptor> BuildOrderingDescriptor();

  [[nodiscard]] LoweringResult<void> AddOrderBlockComparison();

  [[nodiscard]] LoweringResult<void> AddOrderingDescriptors();

  [[nodiscard]] LoweringResult<void> AddNativeReadDescriptors();

  [[nodiscard]] LoweringResult<void> AddDistinctDescriptors();

  [[nodiscard]] LoweringResult<void> AddStreamingCursorDescriptor(StreamingCorePlan& core,
                                                                  const BoundSelectCore& select);

  [[nodiscard]] LoweringResult<void> AddRightJoinDescriptor(JoinedSourcePlan& source,
                                                            const BoundTableSource& bound_source);

  [[nodiscard]] LoweringResult<void> AddStreamingDescriptors();

  [[nodiscard]] LoweringResult<void> AddStreamingAggregateDescriptors();

  [[nodiscard]] LoweringResult<SymbolId> SymbolForName(std::string_view name);

  [[nodiscard]] LoweringResult<CursorFieldSource> CatalogFieldSource(const CatalogColumn& column,
                                                                     std::uint32_t record_field);

  [[nodiscard]] LoweringResult<CursorFieldSource> CatalogFieldSource(const CatalogTable& table,
                                                                     ColumnId column);

  [[nodiscard]] LoweringResult<void> MapCoveringSourceFields(
      BoundSourceId owner, const CatalogTable& table,
      std::span<std::optional<std::uint32_t>> field_by_column,
      std::optional<CursorFieldId> rowid_field);

  [[nodiscard]] LoweringResult<void> AddAutomaticIndexDescriptors(
      JoinedSourcePlan& source, const PhysicalAutomaticIndexNode& automatic);

  [[nodiscard]] LoweringResult<void> AddCursorDescriptor();

  [[nodiscard]] LoweringResult<void> PublishSourceCursor(BoundSourceId source, CursorId cursor,
                                                         std::optional<CursorFieldId> rowid_field);

  [[nodiscard]] LoweringResult<SourceCursorBinding> SourceCursor(BoundSourceId source) const;

  [[nodiscard]] static MutationResultMetadata BuildMutationResultMetadata(
      const BoundMutationTarget& target, const CatalogSnapshot* catalog,
      bool publishes_last_insert_rowid);

  [[nodiscard]] LoweringResult<void> AddMutationReadCursorDescriptor(
      const BoundMutationTarget& target, const CatalogSnapshot& catalog);

  [[nodiscard]] LoweringResult<void> AddMutationWriteCursorDescriptor(
      const BoundMutationTarget& target, std::vector<std::optional<ConstantId>>* default_constants);

  [[nodiscard]] LoweringResult<void> AddMutationIndexWriteCursorDescriptors(
      const BoundMutationTarget& target, const BoundUpdate* update = nullptr,
      bool include_all_for_replace = false);

  [[nodiscard]] LoweringResult<WriteCursorId> AddSchemaWriteCursorDescriptor(
      std::uint16_t database_index = kMainDatabaseIndex);

  [[nodiscard]] LoweringResult<void> AddCreateIndexDescriptors();

  [[nodiscard]] LoweringResult<void> AddAnalyzeDescriptors(const PhysicalAnalyzeMutation& analyze);

  template <typename Input>
  [[nodiscard]] static std::optional<BoundExpressionId> EffectiveMutationExpression(
      std::span<const Input> inputs, BoundMutationField field) noexcept {
    const auto found = std::ranges::find_if(
        inputs, [&](const Input& input) { return input.effective && input.target == field; });
    return found != inputs.end() ? std::optional{found->expression} : std::nullopt;
  }

  [[nodiscard]] static std::optional<std::uint32_t> TargetColumnIndex(
      const BoundMutationTarget& target, ColumnId column) noexcept;

  [[nodiscard]] static LoweringResult<bool> UpdateAffectsIndex(const BoundUpdate& update,
                                                               const BoundIndexMaintenance& index);

  [[nodiscard]] LoweringResult<ConstantId> AddConstant(SqlValue value);

  [[nodiscard]] LoweringResult<ConstantId> MaterializeLiteralConstant(
      const BoundLiteralTokenExpression& literal, SourceSpan span, bool negative = false);

  [[nodiscard]] LoweringResult<ConstantId> EnsureNullConstant();

  [[nodiscard]] LoweringResult<ConstantId> EnsureZeroConstant();

  [[nodiscard]] LoweringResult<ConstantId> EnsureOneConstant();

  [[nodiscard]] LoweringResult<ConstantId> EnsureMaximumIntegerConstant();

  [[nodiscard]] LoweringResult<SymbolId> EnsureBinarySymbol() override;

  [[nodiscard]] const MaterializedCursorBinding* FindMaterializedCursor(
      CursorId cursor) const noexcept;

  [[nodiscard]] LoweringResult<void> EmitOpenReadCursor(CursorId cursor) override;

  [[nodiscard]] LoweringResult<void> EmitCloseReadCursor(CursorId cursor) override;

  [[nodiscard]] LoweringResult<void> Append(Instruction instruction);

  [[nodiscard]] LoweringResult<Label> CreateLabel();

  [[nodiscard]] LoweringResult<void> BindLabel(Label label);

  [[nodiscard]] LoweringResult<void> EmitJump(Label target);

  [[nodiscard]] LoweringResult<void> EmitJumpIf(RegisterId input, JumpCondition condition,
                                                Label target);

  enum class ExpressionRegisterUse : std::uint8_t { Home, Arguments };

  [[nodiscard]] static std::optional<std::size_t> ExpressionArgumentCount(
      const BoundExpression& expression) noexcept;

  [[nodiscard]] LoweringResult<void> BeginPrivateExpressionScope(ExpressionRegisterOwner owner);

  [[nodiscard]] LoweringResult<RegisterId> AllocateExpressionRegisters(std::size_t count);

  [[nodiscard]] LoweringResult<RegisterId> EnsureExpressionRegister(
      std::optional<RegisterId>& destination, std::size_t count);

  [[nodiscard]] LoweringResult<RegisterId> ExpressionRegister(BoundExpressionId id,
                                                              ExpressionRegisterUse use);

  [[nodiscard]] LoweringResult<RegisterId> Home(BoundExpressionId id) override;

  [[nodiscard]] LoweringResult<RegisterId> ArgumentBlock(BoundExpressionId id);

  [[nodiscard]] LoweringResult<void> EmitSubqueryValue(BoundQueryId query, RegisterId destination);

  [[nodiscard]] LoweringResult<void> EmitSubroutineValue(SubroutineId subroutine, RegisterId result,
                                                         RegisterId destination);

  [[nodiscard]] const BoundExpression& Expression(BoundExpressionId id) const noexcept;

  [[nodiscard]] LoweringResult<SymbolId> CollationSymbol(BoundCollationId id) const;

  [[nodiscard]] LoweringResult<SymbolId> FunctionSymbol(BoundFunctionId id) const;

  [[nodiscard]] static UnaryOperation ToUnaryOperation(BoundUnaryOperation operation);

  [[nodiscard]] static BinaryOperation ToBinaryOperation(BoundBinaryOperation operation);

  [[nodiscard]] std::expected<bool, PlanLoweringErrorCode> HasEffectiveOuterOnOrigin(
      BoundExpressionId id) const;

  [[nodiscard]] std::expected<BoundTruthHint, PlanLoweringErrorCode> NativeTruthHint(
      BoundExpressionId id) const;

  [[nodiscard]] std::expected<bool, PlanLoweringErrorCode> IsConstantNotJoin(
      BoundExpressionId id) const;

  [[nodiscard]] static LoweringResult<void> NativeOriginFailure(PlanLoweringErrorCode code);

  [[nodiscard]] std::expected<std::optional<BoundExpressionId>, PlanLoweringErrorCode>
  SimplifiedLogicalOperand(const BoundBinaryExpression& binary) const;

  [[nodiscard]] bool ExpressionHasSubqueryFlag(BoundExpressionId id) const;

  [[nodiscard]] std::optional<BoundExpressionId> NumericLiteralOperand(BoundExpressionId id) const;

  [[nodiscard]] const BoundTableSource* FindSource(BoundSourceId source) const noexcept;

  [[nodiscard]] bool SourceCanBeNullExtended(BoundSourceId source) const noexcept;

  [[nodiscard]] bool ExpressionMayBeNull(BoundExpressionId id) const noexcept;

  [[nodiscard]] LoweringResult<void> EmitRegisterBranch(RegisterId value, Label target,
                                                        ConditionalBranch branch,
                                                        bool jump_on_null);

  [[nodiscard]] LoweringResult<void> EmitConditionalBranch(BoundExpressionId id, Label target,
                                                           ConditionalBranch branch,
                                                           bool jump_on_null);

  [[nodiscard]] LoweringResult<void> FinishTruthTest(RegisterId operand,
                                                     const BoundTruthTestExpression& truth_test,
                                                     RegisterId destination);

  [[nodiscard]] static LoweringResult<void> RejectConditionalValue();

  [[nodiscard]] static LoweringResult<void> PropagateEmissionFailure(PlanLoweringError&& error);

  [[nodiscard]] LoweringResult<void> FinishConditionalArm(Label end, Label next);

  [[nodiscard]] LoweringResult<void> FinishConditionalNull(RegisterId destination, Label end);

  [[nodiscard]] std::optional<RegisterId> RetainedAggregateRegister(
      const BoundSourceLeafIdentity& identity) const noexcept;

  [[nodiscard]] std::optional<RegisterId> GroupedColumnRegister(
      BoundSourceColumnId column) const noexcept;

  [[nodiscard]] std::optional<RegisterId> GroupedRowIdRegister(BoundSourceId source) const noexcept;

  [[nodiscard]] LoweringResult<void> EmitCursorFieldValue(CursorId cursor, CursorFieldId field,
                                                          RegisterId destination,
                                                          bool real_affinity = false);

  struct DirectColumnSource {
    CursorId cursor;
    CursorFieldId field;
    bool real_affinity;
  };

  [[nodiscard]] LoweringResult<std::optional<DirectColumnSource>> FindDirectColumnSource(
      const BoundColumnExpression& column);

  [[nodiscard]] LoweringResult<void> EmitColumnValue(const BoundColumnExpression& column,
                                                     RegisterId destination);

  [[nodiscard]] LoweringResult<void> EmitCursorRowIdValue(BoundSourceId source,
                                                          RegisterId destination);

  [[nodiscard]] LoweringResult<void> EmitRowIdValue(const BoundRowIdExpression& rowid,
                                                    RegisterId destination);

  [[nodiscard]] LoweringResult<PlanLowerer*> SourceFrame(const BoundSourceLeafIdentity& identity);

  [[nodiscard]] LoweringResult<PlanLowerer*> QueryFrame(BoundQueryId query);

  [[nodiscard]] LoweringResult<void> EmitAggregateResult(const BoundAggregateCallExpression& call,
                                                         RegisterId destination);

  [[nodiscard]] LoweringResult<void> EmitLogicalCoercion(RegisterId input, RegisterId destination);

  [[nodiscard]] LoweringResult<void> EmitBinaryResult(BinaryOperation operation,
                                                      const std::array<RegisterId, 2>& operands,
                                                      RegisterId destination);

  [[nodiscard]] LoweringResult<void> EmitComparisonResult(
      const BoundComparisonExpression& comparison, const std::array<RegisterId, 2>& operands,
      RegisterId destination);

  using ExpressionEmitter = LoweringResult<void> (PlanLowerer::*)(BoundExpressionId, RegisterId);

  enum class EmissionPhase : std::uint8_t {
    Enter,
    ReachedOnceValue,
    UnaryOperand,
    GeneralUnaryOperand,
    CastOperand,
    AffinityOperand,
    RaiseMessage,
    BetweenOperand,
    BetweenLow,
    BetweenHigh,
    CaseBase,
    CaseWhen,
    CaseThen,
    CaseElse,
    BinaryLeft,
    BinaryRight,
    LogicalCoercion,
    QueryLogicalFirst,
    QueryLogicalSecond,
    ScalarArgument,
    CoalesceArgument,
    ConditionalTest,
    ConditionalValue,
    ConditionalDefault,
    BranchValue,
    BranchSecond,
    BranchComplete,
    BranchOpposite,
    BranchBindLocal,
    ComparisonLeft,
    ComparisonRight,
    TruthOperand,
    BranchComparisonFirst,
    BranchComparisonSecond,
    MembershipBuildValue,
    MembershipOperand,
    MembershipLinearValue,
    MembershipValueResult,
    MembershipBranchResult,
  };

  struct MembershipTargets {
    Label matched;
    Label missing;
    Label unknown;
  };

  enum class ValueDestination : std::uint8_t {
    Fixed,
    Preferred,
  };

  struct EmissionRequest {
    BoundExpressionId expression{0};
    RegisterId output{0};
    ValueDestination destination = ValueDestination::Fixed;
    ConstantFactoring factoring = ConstantFactoring::Enabled;
    std::optional<Label> target{};
    ConditionalBranch branch = ConditionalBranch::False;
    bool jump_on_null = false;
    std::optional<MembershipTargets> membership{};
  };

  struct EmissionFrame {
    EmissionRequest request;
    EmissionPhase phase = EmissionPhase::Enter;
    std::size_t next_argument = 0;
    RegisterId first_argument{0};
    SymbolId function{0};
    SymbolId collation{0};
    BoundExpressionId other{0};
    std::optional<Label> end{};
    std::optional<Label> next{};
    std::optional<Label> skipped{};
    std::optional<Label> local{};
    bool first_null_edge = false;
    bool right_first = false;
    bool close_membership_relation = false;
    RegisterId value_register{0};
    RegisterId null_register{0};
    std::optional<RelationId> relation{};
    ConstantId one{0};
    ConstantId zero{0};
    ConstantId null{0};
  };

  struct EmissionComplete {
    std::optional<RegisterId> value{};
  };

  using EmissionStep = std::variant<EmissionComplete, EmissionRequest>;

  using EmissionStepResult = LoweringResult<EmissionStep>;

  [[nodiscard]] static EmissionStepResult CompleteEmission(
      LoweringResult<void> emitted = {}, std::optional<RegisterId> value = std::nullopt);

  [[nodiscard]] static EmissionStepResult CompleteValueEmission(RegisterId output,
                                                                LoweringResult<void> emitted = {});

  [[nodiscard]] EmissionStepResult DescendValue(
      BoundExpressionId id, RegisterId output,
      ValueDestination destination = ValueDestination::Fixed,
      std::optional<ConstantFactoring> factoring = std::nullopt);

  [[nodiscard]] EmissionStepResult DescendPreferred(BoundExpressionId id);

  [[nodiscard]] EmissionStepResult DescendBranch(BoundExpressionId id, Label target,
                                                 ConditionalBranch branch, bool jump_on_null);

  [[nodiscard]] EmissionStepResult DescendMembership(BoundExpressionId id, Label matched,
                                                     Label missing, Label unknown);

  [[nodiscard]] LoweringResult<void> EmitExpressionLoop(BoundExpressionId id,
                                                        RegisterId destination);

  [[nodiscard]] LoweringResult<void> EmitOperationLoop(EmissionRequest request);

  [[nodiscard]] LoweringResult<OnceExpressionSite> AllocateReachedOnceSite(
      BoundExpressionId expression);

  [[nodiscard]] EmissionStepResult BeginReachedOnceEmission(EmissionFrame& frame);

  [[nodiscard]] LoweringResult<void> EmitNegativeNumericLiteral(const EmissionRequest& request,
                                                                BoundExpressionId operand);

  [[nodiscard]] EmissionStepResult BeginValueEmission(EmissionFrame& frame);

  [[nodiscard]] EmissionStepResult BeginScalarEmission(EmissionFrame& frame,
                                                       const BoundScalarCallExpression& call);

  [[nodiscard]] EmissionStepResult NextScalarArgument(EmissionFrame& frame,
                                                      const BoundScalarCallExpression& call);

  [[nodiscard]] EmissionStepResult NextCaseEmission(EmissionFrame& frame,
                                                    const BoundCaseExpression& case_expr);

  [[nodiscard]] EmissionStepResult NextConditionalEmission(
      EmissionFrame& frame, const BoundConditionalExpression& conditional);

  [[nodiscard]] EmissionStepResult BeginBranchEmission(EmissionFrame& frame);

  [[nodiscard]] EmissionStepResult BeginMembershipEmission(EmissionFrame& frame);

  [[nodiscard]] EmissionStepResult NextMembershipBuild(EmissionFrame& frame,
                                                       const BoundInExpression& membership);

  [[nodiscard]] EmissionStepResult NextLinearMembership(EmissionFrame& frame,
                                                        const BoundInExpression& membership);

  [[nodiscard]] EmissionStepResult EmitLeafBranch(EmissionFrame& frame, ExpressionEmitter emitter);

  [[nodiscard]] EmissionStepResult BeginComparisonBranchEmission(
      EmissionFrame& frame, const BoundComparisonExpression& comparison);

  [[nodiscard]] EmissionStepResult ResumeEmission(EmissionFrame& frame,
                                                  std::optional<RegisterId> child_value);

  [[nodiscard]] EmissionStepResult FinishMembershipValue(EmissionFrame& frame);

  [[nodiscard]] EmissionStepResult FinishQueryLogicalEmission(EmissionFrame& frame,
                                                              RegisterId second);

  [[nodiscard]] LoweringResult<void> EmitExpression(BoundExpressionId id,
                                                    RegisterId destination) override;

  [[nodiscard]] LoweringResult<RegisterId> EmitExpressionAtHome(BoundExpressionId id);

  [[nodiscard]] ExpressionEmitter SelectExpressionEmitter(BoundExpressionId id) const;

  [[nodiscard]] LoweringResult<void> EmitInvalidExpression(BoundExpressionId, RegisterId);

  [[nodiscard]] LoweringResult<void> EmitUnsupportedExpression(BoundExpressionId, RegisterId);

  [[nodiscard]] LoweringResult<void> EmitRepresentativeExpression(BoundExpressionId id,
                                                                  RegisterId destination);

  [[nodiscard]] LoweringResult<void> EmitCoveringIndexExpression(BoundExpressionId id,
                                                                 RegisterId destination);

  template <typename Payload>
  [[nodiscard]] LoweringResult<void> EmitExpressionPayload(BoundExpressionId id,
                                                           RegisterId destination) {
    const auto& payload = std::get<Payload>(Expression(id).payload);
    if constexpr (std::is_same_v<Payload, BoundLiteralExpression> ||
                  std::is_same_v<Payload, BoundLiteralTokenExpression>) {
      if constexpr (std::is_same_v<Payload, BoundLiteralTokenExpression>) {
        if (!literal_constants_[id.value()].has_value()) {
          auto constant = MaterializeLiteralConstant(payload, Expression(id).span);
          if (!constant.has_value()) {
            return std::unexpected(std::move(constant.error()));
          }
          literal_constants_[id.value()] = *constant;
        }
      }
      const std::optional<ConstantId>& constant = literal_constants_[id.value()];
      if (!constant.has_value()) {
        return std::unexpected(InternalFailure("bound literal has no bytecode constant"));
      }
      return Append(LoadConstantInstruction{
          .constant = AssumeValue(constant),
          .output = destination,
      });
    } else if constexpr (std::is_same_v<Payload, BoundParameterExpression>) {
      return Append(LoadParameterInstruction{
          .parameter = ParameterId{payload.parameter.value()},
          .output = destination,
      });
    } else if constexpr (std::is_same_v<Payload, BoundCurrentTimeExpression>) {
      const CurrentTimeKind kind =
          payload.kind == LiteralKind::CurrentDate
              ? CurrentTimeKind::Date
              : (payload.kind == LiteralKind::CurrentTime ? CurrentTimeKind::Time
                                                          : CurrentTimeKind::Timestamp);
      return Append(CurrentTimeInstruction{.kind = kind, .output = destination});
    } else if constexpr (std::is_same_v<Payload, BoundColumnExpression>) {
      return EmitColumnValue(payload, destination);
    } else if constexpr (std::is_same_v<Payload, BoundRowIdExpression>) {
      return EmitRowIdValue(payload, destination);
    } else if constexpr (std::is_same_v<Payload, BoundAggregateCallExpression>) {
      return EmitAggregateResult(payload, destination);
    } else if constexpr (std::is_same_v<Payload, BoundSubqueryExpression>) {
      return EmitSubqueryValue(payload.query, destination);
    } else {
      return EmitUnsupportedExpression(id, destination);
    }
  }

  struct RestoreAggregateContext {
    PlanLowerer& lowerer;
    lowering_internal::AggregateExpressionSource previous_source;
    std::optional<bool> previous_output_phase{};
    ~RestoreAggregateContext() {
      lowerer.read_registers_->aggregate_expression_source = previous_source;
      if (previous_output_phase.has_value()) {
        lowerer.read_registers_->grouped_output_phase = *previous_output_phase;
      }
    }
  };

  [[nodiscard]] LoweringResult<void> EmitAggregateExpression(
      BoundExpressionId id, RegisterId destination,
      lowering_internal::AggregateExpressionSource source) override;

  [[nodiscard]] LoweringResult<void> EmitAggregatePredicate(
      BoundExpressionId id, Label rejected,
      lowering_internal::AggregateExpressionSource source) override;

  [[nodiscard]] LoweringResult<void> OpenGroupedAggregateInvocations() override;

  [[nodiscard]] LoweringResult<void> StepGroupedAggregateInvocations(
      lowering_internal::AggregateExpressionSource source, bool first_row) override;

  [[nodiscard]] LoweringResult<void> FinalizeGroupedAggregateInvocations() override;

  [[nodiscard]] LoweringResult<void> ResetGroupedAggregateInvocations() override;

  [[nodiscard]] LoweringResult<void> CloseGroupedAggregateInvocations() override;

  [[nodiscard]] LoweringResult<void> EmitPredicate(BoundExpressionId predicate, Label false_target);

  [[nodiscard]] LoweringResult<void> EmitReadConstantInitialization();

  [[nodiscard]] LoweringResult<void> EmitLimitInitialization(
      std::optional<Label> completion) override;

  [[nodiscard]] LoweringResult<void> EmitGuards(std::optional<Label> completion);

  [[nodiscard]] LoweringResult<void> EmitFilters(Label rejected) override;

  [[nodiscard]] LoweringResult<void> EmitGlobalAggregateGuards(Label empty_input) override;

  [[nodiscard]] LoweringResult<void> InitializeGlobalRepresentatives();

  [[nodiscard]] LoweringResult<void> CaptureGlobalRepresentatives();

  [[nodiscard]] LoweringResult<void> OpenGlobalAggregates() override;

  [[nodiscard]] LoweringResult<void> StepGlobalAggregates() override;

  [[nodiscard]] LoweringResult<void> StepIndexedMinMaxAggregate(
      BoundAggregateInvocationId invocation_id, RegisterId argument) override;

  [[nodiscard]] LoweringResult<void> UpdateGlobalRepresentative();

  [[nodiscard]] LoweringResult<void> FinalizeAndCloseGlobalAggregates();

  [[nodiscard]] LoweringResult<void> EmitGlobalAggregateOffset(Label rejected);

  [[nodiscard]] LoweringResult<void> EmitAggregateCoreProjection();

  [[nodiscard]] LoweringResult<void> EmitActiveAggregateOutput(Label rejected, Label stopped);

  [[nodiscard]] LoweringResult<void> EmitGlobalAggregateProjection();

  [[nodiscard]] LoweringResult<void> EmitGlobalAggregateCompletion() override;

  [[nodiscard]] LoweringResult<void> EmitGlobalAggregateEarlyStopCompletion() override;

  [[nodiscard]] LoweringResult<void> EmitGroupedAggregateProjection();

  [[nodiscard]] LoweringResult<void> EmitCompletedGroupedAggregate(
      lowering_internal::GroupedCompletionTargets targets) override;

  [[nodiscard]] LoweringResult<void> EmitCompletedGroupedAggregateBody(
      lowering_internal::GroupedCompletionTargets targets);

  [[nodiscard]] LoweringResult<void> EmitGroupedOutputCompletion() override;

  [[nodiscard]] LoweringResult<void> EmitGroupedEarlyStopCompletion(
      bool source_row_active) override;

  [[nodiscard]] LoweringResult<void> EmitDistinctGuards(std::optional<Label> completion);

  [[nodiscard]] LoweringResult<void> EmitOffset(Label skipped, bool ordered_drain = false);

  struct LimitCountdownTargets {
    Label continue_target;
    Label exhausted_target;
  };

  [[nodiscard]] LoweringResult<void> EmitLimitCountdown(LimitCountdownTargets targets);

  [[nodiscard]] LoweringResult<void> InitializeOrderBlock();

  [[nodiscard]] LoweringResult<void> EmitOrderBlockDrain();

  [[nodiscard]] LoweringResult<void> CloseOrderBlock();

  [[nodiscard]] LoweringResult<void> CloseOrderBlockSources();

  [[nodiscard]] LoweringResult<void> ResetOrderBlock();

  [[nodiscard]] LoweringResult<void> EmitOrderBlockLimitCheck();

  [[nodiscard]] LoweringResult<void> EmitOrderBlockCandidate(RegisterId record_first,
                                                             std::uint32_t value_count,
                                                             Label rejected);

  [[nodiscard]] LoweringResult<void> EmitOrderingKeys();

  [[nodiscard]] LoweringResult<void> EmitOrderingPayload();

  [[nodiscard]] LoweringResult<void> EmitOrderedCandidate(Label rejected);

  [[nodiscard]] LoweringResult<void> EmitCloseReadCursors(std::optional<CursorId> cursor,
                                                          std::optional<CursorId> index_cursor);

  [[nodiscard]] LoweringResult<void> EmitReadCompletion(std::optional<CursorId> cursor = {},
                                                        std::optional<CursorId> index_cursor = {});

  [[nodiscard]] LoweringResult<void> EmitOrdinaryReadCompletion();

  [[nodiscard]] LoweringResult<void> EmitProjection(Label rejected);

  [[nodiscard]] bool NeedsPreopenCompletion() const noexcept;

  [[nodiscard]] bool AppliesLimitToSourceRows() const noexcept;

  [[nodiscard]] LoweringResult<void> EmitEmpty();

  [[nodiscard]] LoweringResult<void> EmitSingleRow();

  [[nodiscard]] LoweringResult<void> EmitIndexKeyExpression(
      BoundExpressionId expression, bool reject_null, std::optional<Label> null_target,
      std::optional<CursorId> positioned_cursor = std::nullopt);

  [[nodiscard]] LoweringResult<void> EmitIndexEqualityExpressions(
      std::span<const PhysicalIndexEquality> equalities, std::optional<Label> null_target);

  [[nodiscard]] LoweringResult<void> EmitIndexKeyExpressions(
      const PhysicalIndexScanNode& index, const IndexTraversal& traversal, IndexKeyPhase phase,
      std::optional<Label> null_target,
      std::optional<CursorId> positioned_cursor = std::nullopt) override;

  [[nodiscard]] LoweringResult<std::uint32_t> EmitIndexKeyBlock(
      const PhysicalIndexScanNode& index, IndexTraversalBound range_bound,
      IndexKeyPhase phase = IndexKeyPhase::start) override;

  [[nodiscard]] LoweringResult<RelationId> AddInKeyRelationDescriptor(
      const PhysicalInKeySource& in_source, bool descending);

  [[nodiscard]] LoweringResult<void> EmitPopulateInKeyRelation(RelationId relation,
                                                               RegisterId key_register,
                                                               const PhysicalInKeySource& in_source,
                                                               bool is_rowid, bool already_open);

  [[nodiscard]] LoweringResult<std::uint32_t> EmitIndexKeyBlock(
      const PhysicalIndexScanNode& index, IndexTraversalBound range_bound, RegisterId first,
      std::uint32_t capacity, IndexKeyPhase phase = IndexKeyPhase::start,
      std::optional<RegisterId> in_key_register = std::nullopt);

  [[nodiscard]] LoweringResult<std::uint32_t> EmitIndexKeyBlock(
      std::span<const PhysicalIndexEquality> equalities, const PhysicalIndexRange* range,
      IndexTraversalBound range_bound, RegisterId first, std::uint32_t capacity,
      IndexKeyPhase phase = IndexKeyPhase::start,
      std::optional<RegisterId> in_key_register = std::nullopt);

  [[nodiscard]] LoweringResult<IndexNullScan> CreateIndexNullScan(const IndexTraversal& traversal,
                                                                  std::optional<RegisterId> pass,
                                                                  bool like_blob_fallback = false);

  [[nodiscard]] LoweringResult<void> EmitIndexNullScanStart(const PhysicalIndexScanNode& index,
                                                            const IndexNullScan& scan,
                                                            CursorId cursor, RegisterId first,
                                                            std::uint32_t count);

  [[nodiscard]] LoweringResult<void> EmitIndexNullScanEndCheck(const PhysicalIndexScanNode& index,
                                                               const IndexNullScan& scan,
                                                               CursorId cursor, RegisterId first,
                                                               std::uint32_t count);

  [[nodiscard]] LoweringResult<void> EmitIndexNullScanCompletion(
      const IndexNullScan& scan, CursorId cursor, std::optional<CursorId> table_cursor,
      Label completion);

  [[nodiscard]] LoweringResult<void> EmitCoveringIndexScan(const PhysicalIndexScanNode& index);

  [[nodiscard]] LoweringResult<void> EmitNoncoveringIndexScan(const PhysicalIndexScanNode& index);

  [[nodiscard]] LoweringResult<void> EmitVirtualTableFilter(CursorId cursor,
                                                            const PhysicalVirtualTablePlan& plan,
                                                            Label empty_target) override;
  [[nodiscard]] LoweringResult<void> EmitTableScan();

  [[nodiscard]] LoweringResult<RegisterId> EmitRowIdLookupKey(
      BoundExpressionId expression) override;

  [[nodiscard]] LoweringResult<void> EmitRowIdLookup(const PhysicalRowIdLookupNode& lookup);

  [[nodiscard]] LoweringResult<void> EmitRowIdRange(const PhysicalRowIdRangeNode& range);

  [[nodiscard]] LoweringResult<void> EmitMutationPredicates(
      std::span<const BoundExpressionId> predicates, Label rejected);

  [[nodiscard]] LoweringResult<void> SnapshotMutationRow(bool close_cursor = true);

  [[nodiscard]] LoweringResult<void> EmitDeletePoint();

  [[nodiscard]] std::optional<RegisterId> SourceColumnRegister(ColumnId column) const noexcept;

  [[nodiscard]] LoweringResult<void> PrepareUpdateRecord(std::optional<Label> skip_row = {});

  [[nodiscard]] LoweringResult<void> EmitUpdatePoint(Label skip_row);

  enum class PointMutationKind : std::uint8_t {
    Delete,
    Update,
  };

  [[nodiscard]] LoweringResult<void> EmitPointMutation(PointMutationKind kind, Label skip_row);

  [[nodiscard]] static ConflictAction EffectiveConflictAction(
      ConflictAction statement_conflict, ConflictAction constraint_conflict) noexcept;

  [[nodiscard]] static bool HasAnyReplaceConflict(const BoundMutationTarget& target,
                                                  ConflictAction statement_conflict,
                                                  bool check_rowid) noexcept;

  [[nodiscard]] static LoweringResult<bool> HasUpdateReplaceConflict(
      const BoundMutationTarget& target, const BoundUpdate& update);

  [[nodiscard]] bool NeedsExplicitNotNullChecks(const BoundMutationTarget& target,
                                                ConflictAction statement_conflict,
                                                bool is_update) const noexcept;

  [[nodiscard]] bool IsUpdateColumnEffective(ColumnId column) const noexcept;

  [[nodiscard]] static bool TargetNeedsDynamicConflictDelete(
      const BoundMutationTarget& target) noexcept;

  [[nodiscard]] LoweringResult<void> AddConflictDeleteDescriptor(const BoundMutationTarget& target);

  [[nodiscard]] LoweringResult<void> EmitConflictRowDelete(const BoundMutationTarget& target,
                                                           RegisterId rowid_register);

  [[nodiscard]] LoweringResult<void> AddAutoIncrementDescriptor(const BoundMutationTarget& target);

  [[nodiscard]] LoweringResult<void> AddInsertSourceDescriptors();

  [[nodiscard]] LoweringResult<Label> EnsureSkipRowLabel(std::optional<Label>& skip_row);

  [[nodiscard]] LoweringResult<void> EmitConstraintFailure(ConflictAction action,
                                                           std::string_view message,
                                                           std::optional<Label>& skip_row);

  [[nodiscard]] LoweringResult<void> EmitNotNullChecks(const BoundMutationTarget& target,
                                                       ConflictAction statement_conflict,
                                                       RegisterId values_first, bool is_update,
                                                       std::optional<Label>& skip_row,
                                                       bool only_generated = false);

  [[nodiscard]] LoweringResult<void> EmitStrictColumnCheck(
      RegisterId value, std::string_view type_name, std::string_view table_name,
      std::string_view column_name, bool mark_may_abort, std::string_view may_abort_detail);
  [[nodiscard]] LoweringResult<void> EmitStrictTypeChecks(const BoundMutationTarget& target,
                                                          RegisterId first_value_register,
                                                          bool skip_generated = false);

  [[nodiscard]] LoweringResult<void> EmitGeneratedColumns(const BoundMutationTarget& target,
                                                          RegisterId values_first,
                                                          RegisterId rowid_register,
                                                          bool virtual_only = false);
  [[nodiscard]] LoweringResult<void> EmitCheckConstraints(const BoundMutationTarget& target,
                                                          ConflictAction statement_conflict,
                                                          RegisterId values_first,
                                                          RegisterId rowid_register, bool is_update,
                                                          std::optional<Label>& skip_row);

  [[nodiscard]] LoweringResult<void> EmitPartialIndexGuard(const BoundMutationTarget& target,
                                                           BoundExpressionId predicate,
                                                           std::optional<RegisterId> values_first,
                                                           RegisterId rowid_register,
                                                           Label skip_label);

  [[nodiscard]] LoweringResult<void> EmitUniquenessChecks(
      const BoundMutationTarget& target, ConflictAction statement_conflict, RegisterId values_first,
      RegisterId new_rowid_register, std::optional<RegisterId> ignored_rowid_register,
      bool is_update, std::optional<Label>& skip_row);

  [[nodiscard]] LoweringResult<void> EmitLoadInsertDefaults(const BoundMutationTarget& target);

  [[nodiscard]] LoweringResult<void> EmitInsertValuesInputs(const BoundMutationTarget& target);

  [[nodiscard]] LoweringResult<void> EmitInsertRow(std::optional<Label>& skip_row);

  [[nodiscard]] LoweringResult<void> OpenMutationWriteCursors();

  [[nodiscard]] LoweringResult<void> CloseMutationWriteCursors();

  [[nodiscard]] LoweringResult<void> EmitMutationExact(const PhysicalMutationAccess& access,
                                                       PointMutationKind kind);

  [[nodiscard]] LoweringResult<void> EmitDeleteScan(const PhysicalMutationAccess& access);

  [[nodiscard]] LoweringResult<void> EmitUpdateScan(const PhysicalMutationAccess& access);

  [[nodiscard]] LoweringResult<void> EmitDelete(const PhysicalDeleteMutation& delete_plan);

  [[nodiscard]] LoweringResult<void> EmitCollectedMutationScan(const PhysicalMutationAccess& access,
                                                               PointMutationKind kind);

  [[nodiscard]] LoweringResult<void> EmitUpdate(const PhysicalUpdateMutation& update);

  [[nodiscard]] LoweringResult<void> EmitSchemaRecord(
      std::string_view type_name, std::string_view object_name, std::string_view table_name,
      std::optional<std::string_view> canonical_sql);

  [[nodiscard]] LoweringResult<void> EmitCreateTable();

  [[nodiscard]] LoweringResult<void> EmitCreateIndex();

  [[nodiscard]] LoweringResult<void> EmitStat1Record(std::string_view table_name,
                                                     std::optional<std::string_view> index_name);

  [[nodiscard]] LoweringResult<void> EmitAnalyze(const PhysicalAnalyzeMutation& analyze);

  struct MutationIndexValueRegisters {
    std::optional<RegisterId> first_values{};
    RegisterId rowid;
  };

  struct MutationIndexCursor {
    std::size_t target_index;
    WriteCursorId cursor;
    bool updated_by_statement = true;
  };

  [[nodiscard]] LoweringResult<void> EmitMutationValueAffinity(const BoundMutationTarget& target,
                                                               RegisterId first_value,
                                                               bool skip_generated = false);

  [[nodiscard]] LoweringResult<std::uint32_t> EmitMutationIndexKey(
      const BoundMutationTarget& target, const BoundIndexMaintenance& index,
      MutationIndexValueRegisters registers);

  [[nodiscard]] LoweringResult<void> EmitGuardedIndexMutation(
      const BoundMutationTarget& target, const BoundIndexMaintenance& maintenance,
      WriteCursorId cursor, MutationIndexValueRegisters registers, bool is_insert);

  [[nodiscard]] LoweringResult<void> EmitInsert();

  void SetStreamingCoreContext(const StreamingCorePlan& core) noexcept;

  void SetStreamingAggregateCoreBasics(const StreamingCorePlan& core) noexcept;

  [[nodiscard]] LoweringResult<void> SetStreamingAggregateCoreContext(
      const StreamingCorePlan& core);

  void ClearStreamingAggregateContext() noexcept;

  [[nodiscard]] LoweringResult<void> EmitStreamingGuards(const StreamingCorePlan& core,
                                                         Label skipped);

  [[nodiscard]] LoweringResult<void> EmitStreamingFilters(const StreamingCorePlan& core,
                                                          Label rejected);

  [[nodiscard]] LoweringResult<void> EmitStreamingProjection(
      const BoundSelectCore& select, SelectOutputMode mode = SelectOutputMode::Streaming);

  [[nodiscard]] LoweringResult<void> EmitStreamingMembership(const StreamingCorePlan& core,
                                                             Label duplicate);

  [[nodiscard]] LoweringResult<void> EmitStreamingCursorClose(const StreamingCorePlan& core);

  [[nodiscard]] LoweringResult<void> EmitStreamingClose(const StreamingCorePlan& core,
                                                        bool close_cursor);

  [[nodiscard]] LoweringResult<void> EmitStreamingResult(Label skipped, Label limit_completion,
                                                         bool apply_offset);

  [[nodiscard]] LoweringResult<void> EmitJoinedRow(const StreamingCorePlan& core,
                                                   const BoundSelectCore& select,
                                                   const SelectOutputContext& output,
                                                   const JoinedRowTargets& targets);

  [[nodiscard]] LoweringResult<void> EmitRightJoinKey(const StreamingCorePlan& core,
                                                      std::size_t depth);

  [[nodiscard]] LoweringResult<void> EmitJoinedNullRow(const JoinedSourcePlan& source,
                                                       bool enabled = true);

  [[nodiscard]] LoweringResult<void> EmitAutomaticIndexBuild(
      const JoinedSourcePlan& source, const PhysicalAutomaticIndexNode& automatic);

  template <typename RowConsumer>
  [[nodiscard]] LoweringResult<void> EmitJoinedLoop(const StreamingCorePlan& core,
                                                    std::size_t depth, RowConsumer& consume,
                                                    bool always_stops, std::optional<Label> stopped,
                                                    std::span<const RightJoinContinuation> replays,
                                                    std::optional<TopNId> ordered_top_n) {
    std::optional<JoinedLoopFrame> opened;
    if (auto emitted = OpenJoinedLoop(core, depth, always_stops, replays, ordered_top_n, opened);
        !emitted.has_value()) {
      return emitted;
    }
    const auto& loop = AssumeValue(opened);
    if (loop.has_inner) {
      if (auto inner = EmitJoinedLoop(core, depth + 1U, consume, always_stops, stopped, replays,
                                      ordered_top_n);
          !inner.has_value()) {
        return inner;
      }
    } else if (auto emitted = consume(JoinedRowTargets{
                   .rejected = loop.advance.value_or(loop.done),
                   .stopped = stopped,
                   .ordered_rejected = loop.ordered_rejected,
               });
               !emitted.has_value()) {
      return emitted;
    }
    return CloseJoinedLoop(core, depth, loop);
  }

  [[nodiscard]] LoweringResult<void> OpenJoinedLoop(const StreamingCorePlan& core,
                                                    std::size_t depth, bool always_stops,
                                                    std::span<const RightJoinContinuation> replays,
                                                    std::optional<TopNId> ordered_top_n,
                                                    std::optional<JoinedLoopFrame>& opened);

  [[nodiscard]] LoweringResult<void> CloseJoinedLoop(const StreamingCorePlan& core,
                                                     std::size_t depth,
                                                     const JoinedLoopFrame& loop);

  [[nodiscard]] LoweringResult<void> EmitRightJoinReplay(const StreamingCorePlan& core,
                                                         const RightJoinContinuation& replay);

  [[nodiscard]] LoweringResult<void> EmitJoinedSourceClose(const StreamingCorePlan& core,
                                                           std::optional<RelationId> membership);

  template <typename RowConsumer>
  [[nodiscard]] LoweringResult<void> EmitJoinedSourceRows(
      const StreamingCorePlan& core, RowConsumer& consume, bool always_stops,
      std::optional<Label> final_completion, std::optional<RelationId> membership,
      std::optional<TopNId> ordered_top_n = {}) {
    if (core.join == nullptr || core.joined_sources.size() < 2U ||
        core.joined_sources.size() > kMaximumSelectSources) {
      return std::unexpected(InternalFailure("joined core has invalid source shape"));
    }
    std::vector<RightJoinContinuation> replays;
    for (std::size_t depth = 0; depth < core.joined_sources.size(); ++depth) {
      if (!core.joined_sources[depth].right_matches.has_value()) {
        continue;
      }
      auto published = CreateLabel();
      auto candidate = CreateLabel();
      auto done = CreateLabel();
      if (!published.has_value()) {
        return std::unexpected(std::move(published.error()));
      }
      if (!candidate.has_value()) {
        return std::unexpected(std::move(candidate.error()));
      }
      if (!done.has_value()) {
        return std::unexpected(std::move(done.error()));
      }
      std::optional<Label> exhausted;
      if (core.joined_sources[depth].table_cursor.has_value()) {
        auto label = CreateLabel();
        if (!label.has_value()) {
          return std::unexpected(std::move(label.error()));
        }
        exhausted = *label;
      }
      replays.push_back(RightJoinContinuation{
          .depth = depth,
          .published = *published,
          .replay_candidate = *candidate,
          .replay_done = *done,
          .replay_exhausted = exhausted,
      });
    }
    SetStreamingCoreContext(core);
    auto after = CreateLabel();
    if (!after.has_value()) {
      return std::unexpected(std::move(after.error()));
    }
    if (auto guards = EmitStreamingGuards(core, *after); !guards.has_value()) {
      return guards;
    }
    for (const PhysicalNode& node : core.source_nodes) {
      const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
      if (join == nullptr) {
        continue;
      }
      for (const PhysicalJoinPredicatePlacement& predicate : join->predicates) {
        if (!predicate.source.has_value()) {
          if (predicate.outer_on) {
            return std::unexpected(InternalFailure("outer ON predicate has no source phase"));
          }
          if (auto emitted = EmitPredicate(predicate.predicate, *after); !emitted.has_value()) {
            return emitted;
          }
        }
      }
    }
    if (membership.has_value()) {
      if (auto opened = Append(OpenRelationInstruction{.relation = *membership});
          !opened.has_value()) {
        return opened;
      }
    }
    for (const JoinedSourcePlan& source : core.joined_sources) {
      if (!source.cursor.has_value()) {
        return std::unexpected(InternalFailure("joined source has no cursor descriptor"));
      }
      const CursorId cursor = *source.cursor;
      if (source.index_null_pass.has_value()) {
        auto zero = EnsureZeroConstant();
        if (!zero.has_value()) {
          return std::unexpected(std::move(zero.error()));
        }
        if (auto initialized = Append(
                LoadConstantInstruction{.constant = *zero, .output = *source.index_null_pass});
            !initialized.has_value()) {
          return initialized;
        }
      }
      if (source.access_key_first.has_value() &&
          (source.automatic_relation.has_value() || !replays.empty() ||
           (source.join != nullptr && SourceJoinPreservesLeft(source.join->join)))) {
        const RegisterId first = AssumeValue(source.access_key_first);
        auto null = EnsureNullConstant();
        if (!null.has_value()) {
          return std::unexpected(std::move(null.error()));
        }
        for (std::uint32_t term = 0; term < source.access_key_capacity; ++term) {
          if (auto initialized = Append(LoadConstantInstruction{
                  .constant = *null,
                  .output = RegisterId{first.value() + term},
              });
              !initialized.has_value()) {
            return initialized;
          }
        }
      }
      if (!replays.empty() && source.matched.has_value()) {
        auto zero = EnsureZeroConstant();
        if (!zero.has_value()) {
          return std::unexpected(std::move(zero.error()));
        }
        if (auto initialized = Append(LoadConstantInstruction{
                .constant = *zero,
                .output = AssumeValue(source.matched),
            });
            !initialized.has_value()) {
          return initialized;
        }
      }
      if (source.automatic_relation.has_value()) {
        if (auto opened =
                Append(OpenRelationInstruction{.relation = AssumeValue(source.automatic_relation)});
            !opened.has_value()) {
          return opened;
        }
      }
      if (source.in_relation.has_value()) {
        if (source.in_key_register.has_value()) {
          auto null = EnsureNullConstant();
          if (!null.has_value()) {
            return std::unexpected(std::move(null.error()));
          }
          if (auto initialized = Append(
                  LoadConstantInstruction{.constant = *null, .output = *source.in_key_register});
              !initialized.has_value()) {
            return initialized;
          }
        }
        if (auto opened =
                Append(OpenRelationInstruction{.relation = AssumeValue(source.in_relation)});
            !opened.has_value()) {
          return opened;
        }
      }
      if (auto opened = Append(OpenReadCursorInstruction{.cursor = cursor}); !opened.has_value()) {
        return opened;
      }
      if (source.table_cursor.has_value()) {
        if (auto opened =
                Append(OpenReadCursorInstruction{.cursor = AssumeValue(source.table_cursor)});
            !opened.has_value()) {
          return opened;
        }
      }
      if (source.right_matches.has_value()) {
        auto zero = EnsureZeroConstant();
        if (!zero.has_value()) {
          return std::unexpected(std::move(zero.error()));
        }
        if (auto initialized = Append(LoadConstantInstruction{
                .constant = *zero,
                .output = AssumeValue(source.replay_mode),
            });
            !initialized.has_value()) {
          return initialized;
        }
        if (auto opened =
                Append(OpenRelationInstruction{.relation = AssumeValue(source.right_matches)});
            !opened.has_value()) {
          return opened;
        }
      }
    }
    std::optional<Label> stopped;
    if (final_completion.has_value()) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      stopped = *label;
    }
    if (auto loop =
            EmitJoinedLoop(core, 0U, consume, always_stops, stopped, replays, ordered_top_n);
        !loop.has_value()) {
      return loop;
    }
    for (const RightJoinContinuation& replay : replays) {
      if (auto emitted = EmitRightJoinReplay(core, replay); !emitted.has_value()) {
        return emitted;
      }
    }
    if (auto closed = EmitJoinedSourceClose(core, membership); !closed.has_value()) {
      return closed;
    }
    if (stopped.has_value()) {
      if (auto jumped = EmitJump(*after); !jumped.has_value()) {
        return jumped;
      }
      if (auto bound = BindLabel(*stopped); !bound.has_value()) {
        return bound;
      }
      if (auto closed = EmitJoinedSourceClose(core, membership); !closed.has_value()) {
        return closed;
      }
      if (auto jumped = EmitJump(AssumeValue(final_completion)); !jumped.has_value()) {
        return jumped;
      }
    }
    return BindLabel(*after);
  }

  [[nodiscard]] LoweringResult<void> EmitJoinedCore(const StreamingCorePlan& core,
                                                    const BoundSelectCore& select,
                                                    const SelectOutputContext& output);

  [[nodiscard]] LoweringResult<void> EmitJoinedAggregateInput(const StreamingCorePlan& core);

  template <typename Consume>
  [[nodiscard]] LoweringResult<void> EmitStreamingCursorRows(
      const StreamingCorePlan& core, Label unpositioned_completion,
      std::optional<Label> positioned_completion, std::optional<Label> consumed_completion,
      Consume&& consume) {
    if (!core.cursor.has_value()) {
      return std::unexpected(InternalFailure("streaming cursor access has no cursor"));
    }
    const PhysicalIndexScanNode* index = core.index_scan;
    if (index != nullptr && !core.index_cursor.has_value()) {
      return std::unexpected(InternalFailure("streaming index access has no index cursor"));
    }
    const CursorId cursor = index != nullptr ? AssumeValue(core.index_cursor) : *core.cursor;
    const bool table_lookup = index != nullptr && !index->covering;
    if (core.in_relation.has_value()) {
      if (auto opened = Append(OpenRelationInstruction{.relation = *core.in_relation});
          !opened.has_value()) {
        return opened;
      }
    }
    if (auto opened = Append(OpenReadCursorInstruction{.cursor = cursor}); !opened.has_value()) {
      return opened;
    }
    if (table_lookup) {
      if (auto opened = Append(OpenReadCursorInstruction{.cursor = *core.cursor});
          !opened.has_value()) {
        return opened;
      }
    }
    if (core.rowid_lookup != nullptr) {
      if (core.rowid_lookup->in_source.has_value()) {
        if (!core.in_relation.has_value() || !read_registers_->in_key_register.has_value()) {
          return std::unexpected(
              InternalFailure("streaming rowid IN lookup resources are incomplete"));
        }
        const bool may_reject = core.filter != nullptr && !core.filter->predicates.empty();
        const bool needs_adv_pos = !consumed_completion.has_value() || may_reject;
        auto in_loop = CreateLabel();
        std::optional<Label> in_adv_pos;
        if (needs_adv_pos) {
          auto lbl = CreateLabel();
          if (!lbl.has_value()) {
            return std::unexpected(std::move(lbl.error()));
          }
          in_adv_pos = *lbl;
        }
        auto in_adv_unpos = CreateLabel();
        if (!in_loop.has_value() || !in_adv_unpos.has_value()) {
          return std::unexpected(InternalFailure("unable to create streaming rowid IN labels"));
        }
        if (auto populated =
                EmitPopulateInKeyRelation(*core.in_relation, *read_registers_->in_key_register,
                                          *core.rowid_lookup->in_source, true, true);
            !populated.has_value()) {
          return populated;
        }
        auto rewound = ConvertProgramResult(
            AssumeValue(builder_).EmitRewindRelation(*core.in_relation, unpositioned_completion),
            "unable to rewind streaming rowid IN relation");
        if (!rewound.has_value()) {
          return std::unexpected(std::move(rewound.error()));
        }
        if (auto bound = BindLabel(*in_loop); !bound.has_value()) {
          return bound;
        }
        if (auto read_key = Append(ReadRelationFieldInstruction{
                .relation = *core.in_relation,
                .field = 0,
                .output = *read_registers_->in_key_register,
            });
            !read_key.has_value()) {
          return read_key;
        }
        if (auto skipped =
                EmitJumpIf(*read_registers_->in_key_register, JumpCondition::IfNull, *in_adv_unpos);
            !skipped.has_value()) {
          return skipped;
        }
        auto sought =
            ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(
                                     cursor, *read_registers_->in_key_register, *in_adv_unpos),
                                 "unable to emit streaming rowid IN seek");
        if (!sought.has_value()) {
          return std::unexpected(std::move(sought.error()));
        }
        const Label rejected =
            in_adv_pos.has_value() ? *in_adv_pos : AssumeValue(consumed_completion);
        if (auto consumed = std::forward<Consume>(consume)(rejected); !consumed.has_value()) {
          return consumed;
        }
        if (consumed_completion.has_value()) {
          if (auto jumped = EmitJump(*consumed_completion); !jumped.has_value()) {
            return jumped;
          }
        }
        if (in_adv_pos.has_value()) {
          if (auto bound = BindLabel(*in_adv_pos); !bound.has_value()) {
            return bound;
          }
          if (auto cleared = Append(NullRowInstruction{.cursor = cursor, .enabled = false});
              !cleared.has_value()) {
            return cleared;
          }
        }
        if (auto bound = BindLabel(*in_adv_unpos); !bound.has_value()) {
          return bound;
        }
        auto next_in = ConvertProgramResult(
            AssumeValue(builder_).EmitNextRelation(*core.in_relation, *in_loop),
            "unable to advance streaming rowid IN relation");
        if (!next_in.has_value()) {
          return std::unexpected(std::move(next_in.error()));
        }
        return EmitJump(unpositioned_completion);
      }
      auto key = EmitRowIdLookupKey(core.rowid_lookup->key);
      if (!key.has_value()) {
        return std::unexpected(std::move(key.error()));
      }
      auto sought = ConvertProgramResult(
          AssumeValue(builder_).EmitSeekRowId(cursor, *key, unpositioned_completion),
          "unable to emit streaming rowid seek");
      if (!sought.has_value()) {
        return std::unexpected(std::move(sought.error()));
      }
      const bool may_reject = core.filter != nullptr && !core.filter->predicates.empty();
      if (!positioned_completion.has_value() && (!consumed_completion.has_value() || may_reject)) {
        return std::unexpected(
            InternalFailure("streaming rowid seek has no positioned completion"));
      }
      const Label rejected = positioned_completion.has_value() ? *positioned_completion
                                                               : AssumeValue(consumed_completion);
      if (auto consumed = std::forward<Consume>(consume)(rejected); !consumed.has_value()) {
        return consumed;
      }
      const Label completed = consumed_completion.has_value() ? *consumed_completion
                                                              : AssumeValue(positioned_completion);
      return EmitJump(completed);
    }

    auto row = CreateLabel();
    if (!row.has_value()) {
      return std::unexpected(std::move(row.error()));
    }
    const bool may_reject = core.filter != nullptr && !core.filter->predicates.empty();
    std::optional<Label> advance;
    if (!consumed_completion.has_value() || may_reject) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      advance = *label;
    }
    bool reverse = false;
    std::optional<lowering_internal::RowIdTraversal> range_traversal;
    std::optional<IndexTraversal> index_traversal;
    std::optional<IndexNullScan> null_scan;
    struct StreamingInScan {
      RelationId relation;
      RegisterId key_reg;
      Label loop;
      std::optional<Label> adv_pos{};
      Label adv_unpos;
    };
    std::optional<StreamingInScan> in_scan;
    std::uint32_t index_end_key_count = 0;
    std::optional<Label> positioned_end;
    std::optional<RegisterId> end_key;
    if (index != nullptr) {
      auto resolved = ResolveIndexTraversal(*index, *bound_select_->catalog());
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      index_traversal = *resolved;
      reverse = index->direction == PhysicalScanDirection::Reverse;
      const PhysicalInKeySource* in_source = nullptr;
      for (const PhysicalIndexEquality& equality : index->equalities) {
        if (equality.in_source.has_value()) {
          in_source = &*equality.in_source;
          break;
        }
      }
      if (index->two_pass_null_order || index->like_blob_fallback) {
        auto created = CreateIndexNullScan(*index_traversal, read_registers_->index_null_pass,
                                           index->like_blob_fallback);
        if (!created.has_value()) {
          return std::unexpected(std::move(created.error()));
        }
        null_scan = *created;
      }
      if (!index->equalities.empty() || index->range.has_value()) {
        if (auto keys = EmitIndexKeyExpressions(*index, *index_traversal, IndexKeyPhase::start,
                                                unpositioned_completion);
            !keys.has_value()) {
          return keys;
        }
      }
      if (in_source != nullptr) {
        if (!core.in_relation.has_value() || !read_registers_->in_key_register.has_value()) {
          return std::unexpected(
              InternalFailure("streaming index IN scan resources are incomplete"));
        }
        auto loop_lbl = CreateLabel();
        std::optional<Label> adv_pos;
        if (!null_scan.has_value() && index_traversal->has_end_key) {
          auto lbl = CreateLabel();
          if (!lbl.has_value()) {
            return std::unexpected(std::move(lbl.error()));
          }
          adv_pos = *lbl;
        }
        auto adv_unpos = CreateLabel();
        if (!loop_lbl.has_value() || !adv_unpos.has_value()) {
          return std::unexpected(InternalFailure("unable to create streaming index IN labels"));
        }
        in_scan = StreamingInScan{
            .relation = *core.in_relation,
            .key_reg = *read_registers_->in_key_register,
            .loop = *loop_lbl,
            .adv_pos = adv_pos,
            .adv_unpos = *adv_unpos,
        };
        if (auto populated = EmitPopulateInKeyRelation(in_scan->relation, in_scan->key_reg,
                                                       *in_source, false, true);
            !populated.has_value()) {
          return populated;
        }
        auto rewound_in = ConvertProgramResult(
            AssumeValue(builder_).EmitRewindRelation(in_scan->relation, unpositioned_completion),
            "unable to rewind streaming index IN relation");
        if (!rewound_in.has_value()) {
          return std::unexpected(std::move(rewound_in.error()));
        }
        if (auto bound = BindLabel(in_scan->loop); !bound.has_value()) {
          return bound;
        }
        if (auto read_key = Append(ReadRelationFieldInstruction{
                .relation = in_scan->relation,
                .field = 0,
                .output = in_scan->key_reg,
            });
            !read_key.has_value()) {
          return read_key;
        }
        if (auto skipped = EmitJumpIf(in_scan->key_reg, JumpCondition::IfNull, in_scan->adv_unpos);
            !skipped.has_value()) {
          return skipped;
        }
      }
      const Label seek_miss_target =
          in_scan.has_value() ? in_scan->adv_unpos : unpositioned_completion;
      std::uint32_t start_key_count = 0;
      if (index_traversal->has_start_key) {
        auto key = EmitIndexKeyBlock(*index, index_traversal->start);
        if (!key.has_value()) {
          return std::unexpected(std::move(key.error()));
        }
        start_key_count = *key;
        if (null_scan.has_value()) {
          if (auto started = EmitIndexNullScanStart(
                  *index, *null_scan, cursor, AssumeValue(read_registers_->index_key_first), *key);
              !started.has_value()) {
            return started;
          }
        } else {
          auto sought = ConvertProgramResult(
              EmitIndexTraversalSeek(AssumeValue(builder_), *index, *index_traversal, cursor,
                                     AssumeValue(read_registers_->index_key_first), *key,
                                     seek_miss_target),
              "unable to emit streaming index seek");
          if (!sought.has_value()) {
            return std::unexpected(std::move(sought.error()));
          }
        }
      } else {
        auto positioned = ConvertProgramResult(
            reverse ? AssumeValue(builder_).EmitLast(cursor, seek_miss_target)
                    : AssumeValue(builder_).EmitRewind(cursor, seek_miss_target),
            "unable to emit streaming index positioning");
        if (!positioned.has_value()) {
          return std::unexpected(std::move(positioned.error()));
        }
      }
      if (index->like_blob_fallback) {
        index_end_key_count = start_key_count;
      } else if (index_traversal->has_end_key) {
        if (auto keys = EmitIndexKeyExpressions(*index, *index_traversal, IndexKeyPhase::end,
                                                seek_miss_target, cursor);
            !keys.has_value()) {
          return keys;
        }
        auto key = EmitIndexKeyBlock(*index, index_traversal->end, IndexKeyPhase::end);
        if (!key.has_value()) {
          return std::unexpected(std::move(key.error()));
        }
        index_end_key_count = *key;
      }
    } else if (core.rowid_range != nullptr) {
      auto resolved = lowering_internal::ResolveRowIdTraversal(*core.rowid_range);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      range_traversal = *resolved;
      if (range_traversal->end != nullptr && !read_registers_->rowid_range_end.has_value()) {
        return std::unexpected(
            InternalFailure("streaming rowid range end registers are incomplete"));
      }
      reverse = range_traversal->reverse;
      if (range_traversal->start != nullptr) {
        auto key = EmitExpressionAtHome(range_traversal->start->key);
        if (!key.has_value()) {
          return std::unexpected(std::move(key.error()));
        }
        auto sought = ConvertProgramResult(
            AssumeValue(builder_).EmitSeekRowId(cursor, *key, unpositioned_completion,
                                                range_traversal->start_mode),
            "unable to emit streaming rowid range seek");
        if (!sought.has_value()) {
          return std::unexpected(std::move(sought.error()));
        }
      } else {
        const ProgramResult<InstructionAddress> positioned =
            reverse ? AssumeValue(builder_).EmitLast(cursor, unpositioned_completion)
                    : AssumeValue(builder_).EmitRewind(cursor, unpositioned_completion);
        auto rewound =
            ConvertProgramResult(positioned, "unable to emit streaming rowid range positioning");
        if (!rewound.has_value()) {
          return std::unexpected(std::move(rewound.error()));
        }
      }
      if (range_traversal->end != nullptr) {
        auto key = EmitExpressionAtHome(range_traversal->end->key);
        if (!key.has_value()) {
          return std::unexpected(std::move(key.error()));
        }
        end_key = *key;
        auto label = CreateLabel();
        if (!label.has_value()) {
          return std::unexpected(std::move(label.error()));
        }
        positioned_end = *label;
      }
    } else {
      if (core.table_scan == nullptr) {
        return std::unexpected(InternalFailure("streaming cursor access kind is unsupported"));
      }
      if (core.table_scan->source_kind == BoundSourceKind::VirtualTable) {
        if (!core.table_scan->virtual_table.has_value()) {
          return std::unexpected(InternalFailure("virtual table scan missing BestIndex plan"));
        }
        reverse = false;
        if (auto filtered = EmitVirtualTableFilter(cursor, *core.table_scan->virtual_table,
                                                   unpositioned_completion);
            !filtered.has_value()) {
          return filtered;
        }
      } else {
        reverse = core.table_scan->direction == PhysicalScanDirection::Reverse;
        const ProgramResult<InstructionAddress> positioned =
            reverse ? AssumeValue(builder_).EmitLast(cursor, unpositioned_completion)
                    : AssumeValue(builder_).EmitRewind(cursor, unpositioned_completion);
        auto rewound =
            ConvertProgramResult(positioned, "unable to emit streaming table positioning");
        if (!rewound.has_value()) {
          return std::unexpected(std::move(rewound.error()));
        }
      }
    }

    if (auto bound = BindLabel(*row); !bound.has_value()) {
      return bound;
    }
    if (null_scan.has_value()) {
      if (auto checked = EmitIndexNullScanEndCheck(*index, *null_scan, cursor,
                                                   AssumeValue(read_registers_->index_key_first),
                                                   index_end_key_count);
          !checked.has_value()) {
        return checked;
      }
    } else if (index_traversal.has_value() && index_traversal->has_end_key) {
      const Label end_target =
          in_scan.has_value() ? AssumeValue(in_scan->adv_pos) : unpositioned_completion;
      auto checked = ConvertProgramResult(
          EmitIndexTraversalEndCheck(AssumeValue(builder_), *index, *index_traversal, cursor,
                                     AssumeValue(read_registers_->index_key_first),
                                     index_end_key_count, end_target),
          "unable to check streaming index boundary");
      if (!checked.has_value()) {
        return std::unexpected(std::move(checked.error()));
      }
    }
    if (table_lookup) {
      if (!read_registers_->index_rowid_register.has_value()) {
        return std::unexpected(InternalFailure("streaming index lookup has no rowid register"));
      }
      if (auto sought = EmitIndexTableLookup(AssumeValue(builder_), cursor, *core.cursor,
                                             *read_registers_->index_rowid_register, false,
                                             core.index_lookup_pk_count);
          !sought.has_value()) {
        return sought;
      }
    }
    if (positioned_end.has_value()) {
      auto binary = EnsureBinarySymbol();
      if (!binary.has_value()) {
        return std::unexpected(std::move(binary.error()));
      }
      const lowering_internal::RowIdRangeEndRegisters& range_end =
          AssumeValue(read_registers_->rowid_range_end);
      if (auto checked = EmitRowIdTraversalEndCheck(
              AssumeValue(builder_), AssumeValue(range_traversal), cursor, AssumeValue(end_key),
              range_end.rowid, range_end.comparison, *binary, *positioned_end);
          !checked.has_value()) {
        return checked;
      }
    }
    const Label rejected = advance.has_value() ? *advance : AssumeValue(consumed_completion);
    if (auto consumed = std::forward<Consume>(consume)(rejected); !consumed.has_value()) {
      return consumed;
    }
    if (consumed_completion.has_value()) {
      if (auto jumped = EmitJump(*consumed_completion); !jumped.has_value()) {
        return jumped;
      }
    }
    if (advance.has_value()) {
      if (auto bound = BindLabel(*advance); !bound.has_value()) {
        return bound;
      }
      if (table_lookup) {
        // Match the unpositioned table state on seek-miss and index-end edges.
        if (auto cleared = Append(NullRowInstruction{.cursor = *core.cursor, .enabled = false});
            !cleared.has_value()) {
          return cleared;
        }
      }
      const ProgramResult<InstructionAddress> advanced =
          reverse ? AssumeValue(builder_).EmitPrevious(cursor, *row)
                  : AssumeValue(builder_).EmitNext(cursor, *row);
      auto next = ConvertProgramResult(advanced, "unable to emit streaming cursor advance");
      if (!next.has_value()) {
        return std::unexpected(std::move(next.error()));
      }
      if (in_scan.has_value()) {
        if (auto jumped = EmitJump(in_scan->adv_unpos); !jumped.has_value()) {
          return jumped;
        }
      } else if (!null_scan.has_value()) {
        if (auto jumped = EmitJump(unpositioned_completion); !jumped.has_value()) {
          return jumped;
        }
      }
    }
    if (in_scan.has_value()) {
      if (in_scan->adv_pos.has_value()) {
        if (auto bound = BindLabel(*in_scan->adv_pos); !bound.has_value()) {
          return bound;
        }
        if (auto cleared = Append(NullRowInstruction{.cursor = cursor, .enabled = false});
            !cleared.has_value()) {
          return cleared;
        }
      }
      if (auto bound = BindLabel(in_scan->adv_unpos); !bound.has_value()) {
        return bound;
      }
      auto next_in = ConvertProgramResult(
          AssumeValue(builder_).EmitNextRelation(in_scan->relation, in_scan->loop),
          "unable to advance streaming index IN relation");
      if (!next_in.has_value()) {
        return std::unexpected(std::move(next_in.error()));
      }
      if (auto jumped = EmitJump(unpositioned_completion); !jumped.has_value()) {
        return jumped;
      }
    }
    if (null_scan.has_value()) {
      if (auto completed = EmitIndexNullScanCompletion(*null_scan, cursor,
                                                       table_lookup ? core.cursor : std::nullopt,
                                                       unpositioned_completion);
          !completed.has_value()) {
        return completed;
      }
    }
    if (positioned_end.has_value()) {
      if (!positioned_completion.has_value()) {
        return std::unexpected(
            InternalFailure("streaming rowid range has no positioned completion"));
      }
      if (auto bound = BindLabel(*positioned_end); !bound.has_value()) {
        return bound;
      }
      if (auto jumped = EmitJump(*positioned_completion); !jumped.has_value()) {
        return jumped;
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> EmitStreamingCursorCore(const StreamingCorePlan& core,
                                                             const BoundSelectCore& select,
                                                             Label final_completion);

  [[nodiscard]] LoweringResult<void> EmitStreamingEmptyCore(const StreamingCorePlan& core);

  [[nodiscard]] LoweringResult<void> EmitStreamingSingleCore(const StreamingCorePlan& core,
                                                             const BoundSelectCore& select,
                                                             Label final_completion);

  template <typename Visitor>
  [[nodiscard]] LoweringResult<void> VisitValuesRows(const BoundValuesCore& values,
                                                     Visitor&& emit_row) {
    const bool first_only =
        BoundValuesGenerateOnlyFirstRow(bound_select_->query(), values.schedule, values.chunks);
    std::size_t next_chunk = 0;
    std::size_t chunk_end = 0;
    auto schedule = values.schedule;
    for (std::size_t row_index = 0; row_index < values.rows.size(); ++row_index) {
      if (!values.chunks.empty() && row_index == chunk_end) {
        if (next_chunk >= values.chunks.size()) {
          return std::unexpected(InternalFailure("VALUES chunks do not cover every row"));
        }
        const BoundValuesChunk& chunk = values.chunks[next_chunk++];
        if (chunk.row_begin != row_index || chunk.row_count == 0U ||
            chunk.row_count > values.rows.size() - row_index) {
          return std::unexpected(InternalFailure("VALUES chunk boundaries are invalid"));
        }
        chunk_end = row_index + chunk.row_count;
        schedule = chunk.schedule;
      }
      if (schedule != BoundValuesEvaluationSchedule::ConsumerFiltered &&
          schedule != BoundValuesEvaluationSchedule::ProducerEager) {
        return std::unexpected(InternalFailure("VALUES chunk schedule is invalid"));
      }
      const std::vector<BoundExpressionId>& row = values.rows[row_index];
      if (row.size() != bound_select_->result_columns().size()) {
        return std::unexpected(InternalFailure("VALUES row width is invalid"));
      }
      if (!first_only || row_index == 0U) {
        if (auto emitted = emit_row(row, schedule); !emitted.has_value()) {
          return emitted;
        }
      }
    }
    if (!values.chunks.empty() && next_chunk != values.chunks.size()) {
      return std::unexpected(InternalFailure("VALUES chunks retain unused rows"));
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> EmitValuesExpression(
      BoundExpressionId id, RegisterId destination, BoundValuesEvaluationSchedule schedule,
      SelectOutputMode output_mode = SelectOutputMode::Streaming);

  [[nodiscard]] LoweringResult<void> EmitStreamingValuesCore(const BoundValuesCore& values,
                                                             Label final_completion);

  [[nodiscard]] LoweringResult<void> EmitAggregateCore(const StreamingCorePlan& core,
                                                       SelectOutputContext output);

  [[nodiscard]] LoweringResult<void> EmitStreamingCore(const StreamingCorePlan& core,
                                                       Label completion);

  [[nodiscard]] LoweringResult<void> EmitStreamingPlan();

  [[nodiscard]] LoweringResult<void> EmitNativeOutputRow(RegisterId row, Label skipped,
                                                         Label completion);

  [[nodiscard]] LoweringResult<void> EmitNativeComparisonBranch(SqlComparison condition,
                                                                Label target);

  [[nodiscard]] LoweringResult<void> EmitNativeDrain(Label loop, CoroutineId coroutine,
                                                     RegisterId row, Label completion);

  [[nodiscard]] LoweringResult<void> EmitNativeEndOnlyMerge(std::size_t index, CoroutineId a,
                                                            std::optional<CoroutineId> b);

  [[nodiscard]] LoweringResult<void> EmitNativeMergeInitialization(std::size_t index);

  [[nodiscard]] LoweringResult<void> EmitNativeMerge(std::size_t index);

  [[nodiscard]] LoweringResult<void> EmitNativeProducerBody(std::size_t index);

  [[nodiscard]] LoweringResult<void> EmitNativeCoroutineBodies();

  [[nodiscard]] LoweringResult<void> EmitNativeWrapperInput();

  [[nodiscard]] LoweringResult<void> EmitNativeCompoundPlan();

  [[nodiscard]] bool OrderedLayoutUsesInputFields(
      const LogicalCoreOrderLayout& layout) const noexcept;

  [[nodiscard]] LoweringResult<void> EmitOrderedLayoutValue(const LogicalOrderValue& value,
                                                            RegisterId destination);

  [[nodiscard]] LoweringResult<void> EmitOrderedCandidate(const LogicalCoreOrderLayout& layout,
                                                          std::optional<SorterId> sorter,
                                                          std::optional<TopNId> top_n,
                                                          RegisterId record_first, Label rejected);

  [[nodiscard]] LoweringResult<void> EmitOrderedSelectCore(const StreamingCorePlan& core,
                                                           const BoundSelectCore& select,
                                                           const LogicalCoreOrderLayout& layout,
                                                           std::optional<SorterId> sorter,
                                                           std::optional<TopNId> top_n,
                                                           RegisterId record_first);

  [[nodiscard]] LoweringResult<void> EmitOrderedValuesCore(const BoundValuesCore& values,
                                                           const LogicalCoreOrderLayout& layout,
                                                           std::optional<SorterId> sorter,
                                                           std::optional<TopNId> top_n,
                                                           RegisterId record_first);

  [[nodiscard]] LoweringResult<void> EmitOrderedCoreRows(const StreamingCorePlan& core,
                                                         std::optional<SorterId> sorter,
                                                         std::optional<TopNId> top_n);

  [[nodiscard]] LoweringResult<void> EmitDistinctProjection();

  [[nodiscard]] LoweringResult<void> EmitDistinctMembership(Label duplicate);

  [[nodiscard]] LoweringResult<void> EmitDistinctOrderedCandidate();

  struct DistinctLimitTargets {
    Label advance;
    Label completion;
  };

  [[nodiscard]] LoweringResult<void> EmitDistinctLimitAfterRow(DistinctLimitTargets targets);

  [[nodiscard]] LoweringResult<void> EmitDistinctSorterDrain();

  [[nodiscard]] LoweringResult<void> EmitDistinctOpenedCompletion(const StreamingCorePlan* access);

  [[nodiscard]] LoweringResult<void> EmitDistinctEmpty();

  [[nodiscard]] LoweringResult<void> EmitDistinctTableScan();

  [[nodiscard]] LoweringResult<void> EmitDistinctSingleRow();

  [[nodiscard]] LoweringResult<void> EmitDistinctPlan();

  [[nodiscard]] LoweringResult<void> EmitAccessPlan();

  [[nodiscard]] LoweringResult<void> EmitFiniteLimitBound(Label unbounded);

  [[nodiscard]] LoweringResult<void> EmitNativeInputBound();

  [[nodiscard]] LoweringResult<void> EmitRuntimeLimitOrderedPlan();

  [[nodiscard]] LoweringResult<void> EmitGlobalAggregatePlan();

  [[nodiscard]] lowering_internal::AggregateModifierInput MakeAggregateModifierInput() noexcept;

  [[nodiscard]] LoweringResult<void> PrepareGroupedAggregateConstants();

  [[nodiscard]] lowering_internal::GroupedAggregateInput MakeGroupedAggregateInput() noexcept;

  [[nodiscard]] LoweringResult<void> EmitGroupedAggregatePlan();

  [[nodiscard]] LoweringResult<void> EmitPlan();

  [[nodiscard]] bool IsRowLoopAccess() const noexcept;

  [[nodiscard]] bool IsCursorAccess() const noexcept;

  std::optional<PhysicalQueryView> read_query_;
  std::optional<LogicalQueryView> logical_query_;
  std::optional<BoundQueryView> bound_query_;
  const PhysicalPlan* read_owner_ = nullptr;
  const PhysicalQueryView* read_plan_ = nullptr;
  const LogicalQueryView* logical_plan_ = nullptr;
  const BoundQueryView* bound_select_ = nullptr;
  const PhysicalMutationPlan* mutation_plan_ = nullptr;
  const BoundInsert* bound_insert_ = nullptr;
  const BoundDelete* bound_delete_ = nullptr;
  const BoundUpdate* bound_update_ = nullptr;
  const BoundCreateTable* bound_create_ = nullptr;
  const BoundCreateIndex* bound_create_index_ = nullptr;
  const BoundSchemaDdl* bound_schema_ddl_ = nullptr;
  const BoundAnalyze* bound_analyze_ = nullptr;
  std::span<const BoundExpression> expressions_;
  std::span<const BoundParameter> parameters_;
  std::span<const BoundCollation> collations_;
  std::span<const BoundScalarFunction> functions_;
  std::span<const BoundAggregateFunction> aggregate_functions_;
  std::span<const BoundAggregateInvocation> aggregate_invocations_;
  std::span<const BoundSourceColumn> source_columns_;
  ProgramLimits limits_;
  StatementLoweringState& statement_;
  std::optional<Label> subquery_completion_;
  std::optional<MembershipTarget> membership_target_;
  std::optional<RelationId> materialized_target_;
  std::optional<RecursiveQueueTarget> queue_target_;
  std::optional<RelationId> recursive_working_relation_;
  std::optional<RecursiveRegisters> recursive_registers_;
  std::optional<RecursiveRelations> recursive_relations_;
  std::optional<WindowRegisters> window_registers_;
  std::optional<WindowResources> window_resources_;
  std::vector<MaterializedCursorBinding> materialized_cursors_;
  ReadPlanKind read_plan_kind_ = ReadPlanKind::Ordinary;
  bool read_descriptors_added_ = false;
  // Borrows compiler metadata only; captured SQL values stay at reached read sites.
  std::optional<ReadEmissionBinding> lexical_parent_{};
  const StreamingCorePlan* active_streaming_core_ = nullptr;

  const PhysicalNode* leaf_ = nullptr;
  const PhysicalTableScanNode* table_scan_ = nullptr;
  const PhysicalRowIdLookupNode* rowid_lookup_ = nullptr;
  const PhysicalRowIdRangeNode* rowid_range_ = nullptr;
  const PhysicalIndexScanNode* index_scan_ = nullptr;
  const PhysicalGuardNode* guard_ = nullptr;
  const PhysicalFilterNode* filter_ = nullptr;
  const PhysicalLimitNode* limit_ = nullptr;
  const PhysicalProjectionNode* projection_ = nullptr;
  const PhysicalSortNode* sort_ = nullptr;
  const PhysicalOutputNode* output_ = nullptr;
  const PhysicalDistinctNode* distinct_ = nullptr;
  const PhysicalAdvancedOrderNode* advanced_order_ = nullptr;
  const PhysicalCoreOrderPlan* active_core_order_ = nullptr;
  const LogicalCoreOrderLayout* wrapper_order_layout_ = nullptr;
  const PhysicalAggregateNode* aggregate_ = nullptr;
  const PhysicalHavingNode* having_ = nullptr;
  const BoundSelectCore* aggregate_core_ = nullptr;
  const BoundAggregateProgram* aggregate_program_ = nullptr;
  bool global_aggregate_query_ = false;
  bool global_representative_query_ = false;
  bool grouped_aggregate_query_ = false;
  bool streaming_aggregate_query_ = false;
  bool streaming_query_ = false;
  bool streaming_requires_snapshot_ = false;
  std::size_t active_source_column_begin_ = 0;
  std::size_t active_source_column_count_ = 0;
  std::vector<StreamingCorePlan> streaming_cores_;
  std::optional<PhysicalNodeId> native_compound_root_;
  std::vector<NativeProducer> native_producers_;
  ReadRegisterLayout pooled_read_registers_;
  ReadRegisterLayout* read_registers_ = &pooled_read_registers_;

  std::size_t& next_register_;
  std::uint32_t register_count_ = 0;
  std::uint32_t parameter_count_ = 0;
  std::vector<std::optional<RegisterId>>& expression_register_blocks_;
  std::vector<std::optional<RegisterId>> aggregate_argument_blocks_;
  std::vector<std::optional<RegisterId>> aggregate_result_registers_;
  std::vector<std::optional<AggregateId>> aggregate_descriptors_;
  std::vector<std::optional<lowering_internal::AggregateModifierRuntime>>
      aggregate_modifier_runtimes_;
  std::vector<BoundExpressionId> grouped_retained_leaves_;
  std::vector<std::optional<RegisterId>> grouped_key_expression_registers_;
  std::vector<std::unique_ptr<GroupedOutputOnceDefinition>> grouped_output_once_definitions_;
  std::span<const BoundExpressionId> global_representative_leaves_;

  std::optional<ProgramBuilder>& builder_;
  std::vector<std::optional<ConstantId>>& literal_constants_;
  std::optional<ConstantId>& null_constant_;
  std::optional<ConstantId>& zero_constant_;
  std::optional<ConstantId>& one_constant_;
  std::optional<ConstantId>& maximum_integer_constant_;
  std::optional<ConstantId> indexed_min_max_null_constant_;
  std::optional<ConstantId> grouped_representative_replace_constant_;
  std::optional<ConstantId> global_representative_replace_constant_;
  std::vector<SymbolId>& collation_symbols_;
  std::vector<SymbolId>& function_symbols_;
  std::vector<SymbolId>& aggregate_function_symbols_;
  std::vector<NamedSymbol>& symbol_names_;
  std::optional<SymbolId>& binary_symbol_;
  std::vector<std::optional<CursorFieldId>> source_cursor_fields_;
  std::vector<std::optional<SourceCursorBinding>> source_cursor_bindings_;
  std::vector<bool> source_field_real_affinity_;
  std::vector<RegisterId> source_snapshot_registers_;
  std::optional<RegisterId> source_rowid_register_;
  struct CheckRegisterBinding {
    RegisterId values_first;
    RegisterId rowid_register;
    std::size_t source_column_begin = 0;
    std::size_t column_count = 0;
    std::optional<ColumnId> rowid_alias{};
  };

  struct CoveringIndexExpressionBinding {
    CursorId cursor;
    CursorFieldId field;
  };

  std::vector<std::optional<CoveringIndexExpressionBinding>> covering_index_expressions_;
  std::optional<CheckRegisterBinding> check_register_binding_;
  std::optional<RegisterId> insert_values_first_;
  std::optional<RegisterId> insert_rowid_register_;
  std::optional<RegisterId> insert_record_register_;
  std::vector<std::optional<ConstantId>> insert_default_constants_;
  std::optional<RegisterId> mutation_index_key_first_;
  std::uint32_t mutation_index_key_capacity_ = 0;
  std::optional<RegisterId> mutation_conflict_rowid_register_;
  std::optional<ConflictDeleteId> conflict_delete_id_;
  std::optional<CursorId> conflict_read_cursor_;
  std::optional<RegisterId> conflict_row_first_;
  std::optional<WriteCursorId> sequence_write_cursor_;
  std::optional<ConstantId> autoinc_table_name_constant_;
  std::optional<RegisterId> autoinc_state_first_;
  std::optional<RelationId> insert_source_relation_;
  std::optional<CursorId> insert_source_cursor_;
  std::vector<WriteCursorId> create_table_auto_index_cursors_;
  std::optional<RegisterId> update_values_first_;
  std::optional<RegisterId> update_new_rowid_register_;
  std::optional<RegisterId> update_record_register_;
  std::optional<WriteCursorId> write_cursor_;
  std::vector<MutationIndexCursor> index_write_cursors_;
  std::optional<CursorId> create_index_table_cursor_;
  std::optional<RegisterId> create_index_row_first_;
  std::optional<RegisterId> create_index_key_first_;
  std::optional<WriteCursorId> schema_write_cursor_;
  std::optional<WriteCursorId> create_index_write_cursor_;
  std::optional<SorterId> create_index_sorter_;
  std::optional<WriteCursorId> stat1_write_cursor_;
  std::vector<CursorId> analyze_index_cursors_;
  std::vector<CursorId> analyze_table_cursors_;
};

}  // namespace modern_sqlite::lowering_detail

#endif  // MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_INTERNAL_HPP_
