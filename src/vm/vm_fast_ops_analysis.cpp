#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

#include "vm_fast_ops_build_internal.hpp"

namespace modern_sqlite::vm_detail {
namespace {

void AnalyzeCursorPeekEligibility(const BytecodeProgram& program,
                                  std::span<const InsnPass1> insn_info,
                                  std::span<const RegPass1> reg_info,
                                  std::uint32_t earliest_back_target,
                                  std::span<std::uint8_t> cursor_peek_eligible) noexcept {
  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION != 0) {
    (void)program;
    (void)insn_info;
    (void)reg_info;
    (void)earliest_back_target;
    (void)cursor_peek_eligible;
    return;
  }
  if (program.transaction_access() != ProgramTransactionAccess::Read ||
      !program.write_cursors().empty()) {
    return;
  }
  const std::size_t cursor_count = cursor_peek_eligible.size();
  for (std::size_t ci = 0U; ci < cursor_count; ++ci) {
    const CursorStorageKind storage =
        program.cursor(CursorId{static_cast<std::uint32_t>(ci)}).storage;
    if (storage == CursorStorageKind::RowIdTable || storage == CursorStorageKind::Index) {
      cursor_peek_eligible[ci] = 1U;
    }
  }
  std::array<std::uint8_t, 64U> index_seek_count{};
  const std::span<const Instruction> insns = program.instructions();
  for (std::uint32_t pc = 0U; pc < insns.size(); ++pc) {
    DispatchInstruction(insns[pc], [&](const auto& op) noexcept {
      using Op = std::remove_cvref_t<decltype(op)>;
      if constexpr (std::is_same_v<Op, OpenReadCursorInstruction> ||
                    std::is_same_v<Op, CloseCursorInstruction> ||
                    std::is_same_v<Op, NullRowInstruction> ||
                    std::is_same_v<Op, ReadRowIdInstruction>) {
        // Compatible with peek-only cursor (cursor/register IDs bounded at entry).
      } else if constexpr (std::is_same_v<Op, ReadFieldInstruction>) {
        const ReadCursorDescriptor& cdesc = program.cursor(op.cursor);
        const CursorFieldSource& fsrc = cdesc.fields[op.field.value()];
        const bool lowered_record = fsrc.kind == CursorFieldSourceKind::RecordField &&
                                    fsrc.record_field <= kMaxFastId &&
                                    !op.missing_value_affinity.has_value();
        const bool lowered_rowid = fsrc.kind == CursorFieldSourceKind::RowId;
        if (!lowered_record && !lowered_rowid) {
          cursor_peek_eligible[op.cursor.value()] = 0U;
        }
      } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction>) {
        if (op.mode != RowIdSeekMode::Equal) {
          cursor_peek_eligible[op.cursor.value()] = 0U;
        }
      } else if constexpr (std::is_same_v<Op, SeekTableRowIdInstruction>) {
        if (op.without_rowid_pk_count != 0U) {
          cursor_peek_eligible[op.cursor.value()] = 0U;
        }
      } else if constexpr (std::is_same_v<Op, SeekIndexInstruction>) {
        const std::uint32_t ci = op.cursor.value();
        bool ok = ci < index_seek_count.size() && index_seek_count[ci] == 0U &&
                  op.mode == IndexSeekMode::Equal && (op.key_count == 1U || op.key_count == 2U);
        if (ok) {
          index_seek_count[ci] = 1U;
          const std::uint32_t seek_bb = insn_info[pc].bb;
          for (std::uint32_t k = 0U; ok && k < op.key_count; ++k) {
            const std::uint32_t r = op.first_key.value() + k;
            if (r >= reg_info.size()) {
              ok = false;
              break;
            }
            const RegPass1& ri = reg_info[r];
            // Key register must be written strictly before SeekIndex, and every write must either
            // be in the same basic block as SeekIndex (falling straight through to SeekIndex) or
            // strictly before earliest_back_target (unreachable from any back-edge).
            const bool all_in_seek_bb =
                ri.write_count > 0U && ri.min_write_bb == seek_bb && ri.def_bb == seek_bb;
            const bool pre_loop_and_seek_bb = ri.write_count > 0U && ri.def_bb == seek_bb &&
                                              ri.max_non_def_bb_write_pc < earliest_back_target;
            const bool pre_loop_only =
                ri.write_count > 0U && ri.max_write_pc < earliest_back_target;
            ok = ri.max_write_pc < pc && (all_in_seek_bb || pre_loop_and_seek_bb || pre_loop_only);
          }
          // Reject any cursor read on `ci` earlier in `seek_bb`: a non-branching ReadField/
          // ReadRowId between a key write in `seek_bb` and `SeekIndex(ci)` could trigger deferred
          // materialization using the newly overwritten key on a back-edge loop.
          for (std::uint32_t q = pc; ok && q > 0U && insn_info[q - 1U].bb == seek_bb; --q) {
            const Instruction& prev = insns[q - 1U];
            const auto* rf = InstructionAs<ReadFieldInstruction>(&prev);
            const auto* rr = InstructionAs<ReadRowIdInstruction>(&prev);
            if ((rf != nullptr && rf->cursor.value() == ci) ||
                (rr != nullptr && rr->cursor.value() == ci)) {
              ok = false;
            }
          }
        }
        if (!ok) {
          cursor_peek_eligible[ci] = 0U;
        }
      } else if constexpr (requires { op.cursor; }) {
        if constexpr (std::is_same_v<std::remove_cvref_t<decltype(op.cursor)>, CursorId>) {
          if (op.cursor.value() < cursor_count) {
            cursor_peek_eligible[op.cursor.value()] = 0U;
          }
        }
      }
    });
  }
  for (std::size_t ci = 0U; ci < cursor_count; ++ci) {
    if (cursor_peek_eligible[ci] != 0U &&
        program.cursor(CursorId{static_cast<std::uint32_t>(ci)}).storage ==
            CursorStorageKind::Index &&
        (ci >= index_seek_count.size() || index_seek_count[ci] == 0U)) {
      cursor_peek_eligible[ci] = 0U;
    }
  }
}

void HoistLoopInvariantConstants(const BytecodeProgram& program, std::span<const RegPass1> reg_info,
                                 std::span<InsnPass1> insn_info,
                                 std::vector<HoistedConstant>& hoisted_constants) {
  const std::span<const Instruction> insns = program.instructions();
  for (std::size_t r = 0U; r < reg_info.size(); ++r) {
    if (reg_info[r].write_count == 1U && reg_info[r].sole_const_pc != kNoPc) {
      const std::uint32_t cpc = reg_info[r].sole_const_pc;
      const auto& lc = InstructionGet<LoadConstantInstruction>(insns[cpc]);
      if (!program.constant(lc.constant).has_pointer()) [[likely]] {
        hoisted_constants.push_back(HoistedConstant{
            .reg = static_cast<std::uint16_t>(r),
            .constant = static_cast<std::uint16_t>(lc.constant.value()),
        });
        insn_info[cpc].elided_const = 1U;
      }
    }
  }
}

}  // namespace

// Exhaustive jump-target / basic-block-boundary collector.
void MarkBasicBlockLeaders(const Instruction& ins, std::uint32_t pc, std::size_t insn_count,
                           std::span<InsnPass1> insn_info,
                           std::uint32_t* earliest_back_target) noexcept {
  const auto mark = [&](InstructionAddress target) noexcept {
    if (target.value() < insn_count) {
      insn_info[target.value()].is_leader = 1U;
      if (earliest_back_target != nullptr && target.value() <= pc &&
          target.value() < *earliest_back_target) {
        *earliest_back_target = target.value();
      }
    }
  };
  const auto mark_next = [&]() noexcept {
    if (static_cast<std::size_t>(pc) + 1U < insn_count) {
      insn_info[pc + 1U].is_leader = 1U;
    }
  };

  DispatchInstruction(ins, [&]<typename Op>(const Op& op) noexcept {
    if constexpr (std::is_same_v<Op, JumpInstruction> || std::is_same_v<Op, JumpIfInstruction>) {
      mark(op.target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, OnceInstruction>) {
      mark(op.already_seen_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, RewindInstruction> ||
                         std::is_same_v<Op, LastInstruction> ||
                         std::is_same_v<Op, RewindRowIdListInstruction> ||
                         std::is_same_v<Op, RewindSorterInstruction> ||
                         std::is_same_v<Op, RewindTopNInstruction> ||
                         std::is_same_v<Op, RewindHashGroupInstruction> ||
                         std::is_same_v<Op, RewindRelationInstruction> ||
                         std::is_same_v<Op, PopRelationInstruction> ||
                         std::is_same_v<Op, FilterVirtualCursorInstruction>) {
      mark(op.empty_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, NextInstruction> ||
                         std::is_same_v<Op, NextRowIdListInstruction> ||
                         std::is_same_v<Op, NextSorterInstruction> ||
                         std::is_same_v<Op, NextTopNInstruction> ||
                         std::is_same_v<Op, NextHashGroupInstruction> ||
                         std::is_same_v<Op, NextHashJoinInstruction> ||
                         std::is_same_v<Op, NextRelationInstruction> ||
                         std::is_same_v<Op, NextRelationPrefixInstruction>) {
      mark(op.next_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, PreviousInstruction>) {
      mark(op.previous_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction> ||
                         std::is_same_v<Op, SeekIndexInstruction> ||
                         std::is_same_v<Op, ProbeHashJoinInstruction> ||
                         std::is_same_v<Op, SeekRelationPrefixInstruction>) {
      mark(op.missing_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckIndexRangeInstruction>) {
      mark(op.end_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckTopNInstruction>) {
      mark(op.rejected_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, InsertRelationInstruction>) {
      mark(op.duplicate_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, ContainsRelationInstruction>) {
      mark(op.found_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckRelationLookupInstruction> ||
                         std::is_same_v<Op, CheckHashJoinInstruction>) {
      mark(op.ready_target);
      mark(op.empty_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckRelationMembershipInstruction>) {
      mark(op.ready_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, ProbeRelationMembershipInstruction>) {
      mark(op.found_target);
      mark(op.missing_target);
      mark(op.null_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, DeleteCurrentTableInstruction> ||
                         std::is_same_v<Op, ResumeCoroutineInstruction>) {
      mark(op.exhausted_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, CheckRowIdExistsInstruction>) {
      mark(op.not_found_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, FindUniqueIndexConflictInstruction>) {
      mark(op.no_conflict_target);
      mark_next();
    } else if constexpr (std::is_same_v<Op, ResultRowInstruction> ||
                         std::is_same_v<Op, HaltInstruction> ||
                         std::is_same_v<Op, HaltConstraintInstruction> ||
                         std::is_same_v<Op, RaiseInstruction> ||
                         std::is_same_v<Op, CallSubroutineInstruction> ||
                         std::is_same_v<Op, ReturnSubroutineInstruction> ||
                         std::is_same_v<Op, YieldCoroutineInstruction> ||
                         std::is_same_v<Op, EndCoroutineInstruction>) {
      mark_next();
    } else {
      // Non-branching instruction: no jump target.
      (void)op;
    }
  });
}

// Exhaustively record every register write and read across all Instruction variants so that
// constant hoisting (write_count == 1), basic-block ReadField CSE, and ephemeral cursor-row
// borrowing are provably sound.
void AnalyzeInstructionRegisters(const FastOpBuildContext& ctx, const Instruction& ins,
                                 InstructionLocation loc, std::span<RegPass1> out) noexcept {
  const BytecodeProgram& program = ctx.program;
  const std::uint32_t pc = loc.pc;
  const std::uint32_t bb = loc.bb;
  const auto note_write = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      RegPass1& entry = out[r];
      if (entry.write_count == 0U) {
        entry.min_write_bb = bb;
      } else if (bb != entry.def_bb) {
        entry.max_non_def_bb_write_pc = entry.max_write_pc;
      }
      ++entry.write_count;
      entry.def_bb = bb;
      entry.max_write_pc = pc;
    }
  };
  const auto note_write_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      note_write(RegisterId{first.value() + i});
    }
  };
  const auto note_native_read = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      RegPass1& entry = out[r];
      ++entry.read_count;
      if (bb < entry.min_read_bb) {
        entry.min_read_bb = bb;
      }
      if (bb > entry.max_read_bb) {
        entry.max_read_bb = bb;
      }
    }
  };
  const auto disqualify_cse_only = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      out[r].disqualified_cse = 1U;
    }
  };
  const auto disqualify_cse_only_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      disqualify_cse_only(RegisterId{first.value() + i});
    }
  };
  const auto disqualify_borrow = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.size()) {
      out[r].disqualified_borrow = 1U;
    }
  };
  const auto disqualify = [&](RegisterId reg) noexcept {
    disqualify_cse_only(reg);
    disqualify_borrow(reg);
  };
  const auto disqualify_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      disqualify(RegisterId{first.value() + i});
    }
  };
  const auto disqualify_by_purity = [&](bool is_pure, RegisterId first,
                                        std::uint32_t count) noexcept {
    if (is_pure) {
      disqualify_cse_only_range(first, count);
    } else {
      disqualify_range(first, count);
    }
  };

  DispatchInstruction(ins, [&]<typename Op>(const Op& op) noexcept {
    if constexpr (std::is_same_v<Op, LoadConstantInstruction>) {
      const std::uint32_t r = op.output.value();
      if (r < out.size()) {
        RegPass1& entry = out[r];
        if (entry.write_count == 0U) {
          entry.min_write_bb = bb;
        } else if (bb != entry.def_bb) {
          entry.max_non_def_bb_write_pc = entry.max_write_pc;
        }
        ++entry.write_count;
        entry.def_bb = bb;
        entry.max_write_pc = pc;
        entry.sole_const_pc = pc;
      }
    } else if constexpr (std::is_same_v<Op, LoadParameterInstruction> ||
                         std::is_same_v<Op, ReadFieldInstruction> ||
                         std::is_same_v<Op, ReadRowIdInstruction> ||
                         std::is_same_v<Op, CurrentTimeInstruction> ||
                         std::is_same_v<Op, RewindRowIdListInstruction> ||
                         std::is_same_v<Op, NextRowIdListInstruction> ||
                         std::is_same_v<Op, ReadSorterFieldInstruction> ||
                         std::is_same_v<Op, ReadTopNFieldInstruction> ||
                         std::is_same_v<Op, ReadHashGroupFieldInstruction> ||
                         std::is_same_v<Op, ReadHashJoinFieldInstruction> ||
                         std::is_same_v<Op, ReadRelationFieldInstruction> ||
                         std::is_same_v<Op, FinalizeAggregateInstruction> ||
                         std::is_same_v<Op, CreateTableRootInstruction> ||
                         std::is_same_v<Op, CreateIndexRootInstruction> ||
                         std::is_same_v<Op, ComputeIndexStat1Instruction> ||
                         std::is_same_v<Op, ComputeTableStat1Instruction> ||
                         std::is_same_v<Op, IncrementSchemaCookieInstruction>) {
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CopyInstruction> ||
                         std::is_same_v<Op, UnaryInstruction> ||
                         std::is_same_v<Op, RealAffinityInstruction>) {
      note_native_read(op.input);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, BinaryInstruction>) {
      if (op.operation == BinaryOperation::Concatenate) {
        disqualify(op.left);
        disqualify(op.right);
      } else {
        note_native_read(op.left);
        note_native_read(op.right);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CompareInstruction>) {
      note_native_read(op.left);
      note_native_read(op.right);
      const std::uint32_t coll_idx = op.collation.value();
      if (coll_idx >= ctx.resolved_collations.size() ||
          !IsBuiltinCollationPtr(ctx.resolved_collations[coll_idx])) {
        disqualify_borrow(op.left);
        disqualify_borrow(op.right);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, JumpIfInstruction>) {
      note_native_read(op.input);
    } else if constexpr (std::is_same_v<Op, ApplyAffinityInstruction> ||
                         std::is_same_v<Op, MustBeIntegerInstruction> ||
                         std::is_same_v<Op, RealStorageAffinityInstruction> ||
                         std::is_same_v<Op, CastInstruction>) {
      disqualify(op.input);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, MoveInstruction>) {
      // MoveInstruction mutates BOTH source (clears to NULL) and destination!
      note_write_range(op.first_input, op.count);
      note_write_range(op.first_output, op.count);
      disqualify_range(op.first_input, op.count);
    } else if constexpr (std::is_same_v<Op, EncodeRecordInstruction> ||
                         std::is_same_v<Op, BuildTableRecordInstruction>) {
      disqualify_range(op.first_value, op.value_count);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CallScalarInstruction>) {
      const bool pure_fast_call = pc < ctx.resolved_call_slots.size() &&
                                  ctx.resolved_call_slots[pc] != kNoResolvedCallSlot &&
                                  ctx.resolved_calls[ctx.resolved_call_slots[pc]].is_pure_builtin;
      disqualify_by_purity(pure_fast_call, op.first_argument, op.argument_count);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, CallColumnScalarInstruction>) {
      note_write(op.argument);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, ResultRowInstruction>) {
      disqualify_range(op.first, op.count);
    } else if constexpr (std::is_same_v<Op, StepAggregateInstruction>) {
      const AggregateDescriptor& desc = program.aggregate(op.aggregate);
      disqualify_range(op.first_argument, desc.argument_count);
      if (op.effect_output.has_value()) {
        note_write(*op.effect_output);
      }
    } else if constexpr (std::is_same_v<Op, StepHashGroupInstruction>) {
      const std::uint32_t hg_id = op.hash_group.value();
      const bool pure_hg = hg_id < ctx.hash_groups.size() &&
                           ctx.hash_groups[hg_id].all_aggregates_pure_builtin &&
                           ctx.hash_groups[hg_id].all_keys_builtin_collation;
      disqualify_by_purity(pure_hg, op.first_value, op.value_count);
    } else if constexpr (std::is_same_v<Op, BuildHashJoinInstruction>) {
      const std::uint32_t hj_id = op.hash_join.value();
      const bool pure_hj =
          hj_id < ctx.hash_joins.size() && ctx.hash_joins[hj_id].all_keys_builtin_collation;
      disqualify_by_purity(pure_hj, op.first_value, op.value_count);
    } else if constexpr (std::is_same_v<Op, ProbeHashJoinInstruction>) {
      const std::uint32_t hj_id = op.hash_join.value();
      const bool pure_hj =
          hj_id < ctx.hash_joins.size() && ctx.hash_joins[hj_id].all_keys_builtin_collation;
      disqualify_by_purity(pure_hj, op.first_key, op.key_count);
    } else if constexpr (std::is_same_v<Op, InsertRelationInstruction>) {
      const auto& rdesc = program.relation(op.relation);
      const bool pure_rel = IsMembershipRelationPurpose(rdesc.relation_purpose) &&
                            AllBuiltinCollations(rdesc.key_columns, ctx.resolved_collations);
      disqualify_by_purity(pure_rel, op.first_value, op.value_count);
    } else if constexpr (std::is_same_v<Op, InsertSorterInstruction>) {
      const bool pure_srt =
          AllBuiltinCollations(program.sorter(op.sorter).key_columns, ctx.resolved_collations);
      disqualify_by_purity(pure_srt, op.first_value, op.value_count);
    } else if constexpr (std::is_same_v<Op, InsertTopNInstruction>) {
      const bool pure_topn =
          AllBuiltinCollations(program.top_n(op.top_n).key_columns, ctx.resolved_collations);
      disqualify_by_purity(pure_topn, op.first_value, op.value_count);
    } else if constexpr (std::is_same_v<Op, InsertIndexInstruction> ||
                         std::is_same_v<Op, DeleteIndexInstruction>) {
      disqualify_range(op.first_value, op.value_count);
    } else if constexpr (std::is_same_v<Op, InsertEncodedSorterInstruction> ||
                         std::is_same_v<Op, InsertEncodedTopNInstruction> ||
                         std::is_same_v<Op, UpdateCurrentTableInstruction>) {
      disqualify(op.record);
    } else if constexpr (std::is_same_v<Op, OpenTopNInstruction>) {
      disqualify(op.bound);
    } else if constexpr (std::is_same_v<Op, ResetTopNInstruction>) {
      if (op.residual_bound.has_value()) {
        disqualify(*op.residual_bound);
      }
    } else if constexpr (std::is_same_v<Op, CheckTopNInstruction>) {
      const bool pure_topn =
          AllBuiltinCollations(program.top_n(op.top_n).key_columns, ctx.resolved_collations);
      disqualify_by_purity(pure_topn, op.first_key, op.key_count);
    } else if constexpr (std::is_same_v<Op, ContainsRelationInstruction>) {
      const bool pure_rel =
          AllBuiltinCollations(program.relation(op.relation).key_columns, ctx.resolved_collations);
      disqualify_by_purity(pure_rel, op.first_key, op.key_count);
    } else if constexpr (std::is_same_v<Op, SeekIndexInstruction> ||
                         std::is_same_v<Op, CheckIndexRangeInstruction> ||
                         std::is_same_v<Op, DeleteRelationInstruction> ||
                         std::is_same_v<Op, SeekRelationPrefixInstruction> ||
                         std::is_same_v<Op, NextRelationPrefixInstruction>) {
      disqualify_range(op.first_key, op.key_count);
    } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction> ||
                         std::is_same_v<Op, ProbeRelationMembershipInstruction>) {
      disqualify(op.key);
    } else if constexpr (std::is_same_v<Op, SeekTableRowIdInstruction>) {
      const std::uint32_t count = op.without_rowid_pk_count == 0U ? 1U : op.without_rowid_pk_count;
      disqualify_range(op.key, count);
    } else if constexpr (std::is_same_v<Op, PopRelationInstruction>) {
      note_write_range(op.first_output, op.output_count);
    } else if constexpr (std::is_same_v<Op, CompareRecordsInstruction>) {
      const RecordComparisonDescriptor& desc = program.record_comparison(op.comparison);
      disqualify_range(op.left_first, desc.field_count);
      disqualify_range(op.right_first, desc.field_count);
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, EvaluateWindowInstruction>) {
      disqualify_range(op.first_bound, op.bound_count);
    } else if constexpr (std::is_same_v<Op, FilterVirtualCursorInstruction>) {
      disqualify_range(op.first_argument, op.argument_count);
    } else if constexpr (std::is_same_v<Op, AppendRowIdListInstruction>) {
      disqualify(op.input);
    } else if constexpr (std::is_same_v<Op, StrictTypeCheckInstruction>) {
      disqualify(op.value);
      note_write(op.value);
    } else if constexpr (std::is_same_v<Op, RaiseInstruction>) {
      if (op.message.has_value()) {
        disqualify(*op.message);
      }
      note_write(op.output);
    } else if constexpr (std::is_same_v<Op, ResolveInsertRowIdInstruction>) {
      disqualify(op.input);
      note_write(op.output);
      if (op.autoinc_max.has_value()) {
        disqualify(*op.autoinc_max);
        note_write(*op.autoinc_max);
      }
    } else if constexpr (std::is_same_v<Op, CheckInsertRowIdInstruction> ||
                         std::is_same_v<Op, DeleteTableInstruction> ||
                         std::is_same_v<Op, DeleteConflictingRowInstruction>) {
      disqualify(op.rowid);
    } else if constexpr (std::is_same_v<Op, CheckUpdateRowIdInstruction>) {
      disqualify(op.old_rowid);
      disqualify(op.new_rowid);
    } else if constexpr (std::is_same_v<Op, CheckRowIdExistsInstruction>) {
      disqualify(op.rowid);
      if (op.ignored_rowid.has_value()) {
        disqualify(*op.ignored_rowid);
      }
    } else if constexpr (std::is_same_v<Op, FindUniqueIndexConflictInstruction>) {
      const WriteCursorDescriptor& wdesc = program.write_cursor(op.cursor);
      disqualify_range(op.first_key, wdesc.key_term_count);
      if (op.ignored_rowid.has_value()) {
        disqualify(*op.ignored_rowid);
      }
      note_write(op.conflict_rowid_output);
    } else if constexpr (std::is_same_v<Op, LoadAutoIncrementInstruction>) {
      note_write_range(op.first_output, 3U);
    } else if constexpr (std::is_same_v<Op, UpdateAutoIncrementMaxInstruction>) {
      disqualify(op.max_register);
      note_write(op.max_register);
      disqualify(op.candidate_rowid);
    } else if constexpr (std::is_same_v<Op, StoreAutoIncrementInstruction>) {
      disqualify_range(op.first_state, 3U);
    } else if constexpr (std::is_same_v<Op, CheckUniqueIndexInstruction>) {
      disqualify_range(op.first_key, op.key_count);
      if (op.ignored_rowid.has_value()) {
        disqualify(*op.ignored_rowid);
      }
    } else if constexpr (std::is_same_v<Op, InsertTableInstruction>) {
      disqualify(op.rowid);
      disqualify(op.record);
    } else if constexpr (std::is_same_v<Op, UpdateTableInstruction>) {
      disqualify(op.old_rowid);
      disqualify(op.new_rowid);
      disqualify(op.record);
    } else if constexpr (std::is_same_v<Op, ClearStat1Instruction>) {
      if (op.name.has_value()) {
        disqualify(*op.name);
      }
    } else if constexpr (std::is_same_v<Op, ResumeCoroutineInstruction>) {
      if (op.first_destination.has_value()) {
        const CoroutineDescriptor& coro = program.coroutine(op.coroutine);
        note_write_range(*op.first_destination, coro.output_count);
      }
    } else if constexpr (std::is_same_v<Op, HaltInstruction> ||
                         std::is_same_v<Op, HaltConstraintInstruction> ||
                         std::is_same_v<Op, OpenReadCursorInstruction> ||
                         std::is_same_v<Op, OpenMutationCursorInstruction> ||
                         std::is_same_v<Op, OpenWriteCursorInstruction> ||
                         std::is_same_v<Op, CloseCursorInstruction> ||
                         std::is_same_v<Op, CloseWriteCursorInstruction> ||
                         std::is_same_v<Op, RewindInstruction> ||
                         std::is_same_v<Op, NextInstruction> ||
                         std::is_same_v<Op, LastInstruction> ||
                         std::is_same_v<Op, PreviousInstruction> ||
                         std::is_same_v<Op, ClearRowIdListInstruction> ||
                         std::is_same_v<Op, NullRowInstruction> ||
                         std::is_same_v<Op, DeleteCurrentTableInstruction> ||
                         std::is_same_v<Op, EnsureDatabaseInitializedInstruction> ||
                         std::is_same_v<Op, JumpInstruction> ||
                         std::is_same_v<Op, OnceInstruction> ||
                         std::is_same_v<Op, OpenSorterInstruction> ||
                         std::is_same_v<Op, RewindSorterInstruction> ||
                         std::is_same_v<Op, NextSorterInstruction> ||
                         std::is_same_v<Op, ResetSorterInstruction> ||
                         std::is_same_v<Op, CloseSorterInstruction> ||
                         std::is_same_v<Op, InsertSorterIndexInstruction> ||
                         std::is_same_v<Op, RewindTopNInstruction> ||
                         std::is_same_v<Op, NextTopNInstruction> ||
                         std::is_same_v<Op, CloseTopNInstruction> ||
                         std::is_same_v<Op, OpenHashGroupInstruction> ||
                         std::is_same_v<Op, RewindHashGroupInstruction> ||
                         std::is_same_v<Op, NextHashGroupInstruction> ||
                         std::is_same_v<Op, CloseHashGroupInstruction> ||
                         std::is_same_v<Op, OpenHashJoinInstruction> ||
                         std::is_same_v<Op, CheckHashJoinInstruction> ||
                         std::is_same_v<Op, SealHashJoinInstruction> ||
                         std::is_same_v<Op, NextHashJoinInstruction> ||
                         std::is_same_v<Op, NullHashJoinInstruction> ||
                         std::is_same_v<Op, CloseHashJoinInstruction> ||
                         std::is_same_v<Op, OpenRelationInstruction> ||
                         std::is_same_v<Op, RewindRelationInstruction> ||
                         std::is_same_v<Op, NextRelationInstruction> ||
                         std::is_same_v<Op, ResetRelationInstruction> ||
                         std::is_same_v<Op, CloseRelationInstruction> ||
                         std::is_same_v<Op, CheckRelationLookupInstruction> ||
                         std::is_same_v<Op, SealRelationInstruction> ||
                         std::is_same_v<Op, CheckRelationMembershipInstruction> ||
                         std::is_same_v<Op, OpenAggregateInstruction> ||
                         std::is_same_v<Op, ResetAggregateInstruction> ||
                         std::is_same_v<Op, CloseAggregateInstruction> ||
                         std::is_same_v<Op, CallSubroutineInstruction> ||
                         std::is_same_v<Op, ReturnSubroutineInstruction> ||
                         std::is_same_v<Op, InitCoroutineInstruction> ||
                         std::is_same_v<Op, YieldCoroutineInstruction> ||
                         std::is_same_v<Op, EndCoroutineInstruction> ||
                         std::is_same_v<Op, CancelCoroutineInstruction>) {
      // Touches no registers.
      (void)op;
    } else {
      static_assert(sizeof(Op) == 0, "unhandled Instruction variant in FastOp analyzer");
    }
  });
}

void RunFastOpsPass1(const FastOpBuildContext& ctx, FastOpPass1Buffers out,
                     std::vector<HoistedConstant>& hoisted_constants) {
  const std::span<const Instruction> insns = ctx.program.instructions();
  const std::size_t n = insns.size();

  out.insn_info[0].is_leader = 1U;
  std::uint32_t earliest_back_target =
      (!ctx.program.subroutines().empty() || !ctx.program.coroutines().empty())
          ? 0U
          : static_cast<std::uint32_t>(n);
  for (std::uint32_t pc = 0U; pc < n; ++pc) {
    MarkBasicBlockLeaders(insns[pc], pc, n, out.insn_info, &earliest_back_target);
  }

  std::uint32_t current_bb = 0U;
  for (std::size_t pc = 0U; pc < n; ++pc) {
    if (pc > 0U && out.insn_info[pc].is_leader != 0U) {
      ++current_bb;
    }
    out.insn_info[pc].bb = current_bb;
  }

  for (std::size_t r = 0U; r < out.reg_info.size(); ++r) {
    out.reg_info[r].alias = static_cast<std::uint16_t>(r);
  }

  for (std::uint32_t pc = 0U; pc < n; ++pc) {
    AnalyzeInstructionRegisters(
        ctx, insns[pc], InstructionLocation{.pc = pc, .bb = out.insn_info[pc].bb}, out.reg_info);
    if (const auto* rf = InstructionAs<ReadFieldInstruction>(&insns[pc]); rf != nullptr) {
      const ReadCursorDescriptor& desc = ctx.program.cursor(rf->cursor);
      if (desc.fields[rf->field.value()].kind == CursorFieldSourceKind::RecordField) {
        ++out.cursor_record_reads[rf->cursor.value()];
      }
    } else if (const auto* ccs = InstructionAs<CallColumnScalarInstruction>(&insns[pc]);
               ccs != nullptr) {
      const ReadCursorDescriptor& desc = ctx.program.cursor(ccs->cursor);
      if (desc.fields[ccs->field.value()].kind == CursorFieldSourceKind::RecordField) {
        ++out.cursor_record_reads[ccs->cursor.value()];
      }
    }
  }

  AnalyzeCursorPeekEligibility(ctx.program, out.insn_info, out.reg_info, earliest_back_target,
                               out.cursor_peek_eligible);

  HoistLoopInvariantConstants(ctx.program, out.reg_info, out.insn_info, hoisted_constants);
}

}  // namespace modern_sqlite::vm_detail
