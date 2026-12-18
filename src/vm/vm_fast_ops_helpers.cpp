#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <new>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

#include "../format/record_codec_internal.hpp"
#include "../runtime/sql_value_access.hpp"
#include "vm_internal.hpp"
#include "vm_record_fast.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::CountSqliteUtf8Chars;
using vm_detail::DispatchResult;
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

Status Vm::Impl::ExecFastInsertTopN(const FastOp& op) {
  BoundedTopN& runtime = vm_detail::VerifiedOpen(top_ns_[op.a]);
  const std::span<const SqlValue> values{registers_.data() + op.b, op.c};
  std::array<std::byte, 256> stack_buffer{};
  auto encoded_size = EncodedRecordSize(values, record_options_);
  if (!encoded_size.has_value()) {
    return std::unexpected(std::move(encoded_size.error()));
  }
  if (encoded_size->value() <= stack_buffer.size()) {
    auto written = EncodeRecordInto(
        values, MutableByteView{stack_buffer}.first(encoded_size->value()), record_options_);
    if (!written.has_value()) {
      return std::unexpected(std::move(written.error()));
    }
    return runtime.InsertEncoded(ByteView{stack_buffer}.first(written->value()));
  }
  auto encoded = EncodeRecord(values, record_options_);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  return runtime.Insert(std::move(*encoded));
}

Result<bool> Vm::Impl::ExecFastCheckTopN(const FastOp& op) {
  BoundedTopN& runtime = vm_detail::VerifiedOpen(top_ns_[op.a]);
  const SqlValue* const regs = registers_.data();
  const SqlValue& k0 = regs[op.b];
  if (k0.type() == SqlValueType::Integer) {
    if (const auto thresh = runtime.TryGetInt64RejectThreshold(); thresh.has_value()) {
      const std::int64_t v = SqlValueAccess::Integer(k0);
      const bool rejected =
          thresh->descending
              ? (v < thresh->worst_key || (!thresh->multi_key && v == thresh->worst_key))
              : (v > thresh->worst_key || (!thresh->multi_key && v == thresh->worst_key));
      if (rejected) [[likely]] {
        return true;
      }
    }
  } else if (k0.type() == SqlValueType::Real) {
    if (const auto thresh = runtime.TryGetRealRejectThreshold(); thresh.has_value()) {
      const double v = SqlValueAccess::Real(k0);
      const bool rejected =
          thresh->descending
              ? (v < thresh->worst_key || (!thresh->multi_key && v == thresh->worst_key))
              : (v > thresh->worst_key || (!thresh->multi_key && v == thresh->worst_key));
      if (rejected) [[likely]] {
        return true;
      }
    }
  }
  const std::span<const SqlValue> key{regs + op.b, op.c};
  auto checked = runtime.CheckCandidateValues(key);
  if (!checked.has_value()) {
    return std::unexpected(std::move(checked.error()));
  }
  return *checked == TopNCheckResult::Rejected;
}

Status Vm::Impl::ExecFastInsertRelation(const FastOp& op, bool& duplicate_out) {
  duplicate_out = false;
  EphemeralRelation& runtime = Relation(RelationId{op.a});
  const std::span<const SqlValue> values{registers_.data() + op.b, op.c};
  InvalidateRelationBorrower(RelationId{op.a});
  if ((op.flags & vm_detail::kFastOpFlagRelMaterialized) != 0U) {
    auto appended = runtime.AppendRow(values);
    if (!appended.has_value()) {
      return appended;
    }
    return RecordRelationRowSubtypes(RelationId{op.a}, values);
  }
  if ((op.flags & vm_detail::kFastOpFlagRelQueue) != 0U) {
    return runtime.EnqueueRow(values);
  }
  const EphemeralInsertMode mode = (op.flags & vm_detail::kFastOpFlagRelReplace) != 0U
                                       ? EphemeralInsertMode::ReplaceExisting
                                       : EphemeralInsertMode::KeepExisting;
  auto inserted = runtime.InsertValues(values, mode);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  duplicate_out = (*inserted != EphemeralInsertResult::Inserted);
  return {};
}

// Returns 0 = jump to op.d (missing), 1 = jump to op.c (found), 2 = jump to orig null_target.
Result<std::uint8_t> Vm::Impl::ExecFastProbeRelationMembership(const FastOp& op) {
  EphemeralRelation& relation = Relation(RelationId{op.a});
  const SqlValue& key = registers_[op.b];
  if (key.type() == SqlValueType::Null) {
    if (relation.record_count() == 0U ||
        (op.flags & vm_detail::kFastOpFlagProbeRelSameNull) != 0U) {
      return std::uint8_t{0U};
    }
    return std::uint8_t{2U};
  }
  auto contained = relation.Contains(std::span<const SqlValue>{&key, 1U});
  if (!contained.has_value()) {
    return std::unexpected(std::move(contained.error()));
  }
  if (*contained) {
    return std::uint8_t{1U};
  }
  if ((op.flags & vm_detail::kFastOpFlagProbeRelSameNull) != 0U) {
    return std::uint8_t{0U};
  }
  auto has_null = relation.HasNullKey();
  if (!has_null.has_value()) {
    return std::unexpected(std::move(has_null.error()));
  }
  return *has_null ? std::uint8_t{2U} : std::uint8_t{0U};
}

Result<bool> Vm::Impl::ExecFastOpenRead(const FastOp& op) {
  RuntimeCursor& rt = cursors_[op.a];
  if ((op.flags & vm_detail::kFastOpFlagOpenReadRelation) != 0U) {
    if (rt.columns.prepared_field_count() == op.c && relations_[op.d].has_value()) {
      rt.ClearRecordCache();
      if (rt.column_cache.bytes) {
        rt.column_cache.bytes.reset();
      }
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
          rt.ClearRecordCache();
          if (rt.column_cache.bytes) {
            rt.column_cache.bytes.reset();
          }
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
        rt.ClearRecordCache();
        if (rt.column_cache.bytes) {
          rt.column_cache.bytes.reset();
        }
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
  const bool can_park = op.flags == 0U && write_cursors_.empty() && pager_ != nullptr &&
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
      if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
        rt.columns.Invalidate();
      }
      rt.row_bytes = local;
      rt.fast_rowid = rid;
      rt.column_cache_status = 0;
      rt.fast_row_counter = fast_row_epoch_;
      rt.has_fast_local_row = true;
      rt.has_fast_rowid = true;
      rt.fast_columns_ready = false;
      return true;
    }
    return false;
  }
  if (const auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage); mut != nullptr) {
    ByteView local{};
    std::int64_t rid = 0;
    if (mut->TryBorrowLocalPayload(local, &rid)) {
      if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
        rt.columns.Invalidate();
      }
      rt.row_bytes = local;
      rt.fast_rowid = rid;
      rt.column_cache_status = 0;
      rt.fast_row_counter = fast_row_epoch_;
      rt.has_fast_local_row = true;
      rt.has_fast_rowid = true;
      rt.fast_columns_ready = false;
      return true;
    }
    return false;
  }
  if (const auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
    ByteView local{};
    if (idx->TryBorrowLocalPayload(local)) {
      if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
        rt.columns.Invalidate();
      }
      rt.row_bytes = local;
      rt.column_cache_status = 0;
      rt.fast_row_counter = fast_row_epoch_;
      rt.has_fast_local_row = true;
      rt.has_fast_rowid = false;
      rt.fast_columns_ready = false;
      return true;
    }
    return false;
  }
  if (const auto* rel = std::get_if<RelationId>(&rt.storage);
      rel != nullptr && (rel->value() >= relation_subtypes_.size() ||
                         relation_subtypes_[rel->value()].subtypes.empty())) {
    ByteView local{};
    if (Relation(*rel).TryBorrowCurrentBytes(local)) {
      if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
        rt.columns.Invalidate();
      }
      rt.row_bytes = local;
      rt.column_cache_status = 0;
      rt.fast_row_counter = fast_row_epoch_;
      rt.has_fast_local_row = true;
      rt.has_fast_rowid = false;
      rt.fast_columns_ready = false;
      return true;
    }
  }
  return false;
}

// Returns 0 = continue (in range), 1 = ended (jump to op.d), 2 = fallback to Execute.
std::uint8_t Vm::Impl::ExecFastCheckIndexRange1(const FastOp& op,
                                                bool allow_format4_ints) noexcept {
  RuntimeCursor& rt = cursors_[op.a];
  if (rt.row_state != RuntimeCursor::RowState::Ordinary || !rt.has_fast_local_row ||
      rt.fast_row_counter != fast_row_epoch_) {
    return 2U;
  }
  const SqlValue& kv = registers_[op.b];
  const SqlValueType kt = kv.type();
  if (kt != SqlValueType::Integer && kt != SqlValueType::Real &&
      !(kt == SqlValueType::Text && (op.flags & vm_detail::kFastOpFlagIndexBin) != 0U)) {
    return 2U;
  }
  const FastRecordScalar col = TryReadInlineRecordField(rt.row_bytes, 0U, allow_format4_ints);
  bool compared = false;
  int cmp = 0;
  if (col.kind == FastRecordScalarKind::Integer && kt == SqlValueType::Integer) {
    const std::int64_t lv = col.integer_value;
    const std::int64_t rv = SqlValueAccess::Integer(kv);
    cmp = lv < rv ? -1 : (lv > rv ? 1 : 0);
    compared = true;
  } else if (col.kind == FastRecordScalarKind::Real && kt == SqlValueType::Real) {
    const double lv = col.real_value;
    const double rv = SqlValueAccess::Real(kv);
    cmp = lv < rv ? -1 : (lv > rv ? 1 : 0);
    compared = true;
  } else if (col.kind == FastRecordScalarKind::Text && kt == SqlValueType::Text) {
    const std::string_view lv = AsStringView(col.bytes_value);
    const std::string_view rv = SqlValueAccess::Text(kv).bytes();
    const int sc = lv.compare(rv);
    cmp = sc < 0 ? -1 : (sc > 0 ? 1 : 0);
    compared = true;
  }
  if (!compared) {
    return 2U;
  }
  if ((op.flags & vm_detail::kFastOpFlagIndexDesc) != 0U) {
    cmp = -cmp;
  }
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
  const auto mode =
      static_cast<IndexRangeEndMode>((static_cast<std::uint32_t>(op.flags) >> 1U) & 0x03U);
  bool ended = false;
  switch (mode) {
    case IndexRangeEndMode::Inclusive:
      ended = cmp > 0;
      break;
    case IndexRangeEndMode::Exclusive:
      ended = cmp >= 0;
      break;
    case IndexRangeEndMode::ReverseInclusive:
      ended = cmp < 0;
      break;
    case IndexRangeEndMode::ReverseExclusive:
      ended = cmp <= 0;
      break;
  }
  return ended ? 1U : 0U;
}

// Returns 0 = found (continue), 1 = missing (jump to op.d), 2 = fallback to Execute.
std::uint8_t Vm::Impl::ExecFastSeekIndex1(const FastOp& op, bool any_peek_used) {
  const SqlValue& key = registers_[op.b];
  if (key.type() != SqlValueType::Integer) {
    return 2U;
  }
  RuntimeCursor& rt = cursors_[op.a];
  if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
    rt.ClearRecordCache();
    if (rt.column_cache.bytes) {
      rt.column_cache.bytes.reset();
    }
    BtreeSeekLocalResult seek_res{};
    const bool is_le = (op.flags & vm_detail::kFastOpFlagSeekIndexLe) != 0U;
    const bool seek_ok = is_le
                             ? idx->TrySeekInt64LeLocalFast(SqlValueAccess::Integer(key), seek_res)
                             : idx->TrySeekInt64GeLocalFast(SqlValueAccess::Integer(key), seek_res);
    if (!seek_ok) {
      return 2U;
    }
    if (any_peek_used) {
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    }
    if (!seek_res.found) {
      return 1U;
    }
    if (seek_res.has_local) {
      rt.row_bytes = seek_res.local_payload;
      rt.fast_row_counter = fast_row_epoch_;
      rt.has_fast_local_row = true;
    }
    return 0U;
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

Status Vm::Impl::ExecFastReadHashJoinField(const FastOp& op) {
  SqlValue* const regs = registers_.data();
  const vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
  const SqlValue* val = rt.TryCurrentFieldFast(op.b);
  if (val == nullptr) {
    SqlValueAccess::SetNull(regs[op.c]);
    return {};
  }
  const SqlValueType vt = val->type();
  if (vt == SqlValueType::Integer) {
    if ((op.flags & vm_detail::kFastOpFlagReadFieldRealAffinity) != 0U) {
      SqlValueAccess::SetReal(regs[op.c], static_cast<double>(SqlValueAccess::Integer(*val)));
    } else {
      SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(*val));
      regs[op.c].set_subtype(val->subtype());
    }
    return {};
  }
  if (vt == SqlValueType::Real) {
    SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(*val));
    regs[op.c].set_subtype(val->subtype());
    return {};
  }
  if (vt == SqlValueType::Null && !val->has_pointer()) {
    SqlValueAccess::SetNull(regs[op.c]);
    regs[op.c].set_subtype(val->subtype());
    return {};
  }
  if (ValueByteSize(*val) > limits_.maximum_value_bytes) {
    return std::unexpected(
        VmError(ErrorCode::TooLarge, "hash-join field exceeds the VM value limit"));
  }
  if ((op.flags & vm_detail::kFastOpFlagReadFieldBorrow) != 0U && val->subtype() == 0U) {
    if (vt == SqlValueType::Text) {
      SqlValueAccess::BorrowEphemeralText(regs[op.c], SqlValueAccess::Text(*val).bytes());
      return {};
    }
    if (vt == SqlValueType::Blob) {
      SqlValueAccess::BorrowEphemeralBlob(regs[op.c], SqlValueAccess::Blob(*val));
      return {};
    }
  }
  return SqlValueAccess::Copy(regs[op.c], *val);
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

Vm::Impl::FastHandledOutcome Vm::Impl::ExecFastTryWriteOp(const FastOp& op, bool allow_format4_ints,
                                                          std::uint64_t step_count) {
  const auto fail_code = [&](ErrorCode code, const char* msg) -> FastHandledOutcome {
    (void)FailStepCode(op.orig_pc + 1U, code, step_count, msg);
    return FastHandledOutcome::Failed;
  };
  SqlValue* const regs = registers_.data();
  const WriteCursorDescriptor* const write_descs = program_->write_cursors().data();
  vm_detail::RuntimeWriteCursor* const wcurs = write_cursors_.data();
  switch (op.op) {
    case vm_detail::FastOpCode::OpenWrite: {
      const WriteCursorDescriptor& desc = write_descs[op.a];
      auto& rt = wcurs[op.a];
      if (desc.database_index == 0U && !desc.pending_root) {
        const PageNumber root_page(desc.root_page.value());
        const bool is_table = desc.storage == WriteCursorStorageKind::RowIdTable;
        if (is_table || rt.cached_index_info.has_value()) {
          if (active_write_session_ != nullptr &&
              active_write_session_->TryOpenFastWriteRoot(root_page, is_table, rt.fast_root))
              [[likely]] {
            rt.fast_open = true;
            return FastHandledOutcome::Handled;
          }
          if (active_write_session_ == nullptr && writer_ != nullptr &&
              writer_->TryOpenWriteRootFast(root_page, is_table)) {
            rt.fast_open = true;
            return FastHandledOutcome::Handled;
          }
        }
      }
      return FastHandledOutcome::NeedFallback;
    }
    case vm_detail::FastOpCode::CloseWrite: {
      auto& rt = wcurs[op.a];
      rt.fast_open = false;
      if (rt.index_refill.has_value()) {
        rt.index_refill.reset();
      }
      if (rt.table.has_value()) {
        rt.table.reset();
      }
      if (rt.index.has_value()) {
        rt.index.reset();
      }
      return FastHandledOutcome::Handled;
    }
    case vm_detail::FastOpCode::ResolveInsertRowId: {
      const SqlValue& in = regs[op.a];
      if (in.type() == SqlValueType::Integer) [[likely]] {
        SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(in));
        return FastHandledOutcome::Handled;
      }
      return FastHandledOutcome::NeedFallback;
    }
    case vm_detail::FastOpCode::BuildTableRecord: {
      const auto st = vm_detail::TryBuildSmallTableRecord(
          write_descs[op.a], regs + op.b, static_cast<TableRecordAffinityMode>(op.flags),
          allow_format4_ints, limits_.maximum_value_bytes, record_build_buffer_, regs[op.c]);
      if (st == vm_detail::FastBuildRecordStatus::Built) [[likely]] {
        return FastHandledOutcome::Handled;
      }
      if (st == vm_detail::FastBuildRecordStatus::NotNullViolation) {
        return fail_code(ErrorCode::Constraint, "NOT NULL constraint failed");
      }
      if (st == vm_detail::FastBuildRecordStatus::TooLarge) {
        return fail_code(ErrorCode::TooLarge, "encoded record exceeds value limit");
      }
      return FastHandledOutcome::NeedFallback;
    }
    case vm_detail::FastOpCode::CheckInsertRowId: {
      const SqlValue& rid = regs[op.b];
      if (rid.type() != SqlValueType::Integer) {
        return FastHandledOutcome::NeedFallback;
      }
      auto& runtime = wcurs[op.a];
      if (runtime.fast_open && active_write_session_ != nullptr) [[likely]] {
        bool found_fast = false;
        if (active_write_session_->TryContainsTableRowIdFast(
                runtime.fast_root, SqlValueAccess::Integer(rid), found_fast)) {
          if (found_fast) {
            return fail_code(ErrorCode::Constraint, "UNIQUE constraint failed");
          }
          return FastHandledOutcome::Handled;
        }
      } else if (runtime.fast_open && writer_ != nullptr) {
        const PageNumber root_page(write_descs[op.a].root_page.value());
        bool found_fast = false;
        if (writer_->TryContainsTableRowIdFast(root_page, SqlValueAccess::Integer(rid),
                                               found_fast)) {
          if (found_fast) {
            return fail_code(ErrorCode::Constraint, "UNIQUE constraint failed");
          }
          return FastHandledOutcome::Handled;
        }
      } else if (runtime.table.has_value()) {
        bool found_fast = false;
        if (runtime.table->TryContainsRowIdFast(SqlValueAccess::Integer(rid), found_fast)) {
          if (found_fast) {
            return fail_code(ErrorCode::Constraint, "UNIQUE constraint failed");
          }
          return FastHandledOutcome::Handled;
        }
      }
      return FastHandledOutcome::NeedFallback;
    }
    case vm_detail::FastOpCode::InsertTable: {
      auto& rt = wcurs[op.a];
      const SqlValue& rid_reg = regs[op.b];
      const SqlValue& rec_reg = regs[op.c];
      if (rid_reg.type() != SqlValueType::Integer || rec_reg.type() != SqlValueType::Blob) {
        return FastHandledOutcome::NeedFallback;
      }
      const std::int64_t rid_val = SqlValueAccess::Integer(rid_reg);
      const ByteView rec_val = SqlValueAccess::Blob(rec_reg);
      const WriteCursorDescriptor& desc = write_descs[op.a];
      const bool inserted_fast =
          (rt.fast_open && active_write_session_ != nullptr &&
           active_write_session_->TryInsertTableRightmostFast(rt.fast_root, rid_val, rec_val)) ||
          (rt.fast_open && active_write_session_ == nullptr && writer_ != nullptr &&
           writer_->TryInsertTableRightmostFast(PageNumber(desc.root_page.value()), rid_val,
                                                rec_val)) ||
          (rt.table.has_value() && rt.table->TryInsertRightmostFast(rid_val, rec_val));
      if (!inserted_fast) {
        return FastHandledOutcome::NeedFallback;
      }
      ++column_write_counter_;
      if (program_->mutation_result().publishes_changes) {
        if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
          return fail_code(ErrorCode::TooLarge, "VM change count is exhausted");
        }
        ++change_count_;
      }
      if (program_->mutation_result().publishes_last_insert_rowid) {
        last_insert_rowid_event_ = rid_val;
      }
      if (desc.emits_update_hook) {
        NotifyUpdateHook(18, rid_val);
        RefreshActiveWriteSession();
      }
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
      if (!cursors_.empty()) {
        SyncExternalCursorInvalidation();
      }
      return FastHandledOutcome::Handled;
    }
    case vm_detail::FastOpCode::UpdateTable: {
      auto& rt = wcurs[op.a];
      const SqlValue& old_reg = regs[op.b];
      const SqlValue& new_reg = regs[op.d];
      const SqlValue& rec_reg = regs[op.c];
      if (!((rt.fast_open && (active_write_session_ != nullptr || writer_ != nullptr)) ||
            rt.table.has_value()) ||
          old_reg.type() != SqlValueType::Integer || new_reg.type() != SqlValueType::Integer ||
          rec_reg.type() != SqlValueType::Blob) {
        return FastHandledOutcome::NeedFallback;
      }
      const std::int64_t old_id = SqlValueAccess::Integer(old_reg);
      if (SqlValueAccess::Integer(new_reg) != old_id) {
        return FastHandledOutcome::NeedFallback;
      }
      const WriteCursorDescriptor& desc = write_descs[op.a];
      const PageNumber root_page(desc.root_page.value());
      const std::optional<TableLeafHint> leaf_hint =
          desc.database_index == 0U ? TryMatchTableLeafHint(root_page, old_id) : std::nullopt;
      const ByteView rec_val = SqlValueAccess::Blob(rec_reg);
      const bool ok =
          (rt.fast_open && active_write_session_ != nullptr)
              ? active_write_session_->TryUpdateTableInPlaceFast(rt.fast_root, old_id, rec_val,
                                                                 leaf_hint)
              : ((rt.fast_open && writer_ != nullptr)
                     ? writer_->TryUpdateTableInPlaceFast(root_page, old_id, rec_val, leaf_hint)
                     : (rt.table.has_value() &&
                        rt.table->TryUpdateExistingInPlaceFast(old_id, rec_val, leaf_hint)));
      if (!ok) {
        return FastHandledOutcome::NeedFallback;
      }
      ++column_write_counter_;
      if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
        return fail_code(ErrorCode::TooLarge, "VM change count is exhausted");
      }
      ++change_count_;
      if (desc.emits_update_hook) {
        NotifyUpdateHook(23, old_id);
        RefreshActiveWriteSession();
      }
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
      if (!cursors_.empty()) {
        SyncExternalCursorInvalidation();
      }
      return FastHandledOutcome::Handled;
    }
    case vm_detail::FastOpCode::UpdateCurrentTable: {
      RuntimeCursor& rt = cursors_[op.a];
      const SqlValue& rec_reg = regs[op.b];
      if (rec_reg.type() == SqlValueType::Blob &&
          (update_hook_ == nullptr || update_hook_->callback == nullptr)) {
        if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage);
            mut != nullptr && mut->TryReplaceCurrentFast(SqlValueAccess::Blob(rec_reg))) {
          rt.ClearRecordCache();
          ++column_write_counter_;
          if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
            return fail_code(ErrorCode::TooLarge, "VM change count is exhausted");
          }
          ++change_count_;
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
          return FastHandledOutcome::Handled;
        }
      }
      return FastHandledOutcome::NeedFallback;
    }
    case vm_detail::FastOpCode::DeleteTable: {
      auto& rt = wcurs[op.a];
      const SqlValue& rid_reg = regs[op.b];
      if (!((rt.fast_open && (active_write_session_ != nullptr || writer_ != nullptr)) ||
            rt.table.has_value()) ||
          rid_reg.type() != SqlValueType::Integer) {
        return FastHandledOutcome::NeedFallback;
      }
      const WriteCursorDescriptor& desc = write_descs[op.a];
      const PageNumber root_page(desc.root_page.value());
      const std::int64_t rid = SqlValueAccess::Integer(rid_reg);
      const std::optional<TableLeafHint> leaf_hint =
          desc.database_index == 0U ? TryMatchTableLeafHint(root_page, rid) : std::nullopt;
      bool deleted = false;
      const bool ok =
          (rt.fast_open && active_write_session_ != nullptr)
              ? active_write_session_->TryDeleteTableFast(rt.fast_root, rid, deleted, leaf_hint)
              : ((rt.fast_open && writer_ != nullptr)
                     ? writer_->TryDeleteTableFast(root_page, rid, deleted, leaf_hint)
                     : (rt.table.has_value() && rt.table->TryDeleteFast(rid, deleted, leaf_hint)));
      if (!ok) {
        return FastHandledOutcome::NeedFallback;
      }
      if (deleted) {
        ++column_write_counter_;
        if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
          return fail_code(ErrorCode::TooLarge, "VM change count is exhausted");
        }
        ++change_count_;
        if (desc.emits_update_hook) {
          NotifyUpdateHook(9, rid);
          RefreshActiveWriteSession();
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        if (!cursors_.empty()) {
          SyncExternalCursorInvalidation();
        }
      }
      return FastHandledOutcome::Handled;
    }
    case vm_detail::FastOpCode::InsertIndex:
    case vm_detail::FastOpCode::DeleteIndex: {
      auto& rt = wcurs[op.a];
      if (!((rt.fast_open && (active_write_session_ != nullptr || writer_ != nullptr) &&
             rt.cached_index_info.has_value()) ||
            rt.index.has_value())) {
        return FastHandledOutcome::NeedFallback;
      }
      const WriteCursorDescriptor& desc = write_descs[op.a];
      const std::span<const SqlValue> values{regs + op.b, op.c};
      IndexFastMutationStatus fast = IndexFastMutationStatus::Fallback;
      if (op.op == vm_detail::FastOpCode::InsertIndex) {
        const std::optional<std::size_t> unique_key_count =
            desc.unique ? std::optional<std::size_t>{desc.key_term_count} : std::nullopt;
        fast =
            (rt.fast_open && active_write_session_ != nullptr && rt.cached_index_info.has_value())
                ? active_write_session_->TryInsertIndexFast(rt.fast_root, values,
                                                            *rt.cached_index_info, unique_key_count)
                : ((rt.fast_open && writer_ != nullptr && rt.cached_index_info.has_value())
                       ? writer_->TryInsertIndexFast(PageNumber(desc.root_page.value()), values,
                                                     *rt.cached_index_info, unique_key_count)
                       : (rt.index.has_value() ? rt.index->TryInsertFast(values, unique_key_count)
                                               : IndexFastMutationStatus::Fallback));
        if (fast == IndexFastMutationStatus::Duplicate) {
          return fail_code(ErrorCode::Constraint, "UNIQUE constraint failed");
        }
      } else {
        fast =
            (rt.fast_open && active_write_session_ != nullptr && rt.cached_index_info.has_value())
                ? active_write_session_->TryDeleteIndexFast(rt.fast_root, values,
                                                            *rt.cached_index_info)
                : ((rt.fast_open && writer_ != nullptr && rt.cached_index_info.has_value())
                       ? writer_->TryDeleteIndexFast(PageNumber(desc.root_page.value()), values,
                                                     *rt.cached_index_info)
                       : (rt.index.has_value() ? rt.index->TryDeleteFast(values)
                                               : IndexFastMutationStatus::Fallback));
        if (fast == IndexFastMutationStatus::NotFound) {
          return fail_code(ErrorCode::Corruption, "old index key does not exist");
        }
      }
      if (fast == IndexFastMutationStatus::Done) {
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        if (!cursors_.empty()) {
          SyncExternalCursorInvalidation();
        }
        return FastHandledOutcome::Handled;
      }
      return FastHandledOutcome::NeedFallback;
    }
    default:
      return FastHandledOutcome::NeedFallback;
  }
}

Vm::Impl::FastJumpWriteOutcome Vm::Impl::ExecFastJumpWriteAndFallback(const FastOp& op,
                                                                      std::uint64_t step_count) {
  if (op.op == vm_detail::FastOpCode::CheckRowIdExists) {
    const SqlValue& rid_reg = registers_.data()[op.b];
    auto& rt = write_cursors_.data()[op.a];
    if (((rt.fast_open && (active_write_session_ != nullptr || writer_ != nullptr)) ||
         rt.table.has_value()) &&
        rid_reg.type() == SqlValueType::Integer) [[likely]] {
      const std::int64_t rid = SqlValueAccess::Integer(rid_reg);
      const WriteCursorDescriptor& desc = program_->write_cursors().data()[op.a];
      const PageNumber root_page(desc.root_page.value());
      bool found = false;
      TableLeafHint found_hint{};
      const bool ok =
          (rt.fast_open && active_write_session_ != nullptr)
              ? active_write_session_->TryContainsTableRowIdFast(rt.fast_root, rid, found,
                                                                 &found_hint)
              : ((rt.fast_open && writer_ != nullptr)
                     ? writer_->TryContainsTableRowIdFast(root_page, rid, found, &found_hint)
                     : (rt.table.has_value() &&
                        rt.table->TryContainsRowIdFast(rid, found, &found_hint)));
      if (ok) [[likely]] {
        if (!found) {
          return FastJumpWriteOutcome::Jumped;
        }
        if (desc.database_index == 0U) {
          RecordTableLeafHint(root_page, found_hint, rid);
        }
        return FastJumpWriteOutcome::Continued;
      }
    }
  } else {
    RuntimeCursor& rt = cursors_[op.a];
    if (update_hook_ == nullptr || update_hook_->callback == nullptr) {
      if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage); mut != nullptr) {
        bool has_next = false;
        if (mut->TryDeleteAndNextFast(has_next)) {
          rt.ClearRecordCache();
          ++column_write_counter_;
          if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
            (void)FailStepCode(op.orig_pc + 1U, ErrorCode::TooLarge, step_count,
                               "VM change count is exhausted");
            return FastJumpWriteOutcome::Failed;
          }
          ++change_count_;
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          SyncExternalCursorInvalidation();
          return has_next ? FastJumpWriteOutcome::Continued : FastJumpWriteOutcome::Jumped;
        }
      }
    }
  }
  program_counter_ = op.orig_pc + 1U;
  DispatchResult fb = Dispatch(op.orig_pc, program_->instructions()[op.orig_pc]);
  RefreshActiveWriteSession();
  if (!fb.has_value()) {
    (void)FailFastStep(op.orig_pc, std::move(fb.error()), step_count);
    return FastJumpWriteOutcome::Failed;
  }
  fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  SyncExternalCursorInvalidation();
  return FastJumpWriteOutcome::ReloadPc;
}

bool Vm::Impl::FailFastStep(std::uint32_t orig_pc, Error&& error,
                            std::uint64_t step_count) noexcept {
  program_counter_ = orig_pc + 1U;
  if (step_count != 0U) {
    constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
    if (step_count >= kMaxU64 - executed_instruction_count_) {
      executed_instruction_count_ = kMaxU64;
    } else {
      executed_instruction_count_ += step_count;
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::VmInstructions, step_count);
  }
  return FailFast(std::move(error));
}

bool Vm::Impl::FailStepCode(std::uint32_t next_pc, ErrorCode code, std::uint64_t step_count,
                            const char* message) {
  program_counter_ = next_pc;
  if (step_count != 0U) {
    constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
    if (step_count >= kMaxU64 - executed_instruction_count_) {
      executed_instruction_count_ = kMaxU64;
    } else {
      executed_instruction_count_ += step_count;
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::VmInstructions, step_count);
  }
  return FailFast(VmError(code, message));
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

bool Vm::Impl::ExecFastCopyTextOrBlob(SqlValue& dst, ByteView bytes, bool is_text,
                                      FastStepLoc loc) {
  Status copied = is_text
                      ? SqlValueAccess::CopyText(
                            dst, Utf8View{std::string_view{
                                     reinterpret_cast<const char*>(bytes.data()), bytes.size()}})
                      : SqlValueAccess::CopyBlob(dst, bytes);
  if (!copied.has_value()) {
    return FailFastStep(loc.orig_pc, std::move(copied.error()), loc.step_count);
  }
  return true;
}

bool Vm::Impl::ExecFastStepHashGroupSlow(const FastOp& op, std::uint64_t step_count) {
  vm_detail::RuntimeHashGroup& rt = vm_detail::VerifiedOpen(hash_groups_[op.a]);
  const std::span<const SqlValue> vals =
      op.c == 0U ? std::span<const SqlValue>{}
                 : std::span<const SqlValue>{registers_.data() + op.b, op.c};
  Status stepped = rt.Step(vals, [this]() { return EnsureStatementTemporaryStorage(); });
  if (!stepped.has_value()) {
    return FailFastStep(op.orig_pc, std::move(stepped.error()), step_count);
  }
  if (op.flags == 0U) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    SyncExternalCursorInvalidation();
    RefreshActiveWriteSession();
  }
  return true;
}

bool Vm::Impl::ExecFastBuildHashJoin(const FastOp& op, std::uint64_t step_count) {
  vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
  const std::span<const SqlValue> vals =
      op.c == 0U ? std::span<const SqlValue>{}
                 : std::span<const SqlValue>{registers_.data() + op.b, op.c};
  const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
  const bool check_ov = hash_join_configs_[op.a].check_deferred_overflow;
  const bool row_ov = check_ov && deferred_sum_overflow_;
  if (check_ov) {
    deferred_sum_overflow_ = false;
  }
  auto built = rt.Build(vals, [this]() { return EnsureStatementTemporaryStorage(); }, row_ov);
  if (!built.has_value()) {
    return FailFastStep(op.orig_pc, std::move(built.error()), step_count);
  }
  if (!pure_hj) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    SyncExternalCursorInvalidation();
    RefreshActiveWriteSession();
  }
  return true;
}

bool Vm::Impl::ExecFastProbeHashJoinSlow(const FastOp& op, std::uint64_t step_count,
                                         bool& matched_out) {
  vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
  const std::span<const SqlValue> keys =
      op.c == 0U ? std::span<const SqlValue>{}
                 : std::span<const SqlValue>{registers_.data() + op.b, op.c};
  const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
  auto probed = rt.Probe(keys);
  if (!probed.has_value()) {
    return FailFastStep(op.orig_pc, std::move(probed.error()), step_count);
  }
  if (!pure_hj) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    SyncExternalCursorInvalidation();
    RefreshActiveWriteSession();
  }
  if (*probed && rt.current_row_overflowed()) [[unlikely]] {
    return FailFastStep(op.orig_pc, Error::Create(ErrorCode::Generic, "integer overflow"),
                        step_count);
  }
  matched_out = *probed;
  return true;
}

bool Vm::Impl::ExecFastNextHashJoinSlow(const FastOp& op, std::uint64_t step_count,
                                        bool& matched_out) {
  vm_detail::RuntimeHashJoin& rt = vm_detail::VerifiedOpen(hash_joins_[op.a]);
  const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
  auto advanced = rt.Next();
  if (!advanced.has_value()) {
    return FailFastStep(op.orig_pc, std::move(advanced.error()), step_count);
  }
  if (!pure_hj) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    SyncExternalCursorInvalidation();
    RefreshActiveWriteSession();
  }
  matched_out = *advanced;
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

bool Vm::Impl::ExecFastInsertSorterSlow(const FastOp& op, std::uint64_t step_count,
                                        RecordSorter& runtime, std::span<const SqlValue> values) {
  Status inserted = runtime.Insert(values);
  if (!inserted.has_value()) {
    return FailFastStep(op.orig_pc, std::move(inserted.error()), step_count);
  }
  return true;
}

bool Vm::Impl::ExecFastWriteFallback(const FastOp& op, std::uint64_t step_count) {
  program_counter_ = op.orig_pc + 1U;
  DispatchResult fb = Dispatch(op.orig_pc, program_->instructions()[op.orig_pc]);
  RefreshActiveWriteSession();
  if (!fb.has_value()) {
    return FailFastStep(op.orig_pc, std::move(fb.error()), step_count);
  }
  fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  SyncExternalCursorInvalidation();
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

bool Vm::Impl::ExecFastColdRelationOp(const FastOp& op, std::uint64_t step_count,
                                      bool& jumped_out) {
  jumped_out = false;
  SqlValue* const regs = registers_.data();
  switch (op.op) {
    case vm_detail::FastOpCode::DeleteRelation: {
      auto erased = Relation(RelationId{op.a}).EraseValues({regs + op.b, op.c});
      if (!erased.has_value()) {
        return FailFastStep(op.orig_pc, std::move(erased.error()), step_count);
      }
      if ((op.flags & vm_detail::kFastOpFlagRelPure) == 0U) {
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        RefreshActiveWriteSession();
      }
      return true;
    }
    case vm_detail::FastOpCode::PopRelation: {
      auto popped = Relation(RelationId{op.a}).PopFirst(std::span<SqlValue>{regs + op.b, op.c});
      if (!popped.has_value()) {
        return FailFastStep(op.orig_pc, std::move(popped.error()), step_count);
      }
      jumped_out = !*popped;
      return true;
    }
    case vm_detail::FastOpCode::SealRelation: {
      InvalidateRelationBorrower(RelationId{op.a});
      auto sealed = Relation(RelationId{op.a}).SealForLookup();
      if (!sealed.has_value()) {
        return FailFastStep(op.orig_pc, std::move(sealed.error()), step_count);
      }
      RefreshActiveWriteSession();
      return true;
    }
    case vm_detail::FastOpCode::ResetRelation: {
      InvalidateRelationBorrower(RelationId{op.a});
      auto reset = Relation(RelationId{op.a}).Reset();
      if (!reset.has_value()) {
        return FailFastStep(op.orig_pc, std::move(reset.error()), step_count);
      }
      ClearRelationSubtypes(RelationId{op.a});
      return true;
    }
    case vm_detail::FastOpCode::ContainsRelation: {
      auto contained = Relation(RelationId{op.a}).ContainsValues({regs + op.b, op.c});
      if (!contained.has_value()) {
        return FailFastStep(op.orig_pc, std::move(contained.error()), step_count);
      }
      if ((op.flags & vm_detail::kFastOpFlagRelPure) == 0U) {
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        RefreshActiveWriteSession();
      }
      jumped_out = *contained;
      return true;
    }
    case vm_detail::FastOpCode::CheckRelationMembership: {
      DispatchResult res =
          Execute(op.orig_pc, OpenRelationInstruction{.relation = RelationId{op.a}});
      if (!res.has_value()) {
        return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
      }
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
      SyncExternalCursorInvalidation();
      RefreshActiveWriteSession();
      return true;
    }
    default:
      return false;
  }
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
  const auto flush_steps = [&]() noexcept {
    if (step_count != 0U) {
      constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
      if (step_count >= kMaxU64 - executed_instruction_count_) {
        executed_instruction_count_ = kMaxU64;
      } else {
        executed_instruction_count_ += step_count;
      }
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::VmInstructions, step_count);
    }
  };
  if (res->has_value()) {
    flush_steps();
    step_out = **res;
    returned_step_out = true;
    return true;
  }
  if (program_counter_ <= op.orig_pc && interrupt_flag_ != nullptr &&
      interrupt_flag_->load(std::memory_order_relaxed)) [[unlikely]] {
    flush_steps();
    return FailFast(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
  }
  return true;
}

}  // namespace modern_sqlite
