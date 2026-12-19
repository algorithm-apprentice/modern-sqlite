#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

MutationResultMetadata PlanLowerer::BuildMutationResultMetadata(const BoundMutationTarget& target,
                                                                const CatalogSnapshot* catalog,
                                                                bool publishes_last_insert_rowid) {
  MutationResultMetadata result{
      .publishes_changes = true,
      .publishes_last_insert_rowid = publishes_last_insert_rowid,
  };
  if (!(target.table_name.size() >= 7U &&
        CatalogNamesEqual(target.table_name.substr(0U, 7U), "sqlite_"))) {
    result.target_table_name = std::string{target.table_name};
    result.target_schema_name = target.database_index == kTempDatabaseIndex ? "temp" : "main";
    if (catalog != nullptr) {
      if (const auto s = catalog->SchemaNameForDatabase(target.database_index); s.has_value()) {
        result.target_schema_name = std::string{*s};
      }
    }
  }
  return result;
}

LoweringResult<void> PlanLowerer::AddMutationReadCursorDescriptor(const BoundMutationTarget& target,
                                                                  const CatalogSnapshot& catalog) {
  const CatalogTable& table = catalog.table(target.table);
  if (table.without_rowid || table.root_page != target.root_page ||
      table.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("bound mutation target table shape is invalid"));
  }

  ReadCursorDescriptor descriptor{
      .root_page = RootPageNumber(target.root_page.value),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = table.stored_column_count,
      .fields = {},
      .index_columns = {},
      .database_index = table.database_index,
  };
  descriptor.fields.reserve(source_columns_.size());
  source_field_real_affinity_.assign(source_columns_.size(), 0U);
  for (std::size_t index = 0; index < source_columns_.size(); ++index) {
    const BoundSourceColumn& source_column = source_columns_[index];
    if (!source_column.catalog_column.has_value() ||
        (*source_column.catalog_column).value >= table.columns.size()) {
      return std::unexpected(InternalFailure("bound mutation source column is invalid"));
    }
    const ColumnId column_id = *source_column.catalog_column;
    auto field = CatalogFieldSource(table, column_id);
    if (!field.has_value()) {
      return std::unexpected(field.error());
    }
    descriptor.fields.push_back(*field);
    source_field_real_affinity_[index] =
        source_column.affinity == TypeAffinity::Real ? std::uint8_t{1U} : std::uint8_t{0U};
  }

  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                     "unable to add the mutation read cursor descriptor");
  if (!cursor.has_value()) {
    return std::unexpected(cursor.error());
  }
  read_registers_->cursor = *cursor;
  return {};
}

LoweringResult<void> PlanLowerer::AddUpsertReadCursorDescriptor(const BoundMutationTarget& target,
                                                                const CatalogSnapshot& catalog) {
  const CatalogTable& table = catalog.table(target.table);
  if (table.without_rowid || table.root_page != target.root_page ||
      table.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("bound UPSERT target table shape is invalid"));
  }
  ReadCursorDescriptor descriptor{
      .root_page = RootPageNumber(target.root_page.value),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = table.stored_column_count,
      .fields = {},
      .index_columns = {},
      .database_index = table.database_index,
  };
  descriptor.fields.reserve(target.columns.size());
  for (const BoundMutationColumn& col : target.columns) {
    auto field = CatalogFieldSource(table, col.column);
    if (!field.has_value()) {
      return std::unexpected(field.error());
    }
    descriptor.fields.push_back(*field);
  }
  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                     "unable to add UPSERT read cursor descriptor");
  if (!cursor.has_value()) {
    return std::unexpected(cursor.error());
  }
  mut_->upsert_read_cursor = *cursor;
  return {};
}

LoweringResult<void> PlanLowerer::AddMutationWriteCursorDescriptor(
    const BoundMutationTarget& target, std::vector<std::optional<ConstantId>>* default_constants) {
  if (target.columns.empty() || target.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("bound mutation target column count is invalid"));
  }

  WriteCursorDescriptor descriptor{
      .root_page = RootPageNumber(target.root_page.value),
      .columns = {},
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .emits_update_hook = true,
      .storage = WriteCursorStorageKind::RowIdTable,
      .database_index = target.database_index,
  };
  descriptor.columns.reserve(target.columns.size());
  if (default_constants != nullptr) {
    default_constants->assign(target.columns.size(), std::nullopt);
  }

  for (std::size_t index = 0; index < target.columns.size(); ++index) {
    const BoundMutationColumn& column = target.columns[index];
    const bool check_not_null =
        column.not_null && (bound_update_ == nullptr || column.rowid_alias ||
                            column.generated_kind != GeneratedColumnKind::None ||
                            std::ranges::any_of(bound_update_->assignments(),
                                                [&](const BoundUpdateAssignment& assignment) {
                                                  return assignment.effective &&
                                                         assignment.target.column == column.column;
                                                }));
    if (check_not_null && !column.rowid_alias &&
        (bound_insert_ != nullptr || bound_update_ != nullptr)) {
      const ConflictAction stmt_conflict = bound_insert_ != nullptr
                                               ? bound_insert_->conflict_action()
                                               : bound_update_->conflict_action();
      const ConflictAction effective_nn =
          EffectiveConflictAction(stmt_conflict, column.not_null_conflict);
      if (effective_nn == ConflictAction::Abort ||
          (effective_nn == ConflictAction::Replace && !column.has_default)) {
        auto marked = ConvertProgramResult(AssumeValue(builder_).MarkMayAbort(),
                                           "unable to mark NOT NULL failure");
        if (!marked.has_value()) {
          return std::unexpected(marked.error());
        }
      }
    }
    std::optional<ConstantId> default_value;
    if (default_constants != nullptr && !column.rowid_alias && column.default_value != nullptr) {
      auto constant = AddConstant(column.default_value->Clone());
      if (!constant.has_value()) {
        return std::unexpected(constant.error());
      }
      default_value = *constant;
      (*default_constants)[index] = *constant;
    }
    if (column.rowid_alias) {
      if (descriptor.rowid_alias.has_value()) {
        return std::unexpected(
            InternalFailure("bound mutation target has duplicate rowid aliases"));
      }
      descriptor.rowid_alias = static_cast<std::uint32_t>(index);
    }
    descriptor.columns.push_back(WriteColumnDescriptor{
        .affinity = column.affinity,
        .not_null = check_not_null,
        .rowid_alias = column.rowid_alias,
        .is_virtual = column.generated_kind == GeneratedColumnKind::Virtual,
        .storage_index = column.storage_index,
        .default_value = default_value,
    });
  }

  if (target.rowid_alias.has_value()) {
    const std::optional<std::uint32_t> alias = TargetColumnIndex(target, *target.rowid_alias);
    if (!alias.has_value() || descriptor.rowid_alias != alias) {
      return std::unexpected(
          InternalFailure("bound mutation rowid alias metadata is inconsistent"));
    }
  } else if (descriptor.rowid_alias.has_value()) {
    return std::unexpected(InternalFailure("bound mutation target has an unexpected rowid alias"));
  }

  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(descriptor)),
                                     "unable to add the mutation write cursor descriptor");
  if (!cursor.has_value()) {
    return std::unexpected(cursor.error());
  }
  mut_->write_cursor = *cursor;
  return {};
}

LoweringResult<void> PlanLowerer::AddMutationIndexWriteCursorDescriptors(
    const BoundMutationTarget& target, const BoundUpdate* update, bool include_all_for_replace) {
  mut_->index_write_cursors.clear();
  mut_->index_write_cursors.reserve(target.indexes.size());
  const auto add_index = [&](std::size_t index_position) -> LoweringResult<void> {
    if (index_position >= target.indexes.size()) {
      return std::unexpected(InternalFailure("selected mutation index is invalid"));
    }
    const BoundIndexMaintenance& index = target.indexes[index_position];
    bool updated_by_statement = true;
    if (update != nullptr) {
      auto affected = UpdateAffectsIndex(*update, index);
      if (!affected.has_value()) {
        return std::unexpected(affected.error());
      }
      updated_by_statement = *affected;
      if (!updated_by_statement && !include_all_for_replace) {
        return {};
      }
    }
    if (index.terms.empty() || index.terms.size() > std::numeric_limits<std::uint32_t>::max() ||
        index.key_term_count == 0U || index.key_term_count >= index.terms.size()) {
      return std::unexpected(InternalFailure("bound index maintenance shape is invalid"));
    }
    WriteCursorDescriptor descriptor{
        .root_page = RootPageNumber(index.root_page.value),
        .columns = {},
        .rowid_alias = std::nullopt,
        .index_columns = {},
        .key_term_count = index.key_term_count,
        .unique = index.unique,
        .unique_not_null = index.unique_not_null,
        .storage = WriteCursorStorageKind::Index,
        .database_index = target.database_index,
    };
    descriptor.index_columns.reserve(index.terms.size());
    for (const BoundIndexTerm& term : index.terms) {
      auto collation = term.collation_name == "BINARY" ? EnsureBinarySymbol()
                                                       : SymbolForName(term.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      descriptor.index_columns.push_back(IndexColumnMetadata{
          .collation = *collation,
          .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                       : BytecodeSortOrder::Ascending,
      });
    }
    auto cursor = ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(descriptor)),
                                       "unable to add an index write cursor descriptor");
    if (!cursor.has_value()) {
      return std::unexpected(cursor.error());
    }
    mut_->index_write_cursors.push_back(MutationIndexCursor{
        .target_index = index_position,
        .cursor = *cursor,
        .updated_by_statement = updated_by_statement,
    });
    return {};
  };
  for (std::size_t index_position = 0; index_position < target.indexes.size(); ++index_position) {
    if (auto added = add_index(index_position); !added.has_value()) {
      return added;
    }
  }
  return {};
}

LoweringResult<WriteCursorId> PlanLowerer::AddSchemaWriteCursorDescriptor(
    std::uint16_t database_index) {
  WriteCursorDescriptor descriptor{
      .root_page = RootPageNumber(1),
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = true,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = true,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = true,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Integer,
                  .not_null = true,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = false,
              },
          },
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .pending_root = false,
      .storage = WriteCursorStorageKind::RowIdTable,
      .database_index = database_index,
  };
  return ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(descriptor)),
                              "unable to add the schema write cursor");
}

LoweringResult<void> PlanLowerer::AddCreateIndexDescriptors() {
  const CatalogSnapshot* catalog = bound_create_index_->catalog();
  const std::span<const BoundCreateIndexTerm> terms = bound_create_index_->terms();
  if (catalog == nullptr || bound_create_index_->table().value >= catalog->tables().size() ||
      terms.empty() || terms.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("bound CREATE INDEX metadata is invalid"));
  }
  const CatalogTable& table = catalog->table(bound_create_index_->table());
  const std::span<const BoundCreateIndexTerm> suffix_terms = bound_create_index_->suffix_terms();
  if (table.without_rowid != bound_create_index_->without_rowid() ||
      table.root_page != bound_create_index_->table_root_page() ||
      table.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("bound CREATE INDEX table metadata is invalid"));
  }
  const std::size_t total_fields = terms.size() + (table.without_rowid ? suffix_terms.size() : 1U);
  if (total_fields > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("CREATE INDEX physical field count is too large"));
  }

  ReadCursorDescriptor read_descriptor{
      .root_page = RootPageNumber(table.root_page.value),
      .storage = table.without_rowid ? CursorStorageKind::Index : CursorStorageKind::RowIdTable,
      .record_field_count = table.stored_column_count,
      .fields = {},
      .index_columns = {},
      .database_index = table.database_index,
  };
  if (table.without_rowid) {
    const std::optional<IndexId> primary_id =
        catalog->primary_key_index(bound_create_index_->table());
    if (!primary_id.has_value()) {
      return std::unexpected(InternalFailure("WITHOUT ROWID table has no primary index"));
    }
    const CatalogIndex& primary = catalog->index(*primary_id);
    if (primary.terms.empty() || primary.terms.size() > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(InternalFailure("WITHOUT ROWID primary index shape is invalid"));
    }
    read_descriptor.record_field_count = static_cast<std::uint32_t>(primary.terms.size());
    read_descriptor.index_key_field_count = static_cast<std::uint32_t>(primary.key_term_count);
    read_descriptor.index_columns.reserve(primary.terms.size());
    std::vector<std::optional<std::uint32_t>> field_by_column(table.columns.size());
    for (std::size_t term_index = 0U; term_index < primary.terms.size(); ++term_index) {
      const CatalogIndexTerm& term = primary.terms[term_index];
      const auto* column = std::get_if<ColumnId>(&term.target);
      if (column == nullptr || column->value >= table.columns.size()) {
        return std::unexpected(
            InternalFailure("WITHOUT ROWID primary record contains a non-column term"));
      }
      if (!field_by_column[column->value].has_value()) {
        field_by_column[column->value] = static_cast<std::uint32_t>(term_index);
      }
      auto collation = term.collation_name == "BINARY" ? EnsureBinarySymbol()
                                                       : SymbolForName(term.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      read_descriptor.index_columns.push_back(IndexColumnMetadata{
          .collation = *collation,
          .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                       : BytecodeSortOrder::Ascending,
      });
    }
    const auto field_for_wr_column = [&](ColumnId col_id) -> LoweringResult<CursorFieldSource> {
      if (col_id.value >= table.columns.size()) {
        return std::unexpected(InternalFailure("CREATE INDEX column is out of range"));
      }
      if (table.columns[col_id.value].is_virtual()) {
        return CursorFieldSource{.kind = CursorFieldSourceKind::Null, .record_field = 0};
      }
      if (!field_by_column[col_id.value].has_value()) {
        return std::unexpected(
            InternalFailure("WITHOUT ROWID primary record omits a table column"));
      }
      return CatalogFieldSource(table.columns[col_id.value],
                                AssumeValue(field_by_column[col_id.value]));
    };
    if (bound_create_index_->virtual_target() != nullptr) {
      read_descriptor.fields.reserve(table.columns.size());
      for (std::size_t col_idx = 0U; col_idx < table.columns.size(); ++col_idx) {
        auto field = field_for_wr_column(ColumnId{col_idx});
        if (!field.has_value()) {
          return std::unexpected(field.error());
        }
        read_descriptor.fields.push_back(*field);
      }
    } else {
      read_descriptor.fields.reserve(total_fields);
      for (const BoundCreateIndexTerm& term : terms) {
        auto field = field_for_wr_column(term.column);
        if (!field.has_value()) {
          return std::unexpected(field.error());
        }
        read_descriptor.fields.push_back(*field);
      }
      for (const BoundCreateIndexTerm& term : suffix_terms) {
        auto field = field_for_wr_column(term.column);
        if (!field.has_value()) {
          return std::unexpected(field.error());
        }
        read_descriptor.fields.push_back(*field);
      }
    }
  } else if (bound_create_index_->virtual_target() != nullptr) {
    read_descriptor.fields.reserve(table.columns.size());
    for (std::size_t col_idx = 0; col_idx < table.columns.size(); ++col_idx) {
      auto field = CatalogFieldSource(table, ColumnId{col_idx});
      if (!field.has_value()) {
        return std::unexpected(field.error());
      }
      read_descriptor.fields.push_back(*field);
    }
  } else {
    read_descriptor.fields.reserve(terms.size());
    for (const BoundCreateIndexTerm& term : terms) {
      if (term.column.value >= table.columns.size()) {
        return std::unexpected(InternalFailure("CREATE INDEX term column is out of range"));
      }
      if (term.rowid) {
        if (table.rowid_alias != term.column) {
          return std::unexpected(InternalFailure("CREATE INDEX rowid term metadata is invalid"));
        }
        read_descriptor.fields.push_back(CursorFieldSource{
            .kind = CursorFieldSourceKind::RowId,
            .record_field = 0,
        });
      } else {
        auto field = CatalogFieldSource(table, term.column);
        if (!field.has_value()) {
          return std::unexpected(field.error());
        }
        read_descriptor.fields.push_back(*field);
      }
    }
  }
  auto read_cursor =
      ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(read_descriptor)),
                           "unable to add the CREATE INDEX table cursor");
  if (!read_cursor.has_value()) {
    return std::unexpected(read_cursor.error());
  }
  mut_->create_index_table_cursor = *read_cursor;

  auto schema_cursor = AddSchemaWriteCursorDescriptor(bound_create_index_->database_index());
  if (!schema_cursor.has_value()) {
    return std::unexpected(schema_cursor.error());
  }
  mut_->schema_write_cursor = *schema_cursor;

  WriteCursorDescriptor index_descriptor{
      .root_page = RootPageNumber(0),
      .columns = {},
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = static_cast<std::uint32_t>(terms.size()),
      .unique = bound_create_index_->unique(),
      .unique_not_null = bound_create_index_->unique_not_null(),
      .pending_root = true,
      .without_rowid_index = table.without_rowid,
      .storage = WriteCursorStorageKind::Index,
      .database_index = bound_create_index_->database_index(),
  };
  OrderingRecordDescriptor sorter_descriptor{
      .field_count = static_cast<std::uint32_t>(total_fields),
      .key_field_count =
          static_cast<std::uint32_t>(table.without_rowid ? total_fields : terms.size()),
      .key_columns = {},
  };
  index_descriptor.index_columns.reserve(total_fields);
  sorter_descriptor.key_columns.reserve(table.without_rowid ? total_fields : terms.size());
  for (const BoundCreateIndexTerm& term : terms) {
    auto collation = SymbolForName(term.collation_name);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    index_descriptor.index_columns.push_back(IndexColumnMetadata{
        .collation = *collation,
        .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                     : BytecodeSortOrder::Ascending,
    });
    sorter_descriptor.key_columns.push_back(OrderingColumnMetadata{
        .collation = *collation,
        .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                     : BytecodeSortOrder::Ascending,
        .null_placement = term.order == SortOrder::Descending ? BytecodeNullPlacement::Last
                                                              : BytecodeNullPlacement::First,
    });
  }
  if (table.without_rowid) {
    for (const BoundCreateIndexTerm& term : suffix_terms) {
      auto collation = term.collation_name == "BINARY" ? EnsureBinarySymbol()
                                                       : SymbolForName(term.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      index_descriptor.index_columns.push_back(IndexColumnMetadata{
          .collation = *collation,
          .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                       : BytecodeSortOrder::Ascending,
      });
      sorter_descriptor.key_columns.push_back(OrderingColumnMetadata{
          .collation = *collation,
          .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                       : BytecodeSortOrder::Ascending,
          .null_placement = term.order == SortOrder::Descending ? BytecodeNullPlacement::Last
                                                                : BytecodeNullPlacement::First,
      });
    }
  } else {
    auto binary = SymbolForName("BINARY");
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    index_descriptor.index_columns.push_back(IndexColumnMetadata{
        .collation = *binary,
        .order = BytecodeSortOrder::Ascending,
    });
  }
  auto index_cursor =
      ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(index_descriptor)),
                           "unable to add the created index cursor");
  if (!index_cursor.has_value()) {
    return std::unexpected(index_cursor.error());
  }
  mut_->create_index_write_cursor = *index_cursor;
  sorter_descriptor.index_refill_cursor = *index_cursor;
  auto sorter = ConvertProgramResult(AssumeValue(builder_).AddSorter(std::move(sorter_descriptor)),
                                     "unable to add the CREATE INDEX sorter");
  if (!sorter.has_value()) {
    return std::unexpected(sorter.error());
  }
  mut_->create_index_sorter = *sorter;
  return {};
}

LoweringResult<void> PlanLowerer::AddAnalyzeDescriptors(const PhysicalAnalyzeMutation& analyze) {
  RootPageNumber stat1_root{0};
  if (!analyze.creates_stat1) {
    const std::optional<RootPageId> bound_root = bound_analyze_->stat1_root_page();
    if (!bound_root.has_value()) {
      return std::unexpected(InternalFailure("ANALYZE sqlite_stat1 root is missing"));
    }
    stat1_root = RootPageNumber(AssumeValue(bound_root).value);
  }
  WriteCursorDescriptor stat1_descriptor{
      .root_page = stat1_root,
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Blob,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Blob,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Blob,
              },
          },
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .pending_root = analyze.creates_stat1,
      .storage = WriteCursorStorageKind::RowIdTable,
  };
  auto stat1_cursor =
      ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(stat1_descriptor)),
                           "unable to add the sqlite_stat1 write cursor");
  if (!stat1_cursor.has_value()) {
    return std::unexpected(stat1_cursor.error());
  }
  mut_->stat1_write_cursor = *stat1_cursor;

  if (analyze.creates_stat1) {
    auto schema_cursor = AddSchemaWriteCursorDescriptor();
    if (!schema_cursor.has_value()) {
      return std::unexpected(schema_cursor.error());
    }
    mut_->schema_write_cursor = *schema_cursor;
  }

  mut_->analyze_index_cursors.reserve(bound_analyze_->indexes().size());
  for (const BoundAnalyzeIndex& index : bound_analyze_->indexes()) {
    if (index.columns.size() > std::numeric_limits<std::uint32_t>::max() ||
        index.key_term_count == 0U || index.key_term_count > index.columns.size()) {
      return std::unexpected(InternalFailure("bound ANALYZE index metadata is invalid"));
    }
    ReadCursorDescriptor descriptor{
        .root_page = RootPageNumber(index.root_page.value),
        .storage = CursorStorageKind::Index,
        .record_field_count = static_cast<std::uint32_t>(index.columns.size()),
        .fields = {},
        .index_columns = {},
        .index_key_field_count = index.unique_not_null || index.primary_without_rowid
                                     ? index.key_term_count
                                     : static_cast<std::uint32_t>(index.columns.size()),
    };
    descriptor.index_columns.reserve(index.columns.size());
    for (const BoundAnalyzeIndexColumn& column : index.columns) {
      auto collation = SymbolForName(column.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      descriptor.index_columns.push_back(IndexColumnMetadata{
          .collation = *collation,
          .order = column.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                         : BytecodeSortOrder::Ascending,
      });
    }
    auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                       "unable to add an ANALYZE index cursor");
    if (!cursor.has_value()) {
      return std::unexpected(cursor.error());
    }
    mut_->analyze_index_cursors.push_back(*cursor);
  }

  mut_->analyze_table_cursors.reserve(bound_analyze_->tables().size());
  for (const BoundAnalyzeTable& table : bound_analyze_->tables()) {
    if (table.record_field_count == 0U) {
      return std::unexpected(InternalFailure("bound ANALYZE table metadata is invalid"));
    }
    ReadCursorDescriptor descriptor{
        .root_page = RootPageNumber(table.root_page.value),
        .storage = CursorStorageKind::RowIdTable,
        .record_field_count = table.record_field_count,
        .fields = {},
        .index_columns = {},
    };
    auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                       "unable to add an ANALYZE table cursor");
    if (!cursor.has_value()) {
      return std::unexpected(cursor.error());
    }
    mut_->analyze_table_cursors.push_back(*cursor);
  }
  return {};
}

}  // namespace modern_sqlite::lowering_detail
