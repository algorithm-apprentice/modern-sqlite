#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

const ActiveCteEntry& StatementBinder::CteEntry(CteRef ref) const noexcept {
  assert(cte_.has_value());
  if (!cte_.has_value()) {
    std::unreachable();
  }
  const auto& scopes = cte_->scopes;
  assert(ref.scope_id < scopes.size());
  assert(ref.entry_index < scopes[ref.scope_id].entries.size());
  return scopes[ref.scope_id].entries[ref.entry_index];
}

std::optional<CteRef> StatementBinder::LookupCte(std::string_view name) const noexcept {
  if (!cte_.has_value()) {
    return std::nullopt;
  }
  std::optional<std::size_t> scope = active_cte_scope_;
  while (scope.has_value()) {
    const ActiveCteScope& current = cte_->scopes[*scope];
    for (std::size_t index = 0; index < current.entries.size(); ++index) {
      if (NamesEqual(current.entries[index].name, name)) {
        return CteRef{.scope_id = static_cast<std::uint32_t>(*scope),
                      .entry_index = static_cast<std::uint32_t>(index)};
      }
    }
    scope = current.parent;
  }
  return std::nullopt;
}

bool StatementBinder::IsExpandingCte(SelectQueryId query) const noexcept {
  return cte_.has_value() && std::ranges::find(cte_->expanding, query) != cte_->expanding.end();
}

BindExpected<RecursiveCteAnalysis> StatementBinder::AnalyzeRecursiveCteArms(
    const SelectStatement& query, std::string_view name) const {
  RecursiveCteAnalysis result;
  if (query.compounds.empty()) {
    return result;
  }
  std::optional<CompoundOperator> expected_op;
  for (std::size_t idx = query.compounds.size(); idx > 0U; --idx) {
    const CompoundTerm& term = query.compounds[idx - 1U];
    if (term.operation != CompoundOperator::Union && term.operation != CompoundOperator::UnionAll) {
      break;
    }
    if (expected_op.has_value() && term.operation != *expected_op) {
      break;
    }
    const auto* step = std::get_if<SelectCore>(&term.core);
    if (step == nullptr) {
      break;
    }
    std::size_t refs = 0U;
    for (const TableSource& source : step->from) {
      if (source.subquery.has_value()) {
        continue;
      }
      auto parts = NameParts(source.name);
      if (!parts.has_value()) {
        return std::unexpected(parts.error());
      }
      if (parts->size() == 1U && NamesEqual(parts->front(), name)) {
        ++refs;
      }
    }
    if (refs == 0U) {
      break;
    }
    if (refs > 1U) {
      return RecursiveCteAnalysis{
          .recursive_arm_count = 0U,
          .has_multi_ref_arm = true,
      };
    }
    expected_op = term.operation;
    ++result.recursive_arm_count;
  }
  return result;
}

BindExpected<std::size_t> StatementBinder::PushCteScope(const WithClause& with) {
  auto& scopes = EnsureCte().scopes;
  const std::size_t scope_id = scopes.size();
  ActiveCteScope scope{.parent = active_cte_scope_};
  scope.entries.reserve(with.expressions.size());
  for (const CommonTableExpression& cte : with.expressions) {
    std::string cte_name;
    const std::string_view raw_cte_name = SpanText(cte.name);
    if (!IsQuotedToken(raw_cte_name)) [[likely]] {
      cte_name.assign(raw_cte_name);
    } else {
      auto name = Dequote(cte.name);
      if (!name.has_value()) {
        return std::unexpected(name.error());
      }
      cte_name = std::move(*name);
    }
    for (const ActiveCteEntry& existing : scope.entries) {
      if (NamesEqual(existing.name, cte_name)) {
        return std::unexpected(BinderError(BindErrorCode::TableAlreadyExists, cte.name,
                                           "duplicate WITH table name: " + cte_name));
      }
    }
    std::vector<std::string> explicit_columns;
    if (!cte.columns.empty()) {
      explicit_columns.reserve(cte.columns.size());
      for (const SourceSpan column : cte.columns) {
        auto decoded = Dequote(column);
        if (!decoded.has_value()) {
          return std::unexpected(decoded.error());
        }
        explicit_columns.push_back(std::move(*decoded));
      }
      DeduplicateDerivedColumnNames(explicit_columns);
    }
    RecursiveCteAnalysis recursive_analysis_val{};
    const SelectStatement& cte_stmt = tree_.select_query(cte.query);
    if (!cte_stmt.compounds.empty()) {
      auto recursive_analysis = AnalyzeRecursiveCteArms(cte_stmt, cte_name);
      if (!recursive_analysis.has_value()) {
        return std::unexpected(recursive_analysis.error());
      }
      recursive_analysis_val = *recursive_analysis;
    }
    scope.entries.push_back(ActiveCteEntry{
        .name = std::move(cte_name),
        .explicit_columns = std::move(explicit_columns),
        .query = cte.query,
        .span = cte.span,
        .scope_id = scope_id,
        .recursive_arm_count = recursive_analysis_val.recursive_arm_count,
        .has_multi_recursive_ref_arm = recursive_analysis_val.has_multi_ref_arm,
        .materialization = cte.materialization,
        .cte_group_id = next_cte_group_id_++,
    });
  }
  scopes.push_back(std::move(scope));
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
                               return term.operation != CompoundOperator::UnionAll;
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

SourcePreparationStep StatementBinder::AdvanceSourcePreparation(
    SourceQueryPreparation& frame, std::optional<BindError>& pending_error) {
  if (!frame.entered) {
    if (frame.prepared->expanded) {
      return std::nullopt;
    }
    std::size_t recursive_arm_count = 0U;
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
        EnsureCte().expanding.push_back(entry.query);
        state.pushed_expanding = true;
        recursive_arm_count = entry.recursive_arm_count;
        state.recursive_arms_remaining = recursive_arm_count;
      }
      if (frame.syntax->with_clause.has_value()) {
        const std::optional<std::size_t> prev_parent = active_cte_scope_;
        auto pushed = PushCteScope(*frame.syntax->with_clause);
        if (!pushed.has_value()) {
          return std::unexpected(pushed.error());
        }
        frame.prepared->with_cte_parent = prev_parent;
        frame.prepared->with_cte_scope = *pushed;
      }
      EnsureCte().prep_stack.push_back(state);
      frame.has_cte_state = true;
    }
    frame.prepared->compounds.resize(frame.syntax->compounds.size());
    if (recursive_arm_count > 0U) {
      frame.next_core = frame.syntax->compounds.size() + 1U - recursive_arm_count;
      frame.converted = false;
    } else {
      frame.next_core = frame.syntax->compounds.size() + 1U;
      frame.converted = SourceCompoundIsConverted(*frame.syntax);
    }
    frame.entered = true;
  }
  const bool recursive_pending = frame.has_cte_state && cte_.has_value() &&
                                 !cte_->prep_stack.empty() &&
                                 cte_->prep_stack.back().recursive_arms_remaining > 0U;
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
    PreparedQueryCteState& cte_state = cte_->prep_stack.back();
    if (!cte_state.recursive_table_pushed) {
      if (pending_error.has_value()) {
        return std::unexpected(RecordFailure(std::move(*pending_error)));
      }
      if (!frame.cte.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, frame.syntax->span,
                                           "recursive CTE preparation frame has no CTE reference"));
      }
      const CteRef cte_ref = *frame.cte;
      const ActiveCteEntry& entry = CteEntry(cte_ref);
      auto base_columns = PrepareDerivedTableColumns(entry.query);
      if (!base_columns.has_value()) {
        return std::unexpected(base_columns.error());
      }
      std::vector<std::string> working_columns;
      if (!entry.explicit_columns.empty()) {
        if (entry.explicit_columns.size() != base_columns->size()) {
          return std::unexpected(BinderError(
              BindErrorCode::ColumnCountMismatch, entry.span,
              "table " + entry.name + " has " + std::to_string(base_columns->size()) +
                  " values for " + std::to_string(entry.explicit_columns.size()) + " columns"));
        }
        working_columns = entry.explicit_columns;
      } else {
        working_columns = std::move(*base_columns);
      }
      active_recursive_table_ = cte_->recursive_tables.size();
      cte_->recursive_tables.push_back(RecursiveWorkingTableState{
          .cte = cte_ref,
          .column_names = std::move(working_columns),
          .direct_from_allowed = false,
      });
      cte_state.recursive_table_pushed = true;
    }
    const std::size_t arm_idx = frame.syntax->compounds.size() - cte_state.recursive_arms_remaining;
    --cte_state.recursive_arms_remaining;
    const bool is_last_arm = cte_state.recursive_arms_remaining == 0U;
    return std::optional<SourcePreparationFrame>{SourceCorePreparation{
        .syntax = &frame.syntax->compounds[arm_idx].core,
        .prepared = &frame.prepared->compounds[arm_idx],
        .tail = is_last_arm ? frame.syntax : nullptr,
        .omit_group = false,
        .allow_recursive_from = true,
    }};
  }
  if (frame.converted) {
    if (!frame.wrapper_started) {
      if (pending_error.has_value()) {
        return std::unexpected(RecordFailure(std::move(*pending_error)));
      }
      frame.wrapper_started = true;
    }
    if (const auto child = SourceQueryTailChild(*frame.syntax, true, frame.next_child);
        child.has_value()) {
      ++frame.next_child;
      return std::optional<SourcePreparationFrame>{SourceExpressionPreparation{.syntax = *child}};
    }
  }
  if (frame.has_cte_state && cte_.has_value()) {
    const PreparedQueryCteState state = cte_->prep_stack.back();
    cte_->prep_stack.pop_back();
    active_recursive_table_ = state.previous_recursive_table;
    if (state.pushed_expanding) {
      cte_->expanding.pop_back();
    }
    active_cte_scope_ = state.previous_cte_scope;
    frame.has_cte_state = false;
  }
  frame.prepared->expanded = true;
  return std::nullopt;
}

SourcePreparationStep StatementBinder::AdvanceSourcePreparation(
    SourceCorePreparation& frame, std::optional<BindError>& pending_error) {
  if (const auto* select = std::get_if<SelectCore>(frame.syntax); select != nullptr) {
    if (!frame.entered) {
      const bool check_cte = active_cte_scope_.has_value() || active_recursive_table_.has_value();
      while (frame.next_from_subquery < select->from.size()) {
        const TableSource& source = select->from[frame.next_from_subquery++];
        if (source.subquery.has_value()) {
          PreparedQuerySources& child_prepared = query_source_preparations_[source.subquery->value];
          if (source.is_parenthesized_join) {
            child_prepared.first.is_parenthesized_join = true;
          }
          return std::optional<SourcePreparationFrame>{SourceQueryPreparation{
              .syntax = &tree_.select_query(*source.subquery),
              .prepared = &child_prepared,
          }};
        }
        if (!check_cte || source.name.parts.size() != 1U) {
          continue;
        }
        std::optional<DecodedNameParts> decoded_parts;
        std::string_view single_name;
        const std::string_view raw_part = SpanText(source.name.parts.front());
        if (!IsQuotedToken(raw_part)) [[likely]] {
          single_name = raw_part;
        } else {
          auto parts = NameParts(source.name);
          if (!parts.has_value()) {
            return std::unexpected(parts.error());
          }
          if (parts->size() != 1U) {
            continue;
          }
          decoded_parts.emplace(std::move(*parts));
          single_name = decoded_parts->front();
        }
        const RecursiveWorkingTableState* active_rec = ActiveRecursiveTable();
        if (frame.allow_recursive_from && active_rec != nullptr &&
            NamesEqual(single_name, CteEntry(active_rec->cte).name)) {
          continue;
        }
        if (const auto cte_ref = LookupCte(single_name); cte_ref.has_value()) {
          const ActiveCteEntry& entry = CteEntry(*cte_ref);
          if (IsExpandingCte(entry.query)) {
            const bool multiple_recursive = active_rec != nullptr && active_rec->cte == *cte_ref;
            return std::unexpected(BinderError(
                BindErrorCode::UnsupportedFeature, source.name.span,
                (multiple_recursive ? "multiple recursive references: " : "circular reference: ") +
                    entry.name));
          }
          if (entry.has_multi_recursive_ref_arm) {
            return std::unexpected(
                BinderError(BindErrorCode::UnsupportedFeature, source.name.span,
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
      auto* const recursive_table = frame.allow_recursive_from ? ActiveRecursiveTable() : nullptr;
      const RestoreDirectFrom restore_direct{
          .binder = *this,
          .active = recursive_table != nullptr,
      };
      if (recursive_table != nullptr) {
        recursive_table->direct_from_allowed = true;
      }
      if (auto prepared = PrepareSelectCoreSources(*select, *frame.prepared, pending_error);
          !prepared.has_value()) {
        return std::unexpected(prepared.error());
      }
      frame.entered = true;
    }
    if (!has_subquery_expressions_) {
      return std::nullopt;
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
      if (!cold_.has_value() || cold_->values_constructions.empty()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, values.span,
                                           "VALUES source preparation schedule is missing"));
      }
      const auto& constructions = cold_->values_constructions;
      const auto found =
          std::ranges::find(constructions, &values, &NativeValuesConstruction::syntax);
      if (found == constructions.end() || found->chunks.empty()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, values.span,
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
        return std::unexpected(RecordFailure(std::move(*pending_error)));
      }
      if (row.size() > options_.maximum_result_columns) {
        return std::unexpected(BinderError(BindErrorCode::ResultColumnLimitExceeded, values.span,
                                           "too many columns in result set"));
      }
      frame.chunk_entered = true;
    }
    const std::size_t expressions =
        chunk != nullptr && chunk->schedule == BoundValuesEvaluationSchedule::ProducerEager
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

SourcePreparationStep StatementBinder::AdvanceSourcePreparation(SourceExpressionPreparation& frame,
                                                                std::optional<BindError>&) {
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

SourcePreparationStep StatementBinder::AdvanceSourcePreparation(SourceRowPreparation& frame,
                                                                std::optional<BindError>&) {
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
      if (binder.cte_.has_value()) {
        while (binder.cte_->expanding.size() > saved_expanding) {
          binder.cte_->expanding.pop_back();
        }
        while (binder.cte_->prep_stack.size() > saved_prep_stack) {
          binder.cte_->prep_stack.pop_back();
        }
      }
      binder.active_recursive_table_ = saved_recursive;
    }
  };
  const RestorePreparationCteState restore{
      .binder = *this,
      .saved_scope = active_cte_scope_,
      .saved_expanding = cte_.has_value() ? cte_->expanding.size() : 0U,
      .saved_prep_stack = cte_.has_value() ? cte_->prep_stack.size() : 0U,
      .saved_recursive = active_recursive_table_,
  };
  compiler_detail::ContinuationStack<SourcePreparationFrame, 8U> pending;
  std::optional<BindError> pending_error;
  while (true) {
    auto next = std::visit(
        [this, &pending_error](auto& frame) {
          return this->AdvanceSourcePreparation(frame, pending_error);
        },
        current);
    if (!next.has_value()) {
      return std::unexpected(next.error());
    }
    if (next->has_value()) {
      pending.Push(SourcePreparationFrame{current});
      current = **next;
      continue;
    }
    if (pending.empty()) {
      return pending_error.has_value()
                 ? BindExpected<void>{std::unexpected(RecordFailure(std::move(*pending_error)))}
                 : BindExpected<void>{};
    }
    current = pending.Pop();
  }
}

BindExpected<void> StatementBinder::PropagateChildCaptures(BoundQueryId child_id, SourceSpan span) {
  if (Query(child_id).captures.empty()) [[likely]] {
    return {};
  }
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
          return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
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
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "query binding cache index is invalid"));
  }
  const std::size_t binding_index = query_binding_base_ + syntax_query.value;
  if (!query_bindings_[binding_index].has_value()) {
    if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max() - 1U) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, span, "bound query identity overflow"));
    }
    const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
    impl_->nested_queries.push_back(BoundQuery{
        .id = id,
        .parent = active_query_,
        .destination = BoundQueryDestination::Materialized,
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
      return std::unexpected(bound.error());
    }
    query_bindings_[binding_index] = id;
  }
  const BoundQueryId query_id = query_bindings_[binding_index].value_or(BoundQueryId{0});
  if (auto propagated = PropagateChildCaptures(query_id, span); !propagated.has_value()) {
    return std::unexpected(propagated.error());
  }
  return query_id;
}

BindExpected<BoundQueryId> StatementBinder::BindNonRecursiveCteQuery(CteRef cte_ref,
                                                                     SourceSpan span) {
  const SelectQueryId cte_query = CteEntry(cte_ref).query;
  const std::size_t cte_scope_id = CteEntry(cte_ref).scope_id;
  const std::size_t cte_explicit_cols = CteEntry(cte_ref).explicit_columns.size();
  const SourceSpan cte_span = CteEntry(cte_ref).span;
  if (cte_query.value >= tree_.select_queries().size()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "CTE syntax query index is invalid"));
  }
  if (EnsureCte().expanding.size() >= kMaximumCteExpansionDepth ||
      impl_->nested_queries.size() >= kMaximumExpandedCteQueries) {
    return std::unexpected(BinderError(BindErrorCode::ExpressionDepthExceeded, span,
                                       "CTE expansion depth limit exceeded"));
  }
  if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max() - 1U) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "bound query identity overflow"));
  }
  const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = id,
      .parent = active_query_,
      .destination = BoundQueryDestination::Materialized,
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
        if (binder.cte_.has_value()) {
          binder.cte_->expanding.pop_back();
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
    EnsureCte().expanding.push_back(cte_query);
    const RestoreCteBindingScope restore{
        .binder = *this,
        .saved = saved,
        .definition_scope = std::exchange(definition_name_scope_, nullptr),
        .cte_scope = std::exchange(active_cte_scope_, cte_scope_id),
        .recursive_table = std::exchange(active_recursive_table_, std::nullopt),
        .binding_base = saved_binding_base,
        .binding_size = new_binding_base,
    };
    outer_scope_ = saved.outer;
    active_query_ = id;
    active_syntax_query_flag_ = false;
    active_syntax_function_flag_ = false;
    active_on_origin_.reset();
    bound = BindQueryWithSourceTypeInfo(tree_.select_query(cte_query), false, cte_query);
  }
  if (!bound.has_value()) {
    return std::unexpected(bound.error());
  }
  if (cte_explicit_cols != 0U && Query(id).output_columns.size() != cte_explicit_cols) {
    return std::unexpected(BinderError(BindErrorCode::ColumnCountMismatch, cte_span,
                                       "table " + CteEntry(cte_ref).name + " has " +
                                           std::to_string(Query(id).output_columns.size()) +
                                           " values for " + std::to_string(cte_explicit_cols) +
                                           " columns"));
  }
  if (auto propagated = PropagateChildCaptures(id, span); !propagated.has_value()) {
    return std::unexpected(propagated.error());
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
    return std::unexpected(collation.error());
  }
  return std::optional<BoundCollationId>{*collation};
}

BindExpected<std::vector<BoundRecursiveOrderTerm>> StatementBinder::BindRecursiveOrderBy(
    const SelectStatement& query, BoundQueryId base_id, std::span<const BoundQueryId> step_ids,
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
        return std::unexpected(matched.error());
      }
    }
    for (const BoundQueryId step_id : step_ids) {
      if (remaining == 0U) {
        break;
      }
      active_query_ = step_id;
      if (auto matched = MatchCompoundOrderByCore(query, matches, remaining, 0U, false);
          !matched.has_value()) {
        return std::unexpected(matched.error());
      }
    }
  }
  for (std::size_t term_index = 0; term_index < matches.size(); ++term_index) {
    if (!matches[term_index].result_column.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::CompoundOrderByTerm, query.order_by[term_index].span,
                      std::to_string(term_index + 1U) +
                          " ORDER BY term does not match any column in the result set"));
    }
  }

  terms.reserve(query.order_by.size());
  for (std::size_t term_index = 0; term_index < query.order_by.size(); ++term_index) {
    const OrderingTerm& term = query.order_by[term_index];
    const std::optional<std::size_t> matched_column = matches[term_index].result_column;
    if (!matched_column.has_value() || *matched_column >= column_collations.size()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, term.span,
                                         "matched recursive ORDER BY column is out of range"));
    }
    auto explicit_collation = ExplicitOrderByCollation(term.expression);
    if (!explicit_collation.has_value()) {
      return std::unexpected(explicit_collation.error());
    }
    const BoundCollationId collation =
        explicit_collation->has_value() ? **explicit_collation : column_collations[*matched_column];
    if (auto required = RequireCollation(collation, term.span); !required.has_value()) {
      return std::unexpected(required.error());
    }
    const SortOrder order =
        term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending;
    const BoundNullPlacement null_placement =
        term.null_order == NullOrder::First  ? BoundNullPlacement::First
        : term.null_order == NullOrder::Last ? BoundNullPlacement::Last
        : order == SortOrder::Descending     ? BoundNullPlacement::Last
                                             : BoundNullPlacement::First;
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
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "recursive CTE syntax query index is invalid"));
  }
  const SelectStatement& query = tree_.select_query(cte.query);
  const std::size_t rec_arm_count = cte.recursive_arm_count;
  if (rec_arm_count == 0U || rec_arm_count > query.compounds.size()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "recursive CTE arm count is invalid"));
  }
  const std::size_t first_rec_index = query.compounds.size() - rec_arm_count;
  for (std::size_t idx = first_rec_index; idx < query.compounds.size(); ++idx) {
    if (!std::holds_alternative<SelectCore>(query.compounds[idx].core)) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                         "recursive CTE arms must be SELECT cores"));
    }
  }
  if (EnsureCte().expanding.size() >= kMaximumCteExpansionDepth ||
      rec_arm_count > kMaximumExpandedCteQueries - 2U ||
      impl_->nested_queries.size() > kMaximumExpandedCteQueries - 2U - rec_arm_count) {
    return std::unexpected(BinderError(BindErrorCode::ExpressionDepthExceeded, span,
                                       "CTE expansion depth limit exceeded"));
  }
  const PreparedQuerySources& cte_prepared = query_source_preparations_[cte.query.value];
  if (!cte_prepared.expanded || cte_prepared.compounds.size() != query.compounds.size()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "recursive CTE prepared sources are missing"));
  }
  if (rec_arm_count > std::numeric_limits<std::uint32_t>::max() - 2U ||
      impl_->nested_queries.size() >
          std::numeric_limits<std::uint32_t>::max() - 2U - rec_arm_count) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "bound query identity overflow"));
  }
  const BoundQueryId rec_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = rec_id,
      .parent = active_query_,
      .destination = BoundQueryDestination::Materialized,
  });
  const BoundQueryId base_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = base_id,
      .parent = rec_id,
      .destination = BoundQueryDestination::Materialized,
  });
  std::vector<BoundQueryId> step_ids;
  step_ids.reserve(rec_arm_count);
  for (std::size_t k = 0U; k < rec_arm_count; ++k) {
    const BoundQueryId sid{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
    impl_->nested_queries.push_back(BoundQuery{
        .id = sid,
        .parent = rec_id,
        .destination = BoundQueryDestination::Materialized,
    });
    step_ids.push_back(sid);
  }

  const bool union_distinct = query.compounds[first_rec_index].operation == CompoundOperator::Union;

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
        if (binder.cte_.has_value()) {
          binder.cte_->expanding.pop_back();
        }
        binder.values_type_info_scope_ = values_type_info;
        if (!retain_values_work && binder.cold_.has_value()) {
          while (binder.cold_->values_type_info_work.size() > values_work_begin) {
            binder.cold_->values_type_info_work.pop_back();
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
    EnsureCte().expanding.push_back(cte.query);
    RestoreRecursiveScope restore{
        .binder = *this,
        .saved = saved,
        .definition_scope = std::exchange(definition_name_scope_, nullptr),
        .cte_scope = std::exchange(active_cte_scope_, cte.scope_id),
        .recursive_table = std::exchange(active_recursive_table_, std::nullopt),
        .values_type_info = saved_values_type_info,
        .values_work_begin = ValuesTypeInfoWorkSize(),
        .binding_base = saved_binding_base,
        .binding_size = new_binding_base,
    };
    if (query.with_clause.has_value()) {
      if (auto pushed = PushCteScope(*query.with_clause); !pushed.has_value()) {
        return std::unexpected(pushed.error());
      }
    }

    // 1. Bind base query (first + compounds[0 .. first_rec_index - 1]).
    outer_scope_ = saved.outer;
    active_query_ = base_id;
    active_syntax_query_flag_ = false;
    active_syntax_function_flag_ = false;
    active_on_origin_.reset();
    const std::size_t base_begin = impl_->query_cores.size();
    const std::size_t base_count = first_rec_index + 1U;
    ActiveQuery().core_begin = base_begin;
    ActiveQuery().core_count = base_count;
    ActiveQuery().compound_operators.reserve(first_rec_index);
    impl_->query_cores.resize(base_begin + base_count);
    core_metadata_.resize(base_begin + base_count);
    active_core_ = base_begin;
    if (first_rec_index == 0U && std::holds_alternative<SelectCore>(query.first)) {
      const auto& first_select = std::get<SelectCore>(query.first);
      if (auto body = BindSelectCoreBody(first_select, cte_prepared.first); !body.has_value()) {
        return body;
      }
      if (auto group = BindGroupBy(first_select); !group.has_value()) {
        return group;
      }
      if (first_select.quantifier == SelectQuantifier::Distinct) {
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
      for (std::size_t index = 0; index < first_rec_index; ++index) {
        const CompoundTerm& term = query.compounds[index];
        ActiveQuery().compound_operators.push_back(term.operation);
        active_core_ = base_begin + index + 1U;
        if (auto core = BindQueryCore(term.core, cte_prepared.compounds[index]);
            !core.has_value()) {
          return core;
        }
      }
      if (first_rec_index > 0U) {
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
    if (HasValuesConstructions()) {
      FinishValuesTypeInfoCore();
    }

    const BoundQuery& base_query = Query(base_id);
    const std::size_t col_count = base_query.output_columns.size();
    if (!cte.explicit_columns.empty() && cte.explicit_columns.size() != col_count) {
      return std::unexpected(
          BinderError(BindErrorCode::ColumnCountMismatch, cte.span,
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
        return std::unexpected(prepared_names.error());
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

    // 2. Bind all recursive step queries (compounds[first_rec_index .. N-1]), rebinding once if
    //    any step branch narrows working-table column affinity (e.g. INT UNION ALL TEXT -> NONE).
    const auto bind_steps_pass = [&](const RecursiveWorkingTableState& working_state)
        -> BindExpected<std::vector<std::size_t>> {
      std::vector<std::size_t> step_begins;
      step_begins.reserve(rec_arm_count);
      for (std::size_t k = 0U; k < rec_arm_count; ++k) {
        const std::size_t compound_idx = first_rec_index + k;
        const CompoundTerm& arm_term = query.compounds[compound_idx];
        const auto& arm_core = std::get<SelectCore>(arm_term.core);
        source_scope_ = {};
        impl_->result_columns.clear();
        impl_->result_definitions.clear();
        impl_->where.reset();
        active_aggregate_phase_ = AggregateOccurrencePhase::Result;
        active_core_is_aggregate_ = false;
        active_group_by_.clear();
        active_having_.reset();
        outer_scope_ = saved.outer;
        active_query_ = step_ids[k];
        active_syntax_query_flag_ = false;
        active_syntax_function_flag_ = false;
        active_on_origin_.reset();
        auto& rec_tables = EnsureCte().recursive_tables;
        active_recursive_table_ = rec_tables.size();
        rec_tables.push_back(working_state);

        const std::size_t step_begin = impl_->query_cores.size();
        ActiveQuery().core_begin = step_begin;
        ActiveQuery().core_count = 1U;
        impl_->query_cores.resize(step_begin + 1U);
        core_metadata_.resize(step_begin + 1U);
        active_core_ = step_begin;
        if (auto body = BindSelectCoreBody(arm_core, cte_prepared.compounds[compound_idx]);
            !body.has_value()) {
          return std::unexpected(body.error());
        }
        if (active_core_is_aggregate_) {
          return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, arm_core.span,
                                             "recursive aggregate queries not supported"));
        }
        if (HasActiveWindows()) {
          return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, arm_core.span,
                                             "cannot use window functions in recursive queries"));
        }
        if (auto group = BindGroupBy(arm_core); !group.has_value()) {
          return std::unexpected(group.error());
        }
        if (arm_core.quantifier == SelectQuantifier::Distinct) {
          if (auto distinct = RequireResultCollations(arm_core.span, impl_->result_columns);
              !distinct.has_value()) {
            return std::unexpected(distinct.error());
          }
        }
        if (auto finished = FinishSelectQueryCore(arm_core.quantifier); !finished.has_value()) {
          return std::unexpected(finished.error());
        }
        const RecursiveWorkingTableState* bound_rec = ActiveRecursiveTable();
        if (bound_rec == nullptr || bound_rec->bound_reference_count != 1U) {
          return std::unexpected(BinderError(BindErrorCode::InternalInvariant, arm_core.span,
                                             "recursive step did not bind its working table"));
        }
        active_recursive_table_.reset();
        if (BoundCoreResultColumns(impl_->query_cores[step_begin]).size() != col_count) {
          return std::unexpected(BinderError(BindErrorCode::CompoundColumnCount, arm_term.span,
                                             "SELECTs to the left and right of " +
                                                 std::string{CompoundName(arm_term.operation)} +
                                                 " do not have the same number of result columns"));
        }
        if (auto validated = ValidateRequiredResultDefinitions(); !validated.has_value()) {
          return std::unexpected(validated.error());
        }
        PublishResultColumns();
        if (auto finalized = FinalizeQueryCaptures(); !finalized.has_value()) {
          return std::unexpected(finalized.error());
        }
        if (HasValuesConstructions()) {
          FinishValuesTypeInfoCore();
        }
        step_begins.push_back(step_begin);
      }
      return step_begins;
    };

    active_query_ = rec_id;
    const BindingArenaCheckpoint step_checkpoint = SaveBindingArena();
    const ValuesTypeInfoScope step_saved_type_info = values_type_info_scope_;
    const std::size_t step_values_work_begin = ValuesTypeInfoWorkSize();
    auto step_begins = bind_steps_pass(working);
    if (!step_begins.has_value()) {
      return std::unexpected(step_begins.error());
    }
    {
      const auto base_span = std::span<const BoundQueryCore>{impl_->query_cores}.subspan(
          Query(base_id).core_begin, Query(base_id).core_count);
      std::vector<TypeAffinity> combined_affinities;
      combined_affinities.reserve(col_count);
      for (std::size_t index = 0; index < col_count; ++index) {
        combined_affinities.push_back(DerivedColumnAffinityFromCores(base_span, index, step_ids));
      }
      if (combined_affinities != working.column_affinities) {
        active_query_ = rec_id;
        RestoreBindingArena(step_checkpoint);
        values_type_info_scope_ = step_saved_type_info;
        if (cold_.has_value()) {
          cold_->values_type_info_work.resize(step_values_work_begin);
        }
        for (const BoundQueryId sid : step_ids) {
          Query(sid) = BoundQuery{
              .id = sid,
              .parent = rec_id,
              .destination = BoundQueryDestination::Materialized,
          };
        }
        working.column_affinities = std::move(combined_affinities);
        step_begins = bind_steps_pass(working);
        if (!step_begins.has_value()) {
          return std::unexpected(step_begins.error());
        }
      }
    }

    // 3. Assemble rec_id (collations, ORDER BY, LIMIT, output_columns, captures).
    source_scope_ = {};
    impl_->result_columns.clear();
    impl_->result_definitions.clear();
    impl_->where.reset();
    active_aggregate_phase_ = AggregateOccurrencePhase::Result;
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
    for (std::size_t col = 0; col < col_count; ++col) {
      std::optional<BoundCollationId> selected =
          BoundCompoundResultCollation(base_cores, impl_->expressions, col);
      for (std::size_t k = 0U; k < step_begins->size() && !selected.has_value(); ++k) {
        const auto step_results = BoundCoreResultColumns(impl_->query_cores[(*step_begins)[k]]);
        selected = Properties(step_results[col].expression).collation;
      }
      BindExpected<BoundCollationId> collation = selected.has_value()
                                                     ? BindExpected<BoundCollationId>{*selected}
                                                     : InternCollation("BINARY", query.span);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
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

    auto order_by = BindRecursiveOrderBy(query, base_id, step_ids, column_collations);
    if (!order_by.has_value()) {
      return std::unexpected(order_by.error());
    }

    if (auto limit = BindLimit(query.limit); !limit.has_value()) {
      return limit;
    }
    const std::optional<BoundLimit> recursive_limit =
        std::exchange(ActiveQuery().limit, std::nullopt);

    ActiveQuery().output_columns = Query(base_id).output_columns;
    for (BoundResultColumn& out_col : ActiveQuery().output_columns) {
      out_col.database_name.reset();
      out_col.table_name.reset();
      out_col.origin_name.reset();
    }
    ActiveQuery().recursive = std::make_unique<BoundRecursiveQuery>(BoundRecursiveQuery{
        .base_query = base_id,
        .step_queries = step_ids,
        .union_distinct = union_distinct,
        .union_collations = std::move(union_collations),
        .order_by = std::move(*order_by),
        .limit = recursive_limit,
    });

    if (auto propagated = PropagateChildCaptures(base_id, span); !propagated.has_value()) {
      return propagated;
    }
    for (const BoundQueryId sid : step_ids) {
      if (auto propagated = PropagateChildCaptures(sid, span); !propagated.has_value()) {
        return propagated;
      }
    }
    if (auto finalized = FinalizeQueryCaptures(); !finalized.has_value()) {
      return finalized;
    }
    if (HasValuesConstructions()) {
      FinishValuesTypeInfoCore();
      AppendValuesTypeInfoRange(
          saved_values_type_info.clauses[static_cast<std::size_t>(saved_values_type_info.clause)],
          values_type_info_scope_.completed_cores);
      restore.retain_values_work = true;
    }
    return {};
  }();
  if (!bound.has_value()) {
    return std::unexpected(bound.error());
  }
  if (auto propagated = PropagateChildCaptures(rec_id, span); !propagated.has_value()) {
    return std::unexpected(propagated.error());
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
    return CteEntry(*definition.cte).recursive_arm_count > 0U
               ? BindRecursiveCteQuery(*definition.cte, source.span)
               : BindNonRecursiveCteQuery(*definition.cte, source.span);
  }
  if (!source.subquery.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, source.span,
                                       "subquery source has no syntax query"));
  }
  return BindDerivedTableQuery(*source.subquery, source.span);
}

}  // namespace modern_sqlite::binder_detail
