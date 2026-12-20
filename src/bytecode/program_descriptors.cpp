#include "modern_sqlite/bytecode/program_pool.hpp"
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
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& value : input.constants) {
    if (!add(DynamicValueBytes(value, measure))) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<std::string>(ElementCount(input.symbols, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& symbol : input.symbols) {
    if (!add(StringBytes(symbol, measure))) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<ReadCursorDescriptor>(ElementCount(input.cursors, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& cursor : input.cursors) {
    if (!AddArrayBytes<CursorFieldSource>(ElementCount(cursor.fields, measure), &total) ||
        !AddArrayBytes<IndexColumnMetadata>(ElementCount(cursor.index_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<WriteCursorDescriptor>(ElementCount(input.write_cursors, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& cursor : input.write_cursors) {
    if (!AddArrayBytes<WriteColumnDescriptor>(ElementCount(cursor.columns, measure), &total) ||
        !AddArrayBytes<IndexColumnMetadata>(ElementCount(cursor.index_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<OrderingRecordDescriptor>(ElementCount(input.sorters, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& sorter : input.sorters) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(sorter.key_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<OrderingRecordDescriptor>(ElementCount(input.top_ns, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& top_n : input.top_ns) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(top_n.key_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<HashGroupDescriptor>(ElementCount(input.hash_groups, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& hg : input.hash_groups) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(hg.key_columns, measure), &total) ||
        !AddArrayBytes<AggregateDescriptor>(ElementCount(hg.aggregates, measure), &total) ||
        !AddArrayBytes<std::uint8_t>(ElementCount(hg.aggregate_has_filter, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<HashJoinDescriptor>(ElementCount(input.hash_joins, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& hj : input.hash_joins) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(hj.key_columns, measure), &total) ||
        !AddArrayBytes<std::uint8_t>(ElementCount(hj.key_reject_null, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<OrderingRecordDescriptor>(ElementCount(input.relations, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& relation : input.relations) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(relation.key_columns, measure),
                                               &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<RecordComparisonDescriptor>(ElementCount(input.record_comparisons, measure),
                                                 &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& comparison : input.record_comparisons) {
    if (!AddArrayBytes<RecordComparisonColumnMetadata>(
            ElementCount(comparison.key_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<ResultColumnMetadata>(ElementCount(input.result_columns, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const auto& column : input.result_columns) {
    const std::size_t declared_type_bytes =
        column.declared_type
            .transform([measure](const std::string& value) { return StringBytes(value, measure); })
            .value_or(0);
    if (!add(StringBytes(column.name, measure)) || !add(declared_type_bytes)) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<Instruction>(ElementCount(input.instructions, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (!AddArrayBytes<AggregateDescriptor>(ElementCount(input.aggregates, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (!AddArrayBytes<WindowDescriptor>(ElementCount(input.windows, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const WindowDescriptor& win : input.windows) {
    if (!AddArrayBytes<WindowInvocationDescriptor>(ElementCount(win.invocations, measure),
                                                   &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
    for (const WindowInvocationDescriptor& inv : win.invocations) {
      if (!AddArrayBytes<WindowColumnKeyDescriptor>(ElementCount(inv.partition_by, measure),
                                                    &total) ||
          !AddArrayBytes<WindowColumnKeyDescriptor>(ElementCount(inv.order_by, measure), &total) ||
          !AddArrayBytes<std::uint32_t>(ElementCount(inv.argument_fields, measure), &total) ||
          total > limits.maximum_owned_bytes) {
        return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
      }
    }
  }
  if (!AddArrayBytes<ConflictDeleteDescriptor>(ElementCount(input.conflict_deletes, measure),
                                               &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const ConflictDeleteDescriptor& desc : input.conflict_deletes) {
    if (!AddArrayBytes<std::optional<ConstantId>>(
            ElementCount(desc.missing_column_constants, measure), &total) ||
        !AddArrayBytes<ConflictDeleteIndexEntry>(ElementCount(desc.indexes, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
    for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
      if (!AddArrayBytes<std::optional<std::uint32_t>>(ElementCount(entry.term_columns, measure),
                                                       &total) ||
          total > limits.maximum_owned_bytes) {
        return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
      }
    }
  }
  if (!AddArrayBytes<SubroutineDescriptor>(ElementCount(input.subroutines, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (!AddArrayBytes<CoroutineDescriptor>(ElementCount(input.coroutines, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  return total;
}

OwnedBytesSummary ComputeOwnedBytesSummary(const ProgramInput& input,
                                           const ProgramLimits& limits) noexcept {
  OwnedBytesSummary summary{};
  const std::size_t max_bytes = limits.maximum_owned_bytes;
  const auto empty_bounded = [](const auto& vec, std::size_t max_cap) noexcept {
    return vec.empty() && vec.capacity() <= max_cap;
  };
  // Fast zero-overflow-branch path for typical small/medium queries with default or large limits.
  if (max_bytes >= (std::size_t{1} << 20U) && empty_bounded(input.write_cursors, 64U) &&
      empty_bounded(input.hash_joins, 64U) && empty_bounded(input.record_comparisons, 64U) &&
      empty_bounded(input.windows, 64U) && empty_bounded(input.conflict_deletes, 64U) &&
      empty_bounded(input.subroutines, 64U) && empty_bounded(input.coroutines, 64U) &&
      input.instructions.capacity() <= 4096U && input.constants.capacity() <= 4096U &&
      input.symbols.capacity() <= 4096U && input.cursors.capacity() <= 256U &&
      input.sorters.capacity() <= 64U && input.top_ns.capacity() <= 64U &&
      input.relations.capacity() <= 64U && input.hash_groups.capacity() <= 64U &&
      input.result_columns.capacity() <= 256U && input.aggregates.capacity() <= 256U) [[likely]] {
    std::size_t lb = (input.constants.size() * sizeof(SqlValue)) +
                     (input.symbols.size() * sizeof(std::string)) +
                     (input.cursors.size() * sizeof(ReadCursorDescriptor)) +
                     (input.sorters.size() * sizeof(OrderingRecordDescriptor)) +
                     (input.top_ns.size() * sizeof(OrderingRecordDescriptor)) +
                     (input.relations.size() * sizeof(OrderingRecordDescriptor)) +
                     (input.hash_groups.size() * sizeof(HashGroupDescriptor)) +
                     (input.result_columns.size() * sizeof(ResultColumnMetadata)) +
                     (input.instructions.size() * sizeof(Instruction)) +
                     (input.aggregates.size() * sizeof(AggregateDescriptor));
    std::size_t rb = (input.constants.capacity() * sizeof(SqlValue)) +
                     (input.symbols.capacity() * sizeof(std::string)) +
                     (input.cursors.capacity() * sizeof(ReadCursorDescriptor)) +
                     (input.write_cursors.capacity() * sizeof(WriteCursorDescriptor)) +
                     (input.sorters.capacity() * sizeof(OrderingRecordDescriptor)) +
                     (input.top_ns.capacity() * sizeof(OrderingRecordDescriptor)) +
                     (input.hash_groups.capacity() * sizeof(HashGroupDescriptor)) +
                     (input.hash_joins.capacity() * sizeof(HashJoinDescriptor)) +
                     (input.relations.capacity() * sizeof(OrderingRecordDescriptor)) +
                     (input.record_comparisons.capacity() * sizeof(RecordComparisonDescriptor)) +
                     (input.result_columns.capacity() * sizeof(ResultColumnMetadata)) +
                     (input.instructions.capacity() * sizeof(Instruction)) +
                     (input.aggregates.capacity() * sizeof(AggregateDescriptor)) +
                     (input.windows.capacity() * sizeof(WindowDescriptor)) +
                     (input.conflict_deletes.capacity() * sizeof(ConflictDeleteDescriptor)) +
                     (input.subroutines.capacity() * sizeof(SubroutineDescriptor)) +
                     (input.coroutines.capacity() * sizeof(CoroutineDescriptor));
    bool simple_ok = true;
    std::size_t max_const_bytes = 0U;
    for (const auto& value : input.constants) {
      const SqlValueType t = value.type();
      if (t == SqlValueType::Text || t == SqlValueType::Blob || value.has_pointer()) [[unlikely]] {
        if (const auto text = value.text_value(); text.has_value()) {
          max_const_bytes = std::max(max_const_bytes, text->bytes().size());
        } else if (const auto blob = value.blob_value(); blob.has_value()) {
          max_const_bytes = std::max(max_const_bytes, blob->size());
        }
        const std::size_t dyn_l = DynamicValueBytes(value, OwnedByteMeasure::LogicalSize);
        const std::size_t dyn_r = value.owned_capacity_bytes();
        if (dyn_l > (std::size_t{1} << 18U) || dyn_r > (std::size_t{1} << 18U)) {
          simple_ok = false;
          break;
        }
        lb += dyn_l;
        rb += dyn_r;
      }
    }
    if (simple_ok && !input.symbols.empty()) {
      for (const auto& symbol : input.symbols) {
        if (symbol.capacity() > 4096U) {
          simple_ok = false;
          break;
        }
        lb += symbol.size();
        rb += symbol.capacity();
      }
    }
    if (simple_ok && !input.cursors.empty()) {
      for (const auto& cursor : input.cursors) {
        if (cursor.fields.capacity() > 4096U || cursor.index_columns.capacity() > 4096U) {
          simple_ok = false;
          break;
        }
        lb += (cursor.fields.size() * sizeof(CursorFieldSource)) +
              (cursor.index_columns.size() * sizeof(IndexColumnMetadata));
        rb += (cursor.fields.capacity() * sizeof(CursorFieldSource)) +
              (cursor.index_columns.capacity() * sizeof(IndexColumnMetadata));
      }
    }
    if (simple_ok && !input.sorters.empty()) {
      for (const auto& sorter : input.sorters) {
        if (sorter.key_columns.capacity() > 1024U) {
          simple_ok = false;
          break;
        }
        lb += sorter.key_columns.size() * sizeof(OrderingColumnMetadata);
        rb += sorter.key_columns.capacity() * sizeof(OrderingColumnMetadata);
      }
    }
    if (simple_ok && !input.top_ns.empty()) {
      for (const auto& top_n : input.top_ns) {
        if (top_n.key_columns.capacity() > 1024U) {
          simple_ok = false;
          break;
        }
        lb += top_n.key_columns.size() * sizeof(OrderingColumnMetadata);
        rb += top_n.key_columns.capacity() * sizeof(OrderingColumnMetadata);
      }
    }
    if (simple_ok && !input.relations.empty()) {
      for (const auto& rel : input.relations) {
        if (rel.key_columns.capacity() > 1024U) {
          simple_ok = false;
          break;
        }
        lb += rel.key_columns.size() * sizeof(OrderingColumnMetadata);
        rb += rel.key_columns.capacity() * sizeof(OrderingColumnMetadata);
      }
    }
    if (simple_ok && !input.hash_groups.empty()) {
      for (const auto& hg : input.hash_groups) {
        if (hg.key_columns.capacity() > 1024U || hg.aggregates.capacity() > 1024U ||
            hg.aggregate_has_filter.capacity() > 1024U) {
          simple_ok = false;
          break;
        }
        lb += (hg.key_columns.size() * sizeof(OrderingColumnMetadata)) +
              (hg.aggregates.size() * sizeof(AggregateDescriptor)) +
              (hg.aggregate_has_filter.size() * sizeof(std::uint8_t));
        rb += (hg.key_columns.capacity() * sizeof(OrderingColumnMetadata)) +
              (hg.aggregates.capacity() * sizeof(AggregateDescriptor)) +
              (hg.aggregate_has_filter.capacity() * sizeof(std::uint8_t));
      }
    }
    if (simple_ok) {
      for (const auto& column : input.result_columns) {
        if (column.name.capacity() > 4096U ||
            (column.declared_type.has_value() && column.declared_type->capacity() > 4096U)) {
          simple_ok = false;
          break;
        }
        lb += column.name.size();
        rb += column.name.capacity();
        if (column.declared_type.has_value()) {
          lb += column.declared_type->size();
          rb += column.declared_type->capacity();
        }
      }
    }
    if (simple_ok && lb <= max_bytes && rb <= max_bytes) [[likely]] {
      summary.logical = lb;
      summary.retained = rb;
      summary.max_constant_bytes = max_const_bytes;
      summary.has_max_constant_bytes = true;
      return summary;
    }
  }
  const auto add_pair = [&](std::size_t logical_bytes,
                            std::size_t retained_bytes) noexcept -> bool {
    if (summary.logical_ok &&
        (!CheckedAdd(logical_bytes, &summary.logical) || summary.logical > max_bytes)) {
      summary.logical_ok = false;
    }
    if (summary.retained_ok &&
        (!CheckedAdd(retained_bytes, &summary.retained) || summary.retained > max_bytes)) {
      summary.retained_ok = false;
    }
    return summary.logical_ok || summary.retained_ok;
  };
  const auto add_vec = [&]<typename T>(const std::vector<T>& values) noexcept -> bool {
    const std::size_t cap = values.capacity();
    if (cap == 0U) {
      return true;
    }
    constexpr std::size_t kSafeCap = std::numeric_limits<std::size_t>::max() / sizeof(T);
    if (summary.logical_ok && summary.retained_ok && cap <= kSafeCap) [[likely]] {
      const std::size_t lb = values.size() * sizeof(T);
      const std::size_t rb = cap * sizeof(T);
      if (lb <= max_bytes - summary.logical && rb <= max_bytes - summary.retained) [[likely]] {
        summary.logical += lb;
        summary.retained += rb;
        return true;
      }
    }
    std::size_t logical_bytes = 0;
    std::size_t retained_bytes = 0;
    if (summary.logical_ok &&
        (!CheckedMultiply(values.size(), sizeof(T), &logical_bytes) ||
         !CheckedAdd(logical_bytes, &summary.logical) || summary.logical > max_bytes)) {
      summary.logical_ok = false;
    }
    if (summary.retained_ok &&
        (!CheckedMultiply(cap, sizeof(T), &retained_bytes) ||
         !CheckedAdd(retained_bytes, &summary.retained) || summary.retained > max_bytes)) {
      summary.retained_ok = false;
    }
    return summary.logical_ok || summary.retained_ok;
  };

  if (!add_vec(input.constants)) {
    return summary;
  }
  for (const auto& value : input.constants) {
    const SqlValueType t = value.type();
    if (t == SqlValueType::Text || t == SqlValueType::Blob || value.has_pointer()) [[unlikely]] {
      if (const auto text = value.text_value(); text.has_value()) {
        summary.max_constant_bytes = std::max(summary.max_constant_bytes, text->bytes().size());
      } else if (const auto blob = value.blob_value(); blob.has_value()) {
        summary.max_constant_bytes = std::max(summary.max_constant_bytes, blob->size());
      }
      if (!add_pair(DynamicValueBytes(value, OwnedByteMeasure::LogicalSize),
                    value.owned_capacity_bytes())) {
        return summary;
      }
    }
  }
  summary.has_max_constant_bytes = true;
  if (!add_vec(input.symbols)) {
    return summary;
  }
  for (const auto& symbol : input.symbols) {
    if (!add_pair(symbol.size(), symbol.capacity())) {
      return summary;
    }
  }
  if (!add_vec(input.cursors)) {
    return summary;
  }
  for (const auto& cursor : input.cursors) {
    if (!add_vec(cursor.fields) || !add_vec(cursor.index_columns)) {
      return summary;
    }
  }
  if (input.write_cursors.capacity() != 0U) {
    if (!add_vec(input.write_cursors)) {
      return summary;
    }
    for (const auto& cursor : input.write_cursors) {
      if (!add_vec(cursor.columns) || !add_vec(cursor.index_columns)) {
        return summary;
      }
    }
  }
  if (input.sorters.capacity() != 0U) {
    if (!add_vec(input.sorters)) {
      return summary;
    }
    for (const auto& sorter : input.sorters) {
      if (!add_vec(sorter.key_columns)) {
        return summary;
      }
    }
  }
  if (input.top_ns.capacity() != 0U) {
    if (!add_vec(input.top_ns)) {
      return summary;
    }
    for (const auto& top_n : input.top_ns) {
      if (!add_vec(top_n.key_columns)) {
        return summary;
      }
    }
  }
  if (input.hash_groups.capacity() != 0U) {
    if (!add_vec(input.hash_groups)) {
      return summary;
    }
    for (const auto& hg : input.hash_groups) {
      if (!add_vec(hg.key_columns) || !add_vec(hg.aggregates) ||
          !add_vec(hg.aggregate_has_filter)) {
        return summary;
      }
    }
  }
  if (input.hash_joins.capacity() != 0U) {
    if (!add_vec(input.hash_joins)) {
      return summary;
    }
    for (const auto& hj : input.hash_joins) {
      if (!add_vec(hj.key_columns) || !add_vec(hj.key_reject_null)) {
        return summary;
      }
    }
  }
  if (input.relations.capacity() != 0U) {
    if (!add_vec(input.relations)) {
      return summary;
    }
    for (const auto& relation : input.relations) {
      if (!add_vec(relation.key_columns)) {
        return summary;
      }
    }
  }
  if (input.record_comparisons.capacity() != 0U) {
    if (!add_vec(input.record_comparisons)) {
      return summary;
    }
    for (const auto& comparison : input.record_comparisons) {
      if (!add_vec(comparison.key_columns)) {
        return summary;
      }
    }
  }
  if (!add_vec(input.result_columns)) {
    return summary;
  }
  for (const auto& column : input.result_columns) {
    if (!add_pair(column.name.size(), column.name.capacity())) {
      return summary;
    }
    if (column.declared_type.has_value() &&
        !add_pair(column.declared_type->size(), column.declared_type->capacity())) {
      return summary;
    }
  }
  if (!add_vec(input.instructions)) {
    return summary;
  }
  if (input.aggregates.capacity() != 0U && !add_vec(input.aggregates)) {
    return summary;
  }
  if (input.windows.capacity() != 0U) {
    if (!add_vec(input.windows)) {
      return summary;
    }
    for (const WindowDescriptor& win : input.windows) {
      if (!add_vec(win.invocations)) {
        return summary;
      }
      for (const WindowInvocationDescriptor& inv : win.invocations) {
        if (!add_vec(inv.partition_by) || !add_vec(inv.order_by) || !add_vec(inv.argument_fields)) {
          return summary;
        }
      }
    }
  }
  if (input.conflict_deletes.capacity() != 0U) {
    if (!add_vec(input.conflict_deletes)) {
      return summary;
    }
    for (const ConflictDeleteDescriptor& desc : input.conflict_deletes) {
      if (!add_vec(desc.missing_column_constants) || !add_vec(desc.indexes)) {
        return summary;
      }
      for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
        if (!add_vec(entry.term_columns)) {
          return summary;
        }
      }
    }
  }
  if ((input.subroutines.capacity() != 0U && !add_vec(input.subroutines)) ||
      (input.coroutines.capacity() != 0U && !add_vec(input.coroutines))) {
    return summary;
  }
  return summary;
}

void MoveProgramInputForReuse(ProgramInput& dst, ProgramInput& src) noexcept {
  dst.schema_version = src.schema_version;
  dst.statement_kind = src.statement_kind;
  dst.transaction_access = src.transaction_access;
  dst.rollback_mode = src.rollback_mode;
  dst.write_effects = src.write_effects;
  dst.mutation_result = std::move(src.mutation_result);
  dst.register_count = src.register_count;
  dst.parameter_count = src.parameter_count;
  dst.once_site_count = src.once_site_count;
  dst.requires_database_snapshot = src.requires_database_snapshot;
  const auto move_vec = [](auto& to, auto& from) noexcept {
    if (from.capacity() != 0U || to.capacity() != 0U) {
      to = std::move(from);
    }
  };
  move_vec(dst.constants, src.constants);
  move_vec(dst.symbols, src.symbols);
  move_vec(dst.cursors, src.cursors);
  move_vec(dst.instructions, src.instructions);
  move_vec(dst.result_columns, src.result_columns);
  move_vec(dst.write_cursors, src.write_cursors);
  move_vec(dst.sorters, src.sorters);
  move_vec(dst.top_ns, src.top_ns);
  move_vec(dst.hash_groups, src.hash_groups);
  move_vec(dst.hash_joins, src.hash_joins);
  move_vec(dst.relations, src.relations);
  move_vec(dst.record_comparisons, src.record_comparisons);
  move_vec(dst.aggregates, src.aggregates);
  move_vec(dst.windows, src.windows);
  move_vec(dst.conflict_deletes, src.conflict_deletes);
  move_vec(dst.subroutines, src.subroutines);
  move_vec(dst.coroutines, src.coroutines);
}

void NormalizeRequiresDatabaseSnapshot(ProgramInput& input) noexcept {
  input.requires_database_snapshot =
      input.requires_database_snapshot ||
      input.transaction_access == ProgramTransactionAccess::Write ||
      std::ranges::any_of(input.cursors,
                          [](const ReadCursorDescriptor& cursor) {
                            return !IsEphemeralCursor(cursor.storage) &&
                                   cursor.storage != CursorStorageKind::VirtualTable;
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
        .emits_update_hook = cursor.emits_update_hook,
        .without_rowid_index = cursor.without_rowid_index,
        .storage = cursor.storage,
        .database_index = cursor.database_index,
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

  clone.hash_groups.reserve(input.hash_groups.size());
  for (const auto& hg : input.hash_groups) {
    clone.hash_groups.push_back(HashGroupDescriptor{
        .key_columns =
            std::vector<OrderingColumnMetadata>(hg.key_columns.begin(), hg.key_columns.end()),
        .representative_count = hg.representative_count,
        .aggregates = std::vector<AggregateDescriptor>(hg.aggregates.begin(), hg.aggregates.end()),
        .aggregate_has_filter = std::vector<std::uint8_t>(hg.aggregate_has_filter.begin(),
                                                          hg.aggregate_has_filter.end()),
        .step_value_count = hg.step_value_count,
    });
  }

  clone.hash_joins.reserve(input.hash_joins.size());
  for (const auto& hj : input.hash_joins) {
    clone.hash_joins.push_back(HashJoinDescriptor{
        .key_columns =
            std::vector<OrderingColumnMetadata>(hj.key_columns.begin(), hj.key_columns.end()),
        .key_reject_null =
            std::vector<std::uint8_t>(hj.key_reject_null.begin(), hj.key_reject_null.end()),
        .payload_field_count = hj.payload_field_count,
        .check_deferred_overflow = hj.check_deferred_overflow,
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
        .database_name = column.database_name.transform(
            [](const std::string& value) { return std::string(value.data(), value.size()); }),
        .table_name = column.table_name.transform(
            [](const std::string& value) { return std::string(value.data(), value.size()); }),
        .origin_name = column.origin_name.transform(
            [](const std::string& value) { return std::string(value.data(), value.size()); }),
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
  const std::size_t insn_count = input.instructions.size();
  if (insn_count == 0U) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::EmptyProgram));
  }
  const std::size_t combined_sizes =
      insn_count | input.cursors.size() | input.write_cursors.size() | input.sorters.size() |
      input.top_ns.size() | input.hash_groups.size() | input.hash_joins.size() |
      input.relations.size() | input.record_comparisons.size() | input.constants.size() |
      input.symbols.size() | input.result_columns.size() | input.aggregates.size() |
      input.windows.size() | input.conflict_deletes.size() |
      static_cast<std::size_t>(input.register_count) |
      static_cast<std::size_t>(input.parameter_count);
  if (combined_sizes <= 256U && input.once_site_count <= insn_count &&
      input.subroutines.size() <= insn_count &&
      input.coroutines.size() <= insn_count - input.subroutines.size() &&
      limits.maximum_instructions >= 256U && limits.maximum_registers >= 256U &&
      limits.maximum_cursors >= 512U && limits.maximum_sorters >= 256U &&
      limits.maximum_top_ns >= 256U && limits.maximum_hash_groups >= 256U &&
      limits.maximum_hash_joins >= 256U && limits.maximum_relations >= 256U &&
      limits.maximum_record_comparisons >= 256U && limits.maximum_parameters >= 256U &&
      limits.maximum_constants >= 256U && limits.maximum_symbols >= 256U &&
      limits.maximum_result_columns >= 256U && limits.maximum_aggregates >= 256U) [[likely]] {
    return {};
  }
  if (insn_count > limits.maximum_instructions ||
      insn_count > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  if (input.once_site_count > input.instructions.size()) {
    return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOnceSite, ProgramError::kNoInstruction,
                                   input.once_site_count));
  }
  if (static_cast<std::size_t>(input.register_count) > limits.maximum_registers) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::RegisterLimitExceeded));
  }
  if (input.cursors.size() > limits.maximum_cursors ||
      input.write_cursors.size() > limits.maximum_cursors - input.cursors.size() ||
      input.cursors.size() > std::numeric_limits<std::uint32_t>::max() ||
      input.write_cursors.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::CursorLimitExceeded));
  }
  if (input.sorters.size() > limits.maximum_sorters ||
      input.sorters.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::SorterLimitExceeded));
  }
  if (input.top_ns.size() > limits.maximum_top_ns ||
      input.top_ns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::TopNLimitExceeded));
  }
  if (input.hash_groups.size() > limits.maximum_hash_groups ||
      input.hash_groups.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::HashGroupLimitExceeded));
  }
  if (input.hash_joins.size() > limits.maximum_hash_joins ||
      input.hash_joins.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::HashJoinLimitExceeded));
  }
  if (input.relations.size() > limits.maximum_relations ||
      input.relations.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::RelationLimitExceeded));
  }
  if (input.record_comparisons.size() > limits.maximum_record_comparisons ||
      input.record_comparisons.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::RecordComparisonLimitExceeded));
  }
  if (static_cast<std::size_t>(input.parameter_count) > limits.maximum_parameters) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::ParameterLimitExceeded));
  }
  if (input.constants.size() > limits.maximum_constants ||
      input.constants.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::ConstantLimitExceeded));
  }
  if (input.symbols.size() > limits.maximum_symbols ||
      input.symbols.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::SymbolLimitExceeded));
  }
  if (input.result_columns.size() > limits.maximum_result_columns ||
      input.result_columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::ResultColumnLimitExceeded));
  }
  if (input.aggregates.size() > limits.maximum_aggregates ||
      input.aggregates.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AggregateLimitExceeded));
  }
  if (input.windows.size() > limits.maximum_aggregates ||
      input.windows.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AggregateLimitExceeded));
  }
  if (input.conflict_deletes.size() > limits.maximum_cursors ||
      input.conflict_deletes.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::CursorLimitExceeded));
  }
  if (input.subroutines.size() > input.instructions.size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidSubroutineDescriptor));
  }
  if (input.coroutines.size() > input.instructions.size() - input.subroutines.size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidCoroutineDescriptor));
  }
  return {};
}

ProgramResult<void> CheckExecutionMetadata(const ProgramInput& input) {
  if (!IsValid(input.statement_kind) || !IsValid(input.transaction_access) ||
      !IsValid(input.rollback_mode)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidEnumValue));
  }
  const bool is_select = input.statement_kind == ProgramStatementKind::Select;
  const bool is_insert = input.statement_kind == ProgramStatementKind::Insert;
  const bool is_update = input.statement_kind == ProgramStatementKind::Update;
  const bool is_delete = input.statement_kind == ProgramStatementKind::Delete;
  const bool is_create_table = input.statement_kind == ProgramStatementKind::CreateTable;
  const bool is_create_index = input.statement_kind == ProgramStatementKind::CreateIndex;
  const bool is_schema_ddl = input.statement_kind == ProgramStatementKind::SchemaDdl;
  const bool is_analyze = input.statement_kind == ProgramStatementKind::Analyze;
  const bool read_ddl = (is_create_table || is_create_index || is_schema_ddl) &&
                        input.transaction_access == ProgramTransactionAccess::Read;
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
  if ((is_select && input.transaction_access != ProgramTransactionAccess::Read) ||
      (!is_select && !read_ddl && input.transaction_access != ProgramTransactionAccess::Write) ||
      (read_ddl &&
       (!input.requires_database_snapshot ||
        input.rollback_mode != ProgramRollbackMode::StatementScope ||
        input.write_effects != ProgramWriteEffects{} || !input.write_cursors.empty())) ||
      (is_select && input.rollback_mode != ProgramRollbackMode::TransactionScope) ||
      (is_select && (input.write_effects.multi_write || input.write_effects.may_abort)) ||
      (is_select && !input.write_cursors.empty()) ||
      (!is_select && !input.result_columns.empty()) || !mutation_results_valid) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidExecutionMetadata));
  }
  return {};
}

namespace {

ProgramResult<void> CheckOrderingColumns(const ProgramInput& input,
                                         std::span<const OrderingColumnMetadata> columns,
                                         std::size_t descriptor_index) {
  for (const OrderingColumnMetadata& column : columns) {
    if (column.collation.value() >= input.symbols.size() || !IsValid(column.order) ||
        !IsValid(column.null_placement)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor,
                                     ProgramError::kNoInstruction, descriptor_index));
    }
  }
  return {};
}

enum class OrderingDescriptorContext : std::uint8_t {
  TopN,
  Relation,
  Sorter,
};

ProgramResult<void> CheckOrderingDescriptor(
    const ProgramInput& input, const OrderingRecordDescriptor& descriptor,
    std::size_t descriptor_index,
    OrderingDescriptorContext context = OrderingDescriptorContext::TopN) {
  const bool relation = context == OrderingDescriptorContext::Relation;
  const bool sorter = context == OrderingDescriptorContext::Sorter;
  const bool probe_membership =
      descriptor.relation_purpose == RelationPurpose::ReusableMembership ||
      descriptor.relation_purpose == RelationPurpose::ScopedMembership;
  const bool lookup = descriptor.relation_purpose == RelationPurpose::Lookup ||
                      descriptor.relation_purpose == RelationPurpose::OrderedLookup;
  const bool materialized = descriptor.relation_purpose == RelationPurpose::Materialized;
  const bool queue = descriptor.relation_purpose == RelationPurpose::Queue;
  if (descriptor.field_count == 0U || descriptor.key_field_count == 0U ||
      descriptor.key_field_count > descriptor.field_count ||
      descriptor.key_columns.size() != descriptor.key_field_count ||
      (lookup && descriptor.key_field_count != descriptor.field_count) ||
      (descriptor.relation_purpose != RelationPurpose::Membership &&
       (!relation || (!lookup && !probe_membership && !materialized && !queue))) ||
      (descriptor.track_nulls && !probe_membership) ||
      (probe_membership &&
       (descriptor.field_count != 1U ||
        descriptor.key_columns.front().order != BytecodeSortOrder::Ascending ||
        descriptor.key_columns.front().null_placement != BytecodeNullPlacement::First)) ||
      (materialized &&
       (descriptor.field_count >= kMaximumRecordFieldCount || descriptor.key_field_count != 1U ||
        descriptor.key_columns.front().order != BytecodeSortOrder::Ascending ||
        descriptor.key_columns.front().null_placement != BytecodeNullPlacement::First)) ||
      (queue && (descriptor.field_count >= kMaximumRecordFieldCount ||
                 descriptor.key_columns.back().order != BytecodeSortOrder::Ascending ||
                 descriptor.key_columns.back().null_placement != BytecodeNullPlacement::First)) ||
      (descriptor.index_refill_cursor.has_value() && !sorter)) {
    return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor,
                                   ProgramError::kNoInstruction, descriptor_index));
  }
  return CheckOrderingColumns(input, descriptor.key_columns, descriptor_index);
}

ProgramResult<void> CheckReadCursorDescriptors(const ProgramInput& input,
                                               bool& uses_extra_databases) {
  for (std::size_t cursor_index = 0; cursor_index < input.cursors.size(); ++cursor_index) {
    const auto& cursor = input.cursors[cursor_index];
    if (cursor.database_index != 0U) {
      uses_extra_databases = true;
    }
    const bool ephemeral = IsEphemeralCursor(cursor.storage);
    const bool virtual_table = cursor.storage == CursorStorageKind::VirtualTable;
    if ((ephemeral || virtual_table) ? cursor.root_page.value() != 0U
                                     : cursor.root_page.value() == 0U) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::InvalidRootPage, ProgramError::kNoInstruction, cursor_index));
    }
    if (!IsValid(cursor.storage) || cursor.record_field_count == 0 ||
        cursor.fields.size() > std::numeric_limits<std::uint32_t>::max() ||
        cursor.index_columns.size() > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }
    if (cursor.storage == CursorStorageKind::Index
            ? cursor.index_key_field_count == 0U ||
                  cursor.index_key_field_count >= std::numeric_limits<std::uint16_t>::max() ||
                  cursor.index_key_field_count > cursor.index_columns.size() ||
                  cursor.index_columns.size() > std::numeric_limits<std::uint16_t>::max()
            : cursor.index_key_field_count != 0U) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }

    if (virtual_table) {
      const bool valid_vtab = cursor.virtual_table.has_value() && !cursor.relation.has_value() &&
                              cursor.index_columns.empty() &&
                              cursor.virtual_table->table_name.value() < input.symbols.size() &&
                              cursor.virtual_table->module_name.value() < input.symbols.size();
      if (!valid_vtab) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    } else if (ephemeral) {
      if (cursor.virtual_table.has_value() || !cursor.relation.has_value() ||
          cursor.relation->value() >= input.relations.size() || !cursor.index_columns.empty()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      const OrderingRecordDescriptor& owner = input.relations[cursor.relation->value()];
      const bool valid_owner = cursor.storage == CursorStorageKind::EphemeralIndex
                                   ? ((owner.relation_purpose == RelationPurpose::Lookup ||
                                       owner.relation_purpose == RelationPurpose::OrderedLookup) &&
                                      owner.field_count == cursor.record_field_count)
                                   : (owner.relation_purpose == RelationPurpose::Materialized &&
                                      owner.field_count < kMaximumRecordFieldCount &&
                                      cursor.record_field_count == owner.field_count + 1U);
      if (!valid_owner) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    } else if (cursor.virtual_table.has_value() || cursor.relation.has_value() ||
               (cursor.storage == CursorStorageKind::RowIdTable
                    ? !cursor.index_columns.empty()
                    : cursor.index_columns.size() != cursor.record_field_count)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }

    for (const auto& field : cursor.fields) {
      if (field.kind == CursorFieldSourceKind::RecordField &&
          field.missing_value_kind == MissingFieldValueKind::Null &&
          !field.missing_value.has_value() && field.record_field < cursor.record_field_count)
          [[likely]] {
        continue;
      }
      if (!IsValid(field.kind) || !IsValid(field.missing_value_kind)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      if (field.kind == CursorFieldSourceKind::RecordField) {
        const bool constant_is_valid =
            field.missing_value_kind == MissingFieldValueKind::Constant &&
            field.missing_value.has_value() &&
            field.missing_value->value() < input.constants.size();
        const bool no_constant_is_valid =
            field.missing_value_kind != MissingFieldValueKind::Constant &&
            !field.missing_value.has_value();
        if (field.record_field >= cursor.record_field_count ||
            (!constant_is_valid && !no_constant_is_valid)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
      } else if (field.kind == CursorFieldSourceKind::Null) {
        if (field.record_field != 0 || field.missing_value_kind != MissingFieldValueKind::Null ||
            field.missing_value.has_value()) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
      } else if (cursor.storage != CursorStorageKind::RowIdTable || field.record_field != 0 ||
                 field.missing_value_kind != MissingFieldValueKind::Null ||
                 field.missing_value.has_value()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    }

    for (const auto& column : cursor.index_columns) {
      if (column.collation.value() >= input.symbols.size() || !IsValid(column.order)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    }
  }
  return {};
}

ProgramResult<void> CheckAggregateDescriptors(const ProgramInput& input) {
  for (std::size_t aggregate_index = 0; aggregate_index < input.aggregates.size();
       ++aggregate_index) {
    const AggregateDescriptor& descriptor = input.aggregates[aggregate_index];
    if (descriptor.function.value() >= input.symbols.size() ||
        descriptor.collation.value() >= input.symbols.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidAggregateDescriptor,
                                     ProgramError::kNoInstruction, aggregate_index));
    }
  }
  return {};
}

ProgramResult<void> CheckWriteCursorDescriptors(const ProgramInput& input,
                                                bool& uses_extra_databases) {
  for (std::size_t cursor_index = 0; cursor_index < input.write_cursors.size(); ++cursor_index) {
    const WriteCursorDescriptor& cursor = input.write_cursors[cursor_index];
    if (cursor.database_index != 0U) {
      uses_extra_databases = true;
    }
    const bool root_is_valid =
        cursor.pending_root ? cursor.root_page.value() == 0 : cursor.root_page.value() != 0;
    if (!root_is_valid) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::InvalidRootPage, ProgramError::kNoInstruction, cursor_index));
    }
    if (!IsValid(cursor.storage)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }
    if (cursor.storage == WriteCursorStorageKind::RowIdTable) {
      if (cursor.columns.empty() ||
          cursor.columns.size() > std::numeric_limits<std::uint32_t>::max() ||
          (cursor.rowid_alias.has_value() && *cursor.rowid_alias >= cursor.columns.size()) ||
          !cursor.index_columns.empty() || cursor.key_term_count != 0U || cursor.unique ||
          cursor.unique_not_null) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      std::optional<std::uint32_t> rowid_alias;
      for (std::size_t column_index = 0; column_index < cursor.columns.size(); ++column_index) {
        const WriteColumnDescriptor& column = cursor.columns[column_index];
        if (!IsValid(column.affinity) ||
            (column.default_value.has_value() &&
             column.default_value->value() >= input.constants.size())) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
        if (column.rowid_alias) {
          if (rowid_alias.has_value()) {
            return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                           ProgramError::kNoInstruction, cursor_index));
          }
          rowid_alias = static_cast<std::uint32_t>(column_index);
        }
      }
      if (cursor.rowid_alias != rowid_alias) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    } else {
      const bool invalid_key_count = cursor.without_rowid_index
                                         ? (cursor.key_term_count > cursor.index_columns.size())
                                         : (cursor.key_term_count >= cursor.index_columns.size());
      if (!cursor.columns.empty() || cursor.rowid_alias.has_value() ||
          cursor.index_columns.empty() ||
          cursor.index_columns.size() > std::numeric_limits<std::uint32_t>::max() ||
          cursor.key_term_count == 0U || invalid_key_count ||
          (cursor.unique_not_null && !cursor.unique)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      for (const IndexColumnMetadata& column : cursor.index_columns) {
        if (column.collation.value() >= input.symbols.size() || !IsValid(column.order)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
      }
    }
  }
  return {};
}

ProgramResult<void> CheckSorterDescriptors(const ProgramInput& input) {
  std::vector<bool> index_refill_targets;
  for (std::size_t sorter_index = 0; sorter_index < input.sorters.size(); ++sorter_index) {
    const OrderingRecordDescriptor& sorter = input.sorters[sorter_index];
    if (auto checked =
            CheckOrderingDescriptor(input, sorter, sorter_index, OrderingDescriptorContext::Sorter);
        !checked) {
      return checked;
    }
    const std::optional<WriteCursorId> refill = sorter.index_refill_cursor;
    if (!refill.has_value()) {
      continue;
    }
    const std::size_t target = refill->value();
    const auto invalid_refill = [&]() {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor,
                                     ProgramError::kNoInstruction, sorter_index));
    };
    if (input.statement_kind != ProgramStatementKind::CreateIndex ||
        !input.write_effects.multi_write || !input.write_effects.may_abort ||
        target >= input.write_cursors.size()) {
      return invalid_refill();
    }
    const WriteCursorDescriptor& cursor = input.write_cursors[target];
    if (cursor.storage != WriteCursorStorageKind::Index || !cursor.pending_root ||
        sorter.field_count != cursor.index_columns.size()) {
      return invalid_refill();
    }
    if (cursor.without_rowid_index) {
      if (sorter.key_field_count != sorter.field_count) {
        return invalid_refill();
      }
    } else {
      if (sorter.key_field_count != cursor.key_term_count ||
          sorter.field_count - sorter.key_field_count != 1U ||
          cursor.index_columns.back().order != BytecodeSortOrder::Ascending) {
        return invalid_refill();
      }
    }
    for (std::size_t term = 0; term < sorter.key_columns.size(); ++term) {
      const OrderingColumnMetadata& column = sorter.key_columns[term];
      const IndexColumnMetadata& index_column = cursor.index_columns[term];
      const BytecodeNullPlacement nulls = column.order == BytecodeSortOrder::Descending
                                              ? BytecodeNullPlacement::Last
                                              : BytecodeNullPlacement::First;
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
  return {};
}

ProgramResult<void> CheckHashGroupDescriptors(const ProgramInput& input) {
  for (std::size_t hg_index = 0; hg_index < input.hash_groups.size(); ++hg_index) {
    const HashGroupDescriptor& hg = input.hash_groups[hg_index];
    if (hg.key_columns.empty() ||
        hg.key_columns.size() > std::numeric_limits<std::uint32_t>::max() ||
        hg.aggregates.size() > std::numeric_limits<std::uint32_t>::max() ||
        hg.aggregate_has_filter.size() != hg.aggregates.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashGroupDescriptor,
                                     ProgramError::kNoInstruction, hg_index));
    }
    if (auto checked = CheckOrderingColumns(input, hg.key_columns, hg_index); !checked) {
      return checked;
    }
    std::size_t expected_step = hg.key_columns.size();
    if (!CheckedAdd(static_cast<std::size_t>(hg.representative_count), &expected_step)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashGroupDescriptor,
                                     ProgramError::kNoInstruction, hg_index));
    }
    for (std::size_t agg_i = 0; agg_i < hg.aggregates.size(); ++agg_i) {
      const AggregateDescriptor& agg = hg.aggregates[agg_i];
      if (agg.function.value() >= input.symbols.size() ||
          agg.collation.value() >= input.symbols.size()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashGroupDescriptor,
                                       ProgramError::kNoInstruction, hg_index));
      }
      if (hg.aggregate_has_filter[agg_i] != 0U && !CheckedAdd(std::size_t{1U}, &expected_step)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashGroupDescriptor,
                                       ProgramError::kNoInstruction, hg_index));
      }
      if (!CheckedAdd(static_cast<std::size_t>(agg.argument_count), &expected_step)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashGroupDescriptor,
                                       ProgramError::kNoInstruction, hg_index));
      }
    }
    std::size_t expected_outputs = hg.key_columns.size();
    if (!CheckedAdd(static_cast<std::size_t>(hg.representative_count), &expected_outputs) ||
        !CheckedAdd(hg.aggregates.size(), &expected_outputs) ||
        expected_outputs > std::numeric_limits<std::uint32_t>::max() ||
        expected_step != static_cast<std::size_t>(hg.step_value_count)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashGroupDescriptor,
                                     ProgramError::kNoInstruction, hg_index));
    }
  }
  return {};
}

ProgramResult<void> CheckHashJoinDescriptors(const ProgramInput& input) {
  for (std::size_t hj_index = 0; hj_index < input.hash_joins.size(); ++hj_index) {
    const HashJoinDescriptor& hj = input.hash_joins[hj_index];
    if (hj.key_columns.empty() ||
        hj.key_columns.size() > std::numeric_limits<std::uint32_t>::max() ||
        hj.key_reject_null.size() != hj.key_columns.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashJoinDescriptor,
                                     ProgramError::kNoInstruction, hj_index));
    }
    for (const std::uint8_t reject_null : hj.key_reject_null) {
      if (reject_null > 1U) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashJoinDescriptor,
                                       ProgramError::kNoInstruction, hj_index));
      }
    }
    if (auto checked = CheckOrderingColumns(input, hj.key_columns, hj_index); !checked) {
      return checked;
    }
    std::size_t total_fields = hj.key_columns.size();
    if (!CheckedAdd(static_cast<std::size_t>(hj.payload_field_count), &total_fields) ||
        total_fields > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashJoinDescriptor,
                                     ProgramError::kNoInstruction, hj_index));
    }
  }
  return {};
}

ProgramResult<void> CheckRecordComparisonDescriptors(const ProgramInput& input) {
  for (std::size_t comparison_index = 0; comparison_index < input.record_comparisons.size();
       ++comparison_index) {
    const RecordComparisonDescriptor& descriptor = input.record_comparisons[comparison_index];
    if (descriptor.field_count == 0U || descriptor.key_columns.empty() ||
        descriptor.key_columns.size() > std::numeric_limits<std::uint32_t>::max() ||
        std::ranges::any_of(descriptor.key_columns, [&](const RecordComparisonColumnMetadata& key) {
          return key.field_index >= descriptor.field_count;
        })) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor,
                                     ProgramError::kNoInstruction, comparison_index));
    }
    for (const RecordComparisonColumnMetadata& key : descriptor.key_columns) {
      if (auto checked = CheckOrderingColumns(input, std::span{&key.ordering, 1}, comparison_index);
          !checked) {
        return checked;
      }
    }
  }
  return {};
}

ProgramResult<void> CheckWindowColumnKeys(const ProgramInput& input, const WindowDescriptor& win,
                                          std::span<const WindowColumnKeyDescriptor> keys,
                                          std::size_t win_index) {
  for (const WindowColumnKeyDescriptor& key : keys) {
    if (!IsValid(key.order) || !IsValid(key.null_placement)) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::InvalidEnumValue, ProgramError::kNoInstruction, win_index));
    }
    if (key.field_index >= win.input_field_count || key.collation.value() >= input.symbols.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidAggregateDescriptor,
                                     ProgramError::kNoInstruction, win_index));
    }
  }
  return {};
}

ProgramResult<void> CheckWindowDescriptors(const ProgramInput& input) {
  for (std::size_t win_index = 0; win_index < input.windows.size(); ++win_index) {
    const WindowDescriptor& win = input.windows[win_index];
    if (win.input_field_count == 0U || win.passthrough_count > win.input_field_count ||
        win.invocations.empty()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidAggregateDescriptor,
                                     ProgramError::kNoInstruction, win_index));
    }
    for (const WindowInvocationDescriptor& inv : win.invocations) {
      if (static_cast<std::uint8_t>(inv.kind) >
              static_cast<std::uint8_t>(BytecodeWindowFunctionKind::Lead) ||
          static_cast<std::uint8_t>(inv.frame_units) >
              static_cast<std::uint8_t>(BytecodeWindowFrameUnits::Groups) ||
          static_cast<std::uint8_t>(inv.start_kind) >
              static_cast<std::uint8_t>(BytecodeWindowFrameBoundKind::UnboundedFollowing) ||
          static_cast<std::uint8_t>(inv.end_kind) >
              static_cast<std::uint8_t>(BytecodeWindowFrameBoundKind::UnboundedFollowing) ||
          static_cast<std::uint8_t>(inv.exclude) >
              static_cast<std::uint8_t>(BytecodeWindowFrameExclude::Ties)) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidEnumValue, ProgramError::kNoInstruction, win_index));
      }
      const bool start_needs_offset = inv.start_kind == BytecodeWindowFrameBoundKind::Preceding ||
                                      inv.start_kind == BytecodeWindowFrameBoundKind::Following;
      const bool end_needs_offset = inv.end_kind == BytecodeWindowFrameBoundKind::Preceding ||
                                    inv.end_kind == BytecodeWindowFrameBoundKind::Following;
      const std::size_t argc = inv.argument_fields.size();
      const bool valid_arity = inv.kind == BytecodeWindowFunctionKind::Aggregate ||
                               ((inv.kind == BytecodeWindowFunctionKind::RowNumber ||
                                 inv.kind == BytecodeWindowFunctionKind::Rank ||
                                 inv.kind == BytecodeWindowFunctionKind::DenseRank ||
                                 inv.kind == BytecodeWindowFunctionKind::PercentRank ||
                                 inv.kind == BytecodeWindowFunctionKind::CumeDist) &&
                                argc == 0U) ||
                               ((inv.kind == BytecodeWindowFunctionKind::Ntile ||
                                 inv.kind == BytecodeWindowFunctionKind::FirstValue ||
                                 inv.kind == BytecodeWindowFunctionKind::LastValue) &&
                                argc == 1U) ||
                               (inv.kind == BytecodeWindowFunctionKind::NthValue && argc == 2U) ||
                               ((inv.kind == BytecodeWindowFunctionKind::Lag ||
                                 inv.kind == BytecodeWindowFunctionKind::Lead) &&
                                argc >= 1U && argc <= 3U);
      const bool range_offset_valid = inv.frame_units != BytecodeWindowFrameUnits::Range ||
                                      (!start_needs_offset && !end_needs_offset) ||
                                      inv.order_by.size() == 1U;
      if (!valid_arity || !range_offset_valid ||
          inv.start_bound_slot.has_value() != start_needs_offset ||
          inv.end_bound_slot.has_value() != end_needs_offset ||
          (inv.kind != BytecodeWindowFunctionKind::Aggregate &&
           (inv.aggregate_function.has_value() || inv.filter_field.has_value())) ||
          inv.aggregate_collation.value() >= input.symbols.size() ||
          (inv.kind == BytecodeWindowFunctionKind::Aggregate &&
           (!inv.aggregate_function.has_value() ||
            inv.aggregate_function->value() >= input.symbols.size())) ||
          (inv.filter_field.has_value() && *inv.filter_field >= win.input_field_count) ||
          (inv.start_bound_slot.has_value() && *inv.start_bound_slot >= win.bound_count) ||
          (inv.end_bound_slot.has_value() && *inv.end_bound_slot >= win.bound_count)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidAggregateDescriptor,
                                       ProgramError::kNoInstruction, win_index));
      }
      if (auto checked = CheckWindowColumnKeys(input, win, inv.partition_by, win_index); !checked) {
        return checked;
      }
      if (auto checked = CheckWindowColumnKeys(input, win, inv.order_by, win_index); !checked) {
        return checked;
      }
      for (const std::uint32_t arg : inv.argument_fields) {
        if (arg >= win.input_field_count) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidAggregateDescriptor,
                                         ProgramError::kNoInstruction, win_index));
        }
      }
    }
  }
  return {};
}

ProgramResult<void> CheckConflictDeleteDescriptors(const ProgramInput& input) {
  for (std::size_t cd_index = 0; cd_index < input.conflict_deletes.size(); ++cd_index) {
    const ConflictDeleteDescriptor& desc = input.conflict_deletes[cd_index];
    if (desc.table_cursor.value() >= input.write_cursors.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cd_index));
    }
    const WriteCursorDescriptor& table_cursor = input.write_cursors[desc.table_cursor.value()];
    if (table_cursor.storage != WriteCursorStorageKind::RowIdTable ||
        desc.missing_column_constants.size() != table_cursor.columns.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cd_index));
    }
    for (const std::optional<ConstantId>& constant : desc.missing_column_constants) {
      if (constant.has_value() && constant->value() >= input.constants.size()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidConstant,
                                       ProgramError::kNoInstruction, constant->value()));
      }
    }
    for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
      if (entry.index_cursor.value() >= input.write_cursors.size()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cd_index));
      }
      const WriteCursorDescriptor& index_cursor = input.write_cursors[entry.index_cursor.value()];
      if (index_cursor.storage != WriteCursorStorageKind::Index ||
          entry.term_columns.size() != index_cursor.index_columns.size()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cd_index));
      }
      for (const std::optional<std::uint32_t>& col : entry.term_columns) {
        if (col.has_value() &&
            (*col >= table_cursor.columns.size() ||
             (table_cursor.rowid_alias.has_value() && *col == *table_cursor.rowid_alias))) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cd_index));
        }
      }
    }
  }
  return {};
}

}  // namespace

ProgramResult<void> CheckDescriptors(const ProgramInput& input, bool* uses_extra_databases_out) {
  bool uses_extra_databases = false;
  if (auto checked = CheckReadCursorDescriptors(input, uses_extra_databases); !checked) {
    return checked;
  }
  const std::size_t aux_non_agg_descriptors =
      input.write_cursors.size() | input.sorters.size() | input.top_ns.size() |
      input.hash_groups.size() | input.hash_joins.size() | input.relations.size() |
      input.record_comparisons.size() | input.windows.size() | input.conflict_deletes.size() |
      input.subroutines.size() | input.coroutines.size();
  if (aux_non_agg_descriptors == 0U) [[likely]] {
    if (!input.aggregates.empty()) {
      if (auto checked = CheckAggregateDescriptors(input); !checked) {
        return checked;
      }
    }
    if (uses_extra_databases_out != nullptr) {
      *uses_extra_databases_out = uses_extra_databases;
    }
    return {};
  }
  if (auto checked = CheckWriteCursorDescriptors(input, uses_extra_databases); !checked) {
    return checked;
  }
  if (auto checked = CheckSorterDescriptors(input); !checked) {
    return checked;
  }
  for (std::size_t top_n_index = 0; top_n_index < input.top_ns.size(); ++top_n_index) {
    if (auto checked = CheckOrderingDescriptor(input, input.top_ns[top_n_index], top_n_index);
        !checked) {
      return checked;
    }
  }
  if (auto checked = CheckHashGroupDescriptors(input); !checked) {
    return checked;
  }
  if (auto checked = CheckHashJoinDescriptors(input); !checked) {
    return checked;
  }
  for (std::size_t relation_index = 0; relation_index < input.relations.size(); ++relation_index) {
    if (auto checked = CheckOrderingDescriptor(input, input.relations[relation_index],
                                               relation_index, OrderingDescriptorContext::Relation);
        !checked) {
      return checked;
    }
  }
  if (auto checked = CheckRecordComparisonDescriptors(input); !checked) {
    return checked;
  }
  if (auto checked = CheckAggregateDescriptors(input); !checked) {
    return checked;
  }
  if (auto checked = CheckWindowDescriptors(input); !checked) {
    return checked;
  }
  if (auto checked = CheckConflictDeleteDescriptors(input); !checked) {
    return checked;
  }
  if (uses_extra_databases_out != nullptr) {
    *uses_extra_databases_out = uses_extra_databases;
  }
  return {};
}

bool TryVerifySimpleReadBuilderFrontDoor(const ProgramInput& input, const ProgramLimits& limits,
                                         OwnedBytesSummary& owned_out,
                                         bool& uses_extra_databases_out) noexcept {
  const std::size_t insn_count = input.instructions.size();
  const std::size_t max_bytes = limits.maximum_owned_bytes;
  if (insn_count == 0U || input.statement_kind != ProgramStatementKind::Select ||
      input.transaction_access != ProgramTransactionAccess::Read ||
      input.rollback_mode != ProgramRollbackMode::TransactionScope ||
      input.write_effects.multi_write || input.write_effects.may_abort ||
      input.mutation_result.publishes_changes ||
      input.mutation_result.publishes_last_insert_rowid || max_bytes < (std::size_t{1} << 20U)) {
    return false;
  }
  const std::size_t empty_aux_sizes = input.write_cursors.size() | input.hash_joins.size() |
                                      input.windows.size() | input.conflict_deletes.size() |
                                      input.subroutines.size() | input.coroutines.size() |
                                      input.relations.size() | input.hash_groups.size();
  const std::size_t aux_caps = input.write_cursors.capacity() | input.hash_joins.capacity() |
                               input.record_comparisons.capacity() | input.windows.capacity() |
                               input.conflict_deletes.capacity() | input.subroutines.capacity() |
                               input.coroutines.capacity() | input.sorters.capacity() |
                               input.top_ns.capacity() | input.relations.capacity() |
                               input.hash_groups.capacity();
  if (empty_aux_sizes != 0U || aux_caps > 64U) {
    return false;
  }
  const std::size_t combined_sizes = insn_count | input.cursors.size() | input.sorters.size() |
                                     input.top_ns.size() | input.record_comparisons.size() |
                                     input.constants.size() | input.symbols.size() |
                                     input.result_columns.size() | input.aggregates.size() |
                                     static_cast<std::size_t>(input.register_count) |
                                     static_cast<std::size_t>(input.parameter_count);
  if (combined_sizes > 256U || input.once_site_count > insn_count ||
      limits.maximum_instructions < 256U || limits.maximum_registers < 256U ||
      limits.maximum_cursors < 512U || limits.maximum_sorters < 256U ||
      limits.maximum_top_ns < 256U || limits.maximum_hash_groups < 256U ||
      limits.maximum_hash_joins < 256U || limits.maximum_relations < 256U ||
      limits.maximum_record_comparisons < 256U || limits.maximum_parameters < 256U ||
      limits.maximum_constants < 256U || limits.maximum_symbols < 256U ||
      limits.maximum_result_columns < 256U || limits.maximum_aggregates < 256U ||
      input.instructions.capacity() > 4096U || input.constants.capacity() > 4096U ||
      input.symbols.capacity() > 4096U || input.cursors.capacity() > 256U ||
      input.result_columns.capacity() > 256U || input.aggregates.capacity() > 256U) {
    return false;
  }

  std::size_t lb = (input.constants.size() * sizeof(SqlValue)) +
                   (input.symbols.size() * sizeof(std::string)) +
                   (input.cursors.size() * sizeof(ReadCursorDescriptor)) +
                   (input.sorters.size() * sizeof(OrderingRecordDescriptor)) +
                   (input.top_ns.size() * sizeof(OrderingRecordDescriptor)) +
                   (input.record_comparisons.size() * sizeof(RecordComparisonDescriptor)) +
                   (input.result_columns.size() * sizeof(ResultColumnMetadata)) +
                   (input.instructions.size() * sizeof(Instruction)) +
                   (input.aggregates.size() * sizeof(AggregateDescriptor));
  std::size_t rb = (input.constants.capacity() * sizeof(SqlValue)) +
                   (input.symbols.capacity() * sizeof(std::string)) +
                   (input.cursors.capacity() * sizeof(ReadCursorDescriptor)) +
                   (input.write_cursors.capacity() * sizeof(WriteCursorDescriptor)) +
                   (input.sorters.capacity() * sizeof(OrderingRecordDescriptor)) +
                   (input.top_ns.capacity() * sizeof(OrderingRecordDescriptor)) +
                   (input.hash_groups.capacity() * sizeof(HashGroupDescriptor)) +
                   (input.hash_joins.capacity() * sizeof(HashJoinDescriptor)) +
                   (input.relations.capacity() * sizeof(OrderingRecordDescriptor)) +
                   (input.record_comparisons.capacity() * sizeof(RecordComparisonDescriptor)) +
                   (input.result_columns.capacity() * sizeof(ResultColumnMetadata)) +
                   (input.instructions.capacity() * sizeof(Instruction)) +
                   (input.aggregates.capacity() * sizeof(AggregateDescriptor)) +
                   (input.windows.capacity() * sizeof(WindowDescriptor)) +
                   (input.conflict_deletes.capacity() * sizeof(ConflictDeleteDescriptor)) +
                   (input.subroutines.capacity() * sizeof(SubroutineDescriptor)) +
                   (input.coroutines.capacity() * sizeof(CoroutineDescriptor));

  std::size_t max_const_bytes = 0U;
  for (const auto& value : input.constants) {
    const SqlValueType t = value.type();
    if (t == SqlValueType::Text || t == SqlValueType::Blob || value.has_pointer()) [[unlikely]] {
      if (const auto text = value.text_value(); text.has_value()) {
        max_const_bytes = std::max(max_const_bytes, text->bytes().size());
      } else if (const auto blob = value.blob_value(); blob.has_value()) {
        max_const_bytes = std::max(max_const_bytes, blob->size());
      }
      const std::size_t dyn_l = DynamicValueBytes(value, OwnedByteMeasure::LogicalSize);
      const std::size_t dyn_r = value.owned_capacity_bytes();
      if (dyn_l > (std::size_t{1} << 18U) || dyn_r > (std::size_t{1} << 18U)) {
        return false;
      }
      lb += dyn_l;
      rb += dyn_r;
    }
  }
  const std::size_t sym_count = input.symbols.size();
  for (const auto& symbol : input.symbols) {
    if (symbol.capacity() > 4096U) {
      return false;
    }
    lb += symbol.size();
    rb += symbol.capacity();
  }
  bool uses_extra_databases = false;
  for (const auto& cursor : input.cursors) {
    if (cursor.database_index != 0U) {
      uses_extra_databases = true;
    }
    if (cursor.root_page.value() == 0U || cursor.record_field_count == 0U ||
        cursor.virtual_table.has_value() || cursor.relation.has_value() ||
        cursor.fields.capacity() > 4096U || cursor.index_columns.capacity() > 4096U) {
      return false;
    }
    if (cursor.storage == CursorStorageKind::RowIdTable) {
      if (cursor.index_key_field_count != 0U || !cursor.index_columns.empty()) {
        return false;
      }
    } else if (cursor.storage == CursorStorageKind::Index) {
      if (cursor.index_key_field_count == 0U ||
          cursor.index_key_field_count >= std::numeric_limits<std::uint16_t>::max() ||
          cursor.index_key_field_count > cursor.index_columns.size() ||
          cursor.index_columns.size() != cursor.record_field_count ||
          cursor.index_columns.size() > std::numeric_limits<std::uint16_t>::max()) {
        return false;
      }
      for (const auto& column : cursor.index_columns) {
        if (column.collation.value() >= sym_count || !IsValid(column.order)) {
          return false;
        }
      }
    } else {
      return false;
    }
    for (const auto& field : cursor.fields) {
      if (field.kind == CursorFieldSourceKind::RecordField &&
          field.missing_value_kind == MissingFieldValueKind::Null &&
          !field.missing_value.has_value() && field.record_field < cursor.record_field_count)
          [[likely]] {
        continue;
      }
      if (field.kind == CursorFieldSourceKind::RowId &&
          cursor.storage == CursorStorageKind::RowIdTable && field.record_field == 0U &&
          field.missing_value_kind == MissingFieldValueKind::Null &&
          !field.missing_value.has_value()) {
        continue;
      }
      return false;
    }
    lb += (cursor.fields.size() * sizeof(CursorFieldSource)) +
          (cursor.index_columns.size() * sizeof(IndexColumnMetadata));
    rb += (cursor.fields.capacity() * sizeof(CursorFieldSource)) +
          (cursor.index_columns.capacity() * sizeof(IndexColumnMetadata));
  }
  const auto check_ordering_desc = [&](const OrderingRecordDescriptor& desc) noexcept -> bool {
    if (desc.field_count == 0U || desc.key_field_count == 0U ||
        desc.key_field_count > desc.field_count ||
        desc.key_columns.size() != desc.key_field_count ||
        desc.relation_purpose != RelationPurpose::Membership || desc.track_nulls ||
        desc.index_refill_cursor.has_value() || desc.key_columns.capacity() > 1024U) {
      return false;
    }
    for (const OrderingColumnMetadata& col : desc.key_columns) {
      if (col.collation.value() >= sym_count || !IsValid(col.order) ||
          !IsValid(col.null_placement)) {
        return false;
      }
    }
    lb += desc.key_columns.size() * sizeof(OrderingColumnMetadata);
    rb += desc.key_columns.capacity() * sizeof(OrderingColumnMetadata);
    return true;
  };
  for (const auto& sorter : input.sorters) {
    if (!check_ordering_desc(sorter)) {
      return false;
    }
  }
  for (const auto& top_n : input.top_ns) {
    if (!check_ordering_desc(top_n)) {
      return false;
    }
  }
  for (const auto& cmp : input.record_comparisons) {
    if (cmp.field_count == 0U || cmp.key_columns.empty() || cmp.key_columns.capacity() > 1024U) {
      return false;
    }
    for (const RecordComparisonColumnMetadata& key : cmp.key_columns) {
      if (key.field_index >= cmp.field_count || key.ordering.collation.value() >= sym_count ||
          !IsValid(key.ordering.order) || !IsValid(key.ordering.null_placement)) {
        return false;
      }
    }
    lb += cmp.key_columns.size() * sizeof(RecordComparisonColumnMetadata);
    rb += cmp.key_columns.capacity() * sizeof(RecordComparisonColumnMetadata);
  }
  for (const auto& agg : input.aggregates) {
    if (agg.function.value() >= sym_count || agg.collation.value() >= sym_count) {
      return false;
    }
  }
  for (const auto& column : input.result_columns) {
    if (column.name.capacity() > 4096U || !IsValidText(column.name, true) ||
        !IsValid(column.affinity)) [[unlikely]] {
      return false;
    }
    lb += column.name.size();
    rb += column.name.capacity();
    if (column.declared_type.has_value()) {
      if (column.declared_type->capacity() > 4096U || !IsValidText(*column.declared_type, true))
          [[unlikely]] {
        return false;
      }
      lb += column.declared_type->size();
      rb += column.declared_type->capacity();
    }
  }
  if (lb > max_bytes || rb > max_bytes) [[unlikely]] {
    return false;
  }
  owned_out = OwnedBytesSummary{
      .logical = lb,
      .retained = rb,
      .max_constant_bytes = max_const_bytes,
      .logical_ok = true,
      .retained_ok = true,
      .has_max_constant_bytes = true,
  };
  uses_extra_databases_out = uses_extra_databases;
  return true;
}

ProgramResult<void> CheckResultColumnsTextAndMetadata(const ProgramInput& input) {
  for (std::size_t index = 0; index < input.result_columns.size(); ++index) {
    const auto& column = input.result_columns[index];
    if (!IsValidText(column.name, true) ||
        (column.declared_type.has_value() && !IsValidText(*column.declared_type, true)) ||
        !IsValid(column.affinity)) [[unlikely]] {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::InvalidText, ProgramError::kNoInstruction, index));
    }
  }
  return {};
}

ProgramResult<void> CheckTextAndMetadata(const ProgramInput& input) {
  for (std::size_t index = 0; index < input.symbols.size(); ++index) {
    if (!IsValidText(input.symbols[index], false)) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::InvalidText, ProgramError::kNoInstruction, index));
    }
  }
  return CheckResultColumnsTextAndMetadata(input);
}

void ResetProgramInputForPool(ProgramInput& input) noexcept {
  const auto trim = [](auto& vec, std::size_t max_cap) noexcept {
    const std::size_t cap = vec.capacity();
    if (cap == 0U) [[likely]] {
      return;
    }
    vec.clear();
    if (cap > max_cap) [[unlikely]] {
      std::remove_reference_t<decltype(vec)>{}.swap(vec);
    }
  };
  input.schema_version = {};
  input.statement_kind = ProgramStatementKind::Select;
  input.transaction_access = ProgramTransactionAccess::Read;
  input.rollback_mode = ProgramRollbackMode::TransactionScope;
  input.write_effects = {};
  input.mutation_result = {};
  input.register_count = 0U;
  input.parameter_count = 0U;
  input.once_site_count = 0U;
  input.requires_database_snapshot = false;
  trim(input.constants, 64U);
  trim(input.symbols, 32U);
  trim(input.cursors, 16U);
  trim(input.write_cursors, 16U);
  trim(input.sorters, 8U);
  trim(input.top_ns, 8U);
  trim(input.hash_groups, 8U);
  trim(input.hash_joins, 8U);
  trim(input.relations, 8U);
  trim(input.record_comparisons, 16U);
  trim(input.result_columns, 32U);
  trim(input.instructions, 256U);
  trim(input.aggregates, 16U);
  trim(input.windows, 8U);
  trim(input.conflict_deletes, 8U);
  trim(input.subroutines, 8U);
  trim(input.coroutines, 8U);
}

}  // namespace modern_sqlite::bytecode_detail

namespace modern_sqlite {

void RecycledProgramStorage::Reset() noexcept {
  slot_.reset();
  std::vector<ResultColumnMetadata>{}.swap(result_columns_);
  for (auto& buf : cursor_fields_) {
    std::vector<CursorFieldSource>{}.swap(buf);
  }
  cursor_fields_count_ = 0U;
  for (auto& buf : index_columns_) {
    std::vector<IndexColumnMetadata>{}.swap(buf);
  }
  index_columns_count_ = 0U;
}

void RecycledProgramStorage::TryRecycle(std::shared_ptr<BytecodeProgram>& program) noexcept {
  if (slot_ != nullptr || program == nullptr || program.use_count() != 1L) {
    return;
  }
  const auto trim = [](auto& vec, std::size_t max_cap) noexcept {
    const std::size_t cap = vec.capacity();
    if (cap == 0U) [[likely]] {
      return;
    }
    vec.clear();
    if (cap > max_cap) [[unlikely]] {
      std::remove_reference_t<decltype(vec)>{}.swap(vec);
    }
  };
  ProgramInput& input = program->input_;
  for (ReadCursorDescriptor& cur : input.cursors) {
    if (cursor_fields_count_ < kMaxRecycledCursors && cur.fields.capacity() > 0U &&
        cur.fields.capacity() <= 64U) {
      cur.fields.clear();
      cursor_fields_[cursor_fields_count_++] = std::move(cur.fields);
    }
    if (index_columns_count_ < kMaxRecycledCursors && cur.index_columns.capacity() > 0U &&
        cur.index_columns.capacity() <= 16U) {
      cur.index_columns.clear();
      index_columns_[index_columns_count_++] = std::move(cur.index_columns);
    }
  }
  if (result_columns_.capacity() == 0U && input.result_columns.capacity() > 0U &&
      input.result_columns.capacity() <= 32U) {
    input.result_columns.clear();
    result_columns_ = std::move(input.result_columns);
  }
  bytecode_detail::ResetProgramInputForPool(input);
  program->metrics_ = {};
  program->execution_summary_ = {};
  trim(program->relation_borrowers_, 8U);
  trim(program->coroutine_ownership_, 16U);
  slot_ = std::move(program);
}

ProgramResult<void> RecycledProgramStorage::EmplaceBuilder(std::optional<ProgramBuilder>& target,
                                                           SchemaVersionRequirement schema_version,
                                                           ProgramResourceCounts resources,
                                                           ProgramLimits limits) {
  std::shared_ptr<BytecodeProgram> borrowed{};
  if (static_cast<std::size_t>(resources.registers) <= limits.maximum_registers &&
      static_cast<std::size_t>(resources.parameters) <= limits.maximum_parameters &&
      slot_ != nullptr && slot_.use_count() == 1L) {
    borrowed = std::move(slot_);
  }
  auto created = ProgramBuilder::EmplaceIntoWithSlot(target, schema_version, resources, limits,
                                                     std::move(borrowed));
  if (!created) {
    return created;
  }
  return {};
}

ProgramResult<std::shared_ptr<BytecodeProgram>> RecycledProgramStorage::BuildShared(
    ProgramBuilder&& builder, std::vector<ResultColumnMetadata> result_columns,
    ProgramVerificationMode verification) {
  const auto invalidate_builder = [&builder]() noexcept {
    builder.owner_ = 0U;
    builder.fast_insn_remaining_ = 0U;
    builder.input_ = nullptr;
    builder.borrowed_slot_.reset();
    builder.owned_input_.reset();
  };
  if (auto ready = builder.PrepareForBuild(std::move(result_columns)); !ready) {
    invalidate_builder();
    return std::unexpected(ready.error());
  }
  bytecode_detail::ProgramAnalysis verified{};
  const bool verified_ok = [&]() noexcept -> bool {
    if constexpr (TrustedInternalReleaseBypassCompiledIn()) {
      if (verification == ProgramVerificationMode::TrustedInternalRelease) {
        return bytecode_detail::TryFinalizeTrustedSimpleRead(
            *builder.input_, builder.limits_,
            bytecode_detail::TrustedBuilderSummary{
                .peek_disqualified_mask = builder.peek_disqualified_mask_,
                .compare_collation_mask = builder.compare_collation_mask_,
                .compare_collation_overflow = builder.compare_collation_overflow_,
                .has_scalar_calls = builder.has_scalar_calls_,
            },
            verified);
      }
    } else {
      (void)verification;
    }
    return false;
  }();
  if (!verified_ok) {
    if (auto status = bytecode_detail::VerifyBuilderInput(
            *builder.input_, builder.limits_, verified, builder.BoundLabelAddresses(), true);
        !status) {
      invalidate_builder();
      return std::unexpected(status.error());
    }
  }
  if (builder.borrowed_slot_ != nullptr && builder.input_ == &builder.borrowed_slot_->input_) {
    std::shared_ptr<BytecodeProgram> out = std::move(builder.borrowed_slot_);
    invalidate_builder();
    out->metrics_ = verified.metrics;
    out->execution_summary_ = verified.execution_summary;
    if (!verified.relation_borrowers.empty() || !out->relation_borrowers_.empty()) {
      out->relation_borrowers_ = std::move(verified.relation_borrowers);
    }
    if (!verified.coroutine_ownership.empty() || !out->coroutine_ownership_.empty()) {
      out->coroutine_ownership_ = std::move(verified.coroutine_ownership);
    }
    return out;
  }
  if (slot_ != nullptr && slot_.use_count() == 1L) {
    bytecode_detail::MoveProgramInputForReuse(slot_->input_, *builder.input_);
    invalidate_builder();
    slot_->metrics_ = verified.metrics;
    slot_->execution_summary_ = verified.execution_summary;
    if (!verified.relation_borrowers.empty() || !slot_->relation_borrowers_.empty()) {
      slot_->relation_borrowers_ = std::move(verified.relation_borrowers);
    }
    if (!verified.coroutine_ownership.empty() || !slot_->coroutine_ownership_.empty()) {
      slot_->coroutine_ownership_ = std::move(verified.coroutine_ownership);
    }
    return std::move(slot_);
  }
  auto out = std::make_shared<BytecodeProgram>(
      BytecodeProgram::ConstructTag{}, std::move(*builder.input_), verified.metrics,
      std::move(verified.relation_borrowers), std::move(verified.coroutine_ownership),
      verified.execution_summary);
  invalidate_builder();
  return out;
}

std::vector<ResultColumnMetadata> RecycledProgramStorage::TakeResultColumnsBuffer() noexcept {
  std::vector<ResultColumnMetadata> out = std::move(result_columns_);
  out.clear();
  return out;
}

std::vector<CursorFieldSource> RecycledProgramStorage::TakeCursorFieldsBuffer(
    std::size_t min_capacity) noexcept {
  if (cursor_fields_count_ == 0U) {
    return {};
  }
  std::size_t chosen = cursor_fields_count_ - 1U;
  if (min_capacity > 0U && cursor_fields_count_ > 1U) {
    std::size_t best_fit = cursor_fields_count_;
    std::size_t largest = 0U;
    for (std::size_t i = 0U; i < cursor_fields_count_; ++i) {
      const std::size_t cap = cursor_fields_[i].capacity();
      if (cap >= min_capacity &&
          (best_fit == cursor_fields_count_ || cap < cursor_fields_[best_fit].capacity())) {
        best_fit = i;
      }
      if (cap > cursor_fields_[largest].capacity()) {
        largest = i;
      }
    }
    chosen = best_fit != cursor_fields_count_ ? best_fit : largest;
  }
  std::vector<CursorFieldSource> out = std::move(cursor_fields_[chosen]);
  --cursor_fields_count_;
  if (chosen != cursor_fields_count_) {
    cursor_fields_[chosen] = std::move(cursor_fields_[cursor_fields_count_]);
  }
  out.clear();
  return out;
}

std::vector<IndexColumnMetadata> RecycledProgramStorage::TakeIndexColumnsBuffer(
    std::size_t min_capacity) noexcept {
  if (index_columns_count_ == 0U) {
    return {};
  }
  std::size_t chosen = index_columns_count_ - 1U;
  if (min_capacity > 0U && index_columns_count_ > 1U) {
    for (std::size_t i = 0U; i < index_columns_count_; ++i) {
      if (index_columns_[i].capacity() >= min_capacity) {
        chosen = i;
        break;
      }
    }
  }
  std::vector<IndexColumnMetadata> out = std::move(index_columns_[chosen]);
  --index_columns_count_;
  if (chosen != index_columns_count_) {
    index_columns_[chosen] = std::move(index_columns_[index_columns_count_]);
  }
  out.clear();
  return out;
}

std::string_view InstructionKindName(InstructionKind kind) noexcept {
  switch (kind) {
    case InstructionKind::Halt:
      return "halt";
    case InstructionKind::LoadConstant:
      return "load_constant";
    case InstructionKind::LoadParameter:
      return "load_parameter";
    case InstructionKind::Copy:
      return "copy";
    case InstructionKind::Unary:
      return "unary";
    case InstructionKind::Binary:
      return "binary";
    case InstructionKind::ApplyAffinity:
      return "apply_affinity";
    case InstructionKind::MustBeInteger:
      return "must_be_integer";
    case InstructionKind::RealAffinity:
      return "real_affinity";
    case InstructionKind::RealStorageAffinity:
      return "real_storage_affinity";
    case InstructionKind::Cast:
      return "cast";
    case InstructionKind::OpenRead:
      return "open_read";
    case InstructionKind::OpenMutation:
      return "open_mutation";
    case InstructionKind::OpenWrite:
      return "open_write";
    case InstructionKind::Close:
      return "close";
    case InstructionKind::CloseWrite:
      return "close_write";
    case InstructionKind::Rewind:
      return "rewind";
    case InstructionKind::Next:
      return "next";
    case InstructionKind::Last:
      return "last";
    case InstructionKind::Previous:
      return "previous";
    case InstructionKind::NullRow:
      return "null_row";
    case InstructionKind::CallSubroutine:
      return "call_subroutine";
    case InstructionKind::ReturnSubroutine:
      return "return_subroutine";
    case InstructionKind::ClearRowIdList:
      return "clear_rowid_list";
    case InstructionKind::AppendRowIdList:
      return "append_rowid_list";
    case InstructionKind::RewindRowIdList:
      return "rewind_rowid_list";
    case InstructionKind::NextRowIdList:
      return "next_rowid_list";
    case InstructionKind::SeekRowId:
      return "seek_rowid";
    case InstructionKind::SeekTableRowId:
      return "seek_table_rowid";
    case InstructionKind::SeekIndex:
      return "seek_index";
    case InstructionKind::CheckIndexRange:
      return "check_index_range";
    case InstructionKind::ReadField:
      return "read_field";
    case InstructionKind::ReadRowId:
      return "read_rowid";
    case InstructionKind::ResolveInsertRowId:
      return "resolve_insert_rowid";
    case InstructionKind::CheckInsertRowId:
      return "check_insert_rowid";
    case InstructionKind::CheckUpdateRowId:
      return "check_update_rowid";
    case InstructionKind::BuildTableRecord:
      return "build_table_record";
    case InstructionKind::CheckUniqueIndex:
      return "check_unique_index";
    case InstructionKind::InsertIndex:
      return "insert_index";
    case InstructionKind::InsertSorterIndex:
      return "insert_sorter_index";
    case InstructionKind::DeleteIndex:
      return "delete_index";
    case InstructionKind::InsertTable:
      return "insert_table";
    case InstructionKind::DeleteTable:
      return "delete_table";
    case InstructionKind::DeleteCurrentTable:
      return "delete_current_table";
    case InstructionKind::UpdateCurrentTable:
      return "update_current_table";
    case InstructionKind::UpdateTable:
      return "update_table";
    case InstructionKind::EnsureDatabaseInitialized:
      return "ensure_database_initialized";
    case InstructionKind::CreateTableRoot:
      return "create_table_root";
    case InstructionKind::CreateIndexRoot:
      return "create_index_root";
    case InstructionKind::ClearStat1:
      return "clear_stat1";
    case InstructionKind::ComputeIndexStat1:
      return "compute_index_stat1";
    case InstructionKind::ComputeTableStat1:
      return "compute_table_stat1";
    case InstructionKind::IncrementSchemaCookie:
      return "increment_schema_cookie";
    case InstructionKind::Compare:
      return "compare";
    case InstructionKind::CallScalar:
      return "call_scalar";
    case InstructionKind::CallColumnScalar:
      return "call_column_scalar";
    case InstructionKind::InitCoroutine:
      return "init_coroutine";
    case InstructionKind::ResumeCoroutine:
      return "resume_coroutine";
    case InstructionKind::YieldCoroutine:
      return "yield_coroutine";
    case InstructionKind::EndCoroutine:
      return "end_coroutine";
    case InstructionKind::CancelCoroutine:
      return "cancel_coroutine";
    case InstructionKind::EncodeRecord:
      return "encode_record";
    case InstructionKind::Move:
      return "move";
    case InstructionKind::InsertEncodedSorter:
      return "insert_encoded_sorter";
    case InstructionKind::InsertEncodedTopN:
      return "insert_encoded_top_n";
    case InstructionKind::Jump:
      return "jump";
    case InstructionKind::JumpIf:
      return "jump_if";
    case InstructionKind::ResultRow:
      return "result_row";
    case InstructionKind::OpenSorter:
      return "open_sorter";
    case InstructionKind::InsertSorter:
      return "insert_sorter";
    case InstructionKind::RewindSorter:
      return "rewind_sorter";
    case InstructionKind::ReadSorterField:
      return "read_sorter_field";
    case InstructionKind::NextSorter:
      return "next_sorter";
    case InstructionKind::ResetSorter:
      return "reset_sorter";
    case InstructionKind::CloseSorter:
      return "close_sorter";
    case InstructionKind::OpenTopN:
      return "open_top_n";
    case InstructionKind::CheckTopN:
      return "check_top_n";
    case InstructionKind::InsertTopN:
      return "insert_top_n";
    case InstructionKind::RewindTopN:
      return "rewind_top_n";
    case InstructionKind::ReadTopNField:
      return "read_top_n_field";
    case InstructionKind::NextTopN:
      return "next_top_n";
    case InstructionKind::ResetTopN:
      return "reset_top_n";
    case InstructionKind::CloseTopN:
      return "close_top_n";
    case InstructionKind::OpenRelation:
      return "open_relation";
    case InstructionKind::InsertRelation:
      return "insert_relation";
    case InstructionKind::ContainsRelation:
      return "contains_relation";
    case InstructionKind::DeleteRelation:
      return "delete_relation";
    case InstructionKind::RewindRelation:
      return "rewind_relation";
    case InstructionKind::ReadRelationField:
      return "read_relation_field";
    case InstructionKind::NextRelation:
      return "next_relation";
    case InstructionKind::PopRelation:
      return "pop_relation";
    case InstructionKind::ResetRelation:
      return "reset_relation";
    case InstructionKind::CloseRelation:
      return "close_relation";
    case InstructionKind::CompareRecords:
      return "compare_records";
    case InstructionKind::OpenAggregate:
      return "open_aggregate";
    case InstructionKind::StepAggregate:
      return "step_aggregate";
    case InstructionKind::FinalizeAggregate:
      return "finalize_aggregate";
    case InstructionKind::ResetAggregate:
      return "reset_aggregate";
    case InstructionKind::CloseAggregate:
      return "close_aggregate";
    case InstructionKind::EvaluateWindow:
      return "evaluate_window";
    case InstructionKind::CurrentTime:
      return "current_time";
    case InstructionKind::HaltConstraint:
      return "halt_constraint";
    case InstructionKind::CheckRowIdExists:
      return "check_rowid_exists";
    case InstructionKind::FindUniqueIndexConflict:
      return "find_unique_index_conflict";
    case InstructionKind::DeleteConflictingRow:
      return "delete_conflicting_row";
    case InstructionKind::LoadAutoIncrement:
      return "load_autoincrement";
    case InstructionKind::UpdateAutoIncrementMax:
      return "update_autoincrement_max";
    case InstructionKind::StoreAutoIncrement:
      return "store_autoincrement";
    case InstructionKind::Raise:
      return "raise";
    case InstructionKind::StrictTypeCheck:
      return "strict_type_check";
    case InstructionKind::FilterVirtualCursor:
      return "filter_virtual_cursor";
    case InstructionKind::OpenHashGroup:
      return "open_hash_group";
    case InstructionKind::StepHashGroup:
      return "step_hash_group";
    case InstructionKind::RewindHashGroup:
      return "rewind_hash_group";
    case InstructionKind::ReadHashGroupField:
      return "read_hash_group_field";
    case InstructionKind::NextHashGroup:
      return "next_hash_group";
    case InstructionKind::CloseHashGroup:
      return "close_hash_group";
    case InstructionKind::OpenHashJoin:
      return "open_hash_join";
    case InstructionKind::CheckHashJoin:
      return "check_hash_join";
    case InstructionKind::BuildHashJoin:
      return "build_hash_join";
    case InstructionKind::SealHashJoin:
      return "seal_hash_join";
    case InstructionKind::ProbeHashJoin:
      return "probe_hash_join";
    case InstructionKind::NextHashJoin:
      return "next_hash_join";
    case InstructionKind::ReadHashJoinField:
      return "read_hash_join_field";
    case InstructionKind::NullHashJoin:
      return "null_hash_join";
    case InstructionKind::CloseHashJoin:
      return "close_hash_join";
    case InstructionKind::CheckRelationLookup:
      return "check_relation_lookup";
    case InstructionKind::CheckRelationMembership:
      return "check_relation_membership";
    case InstructionKind::ProbeRelationMembership:
      return "probe_relation_membership";
    case InstructionKind::Once:
      return "once";
    case InstructionKind::SealRelation:
      return "seal_relation";
    case InstructionKind::SeekRelationPrefix:
      return "seek_relation_prefix";
    case InstructionKind::NextRelationPrefix:
      return "next_relation_prefix";
  }
  return "unknown";
}

ErrorCode ProgramError::base_error_code() const noexcept {
  switch (code) {
    case ProgramErrorCode::InstructionLimitExceeded:
    case ProgramErrorCode::RegisterLimitExceeded:
    case ProgramErrorCode::CursorLimitExceeded:
    case ProgramErrorCode::SorterLimitExceeded:
    case ProgramErrorCode::TopNLimitExceeded:
    case ProgramErrorCode::RelationLimitExceeded:
    case ProgramErrorCode::RecordComparisonLimitExceeded:
    case ProgramErrorCode::ParameterLimitExceeded:
    case ProgramErrorCode::ConstantLimitExceeded:
    case ProgramErrorCode::SymbolLimitExceeded:
    case ProgramErrorCode::ResultColumnLimitExceeded:
    case ProgramErrorCode::LabelLimitExceeded:
    case ProgramErrorCode::OwnedBytesLimitExceeded:
    case ProgramErrorCode::AnalysisLimitExceeded:
    case ProgramErrorCode::AnalysisWorkLimitExceeded:
    case ProgramErrorCode::AggregateLimitExceeded:
    case ProgramErrorCode::HashGroupLimitExceeded:
    case ProgramErrorCode::HashJoinLimitExceeded:
      return ErrorCode::TooLarge;
    case ProgramErrorCode::EmptyProgram:
    case ProgramErrorCode::InvalidRootPage:
    case ProgramErrorCode::InvalidCursorDescriptor:
    case ProgramErrorCode::InvalidExecutionMetadata:
    case ProgramErrorCode::InvalidRegister:
    case ProgramErrorCode::InvalidRegisterRange:
    case ProgramErrorCode::InvalidParameter:
    case ProgramErrorCode::InvalidConstant:
    case ProgramErrorCode::InvalidSymbol:
    case ProgramErrorCode::InvalidCursor:
    case ProgramErrorCode::InvalidSorter:
    case ProgramErrorCode::InvalidTopN:
    case ProgramErrorCode::InvalidRelation:
    case ProgramErrorCode::InvalidRecordComparison:
    case ProgramErrorCode::InvalidOrderingDescriptor:
    case ProgramErrorCode::InvalidField:
    case ProgramErrorCode::InvalidBranchTarget:
    case ProgramErrorCode::InvalidEnumValue:
    case ProgramErrorCode::InvalidText:
    case ProgramErrorCode::ResultShapeMismatch:
    case ProgramErrorCode::BranchRequiresLabel:
    case ProgramErrorCode::InvalidBuilder:
    case ProgramErrorCode::ForeignLabel:
    case ProgramErrorCode::InvalidLabel:
    case ProgramErrorCode::LabelAlreadyBound:
    case ProgramErrorCode::UnboundLabel:
    case ProgramErrorCode::LabelTargetOutOfRange:
    case ProgramErrorCode::UninitializedRegister:
    case ProgramErrorCode::CursorAlreadyOpen:
    case ProgramErrorCode::CursorAlreadyClosed:
    case ProgramErrorCode::CursorNotOpen:
    case ProgramErrorCode::CursorNotPositioned:
    case ProgramErrorCode::CursorStateConflict:
    case ProgramErrorCode::CapabilityAlreadyOpen:
    case ProgramErrorCode::CapabilityAlreadyClosed:
    case ProgramErrorCode::CapabilityNotOpen:
    case ProgramErrorCode::CapabilityNotWriting:
    case ProgramErrorCode::CapabilityNotPositioned:
    case ProgramErrorCode::CapabilityStateConflict:
    case ProgramErrorCode::TopNCandidatePending:
    case ProgramErrorCode::TopNCandidateRequired:
    case ProgramErrorCode::RowIdOperationRequiresRowIdTable:
    case ProgramErrorCode::IndexOperationRequiresIndex:
    case ProgramErrorCode::FallthroughPastEnd:
    case ProgramErrorCode::UnreachableInstruction:
    case ProgramErrorCode::InvalidAggregate:
    case ProgramErrorCode::InvalidAggregateDescriptor:
    case ProgramErrorCode::InvalidSubroutine:
    case ProgramErrorCode::InvalidSubroutineDescriptor:
    case ProgramErrorCode::RecursiveSubroutine:
    case ProgramErrorCode::InvalidSubroutineControl:
    case ProgramErrorCode::InvalidCoroutine:
    case ProgramErrorCode::InvalidCoroutineDescriptor:
    case ProgramErrorCode::InvalidCoroutineControl:
    case ProgramErrorCode::UninitializedCoroutine:
    case ProgramErrorCode::CoroutineStateConflict:
    case ProgramErrorCode::CoroutineRegisterConflict:
    case ProgramErrorCode::InvalidOnceSite:
    case ProgramErrorCode::InvalidHashGroup:
    case ProgramErrorCode::InvalidHashGroupDescriptor:
    case ProgramErrorCode::InvalidHashJoin:
    case ProgramErrorCode::InvalidHashJoinDescriptor:
      return ErrorCode::Misuse;
  }
  return ErrorCode::Internal;
}

}  // namespace modern_sqlite
