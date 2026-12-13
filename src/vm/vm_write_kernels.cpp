#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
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
#include "vm_kernel_helpers.hpp"
#include "vm_scan_kernels.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::ApplyFastIntBinaryOp;
using vm_detail::FastBulkIntIndexBuildPlan;
using vm_detail::FastInsertSource;
using vm_detail::FastKernelKind;
using vm_detail::FastReadColumn;
using vm_detail::FastReadSourceKind;
using vm_detail::FastTablePointInsertPlan;
using vm_detail::FastTablePointUpdatePlan;
using vm_detail::FastUnfilteredTableDeletePlan;
using vm_detail::IsSupportedIntBinaryOp;
using vm_detail::kMaxFastInsertCols;
using vm_detail::RefreshCachedPagerGeometry;
using vm_detail::RuntimeCursor;
using vm_detail::RuntimeWriteCursor;
using vm_detail::TryPeekPageView;
using vm_detail::VmError;
using vm_detail::VmFastKernelPlan;

constexpr std::uint32_t kMaxInlineFieldIndex = 7U;
constexpr std::size_t kMaxPeekDepth = 20U;
constexpr std::size_t kMaxTrackedRegs = 64U;
constexpr std::size_t kMaxBulkIndexPairs = 262144U;
constexpr std::size_t kMinInsertBuildBufferBytes = 1024U;

[[nodiscard]] bool EndsWithCloseAndHalt(std::span<const Instruction> insns,
                                        std::size_t start) noexcept {
  return vm_detail::EndsWithCloseAndHalt(insns, start, /*allow_close_write=*/true);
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
    const std::size_t sz = st >= 12U ? static_cast<std::size_t>((st - 12U) >> 1U)
                                     : static_cast<std::size_t>(RecordSmallSerialTypeByteSize(st));
    if (offset + sz > len) {
      return false;
    }
    if (field == target_field) {
      if (!IsRecordIntSerialType(st, allow_format4)) {
        return false;
      }
      out = LocatedIntField{
          .serial_type_offset = pos,
          .body_offset = offset,
          .serial_type = st,
          .byte_len = static_cast<std::uint8_t>(sz),
          .value = DecodeRecordSignedInt(base + offset, st),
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
  if (wdesc.storage != WriteCursorStorageKind::RowIdTable || wdesc.pending_root ||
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
    if (const auto* lp = InstructionAs<LoadParameterInstruction>(&insns[pos]); lp != nullptr) {
      if (lp->output.value() >= kMaxTrackedRegs) {
        return false;
      }
      reg_sources[lp->output.value()] = FastInsertSource{
          .kind = FastInsertSource::Kind::Parameter,
          .index = lp->parameter.value(),
      };
      ++pos;
      continue;
    }
    if (const auto* lc = InstructionAs<LoadConstantInstruction>(&insns[pos]); lc != nullptr) {
      if (lc->output.value() >= kMaxTrackedRegs) {
        return false;
      }
      reg_sources[lc->output.value()] = FastInsertSource{
          .kind = FastInsertSource::Kind::Constant,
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
  const auto* open_wc = InstructionAs<OpenWriteCursorInstruction>(&insns[pos]);
  const auto* resolve = InstructionAs<ResolveInsertRowIdInstruction>(&insns[pos + 1U]);
  const auto* build = InstructionAs<BuildTableRecordInstruction>(&insns[pos + 2U]);
  const auto* ins = InstructionAs<InsertTableInstruction>(&insns[pos + 3U]);
  const auto* close_wc = InstructionAs<CloseWriteCursorInstruction>(&insns[pos + 4U]);
  const auto* halt = InstructionAs<HaltInstruction>(&insns[pos + 5U]);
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
  if (rid_src.kind != FastInsertSource::Kind::Parameter) {
    return false;
  }

  FastTablePointInsertPlan plan{};
  plan.write_cursor = wc_id;
  plan.rowid_param = ParameterId{rid_src.index};
  plan.affinity_mode = build->affinity_mode;
  plan.col_count = static_cast<std::uint8_t>(wdesc.columns.size());
  for (std::uint8_t i = 0U; i < plan.col_count; ++i) {
    const std::uint32_t reg = build->first_value.value() + i;
    if (reg >= kMaxTrackedRegs || reg_sources[reg].kind == FastInsertSource::Kind::None) {
      return false;
    }
    plan.sources[i] = reg_sources[reg];
  }
  out.kind = FastKernelKind::FastTablePointInsert;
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
  if (wdesc.storage != WriteCursorStorageKind::RowIdTable || wdesc.pending_root ||
      rdesc.storage != CursorStorageKind::RowIdTable || rdesc.root_page != wdesc.root_page ||
      wdesc.columns.empty() || wdesc.columns.size() > kMaxFastInsertCols) {
    return false;
  }
  for (const WriteColumnDescriptor& col : wdesc.columns) {
    if (col.is_virtual) {
      return false;
    }
  }

  const auto* open_wc = InstructionAs<OpenWriteCursorInstruction>(&insns[0]);
  const auto* open_rc = InstructionAs<OpenReadCursorInstruction>(&insns[1]);
  const auto* load_param = InstructionAs<LoadParameterInstruction>(&insns[2]);
  const auto* seek = InstructionAs<SeekRowIdInstruction>(&insns[3]);
  const auto* read_rid = InstructionAs<ReadRowIdInstruction>(&insns[4]);
  if (open_wc == nullptr || open_rc == nullptr || load_param == nullptr || seek == nullptr ||
      read_rid == nullptr) {
    return false;
  }
  if (open_wc->cursor != wc_id || open_rc->cursor != rc_id || seek->cursor != rc_id ||
      seek->mode != RowIdSeekMode::Equal || seek->key != load_param->output ||
      !EndsWithCloseAndHalt(insns, seek->missing_target.value()) || read_rid->cursor != rc_id) {
    return false;
  }

  const std::size_t col_count = wdesc.columns.size();
  if (5U + col_count + 6U > insns.size()) {
    return false;
  }
  std::uint32_t first_val_reg = 0U;
  for (std::size_t i = 0U; i < col_count; ++i) {
    const auto* rf = InstructionAs<ReadFieldInstruction>(&insns[5U + i]);
    if (rf == nullptr || rf->cursor != rc_id || rf->missing_value_affinity.has_value() ||
        rf->field.value() >= rdesc.fields.size()) {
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
      if (src.kind != CursorFieldSourceKind::RowId) {
        return false;
      }
    } else {
      if (src.kind != CursorFieldSourceKind::RecordField || src.record_field != i ||
          src.missing_value_kind != MissingFieldValueKind::Null) {
        return false;
      }
    }
  }
  std::size_t pos = 5U + col_count;
  const auto* close_rc = InstructionAs<CloseCursorInstruction>(&insns[pos]);
  if (close_rc == nullptr || close_rc->cursor != rc_id) {
    return false;
  }
  ++pos;

  // Match either direct assignment of a single non-rowid column (`SET col = ?param` or
  // `SET col = const_int`) or simple integer binary update (`SET col = col <op> const_int`).
  const auto match_tail = [&](std::size_t tail_pos, std::uint32_t updated_col) noexcept -> bool {
    if (tail_pos + 4U > insns.size()) {
      return false;
    }
    const WriteColumnDescriptor& ucol = wdesc.columns[updated_col];
    if (ucol.rowid_alias ||
        (ucol.affinity != TypeAffinity::None && ucol.affinity != TypeAffinity::Integer &&
         ucol.affinity != TypeAffinity::Numeric)) {
      return false;
    }
    const auto* build = InstructionAs<BuildTableRecordInstruction>(&insns[tail_pos]);
    const auto* upd = InstructionAs<UpdateTableInstruction>(&insns[tail_pos + 1U]);
    const auto* close_wc = InstructionAs<CloseWriteCursorInstruction>(&insns[tail_pos + 2U]);
    const auto* halt = InstructionAs<HaltInstruction>(&insns[tail_pos + 3U]);
    if (build == nullptr || upd == nullptr || close_wc == nullptr || halt == nullptr) {
      return false;
    }
    return build->cursor == wc_id && build->first_value.value() == first_val_reg &&
           build->value_count == col_count && upd->cursor == wc_id &&
           upd->old_rowid == read_rid->output && upd->new_rowid == read_rid->output &&
           upd->record == build->output && close_wc->cursor == wc_id;
  };

  if (pos < insns.size()) {
    if (const auto* lp_val = InstructionAs<LoadParameterInstruction>(&insns[pos]);
        lp_val != nullptr) {
      const std::uint32_t target_out = lp_val->output.value();
      if (target_out >= first_val_reg && target_out < first_val_reg + col_count &&
          match_tail(pos + 1U, target_out - first_val_reg)) {
        out.kind = FastKernelKind::FastTablePointUpdate;
        out.entry_pc = 0U;
        out.fast_table_update = FastTablePointUpdatePlan{
            .write_cursor = wc_id,
            .read_cursor = rc_id,
            .param = load_param->parameter,
            .updated_record_field = target_out - first_val_reg,
            .value_source = FastTablePointUpdatePlan::ValueSource::Parameter,
            .value_param = lp_val->parameter,
        };
        return true;
      }
      return false;
    }
    if (const auto* lc_direct = InstructionAs<LoadConstantInstruction>(&insns[pos]);
        lc_direct != nullptr) {
      const SqlValue& cv = program.constant(lc_direct->constant);
      const std::uint32_t target_out = lc_direct->output.value();
      if (cv.type() == SqlValueType::Integer && target_out >= first_val_reg &&
          target_out < first_val_reg + col_count &&
          match_tail(pos + 1U, target_out - first_val_reg)) {
        out.kind = FastKernelKind::FastTablePointUpdate;
        out.entry_pc = 0U;
        out.fast_table_update = FastTablePointUpdatePlan{
            .write_cursor = wc_id,
            .read_cursor = rc_id,
            .param = load_param->parameter,
            .updated_record_field = target_out - first_val_reg,
            .value_source = FastTablePointUpdatePlan::ValueSource::Constant,
            .rhs_const = SqlValueAccess::Integer(cv),
        };
        return true;
      }
    }
  }

  std::optional<std::uint32_t> copied_from_col;
  std::optional<RegisterId> copied_to_reg;
  std::optional<RegisterId> const_reg;
  std::int64_t const_val = 0;
  for (int step = 0; step < 2 && pos < insns.size(); ++step) {
    if (const auto* cp = InstructionAs<CopyInstruction>(&insns[pos]);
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
    if (const auto* lc = InstructionAs<LoadConstantInstruction>(&insns[pos]);
        lc != nullptr && !const_reg.has_value()) {
      const SqlValue& cv = program.constant(lc->constant);
      if (cv.type() != SqlValueType::Integer) {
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
  const auto* bin = InstructionAs<BinaryInstruction>(&insns[pos]);
  if (bin == nullptr || !IsSupportedIntBinaryOp(bin->operation) || bin->right != *const_reg) {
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
  if (!lhs_matches || !match_tail(pos + 1U, updated_col)) {
    return false;
  }

  out.kind = FastKernelKind::FastTablePointUpdate;
  out.entry_pc = 0U;
  out.fast_table_update = FastTablePointUpdatePlan{
      .write_cursor = wc_id,
      .read_cursor = rc_id,
      .param = load_param->parameter,
      .updated_record_field = updated_col,
      .value_source = FastTablePointUpdatePlan::ValueSource::BinaryConst,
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
    const auto* next = InstructionAs<NextInstruction>(&insns[next_idx]);
    if (next == nullptr) {
      continue;
    }
    const std::uint32_t loop_pc = next->next_target.value();
    if (loop_pc + 3U != next_idx) {
      continue;
    }
    const CursorId tbl_c = next->cursor;
    const ReadCursorDescriptor& tbl_desc = program.cursor(tbl_c);
    if (tbl_desc.storage != CursorStorageKind::RowIdTable) {
      continue;
    }
    const auto* ins_sort = InstructionAs<InsertSorterInstruction>(&insns[loop_pc + 2U]);
    if (ins_sort == nullptr || ins_sort->value_count != 2U) {
      continue;
    }
    const SorterId sid = ins_sort->sorter;
    const OrderingRecordDescriptor& sdesc = program.sorter(sid);
    if (!sdesc.index_refill_cursor.has_value() || sdesc.field_count != 2U ||
        sdesc.key_columns.empty() || sdesc.key_field_count > 2U || sdesc.key_columns.size() > 2U ||
        (sdesc.key_columns.size() == 2U &&
         sdesc.key_columns[1].order != BytecodeSortOrder::Ascending)) {
      continue;
    }
    const WriteCursorId idx_wc = *sdesc.index_refill_cursor;
    const WriteCursorDescriptor& wdesc = program.write_cursor(idx_wc);
    if (wdesc.storage != WriteCursorStorageKind::Index || wdesc.without_rowid_index ||
        wdesc.key_term_count != 1U || wdesc.index_columns.size() != 2U ||
        wdesc.index_columns[1].order != BytecodeSortOrder::Ascending) {
      continue;
    }

    // Verify loop_pc and loop_pc+1 read key -> first_value and rowid -> first_value+1 (in either
    // order).
    const RegisterId key_reg = ins_sort->first_value;
    const RegisterId rid_reg{key_reg.value() + 1U};
    std::optional<FastReadColumn> key_col;
    bool got_rowid = false;
    for (std::size_t k = loop_pc; k < loop_pc + 2U; ++k) {
      if (const auto* rr = InstructionAs<ReadRowIdInstruction>(&insns[k]);
          rr != nullptr && rr->cursor == tbl_c && rr->output == rid_reg) {
        got_rowid = true;
      } else if (const auto* rf = InstructionAs<ReadFieldInstruction>(&insns[k]);
                 rf != nullptr && rf->cursor == tbl_c &&
                 rf->field.value() < tbl_desc.fields.size()) {
        const CursorFieldSource& src = tbl_desc.fields[rf->field.value()];
        if (rf->output == rid_reg && src.kind == CursorFieldSourceKind::RowId) {
          got_rowid = true;
        } else if (rf->output == key_reg && src.kind == CursorFieldSourceKind::RecordField &&
                   src.record_field <= kMaxInlineFieldIndex &&
                   src.missing_value_kind == MissingFieldValueKind::Null) {
          key_col = FastReadColumn{
              .kind = FastReadSourceKind::RecordField,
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
    const auto* rew = InstructionAs<RewindSorterInstruction>(&insns[next_idx + 1U]);
    const auto* isi = InstructionAs<InsertSorterIndexInstruction>(&insns[next_idx + 2U]);
    const auto* nxts = InstructionAs<NextSorterInstruction>(&insns[next_idx + 3U]);
    if (rew == nullptr || isi == nullptr || nxts == nullptr || rew->sorter != sid ||
        isi->sorter != sid || nxts->sorter != sid || rew->empty_target.value() != next_idx + 4U ||
        nxts->next_target.value() != next_idx + 2U) {
      continue;
    }

    out.kind = FastKernelKind::FastBulkIntIndexBuild;
    out.entry_pc = loop_pc;
    out.bulk_int_index = FastBulkIntIndexBuildPlan{
        .table_cursor = tbl_c,
        .index_write_cursor = idx_wc,
        .sorter = sid,
        .loop_pc = loop_pc,
        .exit_pc = static_cast<std::uint32_t>(next_idx + 4U),
        .key_col = *key_col,
        .descending = sdesc.key_columns[0].order == BytecodeSortOrder::Descending,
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

[[nodiscard]] inline std::uint64_t SortableRealKey(double v, bool descending) noexcept {
  const double norm = (v == 0.0) ? 0.0 : v;
  const auto bits = std::bit_cast<std::uint64_t>(norm);
  const std::uint64_t mask = (bits >> 63U) != 0U ? ~std::uint64_t{0} : (std::uint64_t{1} << 63U);
  const std::uint64_t asc = bits ^ mask;
  return descending ? ~asc : asc;
}

void StableRadixSortBulkRealPairs(std::vector<BulkIndexRealPair>& pairs, std::uint64_t diff_mask,
                                  bool descending) {
  const std::size_t n = pairs.size();
  if (n <= 1U || diff_mask == 0U) {
    return;
  }
  if (n < 64U) {
    std::ranges::stable_sort(
        pairs, [descending](const BulkIndexRealPair& a, const BulkIndexRealPair& b) noexcept {
          return descending ? (a.key > b.key) : (a.key < b.key);
        });
    return;
  }
  std::vector<BulkIndexRealPair> scratch(n);
  BulkIndexRealPair* src = pairs.data();
  BulkIndexRealPair* dst = scratch.data();
  bool swapped = false;
  for (unsigned byte = 0U; byte < 8U; ++byte) {
    const unsigned shift = byte * 8U;
    if (((diff_mask >> shift) & 0xFFU) == 0U) {
      continue;
    }
    std::array<std::uint32_t, 256> counts{};
    for (std::size_t i = 0U; i < n; ++i) {
      const std::uint64_t k = SortableRealKey(src[i].key, descending);
      ++counts[(k >> shift) & 0xFFU];
    }
    std::uint32_t sum = 0U;
    for (std::uint32_t& c : counts) {
      const std::uint32_t prev = c;
      c = sum;
      sum += prev;
    }
    for (std::size_t i = 0U; i < n; ++i) {
      const std::uint64_t k = SortableRealKey(src[i].key, descending);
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
  Fallback = 0,
  NotFound = 1,
  Found = 2,
};

[[nodiscard]] UpdatePeekStatus PeekTableLeafForUpdate(const Pager& pager, BtreePageGeometry geom,
                                                      PageNumber root_page, std::int64_t rowid,
                                                      PageNumber& leaf_page_out,
                                                      const PageFrame*& leaf_frame_out,
                                                      ByteView& payload_out) noexcept {
  BtreePageView cur = BtreePageView::FromCachedHeader(
      {}, root_page, geom, static_cast<std::uint64_t>(BtreePageType::LeafTable), 0U);
  const PageFrame* cur_frame = nullptr;
  if (!TryPeekPageView(pager, root_page, geom, cur, &cur_frame) || !cur.is_table()) {
    return UpdatePeekStatus::Fallback;
  }
  if (cur.cell_count() == 0U) {
    return cur.is_leaf() ? UpdatePeekStatus::NotFound : UpdatePeekStatus::Fallback;
  }
  std::size_t depth = 0U;
  while (true) {
    BtreePageSearchResult search{};
    if (!cur.TrySearchRowid(rowid, search)) {
      return UpdatePeekStatus::Fallback;
    }
    if (cur.is_leaf()) {
      if (search.comparison != 0) {
        return UpdatePeekStatus::NotFound;
      }
      if (!cur.TryDecodeLeafLocalCell(search.cell_index, payload_out)) {
        return UpdatePeekStatus::Fallback;
      }
      leaf_page_out = cur.page_number();
      leaf_frame_out = cur_frame;
      return UpdatePeekStatus::Found;
    }
    ++depth;
    if (depth >= kMaxPeekDepth) [[unlikely]] {
      return UpdatePeekStatus::Fallback;
    }
    PageNumber child{};
    if (!cur.TryReadInteriorChild(search.insertion_index, child)) {
      return UpdatePeekStatus::Fallback;
    }
    BtreePageView next_page = cur;
    const PageFrame* next_frame = nullptr;
    if (!TryPeekPageView(pager, child, geom, next_page, &next_frame) || !next_page.is_table()) {
      return UpdatePeekStatus::Fallback;
    }
    cur = next_page;
    cur_frame = next_frame;
  }
}

[[nodiscard]] bool TryAnalyzeFastUnfilteredTableDelete(const BytecodeProgram& program,
                                                       VmFastKernelPlan& out) noexcept {
  if (program.statement_kind() != ProgramStatementKind::Delete ||
      !program.write_cursors().empty() || program.cursors().size() != 1U ||
      !program.sorters().empty() || !program.relations().empty() || !program.windows().empty() ||
      !program.top_ns().empty()) {
    return false;
  }
  const ReadCursorDescriptor& cdesc = program.cursor(CursorId{0});
  if (cdesc.storage != CursorStorageKind::RowIdTable) {
    return false;
  }
  const auto instrs = program.instructions();
  const std::size_t n = instrs.size();
  std::size_t pc = 0U;
  if (pc + 6U > n) {
    return false;
  }
  const auto* open_mut = InstructionAs<OpenMutationCursorInstruction>(&instrs[pc]);
  if (open_mut == nullptr || open_mut->cursor != CursorId{0}) {
    return false;
  }
  const auto entry_pc = static_cast<std::uint32_t>(pc);
  ++pc;
  const auto* rewind = InstructionAs<RewindInstruction>(&instrs[pc]);
  if (rewind == nullptr || rewind->cursor != CursorId{0}) {
    return false;
  }
  const std::uint32_t close_pc = rewind->empty_target.value();
  if (close_pc + 1U >= n || close_pc <= pc + 2U) {
    return false;
  }
  ++pc;
  const auto loop_pc = static_cast<std::uint32_t>(pc);
  while (pc < close_pc) {
    if (const auto* rr = InstructionAs<ReadRowIdInstruction>(&instrs[pc]);
        rr != nullptr && rr->cursor == CursorId{0}) {
      ++pc;
      continue;
    }
    if (const auto* rf = InstructionAs<ReadFieldInstruction>(&instrs[pc]);
        rf != nullptr && rf->cursor == CursorId{0}) {
      ++pc;
      continue;
    }
    break;
  }
  if (pc + 2U != close_pc) {
    return false;
  }
  const auto* del_cur = InstructionAs<DeleteCurrentTableInstruction>(&instrs[pc]);
  if (del_cur == nullptr || del_cur->cursor != CursorId{0} ||
      del_cur->exhausted_target.value() != close_pc) {
    return false;
  }
  const auto* jmp = InstructionAs<JumpInstruction>(&instrs[pc + 1U]);
  if (jmp == nullptr || jmp->target.value() != loop_pc) {
    return false;
  }
  const auto* close_cur = InstructionAs<CloseCursorInstruction>(&instrs[close_pc]);
  if (close_cur == nullptr || close_cur->cursor != CursorId{0}) {
    return false;
  }
  if (!IsInstruction<HaltInstruction>(instrs[close_pc + 1U])) {
    return false;
  }
  out.kind = FastKernelKind::FastUnfilteredTableDelete;
  out.entry_pc = entry_pc;
  out.unfiltered_delete = FastUnfilteredTableDeletePlan{
      .cursor = CursorId{0},
      .halt_pc = close_pc + 1U,
  };
  return true;
}

}  // namespace

bool Vm::Impl::TryAnalyzeWriteKernels() noexcept {
  if (TryAnalyzeFastTablePointInsert(*program_, fast_kernels_)) {
    return true;
  }
  if (TryAnalyzeFastTablePointUpdate(*program_, fast_kernels_)) {
    return true;
  }
  if (TryAnalyzeFastUnfilteredTableDelete(*program_, fast_kernels_)) {
    return true;
  }
  return TryAnalyzeFastBulkIntIndexBuild(*program_, fast_kernels_);
}

bool Vm::Impl::TryRunZeroPinPointMutationFast(VmStep& step_out) noexcept {
  if (writer_ == nullptr || pager_ == nullptr ||
      (update_hook_ != nullptr && update_hook_->callback != nullptr)) {
    return false;
  }
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::Four;

  if (fast_kernels_.kind == FastKernelKind::FastTablePointInsert) {
    const FastTablePointInsertPlan& plan = fast_kernels_.fast_table_insert;
    if (record_build_buffer_.size().value() < kMinInsertBuildBufferBytes) {
      return false;
    }
    const SqlValue& rid_val = parameters_[plan.rowid_param.value()];
    if (rid_val.type() != SqlValueType::Integer) {
      return false;
    }
    const std::int64_t rowid = SqlValueAccess::Integer(rid_val);
    const WriteCursorDescriptor& wdesc = program_->write_cursor(plan.write_cursor);
    const bool apply_affinity = plan.affinity_mode == TableRecordAffinityMode::ApplyColumnAffinity;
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
      const SqlValue& src = (src_ref.kind == FastInsertSource::Kind::Parameter)
                                ? parameters_[src_ref.index]
                                : program_->constant(ConstantId{src_ref.index});
      const SqlValueType stype = src.type();
      if (col.not_null && stype == SqlValueType::Null) {
        return false;
      }
      const bool noop_affinity =
          !apply_affinity || stype == SqlValueType::Null || stype == SqlValueType::Blob ||
          col.affinity == TypeAffinity::None || col.affinity == TypeAffinity::Blob ||
          (stype == SqlValueType::Integer &&
           (col.affinity == TypeAffinity::Integer || col.affinity == TypeAffinity::Numeric)) ||
          (stype == SqlValueType::Text && col.affinity == TypeAffinity::Text);
      if (!noop_affinity) {
        return false;
      }
      switch (stype) {
        case SqlValueType::Null:
          dst[1U + i] = std::byte{0};
          break;
        case SqlValueType::Integer: {
          const std::int64_t v = SqlValueAccess::Integer(src);
          const RecordIntSpec spec = SelectRecordIntSpec(v, allow_format4);
          if (pos + spec.byte_len > kMinInsertBuildBufferBytes) {
            return false;
          }
          dst[1U + i] = static_cast<std::byte>(spec.serial_type);
          EncodeRecordSignedInt(dst + pos, v, spec.byte_len);
          pos += spec.byte_len;
          break;
        }
        case SqlValueType::Real: {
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
        case SqlValueType::Text: {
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
        case SqlValueType::Blob: {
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

    if (program_->mutation_result().publishes_changes &&
        change_count_ == std::numeric_limits<std::uint64_t>::max()) {
      return false;
    }
    const PageNumber root_pg{wdesc.root_page.value()};
    if (!writer_->TryInsertTableRightmostFast(root_pg, rowid, ByteView{dst, pos})) {
      return false;
    }
    ++column_write_counter_;
    if (program_->mutation_result().publishes_changes) {
      ++change_count_;
    }
    if (program_->mutation_result().publishes_last_insert_rowid) {
      last_insert_rowid_event_ = rowid;
    }
    executed_instruction_count_ += static_cast<std::uint64_t>(program_->instructions().size());
    execution_data_version_.reset();
    execution_dirty_ = false;
    state_ = VmState::Done;
    step_out = VmStep::Done;
    return true;
  }

  if (fast_kernels_.kind == FastKernelKind::FastTablePointUpdate) {
    const FastTablePointUpdatePlan& plan = fast_kernels_.fast_table_update;
    const SqlValue& param = parameters_[plan.param.value()];
    if (param.type() == SqlValueType::Null) {
      executed_instruction_count_ += 6U;
      execution_data_version_.reset();
      execution_dirty_ = false;
      state_ = VmState::Done;
      step_out = VmStep::Done;
      return true;
    }
    if (param.type() != SqlValueType::Integer) {
      return false;
    }
    if (!RefreshCachedPagerGeometry(*pager_, cached_geom_, cached_geom_page_size_,
                                    cached_geom_usable_size_)) {
      return false;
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
    if (pst == UpdatePeekStatus::Fallback) {
      return false;
    }
    if (pst == UpdatePeekStatus::NotFound) {
      executed_instruction_count_ += 6U;
      execution_data_version_.reset();
      execution_dirty_ = false;
      state_ = VmState::Done;
      step_out = VmStep::Done;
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
    if (plan.value_source == FastTablePointUpdatePlan::ValueSource::Parameter) {
      const SqlValue& vp = parameters_[plan.value_param.value()];
      if (vp.type() != SqlValueType::Integer) {
        return false;
      }
      new_val = SqlValueAccess::Integer(vp);
    } else if (plan.value_source == FastTablePointUpdatePlan::ValueSource::Constant) {
      new_val = plan.rhs_const;
    } else if (!ApplyFastIntBinaryOp(plan.binary_op, field.value, plan.rhs_const, new_val)) {
      return false;
    }
    const RecordIntSpec new_spec = SelectRecordIntSpec(new_val, allow_format4);
    if (new_spec.byte_len != field.byte_len) {
      return false;
    }
    if (program_->mutation_result().publishes_changes &&
        change_count_ == std::numeric_limits<std::uint64_t>::max()) {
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
    EncodeRecordSignedInt(writable.data() + payload_off + field.body_offset, new_val,
                          new_spec.byte_len);
    ++column_write_counter_;
    if (program_->mutation_result().publishes_changes) {
      ++change_count_;
    }
    executed_instruction_count_ += static_cast<std::uint64_t>(program_->instructions().size());
    execution_data_version_.reset();
    execution_dirty_ = false;
    state_ = VmState::Done;
    step_out = VmStep::Done;
    return true;
  }

  return false;
}

Result<Vm::Impl::FastKernelOutcome> Vm::Impl::TryRunBulkIntIndexBuild(
    std::uint64_t& step_instruction_count) {
  const FastBulkIntIndexBuildPlan& plan = fast_kernels_.bulk_int_index;
  if (writer_ == nullptr || pager_ == nullptr ||
      record_options_.schema_format != RecordSchemaFormat::Four) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback, .disable_fast_entry = true};
  }
  RuntimeCursor& tbl_rt = cursors_[plan.table_cursor.value()];
  if (tbl_rt.row_state != RuntimeCursor::RowState::Ordinary) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback, .disable_fast_entry = true};
  }
  auto* tbl_cursor = std::get_if<TableBtreeCursor>(&tbl_rt.storage);
  if (tbl_cursor == nullptr || !tbl_cursor->valid()) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback, .disable_fast_entry = true};
  }
  RuntimeWriteCursor& idx_w = WriteCursor(plan.index_write_cursor);
  if (!idx_w.index.has_value() || idx_w.index_refill.has_value()) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback, .disable_fast_entry = true};
  }
  const std::optional<RecordSorter>& sorter = sorters_[plan.sorter.value()];
  if (!sorter.has_value() || sorter->record_count() != 0U) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback, .disable_fast_entry = true};
  }

  const auto rewind_and_fallback = [&]() -> Result<FastKernelOutcome> {
    tbl_rt.ClearRecordCache();
    auto rew = tbl_cursor->First();
    if (!rew.has_value()) {
      return std::unexpected(std::move(rew.error()));
    }
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback, .disable_fast_entry = true};
  };

  try {
    constexpr auto kMaxExactDoubleInt = static_cast<std::int64_t>(std::uint64_t{1} << 53U);
    std::vector<BulkIndexInt64Pair> int_pairs;
    std::vector<BulkIndexRealPair> real_pairs;
    bool mode_decided = false;
    bool real_mode = false;
    std::uint64_t first_key_u = 0U;
    std::uint64_t diff_mask = 0U;
    std::int64_t prev_rowid = 0;

    const auto promote_ints_to_real = [&]() -> bool {
      real_pairs.reserve(std::max<std::size_t>(int_pairs.size() * 2U, 1024U));
      diff_mask = 0U;
      for (std::size_t i = 0U; i < int_pairs.size(); ++i) {
        const std::int64_t iv = int_pairs[i].key;
        if (iv < -kMaxExactDoubleInt || iv > kMaxExactDoubleInt) {
          return false;
        }
        const auto dv = static_cast<double>(iv);
        const std::uint64_t ku = SortableRealKey(dv, plan.descending);
        if (i == 0U) {
          first_key_u = ku;
        } else {
          diff_mask |= (ku ^ first_key_u);
        }
        real_pairs.push_back(BulkIndexRealPair{
            .key = dv,
            .int_key = iv,
            .rowid = int_pairs[i].rowid,
            .is_integer = true,
        });
      }
      int_pairs.clear();
      real_mode = true;
      return true;
    };

    while (true) {
      if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
        return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
      }
      BtreeLeafBatch batch{};
      if (!tbl_cursor->TryBorrowLeafBatch(batch)) {
        return rewind_and_fallback();
      }
      const std::size_t current_count = real_mode ? real_pairs.size() : int_pairs.size();
      if (current_count + (batch.cell_count - batch.current_index) > kMaxBulkIndexPairs) {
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
        if (!mode_decided) {
          if (k.kind == FastRecordScalarKind::Integer) {
            real_mode = false;
            int_pairs.reserve(1024U);
          } else if (k.kind == FastRecordScalarKind::Real && !std::isnan(k.real_value)) {
            real_mode = true;
            real_pairs.reserve(1024U);
          } else {
            return rewind_and_fallback();
          }
          mode_decided = true;
          first_key_u = real_mode ? SortableRealKey(k.real_value, plan.descending)
                                  : SortableInt64Key(k.integer_value, plan.descending);
          prev_rowid = rowid;
        } else {
          if (rowid <= prev_rowid) {
            return rewind_and_fallback();
          }
          prev_rowid = rowid;
          if (!real_mode) {
            if (k.kind == FastRecordScalarKind::Real && !std::isnan(k.real_value)) {
              if (!promote_ints_to_real()) {
                return rewind_and_fallback();
              }
              diff_mask |= (SortableRealKey(k.real_value, plan.descending) ^ first_key_u);
            } else if (k.kind == FastRecordScalarKind::Integer) {
              diff_mask |= (SortableInt64Key(k.integer_value, plan.descending) ^ first_key_u);
            } else {
              return rewind_and_fallback();
            }
          } else {
            if (k.kind == FastRecordScalarKind::Real && !std::isnan(k.real_value)) {
              diff_mask |= (SortableRealKey(k.real_value, plan.descending) ^ first_key_u);
            } else if (k.kind == FastRecordScalarKind::Integer &&
                       k.integer_value >= -kMaxExactDoubleInt &&
                       k.integer_value <= kMaxExactDoubleInt) {
              diff_mask |= (SortableRealKey(static_cast<double>(k.integer_value), plan.descending) ^
                            first_key_u);
            } else {
              return rewind_and_fallback();
            }
          }
        }
        if (!real_mode) {
          int_pairs.push_back(BulkIndexInt64Pair{.key = k.integer_value, .rowid = rowid});
        } else if (k.kind == FastRecordScalarKind::Integer) {
          real_pairs.push_back(BulkIndexRealPair{
              .key = static_cast<double>(k.integer_value),
              .int_key = k.integer_value,
              .rowid = rowid,
              .is_integer = true,
          });
        } else {
          real_pairs.push_back(BulkIndexRealPair{
              .key = k.real_value,
              .int_key = 0,
              .rowid = rowid,
              .is_integer = false,
          });
        }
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

    const PageNumber index_root = idx_w.index->root_page();
    std::size_t built_count = 0U;
    if (!real_mode) {
      StableRadixSortBulkPairs(int_pairs, diff_mask, plan.descending);
      if (plan.unique) {
        for (std::size_t i = 1U; i < int_pairs.size(); ++i) {
          if (int_pairs[i].key == int_pairs[i - 1U].key) {
            return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
          }
        }
      }
      auto built = writer_->TryBulkBuildInt64Index(index_root, int_pairs);
      if (!built.has_value()) {
        return std::unexpected(std::move(built.error()));
      }
      if (!*built) {
        return rewind_and_fallback();
      }
      built_count = int_pairs.size();
    } else {
      StableRadixSortBulkRealPairs(real_pairs, diff_mask, plan.descending);
      if (plan.unique) {
        for (std::size_t i = 1U; i < real_pairs.size(); ++i) {
          if (real_pairs[i].key == real_pairs[i - 1U].key) {
            return std::unexpected(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
          }
        }
      }
      auto built = writer_->TryBulkBuildRealIndex(index_root, real_pairs);
      if (!built.has_value()) {
        return std::unexpected(std::move(built.error()));
      }
      if (!*built) {
        return rewind_and_fallback();
      }
      built_count = real_pairs.size();
    }

    tbl_rt.ClearRecordCache();
    ++column_write_counter_;
    step_instruction_count += static_cast<std::uint64_t>(built_count) * 6U + 4U;
    return FastKernelOutcome{
        .kind = FastKernelOutcome::Kind::JumpToPc,
        .next_pc = plan.exit_pc,
    };
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<Vm::Impl::FastKernelOutcome> Vm::Impl::TryRunUnfilteredTableDelete(
    std::uint64_t& step_instruction_count) {
  const FastUnfilteredTableDeletePlan& plan = fast_kernels_.unfiltered_delete;
  if (pager_ == nullptr || (update_hook_ != nullptr && update_hook_->callback != nullptr)) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback, .disable_fast_entry = true};
  }
  const ReadCursorDescriptor& cdesc = program_->cursor(plan.cursor);
  BtreeDatabase* const target_db = DatabaseFor(cdesc.database_index);
  TransactionWriter* const target_writer = WriterFor(cdesc.database_index);
  if (target_db == nullptr || target_writer == nullptr) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback, .disable_fast_entry = true};
  }
  const PageNumber root_page{cdesc.root_page.value()};
  Pager& target_pager = target_db->pager();
  if (target_pager.page_count() == 0U || target_pager.header() == nullptr) {
    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback, .disable_fast_entry = true};
  }
  if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_acquire)) {
    return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
  }
  auto table = target_writer->OpenTableBtree(root_page);
  if (!table.has_value()) {
    return std::unexpected(std::move(table.error()));
  }
  // Avoid promoting or dirtying the root page when the validated table is already an empty leaf.
  {
    auto geom = BtreePageGeometry::Create(target_pager.header()->page_size(),
                                          target_pager.header()->usable_size());
    if (!geom.has_value()) {
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                               .disable_fast_entry = true};
    }
    auto root_pin = target_pager.ReadPage(root_page);
    if (!root_pin.has_value()) {
      return std::unexpected(std::move(root_pin.error()));
    }
    auto root_view = BtreePageView::Parse(root_pin->frame().bytes(), root_page, *geom);
    if (!root_view.has_value()) {
      return std::unexpected(std::move(root_view.error()));
    }
    if (root_view->is_table() && root_view->is_leaf() && root_view->cell_count() == 0U) {
      step_instruction_count += 4U;
      return FastKernelOutcome{
          .kind = FastKernelOutcome::Kind::JumpToPc,
          .next_pc = plan.halt_pc,
      };
    }
  }
  auto cleared = table->Clear();
  if (!cleared.has_value()) {
    return std::unexpected(std::move(cleared.error()));
  }
  change_count_ += *cleared;
  ++column_write_counter_;
  step_instruction_count += 4U;
  return FastKernelOutcome{
      .kind = FastKernelOutcome::Kind::JumpToPc,
      .next_pc = plan.halt_pc,
  };
}

}  // namespace modern_sqlite
