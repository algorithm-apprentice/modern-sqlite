#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "vm_internal.hpp"
#include "vm_kernel_helpers.hpp"
#include "vm_scan_kernels.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::CompositeAggTerm;
using vm_detail::FastFieldReadStatus;
using vm_detail::FastGroupRow;
using vm_detail::FastGroupValue;
using vm_detail::FastKernelKind;
using vm_detail::FastNumericAggAccum;
using vm_detail::FastReadColumn;
using vm_detail::FastReadSourceKind;
using vm_detail::FastStreamKind;
using vm_detail::FinalizeFastNumericAggToValue;
using vm_detail::IsFastBuiltinAggregate;
using vm_detail::IsIntPreservingAffinity;
using vm_detail::kMaxFastAggregates;
using vm_detail::kMaxFastGroupOutputs;
using vm_detail::PeekIndexNestedLoopJoinGroupByPlan;
using vm_detail::PeekJoinGroupOutputTerm;
using vm_detail::PeekOrderedGroupOutputTerm;
using vm_detail::PeekOrderedIndexGroupByPlan;
using vm_detail::PublishFastGroupRowToRegisters;
using vm_detail::ReadFastColumn;
using vm_detail::RefreshCachedPagerGeometry;
using vm_detail::StepFastNumericAggTerm;
using vm_detail::StoreScalarToFastGroupValue;
using vm_detail::TryPeekPageView;
using vm_detail::TryReadNumericFieldFast;

inline constexpr std::uint32_t kMaxInlineFieldIndex = 128U;
inline constexpr std::size_t kMaxPeekDepth = 8U;
inline constexpr std::size_t kMaxFastPeekGroupRows = 65'536U;

[[nodiscard]] inline bool TryPeekCachedView(const Pager& pager, PageNumber page_number,
                                            BtreePageGeometry geometry,
                                            BtreePageView& out) noexcept {
  return TryPeekPageView(pager, page_number, geometry, out);
}

using GroupAggAccum = FastNumericAggAccum;

struct CachedTableLeaf {
  std::optional<BtreePageView> leaf;
  std::int64_t min_rowid = 0;
  std::int64_t max_rowid = 0;
};

[[nodiscard]] inline bool PeekTableRowidCached(const Pager& pager, BtreePageGeometry geom,
                                               const BtreePageView& tbl_root, std::int64_t target,
                                               CachedTableLeaf& cache,
                                               ByteView& payload_out) noexcept {
  if (cache.leaf.has_value() && target >= cache.min_rowid && target <= cache.max_rowid) [[likely]] {
    BtreePageSearchResult search{};
    if (cache.leaf->TrySearchRowid(target, search) && search.comparison == 0 &&
        cache.leaf->TryDecodeLeafLocalCell(search.cell_index, payload_out)) {
      return true;
    }
  }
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
      if (search.comparison != 0 || !cur.TryDecodeLeafLocalCell(search.cell_index, payload_out)) {
        return false;
      }
      ByteView dummy{};
      std::int64_t first_rid = 0;
      std::int64_t last_rid = 0;
      if (cur.TryDecodeLeafLocalCell(0U, dummy, &first_rid) &&
          cur.TryDecodeLeafLocalCell(cur.cell_count() - 1U, dummy, &last_rid)) {
        cache.leaf.emplace(cur);
        cache.min_rowid = first_rid;
        cache.max_rowid = last_rid;
      }
      return true;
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

[[nodiscard]] inline bool FastSliceEqual(std::string_view a, std::string_view b) noexcept {
  return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

[[nodiscard]] inline bool CompositeTermsEqual(const CompositeAggTerm& a,
                                              const CompositeAggTerm& b) noexcept {
  return a.kind == b.kind && a.has_arg == b.has_arg && a.arg_from_index == b.arg_from_index &&
         a.real_affinity == b.real_affinity && a.val_col.kind == b.val_col.kind &&
         a.val_col.record_field == b.val_col.record_field;
}

[[nodiscard]] bool ParseOrderedAggStepSequence(
    const BytecodeProgram& program, std::span<const vm_detail::RuntimeAggregate> aggregates,
    std::span<const Instruction> insns, std::size_t& pos, std::size_t limit, CursorId idx_cursor,
    bool has_tbl, CursorId tbl_cursor, std::uint8_t agg_count,
    std::array<CompositeAggTerm, kMaxFastAggregates>& out_terms) noexcept {
  struct ReadInfo {
    std::uint32_t reg = 0U;
    bool from_index = false;
    bool real_affinity = false;
    FastReadColumn col{};
  };
  std::array<ReadInfo, kMaxFastAggregates> reads{};
  std::uint8_t read_count = 0U;
  std::array<bool, kMaxFastAggregates> seen{};
  std::uint8_t seen_count = 0U;

  while (pos < limit && seen_count < agg_count) {
    if (const auto* rf = InstructionAs<ReadFieldInstruction>(&insns[pos]);
        rf != nullptr && !rf->missing_value_affinity.has_value()) {
      const bool from_index = (rf->cursor == idx_cursor);
      const bool from_table = has_tbl && (rf->cursor == tbl_cursor);
      if (!from_index && !from_table) {
        return false;
      }
      const ReadCursorDescriptor& cdesc = program.cursor(rf->cursor);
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
      reads[read_count++] = ReadInfo{
          .reg = rf->output.value(),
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
        if (reads[i - 1U].reg == ra->input.value()) {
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
      if (aidx >= agg_count || seen[aidx] || sa->effect_output.has_value()) {
        return false;
      }
      const AggregateDescriptor& adesc = program.aggregate(sa->aggregate);
      const BuiltinAggregateKind bkind = aggregates[aidx].function->builtin_kind();
      if (!IsFastBuiltinAggregate(bkind) || adesc.argument_count > 1U) {
        return false;
      }
      CompositeAggTerm term{};
      term.kind = bkind;
      term.has_arg = (adesc.argument_count == 1U);
      if (term.has_arg) {
        bool found = false;
        for (std::uint8_t i = read_count; i > 0U; --i) {
          if (reads[i - 1U].reg == sa->first_argument.value()) {
            term.arg_from_index = reads[i - 1U].from_index;
            term.real_affinity = reads[i - 1U].real_affinity;
            term.val_col = reads[i - 1U].col;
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
      out_terms[aidx] = term;
      seen[aidx] = true;
      ++seen_count;
      ++pos;
      continue;
    }
    return false;
  }
  return seen_count == agg_count;
}

[[nodiscard]] bool VerifyOrderedFlushBlock(
    std::span<const Instruction> insns, std::size_t start, RegisterId has_group_reg,
    std::uint8_t agg_count, RegisterId saved_key_reg, RegisterId result_first,
    std::uint8_t output_count,
    const std::array<PeekOrderedGroupOutputTerm, kMaxFastGroupOutputs>& outputs) noexcept {
  if (start + 4U >= insns.size()) {
    return false;
  }
  const auto* jf = InstructionAs<JumpIfInstruction>(&insns[start]);
  if (jf == nullptr || jf->condition != JumpCondition::IfFalse || jf->input != has_group_reg) {
    return false;
  }
  std::size_t p = start + 1U;
  if (p + agg_count + output_count + 1U + agg_count + 1U > insns.size()) {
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
  for (std::uint8_t i = 0U; i < output_count; ++i) {
    const auto* cp = InstructionAs<CopyInstruction>(&insns[p + i]);
    if (cp == nullptr || cp->output.value() != result_first.value() + i) {
      return false;
    }
    const std::uint32_t expected_in =
        outputs[i].is_group_key ? saved_key_reg.value() : fin_outs[outputs[i].agg_index];
    if (cp->input.value() != expected_in) {
      return false;
    }
  }
  p += output_count;
  const auto* rr = InstructionAs<ResultRowInstruction>(&insns[p]);
  if (rr == nullptr || rr->first != result_first || rr->count != output_count) {
    return false;
  }
  ++p;
  for (std::uint8_t i = 0U; i < agg_count; ++i) {
    const auto* cls = InstructionAs<CloseAggregateInstruction>(&insns[p + i]);
    if (cls == nullptr || cls->aggregate.value() != i) {
      return false;
    }
  }
  p += agg_count;
  const auto* jmp = InstructionAs<JumpInstruction>(&insns[p]);
  if (jmp == nullptr || jmp->target.value() >= insns.size() ||
      !IsInstruction<HaltInstruction>(insns[jmp->target.value()])) {
    return false;
  }
  std::size_t ep = jf->target.value();
  if (ep + static_cast<std::size_t>(agg_count) * 2U >= insns.size()) {
    return false;
  }
  for (std::uint8_t i = 0U; i < agg_count; ++i) {
    const auto* fin = InstructionAs<FinalizeAggregateInstruction>(&insns[ep + i]);
    if (fin == nullptr || fin->aggregate.value() != i) {
      return false;
    }
  }
  ep += agg_count;
  for (std::uint8_t i = 0U; i < agg_count; ++i) {
    const auto* cls = InstructionAs<CloseAggregateInstruction>(&insns[ep + i]);
    if (cls == nullptr || cls->aggregate.value() != i) {
      return false;
    }
  }
  ep += agg_count;
  return ep == jmp->target.value();
}

}  // namespace

bool Vm::Impl::TryAnalyzePeekOrderedIndexGroupBy() noexcept {
  const std::span<const Instruction> insns = program_->instructions();
  const std::size_t agg_cnt = aggregates_.size();
  const std::size_t out_cnt = program_->result_columns().size();
  if (insns.data() == nullptr || insns.size() < 25U || agg_cnt == 0U ||
      agg_cnt > kMaxFastAggregates || out_cnt == 0U || out_cnt > kMaxFastGroupOutputs ||
      !program_->write_cursors().empty() || !program_->sorters().empty() ||
      !program_->top_ns().empty() || !program_->relations().empty() ||
      !program_->windows().empty() || !program_->coroutines().empty()) {
    return false;
  }
  const auto agg_count_u8 = static_cast<std::uint8_t>(agg_cnt);
  const auto out_count_u8 = static_cast<std::uint8_t>(out_cnt);

  // Expect 3 initial LoadConstant instructions (has_group, prev_key, saved_key) followed by
  // agg_cnt OpenAggregate instructions.
  std::size_t pos = 0U;
  while (pos < 4U && pos < insns.size() && IsInstruction<LoadConstantInstruction>(insns[pos])) {
    ++pos;
  }
  if (pos == 0U || pos + agg_cnt + 5U >= insns.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < agg_cnt; ++i) {
    const auto* oa = InstructionAs<OpenAggregateInstruction>(&insns[pos + i]);
    if (oa == nullptr || oa->aggregate.value() != i) {
      return false;
    }
  }
  pos += agg_cnt;

  const auto* open_idx = InstructionAs<OpenReadCursorInstruction>(&insns[pos]);
  const auto* rew = InstructionAs<RewindInstruction>(&insns[pos + 1U]);
  if (open_idx == nullptr || rew == nullptr || rew->cursor != open_idx->cursor) {
    return false;
  }
  const ReadCursorDescriptor& idx_desc = program_->cursor(open_idx->cursor);
  if (idx_desc.storage != CursorStorageKind::Index || idx_desc.index_columns.empty() ||
      program_->symbol(idx_desc.index_columns[0].collation) != BinaryCollation().name()) {
    return false;
  }
  const std::size_t empty_target = rew->empty_target.value();
  pos += 2U;

  bool has_table_cursor = false;
  CursorId table_cursor{0};
  std::uint32_t index_rowid_field = 0U;
  std::size_t loop_target_pc = pos;

  if (pos + 6U < insns.size()) {
    const auto* rf_rid1 = InstructionAs<ReadFieldInstruction>(&insns[pos]);
    const auto* open_tbl = InstructionAs<OpenReadCursorInstruction>(&insns[pos + 1U]);
    const auto* seek_tbl1 = InstructionAs<SeekTableRowIdInstruction>(&insns[pos + 2U]);
    const auto* jmp_body = InstructionAs<JumpInstruction>(&insns[pos + 3U]);
    const auto* rf_rid2 = InstructionAs<ReadFieldInstruction>(&insns[pos + 4U]);
    const auto* seek_tbl2 = InstructionAs<SeekTableRowIdInstruction>(&insns[pos + 5U]);
    if (rf_rid1 != nullptr && open_tbl != nullptr && seek_tbl1 != nullptr &&
        seek_tbl1->without_rowid_pk_count == 0U && jmp_body != nullptr && rf_rid2 != nullptr &&
        seek_tbl2 != nullptr && seek_tbl2->without_rowid_pk_count == 0U &&
        rf_rid1->cursor == open_idx->cursor && !rf_rid1->missing_value_affinity.has_value() &&
        rf_rid1->field.value() < idx_desc.fields.size() && open_tbl->cursor != open_idx->cursor &&
        program_->cursor(open_tbl->cursor).storage == CursorStorageKind::RowIdTable &&
        seek_tbl1->cursor == open_tbl->cursor && seek_tbl1->key == rf_rid1->output &&
        jmp_body->target.value() == pos + 6U && rf_rid2->cursor == open_idx->cursor &&
        !rf_rid2->missing_value_affinity.has_value() && rf_rid2->field == rf_rid1->field &&
        seek_tbl2->cursor == open_tbl->cursor && seek_tbl2->key == rf_rid2->output) {
      const CursorFieldSource& rid_src = idx_desc.fields[rf_rid1->field.value()];
      if (rid_src.kind != CursorFieldSourceKind::RecordField ||
          rid_src.record_field > kMaxInlineFieldIndex ||
          rid_src.missing_value_kind != MissingFieldValueKind::Null) {
        return false;
      }
      has_table_cursor = true;
      table_cursor = open_tbl->cursor;
      index_rowid_field = rid_src.record_field;
      loop_target_pc = pos + 4U;
      pos += 6U;
    }
  }

  if (pos + 5U >= insns.size()) {
    return false;
  }
  const auto* rf_key = InstructionAs<ReadFieldInstruction>(&insns[pos]);
  if (rf_key == nullptr || rf_key->missing_value_affinity.has_value()) {
    return false;
  }
  const bool key_from_index = (rf_key->cursor == open_idx->cursor);
  const bool key_from_table = has_table_cursor && (rf_key->cursor == table_cursor);
  if (!key_from_index && !key_from_table) {
    return false;
  }
  const ReadCursorDescriptor& key_cdesc = program_->cursor(rf_key->cursor);
  if (rf_key->field.value() >= key_cdesc.fields.size()) {
    return false;
  }
  const CursorFieldSource& key_csrc = key_cdesc.fields[rf_key->field.value()];
  FastReadColumn key_col{};
  if (key_csrc.kind == CursorFieldSourceKind::RowId && key_from_table) {
    key_col = FastReadColumn{.kind = FastReadSourceKind::RowId, .record_field = 0U};
  } else if (key_csrc.kind == CursorFieldSourceKind::RecordField &&
             key_csrc.record_field <= kMaxInlineFieldIndex &&
             key_csrc.missing_value_kind == MissingFieldValueKind::Null) {
    key_col = FastReadColumn{.kind = FastReadSourceKind::RecordField,
                             .record_field = key_csrc.record_field};
  } else {
    return false;
  }
  const RegisterId cur_key_reg = rf_key->output;
  const auto* jf_has = InstructionAs<JumpIfInstruction>(&insns[pos + 1U]);
  const auto* cmp_grp = InstructionAs<CompareInstruction>(&insns[pos + 2U]);
  const auto* jf_chg = InstructionAs<JumpIfInstruction>(&insns[pos + 3U]);
  if (jf_has == nullptr || cmp_grp == nullptr || jf_chg == nullptr ||
      jf_has->condition != JumpCondition::IfFalse || cmp_grp->comparison != SqlComparison::Is ||
      cmp_grp->affinity != TypeAffinity::None ||
      program_->symbol(cmp_grp->collation) != BinaryCollation().name() ||
      cmp_grp->right != cur_key_reg || jf_chg->condition != JumpCondition::IfFalse ||
      jf_chg->input != cmp_grp->output) {
    return false;
  }
  const RegisterId has_group_reg = jf_has->input;
  const RegisterId prev_key_reg = cmp_grp->left;
  const std::size_t emit_pc = jf_chg->target.value();
  const std::size_t first_pc = jf_has->target.value();
  if (emit_pc <= pos + 4U || first_pc <= emit_pc || first_pc >= insns.size()) {
    return false;
  }

  // Parse same-group branch [pos + 4 .. emit_pc - 1].
  std::size_t sp = pos + 4U;
  std::array<CompositeAggTerm, kMaxFastAggregates> same_terms{};
  if (!ParseOrderedAggStepSequence(*program_, aggregates_, insns, sp, emit_pc, open_idx->cursor,
                                   has_table_cursor, table_cursor, agg_count_u8, same_terms)) {
    return false;
  }
  if (sp + 1U != emit_pc) {
    return false;
  }
  const auto* jmp_same = InstructionAs<JumpInstruction>(&insns[sp]);
  if (jmp_same == nullptr) {
    return false;
  }
  const std::size_t next_pc = jmp_same->target.value();
  if (next_pc <= first_pc || next_pc >= insns.size()) {
    return false;
  }
  const auto* nxt = InstructionAs<NextInstruction>(&insns[next_pc]);
  if (nxt == nullptr || nxt->cursor != open_idx->cursor ||
      nxt->next_target.value() != loop_target_pc) {
    return false;
  }

  // Parse emit-group branch [emit_pc .. first_pc - 1].
  std::size_t ep = emit_pc;
  if (ep + agg_count_u8 + out_count_u8 + 1U + agg_count_u8 + 2U >= first_pc) {
    return false;
  }
  std::array<std::uint32_t, kMaxFastAggregates> fin_outs{};
  for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
    const auto* fin = InstructionAs<FinalizeAggregateInstruction>(&insns[ep + i]);
    if (fin == nullptr || fin->aggregate.value() != i) {
      return false;
    }
    fin_outs[i] = fin->output.value();
  }
  ep += agg_count_u8;
  const std::size_t copies_start = ep;
  ep += out_count_u8;
  const auto* rr = InstructionAs<ResultRowInstruction>(&insns[ep]);
  if (rr == nullptr || rr->count != out_count_u8) {
    return false;
  }
  const RegisterId result_first = rr->first;
  ++ep;
  for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
    const auto* rst = InstructionAs<ResetAggregateInstruction>(&insns[ep + i]);
    if (rst == nullptr || rst->aggregate.value() != i) {
      return false;
    }
  }
  ep += agg_count_u8;
  const auto* cp_prev = InstructionAs<CopyInstruction>(&insns[ep]);
  if (cp_prev == nullptr || cp_prev->input != cur_key_reg || cp_prev->output != prev_key_reg) {
    return false;
  }
  ++ep;
  std::array<CompositeAggTerm, kMaxFastAggregates> emit_terms{};
  if (!ParseOrderedAggStepSequence(*program_, aggregates_, insns, ep, first_pc, open_idx->cursor,
                                   has_table_cursor, table_cursor, agg_count_u8, emit_terms)) {
    return false;
  }
  for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
    if (!CompositeTermsEqual(same_terms[i], emit_terms[i])) {
      return false;
    }
  }
  if (ep + 2U != first_pc) {
    return false;
  }
  const auto* rf_save_emit = InstructionAs<ReadFieldInstruction>(&insns[ep]);
  const auto* jmp_emit = InstructionAs<JumpInstruction>(&insns[ep + 1U]);
  if (rf_save_emit == nullptr || jmp_emit == nullptr || rf_save_emit->cursor != rf_key->cursor ||
      rf_save_emit->field != rf_key->field || rf_save_emit->missing_value_affinity.has_value() ||
      jmp_emit->target.value() != next_pc) {
    return false;
  }
  const RegisterId saved_key_reg = rf_save_emit->output;

  // Map output copies now that saved_key_reg is known.
  std::array<PeekOrderedGroupOutputTerm, kMaxFastGroupOutputs> outputs{};
  for (std::uint8_t i = 0U; i < out_count_u8; ++i) {
    const auto* cp = InstructionAs<CopyInstruction>(&insns[copies_start + i]);
    if (cp == nullptr || cp->output.value() != result_first.value() + i) {
      return false;
    }
    if (cp->input == saved_key_reg) {
      outputs[i] = PeekOrderedGroupOutputTerm{.is_group_key = true, .agg_index = 0U};
    } else {
      bool found = false;
      for (std::uint8_t a = 0U; a < agg_count_u8; ++a) {
        if (cp->input.value() == fin_outs[a]) {
          outputs[i] = PeekOrderedGroupOutputTerm{.is_group_key = false, .agg_index = a};
          found = true;
          break;
        }
      }
      if (!found) {
        return false;
      }
    }
  }

  // Parse first-group branch [first_pc .. next_pc - 1].
  std::size_t fp = first_pc;
  const auto* cp_first = InstructionAs<CopyInstruction>(&insns[fp]);
  if (cp_first == nullptr || cp_first->input != cur_key_reg || cp_first->output != prev_key_reg) {
    return false;
  }
  ++fp;
  std::array<CompositeAggTerm, kMaxFastAggregates> first_terms{};
  if (!ParseOrderedAggStepSequence(*program_, aggregates_, insns, fp, next_pc, open_idx->cursor,
                                   has_table_cursor, table_cursor, agg_count_u8, first_terms)) {
    return false;
  }
  for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
    if (!CompositeTermsEqual(same_terms[i], first_terms[i])) {
      return false;
    }
  }
  if (fp + 2U != next_pc) {
    return false;
  }
  const auto* rf_save_first = InstructionAs<ReadFieldInstruction>(&insns[fp]);
  const auto* lc_one = InstructionAs<LoadConstantInstruction>(&insns[fp + 1U]);
  if (rf_save_first == nullptr || lc_one == nullptr || rf_save_first->cursor != rf_key->cursor ||
      rf_save_first->field != rf_key->field || rf_save_first->output != saved_key_reg ||
      lc_one->output != has_group_reg ||
      program_->constant(lc_one->constant).integer_value() != 1) {
    return false;
  }

  // Verify post-loop and empty-table flush tails.
  if (!VerifyOrderedFlushBlock(insns, next_pc + 1U, has_group_reg, agg_count_u8, saved_key_reg,
                               result_first, out_count_u8, outputs) ||
      !VerifyOrderedFlushBlock(insns, empty_target, has_group_reg, agg_count_u8, saved_key_reg,
                               result_first, out_count_u8, outputs)) {
    return false;
  }

  PeekOrderedIndexGroupByPlan plan{};
  plan.index_cursor = open_idx->cursor;
  plan.has_table_cursor = has_table_cursor;
  plan.table_cursor = table_cursor;
  plan.index_rowid_field = index_rowid_field;
  plan.key_from_index = key_from_index;
  plan.key_col = key_col;
  plan.agg_count = agg_count_u8;
  plan.aggs = same_terms;
  plan.result_first = result_first;
  plan.output_count = out_count_u8;
  plan.outputs = outputs;

  fast_kernels_.kind = FastKernelKind::PeekOrderedIndexGroupBy;
  fast_kernels_.entry_pc = 0U;
  fast_kernels_.ordered_group_by = plan;
  return true;
}

bool Vm::Impl::TryRunZeroPinOrderedGroupByFast(VmStep& step_out) noexcept {
  if (pager_ == nullptr ||
      !RefreshCachedPagerGeometry(*pager_, cached_geom_, cached_geom_page_size_,
                                  cached_geom_usable_size_)) {
    return false;
  }
  const BtreePageGeometry geom = cached_geom_;
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::Four;
  const PeekOrderedIndexGroupByPlan& plan = fast_kernels_.ordered_group_by;

  const PageNumber idx_root_pg{program_->cursor(plan.index_cursor).root_page.value()};
  BtreePageView idx_root = BtreePageView::FromCachedHeader(
      {}, idx_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafIndex), 0U);
  if (!TryPeekCachedView(*pager_, idx_root_pg, geom, idx_root) || idx_root.is_table()) {
    return false;
  }
  if (idx_root.cell_count() == 0U) {
    if (!idx_root.is_leaf()) {
      return false;
    }
    executed_instruction_count_ += 12U;
    execution_data_version_.reset();
    execution_dirty_ = false;
    state_ = VmState::Done;
    step_out = VmStep::Done;
    return true;
  }

  BtreePageView tbl_root = BtreePageView::FromCachedHeader(
      {}, PageNumber{1U}, geom, static_cast<std::uint64_t>(BtreePageType::LeafTable), 0U);
  if (plan.has_table_cursor) {
    const PageNumber tbl_root_pg{program_->cursor(plan.table_cursor).root_page.value()};
    if (!TryPeekCachedView(*pager_, tbl_root_pg, geom, tbl_root) || !tbl_root.is_table()) {
      return false;
    }
  }

  // Descend to leftmost leaf of index B-tree.
  struct IdxFrame {
    BtreePageView page;
    std::size_t index = 0U;
  };
  std::array<std::optional<IdxFrame>, kMaxPeekDepth> stack{};
  std::size_t depth = 0U;
  BtreePageView cur = idx_root;
  while (!cur.is_leaf()) {
    if (depth + 1U >= kMaxPeekDepth) {
      return false;
    }
    stack[depth].emplace(IdxFrame{.page = cur, .index = 0U});
    ++depth;
    PageNumber left_child{};
    if (!cur.TryReadInteriorChild(0U, left_child)) {
      return false;
    }
    BtreePageView child_view = cur;
    if (!TryPeekCachedView(*pager_, left_child, geom, child_view) || child_view.is_table() ||
        child_view.cell_count() == 0U) {
      return false;
    }
    cur = child_view;
  }

  fast_stream_.Reset();
  CachedTableLeaf tbl_cache{};
  enum class CurKeyKind : std::uint8_t { Empty = 0, Null = 1, Integer = 2, Text = 3 };
  CurKeyKind cur_key_kind = CurKeyKind::Empty;
  std::int64_t cur_key_int = 0;
  std::uint32_t cur_key_text_off = 0U;
  std::uint32_t cur_key_text_len = 0U;
  std::array<GroupAggAccum, kMaxFastAggregates> aggs{};
  std::uint64_t rows_scanned = 0U;

  const auto flush_current_group = [&]() noexcept -> bool {
    if (cur_key_kind == CurKeyKind::Empty) {
      return true;
    }
    if (fast_stream_.group_rows.size() >= kMaxFastPeekGroupRows) {
      return false;
    }
    FastGroupRow out_row{};
    for (std::uint8_t i = 0U; i < plan.output_count; ++i) {
      FastGroupValue& dst = out_row.values[i];
      if (plan.outputs[i].is_group_key) {
        if (cur_key_kind == CurKeyKind::Integer) {
          dst.kind = FastGroupValue::Kind::Integer;
          dst.integer = cur_key_int;
        } else if (cur_key_kind == CurKeyKind::Text) {
          dst.kind = FastGroupValue::Kind::TextSlice;
          dst.text_off = cur_key_text_off;
          dst.text_len = cur_key_text_len;
        } else {
          dst.kind = FastGroupValue::Kind::Null;
        }
      } else {
        const std::uint8_t a = plan.outputs[i].agg_index;
        if (!FinalizeFastNumericAggToValue(plan.aggs[a], aggs[a], dst)) {
          return false;
        }
      }
    }
    try {
      fast_stream_.group_rows.push_back(out_row);
    } catch (...) {
      return false;
    }
    return true;
  };

  const auto process_cell = [&](ByteView idx_payload) noexcept -> bool {
    ++rows_scanned;
    std::int64_t rid = 0;
    ByteView tbl_payload{};
    if (plan.has_table_cursor) {
      const FastRecordScalar rid_sc =
          TryReadInlineRecordField(idx_payload, plan.index_rowid_field, allow_format4);
      if (rid_sc.kind != FastRecordScalarKind::Integer) {
        return false;
      }
      rid = rid_sc.integer_value;
      if (!PeekTableRowidCached(*pager_, geom, tbl_root, rid, tbl_cache, tbl_payload)) {
        return false;
      }
    }

    // Fast decode of group key (supports Null, Integer, Text; falls back on Real/Blob).
    CurKeyKind row_kind = CurKeyKind::Null;
    std::int64_t row_int = 0;
    std::string_view row_sv{};
    if (plan.key_from_index && plan.key_col.kind == FastReadSourceKind::RecordField &&
        plan.key_col.record_field == 0U && idx_payload.size() >= 3U) {
      const std::byte* const p = idx_payload.data();
      const auto hdr = std::to_integer<std::uint8_t>(p[0]);
      const auto st0 = std::to_integer<std::uint8_t>(p[1]);
      if (hdr >= 2U && hdr < 0x80U && hdr <= idx_payload.size() && st0 >= 13U && st0 < 0x80U &&
          (st0 & 1U) == 1U) [[likely]] {
        const auto tlen = static_cast<std::size_t>((st0 - 13U) >> 1U);
        if (tlen <= idx_payload.size() - hdr) [[likely]] {
          row_kind = CurKeyKind::Text;
          row_sv = std::string_view{reinterpret_cast<const char*>(p + hdr), tlen};
        } else {
          return false;
        }
      } else {
        const FastRecordScalar ksc =
            ReadFastColumn(idx_payload, 0, false, plan.key_col, allow_format4);
        if (ksc.kind == FastRecordScalarKind::Integer) {
          row_kind = CurKeyKind::Integer;
          row_int = ksc.integer_value;
        } else if (ksc.kind == FastRecordScalarKind::Text) {
          row_kind = CurKeyKind::Text;
          row_sv = std::string_view{reinterpret_cast<const char*>(ksc.bytes_value.data()),
                                    ksc.bytes_value.size()};
        } else if (ksc.kind == FastRecordScalarKind::Null ||
                   ksc.kind == FastRecordScalarKind::Missing) {
          row_kind = CurKeyKind::Null;
        } else {
          return false;
        }
      }
    } else {
      const FastRecordScalar ksc =
          plan.key_from_index ? ReadFastColumn(idx_payload, 0, false, plan.key_col, allow_format4)
                              : ReadFastColumn(tbl_payload, rid, true, plan.key_col, allow_format4);
      if (ksc.kind == FastRecordScalarKind::Integer) {
        row_kind = CurKeyKind::Integer;
        row_int = ksc.integer_value;
      } else if (ksc.kind == FastRecordScalarKind::Text) {
        row_kind = CurKeyKind::Text;
        row_sv = std::string_view{reinterpret_cast<const char*>(ksc.bytes_value.data()),
                                  ksc.bytes_value.size()};
      } else if (ksc.kind == FastRecordScalarKind::Null ||
                 ksc.kind == FastRecordScalarKind::Missing) {
        row_kind = CurKeyKind::Null;
      } else {
        return false;
      }
    }

    bool same_group = false;
    if (cur_key_kind == row_kind) {
      if (row_kind == CurKeyKind::Integer) {
        same_group = (row_int == cur_key_int);
      } else if (row_kind == CurKeyKind::Text) {
        const std::string_view prev_sv{fast_stream_.group_text_arena.data() + cur_key_text_off,
                                       cur_key_text_len};
        same_group = FastSliceEqual(row_sv, prev_sv);
      } else if (row_kind == CurKeyKind::Null) {
        same_group = true;
      }
    }

    if (!same_group) {
      if (!flush_current_group()) {
        return false;
      }
      for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
        aggs[a] = GroupAggAccum{};
      }
      cur_key_kind = row_kind;
      if (row_kind == CurKeyKind::Integer) {
        cur_key_int = row_int;
      } else if (row_kind == CurKeyKind::Text) {
        if (row_sv.size() > limits_.maximum_value_bytes ||
            row_sv.size() > std::numeric_limits<std::uint32_t>::max() ||
            fast_stream_.group_text_arena.size() >
                std::numeric_limits<std::uint32_t>::max() - row_sv.size()) {
          return false;
        }
        cur_key_text_off = static_cast<std::uint32_t>(fast_stream_.group_text_arena.size());
        cur_key_text_len = static_cast<std::uint32_t>(row_sv.size());
        try {
          fast_stream_.group_text_arena.append(row_sv.data(), row_sv.size());
        } catch (...) {
          return false;
        }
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
        fst =
            TryReadNumericFieldFast(idx_payload, term.val_col.record_field, allow_format4, iv, rv);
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

  // Walk entire index in order.
  while (true) {
    if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
      fast_stream_.Reset();
      return false;
    }
    const std::size_t cell_cnt = cur.cell_count();
    for (std::size_t idx = 0U; idx < cell_cnt; ++idx) {
      ByteView idx_payload{};
      if (!cur.TryDecodeLeafLocalCell(idx, idx_payload) || !process_cell(idx_payload)) {
        fast_stream_.Reset();
        return false;
      }
    }
    bool moved = false;
    while (depth > 0U) {
      auto& parent_opt = stack[depth - 1U];
      if (!parent_opt.has_value()) {
        fast_stream_.Reset();
        return false;
      }
      IdxFrame& parent = *parent_opt;
      if (parent.index < parent.page.cell_count()) {
        ByteView sep_payload{};
        if (!parent.page.TryDecodeIndexLocalCell(parent.index, sep_payload) ||
            !process_cell(sep_payload)) {
          fast_stream_.Reset();
          return false;
        }
        ++parent.index;
        PageNumber next_child{};
        if (!parent.page.TryReadInteriorChild(parent.index, next_child)) {
          fast_stream_.Reset();
          return false;
        }
        BtreePageView desc_view = parent.page;
        if (!TryPeekCachedView(*pager_, next_child, geom, desc_view) || desc_view.is_table() ||
            desc_view.cell_count() == 0U) {
          fast_stream_.Reset();
          return false;
        }
        while (!desc_view.is_leaf()) {
          if (depth + 1U >= kMaxPeekDepth) {
            fast_stream_.Reset();
            return false;
          }
          stack[depth].emplace(IdxFrame{.page = desc_view, .index = 0U});
          ++depth;
          PageNumber left_child{};
          if (!desc_view.TryReadInteriorChild(0U, left_child)) {
            fast_stream_.Reset();
            return false;
          }
          BtreePageView next_left = desc_view;
          if (!TryPeekCachedView(*pager_, left_child, geom, next_left) || next_left.is_table() ||
              next_left.cell_count() == 0U) {
            fast_stream_.Reset();
            return false;
          }
          desc_view = next_left;
        }
        cur = desc_view;
        moved = true;
        break;
      }
      --depth;
    }
    if (!moved) {
      break;
    }
  }

  if (!flush_current_group()) {
    fast_stream_.Reset();
    return false;
  }

  executed_instruction_count_ += rows_scanned * (6U + plan.agg_count * 2U) + 16U;
  if (fast_stream_.group_rows.empty()) {
    fast_stream_.Reset();
    execution_data_version_.reset();
    execution_dirty_ = false;
    state_ = VmState::Done;
    step_out = VmStep::Done;
    return true;
  }

  const std::uint32_t first = plan.result_first.value();
  if (!PublishFastGroupRowToRegisters(fast_stream_.group_rows[0], plan.output_count,
                                      fast_stream_.group_text_arena, registers_, first)) {
    fast_stream_.Reset();
    return false;
  }
  fast_stream_.kind = FastStreamKind::GroupRows;
  fast_stream_.index = 1U;
  fast_stream_.group_result_first = first;
  fast_stream_.group_output_count = plan.output_count;
  row_first_ = first;
  row_count_ = plan.output_count;
  state_ = VmState::Row;
  step_out = VmStep::Row;
  return true;
}

bool Vm::Impl::TryAnalyzePeekIndexNestedLoopJoinGroupBy() noexcept {
  const std::span<const Instruction> insns = program_->instructions();
  const std::size_t agg_cnt = aggregates_.size();
  const std::size_t out_cnt = program_->result_columns().size();
  if (insns.data() == nullptr || insns.size() < 40U || program_->sorters().size() != 1U ||
      agg_cnt == 0U || agg_cnt > kMaxFastAggregates || out_cnt == 0U ||
      out_cnt > kMaxFastGroupOutputs || program_->cursors().size() != 3U ||
      !program_->write_cursors().empty() || !program_->top_ns().empty() ||
      !program_->relations().empty() || !program_->windows().empty() ||
      !program_->coroutines().empty()) {
    return false;
  }
  const OrderingRecordDescriptor& sdesc = program_->sorter(SorterId{0});
  if (sdesc.key_field_count != 1U || sdesc.key_columns.size() != 1U ||
      program_->symbol(sdesc.key_columns[0].collation) != BinaryCollation().name()) {
    return false;
  }
  const auto agg_count_u8 = static_cast<std::uint8_t>(agg_cnt);
  const auto out_count_u8 = static_cast<std::uint8_t>(out_cnt);

  // Prologue: initial LoadConstants, open_sorter 0, open_aggregate 0..A-1, open_read outer,
  // open_read inner_idx, open_read inner_tbl, rewind outer -> close_pc.
  std::size_t pos = 0U;
  while (pos < 16U && pos < insns.size() && IsInstruction<LoadConstantInstruction>(insns[pos])) {
    ++pos;
  }
  if (pos + agg_cnt + 14U >= insns.size()) {
    return false;
  }
  const auto* os = InstructionAs<OpenSorterInstruction>(&insns[pos]);
  if (os == nullptr || os->sorter.value() != 0U) {
    return false;
  }
  ++pos;
  for (std::size_t i = 0U; i < agg_cnt; ++i) {
    const auto* oa = InstructionAs<OpenAggregateInstruction>(&insns[pos + i]);
    if (oa == nullptr || oa->aggregate.value() != i) {
      return false;
    }
  }
  pos += agg_cnt;

  const auto* open_outer = InstructionAs<OpenReadCursorInstruction>(&insns[pos]);
  const auto* open_idx = InstructionAs<OpenReadCursorInstruction>(&insns[pos + 1U]);
  const auto* open_tbl = InstructionAs<OpenReadCursorInstruction>(&insns[pos + 2U]);
  const auto* rew_outer = InstructionAs<RewindInstruction>(&insns[pos + 3U]);
  if (open_outer == nullptr || open_idx == nullptr || open_tbl == nullptr || rew_outer == nullptr ||
      rew_outer->cursor != open_outer->cursor) {
    return false;
  }
  const CursorId outer_c = open_outer->cursor;
  const CursorId idx_c = open_idx->cursor;
  const CursorId tbl_c = open_tbl->cursor;
  if (outer_c == idx_c || outer_c == tbl_c || idx_c == tbl_c) {
    return false;
  }
  const ReadCursorDescriptor& outer_desc = program_->cursor(outer_c);
  const ReadCursorDescriptor& idx_desc = program_->cursor(idx_c);
  const ReadCursorDescriptor& tbl_desc = program_->cursor(tbl_c);
  if (outer_desc.storage != CursorStorageKind::RowIdTable ||
      idx_desc.storage != CursorStorageKind::Index || idx_desc.index_columns.empty() ||
      tbl_desc.storage != CursorStorageKind::RowIdTable) {
    return false;
  }
  const std::size_t outer_loop_pc = pos + 4U;
  const std::size_t close_pc = rew_outer->empty_target.value();
  pos = outer_loop_pc;

  // Match outer key read (must be outer RowId -> strictly increasing & unique!).
  RegisterId outer_key_reg{0};
  if (const auto* rr_ok = InstructionAs<ReadRowIdInstruction>(&insns[pos]);
      rr_ok != nullptr && rr_ok->cursor == outer_c) {
    outer_key_reg = rr_ok->output;
    ++pos;
  } else if (const auto* rf_ok = InstructionAs<ReadFieldInstruction>(&insns[pos]);
             rf_ok != nullptr && rf_ok->cursor == outer_c &&
             !rf_ok->missing_value_affinity.has_value() &&
             rf_ok->field.value() < outer_desc.fields.size() &&
             outer_desc.fields[rf_ok->field.value()].kind == CursorFieldSourceKind::RowId) {
    outer_key_reg = rf_ok->output;
    ++pos;
  } else {
    return false;
  }

  std::optional<std::size_t> outer_next_pc_opt;
  if (pos < insns.size()) {
    if (const auto* jn = InstructionAs<JumpIfInstruction>(&insns[pos]);
        jn != nullptr && jn->condition == JumpCondition::IfNull && jn->input == outer_key_reg) {
      outer_next_pc_opt = jn->target.value();
      ++pos;
    }
  }
  RegisterId seek_key_reg = outer_key_reg;
  if (pos < insns.size()) {
    if (const auto* cp = InstructionAs<CopyInstruction>(&insns[pos]);
        cp != nullptr && cp->input == seek_key_reg) {
      seek_key_reg = cp->output;
      ++pos;
    }
  }
  if (pos < insns.size()) {
    if (const auto* aff = InstructionAs<ApplyAffinityInstruction>(&insns[pos]);
        aff != nullptr && aff->input == seek_key_reg && aff->output == seek_key_reg) {
      if (!IsIntPreservingAffinity(aff->affinity)) {
        return false;
      }
      ++pos;
    }
  }
  if (pos + 6U >= insns.size()) {
    return false;
  }
  const auto* seek_idx = InstructionAs<SeekIndexInstruction>(&insns[pos]);
  const std::size_t inner_loop_pc = pos + 1U;
  const auto* chk_idx = InstructionAs<CheckIndexRangeInstruction>(&insns[inner_loop_pc]);
  const auto* rf_rid = InstructionAs<ReadFieldInstruction>(&insns[inner_loop_pc + 1U]);
  const auto* seek_tbl = InstructionAs<SeekTableRowIdInstruction>(&insns[inner_loop_pc + 2U]);
  if (seek_idx == nullptr || chk_idx == nullptr || rf_rid == nullptr || seek_tbl == nullptr ||
      seek_idx->cursor != idx_c || seek_idx->mode != IndexSeekMode::GreaterOrEqual ||
      seek_idx->key_count != 1U || seek_idx->first_key != seek_key_reg ||
      chk_idx->cursor != idx_c || chk_idx->mode != IndexRangeEndMode::Inclusive ||
      chk_idx->key_count != 1U || chk_idx->first_key != seek_key_reg || rf_rid->cursor != idx_c ||
      rf_rid->missing_value_affinity.has_value() ||
      rf_rid->field.value() >= idx_desc.fields.size() || seek_tbl->cursor != tbl_c ||
      seek_tbl->without_rowid_pk_count != 0U || seek_tbl->key != rf_rid->output) {
    return false;
  }
  const CursorFieldSource& rid_src = idx_desc.fields[rf_rid->field.value()];
  if (rid_src.kind != CursorFieldSourceKind::RecordField ||
      rid_src.record_field > kMaxInlineFieldIndex ||
      rid_src.missing_value_kind != MissingFieldValueKind::Null) {
    return false;
  }
  const std::size_t outer_next_pc = seek_idx->missing_target.value();
  if (outer_next_pc_opt.has_value() && *outer_next_pc_opt != outer_next_pc) {
    return false;
  }
  if (outer_next_pc + 1U != close_pc || outer_next_pc >= insns.size()) {
    return false;
  }
  const auto* nxt_outer = InstructionAs<NextInstruction>(&insns[outer_next_pc]);
  if (nxt_outer == nullptr || nxt_outer->cursor != outer_c ||
      nxt_outer->next_target.value() != outer_loop_pc) {
    return false;
  }

  // Parse body between seek_table_rowid and insert_sorter 0.
  struct SorterFieldOrigin {
    bool valid = false;
    bool from_outer = false;
    bool real_affinity = false;
    FastReadColumn col{};
  };
  constexpr std::size_t kMaxJoinSorterFields = 16U;
  std::array<SorterFieldOrigin, kMaxJoinSorterFields> reg_origins{};
  std::size_t bpos = inner_loop_pc + 3U;
  std::uint32_t ins_first_val = 0U;
  std::uint32_t ins_val_count = 0U;
  std::size_t ins_sorter_pc = 0U;
  // Track temporary register -> origin in a 64-entry table.
  std::array<SorterFieldOrigin, 64U> tmp_reg_origins{};
  while (bpos < outer_next_pc) {
    if (const auto* is = InstructionAs<InsertSorterInstruction>(&insns[bpos]); is != nullptr) {
      if (is->sorter.value() != 0U || is->value_count == 0U ||
          is->value_count > kMaxJoinSorterFields ||
          is->first_value.value() + is->value_count > tmp_reg_origins.size()) {
        return false;
      }
      ins_first_val = is->first_value.value();
      ins_val_count = is->value_count;
      ins_sorter_pc = bpos;
      break;
    }
    if (const auto* rf = InstructionAs<ReadFieldInstruction>(&insns[bpos]);
        rf != nullptr && !rf->missing_value_affinity.has_value() &&
        rf->output.value() < tmp_reg_origins.size()) {
      const bool from_outer = (rf->cursor == outer_c);
      const bool from_tbl = (rf->cursor == tbl_c);
      if (!from_outer && !from_tbl) {
        return false;
      }
      const ReadCursorDescriptor& cdesc = from_outer ? outer_desc : tbl_desc;
      if (rf->field.value() >= cdesc.fields.size()) {
        return false;
      }
      const CursorFieldSource& csrc = cdesc.fields[rf->field.value()];
      FastReadColumn col{};
      if (csrc.kind == CursorFieldSourceKind::RowId) {
        col = FastReadColumn{.kind = FastReadSourceKind::RowId, .record_field = 0U};
      } else if (csrc.kind == CursorFieldSourceKind::RecordField &&
                 csrc.record_field <= kMaxInlineFieldIndex &&
                 csrc.missing_value_kind == MissingFieldValueKind::Null) {
        col = FastReadColumn{.kind = FastReadSourceKind::RecordField,
                             .record_field = csrc.record_field};
      } else {
        return false;
      }
      tmp_reg_origins[rf->output.value()] = SorterFieldOrigin{
          .valid = true,
          .from_outer = from_outer,
          .real_affinity = false,
          .col = col,
      };
      ++bpos;
      continue;
    }
    if (const auto* rr_in = InstructionAs<ReadRowIdInstruction>(&insns[bpos]);
        rr_in != nullptr && rr_in->output.value() < tmp_reg_origins.size() &&
        (rr_in->cursor == outer_c || rr_in->cursor == tbl_c)) {
      tmp_reg_origins[rr_in->output.value()] = SorterFieldOrigin{
          .valid = true,
          .from_outer = (rr_in->cursor == outer_c),
          .real_affinity = false,
          .col = FastReadColumn{.kind = FastReadSourceKind::RowId, .record_field = 0U},
      };
      ++bpos;
      continue;
    }
    if (const auto* ra = InstructionAs<RealAffinityInstruction>(&insns[bpos]);
        ra != nullptr && ra->input == ra->output && ra->input.value() < tmp_reg_origins.size() &&
        tmp_reg_origins[ra->input.value()].valid) {
      tmp_reg_origins[ra->input.value()].real_affinity = true;
      ++bpos;
      continue;
    }
    return false;
  }
  if (ins_sorter_pc == 0U) {
    return false;
  }
  for (std::uint32_t f = 0U; f < ins_val_count; ++f) {
    reg_origins[f] = tmp_reg_origins[ins_first_val + f];
    if (!reg_origins[f].valid) {
      return false;
    }
  }
  // Crucial correctness invariant: sorter key field 0 MUST be outer RowId!
  if (!reg_origins[0].from_outer || reg_origins[0].col.kind != FastReadSourceKind::RowId) {
    return false;
  }

  // Verify inner loop tail between ins_sorter_pc + 1 and outer_next_pc.
  std::optional<std::size_t> inner_next_pc;
  for (std::size_t k = ins_sorter_pc + 1U; k < outer_next_pc; ++k) {
    if (const auto* nr = InstructionAs<NullRowInstruction>(&insns[k]);
        nr != nullptr && !nr->enabled && (nr->cursor == idx_c || nr->cursor == tbl_c)) {
      continue;
    }
    if (const auto* inxt = InstructionAs<NextInstruction>(&insns[k]);
        inxt != nullptr && inxt->cursor == idx_c && inxt->next_target.value() == inner_loop_pc &&
        !inner_next_pc.has_value()) {
      inner_next_pc = k;
      continue;
    }
    if (const auto* jmp = InstructionAs<JumpInstruction>(&insns[k]);
        jmp != nullptr && jmp->target.value() == outer_next_pc) {
      continue;
    }
    return false;
  }
  if (!inner_next_pc.has_value() || chk_idx->end_target.value() <= *inner_next_pc ||
      chk_idx->end_target.value() > outer_next_pc) {
    return false;
  }

  // Skip cursor closes and locate rewind_sorter 0.
  std::size_t dpos = close_pc;
  while (dpos < insns.size() && IsInstruction<CloseCursorInstruction>(insns[dpos])) {
    ++dpos;
  }
  if (dpos >= insns.size()) {
    return false;
  }
  const auto* rew_s = InstructionAs<RewindSorterInstruction>(&insns[dpos]);
  if (rew_s == nullptr || rew_s->sorter.value() != 0U) {
    return false;
  }
  const std::size_t drain_loop_pc = dpos + 1U;
  dpos = drain_loop_pc;

  std::array<std::int32_t, 64U> reg_to_sf{};
  reg_to_sf.fill(-1);
  RegisterId cur_key_reg{0};
  bool saw_key_sf = false;
  while (dpos < insns.size()) {
    const auto* rsf = InstructionAs<ReadSorterFieldInstruction>(&insns[dpos]);
    if (rsf == nullptr) {
      break;
    }
    if (rsf->sorter.value() != 0U || rsf->field >= ins_val_count ||
        rsf->output.value() >= reg_to_sf.size()) {
      return false;
    }
    reg_to_sf[rsf->output.value()] = static_cast<std::int32_t>(rsf->field);
    if (rsf->field == 0U) {
      cur_key_reg = rsf->output;
      saw_key_sf = true;
    }
    ++dpos;
  }
  if (!saw_key_sf || dpos + 3U >= insns.size()) {
    return false;
  }
  const auto* jf_has = InstructionAs<JumpIfInstruction>(&insns[dpos]);
  const auto* cmp_grp = InstructionAs<CompareInstruction>(&insns[dpos + 1U]);
  const auto* jf_chg = InstructionAs<JumpIfInstruction>(&insns[dpos + 2U]);
  if (jf_has == nullptr || cmp_grp == nullptr || jf_chg == nullptr ||
      jf_has->condition != JumpCondition::IfFalse || cmp_grp->comparison != SqlComparison::Is ||
      cmp_grp->affinity != TypeAffinity::None ||
      program_->symbol(cmp_grp->collation) != BinaryCollation().name() ||
      cmp_grp->right != cur_key_reg || jf_chg->condition != JumpCondition::IfFalse ||
      jf_chg->input != cmp_grp->output) {
    return false;
  }
  const RegisterId has_group_reg = jf_has->input;
  const RegisterId prev_key_reg = cmp_grp->left;
  const std::size_t emit_pc = jf_chg->target.value();
  const std::size_t first_pc = jf_has->target.value();
  if (emit_pc <= dpos + 3U || first_pc <= emit_pc || first_pc >= insns.size()) {
    return false;
  }

  const auto parse_sorter_agg_steps =
      [&](std::size_t& cur_p, std::size_t limit,
          std::array<CompositeAggTerm, kMaxFastAggregates>& out_terms) noexcept -> bool {
    std::array<std::int32_t, 64U> local_sf = reg_to_sf;
    std::array<bool, kMaxFastAggregates> seen{};
    std::uint8_t seen_cnt = 0U;
    while (cur_p < limit && seen_cnt < agg_count_u8) {
      if (const auto* cp = InstructionAs<CopyInstruction>(&insns[cur_p]);
          cp != nullptr && cp->input.value() < local_sf.size() &&
          cp->output.value() < local_sf.size() && local_sf[cp->input.value()] >= 0) {
        local_sf[cp->output.value()] = local_sf[cp->input.value()];
        ++cur_p;
        continue;
      }
      if (const auto* sa = InstructionAs<StepAggregateInstruction>(&insns[cur_p]); sa != nullptr) {
        const std::uint32_t aidx = sa->aggregate.value();
        if (aidx >= agg_count_u8 || seen[aidx] || sa->effect_output.has_value()) {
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
          if (sa->first_argument.value() >= local_sf.size() ||
              local_sf[sa->first_argument.value()] < 0) {
            return false;
          }
          const SorterFieldOrigin& orig =
              reg_origins[static_cast<std::size_t>(local_sf[sa->first_argument.value()])];
          term.arg_from_index = orig.from_outer;  // true => outer, false => inner table
          term.real_affinity = orig.real_affinity;
          term.val_col = orig.col;
        } else if (bkind != BuiltinAggregateKind::Count) {
          return false;
        }
        out_terms[aidx] = term;
        seen[aidx] = true;
        ++seen_cnt;
        ++cur_p;
        continue;
      }
      return false;
    }
    return seen_cnt == agg_count_u8;
  };

  // Same-group branch.
  std::size_t sp = dpos + 3U;
  std::array<CompositeAggTerm, kMaxFastAggregates> same_terms{};
  if (!parse_sorter_agg_steps(sp, emit_pc, same_terms) || sp + 1U != emit_pc) {
    return false;
  }
  const auto* jmp_same = InstructionAs<JumpInstruction>(&insns[sp]);
  if (jmp_same == nullptr) {
    return false;
  }
  const std::size_t next_sorter_pc = jmp_same->target.value();
  if (next_sorter_pc <= first_pc || next_sorter_pc >= insns.size()) {
    return false;
  }
  const auto* nxt_s = InstructionAs<NextSorterInstruction>(&insns[next_sorter_pc]);
  if (nxt_s == nullptr || nxt_s->sorter.value() != 0U ||
      nxt_s->next_target.value() != drain_loop_pc) {
    return false;
  }

  // Emit-group branch.
  std::size_t ep = emit_pc;
  if (ep + agg_count_u8 + out_count_u8 + 1U + agg_count_u8 + 2U >= first_pc) {
    return false;
  }
  std::array<std::uint32_t, kMaxFastAggregates> fin_outs{};
  for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
    const auto* fin = InstructionAs<FinalizeAggregateInstruction>(&insns[ep + i]);
    if (fin == nullptr || fin->aggregate.value() != i) {
      return false;
    }
    fin_outs[i] = fin->output.value();
  }
  ep += agg_count_u8;
  const std::size_t copies_start = ep;
  ep += out_count_u8;
  const auto* rr = InstructionAs<ResultRowInstruction>(&insns[ep]);
  if (rr == nullptr || rr->count != out_count_u8) {
    return false;
  }
  const RegisterId result_first = rr->first;
  ++ep;
  for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
    const auto* rst = InstructionAs<ResetAggregateInstruction>(&insns[ep + i]);
    if (rst == nullptr || rst->aggregate.value() != i) {
      return false;
    }
  }
  ep += agg_count_u8;
  const auto* cp_prev = InstructionAs<CopyInstruction>(&insns[ep]);
  if (cp_prev == nullptr || cp_prev->input != cur_key_reg || cp_prev->output != prev_key_reg) {
    return false;
  }
  ++ep;
  std::array<CompositeAggTerm, kMaxFastAggregates> emit_terms{};
  if (!parse_sorter_agg_steps(ep, first_pc, emit_terms)) {
    return false;
  }
  for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
    if (!CompositeTermsEqual(same_terms[i], emit_terms[i])) {
      return false;
    }
  }
  // Collect saved passthrough registers copied from sorter fields before jump -> next_sorter_pc.
  std::array<std::int32_t, 64U> saved_reg_to_sf{};
  saved_reg_to_sf.fill(-1);
  std::size_t emit_saved_count = 0U;
  while (ep + 1U < first_pc) {
    const auto* cp = InstructionAs<CopyInstruction>(&insns[ep]);
    if (cp == nullptr || cp->input.value() >= reg_to_sf.size() ||
        reg_to_sf[cp->input.value()] < 0 || cp->output.value() >= saved_reg_to_sf.size()) {
      return false;
    }
    saved_reg_to_sf[cp->output.value()] = reg_to_sf[cp->input.value()];
    ++emit_saved_count;
    ++ep;
  }
  if (ep + 1U != first_pc) {
    return false;
  }
  const auto* jmp_emit = InstructionAs<JumpInstruction>(&insns[ep]);
  if (jmp_emit == nullptr || jmp_emit->target.value() != next_sorter_pc) {
    return false;
  }

  // Verify first-group branch matches the same steps and saved passthrough copies.
  std::size_t fp = first_pc;
  const auto* cp_first = InstructionAs<CopyInstruction>(&insns[fp]);
  if (cp_first == nullptr || cp_first->input != cur_key_reg || cp_first->output != prev_key_reg) {
    return false;
  }
  ++fp;
  std::array<CompositeAggTerm, kMaxFastAggregates> first_terms{};
  if (!parse_sorter_agg_steps(fp, next_sorter_pc, first_terms)) {
    return false;
  }
  for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
    if (!CompositeTermsEqual(same_terms[i], first_terms[i])) {
      return false;
    }
  }
  std::size_t first_saved_count = 0U;
  while (fp + 1U < next_sorter_pc) {
    const auto* cp = InstructionAs<CopyInstruction>(&insns[fp]);
    if (cp == nullptr || cp->input.value() >= reg_to_sf.size() ||
        cp->output.value() >= saved_reg_to_sf.size() ||
        saved_reg_to_sf[cp->output.value()] != reg_to_sf[cp->input.value()]) {
      return false;
    }
    ++first_saved_count;
    ++fp;
  }
  if (fp + 1U != next_sorter_pc || first_saved_count != emit_saved_count) {
    return false;
  }
  const auto* lc_one = InstructionAs<LoadConstantInstruction>(&insns[fp]);
  if (lc_one == nullptr || lc_one->output != has_group_reg ||
      program_->constant(lc_one->constant).integer_value() != 1) {
    return false;
  }

  // Map output columns: each output must come from either a saved outer passthrough reg or an agg.
  std::array<PeekJoinGroupOutputTerm, kMaxFastGroupOutputs> outputs{};
  for (std::uint8_t i = 0U; i < out_count_u8; ++i) {
    const auto* cp = InstructionAs<CopyInstruction>(&insns[copies_start + i]);
    if (cp == nullptr || cp->output.value() != result_first.value() + i) {
      return false;
    }
    if (cp->input.value() < saved_reg_to_sf.size() && saved_reg_to_sf[cp->input.value()] >= 0) {
      const SorterFieldOrigin& orig =
          reg_origins[static_cast<std::size_t>(saved_reg_to_sf[cp->input.value()])];
      if (!orig.from_outer) {
        return false;
      }
      outputs[i] = PeekJoinGroupOutputTerm{
          .is_outer_col = true,
          .real_affinity = orig.real_affinity,
          .outer_col = orig.col,
          .agg_index = 0U,
      };
    } else {
      bool found = false;
      for (std::uint8_t a = 0U; a < agg_count_u8; ++a) {
        if (cp->input.value() == fin_outs[a]) {
          outputs[i] = PeekJoinGroupOutputTerm{.is_outer_col = false, .agg_index = a};
          found = true;
          break;
        }
      }
      if (!found) {
        return false;
      }
    }
  }

  // Verify post-loop flush tail ends with CloseSorter + Jump -> Halt (no HAVING filter!).
  const auto verify_join_flush = [&](std::size_t start) noexcept -> bool {
    if (start + 4U >= insns.size()) {
      return false;
    }
    const auto* jf = InstructionAs<JumpIfInstruction>(&insns[start]);
    if (jf == nullptr || jf->condition != JumpCondition::IfFalse || jf->input != has_group_reg) {
      return false;
    }
    std::size_t p = start + 1U;
    if (p + agg_count_u8 + out_count_u8 + 1U + agg_count_u8 + 1U > insns.size()) {
      return false;
    }
    for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
      const auto* fin = InstructionAs<FinalizeAggregateInstruction>(&insns[p + i]);
      if (fin == nullptr || fin->aggregate.value() != i || fin->output.value() != fin_outs[i]) {
        return false;
      }
    }
    p += agg_count_u8;
    for (std::uint8_t i = 0U; i < out_count_u8; ++i) {
      const auto* cp = InstructionAs<CopyInstruction>(&insns[p + i]);
      const auto* orig_cp = InstructionAs<CopyInstruction>(&insns[copies_start + i]);
      if (cp == nullptr || orig_cp == nullptr || cp->input != orig_cp->input ||
          cp->output != orig_cp->output) {
        return false;
      }
    }
    p += out_count_u8;
    const auto* rr_f = InstructionAs<ResultRowInstruction>(&insns[p]);
    if (rr_f == nullptr || rr_f->first != result_first || rr_f->count != out_count_u8) {
      return false;
    }
    ++p;
    for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
      const auto* cls = InstructionAs<CloseAggregateInstruction>(&insns[p + i]);
      if (cls == nullptr || cls->aggregate.value() != i) {
        return false;
      }
    }
    p += agg_count_u8;
    const auto* jmp_close_s = InstructionAs<JumpInstruction>(&insns[p]);
    if (jmp_close_s == nullptr || jmp_close_s->target.value() + 1U >= insns.size()) {
      return false;
    }
    const std::size_t cs_pc = jmp_close_s->target.value();
    const auto* cs = InstructionAs<CloseSorterInstruction>(&insns[cs_pc]);
    if (cs == nullptr || cs->sorter.value() != 0U) {
      return false;
    }
    std::size_t end_pc = cs_pc + 1U;
    if (const auto* jmp_h = InstructionAs<JumpInstruction>(&insns[end_pc]); jmp_h != nullptr) {
      end_pc = jmp_h->target.value();
    }
    if (end_pc >= insns.size() || !IsInstruction<HaltInstruction>(insns[end_pc])) {
      return false;
    }
    // Also verify the empty-group branch at jf->target closes aggregates and reaches cs_pc.
    std::size_t epos = jf->target.value();
    if (epos + static_cast<std::size_t>(agg_count_u8) * 2U != cs_pc) {
      return false;
    }
    for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
      const auto* fin = InstructionAs<FinalizeAggregateInstruction>(&insns[epos + i]);
      if (fin == nullptr || fin->aggregate.value() != i) {
        return false;
      }
    }
    epos += agg_count_u8;
    for (std::uint8_t i = 0U; i < agg_count_u8; ++i) {
      const auto* cls = InstructionAs<CloseAggregateInstruction>(&insns[epos + i]);
      if (cls == nullptr || cls->aggregate.value() != i) {
        return false;
      }
    }
    return true;
  };

  if (!verify_join_flush(next_sorter_pc + 1U) || !verify_join_flush(rew_s->empty_target.value())) {
    return false;
  }

  PeekIndexNestedLoopJoinGroupByPlan plan{};
  plan.outer_cursor = outer_c;
  plan.index_cursor = idx_c;
  plan.table_cursor = tbl_c;
  plan.index_descending = idx_desc.index_columns[0].order == BytecodeSortOrder::Descending;
  plan.group_key_descending = sdesc.key_columns[0].order == BytecodeSortOrder::Descending;
  plan.index_rowid_field = rid_src.record_field;
  plan.agg_count = agg_count_u8;
  plan.aggs = same_terms;
  plan.result_first = result_first;
  plan.output_count = out_count_u8;
  plan.outputs = outputs;

  fast_kernels_.kind = FastKernelKind::PeekIndexNestedLoopJoinGroupBy;
  fast_kernels_.entry_pc = 0U;
  fast_kernels_.join_group_by = plan;
  return true;
}

bool Vm::Impl::TryRunZeroPinJoinGroupByFast(VmStep& step_out) noexcept {
  if (pager_ == nullptr ||
      !RefreshCachedPagerGeometry(*pager_, cached_geom_, cached_geom_page_size_,
                                  cached_geom_usable_size_)) {
    return false;
  }
  const BtreePageGeometry geom = cached_geom_;
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::Four;
  const PeekIndexNestedLoopJoinGroupByPlan& plan = fast_kernels_.join_group_by;

  const PageNumber outer_root_pg{program_->cursor(plan.outer_cursor).root_page.value()};
  BtreePageView outer_root = BtreePageView::FromCachedHeader(
      {}, outer_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafTable), 0U);
  if (!TryPeekCachedView(*pager_, outer_root_pg, geom, outer_root) || !outer_root.is_table()) {
    return false;
  }
  if (outer_root.cell_count() == 0U) {
    if (!outer_root.is_leaf()) {
      return false;
    }
    executed_instruction_count_ += 12U;
    execution_data_version_.reset();
    execution_dirty_ = false;
    state_ = VmState::Done;
    step_out = VmStep::Done;
    return true;
  }

  const PageNumber idx_root_pg{program_->cursor(plan.index_cursor).root_page.value()};
  BtreePageView idx_root = BtreePageView::FromCachedHeader(
      {}, idx_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafIndex), 0U);
  if (!TryPeekCachedView(*pager_, idx_root_pg, geom, idx_root) || idx_root.is_table()) {
    return false;
  }
  if (idx_root.cell_count() == 0U) {
    if (!idx_root.is_leaf()) {
      return false;
    }
    executed_instruction_count_ += 12U;
    execution_data_version_.reset();
    execution_dirty_ = false;
    state_ = VmState::Done;
    step_out = VmStep::Done;
    return true;
  }

  const PageNumber tbl_root_pg{program_->cursor(plan.table_cursor).root_page.value()};
  BtreePageView tbl_root = BtreePageView::FromCachedHeader(
      {}, tbl_root_pg, geom, static_cast<std::uint64_t>(BtreePageType::LeafTable), 0U);
  if (!TryPeekCachedView(*pager_, tbl_root_pg, geom, tbl_root) || !tbl_root.is_table()) {
    return false;
  }

  // Check whether any aggregate actually needs inner table payload columns.
  bool needs_inner_table = false;
  for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
    if (plan.aggs[a].has_arg && !plan.aggs[a].arg_from_index &&
        plan.aggs[a].val_col.kind == FastReadSourceKind::RecordField) {
      needs_inner_table = true;
      break;
    }
  }

  struct TreeFrame {
    BtreePageView page;
    std::size_t index = 0U;
  };

  fast_stream_.Reset();
  CachedTableLeaf tbl_cache{};
  std::uint64_t inner_rows_scanned = 0U;
  std::uint64_t outer_rows_scanned = 0U;

  // For one outer row (unique outer_rowid), seek inner index for outer_rowid and aggregate.
  const auto process_outer_row = [&](std::int64_t outer_rowid,
                                     ByteView outer_payload) noexcept -> bool {
    ++outer_rows_scanned;
    std::array<TreeFrame, kMaxPeekDepth> istack{
        TreeFrame{.page = idx_root, .index = 0U}, TreeFrame{.page = idx_root, .index = 0U},
        TreeFrame{.page = idx_root, .index = 0U}, TreeFrame{.page = idx_root, .index = 0U},
        TreeFrame{.page = idx_root, .index = 0U}, TreeFrame{.page = idx_root, .index = 0U},
        TreeFrame{.page = idx_root, .index = 0U}, TreeFrame{.page = idx_root, .index = 0U},
    };
    std::size_t idepth = 0U;
    BtreePageView icur = idx_root;
    const IndexInt64ProbeOptions probe{
        .target = outer_rowid,
        .prefix_bias = 1,
        .descending = plan.index_descending,
        .allow_const_ints = allow_format4,
    };
    std::size_t icur_idx = 0U;
    while (true) {
      BtreePageSearchResult search{};
      if (!icur.TrySearchIndexInt64(probe, search)) {
        return false;
      }
      if (icur.is_leaf()) {
        icur_idx = search.insertion_index;
        break;
      }
      if (idepth + 1U >= kMaxPeekDepth) {
        return false;
      }
      istack[idepth] = TreeFrame{.page = icur, .index = search.insertion_index};
      ++idepth;
      PageNumber child{};
      if (!icur.TryReadInteriorChild(search.insertion_index, child)) {
        return false;
      }
      BtreePageView cview = icur;
      if (!TryPeekCachedView(*pager_, child, geom, cview) || cview.is_table() ||
          cview.cell_count() == 0U) {
        return false;
      }
      icur = cview;
    }

    std::array<GroupAggAccum, kMaxFastAggregates> aggs{};
    std::uint64_t matched = 0U;

    const auto step_idx_cell = [&](ByteView idx_payload, bool& ended) noexcept -> bool {
      const FastRecordScalar k0 = TryReadInlineRecordField(idx_payload, 0U, allow_format4);
      if (k0.kind != FastRecordScalarKind::Integer) {
        return false;
      }
      if (k0.integer_value != outer_rowid) {
        ended = true;
        return true;
      }
      ++matched;
      ++inner_rows_scanned;
      std::int64_t inner_rid = 0;
      ByteView inner_payload{};
      if (needs_inner_table) {
        const FastRecordScalar rid_sc =
            TryReadInlineRecordField(idx_payload, plan.index_rowid_field, allow_format4);
        if (rid_sc.kind != FastRecordScalarKind::Integer) {
          return false;
        }
        inner_rid = rid_sc.integer_value;
        if (!PeekTableRowidCached(*pager_, geom, tbl_root, inner_rid, tbl_cache, inner_payload)) {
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
        if (term.arg_from_index) {  // From outer_cursor
          if (term.val_col.kind == FastReadSourceKind::RowId) {
            iv = outer_rowid;
            fst = FastFieldReadStatus::Integer;
          } else {
            fst = TryReadNumericFieldFast(outer_payload, term.val_col.record_field, allow_format4,
                                          iv, rv);
          }
        } else {  // From inner table_cursor
          if (term.val_col.kind == FastReadSourceKind::RowId) {
            if (!needs_inner_table) {
              const FastRecordScalar rid_sc =
                  TryReadInlineRecordField(idx_payload, plan.index_rowid_field, allow_format4);
              if (rid_sc.kind != FastRecordScalarKind::Integer) {
                return false;
              }
              inner_rid = rid_sc.integer_value;
            }
            iv = inner_rid;
            fst = FastFieldReadStatus::Integer;
          } else {
            fst = TryReadNumericFieldFast(inner_payload, term.val_col.record_field, allow_format4,
                                          iv, rv);
          }
        }
        if (!StepFastNumericAggTerm(term, aggs[a], fst, iv, rv)) {
          return false;
        }
      }
      return true;
    };

    bool ended = false;
    while (!ended) {
      const std::size_t cell_cnt = icur.cell_count();
      for (; icur_idx < cell_cnt; ++icur_idx) {
        ByteView idx_payload{};
        if (!icur.TryDecodeLeafLocalCell(icur_idx, idx_payload) ||
            !step_idx_cell(idx_payload, ended)) {
          return false;
        }
        if (ended) {
          break;
        }
      }
      if (ended) {
        break;
      }
      bool moved = false;
      while (idepth > 0U) {
        TreeFrame& parent = istack[idepth - 1U];
        if (parent.index < parent.page.cell_count()) {
          ByteView sep_payload{};
          if (!parent.page.TryDecodeIndexLocalCell(parent.index, sep_payload) ||
              !step_idx_cell(sep_payload, ended)) {
            return false;
          }
          if (ended) {
            break;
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
            if (idepth + 1U >= kMaxPeekDepth) {
              return false;
            }
            istack[idepth] = TreeFrame{.page = desc_view, .index = 0U};
            ++idepth;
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
          icur = desc_view;
          icur_idx = 0U;
          moved = true;
          break;
        }
        --idepth;
      }
      if (!moved) {
        break;
      }
    }

    if (matched == 0U) {
      return true;
    }
    if (fast_stream_.group_rows.size() >= kMaxFastPeekGroupRows) {
      return false;
    }
    FastGroupRow out_row{};
    for (std::uint8_t i = 0U; i < plan.output_count; ++i) {
      FastGroupValue& dst = out_row.values[i];
      const PeekJoinGroupOutputTerm& oterm = plan.outputs[i];
      if (oterm.is_outer_col) {
        const FastRecordScalar sc =
            ReadFastColumn(outer_payload, outer_rowid, true, oterm.outer_col, allow_format4);
        if (!StoreScalarToFastGroupValue(sc, oterm.real_affinity, limits_.maximum_value_bytes,
                                         fast_stream_.group_text_arena, dst)) {
          return false;
        }
      } else {
        const std::uint8_t a = oterm.agg_index;
        if (!FinalizeFastNumericAggToValue(plan.aggs[a], aggs[a], dst)) {
          return false;
        }
      }
    }
    try {
      fast_stream_.group_rows.push_back(out_row);
    } catch (...) {
      return false;
    }
    return true;
  };

  // Walk outer RowIdTable in ascending rowid order (table B-tree stores rows only in leaves).
  std::array<TreeFrame, kMaxPeekDepth> ostack{
      TreeFrame{.page = outer_root, .index = 0U}, TreeFrame{.page = outer_root, .index = 0U},
      TreeFrame{.page = outer_root, .index = 0U}, TreeFrame{.page = outer_root, .index = 0U},
      TreeFrame{.page = outer_root, .index = 0U}, TreeFrame{.page = outer_root, .index = 0U},
      TreeFrame{.page = outer_root, .index = 0U}, TreeFrame{.page = outer_root, .index = 0U},
  };
  std::size_t odepth = 0U;
  BtreePageView ocur = outer_root;
  while (!ocur.is_leaf()) {
    if (odepth + 1U >= kMaxPeekDepth) {
      fast_stream_.Reset();
      return false;
    }
    ostack[odepth] = TreeFrame{.page = ocur, .index = 0U};
    ++odepth;
    PageNumber left_child{};
    if (!ocur.TryReadInteriorChild(0U, left_child)) {
      fast_stream_.Reset();
      return false;
    }
    BtreePageView child_view = ocur;
    if (!TryPeekCachedView(*pager_, left_child, geom, child_view) || !child_view.is_table()) {
      fast_stream_.Reset();
      return false;
    }
    ocur = child_view;
  }

  while (true) {
    if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
      fast_stream_.Reset();
      return false;
    }
    const std::size_t ocells = ocur.cell_count();
    for (std::size_t i = 0U; i < ocells; ++i) {
      ByteView opayload{};
      std::int64_t orid = 0;
      if (!ocur.TryDecodeLeafLocalCell(i, opayload, &orid) || !process_outer_row(orid, opayload)) {
        fast_stream_.Reset();
        return false;
      }
    }
    bool moved = false;
    while (odepth > 0U) {
      TreeFrame& parent = ostack[odepth - 1U];
      if (parent.index < parent.page.cell_count()) {
        ++parent.index;
        PageNumber next_child{};
        if (!parent.page.TryReadInteriorChild(parent.index, next_child)) {
          fast_stream_.Reset();
          return false;
        }
        BtreePageView desc_view = parent.page;
        if (!TryPeekCachedView(*pager_, next_child, geom, desc_view) || !desc_view.is_table()) {
          fast_stream_.Reset();
          return false;
        }
        while (!desc_view.is_leaf()) {
          if (odepth + 1U >= kMaxPeekDepth) {
            fast_stream_.Reset();
            return false;
          }
          ostack[odepth] = TreeFrame{.page = desc_view, .index = 0U};
          ++odepth;
          PageNumber left_child{};
          if (!desc_view.TryReadInteriorChild(0U, left_child)) {
            fast_stream_.Reset();
            return false;
          }
          BtreePageView next_left = desc_view;
          if (!TryPeekCachedView(*pager_, left_child, geom, next_left) || !next_left.is_table()) {
            fast_stream_.Reset();
            return false;
          }
          desc_view = next_left;
        }
        ocur = desc_view;
        moved = true;
        break;
      }
      --odepth;
    }
    if (!moved) {
      break;
    }
  }

  if (plan.group_key_descending && fast_stream_.group_rows.size() > 1U) {
    std::ranges::reverse(fast_stream_.group_rows);
  }
  executed_instruction_count_ +=
      outer_rows_scanned * 8U + inner_rows_scanned * (6U + plan.agg_count * 2U) + 16U;
  if (fast_stream_.group_rows.empty()) {
    fast_stream_.Reset();
    execution_data_version_.reset();
    execution_dirty_ = false;
    state_ = VmState::Done;
    step_out = VmStep::Done;
    return true;
  }

  const std::uint32_t first = plan.result_first.value();
  if (!PublishFastGroupRowToRegisters(fast_stream_.group_rows[0], plan.output_count,
                                      fast_stream_.group_text_arena, registers_, first)) {
    fast_stream_.Reset();
    return false;
  }
  fast_stream_.kind = FastStreamKind::GroupRows;
  fast_stream_.index = 1U;
  fast_stream_.group_result_first = first;
  fast_stream_.group_output_count = plan.output_count;
  row_first_ = first;
  row_count_ = plan.output_count;
  state_ = VmState::Row;
  step_out = VmStep::Row;
  return true;
}

}  // namespace modern_sqlite
