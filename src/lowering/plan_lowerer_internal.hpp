#ifndef MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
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

#include "global_aggregate_access.hpp"
#include "grouped_aggregate_lowering.hpp"
#include "modern_sqlite/text/text.hpp"
#include "plan_lowerer_state.hpp"

namespace modern_sqlite::lowering_detail {

using lowering_internal::AssumeValue;
using lowering_internal::EmitIndexTraversalEndCheck;
using lowering_internal::EmitIndexTraversalSeek;
using lowering_internal::IndexKeyPhase;
using lowering_internal::IndexTraversal;
using lowering_internal::IndexTraversalBound;

[[nodiscard]] inline bool NamesEqual(std::string_view left, std::string_view right) noexcept {
  return CatalogNamesEqual(left, right);
}

class PlanLowerer final : private lowering_internal::LoweringErrorContext,
                          private lowering_internal::GlobalAggregateAccessServices,
                          private lowering_internal::GroupedAggregateServices {
 public:
  PlanLowerer(const PlanLowerer&) = delete;

  PlanLowerer& operator=(const PlanLowerer&) = delete;

  PlanLowerer(PlanLowerer&&) = delete;

  PlanLowerer& operator=(PlanLowerer&&) = delete;

  PlanLowerer(const PhysicalPlan& plan, ProgramLimits limits, StatementLoweringState& state,
              BoundQueryId query = BoundQueryId{0}) noexcept;

  PlanLowerer(PhysicalQueryView plan, ProgramLimits limits, StatementLoweringState& state) noexcept;

  PlanLowerer(const PhysicalMutationPlan& plan, ProgramLimits limits, StatementLoweringState& state,
              MutationDdlState& mutation_state) noexcept;
  [[nodiscard]] LowerPlanResult Run();
  [[nodiscard]] LowerPlanSharedResult RunReadShared();

 private:
  struct ExpressionLowering;

  [[nodiscard]] LoweringResult<void> PrepareReadLayout();
  [[nodiscard]] bool RequiresReadSnapshot() const noexcept;
  [[nodiscard]] const BoundSelect* QueryOwner() const noexcept;
  [[nodiscard]] LoweringResult<bool> PrepareSubqueryFrames();
  [[nodiscard]] LoweringResult<void> PrepareMutationQueries();
  [[nodiscard]] LoweringResult<void> CreateStatementBuilder(CatalogVersion version);
  [[nodiscard]] LoweringResult<std::vector<ResultColumnMetadata>> EmitReadToBuilder();
  [[nodiscard]] LoweringResult<BytecodeProgram> RunRead();
  [[nodiscard]] LoweringResult<void> AddReadDescriptors();
  [[nodiscard]] LoweringResult<void> BuildReadDescriptors();
  [[nodiscard]] LoweringResult<void> EmitReadPlan();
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
  [[nodiscard]] inline LoweringResult<void> EmitOnceGeneration(
      std::vector<OnceExpressionSite>& sites, bool replay, OnceEmissionForm form, Emitter&& emit);
  [[nodiscard]] LoweringResult<void> EmitNestedQueryBody();
  [[nodiscard]] LoweringResult<void> PrepareWindowLayout();
  [[nodiscard]] LoweringResult<void> EmitWindowMaterialization(PlanLowerer& parent,
                                                               RelationId output_relation);
  [[nodiscard]] LoweringResult<void> EmitQueueQuery(
      PlanLowerer& parent, RecursiveQueueTarget queue_target,
      std::optional<RelationId> working_relation,
      std::optional<RegisterId> direct_working_row_base = std::nullopt,
      std::span<const CursorId> hoisted_read_cursors = {});
  [[nodiscard]] LoweringResult<void> PrepareRecursiveStepDescriptors(PlanLowerer& parent,
                                                                     RelationId working_relation);
  [[nodiscard]] bool CanUseDirectRecursiveWorkingRow() const noexcept;
  void CollectHoistableRecursiveReadCursors(std::vector<CursorId>& out) const;
  [[nodiscard]] bool IsHoistedReadCursor(CursorId cursor) const noexcept {
    return std::ranges::contains(hoisted_read_cursors_, cursor);
  }

  [[nodiscard]] LoweringResult<const RecursiveRelations*> EnsureRecursiveRelations(
      const BoundRecursiveQuery& rec, std::size_t col_count, SymbolId binary);
  [[nodiscard]] LoweringResult<void> EmitRecursiveLimitInit(const RecursiveRegisters& regs,
                                                            const BoundLimit& limit,
                                                            SymbolId binary, Label done);
  [[nodiscard]] LoweringResult<void> EmitRecursiveStepArms(
      const BoundRecursiveQuery& rec, const RecursiveRegisters& regs,
      const RecursiveRelations& relations, const RecursiveQueueTarget& queue_sink,
      std::size_t col_count, std::span<const std::uint8_t> direct_working_arms,
      std::span<const std::vector<CursorId>> hoisted_arm_cursors);
  [[nodiscard]] LoweringResult<void> EmitRecursiveMaterialization(PlanLowerer& parent,
                                                                  RelationId output_relation);
  [[nodiscard]] LoweringResult<void> EmitMaterializedQuery(PlanLowerer& parent,
                                                           RelationId relation);
  [[nodiscard]] LoweringResult<void> EmitHashJoinBuildQuery(PlanLowerer& parent,
                                                            HashJoinBuildTarget target);
  [[nodiscard]] LoweringResult<void> EmitDecorrelatedHashJoinBuild(DecorrelatedBuildTarget target);
  [[nodiscard]] LoweringResult<void> EmitMembershipQuery(PlanLowerer& parent, RelationId relation,
                                                         TypeAffinity affinity);
  [[nodiscard]] LoweringResult<void> EmitInlineQuery(PlanLowerer& parent);
  [[nodiscard]] LoweringResult<BytecodeProgram> RunMutation();
  [[nodiscard]] LoweringResult<BytecodeProgram> RunInsert(const PhysicalInsertMutation& insert);
  [[nodiscard]] LoweringResult<BytecodeProgram> RunDelete(
      const PhysicalDeleteMutation& delete_plan);
  [[nodiscard]] LoweringResult<BytecodeProgram> RunUpdate(const PhysicalUpdateMutation& update);
  [[nodiscard]] LoweringResult<BytecodeProgram> RunCreateTable(
      const PhysicalCreateTableMutation& create);
  [[nodiscard]] LoweringResult<BytecodeProgram> RunCreateIndex(
      const PhysicalCreateIndexMutation& create);
  [[nodiscard]] LoweringResult<BytecodeProgram> RunSchemaDdl(const PhysicalSchemaDdlMutation& ddl);
  [[nodiscard]] LoweringResult<BytecodeProgram> RunAnalyze(const PhysicalAnalyzeMutation& analyze);
  [[nodiscard]] LoweringResult<bool> InspectJoinedAccess(const PhysicalNode& access,
                                                         std::size_t core_index,
                                                         BoundSourceId source);
  [[nodiscard]] LoweringResult<void> EmitProjectionValue(
      BoundExpressionId expression, RegisterId destination,
      SelectOutputMode mode = SelectOutputMode::Streaming);
  [[nodiscard]] ReadEmissionBinding CurrentReadEmissionBinding() noexcept;
  [[nodiscard]] LoweringResult<void> ApplyReadEmissionBinding(const ReadEmissionBinding& binding);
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
      AggregateLeafRegisterList& mapping);
  [[nodiscard]] LoweringResult<void> MapAggregateLeafRegisters(
      std::span<const BoundExpressionId> leaves, std::span<const RegisterId> registers,
      std::vector<AggregateLeafRegister>& mapping);
  [[nodiscard]] bool HasAggregateRepresentativeController() const;
  [[nodiscard]] bool ExpressionIsHashGroupSafe(BoundExpressionId root) const;
  [[nodiscard]] bool CanUseHashGroupMode() const;
  [[nodiscard]] std::size_t HashGroupStepValueCount() const noexcept;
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
  [[nodiscard]] LoweringResult<void> AllocateStreamingLimitRegisters(
      bool offset, bool allow_known_positive = true);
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
  [[nodiscard]] LoweringResult<OrderingColumnMetadata> OrderingColumnFor(
      BoundCollationId collation, SortOrder order, BoundNullPlacement nulls) const;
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
  [[nodiscard]] LoweringResult<void> AddCursorDescriptorSlow();
  [[nodiscard]] LoweringResult<bool> AddSlowIndexCursorDescriptor(BoundSourceId owner);
  [[nodiscard]] LoweringResult<void> PopulateEphemeralTableCursor(
      BoundSourceKind source_kind, std::optional<BoundQueryId> access_subquery,
      std::span<const BoundSourceColumn> active_columns, ReadCursorDescriptor& descriptor,
      std::optional<RelationId>& materialized_relation);
  [[nodiscard]] LoweringResult<void> PopulateVirtualTableCursor(
      std::span<const BoundSourceColumn> active_columns, ReadCursorDescriptor& descriptor);
  [[nodiscard]] LoweringResult<void> PopulateCatalogTableCursor(
      BoundSourceId owner, TableId table_id, std::span<const BoundSourceColumn> active_columns,
      ReadCursorDescriptor& descriptor);
  [[nodiscard]] LoweringResult<void> PublishSourceCursor(BoundSourceId source, CursorId cursor,
                                                         std::optional<CursorFieldId> rowid_field,
                                                         bool is_recursive_working = false);
  [[nodiscard]] LoweringResult<void> PublishSourceHashJoin(
      BoundSourceId source, HashJoinId hash_join, std::optional<CursorFieldId> rowid_field);
  [[nodiscard]] bool CanUseHashJoinMode(const PhysicalAutomaticIndexNode& automatic) const;
  [[nodiscard]] LoweringResult<SourceCursorBinding> SourceCursor(BoundSourceId source) const;
  [[nodiscard]] static MutationResultMetadata BuildMutationResultMetadata(
      const BoundMutationTarget& target, const CatalogSnapshot* catalog,
      bool publishes_last_insert_rowid);
  [[nodiscard]] LoweringResult<void> AddMutationReadCursorDescriptor(
      const BoundMutationTarget& target, const CatalogSnapshot& catalog);
  [[nodiscard]] LoweringResult<void> AddUpsertReadCursorDescriptor(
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
  [[nodiscard]] static std::optional<std::uint32_t> TargetColumnIndex(
      const BoundMutationTarget& target, ColumnId column) noexcept;
  [[nodiscard]] LoweringResult<bool> UpdateAssignmentsAffectIndex(
      const BoundMutationTarget& target, std::span<const BoundUpdateAssignment> assignments,
      const BoundIndexMaintenance& index);
  [[nodiscard]] LoweringResult<bool> UpdateAffectsIndex(const BoundUpdate& update,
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
  template <NonBranchInstructionOp Op>
  [[nodiscard]] inline LoweringResult<void> Append(Op&& op);
  [[nodiscard]] inline LoweringResult<Label> CreateLabel();
  [[nodiscard]] inline LoweringResult<void> BindLabel(Label label);
  [[nodiscard]] LoweringResult<Label> CreateLabelSlow();
  [[nodiscard]] LoweringResult<void> BindLabelSlow(Label label);
  [[nodiscard]] inline LoweringResult<void> EmitJump(Label target);
  [[nodiscard]] inline LoweringResult<void> EmitJumpIf(RegisterId input, JumpCondition condition,
                                                       Label target);
  [[nodiscard]] LoweringResult<void> EmitJumpSlow(Label target);
  [[nodiscard]] LoweringResult<void> EmitJumpIfSlow(RegisterId input, JumpCondition condition,
                                                    Label target);

  enum class ExpressionRegisterUse : std::uint8_t { Home, Arguments };

  [[nodiscard]] static inline std::optional<std::size_t> ExpressionArgumentCount(
      const BoundExpression& expression) noexcept;
  [[nodiscard]] LoweringResult<void> BeginPrivateExpressionScope(ExpressionRegisterOwner owner);
  [[nodiscard]] LoweringResult<RegisterId> AllocateExpressionRegisters(std::size_t count);
  [[nodiscard]] LoweringResult<RegisterId> EnsureExpressionRegister(
      CompactOptionalBytecodeId<RegisterId>& destination, std::size_t count);
  [[nodiscard]] LoweringResult<RegisterId> ExpressionRegister(BoundExpressionId id,
                                                              ExpressionRegisterUse use);
  [[nodiscard]] inline LoweringResult<RegisterId> Home(BoundExpressionId id) override;
  [[nodiscard]] LoweringResult<RegisterId> ArgumentBlock(BoundExpressionId id);
  [[nodiscard]] LoweringResult<void> EmitSubqueryValue(BoundQueryId query, RegisterId destination);
  [[nodiscard]] LoweringResult<void> EmitDecorrelatedSubqueryLookup(
      BoundQueryId query, const DecorrelatedSubqueryBinding& binding, RegisterId destination);
  [[nodiscard]] LoweringResult<void> AddDecorrelatedHashJoinDescriptors();
  [[nodiscard]] LoweringResult<void> EmitOpenDecorrelatedHashJoins();
  [[nodiscard]] LoweringResult<void> EmitCloseDecorrelatedHashJoins();
  [[nodiscard]] LoweringResult<void> EmitSubroutineValue(SubroutineId subroutine, RegisterId result,
                                                         RegisterId destination);
  [[nodiscard]] const BoundExpression& Expression(BoundExpressionId id) const noexcept;
  [[nodiscard]] LoweringResult<SymbolId> CollationSymbol(BoundCollationId id) const;
  [[nodiscard]] LoweringResult<SymbolId> FunctionSymbol(BoundFunctionId id) const;
  [[nodiscard]] LoweringResult<void> EmitConditionalBranch(BoundExpressionId id, Label target,
                                                           ConditionalBranch branch,
                                                           bool jump_on_null);
  [[nodiscard]] std::optional<RegisterId> RetainedAggregateRegister(
      const BoundSourceLeafIdentity& identity) const noexcept;
  [[nodiscard]] std::optional<RegisterId> GroupedColumnRegister(
      BoundSourceColumnId column) const noexcept;
  [[nodiscard]] std::optional<RegisterId> GroupedRowIdRegister(BoundSourceId source) const noexcept;
  [[nodiscard]] LoweringResult<void> EmitCursorFieldValue(CursorId cursor, CursorFieldId field,
                                                          RegisterId destination,
                                                          bool real_affinity = false);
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
  [[nodiscard]] LoweringResult<void> EmitExpression(BoundExpressionId id,
                                                    RegisterId destination) override;
  [[nodiscard]] LoweringResult<RegisterId> EmitExpressionAtHome(BoundExpressionId id);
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
  [[nodiscard]] LoweringResult<void> EmitHashGroupAggregateInputs(
      RegisterId first_aggregate_input) override;
  [[nodiscard]] LoweringResult<void> EmitDistinctGuards(std::optional<Label> completion);
  [[nodiscard]] LoweringResult<void> EmitOffset(Label skipped, bool ordered_drain = false);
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
  [[nodiscard]] LoweringResult<void> EmitReadExitSites(std::span<const ReadExitSite> sites,
                                                       bool limit_already_initialized);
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
  [[nodiscard]] LoweringResult<void> SnapshotMutationRow(
      bool close_cursor = true, const std::vector<std::uint8_t>* required_columns = nullptr);
  [[nodiscard]] bool TryCollectMutationExpressionColumns(std::span<const BoundExpressionId> roots,
                                                         std::vector<std::uint8_t>& required) const;
  [[nodiscard]] bool TryComputeRequiredDeleteColumns(std::span<const BoundExpressionId> residuals,
                                                     std::vector<std::uint8_t>& required) const;
  [[nodiscard]] bool TryComputeRequiredUpdateColumns(std::span<const BoundExpressionId> residuals,
                                                     std::vector<std::uint8_t>& required) const;
  [[nodiscard]] LoweringResult<void> EmitDeletePoint();
  [[nodiscard]] std::optional<RegisterId> SourceColumnRegister(ColumnId column) const noexcept;
  [[nodiscard]] LoweringResult<void> PrepareUpdateRecord(std::optional<Label> skip_row = {},
                                                         bool rowid_alias_snapshotted = true);
  [[nodiscard]] LoweringResult<void> EmitUpdatePoint(Label skip_row,
                                                     bool rowid_alias_snapshotted = true);
  [[nodiscard]] LoweringResult<void> EmitPointMutation(PointMutationKind kind, Label skip_row,
                                                       bool rowid_alias_snapshotted = true);
  [[nodiscard]] static ConflictAction EffectiveConflictAction(
      ConflictAction statement_conflict, ConflictAction constraint_conflict) noexcept;
  [[nodiscard]] static bool HasAnyReplaceConflict(const BoundMutationTarget& target,
                                                  ConflictAction statement_conflict,
                                                  bool check_rowid) noexcept;
  [[nodiscard]] LoweringResult<bool> HasUpdateReplaceConflict(const BoundMutationTarget& target,
                                                              const BoundUpdate& update);
  [[nodiscard]] bool NeedsExplicitNotNullChecks(const BoundMutationTarget& target,
                                                ConflictAction statement_conflict,
                                                bool is_update) const noexcept;
  [[nodiscard]] std::span<const BoundUpdateAssignment> ActiveUpdateAssignments() const noexcept;
  [[nodiscard]] bool ActiveUpdateChangesRowId() const noexcept;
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
  [[nodiscard]] LoweringResult<void> EmitUpsertDoUpdateHandler(const BoundMutationTarget& target,
                                                               const BoundUpsertClause& clause,
                                                               UpsertHandlerLabels labels);
  [[nodiscard]] LoweringResult<void> EmitLoadInsertDefaults(const BoundMutationTarget& target);
  [[nodiscard]] LoweringResult<void> EmitInsertValuesInputs(const BoundMutationTarget& target);

  class UpsertConflictEmitter;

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
  [[nodiscard]] AggregateLoweringState& EnsureAgg() noexcept {
    if (!agg_state_.has_value()) {
      agg_state_.emplace();
    }
    return *agg_state_;
  }

  [[nodiscard]] ReadRepresentativeVectors& EnsureRepVecs();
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
  [[nodiscard]] LoweringResult<void> EmitJoinedLoopImpl(
      const StreamingCorePlan& core, std::size_t depth, JoinedRowConsumer consume,
      bool always_stops, std::optional<Label> stopped,
      std::span<const RightJoinContinuation> replays, std::optional<TopNId> ordered_top_n);
  [[nodiscard]] LoweringResult<void> EmitJoinedSourceRowsImpl(
      const StreamingCorePlan& core, JoinedRowConsumer consume, bool always_stops,
      std::optional<Label> final_completion, std::optional<RelationId> membership,
      std::optional<TopNId> ordered_top_n = {});
  [[nodiscard]] LoweringResult<void> EmitStreamingRowIdLookupRows(
      const StreamingCorePlan& core, CursorId cursor, Label unpositioned_completion,
      std::optional<Label> positioned_completion, std::optional<Label> consumed_completion,
      StreamingCursorConsumer consume);
  [[nodiscard]] LoweringResult<void> EmitStreamingCursorRowsImpl(
      const StreamingCorePlan& core, Label unpositioned_completion,
      std::optional<Label> positioned_completion, std::optional<Label> consumed_completion,
      StreamingCursorConsumer consume);

  [[nodiscard]] LoweringResult<JoinedInLoopLabels> EmitJoinedInKeyLoopStart(
      const JoinedSourcePlan& source, const PhysicalInKeySource& in_source, bool coerce_rowid);
  [[nodiscard]] LoweringResult<void> EmitJoinedAutomaticPosition(
      const JoinedSourcePlan& source, const PhysicalAutomaticIndexNode& automatic, CursorId cursor,
      Label done);
  [[nodiscard]] LoweringResult<std::uint32_t> EmitJoinedIndexPosition(
      const JoinedSourcePlan& source, const PhysicalIndexScanNode& index_scan,
      const IndexTraversal& traversal, const std::optional<IndexNullScan>& null_scan,
      CursorId cursor, Label done, bool reverse, std::optional<JoinedInLoopLabels>& in_labels,
      bool unique_exact);
  [[nodiscard]] LoweringResult<void> EmitJoinedLoopPredicates(
      const StreamingCorePlan& core, std::size_t depth, const JoinedSourcePlan& source,
      const RightJoinContinuation* replay, Label skip_target, std::optional<Label> published);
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
  [[nodiscard]] LoweringResult<void> EmitJoinedSourceRows(const StreamingCorePlan& core,
                                                          RowConsumer& consume, bool always_stops,
                                                          std::optional<Label> final_completion,
                                                          std::optional<RelationId> membership,
                                                          std::optional<TopNId> ordered_top_n = {});
  [[nodiscard]] LoweringResult<void> EmitJoinedCore(const StreamingCorePlan& core,
                                                    const BoundSelectCore& select,
                                                    const SelectOutputContext& output);
  [[nodiscard]] LoweringResult<void> EmitJoinedAggregateInput(const StreamingCorePlan& core);
  template <typename Consume>
  [[nodiscard]] LoweringResult<void> EmitStreamingCursorRows(
      const StreamingCorePlan& core, Label unpositioned_completion,
      std::optional<Label> positioned_completion, std::optional<Label> consumed_completion,
      Consume&& consume);
  [[nodiscard]] LoweringResult<void> EmitStreamingCursorCore(const StreamingCorePlan& core,
                                                             const BoundSelectCore& select,
                                                             Label final_completion);
  [[nodiscard]] LoweringResult<void> EmitStreamingEmptyCore(const StreamingCorePlan& core);
  [[nodiscard]] LoweringResult<void> EmitStreamingSingleCore(const StreamingCorePlan& core,
                                                             const BoundSelectCore& select,
                                                             Label final_completion);
  template <typename Visitor>
  [[nodiscard]] LoweringResult<void> VisitValuesRows(const BoundValuesCore& values,
                                                     Visitor&& emit_row);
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
  [[nodiscard]] LoweringResult<void> EmitEphemeralSetCompound();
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
  [[nodiscard]] std::optional<std::int64_t> TryParseLiteralInteger(
      BoundExpressionId expr_id) const noexcept;
  [[nodiscard]] std::optional<std::int64_t> KnownPositiveLiteralLimit() const noexcept;
  static constexpr std::int64_t kMaxTopNOrderingBound = 4096;
  [[nodiscard]] std::optional<std::int64_t> KnownFiniteOrderingBound() const noexcept;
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
  std::optional<HashJoinBuildTarget> hash_join_build_target_;
  std::optional<DecorrelatedBuildTarget> decorrelated_build_target_;
  std::vector<BoundQueryId> owned_decorrelated_queries_;
  std::optional<RecursiveQueueTarget> queue_target_;
  std::optional<RelationId> recursive_working_relation_;
  std::optional<RegisterId> recursive_working_row_base_;
  std::span<const CursorId> hoisted_read_cursors_;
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
  const PhysicalCompoundNode* ephemeral_set_compound_ = nullptr;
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
  compiler_detail::SmallVector<StreamingCorePlan, 1U> streaming_cores_;
  std::optional<PhysicalNodeId> native_compound_root_;
  compiler_detail::SmallVector<NativeProducer, 1U> native_producers_;
  ReadRegisterLayout pooled_read_registers_;
  ReadRegisterLayout* read_registers_ = &pooled_read_registers_;

  std::size_t& next_register_;
  std::uint32_t register_count_ = 0;
  std::uint32_t parameter_count_ = 0;
  compiler_detail::SmallVector<CompactOptionalBytecodeId<RegisterId>, 32U>&
      expression_register_blocks_;
  std::optional<AggregateLoweringState> agg_state_;
  std::span<const BoundExpressionId> global_representative_leaves_;

  std::optional<ProgramBuilder>& builder_;
  compiler_detail::SmallVector<CompactOptionalBytecodeId<ConstantId>, 32U>& literal_constants_;
  std::optional<ConstantId>& null_constant_;
  std::optional<ConstantId>& zero_constant_;
  std::optional<ConstantId>& one_constant_;
  std::optional<ConstantId>& maximum_integer_constant_;
  std::optional<ConstantId> indexed_min_max_null_constant_;
  std::optional<ConstantId> grouped_representative_replace_constant_;
  std::optional<ConstantId> global_representative_replace_constant_;
  compiler_detail::SmallVector<SymbolId, 8U>& collation_symbols_;
  compiler_detail::SmallVector<SymbolId, 8U>& function_symbols_;
  compiler_detail::SmallVector<SymbolId, 8U>& aggregate_function_symbols_;
  std::optional<SymbolId>& binary_symbol_;
  compiler_detail::SmallVector<CompactOptionalBytecodeId<CursorFieldId>, 32U> source_cursor_fields_;
  compiler_detail::SmallVector<std::optional<SourceCursorBinding>, 4U> source_cursor_bindings_;
  compiler_detail::SmallVector<std::uint8_t, 32U> source_field_real_affinity_;
  std::vector<RegisterId> source_snapshot_registers_;
  std::optional<RegisterId> source_rowid_register_;
  std::vector<std::optional<lowering_detail::CoveringIndexExpressionBinding>>
      covering_index_expressions_;
  // Non-owning pointer to stack-local MutationDdlState; null for all read-only SELECT frames.
  MutationDdlState* mut_ = nullptr;
};

}  // namespace modern_sqlite::lowering_detail

#include "plan_lowerer_streaming_templates.hpp"

#endif  // MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_INTERNAL_HPP_
