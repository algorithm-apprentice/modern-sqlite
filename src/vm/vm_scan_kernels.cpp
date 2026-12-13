#include "vm_scan_kernels.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "vm_internal.hpp"
#include "vm_kernel_helpers.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::ApplyFastIntBinaryOp;
using vm_detail::CheckInt64RangeEnded;
using vm_detail::FastGlobalAggOp;
using vm_detail::FastGroupRow;
using vm_detail::FastGroupValue;
using vm_detail::FastKernelKind;
using vm_detail::FastReadColumn;
using vm_detail::FastReadSourceKind;
using vm_detail::FastStreamKind;
using vm_detail::FindOrAddReadCol;
using vm_detail::GlobalScanAggregatePlan;
using vm_detail::IntUnionPlan;
using vm_detail::IsBtreeReadCursor;
using vm_detail::IsFastBuiltinAggregate;
using vm_detail::IsSupportedIntBinaryOp;
using vm_detail::kMaxFastAggregates;
using vm_detail::kMaxFastReadCols;
using vm_detail::kNoFastPc;
using vm_detail::ReadFastColumn;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::ScanTopNRejectPlan;
using vm_detail::SortedIntDistinctPlan;
using vm_detail::UnionBranchScan;
using vm_detail::VmError;
using vm_detail::VmFastKernelPlan;

constexpr std::size_t kMaxFastUnionInts = 524288U;
constexpr std::uint32_t kMaxInlineFieldIndex = 7U;

[[nodiscard]] inline std::optional<FastReadColumn> TryDecodeReadSource(
    const BytecodeProgram& program, CursorId cursor, const Instruction& ins,
    RegisterId& out_reg) noexcept {
  return vm_detail::TryDecodeReadSource(program, cursor, ins, out_reg, kMaxInlineFieldIndex);
}

[[nodiscard, maybe_unused]] bool TryAnalyzeGlobalScanAggregate(
    const BytecodeProgram& program, std::span<const RuntimeAggregate> aggregates,
    VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  for (std::size_t next_idx = 0U; next_idx < insns.size(); ++next_idx) {
    const auto* next = InstructionAs<NextInstruction>(&insns[next_idx]);
    if (next == nullptr) {
      continue;
    }
    const std::uint32_t loop_pc = next->next_target.value();
    if (loop_pc >= next_idx || !IsBtreeReadCursor(program, next->cursor)) {
      continue;
    }
    GlobalScanAggregatePlan plan{};
    plan.cursor = next->cursor;
    plan.loop_pc = loop_pc;
    plan.next_pc = static_cast<std::uint32_t>(next_idx);

    std::size_t pos = loop_pc;
    if (const auto* rng = InstructionAs<CheckIndexRangeInstruction>(&insns[pos]); rng != nullptr) {
      const ReadCursorDescriptor& cdesc = program.cursor(next->cursor);
      if (rng->cursor != next->cursor || rng->key_count != 1U ||
          cdesc.storage != CursorStorageKind::Index || cdesc.index_columns.empty()) {
        continue;
      }
      plan.has_range_check = true;
      plan.range_mode = rng->mode;
      plan.range_key_reg = rng->first_key;
      plan.range_exit_pc = rng->end_target.value();
      plan.range_descending = cdesc.index_columns[0].order == BytecodeSortOrder::Descending;
      ++pos;
    }

    // Track register -> read_col_slot produced inside this iteration.
    std::array<std::uint8_t, 64> reg_to_slot{};
    reg_to_slot.fill(0xFFU);
    bool valid = true;
    for (; pos < next_idx; ++pos) {
      RegisterId read_reg{0};
      if (const auto src = TryDecodeReadSource(program, next->cursor, insns[pos], read_reg);
          src.has_value()) {
        if (read_reg.value() >= reg_to_slot.size()) {
          valid = false;
          break;
        }
        const std::uint8_t slot = FindOrAddReadCol(plan.read_cols, plan.read_col_count, *src);
        if (slot >= kMaxFastReadCols) {
          valid = false;
          break;
        }
        reg_to_slot[read_reg.value()] = slot;
        continue;
      }
      if (const auto* step = InstructionAs<StepAggregateInstruction>(&insns[pos]);
          step != nullptr) {
        if (step->effect_output.has_value() || plan.agg_count >= kMaxFastAggregates) {
          valid = false;
          break;
        }
        const std::uint32_t agg_idx = step->aggregate.value();
        const AggregateDescriptor& adesc = program.aggregate(step->aggregate);
        const BuiltinAggregateKind bkind = aggregates[agg_idx].function->builtin_kind();
        if (!IsFastBuiltinAggregate(bkind) || adesc.argument_count > 1U) {
          valid = false;
          break;
        }
        FastGlobalAggOp op{};
        op.aggregate_index = agg_idx;
        op.kind = bkind;
        if (adesc.argument_count == 1U) {
          if (step->first_argument.value() >= reg_to_slot.size() ||
              reg_to_slot[step->first_argument.value()] == 0xFFU) {
            valid = false;
            break;
          }
          op.has_argument = true;
          op.read_col_slot = reg_to_slot[step->first_argument.value()];
        } else if (bkind != BuiltinAggregateKind::Count) {
          valid = false;
          break;
        }
        plan.aggs[plan.agg_count++] = op;
        continue;
      }
      valid = false;
      break;
    }
    if (valid && plan.agg_count > 0U) {
      out.kind = FastKernelKind::GlobalScanAggregate;
      out.entry_pc = plan.loop_pc;
      out.global_agg = plan;
      return true;
    }
  }
  return false;
}

[[nodiscard, maybe_unused]] bool TryAnalyzeScanTopNReject(const BytecodeProgram& program,
                                                          VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  for (std::size_t next_idx = 0U; next_idx < insns.size(); ++next_idx) {
    const auto* next = InstructionAs<NextInstruction>(&insns[next_idx]);
    if (next == nullptr) {
      continue;
    }
    const std::uint32_t loop_pc = next->next_target.value();
    if (loop_pc + 2U >= next_idx || !IsBtreeReadCursor(program, next->cursor)) {
      continue;
    }
    RegisterId read_reg{0};
    const auto src = TryDecodeReadSource(program, next->cursor, insns[loop_pc], read_reg);
    if (!src.has_value()) {
      continue;
    }
    std::size_t chk_pos = loop_pc + 1U;
    RegisterId key_reg = read_reg;
    bool has_real_affinity = false;
    bool has_copy = false;
    if (chk_pos < next_idx) {
      if (const auto* ra = InstructionAs<RealAffinityInstruction>(&insns[chk_pos]);
          ra != nullptr && ra->input == read_reg && ra->output == read_reg) {
        has_real_affinity = true;
        ++chk_pos;
      }
    }
    if (chk_pos < next_idx) {
      if (const auto* cp = InstructionAs<CopyInstruction>(&insns[chk_pos]);
          cp != nullptr && cp->input == key_reg) {
        key_reg = cp->output;
        has_copy = true;
        ++chk_pos;
      }
    }
    // For multi-key top-N (`ORDER BY k0, k1 LIMIT N`), skip pure side-effect-free instructions
    // that populate secondary key registers before `check_top_n`.
    const ReadCursorDescriptor& cdesc = program.cursor(next->cursor);
    while (chk_pos < next_idx && !IsInstruction<CheckTopNInstruction>(insns[chk_pos])) {
      const auto* rf = InstructionAs<ReadFieldInstruction>(&insns[chk_pos]);
      const auto* rr = InstructionAs<ReadRowIdInstruction>(&insns[chk_pos]);
      const auto* ra = InstructionAs<RealAffinityInstruction>(&insns[chk_pos]);
      const auto* cp = InstructionAs<CopyInstruction>(&insns[chk_pos]);
      const auto* lc = InstructionAs<LoadConstantInstruction>(&insns[chk_pos]);
      const bool rf_safe =
          rf != nullptr && rf->cursor == next->cursor && rf->output != key_reg &&
          !rf->missing_value_affinity.has_value() && rf->field.value() < cdesc.fields.size() &&
          cdesc.fields[rf->field.value()].missing_value_kind != MissingFieldValueKind::Unsupported;
      const bool safe_skip =
          rf_safe || (rr != nullptr && rr->cursor == next->cursor && rr->output != key_reg) ||
          (ra != nullptr && ra->output != key_reg) || (cp != nullptr && cp->output != key_reg) ||
          (lc != nullptr && lc->output != key_reg);
      if (!safe_skip) {
        break;
      }
      ++chk_pos;
    }
    if (chk_pos >= next_idx) {
      continue;
    }
    const auto* chk = InstructionAs<CheckTopNInstruction>(&insns[chk_pos]);
    if (chk == nullptr || chk->key_count == 0U || chk->first_key != key_reg ||
        chk->rejected_target.value() != next_idx) {
      continue;
    }
    const std::size_t reject_len = (chk_pos - loop_pc) + 2U;
    out.kind = FastKernelKind::ScanTopNReject;
    out.entry_pc = loop_pc;
    out.top_n = ScanTopNRejectPlan{
        .cursor = next->cursor,
        .top_n = chk->top_n,
        .loop_pc = loop_pc,
        .next_pc = static_cast<std::uint32_t>(next_idx),
        .key_source = *src,
        .read_reg = read_reg,
        .key_reg = key_reg,
        .has_copy = has_copy,
        .has_real_affinity = has_real_affinity,
        .reject_insns = static_cast<std::uint8_t>(std::min<std::size_t>(reject_len, 255U)),
    };
    return true;
  }
  return false;
}

[[nodiscard, maybe_unused]] bool TryAnalyzeSortedIntDistinct(const BytecodeProgram& program,
                                                             VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.size() < 12U || program.result_columns().size() != 1U || !program.sorters().empty() ||
      !program.top_ns().empty() || !program.aggregates().empty() || !program.coroutines().empty()) {
    return false;
  }
  for (std::size_t i = 0U; i + 10U < insns.size(); ++i) {
    RegisterId val_reg{0};
    const auto* next = InstructionAs<NextInstruction>(&insns[i + 7U]);
    if (next == nullptr || next->next_target.value() != i ||
        !IsBtreeReadCursor(program, next->cursor)) {
      continue;
    }
    const auto src = TryDecodeReadSource(program, next->cursor, insns[i], val_reg);
    if (!src.has_value()) {
      continue;
    }
    const auto* j_first = InstructionAs<JumpIfInstruction>(&insns[i + 1U]);
    const auto* cmp = InstructionAs<CompareRecordsInstruction>(&insns[i + 2U]);
    const auto* j_dup = InstructionAs<JumpIfInstruction>(&insns[i + 3U]);
    const auto* cp = InstructionAs<CopyInstruction>(&insns[i + 4U]);
    const auto* lc = InstructionAs<LoadConstantInstruction>(&insns[i + 5U]);
    const auto* res = InstructionAs<ResultRowInstruction>(&insns[i + 6U]);
    const auto* j_end = InstructionAs<JumpInstruction>(&insns[i + 8U]);
    if (j_first == nullptr || cmp == nullptr || j_dup == nullptr || cp == nullptr ||
        lc == nullptr || res == nullptr || j_end == nullptr) {
      continue;
    }
    if (j_first->condition != JumpCondition::IfFalse || j_first->target.value() != i + 4U ||
        cmp->right_first != val_reg || cmp->left_first != cp->output ||
        j_dup->condition != JumpCondition::IfFalse || j_dup->input != cmp->output ||
        j_dup->target.value() != i + 7U || cp->input != val_reg || lc->output != j_first->input ||
        res->first != val_reg || res->count != 1U) {
      continue;
    }
    const auto& cmp_desc = program.record_comparisons()[cmp->comparison.value()];
    if (cmp_desc.key_columns.size() != 1U || cmp_desc.key_columns[0].field_index != 0U) {
      continue;
    }
    const std::uint32_t close_pc = j_end->target.value();
    if (close_pc + 1U >= insns.size()) {
      continue;
    }
    const auto* cl = InstructionAs<CloseCursorInstruction>(&insns[close_pc]);
    const auto* halt = InstructionAs<HaltInstruction>(&insns[close_pc + 1U]);
    if (cl == nullptr || cl->cursor != next->cursor || halt == nullptr) {
      continue;
    }
    out.kind = FastKernelKind::SortedIntDistinct;
    out.entry_pc = static_cast<std::uint32_t>(i);
    out.distinct = SortedIntDistinctPlan{
        .cursor = next->cursor,
        .loop_pc = static_cast<std::uint32_t>(i),
        .next_pc = static_cast<std::uint32_t>(i + 7U),
        .close_pc = close_pc,
        .value_source = *src,
        .value_reg = val_reg,
        .prev_reg = cp->output,
        .has_prev_reg = j_first->input,
    };
    return true;
  }
  return false;
}

[[nodiscard]] bool TryAnalyzeUnionBranchCoroutine(const BytecodeProgram& program,
                                                  const CoroutineDescriptor& desc,
                                                  UnionBranchScan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (desc.output_count != 1U || desc.entry.value() >= desc.end.value() ||
      desc.end.value() > insns.size()) {
    return false;
  }
  std::size_t pos = desc.entry.value();
  // Branch form 1 (direct cursor): open_read C; rewind C; read_field C -> r; yield; next C; ...
  // Branch form 2 (sorter): open_sorter S; open_read C; rewind C; read_field C -> r;
  //                         [optional load_constant + binary]; [optional copy]; insert_sorter S;
  //                         next C; ... rewind_sorter S; read_sorter_field S, 0 -> out; yield; ...
  bool has_sorter = false;
  SorterId sorter_id{0};
  if (const auto* os = InstructionAs<OpenSorterInstruction>(&insns[pos]); os != nullptr) {
    has_sorter = true;
    sorter_id = os->sorter;
    ++pos;
  }
  if (pos + 3U >= desc.end.value()) {
    return false;
  }
  const auto* oc = InstructionAs<OpenReadCursorInstruction>(&insns[pos]);
  const auto* rw = InstructionAs<RewindInstruction>(&insns[pos + 1U]);
  if (oc == nullptr || rw == nullptr || rw->cursor != oc->cursor ||
      !IsBtreeReadCursor(program, oc->cursor)) {
    return false;
  }
  const std::size_t loop_pc = pos + 2U;
  RegisterId val_reg{0};
  const auto src = TryDecodeReadSource(program, oc->cursor, insns[loop_pc], val_reg);
  if (!src.has_value()) {
    return false;
  }
  out = UnionBranchScan{.cursor = oc->cursor, .source = *src};
  std::size_t p = loop_pc + 1U;
  if (p + 1U < desc.end.value()) {
    if (const auto* lc = InstructionAs<LoadConstantInstruction>(&insns[p]); lc != nullptr) {
      const auto* bin = InstructionAs<BinaryInstruction>(&insns[p + 1U]);
      const auto cst = program.constant(lc->constant).integer_value();
      if (bin == nullptr || !cst.has_value() || bin->left != val_reg || bin->right != lc->output ||
          !IsSupportedIntBinaryOp(bin->operation)) {
        return false;
      }
      out.has_binary = true;
      out.binary_op = bin->operation;
      out.binary_const = *cst;
      val_reg = bin->output;
      p += 2U;
    }
  }
  if (p < desc.end.value()) {
    if (const auto* cp = InstructionAs<CopyInstruction>(&insns[p]); cp != nullptr) {
      if (cp->input != val_reg) {
        return false;
      }
      val_reg = cp->output;
      ++p;
    }
  }
  if (!has_sorter) {
    if (p + 1U >= desc.end.value()) {
      return false;
    }
    const auto* yld = InstructionAs<YieldCoroutineInstruction>(&insns[p]);
    const auto* nx = InstructionAs<NextInstruction>(&insns[p + 1U]);
    if (yld == nullptr || nx == nullptr || val_reg != desc.first_output ||
        nx->cursor != oc->cursor || nx->next_target.value() != loop_pc) {
      return false;
    }
    return true;
  }
  if (p + 1U >= desc.end.value()) {
    return false;
  }
  const auto* is = InstructionAs<InsertSorterInstruction>(&insns[p]);
  const auto* nx = InstructionAs<NextInstruction>(&insns[p + 1U]);
  if (is == nullptr || nx == nullptr || is->sorter != sorter_id || is->first_value != val_reg ||
      is->value_count != 1U || nx->cursor != oc->cursor || nx->next_target.value() != loop_pc) {
    return false;
  }
  return true;
}

[[nodiscard, maybe_unused]] bool TryAnalyzeIntUnion(const BytecodeProgram& program,
                                                    VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (program.result_columns().size() != 1U || program.coroutines().size() != 2U ||
      !program.aggregates().empty() || !program.top_ns().empty() || !program.relations().empty() ||
      program.record_comparisons().size() != 2U || insns.size() < 55U) {
    return false;
  }
  // Verify both record comparisons are 1-column BINARY ascending (or matching direction).
  const auto& cmp0 = program.record_comparisons()[0];
  const auto& cmp1 = program.record_comparisons()[1];
  if (cmp0.key_columns.size() != 1U || cmp1.key_columns.size() != 1U ||
      cmp0.key_columns[0].field_index != 0U || cmp1.key_columns[0].field_index != 0U ||
      program.symbol(cmp0.key_columns[0].ordering.collation) != BinaryCollation().name() ||
      program.symbol(cmp1.key_columns[0].ordering.collation) != BinaryCollation().name()) {
    return false;
  }

  // Verify the main merge loop matches the canonical 2-coroutine deduplicating UNION:
  //   0..3: load_constant (zero, one, prev, has_prev)
  //   4: init_coroutine 0; 5: resume_coroutine 0 -> dstA
  //   6: init_coroutine 1; 7: resume_coroutine 1 -> dstB
  //   8: compare_records id=0 l=dstA r=dstB
  //   ... no limit/offset: every ResultRowInstruction in [0..54] is 1-col directly followed by
  //       Jump or ResumeCoroutine!
  const auto* init0 = InstructionAs<InitCoroutineInstruction>(&insns[4]);
  const auto* res0 = InstructionAs<ResumeCoroutineInstruction>(&insns[5]);
  const auto* init1 = InstructionAs<InitCoroutineInstruction>(&insns[6]);
  const auto* res1 = InstructionAs<ResumeCoroutineInstruction>(&insns[7]);
  const auto* merge_cmp = InstructionAs<CompareRecordsInstruction>(&insns[8]);
  const auto* j_eq = InstructionAs<JumpIfInstruction>(&insns[9]);
  if (init0 == nullptr || res0 == nullptr || init1 == nullptr || res1 == nullptr ||
      merge_cmp == nullptr || j_eq == nullptr || init0->coroutine.value() != 0U ||
      res0->coroutine.value() != 0U || !res0->first_destination.has_value() ||
      init1->coroutine.value() != 1U || res1->coroutine.value() != 1U ||
      !res1->first_destination.has_value() || merge_cmp->comparison.value() != 0U ||
      merge_cmp->left_first != *res0->first_destination ||
      merge_cmp->right_first != *res1->first_destination ||
      j_eq->condition != JumpCondition::IfFalse || j_eq->input != merge_cmp->output) {
    return false;
  }
  // Ensure the main block [0 .. coroutines[0].entry) has ONLY the standard UNION instructions
  // (no LIMIT/OFFSET countdown, no extra filters, and finishes with Halt).
  const std::uint32_t main_end = program.coroutine(CoroutineId{0}).entry.value();
  if (main_end < 50U || main_end > insns.size()) {
    return false;
  }
  std::uint32_t result_rows = 0U;
  for (std::size_t i = 0U; i < main_end; ++i) {
    if (IsInstruction<BinaryInstruction>(insns[i]) ||
        IsInstruction<MustBeIntegerInstruction>(insns[i]) ||
        IsInstruction<OpenTopNInstruction>(insns[i]) ||
        IsInstruction<OpenSorterInstruction>(insns[i])) {
      return false;
    }
    if (const auto* rr = InstructionAs<ResultRowInstruction>(&insns[i]); rr != nullptr) {
      if (rr->count != 1U) {
        return false;
      }
      ++result_rows;
    }
  }
  // Standard UNION emits 4 ResultRow sites (left merge, right merge, drain left, drain right).
  // INTERSECT/EXCEPT have fewer ResultRow sites!
  if (result_rows != 4U || !IsInstruction<HaltInstruction>(insns[main_end - 1U])) {
    return false;
  }

  UnionBranchScan left_branch{};
  UnionBranchScan right_branch{};
  if (!TryAnalyzeUnionBranchCoroutine(program, program.coroutine(CoroutineId{0}), left_branch) ||
      !TryAnalyzeUnionBranchCoroutine(program, program.coroutine(CoroutineId{1}), right_branch)) {
    return false;
  }

  out.kind = FastKernelKind::IntUnion;
  out.entry_pc = 0U;
  out.int_union = IntUnionPlan{
      .entry_pc = 0U,
      .halt_pc = main_end - 1U,
      .result_reg = *res0->first_destination,
      .descending = cmp0.key_columns[0].ordering.order == BytecodeSortOrder::Descending,
      .left = left_branch,
      .right = right_branch,
  };
  return true;
}

void RadixSortInt64(std::vector<std::int64_t>& data, std::vector<std::int64_t>& scratch,
                    bool descending) {
  const std::size_t n = data.size();
  if (n < 64U) {
    if (descending) {
      std::ranges::sort(data, std::greater<>{});
    } else {
      std::ranges::sort(data);
    }
    return;
  }
  constexpr std::uint64_t kSignBit = std::uint64_t{1} << 63U;
  std::uint64_t or_all = 0U;
  std::uint64_t and_all = ~std::uint64_t{0};
  for (const std::int64_t v : data) {
    const std::uint64_t u = std::bit_cast<std::uint64_t>(v) ^ kSignBit;
    or_all |= u;
    and_all &= u;
  }
  const std::uint64_t diff = or_all ^ and_all;
  if (diff == 0U) {
    return;
  }
  scratch.resize(n);
  std::int64_t* src = data.data();
  std::int64_t* dst = scratch.data();
  bool swapped = false;
  for (unsigned shift = 0U; shift < 64U; shift += 8U) {
    if (((diff >> shift) & 0xffU) == 0U) {
      continue;
    }
    std::array<std::size_t, 256> counts{};
    for (std::size_t i = 0U; i < n; ++i) {
      const std::uint64_t u = std::bit_cast<std::uint64_t>(src[i]) ^ kSignBit;
      ++counts[static_cast<std::size_t>((u >> shift) & 0xffU)];
    }
    std::size_t sum = 0U;
    for (std::size_t b = 0U; b < 256U; ++b) {
      const std::size_t c = counts[b];
      counts[b] = sum;
      sum += c;
    }
    for (std::size_t i = 0U; i < n; ++i) {
      const std::uint64_t u = std::bit_cast<std::uint64_t>(src[i]) ^ kSignBit;
      const auto b = static_cast<std::size_t>((u >> shift) & 0xffU);
      dst[counts[b]++] = src[i];
    }
    std::swap(src, dst);
    swapped = !swapped;
  }
  if (swapped) {
    data.swap(scratch);
  }
  if (descending) {
    std::ranges::reverse(data);
  }
}

template <typename CursorT>
[[nodiscard]] Result<bool> ScanBranchInts(CursorT& cursor, const UnionBranchScan& branch,
                                          bool allow_format4,
                                          const std::atomic<bool>* interrupt_flag,
                                          std::vector<std::int64_t>& out, bool& fallback) {
  auto first = cursor.First();
  if (!first.has_value()) {
    return std::unexpected(std::move(first.error()));
  }
  if (!*first) {
    return true;
  }
  constexpr bool kIsTable = std::is_same_v<CursorT, TableBtreeCursor>;
  const bool need_rowid = kIsTable && branch.source.kind == FastReadSourceKind::RowId;
  while (true) {
    if (interrupt_flag != nullptr && interrupt_flag->load(std::memory_order_relaxed)) {
      return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
    }
    BtreeLeafBatch batch{};
    if (!cursor.TryBorrowLeafBatch(batch)) {
      if constexpr (!kIsTable) {
        ByteView interior_payload{};
        if (cursor.TryBorrowLocalPayload(interior_payload)) {
          if (out.size() + 1U > kMaxFastUnionInts) {
            fallback = true;
            return false;
          }
          const FastRecordScalar col =
              ReadFastColumn(interior_payload, 0, false, branch.source, allow_format4);
          if (col.kind != FastRecordScalarKind::Integer) {
            fallback = true;
            return false;
          }
          std::int64_t val = col.integer_value;
          if (branch.has_binary &&
              !ApplyFastIntBinaryOp(branch.binary_op, val, branch.binary_const, val)) {
            fallback = true;
            return false;
          }
          out.push_back(val);
          auto next = cursor.Next();
          if (!next.has_value()) {
            return std::unexpected(std::move(next.error()));
          }
          if (!*next) {
            return true;
          }
          continue;
        }
      }
      fallback = true;
      return false;
    }
    if (out.size() + (batch.cell_count - batch.current_index) > kMaxFastUnionInts) {
      fallback = true;
      return false;
    }
    for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
      ByteView payload{};
      std::int64_t rid = 0;
      if (!batch.page->TryDecodeLeafLocalCell(idx, payload, need_rowid ? &rid : nullptr)) {
        fallback = true;
        return false;
      }
      const FastRecordScalar col =
          ReadFastColumn(payload, rid, kIsTable, branch.source, allow_format4);
      if (col.kind != FastRecordScalarKind::Integer) {
        fallback = true;
        return false;
      }
      std::int64_t val = col.integer_value;
      if (branch.has_binary &&
          !ApplyFastIntBinaryOp(branch.binary_op, val, branch.binary_const, val)) {
        fallback = true;
        return false;
      }
      out.push_back(val);
    }
    cursor.CommitLeafIndex(batch.cell_count - 1U);
    auto next = cursor.Next();
    if (!next.has_value()) {
      return std::unexpected(std::move(next.error()));
    }
    if (!*next) {
      return true;
    }
  }
}

}  // namespace

void Vm::Impl::AnalyzeFastKernels() noexcept {
  fast_kernels_ = {};
  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) {
    if (program_->uses_extra_databases()) {
      return;
    }
    if ((!program_->write_cursors().empty() ||
         program_->statement_kind() == ProgramStatementKind::Delete) &&
        TryAnalyzeWriteKernels()) {
      return;
    }
    if (!program_->cursors().empty() && TryAnalyzePointAndJoinKernels()) {
      return;
    }
    if (program_->coroutines().size() == 2U && TryAnalyzeIntUnion(*program_, fast_kernels_)) {
      return;
    }
    if (!program_->cursors().empty() && program_->result_columns().size() == 1U &&
        program_->aggregates().empty() && program_->sorters().empty() &&
        program_->top_ns().empty() && program_->coroutines().empty() &&
        TryAnalyzeSortedIntDistinct(*program_, fast_kernels_)) {
      return;
    }
    if (!program_->top_ns().empty() && TryAnalyzeScanTopNReject(*program_, fast_kernels_)) {
      return;
    }
    if (!program_->aggregates().empty() &&
        TryAnalyzeGlobalScanAggregate(*program_, aggregates_, fast_kernels_)) {
      return;
    }
    if (!program_->windows().empty() || !program_->aggregates().empty()) {
      (void)TryAnalyzeJoinFilterWindowKernels();
    }
  }
}

Result<std::optional<VmStep>> Vm::Impl::TryStepFastStream() {
  switch (fast_stream_.kind) {
    case FastStreamKind::None:
    case FastStreamKind::SingleRowDone:
      return std::optional<VmStep>{};
    case FastStreamKind::IntVector: {
      if (fast_stream_.index >= fast_stream_.int_rows.size()) {
        fast_stream_.Reset();
        ClearExecution();
        state_ = VmState::Done;
        return std::optional<VmStep>{VmStep::Done};
      }
      const std::uint32_t out_reg = fast_kernels_.int_union.result_reg.value();
      SqlValueAccess::SetInteger(registers_[out_reg], fast_stream_.int_rows[fast_stream_.index++]);
      row_first_ = out_reg;
      row_count_ = 1U;
      state_ = VmState::Row;
      return std::optional<VmStep>{VmStep::Row};
    }
    case FastStreamKind::GroupRows: {
      if (fast_stream_.index >= fast_stream_.group_rows.size()) {
        fast_stream_.Reset();
        ClearExecution();
        state_ = VmState::Done;
        return std::optional<VmStep>{VmStep::Done};
      }
      const FastGroupRow& row = fast_stream_.group_rows[fast_stream_.index++];
      const std::uint32_t first = fast_stream_.group_result_first;
      const std::uint8_t out_cnt = fast_stream_.group_output_count;
      for (std::uint8_t i = 0U; i < out_cnt; ++i) {
        const FastGroupValue& v = row.values[i];
        if (v.kind == FastGroupValue::Kind::Integer) {
          SqlValueAccess::SetInteger(registers_[first + i], v.integer);
        } else if (v.kind == FastGroupValue::Kind::Real) {
          SqlValueAccess::SetReal(registers_[first + i], v.real);
        } else if (v.kind == FastGroupValue::Kind::TextSlice) {
          const std::string_view sv{fast_stream_.group_text_arena.data() + v.text_off, v.text_len};
          if (auto copied = SqlValueAccess::CopyText(registers_[first + i], Utf8View{sv});
              !copied.has_value()) {
            fast_stream_.Reset();
            return std::unexpected(std::move(copied.error()));
          }
        } else {
          SqlValueAccess::SetNull(registers_[first + i]);
        }
      }
      row_first_ = first;
      row_count_ = out_cnt;
      state_ = VmState::Row;
      return std::optional<VmStep>{VmStep::Row};
    }
    case FastStreamKind::SortedIntDistinct: {
      const SortedIntDistinctPlan& plan = fast_kernels_.distinct;
      RuntimeCursor& rt = cursors_[plan.cursor.value()];
      const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::Four;

      const auto step_cursor =
          [&]<typename CursorT>(CursorT& cursor) -> Result<std::optional<VmStep>> {
        constexpr bool kIsTable = std::is_same_v<CursorT, TableBtreeCursor>;
        const bool need_rowid = kIsTable && plan.value_source.kind == FastReadSourceKind::RowId;
        bool check_current = false;
        while (true) {
          if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
            fast_stream_.Reset();
            return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
          }
          BtreeLeafBatch batch{};
          if (!cursor.TryBorrowLeafBatch(batch)) {
            if constexpr (!kIsTable) {
              if (!check_current) {
                auto advanced = cursor.Next();
                if (!advanced.has_value()) {
                  fast_stream_.Reset();
                  return std::unexpected(std::move(advanced.error()));
                }
                if (!*advanced) {
                  fast_stream_.Reset();
                  ClearExecution();
                  state_ = VmState::Done;
                  return std::optional<VmStep>{VmStep::Done};
                }
                check_current = true;
                continue;
              }
              ByteView interior_payload{};
              if (cursor.TryBorrowLocalPayload(interior_payload)) {
                const FastRecordScalar col =
                    ReadFastColumn(interior_payload, 0, false, plan.value_source, allow_format4);
                if (col.kind == FastRecordScalarKind::Integer) {
                  if (col.integer_value != fast_stream_.last_distinct_val) {
                    fast_stream_.last_distinct_val = col.integer_value;
                    SqlValueAccess::SetInteger(registers_[plan.value_reg.value()],
                                               col.integer_value);
                    row_first_ = plan.value_reg.value();
                    row_count_ = 1U;
                    state_ = VmState::Row;
                    return std::optional<VmStep>{VmStep::Row};
                  }
                  check_current = false;
                  continue;
                }
              }
            }
            rt.ClearRecordCache();
            SqlValueAccess::SetInteger(registers_[plan.prev_reg.value()],
                                       fast_stream_.last_distinct_val);
            SqlValueAccess::SetInteger(registers_[plan.has_prev_reg.value()], 1);
            fast_stream_.Reset();
            program_counter_ = check_current ? plan.loop_pc : plan.next_pc;
            return std::optional<VmStep>{};
          }
          std::size_t idx = check_current ? batch.current_index : (batch.current_index + 1U);
          for (; idx < batch.cell_count; ++idx) {
            ByteView payload{};
            std::int64_t rid = 0;
            if (!batch.page->TryDecodeLeafLocalCell(idx, payload, need_rowid ? &rid : nullptr)) {
              cursor.CommitLeafIndex(idx);
              rt.ClearRecordCache();
              SqlValueAccess::SetInteger(registers_[plan.prev_reg.value()],
                                         fast_stream_.last_distinct_val);
              SqlValueAccess::SetInteger(registers_[plan.has_prev_reg.value()], 1);
              fast_stream_.Reset();
              program_counter_ = plan.loop_pc;
              return std::optional<VmStep>{};
            }
            const FastRecordScalar col =
                ReadFastColumn(payload, rid, kIsTable, plan.value_source, allow_format4);
            if (col.kind != FastRecordScalarKind::Integer) {
              cursor.CommitLeafIndex(idx);
              rt.ClearRecordCache();
              SqlValueAccess::SetInteger(registers_[plan.prev_reg.value()],
                                         fast_stream_.last_distinct_val);
              SqlValueAccess::SetInteger(registers_[plan.has_prev_reg.value()], 1);
              fast_stream_.Reset();
              program_counter_ = plan.loop_pc;
              return std::optional<VmStep>{};
            }
            if (col.integer_value != fast_stream_.last_distinct_val) {
              cursor.CommitLeafIndex(idx);
              fast_stream_.last_distinct_val = col.integer_value;
              SqlValueAccess::SetInteger(registers_[plan.value_reg.value()], col.integer_value);
              row_first_ = plan.value_reg.value();
              row_count_ = 1U;
              state_ = VmState::Row;
              return std::optional<VmStep>{VmStep::Row};
            }
          }
          cursor.CommitLeafIndex(batch.cell_count - 1U);
          auto advanced = cursor.Next();
          if (!advanced.has_value()) {
            fast_stream_.Reset();
            return std::unexpected(std::move(advanced.error()));
          }
          if (!*advanced) {
            fast_stream_.Reset();
            ClearExecution();
            state_ = VmState::Done;
            return std::optional<VmStep>{VmStep::Done};
          }
          check_current = true;
        }
      };

      if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
        return step_cursor(*idx);
      }
      if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
        return step_cursor(*tbl);
      }
      fast_stream_.Reset();
      return std::optional<VmStep>{};
    }
  }
  return std::optional<VmStep>{};
}

Result<Vm::Impl::FastKernelOutcome> Vm::Impl::TryRunFastKernel(
    std::uint64_t& step_instruction_count) {
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::Four;

  switch (fast_kernels_.kind) {
    case FastKernelKind::None:
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};

    case FastKernelKind::GlobalScanAggregate: {
      const GlobalScanAggregatePlan& plan = fast_kernels_.global_agg;
      RuntimeCursor& rt = cursors_[plan.cursor.value()];
      if (rt.row_state != RuntimeCursor::RowState::Ordinary) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }
      std::int64_t range_bound = 0;
      if (plan.has_range_check) {
        const SqlValue& kv = registers_[plan.range_key_reg.value()];
        if (kv.type() != SqlValueType::Integer) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
        }
        range_bound = SqlValueAccess::Integer(kv);
      }

      std::array<std::int64_t, kMaxFastAggregates> counts{};
      std::array<std::int64_t, kMaxFastAggregates> vals{};
      std::array<bool, kMaxFastAggregates> has_val{};
      std::array<bool, kMaxFastAggregates> active{};
      for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
        const auto& op = plan.aggs[a];
        RuntimeAggregate& agg_rt = aggregates_[op.aggregate_index];
        FastAggregateAccum cur{};
        if (!agg_rt.state.has_value() || !agg_rt.function->TryReadFastAccum(*agg_rt.state, cur)) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
        }
        counts[a] = cur.count;
        vals[a] = cur.value;
        has_val[a] = cur.has_value;
        active[a] = cur.active;
      }

      const auto commit_aggs = [&]() noexcept {
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          const auto& op = plan.aggs[a];
          RuntimeAggregate& agg_rt = aggregates_[op.aggregate_index];
          (void)agg_rt.function->TryCommitFastAccum(*agg_rt.state, FastAggregateAccum{
                                                                       .count = counts[a],
                                                                       .value = vals[a],
                                                                       .has_value = has_val[a],
                                                                       .active = active[a],
                                                                   });
        }
      };

      const auto run_cursor = [&]<typename CursorT>(CursorT& cursor) -> Result<FastKernelOutcome> {
        constexpr bool kIsTable = std::is_same_v<CursorT, TableBtreeCursor>;
        bool need_rowid = false;
        for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
          if (kIsTable && plan.read_cols[c].kind == FastReadSourceKind::RowId) {
            need_rowid = true;
          }
        }
        const std::uint64_t insns_per_row = static_cast<std::uint64_t>(plan.next_pc) -
                                            static_cast<std::uint64_t>(plan.loop_pc) + 1U;
        std::array<FastRecordScalar, kMaxFastReadCols> decoded{};

        while (true) {
          if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
            commit_aggs();
            return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
          }
          BtreeLeafBatch batch{};
          if (!cursor.TryBorrowLeafBatch(batch)) {
            if constexpr (!kIsTable) {
              ByteView interior_payload{};
              if (cursor.TryBorrowLocalPayload(interior_payload)) {
                if (plan.has_range_check) {
                  const FastRecordScalar key0 =
                      TryReadInlineRecordField(interior_payload, 0U, allow_format4);
                  if (key0.kind != FastRecordScalarKind::Integer) {
                    rt.ClearRecordCache();
                    commit_aggs();
                    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
                  }
                  if (CheckInt64RangeEnded(key0.integer_value, range_bound, plan.range_descending,
                                           plan.range_mode)) {
                    rt.ClearRecordCache();
                    commit_aggs();
                    return FastKernelOutcome{
                        .kind = FastKernelOutcome::Kind::JumpToPc,
                        .next_pc = plan.range_exit_pc,
                    };
                  }
                }
                bool row_ok = true;
                for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
                  decoded[c] =
                      ReadFastColumn(interior_payload, 0, false, plan.read_cols[c], allow_format4);
                  if (decoded[c].kind != FastRecordScalarKind::Integer &&
                      decoded[c].kind != FastRecordScalarKind::Null) {
                    row_ok = false;
                    break;
                  }
                }
                if (row_ok) {
                  for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
                    const auto& op = plan.aggs[a];
                    if (op.kind == BuiltinAggregateKind::Count) {
                      if ((!op.has_argument ||
                           decoded[op.read_col_slot].kind != FastRecordScalarKind::Null) &&
                          counts[a] == std::numeric_limits<std::int64_t>::max()) {
                        row_ok = false;
                        break;
                      }
                    } else if (op.kind == BuiltinAggregateKind::Sum ||
                               op.kind == BuiltinAggregateKind::Total ||
                               op.kind == BuiltinAggregateKind::Average) {
                      const FastRecordScalar& d = decoded[op.read_col_slot];
                      if (d.kind == FastRecordScalarKind::Integer &&
                          (counts[a] == std::numeric_limits<std::int64_t>::max() ||
                           !CheckedAdd(vals[a], d.integer_value).has_value())) {
                        row_ok = false;
                        break;
                      }
                    }
                  }
                }
                if (row_ok) {
                  for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
                    const auto& op = plan.aggs[a];
                    active[a] = true;
                    switch (op.kind) {
                      case BuiltinAggregateKind::Count:
                        if (!op.has_argument ||
                            decoded[op.read_col_slot].kind != FastRecordScalarKind::Null) {
                          ++counts[a];
                        }
                        break;
                      case BuiltinAggregateKind::Sum:
                      case BuiltinAggregateKind::Total:
                      case BuiltinAggregateKind::Average: {
                        const FastRecordScalar& d = decoded[op.read_col_slot];
                        if (d.kind == FastRecordScalarKind::Integer) {
                          ++counts[a];
                          vals[a] += d.integer_value;
                        }
                        break;
                      }
                      case BuiltinAggregateKind::Minimum: {
                        const FastRecordScalar& d = decoded[op.read_col_slot];
                        if (d.kind == FastRecordScalarKind::Integer &&
                            (!has_val[a] || d.integer_value < vals[a])) {
                          vals[a] = d.integer_value;
                          has_val[a] = true;
                        }
                        break;
                      }
                      case BuiltinAggregateKind::Maximum: {
                        const FastRecordScalar& d = decoded[op.read_col_slot];
                        if (d.kind == FastRecordScalarKind::Integer &&
                            (!has_val[a] || d.integer_value > vals[a])) {
                          vals[a] = d.integer_value;
                          has_val[a] = true;
                        }
                        break;
                      }
                      default:
                        break;
                    }
                  }
                  step_instruction_count += insns_per_row;
                  auto next = cursor.Next();
                  if (!next.has_value()) {
                    commit_aggs();
                    return std::unexpected(std::move(next.error()));
                  }
                  if (!*next) {
                    rt.ClearRecordCache();
                    commit_aggs();
                    return FastKernelOutcome{
                        .kind = FastKernelOutcome::Kind::JumpToPc,
                        .next_pc = plan.next_pc + 1U,
                    };
                  }
                  continue;
                }
              }
            }
            commit_aggs();
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
          }
          if constexpr (!kIsTable) {
            if (!plan.has_range_check && plan.agg_count == 1U && plan.read_col_count == 1U &&
                plan.read_cols[0].kind == FastReadSourceKind::RecordField &&
                plan.read_cols[0].record_field == 0U &&
                (plan.aggs[0].kind == BuiltinAggregateKind::Sum ||
                 plan.aggs[0].kind == BuiltinAggregateKind::Total)) {
              std::int64_t sum_acc = vals[0];
              std::int64_t cnt_acc = counts[0];
              bool fast_batch_ok = true;
              std::size_t fail_idx = batch.current_index;
              for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
                ByteView payload{};
                if (!batch.page->TryDecodeLeafLocalCell(idx, payload)) {
                  fast_batch_ok = false;
                  fail_idx = idx;
                  break;
                }
                const FastRecordScalar d = TryReadInlineRecordField(payload, 0U, allow_format4);
                if (d.kind == FastRecordScalarKind::Integer) [[likely]] {
                  const auto next_sum = CheckedAdd(sum_acc, d.integer_value);
                  if (!next_sum.has_value() || cnt_acc == std::numeric_limits<std::int64_t>::max())
                      [[unlikely]] {
                    fast_batch_ok = false;
                    fail_idx = idx;
                    break;
                  }
                  sum_acc = *next_sum;
                  ++cnt_acc;
                } else if (d.kind != FastRecordScalarKind::Null) [[unlikely]] {
                  fast_batch_ok = false;
                  fail_idx = idx;
                  break;
                }
              }
              vals[0] = sum_acc;
              counts[0] = cnt_acc;
              active[0] = true;
              if (!fast_batch_ok) {
                cursor.CommitLeafIndex(fail_idx);
                rt.ClearRecordCache();
                commit_aggs();
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
              }
              step_instruction_count +=
                  static_cast<std::uint64_t>(batch.cell_count - batch.current_index) *
                  insns_per_row;
              cursor.CommitLeafIndex(batch.cell_count - 1U);
              auto next = cursor.Next();
              if (!next.has_value()) {
                commit_aggs();
                return std::unexpected(std::move(next.error()));
              }
              if (!*next) {
                rt.ClearRecordCache();
                commit_aggs();
                return FastKernelOutcome{
                    .kind = FastKernelOutcome::Kind::JumpToPc,
                    .next_pc = plan.next_pc + 1U,
                };
              }
              continue;
            }
          }
          for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
            ByteView payload{};
            std::int64_t rid = 0;
            if (!batch.page->TryDecodeLeafLocalCell(idx, payload, need_rowid ? &rid : nullptr)) {
              cursor.CommitLeafIndex(idx);
              rt.ClearRecordCache();
              commit_aggs();
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
            }
            if (plan.has_range_check) {
              const FastRecordScalar key0 = TryReadInlineRecordField(payload, 0U, allow_format4);
              if (key0.kind != FastRecordScalarKind::Integer) {
                cursor.CommitLeafIndex(idx);
                rt.ClearRecordCache();
                commit_aggs();
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
              }
              if (CheckInt64RangeEnded(key0.integer_value, range_bound, plan.range_descending,
                                       plan.range_mode)) {
                cursor.CommitLeafIndex(idx);
                rt.ClearRecordCache();
                commit_aggs();
                return FastKernelOutcome{
                    .kind = FastKernelOutcome::Kind::JumpToPc,
                    .next_pc = plan.range_exit_pc,
                };
              }
            }
            bool row_ok = true;
            for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
              decoded[c] = ReadFastColumn(payload, rid, kIsTable, plan.read_cols[c], allow_format4);
              if (decoded[c].kind != FastRecordScalarKind::Integer &&
                  decoded[c].kind != FastRecordScalarKind::Null) {
                row_ok = false;
                break;
              }
            }
            if (!row_ok) {
              cursor.CommitLeafIndex(idx);
              rt.ClearRecordCache();
              commit_aggs();
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
            }
            // Check potential int64 overflow BEFORE mutating accumulators for this row.
            for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
              const auto& op = plan.aggs[a];
              if (op.kind == BuiltinAggregateKind::Count) {
                if ((!op.has_argument ||
                     decoded[op.read_col_slot].kind != FastRecordScalarKind::Null) &&
                    counts[a] == std::numeric_limits<std::int64_t>::max()) {
                  row_ok = false;
                  break;
                }
              } else if (op.kind == BuiltinAggregateKind::Sum ||
                         op.kind == BuiltinAggregateKind::Total ||
                         op.kind == BuiltinAggregateKind::Average) {
                const FastRecordScalar& d = decoded[op.read_col_slot];
                if (d.kind == FastRecordScalarKind::Integer) {
                  if (counts[a] == std::numeric_limits<std::int64_t>::max() ||
                      !CheckedAdd(vals[a], d.integer_value).has_value()) {
                    row_ok = false;
                    break;
                  }
                }
              }
            }
            if (!row_ok) {
              cursor.CommitLeafIndex(idx);
              rt.ClearRecordCache();
              commit_aggs();
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
            }
            for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
              const auto& op = plan.aggs[a];
              active[a] = true;
              switch (op.kind) {
                case BuiltinAggregateKind::Count:
                  if (!op.has_argument ||
                      decoded[op.read_col_slot].kind != FastRecordScalarKind::Null) {
                    ++counts[a];
                  }
                  break;
                case BuiltinAggregateKind::Sum:
                case BuiltinAggregateKind::Total:
                case BuiltinAggregateKind::Average: {
                  const FastRecordScalar& d = decoded[op.read_col_slot];
                  if (d.kind == FastRecordScalarKind::Integer) {
                    ++counts[a];
                    vals[a] += d.integer_value;
                  }
                  break;
                }
                case BuiltinAggregateKind::Minimum: {
                  const FastRecordScalar& d = decoded[op.read_col_slot];
                  if (d.kind == FastRecordScalarKind::Integer) {
                    if (!has_val[a] || d.integer_value < vals[a]) {
                      vals[a] = d.integer_value;
                      has_val[a] = true;
                    }
                  }
                  break;
                }
                case BuiltinAggregateKind::Maximum: {
                  const FastRecordScalar& d = decoded[op.read_col_slot];
                  if (d.kind == FastRecordScalarKind::Integer) {
                    if (!has_val[a] || d.integer_value > vals[a]) {
                      vals[a] = d.integer_value;
                      has_val[a] = true;
                    }
                  }
                  break;
                }
                default:
                  break;
              }
            }
            step_instruction_count += insns_per_row;
          }
          cursor.CommitLeafIndex(batch.cell_count - 1U);
          auto next = cursor.Next();
          if (!next.has_value()) {
            commit_aggs();
            return std::unexpected(std::move(next.error()));
          }
          if (!*next) {
            rt.ClearRecordCache();
            commit_aggs();
            return FastKernelOutcome{
                .kind = FastKernelOutcome::Kind::JumpToPc,
                .next_pc = plan.next_pc + 1U,
            };
          }
        }
      };

      if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
        return run_cursor(*tbl);
      }
      if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
        return run_cursor(*idx);
      }
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
    }

    case FastKernelKind::ScanTopNReject: {
      const ScanTopNRejectPlan& plan = fast_kernels_.top_n;
      RuntimeCursor& rt = cursors_[plan.cursor.value()];
      const auto& top_n_opt = top_ns_[plan.top_n.value()];
      if (rt.row_state != RuntimeCursor::RowState::Ordinary || !top_n_opt.has_value()) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }
      const auto int_threshold = top_n_opt->TryGetInt64RejectThreshold();
      const auto real_threshold =
          int_threshold.has_value() ? std::nullopt : top_n_opt->TryGetRealRejectThreshold();
      if (!int_threshold.has_value() && !real_threshold.has_value()) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
      }
      const bool use_real = real_threshold.has_value();
      const bool is_desc = use_real ? real_threshold->descending : int_threshold->descending;
      const bool multi_key = use_real ? real_threshold->multi_key : int_threshold->multi_key;
      const std::int64_t worst_int = int_threshold.has_value() ? int_threshold->worst_key : 0;
      const double worst_real = real_threshold.has_value() ? real_threshold->worst_key : 0.0;

      const auto run_cursor = [&]<typename CursorT>(CursorT& cursor) -> Result<FastKernelOutcome> {
        constexpr bool kIsTable = std::is_same_v<CursorT, TableBtreeCursor>;
        const bool need_rowid = kIsTable && plan.key_source.kind == FastReadSourceKind::RowId;
        const std::uint64_t insns_per_reject = plan.reject_insns;
        std::size_t rejected_this_entry = 0U;
        while (true) {
          if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
            return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
          }
          BtreeLeafBatch batch{};
          if (!cursor.TryBorrowLeafBatch(batch)) {
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
          }
          for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
            ByteView payload{};
            std::int64_t rid = 0;
            if (!batch.page->TryDecodeLeafLocalCell(idx, payload, need_rowid ? &rid : nullptr)) {
              cursor.CommitLeafIndex(idx);
              rt.ClearRecordCache();
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
            }
            const FastRecordScalar col =
                ReadFastColumn(payload, rid, kIsTable, plan.key_source, allow_format4);
            bool admit = false;
            if (!use_real) {
              if (col.kind != FastRecordScalarKind::Integer || plan.has_real_affinity) {
                cursor.CommitLeafIndex(idx);
                rt.ClearRecordCache();
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
              }
              if (multi_key) {
                admit =
                    is_desc ? (col.integer_value >= worst_int) : (col.integer_value <= worst_int);
              } else {
                admit = is_desc ? (col.integer_value > worst_int) : (col.integer_value < worst_int);
              }
            } else {
              double rv = 0.0;
              constexpr auto kMaxExactDoubleInt =
                  static_cast<std::int64_t>(std::uint64_t{1} << 53U);
              if (col.kind == FastRecordScalarKind::Real && col.real_value == col.real_value) {
                rv = col.real_value;
              } else if (col.kind == FastRecordScalarKind::Integer &&
                         (plan.has_real_affinity || (col.integer_value >= -kMaxExactDoubleInt &&
                                                     col.integer_value <= kMaxExactDoubleInt))) {
                rv = static_cast<double>(col.integer_value);
              } else {
                cursor.CommitLeafIndex(idx);
                rt.ClearRecordCache();
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
              }
              if (multi_key) {
                admit = is_desc ? (rv >= worst_real) : (rv <= worst_real);
              } else {
                admit = is_desc ? (rv > worst_real) : (rv < worst_real);
              }
            }
            if (!admit) {
              step_instruction_count += insns_per_reject;
              ++rejected_this_entry;
              continue;
            }
            // Winner (or tie in multi-key)! Position cursor at this cell for standard VM check.
            cursor.CommitLeafIndex(idx);
            rt.ClearRecordCache();
            rt.row_bytes = payload;
            rt.fast_rowid = rid;
            rt.fast_row_counter = fast_row_epoch_;
            rt.has_fast_local_row = true;
            rt.has_fast_rowid = kIsTable && need_rowid;
            rt.fast_columns_ready = false;
            if (rejected_this_entry == 0U) {
              if (++fast_stream_.topn_zero_reject_streak >= 16U) {
                return FastKernelOutcome{
                    .kind = FastKernelOutcome::Kind::Fallback,
                    .disable_fast_entry = true,
                };
              }
            } else {
              fast_stream_.topn_zero_reject_streak = 0U;
            }
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
          }
          cursor.CommitLeafIndex(batch.cell_count - 1U);
          auto next = cursor.Next();
          if (!next.has_value()) {
            return std::unexpected(std::move(next.error()));
          }
          if (!*next) {
            rt.ClearRecordCache();
            return FastKernelOutcome{
                .kind = FastKernelOutcome::Kind::JumpToPc,
                .next_pc = plan.next_pc + 1U,
            };
          }
        }
      };

      if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
        return run_cursor(*tbl);
      }
      if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
        return run_cursor(*idx);
      }
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
    }

    case FastKernelKind::SortedIntDistinct: {
      const SortedIntDistinctPlan& plan = fast_kernels_.distinct;
      RuntimeCursor& rt = cursors_[plan.cursor.value()];
      if (rt.row_state != RuntimeCursor::RowState::Ordinary) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                 .disable_fast_entry = true};
      }
      const auto start_cursor =
          [&]<typename CursorT>(CursorT& cursor) -> Result<FastKernelOutcome> {
        constexpr bool kIsTable = std::is_same_v<CursorT, TableBtreeCursor>;
        const bool need_rowid = kIsTable && plan.value_source.kind == FastReadSourceKind::RowId;
        BtreeLeafBatch batch{};
        if (!cursor.TryBorrowLeafBatch(batch)) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                   .disable_fast_entry = true};
        }
        ByteView payload{};
        std::int64_t rid = 0;
        if (!batch.page->TryDecodeLeafLocalCell(batch.current_index, payload,
                                                need_rowid ? &rid : nullptr)) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                   .disable_fast_entry = true};
        }
        const FastRecordScalar col =
            ReadFastColumn(payload, rid, kIsTable, plan.value_source, allow_format4);
        if (col.kind != FastRecordScalarKind::Integer) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                   .disable_fast_entry = true};
        }
        const bool had_prev =
            registers_[plan.has_prev_reg.value()].integer_value().value_or(0) != 0;
        const SqlValue& prev_val = registers_[plan.prev_reg.value()];
        if (had_prev && prev_val.type() != SqlValueType::Null &&
            prev_val.type() != SqlValueType::Integer) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                   .disable_fast_entry = true};
        }
        if (had_prev && prev_val.type() == SqlValueType::Integer &&
            SqlValueAccess::Integer(prev_val) == col.integer_value) {
          fast_stream_.kind = FastStreamKind::SortedIntDistinct;
          fast_stream_.last_distinct_val = col.integer_value;
          fast_stream_.has_last_distinct = true;
          auto next_distinct = TryStepFastStream();
          if (!next_distinct.has_value()) {
            return std::unexpected(std::move(next_distinct.error()));
          }
          if (next_distinct->has_value()) {
            step_instruction_count += 5U;
            return FastKernelOutcome{
                .kind = FastKernelOutcome::Kind::ReturnStep,
                .step = **next_distinct,
            };
          }
          return FastKernelOutcome{
              .kind = FastKernelOutcome::Kind::JumpToPc,
              .next_pc = program_counter_,
              .disable_fast_entry = true,
          };
        }
        fast_stream_.kind = FastStreamKind::SortedIntDistinct;
        fast_stream_.last_distinct_val = col.integer_value;
        fast_stream_.has_last_distinct = true;
        SqlValueAccess::SetInteger(registers_[plan.value_reg.value()], col.integer_value);
        row_first_ = plan.value_reg.value();
        row_count_ = 1U;
        state_ = VmState::Row;
        step_instruction_count += 5U;
        return FastKernelOutcome{
            .kind = FastKernelOutcome::Kind::ReturnStep,
            .step = VmStep::Row,
        };
      };
      if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
        return start_cursor(*idx);
      }
      if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
        return start_cursor(*tbl);
      }
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                               .disable_fast_entry = true};
    }

    case FastKernelKind::IntUnion: {
      const IntUnionPlan& plan = fast_kernels_.int_union;
      if (database_ == nullptr) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                 .disable_fast_entry = true};
      }
      if (temporary_storage_ != nullptr) {
        auto storage = EnsureStatementTemporaryStorage();
        if (!storage.has_value()) {
          return std::unexpected(std::move(storage.error()));
        }
        if ((*storage)->file_spill_enabled() &&
            (*storage)->memory_budget().value() < std::size_t{4} * 1024U * 1024U) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                   .disable_fast_entry = true};
        }
      }

      fast_stream_.int_rows.clear();
      bool fallback = false;

      const auto scan_branch = [&](const UnionBranchScan& branch) -> Result<bool> {
        const ReadCursorDescriptor& cdesc = program_->cursor(branch.cursor);
        if (cdesc.storage == CursorStorageKind::RowIdTable) {
          auto opened = TableBtreeCursor::Open(*database_, PageNumber(cdesc.root_page.value()));
          if (!opened.has_value()) {
            return std::unexpected(std::move(opened.error()));
          }
          return ScanBranchInts(*opened, branch, allow_format4, interrupt_flag_,
                                fast_stream_.int_rows, fallback);
        }
        if (cdesc.storage == CursorStorageKind::Index) {
          auto info = RuntimeIndexInfo(cdesc.index_columns, cdesc.index_key_field_count);
          if (!info.has_value()) {
            return std::unexpected(std::move(info.error()));
          }
          auto opened =
              IndexBtreeCursor::Open(*database_, PageNumber(cdesc.root_page.value()), *info);
          if (!opened.has_value()) {
            return std::unexpected(std::move(opened.error()));
          }
          return ScanBranchInts(*opened, branch, allow_format4, interrupt_flag_,
                                fast_stream_.int_rows, fallback);
        }
        fallback = true;
        return false;
      };

      try {
        auto left_res = scan_branch(plan.left);
        if (!left_res.has_value()) {
          fast_stream_.Reset();
          return std::unexpected(std::move(left_res.error()));
        }
        if (fallback) {
          fast_stream_.Reset();
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                   .disable_fast_entry = true};
        }
        auto right_res = scan_branch(plan.right);
        if (!right_res.has_value()) {
          fast_stream_.Reset();
          return std::unexpected(std::move(right_res.error()));
        }
        if (fallback) {
          fast_stream_.Reset();
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                   .disable_fast_entry = true};
        }
        if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
          fast_stream_.Reset();
          return std::unexpected(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
        }
        RadixSortInt64(fast_stream_.int_rows, fast_stream_.radix_scratch, plan.descending);
        const auto new_end = std::ranges::unique(fast_stream_.int_rows);
        fast_stream_.int_rows.erase(new_end.begin(), new_end.end());
      } catch (const std::bad_alloc&) {
        fast_stream_.Reset();
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                 .disable_fast_entry = true};
      }

      step_instruction_count += static_cast<std::uint64_t>(fast_stream_.int_rows.size()) * 2U + 8U;
      fast_stream_.kind = FastStreamKind::IntVector;
      fast_stream_.index = 0U;
      auto first_row = TryStepFastStream();
      if (!first_row.has_value()) {
        return std::unexpected(std::move(first_row.error()));
      }
      if (!first_row->has_value()) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback,
                                 .disable_fast_entry = true};
      }
      return FastKernelOutcome{
          .kind = FastKernelOutcome::Kind::ReturnStep,
          .step = **first_row,
      };
    }
    case FastKernelKind::PeekTablePointLookup:
    case FastKernelKind::PeekIndexPointLookup:
    case FastKernelKind::PeekIndexRangeTableAgg:
    case FastKernelKind::PeekIndexNestedLoopJoinAgg:
      return TryRunPointAndJoinKernel(step_instruction_count);
    case FastKernelKind::FastBulkIntIndexBuild:
      return TryRunBulkIntIndexBuild(step_instruction_count);
    case FastKernelKind::FastUnfilteredTableDelete:
      return TryRunUnfilteredTableDelete(step_instruction_count);
    case FastKernelKind::FastFilteredScanAgg:
    case FastKernelKind::FastWindowQuery:
      return TryRunJoinFilterWindowKernel(step_instruction_count);
    case FastKernelKind::FastTablePointInsert:
    case FastKernelKind::FastTablePointUpdate:
    case FastKernelKind::PeekCompositeIndexRangeAgg:
    case FastKernelKind::PeekOrderedIndexGroupBy:
    case FastKernelKind::PeekIndexNestedLoopJoinGroupBy:
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
  }
  return FastKernelOutcome{.kind = FastKernelOutcome::Kind::Fallback};
}

}  // namespace modern_sqlite
