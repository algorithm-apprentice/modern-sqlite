#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

#include "../format/record_codec_internal.hpp"
#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "vm_fast_ops.hpp"
#include "vm_internal.hpp"
#include "vm_record_fast.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::CountSqliteUtf8Chars;
using vm_detail::DispatchResult;
using vm_detail::EvaluateIndexRangeEnd;
using vm_detail::FastOp;
using vm_detail::IsBuiltinCollationPtr;
using vm_detail::IsPureValueInstruction;
using vm_detail::kFastOpFlagCallColUseCache;
using vm_detail::RuntimeCursor;
using vm_detail::ValueByteSize;
using vm_detail::VmError;
}  // namespace

Status Vm::Impl::ExecFastApplyAffinity(const FastOp& op) {
  SqlValue* const regs = registers_.data();
  const auto affinity = static_cast<TypeAffinity>(op.flags);
  const SqlValue& src = regs[op.a];
  const SqlValueType t = src.type();
  const std::uint8_t st = src.subtype();
  if (t == SqlValueType::Null && !src.has_pointer()) {
    SqlValueAccess::SetNull(regs[op.c]);
    regs[op.c].set_subtype(st);
    return {};
  }
  if (t == SqlValueType::Integer) {
    if (affinity == TypeAffinity::Real) {
      SqlValueAccess::SetReal(regs[op.c], static_cast<double>(SqlValueAccess::Integer(src)));
      return {};
    }
    if (affinity != TypeAffinity::Text) {
      SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(src));
      regs[op.c].set_subtype(st);
      return {};
    }
  } else if (t == SqlValueType::Real) {
    if (affinity == TypeAffinity::None || affinity == TypeAffinity::Blob ||
        affinity == TypeAffinity::Real) {
      SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(src));
      regs[op.c].set_subtype(st);
      return {};
    }
  } else if ((t == SqlValueType::Text &&
              (affinity == TypeAffinity::None || affinity == TypeAffinity::Blob ||
               affinity == TypeAffinity::Text)) ||
             t == SqlValueType::Blob) {
    if (ValueByteSize(src) <= limits_.maximum_value_bytes) {
      if (op.a != op.c) {
        auto copied = SqlValueAccess::Copy(regs[op.c], src);
        if (!copied.has_value()) {
          return std::unexpected(std::move(copied.error()));
        }
      }
      return {};
    }
  }
  try {
    SqlValue converted = modern_sqlite::ApplyAffinity(src.Clone(), affinity);
    if (ValueByteSize(converted) > limits_.maximum_value_bytes) {
      return std::unexpected(VmError(ErrorCode::TooLarge, "value exceeds the configured VM limit"));
    }
    regs[op.c] = std::move(converted);
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> Vm::Impl::ExecFastOpenRead(const FastOp& op) {
  RuntimeCursor& rt = cursors_[op.a];
  if ((op.flags & vm_detail::kFastOpFlagOpenReadRelation) != 0U) {
    if (rt.columns.prepared_field_count() == op.c && relations_[op.d].has_value()) {
      rt.ClearRecordCacheAndBytes();
      rt.storage = RelationId{op.d};
      rt.closed_reusable = false;
      return true;
    }
    return false;
  }
  if (database_ == nullptr || rt.columns.prepared_field_count() != op.c) {
    return false;
  }
  if ((op.flags & vm_detail::kFastOpFlagOpenReadTable) != 0U) {
    if (rt.peek_single_row_eligible) {
      auto opened = TryOpenPeekSingleRowCursor(CursorId{op.a});
      if (!opened.has_value()) {
        return std::unexpected(std::move(opened.error()));
      }
      if (*opened) {
        return true;
      }
    }
    if (rt.closed_reusable) {
      if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
        if (tbl->TryReopenFast(*database_, PageNumber(op.d))) {
          rt.ClearRecordCacheAndBytes();
          rt.closed_reusable = false;
          return true;
        }
      }
    }
    return false;
  }
  if (rt.closed_reusable) {
    if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
      if (idx->TryReopenFast(*database_, PageNumber(op.d))) {
        rt.ClearRecordCacheAndBytes();
        rt.closed_reusable = false;
        return true;
      }
    }
  }
  return false;
}

Result<bool> Vm::Impl::ExecFastNullRow(const FastOp& op) {
  RuntimeCursor& rt = cursors_[op.a];
  rt.ClearRecordCache();
  const auto target_state =
      op.flags != 0U ? RuntimeCursor::RowState::VirtualNull : RuntimeCursor::RowState::Ordinary;
  if (rt.peek_single_row_active) {
    rt.peek_single_row_rowid.reset();
    rt.row_state = target_state;
    return true;
  }
  const bool can_park = op.flags == 0U && write_cursors_.empty() &&
                        program_->cursor(CursorId{op.a}).database_index == 0U &&
                        pager_ != nullptr &&
                        pager_->cache_page_count() < pager_->cache_capacity_pages();
  if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
    if (can_park) {
      tbl->ParkPosition();
    } else if (auto cleared = tbl->ClearPosition(); !cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
    rt.row_state = target_state;
    return true;
  }
  if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
    if (can_park) {
      idx->ParkPosition();
    } else if (auto cleared = idx->ClearPosition(); !cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
    rt.row_state = target_state;
    return true;
  }
  if (const auto* rel = std::get_if<RelationId>(&rt.storage); rel != nullptr) {
    if (auto cleared = Relation(*rel).ClearPosition(); !cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
    rt.row_state = target_state;
    return true;
  }
  return false;
}

bool Vm::Impl::ExecFastClose(const FastOp& op, std::uint64_t step_count) {
  RuntimeCursor& rt = cursors_[op.a];
  DeactivatePeekSingleRowCursor(rt);
  rt.ClearRecordCacheAndBytes();
  if (const auto* rel = std::get_if<RelationId>(&rt.storage); rel != nullptr) {
    if (auto cleared = Relation(*rel).ClearPosition(); !cleared.has_value()) {
      return FailFastStep(op.orig_pc, std::move(cleared.error()), step_count);
    }
  }
  rt.ReleaseStorageToReusePool();
  return true;
}

bool Vm::Impl::TryPopulateFastRowForReadField(CursorId cursor_id, RuntimeCursor& rt) noexcept {
  if (rt.peek_single_row_active) {
    if (!rt.peek_single_row_rowid.has_value()) {
      return false;
    }
    const std::int64_t saved_rid = *rt.peek_single_row_rowid;
    bool found = false;
    if (TryPeekSingleRowLookup(cursor_id, saved_rid, found)) {
      if (!found) {
        rt.row_state = RuntimeCursor::RowState::DeletedNull;
        return false;
      }
      return rt.has_fast_local_row;
    }
    return false;
  }
  if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
    ByteView local{};
    std::int64_t rid = 0;
    if (tbl->TryBorrowLocalPayload(local, &rid)) {
      PrimeFastLocalRow(rt, local, rid);
      return true;
    }
    return false;
  }
  if (const auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage); mut != nullptr) {
    ByteView local{};
    std::int64_t rid = 0;
    if (mut->TryBorrowLocalPayload(local, &rid)) {
      PrimeFastLocalRow(rt, local, rid);
      return true;
    }
    return false;
  }
  if (const auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
    ByteView local{};
    if (idx->TryBorrowLocalPayload(local)) {
      PrimeFastLocalRow(rt, local, std::nullopt);
      return true;
    }
    return false;
  }
  if (const auto* rel = std::get_if<RelationId>(&rt.storage);
      rel != nullptr && (rel->value() >= relation_subtypes_.size() ||
                         relation_subtypes_[rel->value()].subtypes.empty())) {
    ByteView local{};
    if (Relation(*rel).TryBorrowCurrentBytes(local)) {
      PrimeFastLocalRow(rt, local, std::nullopt);
      return true;
    }
  }
  return false;
}

Vm::Impl::FastNonBatchStepResult Vm::Impl::ExecFastNextNonBatch(const FastOp& op,
                                                                bool borrow_batch) noexcept {
  RuntimeCursor& rt = cursors_[op.a];
  if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
    ByteView local{};
    std::int64_t rid = 0;
    FastNonBatchStepResult res{};
    bool advanced = false;
    if (borrow_batch) {
      BtreeLeafBatch batch{};
      if (tbl->TryBorrowLeafBatch(batch)) {
        const std::size_t next_idx = batch.current_index + 1U;
        if (next_idx < batch.cell_count &&
            batch.page->TryDecodeTableLeafLocalCellFast(next_idx, local, rid)) {
          res.borrowed_batch = true;
          res.is_table = true;
          res.batch = BtreeLeafBatch{
              .page = batch.page,
              .current_index = next_idx,
              .cell_count = batch.cell_count,
          };
          advanced = true;
        }
      }
    } else {
      advanced = tbl->TryNextLeafLocal(local, &rid);
    }
    if (advanced) {
      PrimeFastLocalRow(rt, local, rid);
      res.outcome = FastStepOutcome::Jumped;
    }
    return res;
  }
  if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
    ByteView local{};
    FastNonBatchStepResult res{};
    bool advanced = false;
    if (borrow_batch) {
      BtreeLeafBatch batch{};
      if (idx->TryBorrowLeafBatch(batch)) {
        const std::size_t next_idx = batch.current_index + 1U;
        if (next_idx < batch.cell_count &&
            batch.page->TryDecodeIndexLeafLocalCellFast(next_idx, local)) {
          res.borrowed_batch = true;
          res.is_table = false;
          res.batch = BtreeLeafBatch{
              .page = batch.page,
              .current_index = next_idx,
              .cell_count = batch.cell_count,
          };
          advanced = true;
        }
      }
    } else {
      advanced = idx->TryNextLeafLocal(local);
    }
    if (advanced) {
      PrimeFastLocalRow(rt, local, std::nullopt);
      res.outcome = FastStepOutcome::Jumped;
    }
    return res;
  }
  if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage); mut != nullptr) {
    bool has_next = false;
    ByteView local{};
    std::int64_t rid = 0;
    if (mut->TryNextLocalFast(has_next, local, rid)) {
      if (!has_next) {
        rt.ClearRecordCache();
        return FastNonBatchStepResult{.outcome = FastStepOutcome::Exhausted};
      }
      PrimeFastLocalRow(rt, local, rid);
      return FastNonBatchStepResult{.outcome = FastStepOutcome::Jumped};
    }
    return {};
  }
  if (const auto* rel = std::get_if<RelationId>(&rt.storage); rel != nullptr) {
    bool has_row = false;
    EphemeralRelation& erel = Relation(*rel);
    const RelationPurpose purpose = program_->relation(*rel).relation_purpose;
    const bool no_subtypes = rel->value() >= relation_subtypes_.size() ||
                             relation_subtypes_[rel->value()].subtypes.empty();
    ByteView local{};
    const bool advanced_ok = purpose == RelationPurpose::OrderedLookup
                                 ? erel.TryAdvanceOrderedInMemory(has_row, local)
                                 : erel.TryAdvanceMaterializedInMemory(has_row, local);
    if (advanced_ok) {
      if (!has_row) {
        rt.ClearRecordCache();
        return FastNonBatchStepResult{.outcome = FastStepOutcome::Exhausted};
      }
      if (no_subtypes) {
        PrimeFastLocalRow(rt, local, std::nullopt);
      } else {
        if (rt.column_cache_status != 0U) {
          rt.columns.Invalidate();
          rt.column_cache_status = 0U;
        }
        rt.has_fast_local_row = false;
        rt.has_fast_rowid = false;
        rt.fast_columns_ready = false;
      }
      return FastNonBatchStepResult{.outcome = FastStepOutcome::Jumped};
    }
  }
  return {};
}

Vm::Impl::FastNonBatchStepResult Vm::Impl::ExecFastPreviousNonBatch(const FastOp& op) noexcept {
  RuntimeCursor& rt = cursors_[op.a];
  if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
    BtreeLeafBatch batch{};
    ByteView local{};
    std::int64_t rid = 0;
    if (tbl->TryBorrowLeafBatch(batch) && batch.current_index > 0U &&
        batch.page->TryDecodeTableLeafLocalCellFast(batch.current_index - 1U, local, rid)) {
      PrimeFastLocalRow(rt, local, rid);
      return FastNonBatchStepResult{
          .outcome = FastStepOutcome::Jumped,
          .borrowed_batch = true,
          .is_table = true,
          .batch =
              BtreeLeafBatch{
                  .page = batch.page,
                  .current_index = batch.current_index - 1U,
                  .cell_count = batch.cell_count,
              },
      };
    }
    return {};
  }
  if (const auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
    BtreeLeafBatch batch{};
    ByteView local{};
    if (idx->TryBorrowLeafBatch(batch) && batch.current_index > 0U &&
        batch.page->TryDecodeIndexLeafLocalCellFast(batch.current_index - 1U, local)) {
      PrimeFastLocalRow(rt, local, std::nullopt);
      return FastNonBatchStepResult{
          .outcome = FastStepOutcome::Jumped,
          .borrowed_batch = true,
          .is_table = false,
          .batch =
              BtreeLeafBatch{
                  .page = batch.page,
                  .current_index = batch.current_index - 1U,
                  .cell_count = batch.cell_count,
              },
      };
    }
  }
  return {};
}

// Returns 0 = continue (in range), 1 = ended (jump to op.d), 2 = fallback to Execute.
std::uint8_t Vm::Impl::ExecFastCheckIndexRange1(const FastOp& op,
                                                bool allow_format4_ints) noexcept {
  const RuntimeCursor& rt = cursors_[op.a];
  if (rt.row_state != RuntimeCursor::RowState::Ordinary || !rt.has_fast_local_row ||
      rt.fast_row_counter != fast_row_epoch_) {
    return 2U;
  }
  const auto compare_scalar = [](const FastRecordScalar& col, const SqlValue& kv, bool bin_text,
                                 bool desc, std::strong_ordering& out_ord) noexcept -> bool {
    const SqlValueType kt = kv.type();
    std::strong_ordering ord = std::strong_ordering::equal;
    if (col.kind == FastRecordScalarKind::Integer && kt == SqlValueType::Integer) {
      ord = col.integer_value <=> SqlValueAccess::Integer(kv);
    } else if (col.kind == FastRecordScalarKind::Real && kt == SqlValueType::Real) {
      const double lv = col.real_value;
      const double rv = SqlValueAccess::Real(kv);
      ord = lv < rv ? std::strong_ordering::less
                    : (lv > rv ? std::strong_ordering::greater : std::strong_ordering::equal);
    } else if (col.kind == FastRecordScalarKind::Text && kt == SqlValueType::Text && bin_text) {
      ord = AsStringView(col.bytes_value).compare(SqlValueAccess::Text(kv).bytes()) <=> 0;
    } else {
      return false;
    }
    if (desc) {
      ord = ord == std::strong_ordering::less      ? std::strong_ordering::greater
            : ord == std::strong_ordering::greater ? std::strong_ordering::less
                                                   : std::strong_ordering::equal;
    }
    out_ord = ord;
    return true;
  };

  const SqlValue& kv0 = registers_[op.b];
  const FastRecordScalar col0 = TryReadInlineRecordField(rt.row_bytes, 0U, allow_format4_ints);
  std::strong_ordering ord0 = std::strong_ordering::equal;
  if (!compare_scalar(col0, kv0, (op.flags & vm_detail::kFastOpFlagIndexBin) != 0U,
                      (op.flags & vm_detail::kFastOpFlagIndexDesc) != 0U, ord0)) {
    return 2U;
  }
  if ((op.flags & vm_detail::kFastOpFlagIndex2Keys) != 0U && ord0 == std::strong_ordering::equal) {
    const SqlValue& kv1 = registers_[op.b + 1U];
    const FastRecordScalar col1 = TryReadInlineRecordField(rt.row_bytes, 1U, allow_format4_ints);
    std::strong_ordering ord1 = std::strong_ordering::equal;
    if (!compare_scalar(col1, kv1, (op.flags & vm_detail::kFastOpFlagIndexBin1) != 0U,
                        (op.flags & vm_detail::kFastOpFlagIndexDesc1) != 0U, ord1)) {
      return 2U;
    }
    ord0 = ord1;
  }
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
  return vm_detail::EvaluateIndexRangeEndDirected(ord0, op.flags) ? 1U : 0U;
}

// Returns 0 = found (continue), 1 = missing (jump to op.d), 2 = fallback to Execute.
std::uint8_t Vm::Impl::ExecFastSeekIndex1(const FastOp& op, bool& any_peek_used) {
  RuntimeCursor& rt = cursors_[op.a];
  const bool two_keys = (op.flags & vm_detail::kFastOpFlagSeekIndex2Keys) != 0U;
  const bool is_eq = (op.flags & vm_detail::kFastOpFlagSeekIndexEq) != 0U;
  if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
    const bool is_le = (op.flags & vm_detail::kFastOpFlagSeekIndexLe) != 0U;
    const bool peek_only = (op.flags & vm_detail::kFastOpFlagSeekIndexPeekOnly) != 0U;
    const SqlValue& key0 = registers_[op.b];
    if (!two_keys && key0.type() != SqlValueType::Integer &&
        (is_le || key0.type() != SqlValueType::Text)) {
      return 2U;
    }
    rt.ClearRecordCacheAndBytes();
    BtreeSeekLocalResult seek_res{};
    bool seek_ok = false;
    if (two_keys) {
      const std::span<const SqlValue> key2{&registers_[op.b], 2U};
      seek_ok = peek_only ? idx->TryPeekEqualLocalFast(key2, seek_res)
                          : (is_eq ? idx->TrySeekEqualLocalFast(key2, seek_res)
                                   : idx->TrySeekGeLocalFast(key2, seek_res));
    } else if (key0.type() == SqlValueType::Integer) {
      const std::int64_t kv = SqlValueAccess::Integer(key0);
      seek_ok = peek_only ? idx->TryPeekInt64EqualLocalFast(kv, seek_res)
                          : (is_eq ? idx->TrySeekInt64EqualLocalFast(kv, seek_res)
                                   : (is_le ? idx->TrySeekInt64LeLocalFast(kv, seek_res)
                                            : idx->TrySeekInt64GeLocalFast(kv, seek_res)));
    } else {
      const std::span<const SqlValue> key1{&key0, 1U};
      seek_ok = peek_only ? idx->TryPeekEqualLocalFast(key1, seek_res)
                          : (is_eq ? idx->TrySeekEqualLocalFast(key1, seek_res)
                                   : idx->TrySeekGeLocalFast(key1, seek_res));
    }
    if (!seek_ok) {
      return 2U;
    }
    if (!peek_only && any_peek_used) {
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    }
    if (!seek_res.found) {
      return 1U;
    }
    if (peek_only) {
      any_peek_used = true;
    }
    if (seek_res.has_local) {
      rt.row_bytes = seek_res.local_payload;
      rt.fast_row_counter = fast_row_epoch_;
      rt.has_fast_local_row = true;
      if (peek_only) {
        rt.has_deferred_peek_rowid = true;
        rt.deferred_peek_key_first = op.b;
        rt.deferred_peek_key_count = two_keys ? 2U : 1U;
      }
    }
    return 0U;
  }
  if (two_keys || is_eq) {
    return 2U;
  }
  const SqlValue& key = registers_[op.b];
  if (key.type() != SqlValueType::Integer) {
    return 2U;
  }
  if (const auto* rel = std::get_if<RelationId>(&rt.storage);
      rel != nullptr && (op.flags & vm_detail::kFastOpFlagSeekIndexLe) == 0U) {
    rt.ClearRecordCache();
    bool found_rel = false;
    ByteView local{};
    const bool exclusive = (op.flags & vm_detail::kFastOpFlagSeekIndexGt) != 0U;
    if (!Relation(*rel).TrySeekOrderedInt64InMemory(SqlValueAccess::Integer(key), exclusive,
                                                    found_rel, local)) {
      return 2U;
    }
    if (!found_rel) {
      return 1U;
    }
    rt.row_bytes = local;
    rt.fast_row_counter = fast_row_epoch_;
    rt.has_fast_local_row = true;
    return 0U;
  }
  return 2U;
}

Result<bool> Vm::Impl::ExecFastCallColumnScalar(const FastOp& op, bool allow_format4_ints) {
  SqlValue* const regs = registers_.data();
  const auto bkind = static_cast<BuiltinScalarKind>((op.flags & 0x7EU) >> 1U);
  const bool real_aff = (op.flags & 1U) != 0U;
  RuntimeCursor& rt = cursors_[op.a];
  if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
    bool ready = rt.has_fast_local_row && rt.fast_row_counter == fast_row_epoch_;
    if (!ready) {
      ready = TryPopulateFastRowForReadField(CursorId{op.a}, rt);
    }
    if (ready) {
      const bool already_reset =
          rt.fast_columns_ready || (rt.column_cache_status == column_cache_counter_);
      const bool use_inline =
          !already_reset && (op.flags & kFastOpFlagCallColUseCache) == 0U && op.b <= 16U;
      const FastRecordScalar col =
          use_inline ? TryReadInlineRecordField(rt.row_bytes, op.b, allow_format4_ints)
                     : rt.columns.TryReadLocalScalar(rt.row_bytes, op.b, already_reset,
                                                     allow_format4_ints);
      if (col.kind != FastRecordScalarKind::Fallback && col.kind != FastRecordScalarKind::Missing) {
        if (!use_inline) {
          rt.fast_columns_ready = true;
        }
        if (bkind == BuiltinScalarKind::Length) {
          if (col.kind == FastRecordScalarKind::Null) {
            SqlValueAccess::SetNull(regs[op.d]);
            SqlValueAccess::SetNull(regs[op.c]);
            return true;
          }
          if (col.kind == FastRecordScalarKind::Text &&
              col.bytes_value.size() <= limits_.maximum_value_bytes) {
            const std::size_t chars = CountSqliteUtf8Chars(AsStringView(col.bytes_value));
            SqlValueAccess::SetNull(regs[op.d]);
            SqlValueAccess::SetInteger(regs[op.c], static_cast<std::int64_t>(chars));
            return true;
          }
          if (col.kind == FastRecordScalarKind::Blob &&
              col.bytes_value.size() <= limits_.maximum_value_bytes) {
            SqlValueAccess::SetNull(regs[op.d]);
            SqlValueAccess::SetInteger(regs[op.c],
                                       static_cast<std::int64_t>(col.bytes_value.size()));
            return true;
          }
        } else if (bkind == BuiltinScalarKind::OctetLength) {
          if (col.kind == FastRecordScalarKind::Null) {
            SqlValueAccess::SetNull(regs[op.d]);
            SqlValueAccess::SetNull(regs[op.c]);
            return true;
          }
          if ((col.kind == FastRecordScalarKind::Text || col.kind == FastRecordScalarKind::Blob) &&
              col.bytes_value.size() <= limits_.maximum_value_bytes) {
            SqlValueAccess::SetNull(regs[op.d]);
            SqlValueAccess::SetInteger(regs[op.c],
                                       static_cast<std::int64_t>(col.bytes_value.size()));
            return true;
          }
        } else if (bkind == BuiltinScalarKind::Typeof) {
          std::string_view type_name{};
          switch (col.kind) {
            case FastRecordScalarKind::Null:
              type_name = "null";
              break;
            case FastRecordScalarKind::Integer:
              type_name = real_aff ? "real" : "integer";
              break;
            case FastRecordScalarKind::Real:
              type_name = "real";
              break;
            case FastRecordScalarKind::Text:
              type_name = "text";
              break;
            case FastRecordScalarKind::Blob:
              type_name = "blob";
              break;
            case FastRecordScalarKind::Missing:
            case FastRecordScalarKind::Fallback:
              break;
          }
          if (!type_name.empty()) {
            const std::size_t col_bytes =
                (col.kind == FastRecordScalarKind::Text || col.kind == FastRecordScalarKind::Blob)
                    ? col.bytes_value.size()
                    : 0U;
            if (col_bytes <= limits_.maximum_value_bytes &&
                type_name.size() <= limits_.maximum_value_bytes) {
              SqlValueAccess::SetNull(regs[op.d]);
              auto copied = SqlValueAccess::CopyText(regs[op.c], Utf8View{type_name});
              if (!copied.has_value()) {
                return std::unexpected(std::move(copied.error()));
              }
              return true;
            }
          }
        }
      }
    }
  }
  return false;
}

Result<bool> Vm::Impl::ExecFastCallScalarCold(const FastOp& op, BuiltinScalarKind bkind) {
  SqlValue* const regs = registers_.data();
  const std::uint32_t arg_base = op.a;
  const std::uint32_t arg_count = op.b;
  switch (bkind) {
    case BuiltinScalarKind::Abs:
      if (arg_count == 1U) {
        const SqlValue& a0 = regs[arg_base];
        const SqlValueType t0 = a0.type();
        if (t0 == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          return true;
        }
        if (t0 == SqlValueType::Integer) {
          const std::int64_t v = SqlValueAccess::Integer(a0);
          if (v != std::numeric_limits<std::int64_t>::min()) {
            SqlValueAccess::SetInteger(regs[op.c], v < 0 ? -v : v);
            return true;
          }
        } else if (t0 == SqlValueType::Real) {
          const auto bits = std::bit_cast<std::uint64_t>(SqlValueAccess::Real(a0));
          constexpr std::uint64_t kMagnitudeMask = 0x7fffffffffffffffULL;
          const std::uint64_t mag = bits & kMagnitudeMask;
          const auto abs_val = std::bit_cast<double>(mag != 0ULL ? mag : bits);
          SqlValueAccess::SetReal(regs[op.c], abs_val);
          return true;
        }
      }
      break;
    case BuiltinScalarKind::Sqrt:
      if (arg_count == 1U) {
        const SqlValue& a0 = regs[arg_base];
        const SqlValueType t0 = a0.type();
        if (t0 == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          return true;
        }
        if (t0 == SqlValueType::Real || t0 == SqlValueType::Integer) {
          const double d = t0 == SqlValueType::Real
                               ? SqlValueAccess::Real(a0)
                               : static_cast<double>(SqlValueAccess::Integer(a0));
          if (d < 0.0) {
            SqlValueAccess::SetNull(regs[op.c]);
          } else {
            SqlValueAccess::SetReal(regs[op.c], std::sqrt(d));
          }
          return true;
        }
      }
      break;
    case BuiltinScalarKind::Length:
      if (arg_count == 1U) {
        const SqlValue& a0 = regs[arg_base];
        const SqlValueType t0 = a0.type();
        if (t0 == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          return true;
        }
        if (t0 == SqlValueType::Text) {
          const std::size_t nchars = CountSqliteUtf8Chars(SqlValueAccess::Text(a0).bytes());
          SqlValueAccess::SetInteger(regs[op.c], static_cast<std::int64_t>(nchars));
          return true;
        }
        if (t0 == SqlValueType::Blob) {
          SqlValueAccess::SetInteger(regs[op.c],
                                     static_cast<std::int64_t>(SqlValueAccess::Blob(a0).size()));
          return true;
        }
      }
      break;
    case BuiltinScalarKind::OctetLength:
      if (arg_count == 1U) {
        const SqlValue& a0 = regs[arg_base];
        const SqlValueType t0 = a0.type();
        if (t0 == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          return true;
        }
        if (t0 == SqlValueType::Text) {
          SqlValueAccess::SetInteger(
              regs[op.c], static_cast<std::int64_t>(SqlValueAccess::Text(a0).bytes().size()));
          return true;
        }
        if (t0 == SqlValueType::Blob) {
          SqlValueAccess::SetInteger(regs[op.c],
                                     static_cast<std::int64_t>(SqlValueAccess::Blob(a0).size()));
          return true;
        }
      }
      break;
    case BuiltinScalarKind::Instr:
      if (arg_count == 2U) {
        const SqlValue& a0 = regs[arg_base];
        const SqlValue& a1 = regs[arg_base + 1U];
        if (a0.type() == SqlValueType::Null || a1.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          return true;
        }
        if (a0.type() == SqlValueType::Text && a1.type() == SqlValueType::Text) {
          const std::int64_t found = vm_detail::FindSqliteInstrText(
              SqlValueAccess::Text(a0).bytes(), SqlValueAccess::Text(a1).bytes());
          SqlValueAccess::SetInteger(regs[op.c], found);
          return true;
        }
      }
      break;
    default:
      break;
  }
  return false;
}

bool Vm::Impl::FailFastStep(std::uint32_t orig_pc, Error&& error,
                            std::uint64_t step_count) noexcept {
  program_counter_ = orig_pc + 1U;
  FlushInstructionCounters(step_count);
  return FailFast(std::move(error));
}

bool Vm::Impl::FailStepCode(std::uint32_t next_pc, ErrorCode code, std::uint64_t step_count,
                            const char* message) {
  program_counter_ = next_pc;
  FlushInstructionCounters(step_count);
  return FailFast(VmError(code, message));
}

bool Vm::Impl::FailFastInterrupted(std::uint32_t orig_pc, std::uint64_t step_count) {
  return FailStepCode(orig_pc, ErrorCode::Interrupted, step_count, "VM execution was interrupted");
}

bool Vm::Impl::ExecFastReadRowIdSlow(const FastOp& op, std::uint64_t step_count,
                                     bool& handled_out) {
  handled_out = false;
  RuntimeCursor& rt = cursors_[op.a];
  if (rt.has_deferred_peek_rowid) {
    if (!ExecFastMaterializeDeferredPeek(rt, {.orig_pc = op.orig_pc, .step_count = step_count})) {
      return false;
    }
  }
  if (TryPopulateFastRowForReadField(CursorId{op.a}, rt) && rt.has_fast_rowid) {
    SqlValueAccess::SetInteger(registers_[op.c], rt.fast_rowid);
    handled_out = true;
  }
  return true;
}

bool Vm::Impl::ExecFastOrigJumpFallback(const FastOp& op, std::uint64_t step_count,
                                        bool& jumped_out) {
  jumped_out = false;
  program_counter_ = op.orig_pc + 1U;
  if (!ExecFastOrigDispatch(op, step_count)) {
    return false;
  }
  fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  SyncExternalCursorInvalidation();
  jumped_out = (program_counter_ != op.orig_pc + 1U);
  return true;
}

bool Vm::Impl::ExecFastOrigCursorStepFallback(const FastOp& op, std::uint64_t step_count) {
  program_counter_ = op.orig_pc + 1U;
  if (!ExecFastOrigDispatch(op, step_count)) {
    return false;
  }
  fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  SyncExternalCursorInvalidation();
  return true;
}

bool Vm::Impl::ExecFastMaterializeDeferredPeek(RuntimeCursor& crt, FastStepLoc loc) {
  if (!crt.has_deferred_peek_rowid) {
    return true;
  }
  crt.has_deferred_peek_rowid = false;
  if (auto* tbl = std::get_if<TableBtreeCursor>(&crt.storage); tbl != nullptr) {
    auto found = tbl->Seek(crt.fast_rowid, BtreeSeekMode::Equal);
    if (!found.has_value()) {
      return FailFastStep(loc.orig_pc, std::move(found.error()), loc.step_count);
    }
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  } else if (auto* idx = std::get_if<IndexBtreeCursor>(&crt.storage); idx != nullptr) {
    const std::size_t first = crt.deferred_peek_key_first;
    const std::size_t count = crt.deferred_peek_key_count;
    crt.deferred_peek_key_count = 0U;
    if (count > 0U && first <= registers_.size() && count <= registers_.size() - first) {
      const std::span<const SqlValue> key{registers_.data() + first, count};
      auto found = idx->Seek(key, BtreeSeekMode::Equal);
      if (!found.has_value()) {
        return FailFastStep(loc.orig_pc, std::move(found.error()), loc.step_count);
      }
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    }
  }
  return true;
}

bool Vm::Impl::ExecFastInvokePureScalar(const vm_detail::ResolvedCall& call,
                                        PureScalarCallArgs args) {
  SqlValue* const regs = registers_.data();
  const std::span<const SqlValue> arg_span =
      args.arg_count == 0U
          ? std::span<const SqlValue>{}
          : std::span<const SqlValue>{regs + args.first_arg.value(), args.arg_count};
  const ScalarFunctionContext ctx(*call.collation, ByteCount{limits_.maximum_value_bytes});
  auto value = call.function->Invoke(ctx, arg_span);
  if (!value.has_value()) {
    return FailFastStep(args.loc.orig_pc, std::move(value.error()), args.loc.step_count);
  }
  auto stored = SetRegister(args.output, std::move(*value));
  if (!stored.has_value()) {
    return FailFastStep(args.loc.orig_pc, std::move(stored.error()), args.loc.step_count);
  }
  return true;
}

bool Vm::Impl::ExecFastCopyFlatValue(const FastOp& op, std::uint64_t step_instruction_count,
                                     SqlValue& dst, const SqlValue& src) {
  if (src.type() == SqlValueType::Text) {
    const Utf8View tv = SqlValueAccess::Text(src);
    if (tv.bytes().size() > limits_.maximum_value_bytes) {
      return FailFastStep(op.orig_pc,
                          VmError(ErrorCode::TooLarge, "record field exceeds the VM value limit"),
                          step_instruction_count);
    }
    auto copied = SqlValueAccess::CopyText(dst, tv);
    if (!copied.has_value()) {
      return FailFastStep(op.orig_pc, std::move(copied.error()), step_instruction_count);
    }
    return true;
  }
  const ByteView bv = SqlValueAccess::Blob(src);
  if (bv.size() > limits_.maximum_value_bytes) {
    return FailFastStep(op.orig_pc,
                        VmError(ErrorCode::TooLarge, "record field exceeds the VM value limit"),
                        step_instruction_count);
  }
  auto copied = SqlValueAccess::CopyBlob(dst, bv);
  if (!copied.has_value()) {
    return FailFastStep(op.orig_pc, std::move(copied.error()), step_instruction_count);
  }
  return true;
}

bool Vm::Impl::ExecFastCopyRecordBytes(const FastOp& op, std::uint64_t step_count, SqlValue& dst,
                                       const std::byte* data, std::size_t size_and_is_text) {
  const bool is_text = (size_and_is_text & 1U) != 0U;
  const std::size_t len = size_and_is_text >> 1U;
  const ByteView bytes{data, len};
  if (is_text) {
    if (SqlValueAccess::TryCopySmallText(dst, AsStringView(bytes))) [[likely]] {
      return true;
    }
  } else if (SqlValueAccess::TryCopySmallBlob(dst, bytes)) [[likely]] {
    return true;
  }
  Status copied = is_text ? SqlValueAccess::CopyText(dst, Utf8View{AsStringView(bytes)})
                          : SqlValueAccess::CopyBlob(dst, bytes);
  if (!copied.has_value()) {
    return FailFastStep(op.orig_pc, std::move(copied.error()), step_count);
  }
  return true;
}

bool Vm::Impl::ExecFastOrigDispatch(const FastOp& op, std::uint64_t step_count) {
  DispatchResult res = Dispatch(op.orig_pc, program_->instructions()[op.orig_pc]);
  RefreshActiveWriteSession();
  if (!res.has_value()) {
    return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
  }
  return true;
}

bool Vm::Impl::ExecFastPatchedBinary(const FastOp& op, std::uint64_t step_count) {
  BinaryInstruction patched =
      InstructionGet<BinaryInstruction>(program_->instructions()[op.orig_pc]);
  patched.left = RegisterId{op.a};
  patched.right = RegisterId{op.b};
  patched.output = RegisterId{op.c};
  DispatchResult res = Execute(op.orig_pc, patched);
  if (!res.has_value()) {
    return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
  }
  return true;
}

bool Vm::Impl::ExecFastPatchedUnary(const FastOp& op, std::uint64_t step_count) {
  UnaryInstruction patched = InstructionGet<UnaryInstruction>(program_->instructions()[op.orig_pc]);
  patched.input = RegisterId{op.a};
  patched.output = RegisterId{op.c};
  DispatchResult res = Execute(op.orig_pc, patched);
  if (!res.has_value()) {
    return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
  }
  return true;
}

bool Vm::Impl::ExecFastPatchedCompare(const FastOp& op, std::uint64_t step_count) {
  CompareInstruction patched =
      InstructionGet<CompareInstruction>(program_->instructions()[op.orig_pc]);
  patched.left = RegisterId{op.a};
  patched.right = RegisterId{op.b};
  patched.output = RegisterId{op.c};
  DispatchResult res = Execute(op.orig_pc, patched);
  if (!res.has_value()) {
    return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
  }
  if (!IsBuiltinCollationPtr(resolved_collations_[patched.collation.value()])) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    SyncExternalCursorInvalidation();
    RefreshActiveWriteSession();
  }
  return true;
}

bool Vm::Impl::ExecFastPatchedCompareJump(const FastOp& op, std::uint64_t step_count,
                                          bool jump_on_match, bool jump_on_null, bool& taken_out) {
  taken_out = false;
  CompareInstruction patched =
      InstructionGet<CompareInstruction>(program_->instructions()[op.orig_pc]);
  patched.left = RegisterId{op.a};
  patched.right = RegisterId{op.b};
  DispatchResult res = Execute(op.orig_pc, patched);
  if (!res.has_value()) {
    return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
  }
  if (!IsBuiltinCollationPtr(resolved_collations_[patched.collation.value()])) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    SyncExternalCursorInvalidation();
    RefreshActiveWriteSession();
  }
  const SqlValue& out_val = registers_[patched.output.value()];
  if (out_val.type() == SqlValueType::Null) {
    taken_out = jump_on_null;
  } else {
    taken_out = ((SqlValueAccess::Integer(out_val) != 0) == jump_on_match);
  }
  return true;
}

bool Vm::Impl::ExecFastPatchedCopyOrRealAffinity(const FastOp& op, std::uint64_t step_count) {
  if (op.op == vm_detail::FastOpCode::Copy) {
    const CopyInstruction patched{.input = RegisterId{op.a}, .output = RegisterId{op.c}};
    DispatchResult res = Execute(op.orig_pc, patched);
    if (!res.has_value()) {
      return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
    }
    return true;
  }
  const RealAffinityInstruction patched{.input = RegisterId{op.a}, .output = RegisterId{op.c}};
  DispatchResult res = Execute(op.orig_pc, patched);
  if (!res.has_value()) {
    return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
  }
  return true;
}

bool Vm::Impl::ExecFastReadFieldFallback(const FastOp& op, std::uint64_t step_count,
                                         bool any_peek_used) {
  DispatchResult res = Execute(
      op.orig_pc, InstructionGet<ReadFieldInstruction>(program_->instructions()[op.orig_pc]));
  if (!res.has_value()) {
    return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
  }
  if (any_peek_used) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  }
  SyncExternalCursorInvalidation();
  if ((op.flags & vm_detail::kFastOpFlagReadFieldRealAffinity) != 0U) {
    DispatchResult ra_res =
        Execute(op.orig_pc + 1U,
                RealAffinityInstruction{.input = RegisterId{op.c}, .output = RegisterId{op.c}});
    if (!ra_res.has_value()) {
      return FailFastStep(op.orig_pc + 1U, std::move(ra_res.error()), step_count);
    }
  }
  return true;
}

Vm::Impl::FastHandledOutcome Vm::Impl::ExecFastTryOpenOrNullRow(const FastOp& op,
                                                                std::uint64_t step_count) {
  const bool is_null_row = op.op == vm_detail::FastOpCode::NullRow;
  auto handled = is_null_row ? ExecFastNullRow(op) : ExecFastOpenRead(op);
  if (!handled.has_value()) {
    (void)FailFastStep(op.orig_pc, std::move(handled.error()), step_count);
    return FastHandledOutcome::Failed;
  }
  return *handled ? FastHandledOutcome::Handled : FastHandledOutcome::NeedFallback;
}

bool Vm::Impl::ExecFastOpenOrNullRowFallback(const FastOp& op, std::uint64_t step_count) {
  DispatchResult res = Dispatch(op.orig_pc, program_->instructions()[op.orig_pc]);
  RefreshActiveWriteSession();
  if (!res.has_value()) {
    return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
  }
  fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  SyncExternalCursorInvalidation();
  return true;
}

bool Vm::Impl::ExecFastFallbackOrig(const FastOp& op, std::uint64_t step_count, bool any_peek_used,
                                    bool& returned_step_out, VmStep& step_out) {
  returned_step_out = false;
  program_counter_ = op.orig_pc + 1U;
  const Instruction& orig = program_->instructions()[op.orig_pc];
  DispatchResult res = Dispatch(op.orig_pc, orig);
  RefreshActiveWriteSession();
  if (!res.has_value()) {
    return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
  }
  const auto orig_kind = static_cast<InstructionKind>(orig.index());
  if (!IsPureValueInstruction(orig_kind)) {
    if (any_peek_used ||
        (orig_kind != InstructionKind::ReadField && orig_kind != InstructionKind::ReadRowId)) {
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    }
    SyncExternalCursorInvalidation();
  }
  if (res->has_value()) {
    FlushInstructionCounters(step_count);
    step_out = **res;
    returned_step_out = true;
    return true;
  }
  if (program_counter_ <= op.orig_pc && interrupt_flag_ != nullptr &&
      interrupt_flag_->load(std::memory_order_relaxed)) [[unlikely]] {
    FlushInstructionCounters(step_count);
    return FailFast(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
  }
  return true;
}

}  // namespace modern_sqlite
