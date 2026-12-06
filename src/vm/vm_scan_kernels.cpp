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

namespace modern_sqlite {
namespace {

using vm_detail::BitwiseAnd;
using vm_detail::BitwiseOr;
using vm_detail::FastGlobalAggOp;
using vm_detail::FastGroupOutputSource;
using vm_detail::FastGroupOutputTerm;
using vm_detail::FastGroupRow;
using vm_detail::FastGroupValue;
using vm_detail::FastKernelKind;
using vm_detail::FastReadColumn;
using vm_detail::FastReadSourceKind;
using vm_detail::FastStreamKind;
using vm_detail::GlobalScanAggregatePlan;
using vm_detail::HashGroupByPlan;
using vm_detail::IntUnionPlan;
using vm_detail::kMaxFastAggregates;
using vm_detail::kMaxFastGroupOutputs;
using vm_detail::kMaxFastReadCols;
using vm_detail::kNoFastPc;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::ScanTopNRejectPlan;
using vm_detail::ShiftArguments;
using vm_detail::ShiftInteger;
using vm_detail::SortedIntDistinctPlan;
using vm_detail::UnionBranchScan;
using vm_detail::VmError;
using vm_detail::VmFastKernelPlan;

constexpr std::size_t kMaxFastHashGroups = 16384U;
constexpr std::size_t kMaxFastUnionInts = 524288U;
constexpr std::size_t kMaxInlineFieldIndex = 7U;

[[nodiscard]] bool IsFastBuiltinAggregate(BuiltinAggregateKind kind) noexcept {
  return kind != BuiltinAggregateKind::kOther;
}

[[nodiscard]] bool IsBtreeReadCursor(const BytecodeProgram& program, CursorId cursor) noexcept {
  const CursorStorageKind kind = program.cursor(cursor).storage;
  return kind == CursorStorageKind::kRowIdTable || kind == CursorStorageKind::kIndex;
}

[[nodiscard]] std::optional<FastReadColumn> TryDecodeReadSource(const BytecodeProgram& program,
                                                                CursorId cursor,
                                                                const Instruction& ins,
                                                                RegisterId& out_reg) noexcept {
  if (const auto* rf = std::get_if<ReadFieldInstruction>(&ins); rf != nullptr) {
    if (rf->cursor != cursor) {
      return std::nullopt;
    }
    const ReadCursorDescriptor& desc = program.cursor(cursor);
    const CursorFieldSource& src = desc.fields[rf->field.value()];
    if (src.kind == CursorFieldSourceKind::kRecordField &&
        src.record_field <= kMaxInlineFieldIndex) {
      out_reg = rf->output;
      return FastReadColumn{
          .kind = FastReadSourceKind::kRecordField,
          .record_field = src.record_field,
      };
    }
    if (src.kind == CursorFieldSourceKind::kRowId &&
        desc.storage == CursorStorageKind::kRowIdTable) {
      out_reg = rf->output;
      return FastReadColumn{.kind = FastReadSourceKind::kRowId, .record_field = 0U};
    }
    return std::nullopt;
  }
  if (const auto* rr = std::get_if<ReadRowIdInstruction>(&ins); rr != nullptr) {
    if (rr->cursor != cursor || program.cursor(cursor).storage != CursorStorageKind::kRowIdTable) {
      return std::nullopt;
    }
    out_reg = rr->output;
    return FastReadColumn{.kind = FastReadSourceKind::kRowId, .record_field = 0U};
  }
  return std::nullopt;
}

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

[[nodiscard]] inline FastRecordScalar ReadFastColumn(ByteView payload, std::int64_t rowid,
                                                     bool has_rowid, const FastReadColumn& col,
                                                     bool allow_format4) noexcept {
  if (col.kind == FastReadSourceKind::kRowId) {
    if (!has_rowid) {
      return {};
    }
    return FastRecordScalar{
        .kind = FastRecordScalarKind::kInteger,
        .integer_value = rowid,
    };
  }
  return TryReadInlineRecordField(payload, col.record_field, allow_format4);
}

[[nodiscard]] std::uint8_t FindOrAddReadCol(std::array<FastReadColumn, kMaxFastReadCols>& cols,
                                            std::uint8_t& count,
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

[[nodiscard]] bool TryAnalyzeGlobalScanAggregate(const BytecodeProgram& program,
                                                 std::span<const RuntimeAggregate> aggregates,
                                                 VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  for (std::size_t next_idx = 0U; next_idx < insns.size(); ++next_idx) {
    const auto* next = std::get_if<NextInstruction>(&insns[next_idx]);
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
    if (const auto* rng = std::get_if<CheckIndexRangeInstruction>(&insns[pos]); rng != nullptr) {
      const ReadCursorDescriptor& cdesc = program.cursor(next->cursor);
      if (rng->cursor != next->cursor || rng->key_count != 1U ||
          cdesc.storage != CursorStorageKind::kIndex || cdesc.index_columns.empty()) {
        continue;
      }
      plan.has_range_check = true;
      plan.range_mode = rng->mode;
      plan.range_key_reg = rng->first_key;
      plan.range_exit_pc = rng->end_target.value();
      plan.range_descending = cdesc.index_columns[0].order == BytecodeSortOrder::kDescending;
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
      if (const auto* step = std::get_if<StepAggregateInstruction>(&insns[pos]); step != nullptr) {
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
        } else if (bkind != BuiltinAggregateKind::kCount) {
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
      out.kind = FastKernelKind::kGlobalScanAggregate;
      out.entry_pc = plan.loop_pc;
      out.global_agg = plan;
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool TryAnalyzeScanTopNReject(const BytecodeProgram& program,
                                            VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  for (std::size_t next_idx = 0U; next_idx < insns.size(); ++next_idx) {
    const auto* next = std::get_if<NextInstruction>(&insns[next_idx]);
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
    bool has_copy = false;
    if (const auto* cp = std::get_if<CopyInstruction>(&insns[chk_pos]); cp != nullptr) {
      if (cp->input != read_reg) {
        continue;
      }
      key_reg = cp->output;
      has_copy = true;
      ++chk_pos;
    }
    if (chk_pos >= next_idx) {
      continue;
    }
    const auto* chk = std::get_if<CheckTopNInstruction>(&insns[chk_pos]);
    if (chk == nullptr || chk->key_count != 1U || chk->first_key != key_reg ||
        chk->rejected_target.value() != next_idx) {
      continue;
    }
    out.kind = FastKernelKind::kScanTopNReject;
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
    };
    return true;
  }
  return false;
}

[[nodiscard]] bool TryAnalyzeSortedIntDistinct(const BytecodeProgram& program,
                                               VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.size() < 12U || program.result_columns().size() != 1U || !program.sorters().empty() ||
      !program.top_ns().empty() || !program.aggregates().empty() || !program.coroutines().empty()) {
    return false;
  }
  for (std::size_t i = 0U; i + 10U < insns.size(); ++i) {
    RegisterId val_reg{0};
    const auto* next = std::get_if<NextInstruction>(&insns[i + 7U]);
    if (next == nullptr || next->next_target.value() != i ||
        !IsBtreeReadCursor(program, next->cursor)) {
      continue;
    }
    const auto src = TryDecodeReadSource(program, next->cursor, insns[i], val_reg);
    if (!src.has_value()) {
      continue;
    }
    const auto* j_first = std::get_if<JumpIfInstruction>(&insns[i + 1U]);
    const auto* cmp = std::get_if<CompareRecordsInstruction>(&insns[i + 2U]);
    const auto* j_dup = std::get_if<JumpIfInstruction>(&insns[i + 3U]);
    const auto* cp = std::get_if<CopyInstruction>(&insns[i + 4U]);
    const auto* lc = std::get_if<LoadConstantInstruction>(&insns[i + 5U]);
    const auto* res = std::get_if<ResultRowInstruction>(&insns[i + 6U]);
    const auto* j_end = std::get_if<JumpInstruction>(&insns[i + 8U]);
    if (j_first == nullptr || cmp == nullptr || j_dup == nullptr || cp == nullptr ||
        lc == nullptr || res == nullptr || j_end == nullptr) {
      continue;
    }
    if (j_first->condition != JumpCondition::kIfFalse || j_first->target.value() != i + 4U ||
        cmp->right_first != val_reg || cmp->left_first != cp->output ||
        j_dup->condition != JumpCondition::kIfFalse || j_dup->input != cmp->output ||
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
    const auto* cl = std::get_if<CloseCursorInstruction>(&insns[close_pc]);
    const auto* halt = std::get_if<HaltInstruction>(&insns[close_pc + 1U]);
    if (cl == nullptr || cl->cursor != next->cursor || halt == nullptr) {
      continue;
    }
    out.kind = FastKernelKind::kSortedIntDistinct;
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

[[nodiscard]] bool TryAnalyzeHashGroupBy(const BytecodeProgram& program,
                                         std::span<const RuntimeAggregate> aggregates,
                                         VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (program.sorters().size() != 1U || program.aggregates().empty() ||
      program.aggregates().size() > kMaxFastAggregates || program.cursors().size() != 1U ||
      !program.top_ns().empty() || !program.coroutines().empty() || !program.relations().empty() ||
      program.result_columns().empty() || program.result_columns().size() > kMaxFastGroupOutputs) {
    return false;
  }
  const OrderingRecordDescriptor& sdesc = program.sorter(SorterId{0});
  if (sdesc.key_field_count != 1U || sdesc.key_columns.size() != 1U ||
      program.symbol(sdesc.key_columns[0].collation) != BinaryCollation().name()) {
    return false;
  }

  // Locate `insert_sorter s=0` followed immediately by `next c=0 -> loop_pc` and
  // `rewind_sorter s=0`.
  std::optional<std::size_t> ins_sorter_pc;
  for (std::size_t i = 0U; i + 2U < insns.size(); ++i) {
    const auto* is = std::get_if<InsertSorterInstruction>(&insns[i]);
    const auto* nx = std::get_if<NextInstruction>(&insns[i + 1U]);
    const auto* rw = std::get_if<RewindSorterInstruction>(&insns[i + 2U]);
    if (is != nullptr && nx != nullptr && rw != nullptr && is->sorter.value() == 0U &&
        rw->sorter.value() == 0U && nx->cursor.value() == 0U &&
        IsBtreeReadCursor(program, nx->cursor)) {
      ins_sorter_pc = i;
      break;
    }
  }
  if (!ins_sorter_pc.has_value()) {
    return false;
  }
  const auto* is_ptr = std::get_if<InsertSorterInstruction>(&insns[*ins_sorter_pc]);
  const auto* nx_ptr = std::get_if<NextInstruction>(&insns[*ins_sorter_pc + 1U]);
  if (is_ptr == nullptr || nx_ptr == nullptr) {
    return false;
  }
  const InsertSorterInstruction& is_op = *is_ptr;
  const NextInstruction& nx_op = *nx_ptr;
  const std::uint32_t loop_pc = nx_op.next_target.value();
  if (loop_pc == 0U || loop_pc >= *ins_sorter_pc || is_op.value_count == 0U ||
      is_op.value_count > 6U) {
    return false;
  }
  // Instruction right before loop_pc must be Rewind(c=0 -> rewind_sorter_pc).
  const auto* rewind_cur = std::get_if<RewindInstruction>(&insns[loop_pc - 1U]);
  if (rewind_cur == nullptr || rewind_cur->cursor != nx_op.cursor ||
      rewind_cur->empty_target.value() != *ins_sorter_pc + 2U) {
    return false;
  }

  HashGroupByPlan plan{};
  plan.cursor = nx_op.cursor;
  plan.sorter = is_op.sorter;
  plan.loop_pc = loop_pc;
  plan.next_pc = static_cast<std::uint32_t>(*ins_sorter_pc + 1U);
  plan.key_descending = sdesc.key_columns[0].order == BytecodeSortOrder::kDescending;

  // Parse input loop body [loop_pc .. *ins_sorter_pc):
  // First expression populates `is_op.first_value` (group key):
  //   either ReadField/ReadRowId -> rKey
  //   or ReadField/ReadRowId -> rA; LoadConstant(int64) -> rB; Binary(op, rA, rB) -> rKey.
  std::size_t pos = loop_pc;
  RegisterId key_read_reg{0};
  const auto key_src = TryDecodeReadSource(program, plan.cursor, insns[pos], key_read_reg);
  if (!key_src.has_value()) {
    return false;
  }
  plan.key_source = *key_src;
  ++pos;
  if (key_read_reg != is_op.first_value) {
    if (pos + 1U >= *ins_sorter_pc) {
      return false;
    }
    const auto* lc = std::get_if<LoadConstantInstruction>(&insns[pos]);
    const auto* bin = std::get_if<BinaryInstruction>(&insns[pos + 1U]);
    if (lc == nullptr || bin == nullptr || bin->left != key_read_reg || bin->right != lc->output ||
        bin->output != is_op.first_value || !IsSupportedIntBinaryOp(bin->operation)) {
      return false;
    }
    const auto cst = program.constant(lc->constant).integer_value();
    if (!cst.has_value()) {
      return false;
    }
    plan.has_key_binary = true;
    plan.key_binary_op = bin->operation;
    plan.key_binary_const = *cst;
    pos += 2U;
  }

  // Remaining instructions before insert_sorter must populate sorter fields 1..value_count-1.
  std::array<std::optional<FastReadColumn>, 6> sorter_field_sources{};
  sorter_field_sources[0] = plan.key_source;
  for (; pos < *ins_sorter_pc; ++pos) {
    RegisterId out_reg{0};
    const auto src = TryDecodeReadSource(program, plan.cursor, insns[pos], out_reg);
    if (!src.has_value() || out_reg.value() <= is_op.first_value.value() ||
        out_reg.value() >= is_op.first_value.value() + is_op.value_count) {
      return false;
    }
    const std::size_t field_idx = out_reg.value() - is_op.first_value.value();
    sorter_field_sources[field_idx] = *src;
  }

  // Parse drain phase starting at rewind_sorter_pc + 1:
  //   read_sorter_field s=0 f=0..value_count-1 -> r_cur_key, r_leaf...
  //   jump_if kIfFalse r_has_group -> first_label
  //   compare kIs r_prev_key, r_cur_key -> r_cmp
  //   jump_if kIfFalse r_cmp -> changed_label
  //   same-group steps: [optional copy r_leaf -> r_arg; step_aggregate a=j] ... jump -> next_sorter
  //   changed_label: finalize_aggregate a=j -> r_fin_j ... copy -> result_first+i ... result_row
  std::size_t dpos = *ins_sorter_pc + 3U;
  std::array<std::int32_t, 64> reg_to_sorter_field{};
  reg_to_sorter_field.fill(-1);
  RegisterId cur_key_reg{0};
  bool saw_key_field = false;
  while (dpos < insns.size()) {
    const auto* rsf = std::get_if<ReadSorterFieldInstruction>(&insns[dpos]);
    if (rsf == nullptr) {
      break;
    }
    if (rsf->sorter != plan.sorter || rsf->field >= is_op.value_count ||
        rsf->output.value() >= reg_to_sorter_field.size()) {
      return false;
    }
    reg_to_sorter_field[rsf->output.value()] = static_cast<std::int32_t>(rsf->field);
    if (rsf->field == 0U) {
      cur_key_reg = rsf->output;
      saw_key_field = true;
    }
    ++dpos;
  }
  if (!saw_key_field || dpos + 3U >= insns.size()) {
    return false;
  }
  const auto* jf_has = std::get_if<JumpIfInstruction>(&insns[dpos]);
  const auto* cmp_grp = std::get_if<CompareInstruction>(&insns[dpos + 1U]);
  const auto* jf_chg = std::get_if<JumpIfInstruction>(&insns[dpos + 2U]);
  if (jf_has == nullptr || cmp_grp == nullptr || jf_chg == nullptr ||
      jf_has->condition != JumpCondition::kIfFalse || cmp_grp->comparison != SqlComparison::kIs ||
      cmp_grp->affinity != TypeAffinity::kNone ||
      program.symbol(cmp_grp->collation) != BinaryCollation().name() ||
      cmp_grp->right != cur_key_reg || jf_chg->condition != JumpCondition::kIfFalse ||
      jf_chg->input != cmp_grp->output) {
    return false;
  }
  const RegisterId prev_key_reg = cmp_grp->left;
  const std::uint32_t changed_pc = jf_chg->target.value();
  if (changed_pc <= dpos + 3U || changed_pc >= insns.size()) {
    return false;
  }

  // Parse same-group body [dpos+3 .. changed_pc-1]: must end with Jump(next_sorter_pc).
  const auto* jmp_next = std::get_if<JumpInstruction>(&insns[changed_pc - 1U]);
  if (jmp_next == nullptr) {
    return false;
  }
  const auto* ns_op = std::get_if<NextSorterInstruction>(&insns[jmp_next->target.value()]);
  if (ns_op == nullptr || ns_op->sorter != plan.sorter ||
      ns_op->next_target.value() != *ins_sorter_pc + 3U) {
    return false;
  }

  std::array<std::int32_t, 64> reg_alias = reg_to_sorter_field;
  for (std::size_t p = dpos + 3U; p < changed_pc - 1U; ++p) {
    if (const auto* cp = std::get_if<CopyInstruction>(&insns[p]); cp != nullptr) {
      if (cp->input.value() >= reg_alias.size() || cp->output.value() >= reg_alias.size() ||
          reg_alias[cp->input.value()] < 0) {
        return false;
      }
      reg_alias[cp->output.value()] = reg_alias[cp->input.value()];
      continue;
    }
    if (const auto* sa = std::get_if<StepAggregateInstruction>(&insns[p]); sa != nullptr) {
      if (sa->effect_output.has_value() || plan.agg_count >= kMaxFastAggregates) {
        return false;
      }
      const std::uint32_t agg_idx = sa->aggregate.value();
      const AggregateDescriptor& adesc = program.aggregate(sa->aggregate);
      const BuiltinAggregateKind bkind = aggregates[agg_idx].function->builtin_kind();
      if (!IsFastBuiltinAggregate(bkind) || adesc.argument_count > 1U) {
        return false;
      }
      FastGlobalAggOp op{};
      op.aggregate_index = agg_idx;
      op.kind = bkind;
      if (adesc.argument_count == 1U) {
        if (sa->first_argument.value() >= reg_alias.size()) {
          return false;
        }
        const std::int32_t sf = reg_alias[sa->first_argument.value()];
        if (sf <= 0 || !sorter_field_sources[static_cast<std::size_t>(sf)].has_value()) {
          // Field 0 is the computed group key expression — not a raw column; skip if used as agg
          // arg (unless simple column).
          if (sf == 0 && !plan.has_key_binary) {
            const std::uint8_t slot =
                FindOrAddReadCol(plan.read_cols, plan.read_col_count, plan.key_source);
            if (slot >= kMaxFastReadCols) {
              return false;
            }
            op.has_argument = true;
            op.read_col_slot = slot;
          } else {
            return false;
          }
        } else {
          const auto& sf_src = sorter_field_sources[static_cast<std::size_t>(sf)];
          if (!sf_src.has_value()) {
            return false;
          }
          const std::uint8_t slot = FindOrAddReadCol(plan.read_cols, plan.read_col_count, *sf_src);
          if (slot >= kMaxFastReadCols) {
            return false;
          }
          op.has_argument = true;
          op.read_col_slot = slot;
        }
      } else if (bkind != BuiltinAggregateKind::kCount) {
        return false;
      }
      plan.aggs[plan.agg_count++] = op;
      continue;
    }
    return false;
  }
  if (plan.agg_count == 0U) {
    return false;
  }

  // Check if the first-group block [jf_has->target .. next_sorter) populates a representative
  // register copied directly from a sorter field with the exact same source column as key_source.
  std::optional<RegisterId> rep_key_reg;
  if (!plan.has_key_binary) {
    const std::size_t first_pc = jf_has->target.value();
    const std::size_t next_sorter_pc = jmp_next->target.value();
    if (first_pc < next_sorter_pc && next_sorter_pc < insns.size()) {
      for (std::size_t fp = first_pc; fp < next_sorter_pc; ++fp) {
        if (const auto* cp = std::get_if<CopyInstruction>(&insns[fp]); cp != nullptr) {
          if (cp->input.value() < reg_to_sorter_field.size() && cp->output != prev_key_reg) {
            const std::int32_t sf = reg_to_sorter_field[cp->input.value()];
            if (sf > 0) {
              const auto& opt_src = sorter_field_sources[static_cast<std::size_t>(sf)];
              if (opt_src.has_value()) {
                const FastReadColumn& src = *opt_src;
                if (src.kind == plan.key_source.kind &&
                    src.record_field == plan.key_source.record_field) {
                  rep_key_reg = cp->output;
                }
              }
            }
          }
        }
      }
    }
  }

  // Parse changed_pc block: finalize_aggregate -> copy -> result_row (no HAVING / LIMIT / ORDER!).
  std::array<std::int32_t, 64> reg_to_agg_slot{};
  reg_to_agg_slot.fill(-1);
  std::array<std::optional<FastGroupOutputTerm>, 64> reg_to_out_term{};
  std::size_t cpos = changed_pc;
  for (; cpos < insns.size(); ++cpos) {
    if (const auto* fa = std::get_if<FinalizeAggregateInstruction>(&insns[cpos]); fa != nullptr) {
      std::int32_t slot = -1;
      for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
        if (plan.aggs[a].aggregate_index == fa->aggregate.value()) {
          slot = static_cast<std::int32_t>(a);
          break;
        }
      }
      if (slot < 0 || fa->output.value() >= reg_to_agg_slot.size()) {
        return false;
      }
      reg_to_agg_slot[fa->output.value()] = slot;
      continue;
    }
    if (const auto* cp = std::get_if<CopyInstruction>(&insns[cpos]); cp != nullptr) {
      if (cp->output.value() >= reg_to_out_term.size()) {
        return false;
      }
      if (cp->input == prev_key_reg || (rep_key_reg.has_value() && cp->input == *rep_key_reg)) {
        reg_to_out_term[cp->output.value()] = FastGroupOutputTerm{
            .source = FastGroupOutputSource::kGroupKey,
            .agg_slot = 0U,
        };
      } else if (cp->input.value() < reg_to_agg_slot.size() &&
                 reg_to_agg_slot[cp->input.value()] >= 0) {
        reg_to_out_term[cp->output.value()] = FastGroupOutputTerm{
            .source = FastGroupOutputSource::kAggregate,
            .agg_slot = static_cast<std::uint8_t>(reg_to_agg_slot[cp->input.value()]),
        };
      } else {
        return false;
      }
      continue;
    }
    if (const auto* rr = std::get_if<ResultRowInstruction>(&insns[cpos]); rr != nullptr) {
      if (rr->count == 0U || rr->count > kMaxFastGroupOutputs ||
          rr->count != program.result_columns().size()) {
        return false;
      }
      plan.result_first = rr->first;
      plan.output_count = static_cast<std::uint8_t>(rr->count);
      for (std::uint8_t o = 0U; o < plan.output_count; ++o) {
        const std::uint32_t reg_idx = rr->first.value() + o;
        if (reg_idx >= reg_to_out_term.size()) {
          return false;
        }
        const auto& out_term = reg_to_out_term[reg_idx];
        if (!out_term.has_value()) {
          return false;
        }
        plan.outputs[o] = *out_term;
      }
      // Verify the very next instruction after result_row is ResetAggregate (no LIMIT/OFFSET/etc.).
      if (cpos + 1U >= insns.size() ||
          !std::holds_alternative<ResetAggregateInstruction>(insns[cpos + 1U])) {
        return false;
      }
      out.kind = FastKernelKind::kHashGroupBy;
      out.entry_pc = plan.loop_pc;
      out.hash_group = plan;
      return true;
    }
    return false;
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
  if (const auto* os = std::get_if<OpenSorterInstruction>(&insns[pos]); os != nullptr) {
    has_sorter = true;
    sorter_id = os->sorter;
    ++pos;
  }
  if (pos + 3U >= desc.end.value()) {
    return false;
  }
  const auto* oc = std::get_if<OpenReadCursorInstruction>(&insns[pos]);
  const auto* rw = std::get_if<RewindInstruction>(&insns[pos + 1U]);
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
    if (const auto* lc = std::get_if<LoadConstantInstruction>(&insns[p]); lc != nullptr) {
      const auto* bin = std::get_if<BinaryInstruction>(&insns[p + 1U]);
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
    if (const auto* cp = std::get_if<CopyInstruction>(&insns[p]); cp != nullptr) {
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
    const auto* yld = std::get_if<YieldCoroutineInstruction>(&insns[p]);
    const auto* nx = std::get_if<NextInstruction>(&insns[p + 1U]);
    if (yld == nullptr || nx == nullptr || val_reg != desc.first_output ||
        nx->cursor != oc->cursor || nx->next_target.value() != loop_pc) {
      return false;
    }
    return true;
  }
  if (p + 1U >= desc.end.value()) {
    return false;
  }
  const auto* is = std::get_if<InsertSorterInstruction>(&insns[p]);
  const auto* nx = std::get_if<NextInstruction>(&insns[p + 1U]);
  if (is == nullptr || nx == nullptr || is->sorter != sorter_id || is->first_value != val_reg ||
      is->value_count != 1U || nx->cursor != oc->cursor || nx->next_target.value() != loop_pc) {
    return false;
  }
  return true;
}

[[nodiscard]] bool TryAnalyzeIntUnion(const BytecodeProgram& program,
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
  const auto* init0 = std::get_if<InitCoroutineInstruction>(&insns[4]);
  const auto* res0 = std::get_if<ResumeCoroutineInstruction>(&insns[5]);
  const auto* init1 = std::get_if<InitCoroutineInstruction>(&insns[6]);
  const auto* res1 = std::get_if<ResumeCoroutineInstruction>(&insns[7]);
  const auto* merge_cmp = std::get_if<CompareRecordsInstruction>(&insns[8]);
  const auto* j_eq = std::get_if<JumpIfInstruction>(&insns[9]);
  if (init0 == nullptr || res0 == nullptr || init1 == nullptr || res1 == nullptr ||
      merge_cmp == nullptr || j_eq == nullptr || init0->coroutine.value() != 0U ||
      res0->coroutine.value() != 0U || !res0->first_destination.has_value() ||
      init1->coroutine.value() != 1U || res1->coroutine.value() != 1U ||
      !res1->first_destination.has_value() || merge_cmp->comparison.value() != 0U ||
      merge_cmp->left_first != *res0->first_destination ||
      merge_cmp->right_first != *res1->first_destination ||
      j_eq->condition != JumpCondition::kIfFalse || j_eq->input != merge_cmp->output) {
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
    if (std::holds_alternative<BinaryInstruction>(insns[i]) ||
        std::holds_alternative<MustBeIntegerInstruction>(insns[i]) ||
        std::holds_alternative<OpenTopNInstruction>(insns[i]) ||
        std::holds_alternative<OpenSorterInstruction>(insns[i])) {
      return false;
    }
    if (const auto* rr = std::get_if<ResultRowInstruction>(&insns[i]); rr != nullptr) {
      if (rr->count != 1U) {
        return false;
      }
      ++result_rows;
    }
  }
  // Standard UNION emits 4 ResultRow sites (left merge, right merge, drain left, drain right).
  // INTERSECT/EXCEPT have fewer ResultRow sites!
  if (result_rows != 4U || !std::holds_alternative<HaltInstruction>(insns[main_end - 1U])) {
    return false;
  }

  UnionBranchScan left_branch{};
  UnionBranchScan right_branch{};
  if (!TryAnalyzeUnionBranchCoroutine(program, program.coroutine(CoroutineId{0}), left_branch) ||
      !TryAnalyzeUnionBranchCoroutine(program, program.coroutine(CoroutineId{1}), right_branch)) {
    return false;
  }

  out.kind = FastKernelKind::kIntUnion;
  out.entry_pc = 0U;
  out.int_union = IntUnionPlan{
      .entry_pc = 0U,
      .halt_pc = main_end - 1U,
      .result_reg = *res0->first_destination,
      .descending = cmp0.key_columns[0].ordering.order == BytecodeSortOrder::kDescending,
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

[[nodiscard]] bool CheckInt64RangeEnded(std::int64_t lv, std::int64_t rv, bool descending,
                                        IndexRangeEndMode mode) noexcept {
  int cmp = lv < rv ? -1 : (lv > rv ? 1 : 0);
  if (descending) {
    cmp = -cmp;
  }
  switch (mode) {
    case IndexRangeEndMode::kInclusive:
      return cmp > 0;
    case IndexRangeEndMode::kExclusive:
      return cmp >= 0;
    case IndexRangeEndMode::kReverseInclusive:
      return cmp < 0;
    case IndexRangeEndMode::kReverseExclusive:
      return cmp <= 0;
  }
  return false;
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
  const bool need_rowid = kIsTable && branch.source.kind == FastReadSourceKind::kRowId;
  while (true) {
    if (interrupt_flag != nullptr && interrupt_flag->load(std::memory_order_relaxed)) {
      return std::unexpected(VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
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
          if (col.kind != FastRecordScalarKind::kInteger) {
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
      if (col.kind != FastRecordScalarKind::kInteger) {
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
  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION != 0) {
    return;
  }
  if (program_->uses_extra_databases()) {
    return;
  }
  if (TryAnalyzeWriteKernels()) {
    return;
  }
  if (TryAnalyzePointAndJoinKernels()) {
    return;
  }
  if (TryAnalyzeIntUnion(*program_, fast_kernels_)) {
    return;
  }
  if (TryAnalyzeHashGroupBy(*program_, aggregates_, fast_kernels_)) {
    return;
  }
  if (TryAnalyzeSortedIntDistinct(*program_, fast_kernels_)) {
    return;
  }
  if (TryAnalyzeScanTopNReject(*program_, fast_kernels_)) {
    return;
  }
  if (TryAnalyzeGlobalScanAggregate(*program_, aggregates_, fast_kernels_)) {
    return;
  }
  (void)TryAnalyzeJoinFilterWindowKernels();
}

Result<std::optional<VmStep>> Vm::Impl::TryStepFastStream() {
  switch (fast_stream_.kind) {
    case FastStreamKind::kNone:
    case FastStreamKind::kSingleRowDone:
      return std::optional<VmStep>{};
    case FastStreamKind::kIntVector: {
      if (fast_stream_.index >= fast_stream_.int_rows.size()) {
        fast_stream_.Reset();
        ClearExecution();
        state_ = VmState::kDone;
        return std::optional<VmStep>{VmStep::kDone};
      }
      const std::uint32_t out_reg = fast_kernels_.int_union.result_reg.value();
      SqlValueAccess::SetInteger(registers_[out_reg], fast_stream_.int_rows[fast_stream_.index++]);
      row_first_ = out_reg;
      row_count_ = 1U;
      state_ = VmState::kRow;
      return std::optional<VmStep>{VmStep::kRow};
    }
    case FastStreamKind::kGroupRows: {
      if (fast_stream_.index >= fast_stream_.group_rows.size()) {
        fast_stream_.Reset();
        ClearExecution();
        state_ = VmState::kDone;
        return std::optional<VmStep>{VmStep::kDone};
      }
      const FastGroupRow& row = fast_stream_.group_rows[fast_stream_.index++];
      const std::uint32_t first = fast_stream_.group_output_count != 0U
                                      ? fast_stream_.group_result_first
                                      : fast_kernels_.hash_group.result_first.value();
      const std::uint8_t out_cnt = fast_stream_.group_output_count != 0U
                                       ? fast_stream_.group_output_count
                                       : fast_kernels_.hash_group.output_count;
      for (std::uint8_t i = 0U; i < out_cnt; ++i) {
        const FastGroupValue& v = row.values[i];
        if (v.kind == FastGroupValue::Kind::kInteger) {
          SqlValueAccess::SetInteger(registers_[first + i], v.integer);
        } else if (v.kind == FastGroupValue::Kind::kReal) {
          SqlValueAccess::SetReal(registers_[first + i], v.real);
        } else if (v.kind == FastGroupValue::Kind::kTextSlice) {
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
      state_ = VmState::kRow;
      return std::optional<VmStep>{VmStep::kRow};
    }
    case FastStreamKind::kSortedIntDistinct: {
      const SortedIntDistinctPlan& plan = fast_kernels_.distinct;
      RuntimeCursor& rt = cursors_[plan.cursor.value()];
      const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::kFour;

      const auto step_cursor =
          [&]<typename CursorT>(CursorT& cursor) -> Result<std::optional<VmStep>> {
        constexpr bool kIsTable = std::is_same_v<CursorT, TableBtreeCursor>;
        const bool need_rowid = kIsTable && plan.value_source.kind == FastReadSourceKind::kRowId;
        bool check_current = false;
        while (true) {
          if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
            fast_stream_.Reset();
            return std::unexpected(
                VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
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
                  state_ = VmState::kDone;
                  return std::optional<VmStep>{VmStep::kDone};
                }
                check_current = true;
                continue;
              }
              ByteView interior_payload{};
              if (cursor.TryBorrowLocalPayload(interior_payload)) {
                const FastRecordScalar col =
                    ReadFastColumn(interior_payload, 0, false, plan.value_source, allow_format4);
                if (col.kind == FastRecordScalarKind::kInteger) {
                  if (col.integer_value != fast_stream_.last_distinct_val) {
                    fast_stream_.last_distinct_val = col.integer_value;
                    SqlValueAccess::SetInteger(registers_[plan.value_reg.value()],
                                               col.integer_value);
                    row_first_ = plan.value_reg.value();
                    row_count_ = 1U;
                    state_ = VmState::kRow;
                    return std::optional<VmStep>{VmStep::kRow};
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
            if (col.kind != FastRecordScalarKind::kInteger) {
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
              state_ = VmState::kRow;
              return std::optional<VmStep>{VmStep::kRow};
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
            state_ = VmState::kDone;
            return std::optional<VmStep>{VmStep::kDone};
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
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::kFour;

  switch (fast_kernels_.kind) {
    case FastKernelKind::kNone:
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};

    case FastKernelKind::kGlobalScanAggregate: {
      const GlobalScanAggregatePlan& plan = fast_kernels_.global_agg;
      RuntimeCursor& rt = cursors_[plan.cursor.value()];
      if (rt.row_state != RuntimeCursor::RowState::Ordinary) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
      }
      std::int64_t range_bound = 0;
      if (plan.has_range_check) {
        const SqlValue& kv = registers_[plan.range_key_reg.value()];
        if (kv.type() != SqlValueType::kInteger) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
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
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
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
          if (kIsTable && plan.read_cols[c].kind == FastReadSourceKind::kRowId) {
            need_rowid = true;
          }
        }
        const std::uint64_t insns_per_row = static_cast<std::uint64_t>(plan.next_pc) -
                                            static_cast<std::uint64_t>(plan.loop_pc) + 1U;
        std::array<FastRecordScalar, kMaxFastReadCols> decoded{};

        while (true) {
          if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
            commit_aggs();
            return std::unexpected(
                VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
          }
          BtreeLeafBatch batch{};
          if (!cursor.TryBorrowLeafBatch(batch)) {
            if constexpr (!kIsTable) {
              ByteView interior_payload{};
              if (cursor.TryBorrowLocalPayload(interior_payload)) {
                if (plan.has_range_check) {
                  const FastRecordScalar key0 =
                      TryReadInlineRecordField(interior_payload, 0U, allow_format4);
                  if (key0.kind != FastRecordScalarKind::kInteger) {
                    rt.ClearRecordCache();
                    commit_aggs();
                    return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
                  }
                  if (CheckInt64RangeEnded(key0.integer_value, range_bound, plan.range_descending,
                                           plan.range_mode)) {
                    rt.ClearRecordCache();
                    commit_aggs();
                    return FastKernelOutcome{
                        .kind = FastKernelOutcome::Kind::kJumpToPc,
                        .next_pc = plan.range_exit_pc,
                    };
                  }
                }
                bool row_ok = true;
                for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
                  decoded[c] =
                      ReadFastColumn(interior_payload, 0, false, plan.read_cols[c], allow_format4);
                  if (decoded[c].kind != FastRecordScalarKind::kInteger &&
                      decoded[c].kind != FastRecordScalarKind::kNull) {
                    row_ok = false;
                    break;
                  }
                }
                if (row_ok) {
                  for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
                    const auto& op = plan.aggs[a];
                    if (op.kind == BuiltinAggregateKind::kCount) {
                      if ((!op.has_argument ||
                           decoded[op.read_col_slot].kind != FastRecordScalarKind::kNull) &&
                          counts[a] == std::numeric_limits<std::int64_t>::max()) {
                        row_ok = false;
                        break;
                      }
                    } else if (op.kind == BuiltinAggregateKind::kSum ||
                               op.kind == BuiltinAggregateKind::kTotal ||
                               op.kind == BuiltinAggregateKind::kAverage) {
                      const FastRecordScalar& d = decoded[op.read_col_slot];
                      if (d.kind == FastRecordScalarKind::kInteger &&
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
                      case BuiltinAggregateKind::kCount:
                        if (!op.has_argument ||
                            decoded[op.read_col_slot].kind != FastRecordScalarKind::kNull) {
                          ++counts[a];
                        }
                        break;
                      case BuiltinAggregateKind::kSum:
                      case BuiltinAggregateKind::kTotal:
                      case BuiltinAggregateKind::kAverage: {
                        const FastRecordScalar& d = decoded[op.read_col_slot];
                        if (d.kind == FastRecordScalarKind::kInteger) {
                          ++counts[a];
                          vals[a] += d.integer_value;
                        }
                        break;
                      }
                      case BuiltinAggregateKind::kMinimum: {
                        const FastRecordScalar& d = decoded[op.read_col_slot];
                        if (d.kind == FastRecordScalarKind::kInteger &&
                            (!has_val[a] || d.integer_value < vals[a])) {
                          vals[a] = d.integer_value;
                          has_val[a] = true;
                        }
                        break;
                      }
                      case BuiltinAggregateKind::kMaximum: {
                        const FastRecordScalar& d = decoded[op.read_col_slot];
                        if (d.kind == FastRecordScalarKind::kInteger &&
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
                        .kind = FastKernelOutcome::Kind::kJumpToPc,
                        .next_pc = plan.next_pc + 1U,
                    };
                  }
                  continue;
                }
              }
            }
            commit_aggs();
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
          }
          if constexpr (!kIsTable) {
            if (!plan.has_range_check && plan.agg_count == 1U && plan.read_col_count == 1U &&
                plan.read_cols[0].kind == FastReadSourceKind::kRecordField &&
                plan.read_cols[0].record_field == 0U &&
                (plan.aggs[0].kind == BuiltinAggregateKind::kSum ||
                 plan.aggs[0].kind == BuiltinAggregateKind::kTotal)) {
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
                if (d.kind == FastRecordScalarKind::kInteger) [[likely]] {
                  const auto next_sum = CheckedAdd(sum_acc, d.integer_value);
                  if (!next_sum.has_value() || cnt_acc == std::numeric_limits<std::int64_t>::max())
                      [[unlikely]] {
                    fast_batch_ok = false;
                    fail_idx = idx;
                    break;
                  }
                  sum_acc = *next_sum;
                  ++cnt_acc;
                } else if (d.kind != FastRecordScalarKind::kNull) [[unlikely]] {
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
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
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
                    .kind = FastKernelOutcome::Kind::kJumpToPc,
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
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
            }
            if (plan.has_range_check) {
              const FastRecordScalar key0 = TryReadInlineRecordField(payload, 0U, allow_format4);
              if (key0.kind != FastRecordScalarKind::kInteger) {
                cursor.CommitLeafIndex(idx);
                rt.ClearRecordCache();
                commit_aggs();
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
              }
              if (CheckInt64RangeEnded(key0.integer_value, range_bound, plan.range_descending,
                                       plan.range_mode)) {
                cursor.CommitLeafIndex(idx);
                rt.ClearRecordCache();
                commit_aggs();
                return FastKernelOutcome{
                    .kind = FastKernelOutcome::Kind::kJumpToPc,
                    .next_pc = plan.range_exit_pc,
                };
              }
            }
            bool row_ok = true;
            for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
              decoded[c] = ReadFastColumn(payload, rid, kIsTable, plan.read_cols[c], allow_format4);
              if (decoded[c].kind != FastRecordScalarKind::kInteger &&
                  decoded[c].kind != FastRecordScalarKind::kNull) {
                row_ok = false;
                break;
              }
            }
            if (!row_ok) {
              cursor.CommitLeafIndex(idx);
              rt.ClearRecordCache();
              commit_aggs();
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
            }
            // Check potential int64 overflow BEFORE mutating accumulators for this row.
            for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
              const auto& op = plan.aggs[a];
              if (op.kind == BuiltinAggregateKind::kCount) {
                if ((!op.has_argument ||
                     decoded[op.read_col_slot].kind != FastRecordScalarKind::kNull) &&
                    counts[a] == std::numeric_limits<std::int64_t>::max()) {
                  row_ok = false;
                  break;
                }
              } else if (op.kind == BuiltinAggregateKind::kSum ||
                         op.kind == BuiltinAggregateKind::kTotal ||
                         op.kind == BuiltinAggregateKind::kAverage) {
                const FastRecordScalar& d = decoded[op.read_col_slot];
                if (d.kind == FastRecordScalarKind::kInteger) {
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
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
            }
            for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
              const auto& op = plan.aggs[a];
              active[a] = true;
              switch (op.kind) {
                case BuiltinAggregateKind::kCount:
                  if (!op.has_argument ||
                      decoded[op.read_col_slot].kind != FastRecordScalarKind::kNull) {
                    ++counts[a];
                  }
                  break;
                case BuiltinAggregateKind::kSum:
                case BuiltinAggregateKind::kTotal:
                case BuiltinAggregateKind::kAverage: {
                  const FastRecordScalar& d = decoded[op.read_col_slot];
                  if (d.kind == FastRecordScalarKind::kInteger) {
                    ++counts[a];
                    vals[a] += d.integer_value;
                  }
                  break;
                }
                case BuiltinAggregateKind::kMinimum: {
                  const FastRecordScalar& d = decoded[op.read_col_slot];
                  if (d.kind == FastRecordScalarKind::kInteger) {
                    if (!has_val[a] || d.integer_value < vals[a]) {
                      vals[a] = d.integer_value;
                      has_val[a] = true;
                    }
                  }
                  break;
                }
                case BuiltinAggregateKind::kMaximum: {
                  const FastRecordScalar& d = decoded[op.read_col_slot];
                  if (d.kind == FastRecordScalarKind::kInteger) {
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
                .kind = FastKernelOutcome::Kind::kJumpToPc,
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
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
    }

    case FastKernelKind::kScanTopNReject: {
      const ScanTopNRejectPlan& plan = fast_kernels_.top_n;
      RuntimeCursor& rt = cursors_[plan.cursor.value()];
      const auto& top_n_opt = top_ns_[plan.top_n.value()];
      if (rt.row_state != RuntimeCursor::RowState::Ordinary || !top_n_opt.has_value()) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
      }
      const auto threshold = top_n_opt->TryGetInt64RejectThreshold();
      if (!threshold.has_value()) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
      }
      const bool is_desc = threshold->descending;
      const std::int64_t worst_key = threshold->worst_key;

      const auto run_cursor = [&]<typename CursorT>(CursorT& cursor) -> Result<FastKernelOutcome> {
        constexpr bool kIsTable = std::is_same_v<CursorT, TableBtreeCursor>;
        const bool need_rowid = kIsTable && plan.key_source.kind == FastReadSourceKind::kRowId;
        const std::uint64_t insns_per_reject = plan.has_copy ? 4U : 3U;
        while (true) {
          if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
            return std::unexpected(
                VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
          }
          BtreeLeafBatch batch{};
          if (!cursor.TryBorrowLeafBatch(batch)) {
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
          }
          for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
            ByteView payload{};
            std::int64_t rid = 0;
            if (!batch.page->TryDecodeLeafLocalCell(idx, payload, need_rowid ? &rid : nullptr)) {
              cursor.CommitLeafIndex(idx);
              rt.ClearRecordCache();
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
            }
            const FastRecordScalar col =
                ReadFastColumn(payload, rid, kIsTable, plan.key_source, allow_format4);
            if (col.kind != FastRecordScalarKind::kInteger) {
              cursor.CommitLeafIndex(idx);
              rt.ClearRecordCache();
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
            }
            const bool better =
                is_desc ? (col.integer_value > worst_key) : (col.integer_value < worst_key);
            if (!better) {
              step_instruction_count += insns_per_reject;
              continue;
            }
            // Winner! Position cursor at this exact cell and let standard VM admit & insert.
            cursor.CommitLeafIndex(idx);
            rt.ClearRecordCache();
            rt.row_bytes = payload;
            rt.fast_rowid = rid;
            rt.fast_row_counter = fast_row_epoch_;
            rt.has_fast_local_row = true;
            rt.has_fast_rowid = kIsTable && need_rowid;
            rt.fast_columns_ready = false;
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
          }
          cursor.CommitLeafIndex(batch.cell_count - 1U);
          auto next = cursor.Next();
          if (!next.has_value()) {
            return std::unexpected(std::move(next.error()));
          }
          if (!*next) {
            rt.ClearRecordCache();
            return FastKernelOutcome{
                .kind = FastKernelOutcome::Kind::kJumpToPc,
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
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
    }

    case FastKernelKind::kSortedIntDistinct: {
      const SortedIntDistinctPlan& plan = fast_kernels_.distinct;
      RuntimeCursor& rt = cursors_[plan.cursor.value()];
      if (rt.row_state != RuntimeCursor::RowState::Ordinary) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                 .disable_fast_entry = true};
      }
      const auto start_cursor =
          [&]<typename CursorT>(CursorT& cursor) -> Result<FastKernelOutcome> {
        constexpr bool kIsTable = std::is_same_v<CursorT, TableBtreeCursor>;
        const bool need_rowid = kIsTable && plan.value_source.kind == FastReadSourceKind::kRowId;
        BtreeLeafBatch batch{};
        if (!cursor.TryBorrowLeafBatch(batch)) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                   .disable_fast_entry = true};
        }
        ByteView payload{};
        std::int64_t rid = 0;
        if (!batch.page->TryDecodeLeafLocalCell(batch.current_index, payload,
                                                need_rowid ? &rid : nullptr)) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                   .disable_fast_entry = true};
        }
        const FastRecordScalar col =
            ReadFastColumn(payload, rid, kIsTable, plan.value_source, allow_format4);
        if (col.kind != FastRecordScalarKind::kInteger) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                   .disable_fast_entry = true};
        }
        const bool had_prev =
            registers_[plan.has_prev_reg.value()].integer_value().value_or(0) != 0;
        const SqlValue& prev_val = registers_[plan.prev_reg.value()];
        if (had_prev && prev_val.type() != SqlValueType::kNull &&
            prev_val.type() != SqlValueType::kInteger) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                   .disable_fast_entry = true};
        }
        if (had_prev && prev_val.type() == SqlValueType::kInteger &&
            SqlValueAccess::Integer(prev_val) == col.integer_value) {
          fast_stream_.kind = FastStreamKind::kSortedIntDistinct;
          fast_stream_.last_distinct_val = col.integer_value;
          fast_stream_.has_last_distinct = true;
          auto next_distinct = TryStepFastStream();
          if (!next_distinct.has_value()) {
            return std::unexpected(std::move(next_distinct.error()));
          }
          if (next_distinct->has_value()) {
            step_instruction_count += 5U;
            return FastKernelOutcome{
                .kind = FastKernelOutcome::Kind::kReturnStep,
                .step = **next_distinct,
            };
          }
          return FastKernelOutcome{
              .kind = FastKernelOutcome::Kind::kJumpToPc,
              .next_pc = program_counter_,
              .disable_fast_entry = true,
          };
        }
        fast_stream_.kind = FastStreamKind::kSortedIntDistinct;
        fast_stream_.last_distinct_val = col.integer_value;
        fast_stream_.has_last_distinct = true;
        SqlValueAccess::SetInteger(registers_[plan.value_reg.value()], col.integer_value);
        row_first_ = plan.value_reg.value();
        row_count_ = 1U;
        state_ = VmState::kRow;
        step_instruction_count += 5U;
        return FastKernelOutcome{
            .kind = FastKernelOutcome::Kind::kReturnStep,
            .step = VmStep::kRow,
        };
      };
      if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
        return start_cursor(*idx);
      }
      if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
        return start_cursor(*tbl);
      }
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                               .disable_fast_entry = true};
    }

    case FastKernelKind::kHashGroupBy: {
      const HashGroupByPlan& plan = fast_kernels_.hash_group;
      RuntimeCursor& rt = cursors_[plan.cursor.value()];
      if (rt.row_state != RuntimeCursor::RowState::Ordinary) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                 .disable_fast_entry = true};
      }
      if (statement_temporary_storage_.has_value() &&
          statement_temporary_storage_->file_spill_enabled() &&
          statement_temporary_storage_->memory_budget().value() < 262144U) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                 .disable_fast_entry = true};
      }

      struct InlineAgg {
        std::int64_t count = 0;
        std::int64_t value = 0;
        bool has_value = false;
      };
      struct HashSlot {
        std::int64_t key = 0;
        std::uint64_t hash = 0U;
        std::uint32_t text_off = 0U;
        std::uint32_t text_len = 0U;
        bool occupied = false;
        std::array<InlineAgg, kMaxFastAggregates> aggs{};
      };
      enum class GroupKeyMode : std::uint8_t { kUnset = 0, kInteger = 1, kText = 2 };
      const auto hash_text = [](std::string_view s) noexcept -> std::uint64_t {
        if (s.size() <= 8U) {
          std::uint64_t v = 0U;
          if (!s.empty()) {
            std::memcpy(&v, s.data(), s.size());
          }
          v ^= static_cast<std::uint64_t>(s.size()) << 56U;
          v ^= v >> 30U;
          v *= 0xbf58476d1ce4e5b9ULL;
          v ^= v >> 27U;
          return v;
        }
        std::uint64_t h = 14695981039346656037ULL ^ s.size();
        for (const char ch : s) {
          h ^= static_cast<unsigned char>(ch);
          h *= 1099511628211ULL;
        }
        h ^= h >> 30U;
        h *= 0xbf58476d1ce4e5b9ULL;
        return h;
      };

      const auto run_cursor = [&]<typename CursorT>(CursorT& cursor) -> Result<FastKernelOutcome> {
        constexpr bool kIsTable = std::is_same_v<CursorT, TableBtreeCursor>;
        bool need_rowid = kIsTable && plan.key_source.kind == FastReadSourceKind::kRowId;
        for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
          if (kIsTable && plan.read_cols[c].kind == FastReadSourceKind::kRowId) {
            need_rowid = true;
          }
        }

        const auto abort_to_fallback = [&]() -> Result<FastKernelOutcome> {
          auto rewound = cursor.First();
          if (!rewound.has_value()) {
            return std::unexpected(std::move(rewound.error()));
          }
          rt.ClearRecordCache();
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                   .disable_fast_entry = true};
        };

        std::vector<HashSlot> table;
        std::string text_arena;
        GroupKeyMode key_mode = GroupKeyMode::kUnset;
        constexpr std::size_t kMaxGroupTextArenaBytes = std::size_t{4} * 1024U * 1024U;
        std::size_t group_count = 0U;
        try {
          table.resize(512U);
        } catch (const std::bad_alloc&) {
          return abort_to_fallback();
        }
        std::size_t mask = table.size() - 1U;

        const auto grow_table = [&]() -> bool {
          if (group_count >= kMaxFastHashGroups || table.size() >= (kMaxFastHashGroups * 2U)) {
            return false;
          }
          try {
            std::vector<HashSlot> grown(table.size() * 2U);
            const std::size_t new_mask = grown.size() - 1U;
            for (const HashSlot& old : table) {
              if (!old.occupied) {
                continue;
              }
              std::size_t s = static_cast<std::size_t>(old.hash) & new_mask;
              while (grown[s].occupied) {
                s = (s + 1U) & new_mask;
              }
              grown[s] = old;
            }
            table.swap(grown);
            mask = new_mask;
            return true;
          } catch (const std::bad_alloc&) {
            return false;
          }
        };

        std::array<FastRecordScalar, kMaxFastReadCols> decoded{};
        while (true) {
          if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
            return std::unexpected(
                VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
          }
          BtreeLeafBatch batch{};
          if (!cursor.TryBorrowLeafBatch(batch)) {
            return abort_to_fallback();
          }
          for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
            ByteView payload{};
            std::int64_t rid = 0;
            if (!batch.page->TryDecodeLeafLocalCell(idx, payload, need_rowid ? &rid : nullptr)) {
              return abort_to_fallback();
            }
            const FastRecordScalar key_raw =
                ReadFastColumn(payload, rid, kIsTable, plan.key_source, allow_format4);
            std::size_t slot_idx = 0U;
            if (key_raw.kind == FastRecordScalarKind::kInteger) {
              if (key_mode == GroupKeyMode::kText) {
                return abort_to_fallback();
              }
              key_mode = GroupKeyMode::kInteger;
              std::int64_t gkey = key_raw.integer_value;
              if (plan.has_key_binary &&
                  !ApplyFastIntBinaryOp(plan.key_binary_op, gkey, plan.key_binary_const, gkey)) {
                return abort_to_fallback();
              }
              const std::uint64_t h =
                  (std::bit_cast<std::uint64_t>(gkey) * 11400714819323198485ULL) >> 32U;
              std::size_t s = static_cast<std::size_t>(h) & mask;
              while (table[s].occupied && table[s].key != gkey) {
                s = (s + 1U) & mask;
              }
              if (!table[s].occupied) {
                if ((group_count + 1U) * 2U > table.size()) {
                  if (!grow_table()) {
                    return abort_to_fallback();
                  }
                  s = static_cast<std::size_t>(h) & mask;
                  while (table[s].occupied) {
                    s = (s + 1U) & mask;
                  }
                }
                table[s].occupied = true;
                table[s].key = gkey;
                table[s].hash = h;
                ++group_count;
              }
              slot_idx = s;
            } else if (key_raw.kind == FastRecordScalarKind::kText && !plan.has_key_binary) {
              if (key_mode == GroupKeyMode::kInteger ||
                  key_raw.bytes_value.size() > limits_.maximum_value_bytes) {
                return abort_to_fallback();
              }
              key_mode = GroupKeyMode::kText;
              const std::string_view sv{reinterpret_cast<const char*>(key_raw.bytes_value.data()),
                                        key_raw.bytes_value.size()};
              const std::uint64_t h = hash_text(sv);
              std::size_t s = static_cast<std::size_t>(h) & mask;
              const char* const adata = text_arena.data();
              while (table[s].occupied &&
                     (table[s].hash != h || table[s].text_len != sv.size() ||
                      (!sv.empty() &&
                       std::memcmp(adata + table[s].text_off, sv.data(), sv.size()) != 0))) {
                s = (s + 1U) & mask;
              }
              if (!table[s].occupied) {
                if (sv.size() > kMaxGroupTextArenaBytes - text_arena.size()) {
                  return abort_to_fallback();
                }
                if ((group_count + 1U) * 2U > table.size()) {
                  if (!grow_table()) {
                    return abort_to_fallback();
                  }
                  s = static_cast<std::size_t>(h) & mask;
                  while (table[s].occupied) {
                    s = (s + 1U) & mask;
                  }
                }
                const auto off = static_cast<std::uint32_t>(text_arena.size());
                try {
                  text_arena.append(sv.data(), sv.size());
                } catch (const std::bad_alloc&) {
                  return abort_to_fallback();
                }
                table[s].occupied = true;
                table[s].hash = h;
                table[s].text_off = off;
                table[s].text_len = static_cast<std::uint32_t>(sv.size());
                ++group_count;
              }
              slot_idx = s;
            } else {
              return abort_to_fallback();
            }
            for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
              if (plan.read_cols[c].kind == plan.key_source.kind &&
                  plan.read_cols[c].record_field == plan.key_source.record_field) {
                decoded[c] = key_raw;
              } else {
                decoded[c] =
                    ReadFastColumn(payload, rid, kIsTable, plan.read_cols[c], allow_format4);
                if (decoded[c].kind != FastRecordScalarKind::kInteger &&
                    decoded[c].kind != FastRecordScalarKind::kNull &&
                    decoded[c].kind != FastRecordScalarKind::kMissing) {
                  return abort_to_fallback();
                }
              }
            }
            HashSlot& slot = table[slot_idx];
            for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
              const auto& op = plan.aggs[a];
              InlineAgg& agg = slot.aggs[a];
              switch (op.kind) {
                case BuiltinAggregateKind::kCount:
                  if (!op.has_argument ||
                      (decoded[op.read_col_slot].kind != FastRecordScalarKind::kNull &&
                       decoded[op.read_col_slot].kind != FastRecordScalarKind::kMissing)) {
                    ++agg.count;
                  }
                  break;
                case BuiltinAggregateKind::kSum:
                case BuiltinAggregateKind::kTotal:
                case BuiltinAggregateKind::kAverage: {
                  const FastRecordScalar& d = decoded[op.read_col_slot];
                  if (d.kind == FastRecordScalarKind::kInteger) {
                    const auto next_val = CheckedAdd(agg.value, d.integer_value);
                    if (!next_val.has_value()) {
                      return abort_to_fallback();
                    }
                    ++agg.count;
                    agg.value = *next_val;
                  } else if (d.kind != FastRecordScalarKind::kNull &&
                             d.kind != FastRecordScalarKind::kMissing) {
                    return abort_to_fallback();
                  }
                  break;
                }
                case BuiltinAggregateKind::kMinimum: {
                  const FastRecordScalar& d = decoded[op.read_col_slot];
                  if (d.kind == FastRecordScalarKind::kInteger) {
                    if (!agg.has_value || d.integer_value < agg.value) {
                      agg.value = d.integer_value;
                      agg.has_value = true;
                    }
                  } else if (d.kind != FastRecordScalarKind::kNull &&
                             d.kind != FastRecordScalarKind::kMissing) {
                    return abort_to_fallback();
                  }
                  break;
                }
                case BuiltinAggregateKind::kMaximum: {
                  const FastRecordScalar& d = decoded[op.read_col_slot];
                  if (d.kind == FastRecordScalarKind::kInteger) {
                    if (!agg.has_value || d.integer_value > agg.value) {
                      agg.value = d.integer_value;
                      agg.has_value = true;
                    }
                  } else if (d.kind != FastRecordScalarKind::kNull &&
                             d.kind != FastRecordScalarKind::kMissing) {
                    return abort_to_fallback();
                  }
                  break;
                }
                default:
                  return abort_to_fallback();
              }
            }
            step_instruction_count += 6U;
          }
          cursor.CommitLeafIndex(batch.cell_count - 1U);
          auto next = cursor.Next();
          if (!next.has_value()) {
            return std::unexpected(std::move(next.error()));
          }
          if (!*next) {
            break;
          }
        }

        // Collect & sort the G groups by group key (exact SQLite deterministic order!).
        std::vector<const HashSlot*> sorted_groups;
        try {
          sorted_groups.reserve(group_count);
          for (const HashSlot& slot : table) {
            if (slot.occupied) {
              sorted_groups.push_back(&slot);
            }
          }
          if (key_mode == GroupKeyMode::kText) {
            const char* const adata = text_arena.data();
            const bool kdesc = plan.key_descending;
            std::ranges::sort(sorted_groups,
                              [adata, kdesc](const HashSlot* a, const HashSlot* b) noexcept {
                                const std::string_view sa{adata + a->text_off, a->text_len};
                                const std::string_view sb{adata + b->text_off, b->text_len};
                                return kdesc ? (sa > sb) : (sa < sb);
                              });
          } else if (plan.key_descending) {
            std::ranges::sort(sorted_groups,
                              [](const HashSlot* a, const HashSlot* b) { return a->key > b->key; });
          } else {
            std::ranges::sort(sorted_groups,
                              [](const HashSlot* a, const HashSlot* b) { return a->key < b->key; });
          }
          fast_stream_.group_rows.clear();
          fast_stream_.group_text_arena = std::move(text_arena);
          fast_stream_.group_rows.reserve(sorted_groups.size());
          for (const HashSlot* slot : sorted_groups) {
            FastGroupRow out_row{};
            for (std::uint8_t o = 0U; o < plan.output_count; ++o) {
              const FastGroupOutputTerm& term = plan.outputs[o];
              if (term.source == FastGroupOutputSource::kGroupKey) {
                if (key_mode == GroupKeyMode::kText) {
                  out_row.values[o] = FastGroupValue{
                      .kind = FastGroupValue::Kind::kTextSlice,
                      .text_off = slot->text_off,
                      .text_len = slot->text_len,
                  };
                } else {
                  out_row.values[o] = FastGroupValue{
                      .kind = FastGroupValue::Kind::kInteger,
                      .integer = slot->key,
                  };
                }
              } else {
                const auto& op = plan.aggs[term.agg_slot];
                const InlineAgg& agg = slot->aggs[term.agg_slot];
                switch (op.kind) {
                  case BuiltinAggregateKind::kCount:
                    out_row.values[o] = FastGroupValue{
                        .kind = FastGroupValue::Kind::kInteger,
                        .integer = agg.count,
                    };
                    break;
                  case BuiltinAggregateKind::kSum:
                    if (agg.count == 0) {
                      out_row.values[o] = FastGroupValue{.kind = FastGroupValue::Kind::kNull};
                    } else {
                      out_row.values[o] = FastGroupValue{
                          .kind = FastGroupValue::Kind::kInteger,
                          .integer = agg.value,
                      };
                    }
                    break;
                  case BuiltinAggregateKind::kTotal:
                    out_row.values[o] = FastGroupValue{
                        .kind = FastGroupValue::Kind::kReal,
                        .real = agg.count == 0 ? 0.0 : static_cast<double>(agg.value),
                    };
                    break;
                  case BuiltinAggregateKind::kAverage:
                    if (agg.count == 0) {
                      out_row.values[o] = FastGroupValue{.kind = FastGroupValue::Kind::kNull};
                    } else {
                      out_row.values[o] = FastGroupValue{
                          .kind = FastGroupValue::Kind::kReal,
                          .real = static_cast<double>(agg.value) / static_cast<double>(agg.count),
                      };
                    }
                    break;
                  case BuiltinAggregateKind::kMinimum:
                  case BuiltinAggregateKind::kMaximum:
                    if (!agg.has_value) {
                      out_row.values[o] = FastGroupValue{.kind = FastGroupValue::Kind::kNull};
                    } else {
                      out_row.values[o] = FastGroupValue{
                          .kind = FastGroupValue::Kind::kInteger,
                          .integer = agg.value,
                      };
                    }
                    break;
                  default:
                    out_row.values[o] = FastGroupValue{.kind = FastGroupValue::Kind::kNull};
                    break;
                }
              }
            }
            fast_stream_.group_rows.push_back(out_row);
          }
        } catch (const std::bad_alloc&) {
          fast_stream_.Reset();
          return abort_to_fallback();
        }

        // Release cursor/sorter/aggregates cleanly now that all groups are materialized.
        rt.ClearRecordCache();
        rt.column_cache.bytes.reset();
        rt.ReleaseStorageToReusePool();
        sorters_[plan.sorter.value()].reset();
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          aggregates_[plan.aggs[a].aggregate_index].state.reset();
        }
        fast_stream_.kind = FastStreamKind::kGroupRows;
        fast_stream_.index = 0U;
        auto first_row = TryStepFastStream();
        if (!first_row.has_value()) {
          return std::unexpected(std::move(first_row.error()));
        }
        if (!first_row->has_value()) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                   .disable_fast_entry = true};
        }
        return FastKernelOutcome{
            .kind = FastKernelOutcome::Kind::kReturnStep,
            .step = **first_row,
        };
      };

      if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
        return run_cursor(*tbl);
      }
      if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
        return run_cursor(*idx);
      }
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                               .disable_fast_entry = true};
    }

    case FastKernelKind::kIntUnion: {
      const IntUnionPlan& plan = fast_kernels_.int_union;
      if (database_ == nullptr) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                 .disable_fast_entry = true};
      }
      if (temporary_storage_ != nullptr) {
        auto storage = EnsureStatementTemporaryStorage();
        if (!storage.has_value()) {
          return std::unexpected(std::move(storage.error()));
        }
        if ((*storage)->file_spill_enabled() &&
            (*storage)->memory_budget().value() < std::size_t{4} * 1024U * 1024U) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                   .disable_fast_entry = true};
        }
      }

      fast_stream_.int_rows.clear();
      bool fallback = false;

      const auto scan_branch = [&](const UnionBranchScan& branch) -> Result<bool> {
        const ReadCursorDescriptor& cdesc = program_->cursor(branch.cursor);
        if (cdesc.storage == CursorStorageKind::kRowIdTable) {
          auto opened = TableBtreeCursor::Open(*database_, PageNumber(cdesc.root_page.value()));
          if (!opened.has_value()) {
            return std::unexpected(std::move(opened.error()));
          }
          return ScanBranchInts(*opened, branch, allow_format4, interrupt_flag_,
                                fast_stream_.int_rows, fallback);
        }
        if (cdesc.storage == CursorStorageKind::kIndex) {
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
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                   .disable_fast_entry = true};
        }
        auto right_res = scan_branch(plan.right);
        if (!right_res.has_value()) {
          fast_stream_.Reset();
          return std::unexpected(std::move(right_res.error()));
        }
        if (fallback) {
          fast_stream_.Reset();
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                   .disable_fast_entry = true};
        }
        if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
          fast_stream_.Reset();
          return std::unexpected(VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
        }
        RadixSortInt64(fast_stream_.int_rows, fast_stream_.radix_scratch, plan.descending);
        const auto new_end = std::ranges::unique(fast_stream_.int_rows);
        fast_stream_.int_rows.erase(new_end.begin(), new_end.end());
      } catch (const std::bad_alloc&) {
        fast_stream_.Reset();
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                 .disable_fast_entry = true};
      }

      step_instruction_count += static_cast<std::uint64_t>(fast_stream_.int_rows.size()) * 2U + 8U;
      fast_stream_.kind = FastStreamKind::kIntVector;
      fast_stream_.index = 0U;
      auto first_row = TryStepFastStream();
      if (!first_row.has_value()) {
        return std::unexpected(std::move(first_row.error()));
      }
      if (!first_row->has_value()) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                 .disable_fast_entry = true};
      }
      return FastKernelOutcome{
          .kind = FastKernelOutcome::Kind::kReturnStep,
          .step = **first_row,
      };
    }
    case FastKernelKind::kPeekTablePointLookup:
    case FastKernelKind::kPeekIndexPointLookup:
    case FastKernelKind::kPeekIndexRangeTableAgg:
    case FastKernelKind::kPeekIndexNestedLoopJoinAgg:
      return TryRunPointAndJoinKernel(step_instruction_count);
    case FastKernelKind::kFastBulkIntIndexBuild:
      return TryRunBulkIntIndexBuild(step_instruction_count);
    case FastKernelKind::kFastFilteredScanAgg:
    case FastKernelKind::kFastHashJoinAgg:
    case FastKernelKind::kFastWindowQuery:
      return TryRunJoinFilterWindowKernel(step_instruction_count);
    case FastKernelKind::kFastTablePointInsert:
    case FastKernelKind::kFastTablePointUpdate:
    case FastKernelKind::kPeekCompositeIndexRangeAgg:
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
  }
  return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
}

}  // namespace modern_sqlite
