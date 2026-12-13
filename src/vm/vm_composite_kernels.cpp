#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <variant>

#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "vm_internal.hpp"
#include "vm_kernel_helpers.hpp"
#include "vm_scan_kernels.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::CompositeAggTerm;
using vm_detail::FastFieldReadStatus;
using vm_detail::FastKernelKind;
using vm_detail::FastNumericAggAccum;
using vm_detail::FastReadColumn;
using vm_detail::FastReadSourceKind;
using vm_detail::FastStreamKind;
using vm_detail::FinalizeKbnReal;
using vm_detail::IsFastBuiltinAggregate;
using vm_detail::IsIntPreservingAffinity;
using vm_detail::kMaxFastAggregates;
using vm_detail::PeekCompositeIndexRangeAggPlan;
using vm_detail::RefreshCachedPagerGeometry;
using vm_detail::StepFastNumericAggTerm;
using vm_detail::TryPeekPageView;
using vm_detail::TryReadNumericFieldFast;

inline constexpr std::uint32_t kMaxInlineFieldIndex = 128U;
inline constexpr std::size_t kMaxPeekDepth = 8U;

struct DecodedIndexTwoInts {
  std::int64_t k0 = 0;
  std::int64_t k1 = 0;
};

struct DecodedIndexThreeInts {
  std::int64_t k0 = 0;
  std::int64_t k1 = 0;
  std::int64_t rid = 0;
};

[[nodiscard]] inline bool TryDecodeIndexTwoIntKeys(ByteView encoded, bool allow_format4,
                                                   DecodedIndexTwoInts& out) noexcept {
  const std::byte* const base = encoded.data();
  const std::size_t len = encoded.size();
  if (len >= 4U) [[likely]] {
    const auto hdr = std::to_integer<std::uint8_t>(base[0]);
    if (hdr >= 3U && hdr < 0x80U && hdr <= len) [[likely]] {
      const auto st0 = std::to_integer<std::uint8_t>(base[1]);
      const auto st1 = std::to_integer<std::uint8_t>(base[2]);
      if (IsRecordIntSerialType(st0, allow_format4) && IsRecordIntSerialType(st1, allow_format4))
          [[likely]] {
        const std::size_t sz0 = RecordSmallSerialTypeByteSize(st0);
        const std::size_t sz1 = RecordSmallSerialTypeByteSize(st1);
        if (static_cast<std::size_t>(hdr) + sz0 + sz1 <= len) [[likely]] {
          out = DecodedIndexTwoInts{
              .k0 = DecodeRecordSignedInt(base + hdr, st0),
              .k1 = DecodeRecordSignedInt(base + hdr + sz0, st1),
          };
          return true;
        }
      }
    }
  }
  const FastRecordScalar s0 = TryReadInlineRecordField(encoded, 0U, allow_format4);
  const FastRecordScalar s1 = TryReadInlineRecordField(encoded, 1U, allow_format4);
  if (s0.kind != FastRecordScalarKind::Integer || s1.kind != FastRecordScalarKind::Integer) {
    return false;
  }
  out = DecodedIndexTwoInts{.k0 = s0.integer_value, .k1 = s1.integer_value};
  return true;
}

[[nodiscard]] inline bool TryDecodeIndexThreeInts(ByteView encoded, std::uint32_t rid_field,
                                                  bool allow_format4,
                                                  DecodedIndexThreeInts& out) noexcept {
  const std::byte* const base = encoded.data();
  const std::size_t len = encoded.size();
  if (rid_field == 2U && len >= 4U) [[likely]] {
    const auto hdr = std::to_integer<std::uint8_t>(base[0]);
    if (hdr == 4U) [[likely]] {
      const auto st0 = std::to_integer<std::uint8_t>(base[1]);
      const auto st1 = std::to_integer<std::uint8_t>(base[2]);
      const auto st2 = std::to_integer<std::uint8_t>(base[3]);
      if (IsRecordIntSerialType(st0, allow_format4) && IsRecordIntSerialType(st1, allow_format4) &&
          IsRecordIntSerialType(st2, allow_format4)) [[likely]] {
        const std::size_t sz0 = RecordSmallSerialTypeByteSize(st0);
        const std::size_t sz1 = RecordSmallSerialTypeByteSize(st1);
        const std::size_t sz2 = RecordSmallSerialTypeByteSize(st2);
        if (4U + sz0 + sz1 + sz2 == len) [[likely]] {
          out = DecodedIndexThreeInts{
              .k0 = DecodeRecordSignedInt(base + 4U, st0),
              .k1 = DecodeRecordSignedInt(base + 4U + sz0, st1),
              .rid = DecodeRecordSignedInt(base + 4U + sz0 + sz1, st2),
          };
          return true;
        }
      }
    }
  }
  const FastRecordScalar s0 = TryReadInlineRecordField(encoded, 0U, allow_format4);
  const FastRecordScalar s1 = TryReadInlineRecordField(encoded, 1U, allow_format4);
  const FastRecordScalar sr = TryReadInlineRecordField(encoded, rid_field, allow_format4);
  if (s0.kind != FastRecordScalarKind::Integer || s1.kind != FastRecordScalarKind::Integer ||
      sr.kind != FastRecordScalarKind::Integer) {
    return false;
  }
  out = DecodedIndexThreeInts{
      .k0 = s0.integer_value, .k1 = s1.integer_value, .rid = sr.integer_value};
  return true;
}

[[nodiscard]] inline bool EndsWithMultiAggFinalizeResult(std::span<const Instruction> insns,
                                                         std::size_t start,
                                                         RegisterId& result_first_out,
                                                         std::uint8_t agg_count,
                                                         bool expect_result_first) noexcept {
  std::size_t p = start;
  while (p < insns.size() && IsInstruction<CloseCursorInstruction>(insns[p])) {
    ++p;
  }
  const std::size_t need = static_cast<std::size_t>(agg_count) * 3U + 2U;
  if (p + need > insns.size()) {
    return false;
  }
  std::array<std::uint32_t, kMaxFastAggregates> fin_outs{};
  for (std::uint8_t i = 0U; i < agg_count; ++i) {
    const auto* fin = InstructionAs<FinalizeAggregateInstruction>(&insns[p + i]);
    if (fin == nullptr || fin->aggregate.value() != i) {
      return false;
    }
    fin_outs[i] = fin->output.value();
  }
  p += agg_count;
  for (std::uint8_t i = 0U; i < agg_count; ++i) {
    const auto* cls = InstructionAs<CloseAggregateInstruction>(&insns[p + i]);
    if (cls == nullptr || cls->aggregate.value() != i) {
      return false;
    }
  }
  p += agg_count;
  std::array<std::uint32_t, kMaxFastAggregates> copy_outs{};
  for (std::uint8_t i = 0U; i < agg_count; ++i) {
    const auto* cp = InstructionAs<CopyInstruction>(&insns[p + i]);
    if (cp == nullptr || cp->input.value() != fin_outs[i]) {
      return false;
    }
    copy_outs[i] = cp->output.value();
  }
  p += agg_count;
  const auto* rr = InstructionAs<ResultRowInstruction>(&insns[p]);
  const auto* hlt = InstructionAs<HaltInstruction>(&insns[p + 1U]);
  if (rr == nullptr || hlt == nullptr || rr->count != agg_count) {
    return false;
  }
  for (std::uint8_t i = 0U; i < agg_count; ++i) {
    if (copy_outs[i] != rr->first.value() + i) {
      return false;
    }
  }
  if (expect_result_first && rr->first != result_first_out) {
    return false;
  }
  result_first_out = rr->first;
  return true;
}

[[nodiscard]] inline bool TryPeekCachedView(const Pager& pager, PageNumber page_number,
                                            BtreePageGeometry geometry,
                                            BtreePageView& out) noexcept {
  return TryPeekPageView(pager, page_number, geometry, out);
}

[[nodiscard]] inline bool PeekTableRowidDirect(const Pager& pager, BtreePageGeometry geom,
                                               const BtreePageView& tbl_root, std::int64_t target,
                                               ByteView& payload_out) noexcept {
  if (!tbl_root.is_table() || tbl_root.cell_count() == 0U) {
    return false;
  }
  BtreePageView cur = tbl_root;
  std::size_t depth = 0U;
  while (true) {
    BtreePageSearchResult search{};
    if (!cur.TrySearchRowid(target, search)) {
      return false;
    }
    if (cur.is_leaf()) {
      return search.comparison == 0 && cur.TryDecodeLeafLocalCell(search.cell_index, payload_out);
    }
    ++depth;
    if (depth >= kMaxPeekDepth) [[unlikely]] {
      return false;
    }
    PageNumber child{};
    if (!cur.TryReadInteriorChild(search.insertion_index, child)) {
      return false;
    }
    BtreePageView next_pg = cur;
    if (!TryPeekCachedView(pager, child, geom, next_pg) || !next_pg.is_table()) {
      return false;
    }
    cur = next_pg;
  }
}

struct CompositeBounds {
  std::int64_t k0 = 0;
  std::int64_t k1 = 0;
  bool desc0 = false;
  bool desc1 = false;
  IndexRangeEndMode mode = IndexRangeEndMode::Inclusive;
};

[[nodiscard]] inline int CompareTwoInts(std::int64_t a0, std::int64_t a1,
                                        const CompositeBounds& b) noexcept {
  if (a0 != b.k0) {
    return (a0 < b.k0) ? (b.desc0 ? 1 : -1) : (b.desc0 ? -1 : 1);
  }
  if (a1 != b.k1) {
    return (a1 < b.k1) ? (b.desc1 ? 1 : -1) : (b.desc1 ? -1 : 1);
  }
  return 0;
}

}  // namespace

bool Vm::Impl::TryAnalyzePeekCompositeIndexRangeAgg() noexcept {
  const std::span<const Instruction> insns = program_->instructions();
  const std::size_t agg_cnt = aggregates_.size();
  if (insns.data() == nullptr || agg_cnt == 0U || agg_cnt > kMaxFastAggregates ||
      !program_->write_cursors().empty() || !program_->sorters().empty() ||
      !program_->top_ns().empty() || !program_->relations().empty() ||
      !program_->windows().empty() || program_->result_columns().size() != agg_cnt) {
    return false;
  }
  const std::size_t base = agg_cnt;
  if (insns.size() < base + 22U) {
    return false;
  }
  for (std::size_t i = 0U; i < agg_cnt; ++i) {
    const auto* oa = InstructionAs<OpenAggregateInstruction>(&insns[i]);
    if (oa == nullptr || oa->aggregate.value() != i) {
      return false;
    }
  }

  bool k0_is_param = false;
  ParameterId k0_param{0};
  std::int64_t k0_const = 0;
  RegisterId k0_reg{0};
  if (const auto* lp = InstructionAs<LoadParameterInstruction>(&insns[base]); lp != nullptr) {
    k0_is_param = true;
    k0_param = lp->parameter;
    k0_reg = lp->output;
  } else if (const auto* lc0 = InstructionAs<LoadConstantInstruction>(&insns[base]);
             lc0 != nullptr) {
    const auto iv = program_->constant(lc0->constant).integer_value();
    if (!iv.has_value()) {
      return false;
    }
    k0_is_param = false;
    k0_const = *iv;
    k0_reg = lc0->output;
  } else {
    return false;
  }

  const auto* jn0 = InstructionAs<JumpIfInstruction>(&insns[base + 1U]);
  const auto* lc_lo = InstructionAs<LoadConstantInstruction>(&insns[base + 2U]);
  const auto* jn1 = InstructionAs<JumpIfInstruction>(&insns[base + 3U]);
  const auto* cp0 = InstructionAs<CopyInstruction>(&insns[base + 4U]);
  const auto* af0 = InstructionAs<ApplyAffinityInstruction>(&insns[base + 5U]);
  const auto* cp1 = InstructionAs<CopyInstruction>(&insns[base + 6U]);
  const auto* af1 = InstructionAs<ApplyAffinityInstruction>(&insns[base + 7U]);
  const auto* open_idx = InstructionAs<OpenReadCursorInstruction>(&insns[base + 8U]);
  const auto* seek_idx = InstructionAs<SeekIndexInstruction>(&insns[base + 9U]);
  const auto* lc_hi = InstructionAs<LoadConstantInstruction>(&insns[base + 10U]);
  const auto* jnn_hi = InstructionAs<JumpIfInstruction>(&insns[base + 11U]);
  const auto* cp_hi = InstructionAs<CopyInstruction>(&insns[base + 14U]);
  const auto* af_hi = InstructionAs<ApplyAffinityInstruction>(&insns[base + 15U]);
  const auto* chk1 = InstructionAs<CheckIndexRangeInstruction>(&insns[base + 16U]);
  if (jn0 == nullptr || lc_lo == nullptr || jn1 == nullptr || cp0 == nullptr || af0 == nullptr ||
      cp1 == nullptr || af1 == nullptr || open_idx == nullptr || seek_idx == nullptr ||
      lc_hi == nullptr || jnn_hi == nullptr || cp_hi == nullptr || af_hi == nullptr ||
      chk1 == nullptr) {
    return false;
  }
  const auto lo_val = program_->constant(lc_lo->constant).integer_value();
  const auto hi_val = program_->constant(lc_hi->constant).integer_value();
  if (!lo_val.has_value() || !hi_val.has_value()) {
    return false;
  }
  if (jn0->condition != JumpCondition::IfNull || jn0->input != k0_reg ||
      jn1->condition != JumpCondition::IfNull || jn1->input != lc_lo->output ||
      cp0->input != k0_reg || af0->input != cp0->output || af0->output != cp0->output ||
      !IsIntPreservingAffinity(af0->affinity) || cp1->input != lc_lo->output ||
      cp1->output.value() != cp0->output.value() + 1U || af1->input != cp1->output ||
      af1->output != cp1->output || !IsIntPreservingAffinity(af1->affinity)) {
    return false;
  }
  const ReadCursorDescriptor& idx_desc = program_->cursor(open_idx->cursor);
  if (idx_desc.storage != CursorStorageKind::Index || idx_desc.index_columns.size() < 2U) {
    return false;
  }
  if (seek_idx->cursor != open_idx->cursor || seek_idx->first_key != cp0->output ||
      seek_idx->key_count != 2U ||
      (seek_idx->mode != IndexSeekMode::GreaterOrEqual &&
       seek_idx->mode != IndexSeekMode::Greater) ||
      jnn_hi->condition != JumpCondition::IfNotNull || jnn_hi->input != lc_hi->output ||
      jnn_hi->target.value() != base + 14U || cp_hi->input != lc_hi->output ||
      cp_hi->output != cp1->output || af_hi->input != cp1->output || af_hi->output != cp1->output ||
      !IsIntPreservingAffinity(af_hi->affinity) || chk1->cursor != open_idx->cursor ||
      chk1->first_key != cp0->output || chk1->key_count != 2U ||
      (chk1->mode != IndexRangeEndMode::Inclusive && chk1->mode != IndexRangeEndMode::Exclusive)) {
    return false;
  }

  std::size_t pos = base + 17U;
  std::size_t loop_target_pc = base + 16U;
  bool has_table_cursor = false;
  CursorId table_cursor{0};
  std::uint32_t index_rowid_field = 0U;
  std::optional<std::size_t> chk2_end_target;

  // Detect optional non-covering index-to-table seek prologue.
  if (pos + 7U < insns.size()) {
    const auto* rf_rid1 = InstructionAs<ReadFieldInstruction>(&insns[pos]);
    const auto* open_tbl = InstructionAs<OpenReadCursorInstruction>(&insns[pos + 1U]);
    const auto* seek_tbl1 = InstructionAs<SeekTableRowIdInstruction>(&insns[pos + 2U]);
    const auto* jmp_body = InstructionAs<JumpInstruction>(&insns[pos + 3U]);
    const auto* chk2 = InstructionAs<CheckIndexRangeInstruction>(&insns[pos + 4U]);
    const auto* rf_rid2 = InstructionAs<ReadFieldInstruction>(&insns[pos + 5U]);
    const auto* seek_tbl2 = InstructionAs<SeekTableRowIdInstruction>(&insns[pos + 6U]);
    if (rf_rid1 != nullptr && open_tbl != nullptr && seek_tbl1 != nullptr &&
        seek_tbl1->without_rowid_pk_count == 0U && jmp_body != nullptr && chk2 != nullptr &&
        rf_rid2 != nullptr && seek_tbl2 != nullptr && seek_tbl2->without_rowid_pk_count == 0U &&
        chk2->cursor == open_idx->cursor && chk2->first_key == cp0->output &&
        chk2->key_count == 2U && chk2->mode == chk1->mode && rf_rid1->cursor == open_idx->cursor &&
        !rf_rid1->missing_value_affinity.has_value() &&
        rf_rid1->field.value() < idx_desc.fields.size() && rf_rid2->cursor == open_idx->cursor &&
        !rf_rid2->missing_value_affinity.has_value() && rf_rid2->field == rf_rid1->field &&
        open_tbl->cursor != open_idx->cursor &&
        program_->cursor(open_tbl->cursor).storage == CursorStorageKind::RowIdTable &&
        seek_tbl1->cursor == open_tbl->cursor && seek_tbl1->key == rf_rid1->output &&
        seek_tbl2->cursor == open_tbl->cursor && seek_tbl2->key == rf_rid2->output &&
        jmp_body->target.value() == pos + 7U) {
      const CursorFieldSource& rid_src = idx_desc.fields[rf_rid1->field.value()];
      if (rid_src.kind != CursorFieldSourceKind::RecordField ||
          rid_src.record_field > kMaxInlineFieldIndex ||
          rid_src.missing_value_kind != MissingFieldValueKind::Null) {
        return false;
      }
      has_table_cursor = true;
      table_cursor = open_tbl->cursor;
      index_rowid_field = rid_src.record_field;
      chk2_end_target = chk2->end_target.value();
      loop_target_pc = pos + 4U;
      pos += 7U;
    }
  }

  struct ReadValInfo {
    RegisterId reg{0};
    bool from_index = false;
    bool real_affinity = false;
    FastReadColumn col{};
  };
  std::array<ReadValInfo, kMaxFastAggregates> reads{};
  std::uint8_t read_count = 0U;
  std::array<CompositeAggTerm, kMaxFastAggregates> terms{};
  std::array<bool, kMaxFastAggregates> agg_seen{};
  std::uint8_t seen_count = 0U;

  while (pos < insns.size()) {
    if (const auto* rf = InstructionAs<ReadFieldInstruction>(&insns[pos]);
        rf != nullptr && !rf->missing_value_affinity.has_value()) {
      const bool from_index = (rf->cursor == open_idx->cursor);
      const bool from_table = has_table_cursor && (rf->cursor == table_cursor);
      if (!from_index && !from_table) {
        return false;
      }
      const ReadCursorDescriptor& cdesc = program_->cursor(rf->cursor);
      if (rf->field.value() >= cdesc.fields.size() || read_count >= kMaxFastAggregates) {
        return false;
      }
      const CursorFieldSource& csrc = cdesc.fields[rf->field.value()];
      FastReadColumn col{};
      if (csrc.kind == CursorFieldSourceKind::RowId && from_table) {
        col = FastReadColumn{.kind = FastReadSourceKind::RowId, .record_field = 0U};
      } else if (csrc.kind == CursorFieldSourceKind::RecordField &&
                 csrc.record_field <= kMaxInlineFieldIndex &&
                 csrc.missing_value_kind == MissingFieldValueKind::Null) {
        col = FastReadColumn{.kind = FastReadSourceKind::RecordField,
                             .record_field = csrc.record_field};
      } else {
        return false;
      }
      reads[read_count++] = ReadValInfo{
          .reg = rf->output,
          .from_index = from_index,
          .real_affinity = false,
          .col = col,
      };
      ++pos;
      continue;
    }
    if (const auto* ra = InstructionAs<RealAffinityInstruction>(&insns[pos]);
        ra != nullptr && ra->input == ra->output) {
      bool matched = false;
      for (std::uint8_t i = read_count; i > 0U; --i) {
        if (reads[i - 1U].reg == ra->input) {
          reads[i - 1U].real_affinity = true;
          matched = true;
          break;
        }
      }
      if (!matched) {
        return false;
      }
      ++pos;
      continue;
    }
    if (const auto* sa = InstructionAs<StepAggregateInstruction>(&insns[pos]); sa != nullptr) {
      const std::uint32_t aidx = sa->aggregate.value();
      if (aidx >= agg_cnt || agg_seen[aidx] || sa->effect_output.has_value()) {
        return false;
      }
      const AggregateDescriptor& adesc = program_->aggregate(sa->aggregate);
      const BuiltinAggregateKind bkind = aggregates_[aidx].function->builtin_kind();
      if (!IsFastBuiltinAggregate(bkind) || adesc.argument_count > 1U) {
        return false;
      }
      CompositeAggTerm term{};
      term.kind = bkind;
      term.has_arg = (adesc.argument_count == 1U);
      if (term.has_arg) {
        bool found = false;
        for (std::uint8_t i = read_count; i > 0U; --i) {
          const ReadValInfo& rv = reads[i - 1U];
          if (rv.reg == sa->first_argument) {
            term.arg_from_index = rv.from_index;
            term.real_affinity = rv.real_affinity;
            term.val_col = rv.col;
            found = true;
            break;
          }
        }
        if (!found) {
          return false;
        }
      } else if (bkind != BuiltinAggregateKind::Count) {
        return false;
      }
      terms[aidx] = term;
      agg_seen[aidx] = true;
      ++seen_count;
      ++pos;
      continue;
    }
    break;
  }

  if (seen_count != agg_cnt || pos >= insns.size()) {
    return false;
  }
  const auto* nxt = InstructionAs<NextInstruction>(&insns[pos]);
  if (nxt == nullptr || nxt->cursor != open_idx->cursor ||
      nxt->next_target.value() != loop_target_pc) {
    return false;
  }

  const auto agg_count_u8 = static_cast<std::uint8_t>(agg_cnt);
  RegisterId res_first{0};
  if (!EndsWithMultiAggFinalizeResult(insns, pos + 1U, res_first, agg_count_u8, false) ||
      !EndsWithMultiAggFinalizeResult(insns, jn0->target.value(), res_first, agg_count_u8, true) ||
      !EndsWithMultiAggFinalizeResult(insns, jn1->target.value(), res_first, agg_count_u8, true) ||
      !EndsWithMultiAggFinalizeResult(insns, seek_idx->missing_target.value(), res_first,
                                      agg_count_u8, true) ||
      !EndsWithMultiAggFinalizeResult(insns, chk1->end_target.value(), res_first, agg_count_u8,
                                      true)) {
    return false;
  }
  if (chk2_end_target.has_value() &&
      !EndsWithMultiAggFinalizeResult(insns, *chk2_end_target, res_first, agg_count_u8, true)) {
    return false;
  }

  PeekCompositeIndexRangeAggPlan plan{};
  plan.index_cursor = open_idx->cursor;
  plan.has_table_cursor = has_table_cursor;
  plan.table_cursor = table_cursor;
  plan.k0_is_param = k0_is_param;
  plan.param = k0_param;
  plan.k0_const = k0_const;
  plan.lo_const = *lo_val;
  plan.hi_const = *hi_val;
  plan.seek_mode = seek_idx->mode;
  plan.range_mode = chk1->mode;
  plan.desc0 = idx_desc.index_columns[0].order == BytecodeSortOrder::Descending;
  plan.desc1 = idx_desc.index_columns[1].order == BytecodeSortOrder::Descending;
  plan.index_rowid_field = index_rowid_field;
  plan.agg_count = agg_count_u8;
  plan.aggs = terms;
  plan.result_first = res_first;

  fast_kernels_.kind = FastKernelKind::PeekCompositeIndexRangeAgg;
  fast_kernels_.entry_pc = 0U;
  fast_kernels_.composite_range_agg = plan;
  return true;
}

bool Vm::Impl::TryRunZeroPinCompositeRangeAggFast(VmStep& step_out) noexcept {
  if (pager_ == nullptr ||
      !RefreshCachedPagerGeometry(*pager_, cached_geom_, cached_geom_page_size_,
                                  cached_geom_usable_size_)) {
    return false;
  }
  const BtreePageGeometry geom = cached_geom_;
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::Four;
  const PeekCompositeIndexRangeAggPlan& plan = fast_kernels_.composite_range_agg;

  std::array<FastNumericAggAccum, kMaxFastAggregates> aggs{};

  const auto publish_result = [&](std::uint64_t insn_cost) noexcept -> bool {
    const std::uint32_t first = plan.result_first.value();
    for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
      SqlValue& dst = registers_[first + a];
      const FastNumericAggAccum& agg = aggs[a];
      switch (plan.aggs[a].kind) {
        case BuiltinAggregateKind::Count:
          SqlValueAccess::SetInteger(dst, agg.count);
          break;
        case BuiltinAggregateKind::Total:
          SqlValueAccess::SetReal(dst, FinalizeKbnReal(agg));
          break;
        case BuiltinAggregateKind::Sum:
          if (agg.count == 0) {
            SqlValueAccess::SetNull(dst);
          } else if (agg.is_real) {
            SqlValueAccess::SetReal(dst, FinalizeKbnReal(agg));
          } else {
            SqlValueAccess::SetInteger(dst, agg.int_val);
          }
          break;
        case BuiltinAggregateKind::Average:
          if (agg.count > 0) {
            SqlValueAccess::SetReal(dst, FinalizeKbnReal(agg) / static_cast<double>(agg.count));
          } else {
            SqlValueAccess::SetNull(dst);
          }
          break;
        case BuiltinAggregateKind::Minimum:
        case BuiltinAggregateKind::Maximum:
          if (!agg.has_value) {
            SqlValueAccess::SetNull(dst);
          } else if (agg.is_real) {
            SqlValueAccess::SetReal(dst, agg.real_val);
          } else {
            SqlValueAccess::SetInteger(dst, agg.int_val);
          }
          break;
        default:
          return false;
      }
    }
    executed_instruction_count_ += insn_cost;
    row_first_ = first;
    row_count_ = plan.agg_count;
    fast_stream_.kind = FastStreamKind::SingleRowDone;
    fast_stream_.single_row_first = first;
    fast_stream_.single_row_count = plan.agg_count;
    execution_dirty_ = false;
    state_ = VmState::Row;
    step_out = VmStep::Row;
    return true;
  };

  std::int64_t target_k0 = plan.k0_const;
  if (plan.k0_is_param) {
    const SqlValue& param = parameters_[plan.param.value()];
    if (param.type() == SqlValueType::Null) {
      return publish_result(8U);
    }
    if (param.type() != SqlValueType::Integer) {
      return false;
    }
    target_k0 = SqlValueAccess::Integer(param);
  }

  const CompositeBounds lo_bounds{
      .k0 = target_k0,
      .k1 = plan.lo_const,
      .desc0 = plan.desc0,
      .desc1 = plan.desc1,
      .mode = IndexRangeEndMode::Inclusive,
  };
  const CompositeBounds hi_bounds{
      .k0 = target_k0,
      .k1 = plan.hi_const,
      .desc0 = plan.desc0,
      .desc1 = plan.desc1,
      .mode = plan.range_mode,
  };
  {
    const int lh_cmp = CompareTwoInts(target_k0, plan.lo_const, hi_bounds);
    if (lh_cmp > 0 || (lh_cmp == 0 && (plan.seek_mode == IndexSeekMode::Greater ||
                                       plan.range_mode == IndexRangeEndMode::Exclusive))) {
      return publish_result(12U);
    }
  }

  const PageNumber idx_root_pg{program_->cursor(plan.index_cursor).root_page.value()};
  BtreePageView idx_root = BtreePageView::FromCachedHeader(
      {}, idx_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafIndex), 0U);
  if (!TryPeekCachedView(*pager_, idx_root_pg, geom, idx_root) || idx_root.is_table()) {
    return false;
  }
  if (idx_root.cell_count() == 0U) {
    return idx_root.is_leaf() ? publish_result(12U) : false;
  }

  bool needs_table_lookup = false;
  for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
    if (plan.aggs[a].has_arg && !plan.aggs[a].arg_from_index) {
      needs_table_lookup = true;
      break;
    }
  }

  BtreePageView tbl_root = BtreePageView::FromCachedHeader(
      {}, PageNumber{1U}, geom, static_cast<std::uint64_t>(BtreePageType::LeafTable), 0U);
  if (needs_table_lookup) {
    if (!plan.has_table_cursor) {
      return false;
    }
    const PageNumber tbl_root_pg{program_->cursor(plan.table_cursor).root_page.value()};
    if (!TryPeekCachedView(*pager_, tbl_root_pg, geom, tbl_root) || !tbl_root.is_table()) {
      return false;
    }
  }

  // Descend index B-tree to (target_k0, lo_const) tracking parent frames on the stack.
  struct IdxFrame {
    BtreePageView page;
    std::size_t index = 0U;
  };
  std::array<std::optional<IdxFrame>, kMaxPeekDepth> stack{};
  std::size_t depth = 0U;
  BtreePageView cur = idx_root;
  const IndexTwoInt64ProbeOptions seek_probe{
      .target0 = target_k0,
      .target1 = plan.lo_const,
      .prefix_bias = plan.seek_mode == IndexSeekMode::GreaterOrEqual ? 1 : -1,
      .descending0 = plan.desc0,
      .descending1 = plan.desc1,
      .allow_const_ints = allow_format4,
  };

  std::size_t cur_idx = 0U;
  while (true) {
    BtreePageSearchResult search{};
    if (!cur.TrySearchIndexTwoInt64(seek_probe, search)) {
      return false;
    }
    if (cur.is_leaf()) {
      cur_idx = search.insertion_index;
      break;
    }
    if (depth + 1U >= kMaxPeekDepth) {
      return false;
    }
    stack[depth].emplace(IdxFrame{.page = cur, .index = search.insertion_index});
    ++depth;
    PageNumber child{};
    if (!cur.TryReadInteriorChild(search.insertion_index, child)) {
      return false;
    }
    BtreePageView child_view = cur;
    if (!TryPeekCachedView(*pager_, child, geom, child_view) || child_view.is_table() ||
        child_view.cell_count() == 0U) {
      return false;
    }
    cur = child_view;
  }

  std::uint64_t rows_matched = 0U;

  const auto step_cell = [&](ByteView idx_payload, bool& ended) noexcept -> bool {
    std::int64_t k0 = 0;
    std::int64_t k1 = 0;
    std::int64_t rid = 0;
    if (needs_table_lookup) {
      DecodedIndexThreeInts d{};
      if (!TryDecodeIndexThreeInts(idx_payload, plan.index_rowid_field, allow_format4, d)) {
        return false;
      }
      k0 = d.k0;
      k1 = d.k1;
      rid = d.rid;
    } else {
      DecodedIndexTwoInts d{};
      if (!TryDecodeIndexTwoIntKeys(idx_payload, allow_format4, d)) {
        return false;
      }
      k0 = d.k0;
      k1 = d.k1;
    }
    if (plan.seek_mode == IndexSeekMode::Greater && CompareTwoInts(k0, k1, lo_bounds) <= 0) {
      return true;
    }
    const int hi_cmp = CompareTwoInts(k0, k1, hi_bounds);
    if (plan.range_mode == IndexRangeEndMode::Inclusive ? (hi_cmp > 0) : (hi_cmp >= 0)) {
      ended = true;
      return true;
    }
    ++rows_matched;

    ByteView tbl_payload{};
    if (needs_table_lookup) {
      if (!PeekTableRowidDirect(*pager_, geom, tbl_root, rid, tbl_payload)) {
        return false;
      }
    }

    for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
      const CompositeAggTerm& term = plan.aggs[a];
      if (!term.has_arg) {
        if (aggs[a].count == std::numeric_limits<std::int64_t>::max()) {
          return false;
        }
        ++aggs[a].count;
        continue;
      }
      FastFieldReadStatus fst = FastFieldReadStatus::Fallback;
      std::int64_t iv = 0;
      double rv = 0.0;
      if (term.arg_from_index) {
        if (term.val_col.kind == FastReadSourceKind::RecordField &&
            term.val_col.record_field == 0U) {
          iv = k0;
          fst = FastFieldReadStatus::Integer;
        } else if (term.val_col.kind == FastReadSourceKind::RecordField &&
                   term.val_col.record_field == 1U) {
          iv = k1;
          fst = FastFieldReadStatus::Integer;
        } else {
          fst = TryReadNumericFieldFast(idx_payload, term.val_col.record_field, allow_format4, iv,
                                        rv);
        }
      } else if (term.val_col.kind == FastReadSourceKind::RowId) {
        iv = rid;
        fst = FastFieldReadStatus::Integer;
      } else {
        fst =
            TryReadNumericFieldFast(tbl_payload, term.val_col.record_field, allow_format4, iv, rv);
      }
      if (!StepFastNumericAggTerm(term, aggs[a], fst, iv, rv)) {
        return false;
      }
    }
    return true;
  };

  // In-order B-tree range scan across leaves & interior separators with zero cursor allocations.
  while (true) {
    if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
      return false;
    }
    const std::size_t cell_cnt = cur.cell_count();
    for (; cur_idx < cell_cnt; ++cur_idx) {
      ByteView idx_payload{};
      if (!cur.TryDecodeLeafLocalCell(cur_idx, idx_payload)) {
        return false;
      }
      bool ended = false;
      if (!step_cell(idx_payload, ended)) {
        return false;
      }
      if (ended) {
        return publish_result(rows_matched * (4U + plan.agg_count * 2U) + 16U);
      }
    }
    // Exhausted leaf -> pop up to parent interior separator cell, then descend to next leaf.
    bool moved = false;
    while (depth > 0U) {
      auto& parent_opt = stack[depth - 1U];
      if (!parent_opt.has_value()) {
        return false;
      }
      IdxFrame& parent = *parent_opt;
      if (parent.index < parent.page.cell_count()) {
        ByteView sep_payload{};
        if (!parent.page.TryDecodeIndexLocalCell(parent.index, sep_payload)) {
          return false;
        }
        bool ended = false;
        if (!step_cell(sep_payload, ended)) {
          return false;
        }
        if (ended) {
          return publish_result(rows_matched * (4U + plan.agg_count * 2U) + 16U);
        }
        ++parent.index;
        PageNumber next_child{};
        if (!parent.page.TryReadInteriorChild(parent.index, next_child)) {
          return false;
        }
        BtreePageView desc_view = parent.page;
        if (!TryPeekCachedView(*pager_, next_child, geom, desc_view) || desc_view.is_table() ||
            desc_view.cell_count() == 0U) {
          return false;
        }
        while (!desc_view.is_leaf()) {
          if (depth + 1U >= kMaxPeekDepth) {
            return false;
          }
          stack[depth].emplace(IdxFrame{.page = desc_view, .index = 0U});
          ++depth;
          PageNumber left_child{};
          if (!desc_view.TryReadInteriorChild(0U, left_child)) {
            return false;
          }
          BtreePageView next_left = desc_view;
          if (!TryPeekCachedView(*pager_, left_child, geom, next_left) || next_left.is_table() ||
              next_left.cell_count() == 0U) {
            return false;
          }
          desc_view = next_left;
        }
        cur = desc_view;
        cur_idx = 0U;
        moved = true;
        break;
      }
      --depth;
    }
    if (!moved) {
      return publish_result(rows_matched * (4U + plan.agg_count * 2U) + 16U);
    }
  }
}

}  // namespace modern_sqlite
