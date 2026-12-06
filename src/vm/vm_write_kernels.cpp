#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "vm_internal.hpp"
#include "vm_scan_kernels.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::BitwiseAnd;
using vm_detail::BitwiseOr;
using vm_detail::FastBulkIntIndexBuildPlan;
using vm_detail::FastInsertSource;
using vm_detail::FastKernelKind;
using vm_detail::FastReadColumn;
using vm_detail::FastReadSourceKind;
using vm_detail::FastTablePointInsertPlan;
using vm_detail::FastTablePointUpdatePlan;
using vm_detail::kMaxFastInsertCols;
using vm_detail::RuntimeCursor;
using vm_detail::RuntimeWriteCursor;
using vm_detail::ShiftArguments;
using vm_detail::ShiftInteger;
using vm_detail::VmError;
using vm_detail::VmFastKernelPlan;

constexpr std::size_t kMaxInlineFieldIndex = 7U;
constexpr std::size_t kMaxPeekDepth = 20U;
constexpr std::size_t kMaxTrackedRegs = 64U;
constexpr std::size_t kMaxBulkIndexPairs = 262144U;
constexpr std::size_t kMinInsertBuildBufferBytes = 1024U;

[[nodiscard]] bool IsSupportedIntBinaryOp(BinaryOperation op) noexcept {
  switch (op) {
    case BinaryOperation::kAdd:
    case BinaryOperation::kSubtract:
    case BinaryOperation::kMultiply:
    case BinaryOperation::kBitwiseAnd:
    case BinaryOperation::kBitwiseOr:
    case BinaryOperation::kShiftLeft:
    case BinaryOperation::kShiftRight:
    case BinaryOperation::kRemainder:
    case BinaryOperation::kDivide:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] inline bool ApplyFastIntBinaryOp(BinaryOperation op, std::int64_t lhs,
                                               std::int64_t rhs, std::int64_t& out) noexcept {
  switch (op) {
    case BinaryOperation::kBitwiseAnd:
      out = BitwiseAnd(lhs, rhs);
      return true;
    case BinaryOperation::kBitwiseOr:
      out = BitwiseOr(lhs, rhs);
      return true;
    case BinaryOperation::kAdd:
      if (const auto r = CheckedAdd(lhs, rhs); r.has_value()) {
        out = *r;
        return true;
      }
      return false;
    case BinaryOperation::kSubtract:
      if (const auto r = CheckedSubtract(lhs, rhs); r.has_value()) {
        out = *r;
        return true;
      }
      return false;
    case BinaryOperation::kMultiply:
      if (const auto r = CheckedMultiply(lhs, rhs); r.has_value()) {
        out = *r;
        return true;
      }
      return false;
    case BinaryOperation::kShiftLeft:
      out = ShiftInteger(ShiftArguments{.value = lhs, .count = rhs}, true);
      return true;
    case BinaryOperation::kShiftRight:
      out = ShiftInteger(ShiftArguments{.value = lhs, .count = rhs}, false);
      return true;
    case BinaryOperation::kDivide:
      if (rhs == 0 || (lhs == std::numeric_limits<std::int64_t>::min() && rhs == -1)) {
        return false;
      }
      out = lhs / rhs;
      return true;
    case BinaryOperation::kRemainder:
      if (rhs == 0 || (lhs == std::numeric_limits<std::int64_t>::min() && rhs == -1)) {
        return false;
      }
      out = lhs % rhs;
      return true;
    default:
      return false;
  }
}

[[nodiscard]] bool EndsWithCloseAndHalt(std::span<const Instruction> insns,
                                        std::size_t start) noexcept {
  std::size_t pos = start;
  while (pos < insns.size() && (std::holds_alternative<CloseCursorInstruction>(insns[pos]) ||
                                std::holds_alternative<CloseWriteCursorInstruction>(insns[pos]))) {
    ++pos;
  }
  return pos < insns.size() && std::holds_alternative<HaltInstruction>(insns[pos]);
}

[[nodiscard]] bool TryPeekPageViewCold(const PageFrame& frame, PageNumber page_number,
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

[[nodiscard]] inline bool TryPeekPageView(const Pager& pager, PageNumber page_number,
                                          BtreePageGeometry geometry, BtreePageView& out,
                                          const PageFrame** frame_out = nullptr) noexcept {
  const PageFrame* const frame = pager.TryPeekCachedFrame(page_number);
  if (frame == nullptr) [[unlikely]] {
    return false;
  }
  const ByteView bytes = frame->bytes();
  if (bytes.size() != geometry.page_size().value() || frame->page_number() != page_number)
      [[unlikely]] {
    return false;
  }
  if (frame_out != nullptr) {
    *frame_out = frame;
  }
  const std::uint64_t key = BtreePageView::HeaderHintKey(page_number, geometry);
  const PageFrame::HeaderHint& hint = frame->header_hint();
  if (hint.key == key) [[likely]] {
    out = BtreePageView::FromCachedHeader(bytes, page_number, geometry, hint.word0, hint.word1);
    return true;
  }
  return TryPeekPageViewCold(*frame, page_number, geometry, key, out);
}

struct EncodedIntSpec {
  std::uint8_t serial_type = 0;
  std::uint8_t byte_len = 0;
};

[[nodiscard]] constexpr EncodedIntSpec SelectIntSpec(std::int64_t value,
                                                     bool allow_const_ints) noexcept {
  if (allow_const_ints && value == 0) {
    return EncodedIntSpec{.serial_type = 8U, .byte_len = 0U};
  }
  if (allow_const_ints && value == 1) {
    return EncodedIntSpec{.serial_type = 9U, .byte_len = 0U};
  }
  if (value >= -128 && value <= 127) {
    return EncodedIntSpec{.serial_type = 1U, .byte_len = 1U};
  }
  if (value >= -32768 && value <= 32767) {
    return EncodedIntSpec{.serial_type = 2U, .byte_len = 2U};
  }
  if (value >= -8388608 && value <= 8388607) {
    return EncodedIntSpec{.serial_type = 3U, .byte_len = 3U};
  }
  if (value >= std::numeric_limits<std::int32_t>::min() &&
      value <= std::numeric_limits<std::int32_t>::max()) {
    return EncodedIntSpec{.serial_type = 4U, .byte_len = 4U};
  }
  if (value >= -140737488355328LL && value <= 140737488355327LL) {
    return EncodedIntSpec{.serial_type = 5U, .byte_len = 6U};
  }
  return EncodedIntSpec{.serial_type = 6U, .byte_len = 8U};
}

inline void WriteSignedBigEndian(std::byte* dst, std::int64_t value, EncodedIntSpec spec) noexcept {
  const auto bits = std::bit_cast<std::uint64_t>(value);
  switch (spec.byte_len) {
    case 0U:
      return;
    case 1U:
      dst[0] = static_cast<std::byte>(bits & 0xFFU);
      return;
    case 2U: {
      const auto u16 = static_cast<std::uint16_t>(bits);
      const std::uint16_t be =
          std::endian::native == std::endian::little ? std::byteswap(u16) : u16;
      std::memcpy(dst, &be, sizeof(be));
      return;
    }
    case 3U:
      dst[0] = static_cast<std::byte>((bits >> 16U) & 0xFFU);
      dst[1] = static_cast<std::byte>((bits >> 8U) & 0xFFU);
      dst[2] = static_cast<std::byte>(bits & 0xFFU);
      return;
    case 4U: {
      const auto u32 = static_cast<std::uint32_t>(bits);
      const std::uint32_t be =
          std::endian::native == std::endian::little ? std::byteswap(u32) : u32;
      std::memcpy(dst, &be, sizeof(be));
      return;
    }
    case 6U: {
      dst[0] = static_cast<std::byte>((bits >> 40U) & 0xFFU);
      dst[1] = static_cast<std::byte>((bits >> 32U) & 0xFFU);
      const auto low32 = static_cast<std::uint32_t>(bits);
      const std::uint32_t be =
          std::endian::native == std::endian::little ? std::byteswap(low32) : low32;
      std::memcpy(dst + 2U, &be, sizeof(be));
      return;
    }
    default: {
      const std::uint64_t be =
          std::endian::native == std::endian::little ? std::byteswap(bits) : bits;
      std::memcpy(dst, &be, sizeof(be));
      return;
    }
  }
}

[[nodiscard]] inline std::int64_t ReadSignedBigEndian(const std::byte* src,
                                                      std::uint8_t serial_type) noexcept {
  switch (serial_type) {
    case 1U:
      return static_cast<std::int8_t>(std::to_integer<std::uint8_t>(src[0]));
    case 2U: {
      std::uint16_t raw = 0U;
      std::memcpy(&raw, src, sizeof(raw));
      return static_cast<std::int16_t>(
          std::endian::native == std::endian::little ? std::byteswap(raw) : raw);
    }
    case 3U: {
      const auto b0 = std::to_integer<std::uint8_t>(src[0]);
      const std::uint64_t sign = (b0 & 0x80U) != 0U ? 0xFFFFFFFFFF000000ULL : 0ULL;
      return std::bit_cast<std::int64_t>(
          sign | (static_cast<std::uint64_t>(b0) << 16U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(src[1])) << 8U) |
          static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(src[2])));
    }
    case 4U: {
      std::uint32_t raw = 0U;
      std::memcpy(&raw, src, sizeof(raw));
      return static_cast<std::int32_t>(
          std::endian::native == std::endian::little ? std::byteswap(raw) : raw);
    }
    case 5U: {
      const auto b0 = std::to_integer<std::uint8_t>(src[0]);
      const std::uint64_t sign = (b0 & 0x80U) != 0U ? 0xFFFF000000000000ULL : 0ULL;
      std::uint32_t low = 0U;
      std::memcpy(&low, src + 2U, sizeof(low));
      const std::uint32_t low_be =
          std::endian::native == std::endian::little ? std::byteswap(low) : low;
      return std::bit_cast<std::int64_t>(
          sign | (static_cast<std::uint64_t>(b0) << 40U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(src[1])) << 32U) |
          static_cast<std::uint64_t>(low_be));
    }
    case 6U: {
      std::uint64_t raw = 0U;
      std::memcpy(&raw, src, sizeof(raw));
      return std::bit_cast<std::int64_t>(
          std::endian::native == std::endian::little ? std::byteswap(raw) : raw);
    }
    case 8U:
      return 0;
    case 9U:
      return 1;
    default:
      return 0;
  }
}

struct LocatedIntField {
  std::size_t serial_type_offset = 0;
  std::size_t body_offset = 0;
  std::uint8_t serial_type = 0;
  std::uint8_t byte_len = 0;
  std::int64_t value = 0;
};

[[nodiscard]] bool TryLocateInlineIntField(ByteView payload, std::size_t target_field,
                                           bool allow_format4, LocatedIntField& out) noexcept {
  const std::byte* const base = payload.data();
  const std::size_t len = payload.size();
  if (len < 2U) {
    return false;
  }
  const auto hdr = std::to_integer<std::uint8_t>(base[0]);
  if (hdr >= 0x80U || hdr < 2U || hdr > len) {
    return false;
  }
  std::size_t pos = 1U;
  std::size_t offset = hdr;
  std::size_t field = 0U;
  while (pos < hdr) {
    const auto st = std::to_integer<std::uint8_t>(base[pos]);
    if (st >= 0x80U || st == 10U || st == 11U || (!allow_format4 && (st == 8U || st == 9U))) {
      return false;
    }
    std::size_t sz = 0U;
    if (st >= 12U) {
      sz = static_cast<std::size_t>((st - 12U) >> 1U);
    } else {
      static constexpr std::array<std::uint8_t, 10> kSizes{0, 1, 2, 3, 4, 6, 8, 8, 0, 0};
      sz = kSizes[st];
    }
    if (offset + sz > len) {
      return false;
    }
    if (field == target_field) {
      if ((st < 1U || st > 6U) && st != 8U && st != 9U) {
        return false;
      }
      out = LocatedIntField{
          .serial_type_offset = pos,
          .body_offset = offset,
          .serial_type = st,
          .byte_len = static_cast<std::uint8_t>(sz),
          .value = ReadSignedBigEndian(base + offset, st),
      };
      return true;
    }
    offset += sz;
    ++pos;
    ++field;
  }
  return false;
}

[[nodiscard]] bool TryAnalyzeFastTablePointInsert(const BytecodeProgram& program,
                                                  VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.data() == nullptr || insns.size() < 7U || program.write_cursors().size() != 1U ||
      !program.cursors().empty() || !program.sorters().empty() || !program.aggregates().empty() ||
      program.uses_statement_journal()) {
    return false;
  }
  const WriteCursorId wc_id{0};
  const WriteCursorDescriptor& wdesc = program.write_cursor(wc_id);
  if (wdesc.storage != WriteCursorStorageKind::kRowIdTable || wdesc.pending_root ||
      wdesc.columns.empty() || wdesc.columns.size() > kMaxFastInsertCols) {
    return false;
  }
  for (const WriteColumnDescriptor& col : wdesc.columns) {
    if (col.is_virtual) {
      return false;
    }
  }

  std::array<FastInsertSource, kMaxTrackedRegs> reg_sources{};
  std::size_t pos = 0U;
  while (pos < insns.size()) {
    if (const auto* lp = std::get_if<LoadParameterInstruction>(&insns[pos]); lp != nullptr) {
      if (lp->output.value() >= kMaxTrackedRegs) {
        return false;
      }
      reg_sources[lp->output.value()] = FastInsertSource{
          .kind = FastInsertSource::Kind::kParameter,
          .index = lp->parameter.value(),
      };
      ++pos;
      continue;
    }
    if (const auto* lc = std::get_if<LoadConstantInstruction>(&insns[pos]); lc != nullptr) {
      if (lc->output.value() >= kMaxTrackedRegs) {
        return false;
      }
      reg_sources[lc->output.value()] = FastInsertSource{
          .kind = FastInsertSource::Kind::kConstant,
          .index = lc->constant.value(),
      };
      ++pos;
      continue;
    }
    break;
  }
  if (pos + 6U != insns.size()) {
    return false;
  }
  const auto* open_wc = std::get_if<OpenWriteCursorInstruction>(&insns[pos]);
  const auto* resolve = std::get_if<ResolveInsertRowIdInstruction>(&insns[pos + 1U]);
  const auto* build = std::get_if<BuildTableRecordInstruction>(&insns[pos + 2U]);
  const auto* ins = std::get_if<InsertTableInstruction>(&insns[pos + 3U]);
  const auto* close_wc = std::get_if<CloseWriteCursorInstruction>(&insns[pos + 4U]);
  const auto* halt = std::get_if<HaltInstruction>(&insns[pos + 5U]);
  if (open_wc == nullptr || resolve == nullptr || build == nullptr || ins == nullptr ||
      close_wc == nullptr || halt == nullptr) {
    return false;
  }
  if (open_wc->cursor != wc_id || resolve->cursor != wc_id || resolve->autoinc_max.has_value() ||
      resolve->input.value() >= kMaxTrackedRegs || build->cursor != wc_id ||
      build->value_count != wdesc.columns.size() || ins->cursor != wc_id ||
      ins->rowid != resolve->output || ins->record != build->output || close_wc->cursor != wc_id) {
    return false;
  }
  const FastInsertSource rid_src = reg_sources[resolve->input.value()];
  if (rid_src.kind != FastInsertSource::Kind::kParameter) {
    return false;
  }

  FastTablePointInsertPlan plan{};
  plan.write_cursor = wc_id;
  plan.rowid_param = ParameterId{rid_src.index};
  plan.affinity_mode = build->affinity_mode;
  plan.col_count = static_cast<std::uint8_t>(wdesc.columns.size());
  for (std::uint8_t i = 0U; i < plan.col_count; ++i) {
    const std::uint32_t reg = build->first_value.value() + i;
    if (reg >= kMaxTrackedRegs || reg_sources[reg].kind == FastInsertSource::Kind::kNone) {
      return false;
    }
    plan.sources[i] = reg_sources[reg];
  }
  out.kind = FastKernelKind::kFastTablePointInsert;
  out.entry_pc = 0U;
  out.fast_table_insert = plan;
  return true;
}

[[nodiscard]] bool TryAnalyzeFastTablePointUpdate(const BytecodeProgram& program,
                                                  VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.data() == nullptr || insns.size() < 15U || program.write_cursors().size() != 1U ||
      program.cursors().size() != 1U || !program.sorters().empty() ||
      !program.aggregates().empty() || program.uses_statement_journal()) {
    return false;
  }
  const WriteCursorId wc_id{0};
  const CursorId rc_id{0};
  const WriteCursorDescriptor& wdesc = program.write_cursor(wc_id);
  const ReadCursorDescriptor& rdesc = program.cursor(rc_id);
  if (wdesc.storage != WriteCursorStorageKind::kRowIdTable || wdesc.pending_root ||
      rdesc.storage != CursorStorageKind::kRowIdTable || rdesc.root_page != wdesc.root_page ||
      wdesc.columns.empty() || wdesc.columns.size() > kMaxFastInsertCols) {
    return false;
  }
  for (const WriteColumnDescriptor& col : wdesc.columns) {
    if (col.is_virtual) {
      return false;
    }
  }

  const auto* open_wc = std::get_if<OpenWriteCursorInstruction>(&insns[0]);
  const auto* open_rc = std::get_if<OpenReadCursorInstruction>(&insns[1]);
  const auto* load_param = std::get_if<LoadParameterInstruction>(&insns[2]);
  const auto* seek = std::get_if<SeekRowIdInstruction>(&insns[3]);
  const auto* read_rid = std::get_if<ReadRowIdInstruction>(&insns[4]);
  if (open_wc == nullptr || open_rc == nullptr || load_param == nullptr || seek == nullptr ||
      read_rid == nullptr) {
    return false;
  }
  if (open_wc->cursor != wc_id || open_rc->cursor != rc_id || seek->cursor != rc_id ||
      seek->mode != RowIdSeekMode::kEqual || seek->key != load_param->output ||
      !EndsWithCloseAndHalt(insns, seek->missing_target.value()) || read_rid->cursor != rc_id) {
    return false;
  }

  const std::size_t col_count = wdesc.columns.size();
  if (5U + col_count + 8U > insns.size()) {
    return false;
  }
  std::uint32_t first_val_reg = 0U;
  for (std::size_t i = 0U; i < col_count; ++i) {
    const auto* rf = std::get_if<ReadFieldInstruction>(&insns[5U + i]);
    if (rf == nullptr || rf->cursor != rc_id || rf->field.value() >= rdesc.fields.size()) {
      return false;
    }
    if (i == 0U) {
      first_val_reg = rf->output.value();
    } else if (rf->output.value() != first_val_reg + i) {
      return false;
    }
    const CursorFieldSource& src = rdesc.fields[rf->field.value()];
    const WriteColumnDescriptor& wcol = wdesc.columns[i];
    if (wcol.rowid_alias) {
      if (src.kind != CursorFieldSourceKind::kRowId) {
        return false;
      }
    } else {
      if (src.kind != CursorFieldSourceKind::kRecordField || src.record_field != i) {
        return false;
      }
    }
  }
  std::size_t pos = 5U + col_count;
  const auto* close_rc = std::get_if<CloseCursorInstruction>(&insns[pos]);
  if (close_rc == nullptr || close_rc->cursor != rc_id) {
    return false;
  }
  ++pos;

  // Match simple integer binary update of a single non-rowid column:
  //   copy r_col -> r_tmp (optional)
  //   load_constant k_int -> r_const
  //   binary op r_lhs, r_rhs -> r_col
  std::optional<std::uint32_t> copied_from_col;
  std::optional<RegisterId> copied_to_reg;
  std::optional<RegisterId> const_reg;
  std::int64_t const_val = 0;
  for (int step = 0; step < 2 && pos < insns.size(); ++step) {
    if (const auto* cp = std::get_if<CopyInstruction>(&insns[pos]);
        cp != nullptr && !copied_to_reg.has_value()) {
      const std::uint32_t in_r = cp->input.value();
      if (in_r < first_val_reg || in_r >= first_val_reg + col_count) {
        return false;
      }
      copied_from_col = in_r - first_val_reg;
      copied_to_reg = cp->output;
      ++pos;
      continue;
    }
    if (const auto* lc = std::get_if<LoadConstantInstruction>(&insns[pos]);
        lc != nullptr && !const_reg.has_value()) {
      const SqlValue& cv = program.constant(lc->constant);
      if (cv.type() != SqlValueType::kInteger) {
        return false;
      }
      const_val = SqlValueAccess::Integer(cv);
      const_reg = lc->output;
      ++pos;
      continue;
    }
    break;
  }
  if (!const_reg.has_value() || pos + 5U > insns.size()) {
    return false;
  }
  const auto* bin = std::get_if<BinaryInstruction>(&insns[pos]);
  const auto* build = std::get_if<BuildTableRecordInstruction>(&insns[pos + 1U]);
  const auto* upd = std::get_if<UpdateTableInstruction>(&insns[pos + 2U]);
  const auto* close_wc = std::get_if<CloseWriteCursorInstruction>(&insns[pos + 3U]);
  const auto* halt = std::get_if<HaltInstruction>(&insns[pos + 4U]);
  if (bin == nullptr || build == nullptr || upd == nullptr || close_wc == nullptr ||
      halt == nullptr) {
    return false;
  }
  if (!IsSupportedIntBinaryOp(bin->operation) || bin->right != *const_reg) {
    return false;
  }
  const std::uint32_t target_out = bin->output.value();
  if (target_out < first_val_reg || target_out >= first_val_reg + col_count) {
    return false;
  }
  const std::uint32_t updated_col = target_out - first_val_reg;
  const bool lhs_matches = (copied_to_reg.has_value() && bin->left == *copied_to_reg &&
                            copied_from_col.has_value() && *copied_from_col == updated_col) ||
                           (bin->left.value() == target_out);
  if (!lhs_matches) {
    return false;
  }
  const WriteColumnDescriptor& ucol = wdesc.columns[updated_col];
  if (ucol.rowid_alias ||
      (ucol.affinity != TypeAffinity::kNone && ucol.affinity != TypeAffinity::kInteger &&
       ucol.affinity != TypeAffinity::kNumeric)) {
    return false;
  }
  if (build->cursor != wc_id || build->first_value.value() != first_val_reg ||
      build->value_count != col_count || upd->cursor != wc_id ||
      upd->old_rowid != read_rid->output || upd->new_rowid != read_rid->output ||
      upd->record != build->output || close_wc->cursor != wc_id) {
    return false;
  }

  out.kind = FastKernelKind::kFastTablePointUpdate;
  out.entry_pc = 0U;
  out.fast_table_update = FastTablePointUpdatePlan{
      .write_cursor = wc_id,
      .read_cursor = rc_id,
      .param = load_param->parameter,
      .updated_record_field = updated_col,
      .binary_op = bin->operation,
      .rhs_const = const_val,
  };
  return true;
}

[[nodiscard]] bool TryAnalyzeFastBulkIntIndexBuild(const BytecodeProgram& program,
                                                   VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.data() == nullptr || insns.size() < 10U || program.sorters().empty() ||
      program.write_cursors().empty()) {
    return false;
  }
  for (std::size_t next_idx = 0U; next_idx + 4U < insns.size(); ++next_idx) {
    const auto* next = std::get_if<NextInstruction>(&insns[next_idx]);
    if (next == nullptr) {
      continue;
    }
    const std::uint32_t loop_pc = next->next_target.value();
    if (loop_pc + 3U != next_idx) {
      continue;
    }
    const CursorId tbl_c = next->cursor;
    const ReadCursorDescriptor& tbl_desc = program.cursor(tbl_c);
    if (tbl_desc.storage != CursorStorageKind::kRowIdTable) {
      continue;
    }
    const auto* ins_sort = std::get_if<InsertSorterInstruction>(&insns[loop_pc + 2U]);
    if (ins_sort == nullptr || ins_sort->value_count != 2U) {
      continue;
    }
    const SorterId sid = ins_sort->sorter;
    const OrderingRecordDescriptor& sdesc = program.sorter(sid);
    if (!sdesc.index_refill_cursor.has_value() || sdesc.field_count != 2U ||
        sdesc.key_columns.empty() || sdesc.key_field_count > 2U || sdesc.key_columns.size() > 2U ||
        (sdesc.key_columns.size() == 2U &&
         sdesc.key_columns[1].order != BytecodeSortOrder::kAscending)) {
      continue;
    }
    const WriteCursorId idx_wc = *sdesc.index_refill_cursor;
    const WriteCursorDescriptor& wdesc = program.write_cursor(idx_wc);
    if (wdesc.storage != WriteCursorStorageKind::kIndex || wdesc.key_term_count != 1U ||
        wdesc.index_columns.size() != 2U ||
        wdesc.index_columns[1].order != BytecodeSortOrder::kAscending) {
      continue;
    }

    // Verify loop_pc and loop_pc+1 read key -> first_value and rowid -> first_value+1 (in either
    // order).
    const RegisterId key_reg = ins_sort->first_value;
    const RegisterId rid_reg{key_reg.value() + 1U};
    std::optional<FastReadColumn> key_col;
    bool got_rowid = false;
    for (std::size_t k = loop_pc; k < loop_pc + 2U; ++k) {
      if (const auto* rr = std::get_if<ReadRowIdInstruction>(&insns[k]);
          rr != nullptr && rr->cursor == tbl_c && rr->output == rid_reg) {
        got_rowid = true;
      } else if (const auto* rf = std::get_if<ReadFieldInstruction>(&insns[k]);
                 rf != nullptr && rf->cursor == tbl_c &&
                 rf->field.value() < tbl_desc.fields.size()) {
        const CursorFieldSource& src = tbl_desc.fields[rf->field.value()];
        if (rf->output == rid_reg && src.kind == CursorFieldSourceKind::kRowId) {
          got_rowid = true;
        } else if (rf->output == key_reg && src.kind == CursorFieldSourceKind::kRecordField &&
                   src.record_field <= kMaxInlineFieldIndex) {
          key_col = FastReadColumn{
              .kind = FastReadSourceKind::kRecordField,
              .record_field = src.record_field,
          };
        }
      }
    }
    if (!got_rowid || !key_col.has_value()) {
      continue;
    }

    // Verify immediately following sorter refill loop:
    //   next_idx + 1: RewindSorter(sid, empty_target == next_idx + 4)
    //   next_idx + 2: InsertSorterIndex(sid)
    //   next_idx + 3: NextSorter(sid -> next_idx + 2)
    const auto* rew = std::get_if<RewindSorterInstruction>(&insns[next_idx + 1U]);
    const auto* isi = std::get_if<InsertSorterIndexInstruction>(&insns[next_idx + 2U]);
    const auto* nxts = std::get_if<NextSorterInstruction>(&insns[next_idx + 3U]);
    if (rew == nullptr || isi == nullptr || nxts == nullptr || rew->sorter != sid ||
        isi->sorter != sid || nxts->sorter != sid || rew->empty_target.value() != next_idx + 4U ||
        nxts->next_target.value() != next_idx + 2U) {
      continue;
    }

    out.kind = FastKernelKind::kFastBulkIntIndexBuild;
    out.entry_pc = loop_pc;
    out.bulk_int_index = FastBulkIntIndexBuildPlan{
        .table_cursor = tbl_c,
        .index_write_cursor = idx_wc,
        .sorter = sid,
        .loop_pc = loop_pc,
        .exit_pc = static_cast<std::uint32_t>(next_idx + 4U),
        .key_col = *key_col,
        .descending = sdesc.key_columns[0].order == BytecodeSortOrder::kDescending,
        .unique = wdesc.unique,
    };
    return true;
  }
  return false;
}

[[nodiscard]] inline std::uint64_t SortableInt64Key(std::int64_t value, bool descending) noexcept {
  const std::uint64_t flipped = std::bit_cast<std::uint64_t>(value) ^ (std::uint64_t{1} << 63U);
  return descending ? ~flipped : flipped;
}

void StableRadixSortBulkPairs(std::vector<BulkIndexInt64Pair>& pairs, std::uint64_t diff_mask,
                              bool descending) {
  const std::size_t n = pairs.size();
  if (n <= 1U || diff_mask == 0U) {
    return;
  }
  if (n <= 64U) {
    std::ranges::stable_sort(
        pairs, [descending](const BulkIndexInt64Pair& a, const BulkIndexInt64Pair& b) noexcept {
          return descending ? (a.key > b.key) : (a.key < b.key);
        });
    return;
  }
  std::vector<BulkIndexInt64Pair> scratch(n);
  BulkIndexInt64Pair* src = pairs.data();
  BulkIndexInt64Pair* dst = scratch.data();
  bool swapped = false;
  for (unsigned byte = 0U; byte < 8U; ++byte) {
    const unsigned shift = byte * 8U;
    if (((diff_mask >> shift) & 0xFFU) == 0U) {
      continue;
    }
    std::array<std::uint32_t, 256> counts{};
    for (std::size_t i = 0U; i < n; ++i) {
      const std::uint64_t k = SortableInt64Key(src[i].key, descending);
      ++counts[(k >> shift) & 0xFFU];
    }
    std::uint32_t sum = 0U;
    for (std::uint32_t& c : counts) {
      const std::uint32_t prev = c;
      c = sum;
      sum += prev;
    }
    for (std::size_t i = 0U; i < n; ++i) {
      const std::uint64_t k = SortableInt64Key(src[i].key, descending);
      dst[counts[(k >> shift) & 0xFFU]++] = src[i];
    }
    std::swap(src, dst);
    swapped = !swapped;
  }
  if (swapped) {
    pairs.swap(scratch);
  }
}

enum class UpdatePeekStatus : std::uint8_t {
  kFallback = 0,
  kNotFound = 1,
  kFound = 2,
};

[[nodiscard]] UpdatePeekStatus PeekTableLeafForUpdate(const Pager& pager, BtreePageGeometry geom,
                                                      PageNumber root_page, std::int64_t rowid,
                                                      PageNumber& leaf_page_out,
                                                      const PageFrame*& leaf_frame_out,
                                                      ByteView& payload_out) noexcept {
  BtreePageView cur = BtreePageView::FromCachedHeader(
      {}, root_page, geom, static_cast<std::uint64_t>(BtreePageType::kLeafTable), 0U);
  const PageFrame* cur_frame = nullptr;
  if (!TryPeekPageView(pager, root_page, geom, cur, &cur_frame) || !cur.is_table()) {
    return UpdatePeekStatus::kFallback;
  }
  if (cur.cell_count() == 0U) {
    return cur.is_leaf() ? UpdatePeekStatus::kNotFound : UpdatePeekStatus::kFallback;
  }
  std::size_t depth = 0U;
  while (true) {
    BtreePageSearchResult search{};
    if (!cur.TrySearchRowid(rowid, search)) {
      return UpdatePeekStatus::kFallback;
    }
    if (cur.is_leaf()) {
      if (search.comparison != 0) {
        return UpdatePeekStatus::kNotFound;
      }
      if (!cur.TryDecodeLeafLocalCell(search.cell_index, payload_out)) {
        return UpdatePeekStatus::kFallback;
      }
      leaf_page_out = cur.page_number();
      leaf_frame_out = cur_frame;
      return UpdatePeekStatus::kFound;
    }
    ++depth;
    if (depth >= kMaxPeekDepth) [[unlikely]] {
      return UpdatePeekStatus::kFallback;
    }
    PageNumber child{};
    if (!cur.TryReadInteriorChild(search.insertion_index, child)) {
      return UpdatePeekStatus::kFallback;
    }
    BtreePageView next_page = cur;
    const PageFrame* next_frame = nullptr;
    if (!TryPeekPageView(pager, child, geom, next_page, &next_frame) || !next_page.is_table()) {
      return UpdatePeekStatus::kFallback;
    }
    cur = next_page;
    cur_frame = next_frame;
  }
}

}  // namespace

bool Vm::Impl::TryAnalyzeWriteKernels() noexcept {
  if (TryAnalyzeFastTablePointInsert(*program_, fast_kernels_)) {
    return true;
  }
  if (TryAnalyzeFastTablePointUpdate(*program_, fast_kernels_)) {
    return true;
  }
  return TryAnalyzeFastBulkIntIndexBuild(*program_, fast_kernels_);
}

bool Vm::Impl::TryRunZeroPinPointMutationFast(VmStep& step_out) noexcept {
  if (writer_ == nullptr || pager_ == nullptr) {
    return false;
  }
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::kFour;

  if (fast_kernels_.kind == FastKernelKind::kFastTablePointInsert) {
    const FastTablePointInsertPlan& plan = fast_kernels_.fast_table_insert;
    if (record_build_buffer_.size().value() < kMinInsertBuildBufferBytes) {
      return false;
    }
    const SqlValue& rid_val = parameters_[plan.rowid_param.value()];
    if (rid_val.type() != SqlValueType::kInteger) {
      return false;
    }
    const std::int64_t rowid = SqlValueAccess::Integer(rid_val);
    const WriteCursorDescriptor& wdesc = program_->write_cursor(plan.write_cursor);
    const bool apply_affinity = plan.affinity_mode == TableRecordAffinityMode::kApplyColumnAffinity;
    std::byte* const dst = record_build_buffer_.mutable_view().data();
    const std::size_t header_size = 1U + plan.col_count;
    dst[0] = static_cast<std::byte>(header_size);
    std::size_t pos = header_size;

    for (std::uint8_t i = 0U; i < plan.col_count; ++i) {
      const WriteColumnDescriptor& col = wdesc.columns[i];
      if (col.rowid_alias) {
        dst[1U + i] = std::byte{0};
        continue;
      }
      const FastInsertSource src_ref = plan.sources[i];
      const SqlValue& src = (src_ref.kind == FastInsertSource::Kind::kParameter)
                                ? parameters_[src_ref.index]
                                : program_->constant(ConstantId{src_ref.index});
      const SqlValueType stype = src.type();
      if (col.not_null && stype == SqlValueType::kNull) {
        return false;
      }
      const bool noop_affinity =
          !apply_affinity || stype == SqlValueType::kNull || stype == SqlValueType::kBlob ||
          col.affinity == TypeAffinity::kNone || col.affinity == TypeAffinity::kBlob ||
          (stype == SqlValueType::kInteger &&
           (col.affinity == TypeAffinity::kInteger || col.affinity == TypeAffinity::kNumeric)) ||
          (stype == SqlValueType::kText && col.affinity == TypeAffinity::kText);
      if (!noop_affinity) {
        return false;
      }
      switch (stype) {
        case SqlValueType::kNull:
          dst[1U + i] = std::byte{0};
          break;
        case SqlValueType::kInteger: {
          const std::int64_t v = SqlValueAccess::Integer(src);
          const EncodedIntSpec spec = SelectIntSpec(v, allow_format4);
          if (pos + spec.byte_len > kMinInsertBuildBufferBytes) {
            return false;
          }
          dst[1U + i] = static_cast<std::byte>(spec.serial_type);
          WriteSignedBigEndian(dst + pos, v, spec);
          pos += spec.byte_len;
          break;
        }
        case SqlValueType::kReal: {
          if (pos + 8U > kMinInsertBuildBufferBytes) {
            return false;
          }
          dst[1U + i] = std::byte{7};
          const auto bits = std::bit_cast<std::uint64_t>(SqlValueAccess::Real(src));
          const std::uint64_t be =
              std::endian::native == std::endian::little ? std::byteswap(bits) : bits;
          std::memcpy(dst + pos, &be, sizeof(be));
          pos += 8U;
          break;
        }
        case SqlValueType::kText: {
          const std::string_view sv = SqlValueAccess::Text(src).bytes();
          const std::size_t st = 13U + (sv.size() * 2U);
          if (st >= 0x80U || pos + sv.size() > kMinInsertBuildBufferBytes) {
            return false;
          }
          dst[1U + i] = static_cast<std::byte>(st);
          if (!sv.empty()) {
            std::memcpy(dst + pos, sv.data(), sv.size());
            pos += sv.size();
          }
          break;
        }
        case SqlValueType::kBlob: {
          const ByteView bv = SqlValueAccess::Blob(src);
          const std::size_t st = 12U + (bv.size() * 2U);
          if (st >= 0x80U || pos + bv.size() > kMinInsertBuildBufferBytes) {
            return false;
          }
          dst[1U + i] = static_cast<std::byte>(st);
          if (!bv.empty()) {
            std::memcpy(dst + pos, bv.data(), bv.size());
            pos += bv.size();
          }
          break;
        }
      }
    }

    const PageNumber root_pg{wdesc.root_page.value()};
    if (!writer_->TryInsertTableRightmostFast(root_pg, rowid, ByteView{dst, pos})) {
      return false;
    }
    ++column_write_counter_;
    if (program_->mutation_result().publishes_changes) {
      if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
        return false;
      }
      ++change_count_;
    }
    if (program_->mutation_result().publishes_last_insert_rowid) {
      last_insert_rowid_event_ = rowid;
    }
    executed_instruction_count_ += static_cast<std::uint64_t>(program_->instructions().size());
    execution_data_version_.reset();
    execution_dirty_ = false;
    state_ = VmState::kDone;
    step_out = VmStep::kDone;
    return true;
  }

  if (fast_kernels_.kind == FastKernelKind::kFastTablePointUpdate) {
    const FastTablePointUpdatePlan& plan = fast_kernels_.fast_table_update;
    const SqlValue& param = parameters_[plan.param.value()];
    if (param.type() == SqlValueType::kNull) {
      executed_instruction_count_ += 6U;
      execution_data_version_.reset();
      execution_dirty_ = false;
      state_ = VmState::kDone;
      step_out = VmStep::kDone;
      return true;
    }
    if (param.type() != SqlValueType::kInteger) {
      return false;
    }
    const DatabaseHeader* const hdr = pager_->TryHeaderFast();
    if (hdr == nullptr || hdr->text_encoding() != 1U) {
      return false;
    }
    const std::size_t ps = hdr->page_size().value();
    const std::size_t us = hdr->usable_size().value();
    if (ps != cached_geom_page_size_ || us != cached_geom_usable_size_) [[unlikely]] {
      const auto g = BtreePageGeometry::TryCreateFast(hdr->page_size(), hdr->usable_size());
      if (!g.has_value()) {
        return false;
      }
      cached_geom_ = *g;
      cached_geom_page_size_ = ps;
      cached_geom_usable_size_ = us;
    }
    const PageNumber root_pg{program_->write_cursor(plan.write_cursor).root_page.value()};
    if (!writer_->TryValidateTableWriteRootFast(root_pg)) {
      return false;
    }
    const std::int64_t rowid = SqlValueAccess::Integer(param);
    PageNumber leaf_page{};
    const PageFrame* leaf_frame = nullptr;
    ByteView local_payload{};
    const UpdatePeekStatus pst = PeekTableLeafForUpdate(*pager_, cached_geom_, root_pg, rowid,
                                                        leaf_page, leaf_frame, local_payload);
    if (pst == UpdatePeekStatus::kFallback) {
      return false;
    }
    if (pst == UpdatePeekStatus::kNotFound) {
      executed_instruction_count_ += 6U;
      execution_data_version_.reset();
      execution_dirty_ = false;
      state_ = VmState::kDone;
      step_out = VmStep::kDone;
      return true;
    }
    if (leaf_frame == nullptr || !leaf_frame->dirty()) {
      return false;
    }
    LocatedIntField field{};
    if (!TryLocateInlineIntField(local_payload, plan.updated_record_field, allow_format4, field)) {
      return false;
    }
    std::int64_t new_val = 0;
    if (!ApplyFastIntBinaryOp(plan.binary_op, field.value, plan.rhs_const, new_val)) {
      return false;
    }
    const EncodedIntSpec new_spec = SelectIntSpec(new_val, allow_format4);
    if (new_spec.byte_len != field.byte_len) {
      return false;
    }
    const auto payload_off =
        static_cast<std::size_t>(local_payload.data() - leaf_frame->bytes().data());
    const MutableByteView writable =
        pager_->TryBorrowUnpinnedWritableBytes(leaf_page, /*preserve_header_hint=*/true);
    if (writable.empty() || payload_off + field.serial_type_offset >= writable.size() ||
        payload_off + field.body_offset + new_spec.byte_len > writable.size()) {
      return false;
    }
    writable[payload_off + field.serial_type_offset] = static_cast<std::byte>(new_spec.serial_type);
    WriteSignedBigEndian(writable.data() + payload_off + field.body_offset, new_val, new_spec);
    ++column_write_counter_;
    if (program_->mutation_result().publishes_changes) {
      if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
        return false;
      }
      ++change_count_;
    }
    executed_instruction_count_ += static_cast<std::uint64_t>(program_->instructions().size());
    execution_data_version_.reset();
    execution_dirty_ = false;
    state_ = VmState::kDone;
    step_out = VmStep::kDone;
    return true;
  }

  return false;
}

Result<Vm::Impl::FastKernelOutcome> Vm::Impl::TryRunBulkIntIndexBuild(
    std::uint64_t& step_instruction_count) {
  const FastBulkIntIndexBuildPlan& plan = fast_kernels_.bulk_int_index;
  if (writer_ == nullptr || pager_ == nullptr ||
      record_options_.schema_format != RecordSchemaFormat::kFour) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                             .disable_fast_entry = true};
  }
  RuntimeCursor& tbl_rt = cursors_[plan.table_cursor.value()];
  if (tbl_rt.row_state != RuntimeCursor::RowState::Ordinary) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                             .disable_fast_entry = true};
  }
  auto* tbl_cursor = std::get_if<TableBtreeCursor>(&tbl_rt.storage);
  if (tbl_cursor == nullptr || !tbl_cursor->valid()) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                             .disable_fast_entry = true};
  }
  RuntimeWriteCursor& idx_w = WriteCursor(plan.index_write_cursor);
  if (!idx_w.index.has_value() || idx_w.index_refill.has_value()) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                             .disable_fast_entry = true};
  }
  const std::optional<RecordSorter>& sorter = sorters_[plan.sorter.value()];
  if (!sorter.has_value() || sorter->record_count() != 0U) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                             .disable_fast_entry = true};
  }

  const auto rewind_and_fallback = [&]() -> Result<FastKernelOutcome> {
    tbl_rt.ClearRecordCache();
    auto rew = tbl_cursor->First();
    if (!rew.has_value()) {
      return std::unexpected(std::move(rew.error()));
    }
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                             .disable_fast_entry = true};
  };

  try {
    std::vector<BulkIndexInt64Pair> pairs;
    pairs.reserve(1024U);
    bool have_first = false;
    std::uint64_t first_key_u = 0U;
    std::uint64_t diff_mask = 0U;
    std::int64_t prev_rowid = 0;

    while (true) {
      if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
        return std::unexpected(VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
      }
      BtreeLeafBatch batch{};
      if (!tbl_cursor->TryBorrowLeafBatch(batch)) {
        return rewind_and_fallback();
      }
      if (pairs.size() + (batch.cell_count - batch.current_index) > kMaxBulkIndexPairs) {
        return rewind_and_fallback();
      }
      for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
        ByteView payload{};
        std::int64_t rowid = 0;
        if (!batch.page->TryDecodeLeafLocalCell(idx, payload, &rowid)) {
          return rewind_and_fallback();
        }
        const FastRecordScalar k =
            TryReadInlineRecordField(payload, plan.key_col.record_field, true);
        if (k.kind != FastRecordScalarKind::kInteger) {
          return rewind_and_fallback();
        }
        const std::uint64_t ku = SortableInt64Key(k.integer_value, plan.descending);
        if (!have_first) {
          have_first = true;
          first_key_u = ku;
          prev_rowid = rowid;
        } else {
          if (rowid <= prev_rowid) {
            return rewind_and_fallback();
          }
          prev_rowid = rowid;
          diff_mask |= (ku ^ first_key_u);
        }
        pairs.push_back(BulkIndexInt64Pair{.key = k.integer_value, .rowid = rowid});
      }
      tbl_cursor->CommitLeafIndex(batch.cell_count - 1U);
      auto next = tbl_cursor->Next();
      if (!next.has_value()) {
        return std::unexpected(std::move(next.error()));
      }
      if (!*next) {
        break;
      }
    }

    StableRadixSortBulkPairs(pairs, diff_mask, plan.descending);
    if (plan.unique) {
      for (std::size_t i = 1U; i < pairs.size(); ++i) {
        if (pairs[i].key == pairs[i - 1U].key) {
          return std::unexpected(VmError(ErrorCode::kConstraint, "UNIQUE constraint failed"));
        }
      }
    }

    const PageNumber index_root = idx_w.index->root_page();
    auto built = writer_->TryBulkBuildInt64Index(index_root, pairs);
    if (!built.has_value()) {
      return std::unexpected(std::move(built.error()));
    }
    if (!*built) {
      return rewind_and_fallback();
    }

    tbl_rt.ClearRecordCache();
    ++column_write_counter_;
    step_instruction_count += static_cast<std::uint64_t>(pairs.size()) * 6U + 4U;
    return FastKernelOutcome{
        .kind = FastKernelOutcome::Kind::kJumpToPc,
        .next_pc = plan.exit_pc,
    };
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
