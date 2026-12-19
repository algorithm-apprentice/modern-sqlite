#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

bool StatementBinder::OwnsActiveSource(BoundSourceId source) const noexcept {
  return std::ranges::find(source_scope_.states, source, &SourceState::id) !=
         source_scope_.states.end();
}

bool StatementBinder::OwnsAggregateSource(BoundSourceId source) const noexcept {
  const std::span<const SourceState> sources =
      definition_name_scope_ != nullptr ? definition_name_scope_->sources
                                        : std::span<const SourceState>{source_scope_.states};
  return std::ranges::find(sources, source, &SourceState::id) != sources.end();
}

bool StatementBinder::OwnsQuerySource(BoundSourceId source) const noexcept {
  return std::ranges::any_of(ActiveCores(), [source](const BoundQueryCore& core) {
    const auto* select = std::get_if<BoundSelectCore>(&core);
    return select != nullptr &&
           std::ranges::find(select->table_sources, source, &BoundTableSource::id) !=
               select->table_sources.end();
  });
}

bool StatementBinder::IsQueryAncestor(BoundQueryId ancestor,
                                      BoundQueryId descendant) const noexcept {
  while (descendant != ancestor) {
    const std::optional<BoundQueryId> parent = Query(descendant).parent;
    if (!parent.has_value()) {
      return false;
    }
    descendant = *parent;
  }
  return true;
}

const BoundAggregateContextCapture* StatementBinder::FindAggregateContextCapture(
    std::span<const BoundQueryCapture> captures, BoundQueryId owner) noexcept {
  for (const BoundQueryCapture& capture : captures) {
    const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
    if (aggregate != nullptr && aggregate->query == owner) {
      return aggregate;
    }
  }
  return nullptr;
}

BindExpected<void> StatementBinder::MergeAggregateContextCapture(
    std::vector<BoundQueryCapture>& captures, const BoundAggregateContextCapture& candidate) {
  const auto found = std::ranges::find_if(captures, [&](const BoundQueryCapture& capture) {
    const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
    return aggregate != nullptr && aggregate->query == candidate.query &&
           aggregate->expression == candidate.expression;
  });
  if (found == captures.end()) {
    captures.emplace_back(candidate);
  }
  return {};
}

BindExpected<void> StatementBinder::NormalizeAggregateContextCaptures() {
  auto& captures = ActiveQuery().captures;
  for (std::size_t index = 0; index < captures.size(); ++index) {
    auto* selected = std::get_if<BoundAggregateContextCapture>(&captures[index]);
    if (selected == nullptr) {
      continue;
    }
    const auto source_anchored = [&](BoundExpressionId expression) -> std::optional<bool> {
      if (expression.value() >= impl_->expressions.size()) {
        return std::nullopt;
      }
      const auto* call = std::get_if<BoundAggregateCallExpression>(
          &impl_->expressions[expression.value()].payload);
      const BoundAggregateInvocation* invocation =
          call == nullptr ? nullptr : AggregateInvocationForExpression(expression, *call);
      return invocation == nullptr ? std::nullopt : std::optional{invocation->source_anchored};
    };
    std::optional<bool> selected_anchored = source_anchored(selected->expression);
    if (!selected_anchored.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, {}, "aggregate context has no invocation"));
    }
    for (std::size_t candidate_index = index + 1U; candidate_index < captures.size();) {
      const auto* candidate = std::get_if<BoundAggregateContextCapture>(&captures[candidate_index]);
      if (candidate == nullptr || candidate->query != selected->query) {
        ++candidate_index;
        continue;
      }
      const std::optional<bool> candidate_anchored = source_anchored(candidate->expression);
      if (!candidate_anchored.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                           "aggregate context has no invocation"));
      }
      if (!*selected_anchored && *candidate_anchored) {
        selected->expression = candidate->expression;
        selected_anchored = true;
      }
      captures.erase(captures.begin() + static_cast<std::ptrdiff_t>(candidate_index));
    }
  }
  return {};
}

BindExpected<void> StatementBinder::RecordQueryCaptures(BoundExpressionId id) {
  auto visitor = [&](const BoundQueryCapture& dependency) {
    auto& captures = ActiveQuery().captures;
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
          return false;
        }
      }
    }
    return true;
  };
  if (!VisitQueryDependencies(impl_->expressions, impl_->source_columns, id, CaptureLookup(),
                              BoundSourceDependency::Binding, visitor)) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                       "captured expression has invalid query dependencies"));
  }
  return {};
}

BindExpected<void> StatementBinder::RecordOwnerAggregateCaptures(BoundExpressionId id) {
  auto visitor = [&](const BoundQueryCapture& dependency) {
    auto& captures = ActiveQuery().captures;
    if (const auto* source = std::get_if<BoundSourceCapture>(&dependency); source != nullptr) {
      if (!OwnsActiveSource(source->identity.source) &&
          FindSourceCapture(std::span{captures}, source->identity) == nullptr) {
        captures.emplace_back(BoundSourceCapture{.identity = source->identity});
      }
      return true;
    }
    if (const auto* context = std::get_if<BoundQueryContextCapture>(&dependency);
        context != nullptr) {
      if (context->query == active_query_ || IsQueryAncestor(active_query_, context->query)) {
        return true;
      }
      if (!IsQueryAncestor(context->query, active_query_)) {
        return false;
      }
      const bool recorded = std::ranges::any_of(captures, [context](const auto& capture) {
        const auto* existing = std::get_if<BoundQueryContextCapture>(&capture);
        return existing != nullptr && existing->query == context->query;
      });
      if (!recorded) {
        captures.emplace_back(*context);
      }
      return true;
    }
    const auto aggregate = std::get<BoundAggregateContextCapture>(dependency);
    if (aggregate.query == active_query_ || IsQueryAncestor(active_query_, aggregate.query)) {
      return false;
    }
    if (!IsQueryAncestor(aggregate.query, active_query_)) {
      return false;
    }
    if (const auto merged = MergeAggregateContextCapture(captures, aggregate);
        !merged.has_value()) {
      return false;
    }
    return true;
  };
  if (!VisitQueryDependencies(impl_->expressions, impl_->source_columns, id, CaptureLookup(),
                              BoundSourceDependency::Binding, visitor)) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                       "outer aggregate has invalid query dependencies"));
  }
  return {};
}

BindExpected<void> StatementBinder::ReparentExpressionQueries(BoundExpressionId id,
                                                              BoundQueryId previous,
                                                              BoundQueryId owner) {
  struct Frame {
    BoundExpressionId expression;
    std::size_t next_child = 0;
  };
  compiler_detail::ContinuationStack<Frame, 8U> pending;
  Frame current{.expression = id};
  while (true) {
    const BoundExpression& expression = impl_->expressions[current.expression.value()];
    if (const auto* subquery = std::get_if<BoundSubqueryExpression>(&expression.payload);
        subquery != nullptr) {
      BoundQuery& query = Query(subquery->query);
      if (query.parent != previous && query.parent != owner) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, expression.span,
                                           "aggregate query has an invalid lexical parent"));
      }
      query.parent = owner;
    } else if (const auto* membership = std::get_if<BoundInExpression>(&expression.payload);
               membership != nullptr && membership->query.has_value()) {
      BoundQuery& query = Query(*membership->query);
      if (query.parent != previous && query.parent != owner) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, expression.span,
                                           "aggregate query has an invalid lexical parent"));
      }
      query.parent = owner;
    }
    if (const auto child = BoundOrdinaryChild(current.expression, current.next_child);
        child.has_value()) {
      ++current.next_child;
      if (BoundOrdinaryChild(current.expression, current.next_child).has_value()) {
        pending.Push(Frame{current});
      }
      current = Frame{.expression = *child};
    } else if (pending.empty()) {
      return {};
    } else {
      current = pending.Pop();
    }
  }
}

BindExpected<void> StatementBinder::PrepareOuterAggregateInvocation(
    PendingAggregateInvocation& pending) {
  if (pending.site_query == pending.owner_query) {
    return {};
  }
  if (active_query_ != pending.owner_query || active_core_ != pending.owner_core) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                       "outer aggregate finalized under the wrong owner"));
  }
  const auto prepare = [&](BoundExpressionId id) -> BindExpected<void> {
    if (auto reparented = ReparentExpressionQueries(id, pending.site_query, pending.owner_query);
        !reparented.has_value()) {
      return reparented;
    }
    return RecordOwnerAggregateCaptures(id);
  };
  for (const BoundExpressionId argument : pending.invocation.arguments) {
    if (auto prepared = prepare(argument); !prepared.has_value()) {
      return prepared;
    }
  }
  for (const BoundOrderingTerm& term : pending.invocation.order_by) {
    if (auto prepared = prepare(term.expression); !prepared.has_value()) {
      return prepared;
    }
  }
  if (pending.invocation.filter.has_value()) {
    return prepare(*pending.invocation.filter);
  }
  return {};
}

BindExpected<void> StatementBinder::FinalizeQueryCaptures() {
  if (ActiveQuery().captures.empty()) [[likely]] {
    return {};
  }
  if (auto normalized = NormalizeAggregateContextCaptures(); !normalized.has_value()) {
    return normalized;
  }
  auto visitor = [&](const BoundSourceLeafIdentity& identity,
                     std::optional<BoundExpressionId> value) {
    if (OwnsQuerySource(identity.source)) {
      return true;
    }
    auto& captures = ActiveQuery().captures;
    auto* capture = FindSourceCapture(std::span{captures}, identity);
    if (capture == nullptr || !value.has_value()) {
      return false;
    }
    if (!capture->value.has_value()) {
      capture->value = *value;
    }
    return true;
  };
  bool valid = true;
  const auto consume = [&](BoundExpressionId id) {
    valid = valid && VisitSourceLeaves(impl_->expressions, impl_->source_columns, id,
                                       CaptureLookup(), BoundSourceDependency::Value, visitor);
  };
  const BoundQuery& query = ActiveQuery();
  if (query.recursive != nullptr) {
    const BoundQueryId base_id = query.recursive->base_query;
    const std::vector<BoundQueryId> step_ids = query.recursive->step_queries;
    const std::optional<BoundLimit> limit = query.recursive->limit;
    const auto consume_child = [&](BoundQueryId child_id) {
      for (const BoundQueryCapture& capture : Query(child_id).captures) {
        const auto* leaf = std::get_if<BoundSourceCapture>(&capture);
        if (leaf != nullptr && leaf->value.has_value()) {
          valid = valid && visitor(leaf->identity, leaf->value);
        }
      }
    };
    consume_child(base_id);
    for (const BoundQueryId step_id : step_ids) {
      consume_child(step_id);
    }
    if (limit.has_value()) {
      consume(limit->limit);
      if (limit->offset.has_value()) {
        consume(*limit->offset);
      }
    }
    if (!valid) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                         "query value has invalid capture ownership"));
    }
    return {};
  }
  if (query.window != nullptr) {
    const BoundQueryId input_id = query.window->input_query;
    for (const BoundQueryCapture& capture : Query(input_id).captures) {
      const auto* leaf = std::get_if<BoundSourceCapture>(&capture);
      if (leaf != nullptr && leaf->value.has_value()) {
        valid = valid && visitor(leaf->identity, leaf->value);
      }
    }
    for (const BoundWindowInvocation& inv : query.window->invocations) {
      if (inv.start_offset.has_value()) {
        consume(*inv.start_offset);
      }
      if (inv.end_offset.has_value()) {
        consume(*inv.end_offset);
      }
    }
    if (!valid) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                         "window query has invalid capture ownership"));
    }
    return {};
  }
  const bool needs_values = BoundQueryRequiresResultValues(query, impl_->expressions);
  const auto cores = ActiveCores();
  for (const BoundQueryCore& core : cores) {
    if (const auto* select = std::get_if<BoundSelectCore>(&core); select != nullptr) {
      for (const BoundTableSource& source : select->table_sources) {
        if (const auto subquery_id = source.subquery; subquery_id.has_value()) {
          const BoundQuery& subquery = Query(*subquery_id);
          for (const BoundQueryCapture& capture : subquery.captures) {
            const auto* leaf = std::get_if<BoundSourceCapture>(&capture);
            if (leaf != nullptr && leaf->value.has_value()) {
              valid = valid && visitor(leaf->identity, leaf->value);
            }
          }
        }
        for (const BoundVirtualArgument& arg : source.virtual_arguments()) {
          consume(arg.expression);
        }
        if (const auto on = source.on; on.has_value()) {
          consume(*on);
        }
      }
      if (select->where.has_value()) {
        consume(*select->where);
      }
      if (needs_values) {
        for (const BoundResultColumn& result : select->result_columns) {
          consume(result.expression);
        }
      }
      if (select->aggregate.has_value()) {
        const BoundAggregateProgram& aggregate = *select->aggregate;
        for (const BoundGroupingTerm& group : aggregate.group_by) {
          consume(group.expression);
        }
        if (const auto having = aggregate.having; having.has_value()) {
          consume(*having);
        }
        for (const BoundAggregateInvocationId id : aggregate.invocations) {
          const BoundAggregateInvocation& invocation = impl_->aggregate_invocations[id.value()];
          for (const BoundExpressionId argument : invocation.arguments) {
            consume(argument);
          }
          if (invocation.filter.has_value()) {
            consume(*invocation.filter);
          }
          if (impl_->aggregate_functions[invocation.function.value()].extremum ==
              BoundAggregateExtremumKind::None) {
            for (const BoundOrderingTerm& term : invocation.order_by) {
              consume(term.expression);
            }
          }
        }
      }
    } else if (needs_values) {
      const auto& values = std::get<BoundValuesCore>(core);
      const std::size_t row_count =
          BoundValuesGenerateOnlyFirstRow(query, values.schedule, values.chunks)
              ? 1U
              : values.rows.size();
      for (std::size_t row = 0; row < row_count; ++row) {
        for (const BoundExpressionId value : values.rows[row]) {
          consume(value);
        }
      }
    }
  }
  const auto* single_select =
      cores.size() == 1U ? std::get_if<BoundSelectCore>(&cores.front()) : nullptr;
  const bool elides_order_keys = single_select != nullptr && single_select->aggregate.has_value() &&
                                 single_select->aggregate->group_by.empty();
  if (!elides_order_keys) {
    for (const BoundOrderingTerm& term : query.order_by) {
      consume(term.expression);
    }
  }
  if (query.limit.has_value()) {
    consume(query.limit->limit);
    if (query.limit->offset.has_value()) {
      consume(*query.limit->offset);
    }
  }
  if (!valid) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                       "query value has invalid capture ownership"));
  }
  return {};
}

std::span<const BoundQueryCore> StatementBinder::ActiveCores() const noexcept {
  const BoundQuery& query = ActiveQuery();
  return std::span<const BoundQueryCore>{impl_->query_cores}.subspan(query.core_begin,
                                                                     query.core_count);
}

void StatementBinder::FinishValuesTypeInfoCore() noexcept {
  ValuesTypeInfoRange current;
  for (ValuesTypeInfoRange& clause : values_type_info_scope_.clauses) {
    AppendValuesTypeInfoRange(current, clause);
    clause = {};
  }
  AppendValuesTypeInfoRange(current, values_type_info_scope_.completed_cores);
  values_type_info_scope_.completed_cores = current;
}

BindExpected<void> StatementBinder::RecordValuesTypeInfoSource(std::size_t construction,
                                                               std::size_t chunk, SourceSpan span) {
  if (!record_values_type_info_) {
    return {};
  }
  auto& work = EnsureCold().values_type_info_work;
  if (work.size() == work.max_size()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "VALUES source type work count overflow"));
  }
  const std::size_t index = work.size();
  work.push_back(ValuesTypeInfoWork{.construction = construction, .chunk = chunk});
  AppendValuesTypeInfoRange(ActiveValuesTypeInfoRange(),
                            ValuesTypeInfoRange{.first = index, .last = index});
  return {};
}

ValuesTypeInfoRange StatementBinder::ValuesTypeInfoSince(std::size_t previous_tail) const noexcept {
  const ValuesTypeInfoRange& range =
      values_type_info_scope_.clauses[static_cast<std::size_t>(ValuesTypeInfoClause::Result)];
  if (range.last == previous_tail || !cold_.has_value()) {
    return {};
  }
  assert(previous_tail == kNoValuesTypeInfoWork ||
         previous_tail < cold_->values_type_info_work.size());
  return ValuesTypeInfoRange{
      .first = previous_tail == kNoValuesTypeInfoWork
                   ? range.first
                   : cold_->values_type_info_work[previous_tail].next,
      .last = range.last,
  };
}

BindExpected<void> StatementBinder::ReplayValuesTypeInfo(ValuesTypeInfoRange source,
                                                         SourceSpan span) {
  if (!record_values_type_info_ || source.first == kNoValuesTypeInfoWork) {
    return {};
  }
  if (!cold_.has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "result source type range is invalid"));
  }
  const std::size_t original_size = cold_->values_type_info_work.size();
  std::size_t index = source.first;
  if (source.last >= original_size) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "result source type range is invalid"));
  }
  for (std::size_t visited = 0; visited < original_size; ++visited) {
    if (index >= original_size) {
      break;
    }
    const ValuesTypeInfoWork work = EnsureCold().values_type_info_work[index];
    if (auto recorded = RecordValuesTypeInfoSource(work.construction, work.chunk, span);
        !recorded.has_value()) {
      return recorded;
    }
    if (index == source.last) {
      return {};
    }
    index = work.next;
  }
  return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                     "result source type range does not reach its tail"));
}

BindExpected<void> StatementBinder::RequireValuesSourceTypes(ValuesTypeInfoRange range) {
  std::optional<BindError> last_error;
  std::size_t index = range.first;
  std::size_t visited = 0;
  std::size_t last = kNoValuesTypeInfoWork;
  while (index != kNoValuesTypeInfoWork) {
    if (!cold_.has_value() || index >= cold_->values_type_info_work.size() ||
        visited++ >= cold_->values_type_info_work.size()) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, {}, "VALUES source type work is invalid"));
    }
    const ValuesTypeInfoWork& work = cold_->values_type_info_work[index];
    if (work.construction >= cold_->values_constructions.size()) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, {}, "VALUES source type owner is invalid"));
    }
    const NativeValuesConstruction& construction = cold_->values_constructions[work.construction];
    if (construction.syntax == nullptr || work.chunk >= construction.chunks.size()) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, {}, "VALUES source type chunk is invalid"));
    }
    const BoundValuesChunk& chunk = construction.chunks[work.chunk];
    if (chunk.schedule != BoundValuesEvaluationSchedule::ProducerEager ||
        chunk.row_begin >= construction.syntax->rows.size()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant,
                                         construction.syntax->span,
                                         "VALUES source type row is invalid"));
    }
    for (const ExpressionId syntax : construction.syntax->rows[chunk.row_begin]) {
      if (syntax.value >= syntax_normalization_.size()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant,
                                           construction.syntax->span,
                                           "VALUES source type syntax is invalid"));
      }
      const auto cached = syntax_normalization_[syntax.value].construction_binding;
      if (!cached.has_value() || cached->value() >= impl_->expressions.size()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant,
                                           construction.syntax->span,
                                           "VALUES source type binding is invalid"));
      }
      const BoundExpression& expression = impl_->expressions[cached->value()];
      if (expression.properties.collation.has_value()) {
        auto required =
            RequireRegisteredCollation(*expression.properties.collation, expression.span);
        if (!required.has_value()) {
          if (CurrentErrorCode() != BindErrorCode::NoSuchCollation) {
            return required;
          }
          last_error = TakeFailure();
        }
      }
    }
    last = index;
    index = work.next;
  }
  if (last != range.last) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                       "VALUES source type range does not reach its tail"));
  }
  return last_error.has_value()
             ? BindExpected<void>{std::unexpected(RecordFailure(std::move(*last_error)))}
             : BindExpected<void>{};
}

BindExpected<void> StatementBinder::BindQueryWithWithClause(const SelectStatement& select,
                                                            PreparedQuerySources& prepared) {
  if (!select.with_clause.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, select.span,
                                       "expected WITH clause on query"));
  }
  const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
  if (prepared.with_cte_scope.has_value() && prepared.with_cte_parent == active_cte_scope_) {
    active_cte_scope_ = std::exchange(prepared.with_cte_scope, std::nullopt);
  } else if (auto pushed = PushCteScope(*select.with_clause); !pushed.has_value()) {
    return std::unexpected(pushed.error());
  }
  return select.limit.has_value() && !validating_expression_values_
             ? BindQuery<true>(select, prepared)
             : BindQuery<false>(select, prepared);
}

BindExpected<void> StatementBinder::BindQueryWithSourceTypeInfo(
    const SelectStatement& select, bool name_root, std::optional<SelectQueryId> syntax_query) {
  PreparedQuerySources& prepared = syntax_query.has_value()
                                       ? query_source_preparations_[syntax_query->value]
                                       : root_source_preparation_;
  if (!prepared.expanded) {
    const auto* simple_core =
        (!select.with_clause.has_value() && select.compounds.empty() &&
         !active_cte_scope_.has_value() && !active_recursive_table_.has_value() &&
         tree_.select_queries().empty() && !has_subquery_expressions_)
            ? std::get_if<SelectCore>(&select.first)
            : nullptr;
    if (simple_core != nullptr) [[likely]] {
      std::optional<BindError> pending_error;
      if (auto ok = PrepareSelectCoreSources(*simple_core, prepared.first, pending_error);
          !ok.has_value()) {
        return ok;
      }
      if (pending_error.has_value()) {
        return std::unexpected(RecordFailure(std::move(*pending_error)));
      }
      prepared.expanded = true;
    } else if (auto expanded =
                   PrepareSources(SourceQueryPreparation{.syntax = &select, .prepared = &prepared});
               !expanded.has_value()) {
      return expanded;
    }
  }
  const auto bind_query = select.with_clause.has_value()
                              ? &StatementBinder::BindQueryWithWithClause
                              : (select.limit.has_value() && !validating_expression_values_
                                     ? &StatementBinder::BindQuery<true>
                                     : &StatementBinder::BindQuery<false>);
  if (!HasValuesConstructions()) {
    return (this->*bind_query)(select, prepared);
  }
  ValuesTypeInfoScope saved = std::exchange(values_type_info_scope_, {});
  struct RestoreValuesTypeInfo {
    StatementBinder& binder;
    ValuesTypeInfoScope& saved;
    std::size_t work_begin;
    bool retain_work = false;
    ~RestoreValuesTypeInfo() {
      binder.values_type_info_scope_ = saved;
      if (!retain_work && binder.cold_.has_value()) {
        while (binder.cold_->values_type_info_work.size() > work_begin) {
          binder.cold_->values_type_info_work.pop_back();
        }
      }
    }
  };
  RestoreValuesTypeInfo restore{
      .binder = *this,
      .saved = saved,
      .work_begin = ValuesTypeInfoWorkSize(),
  };
  if (auto bound = (this->*bind_query)(select, prepared); !bound.has_value()) {
    return bound;
  }
  FinishValuesTypeInfoCore();
  const ValuesTypeInfoRange completed = values_type_info_scope_.completed_cores;
  if (name_root) {
    return RequireValuesSourceTypes(completed);
  }
  AppendValuesTypeInfoRange(saved.clauses[static_cast<std::size_t>(saved.clause)], completed);
  restore.retain_work = true;
  return {};
}

template <bool bind_limit_names>
BindExpected<void> StatementBinder::BindQuery(const SelectStatement& select,
                                              PreparedQuerySources& prepared) {
  if constexpr (!bind_limit_names) {
    if (!HasOrdinaryNameError()) {
      if (auto widths = ValidateSyntacticCompoundWidths(select); !widths.has_value()) {
        return widths;
      }
    }
  }
  const std::size_t begin = impl_->query_cores.size();
  const std::size_t count = select.compounds.size() + 1U;
  ActiveQuery().core_begin = begin;
  ActiveQuery().core_count = count;
  ActiveQuery().compound_operators.reserve(select.compounds.size());
  active_query_has_set_compound_ = std::ranges::any_of(
      select.compounds,
      [](const CompoundTerm& term) { return term.operation != CompoundOperator::UnionAll; });
  impl_->query_cores.resize(begin + count);
  core_metadata_.resize(begin + count);
  active_core_ = begin;

  [[maybe_unused]] std::conditional_t<bind_limit_names, ValuesTypeInfoRange, const std::monostate>
      limit_type_info{};
  if constexpr (bind_limit_names) {
    if (impl_->expressions.capacity() == 0U && !tree_.expressions().empty()) {
      const std::size_t cap = tree_.expressions().size() + 2U;
      impl_->expressions.reserve(cap);
      impl_->expression_origins.reserve(cap);
    }
    if (auto limit = BindLimitNames(select.limit); !limit.has_value()) {
      return limit;
    }
    limit_type_info = std::exchange(ActiveValuesTypeInfoRange(), {});
    if (auto widths = ValidateSyntacticCompoundWidths(select); !widths.has_value()) {
      return widths;
    }
  }
  if (HasOrdinaryNameError()) {
    return BindQueryAfterNameError(select, prepared);
  }

  if (select.compounds.empty() && std::holds_alternative<SelectCore>(select.first)) {
    const auto& core = std::get<SelectCore>(select.first);
    if (auto body = BindSelectCoreBody(core, prepared.first); !body.has_value()) {
      return body;
    }
    if (auto order = BindQueryOrdering(select, false); !order.has_value()) {
      return order;
    }
    if (auto group = BindGroupBy(core); !group.has_value()) {
      return group;
    }
    if (core.quantifier == SelectQuantifier::Distinct &&
        ActiveQuery().destination != BoundQueryDestination::Exists) {
      if (auto distinct = RequireResultCollations(core.span, impl_->result_columns);
          !distinct.has_value()) {
        return distinct;
      }
    }
    if (auto finished = FinishSelectQueryCore(core.quantifier); !finished.has_value()) {
      return finished;
    }
  } else {
    if (auto first = BindQueryCore(select.first, prepared.first); !first.has_value()) {
      return first;
    }
    for (std::size_t index = 0; index < select.compounds.size(); ++index) {
      const CompoundTerm& term = select.compounds[index];
      ActiveQuery().compound_operators.push_back(term.operation);
      active_core_ = begin + index + 1U;
      if (auto core = BindQueryCore(term.core, prepared.compounds[index]); !core.has_value()) {
        return core;
      }
    }
    if (!select.compounds.empty()) {
      if (auto widths = ValidateCompoundWidths(select); !widths.has_value()) {
        return widths;
      }
      if (auto collations = BindCompoundCollations(select.span); !collations.has_value()) {
        return collations;
      }
      if (auto order = BindQueryOrdering(select, true); !order.has_value()) {
        return order;
      }
      if (auto distinct = RequireCompoundDistinctCollations(select); !distinct.has_value()) {
        return distinct;
      }
    }
  }
  if constexpr (bind_limit_names) {
    values_type_info_scope_.clause = ValuesTypeInfoClause::Limit;
    AppendValuesTypeInfoRange(ActiveValuesTypeInfoRange(), limit_type_info);
    if (auto values = ValidateLimitValues(select.limit); !values.has_value()) {
      return values;
    }
  } else {
    if (auto limit = BindLimit(select.limit); !limit.has_value()) {
      return limit;
    }
  }
  if (ActiveQuery().destination == BoundQueryDestination::Scalar ||
      ActiveQuery().destination == BoundQueryDestination::Exists) {
    if (auto demand = BindSingleRowDemand(select.span); !demand.has_value()) {
      return demand;
    }
  }
  if (auto collations = RequireSetCompoundCollations(select.span); !collations.has_value()) {
    return collations;
  }
  if (auto validated = ValidateRequiredResultDefinitions(); !validated.has_value()) {
    return validated;
  }
  PublishResultColumns();
  return FinalizeQueryCaptures();
}

BindExpected<void> StatementBinder::BindQueryAfterNameError(const SelectStatement& select,
                                                            PreparedQuerySources& prepared) {
  assert(HasOrdinaryNameError());
  active_core_ = ActiveQuery().core_begin + ActiveQuery().core_count - 1U;
  auto bound = select.compounds.empty()
                   ? BindQueryCore(select.first, prepared.first)
                   : BindQueryCore(select.compounds.back().core, prepared.compounds.back());
  if (!bound.has_value()) {
    return bound;
  }
  return std::unexpected(BinderError(BindErrorCode::InternalInvariant, select.span,
                                     "query completed names after an inherited error"));
}

BindExpected<void> StatementBinder::BindSingleRowDemand(SourceSpan span) {
  auto& bound_limit = ActiveQuery().limit;
  if (!bound_limit.has_value()) {
    auto one = AppendExpression(span, BoundLiteralExpression{.value = SqlValue::Integer(1)}, {},
                                ExpressionFlagSource::ExplicitProperties);
    if (!one.has_value()) {
      return std::unexpected(one.error());
    }
    bound_limit = BoundLimit{.limit = *one};
    return {};
  }
  const BoundExpressionId limit = bound_limit->limit;
  const auto* literal =
      std::get_if<BoundLiteralExpression>(&impl_->expressions[limit.value()].payload);
  if (literal != nullptr && literal->value.type() == SqlValueType::Integer &&
      (literal->value.integer_value() == 0 || literal->value.integer_value() == 1)) {
    return {};
  }
  if (const auto* token =
          std::get_if<BoundLiteralTokenExpression>(&impl_->expressions[limit.value()].payload);
      token != nullptr && token->kind == LiteralKind::Integer) {
    const auto value = NonnegativeIntegerLiteralValue(token->token.bytes());
    if (value == 0 || value == 1) {
      return {};
    }
  }
  auto zero = AppendExpression(span, BoundLiteralExpression{.value = SqlValue::Integer(0)}, {},
                               ExpressionFlagSource::ExplicitProperties);
  auto binary = InternCollation("BINARY", span);
  if (!zero.has_value()) {
    return std::unexpected(zero.error());
  }
  if (!binary.has_value()) {
    return std::unexpected(binary.error());
  }
  auto nonzero = AppendExpression(span,
                                  BoundComparisonExpression{
                                      .comparison = SqlComparison::NotEqual,
                                      .affinity = TypeAffinity::Numeric,
                                      .collation = *binary,
                                      .left = limit,
                                      .right = *zero,
                                  },
                                  ExpressionProperties{
                                      .has_subquery_flag = Properties(limit).has_subquery_flag,
                                      .has_function_flag = Properties(limit).has_function_flag,
                                      .collation = std::nullopt,
                                  },
                                  ExpressionFlagSource::ExplicitProperties);
  if (!nonzero.has_value()) {
    return std::unexpected(nonzero.error());
  }
  bound_limit->limit = *nonzero;
  return {};
}

BindingArenaCheckpoint StatementBinder::SaveBindingArena() const noexcept {
  return BindingArenaCheckpoint{
      .expressions = impl_->expressions.size(),
      .pending_aggregates = pending_aggregates_.size(),
      .deferred_aggregates = cold_.has_value() ? cold_->deferred_aggregate_replays.size() : 0U,
      .collations = impl_->collations.size(),
      .functions = impl_->functions.size(),
      .aggregate_functions = impl_->aggregate_functions.size(),
      .queries = impl_->nested_queries.size(),
      .cores = impl_->query_cores.size(),
      .source_columns = impl_->source_columns.size(),
      .aggregate_invocations = impl_->aggregate_invocations.size(),
      .registered_collations = impl_->registered_collations.size(),
      .core_registered_collations = impl_->core_registered_collations,
      .next_source = *next_source_id_,
      .captures = ActiveQuery().captures.size(),
      .active_windows = cold_.has_value() ? cold_->active_windows.size() : 0U,
  };
}

void StatementBinder::RestoreBindingArena(const BindingArenaCheckpoint& checkpoint,
                                          bool preserve_capture_dependencies,
                                          bool preserve_deferred_aggregates) {
  impl_->expressions.resize(checkpoint.expressions);
  impl_->expression_origins.resize(checkpoint.expressions);
  while (pending_aggregates_.size() > checkpoint.pending_aggregates) {
    pending_aggregates_.pop_back();
  }
  if (cold_.has_value()) {
    if (cold_->active_windows.size() > checkpoint.active_windows) {
      cold_->active_windows.resize(checkpoint.active_windows);
    }
    if (!preserve_deferred_aggregates &&
        cold_->deferred_aggregate_replays.size() > checkpoint.deferred_aggregates) {
      cold_->deferred_aggregate_replays.resize(checkpoint.deferred_aggregates);
    }
  }
  impl_->collations.resize(checkpoint.collations);
  if (binary_collation_id_.has_value() && binary_collation_id_->value() >= checkpoint.collations) {
    binary_collation_id_.reset();
  }
  impl_->functions.resize(checkpoint.functions);
  while (impl_->aggregate_functions.size() > checkpoint.aggregate_functions) {
    impl_->aggregate_functions.pop_back();
  }
  while (impl_->nested_queries.size() > checkpoint.queries) {
    impl_->nested_queries.pop_back();
  }
  impl_->query_cores.resize(checkpoint.cores);
  core_metadata_.resize(checkpoint.cores);
  impl_->source_columns.resize(checkpoint.source_columns);
  auto& meta = impl_->non_catalog_column_meta;
  while (!meta.empty() && meta.back().column.value() >= checkpoint.source_columns) {
    meta.pop_back();
  }
  while (impl_->aggregate_invocations.size() > checkpoint.aggregate_invocations) {
    impl_->aggregate_invocations.pop_back();
  }
  impl_->registered_collations.resize(checkpoint.registered_collations);
  impl_->core_registered_collations = checkpoint.core_registered_collations;
  *next_source_id_ = checkpoint.next_source;
  if (!preserve_capture_dependencies) {
    ActiveQuery().captures.resize(checkpoint.captures);
  } else {
    std::erase_if(ActiveQuery().captures, [&](const BoundQueryCapture& capture) {
      const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
      return aggregate != nullptr && (aggregate->query.value() > checkpoint.queries ||
                                      aggregate->expression.value() >= checkpoint.expressions);
    });
  }
  for (auto& binding : query_bindings_) {
    if (binding.has_value() && binding->value() > checkpoint.queries) {
      binding.reset();
    }
  }
}

BindExpected<void> StatementBinder::BindQueryOrdering(const SelectStatement& select,
                                                      bool compound) {
  values_type_info_scope_.clause = ValuesTypeInfoClause::Order;
  const bool source_free_singleton =
      !compound && source_scope_.table_sources.empty() && !active_core_is_aggregate_;
  if (ActiveQuery().destination != BoundQueryDestination::Exists && source_free_singleton) {
    auto& discarded = EnsureCold().discarded_order_bindings;
    discarded.push_back(DiscardedOrderBinding{
        .query = active_query_,
        .rolls_back = false,
    });
    auto bound = BindOrderBy(select);
    discarded.pop_back();
    return bound;
  }
  if (ActiveQuery().destination != BoundQueryDestination::Exists) {
    return compound ? BindCompoundOrderBy(select) : BindOrderBy(select);
  }
  auto& cold = EnsureCold();
  const bool owns_deferred_replay =
      std::ranges::none_of(cold.discarded_order_bindings, &DiscardedOrderBinding::rolls_back);
  const std::size_t replay_begin = cold.deferred_aggregate_replays.size();
  const BindingArenaCheckpoint checkpoint = SaveBindingArena();
  cold.discarded_order_bindings.push_back(DiscardedOrderBinding{
      .query = active_query_,
      .query_prefix = checkpoint.queries,
      .rolls_back = true,
  });
  const AggregateOccurrencePhase phase = active_aggregate_phase_;
  const std::size_t windows_before = cold.active_windows.size();
  auto bound = compound ? BindCompoundOrderBy(select) : BindOrderBy(select);
  if (bound.has_value() && cold.active_windows.size() > windows_before) {
    active_aggregate_phase_ = phase;
    cold.discarded_order_bindings.pop_back();
    cold.deferred_aggregate_replays.resize(replay_begin);
    return {};
  }
  ActiveQuery().order_by.clear();
  RestoreBindingArena(checkpoint, true, true);
  active_aggregate_phase_ = phase;
  cold.discarded_order_bindings.pop_back();
  if (!bound.has_value()) {
    cold.deferred_aggregate_replays.resize(replay_begin);
    return bound;
  }
  if (!owns_deferred_replay) {
    return {};
  }
  BindExpected<void> replayed = [&]() -> BindExpected<void> {
    const RestoreMode restore_type_info{
        .mode = record_values_type_info_,
        .previous = std::exchange(record_values_type_info_, false),
    };
    for (std::size_t index = replay_begin; index < cold.deferred_aggregate_replays.size();
         ++index) {
      const DeferredAggregateReplay replay = cold.deferred_aggregate_replays[index];
      if (replay.consumer_query != active_query_) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                           "discarded aggregate consumer is invalid"));
      }
      const SourceSpan replay_span = tree_.expression(replay.syntax).span;
      const std::size_t pending_begin = pending_aggregates_.size();
      const RestoreMode restore_binding_only{
          .mode = binding_only_,
          .previous = std::exchange(binding_only_, ordinary_names_ != nullptr),
      };
      auto expression = BindExpressionTemplateCopy(replay.syntax, replay.definition_scope,
                                                   replay.scope, replay_span, false);
      if (!expression.has_value()) {
        return std::unexpected(expression.error());
      }
      const bool registered = std::ranges::any_of(
          std::span{pending_aggregates_}.subspan(pending_begin),
          [&](const PendingAggregateInvocation& pending) {
            return !pending.finalized && pending.owner_query == replay.owner_query &&
                   pending.owner_core == replay.owner_core && pending.phase == replay.owner_phase;
          });
      if (!registered) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, replay_span,
                                           "discarded aggregate replay was not registered"));
      }
    }
    return {};
  }();
  cold.deferred_aggregate_replays.resize(replay_begin);
  return replayed;
}

NameScopeView StatementBinder::CurrentNameScope(BindScope scope) const noexcept {
  if (definition_name_scope_ != nullptr) {
    NameScopeView view = *definition_name_scope_;
    const bool template_result_aliases = view.scope.result_aliases;
    const bool template_outer_names = view.scope.outer_names;
    view.scope = scope;
    view.scope.result_aliases = scope.result_aliases && template_result_aliases;
    view.scope.outer_names = scope.outer_names && template_outer_names;
    return view;
  }
  return NameScopeView{
      .query = active_query_,
      .sources = source_scope_.states,
      .table_sources = source_scope_.table_sources,
      .result_columns = impl_->result_columns,
      .result_definitions = impl_->result_definitions,
      .outer = outer_scope_,
      .scope = scope,
      .aggregate_core = active_core_,
      .aggregate_phase = active_aggregate_phase_,
      .aggregate_permission = scope.aggregates,
      .aggregate_was_established = active_core_is_aggregate_,
      .simple_unique_qualifiers = source_scope_.IsSimpleUniqueQualifiers(),
  };
}

NameScopeView StatementBinder::QueryCoreNameScope(std::size_t core_index, BindScope scope,
                                                  AggregateOccurrencePhase phase) noexcept {
  CoreBindingMetadata& metadata = core_metadata_[core_index];
  const BoundQueryCore& core = impl_->query_cores[core_index];
  const auto* select = std::get_if<BoundSelectCore>(&core);
  return NameScopeView{
      .query = active_query_,
      .sources = metadata.source_states,
      .table_sources = select != nullptr ? std::span<const BoundTableSource>{select->table_sources}
                                         : std::span<const BoundTableSource>{},
      .result_columns = BoundCoreResultColumns(core),
      .result_definitions = metadata.result_definitions,
      .outer = outer_scope_,
      .scope = scope,
      .aggregate_core = core_index,
      .aggregate_phase = phase,
      .aggregate_permission = scope.aggregates,
      .aggregate_was_established = select != nullptr && select->aggregate.has_value(),
      .simple_unique_qualifiers = metadata.simple_unique_qualifiers,
  };
}

const NameScopeView* StatementBinder::VisibleOuterNames(const NameScopeView& scope) noexcept {
  return scope.scope.outer_names ? scope.outer : nullptr;
}

QueryBindingScope StatementBinder::SaveQueryScope(BindScope scope) {
  // Moving scratch preserves the element storage borrowed by the name view.
  return QueryBindingScope{
      .query = active_query_,
      .core = active_core_,
      .names = CurrentNameScope(scope),
      .source_scope = std::move(source_scope_),
      .result_columns = std::move(impl_->result_columns),
      .result_definitions = std::move(impl_->result_definitions),
      .where = std::exchange(impl_->where, std::nullopt),
      .aggregate_phase = active_aggregate_phase_,
      .is_aggregate = active_core_is_aggregate_,
      .group_by = std::move(active_group_by_),
      .having = std::exchange(active_having_, std::nullopt),
      .named_windows = cold_.has_value() ? std::move(cold_->active_named_windows)
                                         : std::vector<ResolvedNamedWindow>{},
      .windows = cold_.has_value() ? std::move(cold_->active_windows)
                                   : std::vector<PendingWindowInvocation>{},
      .has_set_compound = std::exchange(active_query_has_set_compound_, false),
      .discarded_order_saw_aggregate = std::exchange(discarded_order_saw_aggregate_, false),
      .outer = outer_scope_,
      .binding_only = binding_only_,
      .has_subquery_flag = active_syntax_query_flag_,
      .has_function_flag = active_syntax_function_flag_,
      .on_origin = active_on_origin_,
  };
}

void StatementBinder::RestoreQueryScope(QueryBindingScope scope) {
  active_query_ = scope.query;
  active_core_ = scope.core;
  source_scope_ = std::move(scope.source_scope);
  impl_->result_columns = std::move(scope.result_columns);
  impl_->result_definitions = std::move(scope.result_definitions);
  impl_->where = scope.where;
  active_aggregate_phase_ = scope.aggregate_phase;
  active_core_is_aggregate_ = scope.is_aggregate;
  active_group_by_ = std::move(scope.group_by);
  active_having_ = scope.having;
  if (!scope.named_windows.empty() || !scope.windows.empty() || cold_.has_value()) {
    auto& cold = EnsureCold();
    cold.active_named_windows = std::move(scope.named_windows);
    cold.active_windows = std::move(scope.windows);
  }
  active_query_has_set_compound_ = scope.has_set_compound;
  discarded_order_saw_aggregate_ = scope.discarded_order_saw_aggregate;
  outer_scope_ = scope.outer;
  binding_only_ = scope.binding_only;
  active_syntax_query_flag_ = scope.has_subquery_flag;
  active_syntax_function_flag_ = scope.has_function_flag;
  active_on_origin_ = scope.on_origin;
}

BindExpected<BoundExpressionId> StatementBinder::BindMutationRhs(ExpressionId id, BindScope scope) {
  const RestoreMode restore{
      .mode = binding_only_,
      .previous = std::exchange(binding_only_, binding_only_ || !scope.requires_value),
  };
  return BindExpression(id, scope);
}

BindExpected<void> StatementBinder::BindSubqueryBody(SelectQueryId syntax_query, BoundQueryId id,
                                                     bool mutation_query, bool binding_only,
                                                     BindScope scope) {
  QueryBindingScope saved = SaveQueryScope(scope);
  struct RestoreSubqueryScope {
    StatementBinder& binder;
    QueryBindingScope& saved;
    const NameScopeView* definition_scope;
    std::optional<std::size_t> recursive_table;
    ~RestoreSubqueryScope() {
      binder.active_recursive_table_ = recursive_table;
      binder.definition_name_scope_ = definition_scope;
      binder.RestoreQueryScope(std::move(saved));
    }
  };
  const RestoreSubqueryScope restore{
      .binder = *this,
      .saved = saved,
      .definition_scope = std::exchange(definition_name_scope_, nullptr),
      .recursive_table = std::exchange(active_recursive_table_, std::nullopt),
  };
  outer_scope_ = &saved.names;
  active_query_ = id;
  binding_only_ = binding_only;
  active_syntax_query_flag_ = false;
  active_syntax_function_flag_ = false;
  active_on_origin_.reset();
  return BindQueryWithSourceTypeInfo(tree_.select_query(syntax_query), mutation_query,
                                     syntax_query);
}

BindExpected<BoundExpressionId> StatementBinder::FinishBindSubquery(BoundQueryId query_id,
                                                                    const SourceSpan& span,
                                                                    BindScope scope,
                                                                    bool mutation_query,
                                                                    bool binding_only) {
  const BoundQuery& query = Query(query_id);
  if ((query.destination == BoundQueryDestination::Scalar ||
       query.destination == BoundQueryDestination::Membership) &&
      query.output_columns.size() != 1U && scope.requires_scalar_width && !binding_only) {
    return std::unexpected(ValueBinderError(BindErrorCode::ColumnCountMismatch, span,
                                            "sub-select returns " +
                                                std::to_string(query.output_columns.size()) +
                                                " columns - expected 1"));
  }
  const BoundAggregateContextCapture* aggregate =
      FindAggregateContextCapture(query.captures, active_query_);
  if (aggregate != nullptr && (scope.aggregates == AggregatePermission::Prohibited ||
                               scope.aggregates == AggregatePermission::OuterOnly)) {
    const auto* call = std::get_if<BoundAggregateCallExpression>(
        &impl_->expressions[aggregate->expression.value()].payload);
    const BoundAggregateInvocation* invocation =
        call == nullptr ? nullptr : AggregateInvocationForExpression(aggregate->expression, *call);
    if (invocation == nullptr ||
        invocation->function.value() >= impl_->aggregate_functions.size()) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, span, "aggregate context has no function"));
    }
    return std::unexpected(
        BinderError(BindErrorCode::AggregateMisuse, span,
                    "misuse of aggregate function " +
                        impl_->aggregate_functions[invocation->function.value()].name + "()"));
  }
  if (mutation_query && !query.captures.empty()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, span,
                                       "mutation-target correlated subqueries are not supported"));
  }
  const bool contains_owner_aggregate = aggregate != nullptr;
  const bool references_aggregate =
      std::ranges::any_of(query.captures, [](const BoundQueryCapture& capture) {
        return std::holds_alternative<BoundAggregateContextCapture>(capture);
      });
  TypeAffinity result_affinity = TypeAffinity::None;
  std::optional<BoundCollationId> result_collation;
  bool result_explicit_collation = false;
  if (query.destination == BoundQueryDestination::Scalar && !query.output_columns.empty()) {
    result_affinity = Properties(ScalarResultExpression(query_id)).affinity;
  } else if (query.destination == BoundQueryDestination::Membership &&
             !query.output_columns.empty()) {
    const BoundQueryCore& last = impl_->query_cores[query.core_begin + query.core_count - 1U];
    if (std::holds_alternative<BoundSelectCore>(last)) {
      const auto& select = std::get<BoundSelectCore>(last);
      const BoundResultColumn& column = select.result_columns.front();
      const ExpressionProperties column_properties = Properties(column.expression);
      result_affinity = column.affinity;
      result_collation = column_properties.collation;
      result_explicit_collation = column_properties.explicit_collation;
    } else {
      const auto& values = std::get<BoundValuesCore>(last);
      const BoundValuesEvaluationSchedule final_schedule =
          values.chunks.empty() ? values.schedule : values.chunks.back().schedule;
      const std::size_t chunk_row_begin =
          values.chunks.empty() ? 0U : values.chunks.back().row_begin;
      if (final_schedule == BoundValuesEvaluationSchedule::ProducerEager) {
        const ExpressionProperties row_properties =
            Properties(values.rows[chunk_row_begin].front());
        result_affinity = TypeAffinity::None;
        result_collation = row_properties.collation;
        result_explicit_collation = row_properties.explicit_collation;
      } else {
        const ExpressionProperties row_properties = Properties(values.rows.back().front());
        result_affinity = row_properties.affinity;
        result_collation = row_properties.collation;
        result_explicit_collation = row_properties.explicit_collation;
      }
    }
  }
  auto expression =
      AppendExpression(span, BoundSubqueryExpression{.query = query_id},
                       ExpressionProperties{.affinity = result_affinity,
                                            .collation = result_collation,
                                            .explicit_collation = result_explicit_collation,
                                            .contains_aggregate = contains_owner_aggregate,
                                            .references_aggregate = references_aggregate},
                       ExpressionFlagSource::Syntax);
  if (!expression.has_value()) {
    return std::unexpected(expression.error());
  }
  if (auto captured = RecordQueryCaptures(*expression); !captured.has_value()) {
    return std::unexpected(captured.error());
  }
  return *expression;
}

BindExpected<BoundExpressionId> StatementBinder::BindSubquery(const SubqueryExpression& syntax,
                                                              const SourceSpan& span,
                                                              BindScope scope) {
  const bool mutation_query = !std::holds_alternative<SelectStatement>(tree_.statement()) &&
                              active_query_ == BoundQueryId{0};
  const bool binding_only = binding_only_ || !scope.requires_value;
  if (syntax.query.value >= tree_.select_queries().size() ||
      query_binding_base_ > query_bindings_.size() ||
      syntax.query.value >= query_bindings_.size() - query_binding_base_) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "query binding cache index is invalid"));
  }
  const std::size_t binding_index = query_binding_base_ + syntax.query.value;
  if (!query_bindings_[binding_index].has_value()) {
    if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max() - 1U) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, span, "bound query identity overflow"));
    }
    const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
    const BoundQueryDestination destination =
        syntax.kind == SubqueryKind::Scalar       ? BoundQueryDestination::Scalar
        : syntax.kind == SubqueryKind::Membership ? BoundQueryDestination::Membership
                                                  : BoundQueryDestination::Exists;
    impl_->nested_queries.push_back(BoundQuery{
        .id = id,
        .parent = active_query_,
        .destination = destination,
    });
    auto bound = BindSubqueryBody(syntax.query, id, mutation_query, binding_only, scope);
    if (!bound.has_value()) {
      return std::unexpected(bound.error());
    }
    query_bindings_[binding_index] = id;
  }
  return FinishBindSubquery(query_bindings_[binding_index].value_or(BoundQueryId{0}), span, scope,
                            mutation_query, binding_only);
}

BoundExpressionId StatementBinder::ScalarResultExpression(BoundQueryId id) const {
  const BoundQuery& query = Query(id);
  const BoundQueryCore& last = impl_->query_cores[query.core_begin + query.core_count - 1U];
  if (std::holds_alternative<BoundValuesCore>(last)) {
    return std::get<BoundValuesCore>(last).rows.back().front();
  }
  return std::get<BoundSelectCore>(last).result_columns.front().expression;
}

std::optional<std::string_view> StatementBinder::ExpressionDeclaredType(
    BoundExpressionId id) const {
  while (true) {
    const BoundExpression& expression = impl_->expressions[id.value()];
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&expression.payload);
        alias != nullptr) {
      id = alias->target;
      continue;
    }
    if (const auto* subquery = std::get_if<BoundSubqueryExpression>(&expression.payload);
        subquery != nullptr &&
        Query(subquery->query).destination == BoundQueryDestination::Scalar) {
      id = ScalarResultExpression(subquery->query);
      continue;
    }
    if (const auto* column = std::get_if<BoundColumnExpression>(&expression.payload);
        column != nullptr) {
      return ResolveSourceColumnMetadata(column->column).declared_type;
    }
    if (const auto* aff = std::get_if<BoundAffinityExpression>(&expression.payload);
        aff != nullptr) {
      if (catalog_ != nullptr && aff->catalog_table.value < catalog_->tables().size()) {
        const CatalogTable& table = catalog_->table(aff->catalog_table);
        if (aff->catalog_column.value < table.columns.size()) {
          const auto& dt = table.columns[aff->catalog_column.value].declared_type;
          return dt.has_value() ? std::optional<std::string_view>{*dt} : std::nullopt;
        }
      }
      return std::nullopt;
    }
    if (const auto* rowid = std::get_if<BoundRowIdExpression>(&expression.payload);
        rowid != nullptr) {
      for (std::size_t col_idx = 0U; col_idx < impl_->source_columns.size(); ++col_idx) {
        const BoundSourceColumn& column = impl_->source_columns[col_idx];
        if (column.source == rowid->source && column.rowid_alias) {
          const OptionalStringView dt =
              ResolveSourceColumnMetadata(BoundSourceColumnId{static_cast<std::uint32_t>(col_idx)})
                  .declared_type;
          if (dt.has_value()) {
            return dt;
          }
        }
      }
      return std::string_view{"INTEGER"};
    }
    return std::nullopt;
  }
}

void StatementBinder::BeginQueryCore() {
  if (HasValuesConstructions()) {
    FinishValuesTypeInfoCore();
  }
  values_type_info_scope_.clause = ValuesTypeInfoClause::Result;
  source_scope_.table_sources.clear();
  if (source_scope_.table_sources.capacity() == 0U && impl_->recycled_table_sources_count != 0U) {
    source_scope_.table_sources = impl_->TakeRecycledTableSources();
  }
  impl_->result_columns.clear();
  if (impl_->result_columns.capacity() == 0U && impl_->recycled_result_columns_count != 0U) {
    impl_->result_columns = impl_->TakeRecycledResultColumns();
  }
  impl_->result_definitions.clear();
  if (impl_->result_definitions.capacity() == 0U &&
      impl_->recycled_result_definitions_count != 0U) {
    impl_->result_definitions = impl_->TakeRecycledResultDefinitions();
  }
  impl_->where.reset();
  source_scope_.states.clear();
  source_scope_.ResetFlags();
  if (source_scope_.states.capacity() == 0U && impl_->recycled_source_states_count != 0U) {
    source_scope_.states = impl_->TakeRecycledSourceStates();
  }
  source_scope_.column_begin = impl_->source_columns.size();
  source_scope_.column_count = 0;
  source_scope_.condition_height = 0;
  active_aggregate_phase_ = AggregateOccurrencePhase::Result;
  active_core_is_aggregate_ = false;
  active_group_by_.clear();
  active_having_.reset();
  if (cold_.has_value()) {
    cold_->active_named_windows.clear();
    cold_->active_windows.clear();
  }
  discarded_order_saw_aggregate_ = false;
}

void StatementBinder::RetainRegisteredCollations() {
  if (!impl_->core_registered_collations.empty() || !impl_->registered_collations.empty()) {
    return;
  }
  const auto colls = environment_.collations();
  if (colls.size() == 3U && colls[0] == &BinaryCollation() && colls[1] == &NoCaseCollation() &&
      colls[2] == &RTrimCollation()) {
    static const std::array<std::string, 3> kCoreRegisteredCollations{
        std::string{"BINARY"}, std::string{"NOCASE"}, std::string{"RTRIM"}};
    impl_->core_registered_collations = kCoreRegisteredCollations;
    return;
  }
  impl_->registered_collations.reserve(colls.size());
  for (const Collation* collation : colls) {
    impl_->registered_collations.emplace_back(collation->name());
  }
}

void StatementBinder::RegisterActiveSourceCollations() {
  if (source_scope_.table_sources.size() < 2U &&
      !std::ranges::any_of(source_scope_.table_sources, [this](const BoundTableSource& source) {
        return source.table.has_value() && !catalog_->table_indexes(*source.table).empty();
      })) {
    return;
  }
  RetainRegisteredCollations();
}

BindExpected<void> StatementBinder::FinishSelectQueryCore(SelectQuantifier quantifier) {
  const std::optional<BoundExpressionId> pre_having_where = impl_->where;
  if (pending_aggregates_.empty() && active_group_by_.empty() && !active_having_.has_value() &&
      !HasActiveWindows()) [[likely]] {
    core_metadata_[active_core_] = CoreBindingMetadata{
        .source_states = std::move(source_scope_.states),
        .source_column_begin = source_scope_.column_begin,
        .source_column_count = source_scope_.column_count,
        .result_definitions = std::move(impl_->result_definitions),
        .simple_unique_qualifiers = source_scope_.IsSimpleUniqueQualifiers(),
    };
    impl_->query_cores[active_core_] = BoundSelectCore{
        .quantifier = ActiveQuery().destination == BoundQueryDestination::Exists
                          ? SelectQuantifier::Default
                          : quantifier,
        .table_sources = std::move(source_scope_.table_sources),
        .source_column_begin = source_scope_.column_begin,
        .source_column_count = source_scope_.column_count,
        .result_columns = std::move(impl_->result_columns),
        .where = impl_->where,
        .pre_having_where = pre_having_where,
        .aggregate = std::nullopt,
    };
    impl_->where.reset();
    return {};
  }
  BindExpected<void> transferred = TransferHavingToWhere();
  if (!transferred.has_value()) {
    return transferred;
  }
  auto aggregate = FinalizeAggregateProgram();
  if (!aggregate.has_value()) {
    return std::unexpected(aggregate.error());
  }
  if (HasActiveWindows()) {
    const bool order_has_aggregate =
        ActiveQuery().core_count == 1U &&
        std::ranges::any_of(ActiveQuery().order_by, [this](const BoundOrderingTerm& term) {
          return Properties(term.expression).contains_aggregate;
        });
    if (!active_core_is_aggregate_ &&
        (aggregate->has_value() || order_has_aggregate || discarded_order_saw_aggregate_)) {
      return std::unexpected(
          BinderError(BindErrorCode::AggregateMisuse, {}, "misuse of aggregate function"));
    }
    return RewriteWindowSelectCore(quantifier, pre_having_where, std::move(*aggregate));
  }
  if (aggregate->has_value()) {
    BindExpected<void> analyzed =
        AnalyzeAggregateLeaves(**aggregate, AggregateLeafAnalysisView{
                                                .table_sources = source_scope_.table_sources,
                                                .result_columns = impl_->result_columns,
                                                .where = impl_->where,
                                                .order_by = ActiveQuery().order_by,
                                            });
    if (!analyzed.has_value()) {
      return analyzed;
    }
  }
  core_metadata_[active_core_] = CoreBindingMetadata{
      .source_states = std::move(source_scope_.states),
      .source_column_begin = source_scope_.column_begin,
      .source_column_count = source_scope_.column_count,
      .result_definitions = std::move(impl_->result_definitions),
      .simple_unique_qualifiers = source_scope_.IsSimpleUniqueQualifiers(),
  };
  impl_->query_cores[active_core_] = BoundSelectCore{
      .quantifier = ActiveQuery().destination == BoundQueryDestination::Exists
                        ? SelectQuantifier::Default
                        : quantifier,
      .table_sources = std::move(source_scope_.table_sources),
      .source_column_begin = source_scope_.column_begin,
      .source_column_count = source_scope_.column_count,
      .result_columns = std::move(impl_->result_columns),
      .where = impl_->where,
      .pre_having_where = pre_having_where,
      .aggregate = std::move(*aggregate),
  };
  impl_->where.reset();
  return {};
}

BindExpected<void> StatementBinder::CheckNativeOnScope(BoundExpressionId id, bool has_right,
                                                       SourceSpan span) const {
  using Control = binder_detail::ExpressionWalkControl;
  bool recorded = false;
  const auto check = [&](BoundExpressionId expression_id, const BoundExpression& expression) {
    const auto origin = expression.properties.on_origin;
    if (!origin.has_value()) {
      return Control::Continue;
    }
    const auto ordinal = origin->source_ordinal();
    if (ordinal == 0U || ordinal >= source_scope_.table_sources.size()) {
      static_cast<void>(BinderError(BindErrorCode::InternalInvariant, span,
                                    "ON condition has an invalid source owner"));
      recorded = true;
      return Control::Abort;
    }
    const auto& owner = source_scope_.table_sources[ordinal];
    if (SourceJoinPreservesLeft(owner.join) || has_right) {
      bool forward = false;
      auto visitor = [&](BoundSourceId source) {
        forward = forward || (OwnsActiveSource(source) && source > owner.id);
      };
      if (!VisitSourceOwners(impl_->expressions, impl_->source_columns, expression_id,
                             CaptureLookup(), visitor)) {
        static_cast<void>(BinderError(BindErrorCode::InternalInvariant, span,
                                      "ON condition has invalid source dependencies"));
        recorded = true;
        return Control::Abort;
      }
      if (forward) {
        static_cast<void>(BinderError(BindErrorCode::JoinConditionScope, span,
                                      "ON clause references tables to its right"));
        recorded = true;
        return Control::Abort;
      }
      return Control::Prune;
    }
    return Control::Continue;
  };
  auto capture = [](const BoundQueryCapture&) { return true; };
  const bool valid = binder_detail::VisitQueryDependencies(
      impl_->expressions, impl_->source_columns, id, CaptureLookup(),
      BoundSourceDependency::Binding, capture, check);
  if (!valid) {
    if (recorded) {
      return std::unexpected(BindFailure{});
    }
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "ON condition has invalid expression children"));
  }
  return {};
}

BindExpected<void> StatementBinder::BindSelectCoreBody(const SelectCore& core,
                                                       const PreparedSelectCore& prepared) {
  BeginQueryCore();
  BindExpected<void> source = BindSource(core, prepared);
  if (!source.has_value()) {
    return source;
  }
  if (auto joined = BindJoinedColumns(core, prepared); !joined.has_value()) {
    return joined;
  }
  RegisterActiveSourceCollations();
  for (std::size_t index = 0; index < core.from.size(); ++index) {
    const TableSource& from_src = core.from[index];
    if (!from_src.is_table_function || from_src.function_arguments.empty()) {
      continue;
    }
    const auto vcols = prepared.sources[index].definition.virtual_columns();
    std::vector<std::size_t> hidden_indices;
    for (std::size_t c = 0; c < vcols.size(); ++c) {
      if (vcols[c].hidden) {
        hidden_indices.push_back(c);
      }
    }
    if (from_src.function_arguments.size() > hidden_indices.size()) {
      return std::unexpected(BinderError(BindErrorCode::WrongFunctionArity, from_src.name.span,
                                         "too many arguments on table-valued function"));
    }
    const bool allow_prefix_sources = !SourceJoinPreservesRight(from_src.join);
    auto saved_states = std::move(source_scope_.states);
    auto saved_sources = std::move(source_scope_.table_sources);
    if (allow_prefix_sources) {
      source_scope_.states.assign(saved_states.begin(),
                                  saved_states.begin() + static_cast<std::ptrdiff_t>(index));
      source_scope_.table_sources.assign(
          saved_sources.begin(), saved_sources.begin() + static_cast<std::ptrdiff_t>(index));
    }
    std::vector<BoundVirtualArgument> bound_args;
    bound_args.reserve(from_src.function_arguments.size());
    BindExpected<void> arg_status{};
    for (std::size_t arg_i = 0; arg_i < from_src.function_arguments.size(); ++arg_i) {
      auto bound_expr = BindExpression(from_src.function_arguments[arg_i],
                                       BindScope{.source_columns = true, .result_aliases = false});
      if (!bound_expr.has_value()) {
        arg_status = std::unexpected(bound_expr.error());
        break;
      }
      bound_args.push_back(BoundVirtualArgument{
          .column_index = hidden_indices[arg_i],
          .expression = *bound_expr,
      });
    }
    source_scope_.states = std::move(saved_states);
    source_scope_.table_sources = std::move(saved_sources);
    if (!arg_status.has_value()) {
      return arg_status;
    }
    if (source_scope_.table_sources[index].virtual_info.has_value()) {
      source_scope_.table_sources[index].virtual_info->arguments = std::move(bound_args);
    }
  }
  if (!core.windows.empty() || HasActiveNamedWindows()) {
    if (auto windows = PrepareNamedWindows(core); !windows.has_value()) {
      return windows;
    }
  }
  ReserveOutputStorage(core);
  BindExpected<void> results = BindResults(core, prepared);
  if (!results.has_value()) {
    return results;
  }
  const bool has_right = std::ranges::any_of(core.from, [](const TableSource& candidate) {
    return SourceJoinPreservesRight(candidate.join);
  });
  const bool needs_on_scope_check =
      has_right || std::ranges::any_of(core.from, [](const TableSource& candidate) {
        return SourceJoinPreservesLeft(candidate.join);
      });
  values_type_info_scope_.clause = ValuesTypeInfoClause::On;
  for (std::size_t index = 1; index < core.from.size(); ++index) {
    const auto& on = core.from[index].on;
    if (!on.has_value()) {
      continue;
    }
    auto condition =
        BindExpression(*on,
                       BindScope{.source_columns = true,
                                 .result_aliases = true,
                                 .on_origin = BoundOnOrigin{static_cast<std::uint8_t>(index)}},
                       source_scope_.condition_height);
    if (!condition.has_value()) {
      return std::unexpected(condition.error());
    }
    source_scope_.table_sources[index].on = *condition;
    if (needs_on_scope_check) {
      if (auto scoped = CheckNativeOnScope(*condition, has_right, tree_.expression(*on).span);
          !scoped.has_value()) {
        return scoped;
      }
    }
  }
  active_core_is_aggregate_ =
      !core.group_by.empty() ||
      std::ranges::any_of(impl_->result_columns, [this](const BoundResultColumn& result) {
        return Properties(result.expression).contains_aggregate;
      });
  if (core.having.has_value()) {
    values_type_info_scope_.clause = ValuesTypeInfoClause::Having;
    if (!active_core_is_aggregate_) {
      return std::unexpected(BinderError(BindErrorCode::HavingWithoutAggregate,
                                         tree_.expression(*core.having).span,
                                         "HAVING clause on a non-aggregate query"));
    }
    active_aggregate_phase_ = AggregateOccurrencePhase::Having;
    BindExpected<BoundExpressionId> having =
        BindExpression(*core.having, BindScope{
                                         .source_columns = true,
                                         .result_aliases = true,
                                         .aggregates = AggregatePermission::Allowed,
                                     });
    if (!having.has_value()) {
      return std::unexpected(having.error());
    }
    active_having_ = *having;
  }
  if (core.where.has_value()) {
    values_type_info_scope_.clause = ValuesTypeInfoClause::Where;
    BindExpected<BoundExpressionId> where =
        BindExpression(*core.where, BindScope{.source_columns = true, .result_aliases = true},
                       source_scope_.condition_height);
    if (!where.has_value()) {
      return std::unexpected(where.error());
    }
    impl_->where = *where;
  }
  active_aggregate_phase_ = AggregateOccurrencePhase::Result;
  return {};
}

bool StatementBinder::IsConstantExpression(BoundExpressionId id, bool allow_truth_tests) const {
  return InspectConstantExpression(id, allow_truth_tests
                                           ? ConstantExpressionMode::Value
                                           : ConstantExpressionMode::WithoutTruthTests);
}

std::optional<BoundExpressionId> StatementBinder::BoundOrdinaryChild(BoundExpressionId id,
                                                                     std::size_t index) const {
  return OrdinaryExpressionChild(impl_->expressions[id.value()], index);
}

bool StatementBinder::InspectConstantExpression(BoundExpressionId id,
                                                ConstantExpressionMode mode) const {
  assert(mode != ConstantExpressionMode::BinaryGroup);
  return binder_detail::InspectConstantExpression(
      impl_->expressions, impl_->functions, id, mode,
      [](BoundExpressionId) { return binder_detail::ExpressionWalkControl::Continue; });
}

BindExpected<void> StatementBinder::BindValuesQueryCore(const ValuesCore& core) {
  BeginQueryCore();
  const std::size_t column_count = core.rows.front().size();
  if (column_count > options_.maximum_result_columns) {
    return std::unexpected(BinderError(BindErrorCode::ResultColumnLimitExceeded, core.span,
                                       "too many columns in result set"));
  }
  std::optional<std::size_t> construction_index;
  if (core.rows.size() > 1U) {
    if (!cold_.has_value() || cold_->values_constructions.empty()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, core.span,
                                         "VALUES construction schedule is missing"));
    }
    const auto& constructions = cold_->values_constructions;
    const auto construction = std::ranges::find_if(
        constructions,
        [&](const NativeValuesConstruction& value) { return value.syntax == &core; });
    if (construction == constructions.end() || construction->chunks.empty()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, core.span,
                                         "VALUES construction schedule is missing"));
    }
    construction_index = static_cast<std::size_t>(construction - constructions.begin());
  }
  const auto construction_chunks =
      (construction_index.has_value() && cold_.has_value())
          ? std::span<const BoundValuesChunk>{cold_->values_constructions[*construction_index]
                                                  .chunks}
          : std::span<const BoundValuesChunk>{};
  if (HasOrdinaryNameError()) {
    return BindValuesAfterNameError(core, construction_chunks);
  }
  const bool first_only = BoundValuesGenerateOnlyFirstRow(
      ActiveQuery(),
      construction_chunks.empty() ? BoundValuesEvaluationSchedule::ConsumerFiltered
                                  : construction_chunks.front().schedule,
      construction_chunks);
  const bool requires_value = ActiveQuery().destination != BoundQueryDestination::Exists;
  std::vector<std::vector<BoundExpressionId>> rows;
  rows.reserve(core.rows.size());
  impl_->result_definitions.reserve(column_count);
  std::size_t chunk_index = 0;
  for (const std::vector<ExpressionId>& syntax_row : core.rows) {
    if (syntax_row.size() != column_count) {
      return std::unexpected(BinderError(BindErrorCode::ValuesColumnCount, core.span,
                                         "all VALUES must have the same number of terms"));
    }
    const ValuesTypeInfoRange previous_rows = std::exchange(ActiveValuesTypeInfoRange(), {});
    std::vector<BoundExpressionId> row;
    row.reserve(syntax_row.size());
    const BindScope empty_scope{
        .source_columns = true,
        .result_aliases = false,
        .aggregates = AggregatePermission::OuterOnly,
        .requires_value = requires_value && (!first_only || rows.empty()),
    };
    for (std::size_t index = 0; index < syntax_row.size(); ++index) {
      const ExpressionId expression = syntax_row[index];
      const std::size_t first_query = impl_->nested_queries.size();
      BindExpected<BoundExpressionId> bound = BindExpression(expression, empty_scope);
      if (!bound.has_value()) {
        return std::unexpected(bound.error());
      }
      row.push_back(*bound);
      if (rows.empty()) {
        impl_->result_definitions.push_back(ResultDefinition{
            .syntax = expression,
            .has_subqueries = impl_->nested_queries.size() != first_query,
            .value_checked = empty_scope.requires_value && !binding_only_,
        });
      } else {
        ResultDefinition& definition = impl_->result_definitions[index];
        if (!first_only) {
          definition.additional_syntax.push_back(expression);
        }
        definition.has_subqueries =
            definition.has_subqueries || impl_->nested_queries.size() != first_query;
      }
    }
    if (construction_index.has_value() && cold_.has_value()) {
      const auto& construction = cold_->values_constructions[*construction_index];
      if (chunk_index + 1U < construction.chunks.size() &&
          construction.chunks[chunk_index + 1U].row_begin == rows.size()) {
        ++chunk_index;
      }
      const BoundValuesChunk& chunk = construction.chunks[chunk_index];
      if (chunk.row_begin == rows.size() &&
          chunk.schedule == BoundValuesEvaluationSchedule::ProducerEager) {
        if (auto recorded = RecordValuesTypeInfoSource(*construction_index, chunk_index, core.span);
            !recorded.has_value()) {
          return recorded;
        }
      }
    }
    AppendValuesTypeInfoRange(ActiveValuesTypeInfoRange(), previous_rows);
    rows.push_back(std::move(row));
  }

  static constexpr std::array<std::string_view, 16> kValuesColumnNames{
      "column1", "column2",  "column3",  "column4",  "column5",  "column6",  "column7",  "column8",
      "column9", "column10", "column11", "column12", "column13", "column14", "column15", "column16",
  };
  std::vector<BoundResultColumn> results;
  results.reserve(column_count);
  for (std::size_t index = 0; index < column_count; ++index) {
    const BoundExpressionId expression = rows.front()[index];
    const std::string_view col_name =
        index < kValuesColumnNames.size()
            ? kValuesColumnNames[index]
            : InternSourceString("column" + std::to_string(index + 1U));
    results.push_back(BoundResultColumn{
        .expression = expression,
        .affinity = Properties(expression).affinity,
        .name = col_name,
        .declared_type = ExpressionDeclaredType(expression),
    });
  }

  auto schedule = BoundValuesEvaluationSchedule::ConsumerFiltered;
  std::vector<BoundValuesChunk> chunks;
  if (construction_index.has_value() && cold_.has_value()) {
    const NativeValuesConstruction& construction = cold_->values_constructions[*construction_index];
    schedule = construction.chunks.front().schedule;
    if (construction.chunks.size() > 1U &&
        std::ranges::any_of(construction.chunks, [](const BoundValuesChunk& chunk) {
          return chunk.schedule == BoundValuesEvaluationSchedule::ProducerEager;
        })) {
      chunks = construction.chunks;
    }
  }

  core_metadata_[active_core_] = CoreBindingMetadata{
      .source_states = {},
      .result_definitions = std::move(impl_->result_definitions),
  };
  impl_->query_cores[active_core_] = BoundValuesCore{
      .rows = std::move(rows),
      .result_columns = std::move(results),
      .schedule = schedule,
      .chunks = std::move(chunks),
  };
  return {};
}

BindExpected<void> StatementBinder::BindValuesAfterNameError(
    const ValuesCore& core, std::span<const BoundValuesChunk> chunks) {
  if (ordinary_names_ == nullptr || !ordinary_names_->error.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, core.span,
                                       "VALUES missing inherited name error"));
  }
  const BindError inherited_error = *ordinary_names_->error;
  if (!chunks.empty() && chunks.back().schedule == BoundValuesEvaluationSchedule::ProducerEager) {
    ordinary_names_->aborted = true;
    return std::unexpected(RecordFailure(inherited_error));
  }
  const std::size_t row = chunks.empty() ? 0U : chunks.back().row_begin;
  auto first =
      BindExpression(core.rows[row].front(), BindScope{
                                                 .source_columns = true,
                                                 .result_aliases = false,
                                                 .aggregates = AggregatePermission::OuterOnly,
                                                 .requires_value = false,
                                             });
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }
  return std::unexpected(BinderError(BindErrorCode::InternalInvariant, core.span,
                                     "VALUES completed names after an inherited error"));
}

BindExpected<void> StatementBinder::BindQueryCore(const QueryCore& core,
                                                  const PreparedSelectCore& prepared) {
  if (const auto* select = std::get_if<SelectCore>(&core); select != nullptr) {
    BindExpected<void> bound = BindSelectCoreBody(*select, prepared);
    if (!bound.has_value()) {
      return bound;
    }
    BindExpected<void> group_by = BindGroupBy(*select);
    if (!group_by.has_value()) {
      return group_by;
    }
    return FinishSelectQueryCore(select->quantifier);
  }
  return BindValuesQueryCore(std::get<ValuesCore>(core));
}

void StatementBinder::PublishResultColumns() {
  const auto cores = ActiveCores();
  if (cores.empty()) {
    return;
  }
  const std::span<const BoundResultColumn> leftmost = BoundCoreResultColumns(cores.front());
  auto& out_cols = ActiveQuery().output_columns;
  if (out_cols.capacity() == 0U && impl_->recycled_result_columns_count != 0U) {
    out_cols = impl_->TakeRecycledResultColumns();
  }
  out_cols.assign(leftmost.begin(), leftmost.end());
  if (cores.size() == 1U) {
    return;
  }
  const bool has_set_operator = std::ranges::any_of(
      ActiveQuery().compound_operators,
      [](CompoundOperator operation) { return operation != CompoundOperator::UnionAll; });
  const bool has_explicit_order_collation =
      std::ranges::any_of(ActiveQuery().order_by,
                          [](const BoundOrderingTerm& term) { return term.explicit_collation; });
  if (!has_set_operator || !has_explicit_order_collation || cores.size() < 2U) {
    return;
  }
  const std::span<const BoundResultColumn> rightmost = BoundCoreResultColumns(cores.back());
  if (ActiveQuery().output_columns.size() != rightmost.size()) {
    return;
  }
  for (std::size_t index = 0; index < ActiveQuery().output_columns.size(); ++index) {
    ActiveQuery().output_columns[index].declared_type = rightmost[index].declared_type;
    ActiveQuery().output_columns[index].affinity = rightmost[index].affinity;
    ActiveQuery().output_columns[index].database_name = rightmost[index].database_name;
    ActiveQuery().output_columns[index].table_name = rightmost[index].table_name;
    ActiveQuery().output_columns[index].origin_name = rightmost[index].origin_name;
  }
}

std::string_view StatementBinder::CompoundName(CompoundOperator operation) noexcept {
  switch (operation) {
    case CompoundOperator::Union:
      return "UNION";
    case CompoundOperator::UnionAll:
      return "UNION ALL";
    case CompoundOperator::Intersect:
      return "INTERSECT";
    case CompoundOperator::Except:
      return "EXCEPT";
  }
  return "UNION";
}

bool StatementBinder::CoreHasWildcard(const SelectCore& core) const {
  return std::ranges::any_of(core.result_columns, [this](const ResultColumn& result) {
    return std::holds_alternative<WildcardExpression>(tree_.expression(result.expression).payload);
  });
}

std::optional<std::size_t> StatementBinder::SyntacticCoreWidth(const QueryCore& core) const {
  if (const auto* select = std::get_if<SelectCore>(&core); select != nullptr) {
    return CoreHasWildcard(*select) ? std::nullopt
                                    : std::optional<std::size_t>{select->result_columns.size()};
  }
  return std::get<ValuesCore>(core).rows.front().size();
}

BindExpected<void> StatementBinder::ValidateSyntacticCompoundWidths(
    const SelectStatement& select) const {
  if (select.compounds.empty()) {
    return {};
  }
  const QueryCore* left = &select.first;
  for (const CompoundTerm& term : select.compounds) {
    const std::optional<std::size_t> left_width = SyntacticCoreWidth(*left);
    const std::optional<std::size_t> right_width = SyntacticCoreWidth(term.core);
    if (left_width.has_value() && right_width.has_value() && *left_width != *right_width) {
      return std::unexpected(BinderError(BindErrorCode::CompoundColumnCount, term.span,
                                         "SELECTs to the left and right of " +
                                             std::string{CompoundName(term.operation)} +
                                             " do not have the same number of result columns"));
    }
    left = &term.core;
  }
  return {};
}

BindExpected<void> StatementBinder::ValidateCompoundWidths(const SelectStatement& select) const {
  const auto cores = ActiveCores();
  const std::size_t expected = BoundCoreResultColumns(cores.front()).size();
  for (std::size_t index = 1; index < cores.size(); ++index) {
    if (BoundCoreResultColumns(cores[index]).size() != expected) {
      const CompoundOperator operation = ActiveQuery().compound_operators[index - 1U];
      return std::unexpected(
          BinderError(BindErrorCode::CompoundColumnCount, select.compounds[index - 1U].span,
                      "SELECTs to the left and right of " + std::string{CompoundName(operation)} +
                          " do not have the same number of result columns"));
    }
  }
  return {};
}

BindExpected<void> StatementBinder::BindCompoundCollations(SourceSpan span) {
  const auto cores = ActiveCores();
  const std::size_t column_count = BoundCoreResultColumns(cores.front()).size();
  ActiveQuery().compound_collations.reserve(column_count);
  for (std::size_t column = 0; column < column_count; ++column) {
    const auto selected = BoundCompoundResultCollation(cores, impl_->expressions, column);
    BindExpected<BoundCollationId> collation = selected.has_value()
                                                   ? BindExpected<BoundCollationId>{*selected}
                                                   : InternCollation("BINARY", span);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    ActiveQuery().compound_collations.push_back(*collation);
  }
  return {};
}

BindExpected<void> StatementBinder::RequireResultCollations(
    SourceSpan span, std::span<const BoundResultColumn> results) {
  for (const BoundResultColumn& result : results) {
    const ExpressionProperties properties = Properties(result.expression);
    BindExpected<BoundCollationId> collation =
        properties.collation.has_value() ? BindExpected<BoundCollationId>{*properties.collation}
                                         : InternCollation("BINARY", span);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    BindExpected<void> required = RequireCollation(*collation, span);
    if (!required.has_value()) {
      return required;
    }
  }
  return {};
}

BindExpected<void> StatementBinder::RequireCompoundDistinctCollations(
    const SelectStatement& select) {
  if (ActiveQuery().destination == BoundQueryDestination::Exists) {
    return {};
  }
  const auto cores = ActiveCores();
  for (std::size_t index = 0; index < cores.size(); ++index) {
    const auto* core = std::get_if<BoundSelectCore>(&cores[index]);
    if (core == nullptr || core->quantifier != SelectQuantifier::Distinct) {
      continue;
    }
    const SourceSpan span = index == 0U
                                ? std::get<SelectCore>(select.first).span
                                : std::get<SelectCore>(select.compounds[index - 1U].core).span;
    BindExpected<void> required = RequireResultCollations(span, core->result_columns);
    if (!required.has_value()) {
      return required;
    }
  }
  return {};
}

BindExpected<void> StatementBinder::RequireSetCompoundCollations(SourceSpan span) {
  const BoundQuery& query = ActiveQuery();
  if (query.compound_operators.empty()) {
    return {};
  }
  struct Range {
    std::size_t first;
    std::size_t last;
    bool ordered;
    bool limit_one;
  };
  const auto cores = ActiveCores();
  const bool wrapper = BoundQueryHasCompoundOrderWrapper(query);
  Range current{
      .first = 0,
      .last = cores.size() - 1U,
      .ordered = !wrapper && !query.order_by.empty(),
      .limit_one = !wrapper && BoundQueryHasSingleRowDemand(query, impl_->expressions),
  };
  std::vector<Range> pending;
  while (true) {
    if (current.first < current.last) {
      const CompoundOperator operation = query.compound_operators[current.last - 1U];
      const bool merge = BoundCompoundRequiresMerge(operation, current.ordered, current.limit_one);
      if (merge && operation != CompoundOperator::UnionAll) {
        const auto local = cores.subspan(current.first, current.last - current.first + 1U);
        for (std::size_t column = 0; column < BoundCoreResultColumns(local.front()).size();
             ++column) {
          const auto selected = BoundCompoundResultCollation(local, impl_->expressions, column);
          auto collation = selected.has_value() ? BindExpected<BoundCollationId>{*selected}
                                                : InternCollation("BINARY", span);
          if (!collation.has_value()) {
            return std::unexpected(collation.error());
          }
          if (auto required = RequireCollation(*collation, span); !required.has_value()) {
            return required;
          }
        }
      }
      const auto split =
          BoundCompoundSplit(std::span<const CompoundOperator>{query.compound_operators}.subspan(
                                 current.first, current.last - current.first),
                             merge);
      if (!split.has_value()) {
        continue;
      }
      const std::size_t middle = current.first + *split;
      if (middle < current.last) {
        pending.push_back(Range{.first = middle,
                                .last = current.last,
                                .ordered = merge,
                                .limit_one = !merge && current.limit_one});
      }
      if (current.first + 1U < middle) {
        current.last = middle - 1U;
        current.ordered = merge;
        current.limit_one = !merge && current.limit_one;
        continue;
      }
    }
    if (pending.empty()) {
      break;
    }
    current = pending.back();
    pending.pop_back();
  }
  return {};
}

BindExpected<void> StatementBinder::BindLimit(const std::optional<LimitClause>& syntax,
                                              bool requires_value) {
  values_type_info_scope_.clause = ValuesTypeInfoClause::Limit;
  if (!syntax.has_value()) {
    return {};
  }
  const BindScope empty_scope{
      .source_columns = false,
      .result_aliases = false,
      .outer_names = false,
      .requires_value = requires_value,
      .requires_scalar_width = requires_value,
  };
  const std::size_t height = LimitExpressionHeight(
      *syntax, [this](ExpressionId id) { return ExpressionSyntaxHeight(id); });
  BindExpected<BoundExpressionId> limit = BindExpression(syntax->limit, empty_scope, height);
  if (!limit.has_value() && (ordinary_names_ == nullptr || ordinary_names_->aborted ||
                             CurrentErrorCode() == BindErrorCode::InternalInvariant)) {
    return std::unexpected(limit.error());
  }
  std::optional<BindError> deferred_limit_error;
  if (!limit.has_value()) {
    deferred_limit_error = TakeFailure();
  }
  std::optional<BoundExpressionId> offset;
  if (syntax->offset.has_value()) {
    auto bound = BindExpression(*syntax->offset, empty_scope, height);
    if (!bound.has_value()) {
      return std::unexpected(bound.error());
    }
    offset = *bound;
  }
  if (ordinary_names_ != nullptr && ordinary_names_->error.has_value()) {
    return std::unexpected(RecordFailure(*ordinary_names_->error));
  }
  if (deferred_limit_error.has_value()) {
    return std::unexpected(RecordFailure(std::move(*deferred_limit_error)));
  }
  ActiveQuery().limit = BoundLimit{.limit = *limit, .offset = offset};
  return {};
}

BindExpected<void> StatementBinder::BindLimitNames(const std::optional<LimitClause>& syntax) {
  if (!syntax.has_value()) {
    return {};
  }
  OrdinaryNameState names;
  const RestoreOrdinaryNames restore_names{
      .current = ordinary_names_,
      .previous =
          std::exchange(ordinary_names_, ordinary_names_ == nullptr ? &names : ordinary_names_),
  };
  const RestoreMode restore_values{
      .mode = binding_only_,
      .previous = std::exchange(binding_only_, true),
  };
  if (ordinary_names_->error.has_value()) {
    const std::size_t height =
        BindingRootHeight(syntax->limit, LimitExpressionHeight(*syntax, [this](ExpressionId id) {
                            return ExpressionSyntaxHeight(id);
                          }));
    if (!ResolutionHeightAllowed(height)) {
      return std::unexpected(ResolutionHeightError(tree_.expression(syntax->limit).span));
    }
    ordinary_names_->aborted = true;
    return std::unexpected(RecordFailure(*ordinary_names_->error));
  }
  return BindLimit(syntax, false);
}

BindExpected<void> StatementBinder::ValidateLimitValues(const std::optional<LimitClause>& syntax) {
  if (binding_only_ || !syntax.has_value()) {
    return {};
  }
  const BindScope empty_scope{
      .source_columns = false,
      .result_aliases = false,
      .outer_names = false,
  };
  const NameScopeView names = CurrentNameScope(empty_scope);
  if (auto limit = ValidateExpressionSyntax(syntax->limit, names, empty_scope,
                                            tree_.expression(syntax->limit).span);
      !limit.has_value()) {
    return limit;
  }
  if (syntax->offset.has_value()) {
    return ValidateExpressionSyntax(*syntax->offset, names, empty_scope,
                                    tree_.expression(*syntax->offset).span);
  }
  return {};
}

void StatementBinder::ReserveOutputStorage(const SelectCore& select) {
  const bool has_wildcard =
      std::ranges::any_of(select.result_columns, [this](const ResultColumn& col) {
        return std::holds_alternative<WildcardExpression>(tree_.expression(col.expression).payload);
      });
  const std::size_t syntax_count = tree_.expressions().size();
  const std::size_t wildcard_slack = has_wildcard ? source_scope_.column_count : 0U;
  const std::size_t expression_capacity =
      syntax_count > std::numeric_limits<std::size_t>::max() - wildcard_slack - 2U
          ? syntax_count
          : syntax_count + wildcard_slack + 2U;
  const std::size_t result_capacity =
      select.result_columns.size() > std::numeric_limits<std::size_t>::max() - wildcard_slack
          ? select.result_columns.size()
          : select.result_columns.size() + wildcard_slack;
  if (expression_capacity > impl_->expressions.capacity()) {
    impl_->expressions.reserve(expression_capacity);
    impl_->expression_origins.reserve(expression_capacity);
  }
  const std::size_t clamped_results = std::min(options_.maximum_result_columns, result_capacity);
  if (clamped_results > impl_->result_columns.capacity()) {
    impl_->result_columns.reserve(clamped_results);
  }
  if (clamped_results > impl_->result_definitions.capacity()) {
    impl_->result_definitions.reserve(clamped_results);
  }
  if (impl_->collations.capacity() == 0U) {
    impl_->collations.reserve(std::min<std::size_t>(source_scope_.column_count + 1U, 4U));
  }
}

template BindExpected<void> StatementBinder::BindQuery<true>(const SelectStatement&,
                                                             PreparedQuerySources&);
template BindExpected<void> StatementBinder::BindQuery<false>(const SelectStatement&,
                                                              PreparedQuerySources&);

}  // namespace modern_sqlite::binder_detail
