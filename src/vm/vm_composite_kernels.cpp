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
#include "vm_scan_kernels.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::FastKernelKind;
using vm_detail::FastReadColumn;
using vm_detail::FastReadSourceKind;
using vm_detail::FastStreamKind;
using vm_detail::PeekCompositeIndexRangeAggPlan;

inline constexpr std::uint32_t kMaxInlineFieldIndex = 128U;
inline constexpr std::size_t kMaxPeekDepth = 8U;

[[nodiscard]] inline bool IsIntPreservingAffinity(TypeAffinity aff) noexcept {
  return aff == TypeAffinity::kNone || aff == TypeAffinity::kInteger ||
         aff == TypeAffinity::kNumeric;
}

[[nodiscard]] inline bool IsFastBuiltinAggregate(BuiltinAggregateKind kind) noexcept {
  return kind == BuiltinAggregateKind::kCount || kind == BuiltinAggregateKind::kSum ||
         kind == BuiltinAggregateKind::kTotal || kind == BuiltinAggregateKind::kMinimum ||
         kind == BuiltinAggregateKind::kMaximum || kind == BuiltinAggregateKind::kAverage;
}

[[nodiscard]] inline std::int64_t SignExtendByte(std::uint8_t b) noexcept {
  return (b & 0x80U) != 0U ? (static_cast<std::int64_t>(b) - 256) : static_cast<std::int64_t>(b);
}

[[nodiscard]] inline bool DecodeInlineInt(const std::byte* p, std::uint8_t st,
                                          std::int64_t& out) noexcept {
  switch (st) {
    case 1U:
      out = SignExtendByte(std::to_integer<std::uint8_t>(p[0]));
      return true;
    case 2U: {
      std::uint16_t raw = 0U;
      std::memcpy(&raw, p, sizeof(raw));
      const std::uint16_t be =
          std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
      out = static_cast<std::int16_t>(be);
      return true;
    }
    case 3U: {
      const std::int64_t b0 = SignExtendByte(std::to_integer<std::uint8_t>(p[0]));
      const std::uint64_t u =
          (std::bit_cast<std::uint64_t>(b0) << 16U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 8U) |
          static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[2]));
      out = std::bit_cast<std::int64_t>(u);
      return true;
    }
    case 4U: {
      std::uint32_t raw = 0U;
      std::memcpy(&raw, p, sizeof(raw));
      const std::uint32_t be =
          std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
      out = static_cast<std::int32_t>(be);
      return true;
    }
    case 5U: {
      const std::int64_t b0 = SignExtendByte(std::to_integer<std::uint8_t>(p[0]));
      std::uint32_t low = 0U;
      std::memcpy(&low, p + 2U, sizeof(low));
      const std::uint32_t low_be =
          std::endian::native == std::endian::little ? std::byteswap(low) : low;
      const std::uint64_t u =
          (std::bit_cast<std::uint64_t>(b0) << 40U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 32U) |
          static_cast<std::uint64_t>(low_be);
      out = std::bit_cast<std::int64_t>(u);
      return true;
    }
    case 6U: {
      std::uint64_t raw = 0U;
      std::memcpy(&raw, p, sizeof(raw));
      const std::uint64_t be =
          std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
      out = std::bit_cast<std::int64_t>(be);
      return true;
    }
    case 8U:
      out = 0;
      return true;
    case 9U:
      out = 1;
      return true;
    default:
      return false;
  }
}

struct DecodedIndexThreeInts {
  std::int64_t k0 = 0;
  std::int64_t k1 = 0;
  std::int64_t rid = 0;
};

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
      if (((st0 >= 1U && st0 <= 6U) || (allow_format4 && (st0 == 8U || st0 == 9U))) &&
          ((st1 >= 1U && st1 <= 6U) || (allow_format4 && (st1 == 8U || st1 == 9U))) &&
          ((st2 >= 1U && st2 <= 6U) || (allow_format4 && (st2 == 8U || st2 == 9U)))) [[likely]] {
        static constexpr std::array<std::uint8_t, 10> kSizes = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0};
        const std::size_t sz0 = kSizes[st0];
        const std::size_t sz1 = kSizes[st1];
        const std::size_t sz2 = kSizes[st2];
        if (4U + sz0 + sz1 + sz2 == len) [[likely]] {
          return DecodeInlineInt(base + 4U, st0, out.k0) &&
                 DecodeInlineInt(base + 4U + sz0, st1, out.k1) &&
                 DecodeInlineInt(base + 4U + sz0 + sz1, st2, out.rid);
        }
      }
    }
  }
  const FastRecordScalar s0 = TryReadInlineRecordField(encoded, 0U, allow_format4);
  const FastRecordScalar s1 = TryReadInlineRecordField(encoded, 1U, allow_format4);
  const FastRecordScalar sr = TryReadInlineRecordField(encoded, rid_field, allow_format4);
  if (s0.kind != FastRecordScalarKind::kInteger || s1.kind != FastRecordScalarKind::kInteger ||
      sr.kind != FastRecordScalarKind::kInteger) {
    return false;
  }
  out = DecodedIndexThreeInts{
      .k0 = s0.integer_value, .k1 = s1.integer_value, .rid = sr.integer_value};
  return true;
}

[[nodiscard]] inline bool EndsWithAggFinalizeResult(std::span<const Instruction> insns,
                                                    std::size_t start, RegisterId& result_reg_out,
                                                    bool expect_result_reg) noexcept {
  std::size_t p = start;
  while (p < insns.size() && std::holds_alternative<CloseCursorInstruction>(insns[p])) {
    ++p;
  }
  if (p + 4U >= insns.size()) {
    return false;
  }
  const auto* fin = std::get_if<FinalizeAggregateInstruction>(&insns[p]);
  const auto* cls = std::get_if<CloseAggregateInstruction>(&insns[p + 1U]);
  const auto* cp = std::get_if<CopyInstruction>(&insns[p + 2U]);
  const auto* rr = std::get_if<ResultRowInstruction>(&insns[p + 3U]);
  const auto* hlt = std::get_if<HaltInstruction>(&insns[p + 4U]);
  if (fin == nullptr || cls == nullptr || cp == nullptr || rr == nullptr || hlt == nullptr ||
      fin->aggregate.value() != 0U || cls->aggregate.value() != 0U || cp->input != fin->output ||
      rr->first != cp->output || rr->count != 1U) {
    return false;
  }
  if (expect_result_reg && rr->first != result_reg_out) {
    return false;
  }
  result_reg_out = rr->first;
  return true;
}

[[nodiscard]] bool TryPeekCachedView(const Pager& pager, PageNumber page_number,
                                     BtreePageGeometry geometry, BtreePageView& out) noexcept {
  const PageFrame* const frame = pager.TryPeekCachedFrame(page_number);
  if (frame == nullptr) [[unlikely]] {
    return false;
  }
  const ByteView bytes = frame->bytes();
  if (bytes.size() != geometry.page_size().value() || frame->page_number() != page_number)
      [[unlikely]] {
    return false;
  }
  const std::uint64_t key = BtreePageView::HeaderHintKey(page_number, geometry);
  const PageFrame::HeaderHint& hint = frame->header_hint();
  if (hint.key == key) [[likely]] {
    out = BtreePageView::FromCachedHeader(bytes, page_number, geometry, hint.word0, hint.word1);
    return true;
  }
  auto parsed = BtreePageView::Parse(bytes, page_number, geometry);
  if (!parsed.has_value()) {
    return false;
  }
  std::uint64_t w0 = 0U;
  std::uint64_t w1 = 0U;
  parsed->EncodeHeaderHint(w0, w1);
  frame->SetHeaderHint(PageFrame::HeaderHint{.key = key, .word0 = w0, .word1 = w1});
  out = *parsed;
  return true;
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

enum class FastFieldReadStatus : std::uint8_t {
  kInteger = 0,
  kNull = 1,
  kFallback = 2,
};

[[nodiscard]] inline FastFieldReadStatus TryReadTableIntFieldFast(ByteView encoded,
                                                                  std::uint32_t field_index,
                                                                  bool allow_format4,
                                                                  std::int64_t& out) noexcept {
  const std::byte* const base = encoded.data();
  const std::size_t len = encoded.size();
  if (len >= 2U && field_index <= 16U) [[likely]] {
    const auto hdr = std::to_integer<std::uint8_t>(base[0]);
    if (hdr >= 2U && hdr < 0x80U && hdr <= len && field_index + 1U < hdr) [[likely]] {
      static constexpr std::array<std::uint8_t, 10> kSizes = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0};
      std::size_t body_off = hdr;
      bool ok = true;
      for (std::uint32_t i = 0U; i < field_index; ++i) {
        const auto st = std::to_integer<std::uint8_t>(base[1U + i]);
        if (st < 10U) [[likely]] {
          body_off += kSizes[st];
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
          return FastFieldReadStatus::kNull;
        }
        if ((target_st >= 1U && target_st <= 6U) ||
            (allow_format4 && (target_st == 8U || target_st == 9U))) [[likely]] {
          const std::size_t sz = kSizes[target_st];
          if (body_off + sz <= len) [[likely]] {
            if (DecodeInlineInt(base + body_off, target_st, out)) {
              return FastFieldReadStatus::kInteger;
            }
          }
        }
      }
    }
  }
  const FastRecordScalar col = TryReadInlineRecordField(encoded, field_index, allow_format4);
  if (col.kind == FastRecordScalarKind::kNull || col.kind == FastRecordScalarKind::kMissing) {
    return FastFieldReadStatus::kNull;
  }
  if (col.kind == FastRecordScalarKind::kInteger) {
    out = col.integer_value;
    return FastFieldReadStatus::kInteger;
  }
  return FastFieldReadStatus::kFallback;
}

struct CompositeBounds {
  std::int64_t k0 = 0;
  std::int64_t k1 = 0;
  bool desc0 = false;
  bool desc1 = false;
  IndexRangeEndMode mode = IndexRangeEndMode::kInclusive;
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
  if (insns.data() == nullptr || insns.size() < 34U || !program_->write_cursors().empty() ||
      !program_->sorters().empty() || !program_->top_ns().empty() ||
      !program_->relations().empty() || !program_->windows().empty() || aggregates_.size() != 1U ||
      program_->result_columns().size() != 1U) {
    return false;
  }
  const auto* oa = std::get_if<OpenAggregateInstruction>(&insns[0]);
  const auto* lp = std::get_if<LoadParameterInstruction>(&insns[1]);
  const auto* jn0 = std::get_if<JumpIfInstruction>(&insns[2]);
  const auto* lc_lo = std::get_if<LoadConstantInstruction>(&insns[3]);
  const auto* jn1 = std::get_if<JumpIfInstruction>(&insns[4]);
  const auto* cp0 = std::get_if<CopyInstruction>(&insns[5]);
  const auto* af0 = std::get_if<ApplyAffinityInstruction>(&insns[6]);
  const auto* cp1 = std::get_if<CopyInstruction>(&insns[7]);
  const auto* af1 = std::get_if<ApplyAffinityInstruction>(&insns[8]);
  const auto* open_idx = std::get_if<OpenReadCursorInstruction>(&insns[9]);
  const auto* seek_idx = std::get_if<SeekIndexInstruction>(&insns[10]);
  const auto* lc_hi = std::get_if<LoadConstantInstruction>(&insns[11]);
  const auto* jnn_hi = std::get_if<JumpIfInstruction>(&insns[12]);
  const auto* cp_hi = std::get_if<CopyInstruction>(&insns[15]);
  const auto* af_hi = std::get_if<ApplyAffinityInstruction>(&insns[16]);
  const auto* chk1 = std::get_if<CheckIndexRangeInstruction>(&insns[17]);
  const auto* rf_rid1 = std::get_if<ReadFieldInstruction>(&insns[18]);
  const auto* open_tbl = std::get_if<OpenReadCursorInstruction>(&insns[19]);
  const auto* seek_tbl1 = std::get_if<SeekTableRowIdInstruction>(&insns[20]);
  const auto* jmp_body = std::get_if<JumpInstruction>(&insns[21]);
  const auto* chk2 = std::get_if<CheckIndexRangeInstruction>(&insns[22]);
  const auto* rf_rid2 = std::get_if<ReadFieldInstruction>(&insns[23]);
  const auto* seek_tbl2 = std::get_if<SeekTableRowIdInstruction>(&insns[24]);
  if (oa == nullptr || lp == nullptr || jn0 == nullptr || lc_lo == nullptr || jn1 == nullptr ||
      cp0 == nullptr || af0 == nullptr || cp1 == nullptr || af1 == nullptr || open_idx == nullptr ||
      seek_idx == nullptr || lc_hi == nullptr || jnn_hi == nullptr || cp_hi == nullptr ||
      af_hi == nullptr || chk1 == nullptr || rf_rid1 == nullptr || open_tbl == nullptr ||
      seek_tbl1 == nullptr || jmp_body == nullptr || chk2 == nullptr || rf_rid2 == nullptr ||
      seek_tbl2 == nullptr) {
    return false;
  }
  const auto lo_val = program_->constant(lc_lo->constant).integer_value();
  const auto hi_val = program_->constant(lc_hi->constant).integer_value();
  if (!lo_val.has_value() || !hi_val.has_value()) {
    return false;
  }
  if (oa->aggregate.value() != 0U || jn0->condition != JumpCondition::kIfNull ||
      jn0->input != lp->output || jn1->condition != JumpCondition::kIfNull ||
      jn1->input != lc_lo->output || cp0->input != lp->output || af0->input != cp0->output ||
      af0->output != cp0->output || !IsIntPreservingAffinity(af0->affinity) ||
      cp1->input != lc_lo->output || cp1->output.value() != cp0->output.value() + 1U ||
      af1->input != cp1->output || af1->output != cp1->output ||
      !IsIntPreservingAffinity(af1->affinity)) {
    return false;
  }
  const ReadCursorDescriptor& idx_desc = program_->cursor(open_idx->cursor);
  if (idx_desc.storage != CursorStorageKind::kIndex || idx_desc.index_columns.size() < 2U) {
    return false;
  }
  if (seek_idx->cursor != open_idx->cursor || seek_idx->first_key != cp0->output ||
      seek_idx->key_count != 2U ||
      (seek_idx->mode != IndexSeekMode::kGreaterOrEqual &&
       seek_idx->mode != IndexSeekMode::kGreater) ||
      jnn_hi->condition != JumpCondition::kIfNotNull || jnn_hi->input != lc_hi->output ||
      jnn_hi->target.value() != 15U || cp_hi->input != lc_hi->output ||
      cp_hi->output != cp1->output || af_hi->input != cp1->output || af_hi->output != cp1->output ||
      !IsIntPreservingAffinity(af_hi->affinity)) {
    return false;
  }
  if (chk1->cursor != open_idx->cursor || chk1->first_key != cp0->output || chk1->key_count != 2U ||
      (chk1->mode != IndexRangeEndMode::kInclusive &&
       chk1->mode != IndexRangeEndMode::kExclusive) ||
      chk2->cursor != open_idx->cursor || chk2->first_key != cp0->output || chk2->key_count != 2U ||
      chk2->mode != chk1->mode || rf_rid1->cursor != open_idx->cursor ||
      rf_rid2->cursor != open_idx->cursor || rf_rid2->field != rf_rid1->field ||
      open_tbl->cursor == open_idx->cursor ||
      program_->cursor(open_tbl->cursor).storage != CursorStorageKind::kRowIdTable ||
      seek_tbl1->cursor != open_tbl->cursor || seek_tbl1->key != rf_rid1->output ||
      seek_tbl2->cursor != open_tbl->cursor || seek_tbl2->key != rf_rid2->output ||
      jmp_body->target.value() != 25U) {
    return false;
  }
  const CursorFieldSource& rid_src = idx_desc.fields[rf_rid1->field.value()];
  if (rid_src.kind != CursorFieldSourceKind::kRecordField ||
      rid_src.record_field > kMaxInlineFieldIndex) {
    return false;
  }

  std::size_t pos = 25U;
  bool has_val_col = false;
  FastReadColumn val_col{};
  RegisterId val_reg{0};
  if (const auto* rf = std::get_if<ReadFieldInstruction>(&insns[pos]);
      rf != nullptr && rf->cursor == open_tbl->cursor && !rf->missing_value_affinity.has_value()) {
    const ReadCursorDescriptor& tdesc = program_->cursor(open_tbl->cursor);
    if (rf->field.value() >= tdesc.fields.size()) {
      return false;
    }
    const CursorFieldSource& tsrc = tdesc.fields[rf->field.value()];
    if (tsrc.kind == CursorFieldSourceKind::kRowId) {
      val_col = FastReadColumn{.kind = FastReadSourceKind::kRowId, .record_field = 0U};
      val_reg = rf->output;
      has_val_col = true;
      ++pos;
    } else if (tsrc.kind == CursorFieldSourceKind::kRecordField &&
               tsrc.record_field <= kMaxInlineFieldIndex &&
               tsrc.missing_value_kind == MissingFieldValueKind::kNull) {
      val_col = FastReadColumn{.kind = FastReadSourceKind::kRecordField,
                               .record_field = tsrc.record_field};
      val_reg = rf->output;
      has_val_col = true;
      ++pos;
    } else {
      return false;
    }
  }
  if (pos + 2U >= insns.size()) {
    return false;
  }
  const auto* sa = std::get_if<StepAggregateInstruction>(&insns[pos]);
  const auto* nxt = std::get_if<NextInstruction>(&insns[pos + 1U]);
  if (sa == nullptr || nxt == nullptr || sa->aggregate.value() != 0U ||
      sa->effect_output.has_value() || nxt->cursor != open_idx->cursor ||
      nxt->next_target.value() != 22U) {
    return false;
  }
  const AggregateDescriptor& adesc = program_->aggregate(AggregateId{0});
  const BuiltinAggregateKind bkind = aggregates_[0].function->builtin_kind();
  if (!IsFastBuiltinAggregate(bkind) || adesc.argument_count > 1U) {
    return false;
  }
  if (adesc.argument_count == 1U) {
    if (!has_val_col || sa->first_argument != val_reg) {
      return false;
    }
  } else if (bkind != BuiltinAggregateKind::kCount) {
    return false;
  }

  RegisterId res_reg{0};
  if (!EndsWithAggFinalizeResult(insns, pos + 2U, res_reg, false) ||
      !EndsWithAggFinalizeResult(insns, jn0->target.value(), res_reg, true) ||
      !EndsWithAggFinalizeResult(insns, jn1->target.value(), res_reg, true) ||
      !EndsWithAggFinalizeResult(insns, seek_idx->missing_target.value(), res_reg, true) ||
      !EndsWithAggFinalizeResult(insns, chk1->end_target.value(), res_reg, true) ||
      !EndsWithAggFinalizeResult(insns, chk2->end_target.value(), res_reg, true)) {
    return false;
  }

  PeekCompositeIndexRangeAggPlan plan{};
  plan.index_cursor = open_idx->cursor;
  plan.table_cursor = open_tbl->cursor;
  plan.param = lp->parameter;
  plan.lo_const = *lo_val;
  plan.hi_const = *hi_val;
  plan.seek_mode = seek_idx->mode;
  plan.range_mode = chk1->mode;
  plan.desc0 = idx_desc.index_columns[0].order == BytecodeSortOrder::kDescending;
  plan.desc1 = idx_desc.index_columns[1].order == BytecodeSortOrder::kDescending;
  plan.index_rowid_field = rid_src.record_field;
  plan.agg_kind = bkind;
  plan.has_agg_arg = (adesc.argument_count == 1U);
  plan.val_col = val_col;
  plan.result_reg = res_reg;

  fast_kernels_.kind = FastKernelKind::kPeekCompositeIndexRangeAgg;
  fast_kernels_.entry_pc = 0U;
  fast_kernels_.composite_range_agg = plan;
  return true;
}

bool Vm::Impl::TryRunZeroPinCompositeRangeAggFast(VmStep& step_out) noexcept {
  if (pager_ == nullptr) {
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
  const BtreePageGeometry geom = cached_geom_;
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::kFour;
  const PeekCompositeIndexRangeAggPlan& plan = fast_kernels_.composite_range_agg;

  struct CompositeAggState {
    std::int64_t count = 0;
    std::int64_t value = 0;
    double real_sum = 0.0;
    bool has_value = false;
  };
  const auto publish_result = [&](const CompositeAggState& agg,
                                  std::uint64_t insn_cost) noexcept -> bool {
    SqlValue& dst = registers_[plan.result_reg.value()];
    switch (plan.agg_kind) {
      case BuiltinAggregateKind::kCount:
        SqlValueAccess::SetInteger(dst, agg.count);
        break;
      case BuiltinAggregateKind::kTotal:
        SqlValueAccess::SetReal(dst, agg.real_sum);
        break;
      case BuiltinAggregateKind::kSum:
        if (agg.count > 0) {
          SqlValueAccess::SetInteger(dst, agg.value);
        } else {
          SqlValueAccess::SetNull(dst);
        }
        break;
      case BuiltinAggregateKind::kAverage:
        if (agg.count > 0) {
          SqlValueAccess::SetReal(dst, agg.real_sum / static_cast<double>(agg.count));
        } else {
          SqlValueAccess::SetNull(dst);
        }
        break;
      case BuiltinAggregateKind::kMinimum:
      case BuiltinAggregateKind::kMaximum:
        if (agg.has_value) {
          SqlValueAccess::SetInteger(dst, agg.value);
        } else {
          SqlValueAccess::SetNull(dst);
        }
        break;
      default:
        return false;
    }
    executed_instruction_count_ += insn_cost;
    row_first_ = plan.result_reg.value();
    row_count_ = 1U;
    fast_stream_.kind = FastStreamKind::kSingleRowDone;
    fast_stream_.single_row_first = plan.result_reg.value();
    fast_stream_.single_row_count = 1U;
    execution_dirty_ = false;
    state_ = VmState::kRow;
    step_out = VmStep::kRow;
    return true;
  };

  const SqlValue& param = parameters_[plan.param.value()];
  if (param.type() == SqlValueType::kNull) {
    return publish_result(CompositeAggState{}, 8U);
  }
  if (param.type() != SqlValueType::kInteger) {
    return false;
  }
  const std::int64_t target_k0 = SqlValueAccess::Integer(param);

  const CompositeBounds lo_bounds{
      .k0 = target_k0,
      .k1 = plan.lo_const,
      .desc0 = plan.desc0,
      .desc1 = plan.desc1,
      .mode = IndexRangeEndMode::kInclusive,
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
    if (lh_cmp > 0 || (lh_cmp == 0 && (plan.seek_mode == IndexSeekMode::kGreater ||
                                       plan.range_mode == IndexRangeEndMode::kExclusive))) {
      return publish_result(CompositeAggState{}, 12U);
    }
  }

  const PageNumber idx_root_pg{program_->cursor(plan.index_cursor).root_page.value()};
  BtreePageView idx_root = BtreePageView::FromCachedHeader(
      {}, idx_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::kLeafIndex), 0U);
  if (!TryPeekCachedView(*pager_, idx_root_pg, geom, idx_root) || idx_root.is_table()) {
    return false;
  }
  if (idx_root.cell_count() == 0U) {
    return idx_root.is_leaf() ? publish_result(CompositeAggState{}, 12U) : false;
  }

  const PageNumber tbl_root_pg{program_->cursor(plan.table_cursor).root_page.value()};
  BtreePageView tbl_root = BtreePageView::FromCachedHeader(
      {}, tbl_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::kLeafTable), 0U);
  if (plan.has_agg_arg) {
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
      .prefix_bias = plan.seek_mode == IndexSeekMode::kGreaterOrEqual ? 1 : -1,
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

  CompositeAggState agg{};
  std::uint64_t rows_matched = 0U;

  const auto step_cell = [&](ByteView idx_payload, bool& ended) noexcept -> bool {
    DecodedIndexThreeInts d{};
    if (!TryDecodeIndexThreeInts(idx_payload, plan.index_rowid_field, allow_format4, d)) {
      return false;
    }
    if (plan.seek_mode == IndexSeekMode::kGreater && CompareTwoInts(d.k0, d.k1, lo_bounds) <= 0) {
      return true;
    }
    const int hi_cmp = CompareTwoInts(d.k0, d.k1, hi_bounds);
    if (plan.range_mode == IndexRangeEndMode::kInclusive ? (hi_cmp > 0) : (hi_cmp >= 0)) {
      ended = true;
      return true;
    }
    ++rows_matched;
    if (!plan.has_agg_arg) {
      if (agg.count == std::numeric_limits<std::int64_t>::max()) {
        return false;
      }
      ++agg.count;
      return true;
    }
    ByteView tbl_payload{};
    if (!PeekTableRowidDirect(*pager_, geom, tbl_root, d.rid, tbl_payload)) {
      return false;
    }
    std::int64_t iv = 0;
    if (plan.val_col.kind == FastReadSourceKind::kRowId) {
      iv = d.rid;
    } else {
      const FastFieldReadStatus fst =
          TryReadTableIntFieldFast(tbl_payload, plan.val_col.record_field, allow_format4, iv);
      if (fst == FastFieldReadStatus::kNull) {
        return true;
      }
      if (fst != FastFieldReadStatus::kInteger) {
        return false;
      }
    }
    switch (plan.agg_kind) {
      case BuiltinAggregateKind::kCount:
        if (agg.count == std::numeric_limits<std::int64_t>::max()) {
          return false;
        }
        ++agg.count;
        return true;
      case BuiltinAggregateKind::kSum:
        if ((iv > 0 && agg.value > std::numeric_limits<std::int64_t>::max() - iv) ||
            (iv < 0 && agg.value < std::numeric_limits<std::int64_t>::min() - iv) ||
            agg.count == std::numeric_limits<std::int64_t>::max()) {
          return false;
        }
        agg.value += iv;
        ++agg.count;
        return true;
      case BuiltinAggregateKind::kTotal:
      case BuiltinAggregateKind::kAverage:
        if (agg.count == std::numeric_limits<std::int64_t>::max()) {
          return false;
        }
        agg.real_sum += static_cast<double>(iv);
        ++agg.count;
        return true;
      case BuiltinAggregateKind::kMinimum:
        if (!agg.has_value || iv < agg.value) {
          agg.value = iv;
          agg.has_value = true;
        }
        return true;
      case BuiltinAggregateKind::kMaximum:
        if (!agg.has_value || iv > agg.value) {
          agg.value = iv;
          agg.has_value = true;
        }
        return true;
      default:
        return false;
    }
  };

  // In-order B-tree range scan across leaves & interior separators with zero cursor allocations.
  while (true) {
    if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
      return FailFast(vm_detail::VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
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
        return publish_result(agg, rows_matched * 6U + 16U);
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
          return publish_result(agg, rows_matched * 6U + 16U);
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
      return publish_result(agg, rows_matched * 6U + 16U);
    }
  }
}

}  // namespace modern_sqlite
