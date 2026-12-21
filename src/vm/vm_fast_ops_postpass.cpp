#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include "vm_fast_ops_build_internal.hpp"

namespace modern_sqlite::vm_detail {
namespace {

struct FastInsnPass2 {
  std::uint32_t epoch = 0U;
  std::uint8_t is_leader = 0U;
};

struct FastRegPass2 {
  std::uint32_t write_count = 0U;
  std::uint32_t def_pc = kNoPc;
  std::uint32_t def_epoch = 0U;
  std::uint32_t read_count = 0U;
  std::uint32_t min_read_pc = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t max_read_pc = 0U;
  std::uint32_t min_read_epoch = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t max_read_epoch = 0U;
  std::uint8_t is_ephemeral = 0U;
  std::uint8_t is_peek_ephemeral = 0U;
};

void PropagateFastOpLeaders(std::span<const InsnPass1> insn_info, const VmFastOpProgram& fast_ops,
                            std::span<FastInsnPass2> fast_insn) noexcept {
  const std::size_t nf = fast_ops.ops.size();
  fast_insn[0].is_leader = 1U;
  // Propagate all original basic-block leaders (including jump targets of FallbackOrig
  // instructions such as SeekRowId, SeekIndex, Once, Previous, Rewind, CheckIndexRange, etc.).
  for (std::size_t orig_pc = 0U; orig_pc < insn_info.size(); ++orig_pc) {
    if (insn_info[orig_pc].is_leader != 0U) {
      const std::uint32_t target_fpc = fast_ops.orig_to_fast_pc[orig_pc];
      if (target_fpc < nf) {
        fast_insn[target_fpc].is_leader = 1U;
      }
    }
  }
  const auto mark_target = [&](std::uint32_t t) noexcept {
    if (t < nf) {
      fast_insn[t].is_leader = 1U;
    }
  };
  for (std::uint32_t fpc = 0U; fpc < nf; ++fpc) {
    const FastOp& fop = fast_ops.ops[fpc];
    if (HasJumpTargetD(fop.op)) {
      mark_target(fop.d);
      mark_target(fpc + 1U);
      continue;
    }
    switch (fop.op) {
      case FastOpCode::ProbeRelationMembership:
        mark_target(fop.c);
        mark_target(fop.d);
        mark_target(fpc + 1U);
        break;
      case FastOpCode::CheckHashJoin:
        mark_target(fop.b);
        mark_target(fop.d);
        mark_target(fpc + 1U);
        break;
      case FastOpCode::ResultRow:
      case FastOpCode::Halt:
      case FastOpCode::FallbackOrig:
        mark_target(fpc + 1U);
        break;
      default:
        break;
    }
  }
}

[[nodiscard]] bool IsEpochBarrier(const FastOpBuildContext& ctx, const FastOp& fop) noexcept {
  switch (fop.op) {
    case FastOpCode::OpenRead:
    case FastOpCode::Close:
    case FastOpCode::NullRow:
    case FastOpCode::PopRelation:
    case FastOpCode::SealRelation:
    case FastOpCode::ResetRelation:
    case FastOpCode::RewindRelation:
    case FastOpCode::CheckRelationMembership:
    case FastOpCode::Next:
    case FastOpCode::Previous:
    case FastOpCode::SeekRowIdEqual:
    case FastOpCode::SeekTableRowId:
    case FastOpCode::SeekIndex1:
    case FastOpCode::CheckIndexRange1:
    case FastOpCode::NextSorter:
    case FastOpCode::NextHashGroup:
    case FastOpCode::ProbeHashJoin:
    case FastOpCode::NextHashJoin:
    case FastOpCode::NullHashJoin:
    case FastOpCode::StepAggregate:
    case FastOpCode::AggregateControl:
    case FastOpCode::OpenWrite:
    case FastOpCode::CloseWrite:
    case FastOpCode::ResolveInsertRowId:
    case FastOpCode::CheckInsertRowId:
    case FastOpCode::CheckRowIdExists:
    case FastOpCode::InsertTable:
    case FastOpCode::UpdateTable:
    case FastOpCode::UpdateCurrentTable:
    case FastOpCode::DeleteTable:
    case FastOpCode::DeleteCurrentTable:
    case FastOpCode::InsertIndex:
    case FastOpCode::DeleteIndex:
    case FastOpCode::ResultRow:
    case FastOpCode::Halt:
    case FastOpCode::FallbackOrig:
      return true;
    case FastOpCode::InsertRelation:
    case FastOpCode::DeleteRelation:
    case FastOpCode::ContainsRelation:
    case FastOpCode::ProbeRelationMembership:
      return (fop.flags & kFastOpFlagRelPure) == 0U;
    case FastOpCode::InsertSorter:
      return (fop.flags & kFastOpFlagSorterPure) == 0U;
    case FastOpCode::CheckTopN:
    case FastOpCode::InsertTopN:
      return (fop.flags & kFastOpFlagTopNPure) == 0U;
    case FastOpCode::StepHashGroup:
      return (fop.flags & kFastOpFlagHashGroupPure) == 0U;
    case FastOpCode::BuildHashJoin:
      return (fop.flags & kFastOpFlagHashJoinPure) == 0U;
    case FastOpCode::CmpEq:
    case FastOpCode::CmpNe:
    case FastOpCode::CmpLt:
    case FastOpCode::CmpLe:
    case FastOpCode::CmpGt:
    case FastOpCode::CmpGe:
    case FastOpCode::CmpIs:
    case FastOpCode::CmpIsNot:
    case FastOpCode::JumpIfCmpEq:
    case FastOpCode::JumpIfCmpNe:
    case FastOpCode::JumpIfCmpLt:
    case FastOpCode::JumpIfCmpLe:
    case FastOpCode::JumpIfCmpGt:
    case FastOpCode::JumpIfCmpGe:
    case FastOpCode::JumpIfCmpIs:
    case FastOpCode::JumpIfCmpIsNot: {
      const auto& orig_cmp =
          InstructionGet<CompareInstruction>(ctx.program.instructions()[fop.orig_pc]);
      const std::uint32_t coll_idx = orig_cmp.collation.value();
      return coll_idx >= ctx.resolved_collations.size() ||
             !IsBuiltinCollationPtr(ctx.resolved_collations[coll_idx]);
    }
    default:
      return false;
  }
}

void AssignFastOpEpochs(const FastOpBuildContext& ctx, std::span<const FastOp> ops,
                        std::span<FastInsnPass2> fast_insn) noexcept {
  std::uint32_t cur_epoch = 0U;
  for (std::uint32_t fpc = 0U; fpc < ops.size(); ++fpc) {
    if (fast_insn[fpc].is_leader != 0U) {
      ++cur_epoch;
    }
    if (IsEpochBarrier(ctx, ops[fpc])) {
      ++cur_epoch;
      fast_insn[fpc].epoch = cur_epoch;
      ++cur_epoch;
    } else {
      fast_insn[fpc].epoch = cur_epoch;
    }
  }
}

void AnalyzeFastOpRegisters(std::span<const FastOp> ops, std::span<const FastInsnPass2> fast_insn,
                            std::span<RegPass1> reg_info,
                            std::span<FastRegPass2> fast_reg) noexcept {
  const std::size_t nregs = fast_reg.size();
  const auto note_write = [&](std::uint32_t r, std::uint32_t fpc) noexcept {
    if (r < nregs) {
      FastRegPass2& entry = fast_reg[r];
      ++entry.write_count;
      entry.def_pc = fpc;
      entry.def_epoch = fast_insn[fpc].epoch;
    }
  };
  const auto note_read = [&](std::uint32_t r, std::uint32_t fpc) noexcept {
    if (r < nregs) {
      FastRegPass2& entry = fast_reg[r];
      ++entry.read_count;
      if (fpc < entry.min_read_pc) {
        entry.min_read_pc = fpc;
      }
      if (fpc > entry.max_read_pc) {
        entry.max_read_pc = fpc;
      }
      const std::uint32_t ep = fast_insn[fpc].epoch;
      if (ep < entry.min_read_epoch) {
        entry.min_read_epoch = ep;
      }
      if (ep > entry.max_read_epoch) {
        entry.max_read_epoch = ep;
      }
    }
  };
  const auto note_read_no_borrow = [&](std::uint32_t r, std::uint32_t fpc) noexcept {
    note_read(r, fpc);
    if (r < nregs) {
      reg_info[r].disqualified_borrow = 1U;
    }
  };
  struct RegRange {
    std::uint32_t first = 0U;
    std::uint32_t count = 0U;
  };
  const auto note_range_read = [&](RegRange range, std::uint32_t fpc,
                                   bool disallow_borrow) noexcept {
    for (std::uint32_t i = 0U; i < range.count; ++i) {
      if (disallow_borrow) {
        note_read_no_borrow(range.first + i, fpc);
      } else {
        note_read(range.first + i, fpc);
      }
    }
  };

  for (std::uint32_t fpc = 0U; fpc < ops.size(); ++fpc) {
    const FastOp& fop = ops[fpc];
    switch (fop.op) {
      case FastOpCode::Add:
      case FastOpCode::Subtract:
      case FastOpCode::Multiply:
      case FastOpCode::Divide:
      case FastOpCode::Remainder:
      case FastOpCode::BitwiseAnd:
      case FastOpCode::BitwiseOr:
      case FastOpCode::ShiftLeft:
      case FastOpCode::ShiftRight:
      case FastOpCode::LogicalAnd:
      case FastOpCode::LogicalOr:
      case FastOpCode::CmpEq:
      case FastOpCode::CmpNe:
      case FastOpCode::CmpLt:
      case FastOpCode::CmpLe:
      case FastOpCode::CmpGt:
      case FastOpCode::CmpGe:
      case FastOpCode::CmpIs:
      case FastOpCode::CmpIsNot:
        note_read(fop.a, fpc);
        note_read(fop.b, fpc);
        note_write(fop.c, fpc);
        break;
      case FastOpCode::Negate:
      case FastOpCode::BitwiseNot:
      case FastOpCode::LogicalNot:
      case FastOpCode::Copy:
      case FastOpCode::RealAffinity:
      case FastOpCode::MustBeInteger:
        note_read(fop.a, fpc);
        note_write(fop.c, fpc);
        break;
      case FastOpCode::ApplyAffinity:
      case FastOpCode::ResolveInsertRowId:
        note_read_no_borrow(fop.a, fpc);
        note_write(fop.c, fpc);
        break;
      case FastOpCode::JumpIfCmpEq:
      case FastOpCode::JumpIfCmpNe:
      case FastOpCode::JumpIfCmpLt:
      case FastOpCode::JumpIfCmpLe:
      case FastOpCode::JumpIfCmpGt:
      case FastOpCode::JumpIfCmpGe:
      case FastOpCode::JumpIfCmpIs:
      case FastOpCode::JumpIfCmpIsNot:
        note_read(fop.a, fpc);
        note_read(fop.b, fpc);
        break;
      case FastOpCode::JumpIfTrue:
      case FastOpCode::JumpIfFalse:
      case FastOpCode::JumpIfTrueOrNull:
      case FastOpCode::JumpIfFalseOrNull:
      case FastOpCode::JumpIfNull:
      case FastOpCode::JumpIfNotNull:
        note_read(fop.a, fpc);
        break;
      case FastOpCode::LoadConstant:
      case FastOpCode::LoadParameter:
      case FastOpCode::ReadField:
      case FastOpCode::ReadRowId:
      case FastOpCode::ReadHashJoinField:
      case FastOpCode::ReadHashGroupField:
      case FastOpCode::ReadSorterField:
        note_write(fop.c, fpc);
        break;
      case FastOpCode::CallScalar:
        note_range_read({.first = fop.a, .count = fop.b}, fpc, false);
        note_write(fop.c, fpc);
        break;
      case FastOpCode::CallColumnScalar:
        note_write(fop.d, fpc);
        note_write(fop.c, fpc);
        break;
      case FastOpCode::AggregateControl:
        if (fop.flags == kFastOpFlagAggFinalize) {
          note_write(fop.c, fpc);
        }
        break;
      case FastOpCode::StepAggregate:
      case FastOpCode::InsertIndex:
      case FastOpCode::DeleteIndex:
        note_range_read({.first = fop.b, .count = fop.c}, fpc, true);
        break;
      case FastOpCode::StepHashGroup:
        note_range_read({.first = fop.b, .count = fop.c}, fpc,
                        (fop.flags & kFastOpFlagHashGroupPure) == 0U);
        break;
      case FastOpCode::BuildHashJoin:
      case FastOpCode::ProbeHashJoin:
        note_range_read({.first = fop.b, .count = fop.c}, fpc,
                        (fop.flags & kFastOpFlagHashJoinPure) == 0U);
        break;
      case FastOpCode::InsertRelation:
      case FastOpCode::DeleteRelation:
      case FastOpCode::ContainsRelation:
        note_range_read({.first = fop.b, .count = fop.c}, fpc,
                        (fop.flags & kFastOpFlagRelPure) == 0U);
        break;
      case FastOpCode::InsertSorter:
        note_range_read({.first = fop.b, .count = fop.c}, fpc,
                        (fop.flags & kFastOpFlagSorterPure) == 0U);
        break;
      case FastOpCode::CheckTopN:
      case FastOpCode::InsertTopN:
        note_range_read({.first = fop.b, .count = fop.c}, fpc,
                        (fop.flags & kFastOpFlagTopNPure) == 0U);
        break;
      case FastOpCode::SeekIndex1:
        note_range_read(
            {.first = fop.b, .count = (fop.flags & kFastOpFlagSeekIndex2Keys) != 0U ? 2U : 1U}, fpc,
            true);
        break;
      case FastOpCode::CheckIndexRange1:
        note_range_read(
            {.first = fop.b, .count = (fop.flags & kFastOpFlagIndex2Keys) != 0U ? 2U : 1U}, fpc,
            true);
        break;
      case FastOpCode::SeekRowIdEqual:
      case FastOpCode::SeekTableRowId:
      case FastOpCode::ProbeRelationMembership:
      case FastOpCode::CheckInsertRowId:
      case FastOpCode::CheckRowIdExists:
      case FastOpCode::UpdateCurrentTable:
      case FastOpCode::DeleteTable:
        note_read_no_borrow(fop.b, fpc);
        break;
      case FastOpCode::PopRelation:
        for (std::uint32_t i = 0U; i < fop.c; ++i) {
          const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
          note_write(r, fpc);
          if (r < nregs) {
            reg_info[r].disqualified_borrow = 1U;
          }
        }
        break;
      case FastOpCode::ResultRow:
        note_range_read({.first = fop.a, .count = fop.b}, fpc, true);
        break;
      case FastOpCode::BuildTableRecord:
        note_range_read({.first = fop.b, .count = fop.d}, fpc, true);
        note_write(fop.c, fpc);
        break;
      case FastOpCode::InsertTable:
        note_read_no_borrow(fop.b, fpc);
        note_read_no_borrow(fop.c, fpc);
        break;
      case FastOpCode::UpdateTable:
        note_read_no_borrow(fop.b, fpc);
        note_read_no_borrow(fop.c, fpc);
        note_read_no_borrow(fop.d, fpc);
        break;
      case FastOpCode::OpenRead:
      case FastOpCode::Close:
      case FastOpCode::NullRow:
      case FastOpCode::SealRelation:
      case FastOpCode::ResetRelation:
      case FastOpCode::RewindRelation:
      case FastOpCode::CheckRelationMembership:
      case FastOpCode::NextSorter:
      case FastOpCode::NextHashGroup:
      case FastOpCode::Previous:
      case FastOpCode::CheckHashJoin:
      case FastOpCode::NextHashJoin:
      case FastOpCode::NullHashJoin:
      case FastOpCode::OpenWrite:
      case FastOpCode::CloseWrite:
      case FastOpCode::DeleteCurrentTable:
      case FastOpCode::Jump:
      case FastOpCode::Next:
      case FastOpCode::AddSteps:
      case FastOpCode::Halt:
      case FastOpCode::FallbackOrig:
        break;
    }
  }
}

void MarkFastOpBorrowsAndCacheFlags(const FastOpBuildContext& ctx,
                                    std::span<const std::uint8_t> cursor_peek_eligible,
                                    std::span<const RegPass1> reg_info,
                                    std::span<const FastInsnPass2> fast_insn,
                                    std::span<FastRegPass2> fast_reg,
                                    std::span<FastOp> ops) noexcept {
  const std::size_t nf = ops.size();
  const std::size_t nregs = fast_reg.size();

  const auto can_borrow_reg = [&](std::uint32_t r, std::uint32_t fpc) noexcept -> bool {
    if (r >= nregs) {
      return false;
    }
    const RegPass1& p1 = reg_info[r];
    const FastRegPass2& p2 = fast_reg[r];
    const std::uint32_t ep = fast_insn[fpc].epoch;
    return p1.disqualified_borrow == 0U && p1.write_count == 1U && p2.write_count == 1U &&
           p2.def_pc == fpc && p2.read_count > 0U && p2.min_read_pc > fpc &&
           p2.min_read_epoch == ep && p2.max_read_epoch == ep;
  };

  for (std::uint32_t fpc = 0U; fpc < nf; ++fpc) {
    FastOp& fop = ops[fpc];
    if (fop.op == FastOpCode::ReadField) {
      if ((fop.flags & kFastOpFlagReadFieldRecord) != 0U &&
          (fop.flags & kFastOpFlagReadFieldUseCache) != 0U) {
        const std::uint32_t ep = fast_insn[fpc].epoch;
        bool has_same_epoch_follow = false;
        for (std::uint32_t q = fpc + 1U; q < nf && fast_insn[q].epoch == ep; ++q) {
          const FastOp& next_op = ops[q];
          if ((next_op.op == FastOpCode::ReadField &&
               (next_op.flags & kFastOpFlagReadFieldRecord) != 0U && next_op.a == fop.a) ||
              (next_op.op == FastOpCode::CallColumnScalar && next_op.a == fop.a)) {
            has_same_epoch_follow = true;
            break;
          }
        }
        if (!has_same_epoch_follow) {
          fop.flags =
              static_cast<std::uint8_t>(static_cast<unsigned>(fop.flags) &
                                        ~static_cast<unsigned>(kFastOpFlagReadFieldUseCache));
        }
      }
      if ((fop.flags & kFastOpFlagReadFieldRecord) != 0U && can_borrow_reg(fop.c, fpc)) {
        const bool is_peek_cursor =
            (fop.a < cursor_peek_eligible.size() && cursor_peek_eligible[fop.a] != 0U) ||
            (fop.a < ctx.cursors.size() && ctx.cursors[fop.a].peek_single_row_eligible);
        if (!is_peek_cursor) {
          fop.flags |= kFastOpFlagReadFieldBorrow;
          fast_reg[fop.c].is_ephemeral = 1U;
        } else {
          // For unpinned single-row peek cursors, ephemeral borrow is sound iff no instruction
          // up to the register's last read can touch PageCache or alias the borrowed slice.
          const std::uint32_t last_use = fast_reg[fop.c].max_read_pc;
          bool peek_borrow_safe = last_use > fpc && last_use < nf;
          for (std::uint32_t q = fpc + 1U; peek_borrow_safe && q <= last_use; ++q) {
            peek_borrow_safe = IsPurePeekBorrowStep(ops[q]);
          }
          if (peek_borrow_safe) {
            fop.flags |= kFastOpFlagReadFieldBorrow;
            fast_reg[fop.c].is_ephemeral = 1U;
            fast_reg[fop.c].is_peek_ephemeral = 1U;
          }
        }
      }
    } else if (fop.op == FastOpCode::ReadHashJoinField) {
      if (can_borrow_reg(fop.c, fpc)) {
        fop.flags |= kFastOpFlagReadFieldBorrow;
        fast_reg[fop.c].is_ephemeral = 1U;
      }
    } else if (fop.op == FastOpCode::CallScalar) {
      const auto bkind = static_cast<BuiltinScalarKind>(fop.flags & 0x7FU);
      if (bkind == BuiltinScalarKind::Substr && (fop.b == 2U || fop.b == 3U) &&
          (fop.c < fop.a || fop.c >= static_cast<std::uint32_t>(fop.a) + fop.b) &&
          can_borrow_reg(fop.c, fpc)) {
        const std::uint32_t src = fop.a;
        const bool src_immutable_after =
            src < nregs && reg_info[src].write_count <= 1U && fast_reg[src].write_count <= 1U &&
            (fast_reg[src].write_count == 0U || fast_reg[src].def_pc < fpc);
        const bool src_alive_in_epoch =
            src < nregs && fast_reg[src].is_peek_ephemeral == 0U &&
            (fast_reg[src].is_ephemeral == 0U || fast_reg[src].def_epoch == fast_insn[fpc].epoch);
        if (src_immutable_after && src_alive_in_epoch) {
          fop.flags |= kFastOpFlagCallScalarBorrow;
          fast_reg[fop.c].is_ephemeral = 1U;
        }
      }
    }
  }
}

}  // namespace

void PatchFastOpJumps(std::span<FastOp> ops,
                      std::span<const std::uint32_t> orig_to_fast_pc) noexcept {
  for (std::uint32_t fpc = 0U; fpc < ops.size(); ++fpc) {
    FastOp& fop = ops[fpc];
    if (HasJumpTargetD(fop.op)) {
      const std::uint32_t target = orig_to_fast_pc[fop.d];
      fop.d = target;
      if (target <= fpc) {
        fop.flags |= kFastOpFlagBackward;
      }
      continue;
    }
    switch (fop.op) {
      case FastOpCode::ProbeRelationMembership: {
        const std::uint32_t found_target = orig_to_fast_pc[fop.c];
        const std::uint32_t missing_target = orig_to_fast_pc[fop.d];
        if (found_target > kMaxFastId) {
          fop.op = FastOpCode::FallbackOrig;
          fop.flags = 0U;
          fop.a = 1U;
          fop.b = 0U;
          fop.c = 0U;
          fop.d = 0U;
        } else {
          fop.c = static_cast<std::uint16_t>(found_target);
          fop.d = missing_target;
          if (found_target <= fpc) {
            fop.flags |= kFastOpFlagProbeRelFoundBack;
          }
          if (missing_target <= fpc) {
            fop.flags |= kFastOpFlagBackward;
          }
        }
        break;
      }
      case FastOpCode::CheckHashJoin: {
        const std::uint32_t ready_target = orig_to_fast_pc[fop.b];
        const std::uint32_t empty_target = orig_to_fast_pc[fop.d];
        if (ready_target > kMaxFastId) {
          fop.op = FastOpCode::FallbackOrig;
          fop.flags = 0U;
          fop.a = fop.c;
          fop.b = 0U;
          fop.c = 0U;
          fop.d = 0U;
        } else {
          fop.b = static_cast<std::uint16_t>(ready_target);
          fop.d = empty_target;
          if (ready_target <= fpc) {
            fop.flags |= kFastOpFlagBackward;
          }
          if (empty_target <= fpc) {
            fop.flags |= kFastOpFlagCheckHashJoinEmptyBack;
          }
        }
        break;
      }
      default:
        break;
    }
  }
}

void RunFastOpsPostPass(const FastOpBuildContext& ctx, std::span<const InsnPass1> insn_info,
                        std::span<const std::uint8_t> cursor_peek_eligible,
                        std::span<RegPass1> reg_info, VmFastOpProgram& fast_ops) {
  PatchFastOpJumps(fast_ops.ops, fast_ops.orig_to_fast_pc);
  const std::size_t nf = fast_ops.ops.size();
  const std::size_t nregs = reg_info.size();
  if (nf == 0U || nregs == 0U) {
    return;
  }
  SmallBuffer<FastInsnPass2, 256U> fast_insn(nf, FastInsnPass2{});
  PropagateFastOpLeaders(insn_info, fast_ops, fast_insn.span());
  AssignFastOpEpochs(ctx, fast_ops.ops, fast_insn.span());

  SmallBuffer<FastRegPass2, 64U> fast_reg(nregs, FastRegPass2{});
  AnalyzeFastOpRegisters(fast_ops.ops, fast_insn.span(), reg_info, fast_reg.span());
  MarkFastOpBorrowsAndCacheFlags(ctx, cursor_peek_eligible, reg_info, fast_insn.span(),
                                 fast_reg.span(), fast_ops.ops);
}

}  // namespace modern_sqlite::vm_detail
