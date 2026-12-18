#include "vm_record_fast.hpp"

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
using vm_detail::VerifiedOpen;
using vm_detail::VmError;
}  // namespace

DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenReadCursorInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  const ReadCursorDescriptor& descriptor = program_->cursor(operation.cursor);
  runtime.ClearRecordCache();
  runtime.column_cache.bytes.reset();
  if (descriptor.storage == CursorStorageKind::RowIdTable) {
    BtreeDatabase* const db = DatabaseFor(descriptor.database_index);
    if (db == nullptr) {
      return std::unexpected(
          VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
    }
    const PageNumber root_page(descriptor.root_page.value());
    if (runtime.closed_reusable && std::holds_alternative<TableBtreeCursor>(runtime.storage)) {
      auto& tbl = std::get<TableBtreeCursor>(runtime.storage);
      if (!tbl.TryReopenFast(*db, root_page)) {
        auto reopened = tbl.Reopen(*db, root_page);
        if (!reopened.has_value()) {
          return std::unexpected(std::move(reopened.error()));
        }
      }
      runtime.closed_reusable = false;
    } else if (recycled_table_cursor_.has_value()) {
      if (!recycled_table_cursor_->TryReopenFast(*db, root_page)) {
        auto reopened = recycled_table_cursor_->Reopen(*db, root_page);
        if (!reopened.has_value()) {
          return std::unexpected(std::move(reopened.error()));
        }
      }
      runtime.storage = std::move(*recycled_table_cursor_);
      recycled_table_cursor_.reset();
      runtime.closed_reusable = false;
    } else {
      auto cursor = TableBtreeCursor::Open(*db, root_page);
      if (!cursor.has_value()) {
        return std::unexpected(std::move(cursor.error()));
      }
      runtime.storage = std::move(*cursor);
      runtime.closed_reusable = false;
    }
  } else if (descriptor.storage == CursorStorageKind::EphemeralIndex ||
             descriptor.storage == CursorStorageKind::EphemeralTable) {
    const RelationId relation_id = VerifiedOpen(descriptor.relation);
    static_cast<void>(Relation(relation_id));
    runtime.storage = relation_id;
    runtime.closed_reusable = false;
  } else if (descriptor.storage == CursorStorageKind::VirtualTable) {
    const auto& vinfo = VerifiedOpen(descriptor.virtual_table);
    const VirtualTableRegistry* reg =
        virtual_tables_ != nullptr ? virtual_tables_ : &CoreVirtualTableRegistry();
    const std::shared_ptr<VirtualTable> vtab =
        vinfo.eponymous ? reg->FindEponymousTable(program_->symbol(vinfo.module_name))
                        : reg->FindConnectedTable(program_->symbol(vinfo.table_name));
    if (vtab == nullptr) {
      return std::unexpected(
          VmError(ErrorCode::Generic,
                  "no such module: " + std::string{program_->symbol(vinfo.module_name)}));
    }
    auto vcursor = vtab->OpenCursor();
    if (!vcursor.has_value()) {
      return std::unexpected(std::move(vcursor.error()));
    }
    runtime.storage = std::move(*vcursor);
    runtime.closed_reusable = false;
    return std::nullopt;
  } else {
    BtreeDatabase* const db = DatabaseFor(descriptor.database_index);
    if (db == nullptr) {
      return std::unexpected(
          VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
    }
    const PageNumber root_page(descriptor.root_page.value());
    if (runtime.closed_reusable && std::holds_alternative<IndexBtreeCursor>(runtime.storage)) {
      auto& idx = std::get<IndexBtreeCursor>(runtime.storage);
      if (!idx.TryReopenFast(*db, root_page)) {
        auto reopened = idx.Reopen(*db, root_page);
        if (!reopened.has_value()) {
          return std::unexpected(std::move(reopened.error()));
        }
      }
      runtime.closed_reusable = false;
    } else if (recycled_index_cursor_.has_value()) {
      auto info = RuntimeIndexInfo(descriptor.index_columns, descriptor.index_key_field_count);
      if (!info.has_value()) {
        return std::unexpected(std::move(info.error()));
      }
      if (!recycled_index_cursor_->TryReopenFast(*db, root_page, *info)) {
        auto reopened = recycled_index_cursor_->Reopen(*db, root_page, std::move(*info));
        if (!reopened.has_value()) {
          return std::unexpected(std::move(reopened.error()));
        }
      }
      runtime.storage = std::move(*recycled_index_cursor_);
      recycled_index_cursor_.reset();
      runtime.closed_reusable = false;
    } else {
      auto info = RuntimeIndexInfo(descriptor.index_columns, descriptor.index_key_field_count);
      if (!info.has_value()) {
        return std::unexpected(std::move(info.error()));
      }
      auto cursor = IndexBtreeCursor::Open(*db, root_page, std::move(*info));
      if (!cursor.has_value()) {
        return std::unexpected(std::move(cursor.error()));
      }
      runtime.storage = std::move(*cursor);
      runtime.closed_reusable = false;
    }
  }
  if (runtime.columns.prepared_field_count() != descriptor.record_field_count) {
    auto prepared = runtime.columns.Prepare(descriptor.record_field_count);
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenMutationCursorInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  const ReadCursorDescriptor& descriptor = program_->cursor(operation.cursor);
  TransactionWriter* const target_writer = WriterFor(descriptor.database_index);
  if (target_writer == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "mutation cursor requires a transaction writer"));
  }
  assert(descriptor.storage == CursorStorageKind::RowIdTable);
  runtime.ClearRecordCache();
  runtime.column_cache.bytes.reset();
  auto table = target_writer->OpenTableBtree(PageNumber(descriptor.root_page.value()));
  if (!table.has_value()) {
    return std::unexpected(std::move(table.error()));
  }
  auto cursor = table->OpenMutationCursor();
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  runtime.storage = std::move(*cursor);
  runtime.closed_reusable = false;
  auto prepared = runtime.columns.Prepare(descriptor.record_field_count);
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseCursorInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  DeactivatePeekSingleRowCursor(runtime);
  runtime.ClearRecordCache();
  runtime.column_cache.bytes.reset();
  if (const auto* id = std::get_if<RelationId>(&runtime.storage); id != nullptr) {
    auto cleared = Relation(*id).ClearPosition();
    if (!cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
  }
  runtime.ReleaseStorageToReusePool();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NullRowInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  if (runtime.peek_single_row_active) {
    runtime.peek_single_row_rowid.reset();
    runtime.row_state = operation.enabled ? RuntimeCursor::RowState::VirtualNull
                                          : RuntimeCursor::RowState::Ordinary;
    return std::nullopt;
  }
  auto cleared = std::visit(
      [this](auto& cursor) -> Status {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, TableBtreeCursor> || std::is_same_v<T, IndexBtreeCursor>) {
          return cursor.ClearPosition();
        } else if constexpr (std::is_same_v<T, std::unique_ptr<VirtualTableCursor>>) {
          return {};
        } else if constexpr (std::is_same_v<T, RelationId>) {
          return Relation(cursor).ClearPosition();
        } else {
          assert(false && "BytecodeProgram::Build proves NULL-row cursor is open read cursor");
          std::unreachable();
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
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  TransactionWriter* const target_writer = WriterFor(descriptor.database_index);
  if (target_writer == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "write cursor requires a transaction writer"));
  }
  assert(!descriptor.pending_root);
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (descriptor.storage == WriteCursorStorageKind::RowIdTable) {
    if (!target_writer->TryOpenTableBtreeFast(PageNumber(descriptor.root_page.value()),
                                              runtime.table)) {
      auto table = target_writer->OpenTableBtree(PageNumber(descriptor.root_page.value()));
      if (!table.has_value()) {
        return std::unexpected(std::move(table.error()));
      }
      runtime.table = std::move(*table);
    }
  } else {
    if (!runtime.cached_index_info.has_value()) {
      const std::size_t native_key_count =
          descriptor.unique_not_null ? descriptor.key_term_count : descriptor.index_columns.size();
      auto info = RuntimeIndexInfo(descriptor.index_columns, native_key_count);
      if (!info.has_value()) {
        return std::unexpected(std::move(info.error()));
      }
      runtime.cached_index_info.emplace(std::move(*info));
    }
    if (!target_writer->TryOpenIndexBtreeFast(PageNumber(descriptor.root_page.value()),
                                              *runtime.cached_index_info, runtime.index)) {
      auto index = target_writer->OpenIndexBtree(PageNumber(descriptor.root_page.value()),
                                                 *runtime.cached_index_info);
      if (!index.has_value()) {
        return std::unexpected(std::move(index.error()));
      }
      runtime.index = std::move(*index);
    }
  }
  if (descriptor.database_index == 0U && active_write_session_ != nullptr &&
      active_write_session_->TryOpenFastWriteRoot(
          PageNumber(descriptor.root_page.value()),
          descriptor.storage == WriteCursorStorageKind::RowIdTable, runtime.fast_root)) {
    runtime.fast_open = true;
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseWriteCursorInstruction& operation) {
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  runtime.fast_open = false;
  runtime.index_refill.reset();
  runtime.table.reset();
  runtime.index.reset();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ResolveInsertRowIdInstruction& operation) {
  const SqlValue& input = Register(operation.input);
  if (input.type() == SqlValueType::Integer && !operation.autoinc_max.has_value()) {
    SqlValueAccess::SetInteger(registers_[operation.output.value()],
                               SqlValueAccess::Integer(input));
    return std::nullopt;
  }
  if (input.type() != SqlValueType::Null) {
    const std::optional<std::int64_t> rowid = LosslessRowId(input);
    if (!rowid.has_value()) {
      return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
    }
    if (operation.autoinc_max.has_value()) {
      const std::int64_t current =
          CastValue(Register(*operation.autoinc_max).Clone(), CastTarget::Integer)
              .integer_value()
              .value_or(0);
      if (*rowid > current) {
        if (auto updated = SetRegister(*operation.autoinc_max, *rowid); !updated.has_value()) {
          return updated;
        }
      }
    }
    return SetRegister(operation.output, *rowid);
  }

  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  PageNumber root_page{descriptor.root_page.value()};
  if (descriptor.pending_root) {
    root_page = VerifiedOpen(WriteCursor(operation.cursor).table).root_page();
  }
  if (!descriptor.pending_root && !operation.autoinc_max.has_value()) {
    RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
    if (runtime.table.has_value() || runtime.fast_open) {
      auto table_res = RequireTableWriter(operation.cursor);
      if (!table_res.has_value()) {
        return std::unexpected(std::move(table_res.error()));
      }
      auto max_rowid = (*table_res)->MaxRowId();
      if (!max_rowid.has_value()) {
        return std::unexpected(std::move(max_rowid.error()));
      }
      if (!max_rowid->has_value()) {
        return SetRegister(operation.output, std::int64_t{1});
      }
      if (**max_rowid < std::numeric_limits<std::int64_t>::max()) {
        return SetRegister(operation.output, **max_rowid + 1);
      }
    }
  }
  const WriteCursorDescriptor& target_desc = program_->write_cursor(operation.cursor);
  BtreeDatabase* const target_db = DatabaseFor(target_desc.database_index);
  if (target_db == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
  }
  auto cursor = TableBtreeCursor::Open(*target_db, root_page);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto has_last = cursor->Last();
  if (!has_last.has_value()) {
    return std::unexpected(std::move(has_last.error()));
  }
  if (operation.autoinc_max.has_value()) {
    std::int64_t next = 1;
    if (*has_last) {
      auto maximum = cursor->rowid();
      if (!maximum.has_value()) {
        return std::unexpected(std::move(maximum.error()));
      }
      if (*maximum >= std::numeric_limits<std::int64_t>::max()) {
        return std::unexpected(VmError(ErrorCode::Full, "database or disk is full"));
      }
      next = *maximum + 1;
    }
    const std::int64_t seq_max =
        CastValue(Register(*operation.autoinc_max).Clone(), CastTarget::Integer)
            .integer_value()
            .value_or(0);
    if (seq_max >= std::numeric_limits<std::int64_t>::max()) {
      return std::unexpected(VmError(ErrorCode::Full, "database or disk is full"));
    }
    if (next < seq_max + 1) {
      next = seq_max + 1;
    }
    if (auto updated = SetRegister(*operation.autoinc_max, next); !updated.has_value()) {
      return updated;
    }
    return SetRegister(operation.output, next);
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
    TransactionWriter* const target_writer = WriterFor(target_desc.database_index);
    if (target_writer == nullptr) {
      return std::unexpected(VmError(ErrorCode::Misuse, "random rowid requires a writer"));
    }
    Status generated = target_writer->RandomBytes(MutableByteView{random});
    if (!generated.has_value()) {
      return std::unexpected(std::move(generated.error()));
    }
    const auto bits = std::bit_cast<std::uint64_t>(random);
    const auto candidate = static_cast<std::int64_t>((bits & kRandomRowIdMask) + 1U);
    auto found = cursor->Seek(candidate, BtreeSeekMode::Equal);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!*found) {
      return SetRegister(operation.output, candidate);
    }
  }
  return std::unexpected(VmError(ErrorCode::Full, "database or disk is full"));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckRowIdExistsInstruction& operation) {
  const std::optional<std::int64_t> rowid = LosslessRowId(Register(operation.rowid));
  if (!rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
  }
  if (operation.ignored_rowid.has_value()) {
    const std::optional<std::int64_t> ignored = LosslessRowId(Register(*operation.ignored_rowid));
    if (!ignored.has_value()) {
      return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
    }
    if (*rowid == *ignored) {
      program_counter_ = operation.not_found_target.value();
      return std::nullopt;
    }
  }
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (runtime.table.has_value() || runtime.fast_open) {
    auto table_res = RequireTableWriter(operation.cursor);
    if (!table_res.has_value()) {
      return std::unexpected(std::move(table_res.error()));
    }
    auto found = (*table_res)->ContainsRowId(*rowid);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!*found) {
      program_counter_ = operation.not_found_target.value();
    }
    return std::nullopt;
  }
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  BtreeDatabase* const db = DatabaseFor(descriptor.database_index);
  if (db == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
  }
  auto cursor = TableBtreeCursor::Open(*db, PageNumber(descriptor.root_page.value()));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto found = cursor->Seek(*rowid, BtreeSeekMode::Equal);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    program_counter_ = operation.not_found_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t,
                                 const FindUniqueIndexConflictInstruction& operation) {
  auto index_res = RequireIndexWriter(operation.cursor);
  if (!index_res.has_value()) {
    return std::unexpected(std::move(index_res.error()));
  }
  IndexBtreeWriter& index = **index_res;
  const std::uint32_t key_count = program_->write_cursor(operation.cursor).key_term_count;
  const std::span<const SqlValue> key =
      std::span<const SqlValue>{registers_}.subspan(operation.first_key.value(), key_count);
  if (std::ranges::any_of(
          key, [](const SqlValue& value) { return value.type() == SqlValueType::Null; })) {
    program_counter_ = operation.no_conflict_target.value();
    return std::nullopt;
  }
  auto matched = index.FindPrefixRowId(key);
  if (!matched.has_value()) {
    return std::unexpected(std::move(matched.error()));
  }
  if (!matched->has_value()) {
    program_counter_ = operation.no_conflict_target.value();
    return std::nullopt;
  }
  if (operation.ignored_rowid.has_value()) {
    const std::optional<std::int64_t> ignored = Register(*operation.ignored_rowid).integer_value();
    if (!ignored.has_value()) {
      return std::unexpected(
          VmError(ErrorCode::Internal, "unique conflict check ignored rowid is not an integer"));
    }
    if (**matched == *ignored) {
      program_counter_ = operation.no_conflict_target.value();
      return std::nullopt;
    }
  }
  return SetRegister(operation.conflict_rowid_output, **matched);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const DeleteConflictingRowInstruction& operation) {
  const std::optional<std::int64_t> target_rowid = LosslessRowId(Register(operation.rowid));
  if (!target_rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
  }
  const ConflictDeleteDescriptor& desc = program_->conflict_delete(operation.descriptor);
  auto table_res = RequireTableWriter(desc.table_cursor);
  if (!table_res.has_value()) {
    return std::unexpected(std::move(table_res.error()));
  }
  TableBtreeWriter& table = **table_res;
  const WriteCursorDescriptor& table_desc = program_->write_cursor(desc.table_cursor);
  std::vector<SqlValue> decoded_fields;
  bool row_exists = false;
  {
    BtreeDatabase* const db = DatabaseFor(table_desc.database_index);
    if (db == nullptr) {
      return std::unexpected(
          VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
    }
    auto cursor = TableBtreeCursor::Open(*db, PageNumber(table_desc.root_page.value()));
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    auto found = cursor->Seek(*target_rowid, BtreeSeekMode::Equal);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    row_exists = *found;
    if (row_exists && !desc.indexes.empty()) {
      auto payload = cursor->CopyPayload();
      if (!payload.has_value()) {
        return std::unexpected(std::move(payload.error()));
      }
      if (payload->size().value() > limits_.maximum_value_bytes) {
        return std::unexpected(
            VmError(ErrorCode::TooLarge, "conflicting row payload exceeds VM value limit"));
      }
      auto decoded = DecodeRecord(payload->view(), record_options_);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      decoded_fields = std::move(*decoded);
    }
  }
  if (!row_exists) {
    return std::nullopt;
  }
  for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
    if (entry.has_virtual_column) {
      return std::unexpected(VmError(
          ErrorCode::Generic,
          "REPLACE on a table with a virtual-column index is not supported on this schema"));
    }
  }
  for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
    auto index_res = RequireIndexWriter(entry.index_cursor);
    if (!index_res.has_value()) {
      return std::unexpected(std::move(index_res.error()));
    }
    IndexBtreeWriter& index_writer = **index_res;
    std::vector<SqlValue> key;
    key.reserve(entry.term_columns.size());
    for (const std::optional<std::uint32_t>& col : entry.term_columns) {
      if (!col.has_value()) {
        key.push_back(SqlValue::Integer(*target_rowid));
        continue;
      }
      SqlValue field_value;
      const std::optional<std::uint32_t> sidx =
          table_desc.columns[*col].storage_index.has_value()
              ? table_desc.columns[*col].storage_index
              : (!table_desc.columns[*col].is_virtual ? col : std::nullopt);
      if (sidx.has_value() && *sidx < decoded_fields.size()) {
        field_value = decoded_fields[*sidx].Clone();
        if (table_desc.columns[*col].affinity == TypeAffinity::Real) {
          field_value = vm_detail::ApplyRealStorageAffinity(std::move(field_value));
        }
      } else if (const std::optional<ConstantId> missing_const =
                     desc.missing_column_constants[*col];
                 missing_const.has_value()) {
        field_value = program_->constant(*missing_const).Clone();
      }
      key.push_back(std::move(field_value));
    }
    auto deleted = index_writer.Delete(key);
    if (!deleted.has_value()) {
      return std::unexpected(std::move(deleted.error()));
    }
    if (!*deleted && !entry.partial) {
      return std::unexpected(
          VmError(ErrorCode::Corruption, "conflicting index key does not exist"));
    }
  }
  auto deleted = table.Delete(*target_rowid);
  if (!deleted.has_value()) {
    return std::unexpected(std::move(deleted.error()));
  }
  ++column_write_counter_;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const LoadAutoIncrementInstruction& operation) {
  const WriteCursorDescriptor& seq_desc = program_->write_cursor(operation.sequence_cursor);
  const auto table_name = program_->constant(operation.table_name).text_value();
  if (!table_name.has_value()) {
    return std::unexpected(VmError(ErrorCode::Internal, "autoincrement table name is not text"));
  }
  BtreeDatabase* const seq_db = DatabaseFor(seq_desc.database_index);
  if (seq_db == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
  }
  auto cursor = TableBtreeCursor::Open(*seq_db, PageNumber(seq_desc.root_page.value()));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto has_row = cursor->First();
  if (!has_row.has_value()) {
    return std::unexpected(std::move(has_row.error()));
  }
  const RegisterId max_reg{operation.first_output.value()};
  const RegisterId rowid_reg{operation.first_output.value() + 1U};
  const RegisterId orig_reg{operation.first_output.value() + 2U};
  while (*has_row) {
    auto payload = cursor->CopyPayload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    if (payload->size().value() > limits_.maximum_value_bytes) {
      return std::unexpected(
          VmError(ErrorCode::TooLarge, "sqlite_sequence row exceeds VM value limit"));
    }
    auto fields = DecodeRecord(payload->view(), record_options_);
    if (!fields.has_value()) {
      return std::unexpected(std::move(fields.error()));
    }
    if (fields->size() >= 2U) {
      if (const auto name = (*fields)[0].text_value();
          name.has_value() && name->bytes() == table_name->bytes()) {
        auto seq_rowid = cursor->rowid();
        if (!seq_rowid.has_value()) {
          return std::unexpected(std::move(seq_rowid.error()));
        }
        const std::int64_t seq_val =
            CastValue((*fields)[1].Clone(), CastTarget::Integer).integer_value().value_or(0);
        if (auto s = SetRegister(max_reg, seq_val); !s.has_value()) {
          return s;
        }
        if (auto s = SetRegister(rowid_reg, *seq_rowid); !s.has_value()) {
          return s;
        }
        return SetRegister(orig_reg, seq_val);
      }
    }
    has_row = cursor->Next();
    if (!has_row.has_value()) {
      return std::unexpected(std::move(has_row.error()));
    }
  }
  if (auto s = SetRegister(max_reg, std::int64_t{0}); !s.has_value()) {
    return s;
  }
  if (auto s = SetNullRegister(rowid_reg); !s.has_value()) {
    return s;
  }
  return SetNullRegister(orig_reg);
}
DispatchResult Vm::Impl::Execute(std::uint32_t,
                                 const UpdateAutoIncrementMaxInstruction& operation) {
  const std::int64_t current =
      CastValue(Register(operation.max_register).Clone(), CastTarget::Integer)
          .integer_value()
          .value_or(0);
  const std::optional<std::int64_t> candidate = LosslessRowId(Register(operation.candidate_rowid));
  if (candidate.has_value() && *candidate > current) {
    return SetRegister(operation.max_register, *candidate);
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const StoreAutoIncrementInstruction& operation) {
  const RegisterId max_reg{operation.first_state.value()};
  const RegisterId rowid_reg{operation.first_state.value() + 1U};
  const RegisterId orig_reg{operation.first_state.value() + 2U};
  const std::int64_t max_val = Register(max_reg).integer_value().value_or(0);
  const SqlValue& orig_val = Register(orig_reg);
  if (orig_val.type() == SqlValueType::Integer && max_val <= orig_val.integer_value().value_or(0)) {
    return std::nullopt;
  }
  auto seq_table_res = RequireTableWriter(operation.sequence_cursor);
  if (!seq_table_res.has_value()) {
    return std::unexpected(std::move(seq_table_res.error()));
  }
  TableBtreeWriter& seq_table = **seq_table_res;
  const WriteCursorDescriptor& seq_desc = program_->write_cursor(operation.sequence_cursor);
  std::int64_t target_rowid = 1;
  if (const auto existing = Register(rowid_reg).integer_value(); existing.has_value()) {
    target_rowid = *existing;
  } else {
    BtreeDatabase* const seq_db = DatabaseFor(seq_desc.database_index);
    if (seq_db == nullptr) {
      return std::unexpected(
          VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
    }
    auto cursor = TableBtreeCursor::Open(*seq_db, PageNumber(seq_desc.root_page.value()));
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    auto has_last = cursor->Last();
    if (!has_last.has_value()) {
      return std::unexpected(std::move(has_last.error()));
    }
    if (*has_last) {
      auto last_id = cursor->rowid();
      if (!last_id.has_value()) {
        return std::unexpected(std::move(last_id.error()));
      }
      if (*last_id >= std::numeric_limits<std::int64_t>::max()) {
        return std::unexpected(VmError(ErrorCode::Full, "database or disk is full"));
      }
      target_rowid = *last_id + 1;
    }
  }
  std::array<SqlValue, 2> fields{
      program_->constant(operation.table_name).Clone(),
      SqlValue::Integer(max_val),
  };
  auto encoded = EncodeRecord(fields, record_options_);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  Status written = seq_table.Insert(target_rowid, encoded->view(), BtreeInsertMode::Replace);
  ++column_write_counter_;
  if (!written.has_value()) {
    return std::unexpected(std::move(written.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const BuildTableRecordInstruction& operation) {
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  const bool apply_affinity =
      operation.affinity_mode == TableRecordAffinityMode::ApplyColumnAffinity;
  constexpr std::size_t kSmallBuildBuffer = 1024U;
  constexpr std::size_t kMaxFastColumns = 16U;
  const std::size_t col_count = descriptor.columns.size();
  if (col_count > 0U && col_count <= kMaxFastColumns) {
    if (record_build_buffer_.size().value() < kSmallBuildBuffer) {
      try {
        record_build_buffer_ = ByteBuffer{ByteCount{kSmallBuildBuffer}};
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      }
    }
    const bool allow_const_ints = record_options_.schema_format >= RecordSchemaFormat::Four;
    const auto status = vm_detail::TryBuildSmallTableRecord(
        descriptor, registers_.data() + operation.first_value.value(), operation.affinity_mode,
        allow_const_ints, limits_.maximum_value_bytes, record_build_buffer_,
        registers_[operation.output.value()]);
    if (status == vm_detail::FastBuildRecordStatus::Built) {
      return std::nullopt;
    }
    if (status == vm_detail::FastBuildRecordStatus::NotNullViolation) {
      return std::unexpected(VmError(ErrorCode::Constraint, "NOT NULL constraint failed"));
    }
    if (status == vm_detail::FastBuildRecordStatus::TooLarge) {
      return std::unexpected(VmError(ErrorCode::TooLarge, "encoded record exceeds value limit"));
    }
  }
  record_build_scratch_.clear();
  if (record_build_scratch_.capacity() < col_count) {
    record_build_scratch_.reserve(col_count);
  }
  for (std::size_t index = 0; index < col_count; ++index) {
    const WriteColumnDescriptor& column = descriptor.columns[index];
    if (column.is_virtual) {
      continue;
    }
    record_build_scratch_.emplace_back();
    SqlValue& dst = record_build_scratch_.back();
    if (!column.rowid_alias) {
      const SqlValue& src =
          Register(RegisterId(operation.first_value.value() + static_cast<std::uint32_t>(index)));
      const SqlValueType src_type = src.type();
      const bool noop_affinity =
          !apply_affinity || src_type == SqlValueType::Null || src_type == SqlValueType::Blob ||
          column.affinity == TypeAffinity::None || column.affinity == TypeAffinity::Blob ||
          (src_type == SqlValueType::Integer && (column.affinity == TypeAffinity::Integer ||
                                                 column.affinity == TypeAffinity::Numeric)) ||
          (src_type == SqlValueType::Text && column.affinity == TypeAffinity::Text);
      if (noop_affinity) {
        SqlValueAccess::BorrowStable(dst, src);
      } else {
        auto applied = ApplyTableRecordAffinity(src.Clone(), column.affinity, record_options_);
        if (!applied.has_value()) {
          record_build_scratch_.clear();
          return std::unexpected(std::move(applied.error()));
        }
        dst = std::move(*applied);
      }
      if (column.not_null && dst.type() == SqlValueType::Null) {
        record_build_scratch_.clear();
        return std::unexpected(VmError(ErrorCode::Constraint, "NOT NULL constraint failed"));
      }
    }
  }
  auto layout = record_codec_detail::MeasureRecordLayout(record_build_scratch_, record_options_);
  if (!layout.has_value()) {
    record_build_scratch_.clear();
    return std::unexpected(std::move(layout.error()));
  }
  if (layout->encoded_size > limits_.maximum_value_bytes) {
    record_build_scratch_.clear();
    return std::unexpected(VmError(ErrorCode::TooLarge, "encoded record exceeds value limit"));
  }
  if (layout->encoded_size <= kSmallBuildBuffer) {
    if (record_build_buffer_.size().value() < kSmallBuildBuffer) {
      try {
        record_build_buffer_ = ByteBuffer{ByteCount{kSmallBuildBuffer}};
      } catch (const std::bad_alloc&) {
        record_build_scratch_.clear();
        return std::unexpected(Error::OutOfMemory());
      }
    }
    record_codec_detail::EncodeMeasuredRecordInto(
        record_build_scratch_, *layout,
        record_build_buffer_.mutable_view().first(layout->encoded_size), record_options_);
    record_build_scratch_.clear();
    SqlValueAccess::BorrowStableBlob(registers_[operation.output.value()],
                                     record_build_buffer_.view().first(layout->encoded_size));
    return std::nullopt;
  }
  SqlValue& output = registers_[operation.output.value()];
  auto destination = SqlValueAccess::PrepareBytes(output, ByteCount{layout->encoded_size});
  if (!destination.has_value()) {
    record_build_scratch_.clear();
    return std::unexpected(std::move(destination.error()));
  }
  record_codec_detail::EncodeMeasuredRecordInto(record_build_scratch_, *layout, *destination,
                                                record_options_);
  record_build_scratch_.clear();
  SqlValueAccess::CommitBytes(output, ByteCount{layout->encoded_size}, SqlValueType::Blob);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckInsertRowIdInstruction& operation) {
  const std::optional<std::int64_t> rowid = Register(operation.rowid).integer_value();
  if (!rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::Internal, "INSERT rowid is not an integer"));
  }
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (runtime.table.has_value() || runtime.fast_open) {
    auto table_res = RequireTableWriter(operation.cursor);
    if (!table_res.has_value()) {
      return std::unexpected(std::move(table_res.error()));
    }
    auto found = (*table_res)->ContainsRowId(*rowid);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (*found) {
      return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
    }
    return std::nullopt;
  }
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  BtreeDatabase* const db = DatabaseFor(descriptor.database_index);
  if (db == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
  }
  auto cursor = TableBtreeCursor::Open(*db, PageNumber(descriptor.root_page.value()));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto found = cursor->Seek(*rowid, BtreeSeekMode::Equal);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (*found) {
    return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckUpdateRowIdInstruction& operation) {
  const std::optional<std::int64_t> old_rowid = LosslessRowId(Register(operation.old_rowid));
  const std::optional<std::int64_t> new_rowid = LosslessRowId(Register(operation.new_rowid));
  if (!old_rowid.has_value() || !new_rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
  }
  if (*old_rowid == *new_rowid) {
    return std::nullopt;
  }
  RuntimeWriteCursor& runtime = WriteCursor(operation.cursor);
  if (runtime.table.has_value() || runtime.fast_open) {
    auto table_res = RequireTableWriter(operation.cursor);
    if (!table_res.has_value()) {
      return std::unexpected(std::move(table_res.error()));
    }
    auto found = (*table_res)->ContainsRowId(*new_rowid);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (*found) {
      return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
    }
    return std::nullopt;
  }
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  BtreeDatabase* const db = DatabaseFor(descriptor.database_index);
  if (db == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
  }
  auto cursor = TableBtreeCursor::Open(*db, PageNumber(descriptor.root_page.value()));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto found = cursor->Seek(*new_rowid, BtreeSeekMode::Equal);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (*found) {
    return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckUniqueIndexInstruction& operation) {
  auto index_res = RequireIndexWriter(operation.cursor);
  if (!index_res.has_value()) {
    return std::unexpected(std::move(index_res.error()));
  }
  IndexBtreeWriter& index = **index_res;
  const std::span<const SqlValue> key = std::span<const SqlValue>{registers_}.subspan(
      operation.first_key.value(), operation.key_count);
  if (std::ranges::any_of(
          key, [](const SqlValue& value) { return value.type() == SqlValueType::Null; })) {
    return std::nullopt;
  }
  auto matched = index.FindPrefixRowId(key);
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
          VmError(ErrorCode::Internal, "unique check ignored rowid is not an integer"));
    }
    if (**matched == *ignored) {
      return std::nullopt;
    }
  }
  return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertIndexInstruction& operation) {
  auto index_res = RequireIndexWriter(operation.cursor);
  if (!index_res.has_value()) {
    return std::unexpected(std::move(index_res.error()));
  }
  IndexBtreeWriter& index = **index_res;
  const std::span<const SqlValue> values = std::span<const SqlValue>{registers_}.subspan(
      operation.first_value.value(), operation.value_count);
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  if (descriptor.unique) {
    const std::span<const SqlValue> key = values.first(descriptor.key_term_count);
    if (!std::ranges::any_of(
            key, [](const SqlValue& value) { return value.type() == SqlValueType::Null; })) {
      auto matched = index.FindPrefixRowId(key);
      if (!matched.has_value()) {
        return std::unexpected(std::move(matched.error()));
      }
      if (matched->has_value()) {
        return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
      }
    }
  }
  Status inserted = index.InsertSlow(values);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertSorterIndexInstruction& operation) {
  std::optional<RecordSorter>& sorter = sorters_[operation.sorter.value()];
  const OrderingRecordDescriptor& ordering = program_->sorter(operation.sorter);
  if (!sorter.has_value() || !ordering.index_refill_cursor.has_value()) {
    return std::unexpected(VmError(ErrorCode::Misuse, "index refill sorter is not open"));
  }
  RuntimeWriteCursor& runtime = WriteCursor(*ordering.index_refill_cursor);
  if (!runtime.index_refill.has_value()) {
    return std::unexpected(VmError(ErrorCode::Misuse, "index append cursor is not open"));
  }
  RuntimeIndexRefill& refill = *runtime.index_refill;
  const WriteCursorDescriptor& descriptor = program_->write_cursor(*ordering.index_refill_cursor);

  // Zero-Parse fast path for 1-key integer index refills when the sorter holds an in-memory record.
  if (!descriptor.without_rowid_index && descriptor.key_term_count == 1U &&
      descriptor.index_columns.size() == 2U &&
      (refill.has_previous_int_key || refill.previous_size == 0U)) {
    ByteView raw{};
    std::int64_t key_val = 0;
    std::int64_t rowid_val = 0;
    const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::Four;
    if (sorter->TryBorrowCurrentBytes(raw) &&
        TryDecodeTwoInt64Record(raw, key_val, rowid_val, allow_format4)) {
      if (raw.size() > limits_.maximum_value_bytes) {
        return std::unexpected(
            VmError(ErrorCode::TooLarge, "index refill record exceeds the VM value limit"));
      }
      if (refill.has_previous_int_key) {
        const bool desc = ordering.key_columns[0].order == BytecodeSortOrder::Descending;
        const bool key_less =
            desc ? (key_val > refill.previous_int_key) : (key_val < refill.previous_int_key);
        if (key_less) {
          return std::unexpected(
              VmError(ErrorCode::Misuse, "index refill logical keys are not increasing"));
        }
        if (key_val == refill.previous_int_key) {
          if (descriptor.unique) {
            return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
          }
          if (rowid_val <= refill.previous_rowid) {
            return std::unexpected(
                VmError(ErrorCode::Misuse, "index refill physical keys are not increasing"));
          }
        }
      }
      refill.previous_int_key = key_val;
      refill.previous_rowid = rowid_val;
      refill.has_previous_int_key = true;
      auto appended = refill.cursor.AppendSortedEncoded(raw, 2U);
      if (!appended.has_value()) {
        return std::unexpected(std::move(appended.error()));
      }
      return std::nullopt;
    }
  }

  auto current = sorter->current_record();
  if (!current.has_value()) {
    return std::unexpected(std::move(current.error()));
  }

  if (descriptor.without_rowid_index) {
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
      if (*compared == std::weak_ordering::less) {
        return std::unexpected(
            VmError(ErrorCode::Misuse, "index refill physical keys are not increasing"));
      }
      if (descriptor.unique) {
        bool all_equal = true;
        bool contains_null = false;
        RecordCursor prev_fields = previous->cursor();
        RecordCursor cur_fields = current->cursor();
        for (std::uint32_t term = 0U; term < descriptor.key_term_count; ++term) {
          const std::optional<RecordFieldView> prev_f = prev_fields.Next();
          const std::optional<RecordFieldView> cur_f = cur_fields.Next();
          if (!prev_f.has_value() || !cur_f.has_value()) {
            return std::unexpected(
                VmError(ErrorCode::Corruption, "index refill key field is missing"));
          }
          if (cur_f->type() == SqlValueType::Null || prev_f->type() == SqlValueType::Null) {
            contains_null = true;
            all_equal = false;
            break;
          }
          const Collation& coll = CollationFor(descriptor.index_columns[term].collation);
          if (CompareRecordFields(*prev_f, *cur_f, coll) != std::weak_ordering::equivalent) {
            all_equal = false;
            break;
          }
        }
        if (all_equal && !contains_null) {
          return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
        }
      }
      if (*compared == std::weak_ordering::equivalent) {
        return std::unexpected(
            VmError(ErrorCode::Misuse, "index refill physical keys are not increasing"));
      }
    }
    const ByteView encoded = current->encoded();
    if (encoded.size() > limits_.maximum_value_bytes) {
      return std::unexpected(
          VmError(ErrorCode::TooLarge, "index refill record exceeds the VM value limit"));
    }
    auto retained = SqlValueAccess::RetainBytes(refill.previous_record, encoded);
    if (!retained.has_value()) {
      return std::unexpected(std::move(retained.error()));
    }
    refill.previous_size = encoded.size();
    auto appended = refill.cursor.AppendSorted(*current);
    if (!appended.has_value()) {
      return std::unexpected(std::move(appended.error()));
    }
    return std::nullopt;
  }

  // Fast path for single-integer-key index refills (e.g. CREATE INDEX ON t(int_col)).
  if (descriptor.key_term_count == 1U) {
    RecordCursor rc = current->cursor();
    const auto f0 = rc.Next();
    const auto f1 = rc.Next();
    if (f0.has_value() && f1.has_value() && f0->type() == SqlValueType::Integer &&
        f1->type() == SqlValueType::Integer) {
      const std::int64_t key_val = f0->integer_value().value_or(0);
      const std::int64_t rowid_val = f1->integer_value().value_or(0);
      const ByteView encoded = current->encoded();
      if (encoded.size() > limits_.maximum_value_bytes) {
        return std::unexpected(
            VmError(ErrorCode::TooLarge, "index refill record exceeds the VM value limit"));
      }
      if (refill.has_previous_int_key) {
        const bool desc = ordering.key_columns[0].order == BytecodeSortOrder::Descending;
        const bool key_less =
            desc ? (key_val > refill.previous_int_key) : (key_val < refill.previous_int_key);
        if (key_less) {
          return std::unexpected(
              VmError(ErrorCode::Misuse, "index refill logical keys are not increasing"));
        }
        if (key_val == refill.previous_int_key) {
          if (descriptor.unique) {
            return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
          }
          if (rowid_val <= refill.previous_rowid) {
            return std::unexpected(
                VmError(ErrorCode::Misuse, "index refill physical keys are not increasing"));
          }
        }
        refill.previous_int_key = key_val;
        refill.previous_rowid = rowid_val;
        auto appended = refill.cursor.AppendSorted(*current);
        if (!appended.has_value()) {
          return std::unexpected(std::move(appended.error()));
        }
        return std::nullopt;
      }
      if (refill.previous_size == 0U) {
        refill.previous_int_key = key_val;
        refill.previous_rowid = rowid_val;
        refill.has_previous_int_key = true;
        auto appended = refill.cursor.AppendSorted(*current);
        if (!appended.has_value()) {
          return std::unexpected(std::move(appended.error()));
        }
        return std::nullopt;
      }
    }
    if (refill.has_previous_int_key) {
      // Transition from cached integer key to general path by encoding the prior integer key.
      const std::array<SqlValue, 2> prev_vals{SqlValue::Integer(refill.previous_int_key),
                                              SqlValue::Integer(refill.previous_rowid)};
      auto prev_encoded = EncodeRecord(prev_vals, record_options_);
      if (!prev_encoded.has_value()) {
        return std::unexpected(std::move(prev_encoded.error()));
      }
      auto retained = SqlValueAccess::RetainBytes(refill.previous_record, prev_encoded->view());
      if (!retained.has_value()) {
        return std::unexpected(std::move(retained.error()));
      }
      refill.previous_size = prev_encoded->size().value();
      refill.has_previous_int_key = false;
    }
  }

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
                VmError(ErrorCode::Corruption, "index refill key field is missing"));
          }
          contains_null = contains_null || field->type() == SqlValueType::Null;
        }
        if (!contains_null) {
          return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
        }
      }
      auto previous_rowid = previous->field(descriptor.key_term_count);
      if (!previous_rowid.has_value()) {
        return std::unexpected(std::move(previous_rowid.error()));
      }
      const std::optional<std::int64_t> previous_integer = previous_rowid->integer_value();
      if (!rowid.has_value() || !previous_integer.has_value() || *rowid <= *previous_integer) {
        return std::unexpected(
            VmError(ErrorCode::Misuse, "index refill physical keys are not increasing"));
      }
    } else if (*compared == std::weak_ordering::less) {
      return std::unexpected(
          VmError(ErrorCode::Misuse, "index refill logical keys are not increasing"));
    }
  }
  if (!rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::Misuse, "index refill rowid is not an integer"));
  }
  const ByteView encoded = current->encoded();
  if (encoded.size() > limits_.maximum_value_bytes) {
    return std::unexpected(
        VmError(ErrorCode::TooLarge, "index refill record exceeds the VM value limit"));
  }
  auto retained = SqlValueAccess::RetainBytes(refill.previous_record, encoded);
  if (!retained.has_value()) {
    return std::unexpected(std::move(retained.error()));
  }
  refill.previous_size = encoded.size();
  auto appended = refill.cursor.AppendSorted(*current);
  if (!appended.has_value()) {
    return std::unexpected(std::move(appended.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const DeleteIndexInstruction& operation) {
  auto index_res = RequireIndexWriter(operation.cursor);
  if (!index_res.has_value()) {
    return std::unexpected(std::move(index_res.error()));
  }
  IndexBtreeWriter& index = **index_res;
  const std::span<const SqlValue> values = std::span<const SqlValue>{registers_}.subspan(
      operation.first_value.value(), operation.value_count);
  auto deleted = index.DeleteSlow(values);
  if (!deleted.has_value()) {
    return std::unexpected(std::move(deleted.error()));
  }
  if (!*deleted) {
    return std::unexpected(VmError(ErrorCode::Corruption, "old index key does not exist"));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertTableInstruction& operation) {
  auto table_res = RequireTableWriter(operation.cursor);
  if (!table_res.has_value()) {
    return std::unexpected(std::move(table_res.error()));
  }
  TableBtreeWriter& table = **table_res;
  const SqlValue& rowid_reg = Register(operation.rowid);
  const SqlValue& record_reg = Register(operation.record);
  std::int64_t rowid_val = 0;
  ByteView record_val{};
  if (rowid_reg.type() == SqlValueType::Integer && record_reg.type() == SqlValueType::Blob) {
    rowid_val = SqlValueAccess::Integer(rowid_reg);
    record_val = SqlValueAccess::Blob(record_reg);
  } else {
    const std::optional<std::int64_t> rowid = LosslessRowId(rowid_reg);
    const std::optional<ByteView> record = record_reg.blob_value();
    if (!rowid.has_value() || !record.has_value()) {
      return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
    }
    rowid_val = *rowid;
    record_val = *record;
  }
  if (!table.TryInsertRightmostFast(rowid_val, record_val)) {
    Status inserted = table.Insert(rowid_val, record_val, BtreeInsertMode::InsertOnly);
    ++column_write_counter_;
    if (!inserted.has_value()) {
      if (inserted.error().code() == ErrorCode::Constraint) {
        return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
      }
      return std::unexpected(std::move(inserted.error()));
    }
  } else {
    ++column_write_counter_;
  }
  if (program_->mutation_result().publishes_changes) {
    if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
    }
    ++change_count_;
  }
  if (program_->mutation_result().publishes_last_insert_rowid) {
    last_insert_rowid_event_ = rowid_val;
  }
  if (program_->write_cursor(operation.cursor).emits_update_hook) {
    NotifyUpdateHook(18, rowid_val);
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const DeleteTableInstruction& operation) {
  auto table_res = RequireTableWriter(operation.cursor);
  if (!table_res.has_value()) {
    return std::unexpected(std::move(table_res.error()));
  }
  TableBtreeWriter& table = **table_res;
  const std::optional<std::int64_t> rowid = LosslessRowId(Register(operation.rowid));
  if (!rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
  }
  auto deleted = table.Delete(*rowid);
  if (!deleted.has_value()) {
    return std::unexpected(std::move(deleted.error()));
  }
  if (!*deleted) {
    return std::nullopt;
  }
  ++column_write_counter_;
  if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
  }
  ++change_count_;
  if (program_->write_cursor(operation.cursor).emits_update_hook) {
    NotifyUpdateHook(9, *rowid);
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const DeleteCurrentTableInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto& cursor = runtime.VerifiedStorage<TableBtreeMutationCursor>();
  std::optional<std::int64_t> deleted_rowid;
  if (update_hook_ != nullptr && update_hook_->callback != nullptr) {
    if (const auto rid = cursor.rowid(); rid.has_value()) {
      deleted_rowid = *rid;
    }
  }
  auto has_next = cursor.DeleteAndNext();
  ++column_write_counter_;
  if (!has_next.has_value()) {
    return std::unexpected(std::move(has_next.error()));
  }
  if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
  }
  ++change_count_;
  if (deleted_rowid.has_value()) {
    NotifyUpdateHook(9, *deleted_rowid);
  }
  if (!*has_next) {
    program_counter_ = operation.exhausted_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const UpdateCurrentTableInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto& cursor = runtime.VerifiedStorage<TableBtreeMutationCursor>();
  const std::optional<ByteView> record = Register(operation.record).blob_value();
  if (!record.has_value()) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
  }
  std::optional<std::int64_t> updated_rowid;
  if (update_hook_ != nullptr && update_hook_->callback != nullptr) {
    if (const auto rid = cursor.rowid(); rid.has_value()) {
      updated_rowid = *rid;
    }
  }
  Status updated = cursor.ReplaceCurrent(*record);
  ++column_write_counter_;
  if (!updated.has_value()) {
    return std::unexpected(std::move(updated.error()));
  }
  if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
  }
  ++change_count_;
  if (updated_rowid.has_value()) {
    NotifyUpdateHook(23, *updated_rowid);
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const UpdateTableInstruction& operation) {
  auto table_res = RequireTableWriter(operation.cursor);
  if (!table_res.has_value()) {
    return std::unexpected(std::move(table_res.error()));
  }
  TableBtreeWriter& table = **table_res;
  const SqlValue& old_reg = Register(operation.old_rowid);
  const SqlValue& new_reg = Register(operation.new_rowid);
  const SqlValue& rec_reg = Register(operation.record);
  std::int64_t old_rowid_val = 0;
  std::int64_t new_rowid_val = 0;
  ByteView record_val{};
  if (old_reg.type() == SqlValueType::Integer && new_reg.type() == SqlValueType::Integer &&
      rec_reg.type() == SqlValueType::Blob) {
    old_rowid_val = SqlValueAccess::Integer(old_reg);
    new_rowid_val = SqlValueAccess::Integer(new_reg);
    record_val = SqlValueAccess::Blob(rec_reg);
  } else {
    const std::optional<std::int64_t> old_rowid = LosslessRowId(old_reg);
    const std::optional<std::int64_t> new_rowid = LosslessRowId(new_reg);
    const std::optional<ByteView> record = rec_reg.blob_value();
    if (!old_rowid.has_value() || !new_rowid.has_value() || !record.has_value()) {
      return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
    }
    old_rowid_val = *old_rowid;
    new_rowid_val = *new_rowid;
    record_val = *record;
  }

  if (new_rowid_val == old_rowid_val) {
    std::optional<TableLeafHint> hint;
    if (has_last_table_leaf_hint_ &&
        program_->write_cursor(operation.cursor).database_index == 0U &&
        last_table_root_ == table.root_page() && last_table_rowid_ == old_rowid_val &&
        last_table_write_counter_ == column_write_counter_ && pager_ != nullptr &&
        last_table_data_version_ == pager_->data_version()) {
      const TableLeafHint leaf_hint{.leaf_page = last_table_leaf_,
                                    .cell_index = last_table_cell_index_};
      if (table.TryUpdateExistingInPlaceFast(old_rowid_val, record_val, leaf_hint)) {
        ++column_write_counter_;
        if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
          return std::unexpected(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
        }
        ++change_count_;
        if (program_->write_cursor(operation.cursor).emits_update_hook) {
          NotifyUpdateHook(23, old_rowid_val);
        }
        return std::nullopt;
      }
      hint = leaf_hint;
    }
    auto updated = table.UpdateExisting(old_rowid_val, record_val, hint);
    if (!updated.has_value()) {
      return std::unexpected(std::move(updated.error()));
    }
    if (!*updated) {
      return std::nullopt;
    }
    ++column_write_counter_;
  } else {
    const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
    BtreeDatabase* const db = DatabaseFor(descriptor.database_index);
    if (db == nullptr) {
      return std::unexpected(
          VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
    }
    {
      auto cursor = TableBtreeCursor::Open(*db, PageNumber(descriptor.root_page.value()));
      if (!cursor.has_value()) {
        return std::unexpected(std::move(cursor.error()));
      }
      auto old_exists = cursor->Seek(old_rowid_val, BtreeSeekMode::Equal);
      if (!old_exists.has_value()) {
        return std::unexpected(std::move(old_exists.error()));
      }
      if (!*old_exists) {
        return std::nullopt;
      }
      auto new_exists = cursor->Seek(new_rowid_val, BtreeSeekMode::Equal);
      if (!new_exists.has_value()) {
        return std::unexpected(std::move(new_exists.error()));
      }
      if (*new_exists) {
        return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
      }
    }
    auto deleted = table.Delete(old_rowid_val);
    if (!deleted.has_value()) {
      return std::unexpected(std::move(deleted.error()));
    }
    if (!*deleted) {
      return std::nullopt;
    }
    ++column_write_counter_;
    Status inserted = table.Insert(new_rowid_val, record_val, BtreeInsertMode::InsertOnly);
    ++column_write_counter_;
    if (!inserted.has_value()) {
      return std::unexpected(std::move(inserted.error()));
    }
  }
  if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
  }
  ++change_count_;
  if (program_->write_cursor(operation.cursor).emits_update_hook) {
    NotifyUpdateHook(23, new_rowid_val);
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t,
                                 const EnsureDatabaseInitializedInstruction& operation) {
  TransactionWriter* const target_writer = WriterFor(operation.database_index);
  const Pager* const target_pager = PagerFor(operation.database_index);
  if (target_writer == nullptr || target_pager == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "database initialization requires a transaction writer"));
  }
  if (target_pager->page_count() != 0U) {
    return std::nullopt;
  }
  Status initialized = target_writer->InitializeDatabase();
  if (!initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  record_options_.schema_format = DatabaseSchemaFormat::Four;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CreateTableRootInstruction& operation) {
  TransactionWriter* const target_writer = WriterFor(operation.database_index);
  if (target_writer == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "table root creation requires a transaction writer"));
  }
  auto table = target_writer->CreateTableBtree();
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
  TransactionWriter* const target_writer = WriterFor(operation.database_index);
  if (target_writer == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "index root creation requires a transaction writer"));
  }
  const WriteCursorDescriptor& descriptor = program_->write_cursor(operation.cursor);
  const std::size_t native_key_count =
      descriptor.unique_not_null ? descriptor.key_term_count : descriptor.index_columns.size();
  auto info = RuntimeIndexInfo(descriptor.index_columns, native_key_count, true);
  if (!info.has_value()) {
    return std::unexpected(std::move(info.error()));
  }
  auto index = target_writer->CreateIndexBtree(std::move(*info));
  if (!index.has_value()) {
    return std::unexpected(std::move(index.error()));
  }
  const std::int64_t root_page = static_cast<std::int64_t>(index->root_page().value());
  WriteCursor(operation.cursor).index = std::move(*index);
  return SetRegister(operation.output, root_page);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ClearStat1Instruction& operation) {
  auto table_res = RequireTableWriter(operation.cursor);
  if (!table_res.has_value()) {
    return std::unexpected(std::move(table_res.error()));
  }
  TableBtreeWriter& table = **table_res;
  if (operation.scope == Stat1ClearScope::Database) {
    auto cleared = table.Clear();
    if (!cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
    return std::nullopt;
  }
  const std::optional<Utf8View> name = Register(VerifiedOpen(operation.name)).text_value();
  if (!name.has_value()) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "sqlite_stat1 clear name is not text"));
  }
  const WriteCursorDescriptor& stat_desc = program_->write_cursor(operation.cursor);
  BtreeDatabase* const stat_db = DatabaseFor(stat_desc.database_index);
  if (stat_db == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
  }
  std::vector<std::int64_t> rowids;
  {
    auto cursor = TableBtreeCursor::Open(*stat_db, table.root_page());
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
        return std::unexpected(VmError(ErrorCode::TooLarge, "sqlite_stat1 row is too large"));
      }
      auto fields = DecodeRecord(payload->view(), record_options_);
      if (!fields.has_value()) {
        return std::unexpected(std::move(fields.error()));
      }
      if (fields->size() < 2U) {
        return std::unexpected(
            VmError(ErrorCode::Corruption, "sqlite_stat1 row has too few fields"));
      }
      const std::size_t field = operation.scope == Stat1ClearScope::Table ? 0U : 1U;
      const std::optional<Utf8View> value = (*fields)[field].text_value();
      if (value.has_value() && value->bytes() == name->bytes()) {
        if (rowids.size() >= limits_.maximum_value_bytes / sizeof(std::int64_t)) {
          return std::unexpected(
              VmError(ErrorCode::TooLarge, "sqlite_stat1 clear rowids exceed the VM limit"));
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
    auto deleted = table.Delete(rowid);
    if (!deleted.has_value()) {
      return std::unexpected(std::move(deleted.error()));
    }
    if (!*deleted) {
      return std::unexpected(
          VmError(ErrorCode::Corruption, "sqlite_stat1 row disappeared during clear"));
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
        VmError(ErrorCode::TooLarge, "ANALYZE index metadata exceeds the VM limit"));
  }
  auto info = RuntimeIndexInfo(descriptor.index_columns, descriptor.index_key_field_count);
  if (!info.has_value()) {
    return std::unexpected(std::move(info.error()));
  }
  const auto columns = info->columns();
  BtreeDatabase* const db = DatabaseFor(descriptor.database_index);
  if (db == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
  }
  auto cursor = IndexBtreeCursor::Open(*db, PageNumber(descriptor.root_page.value()), *info);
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
        VmError(ErrorCode::TooLarge, "ANALYZE prefix state exceeds the VM limit"));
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
            VmError(ErrorCode::Corruption, "ANALYZE index row has too few fields"));
      }
      const bool unique_shortcut = operation.policy == Stat1IndexPolicy::UniqueNullable &&
                                   key_count == 1U && tested_columns == 1U && state.rows != 0U &&
                                   previous.front().value.type() != SqlValueType::Null;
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
  BtreeDatabase* const db = DatabaseFor(descriptor.database_index);
  if (db == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "attached database is not available in VM context"));
  }
  auto cursor = TableBtreeCursor::Open(*db, PageNumber(descriptor.root_page.value()));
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
  TransactionWriter* const target_writer = WriterFor(operation.database_index);
  if (target_writer == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "schema cookie increment requires a transaction writer"));
  }
  auto cookie = target_writer->IncrementSchemaCookie();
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
        if constexpr (std::is_same_v<T, std::monostate> ||
                      std::is_same_v<T, std::unique_ptr<VirtualTableCursor>>) {
          assert(false && "BytecodeProgram::Build proves rewindable open cursor");
          std::unreachable();
        } else if constexpr (std::is_same_v<T, RelationId>) {
          return Relation(cursor).First();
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
DispatchResult Vm::Impl::Execute(std::uint32_t, const FilterVirtualCursorInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto& vcursor = runtime.VerifiedStorage<std::unique_ptr<VirtualTableCursor>>();
  assert(vcursor != nullptr);
  const std::span<const SqlValue> args =
      operation.argument_count > 0U
          ? std::span<const SqlValue>{registers_}.subspan(operation.first_argument.value(),
                                                          operation.argument_count)
          : std::span<const SqlValue>{};
  const std::string_view idx_str =
      operation.has_idx_str ? program_->symbol(operation.idx_str) : std::string_view{};
  auto st = vcursor->Filter(operation.idx_num, idx_str, args);
  if (!st.has_value()) {
    return std::unexpected(std::move(st.error()));
  }
  if (vcursor->Eof()) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NextInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  if (runtime.row_state == RuntimeCursor::RowState::Ordinary) {
    if (auto* tbl = std::get_if<TableBtreeCursor>(&runtime.storage); tbl != nullptr) {
      runtime.ClearRecordCache();
      auto has_entry = tbl->Next();
      if (!has_entry.has_value()) {
        return std::unexpected(std::move(has_entry.error()));
      }
      if (*has_entry) {
        program_counter_ = operation.next_target.value();
      }
      return std::nullopt;
    }
    if (auto* idx = std::get_if<IndexBtreeCursor>(&runtime.storage); idx != nullptr) {
      runtime.ClearRecordCache();
      auto has_entry = idx->Next();
      if (!has_entry.has_value()) {
        return std::unexpected(std::move(has_entry.error()));
      }
      if (*has_entry) {
        program_counter_ = operation.next_target.value();
      }
      return std::nullopt;
    }
  }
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
          assert(false && "BytecodeProgram::Build proves next cursor is open");
          std::unreachable();
        } else if constexpr (std::is_same_v<T, std::unique_ptr<VirtualTableCursor>>) {
          assert(cursor != nullptr);
          if (auto st = cursor->Next(); !st.has_value()) {
            return std::unexpected(std::move(st.error()));
          }
          return !cursor->Eof();
        } else if constexpr (std::is_same_v<T, RelationId>) {
          const auto purpose = program_->relation(cursor).relation_purpose;
          return purpose == RelationPurpose::OrderedLookup ? Relation(cursor).AdvanceOrdered()
                                                           : Relation(cursor).Advance();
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
        if constexpr (std::is_same_v<T, std::monostate> ||
                      std::is_same_v<T, std::unique_ptr<VirtualTableCursor>> ||
                      std::is_same_v<T, TableBtreeMutationCursor>) {
          assert(false && "BytecodeProgram::Build proves Last cursor supports reverse scan");
          std::unreachable();
        } else if constexpr (std::is_same_v<T, RelationId>) {
          return Relation(cursor).Last();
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
        if constexpr (std::is_same_v<T, std::monostate> ||
                      std::is_same_v<T, std::unique_ptr<VirtualTableCursor>> ||
                      std::is_same_v<T, TableBtreeMutationCursor>) {
          assert(false && "BytecodeProgram::Build proves Previous cursor supports reverse scan");
          std::unreachable();
        } else if constexpr (std::is_same_v<T, RelationId>) {
          return Relation(cursor).Previous();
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
  assert(!rowid_list_positioned_);
  const std::optional<std::int64_t> rowid = LosslessRowId(Register(operation.input));
  if (!rowid.has_value()) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
  }
  if (rowid_list_.size() >= limits_.maximum_value_bytes / sizeof(std::int64_t)) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "rowid list exceeds the VM value limit"));
  }
  rowid_list_.push_back(*rowid);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RewindRowIdListInstruction& operation) {
  assert(!rowid_list_positioned_);
  if (rowid_list_.empty()) {
    program_counter_ = operation.empty_target.value();
    return std::nullopt;
  }
  rowid_list_index_ = 0;
  rowid_list_positioned_ = true;
  return SetRegister(operation.output, rowid_list_.front());
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NextRowIdListInstruction& operation) {
  assert(rowid_list_positioned_ && rowid_list_index_ < rowid_list_.size());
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
  if (runtime.peek_single_row_active) {
    if (auto mat = MaterializePeekSingleRowCursor(operation.cursor, std::nullopt);
        !mat.has_value()) {
      return std::unexpected(std::move(mat.error()));
    }
  }
  runtime.ClearRecordCache();
  const SqlValue& key_reg = Register(operation.key);
  if (auto* mut = std::get_if<TableBtreeMutationCursor>(&runtime.storage); mut != nullptr) {
    const RowIdSeekTarget target = ConvertRowIdSeek(key_reg, operation.mode);
    if (target.disposition == RowIdSeekDisposition::Missing) {
      program_counter_ = operation.missing_target.value();
      return std::nullopt;
    }
    const auto position = [&]() -> Result<bool> {
      switch (target.disposition) {
        case RowIdSeekDisposition::Seek:
          return mut->Seek(target.rowid, target.mode);
        case RowIdSeekDisposition::First:
          return mut->First();
        case RowIdSeekDisposition::Last:
          return mut->Seek(std::numeric_limits<std::int64_t>::max(), BtreeSeekMode::LessOrEqual);
        case RowIdSeekDisposition::Missing:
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
  auto& cursor = runtime.VerifiedStorage<TableBtreeCursor>();
  if (operation.mode == RowIdSeekMode::Equal && key_reg.type() == SqlValueType::Integer) {
    auto found = cursor.SeekWithLocal(SqlValueAccess::Integer(key_reg), BtreeSeekMode::Equal);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!found->found) {
      program_counter_ = operation.missing_target.value();
    } else if (found->has_local && !found->local_payload.empty()) {
      runtime.row_bytes = found->local_payload;
      runtime.fast_rowid = found->rowid;
      runtime.fast_row_counter = fast_row_epoch_;
      runtime.has_fast_local_row = true;
      runtime.has_fast_rowid = true;
      runtime.fast_columns_ready = false;
    }
    return std::nullopt;
  }
  const RowIdSeekTarget target = ConvertRowIdSeek(key_reg, operation.mode);
  if (target.disposition == RowIdSeekDisposition::Missing) {
    program_counter_ = operation.missing_target.value();
    return std::nullopt;
  }
  const auto position = [&]() -> Result<bool> {
    switch (target.disposition) {
      case RowIdSeekDisposition::Seek:
        return cursor.Seek(target.rowid, target.mode);
      case RowIdSeekDisposition::First:
        return cursor.First();
      case RowIdSeekDisposition::Last:
        return cursor.Last();
      case RowIdSeekDisposition::Missing:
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
  if (runtime.peek_single_row_active) {
    if (auto mat = MaterializePeekSingleRowCursor(operation.cursor, std::nullopt);
        !mat.has_value()) {
      return std::unexpected(std::move(mat.error()));
    }
  }
  runtime.ClearRecordCache();
  if (operation.without_rowid_pk_count > 0U) {
    auto& cursor = runtime.VerifiedStorage<IndexBtreeCursor>();
    const std::span<const SqlValue> key = std::span<const SqlValue>{registers_}.subspan(
        operation.key.value(), operation.without_rowid_pk_count);
    for (const SqlValue& part : key) {
      if (part.type() == SqlValueType::Null) {
        runtime.row_state = RuntimeCursor::RowState::VirtualNull;
        return std::nullopt;
      }
    }
    auto found = cursor.Seek(key, BtreeSeekMode::Equal);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!*found) {
      return std::unexpected(
          VmError(ErrorCode::Corruption, "index primary key does not resolve to a table record"));
    }
    return std::nullopt;
  }
  auto& cursor = runtime.VerifiedStorage<TableBtreeCursor>();
  const SqlValue& key_reg = Register(operation.key);
  if (key_reg.type() == SqlValueType::Null) {
    runtime.row_state = RuntimeCursor::RowState::VirtualNull;
    return std::nullopt;
  }
  const std::optional<std::int64_t> rowid = key_reg.integer_value();
  if (!rowid.has_value()) {
    return std::unexpected(
        VmError(ErrorCode::Corruption, "index record contains a non-integer table rowid"));
  }
  auto found = cursor.SeekWithLocal(*rowid, BtreeSeekMode::Equal);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!found->found) {
    return std::unexpected(
        VmError(ErrorCode::Corruption, "index rowid does not resolve to a table record"));
  }
  if (found->has_local && !found->local_payload.empty()) {
    runtime.row_bytes = found->local_payload;
    runtime.fast_rowid = found->rowid;
    runtime.fast_row_counter = fast_row_epoch_;
    runtime.has_fast_local_row = true;
    runtime.has_fast_rowid = true;
    runtime.fast_columns_ready = false;
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const SeekIndexInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  BtreeSeekMode mode = BtreeSeekMode::Equal;
  switch (operation.mode) {
    case IndexSeekMode::Equal:
      break;
    case IndexSeekMode::GreaterOrEqual:
      mode = BtreeSeekMode::GreaterOrEqual;
      break;
    case IndexSeekMode::Greater:
      mode = BtreeSeekMode::Greater;
      break;
    case IndexSeekMode::LessOrEqual:
      mode = BtreeSeekMode::LessOrEqual;
      break;
    case IndexSeekMode::Less:
      mode = BtreeSeekMode::Less;
      break;
    default:
      assert(false && "BytecodeProgram::Build validates IndexSeekMode");
      std::unreachable();
  }
  const std::span<const SqlValue> key = std::span<const SqlValue>{registers_}.subspan(
      operation.first_key.value(), operation.key_count);
  if (const auto* rel = std::get_if<RelationId>(&runtime.storage); rel != nullptr) {
    auto found = Relation(*rel).SeekOrdered(key, mode);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!*found) {
      program_counter_ = operation.missing_target.value();
    } else {
      ByteView local{};
      if (Relation(*rel).TryBorrowCurrentBytes(local)) {
        runtime.row_bytes = local;
        runtime.fast_row_counter = fast_row_epoch_;
        runtime.has_fast_local_row = true;
        runtime.has_fast_rowid = false;
        runtime.fast_columns_ready = false;
      }
    }
    return std::nullopt;
  }
  auto& cursor = runtime.VerifiedStorage<IndexBtreeCursor>();
  auto found = cursor.SeekWithLocal(key, mode);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!found->found) {
    program_counter_ = operation.missing_target.value();
  } else if (found->has_local) {
    runtime.row_bytes = found->local_payload;
    runtime.fast_row_counter = fast_row_epoch_;
    runtime.has_fast_local_row = true;
    runtime.has_fast_rowid = false;
    runtime.fast_columns_ready = false;
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckIndexRangeInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  auto restored = RestoreMovedCursor(runtime);
  if (!restored.has_value()) {
    return std::unexpected(std::move(restored.error()));
  }
  if (runtime.row_state == RuntimeCursor::RowState::VirtualNull) {
    runtime.ClearRecordCache();
    program_counter_ = operation.end_target.value();
    return std::nullopt;
  }
  if (runtime.row_state == RuntimeCursor::RowState::DeletedNull) {
    runtime.has_fast_local_row = false;
    runtime.has_fast_rowid = false;
    runtime.fast_columns_ready = false;
    runtime.column_cache_status = 0U;
    runtime.row_bytes = {};
    runtime.columns.Invalidate();
    if (!HasPhysicalNeighbor(runtime)) {
      program_counter_ = operation.end_target.value();
    }
    return std::nullopt;
  }
  const std::span<const SqlValue> key = std::span<const SqlValue>{registers_}.subspan(
      operation.first_key.value(), operation.key_count);
  Result<std::weak_ordering> comparison = std::weak_ordering::equivalent;
  if (const auto* rel = std::get_if<RelationId>(&runtime.storage); rel != nullptr) {
    comparison = Relation(*rel).CompareCurrentOrdered(key);
  } else {
    auto& cursor = runtime.VerifiedStorage<IndexBtreeCursor>();
    assert(cursor.valid());
    comparison = cursor.CompareCurrent(key);
  }
  if (!comparison.has_value()) {
    return std::unexpected(std::move(comparison.error()));
  }
  bool ended = false;
  switch (operation.mode) {
    case IndexRangeEndMode::Inclusive:
      ended = *comparison == std::weak_ordering::greater;
      break;
    case IndexRangeEndMode::Exclusive:
      ended = *comparison != std::weak_ordering::less;
      break;
    case IndexRangeEndMode::ReverseInclusive:
      ended = *comparison == std::weak_ordering::less;
      break;
    case IndexRangeEndMode::ReverseExclusive:
      ended = *comparison != std::weak_ordering::greater;
      break;
    default:
      assert(false && "BytecodeProgram::Build validates IndexRangeEndMode");
      std::unreachable();
  }
  if (ended) {
    program_counter_ = operation.end_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReadFieldInstruction& operation,
                                 ColumnFunctionConsumer* consumer) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  if (runtime.peek_single_row_active) {
    if (runtime.row_state != RuntimeCursor::RowState::Ordinary) {
      return SetNullRegister(operation.output);
    }
    const std::optional<std::int64_t> rid = runtime.peek_single_row_rowid;
    if (auto mat = MaterializePeekSingleRowCursor(operation.cursor, rid); !mat.has_value()) {
      return std::unexpected(std::move(mat.error()));
    }
  }
  auto restored = RestoreMovedCursor(runtime);
  if (!restored.has_value()) {
    return std::unexpected(std::move(restored.error()));
  }
  if (runtime.row_state != RuntimeCursor::RowState::Ordinary) {
    return SetNullRegister(operation.output);
  }
  const ReadCursorDescriptor& descriptor = program_->cursor(operation.cursor);
  const CursorFieldSource& source = descriptor.fields[operation.field.value()];
  if (source.kind == CursorFieldSourceKind::Null) {
    return SetNullRegister(operation.output);
  }
  if (source.kind == CursorFieldSourceKind::RowId) {
    if (const auto* read_cursor = std::get_if<TableBtreeCursor>(&runtime.storage);
        read_cursor != nullptr) {
      assert(read_cursor->valid());
      auto rowid = read_cursor->rowid();
      if (!rowid.has_value()) {
        return std::unexpected(std::move(rowid.error()));
      }
      return SetRegister(operation.output, *rowid);
    }
    auto& mutation_cursor = runtime.VerifiedStorage<TableBtreeMutationCursor>();
    assert(mutation_cursor.valid());
    auto rowid = mutation_cursor.rowid();
    if (!rowid.has_value()) {
      return std::unexpected(std::move(rowid.error()));
    }
    return SetRegister(operation.output, *rowid);
  }
  if (auto* vcursor = std::get_if<std::unique_ptr<VirtualTableCursor>>(&runtime.storage);
      vcursor != nullptr) {
    assert(*vcursor != nullptr);
    auto val = (*vcursor)->Column(source.record_field);
    if (!val.has_value()) {
      return std::unexpected(std::move(val.error()));
    }
    return SetRegister(operation.output, std::move(*val));
  }
  auto field = ReadRecordField(runtime, source.record_field, operation.output, consumer);
  if (!field.has_value()) {
    return std::unexpected(std::move(field.error()));
  }
  if (*field) {
    if ((consumer == nullptr || !consumer->completed) && source.record_field > 0U) {
      if (const auto* rel_id = std::get_if<RelationId>(&runtime.storage);
          rel_id != nullptr && rel_id->value() < relation_subtypes_.size()) {
        const WindowRelationSubtypeState& st = relation_subtypes_[rel_id->value()];
        const std::size_t col = static_cast<std::size_t>(source.record_field) - 1U;
        if (!st.subtypes.empty() && col < st.field_count) {
          const auto rec = Relation(*rel_id).current_record();
          if (rec.has_value()) {
            const auto seq_field = rec->field(0U);
            if (seq_field.has_value()) {
              if (const auto seq = seq_field->integer_value();
                  seq.has_value() && *seq >= 1 && std::cmp_less(*seq - 1, st.row_count)) {
                const auto row_idx = static_cast<std::size_t>(*seq - 1);
                const std::uint8_t sub = st.subtypes[(row_idx * st.field_count) + col];
                if (sub != 0U) {
                  registers_[operation.output.value()].set_subtype(sub);
                }
              }
            }
          }
        }
      }
    }
    return std::nullopt;
  }
  SqlValue value;
  switch (source.missing_value_kind) {
    case MissingFieldValueKind::Null:
      break;
    case MissingFieldValueKind::Constant:
      value = program_->constant(VerifiedOpen(source.missing_value)).Clone();
      break;
    case MissingFieldValueKind::Unsupported:
      return std::unexpected(
          VmError(ErrorCode::Generic, "unsupported default for physically missing record field"));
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
  if (runtime.peek_single_row_active) {
    if (runtime.row_state != RuntimeCursor::RowState::Ordinary) {
      return SetNullRegister(operation.output);
    }
    const std::optional<std::int64_t> rid = runtime.peek_single_row_rowid;
    if (auto mat = MaterializePeekSingleRowCursor(operation.cursor, rid); !mat.has_value()) {
      return std::unexpected(std::move(mat.error()));
    }
  }
  auto restored = RestoreMovedCursor(runtime);
  if (!restored.has_value()) {
    return std::unexpected(std::move(restored.error()));
  }
  if (runtime.row_state != RuntimeCursor::RowState::Ordinary) {
    return SetNullRegister(operation.output);
  }
  if (const auto* read_cursor = std::get_if<TableBtreeCursor>(&runtime.storage);
      read_cursor != nullptr) {
    assert(read_cursor->valid());
    auto rowid = read_cursor->rowid();
    if (!rowid.has_value()) {
      return std::unexpected(std::move(rowid.error()));
    }
    return SetRegister(operation.output, *rowid);
  }
  if (auto* mutation_cursor = std::get_if<TableBtreeMutationCursor>(&runtime.storage);
      mutation_cursor != nullptr) {
    assert(mutation_cursor->valid());
    auto rowid = mutation_cursor->rowid();
    if (!rowid.has_value()) {
      return std::unexpected(std::move(rowid.error()));
    }
    return SetRegister(operation.output, *rowid);
  }
  if (auto* vcursor = std::get_if<std::unique_ptr<VirtualTableCursor>>(&runtime.storage);
      vcursor != nullptr) {
    assert(*vcursor != nullptr);
    auto rowid = (*vcursor)->Rowid();
    if (!rowid.has_value()) {
      return std::unexpected(std::move(rowid.error()));
    }
    return SetRegister(operation.output, *rowid);
  }
  assert(std::holds_alternative<RelationId>(runtime.storage) &&
         program_->cursor(operation.cursor).storage == CursorStorageKind::EphemeralTable);
  auto field = ReadRecordField(runtime, 0U, operation.output);
  if (!field.has_value()) {
    return std::unexpected(std::move(field.error()));
  }
  if (!*field) {
    return std::unexpected(
        VmError(ErrorCode::Corruption, "materialized row is missing its sequence key"));
  }
  return std::nullopt;
}

}  // namespace modern_sqlite
