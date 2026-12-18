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

bool Vm::Impl::TryBuildFastOpsSafe() noexcept {
  fast_ops_attempted_ = true;
  try {
    BuildFastOps();
    return true;
  } catch (const std::bad_alloc&) {
    fast_ops_.ops.clear();
    fast_ops_.orig_to_fast_pc.clear();
    fast_ops_.hoisted_constants.clear();
    return false;
  }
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

Vm::Impl::FastHandledOutcome Vm::Impl::ExecStepOpenRead(const OpenReadCursorInstruction& op,
                                                        std::uint32_t next_pc,
                                                        std::uint64_t step_count) {
  const ReadCursorDescriptor& desc = program_->cursor(op.cursor);
  if (desc.database_index == 0U && desc.storage == CursorStorageKind::RowIdTable) {
    RuntimeCursor& rt = cursors_[op.cursor.value()];
    if (rt.peek_single_row_eligible) {
      auto opened = TryOpenPeekSingleRowCursor(op.cursor);
      if (!opened.has_value()) {
        static_cast<void>(FailFastStep(next_pc - 1U, std::move(opened.error()), step_count));
        return FastHandledOutcome::Failed;
      }
      if (*opened) {
        return FastHandledOutcome::Handled;
      }
    }
    const bool has_inline_tbl =
        rt.closed_reusable && std::holds_alternative<TableBtreeCursor>(rt.storage);
    if (has_inline_tbl || recycled_table_cursor_.has_value()) {
      rt.row_state = RuntimeCursor::RowState::Ordinary;
      rt.row_bytes = {};
      rt.column_cache_status = 0;
      rt.fast_row_counter = 0;
      rt.has_fast_local_row = false;
      rt.has_fast_rowid = false;
      rt.fast_columns_ready = false;
      rt.has_deferred_peek_rowid = false;
      if (rt.column_cache.bytes) {
        rt.column_cache.bytes.reset();
      }
      const PageNumber root_page(desc.root_page.value());
      if (has_inline_tbl) {
        auto& tbl = std::get<TableBtreeCursor>(rt.storage);
        if (!tbl.TryReopenFast(*database_, root_page)) {
          auto reopened = tbl.Reopen(*database_, root_page);
          if (!reopened.has_value()) {
            static_cast<void>(FailFastStep(next_pc - 1U, std::move(reopened.error()), step_count));
            return FastHandledOutcome::Failed;
          }
        }
        rt.closed_reusable = false;
      } else {
        if (!recycled_table_cursor_->TryReopenFast(*database_, root_page)) {
          auto reopened = recycled_table_cursor_->Reopen(*database_, root_page);
          if (!reopened.has_value()) {
            static_cast<void>(FailFastStep(next_pc - 1U, std::move(reopened.error()), step_count));
            return FastHandledOutcome::Failed;
          }
        }
        rt.storage = std::move(*recycled_table_cursor_);
        recycled_table_cursor_.reset();
        rt.closed_reusable = false;
      }
      if (rt.columns.prepared_field_count() != desc.record_field_count) {
        auto prepared = rt.columns.Prepare(desc.record_field_count);
        if (!prepared.has_value()) {
          static_cast<void>(FailFastStep(next_pc - 1U, std::move(prepared.error()), step_count));
          return FastHandledOutcome::Failed;
        }
      }
      return FastHandledOutcome::Handled;
    }
  } else if (desc.database_index == 0U && desc.storage == CursorStorageKind::Index) {
    RuntimeCursor& rt = cursors_[op.cursor.value()];
    const bool has_inline_idx =
        rt.closed_reusable && std::holds_alternative<IndexBtreeCursor>(rt.storage);
    if (has_inline_idx || recycled_index_cursor_.has_value()) {
      rt.row_state = RuntimeCursor::RowState::Ordinary;
      rt.row_bytes = {};
      rt.column_cache_status = 0;
      rt.fast_row_counter = 0;
      rt.has_fast_local_row = false;
      rt.has_fast_rowid = false;
      rt.fast_columns_ready = false;
      rt.has_deferred_peek_rowid = false;
      if (rt.column_cache.bytes) {
        rt.column_cache.bytes.reset();
      }
      const PageNumber root_page(desc.root_page.value());
      if (has_inline_idx) {
        auto& idx = std::get<IndexBtreeCursor>(rt.storage);
        if (!idx.TryReopenFast(*database_, root_page)) {
          auto reopened = idx.Reopen(*database_, root_page);
          if (!reopened.has_value()) {
            static_cast<void>(FailFastStep(next_pc - 1U, std::move(reopened.error()), step_count));
            return FastHandledOutcome::Failed;
          }
        }
        rt.closed_reusable = false;
      } else {
        auto info = RuntimeIndexInfo(desc.index_columns, desc.index_key_field_count);
        if (!info.has_value()) {
          static_cast<void>(FailFastStep(next_pc - 1U, std::move(info.error()), step_count));
          return FastHandledOutcome::Failed;
        }
        if (!recycled_index_cursor_->TryReopenFast(*database_, root_page, *info)) {
          auto reopened = recycled_index_cursor_->Reopen(*database_, root_page, std::move(*info));
          if (!reopened.has_value()) {
            static_cast<void>(FailFastStep(next_pc - 1U, std::move(reopened.error()), step_count));
            return FastHandledOutcome::Failed;
          }
        }
        rt.storage = std::move(*recycled_index_cursor_);
        recycled_index_cursor_.reset();
        rt.closed_reusable = false;
      }
      if (rt.columns.prepared_field_count() != desc.record_field_count) {
        auto prepared = rt.columns.Prepare(desc.record_field_count);
        if (!prepared.has_value()) {
          static_cast<void>(FailFastStep(next_pc - 1U, std::move(prepared.error()), step_count));
          return FastHandledOutcome::Failed;
        }
      }
      return FastHandledOutcome::Handled;
    }
  }
  return FastHandledOutcome::NeedFallback;
}

bool Vm::Impl::ExecStepDispatchFallback(std::uint32_t next_pc, std::uint64_t step_count,
                                        const Instruction& instruction, InstructionKind kind,
                                        bool& returned_step_out, VmStep& step_out) {
  returned_step_out = false;
  program_counter_ = next_pc;
  DispatchResult result = Dispatch(next_pc - 1U, instruction);
  RefreshActiveWriteSession();
  if (!result.has_value()) {
    return FailFastStep(next_pc - 1U, std::move(result.error()), step_count);
  }
  if (!IsPureValueInstruction(kind)) {
    if ((kind != InstructionKind::ReadField && kind != InstructionKind::ReadRowId) ||
        peek_single_row_active_count_ != 0U) {
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    }
    SyncExternalCursorInvalidation();
  }
  if (result->has_value()) {
    if (step_count != 0U) {
      constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
      if (step_count >= kMaxU64 - executed_instruction_count_) {
        executed_instruction_count_ = kMaxU64;
      } else {
        executed_instruction_count_ += step_count;
      }
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::VmInstructions, step_count);
    }
    step_out = **result;
    returned_step_out = true;
    return true;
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

namespace vm_detail {
namespace {
constexpr std::uint16_t kMaxFastId = 65534U;
}  // namespace

// Exhaustive jump-target / basic-block-boundary collector.
void MarkBasicBlockLeaders(const Instruction& ins, std::uint32_t pc, std::size_t insn_count,
                           std::span<InsnPass1> insn_info) noexcept {
  const auto mark = [&](InstructionAddress target) noexcept {
    if (target.value() < insn_count) {
      insn_info[target.value()].is_leader = 1U;
    }
  };
  const auto mark_next = [&]() noexcept {
    if (static_cast<std::size_t>(pc) + 1U < insn_count) {
      insn_info[pc + 1U].is_leader = 1U;
    }
  };

  DispatchInstruction(ins, [&]<typename Op>(const Op& op) noexcept {
    if constexpr (std::is_same_v<Op, JumpInstruction> || std::is_same_v<Op, JumpIfInstruction>) {
      mark(op.target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, OnceInstruction>) {
      mark(op.already_seen_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, RewindInstruction> ||
                         std::is_same_v<Op, LastInstruction> ||
                         std::is_same_v<Op, RewindRowIdListInstruction> ||
                         std::is_same_v<Op, RewindSorterInstruction> ||
                         std::is_same_v<Op, RewindTopNInstruction> ||
                         std::is_same_v<Op, RewindHashGroupInstruction> ||
                         std::is_same_v<Op, RewindRelationInstruction> ||
                         std::is_same_v<Op, PopRelationInstruction> ||
                         std::is_same_v<Op, FilterVirtualCursorInstruction>) {
      mark(op.empty_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, NextInstruction> ||
                         std::is_same_v<Op, NextRowIdListInstruction> ||
                         std::is_same_v<Op, NextSorterInstruction> ||
                         std::is_same_v<Op, NextTopNInstruction> ||
                         std::is_same_v<Op, NextHashGroupInstruction> ||
                         std::is_same_v<Op, NextHashJoinInstruction> ||
                         std::is_same_v<Op, NextRelationInstruction> ||
                         std::is_same_v<Op, NextRelationPrefixInstruction>) {
      mark(op.next_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, PreviousInstruction>) {
      mark(op.previous_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction> ||
                         std::is_same_v<Op, SeekIndexInstruction> ||
                         std::is_same_v<Op, ProbeHashJoinInstruction> ||
                         std::is_same_v<Op, SeekRelationPrefixInstruction>) {
      mark(op.missing_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckIndexRangeInstruction>) {
      mark(op.end_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckTopNInstruction>) {
      mark(op.rejected_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, InsertRelationInstruction>) {
      mark(op.duplicate_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, ContainsRelationInstruction>) {
      mark(op.found_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckRelationLookupInstruction> ||
                         std::is_same_v<Op, CheckHashJoinInstruction>) {
      mark(op.ready_target);
      mark(op.empty_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckRelationMembershipInstruction>) {
      mark(op.ready_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, ProbeRelationMembershipInstruction>) {
      mark(op.found_target);
      mark(op.missing_target);
      mark(op.null_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, DeleteCurrentTableInstruction> ||
                         std::is_same_v<Op, ResumeCoroutineInstruction>) {
      mark(op.exhausted_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckRowIdExistsInstruction>) {
      mark(op.not_found_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, FindUniqueIndexConflictInstruction>) {
      mark(op.no_conflict_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, ResultRowInstruction> ||
                         std::is_same_v<Op, HaltInstruction> ||
                         std::is_same_v<Op, HaltConstraintInstruction> ||
                         std::is_same_v<Op, RaiseInstruction> ||
                         std::is_same_v<Op, CallSubroutineInstruction> ||
                         std::is_same_v<Op, ReturnSubroutineInstruction> ||
                         std::is_same_v<Op, YieldCoroutineInstruction> ||
                         std::is_same_v<Op, EndCoroutineInstruction>) {
      mark_next();
    } else {
      // Non-branching instruction: no jump target.
      (void)op;
    }
  });
}

// Exhaustively record every register write and read across all Instruction variants so that
// constant hoisting (write_count == 1), basic-block ReadField CSE, and ephemeral cursor-row
// borrowing are provably sound.
void AnalyzeInstructionRegisters(const BytecodeProgram& program, const Instruction& ins,
                                 InstructionLocation loc,
                                 std::span<const std::uint32_t> resolved_call_slots,
                                 std::span<const ResolvedCall> resolved_calls,
                                 std::span<const Collation* const> resolved_collations,
                                 std::span<const vm_detail::ResolvedHashGroupConfig> hash_groups,
                                 std::span<const vm_detail::ResolvedHashJoinConfig> hash_joins,
                                 std::span<RegPass1> out) noexcept {
  const std::uint32_t pc = loc.pc;
  const std::uint32_t bb = loc.bb;
  const auto note_write = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      ++out[r].write_count;
      out[r].def_bb = bb;
    }
  };
  const auto note_write_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      note_write(RegisterId{first.value() + i});
    }
  };
  const auto note_native_read = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      RegPass1& entry = out[r];
      ++entry.read_count;
      if (bb < entry.min_read_bb) {
        entry.min_read_bb = bb;
      }
      if (bb > entry.max_read_bb) {
        entry.max_read_bb = bb;
      }
    }
  };
  const auto disqualify_cse_only = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      out[r].disqualified_cse = 1U;
    }
  };
  const auto disqualify_cse_only_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      disqualify_cse_only(RegisterId{first.value() + i});
    }
  };
  const auto disqualify_borrow = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      out[r].disqualified_borrow = 1U;
    }
  };
  const auto disqualify = [&](RegisterId reg) noexcept {
    disqualify_cse_only(reg);
    disqualify_borrow(reg);
  };
  const auto disqualify_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      disqualify(RegisterId{first.value() + i});
    }
  };

  DispatchInstruction(ins, [&]<typename Op>(const Op& op) noexcept {
    if constexpr (std::is_same_v<Op, LoadConstantInstruction>) {
      const std::uint32_t r = op.output.value();
      if (r < out.size()) {
        RegPass1& entry = out[r];
        ++entry.write_count;
        entry.def_bb = bb;
        entry.sole_const_pc = pc;
      }
    } else if constexpr (std::is_same_v<Op, LoadParameterInstruction> ||
                         std::is_same_v<Op, ReadFieldInstruction> ||
                         std::is_same_v<Op, ReadRowIdInstruction> ||
                         std::is_same_v<Op, CurrentTimeInstruction> ||
                         std::is_same_v<Op, RewindRowIdListInstruction> ||
                         std::is_same_v<Op, NextRowIdListInstruction> ||
                         std::is_same_v<Op, ReadSorterFieldInstruction> ||
                         std::is_same_v<Op, ReadTopNFieldInstruction> ||
                         std::is_same_v<Op, ReadHashGroupFieldInstruction> ||
                         std::is_same_v<Op, ReadHashJoinFieldInstruction> ||
                         std::is_same_v<Op, ReadRelationFieldInstruction> ||
                         std::is_same_v<Op, FinalizeAggregateInstruction> ||
                         std::is_same_v<Op, CreateTableRootInstruction> ||
                         std::is_same_v<Op, CreateIndexRootInstruction> ||
                         std::is_same_v<Op, ComputeIndexStat1Instruction> ||
                         std::is_same_v<Op, ComputeTableStat1Instruction> ||
                         std::is_same_v<Op, IncrementSchemaCookieInstruction>) {
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CopyInstruction> ||
                         std::is_same_v<Op, UnaryInstruction> ||
                         std::is_same_v<Op, RealAffinityInstruction>) {
      note_native_read(op.input);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, BinaryInstruction>) {
      if (op.operation == BinaryOperation::Concatenate) {
        disqualify(op.left);
        disqualify(op.right);
      } else {
        note_native_read(op.left);
        note_native_read(op.right);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CompareInstruction>) {
      note_native_read(op.left);
      note_native_read(op.right);
      const std::uint32_t coll_idx = op.collation.value();
      if (coll_idx >= resolved_collations.size() ||
          !IsBuiltinCollationPtr(resolved_collations[coll_idx])) {
        disqualify_borrow(op.left);
        disqualify_borrow(op.right);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, JumpIfInstruction>) {
      note_native_read(op.input);
    } else if constexpr (std::is_same_v<Op, ApplyAffinityInstruction> ||
                         std::is_same_v<Op, MustBeIntegerInstruction> ||
                         std::is_same_v<Op, RealStorageAffinityInstruction> ||
                         std::is_same_v<Op, CastInstruction>) {
      disqualify(op.input);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, MoveInstruction>) {
      // MoveInstruction mutates BOTH source (clears to NULL) and destination!
      note_write_range(op.first_input, op.count);
      note_write_range(op.first_output, op.count);
      disqualify_range(op.first_input, op.count);
    } else if constexpr (std::is_same_v<Op, EncodeRecordInstruction> ||
                         std::is_same_v<Op, BuildTableRecordInstruction>) {
      disqualify_range(op.first_value, op.value_count);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CallScalarInstruction>) {
      const bool pure_fast_call = pc < resolved_call_slots.size() &&
                                  op.argument_count <= kMaxFastId &&
                                  resolved_call_slots[pc] != kNoResolvedCallSlot &&
                                  resolved_calls[resolved_call_slots[pc]].is_pure_builtin;
      if (pure_fast_call) {
        disqualify_cse_only_range(op.first_argument, op.argument_count);
      } else {
        disqualify_range(op.first_argument, op.argument_count);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CallColumnScalarInstruction>) {
      note_write(op.argument);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, ResultRowInstruction>) {
      disqualify_range(op.first, op.count);
    } else if constexpr (std::is_same_v<Op, StepAggregateInstruction>) {
      const AggregateDescriptor& desc = program.aggregate(op.aggregate);
      disqualify_range(op.first_argument, desc.argument_count);
      if (op.effect_output.has_value()) {
        note_write(*op.effect_output);
      }
    } else if constexpr (std::is_same_v<Op, StepHashGroupInstruction>) {
      const std::uint32_t hg_id = op.hash_group.value();
      bool pure_hg = hg_id < hash_groups.size() && op.first_value.value() <= kMaxFastId &&
                     op.value_count <= kMaxFastId && hg_id <= kMaxFastId &&
                     hash_groups[hg_id].all_aggregates_pure_builtin;
      if (pure_hg) {
        for (const auto& kc : hash_groups[hg_id].key_columns) {
          if (kc.kind == vm_detail::HashGroupCollationKind::Custom) {
            pure_hg = false;
            break;
          }
        }
      }
      if (pure_hg) {
        disqualify_cse_only_range(op.first_value, op.value_count);
      } else {
        disqualify_range(op.first_value, op.value_count);
      }
    } else if constexpr (std::is_same_v<Op, BuildHashJoinInstruction>) {
      const std::uint32_t hj_id = op.hash_join.value();
      const bool pure_hj = hj_id < hash_joins.size() && op.first_value.value() <= kMaxFastId &&
                           op.value_count <= kMaxFastId && hj_id <= kMaxFastId &&
                           hash_joins[hj_id].all_keys_builtin_collation;
      if (pure_hj) {
        disqualify_cse_only_range(op.first_value, op.value_count);
      } else {
        disqualify_range(op.first_value, op.value_count);
      }
    } else if constexpr (std::is_same_v<Op, ProbeHashJoinInstruction>) {
      const std::uint32_t hj_id = op.hash_join.value();
      const bool pure_hj = hj_id < hash_joins.size() && op.first_key.value() <= kMaxFastId &&
                           op.key_count <= kMaxFastId && hj_id <= kMaxFastId &&
                           hash_joins[hj_id].all_keys_builtin_collation;
      if (pure_hj) {
        disqualify_cse_only_range(op.first_key, op.key_count);
      } else {
        disqualify_range(op.first_key, op.key_count);
      }
    } else if constexpr (std::is_same_v<Op, InsertRelationInstruction>) {
      const auto& rdesc = program.relation(op.relation);
      const bool rel_mem = rdesc.relation_purpose == RelationPurpose::Membership ||
                           rdesc.relation_purpose == RelationPurpose::ReusableMembership ||
                           rdesc.relation_purpose == RelationPurpose::ScopedMembership;
      bool pure_rel = rel_mem && op.relation.value() <= kMaxFastId &&
                      op.first_value.value() <= kMaxFastId && op.value_count <= kMaxFastId;
      if (pure_rel) {
        for (const auto& kc : rdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations.size() ||
              !IsBuiltinCollationPtr(resolved_collations[cidx])) {
            pure_rel = false;
            break;
          }
        }
      }
      if (pure_rel) {
        disqualify_cse_only_range(op.first_value, op.value_count);
      } else {
        disqualify_range(op.first_value, op.value_count);
      }
    } else if constexpr (std::is_same_v<Op, InsertSorterInstruction>) {
      const auto& sdesc = program.sorter(op.sorter);
      bool pure_srt = op.sorter.value() <= kMaxFastId && op.first_value.value() <= kMaxFastId &&
                      op.value_count <= kMaxFastId;
      if (pure_srt) {
        for (const auto& kc : sdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations.size() ||
              !IsBuiltinCollationPtr(resolved_collations[cidx])) {
            pure_srt = false;
            break;
          }
        }
      }
      if (pure_srt) {
        disqualify_cse_only_range(op.first_value, op.value_count);
      } else {
        disqualify_range(op.first_value, op.value_count);
      }
    } else if constexpr (std::is_same_v<Op, InsertTopNInstruction>) {
      const auto& tdesc = program.top_n(op.top_n);
      bool pure_topn = op.top_n.value() <= kMaxFastId && op.first_value.value() <= kMaxFastId &&
                       op.value_count <= kMaxFastId;
      if (pure_topn) {
        for (const auto& kc : tdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations.size() ||
              !IsBuiltinCollationPtr(resolved_collations[cidx])) {
            pure_topn = false;
            break;
          }
        }
      }
      if (pure_topn) {
        disqualify_cse_only_range(op.first_value, op.value_count);
      } else {
        disqualify_range(op.first_value, op.value_count);
      }
    } else if constexpr (std::is_same_v<Op, InsertIndexInstruction> ||
                         std::is_same_v<Op, DeleteIndexInstruction>) {
      disqualify_range(op.first_value, op.value_count);
    } else if constexpr (std::is_same_v<Op, InsertEncodedSorterInstruction> ||
                         std::is_same_v<Op, InsertEncodedTopNInstruction> ||
                         std::is_same_v<Op, UpdateCurrentTableInstruction>) {
      disqualify(op.record);
    } else if constexpr (std::is_same_v<Op, OpenTopNInstruction>) {
      disqualify(op.bound);
    } else if constexpr (std::is_same_v<Op, ResetTopNInstruction>) {
      if (op.residual_bound.has_value()) {
        disqualify(*op.residual_bound);
      }
    } else if constexpr (std::is_same_v<Op, CheckTopNInstruction>) {
      const auto& tdesc = program.top_n(op.top_n);
      bool pure_topn = op.top_n.value() <= kMaxFastId && op.first_key.value() <= kMaxFastId &&
                       op.key_count <= kMaxFastId;
      if (pure_topn) {
        for (const auto& kc : tdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations.size() ||
              !IsBuiltinCollationPtr(resolved_collations[cidx])) {
            pure_topn = false;
            break;
          }
        }
      }
      if (pure_topn) {
        disqualify_cse_only_range(op.first_key, op.key_count);
      } else {
        disqualify_range(op.first_key, op.key_count);
      }
    } else if constexpr (std::is_same_v<Op, ContainsRelationInstruction>) {
      const auto& rdesc = program.relation(op.relation);
      bool pure_rel = op.relation.value() <= kMaxFastId && op.first_key.value() <= kMaxFastId &&
                      op.key_count <= kMaxFastId;
      if (pure_rel) {
        for (const auto& kc : rdesc.key_columns) {
          const std::uint32_t cidx = kc.collation.value();
          if (cidx >= resolved_collations.size() ||
              !IsBuiltinCollationPtr(resolved_collations[cidx])) {
            pure_rel = false;
            break;
          }
        }
      }
      if (pure_rel) {
        disqualify_cse_only_range(op.first_key, op.key_count);
      } else {
        disqualify_range(op.first_key, op.key_count);
      }
    } else if constexpr (std::is_same_v<Op, SeekIndexInstruction> ||
                         std::is_same_v<Op, CheckIndexRangeInstruction> ||
                         std::is_same_v<Op, DeleteRelationInstruction> ||
                         std::is_same_v<Op, SeekRelationPrefixInstruction> ||
                         std::is_same_v<Op, NextRelationPrefixInstruction>) {
      disqualify_range(op.first_key, op.key_count);
    } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction> ||
                         std::is_same_v<Op, ProbeRelationMembershipInstruction>) {
      disqualify(op.key);
    } else if constexpr (std::is_same_v<Op, SeekTableRowIdInstruction>) {
      const std::uint32_t count = op.without_rowid_pk_count == 0U ? 1U : op.without_rowid_pk_count;
      disqualify_range(op.key, count);
    } else if constexpr (std::is_same_v<Op, PopRelationInstruction>) {
      note_write_range(op.first_output, op.output_count);
    } else if constexpr (std::is_same_v<Op, CompareRecordsInstruction>) {
      const RecordComparisonDescriptor& desc = program.record_comparison(op.comparison);
      disqualify_range(op.left_first, desc.field_count);
      disqualify_range(op.right_first, desc.field_count);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, EvaluateWindowInstruction>) {
      disqualify_range(op.first_bound, op.bound_count);
    } else if constexpr (std::is_same_v<Op, FilterVirtualCursorInstruction>) {
      disqualify_range(op.first_argument, op.argument_count);
    } else if constexpr (std::is_same_v<Op, AppendRowIdListInstruction>) {
      disqualify(op.input);
    } else if constexpr (std::is_same_v<Op, StrictTypeCheckInstruction>) {
      disqualify(op.value);
      note_write(op.value);
    } else if constexpr (std::is_same_v<Op, RaiseInstruction>) {
      if (op.message.has_value()) {
        disqualify(*op.message);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, ResolveInsertRowIdInstruction>) {
      disqualify(op.input);
      note_write(op.output);
      if (op.autoinc_max.has_value()) {
        disqualify(*op.autoinc_max);
        note_write(*op.autoinc_max);
      }
    } else if constexpr (std::is_same_v<Op, CheckInsertRowIdInstruction> ||
                         std::is_same_v<Op, DeleteTableInstruction> ||
                         std::is_same_v<Op, DeleteConflictingRowInstruction>) {
      disqualify(op.rowid);
    } else if constexpr (std::is_same_v<Op, CheckUpdateRowIdInstruction>) {
      disqualify(op.old_rowid);
      disqualify(op.new_rowid);
    } else if constexpr (std::is_same_v<Op, CheckRowIdExistsInstruction>) {
      disqualify(op.rowid);
      if (op.ignored_rowid.has_value()) {
        disqualify(*op.ignored_rowid);
      }
    } else if constexpr (std::is_same_v<Op, FindUniqueIndexConflictInstruction>) {
      const WriteCursorDescriptor& wdesc = program.write_cursor(op.cursor);
      disqualify_range(op.first_key, wdesc.key_term_count);
      if (op.ignored_rowid.has_value()) {
        disqualify(*op.ignored_rowid);
      }
      note_write(op.conflict_rowid_output);
    } else if constexpr (std::is_same_v<Op, LoadAutoIncrementInstruction>) {
      note_write_range(op.first_output, 3U);
    } else if constexpr (std::is_same_v<Op, UpdateAutoIncrementMaxInstruction>) {
      disqualify(op.max_register);
      note_write(op.max_register);
      disqualify(op.candidate_rowid);
    } else if constexpr (std::is_same_v<Op, StoreAutoIncrementInstruction>) {
      disqualify_range(op.first_state, 3U);
    } else if constexpr (std::is_same_v<Op, CheckUniqueIndexInstruction>) {
      disqualify_range(op.first_key, op.key_count);
      if (op.ignored_rowid.has_value()) {
        disqualify(*op.ignored_rowid);
      }
    } else if constexpr (std::is_same_v<Op, InsertTableInstruction>) {
      disqualify(op.rowid);
      disqualify(op.record);
    } else if constexpr (std::is_same_v<Op, UpdateTableInstruction>) {
      disqualify(op.old_rowid);
      disqualify(op.new_rowid);
      disqualify(op.record);
    } else if constexpr (std::is_same_v<Op, ClearStat1Instruction>) {
      if (op.name.has_value()) {
        disqualify(*op.name);
      }
    } else if constexpr (std::is_same_v<Op, ResumeCoroutineInstruction>) {
      if (op.first_destination.has_value()) {
        const CoroutineDescriptor& coro = program.coroutine(op.coroutine);
        note_write_range(*op.first_destination, coro.output_count);
      }
    } else if constexpr (std::is_same_v<Op, HaltInstruction> ||
                         std::is_same_v<Op, HaltConstraintInstruction> ||
                         std::is_same_v<Op, OpenReadCursorInstruction> ||
                         std::is_same_v<Op, OpenMutationCursorInstruction> ||
                         std::is_same_v<Op, OpenWriteCursorInstruction> ||
                         std::is_same_v<Op, CloseCursorInstruction> ||
                         std::is_same_v<Op, CloseWriteCursorInstruction> ||
                         std::is_same_v<Op, RewindInstruction> ||
                         std::is_same_v<Op, NextInstruction> ||
                         std::is_same_v<Op, LastInstruction> ||
                         std::is_same_v<Op, PreviousInstruction> ||
                         std::is_same_v<Op, ClearRowIdListInstruction> ||
                         std::is_same_v<Op, NullRowInstruction> ||
                         std::is_same_v<Op, DeleteCurrentTableInstruction> ||
                         std::is_same_v<Op, EnsureDatabaseInitializedInstruction> ||
                         std::is_same_v<Op, JumpInstruction> ||
                         std::is_same_v<Op, OnceInstruction> ||
                         std::is_same_v<Op, OpenSorterInstruction> ||
                         std::is_same_v<Op, RewindSorterInstruction> ||
                         std::is_same_v<Op, NextSorterInstruction> ||
                         std::is_same_v<Op, ResetSorterInstruction> ||
                         std::is_same_v<Op, CloseSorterInstruction> ||
                         std::is_same_v<Op, InsertSorterIndexInstruction> ||
                         std::is_same_v<Op, RewindTopNInstruction> ||
                         std::is_same_v<Op, NextTopNInstruction> ||
                         std::is_same_v<Op, CloseTopNInstruction> ||
                         std::is_same_v<Op, OpenHashGroupInstruction> ||
                         std::is_same_v<Op, RewindHashGroupInstruction> ||
                         std::is_same_v<Op, NextHashGroupInstruction> ||
                         std::is_same_v<Op, CloseHashGroupInstruction> ||
                         std::is_same_v<Op, OpenHashJoinInstruction> ||
                         std::is_same_v<Op, CheckHashJoinInstruction> ||
                         std::is_same_v<Op, SealHashJoinInstruction> ||
                         std::is_same_v<Op, NextHashJoinInstruction> ||
                         std::is_same_v<Op, NullHashJoinInstruction> ||
                         std::is_same_v<Op, CloseHashJoinInstruction> ||
                         std::is_same_v<Op, OpenRelationInstruction> ||
                         std::is_same_v<Op, RewindRelationInstruction> ||
                         std::is_same_v<Op, NextRelationInstruction> ||
                         std::is_same_v<Op, ResetRelationInstruction> ||
                         std::is_same_v<Op, CloseRelationInstruction> ||
                         std::is_same_v<Op, CheckRelationLookupInstruction> ||
                         std::is_same_v<Op, SealRelationInstruction> ||
                         std::is_same_v<Op, CheckRelationMembershipInstruction> ||
                         std::is_same_v<Op, OpenAggregateInstruction> ||
                         std::is_same_v<Op, ResetAggregateInstruction> ||
                         std::is_same_v<Op, CloseAggregateInstruction> ||
                         std::is_same_v<Op, CallSubroutineInstruction> ||
                         std::is_same_v<Op, ReturnSubroutineInstruction> ||
                         std::is_same_v<Op, InitCoroutineInstruction> ||
                         std::is_same_v<Op, YieldCoroutineInstruction> ||
                         std::is_same_v<Op, EndCoroutineInstruction> ||
                         std::is_same_v<Op, CancelCoroutineInstruction>) {
      // Touches no registers.
      (void)op;
    } else {
      static_assert(sizeof(Op) == 0, "unhandled Instruction variant in FastOp analyzer");
    }
  });
}

[[nodiscard]] FastOpCode MapBinaryOp(BinaryOperation op) noexcept {
  switch (op) {
    case BinaryOperation::Add:
      return FastOpCode::Add;
    case BinaryOperation::Subtract:
      return FastOpCode::Subtract;
    case BinaryOperation::Multiply:
      return FastOpCode::Multiply;
    case BinaryOperation::Divide:
      return FastOpCode::Divide;
    case BinaryOperation::Remainder:
      return FastOpCode::Remainder;
    case BinaryOperation::BitwiseAnd:
      return FastOpCode::BitwiseAnd;
    case BinaryOperation::BitwiseOr:
      return FastOpCode::BitwiseOr;
    case BinaryOperation::ShiftLeft:
      return FastOpCode::ShiftLeft;
    case BinaryOperation::ShiftRight:
      return FastOpCode::ShiftRight;
    case BinaryOperation::LogicalAnd:
      return FastOpCode::LogicalAnd;
    case BinaryOperation::LogicalOr:
      return FastOpCode::LogicalOr;
    case BinaryOperation::Concatenate:
      return FastOpCode::FallbackOrig;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] FastOpCode MapCompareOp(SqlComparison cmp) noexcept {
  switch (cmp) {
    case SqlComparison::Equal:
      return FastOpCode::CmpEq;
    case SqlComparison::NotEqual:
      return FastOpCode::CmpNe;
    case SqlComparison::Less:
      return FastOpCode::CmpLt;
    case SqlComparison::LessEqual:
      return FastOpCode::CmpLe;
    case SqlComparison::Greater:
      return FastOpCode::CmpGt;
    case SqlComparison::GreaterEqual:
      return FastOpCode::CmpGe;
    case SqlComparison::Is:
      return FastOpCode::CmpIs;
    case SqlComparison::IsNot:
      return FastOpCode::CmpIsNot;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] FastOpCode MapCompareJumpOp(SqlComparison cmp) noexcept {
  switch (cmp) {
    case SqlComparison::Equal:
      return FastOpCode::JumpIfCmpEq;
    case SqlComparison::NotEqual:
      return FastOpCode::JumpIfCmpNe;
    case SqlComparison::Less:
      return FastOpCode::JumpIfCmpLt;
    case SqlComparison::LessEqual:
      return FastOpCode::JumpIfCmpLe;
    case SqlComparison::Greater:
      return FastOpCode::JumpIfCmpGt;
    case SqlComparison::GreaterEqual:
      return FastOpCode::JumpIfCmpGe;
    case SqlComparison::Is:
      return FastOpCode::JumpIfCmpIs;
    case SqlComparison::IsNot:
      return FastOpCode::JumpIfCmpIsNot;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] FastOpCode MapJumpIfOp(JumpCondition cond) noexcept {
  switch (cond) {
    case JumpCondition::IfTrue:
      return FastOpCode::JumpIfTrue;
    case JumpCondition::IfFalse:
      return FastOpCode::JumpIfFalse;
    case JumpCondition::IfTrueOrNull:
      return FastOpCode::JumpIfTrueOrNull;
    case JumpCondition::IfFalseOrNull:
      return FastOpCode::JumpIfFalseOrNull;
    case JumpCondition::IfNull:
      return FastOpCode::JumpIfNull;
    case JumpCondition::IfNotNull:
      return FastOpCode::JumpIfNotNull;
  }
  return FastOpCode::FallbackOrig;
}

void PatchFastOpJumps(std::span<FastOp> ops,
                      std::span<const std::uint32_t> orig_to_fast_pc) noexcept {
  for (std::uint32_t fpc = 0U; fpc < ops.size(); ++fpc) {
    FastOp& fop = ops[fpc];
    switch (fop.op) {
      case FastOpCode::Jump:
      case FastOpCode::JumpIfTrue:
      case FastOpCode::JumpIfFalse:
      case FastOpCode::JumpIfTrueOrNull:
      case FastOpCode::JumpIfFalseOrNull:
      case FastOpCode::JumpIfNull:
      case FastOpCode::JumpIfNotNull:
      case FastOpCode::JumpIfCmpEq:
      case FastOpCode::JumpIfCmpNe:
      case FastOpCode::JumpIfCmpLt:
      case FastOpCode::JumpIfCmpLe:
      case FastOpCode::JumpIfCmpGt:
      case FastOpCode::JumpIfCmpGe:
      case FastOpCode::JumpIfCmpIs:
      case FastOpCode::JumpIfCmpIsNot:
      case FastOpCode::Next:
      case FastOpCode::Previous:
      case FastOpCode::SeekRowIdEqual:
      case FastOpCode::SeekIndex1:
      case FastOpCode::CheckIndexRange1:
      case FastOpCode::InsertRelation:
      case FastOpCode::PopRelation:
      case FastOpCode::RewindRelation:
      case FastOpCode::ContainsRelation:
      case FastOpCode::CheckRelationMembership:
      case FastOpCode::NextSorter:
      case FastOpCode::CheckTopN:
      case FastOpCode::ProbeHashJoin:
      case FastOpCode::NextHashJoin:
      case FastOpCode::CheckRowIdExists:
      case FastOpCode::DeleteCurrentTable: {
        const std::uint32_t target = orig_to_fast_pc[fop.d];
        fop.d = target;
        if (target <= fpc) {
          fop.flags |= kFastOpFlagBackward;
        }
        break;
      }
      case FastOpCode::ProbeRelationMembership: {
        const std::uint32_t found_target = orig_to_fast_pc[fop.c];
        const std::uint32_t missing_target = orig_to_fast_pc[fop.d];
        if (found_target > kMaxFastId) {
          fop.op = FastOpCode::FallbackOrig;
          fop.flags = 0U;
          fop.a = 1U;
          fop.b = 0U;
          fop.c = 0U;
          fop.d = 0U;
        } else {
          fop.c = static_cast<std::uint16_t>(found_target);
          fop.d = missing_target;
          if (found_target <= fpc) {
            fop.flags |= kFastOpFlagProbeRelFoundBack;
          }
          if (missing_target <= fpc) {
            fop.flags |= kFastOpFlagBackward;
          }
        }
        break;
      }
      case FastOpCode::CheckHashJoin: {
        const std::uint32_t ready_target = orig_to_fast_pc[fop.b];
        const std::uint32_t empty_target = orig_to_fast_pc[fop.d];
        if (ready_target > kMaxFastId) {
          fop.op = FastOpCode::FallbackOrig;
          fop.flags = 0U;
          fop.a = fop.c;
          fop.b = 0U;
          fop.c = 0U;
          fop.d = 0U;
        } else {
          fop.b = static_cast<std::uint16_t>(ready_target);
          fop.d = empty_target;
          if (ready_target <= fpc) {
            fop.flags |= kFastOpFlagBackward;
          }
          if (empty_target <= fpc) {
            fop.flags |= kFastOpFlagCheckHashJoinEmptyBack;
          }
        }
        break;
      }
      default:
        break;
    }
  }
}

}  // namespace vm_detail

}  // namespace modern_sqlite
