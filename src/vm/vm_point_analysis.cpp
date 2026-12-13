#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>

#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "vm_internal.hpp"
#include "vm_kernel_helpers.hpp"
#include "vm_scan_kernels.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::EndsWithCloseAndHalt;
using vm_detail::FastGlobalAggOp;
using vm_detail::FastKernelKind;
using vm_detail::FastReadColumn;
using vm_detail::FindOrAddReadCol;
using vm_detail::IsFastBuiltinAggregate;
using vm_detail::IsIntPreservingAffinity;
using vm_detail::IsSupportedIntBinaryOp;
using vm_detail::JoinAggTerm;
using vm_detail::kMaxFastAggregates;
using vm_detail::kMaxFastReadCols;
using vm_detail::PeekIndexNestedLoopJoinAggPlan;
using vm_detail::PeekIndexPointLookupPlan;
using vm_detail::PeekIndexRangeTableAggPlan;
using vm_detail::PeekTablePointLookupPlan;
using vm_detail::RuntimeAggregate;
using vm_detail::VmFastKernelPlan;

constexpr std::uint32_t kMaxInlineFieldIndex = 7U;
constexpr std::size_t kMaxTrackedJoinRegs = 64U;

[[nodiscard]] inline std::optional<FastReadColumn> TryDecodeReadSource(
    const BytecodeProgram& program, CursorId cursor, const Instruction& ins,
    RegisterId& out_reg) noexcept {
  return vm_detail::TryDecodeReadSource(program, cursor, ins, out_reg, kMaxInlineFieldIndex);
}

[[nodiscard]] bool TryAnalyzePeekTablePointLookup(const BytecodeProgram& program,
                                                  VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.data() == nullptr || insns.size() < 6U || !program.write_cursors().empty()) {
    return false;
  }
  const auto* open = InstructionAs<OpenReadCursorInstruction>(&insns[0]);
  const auto* load_param = InstructionAs<LoadParameterInstruction>(&insns[1]);
  const auto* seek = InstructionAs<SeekRowIdInstruction>(&insns[2]);
  if (open == nullptr || load_param == nullptr || seek == nullptr) {
    return false;
  }
  if (program.cursor(open->cursor).storage != CursorStorageKind::RowIdTable) {
    return false;
  }
  if (seek->cursor != open->cursor || seek->mode != RowIdSeekMode::Equal ||
      seek->key != load_param->output ||
      !EndsWithCloseAndHalt(insns, seek->missing_target.value())) {
    return false;
  }
  PeekTablePointLookupPlan plan{};
  plan.cursor = open->cursor;
  plan.param = load_param->parameter;

  struct ReadEntry {
    RegisterId reg{0};
    FastReadColumn col{};
    bool real_affinity = false;
  };
  std::size_t pos = 3U;
  std::array<ReadEntry, kMaxFastReadCols> reads{};
  std::uint8_t read_count = 0U;
  while (pos < insns.size()) {
    if (const auto* ra = InstructionAs<RealAffinityInstruction>(&insns[pos]);
        ra != nullptr && ra->input == ra->output) {
      bool matched = false;
      for (std::uint8_t i = 0U; i < read_count; ++i) {
        if (reads[i].reg == ra->input) {
          reads[i].real_affinity = true;
          matched = true;
          break;
        }
      }
      if (!matched) {
        break;
      }
      ++pos;
      continue;
    }
    RegisterId out_reg{0};
    const auto src = TryDecodeReadSource(program, open->cursor, insns[pos], out_reg);
    if (!src.has_value()) {
      break;
    }
    if (read_count >= kMaxFastReadCols) {
      return false;
    }
    reads[read_count++] = ReadEntry{.reg = out_reg, .col = *src, .real_affinity = false};
    ++pos;
  }
  if (read_count == 0U || pos >= insns.size()) {
    return false;
  }
  const auto* rr = InstructionAs<ResultRowInstruction>(&insns[pos]);
  if (rr == nullptr || rr->count != read_count || !EndsWithCloseAndHalt(insns, pos + 1U)) {
    return false;
  }
  plan.result_first = rr->first;
  plan.output_count = read_count;
  std::array<bool, kMaxFastReadCols> filled{};
  for (std::uint8_t i = 0U; i < read_count; ++i) {
    const std::uint32_t reg_val = reads[i].reg.value();
    if (reg_val < rr->first.value() || reg_val >= rr->first.value() + read_count) {
      return false;
    }
    const std::uint32_t slot = reg_val - rr->first.value();
    if (filled[slot]) {
      return false;
    }
    filled[slot] = true;
    plan.output_cols[slot] = reads[i].col;
    if (reads[i].real_affinity) {
      plan.real_affinity_mask |= static_cast<std::uint8_t>(1U << slot);
    }
  }
  out.kind = FastKernelKind::PeekTablePointLookup;
  out.entry_pc = 0U;
  out.peek_table_point = plan;
  return true;
}

[[nodiscard]] bool TryAnalyzePeekIndexPointLookup(const BytecodeProgram& program,
                                                  VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.data() == nullptr || insns.size() < 10U || !program.write_cursors().empty()) {
    return false;
  }
  const auto* load_param = InstructionAs<LoadParameterInstruction>(&insns[0]);
  const auto* jump_null = InstructionAs<JumpIfInstruction>(&insns[1]);
  if (load_param == nullptr || jump_null == nullptr ||
      jump_null->condition != JumpCondition::IfNull || jump_null->input != load_param->output ||
      !EndsWithCloseAndHalt(insns, jump_null->target.value())) {
    return false;
  }
  std::size_t pos = 2U;
  RegisterId key_reg = load_param->output;
  TypeAffinity affinity = TypeAffinity::None;
  if (const auto* cp = InstructionAs<CopyInstruction>(&insns[pos]);
      cp != nullptr && cp->input == key_reg) {
    key_reg = cp->output;
    ++pos;
  }
  if (pos < insns.size()) {
    if (const auto* aff = InstructionAs<ApplyAffinityInstruction>(&insns[pos]);
        aff != nullptr && aff->input == key_reg && aff->output == key_reg) {
      if (!IsIntPreservingAffinity(aff->affinity) && aff->affinity != TypeAffinity::Text) {
        return false;
      }
      affinity = aff->affinity;
      ++pos;
    }
  }
  if (pos + 4U >= insns.size()) {
    return false;
  }
  const auto* open_idx = InstructionAs<OpenReadCursorInstruction>(&insns[pos]);
  if (open_idx == nullptr) {
    return false;
  }
  const ReadCursorDescriptor& idx_desc = program.cursor(open_idx->cursor);
  if (idx_desc.storage != CursorStorageKind::Index || idx_desc.index_columns.empty()) {
    return false;
  }
  ++pos;
  const auto* seek_idx = InstructionAs<SeekIndexInstruction>(&insns[pos]);
  if (seek_idx == nullptr || seek_idx->cursor != open_idx->cursor ||
      seek_idx->mode != IndexSeekMode::GreaterOrEqual || seek_idx->key_count != 1U ||
      seek_idx->first_key != key_reg ||
      !EndsWithCloseAndHalt(insns, seek_idx->missing_target.value())) {
    return false;
  }
  ++pos;
  const std::size_t first_check_pc = pos;
  const auto* check1 = InstructionAs<CheckIndexRangeInstruction>(&insns[pos]);
  if (check1 == nullptr || check1->cursor != open_idx->cursor ||
      check1->mode != IndexRangeEndMode::Inclusive || check1->key_count != 1U ||
      check1->first_key != key_reg || !EndsWithCloseAndHalt(insns, check1->end_target.value())) {
    return false;
  }
  ++pos;

  PeekIndexPointLookupPlan plan{};
  plan.index_cursor = open_idx->cursor;
  plan.param = load_param->parameter;
  plan.affinity = affinity;
  plan.index_descending = idx_desc.index_columns[0].order == BytecodeSortOrder::Descending;
  plan.key_collation_is_binary =
      program.symbol(idx_desc.index_columns[0].collation) == BinaryCollation().name();
  if (affinity == TypeAffinity::Text && !plan.key_collation_is_binary) {
    return false;
  }

  std::size_t loop_target_pc = first_check_pc;
  // Detect non-covering index-to-table lookup prologue:
  //   read_field idx -> r_rid
  //   open_read tbl
  //   seek_table_rowid tbl, r_rid
  //   jump -> body_pc
  //   check_index_range idx end->halt
  //   read_field idx -> r_rid
  //   seek_table_rowid tbl, r_rid
  // body_pc: ...
  if (pos + 7U < insns.size()) {
    const auto* rf_rid1 = InstructionAs<ReadFieldInstruction>(&insns[pos]);
    const auto* open_tbl = InstructionAs<OpenReadCursorInstruction>(&insns[pos + 1U]);
    const auto* seek_tbl1 = InstructionAs<SeekTableRowIdInstruction>(&insns[pos + 2U]);
    const auto* jmp_body = InstructionAs<JumpInstruction>(&insns[pos + 3U]);
    const auto* check2 = InstructionAs<CheckIndexRangeInstruction>(&insns[pos + 4U]);
    const auto* rf_rid2 = InstructionAs<ReadFieldInstruction>(&insns[pos + 5U]);
    const auto* seek_tbl2 = InstructionAs<SeekTableRowIdInstruction>(&insns[pos + 6U]);
    if (rf_rid1 != nullptr && open_tbl != nullptr && seek_tbl1 != nullptr && jmp_body != nullptr &&
        check2 != nullptr && rf_rid2 != nullptr && seek_tbl2 != nullptr &&
        rf_rid1->cursor == open_idx->cursor && !rf_rid1->missing_value_affinity.has_value() &&
        rf_rid1->field.value() < idx_desc.fields.size() && open_tbl->cursor != open_idx->cursor &&
        program.cursor(open_tbl->cursor).storage == CursorStorageKind::RowIdTable &&
        seek_tbl1->cursor == open_tbl->cursor && seek_tbl1->key == rf_rid1->output &&
        jmp_body->target.value() == pos + 7U && check2->cursor == open_idx->cursor &&
        check2->mode == IndexRangeEndMode::Inclusive && check2->key_count == 1U &&
        check2->first_key == key_reg && EndsWithCloseAndHalt(insns, check2->end_target.value()) &&
        rf_rid2->cursor == open_idx->cursor && !rf_rid2->missing_value_affinity.has_value() &&
        rf_rid2->field == rf_rid1->field && seek_tbl2->cursor == open_tbl->cursor &&
        seek_tbl2->key == rf_rid2->output) {
      const CursorFieldSource& rid_src = idx_desc.fields[rf_rid1->field.value()];
      if (rid_src.kind != CursorFieldSourceKind::RecordField ||
          rid_src.record_field > kMaxInlineFieldIndex ||
          rid_src.missing_value_kind != MissingFieldValueKind::Null) {
        return false;
      }
      plan.has_table_cursor = true;
      plan.table_cursor = open_tbl->cursor;
      plan.index_rowid_field = rid_src.record_field;
      loop_target_pc = pos + 4U;
      pos += 7U;
    }
  }

  struct IndexReadEntry {
    RegisterId reg{0};
    FastReadColumn col{};
    bool from_index = false;
    bool real_affinity = false;
  };
  std::array<IndexReadEntry, kMaxFastReadCols> reads{};
  std::uint8_t read_count = 0U;
  while (pos < insns.size()) {
    if (const auto* ra = InstructionAs<RealAffinityInstruction>(&insns[pos]);
        ra != nullptr && ra->input == ra->output) {
      bool matched = false;
      for (std::uint8_t i = 0U; i < read_count; ++i) {
        if (reads[i].reg == ra->input) {
          reads[i].real_affinity = true;
          matched = true;
          break;
        }
      }
      if (!matched) {
        break;
      }
      ++pos;
      continue;
    }
    RegisterId out_reg{0};
    bool from_index = false;
    std::optional<FastReadColumn> src;
    if (plan.has_table_cursor) {
      src = TryDecodeReadSource(program, plan.table_cursor, insns[pos], out_reg);
    }
    if (!src.has_value()) {
      src = TryDecodeReadSource(program, plan.index_cursor, insns[pos], out_reg);
      from_index = true;
    }
    if (!src.has_value()) {
      break;
    }
    if (read_count >= kMaxFastReadCols) {
      return false;
    }
    reads[read_count++] = IndexReadEntry{
        .reg = out_reg,
        .col = *src,
        .from_index = from_index,
        .real_affinity = false,
    };
    ++pos;
  }
  if (read_count == 0U || pos + 2U >= insns.size()) {
    return false;
  }
  const auto* rr = InstructionAs<ResultRowInstruction>(&insns[pos]);
  const auto* nxt = InstructionAs<NextInstruction>(&insns[pos + 1U]);
  if (rr == nullptr || nxt == nullptr || rr->count != read_count ||
      nxt->cursor != plan.index_cursor || nxt->next_target.value() != loop_target_pc ||
      !EndsWithCloseAndHalt(insns, pos + 2U)) {
    return false;
  }
  plan.result_first = rr->first;
  plan.output_count = read_count;
  std::array<bool, kMaxFastReadCols> filled{};
  for (std::uint8_t i = 0U; i < read_count; ++i) {
    const std::uint32_t reg_val = reads[i].reg.value();
    if (reg_val < rr->first.value() || reg_val >= rr->first.value() + read_count) {
      return false;
    }
    const std::uint32_t slot = reg_val - rr->first.value();
    if (filled[slot]) {
      return false;
    }
    filled[slot] = true;
    plan.output_cols[slot] = reads[i].col;
    plan.output_from_index[slot] = reads[i].from_index;
    if (reads[i].real_affinity) {
      plan.real_affinity_mask |= static_cast<std::uint8_t>(1U << slot);
    }
  }
  out.kind = FastKernelKind::PeekIndexPointLookup;
  out.entry_pc = 0U;
  out.peek_index_point = plan;
  return true;
}

[[nodiscard]] bool TryAnalyzePeekIndexRangeTableAgg(const BytecodeProgram& program,
                                                    std::span<const RuntimeAggregate> aggregates,
                                                    VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (!program.write_cursors().empty()) {
    return false;
  }
  for (std::size_t next_idx = 0U; next_idx < insns.size(); ++next_idx) {
    const auto* next = InstructionAs<NextInstruction>(&insns[next_idx]);
    if (next == nullptr) {
      continue;
    }
    const std::uint32_t loop_pc = next->next_target.value();
    if (loop_pc + 4U > next_idx) {
      continue;
    }
    const ReadCursorDescriptor& idx_desc = program.cursor(next->cursor);
    if (idx_desc.storage != CursorStorageKind::Index || idx_desc.index_columns.empty()) {
      continue;
    }
    const auto* rng = InstructionAs<CheckIndexRangeInstruction>(&insns[loop_pc]);
    const auto* rf_rid = InstructionAs<ReadFieldInstruction>(&insns[loop_pc + 1U]);
    const auto* seek_tbl = InstructionAs<SeekTableRowIdInstruction>(&insns[loop_pc + 2U]);
    if (rng == nullptr || rf_rid == nullptr || seek_tbl == nullptr) {
      continue;
    }
    if (rng->cursor != next->cursor || (rng->key_count != 1U && rng->key_count != 2U) ||
        idx_desc.index_columns.size() < rng->key_count || rf_rid->cursor != next->cursor ||
        rf_rid->missing_value_affinity.has_value() ||
        rf_rid->field.value() >= idx_desc.fields.size() || seek_tbl->cursor == next->cursor ||
        program.cursor(seek_tbl->cursor).storage != CursorStorageKind::RowIdTable ||
        seek_tbl->key != rf_rid->output) {
      continue;
    }
    const CursorFieldSource& rid_src = idx_desc.fields[rf_rid->field.value()];
    if (rid_src.kind != CursorFieldSourceKind::RecordField ||
        rid_src.record_field > kMaxInlineFieldIndex ||
        rid_src.missing_value_kind != MissingFieldValueKind::Null) {
      continue;
    }

    PeekIndexRangeTableAggPlan plan{};
    plan.index_cursor = next->cursor;
    plan.table_cursor = seek_tbl->cursor;
    plan.loop_pc = loop_pc;
    plan.next_pc = static_cast<std::uint32_t>(next_idx);
    plan.range_mode = rng->mode;
    plan.range_key_reg = rng->first_key;
    plan.range_key_count = static_cast<std::uint8_t>(rng->key_count);
    plan.range_exit_pc = rng->end_target.value();
    plan.index_descending = idx_desc.index_columns[0].order == BytecodeSortOrder::Descending;
    if (rng->key_count == 2U) {
      plan.index_descending2 = idx_desc.index_columns[1].order == BytecodeSortOrder::Descending;
    }
    plan.index_rowid_field = rid_src.record_field;

    struct RegSlotEntry {
      RegisterId reg{0};
      std::uint8_t slot = 0U;
    };
    std::array<RegSlotEntry, kMaxFastReadCols> reg_slots{};
    std::uint8_t reg_slot_count = 0U;
    bool ok = true;
    for (std::size_t pos = loop_pc + 3U; pos < next_idx; ++pos) {
      RegisterId out_reg{0};
      if (const auto src = TryDecodeReadSource(program, plan.table_cursor, insns[pos], out_reg);
          src.has_value()) {
        const std::uint8_t slot = FindOrAddReadCol(plan.read_cols, plan.read_col_count, *src);
        if (slot >= kMaxFastReadCols || out_reg == plan.range_key_reg) {
          ok = false;
          break;
        }
        bool updated = false;
        for (std::uint8_t i = 0U; i < reg_slot_count; ++i) {
          if (reg_slots[i].reg == out_reg) {
            reg_slots[i].slot = slot;
            updated = true;
            break;
          }
        }
        if (!updated) {
          if (reg_slot_count >= kMaxFastReadCols) {
            ok = false;
            break;
          }
          reg_slots[reg_slot_count++] = RegSlotEntry{.reg = out_reg, .slot = slot};
        }
        continue;
      }
      if (const auto* sa = InstructionAs<StepAggregateInstruction>(&insns[pos]); sa != nullptr) {
        if (sa->effect_output.has_value() || plan.agg_count >= kMaxFastAggregates) {
          ok = false;
          break;
        }
        const std::uint32_t agg_idx = sa->aggregate.value();
        const auto& desc = program.aggregate(sa->aggregate);
        const BuiltinAggregateKind kind = aggregates[agg_idx].function->builtin_kind();
        if (!IsFastBuiltinAggregate(kind) || desc.argument_count > 1U) {
          ok = false;
          break;
        }
        FastGlobalAggOp op{};
        op.aggregate_index = agg_idx;
        op.kind = kind;
        op.has_argument = desc.argument_count == 1U;
        if (op.has_argument) {
          bool found = false;
          for (std::uint8_t i = 0U; i < reg_slot_count; ++i) {
            if (reg_slots[i].reg == sa->first_argument) {
              op.read_col_slot = reg_slots[i].slot;
              found = true;
              break;
            }
          }
          if (!found) {
            ok = false;
            break;
          }
        }
        plan.aggs[plan.agg_count++] = op;
        continue;
      }
      ok = false;
      break;
    }
    if (!ok || plan.agg_count == 0U) {
      continue;
    }
    out.kind = FastKernelKind::PeekIndexRangeTableAgg;
    out.entry_pc = plan.loop_pc;
    out.peek_range_table_agg = plan;
    return true;
  }
  return false;
}

struct JoinRegOrigin {
  enum class Kind : std::uint8_t {
    None = 0,
    Col = 1,
    Binary = 2,
  };
  Kind kind = Kind::None;
  bool lhs_is_outer = false;
  bool rhs_is_outer = false;
  BinaryOperation binary_op = BinaryOperation::Add;
  FastReadColumn lhs_col{};
  FastReadColumn rhs_col{};
};

[[nodiscard]] bool TryAnalyzePeekIndexNestedLoopJoinAgg(
    const BytecodeProgram& program, std::span<const RuntimeAggregate> aggregates,
    VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (!program.write_cursors().empty()) {
    return false;
  }
  for (std::size_t outer_next_idx = 0U; outer_next_idx < insns.size(); ++outer_next_idx) {
    const auto* outer_next = InstructionAs<NextInstruction>(&insns[outer_next_idx]);
    if (outer_next == nullptr) {
      continue;
    }
    const std::uint32_t loop_pc = outer_next->next_target.value();
    if (loop_pc + 8U > outer_next_idx) {
      continue;
    }
    const CursorId outer_cursor = outer_next->cursor;
    if (program.cursor(outer_cursor).storage != CursorStorageKind::RowIdTable) {
      continue;
    }

    // Parse outer key read + null skip + optional copy/affinity + seek_index.
    std::size_t pos = loop_pc;
    RegisterId outer_key_reg{0};
    const auto outer_key_col =
        TryDecodeReadSource(program, outer_cursor, insns[pos], outer_key_reg);
    if (!outer_key_col.has_value()) {
      continue;
    }
    ++pos;
    const auto* jump_null = InstructionAs<JumpIfInstruction>(&insns[pos]);
    if (jump_null == nullptr || jump_null->condition != JumpCondition::IfNull ||
        jump_null->input != outer_key_reg || jump_null->target.value() != outer_next_idx) {
      continue;
    }
    ++pos;
    RegisterId key_reg = outer_key_reg;
    TypeAffinity key_affinity = TypeAffinity::None;
    if (pos < outer_next_idx) {
      if (const auto* cp = InstructionAs<CopyInstruction>(&insns[pos]);
          cp != nullptr && cp->input == key_reg) {
        key_reg = cp->output;
        ++pos;
      }
    }
    if (pos < outer_next_idx) {
      if (const auto* aff = InstructionAs<ApplyAffinityInstruction>(&insns[pos]);
          aff != nullptr && aff->input == key_reg && aff->output == key_reg) {
        if (!IsIntPreservingAffinity(aff->affinity)) {
          continue;
        }
        key_affinity = aff->affinity;
        ++pos;
      }
    }
    if (pos + 4U >= outer_next_idx) {
      continue;
    }
    const auto* seek_idx = InstructionAs<SeekIndexInstruction>(&insns[pos]);
    if (seek_idx == nullptr || seek_idx->cursor == outer_cursor ||
        seek_idx->mode != IndexSeekMode::GreaterOrEqual || seek_idx->key_count != 1U ||
        seek_idx->first_key != key_reg || seek_idx->missing_target.value() != outer_next_idx) {
      continue;
    }
    const CursorId index_cursor = seek_idx->cursor;
    const ReadCursorDescriptor& idx_desc = program.cursor(index_cursor);
    if (idx_desc.storage != CursorStorageKind::Index || idx_desc.index_columns.empty()) {
      continue;
    }
    ++pos;
    const std::size_t inner_loop_pc = pos;
    const auto* check_rng = InstructionAs<CheckIndexRangeInstruction>(&insns[pos]);
    if (check_rng == nullptr || check_rng->cursor != index_cursor ||
        check_rng->mode != IndexRangeEndMode::Inclusive || check_rng->key_count != 1U ||
        check_rng->first_key != key_reg) {
      continue;
    }
    const std::size_t end_target = check_rng->end_target.value();
    if (end_target != outer_next_idx) {
      if (end_target + 1U != outer_next_idx) {
        continue;
      }
      const auto* nr_end = InstructionAs<NullRowInstruction>(&insns[end_target]);
      if (nr_end == nullptr || nr_end->cursor != index_cursor || nr_end->enabled) {
        continue;
      }
    }
    ++pos;
    const auto* rf_rid = InstructionAs<ReadFieldInstruction>(&insns[pos]);
    const auto* seek_tbl = InstructionAs<SeekTableRowIdInstruction>(&insns[pos + 1U]);
    if (rf_rid == nullptr || seek_tbl == nullptr || rf_rid->cursor != index_cursor ||
        rf_rid->missing_value_affinity.has_value() ||
        rf_rid->field.value() >= idx_desc.fields.size() || seek_tbl->cursor == outer_cursor ||
        seek_tbl->cursor == index_cursor ||
        program.cursor(seek_tbl->cursor).storage != CursorStorageKind::RowIdTable ||
        seek_tbl->key != rf_rid->output) {
      continue;
    }
    const CursorFieldSource& rid_src = idx_desc.fields[rf_rid->field.value()];
    if (rid_src.kind != CursorFieldSourceKind::RecordField ||
        rid_src.record_field > kMaxInlineFieldIndex ||
        rid_src.missing_value_kind != MissingFieldValueKind::Null) {
      continue;
    }
    const CursorId table_cursor = seek_tbl->cursor;
    pos += 2U;

    // Locate inner NextInstruction(index_cursor -> inner_loop_pc) before outer_next_idx.
    std::size_t inner_next_idx = outer_next_idx;
    for (std::size_t k = pos; k < outer_next_idx; ++k) {
      if (const auto* inxt = InstructionAs<NextInstruction>(&insns[k]);
          inxt != nullptr && inxt->cursor == index_cursor &&
          inxt->next_target.value() == inner_loop_pc) {
        inner_next_idx = k;
        break;
      }
    }
    if (inner_next_idx >= outer_next_idx) {
      continue;
    }
    // Verify tail between inner_next_idx + 1 and outer_next_idx contains only jump->outer_next_idx
    // and optional NullRow(index_cursor, false).
    bool tail_ok = true;
    for (std::size_t k = inner_next_idx + 1U; k < outer_next_idx; ++k) {
      if (const auto* jmp = InstructionAs<JumpInstruction>(&insns[k]);
          jmp != nullptr && jmp->target.value() == outer_next_idx) {
        continue;
      }
      if (const auto* nr = InstructionAs<NullRowInstruction>(&insns[k]);
          nr != nullptr && nr->cursor == index_cursor && !nr->enabled) {
        continue;
      }
      tail_ok = false;
      break;
    }
    if (!tail_ok) {
      continue;
    }

    PeekIndexNestedLoopJoinAggPlan plan{};
    plan.outer_cursor = outer_cursor;
    plan.index_cursor = index_cursor;
    plan.table_cursor = table_cursor;
    plan.loop_pc = loop_pc;
    plan.outer_next_pc = static_cast<std::uint32_t>(outer_next_idx);
    plan.outer_key_col = *outer_key_col;
    plan.key_affinity = key_affinity;
    plan.index_descending = idx_desc.index_columns[0].order == BytecodeSortOrder::Descending;
    plan.index_rowid_field = rid_src.record_field;

    std::array<JoinRegOrigin, kMaxTrackedJoinRegs> origins{};
    bool body_ok = true;
    for (std::size_t k = pos; k < inner_next_idx; ++k) {
      RegisterId out_reg{0};
      if (const auto src = TryDecodeReadSource(program, outer_cursor, insns[k], out_reg);
          src.has_value()) {
        if (out_reg == key_reg || out_reg.value() >= kMaxTrackedJoinRegs) {
          body_ok = false;
          break;
        }
        origins[out_reg.value()] = JoinRegOrigin{
            .kind = JoinRegOrigin::Kind::Col,
            .lhs_is_outer = true,
            .lhs_col = *src,
        };
        continue;
      }
      if (const auto src = TryDecodeReadSource(program, table_cursor, insns[k], out_reg);
          src.has_value()) {
        if (out_reg == key_reg || out_reg.value() >= kMaxTrackedJoinRegs) {
          body_ok = false;
          break;
        }
        origins[out_reg.value()] = JoinRegOrigin{
            .kind = JoinRegOrigin::Kind::Col,
            .lhs_is_outer = false,
            .lhs_col = *src,
        };
        continue;
      }
      if (const auto* bin = InstructionAs<BinaryInstruction>(&insns[k]); bin != nullptr) {
        if (!IsSupportedIntBinaryOp(bin->operation) || bin->output == key_reg ||
            bin->output.value() >= kMaxTrackedJoinRegs ||
            bin->left.value() >= kMaxTrackedJoinRegs || bin->right.value() >= kMaxTrackedJoinRegs) {
          body_ok = false;
          break;
        }
        const JoinRegOrigin& lo = origins[bin->left.value()];
        const JoinRegOrigin& ro = origins[bin->right.value()];
        if (lo.kind != JoinRegOrigin::Kind::Col || ro.kind != JoinRegOrigin::Kind::Col) {
          body_ok = false;
          break;
        }
        origins[bin->output.value()] = JoinRegOrigin{
            .kind = JoinRegOrigin::Kind::Binary,
            .lhs_is_outer = lo.lhs_is_outer,
            .rhs_is_outer = ro.lhs_is_outer,
            .binary_op = bin->operation,
            .lhs_col = lo.lhs_col,
            .rhs_col = ro.lhs_col,
        };
        continue;
      }
      if (const auto* sa = InstructionAs<StepAggregateInstruction>(&insns[k]); sa != nullptr) {
        if (sa->effect_output.has_value() || plan.agg_count >= kMaxFastAggregates) {
          body_ok = false;
          break;
        }
        const std::uint32_t agg_idx = sa->aggregate.value();
        const auto& desc = program.aggregate(sa->aggregate);
        const BuiltinAggregateKind kind = aggregates[agg_idx].function->builtin_kind();
        if (!IsFastBuiltinAggregate(kind) || desc.argument_count > 1U) {
          body_ok = false;
          break;
        }
        JoinAggTerm term{};
        term.aggregate_index = agg_idx;
        term.kind = kind;
        term.has_argument = desc.argument_count == 1U;
        if (term.has_argument) {
          if (sa->first_argument.value() >= kMaxTrackedJoinRegs) {
            body_ok = false;
            break;
          }
          const JoinRegOrigin& src = origins[sa->first_argument.value()];
          if (src.kind == JoinRegOrigin::Kind::Col) {
            term.is_binary = false;
            term.lhs_is_outer = src.lhs_is_outer;
            term.lhs_col = src.lhs_col;
          } else if (src.kind == JoinRegOrigin::Kind::Binary) {
            term.is_binary = true;
            term.binary_op = src.binary_op;
            term.lhs_is_outer = src.lhs_is_outer;
            term.rhs_is_outer = src.rhs_is_outer;
            term.lhs_col = src.lhs_col;
            term.rhs_col = src.rhs_col;
          } else {
            body_ok = false;
            break;
          }
        }
        plan.aggs[plan.agg_count++] = term;
        continue;
      }
      if (const auto* nr = InstructionAs<NullRowInstruction>(&insns[k]);
          nr != nullptr && nr->cursor == table_cursor && !nr->enabled) {
        continue;
      }
      body_ok = false;
      break;
    }
    if (!body_ok || plan.agg_count == 0U) {
      continue;
    }
    out.kind = FastKernelKind::PeekIndexNestedLoopJoinAgg;
    out.entry_pc = plan.loop_pc;
    out.peek_join_agg = plan;
    return true;
  }
  return false;
}

}  // namespace

bool Vm::Impl::TryAnalyzePointAndJoinKernels() noexcept {
  if (TryAnalyzePeekTablePointLookup(*program_, fast_kernels_)) {
    return true;
  }
  if (TryAnalyzePeekIndexPointLookup(*program_, fast_kernels_)) {
    return true;
  }
  if (TryAnalyzePeekCompositeIndexRangeAgg()) {
    return true;
  }
  if (TryAnalyzePeekOrderedIndexGroupBy()) {
    return true;
  }
  if (TryAnalyzePeekIndexNestedLoopJoinGroupBy()) {
    return true;
  }
  if (TryAnalyzePeekIndexNestedLoopJoinAgg(*program_, aggregates_, fast_kernels_)) {
    return true;
  }
  return TryAnalyzePeekIndexRangeTableAgg(*program_, aggregates_, fast_kernels_);
}

}  // namespace modern_sqlite
