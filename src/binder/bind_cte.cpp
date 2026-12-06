#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

const ActiveCteEntry& StatementBinder::CteEntry(CteRef ref) const noexcept {
  assert(ref.scope_id < cte_scopes_.size());
  assert(ref.entry_index < cte_scopes_[ref.scope_id].entries.size());
  return cte_scopes_[ref.scope_id].entries[ref.entry_index];
}

std::optional<CteRef> StatementBinder::LookupCte(std::string_view name) const noexcept {
  std::optional<std::size_t> scope = active_cte_scope_;
  while (scope.has_value()) {
    const ActiveCteScope& current = cte_scopes_[*scope];
    for (std::size_t index = 0; index < current.entries.size(); ++index) {
      if (NamesEqual(current.entries[index].name, name)) {
        return CteRef{.scope_id = *scope, .entry_index = index};
      }
    }
    scope = current.parent;
  }
  return std::nullopt;
}

bool StatementBinder::IsExpandingCte(SelectQueryId query) const noexcept {
  return std::ranges::find(expanding_ctes_, query) != expanding_ctes_.end();
}

BindExpected<std::size_t> StatementBinder::CountRecursiveSelfReferences(
    const SelectStatement& query, std::string_view name) const {
  if (query.compounds.empty()) {
    return 0U;
  }
  const CompoundTerm& last = query.compounds.back();
  if (last.operation != CompoundOperator::kUnion && last.operation != CompoundOperator::kUnionAll) {
    return 0U;
  }
  const auto* step = std::get_if<SelectCore>(&last.core);
  if (step == nullptr) {
    return 0U;
  }
  std::size_t count = 0U;
  for (const TableSource& source : step->from) {
    if (source.subquery.has_value()) {
      continue;
    }
    auto parts = NameParts(source.name);
    if (!parts.has_value()) {
      return std::unexpected(std::move(parts.error()));
    }
    if (parts->size() == 1U && NamesEqual(parts->front(), name)) {
      ++count;
    }
  }
  return count;
}

BindExpected<std::size_t> StatementBinder::PushCteScope(const WithClause& with) {
  const std::size_t scope_id = cte_scopes_.size();
  ActiveCteScope scope{.parent = active_cte_scope_};
  scope.entries.reserve(with.expressions.size());
  for (const CommonTableExpression& cte : with.expressions) {
    auto name = Dequote(cte.name);
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    for (const ActiveCteEntry& existing : scope.entries) {
      if (NamesEqual(existing.name, *name)) {
        return std::unexpected(BinderError(BindErrorCode::kTableAlreadyExists, cte.name,
                                           "duplicate WITH table name: " + *name));
      }
    }
    std::vector<std::string> explicit_columns;
    explicit_columns.reserve(cte.columns.size());
    for (const SourceSpan column : cte.columns) {
      auto decoded = Dequote(column);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      explicit_columns.push_back(std::move(*decoded));
    }
    DeduplicateDerivedColumnNames(explicit_columns);
    auto recursive_refs = CountRecursiveSelfReferences(tree_.select_query(cte.query), *name);
    if (!recursive_refs.has_value()) {
      return std::unexpected(std::move(recursive_refs.error()));
    }
    scope.entries.push_back(ActiveCteEntry{
        .name = std::move(*name),
        .explicit_columns = std::move(explicit_columns),
        .query = cte.query,
        .span = cte.span,
        .scope_id = scope_id,
        .recursive_ref_count = *recursive_refs,
    });
  }
  cte_scopes_.push_back(std::move(scope));
  active_cte_scope_ = scope_id;
  return scope_id;
}

const QueryCore& StatementBinder::SyntaxQueryCore(const SelectStatement& query,
                                                  std::size_t index) noexcept {
  return index == 0U ? query.first : query.compounds[index - 1U].core;
}

std::optional<ExpressionId> StatementBinder::SourceExpressionChild(ExpressionId id,
                                                                   std::size_t index) const {
  const auto* function = std::get_if<FunctionCallExpression>(&tree_.expression(id).payload);
  if (function == nullptr) {
    return SyntaxHeightChild(id, index);
  }
  const std::size_t order_count = function->arguments.empty() || HasWildcardArgument(*function)
                                      ? 0U
                                      : function->order_by.size();
  if (index < order_count) {
    return function->order_by[index].expression;
  }
  index -= order_count;
  if (index < function->arguments.size()) {
    return function->arguments[index];
  }
  index -= function->arguments.size();
  if (function->filter.has_value()) {
    if (index == 0U) {
      return function->filter;
    }
    --index;
  }
  if (function->over.has_value()) {
    const WindowSpecification& over = *function->over;
    if (index < over.partition_by.size()) {
      return over.partition_by[index];
    }
    index -= over.partition_by.size();
    if (index < over.order_by.size()) {
      return over.order_by[index].expression;
    }
  }
  return std::nullopt;
}

bool StatementBinder::SyntaxHasConstructionCollation(ExpressionId id) const {
  if (!syntax_normalization_.empty()) {
    return syntax_normalization_[id.value].explicit_collation.has_value();
  }
  compiler_detail::ContinuationStack<SourceExpressionPreparation> pending;
  SourceExpressionPreparation current{.syntax = id};
  while (true) {
    const auto& payload = tree_.expression(current.syntax).payload;
    if (std::holds_alternative<CollateExpression>(payload)) {
      return true;
    }
    std::optional<ExpressionId> child;
    if (const auto* function = std::get_if<FunctionCallExpression>(&payload); function != nullptr) {
      if (current.next_child < function->arguments.size()) {
        child = function->arguments[current.next_child];
      }
    } else {
      child = SyntaxHeightChild(current.syntax, current.next_child);
    }
    if (child.has_value()) {
      ++current.next_child;
      pending.Push(SourceExpressionPreparation{current});
      current = SourceExpressionPreparation{.syntax = *child};
      continue;
    }
    if (pending.empty()) {
      return false;
    }
    current = pending.Pop();
  }
}

bool StatementBinder::SourceCompoundIsConverted(const SelectStatement& query) const {
  return std::ranges::any_of(query.compounds,
                             [](const CompoundTerm& term) {
                               return term.operation != CompoundOperator::kUnionAll;
                             }) &&
         std::ranges::any_of(query.order_by, [this](const OrderingTerm& term) {
           return SyntaxHasConstructionCollation(term.expression);
         });
}

std::optional<ExpressionId> StatementBinder::SourceGroupChild(const SelectCore& core,
                                                              std::size_t index) noexcept {
  if (index < core.group_by.size()) {
    return core.group_by[index];
  }
  return index == core.group_by.size() ? core.having : std::nullopt;
}

std::optional<ExpressionId> StatementBinder::SourceQueryTailChild(const SelectStatement& query,
                                                                  bool moved_group,
                                                                  std::size_t index) noexcept {
  if (moved_group) {
    const auto* core = std::get_if<SelectCore>(&SyntaxQueryCore(query, query.compounds.size()));
    if (core != nullptr) {
      const std::size_t count = core->group_by.size() + (core->having.has_value() ? 1U : 0U);
      if (index < count) {
        return SourceGroupChild(*core, index);
      }
      index -= count;
    }
  }
  if (index < query.order_by.size()) {
    return query.order_by[index].expression;
  }
  index -= query.order_by.size();
  if (query.limit.has_value()) {
    if (index == 0U) {
      return query.limit->limit;
    }
    if (index == 1U) {
      return query.limit->offset;
    }
  }
  return std::nullopt;
}

std::optional<ExpressionId> StatementBinder::SourceCoreChild(const SelectCore& core,
                                                             bool omit_group,
                                                             const SelectStatement* tail,
                                                             std::size_t index) noexcept {
  if (index < core.result_columns.size()) {
    return core.result_columns[index].expression;
  }
  index -= core.result_columns.size();
  if (core.where.has_value()) {
    if (index == 0U) {
      return core.where;
    }
    --index;
  }
  for (std::size_t source = 0; source < core.from.size(); ++source) {
    if (index < core.from[source].function_arguments.size()) {
      return core.from[source].function_arguments[index];
    }
    index -= core.from[source].function_arguments.size();
    if (source > 0U && core.from[source].on.has_value()) {
      if (index == 0U) {
        return core.from[source].on;
      }
      --index;
    }
  }
  if (!omit_group) {
    const std::size_t count = core.group_by.size() + (core.having.has_value() ? 1U : 0U);
    if (index < count) {
      return SourceGroupChild(core, index);
    }
    index -= count;
  }
  for (const NamedWindowDefinition& window : core.windows) {
    const WindowSpecification& spec = window.specification;
    if (index < spec.partition_by.size()) {
      return spec.partition_by[index];
    }
    index -= spec.partition_by.size();
    if (index < spec.order_by.size()) {
      return spec.order_by[index].expression;
    }
    index -= spec.order_by.size();
  }
  return tail != nullptr ? SourceQueryTailChild(*tail, false, index) : std::nullopt;
}

StatementBinder::SourcePreparationStep StatementBinder::AdvanceSourcePreparation(
    SourceQueryPreparation& frame, std::optional<BindError>& pending_error) {
  if (!frame.entered) {
    if (frame.prepared->expanded) {
      return std::nullopt;
    }
    bool recursive_cte = false;
    const bool needs_cte_state = frame.cte.has_value() || frame.syntax->with_clause.has_value() ||
                                 active_recursive_table_.has_value();
    if (needs_cte_state) {
      PreparedQueryCteState state{
          .previous_cte_scope = active_cte_scope_,
          .previous_recursive_table = active_recursive_table_,
          .cte = frame.cte,
      };
      active_recursive_table_.reset();
      if (frame.cte.has_value()) {
        const ActiveCteEntry& entry = CteEntry(*frame.cte);
        active_cte_scope_ = entry.scope_id;
        expanding_ctes_.push_back(entry.query);
        state.pushed_expanding = true;
        recursive_cte = entry.recursive_ref_count == 1U;
        state.recursive_step_pending = recursive_cte;
      }
      if (frame.syntax->with_clause.has_value()) {
        auto pushed = PushCteScope(*frame.syntax->with_clause);
        if (!pushed.has_value()) {
          return std::unexpected(std::move(pushed.error()));
        }
      }
      prep_cte_stack_.push_back(state);
      frame.has_cte_state = true;
    }
    frame.prepared->compounds.resize(frame.syntax->compounds.size());
    if (recursive_cte) {
      frame.next_core = frame.syntax->compounds.size();
      frame.converted = false;
    } else {
      frame.next_core = frame.syntax->compounds.size() + 1U;
      frame.converted = SourceCompoundIsConverted(*frame.syntax);
    }
    frame.entered = true;
  }
  const bool recursive_pending = frame.has_cte_state && !prep_cte_stack_.empty() &&
                                 prep_cte_stack_.back().recursive_step_pending;
  if (frame.next_core != 0U) {
    const std::size_t index = --frame.next_core;
    const bool rightmost = !recursive_pending && index == frame.syntax->compounds.size();
    return std::optional<SourcePreparationFrame>{SourceCorePreparation{
        .syntax = &SyntaxQueryCore(*frame.syntax, index),
        .prepared = &frame.prepared->core(index),
        .tail = rightmost && !frame.converted ? frame.syntax : nullptr,
        .omit_group = rightmost && frame.converted,
    }};
  }
  if (recursive_pending) {
    prep_cte_stack_.back().recursive_step_pending = false;
    if (pending_error.has_value()) {
      return std::unexpected(std::move(*pending_error));
    }
    if (!frame.cte.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, frame.syntax->span,
                                         "recursive CTE preparation frame has no CTE reference"));
    }
    const CteRef cte_ref = *frame.cte;
    const ActiveCteEntry& entry = CteEntry(cte_ref);
    auto base_columns = PrepareDerivedTableColumns(entry.query);
    if (!base_columns.has_value()) {
      return std::unexpected(std::move(base_columns.error()));
    }
    std::vector<std::string> working_columns;
    if (!entry.explicit_columns.empty()) {
      if (entry.explicit_columns.size() != base_columns->size()) {
        return std::unexpected(BinderError(
            BindErrorCode::kColumnCountMismatch, entry.span,
            "table " + entry.name + " has " + std::to_string(base_columns->size()) +
                " values for " + std::to_string(entry.explicit_columns.size()) + " columns"));
      }
      working_columns = entry.explicit_columns;
    } else {
      working_columns = std::move(*base_columns);
    }
    active_recursive_table_ = recursive_tables_.size();
    recursive_tables_.push_back(RecursiveWorkingTableState{
        .cte = cte_ref,
        .column_names = std::move(working_columns),
        .direct_from_allowed = false,
    });
    return std::optional<SourcePreparationFrame>{SourceCorePreparation{
        .syntax = &frame.syntax->compounds.back().core,
        .prepared = &frame.prepared->compounds.back(),
        .tail = frame.syntax,
        .omit_group = false,
        .allow_recursive_from = true,
    }};
  }
  if (frame.converted) {
    if (!frame.wrapper_started) {
      if (pending_error.has_value()) {
        return std::unexpected(std::move(*pending_error));
      }
      frame.wrapper_started = true;
    }
    if (const auto child = SourceQueryTailChild(*frame.syntax, true, frame.next_child);
        child.has_value()) {
      ++frame.next_child;
      return std::optional<SourcePreparationFrame>{SourceExpressionPreparation{.syntax = *child}};
    }
  }
  if (frame.has_cte_state) {
    const PreparedQueryCteState state = prep_cte_stack_.back();
    prep_cte_stack_.pop_back();
    active_recursive_table_ = state.previous_recursive_table;
    if (state.pushed_expanding) {
      expanding_ctes_.pop_back();
    }
    active_cte_scope_ = state.previous_cte_scope;
    frame.has_cte_state = false;
  }
  frame.prepared->expanded = true;
  return std::nullopt;
}

StatementBinder::SourcePreparationStep StatementBinder::AdvanceSourcePreparation(
    SourceCorePreparation& frame, std::optional<BindError>& pending_error) {
  if (const auto* select = std::get_if<SelectCore>(frame.syntax); select != nullptr) {
    if (!frame.entered) {
      while (frame.next_from_subquery < select->from.size()) {
        const TableSource& source = select->from[frame.next_from_subquery++];
        if (source.subquery.has_value()) {
          return std::optional<SourcePreparationFrame>{SourceQueryPreparation{
              .syntax = &tree_.select_query(*source.subquery),
              .prepared = &query_source_preparations_[source.subquery->value],
          }};
        }
        auto parts = NameParts(source.name);
        if (!parts.has_value()) {
          return std::unexpected(std::move(parts.error()));
        }
        if (parts->size() == 1U) {
          const RecursiveWorkingTableState* active_rec = ActiveRecursiveTable();
          if (frame.allow_recursive_from && active_rec != nullptr &&
              NamesEqual(parts->front(), CteEntry(active_rec->cte).name)) {
            continue;
          }
          if (const auto cte_ref = LookupCte(parts->front()); cte_ref.has_value()) {
            const ActiveCteEntry& entry = CteEntry(*cte_ref);
            if (IsExpandingCte(entry.query)) {
              const bool multiple_recursive = active_rec != nullptr && active_rec->cte == *cte_ref;
              return std::unexpected(
                  BinderError(BindErrorCode::kUnsupportedFeature, source.name.span,
                              (multiple_recursive ? "multiple recursive references: "
                                                  : "circular reference: ") +
                                  entry.name));
            }
            if (entry.recursive_ref_count > 1U) {
              return std::unexpected(
                  BinderError(BindErrorCode::kUnsupportedFeature, source.name.span,
                              "multiple references to recursive table: " + entry.name));
            }
            if (!query_source_preparations_[entry.query.value].expanded) {
              return std::optional<SourcePreparationFrame>{SourceQueryPreparation{
                  .syntax = &tree_.select_query(entry.query),
                  .prepared = &query_source_preparations_[entry.query.value],
                  .cte = cte_ref,
              }};
            }
          }
        }
      }
      struct RestoreDirectFrom {
        StatementBinder& binder;
        bool active;
        ~RestoreDirectFrom() {
          if (active) {
            if (auto* table = binder.ActiveRecursiveTable(); table != nullptr) {
              table->direct_from_allowed = false;
            }
          }
        }
      };
      const RestoreDirectFrom restore_direct{
          .binder = *this,
          .active = frame.allow_recursive_from && ActiveRecursiveTable() != nullptr,
      };
      if (restore_direct.active) {
        ActiveRecursiveTable()->direct_from_allowed = true;
      }
      if (auto prepared = PrepareSelectCoreSources(*select, *frame.prepared, pending_error);
          !prepared.has_value()) {
        return std::unexpected(std::move(prepared.error()));
      }
      frame.entered = true;
    }
    if (const auto child = SourceCoreChild(*select, frame.omit_group, frame.tail, frame.next_child);
        child.has_value()) {
      ++frame.next_child;
      return std::optional<SourcePreparationFrame>{SourceExpressionPreparation{.syntax = *child}};
    }
    return std::nullopt;
  }

  const auto& values = std::get<ValuesCore>(*frame.syntax);
  if (!frame.entered) {
    if (values.rows.size() > 1U) {
      const auto found =
          std::ranges::find(values_constructions_, &values, &NativeValuesConstruction::syntax);
      if (found == values_constructions_.end() || found->chunks.empty()) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, values.span,
                                           "VALUES source preparation schedule is missing"));
      }
      frame.values = &*found;
    }
    frame.next_chunk = frame.values != nullptr ? frame.values->chunks.size() : 1U;
    frame.prepared->column_count = values.rows.front().size();
    frame.entered = true;
  }
  while (frame.next_chunk != 0U) {
    const BoundValuesChunk* chunk =
        frame.values != nullptr ? &frame.values->chunks[frame.next_chunk - 1U] : nullptr;
    const auto& row = values.rows[chunk != nullptr ? chunk->row_begin : 0U];
    if (!frame.chunk_entered) {
      if (pending_error.has_value()) {
        return std::unexpected(std::move(*pending_error));
      }
      if (row.size() > options_.maximum_result_columns) {
        return std::unexpected(BinderError(BindErrorCode::kResultColumnLimitExceeded, values.span,
                                           "too many columns in result set"));
      }
      frame.chunk_entered = true;
    }
    const std::size_t expressions =
        chunk != nullptr && chunk->schedule == BoundValuesEvaluationSchedule::kProducerEager
            ? 0U
            : row.size();
    if (frame.next_child < expressions) {
      return std::optional<SourcePreparationFrame>{
          SourceExpressionPreparation{.syntax = row[frame.next_child++]}};
    }
    const bool rightmost =
        frame.next_chunk == (frame.values != nullptr ? frame.values->chunks.size() : 1U);
    if (rightmost && frame.tail != nullptr) {
      if (const auto child =
              SourceQueryTailChild(*frame.tail, false, frame.next_child - expressions);
          child.has_value()) {
        ++frame.next_child;
        return std::optional<SourcePreparationFrame>{SourceExpressionPreparation{.syntax = *child}};
      }
    }
    --frame.next_chunk;
    frame.next_child = 0;
    frame.chunk_entered = false;
  }
  return std::nullopt;
}

StatementBinder::SourcePreparationStep StatementBinder::AdvanceSourcePreparation(
    SourceExpressionPreparation& frame, std::optional<BindError>&) {
  if (!syntax_normalization_.empty() &&
      syntax_normalization_[frame.syntax.value].constant != ParserConstant::None) {
    return std::nullopt;
  }
  const auto* query = std::get_if<SubqueryExpression>(&tree_.expression(frame.syntax).payload);
  if (query != nullptr) {
    if (frame.next_child != 0U) {
      return std::nullopt;
    }
    ++frame.next_child;
    return std::optional<SourcePreparationFrame>{SourceQueryPreparation{
        .syntax = &tree_.select_query(query->query),
        .prepared = &query_source_preparations_[query->query.value],
    }};
  }
  if (const auto child = SourceExpressionChild(frame.syntax, frame.next_child); child.has_value()) {
    ++frame.next_child;
    return std::optional<SourcePreparationFrame>{SourceExpressionPreparation{.syntax = *child}};
  }
  return std::nullopt;
}

StatementBinder::SourcePreparationStep StatementBinder::AdvanceSourcePreparation(
    SourceRowPreparation& frame, std::optional<BindError>&) {
  if (frame.next_child == frame.expressions.size()) {
    return std::nullopt;
  }
  return std::optional<SourcePreparationFrame>{
      SourceExpressionPreparation{.syntax = frame.expressions[frame.next_child++]}};
}

BindExpected<void> StatementBinder::PrepareSources(SourcePreparationFrame current) {
  struct RestorePreparationCteState {
    StatementBinder& binder;
    std::optional<std::size_t> saved_scope;
    std::size_t saved_expanding;
    std::size_t saved_prep_stack;
    std::optional<std::size_t> saved_recursive;
    ~RestorePreparationCteState() {
      binder.active_cte_scope_ = saved_scope;
      while (binder.expanding_ctes_.size() > saved_expanding) {
        binder.expanding_ctes_.pop_back();
      }
      while (binder.prep_cte_stack_.size() > saved_prep_stack) {
        binder.prep_cte_stack_.pop_back();
      }
      binder.active_recursive_table_ = saved_recursive;
    }
  };
  const RestorePreparationCteState restore{
      .binder = *this,
      .saved_scope = active_cte_scope_,
      .saved_expanding = expanding_ctes_.size(),
      .saved_prep_stack = prep_cte_stack_.size(),
      .saved_recursive = active_recursive_table_,
  };
  compiler_detail::ContinuationStack<SourcePreparationFrame> pending;
  std::optional<BindError> pending_error;
  while (true) {
    auto next = std::visit(
        [this, &pending_error](auto& frame) {
          return this->AdvanceSourcePreparation(frame, pending_error);
        },
        current);
    if (!next.has_value()) {
      return std::unexpected(std::move(next.error()));
    }
    if (next->has_value()) {
      pending.Push(SourcePreparationFrame{current});
      current = **next;
      continue;
    }
    if (pending.empty()) {
      return pending_error.has_value()
                 ? BindExpected<void>{std::unexpected(std::move(*pending_error))}
                 : BindExpected<void>{};
    }
    current = pending.Pop();
  }
}

BindExpected<void> StatementBinder::PropagateChildCaptures(BoundQueryId child_id, SourceSpan span) {
  const std::vector<BoundQueryCapture> child_captures = Query(child_id).captures;
  auto& captures = ActiveQuery().captures;
  for (const BoundQueryCapture& dependency : child_captures) {
    if (const auto* source = std::get_if<BoundSourceCapture>(&dependency); source != nullptr) {
      if (!OwnsActiveSource(source->identity.source) &&
          FindSourceCapture(std::span{captures}, source->identity) == nullptr) {
        captures.emplace_back(BoundSourceCapture{.identity = source->identity});
      }
    } else if (const auto* context = std::get_if<BoundQueryContextCapture>(&dependency);
               context != nullptr) {
      const bool recorded = std::ranges::any_of(captures, [context](const auto& capture) {
        const auto* existing = std::get_if<BoundQueryContextCapture>(&capture);
        return existing != nullptr && existing->query == context->query;
      });
      if (context->query != active_query_ && !recorded) {
        captures.emplace_back(*context);
      }
    } else {
      const auto aggregate = std::get<BoundAggregateContextCapture>(dependency);
      if (aggregate.query != active_query_) {
        if (const auto merged = MergeAggregateContextCapture(captures, aggregate);
            !merged.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                             "derived table aggregate capture is invalid"));
        }
      }
    }
  }
  return {};
}

BindExpected<BoundQueryId> StatementBinder::BindDerivedTableQuery(SelectQueryId syntax_query,
                                                                  SourceSpan span) {
  if (syntax_query.value >= tree_.select_queries().size() ||
      query_binding_base_ > query_bindings_.size() ||
      syntax_query.value >= query_bindings_.size() - query_binding_base_) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "query binding cache index is invalid"));
  }
  const std::size_t binding_index = query_binding_base_ + syntax_query.value;
  if (!query_bindings_[binding_index].has_value()) {
    if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(
          BinderError(BindErrorCode::kInternalInvariant, span, "bound query identity overflow"));
    }
    const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
    impl_->nested_queries.push_back(BoundQuery{
        .id = id,
        .parent = active_query_,
        .destination = BoundQueryDestination::kMaterialized,
    });
    BindExpected<void> bound;
    {
      QueryBindingScope saved = SaveQueryScope(BindScope{});
      struct RestoreDerivedScope {
        StatementBinder& binder;
        QueryBindingScope& saved;
        const NameScopeView* definition_scope;
        std::optional<std::size_t> recursive_table;
        ~RestoreDerivedScope() {
          binder.active_recursive_table_ = recursive_table;
          binder.definition_name_scope_ = definition_scope;
          binder.RestoreQueryScope(std::move(saved));
        }
      };
      const RestoreDerivedScope restore{
          .binder = *this,
          .saved = saved,
          .definition_scope = std::exchange(definition_name_scope_, nullptr),
          .recursive_table = std::exchange(active_recursive_table_, std::nullopt),
      };
      // Derived tables may reference enclosing queries, never sibling FROM sources.
      outer_scope_ = saved.outer;
      active_query_ = id;
      active_syntax_query_flag_ = false;
      active_syntax_function_flag_ = false;
      active_on_origin_.reset();
      bound = BindQueryWithSourceTypeInfo(tree_.select_query(syntax_query), false, syntax_query);
    }
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    query_bindings_[binding_index] = id;
  }
  const BoundQueryId query_id = query_bindings_[binding_index].value_or(BoundQueryId{0});
  if (auto propagated = PropagateChildCaptures(query_id, span); !propagated.has_value()) {
    return std::unexpected(std::move(propagated.error()));
  }
  return query_id;
}

BindExpected<BoundQueryId> StatementBinder::BindNonRecursiveCteQuery(CteRef cte_ref,
                                                                     SourceSpan span) {
  const ActiveCteEntry cte = CteEntry(cte_ref);
  if (cte.query.value >= tree_.select_queries().size()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "CTE syntax query index is invalid"));
  }
  if (expanding_ctes_.size() >= kMaximumCteExpansionDepth ||
      impl_->nested_queries.size() >= kMaximumExpandedCteQueries) {
    return std::unexpected(BinderError(BindErrorCode::kExpressionDepthExceeded, span,
                                       "CTE expansion depth limit exceeded"));
  }
  if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "bound query identity overflow"));
  }
  const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = id,
      .parent = active_query_,
      .destination = BoundQueryDestination::kMaterialized,
  });
  BindExpected<void> bound;
  {
    QueryBindingScope saved = SaveQueryScope(BindScope{});
    const std::size_t saved_binding_base = query_binding_base_;
    const std::size_t new_binding_base = query_bindings_.size();
    query_bindings_.resize(new_binding_base + tree_.select_queries().size());
    query_binding_base_ = new_binding_base;
    struct RestoreCteBindingScope {
      StatementBinder& binder;
      QueryBindingScope& saved;
      const NameScopeView* definition_scope;
      std::optional<std::size_t> cte_scope;
      std::optional<std::size_t> recursive_table;
      std::size_t binding_base;
      std::size_t binding_size;
      ~RestoreCteBindingScope() {
        binder.expanding_ctes_.pop_back();
        while (binder.query_bindings_.size() > binding_size) {
          binder.query_bindings_.pop_back();
        }
        binder.query_binding_base_ = binding_base;
        binder.active_recursive_table_ = recursive_table;
        binder.active_cte_scope_ = cte_scope;
        binder.definition_name_scope_ = definition_scope;
        binder.RestoreQueryScope(std::move(saved));
      }
    };
    expanding_ctes_.push_back(cte.query);
    const RestoreCteBindingScope restore{
        .binder = *this,
        .saved = saved,
        .definition_scope = std::exchange(definition_name_scope_, nullptr),
        .cte_scope = std::exchange(active_cte_scope_, cte.scope_id),
        .recursive_table = std::exchange(active_recursive_table_, std::nullopt),
        .binding_base = saved_binding_base,
        .binding_size = new_binding_base,
    };
    outer_scope_ = saved.outer;
    active_query_ = id;
    active_syntax_query_flag_ = false;
    active_syntax_function_flag_ = false;
    active_on_origin_.reset();
    bound = BindQueryWithSourceTypeInfo(tree_.select_query(cte.query), false, cte.query);
  }
  if (!bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  if (!cte.explicit_columns.empty() &&
      Query(id).output_columns.size() != cte.explicit_columns.size()) {
    return std::unexpected(BinderError(
        BindErrorCode::kColumnCountMismatch, cte.span,
        "table " + cte.name + " has " + std::to_string(Query(id).output_columns.size()) +
            " values for " + std::to_string(cte.explicit_columns.size()) + " columns"));
  }
  if (auto propagated = PropagateChildCaptures(id, span); !propagated.has_value()) {
    return std::unexpected(std::move(propagated.error()));
  }
  return id;
}

BindExpected<std::optional<BoundCollationId>> StatementBinder::ExplicitOrderByCollation(
    ExpressionId id) {
  std::optional<SourceSpan> collation_span;
  while (true) {
    const auto& payload = tree_.expression(id).payload;
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
    } else if (const auto* collate = std::get_if<CollateExpression>(&payload); collate != nullptr) {
      if (!collation_span.has_value()) {
        collation_span = collate->collation;
      }
      id = collate->operand;
    } else {
      break;
    }
  }
  if (!collation_span.has_value()) {
    return std::optional<BoundCollationId>{};
  }
  auto collation = InternSyntaxCollation(*collation_span);
  if (!collation.has_value()) {
    return std::unexpected(std::move(collation.error()));
  }
  return std::optional<BoundCollationId>{*collation};
}

BindExpected<std::vector<BoundRecursiveOrderTerm>> StatementBinder::BindRecursiveOrderBy(
    const SelectStatement& query, BoundQueryId base_id, BoundQueryId step_id,
    std::span<const BoundCollationId> column_collations) {
  std::vector<BoundRecursiveOrderTerm> terms;
  if (query.order_by.empty()) {
    return terms;
  }
  std::vector<CompoundOrderMatch> matches(query.order_by.size());
  std::size_t remaining = matches.size();
  {
    QueryBindingScope saved = SaveQueryScope(BindScope{});
    struct RestoreOrderScope {
      StatementBinder& binder;
      QueryBindingScope& saved;
      ~RestoreOrderScope() { binder.RestoreQueryScope(std::move(saved)); }
    };
    const RestoreOrderScope restore{.binder = *this, .saved = saved};

    active_query_ = base_id;
    const std::size_t base_core_count = Query(base_id).core_count;
    for (std::size_t core_index = 0; core_index < base_core_count && remaining != 0U;
         ++core_index) {
      if (auto matched = MatchCompoundOrderByCore(query, matches, remaining, core_index, false);
          !matched.has_value()) {
        return std::unexpected(std::move(matched.error()));
      }
    }
    if (remaining != 0U) {
      active_query_ = step_id;
      if (auto matched = MatchCompoundOrderByCore(query, matches, remaining, 0U, false);
          !matched.has_value()) {
        return std::unexpected(std::move(matched.error()));
      }
    }
  }
  for (std::size_t term_index = 0; term_index < matches.size(); ++term_index) {
    if (!matches[term_index].result_column.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::kCompoundOrderByTerm, query.order_by[term_index].span,
                      std::to_string(term_index + 1U) +
                          " ORDER BY term does not match any column in the result set"));
    }
  }

  terms.reserve(query.order_by.size());
  for (std::size_t term_index = 0; term_index < query.order_by.size(); ++term_index) {
    const OrderingTerm& term = query.order_by[term_index];
    const std::optional<std::size_t> matched_column = matches[term_index].result_column;
    if (!matched_column.has_value() || *matched_column >= column_collations.size()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, term.span,
                                         "matched recursive ORDER BY column is out of range"));
    }
    auto explicit_collation = ExplicitOrderByCollation(term.expression);
    if (!explicit_collation.has_value()) {
      return std::unexpected(std::move(explicit_collation.error()));
    }
    const BoundCollationId collation =
        explicit_collation->has_value() ? **explicit_collation : column_collations[*matched_column];
    if (auto required = RequireCollation(collation, term.span); !required.has_value()) {
      return std::unexpected(std::move(required.error()));
    }
    const SortOrder order =
        term.order == SortOrder::kDescending ? SortOrder::kDescending : SortOrder::kAscending;
    const BoundNullPlacement null_placement =
        term.null_order == NullOrder::kFirst  ? BoundNullPlacement::kFirst
        : term.null_order == NullOrder::kLast ? BoundNullPlacement::kLast
        : order == SortOrder::kDescending     ? BoundNullPlacement::kLast
                                              : BoundNullPlacement::kFirst;
    terms.push_back(BoundRecursiveOrderTerm{
        .column_index = static_cast<std::uint32_t>(*matched_column),
        .collation = collation,
        .order = order,
        .null_placement = null_placement,
    });
  }
  return terms;
}

BindExpected<BoundQueryId> StatementBinder::BindRecursiveCteQuery(CteRef cte_ref, SourceSpan span) {
  const ActiveCteEntry cte = CteEntry(cte_ref);
  if (cte.query.value >= tree_.select_queries().size()) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "recursive CTE syntax query index is invalid"));
  }
  if (expanding_ctes_.size() >= kMaximumCteExpansionDepth ||
      impl_->nested_queries.size() + 3U > kMaximumExpandedCteQueries) {
    return std::unexpected(BinderError(BindErrorCode::kExpressionDepthExceeded, span,
                                       "CTE expansion depth limit exceeded"));
  }
  const SelectStatement& query = tree_.select_query(cte.query);
  if (query.compounds.empty() || !std::holds_alternative<SelectCore>(query.compounds.back().core)) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "recursive CTE must end with a SELECT core"));
  }
  const PreparedQuerySources& cte_prepared = query_source_preparations_[cte.query.value];
  if (!cte_prepared.expanded || cte_prepared.compounds.size() != query.compounds.size()) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "recursive CTE prepared sources are missing"));
  }
  if (impl_->nested_queries.size() > std::numeric_limits<std::uint32_t>::max() - 3U) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "bound query identity overflow"));
  }
  const BoundQueryId rec_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = rec_id,
      .parent = active_query_,
      .destination = BoundQueryDestination::kMaterialized,
  });
  const BoundQueryId base_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = base_id,
      .parent = rec_id,
      .destination = BoundQueryDestination::kMaterialized,
  });
  const BoundQueryId step_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = step_id,
      .parent = rec_id,
      .destination = BoundQueryDestination::kMaterialized,
  });

  const std::size_t step_index = query.compounds.size() - 1U;
  const CompoundTerm& step_term = query.compounds[step_index];
  const bool union_distinct = step_term.operation == CompoundOperator::kUnion;
  const auto& step_core = std::get<SelectCore>(step_term.core);

  BindExpected<void> bound = [&]() -> BindExpected<void> {
    QueryBindingScope saved = SaveQueryScope(BindScope{});
    const std::size_t saved_binding_base = query_binding_base_;
    const std::size_t new_binding_base = query_bindings_.size();
    query_bindings_.resize(new_binding_base + tree_.select_queries().size());
    query_binding_base_ = new_binding_base;
    ValuesTypeInfoScope saved_values_type_info = std::exchange(values_type_info_scope_, {});
    struct RestoreRecursiveScope {
      StatementBinder& binder;
      QueryBindingScope& saved;
      const NameScopeView* definition_scope;
      std::optional<std::size_t> cte_scope;
      std::optional<std::size_t> recursive_table;
      ValuesTypeInfoScope& values_type_info;
      std::size_t values_work_begin;
      bool retain_values_work = false;
      std::size_t binding_base;
      std::size_t binding_size;
      ~RestoreRecursiveScope() {
        binder.expanding_ctes_.pop_back();
        binder.values_type_info_scope_ = values_type_info;
        if (!retain_values_work) {
          while (binder.values_type_info_work_.size() > values_work_begin) {
            binder.values_type_info_work_.pop_back();
          }
        }
        while (binder.query_bindings_.size() > binding_size) {
          binder.query_bindings_.pop_back();
        }
        binder.query_binding_base_ = binding_base;
        binder.active_recursive_table_ = recursive_table;
        binder.active_cte_scope_ = cte_scope;
        binder.definition_name_scope_ = definition_scope;
        binder.RestoreQueryScope(std::move(saved));
      }
    };
    expanding_ctes_.push_back(cte.query);
    RestoreRecursiveScope restore{
        .binder = *this,
        .saved = saved,
        .definition_scope = std::exchange(definition_name_scope_, nullptr),
        .cte_scope = std::exchange(active_cte_scope_, cte.scope_id),
        .recursive_table = std::exchange(active_recursive_table_, std::nullopt),
        .values_type_info = saved_values_type_info,
        .values_work_begin = values_type_info_work_.size(),
        .binding_base = saved_binding_base,
        .binding_size = new_binding_base,
    };
    if (query.with_clause.has_value()) {
      if (auto pushed = PushCteScope(*query.with_clause); !pushed.has_value()) {
        return std::unexpected(std::move(pushed.error()));
      }
    }

    // 1. Bind base query (first + compounds[0 .. step_index - 1]).
    outer_scope_ = saved.outer;
    active_query_ = base_id;
    active_syntax_query_flag_ = false;
    active_syntax_function_flag_ = false;
    active_on_origin_.reset();
    const std::size_t base_begin = impl_->query_cores.size();
    const std::size_t base_count = step_index + 1U;
    ActiveQuery().core_begin = base_begin;
    ActiveQuery().core_count = base_count;
    ActiveQuery().compound_operators.reserve(step_index);
    impl_->query_cores.resize(base_begin + base_count);
    core_metadata_.resize(base_begin + base_count);
    active_core_ = base_begin;
    if (step_index == 0U && std::holds_alternative<SelectCore>(query.first)) {
      const auto& first_select = std::get<SelectCore>(query.first);
      if (auto body = BindSelectCoreBody(first_select, cte_prepared.first); !body.has_value()) {
        return body;
      }
      if (auto group = BindGroupBy(first_select); !group.has_value()) {
        return group;
      }
      if (first_select.quantifier == SelectQuantifier::kDistinct) {
        if (auto distinct = RequireResultCollations(first_select.span, impl_->result_columns);
            !distinct.has_value()) {
          return distinct;
        }
      }
      if (auto finished = FinishSelectQueryCore(first_select.quantifier); !finished.has_value()) {
        return finished;
      }
    } else {
      if (auto first = BindQueryCore(query.first, cte_prepared.first); !first.has_value()) {
        return first;
      }
      for (std::size_t index = 0; index < step_index; ++index) {
        const CompoundTerm& term = query.compounds[index];
        ActiveQuery().compound_operators.push_back(term.operation);
        active_core_ = base_begin + index + 1U;
        if (auto core = BindQueryCore(term.core, cte_prepared.compounds[index]);
            !core.has_value()) {
          return core;
        }
      }
      if (step_index > 0U) {
        if (auto widths = ValidateCompoundWidths(query); !widths.has_value()) {
          return widths;
        }
        if (auto collations = BindCompoundCollations(query.span); !collations.has_value()) {
          return collations;
        }
        if (auto distinct = RequireCompoundDistinctCollations(query); !distinct.has_value()) {
          return distinct;
        }
        if (auto set_collations = RequireSetCompoundCollations(query.span);
            !set_collations.has_value()) {
          return set_collations;
        }
      }
    }
    if (auto validated = ValidateRequiredResultDefinitions(); !validated.has_value()) {
      return validated;
    }
    PublishResultColumns();
    if (auto finalized = FinalizeQueryCaptures(); !finalized.has_value()) {
      return finalized;
    }
    if (!values_constructions_.empty()) {
      FinishValuesTypeInfoCore();
    }

    const BoundQuery& base_query = Query(base_id);
    const std::size_t col_count = base_query.output_columns.size();
    if (!cte.explicit_columns.empty() && cte.explicit_columns.size() != col_count) {
      return std::unexpected(
          BinderError(BindErrorCode::kColumnCountMismatch, cte.span,
                      "table " + cte.name + " has " + std::to_string(col_count) + " values for " +
                          std::to_string(cte.explicit_columns.size()) + " columns"));
    }

    // Build recursive working table column metadata from the bound base query.
    RecursiveWorkingTableState working{.cte = cte_ref, .direct_from_allowed = true};
    if (!cte.explicit_columns.empty()) {
      working.column_names = cte.explicit_columns;
    } else {
      auto prepared_names = PrepareDerivedTableColumns(cte.query);
      if (!prepared_names.has_value()) {
        return std::unexpected(std::move(prepared_names.error()));
      }
      working.column_names = std::move(*prepared_names);
    }
    working.column_affinities.reserve(col_count);
    working.column_declared_types.reserve(col_count);
    working.column_collations.reserve(col_count);
    const std::span<const BoundResultColumn> base_leftmost =
        BoundCoreResultColumns(impl_->query_cores[base_query.core_begin]);
    for (std::size_t index = 0; index < col_count; ++index) {
      working.column_affinities.push_back(DerivedColumnAffinity(base_query, index));
      working.column_declared_types.push_back(base_query.output_columns[index].declared_type);
      std::string collation_name = "BINARY";
      if (index < base_leftmost.size()) {
        if (const auto collation = Properties(base_leftmost[index].expression).collation;
            collation.has_value()) {
          collation_name = impl_->collations[collation->value()].name;
        }
      }
      working.column_collations.push_back(std::move(collation_name));
    }

    // 2. Bind recursive step query (compounds.back()), rebinding once if the step branch
    //    narrows any working-table column affinity (e.g. INT UNION ALL TEXT -> NONE).
    const auto bind_step_pass =
        [&](const RecursiveWorkingTableState& working_state) -> BindExpected<std::size_t> {
      source_scope_ = {};
      impl_->result_columns.clear();
      impl_->result_definitions.clear();
      impl_->where.reset();
      active_aggregate_phase_ = AggregateOccurrencePhase::kResult;
      active_core_is_aggregate_ = false;
      active_group_by_.clear();
      active_having_.reset();
      outer_scope_ = saved.outer;
      active_query_ = step_id;
      active_syntax_query_flag_ = false;
      active_syntax_function_flag_ = false;
      active_on_origin_.reset();
      active_recursive_table_ = recursive_tables_.size();
      recursive_tables_.push_back(working_state);

      const std::size_t step_begin = impl_->query_cores.size();
      ActiveQuery().core_begin = step_begin;
      ActiveQuery().core_count = 1U;
      impl_->query_cores.resize(step_begin + 1U);
      core_metadata_.resize(step_begin + 1U);
      active_core_ = step_begin;
      if (auto body = BindSelectCoreBody(step_core, cte_prepared.compounds[step_index]);
          !body.has_value()) {
        return std::unexpected(std::move(body.error()));
      }
      if (active_core_is_aggregate_) {
        return std::unexpected(BinderError(BindErrorCode::kAggregateMisuse, step_core.span,
                                           "recursive aggregate queries not supported"));
      }
      if (!active_windows_.empty()) {
        return std::unexpected(BinderError(BindErrorCode::kAggregateMisuse, step_core.span,
                                           "cannot use window functions in recursive queries"));
      }
      if (auto group = BindGroupBy(step_core); !group.has_value()) {
        return std::unexpected(std::move(group.error()));
      }
      if (step_core.quantifier == SelectQuantifier::kDistinct) {
        if (auto distinct = RequireResultCollations(step_core.span, impl_->result_columns);
            !distinct.has_value()) {
          return std::unexpected(std::move(distinct.error()));
        }
      }
      if (auto finished = FinishSelectQueryCore(step_core.quantifier); !finished.has_value()) {
        return std::unexpected(std::move(finished.error()));
      }
      const RecursiveWorkingTableState* bound_rec = ActiveRecursiveTable();
      if (bound_rec == nullptr || bound_rec->bound_reference_count != 1U) {
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, step_core.span,
                                           "recursive step did not bind its working table"));
      }
      active_recursive_table_.reset();
      if (BoundCoreResultColumns(impl_->query_cores[step_begin]).size() != col_count) {
        return std::unexpected(BinderError(BindErrorCode::kCompoundColumnCount, step_term.span,
                                           "SELECTs to the left and right of " +
                                               std::string{CompoundName(step_term.operation)} +
                                               " do not have the same number of result columns"));
      }
      if (auto validated = ValidateRequiredResultDefinitions(); !validated.has_value()) {
        return std::unexpected(std::move(validated.error()));
      }
      PublishResultColumns();
      if (auto finalized = FinalizeQueryCaptures(); !finalized.has_value()) {
        return std::unexpected(std::move(finalized.error()));
      }
      return step_begin;
    };

    active_query_ = step_id;
    const BindingArenaCheckpoint step_checkpoint = SaveBindingArena();
    const ValuesTypeInfoScope step_saved_type_info = values_type_info_scope_;
    const std::size_t step_values_work_begin = values_type_info_work_.size();
    auto step_begin = bind_step_pass(working);
    if (!step_begin.has_value()) {
      return std::unexpected(std::move(step_begin.error()));
    }
    {
      const auto base_span = std::span<const BoundQueryCore>{impl_->query_cores}.subspan(
          Query(base_id).core_begin, Query(base_id).core_count);
      const auto step_span = std::span<const BoundQueryCore>{impl_->query_cores}.subspan(
          Query(step_id).core_begin, Query(step_id).core_count);
      std::vector<TypeAffinity> combined_affinities;
      combined_affinities.reserve(col_count);
      for (std::size_t index = 0; index < col_count; ++index) {
        combined_affinities.push_back(DerivedColumnAffinityFromCores(base_span, index, step_span));
      }
      if (combined_affinities != working.column_affinities) {
        RestoreBindingArena(step_checkpoint);
        values_type_info_scope_ = step_saved_type_info;
        values_type_info_work_.resize(step_values_work_begin);
        Query(step_id) = BoundQuery{
            .id = step_id,
            .parent = rec_id,
            .destination = BoundQueryDestination::kMaterialized,
        };
        working.column_affinities = std::move(combined_affinities);
        step_begin = bind_step_pass(working);
        if (!step_begin.has_value()) {
          return std::unexpected(std::move(step_begin.error()));
        }
      }
    }
    if (!values_constructions_.empty()) {
      FinishValuesTypeInfoCore();
    }

    // 3. Assemble rec_id (collations, ORDER BY, LIMIT, output_columns, captures).
    source_scope_ = {};
    impl_->result_columns.clear();
    impl_->result_definitions.clear();
    impl_->where.reset();
    active_aggregate_phase_ = AggregateOccurrencePhase::kResult;
    active_core_is_aggregate_ = false;
    active_group_by_.clear();
    active_having_.reset();
    outer_scope_ = saved.outer;
    active_query_ = rec_id;
    active_syntax_query_flag_ = false;
    active_syntax_function_flag_ = false;
    active_on_origin_.reset();

    std::vector<BoundCollationId> column_collations;
    column_collations.reserve(col_count);
    const auto base_cores = std::span<const BoundQueryCore>{impl_->query_cores}.subspan(
        Query(base_id).core_begin, Query(base_id).core_count);
    const auto step_results = BoundCoreResultColumns(impl_->query_cores[*step_begin]);
    for (std::size_t col = 0; col < col_count; ++col) {
      std::optional<BoundCollationId> selected =
          BoundCompoundResultCollation(base_cores, impl_->expressions, col);
      if (!selected.has_value()) {
        selected = Properties(step_results[col].expression).collation;
      }
      BindExpected<BoundCollationId> collation = selected.has_value()
                                                     ? BindExpected<BoundCollationId>{*selected}
                                                     : InternCollation("BINARY", query.span);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      column_collations.push_back(*collation);
    }

    std::vector<BoundCollationId> union_collations;
    if (union_distinct) {
      union_collations = column_collations;
      for (const BoundCollationId collation : union_collations) {
        if (auto required = RequireCollation(collation, query.span); !required.has_value()) {
          return required;
        }
      }
    }

    auto order_by = BindRecursiveOrderBy(query, base_id, step_id, column_collations);
    if (!order_by.has_value()) {
      return std::unexpected(std::move(order_by.error()));
    }

    if (auto limit = BindLimit(query.limit); !limit.has_value()) {
      return limit;
    }
    const std::optional<BoundLimit> recursive_limit =
        std::exchange(ActiveQuery().limit, std::nullopt);

    ActiveQuery().output_columns = Query(base_id).output_columns;
    ActiveQuery().recursive = std::make_unique<BoundRecursiveQuery>(BoundRecursiveQuery{
        .base_query = base_id,
        .step_query = step_id,
        .union_distinct = union_distinct,
        .union_collations = std::move(union_collations),
        .order_by = std::move(*order_by),
        .limit = recursive_limit,
    });

    if (auto propagated = PropagateChildCaptures(base_id, span); !propagated.has_value()) {
      return propagated;
    }
    if (auto propagated = PropagateChildCaptures(step_id, span); !propagated.has_value()) {
      return propagated;
    }
    if (auto finalized = FinalizeQueryCaptures(); !finalized.has_value()) {
      return finalized;
    }
    if (!values_constructions_.empty()) {
      FinishValuesTypeInfoCore();
      AppendValuesTypeInfoRange(
          saved_values_type_info.clauses[static_cast<std::size_t>(saved_values_type_info.clause)],
          values_type_info_scope_.completed_cores);
      restore.retain_values_work = true;
    }
    return {};
  }();
  if (!bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto propagated = PropagateChildCaptures(rec_id, span); !propagated.has_value()) {
    return std::unexpected(std::move(propagated.error()));
  }
  return rec_id;
}

BindExpected<BoundQueryId> StatementBinder::BindSourceSubquery(
    const TableSourceDefinition& definition, const TableSource& source) {
  if (definition.schema_table_db_index.has_value()) {
    return BindTempSchemaSubquery(source.span, *definition.schema_table_db_index);
  }
  if (definition.view.has_value()) {
    return BindViewSubquery(*definition.view, source.span);
  }
  if (definition.cte.has_value()) {
    return CteEntry(*definition.cte).recursive_ref_count == 1U
               ? BindRecursiveCteQuery(*definition.cte, source.span)
               : BindNonRecursiveCteQuery(*definition.cte, source.span);
  }
  if (!source.subquery.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, source.span,
                                       "subquery source has no syntax query"));
  }
  return BindDerivedTableQuery(*source.subquery, source.span);
}

}  // namespace modern_sqlite::binder_detail
