#ifndef MODERN_SQLITE_SRC_BINDER_STATEMENT_BINDER_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_BINDER_STATEMENT_BINDER_INTERNAL_HPP_

#include "binder_types_internal.hpp"

namespace modern_sqlite::binder_detail {

class StatementBinder final : private OwnedBindErrorSlot, protected BindErrorContext {
 public:
  StatementBinder(SyntaxTree tree, CatalogSnapshotPtr catalog, BindEnvironment environment,
                  BindOptions options, const TriggerBindContext* trigger_context = nullptr,
                  std::unique_ptr<BoundSelect::Impl> recycled_impl = nullptr)
      : OwnedBindErrorSlot(),
        BindErrorContext(OwnedBindErrorSlot::owned_error_slot_),
        owned_impl_(recycled_impl != nullptr
                        ? (recycled_impl->Reinitialize(std::move(tree)), std::move(recycled_impl))
                        : std::make_unique<BoundSelect::Impl>(std::move(tree))),
        impl_(owned_impl_.get()),
        tree_(*impl_->syntax),
        catalog_(std::move(catalog)),
        environment_(environment),
        options_(options),
        trigger_context_(trigger_context) {}

  [[nodiscard]] std::unique_ptr<BoundSelect::Impl> TakeOwnedImplForPool() noexcept {
    if (owned_impl_ != nullptr) {
      owned_impl_->ResetForPool();
    }
    return std::move(owned_impl_);
  }

  [[nodiscard]] bool requires_schema_check() const noexcept { return schema_check_requested_; }

  [[nodiscard]] BindSelectResult RunSelect();

  [[nodiscard]] BindStatementResult RunStatement();

  [[nodiscard]] BindExpected<BoundInsert> RunInsert();

  [[nodiscard]] BindExpected<BoundUpdate> RunUpdate();

  [[nodiscard]] BindExpected<BoundDelete> RunDelete();

  [[nodiscard]] BindExpected<BoundCreateTable> RunCreateTable();

  [[nodiscard]] BindExpected<BoundCreateTableAsSelect> RunCreateTableAsSelect();

  [[nodiscard]] BindExpected<BoundCreateIndex> RunCreateIndex();

  [[nodiscard]] BindExpected<BoundDropObject> RunDropTable();

  [[nodiscard]] BindExpected<BoundDropObject> RunDropIndex();

  [[nodiscard]] BindExpected<BoundReindex> RunReindex();

  [[nodiscard]] BindExpected<BoundCreateVirtualTable> RunCreateVirtualTable();

  [[nodiscard]] BindExpected<BoundSchemaDdl> RunCreateView();

  [[nodiscard]] BindExpected<BoundSchemaDdl> RunDropView();

  [[nodiscard]] BindExpected<BoundSchemaDdl> RunCreateTrigger();

  [[nodiscard]] BindExpected<BoundSchemaDdl> RunDropTrigger();

  [[nodiscard]] BindExpected<BoundPragma> RunPragma();

  [[nodiscard]] BindExpected<BoundAlterTable> RunAlterTable();

  [[nodiscard]] BindExpected<BoundAnalyze> RunAnalyze();

 private:
  StatementBinder(const SyntaxTree& view_tree, BoundSelect::Impl* shared_impl,
                  CatalogSnapshotPtr catalog, BindEnvironment environment, BindOptions options,
                  std::uint32_t* shared_next_source_id, std::vector<ViewId>* shared_active_views,
                  std::uint32_t* shared_next_values_producer_id, BindErrorSlot* shared_error_slot)
      : OwnedBindErrorSlot(),
        BindErrorContext(*shared_error_slot),
        impl_(shared_impl),
        tree_(view_tree),
        catalog_(std::move(catalog)),
        environment_(environment),
        options_(options),
        detached_syntax_tree_(true),
        next_source_id_(shared_next_source_id),
        active_views_(shared_active_views),
        next_values_producer_id_(shared_next_values_producer_id) {}

  [[nodiscard]] BindExpected<BoundSelect> RunSelectInternal();

  [[nodiscard]] BindExpected<BoundStatement> RunStatementInternal();

  [[nodiscard]] BindExpected<std::vector<std::string>> PrepareViewColumns(ViewId view_id,
                                                                          SourceSpan span);

  [[nodiscard]] BindExpected<BoundQueryId> BindViewSubquery(ViewId view_id, SourceSpan span);
  [[nodiscard]] BindExpected<BoundQueryId> BindTempSchemaSubquery(
      SourceSpan span, std::uint16_t database_index = kTempDatabaseIndex);

  [[nodiscard]] BindExpected<BoundQueryId> BindViewRootAsNestedQuery(SelectQueryId view_query,
                                                                     BoundQueryId parent_query,
                                                                     SourceSpan span);

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> ResolveTriggerColumn(
      const DecodedNameParts& qualified_parts, SourceSpan span);

  [[nodiscard]] BindExpected<BoundExpressionId> FinishRaiseBinding(
      const RaiseExpression& raise, SourceSpan span, std::optional<BoundExpressionId> message);

  [[nodiscard]] BindExpected<void> ValidateEnvironment() const;

  [[nodiscard]] BindExpected<void> ValidateWithClauseDuplicates(const WithClause& with) const;

  [[nodiscard]] BindExpected<void> ValidateAllWithClauseDuplicates() const;

  [[nodiscard]] BindExpected<void> InitializeCommon();

  template <typename Output>
  void MoveCommon(Output& output) {
    output.query_owner.emplace(BoundSelect{std::move(owned_impl_)});
  }

  [[nodiscard]] BindExpected<BoundMutationTarget> ResolveMutationTarget(
      const QualifiedName& name, const IndexHint& index_hint = {});

  [[nodiscard]] BindExpected<void> PublishMutationSource(
      const BoundMutationTarget& target, std::optional<SourceSpan> alias = std::nullopt);

  [[nodiscard]] BindExpected<void> PublishUpsertExcludedSource(const BoundMutationTarget& target);

  [[nodiscard]] BindExpected<void> BindInsertUpserts(const InsertStatement& insert,
                                                     BoundInsert::Impl& output);

  [[nodiscard]] BindExpected<void> ResolveUpsertConflictTarget(const UpsertClause& clause,
                                                               const BoundMutationTarget& target,
                                                               const SourceState& target_state,
                                                               BoundUpsertClause& bound_clause);

  [[nodiscard]] BindExpected<void> BindUpsertDoUpdate(const UpsertClause& clause,
                                                      const BoundMutationTarget& target,
                                                      BoundUpsertClause& bound_clause);

  [[nodiscard]] BindExpected<std::optional<BoundMutationField>> LookupMutationField(
      const BoundMutationTarget& target, SourceSpan name_span);

  [[nodiscard]] BindExpected<BoundMutationField> ResolveMutationField(
      const BoundMutationTarget& target, SourceSpan name_span);

  [[nodiscard]] static bool SameMutationField(const BoundMutationField& left,
                                              const BoundMutationField& right) noexcept;

  static void MarkInsertEffectiveness(std::span<BoundInsertValue> values) noexcept;

  static void MarkInsertTargetEffectiveness(std::span<BoundInsertTargetField> fields) noexcept;

  static void MarkUpdateEffectiveness(std::span<BoundUpdateAssignment> assignments) noexcept;

  [[nodiscard]] BindExpected<BoundExpressionId> BindSchemaExpression(
      const SyntaxTree& schema_tree, ExpressionId root, SourceSpan owner_span,
      const BoundMutationTarget* target, bool allow_columns,
      std::vector<bool>* references_column = nullptr, bool* references_rowid = nullptr,
      bool allow_rowid = true, bool require_deterministic = false,
      bool expand_virtual_columns = false,
      ExpressionFlagSource virtual_flag_source = ExpressionFlagSource::ExplicitProperties,
      bool allow_table_qualified = false);

  [[nodiscard]] BindExpected<void> BindTargetGeneratedColumns(BoundMutationTarget& target,
                                                              bool publish_source);

  [[nodiscard]] BindExpected<void> BindTargetCheckConstraints(BoundMutationTarget& target,
                                                              bool publish_source);

  [[nodiscard]] BindExpected<void> BindTargetPartialIndexPredicates(BoundMutationTarget& target,
                                                                    bool publish_source);

  [[nodiscard]] BindExpected<void> BindCreateIndexTargetAndPartial(
      const CreateIndexStatement& index, TableId table_id,
      std::span<const std::uint8_t> expression_terms, BoundCreateIndex::Impl& output);

  [[nodiscard]] BindExpected<void> BindUpdateNotNullDefaults(BoundUpdate::Impl& update);

  [[nodiscard]] BindExpected<void> ValidateCreateCheckExpression(
      ExpressionId root, std::span<const std::string> column_names, bool allow_rowid = true) const;

  [[nodiscard]] BindExpected<void> ValidateCreateGeneratedExpression(
      ExpressionId root, std::span<const std::string> column_names) const;

  [[nodiscard]] BindExpected<void> ValidateCreatePartialIndexWhere(
      ExpressionId root, std::string_view table_name, std::span<const std::string> column_names,
      bool has_rowid) const;

  [[nodiscard]] BindExpected<void> ValidateCreateIndexExpression(
      ExpressionId root, std::span<const std::string> column_names) const;

  [[nodiscard]] static bool HasSqlitePrefix(std::string_view name) noexcept;

  [[nodiscard]] static bool IsDefaultAbort(ConflictAction conflict) noexcept;

  [[nodiscard]] static BindError UnsupportedConflict(SourceSpan span);

  enum class ConstantSyntaxOrigin : std::uint8_t { Statement, Schema };

  [[nodiscard]] BindExpected<void> ValidateCreateDefault(ExpressionId id,
                                                         std::string_view column_name) const;

  [[nodiscard]] BindExpected<void> MaterializeInsertDefaults(BoundInsert::Impl& insert);

  [[nodiscard]] BindExpected<SqlValue> MaterializeSyntaxConstant(const SyntaxTree& tree,
                                                                 ExpressionId id,
                                                                 ConstantSyntaxOrigin origin) const;

  [[nodiscard]] BindExpected<SqlValue> MaterializeSyntaxConstantLeaf(
      const SyntaxTree& tree, ExpressionId id, ConstantSyntaxOrigin origin) const;

  [[nodiscard]] BindExpected<std::shared_ptr<const SqlValue>> MaterializeConstantDefault(
      const SyntaxTree& tree, ExpressionId id, TypeAffinity affinity,
      ConstantSyntaxOrigin origin) const;

  [[nodiscard]] bool LimitsAreRepresentable() const noexcept;

  [[nodiscard]] BoundQuery& Query(BoundQueryId id) noexcept {
    return id.value() == 0U ? impl_->root_query : impl_->nested_queries[id.value() - 1U];
  }

  [[nodiscard]] const BoundQuery& Query(BoundQueryId id) const noexcept {
    return id.value() == 0U ? impl_->root_query : impl_->nested_queries[id.value() - 1U];
  }

  [[nodiscard]] BoundQuery& ActiveQuery() noexcept { return Query(active_query_); }

  [[nodiscard]] const BoundQuery& ActiveQuery() const noexcept { return Query(active_query_); }

  [[nodiscard]] auto CaptureLookup() const noexcept {
    return [this](BoundQueryId id) -> std::optional<std::span<const BoundQueryCapture>> {
      if (id.value() > impl_->nested_queries.size()) {
        return std::nullopt;
      }
      return std::span<const BoundQueryCapture>{Query(id).captures};
    };
  }

  [[nodiscard]] bool OwnsActiveSource(BoundSourceId source) const noexcept;

  [[nodiscard]] bool OwnsAggregateSource(BoundSourceId source) const noexcept;

  [[nodiscard]] bool OwnsQuerySource(BoundSourceId source) const noexcept;

  [[nodiscard]] bool IsQueryAncestor(BoundQueryId ancestor, BoundQueryId descendant) const noexcept;

  [[nodiscard]] static const BoundAggregateContextCapture* FindAggregateContextCapture(
      std::span<const BoundQueryCapture> captures, BoundQueryId owner) noexcept;

  [[nodiscard]] BindExpected<void> MergeAggregateContextCapture(
      std::vector<BoundQueryCapture>& captures, const BoundAggregateContextCapture& candidate);

  [[nodiscard]] BindExpected<void> NormalizeAggregateContextCaptures();

  [[nodiscard]] BindExpected<void> RecordQueryCaptures(BoundExpressionId id);

  [[nodiscard]] BindExpected<void> RecordOwnerAggregateCaptures(BoundExpressionId id);

  [[nodiscard]] BindExpected<void> ReparentExpressionQueries(BoundExpressionId id,
                                                             BoundQueryId previous,
                                                             BoundQueryId owner);

  [[nodiscard]] BindExpected<void> PrepareOuterAggregateInvocation(
      PendingAggregateInvocation& pending);

  [[nodiscard]] BindExpected<void> FinalizeQueryCaptures();

  [[nodiscard]] std::span<const BoundQueryCore> ActiveCores() const noexcept;

  [[nodiscard]] ValuesTypeInfoRange& ActiveValuesTypeInfoRange() noexcept {
    return values_type_info_scope_
        .clauses[static_cast<std::size_t>(values_type_info_scope_.clause)];
  }

  void AppendValuesTypeInfoRange(ValuesTypeInfoRange& target, ValuesTypeInfoRange added) noexcept {
    if (added.first == kNoValuesTypeInfoWork) {
      return;
    }
    auto& work = EnsureCold().values_type_info_work;
    assert(added.first < work.size());
    assert(added.last < work.size());
    if (target.first == kNoValuesTypeInfoWork) {
      target = added;
      return;
    }
    assert(target.last < work.size());
    assert(work[target.last].next == kNoValuesTypeInfoWork);
    work[target.last].next = added.first;
    target.last = added.last;
  }

  void FinishValuesTypeInfoCore() noexcept;

  [[nodiscard]] BindExpected<void> RecordValuesTypeInfoSource(std::size_t construction,
                                                              std::size_t chunk, SourceSpan span);

  [[nodiscard]] ValuesTypeInfoRange ValuesTypeInfoSince(std::size_t previous_tail) const noexcept;

  [[nodiscard]] BindExpected<void> ReplayValuesTypeInfo(ValuesTypeInfoRange source,
                                                        SourceSpan span);

  [[nodiscard]] BindExpected<void> RequireValuesSourceTypes(ValuesTypeInfoRange range);

  struct ScopedCteRestore {
    std::optional<std::size_t>& active;
    std::optional<std::size_t> previous;
    ~ScopedCteRestore() { active = previous; }
  };

  [[nodiscard]] const ActiveCteEntry& CteEntry(CteRef ref) const noexcept;

  [[nodiscard]] std::optional<CteRef> LookupCte(std::string_view name) const noexcept;

  [[nodiscard]] bool IsExpandingCte(SelectQueryId query) const noexcept;

  struct RecursiveCteAnalysis {
    std::size_t recursive_arm_count = 0;
    bool has_multi_ref_arm = false;
  };

  [[nodiscard]] BindExpected<RecursiveCteAnalysis> AnalyzeRecursiveCteArms(
      const SelectStatement& query, std::string_view name) const;

  [[nodiscard]] BindExpected<std::size_t> PushCteScope(const WithClause& with);

  struct SourceQueryPreparation {
    const SelectStatement* syntax;
    PreparedQuerySources* prepared;
    std::size_t next_core = 0;
    std::size_t next_child = 0;
    std::optional<CteRef> cte{};
    bool entered = false;
    bool converted = false;
    bool wrapper_started = false;
    bool has_cte_state = false;
  };

  struct SourceCorePreparation {
    const QueryCore* syntax;
    PreparedSelectCore* prepared;
    const SelectStatement* tail = nullptr;
    const NativeValuesConstruction* values = nullptr;
    std::size_t next_from_subquery = 0;
    std::size_t next_chunk = 0;
    std::size_t next_child = 0;
    bool entered = false;
    bool omit_group = false;
    bool chunk_entered = false;
    bool allow_recursive_from = false;
  };

  struct SourceExpressionPreparation {
    ExpressionId syntax;
    std::size_t next_child = 0;
  };

  struct SourceRowPreparation {
    std::span<const ExpressionId> expressions;
    std::size_t next_child = 0;
  };

  using SourcePreparationFrame = std::variant<SourceQueryPreparation, SourceCorePreparation,
                                              SourceExpressionPreparation, SourceRowPreparation>;

  using SourcePreparationStep = BindExpected<std::optional<SourcePreparationFrame>>;

  [[nodiscard]] static const QueryCore& SyntaxQueryCore(const SelectStatement& query,
                                                        std::size_t index) noexcept;

  [[nodiscard]] std::optional<ExpressionId> SourceExpressionChild(ExpressionId id,
                                                                  std::size_t index) const;

  [[nodiscard]] bool SyntaxHasConstructionCollation(ExpressionId id) const;

  [[nodiscard]] bool SourceCompoundIsConverted(const SelectStatement& query) const;

  [[nodiscard]] static std::optional<ExpressionId> SourceGroupChild(const SelectCore& core,
                                                                    std::size_t index) noexcept;

  [[nodiscard]] static std::optional<ExpressionId> SourceQueryTailChild(
      const SelectStatement& query, bool moved_group, std::size_t index) noexcept;

  [[nodiscard]] static std::optional<ExpressionId> SourceCoreChild(const SelectCore& core,
                                                                   bool omit_group,
                                                                   const SelectStatement* tail,
                                                                   std::size_t index) noexcept;

  [[nodiscard]] RecursiveWorkingTableState* ActiveRecursiveTable() noexcept {
    return (active_recursive_table_.has_value() && cte_.has_value())
               ? &cte_->recursive_tables[*active_recursive_table_]
               : nullptr;
  }

  [[nodiscard]] const RecursiveWorkingTableState* ActiveRecursiveTable() const noexcept {
    return (active_recursive_table_.has_value() && cte_.has_value())
               ? &cte_->recursive_tables[*active_recursive_table_]
               : nullptr;
  }

  [[nodiscard]] SourcePreparationStep AdvanceSourcePreparation(
      SourceQueryPreparation& frame, std::optional<BindError>& pending_error);

  [[nodiscard]] SourcePreparationStep AdvanceSourcePreparation(
      SourceCorePreparation& frame, std::optional<BindError>& pending_error);

  [[nodiscard]] SourcePreparationStep AdvanceSourcePreparation(SourceExpressionPreparation& frame,
                                                               std::optional<BindError>&);

  [[nodiscard]] static SourcePreparationStep AdvanceSourcePreparation(SourceRowPreparation& frame,
                                                                      std::optional<BindError>&);

  [[nodiscard]] BindExpected<void> PrepareSources(SourcePreparationFrame current);

  [[nodiscard]] BindExpected<void> BindQueryWithWithClause(const SelectStatement& select,
                                                           PreparedQuerySources& prepared);

  [[nodiscard]] BindExpected<void> BindQueryWithSourceTypeInfo(
      const SelectStatement& select, bool name_root,
      std::optional<SelectQueryId> syntax_query = std::nullopt);

  template <bool bind_limit_names>
  [[nodiscard]] BindExpected<void> BindQuery(const SelectStatement& select,
                                             PreparedQuerySources& prepared);

  [[nodiscard]] bool HasOrdinaryNameError() const noexcept {
    return ordinary_names_ != nullptr && ordinary_names_->error.has_value();
  }

  [[nodiscard]] BindExpected<void> BindQueryAfterNameError(const SelectStatement& select,
                                                           PreparedQuerySources& prepared);

  [[nodiscard]] BindExpected<void> BindSingleRowDemand(SourceSpan span);

  [[nodiscard]] BindingArenaCheckpoint SaveBindingArena() const noexcept;

  void RestoreBindingArena(const BindingArenaCheckpoint& checkpoint,
                           bool preserve_capture_dependencies = false,
                           bool preserve_deferred_aggregates = false);

  [[nodiscard]] BindExpected<void> BindQueryOrdering(const SelectStatement& select, bool compound);

  [[nodiscard]] NameScopeView CurrentNameScope(BindScope scope) const noexcept;

  [[nodiscard]] NameScopeView QueryCoreNameScope(std::size_t core_index, BindScope scope,
                                                 AggregateOccurrencePhase phase) noexcept;

  [[nodiscard]] static const NameScopeView* VisibleOuterNames(const NameScopeView& scope) noexcept;

  [[nodiscard]] QueryBindingScope SaveQueryScope(BindScope scope);

  void RestoreQueryScope(QueryBindingScope scope);

  struct RestoreMode {
    bool& mode;
    bool previous;
    ~RestoreMode() { mode = previous; }
  };

  [[nodiscard]] BindExpected<BoundExpressionId> BindMutationRhs(ExpressionId id, BindScope scope);

  [[nodiscard]] BindExpected<void> BindSubqueryBody(SelectQueryId syntax_query, BoundQueryId id,
                                                    bool mutation_query, bool binding_only,
                                                    BindScope scope);

  [[nodiscard]] BindExpected<BoundExpressionId> FinishBindSubquery(BoundQueryId query_id,
                                                                   const SourceSpan& span,
                                                                   BindScope scope,
                                                                   bool mutation_query,
                                                                   bool binding_only);

  [[nodiscard]] BindExpected<BoundExpressionId> BindSubquery(const SubqueryExpression& syntax,
                                                             const SourceSpan& span,
                                                             BindScope scope);

  [[nodiscard]] BoundExpressionId ScalarResultExpression(BoundQueryId id) const;

  [[nodiscard]] std::optional<std::string_view> ExpressionDeclaredType(BoundExpressionId id) const;

  void BeginQueryCore();

  void RetainRegisteredCollations();

  void RegisterActiveSourceCollations();

  [[nodiscard]] BindExpected<bool> AggregateInvocationsEquivalent(
      const BoundAggregateInvocation& left, const BoundAggregateInvocation& right) const;

  [[nodiscard]] const BoundAggregateInvocation* AggregateInvocationForExpression(
      BoundExpressionId expression, const BoundAggregateCallExpression& call) const noexcept;

  [[nodiscard]] BindExpected<bool> MatchesBinaryGroupTerm(BoundExpressionId id) const;

  [[nodiscard]] BindExpected<bool> IsConstantOrBinaryGroupTerm(BoundExpressionId id) const;

  [[nodiscard]] BindExpected<BoundExpressionId> AppendLogicalAnd(BoundExpressionId left,
                                                                 BoundExpressionId right);

  struct HavingTransfer {
    BoundExpressionId expression{0};
    bool replaced_with_one = false;
  };

  [[nodiscard]] BindExpected<HavingTransfer> TransferHavingLeaf(BoundExpressionId id);

  [[nodiscard]] BindExpected<HavingTransfer> TransferHavingExpression(BoundExpressionId id);

  [[nodiscard]] BindExpected<void> TransferHavingToWhere();

  [[nodiscard]] BindExpected<void> PublishAggregateLeaves(
      std::span<const BoundSourceCapture> leaves, std::vector<BoundExpressionId>& output);

  [[nodiscard]] bool CanOmitCountOrderingRepresentatives(
      const BoundAggregateProgram& program, const AggregateLeafAnalysisView& view) const;

  [[nodiscard]] BindExpected<void> AnalyzeAggregateLeaves(BoundAggregateProgram& program,
                                                          const AggregateLeafAnalysisView& view);

  [[nodiscard]] BindExpected<void> FinalizeAggregatePhase(BoundAggregateProgram& program,
                                                          AggregateOccurrencePhase phase);

  [[nodiscard]] BindExpected<std::optional<BoundAggregateProgram>> FinalizeAggregateProgram();

  [[nodiscard]] BindExpected<void> FinishSelectQueryCore(SelectQuantifier quantifier);

  [[nodiscard]] BindExpected<void> CheckNativeOnScope(BoundExpressionId id, bool has_right,
                                                      SourceSpan span) const;

  [[nodiscard]] BindExpected<void> BindSelectCoreBody(const SelectCore& core,
                                                      const PreparedSelectCore& prepared);

  [[nodiscard]] bool IsConstantExpression(BoundExpressionId id,
                                          bool allow_truth_tests = true) const;

  using ConstantExpressionMode = binder_detail::ConstantExpressionMode;

  [[nodiscard]] std::optional<BoundExpressionId> BoundOrdinaryChild(BoundExpressionId id,
                                                                    std::size_t index) const;

  [[nodiscard]] bool InspectConstantExpression(BoundExpressionId id,
                                               ConstantExpressionMode mode) const;

  [[nodiscard]] BindExpected<void> BindValuesQueryCore(const ValuesCore& core);

  [[nodiscard]] BindExpected<void> BindValuesAfterNameError(
      const ValuesCore& core, std::span<const BoundValuesChunk> chunks);

  [[nodiscard]] BindExpected<void> BindQueryCore(const QueryCore& core,
                                                 const PreparedSelectCore& prepared);

  void PublishResultColumns();

  [[nodiscard]] static std::string_view CompoundName(CompoundOperator operation) noexcept;

  [[nodiscard]] bool CoreHasWildcard(const SelectCore& core) const;

  [[nodiscard]] std::optional<std::size_t> SyntacticCoreWidth(const QueryCore& core) const;

  [[nodiscard]] BindExpected<void> ValidateSyntacticCompoundWidths(
      const SelectStatement& select) const;

  [[nodiscard]] BindExpected<void> ValidateCompoundWidths(const SelectStatement& select) const;

  [[nodiscard]] BindExpected<void> BindCompoundCollations(SourceSpan span);

  [[nodiscard]] BindExpected<void> RequireResultCollations(
      SourceSpan span, std::span<const BoundResultColumn> results);

  [[nodiscard]] BindExpected<void> RequireCompoundDistinctCollations(const SelectStatement& select);

  [[nodiscard]] BindExpected<void> RequireSetCompoundCollations(SourceSpan span);

  [[nodiscard]] BindExpected<std::optional<std::string>> OrderByName(ExpressionId id);

  [[nodiscard]] static std::optional<std::size_t> FindResultName(
      std::string_view name, std::span<const BoundResultColumn> results,
      std::span<const ResultDefinition> definitions, bool generated_names = false) noexcept;

  void ActivateQueryCore(std::size_t core_index);

  [[nodiscard]] bool OrderByHasExplicitCollation(ExpressionId id) const noexcept;

  [[nodiscard]] bool ResultDefinitionNeedsAggregateOrderingCopy(
      const ResultDefinition& definition, const BoundResultColumn& result) const noexcept;

  [[nodiscard]] BindExpected<void> BindDirectOrderingCopy(std::size_t result_column,
                                                          SourceSpan span);

  [[nodiscard]] BindExpected<void> BindCompoundAggregateOrderingCopies();

  [[nodiscard]] BindExpected<std::optional<std::size_t>> MatchCompoundOrderByExpressions(
      ExpressionId comparable, const auto& results, const NameScopeView& names);

  [[nodiscard]] BindExpected<void> MatchCompoundOrderByCore(const SelectStatement& select,
                                                            std::span<CompoundOrderMatch> matches,
                                                            std::size_t& remaining,
                                                            std::size_t core_index,
                                                            bool allow_generated_names = true);

  [[nodiscard]] BindExpected<void> BindCompoundOrderBy(const SelectStatement& select);

  [[nodiscard]] BindExpected<void> BindGroupBy(const SelectCore& core);

  [[nodiscard]] BindExpected<void> BindLimit(const std::optional<LimitClause>& syntax,
                                             bool requires_value = true);

  [[nodiscard]] BindExpected<void> BindLimitNames(const std::optional<LimitClause>& syntax);

  [[nodiscard]] BindExpected<void> ValidateLimitValues(const std::optional<LimitClause>& syntax);

  void ReserveOutputStorage(const SelectCore& select);

  [[nodiscard]] bool SpanIsValid(SourceSpan span) const noexcept;

  [[nodiscard]] bool IdIsValid(ExpressionId id) const noexcept;

  [[nodiscard]] bool QualifiedNameIsValid(const QualifiedName& name) const noexcept;

  [[nodiscard]] bool ValidateSelectCore(const SelectCore& core) const noexcept;

  [[nodiscard]] bool ValidateQueryCore(const QueryCore& core) const noexcept;

  [[nodiscard]] bool ValidateWithClause(const WithClause& with) const noexcept;

  [[nodiscard]] bool ValidateTree(const SelectStatement& select) const noexcept;

  [[nodiscard]] bool ValidateExpression(const Expression& expression) const noexcept;

  [[nodiscard]] static std::string_view SpanText(const SyntaxTree& tree, SourceSpan span) noexcept {
    return SourceSpanText(tree, span);
  }

  [[nodiscard]] std::string_view SpanText(SourceSpan span) const noexcept {
    return SourceSpanText(tree_, span);
  }

  [[nodiscard]] BindExpected<std::string> Dequote(const SyntaxTree& tree, SourceSpan span) const {
    return DequoteSourceToken(tree, span);
  }

  [[nodiscard]] BindExpected<std::string> Dequote(SourceSpan span) const {
    return DequoteSourceToken(tree_, span);
  }

  [[nodiscard]] BindExpected<DecodedNameParts> NameParts(const QualifiedName& name) const {
    return DecodeQualifiedName(tree_, name);
  }

  [[nodiscard]] BindExpected<void> AssignParameter(const ParameterOccurrence& occurrence,
                                                   ParameterAssignmentState& assignment);

  [[nodiscard]] BindExpected<void> AssignParameters(
      std::span<ParameterOccurrence> precollected = {}, bool already_sorted = false);

  [[nodiscard]] bool ConstructionHasSubquery(ExpressionId id) const noexcept;

  [[nodiscard]] bool ConstructionHasFunction(ExpressionId id,
                                             bool children_have_function = false) const;

  [[nodiscard]] ConstructionProperties ActiveConstruction() const noexcept;

  [[nodiscard]] ConstructionProperties InputConstruction(
      BoundExpressionId left, BoundExpressionId right,
      std::optional<BoundOnOrigin> on_origin) const noexcept;

  [[nodiscard]] bool IsParserTimeConstant(ExpressionId id,
                                          ParserConstantMode mode = ParserConstantMode::Normal);

  [[nodiscard]] std::optional<bool> ParserConstantTerminal(ExpressionId id,
                                                           ParserConstantMode mode);

  [[nodiscard]] std::optional<ExpressionId> ParserConstantChild(ExpressionId id, std::size_t index,
                                                                ParserConstantMode mode) const;

  [[nodiscard]] bool FinishParserConstant(ExpressionId id);

  [[nodiscard]] std::optional<SourceSpan> FirstConstructionCollation(
      std::span<const ExpressionId> children) const noexcept;

  [[nodiscard]] BindExpected<void> NormalizeExpressionConstruction(ExpressionId id);

  template <typename Visitor>
  void VisitSyntaxQueryCores(Visitor&& visitor) const {
    const auto visit_query = [&](const SelectStatement& query) {
      visitor(query.first);
      for (const CompoundTerm& term : query.compounds) {
        visitor(term.core);
      }
    };
    if (const auto* root = std::get_if<SelectStatement>(&tree_.statement()); root != nullptr) {
      visit_query(*root);
    }
    for (const SelectStatement& query : tree_.select_queries()) {
      visit_query(query);
    }
  }

  [[nodiscard]] bool HasMultirowValues() const;

  [[nodiscard]] bool NeedsConstructionNormalization() const;

  [[nodiscard]] BindExpected<void> PrepareConstructionValuesRow(
      const ValuesCore& core, std::size_t row, BoundValuesProducerId producer,
      ExpressionPreparationPhase phase = ExpressionPreparationPhase::Ordinary);

  [[nodiscard]] BindExpected<void> ConstructValuesRow(NativeValuesConstruction& construction,
                                                      std::size_t row);

  [[nodiscard]] BindExpected<void> NormalizeConstruction();

  [[nodiscard]] BindExpected<BoundSourceId> AllocateSourceId(SourceSpan span);

  [[nodiscard]] std::string_view InternSourceString(std::string_view value);

  [[nodiscard]] std::string_view InternSyntaxSlice(std::string_view value) {
    return detached_syntax_tree_ ? InternSourceString(value) : value;
  }

  [[nodiscard]] BindExpected<void> PropagateChildCaptures(BoundQueryId child_id, SourceSpan span);

  [[nodiscard]] BindExpected<BoundQueryId> BindDerivedTableQuery(SelectQueryId syntax_query,
                                                                 SourceSpan span);

  static constexpr std::size_t kMaximumCteExpansionDepth = 32U;

  static constexpr std::size_t kMaximumExpandedCteQueries = 512U;

  [[nodiscard]] BindExpected<BoundQueryId> BindNonRecursiveCteQuery(CteRef cte_ref,
                                                                    SourceSpan span);

  [[nodiscard]] BindExpected<std::optional<BoundCollationId>> ExplicitOrderByCollation(
      ExpressionId id);

  [[nodiscard]] BindExpected<std::vector<BoundRecursiveOrderTerm>> BindRecursiveOrderBy(
      const SelectStatement& query, BoundQueryId base_id, std::span<const BoundQueryId> step_ids,
      std::span<const BoundCollationId> column_collations);

  [[nodiscard]] BindExpected<BoundQueryId> BindRecursiveCteQuery(CteRef cte_ref, SourceSpan span);

  [[nodiscard]] BindExpected<BoundQueryId> BindSourceSubquery(
      const TableSourceDefinition& definition, const TableSource& source);

  [[nodiscard]] BindExpected<void> BindSource(const SelectCore& select,
                                              const PreparedSelectCore& prepared);

  [[nodiscard]] BoundSourceColumnId JoinedColumnRepresentative(
      BoundSourceColumnId id) const noexcept;

  [[nodiscard]] BindExpected<BoundExpressionId> BindJoinedValue(BoundSourceColumnId id,
                                                                SourceSpan span,
                                                                ExpressionFlagSource flag_source);

  [[nodiscard]] BindExpected<BoundExpressionId> AppendJoinedCoalesce(
      std::vector<BoundExpressionId> arguments, SourceSpan span, ExpressionFlagSource flag_source,
      bool has_function_flag);

  [[nodiscard]] BindExpected<BoundExpressionId> AppendJoinedCoalesce(
      BoundExpressionId left, BoundExpressionId right, SourceSpan span,
      ExpressionFlagSource flag_source);

  [[nodiscard]] bool JoinedValueMatches(BoundSourceColumnId column, BoundExpressionId value) const;

  template <typename Column>
  [[nodiscard]] static std::optional<std::size_t> FindNamedSourceColumn(
      std::string_view name, std::span<const Column> columns) noexcept {
    for (std::size_t index = 0; index < columns.size(); ++index) {
      if (NamesEqual(columns[index].name, name)) {
        return index;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<std::size_t> FindSourceColumn(const TableSourceDefinition& source,
                                                            std::string_view name) const noexcept;

  [[nodiscard]] const CatalogTable* SourceCatalogTable(
      const TableSourceDefinition& definition) const noexcept;

  [[nodiscard]] std::string_view PreparedColumnName(const PreparedTableSource& source,
                                                    std::size_t column) const noexcept;

  [[nodiscard]] static bool PreparedColumnIsMerged(const PreparedTableSource& source,
                                                   std::size_t column) noexcept;
  [[nodiscard]] static bool PreparedColumnIsHidden(const PreparedTableSource& source,
                                                   std::size_t column) noexcept;
  [[nodiscard]] static ParenthesizedColumnVisibility PreparedColumnVisibility(
      const PreparedTableSource& source, std::size_t column) noexcept;
  void PrepareParenthesizedJoinColumns(const SelectCore& core, PreparedSelectCore& prepared) const;

  [[nodiscard]] std::optional<PreparedColumnPosition> FindVisibleLeftColumn(
      std::string_view name, std::span<const PreparedTableSource> sources,
      std::size_t end) const noexcept;

  template <typename Visitor>
  [[nodiscard]] BindExpected<void> VisitUsingContributors(
      std::string_view name, SourceSpan span, std::span<const PreparedTableSource> sources,
      std::size_t begin, std::size_t end, Visitor&& visitor) const {
    for (std::size_t index = begin; index < end; ++index) {
      const auto column = FindSourceColumn(sources[index].definition, name);
      if (!column.has_value()) {
        continue;
      }
      if (!PreparedColumnIsMerged(sources[index], *column)) {
        return std::unexpected(
            BinderError(BindErrorCode::JoinConditionScope, span,
                        "ambiguous reference to " + std::string{name} + " in USING()"));
      }
      if (auto visited = visitor(PreparedColumnPosition{.source = index, .column = *column});
          !visited.has_value()) {
        return visited;
      }
    }
    return {};
  }

  [[nodiscard]] BoundSourceColumnId BoundPreparedColumn(PreparedColumnPosition position) const;

  [[nodiscard]] BindExpected<std::size_t> BindUsingColumn(std::size_t source_index,
                                                          const PreparedUsingColumn& prepared,
                                                          bool right_core);

  template <typename ExpressionHeight>
  [[nodiscard]] std::size_t ComputeExpressionSyntaxHeight(
      ExpressionId id, const ExpressionHeight& expression_height) const {
    if (!syntax_normalization_.empty() &&
        syntax_normalization_[id.value].constant != ParserConstant::None) {
      return 1U;
    }
    return std::visit(
        [this, id, &expression_height](const auto& payload) -> std::size_t {
          using Payload = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<Payload, LiteralExpression> ||
                        std::is_same_v<Payload, VariableExpression> ||
                        std::is_same_v<Payload, WildcardExpression>) {
            return 1;
          } else if constexpr (std::is_same_v<Payload, IdentifierExpression>) {
            return payload.name.parts.size();
          } else if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
            return expression_height(payload.inner);
          } else if constexpr (std::is_same_v<Payload, CollateExpression>) {
            return syntax_normalization_.empty() ? expression_height(payload.operand) : 1U;
          } else if constexpr (std::is_same_v<Payload, InExpression>) {
            const auto form = syntax_normalization_.empty()
                                  ? InSyntaxForm::List
                                  : syntax_normalization_[id.value].membership;
            if (form == InSyntaxForm::EmptyDiscarded) {
              return 1U;
            }
            std::size_t height = expression_height(payload.operand);
            if (form == InSyntaxForm::EmptyPreserved) {
              return std::min(height + 1U, kMaximumExpressionConstructionDepth + 1U);
            }
            for (const auto value : payload.values) {
              height = std::max(height, expression_height(value) +
                                            (form == InSyntaxForm::SingletonEquality ? 1U : 0U));
            }
            return std::min(height + (payload.negated ? 2U : 1U),
                            kMaximumExpressionConstructionDepth + 1U);
          } else {
            std::size_t height = 0;
            if constexpr (std::is_same_v<Payload, UnaryExpression>) {
              height = expression_height(payload.operand);
              if (!syntax_normalization_.empty() &&
                  (payload.op == UnaryOperator::Positive ||
                   payload.op == UnaryOperator::Negative) &&
                  syntax_normalization_[payload.operand.value].unary_positive) {
                return height;
              }
            } else if constexpr (std::is_same_v<Payload, CastExpression> ||
                                 std::is_same_v<Payload, NullTestExpression>) {
              height = expression_height(payload.operand);
            } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
              height = std::max({expression_height(payload.operand), expression_height(payload.low),
                                 expression_height(payload.high)});
            } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
              if (payload.base.has_value()) {
                height = std::max(height, expression_height(*payload.base));
              }
              for (const CaseWhenClause& branch : payload.branches) {
                height = std::max(
                    {height, expression_height(branch.when), expression_height(branch.then)});
              }
              if (payload.else_expression.has_value()) {
                height = std::max(height, expression_height(*payload.else_expression));
              }
            } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
              height = std::max(expression_height(payload.left), expression_height(payload.right));
              if (payload.escape.has_value()) {
                height = std::max(height, expression_height(*payload.escape));
              }
            } else if constexpr (std::is_same_v<Payload, SubqueryExpression>) {
              height = SelectExpressionHeight(tree_.select_query(payload.query), expression_height);
            } else if constexpr (std::is_same_v<Payload, RaiseExpression>) {
              if (payload.message.has_value()) {
                height = expression_height(*payload.message);
              }
            } else {
              static_assert(std::is_same_v<Payload, FunctionCallExpression>);
              for (const ExpressionId argument : payload.arguments) {
                height = std::max(height, expression_height(argument));
              }
              if (syntax_normalization_.empty()) {
                for (const OrderingTerm& term : payload.order_by) {
                  height = std::max(height, expression_height(term.expression));
                }
                if (payload.filter.has_value()) {
                  height = std::max(height, expression_height(*payload.filter));
                }
              }
            }
            return std::min(height + 1U, kMaximumExpressionConstructionDepth + 1U);
          }
        },
        tree_.expression(id).payload);
  }

  [[nodiscard]] std::size_t ExpressionSyntaxHeight(ExpressionId id) const;

  [[nodiscard]] std::optional<ExpressionId> SyntaxHeightChild(ExpressionId id,
                                                              std::size_t index) const;

  [[nodiscard]] static std::size_t CombinedConditionHeight(std::size_t height,
                                                           std::size_t added) noexcept;

  [[nodiscard]] BindExpected<void> PrepareJoinedColumns(const SelectCore& core,
                                                        PreparedSelectCore& prepared,
                                                        std::optional<BindError>& pending_error);

  [[nodiscard]] BindExpected<void> PrepareSelectCoreSources(
      const SelectCore& core, PreparedSelectCore& prepared,
      std::optional<BindError>& pending_error);

  [[nodiscard]] BindExpected<void> BindJoinedColumns(const SelectCore& core,
                                                     const PreparedSelectCore& prepared);

  static void DeduplicateDerivedColumnNames(std::vector<std::string>& names);

  [[nodiscard]] BindExpected<std::vector<std::string>> PrepareDerivedTableColumns(
      SelectQueryId subquery_id) const;

  [[nodiscard]] TypeAffinity DerivedColumnAffinityFromCores(
      std::span<const BoundQueryCore> primary_cores, std::size_t column,
      std::span<const BoundQueryId> extra_queries = {}) const noexcept;

  [[nodiscard]] TypeAffinity DerivedColumnAffinity(const BoundQuery& subquery,
                                                   std::size_t column) const noexcept;

  [[nodiscard]] BindExpected<TableSourceDefinition> ResolveTableSourceDefinition(
      const TableSource& source);

  [[nodiscard]] BindExpected<void> BindTableSource(
      const TableSource& source, const TableSourceDefinition& definition,
      std::optional<BoundQueryId> bound_subquery = std::nullopt);

  [[nodiscard]] BindFailure SchemaLookupError(BindErrorCode code, SourceSpan span,
                                              std::string detail) const;

  [[nodiscard]] BindExpected<TableSourceDefinition> NoSuchTable(SourceSpan span) const;

  [[nodiscard]] BindExpected<void> BindParenthesizedJoinResults(const SelectCore& select,
                                                                const PreparedSelectCore& prepared);

  [[nodiscard]] BindExpected<void> BindResults(const SelectCore& select,
                                               const PreparedSelectCore& prepared);

  [[nodiscard]] ExpressionId OrderByCore(ExpressionId id) const noexcept;

  [[nodiscard]] BindExpected<std::optional<std::size_t>> OrderByAlias(ExpressionId id);

  [[nodiscard]] BindExpected<std::optional<std::int64_t>> OrderByOrdinal(ExpressionId id);

  [[nodiscard]] BindExpected<std::optional<std::int64_t>> ClassifyOrderByInteger(
      ExpressionId id, bool allow_collate);

  [[nodiscard]] BindExpected<BoundExpressionId> BindOrderByResultReference(
      ExpressionId id, std::size_t result_index);

  [[nodiscard]] BindExpected<BoundExpressionId> BindOrderByResultReference(
      ExpressionId id, BoundExpressionId target);

  [[nodiscard]] NativeExpressionComparison NativeComparison() const noexcept;

  [[nodiscard]] BindExpected<bool> NativeExpressionsEquivalent(
      BoundExpressionId left_id, BoundExpressionId right_id,
      bool allow_root_collation = false) const;

  [[nodiscard]] BindExpected<void> BindOrderBy(const SelectStatement& select);

  [[nodiscard]] ResolvedSourceColumnMetadata ResolveSourceColumnMetadata(
      BoundSourceColumnId id) const noexcept;

  void RecordNonCatalogColumnMeta(NonCatalogColumnMeta meta);

  void NoteSourceStateAdded(const SourceState& added) noexcept;

  void PopulateImplicitResultMetadata(
      BoundExpressionId expression, SourceSpan span, BoundResultColumn& result,
      std::optional<std::string_view> synthetic_name = std::nullopt);

  [[nodiscard]] bool WildcardUsesJoinedScope(std::span<const TableSource> from, std::size_t owner,
                                             std::string_view name) const noexcept;

  template <typename Source>
  [[nodiscard]] bool HasInnerParenWildcardMatch(const Source& owner,
                                                const DecodedNameParts& qualifier) const noexcept {
    const std::span<const std::string> col_qualifiers = SourceColumnQualifiers(owner);
    if (col_qualifiers.empty()) {
      return false;
    }
    const std::span<const std::string> col_schemas = SourceColumnSchemas(owner);
    const std::span<const ParenthesizedColumnVisibility> col_vis = SourceColumnVisibility(owner);
    for (std::size_t index = 0; index < owner.source_column_count; ++index) {
      const ParenthesizedColumnVisibility vis =
          index < col_vis.size() ? col_vis[index] : ParenthesizedColumnVisibility::Both;
      if (vis == ParenthesizedColumnVisibility::UnqualifiedOnly || index >= col_qualifiers.size()) {
        continue;
      }
      if (ColumnQualifierMatches(col_qualifiers[index],
                                 index < col_schemas.size() ? std::string_view{col_schemas[index]}
                                                            : std::string_view{},
                                 qualifier)) {
        return true;
      }
    }
    return false;
  }

  template <typename Source, typename IsMerged, typename Visitor>
  [[nodiscard]] BindExpected<void> VisitWildcardColumns(
      const std::optional<DecodedNameParts>& qualifier, std::span<const Source> sources,
      IsMerged&& is_merged, Visitor&& visitor) const {
    for (std::size_t owner_index = 0; owner_index < sources.size(); ++owner_index) {
      const Source& owner = sources[owner_index];
      const std::span<const std::string> col_qualifiers = SourceColumnQualifiers(owner);
      const std::span<const std::string> col_schemas = SourceColumnSchemas(owner);
      const std::span<const ParenthesizedColumnVisibility> col_vis = SourceColumnVisibility(owner);
      const bool inner_match =
          qualifier.has_value() && HasInnerParenWildcardMatch(owner, *qualifier);
      const bool whole_match =
          !qualifier.has_value() || (!inner_match && WildcardQualifierMatches(owner, *qualifier));
      if (!whole_match && col_qualifiers.empty()) {
        continue;
      }
      for (std::size_t index = 0; index < owner.source_column_count; ++index) {
        const ParenthesizedColumnVisibility vis =
            index < col_vis.size() ? col_vis[index] : ParenthesizedColumnVisibility::Both;
        if (!whole_match) {
          if (vis == ParenthesizedColumnVisibility::UnqualifiedOnly ||
              index >= col_qualifiers.size() ||
              !ColumnQualifierMatches(col_qualifiers[index],
                                      index < col_schemas.size()
                                          ? std::string_view{col_schemas[index]}
                                          : std::string_view{},
                                      *qualifier)) {
            continue;
          }
        } else if (vis == ParenthesizedColumnVisibility::QualifiedOnly) {
          continue;
        }
        if (!qualifier.has_value() && is_merged(owner_index, index)) {
          continue;
        }
        if (auto visited = visitor(owner_index, index); !visited.has_value()) {
          return visited;
        }
      }
    }
    return {};
  }

  [[nodiscard]] static std::span<const std::string> SourceColumnQualifiers(
      const SourceState& source) noexcept {
    return source.column_qualifiers();
  }

  [[nodiscard]] static std::span<const std::string> SourceColumnQualifiers(
      const PreparedTableSource& source) noexcept {
    return source.definition.subquery_column_qualifiers();
  }

  [[nodiscard]] static std::span<const std::string> SourceColumnSchemas(
      const SourceState& source) noexcept {
    return source.column_schemas();
  }

  [[nodiscard]] static std::span<const std::string> SourceColumnSchemas(
      const PreparedTableSource& source) noexcept {
    return source.definition.subquery_column_schemas();
  }

  [[nodiscard]] static std::span<const ParenthesizedColumnVisibility> SourceColumnVisibility(
      const SourceState& source) noexcept {
    return source.column_visibility();
  }

  [[nodiscard]] static std::span<const ParenthesizedColumnVisibility> SourceColumnVisibility(
      const PreparedTableSource& source) noexcept {
    return source.definition.subquery_column_visibility();
  }

  [[nodiscard]] bool ColumnQualifierMatches(std::string_view column_qualifier,
                                            std::string_view column_schema,
                                            const DecodedNameParts& parts) const noexcept {
    if (column_qualifier.empty() || parts.empty() || parts.size() > 2U) {
      return false;
    }
    if (parts.size() == 2U) {
      if (column_schema.empty() || !NamesEqual(parts.front(), column_schema)) {
        return false;
      }
    }
    return NamesEqual(parts.back(), column_qualifier);
  }

  [[nodiscard]] BindExpected<void> BindWildcardColumn(
      std::size_t owner_index, BoundSourceColumnId column_id, SourceSpan span,
      const std::optional<DecodedNameParts>& wildcard_qualifier, std::span<const TableSource> from);

  [[nodiscard]] BindExpected<void> ExpandWildcard(const std::optional<DecodedNameParts>& qualifier,
                                                  SourceSpan span,
                                                  std::span<const TableSource> from);

  [[nodiscard]] bool WildcardQualifierMatches(std::string_view name,
                                              std::optional<std::string_view> alias,
                                              bool schema_table, bool subquery,
                                              std::string_view schema_name,
                                              const DecodedNameParts& parts) const noexcept;

  [[nodiscard]] bool WildcardQualifierMatches(const SourceState& source,
                                              const DecodedNameParts& parts) const noexcept;

  [[nodiscard]] bool WildcardQualifierMatches(const PreparedTableSource& source,
                                              const DecodedNameParts& parts) const noexcept;

  [[nodiscard]] bool ResolutionHeightAllowed(std::size_t height) const noexcept;

  [[nodiscard]] BindFailure ResolutionHeightError(SourceSpan span) const;

  [[nodiscard]] BindExpected<void> ValidateResolutionHeight(std::size_t height,
                                                            SourceSpan span) const;

  [[nodiscard]] BindExpected<BoundExpressionId> RejectExpression(BindErrorCode code,
                                                                 const SourceSpan& span,
                                                                 std::string_view message) const;

  [[nodiscard]] BindExpected<BoundExpressionId> RejectResolutionHeight(
      const SourceSpan& span) const;

  enum class BindingPhase : std::uint8_t {
    Enter,
    Parenthesized,
    UnaryOperand,
    BinaryLeft,
    BinaryRight,
    BinaryEscape,
    NameNullOperand,
    NameIsRight,
    NameIsLeft,
    CollationOperand,
    CastOperand,
    NullTestOperand,
    BetweenOperand,
    BetweenLow,
    BetweenHigh,
    CaseChildren,
    RaiseMessage,
    MembershipOperand,
    MembershipValues,
    ScalarArguments,
    LazyArguments,
    LikelihoodOperand,
    LikelihoodArguments,
    InvalidArguments,
    AggregateArguments,
    AggregateOrdering,
    AggregateFilter,
  };

  struct AggregateBindingWork {
    BindingArenaCheckpoint checkpoint{};
    std::size_t capture_prefix = 0;
    BindScope argument_scope{};
    BindScope modifier_scope{};
    bool discarded_local_order = false;
    std::vector<BoundOrderingTerm> order_by{};
    std::optional<BoundExpressionId> filter{};
  };

  static constexpr std::uint32_t kNoAggregateWork = std::numeric_limits<std::uint32_t>::max();

  struct BindingFrame {
    ExpressionId syntax;
    BindScope scope;
    BindingPhase phase = BindingPhase::Enter;
    BoundExpressionId left{0};
    std::size_t next_argument = 0;
    std::vector<BoundExpressionId> arguments{};
    DecodedNamePart name{};
    const ScalarFunction* scalar = nullptr;
    SpecialScalarKind special = SpecialScalarKind::None;
    InSyntaxForm membership = InSyntaxForm::List;
    std::optional<double> probability{};
    bool wrong_arity = false;
    bool children_have_function = false;
    bool nonvalue_child = false;
    const AggregateFunction* aggregate = nullptr;
    std::uint32_t aggregate_work_index = kNoAggregateWork;
  };

  struct AggregateWorkStorage {
    std::optional<AggregateBindingWork> primary{};
    std::vector<AggregateBindingWork> overflow{};

    [[nodiscard]] std::uint32_t depth() const noexcept {
      return primary.has_value() ? static_cast<std::uint32_t>(1U + overflow.size()) : 0U;
    }

    [[nodiscard]] std::pair<std::uint32_t, AggregateBindingWork&> Push() {
      if (!primary.has_value()) {
        return {0U, primary.emplace(AggregateBindingWork{})};
      }
      const auto index = static_cast<std::uint32_t>(1U + overflow.size());
      overflow.push_back(AggregateBindingWork{});
      return {index, overflow.back()};
    }

    [[nodiscard]] AggregateBindingWork* Lookup(std::uint32_t index) noexcept {
      if (index == kNoAggregateWork) {
        return nullptr;
      }
      if (index == 0U) {
        return primary.has_value() ? &*primary : nullptr;
      }
      const std::size_t slot = static_cast<std::size_t>(index) - 1U;
      return slot < overflow.size() ? &overflow[slot] : nullptr;
    }

    void Truncate(std::uint32_t saved_depth) noexcept {
      if (saved_depth == 0U) {
        overflow.clear();
        primary.reset();
        return;
      }
      const std::size_t keep_overflow = static_cast<std::size_t>(saved_depth) - 1U;
      if (overflow.size() > keep_overflow) {
        overflow.resize(keep_overflow);
      }
    }
  };

  struct BindingChild {
    ExpressionId syntax;
    BindScope scope;
  };

  struct UnmaterializedQuery {};

  struct SuppressedNameFailure {};

  struct AbortedNameWalk {};

  using BindingCompletion =
      std::variant<BoundExpressionId, UnmaterializedQuery, SuppressedNameFailure, AbortedNameWalk>;

  template <BindingPurpose purpose>
  using BindingOutput = std::conditional_t<purpose == BindingPurpose::Executable, BoundExpressionId,
                                           BindingCompletion>;

  using BindingStep = std::variant<BoundExpressionId, BindingChild, UnmaterializedQuery,
                                   SuppressedNameFailure, AbortedNameWalk>;

  using BindingStepResult = BindExpected<BindingStep>;

  using BindingRootMethod = BindExpected<BoundExpressionId> (StatementBinder::*)(ExpressionId,
                                                                                 BindScope);

  [[nodiscard]] static BindingStepResult CompleteBinding(BindExpected<BoundExpressionId> bound);

  [[nodiscard]] static BindingStepResult DescendBinding(ExpressionId syntax, BindScope scope);

  [[nodiscard]] bool CanProduceBindingValue(const BindingFrame& frame) const noexcept;

  [[nodiscard]] BindingStep CompleteNameBindingWithoutValue() const;

  [[nodiscard]] BindExpected<BoundExpressionId> RequireBindingValue(
      BindExpected<BindingCompletion> completion, SourceSpan span) const;

  template <BindingPurpose purpose = BindingPurpose::Executable>
  [[nodiscard]] BindExpected<BindingOutput<purpose>> BindExpression(ExpressionId id,
                                                                    BindScope scope,
                                                                    std::size_t root_height = 0);

  [[nodiscard]] BindExpected<BoundExpressionId> RecordExpressionOrigin(BoundExpressionId bound,
                                                                       ExpressionId syntax);

  class CreateTableBuilder;
  class WindowSelectCoreRewriter;
  struct ScopedLeafBindingState;

  [[nodiscard]] BindExpected<BoundExpressionId> BindExecutableLeaf(ExpressionId id, BindScope scope,
                                                                   std::size_t root_height);

  [[nodiscard]] BindExpected<BoundExpressionId> BindExecutableBinaryLeaves(
      ExpressionId id, const BinaryExpression& bin, SourceSpan span, BindScope scope,
      std::size_t root_height);

  [[nodiscard]] BindingRootMethod SelectBindingRoot(ExpressionId id) const;

  [[nodiscard]] std::size_t BindingRootHeight(ExpressionId id, std::size_t requested_height) const;

  [[nodiscard]] BindExpected<BoundExpressionId> BindOrdinaryNameExpression(ExpressionId id,
                                                                           BindScope scope);

  template <typename Payload>
  [[nodiscard]] BindExpected<BoundExpressionId> BindLeafPayload(ExpressionId id, BindScope scope) {
    const Expression& expression = tree_.expression(id);
    const auto& payload = std::get<Payload>(expression.payload);
    if constexpr (std::is_same_v<Payload, LiteralExpression>) {
      return BindLiteral(payload, expression.span, scope);
    } else if constexpr (std::is_same_v<Payload, VariableExpression>) {
      return BindVariable(id, payload, expression.span);
    } else if constexpr (std::is_same_v<Payload, IdentifierExpression>) {
      return BindIdentifier(payload, scope);
    } else {
      static_assert(std::is_same_v<Payload, SubqueryExpression>);
      return BindSubquery(payload, expression.span, scope);
    }
  }

  void ActivateBindingExpression(ExpressionId id, const BindScope& scope,
                                 bool children_have_function = false);

  [[nodiscard]] bool RecoverFunctionNameAbort(BindingFrame& frame) const;

  [[nodiscard]] BindExpected<BindingCompletion> BindExpressionLoopCore(ExpressionId id,
                                                                       BindScope scope);

  template <BindingPurpose purpose = BindingPurpose::Executable>
  [[nodiscard]] BindExpected<BindingOutput<purpose>> BindExpressionLoop(ExpressionId id,
                                                                        BindScope scope);

  [[nodiscard]] BindExpected<BoundExpressionId> BindNormalizedExpression(ExpressionId id,
                                                                         BindScope);

  [[nodiscard]] bool IsOrdinaryNameIdentifier(ExpressionId id) const;

  [[nodiscard]] bool IsOrdinaryNameNullTest(const BinaryExpression& binary) const;

  [[nodiscard]] std::optional<ExpressionId> OrdinaryNameIsRight(
      const BinaryExpression& binary) const;

  [[nodiscard]] bool OrdinaryNameCallbackContinues(ExpressionId id) const;

  [[nodiscard]] BindingStepResult BeginBinding(BindingFrame& frame);

  [[nodiscard]] BindingStepResult BeginMembershipBinding(BindingFrame& frame,
                                                         const InExpression& membership,
                                                         SourceSpan span);

  [[nodiscard]] bool HasWildcardArgument(const FunctionCallExpression& call) const;

  template <typename Value>
  [[nodiscard]] BindExpected<void> RecordOrdinaryNameDiagnostic(BindExpected<Value> result) {
    assert(ordinary_names_ != nullptr);
    if (result.has_value()) {
      return {};
    }
    if (CurrentErrorCode() == BindErrorCode::InternalInvariant || CurrentErrorRequiresValue()) {
      return std::unexpected(result.error());
    }
    ordinary_names_->error = TakeFailure();
    return {};
  }

  [[nodiscard]] BindExpected<BoundExpressionId> RejectAggregateMisuse(
      const AggregateFunction& function, SourceSpan span) const;

  [[nodiscard]] BindingStepResult BeginFunctionBinding(BindingFrame& frame,
                                                       const FunctionCallExpression& call,
                                                       SourceSpan span);

  [[nodiscard]] BindingStepResult FinishFunctionBinding(BindingFrame& frame,
                                                        const FunctionCallExpression& call,
                                                        SourceSpan span);

  [[nodiscard]] BindingStepResult ResumeBinding(BindingFrame& frame,
                                                const BindingCompletion& completion);

  [[nodiscard]] BindingStepResult ResumeAggregateBinding(BindingFrame& frame,
                                                         const BoundExpressionId* child);

  [[nodiscard]] BindingStepResult BeginAggregateBinding(BindingFrame& frame,
                                                        const FunctionCallExpression& call,
                                                        SourceSpan span, bool has_wildcard);

  [[nodiscard]] BindingStepResult BeginAggregateModifiers(BindingFrame& frame,
                                                          const FunctionCallExpression& call,
                                                          SourceSpan span,
                                                          AggregateBindingWork& work);

  [[nodiscard]] BindingStepResult NextAggregateModifier(BindingFrame& frame,
                                                        const FunctionCallExpression& call,
                                                        SourceSpan span,
                                                        AggregateBindingWork& work);

  [[nodiscard]] BindingStepResult FinishAggregateBinding(BindingFrame& frame,
                                                         const FunctionCallExpression& call,
                                                         SourceSpan span,
                                                         AggregateBindingWork& work);

  [[nodiscard]] BindingStepResult NextMembershipValue(BindingFrame& frame,
                                                      const InExpression& membership,
                                                      SourceSpan span);

  [[nodiscard]] BindExpected<BoundExpressionId> BindUnsupportedExpression(ExpressionId id,
                                                                          BindScope);

  [[nodiscard]] BindExpected<BoundExpressionId> AppendLiteralToken(const LiteralExpression& literal,
                                                                   SourceSpan span,
                                                                   ExpressionProperties properties);

  [[nodiscard]] BindExpected<BoundExpressionId> BindLiteral(const LiteralExpression& literal,
                                                            const SourceSpan& span,
                                                            BindScope scope);

  [[nodiscard]] BindExpected<void> ValidateLiteralToken(const LiteralExpression& literal,
                                                        bool allow_default_name = false) const;

  [[nodiscard]] BindExpected<void> ValidateLiteralToken(const SyntaxTree& tree,
                                                        const LiteralExpression& literal,
                                                        bool allow_default_name) const;

  [[nodiscard]] BindExpected<BoundExpressionId> BindVariable(ExpressionId id,
                                                             const VariableExpression&,
                                                             const SourceSpan& span);

  [[nodiscard]] BindExpected<BoundExpressionId> BindIdentifier(
      const IdentifierExpression& identifier, BindScope scope);

  [[nodiscard]] BindExpected<BoundExpressionId> BindExpressionTemplateCopy(
      ExpressionId syntax, const NameScopeView& definition_scope, BindScope copy_scope,
      SourceSpan span, bool hide_result_aliases);

  [[nodiscard]] BindExpected<BoundExpressionId> BindResultDefinitionCopy(
      const ResultDefinition& definition, const NameScopeView& definition_scope,
      BindScope copy_scope, SourceSpan span);

  [[nodiscard]] BindExpected<void> ValidateExpressionSyntax(ExpressionId syntax,
                                                            const NameScopeView& definition_scope,
                                                            BindScope validation_scope,
                                                            SourceSpan span);

  [[nodiscard]] static BindScope ResultValueScope(const NameScopeView& definition_scope) noexcept;

  [[nodiscard]] BindExpected<void> ValidateResultDefinition(std::size_t definition_index,
                                                            const NameScopeView& definition_scope,
                                                            SourceSpan span);

  [[nodiscard]] BindExpected<void> ValidateResultDefinitionsInSyntaxOrder(
      const NameScopeView& definition_scope);

  [[nodiscard]] BindExpected<BoundExpressionId> BindAliasReference(
      std::size_t result_index, const NameScopeView& definition_scope, SourceSpan span,
      AliasAggregatePermissions permissions, std::optional<BoundQueryId> context = std::nullopt);

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> ResolveSingleName(
      std::string_view name, SourceSpan span, BindScope scope);

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> ResolveNameInScope(
      std::string_view name, SourceSpan span, std::optional<SourceQualification> qualification,
      const NameScopeView& scope, AggregatePermission consumer_aggregates);

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> ResolveOuterSourceName(
      std::string_view name, SourceSpan span, std::optional<SourceQualification> qualification,
      const NameScopeView* outer, AggregatePermission consumer_aggregates);

  [[nodiscard]] BindExpected<void> ValidateRequiredResultDefinitions();

  [[nodiscard]] bool QualifiedSourceMatches(
      const SourceState& source, const SourceQualification& qualification) const noexcept;

  [[nodiscard]] std::optional<BoundSourceColumnId> FindSourceColumn(
      const SourceState& source, std::string_view name,
      std::span<const BoundSourceColumn> columns) const noexcept;

  [[nodiscard]] bool RowIdAvailable(const SourceState& source) const noexcept;

  [[nodiscard]] BindExpected<void> RecordSourceNameMatch(
      const SourceState& source, BoundSourceColumnId column, std::string_view name, SourceSpan span,
      const std::optional<SourceQualification>& qualification,
      std::span<const BoundTableSource> table_sources,
      std::optional<BoundSourceColumnId>& matched_column,
      std::optional<BoundExpressionId>& matched_value);

  [[nodiscard]] BindExpected<void> ResolveParenthesizedSourceName(
      const SourceState& source, std::string_view name, SourceSpan span,
      const std::optional<SourceQualification>& qualification,
      std::span<const BoundTableSource> table_sources,
      std::optional<BoundSourceColumnId>& matched_column,
      std::optional<BoundExpressionId>& matched_value);

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> ResolveSourceName(
      std::string_view name, SourceSpan span, std::optional<SourceQualification> qualification,
      std::span<const SourceState> sources, std::span<const BoundTableSource> table_sources,
      bool simple_unique_qualifiers = false);

  [[nodiscard]] BindExpected<BoundExpressionId> BindVirtualColumn(
      BoundSourceColumnId source_column, TableId table_id, ColumnId col_id, BoundSourceId source_id,
      std::size_t source_column_begin, bool attach_null_guard, SourceSpan span,
      ExpressionFlagSource flag_source);

  [[nodiscard]] BindExpected<BoundExpressionId> BindColumn(BoundSourceColumnId id, SourceSpan span,
                                                           ExpressionFlagSource flag_source);

  [[nodiscard]] BindExpected<BoundExpressionId> BindRowId(BoundSourceId source, SourceSpan span,
                                                          ExpressionFlagSource flag_source);

  [[nodiscard]] BindExpected<BoundExpressionId> NoSuchColumn(SourceSpan span) const;

  [[nodiscard]] BindExpected<std::optional<BoundExpressionId>> BindUnaryLiteral(
      const UnaryExpression& unary, SourceSpan span);

  [[nodiscard]] BindExpected<BoundExpressionId> AppendBoundUnary(
      BoundUnaryOperation operation, BoundExpressionId operand, SourceSpan span,
      ConstructionProperties construction);

  [[nodiscard]] BindExpected<BoundExpressionId> AppendBoundComparison(
      SqlComparison comparison, BoundExpressionId left, BoundExpressionId right, SourceSpan span,
      ConstructionProperties construction);

  [[nodiscard]] BindExpected<BoundExpressionId> AppendBoundBinary(
      BoundBinaryOperation operation, BoundExpressionId left, BoundExpressionId right,
      SourceSpan span, ConstructionProperties construction);

  [[nodiscard]] BindExpected<BoundExpressionId> FinishBinaryBinding(
      const BinaryExpression& binary, SourceSpan span, BoundExpressionId left,
      BoundExpressionId right, std::optional<BoundExpressionId> escape = std::nullopt);

  [[nodiscard]] BindExpected<BoundExpressionId> AppendBooleanConstant(
      bool value, SourceSpan span, std::optional<BoundOnOrigin> on_origin);

  [[nodiscard]] BindExpected<BoundExpressionId> AppendParserConstant(
      ParserConstant constant, SourceSpan span, std::optional<BoundOnOrigin> on_origin);

  [[nodiscard]] BindExpected<BoundExpressionId> FinishInBinding(
      const InExpression& membership, SourceSpan span, InSyntaxForm form, BoundExpressionId operand,
      std::vector<BoundExpressionId> values);

  [[nodiscard]] std::optional<bool> TruthLiteral(BoundExpressionId id) const noexcept;

  [[nodiscard]] bool IsDirectNullLiteral(BoundExpressionId id) const noexcept;

  [[nodiscard]] bool IsParserFoldedNullTestOperand(ExpressionId id) const noexcept;

  [[nodiscard]] BindExpected<BoundOrderingTerm> FinishAggregateOrderingTerm(
      const OrderingTerm& term, const BindScope& scope, BoundExpressionId expression);

  [[nodiscard]] BindExpected<BoundExpressionId> FinishAggregateCall(
      ExpressionId syntax, const AggregateFunction& function, const FunctionCallExpression& call,
      SourceSpan span, BindScope scope, const BindingArenaCheckpoint& aggregate_checkpoint,
      std::size_t capture_prefix, std::vector<BoundExpressionId> arguments,
      std::vector<BoundOrderingTerm> order_by, std::optional<BoundExpressionId> filter);

  [[nodiscard]] BindExpected<void> RejectScalarModifiers(const FunctionCallExpression& call,
                                                         SourceSpan span, std::string_view name,
                                                         std::size_t argument_count) const;

  [[nodiscard]] BindExpected<void> ValidateFunctionArgumentCount(std::size_t count, SourceSpan span,
                                                                 std::string_view name) const;

  [[nodiscard]] BindExpected<DecodedNamePart> FunctionNamePart(const QualifiedName& name) const;

  [[nodiscard]] const ScalarFunction* FindRegisteredScalar(const std::string_view& name,
                                                           std::size_t argument_count) const;

  [[nodiscard]] const AggregateFunction* FindRegisteredAggregate(const std::string_view& name,
                                                                 std::size_t argument_count) const;

  [[nodiscard]] BindExpected<BoundExpressionId> FinishScalarCallBinding(
      const ScalarFunction& function, const FunctionCallExpression& call, const SourceSpan& span,
      std::vector<BoundExpressionId>&& arguments);

  [[nodiscard]] BindExpected<BoundExpressionId> FinishLazySpecialBinding(
      const FunctionCallExpression& call, const SourceSpan& span, const std::string_view& name,
      SpecialScalarKind special, std::vector<BoundExpressionId>&& arguments);

  [[nodiscard]] bool LikelihoodArgumentCountAccepted(const FunctionCallExpression& call,
                                                     const std::string_view& name,
                                                     bool has_wildcard) const;

  [[nodiscard]] BindExpected<std::optional<double>> LikelihoodProbability(
      const FunctionCallExpression& call, const std::string_view& name) const;

  [[nodiscard]] BindExpected<BoundExpressionId> FinishLikelihoodBinding(
      ExpressionId syntax, const FunctionCallExpression& call, const SourceSpan& span,
      const std::string_view& name, BoundExpressionId operand,
      const std::optional<double>& probability);

  [[nodiscard]] BindExpected<double> LikelihoodProbability(ExpressionId id) const;

  [[nodiscard]] BindExpected<BoundExpressionId> NoSuchFunction(SourceSpan span,
                                                               const std::string_view& name) const;

  [[nodiscard]] BindFailure NoSuchFunctionError(SourceSpan span,
                                                const std::string_view& name) const;

  [[nodiscard]] bool FunctionNameExists(const std::string_view& name) const noexcept;

  [[nodiscard]] bool AggregateFunctionNameExists(const std::string_view& name) const noexcept;

  [[nodiscard]] const Expression& ParenthesesTransparentExpression(ExpressionId id) const noexcept;

  [[nodiscard]] BindExpected<BoundExpressionId> UnsupportedAggregate(SourceSpan span) const;

  [[nodiscard]] BindExpected<double> InvalidLikelihoodProbability(SourceSpan span) const;

  [[nodiscard]] BindExpected<BoundExpressionId> WrongArity(SourceSpan span,
                                                           std::string_view name) const;

  [[nodiscard]] BindExpected<BoundCollationId> InternSyntaxCollation(SourceSpan span);

  [[nodiscard]] static std::optional<ExpressionId> CaseChildSyntax(const CaseExpression& case_expr,
                                                                   std::size_t index) noexcept;

  [[nodiscard]] BindExpected<BoundExpressionId> FinishCaseBinding(
      const CaseExpression& case_expr, SourceSpan span,
      std::vector<BoundExpressionId> bound_children);

  [[nodiscard]] BindExpected<BoundExpressionId> FinishNullTestBinding(
      const NullTestExpression& null_test, SourceSpan span, BoundExpressionId operand);

  [[nodiscard]] BindExpected<BoundExpressionId> FinishBetweenBinding(
      const BetweenExpression& between, SourceSpan span, BoundExpressionId operand,
      BoundExpressionId low, BoundExpressionId high);

  [[nodiscard]] BindExpected<BoundExpressionId> FinishCastBinding(const CastExpression& cast,
                                                                  SourceSpan span,
                                                                  BoundExpressionId operand);

  [[nodiscard]] BindExpected<BoundExpressionId> FinishCollationBinding(
      const CollateExpression& collate, SourceSpan span, BoundExpressionId operand);

  [[nodiscard]] BindExpected<BoundExpressionId> AppendExpressionSlow(
      SourceSpan span, BoundExpressionPayload payload, ExpressionProperties properties,
      ExpressionFlagSource flag_source);

  template <typename Payload>
  [[nodiscard]] BindExpected<BoundExpressionId> AppendExpression(SourceSpan span, Payload payload,
                                                                 ExpressionProperties properties,
                                                                 ExpressionFlagSource flag_source) {
    static_assert(std::is_nothrow_move_constructible_v<Payload>);
    if constexpr (std::is_same_v<Payload, BoundScalarCallExpression> ||
                  std::is_same_v<Payload, BoundCoalesceExpression> ||
                  std::is_same_v<Payload, BoundConditionalExpression>) {
      impl_->max_scalar_arg_count = std::max(impl_->max_scalar_arg_count, payload.arguments.size());
    } else if constexpr (std::is_same_v<Payload, BoundExpressionPayload>) {
      if (const auto* call = std::get_if<BoundScalarCallExpression>(&payload); call != nullptr) {
        impl_->max_scalar_arg_count = std::max(impl_->max_scalar_arg_count, call->arguments.size());
      } else if (const auto* coal = std::get_if<BoundCoalesceExpression>(&payload);
                 coal != nullptr) {
        impl_->max_scalar_arg_count = std::max(impl_->max_scalar_arg_count, coal->arguments.size());
      } else if (const auto* cond = std::get_if<BoundConditionalExpression>(&payload);
                 cond != nullptr) {
        impl_->max_scalar_arg_count = std::max(impl_->max_scalar_arg_count, cond->arguments.size());
      }
    }
    const std::size_t cur_size = impl_->expressions.size();
    if (cur_size < impl_->expressions.capacity() &&
        cur_size < std::numeric_limits<std::uint32_t>::max() &&
        impl_->expression_origins.size() < impl_->expression_origins.capacity()) [[likely]] {
      const ConstructionProperties construction =
          flag_source == ExpressionFlagSource::ExplicitProperties
              ? ConstructionProperties{.has_subquery_flag = properties.has_subquery_flag,
                                       .has_function_flag = properties.has_function_flag,
                                       .on_origin = properties.on_origin}
              : ActiveConstruction();
      const BoundExpressionProperties published_properties{
          .affinity = properties.affinity,
          .has_subquery_flag = construction.has_subquery_flag,
          .has_function_flag = construction.has_function_flag,
          .contains_window = properties.contains_window,
          .on_origin = construction.on_origin,
          .collation = properties.collation,
          .has_explicit_collation = properties.explicit_collation,
          .truth_hint = properties.truth_hint,
          .contains_aggregate = properties.contains_aggregate,
          .references_aggregate = properties.references_aggregate,
      };
      if constexpr (std::is_same_v<Payload, BoundExpressionPayload>) {
        impl_->expressions.emplace_back_unchecked(BoundExpression{
            .span = span,
            .properties = published_properties,
            .payload = std::move(payload),
        });
      } else {
        impl_->expressions.emplace_back_unchecked(BoundExpression{
            .span = span,
            .properties = published_properties,
            .payload = BoundExpressionPayload{std::in_place_type<Payload>, std::move(payload)},
        });
      }
      impl_->expression_origins.emplace_back_unchecked();
      return BoundExpressionId{static_cast<std::uint32_t>(cur_size)};
    }
    if constexpr (std::is_same_v<Payload, BoundExpressionPayload>) {
      return AppendExpressionSlow(span, std::move(payload), properties, flag_source);
    } else {
      return AppendExpressionSlow(
          span, BoundExpressionPayload{std::in_place_type<Payload>, std::move(payload)}, properties,
          flag_source);
    }
  }

  [[nodiscard]] ExpressionProperties Properties(BoundExpressionId id) const noexcept;

  [[nodiscard]] ExpressionProperties PropagatedExplicitProperties(
      std::span<const BoundExpressionId> expressions) const noexcept;

  static void PropagateExplicitProperties(ExpressionProperties& result,
                                          const ExpressionProperties& properties) noexcept;

  template <std::size_t Size>
  [[nodiscard]] ExpressionProperties PropagatedExplicitProperties(
      const std::array<BoundExpressionId, Size>& expressions) const noexcept {
    return PropagatedExplicitProperties(
        std::span<const BoundExpressionId>{expressions.data(), expressions.size()});
  }

  [[nodiscard]] BindExpected<std::optional<BoundCollationId>> InternOptionalCollation(
      std::string_view name, SourceSpan span);

  [[nodiscard]] BindExpected<BoundCollationId> InternCollation(std::string_view name,
                                                               SourceSpan span);

  [[nodiscard]] BindExpected<BoundFunctionId> InternFunction(const ScalarFunction& function,
                                                             SourceSpan span);

  [[nodiscard]] BindExpected<BoundAggregateFunctionId> InternAggregateFunction(
      const AggregateFunction& function, SourceSpan span);

  [[nodiscard]] const Collation* FindRegisteredCollation(std::string_view name) const noexcept;

  [[nodiscard]] BindExpected<void> RequireRegisteredCollation(BoundCollationId id,
                                                              SourceSpan span) const;

  [[nodiscard]] BindExpected<void> RequireCollation(BoundCollationId id, SourceSpan span) const;

  [[nodiscard]] BindExpected<BoundCollationId> SelectComparisonCollation(
      const std::array<BoundExpressionId, 2>& operands, SourceSpan span);

  [[nodiscard]] static std::optional<BoundWindowFunctionKind> LookupBuiltinWindowFunction(
      std::string_view name) noexcept;
  [[nodiscard]] static bool BuiltinWindowFunctionAcceptsArity(BoundWindowFunctionKind kind,
                                                              std::size_t arity) noexcept;
  [[nodiscard]] BindExpected<void> PrepareNamedWindows(const SelectCore& core);
  [[nodiscard]] BindExpected<BoundExpressionId> BindWindowFunctionCall(
      const FunctionCallExpression& call, SourceSpan span, std::string_view name, BindScope scope);
  [[nodiscard]] BindExpected<void> RewriteWindowSelectCore(
      SelectQuantifier quantifier, std::optional<BoundExpressionId> pre_having_where,
      std::optional<BoundAggregateProgram> aggregate);

  [[nodiscard]] BindExpected<BoundCollationId> SelectFunctionCollation(
      std::span<const BoundExpressionId> arguments, SourceSpan span);

  std::unique_ptr<BoundSelect::Impl> owned_impl_;
  BoundSelect::Impl* impl_ = nullptr;
  const SyntaxTree& tree_;
  CatalogSnapshotPtr catalog_;
  mutable bool schema_check_requested_ = false;
  BindEnvironment environment_;
  BindOptions options_;
  const TriggerBindContext* trigger_context_ = nullptr;
  bool detached_syntax_tree_ = false;
  bool restrict_to_main_schema_ = false;
  BoundQueryId active_query_{0};
  std::optional<BoundQueryId> expression_owner_;
  std::size_t resolution_height_ = 0;
  bool active_value_required_ = true;
  bool binding_only_ = false;
  bool active_syntax_query_flag_ = false;
  bool active_syntax_function_flag_ = false;
  std::optional<BoundOnOrigin> active_on_origin_{};
  bool binding_validated_template_ = false;
  ExpressionPreparationPhase preparation_phase_ = ExpressionPreparationPhase::Ordinary;
  std::size_t active_core_ = 0;
  const NameScopeView* outer_scope_ = nullptr;
  const NameScopeView* definition_name_scope_ = nullptr;
  ComparisonNameState* comparison_names_ = nullptr;
  OrdinaryNameState* ordinary_names_ = nullptr;
  std::size_t query_binding_base_ = 0;
  compiler_detail::SmallVector<CompactOptionalBoundId<BoundQueryIdTag>, 4U> query_bindings_;
  struct ColdBinderState {
    std::vector<ResolvedNamedWindow> active_named_windows;
    std::vector<PendingWindowInvocation> active_windows;
    std::vector<DeferredAggregateReplay> deferred_aggregate_replays;
    std::vector<DiscardedOrderBinding> discarded_order_bindings;
    std::vector<NativeValuesConstruction> values_constructions;
    std::vector<ValuesTypeInfoWork> values_type_info_work;
    std::vector<std::pair<TableId, ColumnId>> active_virtual_columns;
  };

  [[nodiscard]] CteBinderState& EnsureCte() {
    if (!cte_.has_value()) {
      if (impl_->recycled_cte_state.has_value()) {
        cte_ = std::move(impl_->recycled_cte_state);
        cte_->scopes.clear();
        cte_->expanding.clear();
        cte_->prep_stack.clear();
        cte_->recursive_tables.clear();
      } else {
        cte_.emplace();
      }
    }
    return *cte_;
  }

  [[nodiscard]] ColdBinderState& EnsureCold() {
    if (!cold_.has_value()) {
      cold_.emplace();
    }
    return *cold_;
  }

  [[nodiscard]] bool HasValuesConstructions() const noexcept {
    return cold_.has_value() && !cold_->values_constructions.empty();
  }

  [[nodiscard]] bool HasActiveWindows() const noexcept {
    return cold_.has_value() && !cold_->active_windows.empty();
  }

  [[nodiscard]] bool HasActiveNamedWindows() const noexcept {
    return cold_.has_value() && !cold_->active_named_windows.empty();
  }

  [[nodiscard]] bool HasDiscardedOrderBindings() const noexcept {
    return cold_.has_value() && !cold_->discarded_order_bindings.empty();
  }

  [[nodiscard]] std::size_t ValuesTypeInfoWorkSize() const noexcept {
    return cold_.has_value() ? cold_->values_type_info_work.size() : 0U;
  }

  PreparedQuerySources root_source_preparation_;
  std::vector<PreparedQuerySources> query_source_preparations_;
  OptionalBox<CteBinderState> cte_;
  std::uint32_t next_cte_group_id_ = 1U;
  std::optional<std::size_t> active_cte_scope_;
  std::optional<std::size_t> active_recursive_table_;
  SourceBindingScope source_scope_;
  std::uint32_t owned_next_source_id_ = 0;
  std::uint32_t* next_source_id_ = &owned_next_source_id_;
  std::vector<ViewId> owned_active_views_;
  std::vector<ViewId>* active_views_ = &owned_active_views_;
  AggregateOccurrencePhase active_aggregate_phase_ = AggregateOccurrencePhase::Result;
  bool active_core_is_aggregate_ = false;
  std::vector<BoundGroupingTerm> active_group_by_;
  std::optional<BoundExpressionId> active_having_;
  bool active_query_has_set_compound_ = false;
  bool discarded_order_saw_aggregate_ = false;
  std::vector<PendingAggregateInvocation> pending_aggregates_;
  bool replaying_discarded_aggregate_ = false;
  compiler_detail::SmallVector<CoreBindingMetadata, 2U> core_metadata_;
  compiler_detail::SmallVector<CompactOptionalBoundId<BoundParameterIdTag>, 4U> parameter_bindings_;
  std::vector<SyntaxNormalization> syntax_normalization_;
  std::uint32_t owned_next_values_producer_id_ = 0;
  std::uint32_t* next_values_producer_id_ = &owned_next_values_producer_id_;
  ValuesTypeInfoScope values_type_info_scope_;
  bool record_values_type_info_ = true;
  bool validating_expression_values_ = false;
  bool has_parameters_ = true;
  bool has_subquery_expressions_ = true;
  std::optional<BoundCollationId> binary_collation_id_{};
  AggregateWorkStorage aggregate_work_;
  OptionalBox<ColdBinderState> cold_;
  std::size_t virtual_expansion_steps_ = 0U;
};

extern template BindExpected<void> StatementBinder::BindQuery<true>(const SelectStatement&,
                                                                    PreparedQuerySources&);
extern template BindExpected<void> StatementBinder::BindQuery<false>(const SelectStatement&,
                                                                     PreparedQuerySources&);
extern template BindExpected<StatementBinder::BindingOutput<BindingPurpose::Executable>>
StatementBinder::BindExpression<BindingPurpose::Executable>(ExpressionId, BindScope, std::size_t);
extern template BindExpected<StatementBinder::BindingOutput<BindingPurpose::ComparisonNames>>
StatementBinder::BindExpression<BindingPurpose::ComparisonNames>(ExpressionId, BindScope,
                                                                 std::size_t);

[[nodiscard]] BindExpected<double> ParseSchemaLikelihoodProbability(BindErrorSlot& error_slot,
                                                                    const SyntaxTree& tree,
                                                                    ExpressionId id,
                                                                    SourceSpan error_span);

[[nodiscard]] inline bool IsUnsupportedSchemaBinaryOp(BinaryOperator op) noexcept {
  return op == BinaryOperator::Regexp || op == BinaryOperator::NotRegexp ||
         op == BinaryOperator::Match || op == BinaryOperator::NotMatch;
}

}  // namespace modern_sqlite::binder_detail

#endif  // MODERN_SQLITE_SRC_BINDER_STATEMENT_BINDER_INTERNAL_HPP_
