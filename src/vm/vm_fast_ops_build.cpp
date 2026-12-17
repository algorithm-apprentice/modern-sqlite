#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "vm_fast_ops.hpp"
#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::AnalyzeInstructionRegisters;
using vm_detail::FastOp;
using vm_detail::FastOpCode;
using vm_detail::HoistedConstant;
using vm_detail::InsnPass1;
using vm_detail::InstructionLocation;
using vm_detail::IsBuiltinCollationPtr;
using vm_detail::IsPureValueInstruction;
using vm_detail::kFastOpFlagBinaryNonNumericCmp;
using vm_detail::kFastOpFlagCallColUseCache;
using vm_detail::kFastOpFlagCallScalarBorrow;
using vm_detail::kFastOpFlagCmpJumpBinaryNonNumeric;
using vm_detail::kFastOpFlagCmpJumpOnMatch;
using vm_detail::kFastOpFlagCmpJumpOnNull;
using vm_detail::kFastOpFlagHashJoinPure;
using vm_detail::kFastOpFlagIndexBin;
using vm_detail::kFastOpFlagIndexDesc;
using vm_detail::kFastOpFlagOpenReadTable;
using vm_detail::kFastOpFlagProbeRelSameNull;
using vm_detail::kFastOpFlagReadFieldBorrow;
using vm_detail::kFastOpFlagReadFieldRealAffinity;
using vm_detail::kFastOpFlagReadFieldRecord;
using vm_detail::kFastOpFlagReadFieldRowId;
using vm_detail::kFastOpFlagReadFieldUseCache;
using vm_detail::kFastOpFlagRelPure;
using vm_detail::kFastOpFlagRelReplace;
using vm_detail::kFastOpFlagSeekIndexLe;
using vm_detail::kFastOpFlagSeekPeekOnly;
using vm_detail::kFastOpFlagSorterPure;
using vm_detail::kFastOpFlagTopNPure;
using vm_detail::kNoResolvedCallSlot;
using vm_detail::MapBinaryOp;
using vm_detail::MapCompareJumpOp;
using vm_detail::MapCompareOp;
using vm_detail::MapJumpIfOp;
using vm_detail::MarkBasicBlockLeaders;
using vm_detail::RegPass1;
using vm_detail::ResolvedCall;
using vm_detail::SmallBuffer;
using vm_detail::SmallList;

constexpr std::uint32_t kNoPc = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint16_t kMaxFastId = 65534U;
constexpr std::uint16_t kStepFlushThreshold = 60000U;

struct FieldKey {
  std::uint16_t cursor = 0;
  std::uint32_t field = 0;
  std::uint16_t reg = 0;
};

[[nodiscard]] std::optional<std::uint16_t> LookupFieldCache(std::span<const FieldKey> cache,
                                                            std::uint16_t cursor,
                                                            std::uint32_t field) noexcept {
  for (const FieldKey& entry : cache) {
    if (entry.cursor == cursor && entry.field == field) {
      return entry.reg;
    }
  }
  return std::nullopt;
}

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

}  // namespace

void Vm::Impl::BuildFastOps() {
  fast_ops_.ops.clear();
  fast_ops_.orig_to_fast_pc.clear();
  fast_ops_.hoisted_constants.clear();

  if (!program_->subroutines().empty() || !program_->coroutines().empty() ||
      program_->write_cursors().size() > kMaxFastId) {
    return;
  }
  const std::span<const Instruction> insns = program_->instructions();
  if (insns.empty() || insns.size() > kMaxFastId || program_->register_count() > kMaxFastId ||
      program_->constants().size() > kMaxFastId || program_->parameter_count() > kMaxFastId ||
      program_->cursors().size() > kMaxFastId || program_->aggregates().size() > kMaxFastId) {
    return;
  }

  // Only build FastOp stream when the program has scan loops, B-tree seeks, recursive queues,
  // or write-cursor DML mutations.
  bool has_fast_work = false;
  for (const Instruction& ins : insns) {
    if (IsInstruction<NextInstruction>(ins) || IsInstruction<PreviousInstruction>(ins) ||
        IsInstruction<SeekRowIdInstruction>(ins) || IsInstruction<SeekTableRowIdInstruction>(ins) ||
        IsInstruction<SeekIndexInstruction>(ins) || IsInstruction<PopRelationInstruction>(ins) ||
        IsInstruction<InsertTableInstruction>(ins) || IsInstruction<UpdateTableInstruction>(ins) ||
        IsInstruction<UpdateCurrentTableInstruction>(ins) ||
        IsInstruction<DeleteTableInstruction>(ins) ||
        IsInstruction<DeleteCurrentTableInstruction>(ins) ||
        IsInstruction<InsertIndexInstruction>(ins) || IsInstruction<DeleteIndexInstruction>(ins)) {
      has_fast_work = true;
      break;
    }
  }
  if (!has_fast_work) {
    return;
  }

  const std::size_t n = insns.size();
  const std::size_t nregs = program_->register_count();

  SmallBuffer<InsnPass1, 256U> insn_info(n, InsnPass1{});
  insn_info[0].is_leader = 1U;
  for (std::uint32_t pc = 0U; pc < n; ++pc) {
    MarkBasicBlockLeaders(insns[pc], pc, n, insn_info.span());
  }

  std::uint32_t current_bb = 0U;
  for (std::size_t pc = 0U; pc < n; ++pc) {
    if (pc > 0U && insn_info[pc].is_leader != 0U) {
      ++current_bb;
    }
    insn_info[pc].bb = current_bb;
  }

  SmallBuffer<RegPass1, 64U> reg_info(nregs, RegPass1{});
  for (std::size_t r = 0U; r < nregs; ++r) {
    reg_info[r].alias = static_cast<std::uint16_t>(r);
  }
  for (const CoroutineDescriptor& coro : program_->coroutines()) {
    for (std::uint32_t i = 0U; i < coro.output_count; ++i) {
      const std::uint32_t r = coro.first_output.value() + i;
      if (r < nregs) {
        reg_info[r].disqualified_cse = 1U;
        reg_info[r].disqualified_borrow = 1U;
      }
    }
  }
  SmallBuffer<std::uint32_t, 16U> cursor_record_reads(program_->cursors().size(), 0U);
  SmallBuffer<std::uint8_t, 16U> cursor_peek_eligible(program_->cursors().size(), 0U);
  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) {
    if (program_->transaction_access() == ProgramTransactionAccess::Read &&
        program_->write_cursors().empty()) {
      for (std::size_t ci = 0U; ci < program_->cursors().size(); ++ci) {
        if (program_->cursor(CursorId{static_cast<std::uint32_t>(ci)}).storage ==
            CursorStorageKind::RowIdTable) {
          cursor_peek_eligible[ci] = 1U;
        }
      }
      for (std::uint32_t pc = 0U; pc < n; ++pc) {
        std::visit(
            [&](const auto& op) {
              using Op = std::remove_cvref_t<decltype(op)>;
              if constexpr (std::is_same_v<Op, OpenReadCursorInstruction> ||
                            std::is_same_v<Op, CloseCursorInstruction> ||
                            std::is_same_v<Op, NullRowInstruction>) {
                // Compatible with peek-only table cursor.
              } else if constexpr (std::is_same_v<Op, ReadRowIdInstruction>) {
                if (op.cursor.value() < cursor_peek_eligible.size() &&
                    (op.cursor.value() > kMaxFastId || op.output.value() > kMaxFastId)) {
                  cursor_peek_eligible[op.cursor.value()] = 0U;
                }
              } else if constexpr (std::is_same_v<Op, ReadFieldInstruction>) {
                if (op.cursor.value() < cursor_peek_eligible.size()) {
                  const ReadCursorDescriptor& cdesc = program_->cursor(op.cursor);
                  const CursorFieldSource& fsrc = cdesc.fields[op.field.value()];
                  const bool lowered_record = fsrc.kind == CursorFieldSourceKind::RecordField &&
                                              fsrc.record_field <= kMaxFastId &&
                                              !op.missing_value_affinity.has_value();
                  const bool lowered_rowid = fsrc.kind == CursorFieldSourceKind::RowId;
                  if (op.cursor.value() > kMaxFastId || op.output.value() > kMaxFastId ||
                      (!lowered_record && !lowered_rowid)) {
                    cursor_peek_eligible[op.cursor.value()] = 0U;
                  }
                }
              } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction>) {
                if (op.cursor.value() < cursor_peek_eligible.size() &&
                    (op.mode != RowIdSeekMode::Equal || op.cursor.value() > kMaxFastId ||
                     op.key.value() > kMaxFastId)) {
                  cursor_peek_eligible[op.cursor.value()] = 0U;
                }
              } else if constexpr (std::is_same_v<Op, SeekTableRowIdInstruction>) {
                if (op.cursor.value() < cursor_peek_eligible.size() &&
                    (op.without_rowid_pk_count != 0U || op.cursor.value() > kMaxFastId ||
                     op.key.value() > kMaxFastId)) {
                  cursor_peek_eligible[op.cursor.value()] = 0U;
                }
              } else if constexpr (requires { op.cursor; }) {
                if constexpr (std::is_same_v<std::remove_cvref_t<decltype(op.cursor)>, CursorId>) {
                  if (op.cursor.value() < cursor_peek_eligible.size()) {
                    cursor_peek_eligible[op.cursor.value()] = 0U;
                  }
                }
              }
            },
            insns[pc]);
      }
    }
  }
  for (std::uint32_t pc = 0U; pc < n; ++pc) {
    AnalyzeInstructionRegisters(*program_, insns[pc],
                                InstructionLocation{.pc = pc, .bb = insn_info[pc].bb},
                                resolved_call_slots_, resolved_calls_, resolved_collations_,
                                hash_group_configs_, hash_join_configs_, reg_info.span());
    if (const auto* rf = InstructionAs<ReadFieldInstruction>(&insns[pc]); rf != nullptr) {
      const ReadCursorDescriptor& desc = program_->cursor(rf->cursor);
      if (desc.fields[rf->field.value()].kind == CursorFieldSourceKind::RecordField) {
        ++cursor_record_reads[rf->cursor.value()];
      }
    } else if (const auto* ccs = InstructionAs<CallColumnScalarInstruction>(&insns[pc]);
               ccs != nullptr) {
      const ReadCursorDescriptor& desc = program_->cursor(ccs->cursor);
      if (desc.fields[ccs->field.value()].kind == CursorFieldSourceKind::RecordField) {
        ++cursor_record_reads[ccs->cursor.value()];
      }
    }
  }

  // Identify loop-invariant constants: single-write registers written solely by LoadConstant.
  for (std::size_t r = 0U; r < nregs; ++r) {
    if (reg_info[r].write_count == 1U && reg_info[r].sole_const_pc != kNoPc) {
      const std::uint32_t cpc = reg_info[r].sole_const_pc;
      const auto& lc = InstructionGet<LoadConstantInstruction>(insns[cpc]);
      if (!program_->constant(lc.constant).has_pointer()) [[likely]] {
        fast_ops_.hoisted_constants.push_back(HoistedConstant{
            .reg = static_cast<std::uint16_t>(r),
            .constant = static_cast<std::uint16_t>(lc.constant.value()),
        });
        insn_info[cpc].elided_const = 1U;
      }
    }
  }

  const auto resolve_reg = [&](RegisterId reg) noexcept -> std::uint16_t {
    return reg_info[reg.value()].alias;
  };

  struct CseDupQuery {
    std::uint32_t reg;
    std::uint32_t expected_writes;
    std::uint32_t bb;
  };
  const auto can_cse_dup = [&](CseDupQuery q) noexcept -> bool {
    const RegPass1& info = reg_info[q.reg];
    return info.write_count == q.expected_writes && info.disqualified_cse == 0U &&
           info.def_bb == q.bb &&
           (info.min_read_bb > info.max_read_bb ||
            (info.min_read_bb == q.bb && info.max_read_bb == q.bb));
  };

  fast_ops_.orig_to_fast_pc.assign(n + 1U, 0U);
  fast_ops_.ops.reserve(n);

  SmallList<FieldKey, 16U> raw_field_cache;
  SmallList<FieldKey, 16U> real_field_cache;
  std::uint16_t pending_steps = 0U;

  const auto flush_pending_steps = [&](std::uint32_t orig_pc_anchor) {
    if (pending_steps > 0U) {
      fast_ops_.ops.push_back(FastOp{
          .op = FastOpCode::AddSteps,
          .flags = 0U,
          .a = pending_steps,
          .b = 0U,
          .c = 0U,
          .d = 0U,
          .orig_pc = orig_pc_anchor,
      });
      pending_steps = 0U;
    }
  };

  for (std::uint32_t pc = 0U; pc < n; ++pc) {
    if (pc > 0U && insn_info[pc].is_leader != 0U) {
      flush_pending_steps(pc);
      raw_field_cache.clear();
      real_field_cache.clear();
    }
    fast_ops_.orig_to_fast_pc[pc] = static_cast<std::uint32_t>(fast_ops_.ops.size());

    if (insn_info[pc].elided_const != 0U) {
      ++pending_steps;
      if (pending_steps >= kStepFlushThreshold) {
        flush_pending_steps(pc);
      }
      continue;
    }

    const Instruction& ins = insns[pc];
    const auto kind = static_cast<InstructionKind>(ins.index());

    switch (kind) {
      // ReadField (+ optional in-place RealAffinity fusion & intra-BB local CSE).
      case InstructionKind::ReadField: {
        const auto* rf = &InstructionGet<ReadFieldInstruction>(ins);
        const ReadCursorDescriptor& desc = program_->cursor(rf->cursor);
        const CursorFieldSource& src = desc.fields[rf->field.value()];
        const bool non_vtab = desc.storage == CursorStorageKind::RowIdTable ||
                              desc.storage == CursorStorageKind::Index ||
                              desc.storage == CursorStorageKind::EphemeralTable ||
                              desc.storage == CursorStorageKind::EphemeralIndex;
        const bool is_record_field = non_vtab && src.kind == CursorFieldSourceKind::RecordField &&
                                     src.record_field <= kMaxFastId;
        const bool cse_ok = !rf->missing_value_affinity.has_value();
        const bool is_rowid_field = desc.storage == CursorStorageKind::RowIdTable &&
                                    src.kind == CursorFieldSourceKind::RowId;

        if (is_record_field) {
          const auto cur_id = static_cast<std::uint16_t>(rf->cursor.value());
          const std::uint8_t cache_flag =
              cursor_record_reads[cur_id] >= 2U ? kFastOpFlagReadFieldUseCache : std::uint8_t{0U};
          const std::uint32_t field_desc_id = rf->field.value();
          const auto fld_id = static_cast<std::uint16_t>(src.record_field);
          const std::uint32_t out_r = rf->output.value();
          const bool fused_real =
              (static_cast<std::size_t>(pc) + 1U < n) && insn_info[pc + 1U].is_leader == 0U &&
              IsInstruction<RealAffinityInstruction>(insns[pc + 1U]) &&
              InstructionGet<RealAffinityInstruction>(insns[pc + 1U]).input == rf->output &&
              InstructionGet<RealAffinityInstruction>(insns[pc + 1U]).output == rf->output;

          if (fused_real) {
            if (cse_ok) {
              if (const auto prev =
                      LookupFieldCache(real_field_cache.span(), cur_id, field_desc_id);
                  prev.has_value() &&
                  can_cse_dup(
                      CseDupQuery{.reg = out_r, .expected_writes = 2U, .bb = insn_info[pc].bb})) {
                reg_info[out_r].alias = *prev;
                if (reg_info[out_r].disqualified_borrow != 0U) {
                  reg_info[*prev].disqualified_borrow = 1U;
                }
                pending_steps += 2U;
                fast_ops_.orig_to_fast_pc[pc + 1U] =
                    static_cast<std::uint32_t>(fast_ops_.ops.size());
                ++pc;
                if (pending_steps >= kStepFlushThreshold) {
                  flush_pending_steps(pc);
                }
                continue;
              }
            }
            fast_ops_.ops.push_back(FastOp{
                .op = FastOpCode::ReadField,
                .flags = static_cast<std::uint8_t>(
                    static_cast<std::uint32_t>(kFastOpFlagReadFieldRecord) |
                    static_cast<std::uint32_t>(kFastOpFlagReadFieldRealAffinity) |
                    static_cast<std::uint32_t>(cache_flag)),
                .a = cur_id,
                .b = fld_id,
                .c = static_cast<std::uint16_t>(out_r),
                .d = 0U,
                .orig_pc = pc,
            });
            if (cse_ok && reg_info[out_r].write_count == 2U) {
              real_field_cache.push_back(FieldKey{.cursor = cur_id,
                                                  .field = field_desc_id,
                                                  .reg = static_cast<std::uint16_t>(out_r)});
            }
            pending_steps += 2U;
            fast_ops_.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(fast_ops_.ops.size());
            ++pc;
            if (pending_steps >= kStepFlushThreshold) {
              flush_pending_steps(pc);
            }
            continue;
          }

          if (cse_ok) {
            if (const auto prev = LookupFieldCache(raw_field_cache.span(), cur_id, field_desc_id);
                prev.has_value() &&
                can_cse_dup(
                    CseDupQuery{.reg = out_r, .expected_writes = 1U, .bb = insn_info[pc].bb})) {
              reg_info[out_r].alias = *prev;
              if (reg_info[out_r].disqualified_borrow != 0U) {
                reg_info[*prev].disqualified_borrow = 1U;
              }
              ++pending_steps;
              if (pending_steps >= kStepFlushThreshold) {
                flush_pending_steps(pc);
              }
              continue;
            }
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ReadField,
              .flags =
                  static_cast<std::uint8_t>(static_cast<std::uint32_t>(kFastOpFlagReadFieldRecord) |
                                            static_cast<std::uint32_t>(cache_flag)),
              .a = cur_id,
              .b = fld_id,
              .c = static_cast<std::uint16_t>(out_r),
              .d = 0U,
              .orig_pc = pc,
          });
          if (cse_ok && reg_info[out_r].write_count == 1U) {
            raw_field_cache.push_back(FieldKey{.cursor = cur_id,
                                               .field = field_desc_id,
                                               .reg = static_cast<std::uint16_t>(out_r)});
          }
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        if (is_rowid_field) {
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ReadField,
              .flags = kFastOpFlagReadFieldRowId,
              .a = static_cast<std::uint16_t>(rf->cursor.value()),
              .b = 0U,
              .c = static_cast<std::uint16_t>(rf->output.value()),
              .d = 0U,
              .orig_pc = pc,
          });
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        // Virtual table / missing_value_affinity ReadField -> FallbackOrig.
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::FallbackOrig,
            .flags = 0U,
            .a = pending_steps,
            .b = 0U,
            .c = 0U,
            .d = 0U,
            .orig_pc = pc,
        });
        pending_steps = 0U;
        if (desc.storage == CursorStorageKind::VirtualTable) {
          raw_field_cache.clear();
          real_field_cache.clear();
        }
        continue;
      }

      case InstructionKind::ReadRowId: {
        const auto* rr = &InstructionGet<ReadRowIdInstruction>(ins);
        const ReadCursorDescriptor& desc = program_->cursor(rr->cursor);
        if (desc.storage == CursorStorageKind::RowIdTable) {
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ReadRowId,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(rr->cursor.value()),
              .b = 0U,
              .c = static_cast<std::uint16_t>(rr->output.value()),
              .d = 0U,
              .orig_pc = pc,
          });
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::Binary: {
        const auto* bin = &InstructionGet<BinaryInstruction>(ins);
        const FastOpCode fop = MapBinaryOp(bin->operation);
        if (fop != FastOpCode::FallbackOrig) {
          fast_ops_.ops.push_back(FastOp{
              .op = fop,
              .flags = 0U,
              .a = resolve_reg(bin->left),
              .b = resolve_reg(bin->right),
              .c = static_cast<std::uint16_t>(bin->output.value()),
              .d = 0U,
              .orig_pc = pc,
          });
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::Unary: {
        const auto* un = &InstructionGet<UnaryInstruction>(ins);
        FastOpCode fop = FastOpCode::Negate;
        switch (un->operation) {
          case UnaryOperation::Negate:
            fop = FastOpCode::Negate;
            break;
          case UnaryOperation::BitwiseNot:
            fop = FastOpCode::BitwiseNot;
            break;
          case UnaryOperation::LogicalNot:
            fop = FastOpCode::LogicalNot;
            break;
        }
        fast_ops_.ops.push_back(FastOp{
            .op = fop,
            .flags = 0U,
            .a = resolve_reg(un->input),
            .b = 0U,
            .c = static_cast<std::uint16_t>(un->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
      case InstructionKind::Compare: {
        const auto* cmp = &InstructionGet<CompareInstruction>(ins);
        const bool binary_non_numeric =
            (cmp->affinity == TypeAffinity::None || cmp->affinity == TypeAffinity::Blob ||
             cmp->affinity == TypeAffinity::Text) &&
            resolved_collations_[cmp->collation.value()] == &BinaryCollation();
        // Fuse Compare + adjacent non-leader JumpIf when the boolean temp register has no other
        // use.
        if (static_cast<std::size_t>(pc) + 1U < n && insn_info[pc + 1U].is_leader == 0U) {
          if (const auto* jif = InstructionAs<JumpIfInstruction>(&insns[pc + 1U]);
              jif != nullptr && jif->input == cmp->output &&
              jif->condition != JumpCondition::IfNull &&
              jif->condition != JumpCondition::IfNotNull) {
            const std::uint32_t tmp_r = cmp->output.value();
            if (reg_info[tmp_r].write_count == 1U && reg_info[tmp_r].read_count == 1U &&
                reg_info[tmp_r].disqualified_cse == 0U) {
              std::uint8_t flags =
                  binary_non_numeric ? kFastOpFlagCmpJumpBinaryNonNumeric : std::uint8_t{0U};
              if (jif->condition == JumpCondition::IfTrue ||
                  jif->condition == JumpCondition::IfTrueOrNull) {
                flags |= kFastOpFlagCmpJumpOnMatch;
              }
              if (jif->condition == JumpCondition::IfTrueOrNull ||
                  jif->condition == JumpCondition::IfFalseOrNull) {
                flags |= kFastOpFlagCmpJumpOnNull;
              }
              pending_steps += 2U;
              fast_ops_.ops.push_back(FastOp{
                  .op = MapCompareJumpOp(cmp->comparison),
                  .flags = flags,
                  .a = resolve_reg(cmp->left),
                  .b = resolve_reg(cmp->right),
                  .c = pending_steps,
                  .d = jif->target.value(),
                  .orig_pc = pc,
              });
              pending_steps = 0U;
              fast_ops_.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(fast_ops_.ops.size());
              ++pc;
              continue;
            }
          }
        }
        fast_ops_.ops.push_back(FastOp{
            .op = MapCompareOp(cmp->comparison),
            .flags = binary_non_numeric ? kFastOpFlagBinaryNonNumericCmp : std::uint8_t{0U},
            .a = resolve_reg(cmp->left),
            .b = resolve_reg(cmp->right),
            .c = static_cast<std::uint16_t>(cmp->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        if (!IsBuiltinCollationPtr(resolved_collations_[cmp->collation.value()])) {
          raw_field_cache.clear();
          real_field_cache.clear();
        }
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
      case InstructionKind::Jump: {
        const auto* jmp = &InstructionGet<JumpInstruction>(ins);
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::Jump,
            .flags = 0U,
            .a = pending_steps,
            .b = 0U,
            .c = 0U,
            .d = jmp->target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        continue;
      }
      case InstructionKind::JumpIf: {
        const auto* jif = &InstructionGet<JumpIfInstruction>(ins);
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = MapJumpIfOp(jif->condition),
            .flags = 0U,
            .a = resolve_reg(jif->input),
            .b = pending_steps,
            .c = 0U,
            .d = jif->target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        continue;
      }
      case InstructionKind::LoadConstant: {
        const auto* lc = &InstructionGet<LoadConstantInstruction>(ins);
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::LoadConstant,
            .flags = 0U,
            .a = static_cast<std::uint16_t>(lc->constant.value()),
            .b = 0U,
            .c = static_cast<std::uint16_t>(lc->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
      case InstructionKind::LoadParameter: {
        const auto* lp = &InstructionGet<LoadParameterInstruction>(ins);
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::LoadParameter,
            .flags = 0U,
            .a = static_cast<std::uint16_t>(lp->parameter.value()),
            .b = 0U,
            .c = static_cast<std::uint16_t>(lp->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
      case InstructionKind::Copy: {
        const auto* cp = &InstructionGet<CopyInstruction>(ins);
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::Copy,
            .flags = 0U,
            .a = resolve_reg(cp->input),
            .b = 0U,
            .c = static_cast<std::uint16_t>(cp->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
      case InstructionKind::RealAffinity: {
        const auto* ra = &InstructionGet<RealAffinityInstruction>(ins);
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::RealAffinity,
            .flags = 0U,
            .a = resolve_reg(ra->input),
            .b = 0U,
            .c = static_cast<std::uint16_t>(ra->output.value()),
            .d = 0U,
            .orig_pc = pc,
        });
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }
      case InstructionKind::Next: {
        const auto* nxt = &InstructionGet<NextInstruction>(ins);
        const ReadCursorDescriptor& desc = program_->cursor(nxt->cursor);
        if ((desc.storage == CursorStorageKind::RowIdTable ||
             desc.storage == CursorStorageKind::Index ||
             desc.storage == CursorStorageKind::EphemeralTable ||
             desc.storage == CursorStorageKind::EphemeralIndex) &&
            nxt->cursor.value() <= kMaxFastId) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::Next,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(nxt->cursor.value()),
              .b = pending_steps,
              .c = 0U,
              .d = nxt->next_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::CallScalar: {
        const auto* cs = &InstructionGet<CallScalarInstruction>(ins);
        if (pc < resolved_call_slots_.size() && cs->argument_count <= kMaxFastId) {
          const std::uint32_t slot = resolved_call_slots_[pc];
          if (slot != kNoResolvedCallSlot && resolved_calls_[slot].is_pure_builtin) {
            fast_ops_.ops.push_back(FastOp{
                .op = FastOpCode::CallScalar,
                .flags = static_cast<std::uint8_t>(resolved_calls_[slot].builtin_kind),
                .a = static_cast<std::uint16_t>(cs->first_argument.value()),
                .b = static_cast<std::uint16_t>(cs->argument_count),
                .c = static_cast<std::uint16_t>(cs->output.value()),
                .d = slot,
                .orig_pc = pc,
            });
            ++pending_steps;
            if (pending_steps >= kStepFlushThreshold) {
              flush_pending_steps(pc);
            }
            continue;
          }
        }
        break;
      }
      case InstructionKind::CallColumnScalar: {
        const auto* ccs = &InstructionGet<CallColumnScalarInstruction>(ins);
        if (pc < resolved_call_slots_.size()) {
          const std::uint32_t slot = resolved_call_slots_[pc];
          if (slot != kNoResolvedCallSlot && resolved_calls_[slot].is_pure_builtin) {
            const BuiltinScalarKind bkind = resolved_calls_[slot].builtin_kind;
            const ReadCursorDescriptor& desc = program_->cursor(ccs->cursor);
            const CursorFieldSource& src = desc.fields[ccs->field.value()];
            if ((bkind == BuiltinScalarKind::Length || bkind == BuiltinScalarKind::OctetLength ||
                 bkind == BuiltinScalarKind::Typeof) &&
                (desc.storage == CursorStorageKind::RowIdTable ||
                 desc.storage == CursorStorageKind::Index) &&
                src.kind == CursorFieldSourceKind::RecordField && src.record_field <= kMaxFastId) {
              const auto cur_id = static_cast<std::uint16_t>(ccs->cursor.value());
              const auto flags = static_cast<std::uint8_t>(
                  (static_cast<std::uint32_t>(bkind) << 1U) | (ccs->real_affinity ? 1U : 0U) |
                  (cursor_record_reads[cur_id] >= 2U ? kFastOpFlagCallColUseCache
                                                     : std::uint8_t{0U}));
              fast_ops_.ops.push_back(FastOp{
                  .op = FastOpCode::CallColumnScalar,
                  .flags = flags,
                  .a = cur_id,
                  .b = static_cast<std::uint16_t>(src.record_field),
                  .c = static_cast<std::uint16_t>(ccs->output.value()),
                  .d = ccs->argument.value(),
                  .orig_pc = pc,
              });
              ++pending_steps;
              if (pending_steps >= kStepFlushThreshold) {
                flush_pending_steps(pc);
              }
              continue;
            }
          }
        }
        break;
      }
      case InstructionKind::StepAggregate: {
        const auto* sa = &InstructionGet<StepAggregateInstruction>(ins);
        const AggregateDescriptor& desc = program_->aggregate(sa->aggregate);
        if (!sa->effect_output.has_value() && desc.argument_count <= kMaxFastId) {
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::StepAggregate,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(sa->aggregate.value()),
              .b = static_cast<std::uint16_t>(sa->first_argument.value()),
              .c = static_cast<std::uint16_t>(desc.argument_count),
              .d = 0U,
              .orig_pc = pc,
          });
          // A custom aggregate could re-entrantly mutate cursors; conservatively clear CSE cache.
          raw_field_cache.clear();
          real_field_cache.clear();
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::StepHashGroup: {
        const auto* shg = &InstructionGet<StepHashGroupInstruction>(ins);
        if (shg->hash_group.value() <= kMaxFastId && shg->first_value.value() <= kMaxFastId &&
            shg->value_count <= kMaxFastId) {
          const auto& cfg = hash_group_configs_[shg->hash_group.value()];
          bool pure_hg = cfg.all_aggregates_pure_builtin;
          if (pure_hg) {
            for (const auto& kc : cfg.key_columns) {
              if (kc.kind == vm_detail::HashGroupCollationKind::Custom) {
                pure_hg = false;
                break;
              }
            }
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::StepHashGroup,
              .flags = pure_hg ? std::uint8_t{1U} : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(shg->hash_group.value()),
              .b = static_cast<std::uint16_t>(shg->first_value.value()),
              .c = static_cast<std::uint16_t>(shg->value_count),
              .d = 0U,
              .orig_pc = pc,
          });
          if (!pure_hg) {
            raw_field_cache.clear();
            real_field_cache.clear();
          }
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::OpenAggregate:
      case InstructionKind::FinalizeAggregate:
      case InstructionKind::ResetAggregate:
      case InstructionKind::CloseAggregate: {
        std::uint8_t aflag = vm_detail::kFastOpFlagAggOpen;
        std::uint32_t agg_id = 0U;
        std::uint32_t out_reg = 0U;
        if (kind == InstructionKind::OpenAggregate) {
          agg_id = InstructionGet<OpenAggregateInstruction>(ins).aggregate.value();
        } else if (kind == InstructionKind::FinalizeAggregate) {
          const auto& op = InstructionGet<FinalizeAggregateInstruction>(ins);
          aflag = vm_detail::kFastOpFlagAggFinalize;
          agg_id = op.aggregate.value();
          out_reg = op.output.value();
        } else if (kind == InstructionKind::ResetAggregate) {
          aflag = vm_detail::kFastOpFlagAggReset;
          agg_id = InstructionGet<ResetAggregateInstruction>(ins).aggregate.value();
        } else {
          aflag = vm_detail::kFastOpFlagAggClose;
          agg_id = InstructionGet<CloseAggregateInstruction>(ins).aggregate.value();
        }
        if (agg_id <= kMaxFastId && out_reg <= kMaxFastId && agg_id < aggregates_.size() &&
            aggregates_[agg_id].function != nullptr &&
            aggregates_[agg_id].function->builtin_kind() != BuiltinAggregateKind::Other) {
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::AggregateControl,
              .flags = aflag,
              .a = static_cast<std::uint16_t>(agg_id),
              .b = 0U,
              .c = static_cast<std::uint16_t>(out_reg),
              .d = 0U,
              .orig_pc = pc,
          });
          raw_field_cache.clear();
          real_field_cache.clear();
          if (++pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::MustBeInteger: {
        const auto& mbi = InstructionGet<MustBeIntegerInstruction>(ins);
        if (mbi.input.value() <= kMaxFastId && mbi.output.value() <= kMaxFastId) {
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::MustBeInteger,
              .flags = 0U,
              .a = resolve_reg(mbi.input),
              .b = 0U,
              .c = static_cast<std::uint16_t>(mbi.output.value()),
              .d = 0U,
              .orig_pc = pc,
          });
          if (++pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::ApplyAffinity: {
        const auto* aff = &InstructionGet<ApplyAffinityInstruction>(ins);
        if (aff->input.value() <= kMaxFastId && aff->output.value() <= kMaxFastId) {
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ApplyAffinity,
              .flags = static_cast<std::uint8_t>(aff->affinity),
              .a = static_cast<std::uint16_t>(aff->input.value()),
              .b = 0U,
              .c = static_cast<std::uint16_t>(aff->output.value()),
              .d = 0U,
              .orig_pc = pc,
          });
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::CheckHashJoin: {
        const auto* chj = &InstructionGet<CheckHashJoinInstruction>(ins);
        if (chj->hash_join.value() <= kMaxFastId && chj->ready_target.value() <= kMaxFastId) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::CheckHashJoin,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(chj->hash_join.value()),
              .b = static_cast<std::uint16_t>(chj->ready_target.value()),
              .c = pending_steps,
              .d = chj->empty_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::BuildHashJoin: {
        const auto* bhj = &InstructionGet<BuildHashJoinInstruction>(ins);
        if (bhj->hash_join.value() <= kMaxFastId && bhj->first_value.value() <= kMaxFastId &&
            bhj->value_count <= kMaxFastId) {
          const bool pure_hj =
              hash_join_configs_[bhj->hash_join.value()].all_keys_builtin_collation;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::BuildHashJoin,
              .flags = pure_hj ? kFastOpFlagHashJoinPure : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(bhj->hash_join.value()),
              .b = static_cast<std::uint16_t>(bhj->first_value.value()),
              .c = static_cast<std::uint16_t>(bhj->value_count),
              .d = 0U,
              .orig_pc = pc,
          });
          if (!pure_hj) {
            raw_field_cache.clear();
            real_field_cache.clear();
          }
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::ProbeHashJoin: {
        const auto* phj = &InstructionGet<ProbeHashJoinInstruction>(ins);
        if (phj->hash_join.value() <= kMaxFastId && phj->first_key.value() <= kMaxFastId &&
            phj->key_count <= kMaxFastId) {
          const bool pure_hj =
              hash_join_configs_[phj->hash_join.value()].all_keys_builtin_collation;
          // Flush pending steps (including this probe) BEFORE emitting the branch so miss jumps
          // never drop step counts.
          ++pending_steps;
          flush_pending_steps(pc);
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ProbeHashJoin,
              .flags = pure_hj ? kFastOpFlagHashJoinPure : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(phj->hash_join.value()),
              .b = static_cast<std::uint16_t>(phj->first_key.value()),
              .c = static_cast<std::uint16_t>(phj->key_count),
              .d = phj->missing_target.value(),
              .orig_pc = pc,
          });
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::NextHashJoin: {
        const auto* nhj = &InstructionGet<NextHashJoinInstruction>(ins);
        if (nhj->hash_join.value() <= kMaxFastId) {
          const bool pure_hj =
              hash_join_configs_[nhj->hash_join.value()].all_keys_builtin_collation;
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::NextHashJoin,
              .flags = pure_hj ? kFastOpFlagHashJoinPure : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(nhj->hash_join.value()),
              .b = pending_steps,
              .c = 0U,
              .d = nhj->next_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::ReadHashJoinField: {
        const auto* rhj = &InstructionGet<ReadHashJoinFieldInstruction>(ins);
        if (rhj->hash_join.value() <= kMaxFastId && rhj->field <= kMaxFastId &&
            rhj->output.value() <= kMaxFastId) {
          std::uint8_t flags = 0U;
          bool fused_real = false;
          if (pc + 1U < n && insn_info[pc + 1U].is_leader == 0U) {
            if (const auto* real_aff_ins = InstructionAs<RealAffinityInstruction>(&insns[pc + 1U]);
                real_aff_ins != nullptr && real_aff_ins->input == rhj->output &&
                real_aff_ins->output == rhj->output) {
              flags |= kFastOpFlagReadFieldRealAffinity;
              fused_real = true;
            }
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ReadHashJoinField,
              .flags = flags,
              .a = static_cast<std::uint16_t>(rhj->hash_join.value()),
              .b = static_cast<std::uint16_t>(rhj->field),
              .c = static_cast<std::uint16_t>(rhj->output.value()),
              .d = 0U,
              .orig_pc = pc,
          });
          ++pending_steps;
          if (fused_real) {
            fast_ops_.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(fast_ops_.ops.size());
            ++pending_steps;
            ++pc;
          }
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::NullHashJoin: {
        const auto* nl = &InstructionGet<NullHashJoinInstruction>(ins);
        if (nl->hash_join.value() <= kMaxFastId) {
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::NullHashJoin,
              .flags = nl->enabled ? std::uint8_t{1U} : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(nl->hash_join.value()),
              .b = 0U,
              .c = 0U,
              .d = 0U,
              .orig_pc = pc,
          });
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::Previous: {
        const auto* prv = &InstructionGet<PreviousInstruction>(ins);
        const ReadCursorDescriptor& desc = program_->cursor(prv->cursor);
        if (desc.storage == CursorStorageKind::RowIdTable ||
            desc.storage == CursorStorageKind::Index) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::Previous,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(prv->cursor.value()),
              .b = pending_steps,
              .c = 0U,
              .d = prv->previous_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::SeekRowId: {
        const auto* srid = &InstructionGet<SeekRowIdInstruction>(ins);
        if (srid->mode == RowIdSeekMode::Equal && srid->cursor.value() <= kMaxFastId &&
            srid->key.value() <= kMaxFastId) {
          ++pending_steps;
          const std::uint8_t peek_flag = (srid->cursor.value() < cursor_peek_eligible.size() &&
                                          cursor_peek_eligible[srid->cursor.value()] != 0U)
                                             ? kFastOpFlagSeekPeekOnly
                                             : std::uint8_t{0U};
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::SeekRowIdEqual,
              .flags = peek_flag,
              .a = static_cast<std::uint16_t>(srid->cursor.value()),
              .b = static_cast<std::uint16_t>(srid->key.value()),
              .c = pending_steps,
              .d = srid->missing_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::SeekTableRowId: {
        const auto* strid = &InstructionGet<SeekTableRowIdInstruction>(ins);
        if (strid->without_rowid_pk_count == 0U && strid->cursor.value() <= kMaxFastId &&
            strid->key.value() <= kMaxFastId) {
          ++pending_steps;
          const std::uint8_t peek_flag = (strid->cursor.value() < cursor_peek_eligible.size() &&
                                          cursor_peek_eligible[strid->cursor.value()] != 0U)
                                             ? kFastOpFlagSeekPeekOnly
                                             : std::uint8_t{0U};
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::SeekTableRowId,
              .flags = peek_flag,
              .a = static_cast<std::uint16_t>(strid->cursor.value()),
              .b = static_cast<std::uint16_t>(strid->key.value()),
              .c = pending_steps,
              .d = 0U,
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::InsertRelation: {
        const auto* irel = &InstructionGet<InsertRelationInstruction>(ins);
        const auto& rdesc = program_->relation(irel->relation);
        const bool rel_mem = rdesc.relation_purpose == RelationPurpose::Membership ||
                             rdesc.relation_purpose == RelationPurpose::ReusableMembership ||
                             rdesc.relation_purpose == RelationPurpose::ScopedMembership ||
                             rdesc.relation_purpose == RelationPurpose::OrderedLookup;
        const bool rel_mat = rdesc.relation_purpose == RelationPurpose::Materialized;
        const bool rel_queue = rdesc.relation_purpose == RelationPurpose::Queue;
        if ((rel_mem || rel_mat || rel_queue) && irel->relation.value() <= kMaxFastId &&
            irel->first_value.value() <= kMaxFastId && irel->value_count <= kMaxFastId) {
          flush_pending_steps(pc);
          bool pure_rel = true;
          for (const auto& kc : rdesc.key_columns) {
            const std::uint32_t cidx = kc.collation.value();
            if (cidx >= resolved_collations_.size() ||
                !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
              pure_rel = false;
              break;
            }
          }
          std::uint8_t flags = pure_rel ? kFastOpFlagRelPure : std::uint8_t{0U};
          if (rel_mat) {
            flags |= vm_detail::kFastOpFlagRelMaterialized;
          } else if (rel_queue) {
            flags |= vm_detail::kFastOpFlagRelQueue;
          } else if (irel->mode == RelationInsertMode::ReplaceExisting) {
            flags |= kFastOpFlagRelReplace;
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::InsertRelation,
              .flags = flags,
              .a = static_cast<std::uint16_t>(irel->relation.value()),
              .b = static_cast<std::uint16_t>(irel->first_value.value()),
              .c = static_cast<std::uint16_t>(irel->value_count),
              .d = irel->duplicate_target.value(),
              .orig_pc = pc,
          });
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::DeleteRelation: {
        const auto* drel = &InstructionGet<DeleteRelationInstruction>(ins);
        if (drel->relation.value() <= kMaxFastId && drel->first_key.value() <= kMaxFastId &&
            drel->key_count <= kMaxFastId) {
          flush_pending_steps(pc);
          const auto& rdesc = program_->relation(drel->relation);
          bool pure_rel = true;
          for (const auto& kc : rdesc.key_columns) {
            const std::uint32_t cidx = kc.collation.value();
            if (cidx >= resolved_collations_.size() ||
                !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
              pure_rel = false;
              break;
            }
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::DeleteRelation,
              .flags = pure_rel ? kFastOpFlagRelPure : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(drel->relation.value()),
              .b = static_cast<std::uint16_t>(drel->first_key.value()),
              .c = static_cast<std::uint16_t>(drel->key_count),
              .d = 0U,
              .orig_pc = pc,
          });
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::PopRelation: {
        const auto* pop = &InstructionGet<PopRelationInstruction>(ins);
        if (pop->relation.value() <= kMaxFastId && pop->first_output.value() <= kMaxFastId &&
            pop->output_count <= kMaxFastId) {
          flush_pending_steps(pc);
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::PopRelation,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(pop->relation.value()),
              .b = static_cast<std::uint16_t>(pop->first_output.value()),
              .c = static_cast<std::uint16_t>(pop->output_count),
              .d = pop->empty_target.value(),
              .orig_pc = pc,
          });
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::SealRelation: {
        const auto* seal = &InstructionGet<SealRelationInstruction>(ins);
        if (seal->relation.value() <= kMaxFastId) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::SealRelation,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(seal->relation.value()),
              .b = pending_steps,
              .c = 0U,
              .d = 0U,
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::ResetRelation: {
        const auto* rst = &InstructionGet<ResetRelationInstruction>(ins);
        if (rst->relation.value() <= kMaxFastId) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ResetRelation,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(rst->relation.value()),
              .b = pending_steps,
              .c = 0U,
              .d = 0U,
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::Rewind: {
        const auto* rw = &InstructionGet<RewindInstruction>(ins);
        const ReadCursorDescriptor& cdesc = program_->cursor(rw->cursor);
        if (cdesc.storage == CursorStorageKind::EphemeralTable && cdesc.relation.has_value() &&
            rw->cursor.value() <= kMaxFastId && cdesc.relation->value() <= kMaxFastId) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::RewindRelation,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(rw->cursor.value()),
              .b = pending_steps,
              .c = static_cast<std::uint16_t>(cdesc.relation->value()),
              .d = rw->empty_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::ContainsRelation: {
        const auto* crel = &InstructionGet<ContainsRelationInstruction>(ins);
        if (crel->relation.value() <= kMaxFastId && crel->first_key.value() <= kMaxFastId &&
            crel->key_count <= kMaxFastId) {
          flush_pending_steps(pc);
          const auto& rdesc = program_->relation(crel->relation);
          bool pure_rel = true;
          for (const auto& kc : rdesc.key_columns) {
            const std::uint32_t cidx = kc.collation.value();
            if (cidx >= resolved_collations_.size() ||
                !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
              pure_rel = false;
              break;
            }
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ContainsRelation,
              .flags = pure_rel ? kFastOpFlagRelPure : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(crel->relation.value()),
              .b = static_cast<std::uint16_t>(crel->first_key.value()),
              .c = static_cast<std::uint16_t>(crel->key_count),
              .d = crel->found_target.value(),
              .orig_pc = pc,
          });
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::SeekIndex: {
        const auto* sidx = &InstructionGet<SeekIndexInstruction>(ins);
        const ReadCursorDescriptor& scdesc = program_->cursor(sidx->cursor);
        const bool is_ge = sidx->mode == IndexSeekMode::GreaterOrEqual;
        const bool is_gt = sidx->mode == IndexSeekMode::Greater &&
                           scdesc.storage == CursorStorageKind::EphemeralIndex;
        const bool is_le =
            (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) && sidx->mode == IndexSeekMode::LessOrEqual;
        if ((is_ge || is_gt || is_le) && sidx->key_count == 1U &&
            sidx->cursor.value() <= kMaxFastId && sidx->first_key.value() <= kMaxFastId) {
          ++pending_steps;
          const std::uint8_t sflags =
              is_le ? kFastOpFlagSeekIndexLe
                    : (is_gt ? vm_detail::kFastOpFlagSeekIndexGt : std::uint8_t{0U});
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::SeekIndex1,
              .flags = sflags,
              .a = static_cast<std::uint16_t>(sidx->cursor.value()),
              .b = static_cast<std::uint16_t>(sidx->first_key.value()),
              .c = pending_steps,
              .d = sidx->missing_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::CheckIndexRange: {
        const auto* chk = &InstructionGet<CheckIndexRangeInstruction>(ins);
        const ReadCursorDescriptor& cdesc = program_->cursor(chk->cursor);
        const bool has_index_key0 = !cdesc.index_columns.empty();
        const bool has_rel_key0 = cdesc.storage == CursorStorageKind::EphemeralIndex &&
                                  cdesc.relation.has_value() &&
                                  !program_->relation(*cdesc.relation).key_columns.empty();
        if (chk->key_count == 1U && chk->cursor.value() <= kMaxFastId &&
            chk->first_key.value() <= kMaxFastId && (has_index_key0 || has_rel_key0)) {
          ++pending_steps;
          auto flags =
              static_cast<std::uint8_t>((static_cast<std::uint8_t>(chk->mode) & 0x03U) << 1U);
          const BytecodeSortOrder ord =
              has_index_key0 ? cdesc.index_columns[0].order
                             : program_->relation(*cdesc.relation).key_columns[0].order;
          const std::uint32_t cidx =
              has_index_key0 ? cdesc.index_columns[0].collation.value()
                             : program_->relation(*cdesc.relation).key_columns[0].collation.value();
          if (ord == BytecodeSortOrder::Descending) {
            flags |= kFastOpFlagIndexDesc;
          }
          if (cidx < resolved_collations_.size() &&
              resolved_collations_[cidx] == &BinaryCollation()) {
            flags |= kFastOpFlagIndexBin;
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::CheckIndexRange1,
              .flags = flags,
              .a = static_cast<std::uint16_t>(chk->cursor.value()),
              .b = static_cast<std::uint16_t>(chk->first_key.value()),
              .c = pending_steps,
              .d = chk->end_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::InsertSorter: {
        const auto* isrt = &InstructionGet<InsertSorterInstruction>(ins);
        if (isrt->sorter.value() <= kMaxFastId && isrt->first_value.value() <= kMaxFastId &&
            isrt->value_count <= kMaxFastId) {
          flush_pending_steps(pc);
          const auto& sdesc = program_->sorter(isrt->sorter);
          bool pure_srt = true;
          for (const auto& kc : sdesc.key_columns) {
            const std::uint32_t cidx = kc.collation.value();
            if (cidx >= resolved_collations_.size() ||
                !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
              pure_srt = false;
              break;
            }
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::InsertSorter,
              .flags = pure_srt ? kFastOpFlagSorterPure : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(isrt->sorter.value()),
              .b = static_cast<std::uint16_t>(isrt->first_value.value()),
              .c = static_cast<std::uint16_t>(isrt->value_count),
              .d = 0U,
              .orig_pc = pc,
          });
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::ReadSorterField: {
        const auto* rsf = &InstructionGet<ReadSorterFieldInstruction>(ins);
        if (rsf->sorter.value() <= kMaxFastId && rsf->field <= kMaxFastId &&
            rsf->output.value() <= kMaxFastId) {
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ReadSorterField,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(rsf->sorter.value()),
              .b = static_cast<std::uint16_t>(rsf->field),
              .c = static_cast<std::uint16_t>(rsf->output.value()),
              .d = 0U,
              .orig_pc = pc,
          });
          ++pending_steps;
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
          continue;
        }
        break;
      }
      case InstructionKind::NextSorter: {
        const auto* nsrt = &InstructionGet<NextSorterInstruction>(ins);
        if (nsrt->sorter.value() <= kMaxFastId) {
          ++pending_steps;
          const auto& sdesc = program_->sorter(nsrt->sorter);
          bool pure_srt = true;
          for (const auto& kc : sdesc.key_columns) {
            const std::uint32_t cidx = kc.collation.value();
            if (cidx >= resolved_collations_.size() ||
                !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
              pure_srt = false;
              break;
            }
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::NextSorter,
              .flags = pure_srt ? kFastOpFlagSorterPure : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(nsrt->sorter.value()),
              .b = 0U,
              .c = pending_steps,
              .d = nsrt->next_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::OpenRead: {
        const auto* orc = &InstructionGet<OpenReadCursorInstruction>(ins);
        const ReadCursorDescriptor& cdesc = program_->cursor(orc->cursor);
        if (orc->cursor.value() <= kMaxFastId && cdesc.record_field_count <= kMaxFastId) {
          if (cdesc.database_index == 0U && (cdesc.storage == CursorStorageKind::RowIdTable ||
                                             cdesc.storage == CursorStorageKind::Index)) {
            ++pending_steps;
            fast_ops_.ops.push_back(FastOp{
                .op = FastOpCode::OpenRead,
                .flags = cdesc.storage == CursorStorageKind::RowIdTable ? kFastOpFlagOpenReadTable
                                                                        : std::uint8_t{0U},
                .a = static_cast<std::uint16_t>(orc->cursor.value()),
                .b = pending_steps,
                .c = static_cast<std::uint16_t>(cdesc.record_field_count),
                .d = cdesc.root_page.value(),
                .orig_pc = pc,
            });
            pending_steps = 0U;
            raw_field_cache.clear();
            real_field_cache.clear();
            continue;
          }
          if ((cdesc.storage == CursorStorageKind::EphemeralTable ||
               cdesc.storage == CursorStorageKind::EphemeralIndex) &&
              cdesc.relation.has_value() && cdesc.relation->value() <= kMaxFastId) {
            ++pending_steps;
            fast_ops_.ops.push_back(FastOp{
                .op = FastOpCode::OpenRead,
                .flags = vm_detail::kFastOpFlagOpenReadRelation,
                .a = static_cast<std::uint16_t>(orc->cursor.value()),
                .b = pending_steps,
                .c = static_cast<std::uint16_t>(cdesc.record_field_count),
                .d = cdesc.relation->value(),
                .orig_pc = pc,
            });
            pending_steps = 0U;
            raw_field_cache.clear();
            real_field_cache.clear();
            continue;
          }
        }
        break;
      }
      case InstructionKind::Close: {
        const auto* cc = &InstructionGet<CloseCursorInstruction>(ins);
        const ReadCursorDescriptor& cdesc = program_->cursor(cc->cursor);
        const bool is_rel = cdesc.storage == CursorStorageKind::EphemeralTable ||
                            cdesc.storage == CursorStorageKind::EphemeralIndex;
        if ((cdesc.storage == CursorStorageKind::RowIdTable ||
             cdesc.storage == CursorStorageKind::Index || is_rel) &&
            cc->cursor.value() <= kMaxFastId) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::Close,
              .flags = is_rel ? vm_detail::kFastOpFlagCloseRelation : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(cc->cursor.value()),
              .b = pending_steps,
              .c = 0U,
              .d = 0U,
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::NullRow: {
        const auto* nr = &InstructionGet<NullRowInstruction>(ins);
        const ReadCursorDescriptor& cdesc = program_->cursor(nr->cursor);
        if ((cdesc.storage == CursorStorageKind::RowIdTable ||
             cdesc.storage == CursorStorageKind::Index ||
             cdesc.storage == CursorStorageKind::EphemeralTable ||
             cdesc.storage == CursorStorageKind::EphemeralIndex) &&
            nr->cursor.value() <= kMaxFastId) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::NullRow,
              .flags = nr->enabled ? std::uint8_t{1U} : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(nr->cursor.value()),
              .b = pending_steps,
              .c = 0U,
              .d = 0U,
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::CheckTopN: {
        const auto* ctn = &InstructionGet<CheckTopNInstruction>(ins);
        if (ctn->top_n.value() <= kMaxFastId && ctn->first_key.value() <= kMaxFastId &&
            ctn->key_count <= kMaxFastId) {
          flush_pending_steps(pc);
          const auto& tdesc = program_->top_n(ctn->top_n);
          bool pure_topn = true;
          for (const auto& kc : tdesc.key_columns) {
            const std::uint32_t cidx = kc.collation.value();
            if (cidx >= resolved_collations_.size() ||
                !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
              pure_topn = false;
              break;
            }
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::CheckTopN,
              .flags = pure_topn ? kFastOpFlagTopNPure : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(ctn->top_n.value()),
              .b = static_cast<std::uint16_t>(ctn->first_key.value()),
              .c = static_cast<std::uint16_t>(ctn->key_count),
              .d = ctn->rejected_target.value(),
              .orig_pc = pc,
          });
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::InsertTopN: {
        const auto* itn = &InstructionGet<InsertTopNInstruction>(ins);
        if (itn->top_n.value() <= kMaxFastId && itn->first_value.value() <= kMaxFastId &&
            itn->value_count <= kMaxFastId) {
          flush_pending_steps(pc);
          const auto& tdesc = program_->top_n(itn->top_n);
          bool pure_topn = true;
          for (const auto& kc : tdesc.key_columns) {
            const std::uint32_t cidx = kc.collation.value();
            if (cidx >= resolved_collations_.size() ||
                !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
              pure_topn = false;
              break;
            }
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::InsertTopN,
              .flags = pure_topn ? kFastOpFlagTopNPure : std::uint8_t{0U},
              .a = static_cast<std::uint16_t>(itn->top_n.value()),
              .b = static_cast<std::uint16_t>(itn->first_value.value()),
              .c = static_cast<std::uint16_t>(itn->value_count),
              .d = 0U,
              .orig_pc = pc,
          });
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::CheckRelationMembership: {
        const auto* crm = &InstructionGet<CheckRelationMembershipInstruction>(ins);
        if (crm->relation.value() <= kMaxFastId) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::CheckRelationMembership,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(crm->relation.value()),
              .b = pending_steps,
              .c = 0U,
              .d = crm->ready_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::ProbeRelationMembership: {
        const auto* prm = &InstructionGet<ProbeRelationMembershipInstruction>(ins);
        if (prm->relation.value() <= kMaxFastId && prm->key.value() <= kMaxFastId &&
            prm->found_target.value() <= kMaxFastId) {
          flush_pending_steps(pc);
          const auto& rdesc = program_->relation(prm->relation);
          bool pure_rel = true;
          for (const auto& kc : rdesc.key_columns) {
            const std::uint32_t cidx = kc.collation.value();
            if (cidx >= resolved_collations_.size() ||
                !IsBuiltinCollationPtr(resolved_collations_[cidx])) {
              pure_rel = false;
              break;
            }
          }
          std::uint8_t flags = pure_rel ? kFastOpFlagRelPure : std::uint8_t{0U};
          if (prm->missing_target == prm->null_target) {
            flags |= kFastOpFlagProbeRelSameNull;
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ProbeRelationMembership,
              .flags = flags,
              .a = static_cast<std::uint16_t>(prm->relation.value()),
              .b = static_cast<std::uint16_t>(prm->key.value()),
              .c = static_cast<std::uint16_t>(prm->found_target.value()),
              .d = prm->missing_target.value(),
              .orig_pc = pc,
          });
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::OpenWrite:
      case InstructionKind::CloseWrite:
      case InstructionKind::ResolveInsertRowId:
      case InstructionKind::CheckInsertRowId:
      case InstructionKind::BuildTableRecord:
      case InstructionKind::InsertTable:
      case InstructionKind::UpdateTable:
      case InstructionKind::UpdateCurrentTable:
      case InstructionKind::DeleteTable:
      case InstructionKind::InsertIndex:
      case InstructionKind::DeleteIndex: {
        const auto emit_write = [&](FastOp fop, bool clear_cse) {
          ++pending_steps;
          fast_ops_.ops.push_back(fop);
          if (clear_cse) {
            raw_field_cache.clear();
            real_field_cache.clear();
          }
          if (pending_steps >= kStepFlushThreshold) {
            flush_pending_steps(pc);
          }
        };
        if (const auto* ow = InstructionAs<OpenWriteCursorInstruction>(&ins); ow != nullptr) {
          emit_write(FastOp{.op = FastOpCode::OpenWrite,
                            .flags = 0U,
                            .a = static_cast<std::uint16_t>(ow->cursor.value()),
                            .b = 0U,
                            .c = 0U,
                            .d = 0U,
                            .orig_pc = pc},
                     true);
          continue;
        }
        if (const auto* cw = InstructionAs<CloseWriteCursorInstruction>(&ins); cw != nullptr) {
          emit_write(FastOp{.op = FastOpCode::CloseWrite,
                            .flags = 0U,
                            .a = static_cast<std::uint16_t>(cw->cursor.value()),
                            .b = 0U,
                            .c = 0U,
                            .d = 0U,
                            .orig_pc = pc},
                     true);
          continue;
        }
        if (const auto* rir = InstructionAs<ResolveInsertRowIdInstruction>(&ins);
            rir != nullptr && !rir->autoinc_max.has_value()) {
          emit_write(FastOp{.op = FastOpCode::ResolveInsertRowId,
                            .flags = 0U,
                            .a = resolve_reg(rir->input),
                            .b = 0U,
                            .c = static_cast<std::uint16_t>(rir->output.value()),
                            .d = 0U,
                            .orig_pc = pc},
                     false);
          continue;
        }
        if (const auto* cir = InstructionAs<CheckInsertRowIdInstruction>(&ins); cir != nullptr) {
          emit_write(FastOp{.op = FastOpCode::CheckInsertRowId,
                            .flags = 0U,
                            .a = static_cast<std::uint16_t>(cir->cursor.value()),
                            .b = resolve_reg(cir->rowid),
                            .c = 0U,
                            .d = 0U,
                            .orig_pc = pc},
                     false);
          continue;
        }
        if (const auto* btr = InstructionAs<BuildTableRecordInstruction>(&ins); btr != nullptr) {
          emit_write(FastOp{.op = FastOpCode::BuildTableRecord,
                            .flags = static_cast<std::uint8_t>(btr->affinity_mode),
                            .a = static_cast<std::uint16_t>(btr->cursor.value()),
                            .b = static_cast<std::uint16_t>(btr->first_value.value()),
                            .c = static_cast<std::uint16_t>(btr->output.value()),
                            .d = btr->value_count,
                            .orig_pc = pc},
                     false);
          continue;
        }
        if (const auto* it = InstructionAs<InsertTableInstruction>(&ins); it != nullptr) {
          emit_write(FastOp{.op = FastOpCode::InsertTable,
                            .flags = 0U,
                            .a = static_cast<std::uint16_t>(it->cursor.value()),
                            .b = resolve_reg(it->rowid),
                            .c = resolve_reg(it->record),
                            .d = 0U,
                            .orig_pc = pc},
                     true);
          continue;
        }
        if (const auto* ut = InstructionAs<UpdateTableInstruction>(&ins); ut != nullptr) {
          emit_write(FastOp{.op = FastOpCode::UpdateTable,
                            .flags = 0U,
                            .a = static_cast<std::uint16_t>(ut->cursor.value()),
                            .b = resolve_reg(ut->old_rowid),
                            .c = resolve_reg(ut->record),
                            .d = resolve_reg(ut->new_rowid),
                            .orig_pc = pc},
                     true);
          continue;
        }
        if (const auto* uct = InstructionAs<UpdateCurrentTableInstruction>(&ins); uct != nullptr) {
          emit_write(FastOp{.op = FastOpCode::UpdateCurrentTable,
                            .flags = 0U,
                            .a = static_cast<std::uint16_t>(uct->cursor.value()),
                            .b = resolve_reg(uct->record),
                            .c = 0U,
                            .d = 0U,
                            .orig_pc = pc},
                     true);
          continue;
        }
        if (const auto* dt = InstructionAs<DeleteTableInstruction>(&ins); dt != nullptr) {
          emit_write(FastOp{.op = FastOpCode::DeleteTable,
                            .flags = 0U,
                            .a = static_cast<std::uint16_t>(dt->cursor.value()),
                            .b = resolve_reg(dt->rowid),
                            .c = 0U,
                            .d = 0U,
                            .orig_pc = pc},
                     true);
          continue;
        }
        if (const auto* ii = InstructionAs<InsertIndexInstruction>(&ins);
            ii != nullptr && ii->value_count <= kMaxFastId) {
          emit_write(FastOp{.op = FastOpCode::InsertIndex,
                            .flags = 0U,
                            .a = static_cast<std::uint16_t>(ii->cursor.value()),
                            .b = static_cast<std::uint16_t>(ii->first_value.value()),
                            .c = static_cast<std::uint16_t>(ii->value_count),
                            .d = 0U,
                            .orig_pc = pc},
                     true);
          continue;
        }
        if (const auto* di = InstructionAs<DeleteIndexInstruction>(&ins);
            di != nullptr && di->value_count <= kMaxFastId) {
          emit_write(FastOp{.op = FastOpCode::DeleteIndex,
                            .flags = 0U,
                            .a = static_cast<std::uint16_t>(di->cursor.value()),
                            .b = static_cast<std::uint16_t>(di->first_value.value()),
                            .c = static_cast<std::uint16_t>(di->value_count),
                            .d = 0U,
                            .orig_pc = pc},
                     true);
          continue;
        }
        break;
      }
      case InstructionKind::CheckRowIdExists: {
        const auto* cre = &InstructionGet<CheckRowIdExistsInstruction>(ins);
        if (!cre->ignored_rowid.has_value()) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::CheckRowIdExists,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(cre->cursor.value()),
              .b = resolve_reg(cre->rowid),
              .c = pending_steps,
              .d = cre->not_found_target.value(),
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::DeleteCurrentTable: {
        const auto* dct = &InstructionGet<DeleteCurrentTableInstruction>(ins);
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::DeleteCurrentTable,
            .flags = 0U,
            .a = static_cast<std::uint16_t>(dct->cursor.value()),
            .b = 0U,
            .c = pending_steps,
            .d = dct->exhausted_target.value(),
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
      case InstructionKind::ResultRow: {
        const auto* row = &InstructionGet<ResultRowInstruction>(ins);
        if (row->count <= kMaxFastId) {
          ++pending_steps;
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ResultRow,
              .flags = 0U,
              .a = static_cast<std::uint16_t>(row->first.value()),
              .b = static_cast<std::uint16_t>(row->count),
              .c = pending_steps,
              .d = 0U,
              .orig_pc = pc,
          });
          pending_steps = 0U;
          raw_field_cache.clear();
          real_field_cache.clear();
          continue;
        }
        break;
      }
      case InstructionKind::Halt: {
        ++pending_steps;
        fast_ops_.ops.push_back(FastOp{
            .op = FastOpCode::Halt,
            .flags = 0U,
            .a = pending_steps,
            .b = 0U,
            .c = 0U,
            .d = 0U,
            .orig_pc = pc,
        });
        pending_steps = 0U;
        raw_field_cache.clear();
        real_field_cache.clear();
        continue;
      }
      default:
        break;
    }

    // Fallback to original instruction dispatch.
    ++pending_steps;
    fast_ops_.ops.push_back(FastOp{
        .op = FastOpCode::FallbackOrig,
        .flags = 0U,
        .a = pending_steps,
        .b = 0U,
        .c = 0U,
        .d = 0U,
        .orig_pc = pc,
    });
    pending_steps = 0U;
    if (!IsPureValueInstruction(kind)) {
      raw_field_cache.clear();
      real_field_cache.clear();
    }
  }

  flush_pending_steps(static_cast<std::uint32_t>(n));
  fast_ops_.orig_to_fast_pc[n] = static_cast<std::uint32_t>(fast_ops_.ops.size());

  // Patch jump targets from original PCs to compacted FastOp PCs and mark backward edges.
  vm_detail::PatchFastOpJumps(fast_ops_.ops, fast_ops_.orig_to_fast_pc);
  // Post-pass: mark single-epoch non-escaping ReadField and Substr FastOps for zero-copy
  // ephemeral borrowing (kFlagEphemeralBorrow) directly into the pinned cursor leaf page.
  const std::size_t nf = fast_ops_.ops.size();
  if (nf > 0U && nregs > 0U) {
    SmallBuffer<FastInsnPass2, 256U> fast_insn(nf, FastInsnPass2{});
    fast_insn[0].is_leader = 1U;
    // Propagate all original basic-block leaders (including jump targets of FallbackOrig
    // instructions such as SeekRowId, SeekIndex, Once, Previous, Rewind, CheckIndexRange, etc.).
    for (std::size_t orig_pc = 0U; orig_pc < n; ++orig_pc) {
      if (insn_info[orig_pc].is_leader != 0U) {
        const std::uint32_t target_fpc = fast_ops_.orig_to_fast_pc[orig_pc];
        if (target_fpc < nf) {
          fast_insn[target_fpc].is_leader = 1U;
        }
      }
    }
    for (std::uint32_t fpc = 0U; fpc < nf; ++fpc) {
      const FastOp& fop = fast_ops_.ops[fpc];
      switch (fop.op) {
        case FastOpCode::Jump:
        case FastOpCode::JumpIfTrue:
        case FastOpCode::JumpIfFalse:
        case FastOpCode::JumpIfTrueOrNull:
        case FastOpCode::JumpIfFalseOrNull:
        case FastOpCode::JumpIfNull:
        case FastOpCode::JumpIfNotNull:
        case FastOpCode::JumpIfCmpEq:
        case FastOpCode::JumpIfCmpNe:
        case FastOpCode::JumpIfCmpLt:
        case FastOpCode::JumpIfCmpLe:
        case FastOpCode::JumpIfCmpGt:
        case FastOpCode::JumpIfCmpGe:
        case FastOpCode::JumpIfCmpIs:
        case FastOpCode::JumpIfCmpIsNot:
        case FastOpCode::Next:
        case FastOpCode::Previous:
        case FastOpCode::SeekRowIdEqual:
        case FastOpCode::SeekIndex1:
        case FastOpCode::CheckIndexRange1:
        case FastOpCode::InsertRelation:
        case FastOpCode::PopRelation:
        case FastOpCode::RewindRelation:
        case FastOpCode::ContainsRelation:
        case FastOpCode::CheckRelationMembership:
        case FastOpCode::NextSorter:
        case FastOpCode::CheckTopN:
        case FastOpCode::ProbeHashJoin:
        case FastOpCode::NextHashJoin:
        case FastOpCode::CheckRowIdExists:
        case FastOpCode::DeleteCurrentTable:
          if (fop.d < nf) {
            fast_insn[fop.d].is_leader = 1U;
          }
          if (static_cast<std::size_t>(fpc) + 1U < nf) {
            fast_insn[fpc + 1U].is_leader = 1U;
          }
          break;
        case FastOpCode::ProbeRelationMembership:
          if (fop.c < nf) {
            fast_insn[fop.c].is_leader = 1U;
          }
          if (fop.d < nf) {
            fast_insn[fop.d].is_leader = 1U;
          }
          if (static_cast<std::size_t>(fpc) + 1U < nf) {
            fast_insn[fpc + 1U].is_leader = 1U;
          }
          break;
        case FastOpCode::CheckHashJoin:
          if (fop.b < nf) {
            fast_insn[fop.b].is_leader = 1U;
          }
          if (fop.d < nf) {
            fast_insn[fop.d].is_leader = 1U;
          }
          if (static_cast<std::size_t>(fpc) + 1U < nf) {
            fast_insn[fpc + 1U].is_leader = 1U;
          }
          break;
        case FastOpCode::ResultRow:
        case FastOpCode::Halt:
        case FastOpCode::FallbackOrig:
          if (static_cast<std::size_t>(fpc) + 1U < nf) {
            fast_insn[fpc + 1U].is_leader = 1U;
          }
          break;
        default:
          break;
      }
    }

    std::uint32_t cur_epoch = 0U;
    for (std::uint32_t fpc = 0U; fpc < nf; ++fpc) {
      const FastOp& fop = fast_ops_.ops[fpc];
      if (fast_insn[fpc].is_leader != 0U) {
        ++cur_epoch;
      }
      bool barrier = false;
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
          barrier = true;
          break;
        case FastOpCode::InsertRelation:
        case FastOpCode::DeleteRelation:
        case FastOpCode::ContainsRelation:
        case FastOpCode::ProbeRelationMembership:
          barrier = ((fop.flags & kFastOpFlagRelPure) == 0U);
          break;
        case FastOpCode::InsertSorter:
          barrier = ((fop.flags & kFastOpFlagSorterPure) == 0U);
          break;
        case FastOpCode::CheckTopN:
        case FastOpCode::InsertTopN:
          barrier = ((fop.flags & kFastOpFlagTopNPure) == 0U);
          break;
        case FastOpCode::StepHashGroup:
          barrier = (fop.flags == 0U);
          break;
        case FastOpCode::BuildHashJoin:
          barrier = ((fop.flags & kFastOpFlagHashJoinPure) == 0U);
          break;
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
          const auto& orig_cmp = InstructionGet<CompareInstruction>(insns[fop.orig_pc]);
          const std::uint32_t coll_idx = orig_cmp.collation.value();
          barrier = coll_idx >= resolved_collations_.size() ||
                    !IsBuiltinCollationPtr(resolved_collations_[coll_idx]);
          break;
        }
        default:
          break;
      }
      if (barrier) {
        ++cur_epoch;
        fast_insn[fpc].epoch = cur_epoch;
        ++cur_epoch;
      } else {
        fast_insn[fpc].epoch = cur_epoch;
      }
    }

    SmallBuffer<FastRegPass2, 64U> fast_reg(nregs, FastRegPass2{});

    const auto note_fast_write = [&](std::uint32_t r, std::uint32_t fpc) noexcept {
      if (r < nregs) {
        FastRegPass2& entry = fast_reg[r];
        ++entry.write_count;
        entry.def_pc = fpc;
        entry.def_epoch = fast_insn[fpc].epoch;
      }
    };
    const auto note_fast_read = [&](std::uint32_t r, std::uint32_t fpc) noexcept {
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

    for (std::uint32_t fpc = 0U; fpc < nf; ++fpc) {
      const FastOp& fop = fast_ops_.ops[fpc];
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
          note_fast_read(fop.a, fpc);
          note_fast_read(fop.b, fpc);
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::Negate:
        case FastOpCode::BitwiseNot:
        case FastOpCode::LogicalNot:
        case FastOpCode::Copy:
        case FastOpCode::RealAffinity:
        case FastOpCode::MustBeInteger:
          note_fast_read(fop.a, fpc);
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::ApplyAffinity:
          note_fast_read(fop.a, fpc);
          if (fop.a < nregs) {
            reg_info[fop.a].disqualified_borrow = 1U;
          }
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::JumpIfCmpEq:
        case FastOpCode::JumpIfCmpNe:
        case FastOpCode::JumpIfCmpLt:
        case FastOpCode::JumpIfCmpLe:
        case FastOpCode::JumpIfCmpGt:
        case FastOpCode::JumpIfCmpGe:
        case FastOpCode::JumpIfCmpIs:
        case FastOpCode::JumpIfCmpIsNot:
          note_fast_read(fop.a, fpc);
          note_fast_read(fop.b, fpc);
          break;
        case FastOpCode::JumpIfTrue:
        case FastOpCode::JumpIfFalse:
        case FastOpCode::JumpIfTrueOrNull:
        case FastOpCode::JumpIfFalseOrNull:
        case FastOpCode::JumpIfNull:
        case FastOpCode::JumpIfNotNull:
          note_fast_read(fop.a, fpc);
          break;
        case FastOpCode::LoadConstant:
        case FastOpCode::LoadParameter:
        case FastOpCode::ReadField:
        case FastOpCode::ReadRowId:
        case FastOpCode::ReadHashJoinField:
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::CallScalar:
          for (std::uint32_t i = 0U; i < fop.b; ++i) {
            note_fast_read(static_cast<std::uint32_t>(fop.a) + i, fpc);
          }
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::CallColumnScalar:
          note_fast_write(fop.d, fpc);
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::AggregateControl:
          if (fop.flags == vm_detail::kFastOpFlagAggFinalize) {
            note_fast_write(fop.c, fpc);
          }
          break;
        case FastOpCode::StepAggregate:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if (r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::StepHashGroup:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if (fop.flags == 0U && r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::BuildHashJoin:
        case FastOpCode::ProbeHashJoin:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if ((fop.flags & kFastOpFlagHashJoinPure) == 0U && r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::InsertRelation:
        case FastOpCode::DeleteRelation:
        case FastOpCode::ContainsRelation:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if ((fop.flags & kFastOpFlagRelPure) == 0U && r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::InsertSorter:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if ((fop.flags & kFastOpFlagSorterPure) == 0U && r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::CheckTopN:
        case FastOpCode::InsertTopN:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if ((fop.flags & kFastOpFlagTopNPure) == 0U && r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::ReadSorterField:
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::SeekRowIdEqual:
        case FastOpCode::SeekTableRowId:
        case FastOpCode::SeekIndex1:
        case FastOpCode::CheckIndexRange1:
        case FastOpCode::ProbeRelationMembership:
          note_fast_read(fop.b, fpc);
          if (fop.b < nregs) {
            reg_info[fop.b].disqualified_borrow = 1U;
          }
          break;
        case FastOpCode::PopRelation:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_write(r, fpc);
            if (r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::OpenRead:
        case FastOpCode::Close:
        case FastOpCode::NullRow:
        case FastOpCode::SealRelation:
        case FastOpCode::ResetRelation:
        case FastOpCode::RewindRelation:
        case FastOpCode::CheckRelationMembership:
        case FastOpCode::NextSorter:
        case FastOpCode::Previous:
        case FastOpCode::CheckHashJoin:
        case FastOpCode::NextHashJoin:
        case FastOpCode::NullHashJoin:
          break;
        case FastOpCode::ResultRow:
          for (std::uint32_t i = 0U; i < fop.b; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.a) + i;
            note_fast_read(r, fpc);
            if (r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::OpenWrite:
        case FastOpCode::CloseWrite:
        case FastOpCode::DeleteCurrentTable:
          break;
        case FastOpCode::ResolveInsertRowId:
          note_fast_read(fop.a, fpc);
          if (fop.a < nregs) {
            reg_info[fop.a].disqualified_borrow = 1U;
          }
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::CheckInsertRowId:
        case FastOpCode::CheckRowIdExists:
        case FastOpCode::UpdateCurrentTable:
        case FastOpCode::DeleteTable:
          note_fast_read(fop.b, fpc);
          if (fop.b < nregs) {
            reg_info[fop.b].disqualified_borrow = 1U;
          }
          break;
        case FastOpCode::BuildTableRecord:
          for (std::uint32_t i = 0U; i < fop.d; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if (r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          note_fast_write(fop.c, fpc);
          break;
        case FastOpCode::InsertTable:
          note_fast_read(fop.b, fpc);
          note_fast_read(fop.c, fpc);
          if (fop.b < nregs) {
            reg_info[fop.b].disqualified_borrow = 1U;
          }
          if (fop.c < nregs) {
            reg_info[fop.c].disqualified_borrow = 1U;
          }
          break;
        case FastOpCode::UpdateTable:
          note_fast_read(fop.b, fpc);
          note_fast_read(fop.c, fpc);
          note_fast_read(fop.d, fpc);
          if (fop.b < nregs) {
            reg_info[fop.b].disqualified_borrow = 1U;
          }
          if (fop.c < nregs) {
            reg_info[fop.c].disqualified_borrow = 1U;
          }
          if (fop.d < nregs) {
            reg_info[fop.d].disqualified_borrow = 1U;
          }
          break;
        case FastOpCode::InsertIndex:
        case FastOpCode::DeleteIndex:
          for (std::uint32_t i = 0U; i < fop.c; ++i) {
            const std::uint32_t r = static_cast<std::uint32_t>(fop.b) + i;
            note_fast_read(r, fpc);
            if (r < nregs) {
              reg_info[r].disqualified_borrow = 1U;
            }
          }
          break;
        case FastOpCode::Jump:
        case FastOpCode::Next:
        case FastOpCode::AddSteps:
        case FastOpCode::Halt:
        case FastOpCode::FallbackOrig:
          break;
      }
    }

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
      FastOp& fop = fast_ops_.ops[fpc];
      if (fop.op == FastOpCode::ReadField) {
        if ((fop.flags & kFastOpFlagReadFieldRecord) != 0U &&
            (fop.flags & kFastOpFlagReadFieldUseCache) != 0U) {
          const std::uint32_t ep = fast_insn[fpc].epoch;
          bool has_same_epoch_follow = false;
          for (std::uint32_t q = fpc + 1U; q < nf && fast_insn[q].epoch == ep; ++q) {
            const FastOp& next_op = fast_ops_.ops[q];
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
              (fop.a < cursors_.size() && cursors_[fop.a].peek_single_row_eligible);
          if (!is_peek_cursor) {
            fop.flags |= kFastOpFlagReadFieldBorrow;
            fast_reg[fop.c].is_ephemeral = 1U;
          } else {
            // For unpinned single-row peek cursors, ephemeral borrow is sound iff no instruction
            // up to the register's last read can touch PageCache or alias the borrowed slice.
            const std::uint32_t last_use = fast_reg[fop.c].max_read_pc;
            bool peek_borrow_safe = last_use > fpc && last_use < nf;
            for (std::uint32_t q = fpc + 1U; peek_borrow_safe && q <= last_use; ++q) {
              peek_borrow_safe = vm_detail::IsPurePeekBorrowStep(fast_ops_.ops[q]);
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
}

}  // namespace modern_sqlite
