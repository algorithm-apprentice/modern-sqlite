#ifndef MODERN_SQLITE_SRC_VM_VM_KERNEL_HELPERS_HPP_
#define MODERN_SQLITE_SRC_VM_VM_KERNEL_HELPERS_HPP_

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "vm_internal.hpp"
#include "vm_scan_kernels.hpp"

namespace modern_sqlite::vm_detail {

[[nodiscard]] inline bool IsFastBuiltinAggregate(BuiltinAggregateKind kind) noexcept {
  return kind != BuiltinAggregateKind::Other;
}

[[nodiscard]] inline bool IsBtreeReadCursor(const BytecodeProgram& program,
                                            CursorId cursor) noexcept {
  const CursorStorageKind storage = program.cursor(cursor).storage;
  return storage == CursorStorageKind::RowIdTable || storage == CursorStorageKind::Index;
}

[[nodiscard]] inline bool IsIntPreservingAffinity(TypeAffinity affinity) noexcept {
  return affinity == TypeAffinity::None || affinity == TypeAffinity::Integer ||
         affinity == TypeAffinity::Numeric;
}

[[nodiscard]] inline bool EndsWithCloseAndHalt(std::span<const Instruction> insns,
                                               std::size_t start,
                                               bool allow_close_write = false) noexcept {
  std::size_t pos = start;
  while (pos < insns.size() &&
         (std::holds_alternative<CloseCursorInstruction>(insns[pos]) ||
          (allow_close_write && std::holds_alternative<CloseWriteCursorInstruction>(insns[pos])))) {
    ++pos;
  }
  return pos < insns.size() && std::holds_alternative<HaltInstruction>(insns[pos]);
}

[[nodiscard]] inline bool IsSupportedIntBinaryOp(BinaryOperation op) noexcept {
  switch (op) {
    case BinaryOperation::Add:
    case BinaryOperation::Subtract:
    case BinaryOperation::Multiply:
    case BinaryOperation::BitwiseAnd:
    case BinaryOperation::BitwiseOr:
    case BinaryOperation::ShiftLeft:
    case BinaryOperation::ShiftRight:
    case BinaryOperation::Remainder:
    case BinaryOperation::Divide:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] inline bool IsBasicIntArithmeticOp(BinaryOperation op) noexcept {
  return op == BinaryOperation::Add || op == BinaryOperation::Subtract ||
         op == BinaryOperation::Multiply;
}

[[nodiscard]] inline bool ApplyFastIntBinaryOp(BinaryOperation op, std::int64_t lhs,
                                               std::int64_t rhs, std::int64_t& out) noexcept {
  switch (op) {
    case BinaryOperation::BitwiseAnd:
      out = BitwiseAnd(lhs, rhs);
      return true;
    case BinaryOperation::BitwiseOr:
      out = BitwiseOr(lhs, rhs);
      return true;
    case BinaryOperation::Add:
      if (const auto r = CheckedAdd(lhs, rhs); r.has_value()) {
        out = *r;
        return true;
      }
      return false;
    case BinaryOperation::Subtract:
      if (const auto r = CheckedSubtract(lhs, rhs); r.has_value()) {
        out = *r;
        return true;
      }
      return false;
    case BinaryOperation::Multiply:
      if (const auto r = CheckedMultiply(lhs, rhs); r.has_value()) {
        out = *r;
        return true;
      }
      return false;
    case BinaryOperation::ShiftLeft:
      out = ShiftInteger(ShiftArguments{.value = lhs, .count = rhs}, true);
      return true;
    case BinaryOperation::ShiftRight:
      out = ShiftInteger(ShiftArguments{.value = lhs, .count = rhs}, false);
      return true;
    case BinaryOperation::Divide:
      if (rhs == 0 || (lhs == std::numeric_limits<std::int64_t>::min() && rhs == -1)) {
        return false;
      }
      out = lhs / rhs;
      return true;
    case BinaryOperation::Remainder:
      if (rhs == 0 || (lhs == std::numeric_limits<std::int64_t>::min() && rhs == -1)) {
        return false;
      }
      out = lhs % rhs;
      return true;
    default:
      return false;
  }
}

[[nodiscard]] inline std::optional<FastReadColumn> TryDecodeReadSource(
    const BytecodeProgram& program, CursorId cursor, const Instruction& ins, RegisterId& out_reg,
    std::uint32_t max_inline_field_index) noexcept {
  if (const auto* rf = std::get_if<ReadFieldInstruction>(&ins); rf != nullptr) {
    if (rf->cursor != cursor || rf->missing_value_affinity.has_value()) {
      return std::nullopt;
    }
    const ReadCursorDescriptor& desc = program.cursor(cursor);
    if (rf->field.value() >= desc.fields.size()) {
      return std::nullopt;
    }
    const CursorFieldSource& src = desc.fields[rf->field.value()];
    if (src.kind == CursorFieldSourceKind::RecordField &&
        src.record_field <= max_inline_field_index &&
        src.missing_value_kind == MissingFieldValueKind::Null) {
      out_reg = rf->output;
      return FastReadColumn{
          .kind = FastReadSourceKind::RecordField,
          .record_field = src.record_field,
      };
    }
    if (src.kind == CursorFieldSourceKind::RowId && desc.storage == CursorStorageKind::RowIdTable) {
      out_reg = rf->output;
      return FastReadColumn{.kind = FastReadSourceKind::RowId, .record_field = 0U};
    }
    return std::nullopt;
  }
  if (const auto* rr = std::get_if<ReadRowIdInstruction>(&ins); rr != nullptr) {
    if (rr->cursor != cursor || program.cursor(cursor).storage != CursorStorageKind::RowIdTable) {
      return std::nullopt;
    }
    out_reg = rr->output;
    return FastReadColumn{.kind = FastReadSourceKind::RowId, .record_field = 0U};
  }
  return std::nullopt;
}

[[nodiscard]] inline FastRecordScalar ReadFastColumn(ByteView payload, std::int64_t rowid,
                                                     bool has_rowid, const FastReadColumn& col,
                                                     bool allow_format4) noexcept {
  if (col.kind == FastReadSourceKind::RowId) {
    if (!has_rowid) {
      return {};
    }
    return FastRecordScalar{
        .kind = FastRecordScalarKind::Integer,
        .integer_value = rowid,
    };
  }
  return TryReadInlineRecordField(payload, col.record_field, allow_format4);
}

[[nodiscard]] inline std::uint8_t FindOrAddReadCol(
    std::array<FastReadColumn, kMaxFastReadCols>& cols, std::uint8_t& count,
    const FastReadColumn& target) noexcept {
  for (std::uint8_t i = 0U; i < count; ++i) {
    if (cols[i].kind == target.kind && cols[i].record_field == target.record_field) {
      return i;
    }
  }
  if (count >= kMaxFastReadCols) {
    return static_cast<std::uint8_t>(kMaxFastReadCols);
  }
  const std::uint8_t slot = count++;
  cols[slot] = target;
  return slot;
}

[[nodiscard]] constexpr bool RangeComparisonEnded(int cmp, IndexRangeEndMode mode) noexcept {
  switch (mode) {
    case IndexRangeEndMode::Inclusive:
      return cmp > 0;
    case IndexRangeEndMode::Exclusive:
      return cmp >= 0;
    case IndexRangeEndMode::ReverseInclusive:
      return cmp < 0;
    case IndexRangeEndMode::ReverseExclusive:
      return cmp <= 0;
  }
  return false;
}

[[nodiscard]] constexpr bool CheckInt64RangeEnded(std::int64_t key, std::int64_t bound,
                                                  bool descending,
                                                  IndexRangeEndMode mode) noexcept {
  int cmp = key < bound ? -1 : (key > bound ? 1 : 0);
  if (descending) {
    cmp = -cmp;
  }
  return RangeComparisonEnded(cmp, mode);
}

[[nodiscard]] inline bool RefreshCachedPagerGeometry(const Pager& pager,
                                                     BtreePageGeometry& cached_geom,
                                                     std::size_t& cached_page_size,
                                                     std::size_t& cached_usable_size) noexcept {
  const DatabaseHeader* const hdr = pager.TryHeaderFast();
  if (hdr == nullptr || hdr->text_encoding() != 1U) {
    return false;
  }
  const std::size_t ps = hdr->page_size().value();
  const std::size_t us = hdr->usable_size().value();
  if (ps != cached_page_size || us != cached_usable_size) [[unlikely]] {
    const auto g = BtreePageGeometry::TryCreateFast(hdr->page_size(), hdr->usable_size());
    if (!g.has_value()) {
      return false;
    }
    cached_geom = *g;
    cached_page_size = ps;
    cached_usable_size = us;
  }
  return true;
}

[[nodiscard]] inline bool TryPeekPageViewCold(const PageFrame& frame, PageNumber page_number,
                                              BtreePageGeometry geometry, std::uint64_t key,
                                              BtreePageView& out) noexcept {
  auto parsed = BtreePageView::Parse(frame.bytes(), page_number, geometry);
  if (!parsed.has_value()) {
    return false;
  }
  std::uint64_t w0 = 0U;
  std::uint64_t w1 = 0U;
  parsed->EncodeHeaderHint(w0, w1);
  frame.SetHeaderHint(PageFrame::HeaderHint{.key = key, .word0 = w0, .word1 = w1});
  out = *parsed;
  return true;
}

[[nodiscard]] inline bool TryViewFromFrame(const PageFrame& frame, PageNumber page_number,
                                           BtreePageGeometry geometry, BtreePageView& out,
                                           const PageFrame** frame_out = nullptr) noexcept {
  const ByteView bytes = frame.bytes();
  if (bytes.size() != geometry.page_size().value() || frame.page_number() != page_number)
      [[unlikely]] {
    return false;
  }
  if (frame_out != nullptr) {
    *frame_out = &frame;
  }
  const std::uint64_t key = BtreePageView::HeaderHintKey(page_number, geometry);
  const PageFrame::HeaderHint& hint = frame.header_hint();
  if (hint.key == key) [[likely]] {
    out = BtreePageView::FromCachedHeader(bytes, page_number, geometry, hint.word0, hint.word1);
    return true;
  }
  return TryPeekPageViewCold(frame, page_number, geometry, key, out);
}

[[nodiscard]] inline bool TryPeekPageView(const Pager& pager, PageNumber page_number,
                                          BtreePageGeometry geometry, BtreePageView& out,
                                          const PageFrame** frame_out = nullptr) noexcept {
  const PageFrame* const frame = pager.TryPeekCachedFrame(page_number);
  if (frame == nullptr) [[unlikely]] {
    return false;
  }
  return TryViewFromFrame(*frame, page_number, geometry, out, frame_out);
}

enum class FastFieldReadStatus : std::uint8_t {
  Integer = 0,
  Real = 1,
  Null = 2,
  Fallback = 3,
};

[[nodiscard]] inline FastFieldReadStatus TryReadNumericFieldFast(ByteView encoded,
                                                                 std::uint32_t field_index,
                                                                 bool allow_format4,
                                                                 std::int64_t& int_out,
                                                                 double& real_out) noexcept {
  const std::byte* const base = encoded.data();
  const std::size_t len = encoded.size();
  if (len >= 2U && field_index <= 16U) [[likely]] {
    const auto hdr = std::to_integer<std::uint8_t>(base[0]);
    if (hdr >= 2U && hdr < 0x80U && hdr <= len && field_index + 1U < hdr) [[likely]] {
      std::size_t body_off = hdr;
      bool ok = true;
      for (std::uint32_t i = 0U; i < field_index; ++i) {
        const auto st = std::to_integer<std::uint8_t>(base[1U + i]);
        if (st < 10U) [[likely]] {
          body_off += RecordSmallSerialTypeByteSize(st);
        } else if (st >= 12U && st < 0x80U) {
          body_off += static_cast<std::size_t>((st - 12U) >> 1U);
        } else {
          ok = false;
          break;
        }
      }
      if (ok) [[likely]] {
        const auto target_st = std::to_integer<std::uint8_t>(base[1U + field_index]);
        if (target_st == 0U) {
          return FastFieldReadStatus::Null;
        }
        if (IsRecordIntSerialType(target_st, allow_format4)) [[likely]] {
          const std::size_t sz = RecordSmallSerialTypeByteSize(target_st);
          if (body_off + sz <= len) [[likely]] {
            int_out = DecodeRecordSignedInt(base + body_off, target_st);
            return FastFieldReadStatus::Integer;
          }
        }
        if (target_st == 7U && body_off + 8U <= len) {
          const double dv = DecodeRecordReal(base + body_off);
          if (dv != dv) {
            return FastFieldReadStatus::Null;
          }
          real_out = dv;
          return FastFieldReadStatus::Real;
        }
      }
    }
  }
  const FastRecordScalar col = TryReadInlineRecordField(encoded, field_index, allow_format4);
  if (col.kind == FastRecordScalarKind::Null || col.kind == FastRecordScalarKind::Missing) {
    return FastFieldReadStatus::Null;
  }
  if (col.kind == FastRecordScalarKind::Integer) {
    int_out = col.integer_value;
    return FastFieldReadStatus::Integer;
  }
  if (col.kind == FastRecordScalarKind::Real) {
    if (col.real_value != col.real_value) {
      return FastFieldReadStatus::Null;
    }
    real_out = col.real_value;
    return FastFieldReadStatus::Real;
  }
  return FastFieldReadStatus::Fallback;
}

[[nodiscard]] inline bool StoreScalarToFastGroupValue(const FastRecordScalar& sc,
                                                      bool apply_real_affinity,
                                                      std::size_t max_value_bytes,
                                                      std::string& text_arena,
                                                      FastGroupValue& dst) noexcept {
  switch (sc.kind) {
    case FastRecordScalarKind::Null:
    case FastRecordScalarKind::Missing:
      dst.kind = FastGroupValue::Kind::Null;
      return true;
    case FastRecordScalarKind::Integer:
      if (apply_real_affinity) {
        dst.kind = FastGroupValue::Kind::Real;
        dst.real = static_cast<double>(sc.integer_value);
      } else {
        dst.kind = FastGroupValue::Kind::Integer;
        dst.integer = sc.integer_value;
      }
      return true;
    case FastRecordScalarKind::Real:
      dst.kind = FastGroupValue::Kind::Real;
      dst.real = sc.real_value;
      return true;
    case FastRecordScalarKind::Text: {
      if (sc.bytes_value.size() > max_value_bytes ||
          sc.bytes_value.size() > std::numeric_limits<std::uint32_t>::max() ||
          text_arena.size() > std::numeric_limits<std::uint32_t>::max() - sc.bytes_value.size()) {
        return false;
      }
      const auto off = static_cast<std::uint32_t>(text_arena.size());
      const auto len = static_cast<std::uint32_t>(sc.bytes_value.size());
      try {
        text_arena.append(reinterpret_cast<const char*>(sc.bytes_value.data()), len);
      } catch (...) {
        return false;
      }
      dst.kind = FastGroupValue::Kind::TextSlice;
      dst.text_off = off;
      dst.text_len = len;
      return true;
    }
    case FastRecordScalarKind::Blob:
    case FastRecordScalarKind::Fallback:
      return false;
  }
  return false;
}

struct FastNumericAggAccum {
  std::int64_t count = 0;
  std::int64_t int_val = 0;
  double real_val = 0.0;
  double comp_err = 0.0;
  bool is_real = false;
  bool has_value = false;
};

inline void KbnStep(FastNumericAggAccum& agg, double value) noexcept {
  const double sum = agg.real_val;
  const double next = sum + value;
  if (std::fabs(sum) > std::fabs(value)) {
    agg.comp_err += (sum - next) + value;
  } else {
    agg.comp_err += (value - next) + sum;
  }
  agg.real_val = next;
}

inline void KbnInitFromInt64(FastNumericAggAccum& agg, std::int64_t value) noexcept {
  constexpr std::int64_t kExactDoubleLimit = INT64_C(4503599627370496);
  if (value <= -kExactDoubleLimit || value >= kExactDoubleLimit) {
    const std::int64_t small = value % INT64_C(16384);
    agg.real_val = static_cast<double>(value - small);
    agg.comp_err = static_cast<double>(small);
    return;
  }
  agg.real_val = static_cast<double>(value);
  agg.comp_err = 0.0;
}

inline void KbnStepInt64(FastNumericAggAccum& agg, std::int64_t value) noexcept {
  constexpr std::int64_t kExactDoubleLimit = INT64_C(4503599627370496);
  if (value <= -kExactDoubleLimit || value >= kExactDoubleLimit) {
    const std::int64_t small = value % INT64_C(16384);
    KbnStep(agg, static_cast<double>(value - small));
    KbnStep(agg, static_cast<double>(small));
    return;
  }
  KbnStep(agg, static_cast<double>(value));
}

[[nodiscard]] inline double FinalizeKbnReal(const FastNumericAggAccum& agg) noexcept {
  if (!agg.is_real) {
    return static_cast<double>(agg.int_val);
  }
  return std::isfinite(agg.comp_err) ? (agg.real_val + agg.comp_err) : agg.real_val;
}

[[nodiscard]] inline bool StepFastNumericAggTerm(const CompositeAggTerm& term,
                                                 FastNumericAggAccum& agg, FastFieldReadStatus fst,
                                                 std::int64_t iv, double rv) noexcept {
  if (fst == FastFieldReadStatus::Fallback) {
    return false;
  }
  if (fst == FastFieldReadStatus::Null) {
    return true;
  }
  if (term.real_affinity && fst == FastFieldReadStatus::Integer) {
    rv = static_cast<double>(iv);
    fst = FastFieldReadStatus::Real;
  }
  switch (term.kind) {
    case BuiltinAggregateKind::Count:
      if (agg.count == std::numeric_limits<std::int64_t>::max()) {
        return false;
      }
      ++agg.count;
      return true;
    case BuiltinAggregateKind::Sum:
    case BuiltinAggregateKind::Total:
    case BuiltinAggregateKind::Average:
      if (agg.count == std::numeric_limits<std::int64_t>::max()) {
        return false;
      }
      if (!agg.is_real) {
        if (fst == FastFieldReadStatus::Integer) {
          if ((iv > 0 && agg.int_val > std::numeric_limits<std::int64_t>::max() - iv) ||
              (iv < 0 && agg.int_val < std::numeric_limits<std::int64_t>::min() - iv)) {
            if (term.kind == BuiltinAggregateKind::Sum) {
              return false;  // Let standard VM handle SQLite integer overflow semantics.
            }
            KbnInitFromInt64(agg, agg.int_val);
            agg.is_real = true;
            KbnStepInt64(agg, iv);
            ++agg.count;
            return true;
          }
          agg.int_val += iv;
          ++agg.count;
          return true;
        }
        KbnInitFromInt64(agg, agg.int_val);
        agg.is_real = true;
        KbnStep(agg, rv);
        ++agg.count;
        return true;
      }
      if (fst == FastFieldReadStatus::Integer) {
        KbnStepInt64(agg, iv);
      } else {
        KbnStep(agg, rv);
      }
      ++agg.count;
      return true;
    case BuiltinAggregateKind::Minimum:
    case BuiltinAggregateKind::Maximum:
      if (fst == FastFieldReadStatus::Integer && !agg.is_real) {
        if (!agg.has_value || (term.kind == BuiltinAggregateKind::Minimum ? (iv < agg.int_val)
                                                                          : (iv > agg.int_val))) {
          agg.int_val = iv;
          agg.has_value = true;
        }
        return true;
      }
      if (fst == FastFieldReadStatus::Real && (!agg.has_value || agg.is_real)) {
        if (!agg.has_value || (term.kind == BuiltinAggregateKind::Minimum ? (rv < agg.real_val)
                                                                          : (rv > agg.real_val))) {
          agg.real_val = rv;
          agg.is_real = true;
          agg.has_value = true;
        }
        return true;
      }
      return false;
    default:
      return false;
  }
}

[[nodiscard]] inline bool FinalizeFastNumericAggToValue(const CompositeAggTerm& term,
                                                        const FastNumericAggAccum& agg,
                                                        FastGroupValue& dst) noexcept {
  switch (term.kind) {
    case BuiltinAggregateKind::Count:
      dst.kind = FastGroupValue::Kind::Integer;
      dst.integer = agg.count;
      return true;
    case BuiltinAggregateKind::Total:
      dst.kind = FastGroupValue::Kind::Real;
      dst.real = FinalizeKbnReal(agg);
      return true;
    case BuiltinAggregateKind::Sum:
      if (agg.count == 0) {
        dst.kind = FastGroupValue::Kind::Null;
      } else if (agg.is_real) {
        dst.kind = FastGroupValue::Kind::Real;
        dst.real = FinalizeKbnReal(agg);
      } else {
        dst.kind = FastGroupValue::Kind::Integer;
        dst.integer = agg.int_val;
      }
      return true;
    case BuiltinAggregateKind::Average:
      if (agg.count > 0) {
        dst.kind = FastGroupValue::Kind::Real;
        dst.real = FinalizeKbnReal(agg) / static_cast<double>(agg.count);
      } else {
        dst.kind = FastGroupValue::Kind::Null;
      }
      return true;
    case BuiltinAggregateKind::Minimum:
    case BuiltinAggregateKind::Maximum:
      if (!agg.has_value) {
        dst.kind = FastGroupValue::Kind::Null;
      } else if (agg.is_real) {
        dst.kind = FastGroupValue::Kind::Real;
        dst.real = agg.real_val;
      } else {
        dst.kind = FastGroupValue::Kind::Integer;
        dst.integer = agg.int_val;
      }
      return true;
    default:
      return false;
  }
}

[[nodiscard]] inline bool PublishFastGroupRowToRegisters(const FastGroupRow& row,
                                                         std::uint8_t output_count,
                                                         const std::string& text_arena,
                                                         std::span<SqlValue> registers,
                                                         std::uint32_t first) noexcept {
  for (std::uint8_t i = 0U; i < output_count; ++i) {
    const FastGroupValue& v = row.values[i];
    if (v.kind == FastGroupValue::Kind::Integer) {
      SqlValueAccess::SetInteger(registers[first + i], v.integer);
    } else if (v.kind == FastGroupValue::Kind::Real) {
      SqlValueAccess::SetReal(registers[first + i], v.real);
    } else if (v.kind == FastGroupValue::Kind::TextSlice) {
      const std::string_view sv{text_arena.data() + v.text_off, v.text_len};
      if (!SqlValueAccess::CopyText(registers[first + i], Utf8View{sv}).has_value()) {
        return false;
      }
    } else {
      SqlValueAccess::SetNull(registers[first + i]);
    }
  }
  return true;
}

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_KERNEL_HELPERS_HPP_
