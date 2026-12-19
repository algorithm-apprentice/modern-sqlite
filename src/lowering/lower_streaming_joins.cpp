#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

void PlanLowerer::SetStreamingCoreContext(const StreamingCorePlan& core) noexcept {
  active_streaming_core_ = &core;
  filter_ = core.filter;
  projection_ = core.projection;
  read_registers_->cursor = core.cursor;
  read_registers_->index_cursor = core.index_cursor;
  read_registers_->index_lookup_pk_count = core.index_lookup_pk_count;
  read_registers_->in_relation = core.in_relation;
  leaf_ = core.leaf;
  table_scan_ = core.table_scan;
  rowid_lookup_ = core.rowid_lookup;
  rowid_range_ = core.rowid_range;
  index_scan_ = core.index_scan;
  distinct_ = core.distinct;
  read_registers_->distinct_relation = core.relation;
  if (const auto* select = std::get_if<BoundSelectCore>(core.bound); select != nullptr) {
    active_source_column_begin_ = select->source_column_begin;
    active_source_column_count_ = select->source_column_count;
  } else {
    active_source_column_begin_ = 0;
    active_source_column_count_ = 0;
  }
}

void PlanLowerer::SetStreamingAggregateCoreBasics(const StreamingCorePlan& core) noexcept {
  SetStreamingCoreContext(core);
  aggregate_core_ = std::get_if<BoundSelectCore>(core.bound);
  aggregate_program_ = aggregate_core_ != nullptr && aggregate_core_->aggregate.has_value()
                           ? &*aggregate_core_->aggregate
                           : nullptr;
  aggregate_ = core.aggregate;
  having_ = core.having;
  read_registers_->grouped_sorter = core.group_sorter;
  read_registers_->grouped_hash_group = core.group_hash_group;
  global_aggregate_query_ = aggregate_program_ != nullptr && aggregate_program_->group_by.empty();
  grouped_aggregate_query_ = aggregate_program_ != nullptr && !aggregate_program_->group_by.empty();
  global_representative_query_ =
      global_aggregate_query_ && !core.global_representative_leaves.empty();
  read_registers_->global_filtered_controller_defaults = core.global_filtered_controller_defaults;
  sort_ = nullptr;
  output_ = nullptr;
}

LoweringResult<void> PlanLowerer::SetStreamingAggregateCoreContext(const StreamingCorePlan& core) {
  SetStreamingAggregateCoreBasics(core);
  if (aggregate_core_ == nullptr || aggregate_program_ == nullptr || aggregate_ == nullptr) {
    return std::unexpected(InternalFailure("streaming aggregate context is incomplete"));
  }

  if (global_aggregate_query_) {
    global_representative_leaves_ = core.global_representative_leaves;
    if (!global_representative_leaves_.empty()) {
      auto& rv = read_registers_->EnsureRepVecs();
      rv.global_representative_registers.assign(
          rv.streaming_global_representative_registers.begin(),
          rv.streaming_global_representative_registers.begin() +
              static_cast<std::ptrdiff_t>(global_representative_leaves_.size()));
      if (auto mapped = MapAggregateLeafRegisters(global_representative_leaves_,
                                                  rv.global_representative_registers,
                                                  rv.global_representative_register_map);
          !mapped.has_value()) {
        return mapped;
      }
    } else if (read_registers_->rep_vecs.has_value()) {
      read_registers_->rep_vecs->global_representative_registers.clear();
      read_registers_->rep_vecs->global_representative_register_map.clear();
    }
  } else {
    global_representative_leaves_ = {};
    if (read_registers_->rep_vecs.has_value()) {
      read_registers_->rep_vecs->global_representative_registers.clear();
      read_registers_->rep_vecs->global_representative_register_map.clear();
    }
  }

  if (grouped_aggregate_query_) {
    const std::size_t need_rep = aggregate_program_->representative_leaves.size();
    const std::size_t need_ret = core.grouped_retained_leaves.size();
    const std::size_t have_rep =
        read_registers_->rep_vecs.has_value()
            ? read_registers_->rep_vecs->streaming_grouped_representative_registers.size()
            : 0U;
    const std::size_t have_ret =
        read_registers_->rep_vecs.has_value()
            ? read_registers_->rep_vecs->streaming_grouped_retained_registers.size()
            : 0U;
    if (have_rep < need_rep || have_ret < need_ret) {
      return std::unexpected(
          InternalFailure("streaming grouped aggregate register pool is incomplete"));
    }
    if (need_rep != 0U) {
      auto& rv = read_registers_->EnsureRepVecs();
      rv.grouped_representative_registers.assign(
          rv.streaming_grouped_representative_registers.begin(),
          rv.streaming_grouped_representative_registers.begin() +
              static_cast<std::ptrdiff_t>(need_rep));
      if (auto mapped = MapAggregateLeafRegisters(aggregate_program_->representative_leaves,
                                                  rv.grouped_representative_registers,
                                                  rv.grouped_representative_register_map);
          !mapped.has_value()) {
        return mapped;
      }
    } else if (read_registers_->rep_vecs.has_value()) {
      read_registers_->rep_vecs->grouped_representative_registers.clear();
      read_registers_->rep_vecs->grouped_representative_register_map.clear();
    }

    auto& agg = EnsureAgg();
    agg.grouped_retained_leaves = core.grouped_retained_leaves;
    if (need_ret != 0U) {
      auto& rv = read_registers_->EnsureRepVecs();
      rv.grouped_retained_leaf_registers.assign(
          rv.streaming_grouped_retained_registers.begin(),
          rv.streaming_grouped_retained_registers.begin() + static_cast<std::ptrdiff_t>(need_ret));
      if (auto mapped = MapAggregateLeafRegisters(agg.grouped_retained_leaves,
                                                  rv.grouped_retained_leaf_registers,
                                                  rv.grouped_sorted_register_map);
          !mapped.has_value()) {
        return mapped;
      }
    } else if (read_registers_->rep_vecs.has_value()) {
      read_registers_->rep_vecs->grouped_retained_leaf_registers.clear();
      read_registers_->rep_vecs->grouped_sorted_register_map.clear();
    }
    BuildGroupedKeyRegisterMap();
  } else {
    if (read_registers_->rep_vecs.has_value()) {
      read_registers_->rep_vecs->grouped_representative_registers.clear();
      read_registers_->rep_vecs->grouped_representative_register_map.clear();
      read_registers_->rep_vecs->grouped_retained_leaf_registers.clear();
      read_registers_->rep_vecs->grouped_sorted_register_map.clear();
    }
    if (agg_state_.has_value()) {
      agg_state_->grouped_retained_leaves.clear();
      agg_state_->grouped_key_expression_registers.assign(expressions_.size(), std::nullopt);
    }
  }
  return {};
}

void PlanLowerer::ClearStreamingAggregateContext() noexcept {
  active_streaming_core_ = nullptr;
  aggregate_core_ = nullptr;
  aggregate_program_ = nullptr;
  aggregate_ = nullptr;
  having_ = nullptr;
  leaf_ = nullptr;
  table_scan_ = nullptr;
  rowid_lookup_ = nullptr;
  rowid_range_ = nullptr;
  index_scan_ = nullptr;
  filter_ = nullptr;
  projection_ = nullptr;
  distinct_ = nullptr;
  read_registers_->cursor.reset();
  read_registers_->index_cursor.reset();
  read_registers_->distinct_relation.reset();
  read_registers_->grouped_sorter.reset();
  read_registers_->grouped_hash_group.reset();
  global_aggregate_query_ = false;
  global_representative_query_ = false;
  grouped_aggregate_query_ = false;
  read_registers_->global_filtered_controller_defaults = false;
  active_source_column_begin_ = 0;
  active_source_column_count_ = bound_select_->source_columns().size();
}

LoweringResult<void> PlanLowerer::EmitStreamingGuards(const StreamingCorePlan& core,
                                                      Label skipped) {
  if (core.filter == nullptr) {
    return {};
  }
  for (const BoundExpressionId predicate : core.filter->guards) {
    if (auto emitted = EmitPredicate(predicate, skipped); !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitStreamingFilters(const StreamingCorePlan& core,
                                                       Label rejected) {
  if (core.filter == nullptr) {
    return {};
  }
  for (const BoundExpressionId predicate : core.filter->predicates) {
    if (auto emitted = EmitPredicate(predicate, rejected); !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitStreamingProjection(const BoundSelectCore& select,
                                                          SelectOutputMode mode) {
  if (select.result_columns.size() != bound_select_->result_columns().size()) {
    return std::unexpected(InternalFailure("streaming projection width is invalid"));
  }
  for (std::size_t index = 0; index < select.result_columns.size(); ++index) {
    if (auto emitted = EmitProjectionValue(select.result_columns[index].expression,
                                           RegisterId{read_registers_->result_block_first.value() +
                                                      static_cast<std::uint32_t>(index)},
                                           mode);
        !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitStreamingMembership(const StreamingCorePlan& core,
                                                          Label duplicate) {
  if (!core.relation.has_value()) {
    return {};
  }
  auto inserted =
      ConvertProgramResult(AssumeValue(builder_).EmitInsertRelation(
                               *core.relation, read_registers_->result_block_first,
                               static_cast<std::uint32_t>(bound_select_->result_columns().size()),
                               RelationInsertMode::KeepExisting, duplicate),
                           "unable to emit streaming DISTINCT membership");
  if (!inserted.has_value()) {
    return std::unexpected(inserted.error());
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitStreamingCursorClose(const StreamingCorePlan& core) {
  if (!core.cursor.has_value()) {
    return std::unexpected(InternalFailure("streaming core has no cursor to close"));
  }
  if (core.index_cursor.has_value() && core.index_cursor != core.cursor) {
    if (auto closed = Append(CloseCursorInstruction{.cursor = *core.index_cursor});
        !closed.has_value()) {
      return closed;
    }
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = *core.cursor}); !closed.has_value()) {
    return closed;
  }
  if (core.in_relation.has_value()) {
    if (auto closed = Append(CloseRelationInstruction{.relation = *core.in_relation});
        !closed.has_value()) {
      return closed;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitStreamingClose(const StreamingCorePlan& core,
                                                     bool close_cursor) {
  if (close_cursor) {
    if (auto closed = EmitStreamingCursorClose(core); !closed.has_value()) {
      return closed;
    }
  }
  if (core.relation.has_value()) {
    if (auto closed = Append(CloseRelationInstruction{.relation = *core.relation});
        !closed.has_value()) {
      return closed;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitStreamingResult(Label skipped, Label limit_completion,
                                                      bool apply_offset) {
  if (apply_offset) {
    if (auto offset = EmitOffset(skipped); !offset.has_value()) {
      return offset;
    }
  }
  if (auto result = Append(ResultRowInstruction{
          .first = read_registers_->result_block_first,
          .count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
      });
      !result.has_value()) {
    return result;
  }
  if (HasLimit()) {
    return EmitDistinctLimitAfterRow(DistinctLimitTargets{
        .advance = skipped,
        .completion = limit_completion,
    });
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitJoinedRow(const StreamingCorePlan& core,
                                                const BoundSelectCore& select,
                                                const SelectOutputContext& output,
                                                const JoinedRowTargets& targets) {
  if (const auto* ordered = std::get_if<OrderedOutputSink>(&output.sink); ordered != nullptr) {
    if (OrderedLayoutUsesInputFields(*ordered->layout)) {
      if (auto projected = EmitStreamingProjection(select, SelectOutputMode::Ordered);
          !projected.has_value()) {
        return projected;
      }
      if (auto membership = EmitStreamingMembership(core, targets.rejected);
          !membership.has_value()) {
        return membership;
      }
    }
    return EmitOrderedCandidate(*ordered->layout, ordered->sorter, ordered->top_n,
                                ordered->record_first,
                                targets.ordered_rejected.value_or(targets.rejected));
  }
  if (!core.relation.has_value()) {
    if (auto offset = EmitOffset(targets.rejected); !offset.has_value()) {
      return offset;
    }
  }
  if (auto projected = EmitStreamingProjection(select); !projected.has_value()) {
    return projected;
  }
  if (auto membership = EmitStreamingMembership(core, targets.rejected); !membership.has_value()) {
    return membership;
  }
  return EmitStreamingResult(targets.rejected, targets.stopped.value_or(targets.rejected),
                             core.relation.has_value());
}

LoweringResult<void> PlanLowerer::EmitRightJoinKey(const StreamingCorePlan& core,
                                                   std::size_t depth) {
  const JoinedSourcePlan& source = core.joined_sources[depth];
  if (!source.cursor.has_value() || !source.right_key_first.has_value() ||
      source.right_key_count == 0U || source.declaration == nullptr) {
    return std::unexpected(InternalFailure("RIGHT identity has no cursor or registers"));
  }
  const BoundTableSource& bound_source = *source.declaration;
  const CatalogSnapshot& catalog = *bound_select_->catalog();
  if (!bound_source.table.has_value() || !catalog.table(*bound_source.table).without_rowid) {
    return EmitCursorRowIdValue(source.source, *source.right_key_first);
  }
  const auto primary_id = catalog.primary_key_index(*bound_source.table);
  if (!primary_id.has_value()) {
    return std::unexpected(InternalFailure("RIGHT identity has no primary index"));
  }
  const CatalogIndex& primary = catalog.index(*primary_id);
  for (std::uint32_t index = 0; index < source.right_key_count; ++index) {
    const auto* column = std::get_if<ColumnId>(&primary.terms[index].target);
    if (column == nullptr || column->value >= bound_source.source_column_count) {
      return std::unexpected(InternalFailure("RIGHT identity has an invalid primary term"));
    }
    const std::size_t field = bound_source.source_column_begin + column->value;
    if (field >= source_cursor_fields_.size()) {
      return std::unexpected(InternalFailure("RIGHT identity has no source field"));
    }
    const auto& mapped_field = source_cursor_fields_[field];
    if (!mapped_field.has_value()) {
      return std::unexpected(InternalFailure("RIGHT identity has no source field"));
    }
    if (auto read = Append(ReadFieldInstruction{
            .cursor = source.table_cursor.value_or(*source.cursor),
            .field = *mapped_field,
            .output = RegisterId{source.right_key_first->value() + index},
        });
        !read.has_value()) {
      return read;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitJoinedNullRow(const JoinedSourcePlan& source, bool enabled) {
  if (source.hash_join.has_value()) {
    return Append(NullHashJoinInstruction{.hash_join = *source.hash_join, .enabled = enabled});
  }
  if (auto driver = Append(NullRowInstruction{
          .cursor = AssumeValue(source.cursor),
          .enabled = enabled,
      });
      !driver.has_value()) {
    return driver;
  }
  if (source.table_cursor.has_value()) {
    return Append(NullRowInstruction{.cursor = *source.table_cursor, .enabled = enabled});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitJoinedCore(const StreamingCorePlan& core,
                                                 const BoundSelectCore& select,
                                                 const SelectOutputContext& output) {
  if (core.aggregate != nullptr) {
    return std::unexpected(InternalFailure("aggregate join bypassed its aggregate consumer"));
  }
  const auto* ordered = std::get_if<OrderedOutputSink>(&output.sink);
  const bool may_stop = ordered == nullptr && HasLimit();
  if (may_stop && !output.final_completion.has_value()) {
    return std::unexpected(InternalFailure("joined stop has no final completion"));
  }
  auto consume = [&](const JoinedRowTargets& targets) {
    return EmitJoinedRow(core, select, output, targets);
  };
  return EmitJoinedSourceRows(core, consume, false,
                              may_stop ? output.final_completion : std::nullopt, core.relation,
                              ordered != nullptr ? ordered->top_n : std::nullopt);
}

LoweringResult<void> PlanLowerer::EmitJoinedAggregateInput(const StreamingCorePlan& core) {
  if (global_aggregate_query_) {
    if (auto opened = OpenGlobalAggregates(); !opened.has_value()) {
      return opened;
    }
  } else {
    if (auto constants = PrepareGroupedAggregateConstants(); !constants.has_value()) {
      return constants;
    }
    if (auto initialized = lowering_internal::EmitGroupedAggregateInitialization(
            MakeGroupedAggregateInput(), *this);
        !initialized.has_value()) {
      return initialized;
    }
  }
  auto consume = [&](const JoinedRowTargets&) -> LoweringResult<void> {
    if (global_aggregate_query_) {
      return StepGlobalAggregates();
    }
    return lowering_internal::EmitGroupedAggregateRow(MakeGroupedAggregateInput(), *this);
  };
  if (auto rows = EmitJoinedSourceRows(core, consume, false, std::nullopt, std::nullopt);
      !rows.has_value()) {
    return rows;
  }
  if (global_aggregate_query_) {
    return EmitGlobalAggregateCompletion();
  }
  return lowering_internal::EmitGroupedAggregateCompletion(MakeGroupedAggregateInput(), *this);
}

LoweringResult<void> PlanLowerer::EmitStreamingCursorCore(const StreamingCorePlan& core,
                                                          const BoundSelectCore& select,
                                                          Label final_completion) {
  if (!core.cursor.has_value()) {
    return std::unexpected(InternalFailure("streaming table core has no cursor"));
  }
  SetStreamingCoreContext(core);
  auto after_core = CreateLabel();
  auto opened_completion = CreateLabel();
  std::optional<Label> positioned_completion;
  std::optional<Label> limit_completion;
  if (!after_core.has_value()) {
    return std::unexpected(after_core.error());
  }
  if (!opened_completion.has_value()) {
    return std::unexpected(opened_completion.error());
  }
  if ((core.rowid_lookup != nullptr && !core.rowid_lookup->in_source.has_value()) ||
      (core.rowid_range != nullptr && RowIdRangeHasEnd(*core.rowid_range))) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    positioned_completion = *label;
  }
  if (HasLimit()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    limit_completion = *label;
  }
  if (auto guards = EmitStreamingGuards(core, *after_core); !guards.has_value()) {
    return guards;
  }
  if (core.relation.has_value()) {
    if (auto opened = Append(OpenRelationInstruction{.relation = *core.relation});
        !opened.has_value()) {
      return opened;
    }
  }
  const auto consume = [&](Label advance) -> LoweringResult<void> {
    if (auto filters = EmitStreamingFilters(core, advance); !filters.has_value()) {
      return filters;
    }
    if (!core.relation.has_value()) {
      if (auto offset = EmitOffset(advance); !offset.has_value()) {
        return offset;
      }
    }
    if (auto projected = EmitStreamingProjection(select); !projected.has_value()) {
      return projected;
    }
    if (auto membership = EmitStreamingMembership(core, advance); !membership.has_value()) {
      return membership;
    }
    const Label row_limit_completion =
        limit_completion.has_value() ? *limit_completion : final_completion;
    return EmitStreamingResult(advance, row_limit_completion, core.relation.has_value());
  };
  if (auto rows = EmitStreamingCursorRows(core, *opened_completion, positioned_completion,
                                          std::nullopt, consume);
      !rows.has_value()) {
    return rows;
  }
  if (auto bound = BindLabel(*opened_completion); !bound.has_value()) {
    return bound;
  }
  if (auto closed = EmitStreamingClose(core, true); !closed.has_value()) {
    return closed;
  }
  if (auto jumped = EmitJump(*after_core); !jumped.has_value()) {
    return jumped;
  }
  if (positioned_completion.has_value()) {
    if (auto bound = BindLabel(*positioned_completion); !bound.has_value()) {
      return bound;
    }
    if (auto closed = EmitStreamingClose(core, true); !closed.has_value()) {
      return closed;
    }
    if (auto jumped = EmitJump(*after_core); !jumped.has_value()) {
      return jumped;
    }
  }
  if (limit_completion.has_value()) {
    if (auto bound = BindLabel(*limit_completion); !bound.has_value()) {
      return bound;
    }
    if (auto closed = EmitStreamingClose(core, true); !closed.has_value()) {
      return closed;
    }
    if (auto jumped = EmitJump(final_completion); !jumped.has_value()) {
      return jumped;
    }
  }
  return BindLabel(*after_core);
}

LoweringResult<void> PlanLowerer::EmitStreamingEmptyCore(const StreamingCorePlan& core) {
  SetStreamingCoreContext(core);
  auto completion = CreateLabel();
  if (!completion.has_value()) {
    return std::unexpected(completion.error());
  }
  if (auto guards = EmitStreamingGuards(core, *completion); !guards.has_value()) {
    return guards;
  }
  return BindLabel(*completion);
}

LoweringResult<void> PlanLowerer::EmitStreamingSingleCore(const StreamingCorePlan& core,
                                                          const BoundSelectCore& select,
                                                          Label final_completion) {
  if (core.join != nullptr) {
    return EmitJoinedCore(core, select,
                          SelectOutputContext{
                              .sink = StreamingOutputSink{},
                              .core = &core,
                              .final_completion = final_completion,
                          });
  }
  SetStreamingCoreContext(core);
  auto after_core = CreateLabel();
  auto opened_completion = CreateLabel();
  std::optional<Label> limit_completion;
  if (!after_core.has_value()) {
    return std::unexpected(after_core.error());
  }
  if (!opened_completion.has_value()) {
    return std::unexpected(opened_completion.error());
  }
  if (HasLimit() && core.relation.has_value()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    limit_completion = *label;
  }
  if (auto guards = EmitStreamingGuards(core, *after_core); !guards.has_value()) {
    return guards;
  }
  if (core.relation.has_value()) {
    if (auto opened = Append(OpenRelationInstruction{.relation = *core.relation});
        !opened.has_value()) {
      return opened;
    }
  }
  if (auto filters = EmitStreamingFilters(core, *opened_completion); !filters.has_value()) {
    return filters;
  }
  if (!core.relation.has_value()) {
    if (auto offset = EmitOffset(*opened_completion); !offset.has_value()) {
      return offset;
    }
  }
  if (auto projected = EmitStreamingProjection(select); !projected.has_value()) {
    return projected;
  }
  if (auto membership = EmitStreamingMembership(core, *opened_completion);
      !membership.has_value()) {
    return membership;
  }
  const Label row_limit_completion =
      limit_completion.has_value() ? *limit_completion : final_completion;
  if (auto result =
          EmitStreamingResult(*opened_completion, row_limit_completion, core.relation.has_value());
      !result.has_value()) {
    return result;
  }
  if (auto bound = BindLabel(*opened_completion); !bound.has_value()) {
    return bound;
  }
  if (auto closed = EmitStreamingClose(core, false); !closed.has_value()) {
    return closed;
  }
  if (auto jumped = EmitJump(*after_core); !jumped.has_value()) {
    return jumped;
  }
  if (limit_completion.has_value()) {
    if (auto bound = BindLabel(*limit_completion); !bound.has_value()) {
      return bound;
    }
    if (auto closed = EmitStreamingClose(core, false); !closed.has_value()) {
      return closed;
    }
    if (auto jumped = EmitJump(final_completion); !jumped.has_value()) {
      return jumped;
    }
  }
  return BindLabel(*after_core);
}

LoweringResult<void> PlanLowerer::EmitValuesExpression(BoundExpressionId id, RegisterId destination,
                                                       BoundValuesEvaluationSchedule schedule,
                                                       SelectOutputMode output_mode) {
  const RestoreConstantFactoring restore{
      .mode = statement_.constant_factoring,
      .previous = std::exchange(statement_.constant_factoring,
                                schedule == BoundValuesEvaluationSchedule::ProducerEager
                                    ? ConstantFactoring::Enabled
                                    : statement_.constant_factoring),
  };
  const auto& payload = Expression(id).payload;
  const bool leaf = std::holds_alternative<BoundLiteralExpression>(payload) ||
                    std::holds_alternative<BoundLiteralTokenExpression>(payload) ||
                    std::holds_alternative<BoundParameterExpression>(payload);
  if (schedule == BoundValuesEvaluationSchedule::ProducerEager &&
      statement_.has_function_once_candidates && !leaf) {
    if (!statement_.original_values_once.has_value()) {
      const BoundSelect* owner = QueryOwner();
      if (owner == nullptr) {
        return std::unexpected(InternalFailure("original VALUES generation has no bound owner"));
      }
      auto& definitions = statement_.original_values_once.emplace();
      for (const auto& root : owner->native_values_generation_roots()) {
        if (root.expression.value() >= expressions_.size()) {
          return std::unexpected(InternalFailure("original VALUES expression identity is invalid"));
        }
        const auto inserted =
            definitions.emplace(root.expression, OriginalValuesOnceDefinition{.root = &root});
        if (!inserted.second) {
          return std::unexpected(
              InternalFailure("original VALUES expression identity is ambiguous"));
        }
      }
    }
    const auto found = statement_.original_values_once->find(id);
    if (found == statement_.original_values_once->end()) {
      return std::unexpected(InternalFailure("eager VALUES root has no original definition"));
    }
    auto& definition = found->second;
    auto emitted =
        EmitOnceGeneration(definition.sites, definition.emitted, OnceEmissionForm::Callable,
                           [&] { return EmitExpression(id, destination); });
    if (!emitted.has_value()) {
      return emitted;
    }
    definition.emitted = true;
    return {};
  }
  return schedule == BoundValuesEvaluationSchedule::ProducerEager
             ? EmitExpression(id, destination)
             : EmitProjectionValue(id, destination, output_mode);
}

LoweringResult<void> PlanLowerer::EmitStreamingValuesCore(const BoundValuesCore& values,
                                                          Label final_completion) {
  read_registers_->cursor.reset();
  filter_ = nullptr;
  projection_ = nullptr;
  distinct_ = nullptr;
  read_registers_->distinct_relation.reset();
  return VisitValuesRows(
      values,
      [&](const std::vector<BoundExpressionId>& row,
          BoundValuesEvaluationSchedule schedule) -> LoweringResult<void> {
        auto next_row = CreateLabel();
        if (!next_row.has_value()) {
          return std::unexpected(next_row.error());
        }
        if (schedule == BoundValuesEvaluationSchedule::ConsumerFiltered) {
          if (auto offset = EmitOffset(*next_row); !offset.has_value()) {
            return offset;
          }
        }
        for (std::size_t index = 0; index < row.size(); ++index) {
          const RegisterId destination{read_registers_->result_block_first.value() +
                                       static_cast<std::uint32_t>(index)};
          auto emitted = EmitValuesExpression(row[index], destination, schedule);
          if (!emitted.has_value()) {
            return emitted;
          }
        }
        if (schedule == BoundValuesEvaluationSchedule::ProducerEager) {
          if (auto offset = EmitOffset(*next_row); !offset.has_value()) {
            return offset;
          }
        }
        if (auto result = Append(ResultRowInstruction{
                .first = read_registers_->result_block_first,
                .count = static_cast<std::uint32_t>(row.size()),
            });
            !result.has_value()) {
          return result;
        }
        if (HasLimit()) {
          if (auto limited = EmitDistinctLimitAfterRow(DistinctLimitTargets{
                  .advance = *next_row,
                  .completion = final_completion,
              });
              !limited.has_value()) {
            return limited;
          }
        }
        return BindLabel(*next_row);
      });
}

LoweringResult<void> PlanLowerer::EmitAggregateCore(const StreamingCorePlan& core,
                                                    SelectOutputContext output) {
  if (core.aggregate == nullptr || output.core != &core) {
    return std::unexpected(InternalFailure("aggregate core output metadata is invalid"));
  }
  auto after = CreateLabel();
  if (!after.has_value()) {
    return std::unexpected(after.error());
  }
  auto completed = CreateLabel();
  if (!completed.has_value()) {
    return std::unexpected(completed.error());
  }
  const bool needs_stopped = !output.is_ordered() && HasLimit();
  std::optional<Label> stopped;
  if (needs_stopped) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    stopped = *label;
  }
  if (auto context = SetStreamingAggregateCoreContext(core); !context.has_value()) {
    return context;
  }
  read_registers_->active_aggregate_output = ActiveAggregateOutput{
      .output = output,
      .stopped = stopped.value_or(*after),
      .completion = *completed,
  };

  const auto close_relation = [&]() -> LoweringResult<void> {
    if (!core.relation.has_value()) {
      return {};
    }
    return Append(CloseRelationInstruction{.relation = *core.relation});
  };
  if (core.relation.has_value()) {
    if (auto opened = Append(OpenRelationInstruction{.relation = *core.relation});
        !opened.has_value()) {
      return opened;
    }
  }
  LoweringResult<void> emitted = core.join != nullptr ? EmitJoinedAggregateInput(core)
                                 : aggregate_program_->group_by.empty()
                                     ? EmitGlobalAggregatePlan()
                                     : EmitGroupedAggregatePlan();
  if (!emitted.has_value()) {
    return emitted;
  }
  if (auto bound = BindLabel(*completed); !bound.has_value()) {
    return bound;
  }
  if (auto closed = close_relation(); !closed.has_value()) {
    return closed;
  }
  if (stopped.has_value()) {
    if (auto jumped = EmitJump(*after); !jumped.has_value()) {
      return jumped;
    }
  }
  if (stopped.has_value()) {
    if (auto bound = BindLabel(*stopped); !bound.has_value()) {
      return bound;
    }
    if (auto closed = close_relation(); !closed.has_value()) {
      return closed;
    }
    if (output.final_completion.has_value()) {
      if (auto jumped = EmitJump(*output.final_completion); !jumped.has_value()) {
        return jumped;
      }
    } else if (auto jumped = EmitJump(*after); !jumped.has_value()) {
      return jumped;
    }
  }
  if (auto bound = BindLabel(*after); !bound.has_value()) {
    return bound;
  }
  read_registers_->active_aggregate_output.reset();
  ClearStreamingAggregateContext();
  return {};
}

LoweringResult<void> PlanLowerer::EmitStreamingCore(const StreamingCorePlan& core,
                                                    Label completion) {
  if (const auto* values = std::get_if<BoundValuesCore>(core.bound); values != nullptr) {
    return EmitStreamingValuesCore(*values, completion);
  }
  const auto& select = std::get<BoundSelectCore>(*core.bound);
  if (core.aggregate != nullptr) {
    return EmitAggregateCore(core, SelectOutputContext{
                                       .sink = StreamingOutputSink{},
                                       .core = &core,
                                       .final_completion = completion,
                                   });
  }
  if (core.empty != nullptr) {
    return EmitStreamingEmptyCore(core);
  }
  if (core.table_scan != nullptr || core.rowid_lookup != nullptr || core.rowid_range != nullptr ||
      core.index_scan != nullptr) {
    return EmitStreamingCursorCore(core, select, completion);
  }
  return EmitStreamingSingleCore(core, select, completion);
}

LoweringResult<void> PlanLowerer::EmitStreamingPlan() {
  if (!streaming_query_ || streaming_cores_.empty()) {
    return std::unexpected(InternalFailure("streaming query emission has no cores"));
  }
  if (ephemeral_set_compound_ != nullptr) {
    return EmitEphemeralSetCompound();
  }
  auto completion = CreateLabel();
  if (!completion.has_value()) {
    return std::unexpected(completion.error());
  }
  if (auto limit = EmitLimitInitialization(*completion); !limit.has_value()) {
    return limit;
  }
  for (const StreamingCorePlan& core : streaming_cores_) {
    if (auto emitted = EmitStreamingCore(core, *completion); !emitted.has_value()) {
      return emitted;
    }
  }
  if (auto bound = BindLabel(*completion); !bound.has_value()) {
    return bound;
  }
  return Append(HaltInstruction{});
}

}  // namespace modern_sqlite::lowering_detail
