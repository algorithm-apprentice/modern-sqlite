#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::ApplyTableRecordAffinity;
using vm_detail::ColumnFunctionConsumer;
using vm_detail::ConvertRowIdSeek;
using vm_detail::DispatchResult;
using vm_detail::LosslessRowId;
using vm_detail::RetainStat1ChangedSuffix;
using vm_detail::RowIdSeekDisposition;
using vm_detail::RowIdSeekTarget;
using vm_detail::RuntimeCursor;
using vm_detail::RuntimeIndexRefill;
using vm_detail::RuntimeWriteCursor;
using vm_detail::Stat1Accumulator;
using vm_detail::Stat1PreviousField;
using vm_detail::VmError;
}  // namespace

DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenReadCursorInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  const ReadCursorDescriptor& descriptor = program_->cursor(operation.cursor);
  runtime.ClearRecordCache();
  runtime.column_cache.bytes.reset();
  if (descriptor.storage == CursorStorageKind::kRowIdTable) {
    auto cursor = TableBtreeCursor::Open(*database_, PageNumber(descriptor.root_page.value()));
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    runtime.storage = std::move(*cursor);
  } else if (descriptor.storage == CursorStorageKind::kEphemeralIndex ||
             descriptor.storage == CursorStorageKind::kEphemeralTable) {
    if (!descriptor.relation.has_value()) {
      return std::unexpected(
          VmError(ErrorCode::kInternal, "ephemeral source has no relation owner"));
    }
    const RelationId relation_id = *descriptor.relation;
    auto relation = Relation(relation_id);
    if (!relation.has_value()) {
      return std::unexpected(std::move(relation.error()));
    }
    runtime.storage = relation_id;
  } else {
    auto info = RuntimeIndexInfo(descriptor.index_columns, descriptor.index_key_field_count);
    if (!info.has_value()) {
      return std::unexpected(std::move(info.error()));
    }
    auto cursor = IndexBtreeCursor::Open(*database_, PageNumber(descriptor.root_page.value()),
                                         std::move(*info));
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    runtime.storage = std::move(*cursor);
  }
  auto prepared = runtime.columns.Prepare(descriptor.record_field_count);
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenMutationCursorInstruction& operation) {
  if (writer_ == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::kMisuse, "mutation cursor requires a transaction writer"));
  }
  RuntimeCursor& runtime = Cursor(operation.cursor);
  const ReadCursorDescriptor& descriptor = program_->cursor(operation.cursor);
  if (descriptor.storage != CursorStorageKind::kRowIdTable) {
    return std::unexpected(VmError(ErrorCode::kInternal, "mutation cursor requires a rowid table"));
  }
  runtime.ClearRecordCache();
  runtime.column_cache.bytes.reset();
  auto table = writer_->OpenTableBtree(PageNumber(descriptor.root_page.value()));
  if (!table.has_value()) {
    return std::unexpected(std::move(table.error()));
  }
  auto cursor = table->OpenMutationCursor();
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  runtime.storage = std::move(*cursor);
  auto prepared = runtime.columns.Prepare(descriptor.record_field_count);
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseCursorInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  runtime.column_cache.bytes.reset();
  if (const auto* id = std::get_if<RelationId>(&runtime.storage); id != nullptr) {
    auto relation = Relation(*id);
    if (!relation.has_value()) {
      return std::unexpected(std::move(relation.error()));
    }
    auto cleared = (*relation)->ClearPosition();
    if (!cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
  }
  runtime.storage = std::monostate{};
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NullRowInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto cleared = std::visit(
      [this](auto& cursor) -> Status {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, TableBtreeCursor> || std::is_same_v<T, IndexBtreeCursor>) {
          return cursor.ClearPosition();
        } else if constexpr (std::is_same_v<T, RelationId>) {
          auto relation = Relation(cursor);
          if (!relation.has_value()) {
            return std::unexpected(std::move(relation.error()));
          }
          return (*relation)->ClearPosition();
        } else {
          return std::unexpected(
              VmError(ErrorCode::kInternal, "NULL-row publication requires an open read cursor"));
        }
      },
      runtime.storage);
  if (!cleared.has_value()) {
    return std::unexpected(std::move(cleared.error()));
  }
  runtime.row_state =
      operation.enabled ? RuntimeCursor::RowState::VirtualNull : RuntimeCursor::RowState::Ordinary;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenWriteCursorInstruction& operation) {
  if (writer_ == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::kMisuse, "write cursor requires a transaction writer"));
  }
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  if (descriptor.pending_root) {
    return std::unexpected(
        VmError(ErrorCode::kInternal, "dynamic write cursor requires root creation"));
  }
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (descriptor.storage == WriteCursorStorageKind::kRowIdTable) {
    auto table = writer_->OpenTableBtree(PageNumber(descriptor.root_page.value()));
    if (!table.has_value()) {
      return std::unexpected(std::move(table.error()));
    }
    runtime.table = std::move(*table);
  } else {
    const std::size_t native_key_count =
        descriptor.unique_not_null ? descriptor.key_term_count : descriptor.index_columns.size();
    auto info = RuntimeIndexInfo(descriptor.index_columns, native_key_count);
    if (!info.has_value()) {
      return std::unexpected(std::move(info.error()));
    }
    auto index =
        writer_->OpenIndexBtree(PageNumber(descriptor.root_page.value()), std::move(*info));
    if (!index.has_value()) {
      return std::unexpected(std::move(index.error()));
    }
    runtime.index = std::move(*index);
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseWriteCursorInstruction& operation) {
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  runtime.index_refill.reset();
  runtime.table.reset();
  runtime.index.reset();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ResolveInsertRowIdInstruction& operation) {
  const SqlValue& input = Register(operation.input);
  if (input.type() != SqlValueType::kNull) {
    const std::optional<std::int64_t> rowid = LosslessRowId(input);
    if (!rowid.has_value()) {
      return std::unexpected(VmError(ErrorCode::kTypeMismatch, "datatype mismatch"));
    }
    return SetRegister(operation.output, *rowid);
  }

  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  PageNumber root_page{descriptor.root_page.value()};
  if (descriptor.pending_root) {
    RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
    if (!runtime.table.has_value()) {
      return std::unexpected(
          VmError(ErrorCode::kInternal, "generated rowid used a closed dynamic table cursor"));
    }
    root_page = runtime.table->root_page();
  }
  auto cursor = TableBtreeCursor::Open(*database_, root_page);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto has_last = cursor->Last();
  if (!has_last.has_value()) {
    return std::unexpected(std::move(has_last.error()));
  }
  if (!*has_last) {
    return SetRegister(operation.output, std::int64_t{1});
  }
  auto maximum = cursor->rowid();
  if (!maximum.has_value()) {
    return std::unexpected(std::move(maximum.error()));
  }
  if (*maximum < std::numeric_limits<std::int64_t>::max()) {
    return SetRegister(operation.output, *maximum + 1);
  }

  constexpr std::uint64_t kRandomRowIdMask =
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) >> 1U;
  for (std::size_t attempt = 0; attempt < 100U; ++attempt) {
    std::array<std::byte, sizeof(std::uint64_t)> random{};
    Status generated = writer_->RandomBytes(MutableByteView{random});
    if (!generated.has_value()) {
      return std::unexpected(std::move(generated.error()));
    }
    const auto bits = std::bit_cast<std::uint64_t>(random);
    const auto candidate = static_cast<std::int64_t>((bits & kRandomRowIdMask) + 1U);
    auto found = cursor->Seek(candidate, BtreeSeekMode::kEqual);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!*found) {
      return SetRegister(operation.output, candidate);
    }
  }
  return std::unexpected(VmError(ErrorCode::kFull, "database or disk is full"));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const BuildTableRecordInstruction& operation) {
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  std::vector<SqlValue> values;
  values.reserve(descriptor.columns.size());
  for (std::size_t index = 0; index < descriptor.columns.size(); ++index) {
    const WriteColumnDescriptor& column = descriptor.columns[index];
    SqlValue value;
    if (!column.rowid_alias) {
      value =
          Register(RegisterId(operation.first_value.value() + static_cast<std::uint32_t>(index)))
              .Clone();
      if (operation.affinity_mode == TableRecordAffinityMode::kApplyColumnAffinity) {
        auto applied = ApplyTableRecordAffinity(std::move(value), column.affinity, record_options_);
        if (!applied.has_value()) {
          return std::unexpected(std::move(applied.error()));
        }
        value = std::move(*applied);
      }
    }
    if (!column.rowid_alias && column.not_null && value.type() == SqlValueType::kNull) {
      return std::unexpected(VmError(ErrorCode::kConstraint, "NOT NULL constraint failed"));
    }
    values.push_back(std::move(value));
  }
  auto encoded = EncodeRecord(values, record_options_);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  return SetRegister(operation.output, SqlValue::Blob(std::move(*encoded)));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckInsertRowIdInstruction& operation) {
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  const std::optional<std::int64_t> rowid = Register(operation.rowid).integer_value();
  if (!rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::kInternal, "INSERT rowid is not an integer"));
  }
  auto cursor = TableBtreeCursor::Open(*database_, PageNumber(descriptor.root_page.value()));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto found = cursor->Seek(*rowid, BtreeSeekMode::kEqual);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (*found) {
    return std::unexpected(VmError(ErrorCode::kConstraint, "UNIQUE constraint failed"));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckUpdateRowIdInstruction& operation) {
  const std::optional<std::int64_t> old_rowid = LosslessRowId(Register(operation.old_rowid));
  const std::optional<std::int64_t> new_rowid = LosslessRowId(Register(operation.new_rowid));
  if (!old_rowid.has_value() || !new_rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::kTypeMismatch, "datatype mismatch"));
  }
  if (*old_rowid == *new_rowid) {
    return std::nullopt;
  }
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  auto cursor = TableBtreeCursor::Open(*database_, PageNumber(descriptor.root_page.value()));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto found = cursor->Seek(*new_rowid, BtreeSeekMode::kEqual);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (*found) {
    return std::unexpected(VmError(ErrorCode::kConstraint, "UNIQUE constraint failed"));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckUniqueIndexInstruction& operation) {
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (!runtime.index.has_value()) {
    return std::unexpected(
        VmError(ErrorCode::kInternal, "unique check used a closed index write cursor"));
  }
  const std::span<const SqlValue> key = std::span<const SqlValue>{registers_}.subspan(
      operation.first_key.value(), operation.key_count);
  if (std::ranges::any_of(
          key, [](const SqlValue& value) { return value.type() == SqlValueType::kNull; })) {
    return std::nullopt;
  }
  auto matched = runtime.index->FindPrefixRowId(key);
  if (!matched.has_value()) {
    return std::unexpected(std::move(matched.error()));
  }
  if (!matched->has_value()) {
    return std::nullopt;
  }
  if (operation.ignored_rowid.has_value()) {
    const std::optional<std::int64_t> ignored = Register(*operation.ignored_rowid).integer_value();
    if (!ignored.has_value()) {
      return std::unexpected(
          VmError(ErrorCode::kInternal, "unique check ignored rowid is not an integer"));
    }
    if (**matched == *ignored) {
      return std::nullopt;
    }
  }
  return std::unexpected(VmError(ErrorCode::kConstraint, "UNIQUE constraint failed"));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertIndexInstruction& operation) {
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (!runtime.index.has_value()) {
    return std::unexpected(
        VmError(ErrorCode::kInternal, "insert used a closed index write cursor"));
  }
  const std::span<const SqlValue> values = std::span<const SqlValue>{registers_}.subspan(
      operation.first_value.value(), operation.value_count);
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  if (descriptor.unique) {
    const std::span<const SqlValue> key = values.first(descriptor.key_term_count);
    if (!std::ranges::any_of(
            key, [](const SqlValue& value) { return value.type() == SqlValueType::kNull; })) {
      auto matched = runtime.index->FindPrefixRowId(key);
      if (!matched.has_value()) {
        return std::unexpected(std::move(matched.error()));
      }
      if (matched->has_value()) {
        return std::unexpected(VmError(ErrorCode::kConstraint, "UNIQUE constraint failed"));
      }
    }
  }
  Status inserted = runtime.index->Insert(values);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertSorterIndexInstruction& operation) {
  std::optional<RecordSorter>& sorter = sorters_[operation.sorter.value()];
  const OrderingRecordDescriptor& ordering = program_->sorter(operation.sorter);
  if (!sorter.has_value() || !ordering.index_refill_cursor.has_value()) {
    return std::unexpected(VmError(ErrorCode::kMisuse, "index refill sorter is not open"));
  }
  RuntimeWriteCursor& runtime = WriteCursor(*ordering.index_refill_cursor);
  if (!runtime.index_refill.has_value()) {
    return std::unexpected(VmError(ErrorCode::kMisuse, "index append cursor is not open"));
  }
  auto current = sorter->current_record();
  if (!current.has_value()) {
    return std::unexpected(std::move(current.error()));
  }
  RuntimeIndexRefill& refill = *runtime.index_refill;
  const WriteCursorDescriptor& descriptor = program_->write_cursor(*ordering.index_refill_cursor);
  auto rowid_field = current->field(descriptor.key_term_count);
  if (!rowid_field.has_value()) {
    return std::unexpected(std::move(rowid_field.error()));
  }
  const std::optional<std::int64_t> rowid = rowid_field->integer_value();
  if (refill.previous_size != 0U) {
    auto previous = RecordView::Parse(refill.previous_record.view().first(refill.previous_size),
                                      record_options_);
    if (!previous.has_value()) {
      return std::unexpected(std::move(previous.error()));
    }
    auto compared = sorter->CompareCurrent(*previous);
    if (!compared.has_value()) {
      return std::unexpected(std::move(compared.error()));
    }
    if (*compared == std::weak_ordering::equivalent) {
      if (descriptor.unique) {
        bool contains_null = false;
        RecordCursor fields = current->cursor();
        for (std::uint32_t term = 0; term < descriptor.key_term_count; ++term) {
          const std::optional<RecordFieldView> field = fields.Next();
          if (!field.has_value()) {
            return std::unexpected(
                VmError(ErrorCode::kCorruption, "index refill key field is missing"));
          }
          contains_null = contains_null || field->type() == SqlValueType::kNull;
        }
        if (!contains_null) {
          return std::unexpected(VmError(ErrorCode::kConstraint, "UNIQUE constraint failed"));
        }
      }
      auto previous_rowid = previous->field(descriptor.key_term_count);
      if (!previous_rowid.has_value()) {
        return std::unexpected(std::move(previous_rowid.error()));
      }
      const std::optional<std::int64_t> previous_integer = previous_rowid->integer_value();
      if (!rowid.has_value() || !previous_integer.has_value() || *rowid <= *previous_integer) {
        return std::unexpected(
            VmError(ErrorCode::kMisuse, "index refill physical keys are not increasing"));
      }
    } else if (*compared == std::weak_ordering::less) {
      return std::unexpected(
          VmError(ErrorCode::kMisuse, "index refill logical keys are not increasing"));
    }
  }
  if (!rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::kMisuse, "index refill rowid is not an integer"));
  }
  const ByteView encoded = current->encoded();
  if (encoded.size() > limits_.maximum_value_bytes) {
    return std::unexpected(
        VmError(ErrorCode::kTooLarge, "index refill record exceeds the VM value limit"));
  }
  auto retained = SqlValueAccess::RetainBytes(refill.previous_record, encoded);
  if (!retained.has_value()) {
    return std::unexpected(std::move(retained.error()));
  }
  refill.previous_size = encoded.size();
  auto record =
      RecordView::Parse(refill.previous_record.view().first(refill.previous_size), record_options_);
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  auto appended = refill.cursor.AppendSorted(*record);
  if (!appended.has_value()) {
    return std::unexpected(std::move(appended.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const DeleteIndexInstruction& operation) {
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (!runtime.index.has_value()) {
    return std::unexpected(
        VmError(ErrorCode::kInternal, "delete used a closed index write cursor"));
  }
  const std::span<const SqlValue> values = std::span<const SqlValue>{registers_}.subspan(
      operation.first_value.value(), operation.value_count);
  auto deleted = runtime.index->Delete(values);
  if (!deleted.has_value()) {
    return std::unexpected(std::move(deleted.error()));
  }
  if (!*deleted) {
    return std::unexpected(VmError(ErrorCode::kCorruption, "old index key does not exist"));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertTableInstruction& operation) {
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (!runtime.table.has_value()) {
    return std::unexpected(VmError(ErrorCode::kInternal, "insert used a closed write cursor"));
  }
  const std::optional<std::int64_t> rowid = LosslessRowId(Register(operation.rowid));
  const std::optional<ByteView> record = Register(operation.record).blob_value();
  if (!rowid.has_value() || !record.has_value()) {
    return std::unexpected(VmError(ErrorCode::kTypeMismatch, "datatype mismatch"));
  }
  Status inserted = runtime.table->Insert(*rowid, *record, BtreeInsertMode::kInsertOnly);
  ++column_write_counter_;
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  if (program_->mutation_result().publishes_changes) {
    if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(VmError(ErrorCode::kTooLarge, "VM change count is exhausted"));
    }
    ++change_count_;
  }
  if (program_->mutation_result().publishes_last_insert_rowid) {
    last_insert_rowid_event_ = rowid;
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const DeleteTableInstruction& operation) {
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (!runtime.table.has_value()) {
    return std::unexpected(VmError(ErrorCode::kInternal, "delete used a closed write cursor"));
  }
  const std::optional<std::int64_t> rowid = LosslessRowId(Register(operation.rowid));
  if (!rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::kTypeMismatch, "datatype mismatch"));
  }
  auto deleted = runtime.table->Delete(*rowid);
  if (!deleted.has_value()) {
    return std::unexpected(std::move(deleted.error()));
  }
  if (!*deleted) {
    return std::nullopt;
  }
  ++column_write_counter_;
  if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(VmError(ErrorCode::kTooLarge, "VM change count is exhausted"));
  }
  ++change_count_;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const DeleteCurrentTableInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto* cursor = std::get_if<TableBtreeMutationCursor>(&runtime.storage);
  if (cursor == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::kInternal, "current delete used an invalid mutation cursor"));
  }
  auto has_next = cursor->DeleteAndNext();
  ++column_write_counter_;
  if (!has_next.has_value()) {
    return std::unexpected(std::move(has_next.error()));
  }
  if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(VmError(ErrorCode::kTooLarge, "VM change count is exhausted"));
  }
  ++change_count_;
  if (!*has_next) {
    program_counter_ = operation.exhausted_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const UpdateCurrentTableInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto* cursor = std::get_if<TableBtreeMutationCursor>(&runtime.storage);
  if (cursor == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::kInternal, "current update used an invalid mutation cursor"));
  }
  const std::optional<ByteView> record = Register(operation.record).blob_value();
  if (!record.has_value()) {
    return std::unexpected(VmError(ErrorCode::kTypeMismatch, "datatype mismatch"));
  }
  Status updated = cursor->ReplaceCurrent(*record);
  ++column_write_counter_;
  if (!updated.has_value()) {
    return std::unexpected(std::move(updated.error()));
  }
  if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(VmError(ErrorCode::kTooLarge, "VM change count is exhausted"));
  }
  ++change_count_;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const UpdateTableInstruction& operation) {
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (!runtime.table.has_value()) {
    return std::unexpected(VmError(ErrorCode::kInternal, "update used a closed write cursor"));
  }
  const std::optional<std::int64_t> old_rowid = LosslessRowId(Register(operation.old_rowid));
  const std::optional<std::int64_t> new_rowid = LosslessRowId(Register(operation.new_rowid));
  const std::optional<ByteView> record = Register(operation.record).blob_value();
  if (!old_rowid.has_value() || !new_rowid.has_value() || !record.has_value()) {
    return std::unexpected(VmError(ErrorCode::kTypeMismatch, "datatype mismatch"));
  }

  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  {
    auto cursor = TableBtreeCursor::Open(*database_, PageNumber(descriptor.root_page.value()));
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    auto old_exists = cursor->Seek(*old_rowid, BtreeSeekMode::kEqual);
    if (!old_exists.has_value()) {
      return std::unexpected(std::move(old_exists.error()));
    }
    if (!*old_exists) {
      return std::nullopt;
    }
    if (*new_rowid != *old_rowid) {
      auto new_exists = cursor->Seek(*new_rowid, BtreeSeekMode::kEqual);
      if (!new_exists.has_value()) {
        return std::unexpected(std::move(new_exists.error()));
      }
      if (*new_exists) {
        return std::unexpected(VmError(ErrorCode::kConstraint, "UNIQUE constraint failed"));
      }
    }
  }

  if (*new_rowid == *old_rowid) {
    Status replaced = runtime.table->Insert(*new_rowid, *record, BtreeInsertMode::kReplace);
    ++column_write_counter_;
    if (!replaced.has_value()) {
      return std::unexpected(std::move(replaced.error()));
    }
  } else {
    auto deleted = runtime.table->Delete(*old_rowid);
    if (!deleted.has_value()) {
      return std::unexpected(std::move(deleted.error()));
    }
    if (!*deleted) {
      return std::nullopt;
    }
    ++column_write_counter_;
    Status inserted = runtime.table->Insert(*new_rowid, *record, BtreeInsertMode::kInsertOnly);
    ++column_write_counter_;
    if (!inserted.has_value()) {
      return std::unexpected(std::move(inserted.error()));
    }
  }
  if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(VmError(ErrorCode::kTooLarge, "VM change count is exhausted"));
  }
  ++change_count_;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const EnsureDatabaseInitializedInstruction&) {
  if (writer_ == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::kMisuse, "database initialization requires a transaction writer"));
  }
  if (pager_->page_count() != 0U) {
    return std::nullopt;
  }
  Status initialized = writer_->InitializeDatabase();
  if (!initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  record_options_.schema_format = DatabaseSchemaFormat::kFour;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CreateTableRootInstruction& operation) {
  if (writer_ == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::kMisuse, "table root creation requires a transaction writer"));
  }
  auto table = writer_->CreateTableBtree();
  if (!table.has_value()) {
    return std::unexpected(std::move(table.error()));
  }
  const std::int64_t root_page = static_cast<std::int64_t>(table->root_page().value());
  if (operation.cursor.has_value()) {
    WriteCursor(*operation.cursor).table = std::move(*table);
  }
  return SetRegister(operation.output, root_page);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CreateIndexRootInstruction& operation) {
  if (writer_ == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::kMisuse, "index root creation requires a transaction writer"));
  }
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  const std::size_t native_key_count =
      descriptor.unique_not_null ? descriptor.key_term_count : descriptor.index_columns.size();
  auto info = RuntimeIndexInfo(descriptor.index_columns, native_key_count, true);
  if (!info.has_value()) {
    return std::unexpected(std::move(info.error()));
  }
  auto index = writer_->CreateIndexBtree(std::move(*info));
  if (!index.has_value()) {
    return std::unexpected(std::move(index.error()));
  }
  const std::int64_t root_page = static_cast<std::int64_t>(index->root_page().value());
  WriteCursor(operation.cursor).index = std::move(*index);
  return SetRegister(operation.output, root_page);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ClearStat1Instruction& operation) {
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (!runtime.table.has_value()) {
    return std::unexpected(
        VmError(ErrorCode::kInternal, "sqlite_stat1 clear used a closed table cursor"));
  }
  if (operation.scope == Stat1ClearScope::kDatabase) {
    auto cleared = runtime.table->Clear();
    if (!cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
    return std::nullopt;
  }
  if (!operation.name.has_value()) {
    return std::unexpected(VmError(ErrorCode::kInternal, "sqlite_stat1 clear name is missing"));
  }
  const std::optional<Utf8View> name = Register(*operation.name).text_value();
  if (!name.has_value()) {
    return std::unexpected(
        VmError(ErrorCode::kTypeMismatch, "sqlite_stat1 clear name is not text"));
  }
  std::vector<std::int64_t> rowids;
  {
    auto cursor = TableBtreeCursor::Open(*database_, runtime.table->root_page());
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    auto has_row = cursor->First();
    if (!has_row.has_value()) {
      return std::unexpected(std::move(has_row.error()));
    }
    while (*has_row) {
      auto payload = cursor->CopyPayload();
      if (!payload.has_value()) {
        return std::unexpected(std::move(payload.error()));
      }
      if (payload->size().value() > limits_.maximum_value_bytes) {
        return std::unexpected(VmError(ErrorCode::kTooLarge, "sqlite_stat1 row is too large"));
      }
      auto fields = DecodeRecord(payload->view(), record_options_);
      if (!fields.has_value()) {
        return std::unexpected(std::move(fields.error()));
      }
      if (fields->size() < 2U) {
        return std::unexpected(
            VmError(ErrorCode::kCorruption, "sqlite_stat1 row has too few fields"));
      }
      const std::size_t field = operation.scope == Stat1ClearScope::kTable ? 0U : 1U;
      const std::optional<Utf8View> value = (*fields)[field].text_value();
      if (value.has_value() && value->bytes() == name->bytes()) {
        if (rowids.size() >= limits_.maximum_value_bytes / sizeof(std::int64_t)) {
          return std::unexpected(
              VmError(ErrorCode::kTooLarge, "sqlite_stat1 clear rowids exceed the VM limit"));
        }
        auto rowid = cursor->rowid();
        if (!rowid.has_value()) {
          return std::unexpected(std::move(rowid.error()));
        }
        rowids.push_back(*rowid);
      }
      has_row = cursor->Next();
      if (!has_row.has_value()) {
        return std::unexpected(std::move(has_row.error()));
      }
    }
  }
  for (const std::int64_t rowid : rowids) {
    auto deleted = runtime.table->Delete(rowid);
    if (!deleted.has_value()) {
      return std::unexpected(std::move(deleted.error()));
    }
    if (!*deleted) {
      return std::unexpected(
          VmError(ErrorCode::kCorruption, "sqlite_stat1 row disappeared during clear"));
    }
    ++column_write_counter_;
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ComputeIndexStat1Instruction& operation) {
  const ReadCursorDescriptor& descriptor = program_->cursor(operation.cursor);
  if (descriptor.index_columns.size() >
      limits_.maximum_value_bytes /
          (sizeof(IndexColumnOrder) + SqlValueAccess::kOwnedStorageBytes)) {
    return std::unexpected(
        VmError(ErrorCode::kTooLarge, "ANALYZE index metadata exceeds the VM limit"));
  }
  auto info = RuntimeIndexInfo(descriptor.index_columns, descriptor.index_key_field_count);
  if (!info.has_value()) {
    return std::unexpected(std::move(info.error()));
  }
  const auto columns = info->columns();
  auto cursor = IndexBtreeCursor::Open(*database_, PageNumber(descriptor.root_page.value()), *info);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  // Native unlimited STAT1 still performs Count before stat_init and Rewind.
  auto counted = cursor->CountEntries();
  if (!counted.has_value()) {
    return std::unexpected(std::move(counted.error()));
  }
  const std::size_t key_count = operation.key_term_count;
  const std::size_t physical_columns = operation.policy == Stat1IndexPolicy::PrimaryWithoutRowid
                                           ? key_count
                                           : descriptor.index_columns.size();
  const std::size_t tested_columns =
      operation.policy == Stat1IndexPolicy::UniqueNotNull ||
              operation.policy == Stat1IndexPolicy::PrimaryWithoutRowid
          ? key_count - 1U
          : physical_columns - 1U;
  Stat1Accumulator state{physical_columns};
  auto has_row = cursor->First();
  if (!has_row.has_value()) {
    return std::unexpected(std::move(has_row.error()));
  }
  if (*has_row &&
      key_count > limits_.maximum_value_bytes /
                      (sizeof(std::uint64_t) + 2U * SqlValueAccess::kOwnedStorageBytes)) {
    return std::unexpected(
        VmError(ErrorCode::kTooLarge, "ANALYZE prefix state exceeds the VM limit"));
  }
  std::vector<Stat1PreviousField> previous(*has_row ? tested_columns : 0U);
  ByteBuffer scratch;
  while (*has_row) {
    {
      auto current = cursor->ReadRecordPrefix(std::max<std::size_t>(tested_columns, 1U), scratch,
                                              ByteCount{limits_.maximum_value_bytes});
      if (!current.has_value()) {
        return std::unexpected(std::move(current.error()));
      }
      if (current->complete_field_count() < key_count) {
        return std::unexpected(
            VmError(ErrorCode::kCorruption, "ANALYZE index row has too few fields"));
      }
      const bool unique_shortcut = operation.policy == Stat1IndexPolicy::UniqueNullable &&
                                   key_count == 1U && tested_columns == 1U && state.rows != 0U &&
                                   previous.front().value.type() != SqlValueType::kNull;
      std::size_t first_changed = 0;
      if (!unique_shortcut) {
        auto retained = RetainStat1ChangedSuffix(*current, previous, columns, state.rows == 0U);
        if (!retained.has_value()) {
          return std::unexpected(std::move(retained.error()));
        }
        first_changed = *retained;
      }
      auto pushed = state.Push(first_changed);
      if (!pushed.has_value()) {
        return std::unexpected(std::move(pushed.error()));
      }
    }
    has_row = cursor->Next();
    if (!has_row.has_value()) {
      return std::unexpected(std::move(has_row.error()));
    }
  }

  auto result = state.ResultText(key_count, operation.emit_empty, limits_.maximum_value_bytes);
  if (!result.has_value()) {
    return std::unexpected(std::move(result.error()));
  }
  return SetRegister(operation.output, std::move(*result));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ComputeTableStat1Instruction& operation) {
  const ReadCursorDescriptor& descriptor = program_->cursor(operation.cursor);
  auto cursor = TableBtreeCursor::Open(*database_, PageNumber(descriptor.root_page.value()));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto rows = cursor->CountEntries();
  if (!rows.has_value()) {
    return std::unexpected(std::move(rows.error()));
  }
  if (*rows == 0U) {
    return SetNullRegister(operation.output);
  }
  return SetRegister(operation.output, SqlValue::Text(std::to_string(*rows)));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const IncrementSchemaCookieInstruction& operation) {
  if (writer_ == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::kMisuse, "schema cookie increment requires a transaction writer"));
  }
  auto cookie = writer_->IncrementSchemaCookie();
  if (!cookie.has_value()) {
    return std::unexpected(std::move(cookie.error()));
  }
  return SetRegister(operation.output, static_cast<std::int64_t>(*cookie));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RewindInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto has_entry = std::visit(
      [this](auto& cursor) -> Result<bool> {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          return std::unexpected(VmError(ErrorCode::kInternal, "rewind used a closed cursor"));
        } else if constexpr (std::is_same_v<T, RelationId>) {
          auto relation = Relation(cursor);
          if (!relation.has_value()) {
            return std::unexpected(std::move(relation.error()));
          }
          return (*relation)->First();
        } else {
          return cursor.First();
        }
      },
      runtime.storage);
  if (!has_entry.has_value()) {
    return std::unexpected(std::move(has_entry.error()));
  }
  if (!*has_entry) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NextInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  auto ready = PrepareCursorStep(runtime);
  if (!ready.has_value()) {
    return std::unexpected(std::move(ready.error()));
  }
  if (!*ready) {
    runtime.ClearRecordCache();
    return std::nullopt;
  }
  runtime.ClearRecordCache();
  auto has_entry = std::visit(
      [this](auto& cursor) -> Result<bool> {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          return std::unexpected(VmError(ErrorCode::kInternal, "next used a closed cursor"));
        } else if constexpr (std::is_same_v<T, RelationId>) {
          auto relation = Relation(cursor);
          if (!relation.has_value()) {
            return std::unexpected(std::move(relation.error()));
          }
          return (*relation)->Advance();
        } else {
          return cursor.Next();
        }
      },
      runtime.storage);
  if (!has_entry.has_value()) {
    return std::unexpected(std::move(has_entry.error()));
  }
  if (*has_entry) {
    program_counter_ = operation.next_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const LastInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto has_entry = std::visit(
      [this](auto& cursor) -> Result<bool> {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          return std::unexpected(VmError(ErrorCode::kInternal, "last used a closed cursor"));
        } else if constexpr (std::is_same_v<T, TableBtreeMutationCursor>) {
          return std::unexpected(VmError(ErrorCode::kInternal, "last used a mutation cursor"));
        } else if constexpr (std::is_same_v<T, RelationId>) {
          auto relation = Relation(cursor);
          if (!relation.has_value()) {
            return std::unexpected(std::move(relation.error()));
          }
          return (*relation)->Last();
        } else {
          return cursor.Last();
        }
      },
      runtime.storage);
  if (!has_entry.has_value()) {
    return std::unexpected(std::move(has_entry.error()));
  }
  if (!*has_entry) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const PreviousInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  auto ready = PrepareCursorStep(runtime);
  if (!ready.has_value()) {
    return std::unexpected(std::move(ready.error()));
  }
  if (!*ready) {
    runtime.ClearRecordCache();
    return std::nullopt;
  }
  runtime.ClearRecordCache();
  auto has_entry = std::visit(
      [this](auto& cursor) -> Result<bool> {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          return std::unexpected(VmError(ErrorCode::kInternal, "previous used a closed cursor"));
        } else if constexpr (std::is_same_v<T, TableBtreeMutationCursor>) {
          return std::unexpected(VmError(ErrorCode::kInternal, "previous used a mutation cursor"));
        } else if constexpr (std::is_same_v<T, RelationId>) {
          auto relation = Relation(cursor);
          if (!relation.has_value()) {
            return std::unexpected(std::move(relation.error()));
          }
          return (*relation)->Previous();
        } else {
          return cursor.Previous();
        }
      },
      runtime.storage);
  if (!has_entry.has_value()) {
    return std::unexpected(std::move(has_entry.error()));
  }
  if (*has_entry) {
    program_counter_ = operation.previous_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ClearRowIdListInstruction&) {
  rowid_list_.clear();
  rowid_list_index_ = 0;
  rowid_list_positioned_ = false;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const AppendRowIdListInstruction& operation) {
  if (rowid_list_positioned_) {
    return std::unexpected(
        VmError(ErrorCode::kInternal, "cannot append while iterating the rowid list"));
  }
  const std::optional<std::int64_t> rowid = LosslessRowId(Register(operation.input));
  if (!rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::kTypeMismatch, "datatype mismatch"));
  }
  if (rowid_list_.size() >= limits_.maximum_value_bytes / sizeof(std::int64_t)) {
    return std::unexpected(VmError(ErrorCode::kTooLarge, "rowid list exceeds the VM value limit"));
  }
  rowid_list_.push_back(*rowid);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RewindRowIdListInstruction& operation) {
  if (rowid_list_positioned_) {
    return std::unexpected(VmError(ErrorCode::kInternal, "rowid list is already positioned"));
  }
  if (rowid_list_.empty()) {
    program_counter_ = operation.empty_target.value();
    return std::nullopt;
  }
  rowid_list_index_ = 0;
  rowid_list_positioned_ = true;
  return SetRegister(operation.output, rowid_list_.front());
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NextRowIdListInstruction& operation) {
  if (!rowid_list_positioned_ || rowid_list_index_ >= rowid_list_.size()) {
    return std::unexpected(VmError(ErrorCode::kInternal, "rowid list is not positioned"));
  }
  ++rowid_list_index_;
  if (rowid_list_index_ >= rowid_list_.size()) {
    rowid_list_positioned_ = false;
    return std::nullopt;
  }
  if (auto stored = SetRegister(operation.output, rowid_list_[rowid_list_index_]);
      !stored.has_value()) {
    return stored;
  }
  program_counter_ = operation.next_target.value();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const SeekRowIdInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto* cursor = std::get_if<TableBtreeCursor>(&runtime.storage);
  if (cursor == nullptr) {
    return std::unexpected(VmError(ErrorCode::kInternal, "rowid seek used a non-table cursor"));
  }
  const RowIdSeekTarget target = ConvertRowIdSeek(Register(operation.key), operation.mode);
  if (target.disposition == RowIdSeekDisposition::kMissing) {
    program_counter_ = operation.missing_target.value();
    return std::nullopt;
  }
  const auto position = [&]() -> Result<bool> {
    switch (target.disposition) {
      case RowIdSeekDisposition::kSeek:
        return cursor->Seek(target.rowid, target.mode);
      case RowIdSeekDisposition::kFirst:
        return cursor->First();
      case RowIdSeekDisposition::kLast:
        return cursor->Last();
      case RowIdSeekDisposition::kMissing:
        break;
    }
    return false;
  };
  auto found = position();
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    program_counter_ = operation.missing_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const SeekTableRowIdInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto* cursor = std::get_if<TableBtreeCursor>(&runtime.storage);
  if (cursor == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::kInternal, "exact table rowid seek used a non-table cursor"));
  }
  const std::optional<std::int64_t> rowid = Register(operation.key).integer_value();
  if (!rowid.has_value()) {
    return std::unexpected(
        VmError(ErrorCode::kCorruption, "index record contains a non-integer table rowid"));
  }
  auto found = cursor->Seek(*rowid, BtreeSeekMode::kEqual);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    return std::unexpected(
        VmError(ErrorCode::kCorruption, "index rowid does not resolve to a table record"));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const SeekIndexInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto* cursor = std::get_if<IndexBtreeCursor>(&runtime.storage);
  if (cursor == nullptr) {
    return std::unexpected(VmError(ErrorCode::kInternal, "index seek used a non-index cursor"));
  }
  BtreeSeekMode mode = BtreeSeekMode::kEqual;
  switch (operation.mode) {
    case IndexSeekMode::kEqual:
      break;
    case IndexSeekMode::kGreaterOrEqual:
      mode = BtreeSeekMode::kGreaterOrEqual;
      break;
    case IndexSeekMode::kGreater:
      mode = BtreeSeekMode::kGreater;
      break;
    case IndexSeekMode::kLessOrEqual:
      mode = BtreeSeekMode::kLessOrEqual;
      break;
    case IndexSeekMode::kLess:
      mode = BtreeSeekMode::kLess;
      break;
    default:
      return std::unexpected(VmError(ErrorCode::kInternal, "unknown index seek mode"));
  }
  const std::span<const SqlValue> key = std::span<const SqlValue>{registers_}.subspan(
      operation.first_key.value(), operation.key_count);
  auto found = cursor->Seek(key, mode);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    program_counter_ = operation.missing_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckIndexRangeInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  if (runtime.row_state != RuntimeCursor::RowState::Ordinary) {
    runtime.ClearRecordCache();
    program_counter_ = operation.end_target.value();
    return std::nullopt;
  }
  auto* cursor = std::get_if<IndexBtreeCursor>(&runtime.storage);
  if (cursor == nullptr || !cursor->valid()) {
    return std::unexpected(
        VmError(ErrorCode::kInternal, "index range check used an invalid index cursor"));
  }
  const std::span<const SqlValue> key = std::span<const SqlValue>{registers_}.subspan(
      operation.first_key.value(), operation.key_count);
  auto comparison = cursor->CompareCurrent(key);
  if (!comparison.has_value()) {
    return std::unexpected(std::move(comparison.error()));
  }
  bool ended = false;
  switch (operation.mode) {
    case IndexRangeEndMode::kInclusive:
      ended = *comparison == std::weak_ordering::greater;
      break;
    case IndexRangeEndMode::kExclusive:
      ended = *comparison != std::weak_ordering::less;
      break;
    case IndexRangeEndMode::kReverseInclusive:
      ended = *comparison == std::weak_ordering::less;
      break;
    case IndexRangeEndMode::kReverseExclusive:
      ended = *comparison != std::weak_ordering::greater;
      break;
    default:
      return std::unexpected(VmError(ErrorCode::kInternal, "unknown index range end mode"));
  }
  if (ended) {
    program_counter_ = operation.end_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReadFieldInstruction& operation,
                                 ColumnFunctionConsumer* consumer) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  auto restored = RestoreMovedCursor(runtime);
  if (!restored.has_value()) {
    return std::unexpected(std::move(restored.error()));
  }
  if (runtime.row_state != RuntimeCursor::RowState::Ordinary) {
    return SetNullRegister(operation.output);
  }
  const ReadCursorDescriptor& descriptor = program_->cursor(operation.cursor);
  const CursorFieldSource& source = descriptor.fields[operation.field.value()];
  if (source.kind == CursorFieldSourceKind::kRowId) {
    if (const auto* read_cursor = std::get_if<TableBtreeCursor>(&runtime.storage);
        read_cursor != nullptr && read_cursor->valid()) {
      auto rowid = read_cursor->rowid();
      if (!rowid.has_value()) {
        return std::unexpected(std::move(rowid.error()));
      }
      return SetRegister(operation.output, *rowid);
    } else if (auto* mutation_cursor = std::get_if<TableBtreeMutationCursor>(&runtime.storage);
               mutation_cursor != nullptr && mutation_cursor->valid()) {
      auto rowid = mutation_cursor->rowid();
      if (!rowid.has_value()) {
        return std::unexpected(std::move(rowid.error()));
      }
      return SetRegister(operation.output, *rowid);
    } else {
      return std::unexpected(
          VmError(ErrorCode::kInternal, "rowid field used an invalid table cursor"));
    }
  }
  auto field = ReadRecordField(runtime, source.record_field, operation.output, consumer);
  if (!field.has_value()) {
    return std::unexpected(std::move(field.error()));
  }
  if (*field) {
    return std::nullopt;
  }
  SqlValue value;
  switch (source.missing_value_kind) {
    case MissingFieldValueKind::kNull:
      break;
    case MissingFieldValueKind::kConstant:
      if (!source.missing_value.has_value()) {
        return std::unexpected(
            VmError(ErrorCode::kInternal, "missing-field constant descriptor has no constant"));
      }
      value = program_->constant(*source.missing_value).Clone();
      break;
    case MissingFieldValueKind::kUnsupported:
      return std::unexpected(
          VmError(ErrorCode::kGeneric, "unsupported default for physically missing record field"));
  }
  if (operation.missing_value_affinity.has_value()) {
    auto applied = ApplyTableRecordAffinity(std::move(value), *operation.missing_value_affinity,
                                            record_options_);
    if (!applied.has_value()) {
      return std::unexpected(std::move(applied.error()));
    }
    value = std::move(*applied);
  }
  return SetRegister(operation.output, std::move(value));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReadRowIdInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  auto restored = RestoreMovedCursor(runtime);
  if (!restored.has_value()) {
    return std::unexpected(std::move(restored.error()));
  }
  if (runtime.row_state != RuntimeCursor::RowState::Ordinary) {
    return SetNullRegister(operation.output);
  }
  if (const auto* read_cursor = std::get_if<TableBtreeCursor>(&runtime.storage);
      read_cursor != nullptr && read_cursor->valid()) {
    auto rowid = read_cursor->rowid();
    if (!rowid.has_value()) {
      return std::unexpected(std::move(rowid.error()));
    }
    return SetRegister(operation.output, *rowid);
  }
  if (auto* mutation_cursor = std::get_if<TableBtreeMutationCursor>(&runtime.storage);
      mutation_cursor != nullptr && mutation_cursor->valid()) {
    auto rowid = mutation_cursor->rowid();
    if (!rowid.has_value()) {
      return std::unexpected(std::move(rowid.error()));
    }
    return SetRegister(operation.output, *rowid);
  }
  if (std::holds_alternative<RelationId>(runtime.storage) &&
      program_->cursor(operation.cursor).storage == CursorStorageKind::kEphemeralTable) {
    auto field = ReadRecordField(runtime, 0U, operation.output);
    if (!field.has_value()) {
      return std::unexpected(std::move(field.error()));
    }
    if (!*field) {
      return std::unexpected(
          VmError(ErrorCode::kCorruption, "materialized row is missing its sequence key"));
    }
    return std::nullopt;
  }
  return std::unexpected(VmError(ErrorCode::kInternal, "rowid read used an invalid table cursor"));
}

}  // namespace modern_sqlite
