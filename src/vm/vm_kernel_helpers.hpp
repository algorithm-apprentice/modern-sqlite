#ifndef MODERN_SQLITE_SRC_VM_VM_KERNEL_HELPERS_HPP_
#define MODERN_SQLITE_SRC_VM_VM_KERNEL_HELPERS_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <variant>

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

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_KERNEL_HELPERS_HPP_
