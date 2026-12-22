#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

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
        return std::unexpected(collation.error());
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
      return std::unexpected(added_hj.error());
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
      return std::unexpected(binary.error());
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
      return std::unexpected(mat_rel.error());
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
      return std::unexpected(build_cursor.error());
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
  if (!automatic.table.has_value() || (*automatic.table).value >= catalog.tables().size()) {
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
        return std::unexpected(field.error());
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
        return std::unexpected(collation.error());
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
      return std::unexpected(added_hj.error());
    }
    auto build_cursor =
        ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(construction)),
                             "unable to add automatic hash-join construction cursor");
    if (!build_cursor.has_value()) {
      return std::unexpected(build_cursor.error());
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
      return std::unexpected(field.error());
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
      return std::unexpected(collation.error());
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
        return std::unexpected(collation.error());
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
    return std::unexpected(binary.error());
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
    return std::unexpected(owner.error());
  }
  view.relation = *owner;
  auto build_cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(construction)),
                                           "unable to add automatic index construction cursor");
  if (!build_cursor.has_value()) {
    return std::unexpected(build_cursor.error());
  }
  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(view)),
                                     "unable to add automatic index view");
  if (!cursor.has_value()) {
    return std::unexpected(cursor.error());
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
    return std::unexpected(row.error());
  }
  if (!advance.has_value()) {
    return std::unexpected(advance.error());
  }
  if (!done.has_value()) {
    return std::unexpected(done.error());
  }
  if (auto opened = Append(OpenReadCursorInstruction{.cursor = cursor}); !opened.has_value()) {
    return opened;
  }
  auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewind(cursor, *done),
                                      "unable to position automatic index construction");
  if (!rewound.has_value()) {
    return std::unexpected(rewound.error());
  }
  if (auto bound = BindLabel(*row); !bound.has_value()) {
    return bound;
  }
  if (!automatic.construction_predicates.empty()) {
    auto binding = SourceCursor(automatic.source);
    if (!binding.has_value()) {
      return std::unexpected(binding.error());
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
      return std::unexpected(inserted.error());
    }
  }
  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  auto next = ConvertProgramResult(AssumeValue(builder_).EmitNext(cursor, *row),
                                   "unable to advance automatic index construction");
  if (!next.has_value()) {
    return std::unexpected(next.error());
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

LoweringResult<JoinedInLoopLabels> PlanLowerer::EmitJoinedInKeyLoopStart(
    const JoinedSourcePlan& source, const PhysicalInKeySource& in_source, bool coerce_rowid) {
  if (!source.in_relation.has_value() || !source.in_key_register.has_value()) {
    return std::unexpected(InternalFailure(coerce_rowid
                                               ? "joined rowid IN lookup resources are incomplete"
                                               : "joined index IN scan resources are incomplete"));
  }
  auto loop_lbl = CreateLabel();
  auto adv_lbl = CreateLabel();
  auto reset_lbl = CreateLabel();
  if (!loop_lbl.has_value() || !adv_lbl.has_value() || !reset_lbl.has_value()) {
    return std::unexpected(InternalFailure(coerce_rowid
                                               ? "unable to create joined rowid IN labels"
                                               : "unable to create joined index IN labels"));
  }
  if (auto populated = EmitPopulateInKeyRelation(*source.in_relation, *source.in_key_register,
                                                 in_source, coerce_rowid, true);
      !populated.has_value()) {
    return std::unexpected(populated.error());
  }
  auto rewound = ConvertProgramResult(
      AssumeValue(builder_).EmitRewindRelation(*source.in_relation, *reset_lbl),
      coerce_rowid ? "unable to rewind joined rowid IN relation"
                   : "unable to rewind joined index IN relation");
  if (!rewound.has_value()) {
    return std::unexpected(rewound.error());
  }
  if (auto bound = BindLabel(*loop_lbl); !bound.has_value()) {
    return std::unexpected(bound.error());
  }
  if (auto read_key = Append(ReadRelationFieldInstruction{
          .relation = *source.in_relation,
          .field = 0,
          .output = *source.in_key_register,
      });
      !read_key.has_value()) {
    return std::unexpected(read_key.error());
  }
  if (auto skipped = EmitJumpIf(*source.in_key_register, JumpCondition::IfNull, *adv_lbl);
      !skipped.has_value()) {
    return std::unexpected(skipped.error());
  }
  return JoinedInLoopLabels{
      .loop = *loop_lbl,
      .advance = *adv_lbl,
      .done_reset = *reset_lbl,
      .key_register = *source.in_key_register,
  };
}

LoweringResult<void> PlanLowerer::EmitJoinedAutomaticPosition(
    const JoinedSourcePlan& source, const PhysicalAutomaticIndexNode& automatic, CursorId cursor,
    Label done) {
  if ((!source.automatic_relation.has_value() && !source.hash_join.has_value()) ||
      !source.access_key_first.has_value() || source.access_key_capacity == 0U) {
    return std::unexpected(InternalFailure("automatic lookup resources are incomplete"));
  }
  auto check = CreateLabel();
  auto ready = CreateLabel();
  if (!check.has_value()) {
    return std::unexpected(check.error());
  }
  if (!ready.has_value()) {
    return std::unexpected(ready.error());
  }
  if (auto bound = BindLabel(*check); !bound.has_value()) {
    return bound;
  }
  auto checked = source.hash_join.has_value()
                     ? ConvertProgramResult(
                           AssumeValue(builder_).EmitCheckHashJoin(*source.hash_join, *ready, done),
                           "unable to check automatic hash-join readiness")
                     : ConvertProgramResult(AssumeValue(builder_).EmitCheckRelationLookup(
                                                *source.automatic_relation, *ready, done),
                                            "unable to check automatic lookup readiness");
  if (!checked.has_value()) {
    return std::unexpected(checked.error());
  }
  if (auto built = EmitAutomaticIndexBuild(source, automatic); !built.has_value()) {
    return built;
  }
  if (auto repeated = EmitJump(*check); !repeated.has_value()) {
    return repeated;
  }
  if (auto bound = BindLabel(*ready); !bound.has_value()) {
    return bound;
  }
  if (automatic.range.has_value()) {
    if (source.access_key_capacity < 2U) {
      return std::unexpected(InternalFailure("automatic range index requires two key registers"));
    }
    const RegisterId lower_reg = *source.access_key_first;
    const RegisterId upper_reg{lower_reg.value() + 1U};
    if (auto lo = EmitExpression(automatic.range->lower_bound.key, lower_reg); !lo.has_value()) {
      return lo;
    }
    if (auto lo_null = EmitJumpIf(lower_reg, JumpCondition::IfNull, done); !lo_null.has_value()) {
      return lo_null;
    }
    if (auto hi = EmitExpression(automatic.range->upper_bound.key, upper_reg); !hi.has_value()) {
      return hi;
    }
    if (auto hi_null = EmitJumpIf(upper_reg, JumpCondition::IfNull, done); !hi_null.has_value()) {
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
    if (auto a1 = apply_bound_affinity(lower_reg, automatic.range->lower_bound.probe_affinity);
        !a1.has_value()) {
      return a1;
    }
    if (auto a2 = apply_bound_affinity(upper_reg, automatic.range->upper_bound.probe_affinity);
        !a2.has_value()) {
      return a2;
    }
    auto sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekIndex(cursor, lower_reg, 1U, done,
                                            automatic.range->lower_bound.inclusive
                                                ? IndexSeekMode::GreaterOrEqual
                                                : IndexSeekMode::Greater),
        "unable to position automatic range lookup");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
  } else {
    if (auto keys = EmitIndexEqualityExpressions(automatic.equalities, done); !keys.has_value()) {
      return keys;
    }
    auto count = EmitIndexKeyBlock(automatic.equalities, nullptr, {}, *source.access_key_first,
                                   source.access_key_capacity);
    if (!count.has_value()) {
      return std::unexpected(count.error());
    }
    auto sought =
        source.hash_join.has_value()
            ? ConvertProgramResult(AssumeValue(builder_).EmitProbeHashJoin(
                                       *source.hash_join, *source.access_key_first, *count, done),
                                   "unable to probe automatic hash-join")
            : ConvertProgramResult(AssumeValue(builder_).EmitSeekRelationPrefix(
                                       cursor, *source.access_key_first, *count, done),
                                   "unable to position automatic lookup");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
  }
  return {};
}

LoweringResult<std::uint32_t> PlanLowerer::EmitJoinedIndexPosition(
    const JoinedSourcePlan& source, const PhysicalIndexScanNode& index_scan,
    const IndexTraversal& traversal, const std::optional<IndexNullScan>& null_scan, CursorId cursor,
    Label done, bool reverse, std::optional<JoinedInLoopLabels>& in_labels, bool unique_exact) {
  const PhysicalInKeySource* in_source = nullptr;
  for (const PhysicalIndexEquality& equality : index_scan.equalities) {
    if (equality.in_source.has_value()) {
      in_source = &*equality.in_source;
      break;
    }
  }
  if (auto keys = EmitIndexKeyExpressions(index_scan, traversal, IndexKeyPhase::start, done);
      !keys.has_value()) {
    return std::unexpected(keys.error());
  }
  if (in_source != nullptr) {
    auto started = EmitJoinedInKeyLoopStart(source, *in_source, false);
    if (!started.has_value()) {
      return std::unexpected(started.error());
    }
    in_labels = *started;
  }
  const Label seek_miss_target = in_labels.has_value() ? in_labels->advance : done;
  std::uint32_t start_key_count = 0;
  if (traversal.has_start_key) {
    const RegisterId first = AssumeValue(source.access_key_first);
    auto count = EmitIndexKeyBlock(index_scan, traversal.start, first, source.access_key_capacity,
                                   IndexKeyPhase::start, source.in_key_register);
    if (!count.has_value()) {
      return std::unexpected(count.error());
    }
    start_key_count = *count;
    if (null_scan.has_value()) {
      if (auto started = EmitIndexNullScanStart(index_scan, *null_scan, cursor, first, *count);
          !started.has_value()) {
        return std::unexpected(started.error());
      }
    } else if (unique_exact) {
      auto sought =
          ConvertProgramResult(AssumeValue(builder_).EmitSeekIndex(
                                   cursor, first, *count, seek_miss_target, IndexSeekMode::Equal),
                               "unable to position unique joined index lookup");
      if (!sought.has_value()) {
        return std::unexpected(sought.error());
      }
      return start_key_count;
    } else {
      auto sought =
          ConvertProgramResult(EmitIndexTraversalSeek(AssumeValue(builder_), index_scan, traversal,
                                                      cursor, first, *count, seek_miss_target),
                               "unable to position joined index prefix");
      if (!sought.has_value()) {
        return std::unexpected(sought.error());
      }
    }
  } else {
    auto rewound =
        ConvertProgramResult(reverse ? AssumeValue(builder_).EmitLast(cursor, seek_miss_target)
                                     : AssumeValue(builder_).EmitRewind(cursor, seek_miss_target),
                             "unable to position joined source");
    if (!rewound.has_value()) {
      return std::unexpected(rewound.error());
    }
  }
  if (index_scan.like_blob_fallback) {
    return start_key_count;
  }
  if (auto keys = EmitIndexKeyExpressions(index_scan, traversal, IndexKeyPhase::end,
                                          seek_miss_target, cursor);
      !keys.has_value()) {
    return std::unexpected(keys.error());
  }
  if (traversal.end.has_range_term()) {
    auto count =
        EmitIndexKeyBlock(index_scan, traversal.end, AssumeValue(source.access_key_first),
                          source.access_key_capacity, IndexKeyPhase::end, source.in_key_register);
    if (!count.has_value()) {
      return std::unexpected(count.error());
    }
    return *count;
  }
  return static_cast<std::uint32_t>(index_scan.equalities.size());
}

LoweringResult<void> PlanLowerer::EmitJoinedLoopPredicates(
    const StreamingCorePlan& core, std::size_t depth, const JoinedSourcePlan& source,
    const RightJoinContinuation* replay, Label skip_target, std::optional<Label> published) {
  const bool left = source.join != nullptr && SourceJoinPreservesLeft(source.join->join);
  const bool right = source.join != nullptr && SourceJoinPreservesRight(source.join->join);
  const bool has_predicate = source.has_filter_predicate;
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
        if (auto on = EmitPredicate(predicate.predicate, skip_target); !on.has_value()) {
          return on;
        }
      }
    }
    if (left) {
      auto one = EnsureOneConstant();
      if (!one.has_value()) {
        return std::unexpected(one.error());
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
            AssumeValue(source.right_matches), AssumeValue(source.right_key_first),
            source.right_key_count, RelationInsertMode::KeepExisting, replay->published),
        "unable to record RIGHT match");
    if (!inserted.has_value()) {
      return std::unexpected(inserted.error());
    }
  }
  if (left || right) {
    if (auto bound = BindLabel(AssumeValue(published)); !bound.has_value()) {
      return bound;
    }
  }
  if (has_predicate && core.filter != nullptr) {
    for (std::size_t index = 0; index < core.filter->predicates.size(); ++index) {
      if (core.filter->predicate_sources[index] == source.source) {
        if (auto filtered = EmitPredicate(core.filter->predicates[index], skip_target);
            !filtered.has_value()) {
          return filtered;
        }
      }
    }
  }
  if (source.has_unconsumed_inner_on) {
    for (const PhysicalNode& node : core.source_nodes) {
      const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
      if (join != nullptr) {
        for (const PhysicalJoinPredicatePlacement& predicate : join->predicates) {
          if (!predicate.outer_on && predicate.source == source.source &&
              !predicate.consumed_by_access) {
            if (auto on = EmitPredicate(predicate.predicate, skip_target); !on.has_value()) {
              return on;
            }
          }
        }
      }
    }
  }
  return {};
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
  const bool has_on = source.has_unconsumed_on;
  const bool has_predicate = source.has_filter_predicate;
  const bool direct_working_row =
      depth == 0U && !left && !right && recursive_working_row_base_.has_value() &&
      source.declaration != nullptr &&
      source.declaration->kind == BoundSourceKind::RecursiveWorkingTable && table_scan != nullptr;
  const bool can_advance =
      !direct_working_row && (right || has_inner || has_predicate || has_on || !always_stops);
  auto row = CreateLabel();
  auto done = CreateLabel();
  if (!row.has_value()) {
    return std::unexpected(row.error());
  }
  if (!done.has_value()) {
    return std::unexpected(done.error());
  }
  std::optional<Label> ordered_rejected;
  if (ordered_top_n.has_value() && !has_inner && !right) {
    if (core.access_plan == nullptr) {
      return std::unexpected(InternalFailure("joined inner loop has no access publication"));
    }
    if (core.access_plan->ordered_inner_loop) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(label.error());
      }
      ordered_rejected = *label;
    }
  }
  std::optional<Label> positioned_end;
  std::optional<IndexTraversal> index_traversal;
  std::optional<IndexNullScan> null_scan;
  std::optional<lowering_internal::RowIdTraversal> rowid_traversal;
  const bool unique_index_lookup =
      index_scan != nullptr && !right &&
      lowering_internal::IsUniqueExactIndexLookup(*bound_select_->catalog(), *index_scan);
  if (index_scan != nullptr) {
    auto resolved_traversal = ResolveIndexTraversal(*index_scan, *bound_select_->catalog());
    if (!resolved_traversal.has_value()) {
      return std::unexpected(resolved_traversal.error());
    }
    index_traversal = *resolved_traversal;
    if (index_scan->two_pass_null_order || index_scan->like_blob_fallback) {
      auto created = CreateIndexNullScan(*index_traversal, source.index_null_pass,
                                         index_scan->like_blob_fallback);
      if (!created.has_value()) {
        return std::unexpected(created.error());
      }
      null_scan = *created;
    }
    if ((index_traversal->has_start_key || index_traversal->has_end_key) &&
        (!source.access_key_first.has_value() || source.access_key_capacity == 0U)) {
      return std::unexpected(InternalFailure("joined index has no retained prefix registers"));
    }
    if (index_traversal->has_end_key && !null_scan.has_value() && !unique_index_lookup) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(label.error());
      }
      positioned_end = *label;
    }
  } else if (rowid_range != nullptr) {
    auto resolved = ResolveRowIdTraversal(*rowid_range);
    if (!resolved.has_value()) {
      return std::unexpected(resolved.error());
    }
    rowid_traversal = *resolved;
    if (rowid_traversal->end != nullptr) {
      if (!source.access_key_first.has_value() || source.access_key_capacity != 1U ||
          !read_registers_->rowid_range_end.has_value()) {
        return std::unexpected(InternalFailure("joined rowid range end resources are incomplete"));
      }
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(label.error());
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
        return std::unexpected(label.error());
      }
      published = *label;
    }
    auto zero = EnsureZeroConstant();
    if (!zero.has_value()) {
      return std::unexpected(zero.error());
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
      return std::unexpected(label.error());
    }
    advance = *label;
  }
  const CursorId cursor = source.cursor.value_or(CursorId{0});
  std::uint32_t end_key_count = 0;
  std::optional<JoinedInLoopLabels> in_labels;
  if (lookup != nullptr) {
    if (lookup->in_source.has_value()) {
      auto started = EmitJoinedInKeyLoopStart(source, *lookup->in_source, true);
      if (!started.has_value()) {
        return std::unexpected(started.error());
      }
      in_labels = *started;
      auto sought = ConvertProgramResult(
          AssumeValue(builder_).EmitSeekRowId(cursor, in_labels->key_register, in_labels->advance),
          "unable to position joined rowid IN lookup");
      if (!sought.has_value()) {
        return std::unexpected(sought.error());
      }
    } else {
      auto key = EmitRowIdLookupKey(lookup->key);
      if (!key.has_value()) {
        return std::unexpected(key.error());
      }
      auto sought = ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(cursor, *key, *done),
                                         "unable to position joined rowid lookup");
      if (!sought.has_value()) {
        return std::unexpected(sought.error());
      }
    }
  } else if (rowid_range != nullptr) {
    const auto& traversal = AssumeValue(rowid_traversal);
    if (traversal.start != nullptr) {
      auto key = EmitExpressionAtHome(traversal.start->key);
      if (!key.has_value()) {
        return std::unexpected(key.error());
      }
      auto sought = ConvertProgramResult(
          AssumeValue(builder_).EmitSeekRowId(cursor, *key, *done, traversal.start_mode),
          "unable to position joined rowid range");
      if (!sought.has_value()) {
        return std::unexpected(sought.error());
      }
    } else {
      auto rewound = ConvertProgramResult(reverse ? AssumeValue(builder_).EmitLast(cursor, *done)
                                                  : AssumeValue(builder_).EmitRewind(cursor, *done),
                                          "unable to position joined rowid range");
      if (!rewound.has_value()) {
        return std::unexpected(rewound.error());
      }
    }
    if (traversal.end != nullptr) {
      if (auto emitted = EmitExpression(traversal.end->key, AssumeValue(source.access_key_first));
          !emitted.has_value()) {
        return emitted;
      }
    }
  } else if (automatic != nullptr) {
    if (auto positioned = EmitJoinedAutomaticPosition(source, *automatic, cursor, *done);
        !positioned.has_value()) {
      return positioned;
    }
  } else if (index_scan != nullptr) {
    auto positioned =
        EmitJoinedIndexPosition(source, *index_scan, AssumeValue(index_traversal), null_scan,
                                cursor, *done, reverse, in_labels, unique_index_lookup);
    if (!positioned.has_value()) {
      return std::unexpected(positioned.error());
    }
    end_key_count = *positioned;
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
      return std::unexpected(rewound.error());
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
      return std::unexpected(checked.error());
    }
  } else if (index_scan != nullptr && positioned_end.has_value()) {
    auto checked = ConvertProgramResult(
        EmitIndexTraversalEndCheck(AssumeValue(builder_), *index_scan, AssumeValue(index_traversal),
                                   cursor, AssumeValue(source.access_key_first), end_key_count,
                                   *positioned_end),
        "unable to check joined index prefix");
    if (!checked.has_value()) {
      return std::unexpected(checked.error());
    }
  } else if (rowid_traversal.has_value() && positioned_end.has_value()) {
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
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
  if (auto preds =
          EmitJoinedLoopPredicates(core, depth, source, right ? std::addressof(*replay) : nullptr,
                                   advance.value_or(*done), published);
      !preds.has_value()) {
    return preds;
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
      .unique_index_lookup = unique_index_lookup,
      .row = *row,
      .done = *done,
      .advance = advance,
      .published = published,
      .ordered_rejected = ordered_rejected,
      .positioned_end = positioned_end,
      .null_scan = null_scan,
      .in_loop = in_labels.has_value() ? std::optional<Label>{in_labels->loop} : std::nullopt,
      .in_advance = in_labels.has_value() ? std::optional<Label>{in_labels->advance} : std::nullopt,
      .in_done_reset =
          in_labels.has_value() ? std::optional<Label>{in_labels->done_reset} : std::nullopt,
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
        return std::unexpected(ordinary.error());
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
        return std::unexpected(next.error());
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
    if (lookup != nullptr || loop.unique_index_lookup) {
      if (auto cleared = Append(NullRowInstruction{.cursor = cursor, .enabled = false});
          !cleared.has_value()) {
        return cleared;
      }
      const bool needs_done_jump = ordered_rejected.has_value() || positioned_end.has_value() ||
                                   (!loop.in_advance.has_value() &&
                                    (loop.in_done_reset.has_value() || null_scan.has_value()));
      if (needs_done_jump) {
        if (auto finished = EmitJump(loop.in_advance.value_or(*done)); !finished.has_value()) {
          return finished;
        }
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
        return std::unexpected(next.error());
      }
    } else {
      auto next = ConvertProgramResult(reverse ? AssumeValue(builder_).EmitPrevious(cursor, *row)
                                               : AssumeValue(builder_).EmitNext(cursor, *row),
                                       "unable to advance joined source");
      if (!next.has_value()) {
        return std::unexpected(next.error());
      }
      if (index_scan != nullptr || positioned_end.has_value()) {
        const bool needs_exhaust_jump =
            null_scan.has_value() || ordered_rejected.has_value() || positioned_end.has_value() ||
            (!loop.in_advance.has_value() && loop.in_done_reset.has_value());
        if (needs_exhaust_jump) {
          const Label exhaust_target =
              null_scan.has_value() ? null_scan->exhausted : loop.in_advance.value_or(*done);
          if (auto finished = EmitJump(exhaust_target); !finished.has_value()) {
            return finished;
          }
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
      return std::unexpected(next_in.error());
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
      return std::unexpected(exhausted.error());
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
      return std::unexpected(one.error());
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
    return std::unexpected(one.error());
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
      return std::unexpected(rewound.error());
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
    return std::unexpected(skipped.error());
  }
  auto contains = ConvertProgramResult(
      AssumeValue(builder_).EmitContainsRelation(AssumeValue(source.right_matches),
                                                 AssumeValue(source.right_key_first),
                                                 source.right_key_count, *skipped),
      "unable to test RIGHT matched key");
  if (!contains.has_value()) {
    return std::unexpected(contains.error());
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
    return std::unexpected(next.error());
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

}  // namespace modern_sqlite::lowering_detail
