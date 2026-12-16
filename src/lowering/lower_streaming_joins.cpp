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
    return std::unexpected(std::move(inserted.error()));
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

bool PlanLowerer::CanUseHashJoinMode(const PhysicalAutomaticIndexNode& automatic) const {
  if (automatic.direction != PhysicalScanDirection::Forward || automatic.equalities.empty()) {
    return false;
  }
  for (const PhysicalIndexEquality& equality : automatic.equalities) {
    if (equality.in_source.has_value()) {
      return false;
    }
    if (!EqualAsciiCaseInsensitive(equality.collation_name, "BINARY") &&
        !EqualAsciiCaseInsensitive(equality.collation_name, "NOCASE") &&
        !EqualAsciiCaseInsensitive(equality.collation_name, "RTRIM")) {
      return false;
    }
  }
  return true;
}

LoweringResult<void> PlanLowerer::AddAutomaticIndexDescriptors(
    JoinedSourcePlan& source, const PhysicalAutomaticIndexNode& automatic) {
  if (automatic.source_kind == BoundSourceKind::Subquery) {
    if (!automatic.subquery.has_value() || !CanUseHashJoinMode(automatic) ||
        automatic.equalities.empty() || active_source_column_count_ == 0U ||
        active_source_column_begin_ > bound_select_->source_columns().size() ||
        active_source_column_count_ >
            bound_select_->source_columns().size() - active_source_column_begin_) {
      return std::unexpected(InternalFailure("subquery automatic hash-join shape is invalid"));
    }
    const std::size_t field_count = automatic.equalities.size() + automatic.covering_columns.size();
    if (field_count > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(InternalFailure("subquery automatic hash-join exceeds field limit"));
    }
    const auto active_columns = bound_select_->source_columns().subspan(
        active_source_column_begin_, active_source_column_count_);
    HashJoinDescriptor hj{
        .key_columns = {},
        .key_reject_null = {},
        .payload_field_count = static_cast<std::uint32_t>(automatic.covering_columns.size()),
    };
    hj.key_columns.reserve(automatic.equalities.size());
    hj.key_reject_null.reserve(automatic.equalities.size());
    for (const PhysicalIndexEquality& equality : automatic.equalities) {
      if (equality.column.value >= active_source_column_count_) {
        return std::unexpected(InternalFailure("subquery automatic key column out of bounds"));
      }
      auto collation = SymbolForName(equality.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      hj.key_columns.push_back(OrderingColumnMetadata{
          .collation = *collation,
          .order = BytecodeSortOrder::Ascending,
          .null_placement = BytecodeNullPlacement::First,
      });
      hj.key_reject_null.push_back(equality.reject_null ? std::uint8_t{1U} : std::uint8_t{0U});
    }
    std::vector<std::optional<std::uint32_t>> field_by_column(active_source_column_count_);
    for (std::size_t p = 0; p < automatic.covering_columns.size(); ++p) {
      const ColumnId col = automatic.covering_columns[p];
      if (col.value >= active_source_column_count_) {
        return std::unexpected(InternalFailure("subquery automatic covering column out of bounds"));
      }
      if (!field_by_column[col.value].has_value()) {
        field_by_column[col.value] = static_cast<std::uint32_t>(automatic.equalities.size() + p);
      }
    }
    for (std::size_t k = 0; k < automatic.equalities.size(); ++k) {
      const PhysicalIndexEquality& equality = automatic.equalities[k];
      if (equality.build_key_affinity == TypeAffinity::None &&
          !field_by_column[equality.column.value].has_value()) {
        field_by_column[equality.column.value] = static_cast<std::uint32_t>(k);
      }
    }
    for (std::size_t c = 0; c < active_source_column_count_; ++c) {
      const std::size_t source_index = active_source_column_begin_ + c;
      const auto field = field_by_column[c];
      source_cursor_fields_[source_index] =
          field.has_value() ? std::optional{CursorFieldId{*field}} : std::nullopt;
      source_field_real_affinity_[source_index] =
          active_columns[c].affinity == TypeAffinity::Real ? std::uint8_t{1U} : std::uint8_t{0U};
    }
    auto added_hj = ConvertProgramResult(AssumeValue(builder_).AddHashJoin(std::move(hj)),
                                         "unable to add subquery automatic hash-join descriptor");
    if (!added_hj.has_value()) {
      return std::unexpected(std::move(added_hj.error()));
    }
    if (automatic.subquery->value() == 0U ||
        automatic.subquery->value() >= bound_select_->owner().query_count()) {
      return std::unexpected(InternalFailure("subquery automatic hash-join query id out of range"));
    }
    const BoundQuery& subq = bound_select_->owner().query(*automatic.subquery);
    if (subq.recursive == nullptr && subq.window == nullptr) {
      // Direct-to-HashJoin streaming build: zero intermediate EphemeralTable!
      source.hash_join = *added_hj;
      source.hash_join_subquery = *automatic.subquery;
      source.construction_cursor.reset();
      source.cursor.reset();
      return PublishSourceHashJoin(automatic.source, *added_hj, std::nullopt);
    }
    // Window / recursive subqueries materialize into an EphemeralTable scanned into BuildHashJoin.
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(std::move(binary.error()));
    }
    OrderingRecordDescriptor relation_desc{
        .field_count = static_cast<std::uint32_t>(active_source_column_count_),
        .key_field_count = 1U,
        .key_columns = {OrderingColumnMetadata{.collation = *binary}},
        .relation_purpose = RelationPurpose::Materialized,
    };
    auto mat_rel =
        ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(relation_desc)),
                             "unable to add subquery hash-join materialization relation");
    if (!mat_rel.has_value()) {
      return std::unexpected(std::move(mat_rel.error()));
    }
    ReadCursorDescriptor construction{
        .root_page = RootPageNumber(0),
        .storage = CursorStorageKind::EphemeralTable,
        .record_field_count = static_cast<std::uint32_t>(active_source_column_count_ + 1U),
        .fields = {},
        .index_columns = {},
        .relation = *mat_rel,
    };
    construction.fields.reserve(field_count);
    for (const PhysicalIndexEquality& equality : automatic.equalities) {
      construction.fields.push_back(CursorFieldSource{
          .kind = CursorFieldSourceKind::RecordField,
          .record_field = static_cast<std::uint32_t>(equality.column.value + 1U),
      });
    }
    for (const ColumnId col : automatic.covering_columns) {
      construction.fields.push_back(CursorFieldSource{
          .kind = CursorFieldSourceKind::RecordField,
          .record_field = static_cast<std::uint32_t>(col.value + 1U),
      });
    }
    auto build_cursor =
        ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(construction)),
                             "unable to add subquery hash-join construction cursor");
    if (!build_cursor.has_value()) {
      return std::unexpected(std::move(build_cursor.error()));
    }
    materialized_cursors_.push_back(MaterializedCursorBinding{
        .cursor = *build_cursor,
        .relation = *mat_rel,
        .query = *automatic.subquery,
    });
    source.hash_join = *added_hj;
    source.hash_join_subquery.reset();
    source.construction_cursor = *build_cursor;
    source.cursor.reset();
    return PublishSourceHashJoin(automatic.source, *added_hj, std::nullopt);
  }
  const CatalogSnapshot& catalog = *bound_select_->catalog();
  if (!automatic.table.has_value() || automatic.table->value >= catalog.tables().size()) {
    return std::unexpected(InternalFailure("automatic index table is invalid"));
  }
  const CatalogTable& table = catalog.table(*automatic.table);
  const std::size_t key_cols = automatic.range.has_value() ? 1U : automatic.equalities.size();
  const std::size_t field_count = key_cols + automatic.covering_columns.size() + 1U;
  if (table.without_rowid || table.root_page != automatic.table_root_page ||
      (automatic.equalities.empty() && !automatic.range.has_value()) ||
      table.columns.size() > std::numeric_limits<std::uint32_t>::max() ||
      field_count > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("automatic index record shape is invalid"));
  }
  if (CanUseHashJoinMode(automatic)) {
    ReadCursorDescriptor construction{
        .root_page = RootPageNumber(table.root_page.value),
        .storage = CursorStorageKind::RowIdTable,
        .record_field_count = table.stored_column_count,
        .fields = {},
        .index_columns = {},
        .database_index = table.database_index,
    };
    HashJoinDescriptor hj{
        .key_columns = {},
        .key_reject_null = {},
        .payload_field_count = static_cast<std::uint32_t>(automatic.covering_columns.size() + 1U),
    };
    construction.fields.reserve(field_count);
    hj.key_columns.reserve(automatic.equalities.size());
    hj.key_reject_null.reserve(automatic.equalities.size());
    std::vector<std::optional<std::uint32_t>> field_by_column(table.columns.size());
    const auto add_build_column = [&](ColumnId column) -> LoweringResult<void> {
      auto field = CatalogFieldSource(table, column);
      if (!field.has_value()) {
        return std::unexpected(std::move(field.error()));
      }
      const auto position = static_cast<std::uint32_t>(construction.fields.size());
      construction.fields.push_back(*field);
      if (!field_by_column[column.value].has_value()) {
        field_by_column[column.value] = position;
      }
      return {};
    };
    for (const PhysicalIndexEquality& equality : automatic.equalities) {
      auto collation = SymbolForName(equality.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      if (auto added = add_build_column(equality.column); !added.has_value()) {
        return added;
      }
      hj.key_columns.push_back(OrderingColumnMetadata{
          .collation = *collation,
          .order = BytecodeSortOrder::Ascending,
          .null_placement = BytecodeNullPlacement::First,
      });
      hj.key_reject_null.push_back(equality.reject_null ? std::uint8_t{1U} : std::uint8_t{0U});
    }
    for (const ColumnId column : automatic.covering_columns) {
      if (auto added = add_build_column(column); !added.has_value()) {
        return added;
      }
    }
    const CursorFieldId rowid_field{static_cast<std::uint32_t>(field_count - 1U)};
    construction.fields.push_back(
        CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0});
    auto added_hj = ConvertProgramResult(AssumeValue(builder_).AddHashJoin(std::move(hj)),
                                         "unable to add automatic hash-join descriptor");
    if (!added_hj.has_value()) {
      return std::unexpected(std::move(added_hj.error()));
    }
    auto build_cursor =
        ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(construction)),
                             "unable to add automatic hash-join construction cursor");
    if (!build_cursor.has_value()) {
      return std::unexpected(std::move(build_cursor.error()));
    }
    source.hash_join = *added_hj;
    source.construction_cursor = *build_cursor;
    source.cursor.reset();
    if (auto mapped =
            MapCoveringSourceFields(automatic.source, table, field_by_column, rowid_field);
        !mapped.has_value()) {
      return mapped;
    }
    return PublishSourceHashJoin(automatic.source, *added_hj, rowid_field);
  }
  ReadCursorDescriptor construction{
      .root_page = RootPageNumber(table.root_page.value),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = table.stored_column_count,
      .fields = {},
      .index_columns = {},
      .database_index = table.database_index,
  };
  OrderingRecordDescriptor relation{
      .field_count = static_cast<std::uint32_t>(field_count),
      .key_field_count = static_cast<std::uint32_t>(field_count),
      .key_columns = {},
      .relation_purpose =
          automatic.range.has_value() ? RelationPurpose::OrderedLookup : RelationPurpose::Lookup,
  };
  ReadCursorDescriptor view{
      .root_page = RootPageNumber(0),
      .storage = CursorStorageKind::EphemeralIndex,
      .record_field_count = static_cast<std::uint32_t>(field_count),
      .fields = {},
      .index_columns = {},
  };
  construction.fields.reserve(field_count);
  relation.key_columns.reserve(field_count);
  view.fields.reserve(field_count);
  std::vector<std::optional<std::uint32_t>> field_by_column(table.columns.size());
  const BytecodeSortOrder tail_order = automatic.direction == PhysicalScanDirection::Reverse
                                           ? BytecodeSortOrder::Descending
                                           : BytecodeSortOrder::Ascending;
  const BytecodeNullPlacement tail_nulls = automatic.direction == PhysicalScanDirection::Reverse
                                               ? BytecodeNullPlacement::Last
                                               : BytecodeNullPlacement::First;
  const auto add_column = [&](ColumnId column, SymbolId collation, BytecodeSortOrder order,
                              BytecodeNullPlacement null_placement) -> LoweringResult<void> {
    auto field = CatalogFieldSource(table, column);
    if (!field.has_value()) {
      return std::unexpected(std::move(field.error()));
    }
    const auto position = static_cast<std::uint32_t>(construction.fields.size());
    construction.fields.push_back(*field);
    view.fields.push_back(
        CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = position});
    relation.key_columns.push_back(OrderingColumnMetadata{
        .collation = collation,
        .order = order,
        .null_placement = null_placement,
    });
    if (!field_by_column[column.value].has_value()) {
      field_by_column[column.value] = position;
    }
    return {};
  };
  if (automatic.range.has_value()) {
    auto collation = SymbolForName(automatic.range->collation_name);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    if (auto added = add_column(automatic.range->column, *collation, BytecodeSortOrder::Ascending,
                                BytecodeNullPlacement::First);
        !added.has_value()) {
      return added;
    }
  } else {
    for (const PhysicalIndexEquality& equality : automatic.equalities) {
      auto collation = SymbolForName(equality.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      if (auto added = add_column(equality.column, *collation, BytecodeSortOrder::Ascending,
                                  BytecodeNullPlacement::First);
          !added.has_value()) {
        return added;
      }
    }
  }
  auto binary = SymbolForName("BINARY");
  if (!binary.has_value()) {
    return std::unexpected(std::move(binary.error()));
  }
  for (const ColumnId column : automatic.covering_columns) {
    if (auto added = add_column(column, *binary, tail_order, tail_nulls); !added.has_value()) {
      return added;
    }
  }
  const CursorFieldId rowid_field{static_cast<std::uint32_t>(field_count - 1U)};
  construction.fields.push_back(
      CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0});
  view.fields.push_back(CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                          .record_field = rowid_field.value()});
  relation.key_columns.push_back(OrderingColumnMetadata{
      .collation = *binary,
      .order = tail_order,
      .null_placement = tail_nulls,
  });
  auto owner = ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(relation)),
                                    "unable to add automatic lookup relation");
  if (!owner.has_value()) {
    return std::unexpected(std::move(owner.error()));
  }
  view.relation = *owner;
  auto build_cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(construction)),
                                           "unable to add automatic index construction cursor");
  if (!build_cursor.has_value()) {
    return std::unexpected(std::move(build_cursor.error()));
  }
  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(view)),
                                     "unable to add automatic index view");
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  source.automatic_relation = *owner;
  source.construction_cursor = *build_cursor;
  source.cursor = *cursor;
  if (auto mapped = MapCoveringSourceFields(automatic.source, table, field_by_column, rowid_field);
      !mapped.has_value()) {
    return mapped;
  }
  return PublishSourceCursor(automatic.source, *cursor, rowid_field);
}

LoweringResult<void> PlanLowerer::EmitAutomaticIndexBuild(
    const JoinedSourcePlan& source, const PhysicalAutomaticIndexNode& automatic) {
  if (source.hash_join_subquery.has_value()) {
    if (!source.hash_join.has_value() || !source.construction_record_first.has_value() ||
        source.declaration == nullptr) {
      return std::unexpected(
          InternalFailure("direct subquery hash-join build resources are incomplete"));
    }
    const BoundQueryId subq = *source.hash_join_subquery;
    if (subq.value() == 0U || subq.value() > statement_.query_frames.size()) {
      return std::unexpected(InternalFailure("direct subquery hash-join has invalid query frame"));
    }
    const HashJoinBuildTarget target{
        .parent = this,
        .automatic = &automatic,
        .hash_join = *source.hash_join,
        .record_first = *source.construction_record_first,
        .source_column_begin = source.declaration->source_column_begin,
        .source_column_count = source.declaration->source_column_count,
    };
    if (auto populated =
            statement_.query_frames[subq.value() - 1U]->EmitHashJoinBuildQuery(*this, target);
        !populated.has_value()) {
      return populated;
    }
    return Append(SealHashJoinInstruction{.hash_join = *source.hash_join});
  }
  if (!source.construction_cursor.has_value() || !source.construction_record_first.has_value() ||
      (!source.automatic_relation.has_value() && !source.hash_join.has_value())) {
    return std::unexpected(
        InternalFailure("automatic index construction resources are incomplete"));
  }
  const CursorId cursor = *source.construction_cursor;
  const RegisterId first = *source.construction_record_first;
  auto row = CreateLabel();
  auto advance = CreateLabel();
  auto done = CreateLabel();
  if (!row.has_value()) {
    return std::unexpected(std::move(row.error()));
  }
  if (!advance.has_value()) {
    return std::unexpected(std::move(advance.error()));
  }
  if (!done.has_value()) {
    return std::unexpected(std::move(done.error()));
  }
  if (auto opened = Append(OpenReadCursorInstruction{.cursor = cursor}); !opened.has_value()) {
    return opened;
  }
  auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewind(cursor, *done),
                                      "unable to position automatic index construction");
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
  }
  if (auto bound = BindLabel(*row); !bound.has_value()) {
    return bound;
  }
  if (!automatic.construction_predicates.empty()) {
    auto binding = SourceCursor(automatic.source);
    if (!binding.has_value()) {
      return std::unexpected(std::move(binding.error()));
    }
    auto snapshots = std::exchange(source_snapshot_registers_, {});
    source_cursor_bindings_[automatic.source.value()] =
        SourceCursorBinding{.cursor = cursor, .rowid_field = binding->rowid_field};
    const auto filtered = [&]() -> LoweringResult<void> {
      for (const BoundExpressionId predicate : automatic.construction_predicates) {
        if (auto emitted = EmitAggregatePredicate(
                predicate, *advance, lowering_internal::AggregateExpressionSource::AccessRow);
            !emitted.has_value()) {
          return emitted;
        }
      }
      return {};
    }();
    source_cursor_bindings_[automatic.source.value()] = *binding;
    source_snapshot_registers_ = std::move(snapshots);
    if (!filtered.has_value()) {
      return filtered;
    }
  }
  const bool is_subquery = automatic.source_kind == BoundSourceKind::Subquery;
  const CatalogTable* const table =
      !is_subquery ? &bound_select_->catalog()->table(AssumeValue(automatic.table)) : nullptr;
  const std::size_t col_begin =
      source.declaration != nullptr ? source.declaration->source_column_begin : 0U;
  std::uint32_t field = 0;
  const auto emit_column = [&](ColumnId column,
                               TypeAffinity build_affinity) -> LoweringResult<void> {
    const std::uint32_t position = field++;
    const RegisterId dst{first.value() + position};
    const bool real_affinity =
        table != nullptr ? (table->columns[column.value].affinity == TypeAffinity::Real)
                         : (col_begin + column.value < source_field_real_affinity_.size() &&
                            source_field_real_affinity_[col_begin + column.value] != 0U);
    if (auto read = EmitCursorFieldValue(cursor, CursorFieldId{position}, dst, real_affinity);
        !read.has_value()) {
      return read;
    }
    if (build_affinity != TypeAffinity::None && build_affinity != TypeAffinity::Blob) {
      const TypeAffinity key_affinity =
          build_affinity == TypeAffinity::Real ? TypeAffinity::Numeric : build_affinity;
      return Append(ApplyAffinityInstruction{
          .input = dst,
          .affinity = key_affinity,
          .output = dst,
      });
    }
    return {};
  };
  if (automatic.range.has_value()) {
    if (auto read = emit_column(automatic.range->column, TypeAffinity::None); !read.has_value()) {
      return read;
    }
  } else {
    for (const PhysicalIndexEquality& equality : automatic.equalities) {
      if (auto read = emit_column(equality.column, equality.build_key_affinity);
          !read.has_value()) {
        return read;
      }
    }
  }
  for (const ColumnId column : automatic.covering_columns) {
    if (auto read = emit_column(column, TypeAffinity::None); !read.has_value()) {
      return read;
    }
  }
  std::uint32_t build_value_count = field;
  if (!is_subquery) {
    if (auto rowid =
            EmitCursorFieldValue(cursor, CursorFieldId{field}, RegisterId{first.value() + field});
        !rowid.has_value()) {
      return rowid;
    }
    build_value_count = field + 1U;
  }
  if (source.hash_join.has_value()) {
    if (auto built = Append(BuildHashJoinInstruction{
            .hash_join = *source.hash_join,
            .first_value = first,
            .value_count = build_value_count,
        });
        !built.has_value()) {
      return built;
    }
  } else {
    auto inserted = ConvertProgramResult(AssumeValue(builder_).EmitInsertRelation(
                                             *source.automatic_relation, first, build_value_count,
                                             RelationInsertMode::KeepExisting, *advance),
                                         "unable to insert automatic covering record");
    if (!inserted.has_value()) {
      return std::unexpected(std::move(inserted.error()));
    }
  }
  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  auto next = ConvertProgramResult(AssumeValue(builder_).EmitNext(cursor, *row),
                                   "unable to advance automatic index construction");
  if (!next.has_value()) {
    return std::unexpected(std::move(next.error()));
  }
  if (auto bound = BindLabel(*done); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = cursor}); !closed.has_value()) {
    return closed;
  }
  if (source.hash_join.has_value()) {
    return Append(SealHashJoinInstruction{.hash_join = *source.hash_join});
  }
  return Append(SealRelationInstruction{.relation = *source.automatic_relation});
}

LoweringResult<void> PlanLowerer::OpenJoinedLoop(const StreamingCorePlan& core, std::size_t depth,
                                                 bool always_stops,
                                                 std::span<const RightJoinContinuation> replays,
                                                 std::optional<TopNId> ordered_top_n,
                                                 std::optional<JoinedLoopFrame>& opened) {
  const JoinedSourcePlan& source = core.joined_sources[depth];
  if (source.access == nullptr || (!source.cursor.has_value() && !source.hash_join.has_value())) {
    return std::unexpected(InternalFailure("joined loop has no source cursor"));
  }
  const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&source.access->payload);
  const auto* rowid_range = std::get_if<PhysicalRowIdRangeNode>(&source.access->payload);
  const auto* index_scan = std::get_if<PhysicalIndexScanNode>(&source.access->payload);
  const auto* automatic = std::get_if<PhysicalAutomaticIndexNode>(&source.access->payload);
  const auto* table_scan = std::get_if<PhysicalTableScanNode>(&source.access->payload);
  const bool reverse =
      (index_scan != nullptr && index_scan->direction == PhysicalScanDirection::Reverse) ||
      (rowid_range != nullptr && rowid_range->direction == PhysicalScanDirection::Reverse) ||
      (table_scan != nullptr && table_scan->source_kind != BoundSourceKind::VirtualTable &&
       table_scan->direction == PhysicalScanDirection::Reverse);
  const bool has_inner = depth + 1U < core.joined_sources.size();
  const bool left = source.join != nullptr && SourceJoinPreservesLeft(source.join->join);
  const bool right = source.join != nullptr && SourceJoinPreservesRight(source.join->join);
  const auto replay = std::ranges::find(replays, depth, &RightJoinContinuation::depth);
  if (right && (replay == replays.end() || !source.replay_mode.has_value() ||
                !source.right_matches.has_value() || !source.right_key_first.has_value())) {
    return std::unexpected(InternalFailure("RIGHT source has no replay state"));
  }
  const bool has_on = std::ranges::any_of(core.source_nodes, [&](const PhysicalNode& node) {
    const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
    return join != nullptr && std::ranges::any_of(join->predicates, [&](const auto& predicate) {
             return predicate.source == source.source && !predicate.consumed_by_access;
           });
  });
  const bool has_predicate = core.filter != nullptr &&
                             std::ranges::contains(core.filter->predicate_sources, source.source);
  const bool direct_working_row =
      depth == 0U && !left && !right && recursive_working_row_base_.has_value() &&
      source.declaration != nullptr &&
      source.declaration->kind == BoundSourceKind::RecursiveWorkingTable && table_scan != nullptr;
  const bool can_advance =
      !direct_working_row && (right || has_inner || has_predicate || has_on || !always_stops);
  auto row = CreateLabel();
  auto done = CreateLabel();
  if (!row.has_value()) {
    return std::unexpected(std::move(row.error()));
  }
  if (!done.has_value()) {
    return std::unexpected(std::move(done.error()));
  }
  std::optional<Label> ordered_rejected;
  if (ordered_top_n.has_value() && !has_inner && !right) {
    const auto access = std::ranges::find(read_plan_->core_access_plans(), core.core_index,
                                          &PhysicalCoreAccessPlan::core_index);
    if (access == read_plan_->core_access_plans().end()) {
      return std::unexpected(InternalFailure("joined inner loop has no access publication"));
    }
    if (access->ordered_inner_loop) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      ordered_rejected = *label;
    }
  }
  std::optional<Label> positioned_end;
  std::optional<IndexTraversal> index_traversal;
  std::optional<IndexNullScan> null_scan;
  std::optional<lowering_internal::RowIdTraversal> rowid_traversal;
  if (index_scan != nullptr) {
    auto resolved_traversal = ResolveIndexTraversal(*index_scan, *bound_select_->catalog());
    if (!resolved_traversal.has_value()) {
      return std::unexpected(std::move(resolved_traversal.error()));
    }
    index_traversal = *resolved_traversal;
    if (index_scan->two_pass_null_order || index_scan->like_blob_fallback) {
      auto created = CreateIndexNullScan(*index_traversal, source.index_null_pass,
                                         index_scan->like_blob_fallback);
      if (!created.has_value()) {
        return std::unexpected(std::move(created.error()));
      }
      null_scan = *created;
    }
    if ((index_traversal->has_start_key || index_traversal->has_end_key) &&
        (!source.access_key_first.has_value() || source.access_key_capacity == 0U)) {
      return std::unexpected(InternalFailure("joined index has no retained prefix registers"));
    }
    if (index_traversal->has_end_key && !null_scan.has_value()) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      positioned_end = *label;
    }
  } else if (rowid_range != nullptr) {
    auto resolved = lowering_internal::ResolveRowIdTraversal(*rowid_range);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    rowid_traversal = *resolved;
    if (rowid_traversal->end != nullptr) {
      if (!source.access_key_first.has_value() || source.access_key_capacity != 1U ||
          !read_registers_->rowid_range_end.has_value()) {
        return std::unexpected(InternalFailure("joined rowid range end resources are incomplete"));
      }
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      positioned_end = *label;
    }
  }
  std::optional<Label> published;
  if (right) {
    published = replay->published;
  }
  if (left) {
    if (!source.matched.has_value()) {
      return std::unexpected(InternalFailure("LEFT source has no match register"));
    }
    if (!right) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      published = *label;
    }
    auto zero = EnsureZeroConstant();
    if (!zero.has_value()) {
      return std::unexpected(std::move(zero.error()));
    }
    if (auto initialized =
            Append(LoadConstantInstruction{.constant = *zero, .output = *source.matched});
        !initialized.has_value()) {
      return initialized;
    }
  }
  std::optional<Label> advance;
  if (can_advance) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
    }
    advance = *label;
  }
  const CursorId cursor = source.cursor.value_or(CursorId{0});
  std::uint32_t end_key_count = 0;
  std::optional<Label> in_loop;
  std::optional<Label> in_advance;
  std::optional<Label> in_done_reset;
  if (lookup != nullptr) {
    if (lookup->in_source.has_value()) {
      if (!source.in_relation.has_value() || !source.in_key_register.has_value()) {
        return std::unexpected(InternalFailure("joined rowid IN lookup resources are incomplete"));
      }
      auto loop_lbl = CreateLabel();
      auto adv_lbl = CreateLabel();
      auto reset_lbl = CreateLabel();
      if (!loop_lbl.has_value() || !adv_lbl.has_value() || !reset_lbl.has_value()) {
        return std::unexpected(InternalFailure("unable to create joined rowid IN labels"));
      }
      in_loop = *loop_lbl;
      in_advance = *adv_lbl;
      in_done_reset = *reset_lbl;
      if (auto populated = EmitPopulateInKeyRelation(*source.in_relation, *source.in_key_register,
                                                     *lookup->in_source, true, true);
          !populated.has_value()) {
        return populated;
      }
      auto rewound = ConvertProgramResult(
          AssumeValue(builder_).EmitRewindRelation(*source.in_relation, *in_done_reset),
          "unable to rewind joined rowid IN relation");
      if (!rewound.has_value()) {
        return std::unexpected(std::move(rewound.error()));
      }
      if (auto bound = BindLabel(*in_loop); !bound.has_value()) {
        return bound;
      }
      if (auto read_key = Append(ReadRelationFieldInstruction{
              .relation = *source.in_relation,
              .field = 0,
              .output = *source.in_key_register,
          });
          !read_key.has_value()) {
        return read_key;
      }
      if (auto skipped = EmitJumpIf(*source.in_key_register, JumpCondition::IfNull, *in_advance);
          !skipped.has_value()) {
        return skipped;
      }
      auto sought = ConvertProgramResult(
          AssumeValue(builder_).EmitSeekRowId(cursor, *source.in_key_register, *in_advance),
          "unable to position joined rowid IN lookup");
      if (!sought.has_value()) {
        return std::unexpected(std::move(sought.error()));
      }
    } else {
      auto key = EmitRowIdLookupKey(lookup->key);
      if (!key.has_value()) {
        return std::unexpected(std::move(key.error()));
      }
      auto sought = ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(cursor, *key, *done),
                                         "unable to position joined rowid lookup");
      if (!sought.has_value()) {
        return std::unexpected(std::move(sought.error()));
      }
    }
  } else if (rowid_range != nullptr) {
    const auto& traversal = AssumeValue(rowid_traversal);
    if (traversal.start != nullptr) {
      auto key = EmitExpressionAtHome(traversal.start->key);
      if (!key.has_value()) {
        return std::unexpected(std::move(key.error()));
      }
      auto sought = ConvertProgramResult(
          AssumeValue(builder_).EmitSeekRowId(cursor, *key, *done, traversal.start_mode),
          "unable to position joined rowid range");
      if (!sought.has_value()) {
        return std::unexpected(std::move(sought.error()));
      }
    } else {
      auto rewound = ConvertProgramResult(reverse ? AssumeValue(builder_).EmitLast(cursor, *done)
                                                  : AssumeValue(builder_).EmitRewind(cursor, *done),
                                          "unable to position joined rowid range");
      if (!rewound.has_value()) {
        return std::unexpected(std::move(rewound.error()));
      }
    }
    if (traversal.end != nullptr) {
      if (auto emitted = EmitExpression(traversal.end->key, AssumeValue(source.access_key_first));
          !emitted.has_value()) {
        return emitted;
      }
    }
  } else if (automatic != nullptr) {
    if ((!source.automatic_relation.has_value() && !source.hash_join.has_value()) ||
        !source.access_key_first.has_value() || source.access_key_capacity == 0U) {
      return std::unexpected(InternalFailure("automatic lookup resources are incomplete"));
    }
    auto check = CreateLabel();
    auto ready = CreateLabel();
    if (!check.has_value()) {
      return std::unexpected(std::move(check.error()));
    }
    if (!ready.has_value()) {
      return std::unexpected(std::move(ready.error()));
    }
    if (auto bound = BindLabel(*check); !bound.has_value()) {
      return bound;
    }
    auto checked = source.hash_join.has_value()
                       ? ConvertProgramResult(AssumeValue(builder_).EmitCheckHashJoin(
                                                  *source.hash_join, *ready, *done),
                                              "unable to check automatic hash-join readiness")
                       : ConvertProgramResult(AssumeValue(builder_).EmitCheckRelationLookup(
                                                  *source.automatic_relation, *ready, *done),
                                              "unable to check automatic lookup readiness");
    if (!checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
    }
    if (auto built = EmitAutomaticIndexBuild(source, *automatic); !built.has_value()) {
      return built;
    }
    if (auto repeated = EmitJump(*check); !repeated.has_value()) {
      return repeated;
    }
    if (auto bound = BindLabel(*ready); !bound.has_value()) {
      return bound;
    }
    if (automatic->range.has_value()) {
      if (source.access_key_capacity < 2U) {
        return std::unexpected(InternalFailure("automatic range index requires two key registers"));
      }
      const RegisterId lower_reg = *source.access_key_first;
      const RegisterId upper_reg{lower_reg.value() + 1U};
      if (auto lo = EmitExpression(automatic->range->lower_bound.key, lower_reg); !lo.has_value()) {
        return lo;
      }
      if (auto lo_null = EmitJumpIf(lower_reg, JumpCondition::IfNull, *done);
          !lo_null.has_value()) {
        return lo_null;
      }
      if (auto hi = EmitExpression(automatic->range->upper_bound.key, upper_reg); !hi.has_value()) {
        return hi;
      }
      if (auto hi_null = EmitJumpIf(upper_reg, JumpCondition::IfNull, *done);
          !hi_null.has_value()) {
        return hi_null;
      }
      const auto apply_bound_affinity = [&](RegisterId reg,
                                            TypeAffinity probe_aff) -> LoweringResult<void> {
        if (probe_aff == TypeAffinity::None || probe_aff == TypeAffinity::Blob) {
          return {};
        }
        const TypeAffinity key_aff =
            probe_aff == TypeAffinity::Real ? TypeAffinity::Numeric : probe_aff;
        return Append(ApplyAffinityInstruction{.input = reg, .affinity = key_aff, .output = reg});
      };
      if (auto a1 = apply_bound_affinity(lower_reg, automatic->range->lower_bound.probe_affinity);
          !a1.has_value()) {
        return a1;
      }
      if (auto a2 = apply_bound_affinity(upper_reg, automatic->range->upper_bound.probe_affinity);
          !a2.has_value()) {
        return a2;
      }
      auto sought = ConvertProgramResult(
          AssumeValue(builder_).EmitSeekIndex(cursor, lower_reg, 1U, *done,
                                              automatic->range->lower_bound.inclusive
                                                  ? IndexSeekMode::GreaterOrEqual
                                                  : IndexSeekMode::Greater),
          "unable to position automatic range lookup");
      if (!sought.has_value()) {
        return std::unexpected(std::move(sought.error()));
      }
    } else {
      if (auto keys = EmitIndexEqualityExpressions(automatic->equalities, *done);
          !keys.has_value()) {
        return keys;
      }
      auto count = EmitIndexKeyBlock(automatic->equalities, nullptr, {}, *source.access_key_first,
                                     source.access_key_capacity);
      if (!count.has_value()) {
        return std::unexpected(std::move(count.error()));
      }
      auto sought = source.hash_join.has_value()
                        ? ConvertProgramResult(
                              AssumeValue(builder_).EmitProbeHashJoin(
                                  *source.hash_join, *source.access_key_first, *count, *done),
                              "unable to probe automatic hash-join")
                        : ConvertProgramResult(AssumeValue(builder_).EmitSeekRelationPrefix(
                                                   cursor, *source.access_key_first, *count, *done),
                                               "unable to position automatic lookup");
      if (!sought.has_value()) {
        return std::unexpected(std::move(sought.error()));
      }
    }
  } else if (index_scan != nullptr) {
    const IndexTraversal& traversal = AssumeValue(index_traversal);
    const PhysicalInKeySource* in_source = nullptr;
    for (const PhysicalIndexEquality& equality : index_scan->equalities) {
      if (equality.in_source.has_value()) {
        in_source = &*equality.in_source;
        break;
      }
    }
    if (auto keys = EmitIndexKeyExpressions(*index_scan, traversal, IndexKeyPhase::start, *done);
        !keys.has_value()) {
      return keys;
    }
    if (in_source != nullptr) {
      if (!source.in_relation.has_value() || !source.in_key_register.has_value()) {
        return std::unexpected(InternalFailure("joined index IN scan resources are incomplete"));
      }
      auto loop_lbl = CreateLabel();
      auto adv_lbl = CreateLabel();
      auto reset_lbl = CreateLabel();
      if (!loop_lbl.has_value() || !adv_lbl.has_value() || !reset_lbl.has_value()) {
        return std::unexpected(InternalFailure("unable to create joined index IN labels"));
      }
      in_loop = *loop_lbl;
      in_advance = *adv_lbl;
      in_done_reset = *reset_lbl;
      if (auto populated = EmitPopulateInKeyRelation(*source.in_relation, *source.in_key_register,
                                                     *in_source, false, true);
          !populated.has_value()) {
        return populated;
      }
      auto rewound = ConvertProgramResult(
          AssumeValue(builder_).EmitRewindRelation(*source.in_relation, *in_done_reset),
          "unable to rewind joined index IN relation");
      if (!rewound.has_value()) {
        return std::unexpected(std::move(rewound.error()));
      }
      if (auto bound = BindLabel(*in_loop); !bound.has_value()) {
        return bound;
      }
      if (auto read_key = Append(ReadRelationFieldInstruction{
              .relation = *source.in_relation,
              .field = 0,
              .output = *source.in_key_register,
          });
          !read_key.has_value()) {
        return read_key;
      }
      if (auto skipped = EmitJumpIf(*source.in_key_register, JumpCondition::IfNull, *in_advance);
          !skipped.has_value()) {
        return skipped;
      }
    }
    const Label seek_miss_target = in_advance.value_or(*done);
    std::uint32_t start_key_count = 0;
    if (traversal.has_start_key) {
      const RegisterId first = AssumeValue(source.access_key_first);
      auto count =
          EmitIndexKeyBlock(*index_scan, traversal.start, first, source.access_key_capacity,
                            IndexKeyPhase::start, source.in_key_register);
      if (!count.has_value()) {
        return std::unexpected(std::move(count.error()));
      }
      start_key_count = *count;
      if (null_scan.has_value()) {
        if (auto started = EmitIndexNullScanStart(*index_scan, *null_scan, cursor, first, *count);
            !started.has_value()) {
          return started;
        }
      } else {
        auto sought = ConvertProgramResult(
            EmitIndexTraversalSeek(AssumeValue(builder_), *index_scan, traversal, cursor, first,
                                   *count, seek_miss_target),
            "unable to position joined index prefix");
        if (!sought.has_value()) {
          return std::unexpected(std::move(sought.error()));
        }
      }
    } else {
      auto rewound =
          ConvertProgramResult(reverse ? AssumeValue(builder_).EmitLast(cursor, seek_miss_target)
                                       : AssumeValue(builder_).EmitRewind(cursor, seek_miss_target),
                               "unable to position joined source");
      if (!rewound.has_value()) {
        return std::unexpected(std::move(rewound.error()));
      }
    }
    if (index_scan->like_blob_fallback) {
      end_key_count = start_key_count;
    } else {
      if (auto keys = EmitIndexKeyExpressions(*index_scan, traversal, IndexKeyPhase::end,
                                              seek_miss_target, cursor);
          !keys.has_value()) {
        return keys;
      }
      if (traversal.end.has_range_term()) {
        auto count = EmitIndexKeyBlock(
            *index_scan, traversal.end, AssumeValue(source.access_key_first),
            source.access_key_capacity, IndexKeyPhase::end, source.in_key_register);
        if (!count.has_value()) {
          return std::unexpected(std::move(count.error()));
        }
        end_key_count = *count;
      } else {
        end_key_count = static_cast<std::uint32_t>(index_scan->equalities.size());
      }
    }
  } else if (direct_working_row) {
    // Working row is already in registers at *recursive_working_row_base_; no cursor rewind needed.
  } else if (const auto* joined_scan = std::get_if<PhysicalTableScanNode>(&source.access->payload);
             joined_scan != nullptr && joined_scan->source_kind == BoundSourceKind::VirtualTable) {
    if (!joined_scan->virtual_table.has_value()) {
      return std::unexpected(InternalFailure("joined virtual table scan missing BestIndex plan"));
    }
    if (auto filtered = EmitVirtualTableFilter(cursor, *joined_scan->virtual_table, *done);
        !filtered.has_value()) {
      return filtered;
    }
  } else {
    auto rewound = ConvertProgramResult(reverse ? AssumeValue(builder_).EmitLast(cursor, *done)
                                                : AssumeValue(builder_).EmitRewind(cursor, *done),
                                        "unable to position joined source");
    if (!rewound.has_value()) {
      return std::unexpected(std::move(rewound.error()));
    }
  }
  if (auto bound = BindLabel(*row); !bound.has_value()) {
    return bound;
  }
  if (null_scan.has_value()) {
    if (auto checked = EmitIndexNullScanEndCheck(
            *index_scan, *null_scan, cursor, AssumeValue(source.access_key_first), end_key_count);
        !checked.has_value()) {
      return checked;
    }
  } else if (automatic != nullptr && automatic->range.has_value()) {
    const RegisterId upper_reg{AssumeValue(source.access_key_first).value() + 1U};
    auto checked = ConvertProgramResult(
        AssumeValue(builder_).EmitCheckIndexRange(cursor, upper_reg, 1U, *done,
                                                  automatic->range->upper_bound.inclusive
                                                      ? IndexRangeEndMode::Inclusive
                                                      : IndexRangeEndMode::Exclusive),
        "unable to check automatic range index upper bound");
    if (!checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
    }
  } else if (index_scan != nullptr && positioned_end.has_value()) {
    auto checked = ConvertProgramResult(
        EmitIndexTraversalEndCheck(AssumeValue(builder_), *index_scan, AssumeValue(index_traversal),
                                   cursor, AssumeValue(source.access_key_first), end_key_count,
                                   *positioned_end),
        "unable to check joined index prefix");
    if (!checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
    }
  } else if (rowid_traversal.has_value() && positioned_end.has_value()) {
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(std::move(binary.error()));
    }
    const lowering_internal::RowIdRangeEndRegisters& range_end =
        AssumeValue(read_registers_->rowid_range_end);
    if (auto checked = EmitRowIdTraversalEndCheck(
            AssumeValue(builder_), *rowid_traversal, cursor, AssumeValue(source.access_key_first),
            range_end.rowid, range_end.comparison, *binary, *positioned_end);
        !checked.has_value()) {
      return checked;
    }
  }
  if (source.table_cursor.has_value()) {
    if (!read_registers_->index_rowid_register.has_value()) {
      return std::unexpected(InternalFailure("joined table lookup has no rowid register"));
    }
    if (auto sought = EmitIndexTableLookup(AssumeValue(builder_), cursor, *source.table_cursor,
                                           AssumeValue(read_registers_->index_rowid_register),
                                           false, source.table_lookup_pk_count);
        !sought.has_value()) {
      return sought;
    }
  }
  if (left || right) {
    for (const PhysicalJoinPredicatePlacement& predicate : source.join->predicates) {
      if (!predicate.outer_on) {
        continue;
      }
      if (predicate.source != source.source) {
        return std::unexpected(
            InternalFailure("outer ON predicate is not owned by its right source"));
      }
      if (!predicate.consumed_by_access) {
        if (auto on = EmitPredicate(predicate.predicate, advance.value_or(*done));
            !on.has_value()) {
          return on;
        }
      }
    }
    if (left) {
      auto one = EnsureOneConstant();
      if (!one.has_value()) {
        return std::unexpected(std::move(one.error()));
      }
      if (auto matched = Append(
              LoadConstantInstruction{.constant = *one, .output = AssumeValue(source.matched)});
          !matched.has_value()) {
        return matched;
      }
    }
  }
  if (right) {
    if (auto key = EmitRightJoinKey(core, depth); !key.has_value()) {
      return key;
    }
    auto inserted = ConvertProgramResult(
        AssumeValue(builder_).EmitInsertRelation(
            *source.right_matches, *source.right_key_first, source.right_key_count,
            RelationInsertMode::KeepExisting, replay->published),
        "unable to record RIGHT match");
    if (!inserted.has_value()) {
      return std::unexpected(std::move(inserted.error()));
    }
  }
  if (left || right) {
    if (auto bound = BindLabel(AssumeValue(published)); !bound.has_value()) {
      return bound;
    }
  }
  if (core.filter != nullptr) {
    for (std::size_t index = 0; index < core.filter->predicates.size(); ++index) {
      if (core.filter->predicate_sources[index] == source.source) {
        if (auto filtered = EmitPredicate(core.filter->predicates[index], advance.value_or(*done));
            !filtered.has_value()) {
          return filtered;
        }
      }
    }
  }
  for (const PhysicalNode& node : core.source_nodes) {
    const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
    if (join != nullptr) {
      for (const PhysicalJoinPredicatePlacement& predicate : join->predicates) {
        if (!predicate.outer_on && predicate.source == source.source &&
            !predicate.consumed_by_access) {
          if (auto on = EmitPredicate(predicate.predicate, advance.value_or(*done));
              !on.has_value()) {
            return on;
          }
        }
      }
    }
  }
  opened.emplace(JoinedLoopFrame{
      .lookup = lookup,
      .index_scan = index_scan,
      .automatic = automatic,
      .replay = right ? std::addressof(*replay) : nullptr,
      .reverse = reverse,
      .has_inner = has_inner,
      .left = left,
      .right = right,
      .row = *row,
      .done = *done,
      .advance = advance,
      .published = published,
      .ordered_rejected = ordered_rejected,
      .positioned_end = positioned_end,
      .null_scan = null_scan,
      .in_loop = in_loop,
      .in_advance = in_advance,
      .in_done_reset = in_done_reset,
  });
  return {};
}

LoweringResult<void> PlanLowerer::CloseJoinedLoop(const StreamingCorePlan& core, std::size_t depth,
                                                  const JoinedLoopFrame& loop) {
  const JoinedSourcePlan& source = core.joined_sources[depth];
  const auto* lookup = loop.lookup;
  const auto* index_scan = loop.index_scan;
  const auto* automatic = loop.automatic;
  const auto* replay = loop.replay;
  const bool reverse = loop.reverse;
  const bool left = loop.left;
  const bool right = loop.right;
  const auto* row = std::addressof(loop.row);
  const auto* done = std::addressof(loop.done);
  const auto& advance = loop.advance;
  const auto& published = loop.published;
  const auto& ordered_rejected = loop.ordered_rejected;
  const auto& positioned_end = loop.positioned_end;
  const auto& null_scan = loop.null_scan;
  const CursorId cursor = source.cursor.value_or(CursorId{0});
  if (advance.has_value()) {
    if (auto bound = BindLabel(*advance); !bound.has_value()) {
      return bound;
    }
    if (right) {
      auto ordinary = CreateLabel();
      if (!ordinary.has_value()) {
        return std::unexpected(std::move(ordinary.error()));
      }
      if (auto normal =
              EmitJumpIf(AssumeValue(source.replay_mode), JumpCondition::IfFalse, *ordinary);
          !normal.has_value()) {
        return normal;
      }
      auto next =
          ConvertProgramResult(AssumeValue(builder_).EmitNext(source.table_cursor.value_or(cursor),
                                                              replay->replay_candidate),
                               "unable to advance RIGHT replay");
      if (!next.has_value()) {
        return std::unexpected(std::move(next.error()));
      }
      if (auto finished = EmitJump(replay->replay_exhausted.value_or(replay->replay_done));
          !finished.has_value()) {
        return finished;
      }
      if (auto bound = BindLabel(*ordinary); !bound.has_value()) {
        return bound;
      }
    }
    if (source.table_cursor.has_value()) {
      if (auto cleared =
              Append(NullRowInstruction{.cursor = *source.table_cursor, .enabled = false});
          !cleared.has_value()) {
        return cleared;
      }
    }
    if (lookup != nullptr) {
      if (auto cleared = Append(NullRowInstruction{.cursor = cursor, .enabled = false});
          !cleared.has_value()) {
        return cleared;
      }
      if (auto finished = EmitJump(loop.in_advance.value_or(*done)); !finished.has_value()) {
        return finished;
      }
    } else if (automatic != nullptr) {
      auto next =
          automatic->range.has_value()
              ? ConvertProgramResult(AssumeValue(builder_).EmitNext(cursor, *row),
                                     "unable to advance automatic range lookup")
              : (source.hash_join.has_value()
                     ? ConvertProgramResult(
                           AssumeValue(builder_).EmitNextHashJoin(*source.hash_join, *row),
                           "unable to advance automatic hash-join")
                     : ConvertProgramResult(AssumeValue(builder_).EmitNextRelationPrefix(
                                                cursor, AssumeValue(source.access_key_first),
                                                source.access_key_capacity, *row),
                                            "unable to advance automatic lookup prefix"));
      if (!next.has_value()) {
        return std::unexpected(std::move(next.error()));
      }
    } else {
      auto next = ConvertProgramResult(reverse ? AssumeValue(builder_).EmitPrevious(cursor, *row)
                                               : AssumeValue(builder_).EmitNext(cursor, *row),
                                       "unable to advance joined source");
      if (!next.has_value()) {
        return std::unexpected(std::move(next.error()));
      }
      if (index_scan != nullptr || positioned_end.has_value()) {
        const Label exhaust_target =
            null_scan.has_value() ? null_scan->exhausted : loop.in_advance.value_or(*done);
        if (auto finished = EmitJump(exhaust_target); !finished.has_value()) {
          return finished;
        }
      }
    }
  }
  if (ordered_rejected.has_value()) {
    if (index_scan == nullptr && !positioned_end.has_value() && lookup == nullptr) {
      if (auto finished = EmitJump(*done); !finished.has_value()) {
        return finished;
      }
    }
    if (auto bound = BindLabel(*ordered_rejected); !bound.has_value()) {
      return bound;
    }
    if (auto cleared = EmitJoinedNullRow(source, false); !cleared.has_value()) {
      return cleared;
    }
    if (loop.in_done_reset.has_value()) {
      if (auto reset =
              Append(ResetRelationInstruction{.relation = AssumeValue(source.in_relation)});
          !reset.has_value()) {
        return reset;
      }
    }
    if (auto finished = EmitJump(*done); !finished.has_value()) {
      return finished;
    }
  }
  if (positioned_end.has_value()) {
    if (auto bound = BindLabel(*positioned_end); !bound.has_value()) {
      return bound;
    }
    if (auto cleared = Append(NullRowInstruction{.cursor = cursor, .enabled = false});
        !cleared.has_value()) {
      return cleared;
    }
  }
  if (loop.in_advance.has_value()) {
    if (auto bound = BindLabel(*loop.in_advance); !bound.has_value()) {
      return bound;
    }
    auto next_in =
        ConvertProgramResult(AssumeValue(builder_).EmitNextRelation(AssumeValue(source.in_relation),
                                                                    AssumeValue(loop.in_loop)),
                             "unable to advance joined IN relation");
    if (!next_in.has_value()) {
      return std::unexpected(std::move(next_in.error()));
    }
  }
  if (loop.in_done_reset.has_value()) {
    if (auto bound = BindLabel(*loop.in_done_reset); !bound.has_value()) {
      return bound;
    }
    if (auto reset = Append(ResetRelationInstruction{.relation = AssumeValue(source.in_relation)});
        !reset.has_value()) {
      return reset;
    }
  }
  if (null_scan.has_value()) {
    if (auto completed =
            EmitIndexNullScanCompletion(*null_scan, cursor, source.table_cursor, *done);
        !completed.has_value()) {
      return completed;
    }
  }
  if (auto bound = BindLabel(*done); !bound.has_value()) {
    return bound;
  }
  if (right) {
    if (auto finished =
            EmitJumpIf(AssumeValue(source.replay_mode), JumpCondition::IfTrue, replay->replay_done);
        !finished.has_value()) {
      return finished;
    }
  }
  if (left) {
    auto exhausted = CreateLabel();
    if (!exhausted.has_value()) {
      return std::unexpected(std::move(exhausted.error()));
    }
    if (auto skip = EmitJumpIf(AssumeValue(source.matched), JumpCondition::IfTrue, *exhausted);
        !skip.has_value()) {
      return skip;
    }
    if (auto null_row = EmitJoinedNullRow(source); !null_row.has_value()) {
      return null_row;
    }
    auto one = EnsureOneConstant();
    if (!one.has_value()) {
      return std::unexpected(std::move(one.error()));
    }
    if (auto consumed = Append(
            LoadConstantInstruction{.constant = *one, .output = AssumeValue(source.matched)});
        !consumed.has_value()) {
      return consumed;
    }
    if (auto publish = EmitJump(AssumeValue(published)); !publish.has_value()) {
      return publish;
    }
    return BindLabel(*exhausted);
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitRightJoinReplay(const StreamingCorePlan& core,
                                                      const RightJoinContinuation& replay) {
  const JoinedSourcePlan& source = core.joined_sources[replay.depth];
  auto one = EnsureOneConstant();
  if (!one.has_value()) {
    return std::unexpected(std::move(one.error()));
  }
  if (auto mode = Append(LoadConstantInstruction{
          .constant = *one,
          .output = AssumeValue(source.replay_mode),
      });
      !mode.has_value()) {
    return mode;
  }
  for (std::size_t index = 0; index < replay.depth; ++index) {
    if (auto null_row = EmitJoinedNullRow(core.joined_sources[index]); !null_row.has_value()) {
      return null_row;
    }
  }
  if (source.table_cursor.has_value()) {
    if (auto parked = Append(NullRowInstruction{.cursor = AssumeValue(source.cursor)});
        !parked.has_value()) {
      return parked;
    }
  }
  const CursorId cursor = source.table_cursor.value_or(AssumeValue(source.cursor));
  const Label exhausted = replay.replay_exhausted.value_or(replay.replay_done);
  if (const auto* joined_scan = std::get_if<PhysicalTableScanNode>(&source.access->payload);
      joined_scan != nullptr && joined_scan->source_kind == BoundSourceKind::VirtualTable) {
    if (!joined_scan->virtual_table.has_value()) {
      return std::unexpected(InternalFailure("RIGHT replay virtual table missing BestIndex plan"));
    }
    if (auto filtered = EmitVirtualTableFilter(cursor, *joined_scan->virtual_table, exhausted);
        !filtered.has_value()) {
      return filtered;
    }
  } else {
    auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewind(cursor, exhausted),
                                        "unable to position RIGHT replay");
    if (!rewound.has_value()) {
      return std::unexpected(std::move(rewound.error()));
    }
  }
  if (auto bound = BindLabel(replay.replay_candidate); !bound.has_value()) {
    return bound;
  }
  if (auto key = EmitRightJoinKey(core, replay.depth); !key.has_value()) {
    return key;
  }
  auto skipped = CreateLabel();
  if (!skipped.has_value()) {
    return std::unexpected(std::move(skipped.error()));
  }
  auto contains = ConvertProgramResult(
      AssumeValue(builder_).EmitContainsRelation(AssumeValue(source.right_matches),
                                                 AssumeValue(source.right_key_first),
                                                 source.right_key_count, *skipped),
      "unable to test RIGHT matched key");
  if (!contains.has_value()) {
    return std::unexpected(std::move(contains.error()));
  }
  if (auto publish = EmitJump(replay.published); !publish.has_value()) {
    return publish;
  }
  if (auto bound = BindLabel(*skipped); !bound.has_value()) {
    return bound;
  }
  auto next = ConvertProgramResult(AssumeValue(builder_).EmitNext(cursor, replay.replay_candidate),
                                   "unable to skip matched RIGHT row");
  if (!next.has_value()) {
    return std::unexpected(std::move(next.error()));
  }
  if (replay.replay_exhausted.has_value()) {
    if (auto bound = BindLabel(*replay.replay_exhausted); !bound.has_value()) {
      return bound;
    }
    if (auto cleared =
            Append(NullRowInstruction{.cursor = AssumeValue(source.cursor), .enabled = false});
        !cleared.has_value()) {
      return cleared;
    }
  }
  if (auto bound = BindLabel(replay.replay_done); !bound.has_value()) {
    return bound;
  }
  for (std::size_t index = 0; index < replay.depth; ++index) {
    if (auto cleared = EmitJoinedNullRow(core.joined_sources[index], false); !cleared.has_value()) {
      return cleared;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitJoinedSourceClose(const StreamingCorePlan& core,
                                                        std::optional<RelationId> membership) {
  for (const JoinedSourcePlan& source : std::views::reverse(core.joined_sources)) {
    if (source.right_matches.has_value()) {
      if (auto closed = Append(CloseRelationInstruction{.relation = *source.right_matches});
          !closed.has_value()) {
        return closed;
      }
    }
    const bool skip_direct_working =
        recursive_working_row_base_.has_value() && source.declaration != nullptr &&
        source.declaration->kind == BoundSourceKind::RecursiveWorkingTable;
    if (source.table_cursor.has_value()) {
      if (IsHoistedReadCursor(*source.table_cursor)) {
        if (auto cleared =
                Append(NullRowInstruction{.cursor = *source.table_cursor, .enabled = false});
            !cleared.has_value()) {
          return cleared;
        }
      } else if (auto closed = Append(CloseCursorInstruction{.cursor = *source.table_cursor});
                 !closed.has_value()) {
        return closed;
      }
    }
    if (source.cursor.has_value() && !skip_direct_working) {
      if (IsHoistedReadCursor(*source.cursor)) {
        if (auto cleared = Append(NullRowInstruction{.cursor = *source.cursor, .enabled = false});
            !cleared.has_value()) {
          return cleared;
        }
      } else if (auto closed = Append(CloseCursorInstruction{.cursor = *source.cursor});
                 !closed.has_value()) {
        return closed;
      }
    }
    if (source.in_relation.has_value()) {
      if (auto closed = Append(CloseRelationInstruction{.relation = *source.in_relation});
          !closed.has_value()) {
        return closed;
      }
    }
    if (source.automatic_relation.has_value()) {
      if (auto closed = Append(CloseRelationInstruction{.relation = *source.automatic_relation});
          !closed.has_value()) {
        return closed;
      }
    }
    if (source.hash_join.has_value()) {
      if (auto closed = Append(CloseHashJoinInstruction{.hash_join = *source.hash_join});
          !closed.has_value()) {
        return closed;
      }
    }
  }
  return membership.has_value() ? Append(CloseRelationInstruction{.relation = *membership})
                                : LoweringResult<void>{};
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
    return std::unexpected(std::move(after_core.error()));
  }
  if (!opened_completion.has_value()) {
    return std::unexpected(std::move(opened_completion.error()));
  }
  if ((core.rowid_lookup != nullptr && !core.rowid_lookup->in_source.has_value()) ||
      (core.rowid_range != nullptr && RowIdRangeHasEnd(*core.rowid_range))) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
    }
    positioned_completion = *label;
  }
  if (HasLimit()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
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
    return std::unexpected(std::move(completion.error()));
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
    return std::unexpected(std::move(after_core.error()));
  }
  if (!opened_completion.has_value()) {
    return std::unexpected(std::move(opened_completion.error()));
  }
  if (HasLimit() && core.relation.has_value()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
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
          return std::unexpected(std::move(next_row.error()));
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
    return std::unexpected(std::move(after.error()));
  }
  auto completed = CreateLabel();
  if (!completed.has_value()) {
    return std::unexpected(std::move(completed.error()));
  }
  const bool needs_stopped = !output.is_ordered() && HasLimit();
  std::optional<Label> stopped;
  if (needs_stopped) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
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
    return std::unexpected(std::move(completion.error()));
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
