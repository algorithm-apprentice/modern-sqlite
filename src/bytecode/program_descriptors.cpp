#include "program_internal.hpp"

namespace modern_sqlite::bytecode_detail {

ProgramResult<std::size_t> ComputeOwnedBytes(const ProgramInput& input, const ProgramLimits& limits,
                                             OwnedByteMeasure measure) {
  std::size_t total = 0;
  const auto add = [&](std::size_t bytes) -> bool {
    return CheckedAdd(bytes, &total) && total <= limits.maximum_owned_bytes;
  };

  if (!AddArrayBytes<SqlValue>(ElementCount(input.constants, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& value : input.constants) {
    if (!add(DynamicValueBytes(value, measure))) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<std::string>(ElementCount(input.symbols, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& symbol : input.symbols) {
    if (!add(StringBytes(symbol, measure))) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<ReadCursorDescriptor>(ElementCount(input.cursors, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& cursor : input.cursors) {
    if (!AddArrayBytes<CursorFieldSource>(ElementCount(cursor.fields, measure), &total) ||
        !AddArrayBytes<IndexColumnMetadata>(ElementCount(cursor.index_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<WriteCursorDescriptor>(ElementCount(input.write_cursors, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& cursor : input.write_cursors) {
    if (!AddArrayBytes<WriteColumnDescriptor>(ElementCount(cursor.columns, measure), &total) ||
        !AddArrayBytes<IndexColumnMetadata>(ElementCount(cursor.index_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<OrderingRecordDescriptor>(ElementCount(input.sorters, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& sorter : input.sorters) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(sorter.key_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<OrderingRecordDescriptor>(ElementCount(input.top_ns, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& top_n : input.top_ns) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(top_n.key_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<OrderingRecordDescriptor>(ElementCount(input.relations, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& relation : input.relations) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(relation.key_columns, measure),
                                               &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<RecordComparisonDescriptor>(ElementCount(input.record_comparisons, measure),
                                                 &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& comparison : input.record_comparisons) {
    if (!AddArrayBytes<RecordComparisonColumnMetadata>(
            ElementCount(comparison.key_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<ResultColumnMetadata>(ElementCount(input.result_columns, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& column : input.result_columns) {
    const std::size_t declared_type_bytes =
        column.declared_type
            .transform([measure](const std::string& value) { return StringBytes(value, measure); })
            .value_or(0);
    if (!add(StringBytes(column.name, measure)) || !add(declared_type_bytes)) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<Instruction>(ElementCount(input.instructions, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  if (!AddArrayBytes<AggregateDescriptor>(ElementCount(input.aggregates, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  if (!AddArrayBytes<WindowDescriptor>(ElementCount(input.windows, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const WindowDescriptor& win : input.windows) {
    if (!AddArrayBytes<WindowInvocationDescriptor>(ElementCount(win.invocations, measure),
                                                   &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
    for (const WindowInvocationDescriptor& inv : win.invocations) {
      if (!AddArrayBytes<WindowColumnKeyDescriptor>(ElementCount(inv.partition_by, measure),
                                                    &total) ||
          !AddArrayBytes<WindowColumnKeyDescriptor>(ElementCount(inv.order_by, measure), &total) ||
          !AddArrayBytes<std::uint32_t>(ElementCount(inv.argument_fields, measure), &total) ||
          total > limits.maximum_owned_bytes) {
        return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
      }
    }
  }
  if (!AddArrayBytes<ConflictDeleteDescriptor>(ElementCount(input.conflict_deletes, measure),
                                               &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const ConflictDeleteDescriptor& desc : input.conflict_deletes) {
    if (!AddArrayBytes<std::optional<ConstantId>>(
            ElementCount(desc.missing_column_constants, measure), &total) ||
        !AddArrayBytes<ConflictDeleteIndexEntry>(ElementCount(desc.indexes, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
    for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
      if (!AddArrayBytes<std::optional<std::uint32_t>>(ElementCount(entry.term_columns, measure),
                                                       &total) ||
          total > limits.maximum_owned_bytes) {
        return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
      }
    }
  }
  if (!AddArrayBytes<SubroutineDescriptor>(ElementCount(input.subroutines, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  if (!AddArrayBytes<CoroutineDescriptor>(ElementCount(input.coroutines, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  return total;
}

void NormalizeRequiresDatabaseSnapshot(ProgramInput& input) noexcept {
  input.requires_database_snapshot =
      input.requires_database_snapshot ||
      input.transaction_access == ProgramTransactionAccess::kWrite ||
      std::ranges::any_of(input.cursors,
                          [](const ReadCursorDescriptor& cursor) {
                            return !IsEphemeralCursor(cursor.storage) &&
                                   cursor.storage != CursorStorageKind::kVirtualTable;
                          }) ||
      !input.write_cursors.empty();
}

ProgramInput CloneProgramInput(const ProgramInput& input) {
  ProgramInput clone;
  clone.schema_version = input.schema_version;
  clone.statement_kind = input.statement_kind;
  clone.transaction_access = input.transaction_access;
  clone.rollback_mode = input.rollback_mode;
  clone.write_effects = input.write_effects;
  clone.mutation_result = input.mutation_result;
  clone.register_count = input.register_count;
  clone.parameter_count = input.parameter_count;
  clone.once_site_count = input.once_site_count;
  clone.requires_database_snapshot = input.requires_database_snapshot;

  clone.constants.reserve(input.constants.size());
  for (const auto& value : input.constants) {
    clone.constants.push_back(value.Clone());
  }

  clone.symbols.reserve(input.symbols.size());
  for (const auto& symbol : input.symbols) {
    clone.symbols.emplace_back(symbol.data(), symbol.size());
  }

  clone.cursors.reserve(input.cursors.size());
  for (const auto& cursor : input.cursors) {
    clone.cursors.push_back(ReadCursorDescriptor{
        .root_page = cursor.root_page,
        .storage = cursor.storage,
        .record_field_count = cursor.record_field_count,
        .fields = std::vector<CursorFieldSource>(cursor.fields.begin(), cursor.fields.end()),
        .index_columns = std::vector<IndexColumnMetadata>(cursor.index_columns.begin(),
                                                          cursor.index_columns.end()),
        .relation = cursor.relation,
        .index_key_field_count = cursor.index_key_field_count,
        .virtual_table = cursor.virtual_table,
    });
  }

  clone.write_cursors.reserve(input.write_cursors.size());
  for (const auto& cursor : input.write_cursors) {
    clone.write_cursors.push_back(WriteCursorDescriptor{
        .root_page = cursor.root_page,
        .columns = std::vector<WriteColumnDescriptor>(cursor.columns.begin(), cursor.columns.end()),
        .rowid_alias = cursor.rowid_alias,
        .index_columns = std::vector<IndexColumnMetadata>(cursor.index_columns.begin(),
                                                          cursor.index_columns.end()),
        .key_term_count = cursor.key_term_count,
        .unique = cursor.unique,
        .unique_not_null = cursor.unique_not_null,
        .pending_root = cursor.pending_root,
        .storage = cursor.storage,
    });
  }

  clone.sorters.reserve(input.sorters.size());
  for (const auto& sorter : input.sorters) {
    clone.sorters.push_back(OrderingRecordDescriptor{
        .field_count = sorter.field_count,
        .key_field_count = sorter.key_field_count,
        .key_columns = std::vector<OrderingColumnMetadata>(sorter.key_columns.begin(),
                                                           sorter.key_columns.end()),
        .relation_purpose = sorter.relation_purpose,
        .index_refill_cursor = sorter.index_refill_cursor,
        .track_nulls = sorter.track_nulls,
    });
  }

  clone.top_ns.reserve(input.top_ns.size());
  for (const auto& top_n : input.top_ns) {
    clone.top_ns.push_back(OrderingRecordDescriptor{
        .field_count = top_n.field_count,
        .key_field_count = top_n.key_field_count,
        .key_columns =
            std::vector<OrderingColumnMetadata>(top_n.key_columns.begin(), top_n.key_columns.end()),
        .relation_purpose = top_n.relation_purpose,
        .index_refill_cursor = top_n.index_refill_cursor,
        .track_nulls = top_n.track_nulls,
    });
  }

  clone.relations.reserve(input.relations.size());
  for (const auto& relation : input.relations) {
    clone.relations.push_back(OrderingRecordDescriptor{
        .field_count = relation.field_count,
        .key_field_count = relation.key_field_count,
        .key_columns = std::vector<OrderingColumnMetadata>(relation.key_columns.begin(),
                                                           relation.key_columns.end()),
        .relation_purpose = relation.relation_purpose,
        .index_refill_cursor = relation.index_refill_cursor,
        .track_nulls = relation.track_nulls,
    });
  }

  clone.record_comparisons.reserve(input.record_comparisons.size());
  for (const auto& comparison : input.record_comparisons) {
    clone.record_comparisons.push_back(RecordComparisonDescriptor{
        .field_count = comparison.field_count,
        .key_columns = std::vector<RecordComparisonColumnMetadata>(comparison.key_columns.begin(),
                                                                   comparison.key_columns.end()),
    });
  }

  clone.result_columns.reserve(input.result_columns.size());
  for (const auto& column : input.result_columns) {
    clone.result_columns.push_back(ResultColumnMetadata{
        .name = std::string(column.name.data(), column.name.size()),
        .declared_type = column.declared_type.transform(
            [](const std::string& value) { return std::string(value.data(), value.size()); }),
        .affinity = column.affinity,
    });
  }

  clone.instructions.assign(input.instructions.begin(), input.instructions.end());
  clone.aggregates.assign(input.aggregates.begin(), input.aggregates.end());
  clone.windows.assign(input.windows.begin(), input.windows.end());
  clone.conflict_deletes.assign(input.conflict_deletes.begin(), input.conflict_deletes.end());
  clone.subroutines.assign(input.subroutines.begin(), input.subroutines.end());
  clone.coroutines.assign(input.coroutines.begin(), input.coroutines.end());
  NormalizeRequiresDatabaseSnapshot(clone);
  return clone;
}

ProgramResult<void> CheckCounts(const ProgramInput& input, const ProgramLimits& limits) {
  if (input.instructions.empty()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kEmptyProgram));
  }
  if (input.instructions.size() > limits.maximum_instructions ||
      input.instructions.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kInstructionLimitExceeded));
  }
  if (input.once_site_count > input.instructions.size()) {
    return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOnceSite, ProgramError::kNoInstruction,
                                   input.once_site_count));
  }
  if (static_cast<std::size_t>(input.register_count) > limits.maximum_registers) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kRegisterLimitExceeded));
  }
  if (input.cursors.size() > limits.maximum_cursors ||
      input.write_cursors.size() > limits.maximum_cursors - input.cursors.size() ||
      input.cursors.size() > std::numeric_limits<std::uint32_t>::max() ||
      input.write_cursors.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kCursorLimitExceeded));
  }
  if (input.sorters.size() > limits.maximum_sorters ||
      input.sorters.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kSorterLimitExceeded));
  }
  if (input.top_ns.size() > limits.maximum_top_ns ||
      input.top_ns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kTopNLimitExceeded));
  }
  if (input.relations.size() > limits.maximum_relations ||
      input.relations.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kRelationLimitExceeded));
  }
  if (input.record_comparisons.size() > limits.maximum_record_comparisons ||
      input.record_comparisons.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kRecordComparisonLimitExceeded));
  }
  if (static_cast<std::size_t>(input.parameter_count) > limits.maximum_parameters) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kParameterLimitExceeded));
  }
  if (input.constants.size() > limits.maximum_constants ||
      input.constants.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kConstantLimitExceeded));
  }
  if (input.symbols.size() > limits.maximum_symbols ||
      input.symbols.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kSymbolLimitExceeded));
  }
  if (input.result_columns.size() > limits.maximum_result_columns ||
      input.result_columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kResultColumnLimitExceeded));
  }
  if (input.aggregates.size() > limits.maximum_aggregates ||
      input.aggregates.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kAggregateLimitExceeded));
  }
  if (input.windows.size() > limits.maximum_aggregates ||
      input.windows.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kAggregateLimitExceeded));
  }
  if (input.conflict_deletes.size() > limits.maximum_cursors ||
      input.conflict_deletes.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kCursorLimitExceeded));
  }
  if (input.subroutines.size() > input.instructions.size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kInvalidSubroutineDescriptor));
  }
  if (input.coroutines.size() > input.instructions.size() - input.subroutines.size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidCoroutineDescriptor));
  }
  return {};
}

ProgramResult<void> CheckExecutionMetadata(const ProgramInput& input) {
  if (!IsValid(input.statement_kind) || !IsValid(input.transaction_access) ||
      !IsValid(input.rollback_mode)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kInvalidEnumValue));
  }
  const bool is_select = input.statement_kind == ProgramStatementKind::kSelect;
  const bool is_insert = input.statement_kind == ProgramStatementKind::kInsert;
  const bool is_update = input.statement_kind == ProgramStatementKind::kUpdate;
  const bool is_delete = input.statement_kind == ProgramStatementKind::kDelete;
  const bool is_create_table = input.statement_kind == ProgramStatementKind::kCreateTable;
  const bool is_create_index = input.statement_kind == ProgramStatementKind::kCreateIndex;
  const bool is_schema_ddl = input.statement_kind == ProgramStatementKind::kSchemaDdl;
  const bool is_analyze = input.statement_kind == ProgramStatementKind::kAnalyze;
  const bool read_ddl = (is_create_table || is_create_index || is_schema_ddl) &&
                        input.transaction_access == ProgramTransactionAccess::kRead;
  const bool mutation_results_valid =
      (is_select && !input.mutation_result.publishes_changes &&
       !input.mutation_result.publishes_last_insert_rowid) ||
      (is_insert && input.mutation_result.publishes_changes &&
       input.mutation_result.publishes_last_insert_rowid) ||
      ((is_update || is_delete) && input.mutation_result.publishes_changes &&
       !input.mutation_result.publishes_last_insert_rowid) ||
      ((is_create_table || is_create_index || is_schema_ddl || is_analyze) &&
       !input.mutation_result.publishes_changes &&
       !input.mutation_result.publishes_last_insert_rowid);
  if ((is_select && input.transaction_access != ProgramTransactionAccess::kRead) ||
      (!is_select && !read_ddl && input.transaction_access != ProgramTransactionAccess::kWrite) ||
      (read_ddl &&
       (!input.requires_database_snapshot ||
        input.rollback_mode != ProgramRollbackMode::kStatement ||
        input.write_effects != ProgramWriteEffects{} || !input.write_cursors.empty())) ||
      (is_select && input.rollback_mode != ProgramRollbackMode::kTransaction) ||
      (is_select && (input.write_effects.multi_write || input.write_effects.may_abort)) ||
      (is_select && !input.write_cursors.empty()) ||
      (!is_select && !input.result_columns.empty()) || !mutation_results_valid) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kInvalidExecutionMetadata));
  }
  return {};
}

ProgramResult<void> CheckDescriptors(const ProgramInput& input) {
  const auto check_ordering_columns = [&](std::span<const OrderingColumnMetadata> columns,
                                          std::size_t descriptor_index) -> ProgramResult<void> {
    for (const OrderingColumnMetadata& column : columns) {
      if (column.collation.value() >= input.symbols.size() || !IsValid(column.order) ||
          !IsValid(column.null_placement)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor,
                                       ProgramError::kNoInstruction, descriptor_index));
      }
    }
    return {};
  };
  const auto check_ordering_descriptor = [&](const OrderingRecordDescriptor& descriptor,
                                             std::size_t descriptor_index, bool relation = false,
                                             bool sorter = false) -> ProgramResult<void> {
    const bool probe_membership =
        descriptor.relation_purpose == RelationPurpose::ReusableMembership ||
        descriptor.relation_purpose == RelationPurpose::ScopedMembership;
    const bool materialized = descriptor.relation_purpose == RelationPurpose::kMaterialized;
    const bool queue = descriptor.relation_purpose == RelationPurpose::kQueue;
    if (descriptor.field_count == 0U || descriptor.key_field_count == 0U ||
        descriptor.key_field_count > descriptor.field_count ||
        descriptor.key_columns.size() != descriptor.key_field_count ||
        (descriptor.relation_purpose == RelationPurpose::kLookup &&
         descriptor.key_field_count != descriptor.field_count) ||
        (descriptor.relation_purpose != RelationPurpose::kMembership &&
         (!relation || (descriptor.relation_purpose != RelationPurpose::kLookup &&
                        !probe_membership && !materialized && !queue))) ||
        (descriptor.track_nulls && !probe_membership) ||
        (probe_membership &&
         (descriptor.field_count != 1U ||
          descriptor.key_columns.front().order != BytecodeSortOrder::kAscending ||
          descriptor.key_columns.front().null_placement != BytecodeNullPlacement::kFirst)) ||
        (materialized &&
         (descriptor.field_count >= kMaximumRecordFieldCount || descriptor.key_field_count != 1U ||
          descriptor.key_columns.front().order != BytecodeSortOrder::kAscending ||
          descriptor.key_columns.front().null_placement != BytecodeNullPlacement::kFirst)) ||
        (queue &&
         (descriptor.field_count >= kMaximumRecordFieldCount ||
          descriptor.key_columns.back().order != BytecodeSortOrder::kAscending ||
          descriptor.key_columns.back().null_placement != BytecodeNullPlacement::kFirst)) ||
        (descriptor.index_refill_cursor.has_value() && !sorter)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor,
                                     ProgramError::kNoInstruction, descriptor_index));
    }
    return check_ordering_columns(descriptor.key_columns, descriptor_index);
  };

  for (std::size_t cursor_index = 0; cursor_index < input.cursors.size(); ++cursor_index) {
    const auto& cursor = input.cursors[cursor_index];
    const bool ephemeral = IsEphemeralCursor(cursor.storage);
    const bool virtual_table = cursor.storage == CursorStorageKind::kVirtualTable;
    if ((ephemeral || virtual_table) ? cursor.root_page.value() != 0U
                                     : cursor.root_page.value() == 0U) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidRootPage, ProgramError::kNoInstruction, cursor_index));
    }
    if (!IsValid(cursor.storage) || cursor.record_field_count == 0 ||
        cursor.fields.size() > std::numeric_limits<std::uint32_t>::max() ||
        cursor.index_columns.size() > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }
    if (cursor.storage == CursorStorageKind::kIndex
            ? cursor.index_key_field_count == 0U ||
                  cursor.index_key_field_count >= std::numeric_limits<std::uint16_t>::max() ||
                  cursor.index_key_field_count > cursor.index_columns.size() ||
                  cursor.index_columns.size() > std::numeric_limits<std::uint16_t>::max()
            : cursor.index_key_field_count != 0U) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }

    if (virtual_table) {
      const bool valid_vtab = cursor.virtual_table.has_value() && !cursor.relation.has_value() &&
                              cursor.index_columns.empty() &&
                              cursor.virtual_table->table_name.value() < input.symbols.size() &&
                              cursor.virtual_table->module_name.value() < input.symbols.size();
      if (!valid_vtab) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    } else if (ephemeral) {
      if (cursor.virtual_table.has_value() || !cursor.relation.has_value() ||
          cursor.relation->value() >= input.relations.size() || !cursor.index_columns.empty()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      const OrderingRecordDescriptor& owner = input.relations[cursor.relation->value()];
      const bool valid_owner = cursor.storage == CursorStorageKind::kEphemeralIndex
                                   ? (owner.relation_purpose == RelationPurpose::kLookup &&
                                      owner.field_count == cursor.record_field_count)
                                   : (owner.relation_purpose == RelationPurpose::kMaterialized &&
                                      owner.field_count < kMaximumRecordFieldCount &&
                                      cursor.record_field_count == owner.field_count + 1U);
      if (!valid_owner) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    } else if (cursor.virtual_table.has_value() || cursor.relation.has_value() ||
               (cursor.storage == CursorStorageKind::kRowIdTable
                    ? !cursor.index_columns.empty()
                    : cursor.index_columns.size() != cursor.record_field_count)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }

    for (const auto& field : cursor.fields) {
      if (!IsValid(field.kind) || !IsValid(field.missing_value_kind)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      if (field.kind == CursorFieldSourceKind::kRecordField) {
        const bool constant_is_valid =
            field.missing_value_kind == MissingFieldValueKind::kConstant &&
            field.missing_value.has_value() &&
            field.missing_value->value() < input.constants.size();
        const bool no_constant_is_valid =
            field.missing_value_kind != MissingFieldValueKind::kConstant &&
            !field.missing_value.has_value();
        if (field.record_field >= cursor.record_field_count ||
            (!constant_is_valid && !no_constant_is_valid)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
      } else if (field.kind == CursorFieldSourceKind::kNull) {
        if (field.record_field != 0 || field.missing_value_kind != MissingFieldValueKind::kNull ||
            field.missing_value.has_value()) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
      } else if (cursor.storage != CursorStorageKind::kRowIdTable || field.record_field != 0 ||
                 field.missing_value_kind != MissingFieldValueKind::kNull ||
                 field.missing_value.has_value()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    }

    for (const auto& column : cursor.index_columns) {
      if (column.collation.value() >= input.symbols.size() || !IsValid(column.order)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    }
  }
  for (std::size_t cursor_index = 0; cursor_index < input.write_cursors.size(); ++cursor_index) {
    const WriteCursorDescriptor& cursor = input.write_cursors[cursor_index];
    const bool root_is_valid =
        cursor.pending_root ? cursor.root_page.value() == 0 : cursor.root_page.value() != 0;
    if (!root_is_valid) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidRootPage, ProgramError::kNoInstruction, cursor_index));
    }
    if (!IsValid(cursor.storage)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }
    if (cursor.storage == WriteCursorStorageKind::kRowIdTable) {
      if (cursor.columns.empty() ||
          cursor.columns.size() > std::numeric_limits<std::uint32_t>::max() ||
          (cursor.rowid_alias.has_value() && *cursor.rowid_alias >= cursor.columns.size()) ||
          !cursor.index_columns.empty() || cursor.key_term_count != 0U || cursor.unique ||
          cursor.unique_not_null) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      std::optional<std::uint32_t> rowid_alias;
      for (std::size_t column_index = 0; column_index < cursor.columns.size(); ++column_index) {
        const WriteColumnDescriptor& column = cursor.columns[column_index];
        if (!IsValid(column.affinity) ||
            (column.default_value.has_value() &&
             column.default_value->value() >= input.constants.size())) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
        if (column.rowid_alias) {
          if (rowid_alias.has_value()) {
            return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                           ProgramError::kNoInstruction, cursor_index));
          }
          rowid_alias = static_cast<std::uint32_t>(column_index);
        }
      }
      if (cursor.rowid_alias != rowid_alias) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    } else {
      if (!cursor.columns.empty() || cursor.rowid_alias.has_value() ||
          cursor.index_columns.empty() ||
          cursor.index_columns.size() > std::numeric_limits<std::uint32_t>::max() ||
          cursor.key_term_count == 0U || cursor.key_term_count >= cursor.index_columns.size() ||
          (cursor.unique_not_null && !cursor.unique)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      for (const IndexColumnMetadata& column : cursor.index_columns) {
        if (column.collation.value() >= input.symbols.size() || !IsValid(column.order)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
      }
    }
  }
  std::vector<bool> index_refill_targets;
  for (std::size_t sorter_index = 0; sorter_index < input.sorters.size(); ++sorter_index) {
    const OrderingRecordDescriptor& sorter = input.sorters[sorter_index];
    if (auto checked = check_ordering_descriptor(sorter, sorter_index, false, true); !checked) {
      return checked;
    }
    if (!sorter.index_refill_cursor.has_value()) {
      continue;
    }
    const std::size_t target = sorter.index_refill_cursor->value();
    const auto invalid_refill = [&]() {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor,
                                     ProgramError::kNoInstruction, sorter_index));
    };
    if (input.statement_kind != ProgramStatementKind::kCreateIndex ||
        !input.write_effects.multi_write || !input.write_effects.may_abort ||
        target >= input.write_cursors.size()) {
      return invalid_refill();
    }
    const WriteCursorDescriptor& cursor = input.write_cursors[target];
    if (cursor.storage != WriteCursorStorageKind::kIndex || !cursor.pending_root ||
        sorter.field_count != cursor.index_columns.size() ||
        sorter.key_field_count != cursor.key_term_count ||
        sorter.field_count - sorter.key_field_count != 1U ||
        cursor.index_columns.back().order != BytecodeSortOrder::kAscending) {
      return invalid_refill();
    }
    for (std::size_t term = 0; term < sorter.key_columns.size(); ++term) {
      const OrderingColumnMetadata& column = sorter.key_columns[term];
      const IndexColumnMetadata& index_column = cursor.index_columns[term];
      const BytecodeNullPlacement nulls = column.order == BytecodeSortOrder::kDescending
                                              ? BytecodeNullPlacement::kLast
                                              : BytecodeNullPlacement::kFirst;
      if (column.collation != index_column.collation || column.order != index_column.order ||
          column.null_placement != nulls) {
        return invalid_refill();
      }
    }
    if (index_refill_targets.empty()) {
      index_refill_targets.resize(input.write_cursors.size(), false);
    }
    if (index_refill_targets[target]) {
      return invalid_refill();
    }
    index_refill_targets[target] = true;
  }
  for (std::size_t top_n_index = 0; top_n_index < input.top_ns.size(); ++top_n_index) {
    if (auto checked = check_ordering_descriptor(input.top_ns[top_n_index], top_n_index);
        !checked) {
      return checked;
    }
  }
  for (std::size_t relation_index = 0; relation_index < input.relations.size(); ++relation_index) {
    if (auto checked =
            check_ordering_descriptor(input.relations[relation_index], relation_index, true);
        !checked) {
      return checked;
    }
  }
  for (std::size_t comparison_index = 0; comparison_index < input.record_comparisons.size();
       ++comparison_index) {
    const RecordComparisonDescriptor& descriptor = input.record_comparisons[comparison_index];
    if (descriptor.field_count == 0U || descriptor.key_columns.empty() ||
        descriptor.key_columns.size() > std::numeric_limits<std::uint32_t>::max() ||
        std::ranges::any_of(descriptor.key_columns, [&](const RecordComparisonColumnMetadata& key) {
          return key.field_index >= descriptor.field_count;
        })) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor,
                                     ProgramError::kNoInstruction, comparison_index));
    }
    for (const RecordComparisonColumnMetadata& key : descriptor.key_columns) {
      if (auto checked = check_ordering_columns(std::span{&key.ordering, 1}, comparison_index);
          !checked) {
        return checked;
      }
    }
  }
  for (std::size_t aggregate_index = 0; aggregate_index < input.aggregates.size();
       ++aggregate_index) {
    const AggregateDescriptor& descriptor = input.aggregates[aggregate_index];
    if (descriptor.function.value() >= input.symbols.size() ||
        descriptor.collation.value() >= input.symbols.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                     ProgramError::kNoInstruction, aggregate_index));
    }
  }
  for (std::size_t win_index = 0; win_index < input.windows.size(); ++win_index) {
    const WindowDescriptor& win = input.windows[win_index];
    if (win.input_field_count == 0U || win.passthrough_count > win.input_field_count ||
        win.invocations.empty()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                     ProgramError::kNoInstruction, win_index));
    }
    for (const WindowInvocationDescriptor& inv : win.invocations) {
      if (static_cast<std::uint8_t>(inv.kind) >
              static_cast<std::uint8_t>(BytecodeWindowFunctionKind::kLead) ||
          static_cast<std::uint8_t>(inv.frame_units) >
              static_cast<std::uint8_t>(BytecodeWindowFrameUnits::kGroups) ||
          static_cast<std::uint8_t>(inv.start_kind) >
              static_cast<std::uint8_t>(BytecodeWindowFrameBoundKind::kUnboundedFollowing) ||
          static_cast<std::uint8_t>(inv.end_kind) >
              static_cast<std::uint8_t>(BytecodeWindowFrameBoundKind::kUnboundedFollowing) ||
          static_cast<std::uint8_t>(inv.exclude) >
              static_cast<std::uint8_t>(BytecodeWindowFrameExclude::kTies)) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidEnumValue, ProgramError::kNoInstruction, win_index));
      }
      const bool start_needs_offset = inv.start_kind == BytecodeWindowFrameBoundKind::kPreceding ||
                                      inv.start_kind == BytecodeWindowFrameBoundKind::kFollowing;
      const bool end_needs_offset = inv.end_kind == BytecodeWindowFrameBoundKind::kPreceding ||
                                    inv.end_kind == BytecodeWindowFrameBoundKind::kFollowing;
      const std::size_t argc = inv.argument_fields.size();
      const bool valid_arity = inv.kind == BytecodeWindowFunctionKind::kAggregate ||
                               ((inv.kind == BytecodeWindowFunctionKind::kRowNumber ||
                                 inv.kind == BytecodeWindowFunctionKind::kRank ||
                                 inv.kind == BytecodeWindowFunctionKind::kDenseRank ||
                                 inv.kind == BytecodeWindowFunctionKind::kPercentRank ||
                                 inv.kind == BytecodeWindowFunctionKind::kCumeDist) &&
                                argc == 0U) ||
                               ((inv.kind == BytecodeWindowFunctionKind::kNtile ||
                                 inv.kind == BytecodeWindowFunctionKind::kFirstValue ||
                                 inv.kind == BytecodeWindowFunctionKind::kLastValue) &&
                                argc == 1U) ||
                               (inv.kind == BytecodeWindowFunctionKind::kNthValue && argc == 2U) ||
                               ((inv.kind == BytecodeWindowFunctionKind::kLag ||
                                 inv.kind == BytecodeWindowFunctionKind::kLead) &&
                                argc >= 1U && argc <= 3U);
      const bool range_offset_valid = inv.frame_units != BytecodeWindowFrameUnits::kRange ||
                                      (!start_needs_offset && !end_needs_offset) ||
                                      inv.order_by.size() == 1U;
      if (!valid_arity || !range_offset_valid ||
          inv.start_bound_slot.has_value() != start_needs_offset ||
          inv.end_bound_slot.has_value() != end_needs_offset ||
          (inv.kind != BytecodeWindowFunctionKind::kAggregate &&
           (inv.aggregate_function.has_value() || inv.filter_field.has_value())) ||
          inv.aggregate_collation.value() >= input.symbols.size() ||
          (inv.kind == BytecodeWindowFunctionKind::kAggregate &&
           (!inv.aggregate_function.has_value() ||
            inv.aggregate_function->value() >= input.symbols.size())) ||
          (inv.filter_field.has_value() && *inv.filter_field >= win.input_field_count) ||
          (inv.start_bound_slot.has_value() && *inv.start_bound_slot >= win.bound_count) ||
          (inv.end_bound_slot.has_value() && *inv.end_bound_slot >= win.bound_count)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                       ProgramError::kNoInstruction, win_index));
      }
      for (const WindowColumnKeyDescriptor& key : inv.partition_by) {
        if (!IsValid(key.order) || !IsValid(key.null_placement)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue,
                                         ProgramError::kNoInstruction, win_index));
        }
        if (key.field_index >= win.input_field_count ||
            key.collation.value() >= input.symbols.size()) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                         ProgramError::kNoInstruction, win_index));
        }
      }
      for (const WindowColumnKeyDescriptor& key : inv.order_by) {
        if (!IsValid(key.order) || !IsValid(key.null_placement)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue,
                                         ProgramError::kNoInstruction, win_index));
        }
        if (key.field_index >= win.input_field_count ||
            key.collation.value() >= input.symbols.size()) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                         ProgramError::kNoInstruction, win_index));
        }
      }
      for (const std::uint32_t arg : inv.argument_fields) {
        if (arg >= win.input_field_count) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                         ProgramError::kNoInstruction, win_index));
        }
      }
    }
  }
  for (std::size_t cd_index = 0; cd_index < input.conflict_deletes.size(); ++cd_index) {
    const ConflictDeleteDescriptor& desc = input.conflict_deletes[cd_index];
    if (desc.table_cursor.value() >= input.write_cursors.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cd_index));
    }
    const WriteCursorDescriptor& table_cursor = input.write_cursors[desc.table_cursor.value()];
    if (table_cursor.storage != WriteCursorStorageKind::kRowIdTable ||
        desc.missing_column_constants.size() != table_cursor.columns.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cd_index));
    }
    for (const std::optional<ConstantId>& constant : desc.missing_column_constants) {
      if (constant.has_value() && constant->value() >= input.constants.size()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidConstant,
                                       ProgramError::kNoInstruction, constant->value()));
      }
    }
    for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
      if (entry.index_cursor.value() >= input.write_cursors.size()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cd_index));
      }
      const WriteCursorDescriptor& index_cursor = input.write_cursors[entry.index_cursor.value()];
      if (index_cursor.storage != WriteCursorStorageKind::kIndex ||
          entry.term_columns.size() != index_cursor.index_columns.size()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cd_index));
      }
      for (const std::optional<std::uint32_t>& col : entry.term_columns) {
        if (col.has_value() &&
            (*col >= table_cursor.columns.size() ||
             (table_cursor.rowid_alias.has_value() && *col == *table_cursor.rowid_alias))) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cd_index));
        }
      }
    }
  }
  return {};
}

ProgramResult<void> CheckTextAndMetadata(const ProgramInput& input) {
  for (std::size_t index = 0; index < input.symbols.size(); ++index) {
    if (!IsValidText(input.symbols[index], false)) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidText, ProgramError::kNoInstruction, index));
    }
  }
  for (std::size_t index = 0; index < input.result_columns.size(); ++index) {
    const auto& column = input.result_columns[index];
    const bool declared_type_is_valid =
        column.declared_type
            .transform([](const std::string& value) { return IsValidText(value, true); })
            .value_or(true);
    if (!IsValidText(column.name, true) || !declared_type_is_valid || !IsValid(column.affinity)) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidText, ProgramError::kNoInstruction, index));
    }
  }
  return {};
}

}  // namespace modern_sqlite::bytecode_detail
