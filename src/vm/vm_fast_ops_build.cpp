#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>

#include "vm_fast_ops_build_internal.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::AllBuiltinCollations;
using vm_detail::FastOp;
using vm_detail::FastOpBuildContext;
using vm_detail::FastOpCode;
using vm_detail::FastOpPass1Buffers;
using vm_detail::InsnPass1;
using vm_detail::IsBuiltinCollationPtr;
using vm_detail::IsPureValueInstruction;
using vm_detail::kFastOpFlagAggClose;
using vm_detail::kFastOpFlagAggFinalize;
using vm_detail::kFastOpFlagAggOpen;
using vm_detail::kFastOpFlagAggReset;
using vm_detail::kFastOpFlagBinaryNonNumericCmp;
using vm_detail::kFastOpFlagCallColUseCache;
using vm_detail::kFastOpFlagCmpJumpBinaryNonNumeric;
using vm_detail::kFastOpFlagCmpJumpOnMatch;
using vm_detail::kFastOpFlagCmpJumpOnNull;
using vm_detail::kFastOpFlagHashJoinPure;
using vm_detail::kFastOpFlagIndex2Keys;
using vm_detail::kFastOpFlagIndexBin;
using vm_detail::kFastOpFlagIndexBin1;
using vm_detail::kFastOpFlagIndexDesc;
using vm_detail::kFastOpFlagIndexDesc1;
using vm_detail::kFastOpFlagOpenReadRelation;
using vm_detail::kFastOpFlagOpenReadTable;
using vm_detail::kFastOpFlagProbeRelSameNull;
using vm_detail::kFastOpFlagReadFieldRealAffinity;
using vm_detail::kFastOpFlagReadFieldRecord;
using vm_detail::kFastOpFlagReadFieldRowId;
using vm_detail::kFastOpFlagReadFieldUseCache;
using vm_detail::kFastOpFlagRelMaterialized;
using vm_detail::kFastOpFlagRelPure;
using vm_detail::kFastOpFlagRelQueue;
using vm_detail::kFastOpFlagRelReplace;
using vm_detail::kFastOpFlagSeekIndex2Keys;
using vm_detail::kFastOpFlagSeekIndexEq;
using vm_detail::kFastOpFlagSeekIndexGt;
using vm_detail::kFastOpFlagSeekIndexLe;
using vm_detail::kFastOpFlagSeekIndexPeekOnly;
using vm_detail::kFastOpFlagSeekPeekOnly;
using vm_detail::kFastOpFlagSorterPure;
using vm_detail::kFastOpFlagTopNPure;
using vm_detail::kMaxFastId;
using vm_detail::kNoResolvedCallSlot;
using vm_detail::kStepFlushThreshold;
using vm_detail::MapBinaryOp;
using vm_detail::MapCompareJumpOp;
using vm_detail::MapCompareOp;
using vm_detail::MapJumpIfOp;
using vm_detail::RegPass1;
using vm_detail::RunFastOpsPass1;
using vm_detail::RunFastOpsPostPass;
using vm_detail::SmallBuffer;
using vm_detail::SmallList;
using vm_detail::VmFastOpProgram;

struct FieldKey {
  std::uint16_t cursor = 0U;
  std::uint32_t field = 0U;
  std::uint16_t reg = 0U;
};

struct CseDupQuery {
  std::uint32_t reg = 0U;
  std::uint32_t expected_writes = 0U;
  std::uint32_t bb = 0U;
};

struct FieldCseRequest {
  std::uint16_t cursor = 0U;
  std::uint32_t field_desc_id = 0U;
  std::uint32_t out_reg = 0U;
  std::uint32_t expected_writes = 0U;
  std::uint32_t pc = 0U;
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

[[nodiscard]] bool HasFastWork(std::span<const Instruction> insns) noexcept {
  for (const Instruction& ins : insns) {
    if (IsInstruction<NextInstruction>(ins) || IsInstruction<PreviousInstruction>(ins) ||
        IsInstruction<SeekRowIdInstruction>(ins) || IsInstruction<SeekTableRowIdInstruction>(ins) ||
        IsInstruction<SeekIndexInstruction>(ins) || IsInstruction<PopRelationInstruction>(ins) ||
        IsInstruction<InsertTableInstruction>(ins) || IsInstruction<UpdateTableInstruction>(ins) ||
        IsInstruction<UpdateCurrentTableInstruction>(ins) ||
        IsInstruction<DeleteTableInstruction>(ins) ||
        IsInstruction<DeleteCurrentTableInstruction>(ins) ||
        IsInstruction<InsertIndexInstruction>(ins) || IsInstruction<DeleteIndexInstruction>(ins)) {
      return true;
    }
  }
  return false;
}

struct FastOpEmitState {
  const FastOpBuildContext& ctx;
  std::span<const InsnPass1> insn_info;
  std::span<RegPass1> reg_info;
  std::span<const std::uint32_t> cursor_record_reads;
  std::span<const std::uint8_t> cursor_peek_eligible;
  VmFastOpProgram& fast_ops;
  SmallList<FieldKey, 16U> raw_field_cache{};
  SmallList<FieldKey, 16U> real_field_cache{};
  std::uint16_t pending_steps = 0U;

  [[nodiscard]] std::uint16_t ResolveReg(RegisterId reg) const noexcept {
    return reg_info[reg.value()].alias;
  }

  [[nodiscard]] bool CanCseDup(CseDupQuery q) const noexcept {
    const RegPass1& info = reg_info[q.reg];
    return info.write_count == q.expected_writes && info.disqualified_cse == 0U &&
           info.def_bb == q.bb &&
           (info.min_read_bb > info.max_read_bb ||
            (info.min_read_bb == q.bb && info.max_read_bb == q.bb));
  }

  void ClearFieldCache() noexcept {
    raw_field_cache.clear();
    real_field_cache.clear();
  }

  void FlushPendingSteps(std::uint32_t orig_pc_anchor) {
    if (pending_steps > 0U) {
      fast_ops.ops.push_back(FastOp{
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
  }

  void AccountSteps(std::uint16_t count, InstructionAddress orig_pc) {
    pending_steps = static_cast<std::uint16_t>(pending_steps + count);
    if (pending_steps >= kStepFlushThreshold) {
      FlushPendingSteps(orig_pc.value());
    }
  }

  void EmitPure(const FastOp& op, bool clear_cache = false) {
    fast_ops.ops.push_back(op);
    if (clear_cache) {
      ClearFieldCache();
    }
    AccountSteps(1U, InstructionAddress{op.orig_pc});
  }

  void EmitSync(const FastOp& op, bool clear_cache = true) {
    fast_ops.ops.push_back(op);
    pending_steps = 0U;
    if (clear_cache) {
      ClearFieldCache();
    }
  }

  void EmitFlushBefore(const FastOp& op, bool clear_cache = true) {
    FlushPendingSteps(op.orig_pc);
    fast_ops.ops.push_back(op);
    if (clear_cache) {
      ClearFieldCache();
    }
  }

  void EmitFallback(std::uint32_t pc, bool clear_cache) {
    ++pending_steps;
    EmitSync(FastOp{.op = FastOpCode::FallbackOrig,
                    .flags = 0U,
                    .a = pending_steps,
                    .b = 0U,
                    .c = 0U,
                    .d = 0U,
                    .orig_pc = pc},
             clear_cache);
  }

  [[nodiscard]] bool TryCseField(SmallList<FieldKey, 16U>& cache,
                                 FieldCseRequest req) const noexcept {
    const auto prev = LookupFieldCache(cache.span(), req.cursor, req.field_desc_id);
    if (!prev.has_value() || !CanCseDup(CseDupQuery{.reg = req.out_reg,
                                                    .expected_writes = req.expected_writes,
                                                    .bb = insn_info[req.pc].bb})) {
      return false;
    }
    reg_info[req.out_reg].alias = *prev;
    if (reg_info[req.out_reg].disqualified_borrow != 0U) {
      reg_info[*prev].disqualified_borrow = 1U;
    }
    return true;
  }
};

void LowerReadField(FastOpEmitState& st, const ReadFieldInstruction& rf, std::uint32_t& pc) {
  const std::span<const Instruction> insns = st.ctx.program.instructions();
  const ReadCursorDescriptor& desc = st.ctx.program.cursor(rf.cursor);
  const CursorFieldSource& src = desc.fields[rf.field.value()];
  const bool non_vtab = desc.storage == CursorStorageKind::RowIdTable ||
                        desc.storage == CursorStorageKind::Index ||
                        desc.storage == CursorStorageKind::EphemeralTable ||
                        desc.storage == CursorStorageKind::EphemeralIndex;
  const bool is_record_field =
      non_vtab && src.kind == CursorFieldSourceKind::RecordField && src.record_field <= kMaxFastId;
  const bool cse_ok = !rf.missing_value_affinity.has_value();

  if (is_record_field) {
    const auto cur_id = static_cast<std::uint16_t>(rf.cursor.value());
    const std::uint8_t cache_flag =
        st.cursor_record_reads[cur_id] >= 2U ? kFastOpFlagReadFieldUseCache : std::uint8_t{0U};
    const std::uint32_t field_desc_id = rf.field.value();
    const auto fld_id = static_cast<std::uint16_t>(src.record_field);
    const std::uint32_t out_r = rf.output.value();
    const bool fused_real =
        (static_cast<std::size_t>(pc) + 1U < insns.size()) &&
        st.insn_info[pc + 1U].is_leader == 0U &&
        IsInstruction<RealAffinityInstruction>(insns[pc + 1U]) &&
        InstructionGet<RealAffinityInstruction>(insns[pc + 1U]).input == rf.output &&
        InstructionGet<RealAffinityInstruction>(insns[pc + 1U]).output == rf.output;

    if (fused_real) {
      if (cse_ok && st.TryCseField(st.real_field_cache, FieldCseRequest{
                                                            .cursor = cur_id,
                                                            .field_desc_id = field_desc_id,
                                                            .out_reg = out_r,
                                                            .expected_writes = 2U,
                                                            .pc = pc,
                                                        })) {
        st.fast_ops.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(st.fast_ops.ops.size());
        ++pc;
        st.AccountSteps(2U, InstructionAddress{pc});
        return;
      }
      st.fast_ops.ops.push_back(FastOp{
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
      if (cse_ok && st.reg_info[out_r].write_count == 2U) {
        st.real_field_cache.push_back(FieldKey{
            .cursor = cur_id, .field = field_desc_id, .reg = static_cast<std::uint16_t>(out_r)});
      }
      st.fast_ops.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(st.fast_ops.ops.size());
      ++pc;
      st.AccountSteps(2U, InstructionAddress{pc});
      return;
    }

    if (cse_ok && st.TryCseField(st.raw_field_cache, FieldCseRequest{
                                                         .cursor = cur_id,
                                                         .field_desc_id = field_desc_id,
                                                         .out_reg = out_r,
                                                         .expected_writes = 1U,
                                                         .pc = pc,
                                                     })) {
      st.AccountSteps(1U, InstructionAddress{pc});
      return;
    }
    st.fast_ops.ops.push_back(FastOp{
        .op = FastOpCode::ReadField,
        .flags = static_cast<std::uint8_t>(static_cast<std::uint32_t>(kFastOpFlagReadFieldRecord) |
                                           static_cast<std::uint32_t>(cache_flag)),
        .a = cur_id,
        .b = fld_id,
        .c = static_cast<std::uint16_t>(out_r),
        .d = 0U,
        .orig_pc = pc,
    });
    if (cse_ok && st.reg_info[out_r].write_count == 1U) {
      st.raw_field_cache.push_back(FieldKey{
          .cursor = cur_id, .field = field_desc_id, .reg = static_cast<std::uint16_t>(out_r)});
    }
    st.AccountSteps(1U, InstructionAddress{pc});
    return;
  }

  if (desc.storage == CursorStorageKind::RowIdTable && src.kind == CursorFieldSourceKind::RowId) {
    st.EmitPure(FastOp{.op = FastOpCode::ReadField,
                       .flags = kFastOpFlagReadFieldRowId,
                       .a = static_cast<std::uint16_t>(rf.cursor.value()),
                       .b = 0U,
                       .c = static_cast<std::uint16_t>(rf.output.value()),
                       .d = 0U,
                       .orig_pc = pc});
    return;
  }

  // Virtual table / missing_value_affinity ReadField -> FallbackOrig.
  st.EmitFallback(pc, desc.storage == CursorStorageKind::VirtualTable);
}

[[nodiscard]] bool TryLowerValueOrControlOp(FastOpEmitState& st, InstructionKind kind,
                                            const Instruction& ins, std::uint32_t& pc) {
  const std::span<const Instruction> insns = st.ctx.program.instructions();
  switch (kind) {
    case InstructionKind::ReadRowId: {
      const auto& rr = InstructionGet<ReadRowIdInstruction>(ins);
      if (st.ctx.program.cursor(rr.cursor).storage != CursorStorageKind::RowIdTable) {
        return false;
      }
      st.EmitPure(FastOp{.op = FastOpCode::ReadRowId,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(rr.cursor.value()),
                         .b = 0U,
                         .c = static_cast<std::uint16_t>(rr.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::Binary: {
      const auto& bin = InstructionGet<BinaryInstruction>(ins);
      const FastOpCode fop = MapBinaryOp(bin.operation);
      if (fop == FastOpCode::FallbackOrig) {
        return false;
      }
      st.EmitPure(FastOp{.op = fop,
                         .flags = 0U,
                         .a = st.ResolveReg(bin.left),
                         .b = st.ResolveReg(bin.right),
                         .c = static_cast<std::uint16_t>(bin.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::Unary: {
      const auto& un = InstructionGet<UnaryInstruction>(ins);
      FastOpCode fop = FastOpCode::Negate;
      switch (un.operation) {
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
      st.EmitPure(FastOp{.op = fop,
                         .flags = 0U,
                         .a = st.ResolveReg(un.input),
                         .b = 0U,
                         .c = static_cast<std::uint16_t>(un.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::Compare: {
      const auto& cmp = InstructionGet<CompareInstruction>(ins);
      const bool binary_non_numeric =
          (cmp.affinity == TypeAffinity::None || cmp.affinity == TypeAffinity::Blob ||
           cmp.affinity == TypeAffinity::Text) &&
          st.ctx.resolved_collations[cmp.collation.value()] == &BinaryCollation();
      // Fuse Compare + adjacent non-leader JumpIf when the boolean temp register has no other use.
      if (static_cast<std::size_t>(pc) + 1U < insns.size() &&
          st.insn_info[pc + 1U].is_leader == 0U) {
        if (const auto* jif = InstructionAs<JumpIfInstruction>(&insns[pc + 1U]);
            jif != nullptr && jif->input == cmp.output && jif->condition != JumpCondition::IfNull &&
            jif->condition != JumpCondition::IfNotNull) {
          const RegPass1& tmp_info = st.reg_info[cmp.output.value()];
          if (tmp_info.write_count == 1U && tmp_info.read_count == 1U &&
              tmp_info.disqualified_cse == 0U) {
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
            st.pending_steps = static_cast<std::uint16_t>(st.pending_steps + 2U);
            st.EmitSync(FastOp{.op = MapCompareJumpOp(cmp.comparison),
                               .flags = flags,
                               .a = st.ResolveReg(cmp.left),
                               .b = st.ResolveReg(cmp.right),
                               .c = st.pending_steps,
                               .d = jif->target.value(),
                               .orig_pc = pc},
                        false);
            st.fast_ops.orig_to_fast_pc[pc + 1U] =
                static_cast<std::uint32_t>(st.fast_ops.ops.size());
            ++pc;
            return true;
          }
        }
      }
      const bool custom_coll =
          !IsBuiltinCollationPtr(st.ctx.resolved_collations[cmp.collation.value()]);
      st.EmitPure(
          FastOp{.op = MapCompareOp(cmp.comparison),
                 .flags = binary_non_numeric ? kFastOpFlagBinaryNonNumericCmp : std::uint8_t{0U},
                 .a = st.ResolveReg(cmp.left),
                 .b = st.ResolveReg(cmp.right),
                 .c = static_cast<std::uint16_t>(cmp.output.value()),
                 .d = 0U,
                 .orig_pc = pc},
          custom_coll);
      return true;
    }
    case InstructionKind::Jump: {
      const auto& jmp = InstructionGet<JumpInstruction>(ins);
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::Jump,
                         .flags = 0U,
                         .a = st.pending_steps,
                         .b = 0U,
                         .c = 0U,
                         .d = jmp.target.value(),
                         .orig_pc = pc},
                  false);
      return true;
    }
    case InstructionKind::JumpIf: {
      const auto& jif = InstructionGet<JumpIfInstruction>(ins);
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = MapJumpIfOp(jif.condition),
                         .flags = 0U,
                         .a = st.ResolveReg(jif.input),
                         .b = st.pending_steps,
                         .c = 0U,
                         .d = jif.target.value(),
                         .orig_pc = pc},
                  false);
      return true;
    }
    case InstructionKind::LoadConstant: {
      const auto& lc = InstructionGet<LoadConstantInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::LoadConstant,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(lc.constant.value()),
                         .b = 0U,
                         .c = static_cast<std::uint16_t>(lc.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::LoadParameter: {
      const auto& lp = InstructionGet<LoadParameterInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::LoadParameter,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(lp.parameter.value()),
                         .b = 0U,
                         .c = static_cast<std::uint16_t>(lp.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::Copy: {
      const auto& cp = InstructionGet<CopyInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::Copy,
                         .flags = 0U,
                         .a = st.ResolveReg(cp.input),
                         .b = 0U,
                         .c = static_cast<std::uint16_t>(cp.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::RealAffinity: {
      const auto& ra = InstructionGet<RealAffinityInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::RealAffinity,
                         .flags = 0U,
                         .a = st.ResolveReg(ra.input),
                         .b = 0U,
                         .c = static_cast<std::uint16_t>(ra.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::MustBeInteger: {
      const auto& mbi = InstructionGet<MustBeIntegerInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::MustBeInteger,
                         .flags = 0U,
                         .a = st.ResolveReg(mbi.input),
                         .b = 0U,
                         .c = static_cast<std::uint16_t>(mbi.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::ApplyAffinity: {
      const auto& aff = InstructionGet<ApplyAffinityInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::ApplyAffinity,
                         .flags = static_cast<std::uint8_t>(aff.affinity),
                         .a = static_cast<std::uint16_t>(aff.input.value()),
                         .b = 0U,
                         .c = static_cast<std::uint16_t>(aff.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::CallScalar: {
      const auto& cs = InstructionGet<CallScalarInstruction>(ins);
      if (pc >= st.ctx.resolved_call_slots.size()) {
        return false;
      }
      const std::uint32_t slot = st.ctx.resolved_call_slots[pc];
      if (slot == kNoResolvedCallSlot || !st.ctx.resolved_calls[slot].is_pure_builtin) {
        return false;
      }
      st.EmitPure(
          FastOp{.op = FastOpCode::CallScalar,
                 .flags = static_cast<std::uint8_t>(st.ctx.resolved_calls[slot].builtin_kind),
                 .a = static_cast<std::uint16_t>(cs.first_argument.value()),
                 .b = static_cast<std::uint16_t>(cs.argument_count),
                 .c = static_cast<std::uint16_t>(cs.output.value()),
                 .d = slot,
                 .orig_pc = pc});
      return true;
    }
    case InstructionKind::CallColumnScalar: {
      const auto& ccs = InstructionGet<CallColumnScalarInstruction>(ins);
      if (pc >= st.ctx.resolved_call_slots.size()) {
        return false;
      }
      const std::uint32_t slot = st.ctx.resolved_call_slots[pc];
      if (slot == kNoResolvedCallSlot || !st.ctx.resolved_calls[slot].is_pure_builtin) {
        return false;
      }
      const BuiltinScalarKind bkind = st.ctx.resolved_calls[slot].builtin_kind;
      const ReadCursorDescriptor& desc = st.ctx.program.cursor(ccs.cursor);
      const CursorFieldSource& src = desc.fields[ccs.field.value()];
      if ((bkind != BuiltinScalarKind::Length && bkind != BuiltinScalarKind::OctetLength &&
           bkind != BuiltinScalarKind::Typeof) ||
          (desc.storage != CursorStorageKind::RowIdTable &&
           desc.storage != CursorStorageKind::Index) ||
          src.kind != CursorFieldSourceKind::RecordField || src.record_field > kMaxFastId) {
        return false;
      }
      const auto cur_id = static_cast<std::uint16_t>(ccs.cursor.value());
      const auto flags = static_cast<std::uint8_t>(
          (static_cast<std::uint32_t>(bkind) << 1U) | (ccs.real_affinity ? 1U : 0U) |
          (st.cursor_record_reads[cur_id] >= 2U ? kFastOpFlagCallColUseCache : std::uint8_t{0U}));
      st.EmitPure(FastOp{.op = FastOpCode::CallColumnScalar,
                         .flags = flags,
                         .a = cur_id,
                         .b = static_cast<std::uint16_t>(src.record_field),
                         .c = static_cast<std::uint16_t>(ccs.output.value()),
                         .d = ccs.argument.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::ResultRow: {
      const auto& row = InstructionGet<ResultRowInstruction>(ins);
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::ResultRow,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(row.first.value()),
                         .b = static_cast<std::uint16_t>(row.count),
                         .c = st.pending_steps,
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::Halt:
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::Halt,
                         .flags = 0U,
                         .a = st.pending_steps,
                         .b = 0U,
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    default:
      return false;
  }
}

[[nodiscard]] bool TryLowerCursorOp(FastOpEmitState& st, InstructionKind kind,
                                    const Instruction& ins, std::uint32_t pc) {
  switch (kind) {
    case InstructionKind::Next: {
      const auto& nxt = InstructionGet<NextInstruction>(ins);
      const CursorStorageKind storage = st.ctx.program.cursor(nxt.cursor).storage;
      if (storage != CursorStorageKind::RowIdTable && storage != CursorStorageKind::Index &&
          storage != CursorStorageKind::EphemeralTable &&
          storage != CursorStorageKind::EphemeralIndex) {
        return false;
      }
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::Next,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(nxt.cursor.value()),
                         .b = st.pending_steps,
                         .c = 0U,
                         .d = nxt.next_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::Previous: {
      const auto& prv = InstructionGet<PreviousInstruction>(ins);
      const CursorStorageKind storage = st.ctx.program.cursor(prv.cursor).storage;
      if (storage != CursorStorageKind::RowIdTable && storage != CursorStorageKind::Index) {
        return false;
      }
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::Previous,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(prv.cursor.value()),
                         .b = st.pending_steps,
                         .c = 0U,
                         .d = prv.previous_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::SeekRowId: {
      const auto& srid = InstructionGet<SeekRowIdInstruction>(ins);
      if (srid.mode != RowIdSeekMode::Equal) {
        return false;
      }
      ++st.pending_steps;
      const std::uint8_t peek_flag = (srid.cursor.value() < st.cursor_peek_eligible.size() &&
                                      st.cursor_peek_eligible[srid.cursor.value()] != 0U)
                                         ? kFastOpFlagSeekPeekOnly
                                         : std::uint8_t{0U};
      st.EmitSync(FastOp{.op = FastOpCode::SeekRowIdEqual,
                         .flags = peek_flag,
                         .a = static_cast<std::uint16_t>(srid.cursor.value()),
                         .b = static_cast<std::uint16_t>(srid.key.value()),
                         .c = st.pending_steps,
                         .d = srid.missing_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::SeekTableRowId: {
      const auto& strid = InstructionGet<SeekTableRowIdInstruction>(ins);
      if (strid.without_rowid_pk_count != 0U) {
        return false;
      }
      ++st.pending_steps;
      const std::uint8_t peek_flag = (strid.cursor.value() < st.cursor_peek_eligible.size() &&
                                      st.cursor_peek_eligible[strid.cursor.value()] != 0U)
                                         ? kFastOpFlagSeekPeekOnly
                                         : std::uint8_t{0U};
      st.EmitSync(FastOp{.op = FastOpCode::SeekTableRowId,
                         .flags = peek_flag,
                         .a = static_cast<std::uint16_t>(strid.cursor.value()),
                         .b = static_cast<std::uint16_t>(strid.key.value()),
                         .c = st.pending_steps,
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::Rewind: {
      const auto& rw = InstructionGet<RewindInstruction>(ins);
      const ReadCursorDescriptor& cdesc = st.ctx.program.cursor(rw.cursor);
      if (cdesc.storage != CursorStorageKind::EphemeralTable || !cdesc.relation.has_value()) {
        return false;
      }
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::RewindRelation,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(rw.cursor.value()),
                         .b = st.pending_steps,
                         .c = static_cast<std::uint16_t>(cdesc.relation->value()),
                         .d = rw.empty_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::SeekIndex: {
      const auto& sidx = InstructionGet<SeekIndexInstruction>(ins);
      const ReadCursorDescriptor& scdesc = st.ctx.program.cursor(sidx.cursor);
      const bool is_eq =
          sidx.mode == IndexSeekMode::Equal && scdesc.storage == CursorStorageKind::Index;
      const bool is_ge = sidx.mode == IndexSeekMode::GreaterOrEqual;
      const bool is_gt = sidx.mode == IndexSeekMode::Greater &&
                         scdesc.storage == CursorStorageKind::EphemeralIndex;
      const bool is_le =
          (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) && sidx.mode == IndexSeekMode::LessOrEqual;
      const bool ok_1 = (is_eq || is_ge || is_gt || is_le) && sidx.key_count == 1U;
      const bool ok_2 =
          (is_eq || is_ge) && sidx.key_count == 2U && scdesc.storage == CursorStorageKind::Index;
      if (!ok_1 && !ok_2) {
        return false;
      }
      ++st.pending_steps;
      std::uint8_t sflags = ok_2 ? kFastOpFlagSeekIndex2Keys
                                 : (is_le ? kFastOpFlagSeekIndexLe
                                          : (is_gt ? kFastOpFlagSeekIndexGt : std::uint8_t{0U}));
      if (is_eq) {
        sflags |= kFastOpFlagSeekIndexEq;
        if (sidx.cursor.value() < st.cursor_peek_eligible.size() &&
            st.cursor_peek_eligible[sidx.cursor.value()] != 0U) {
          sflags |= kFastOpFlagSeekIndexPeekOnly;
        }
      }
      st.EmitSync(FastOp{.op = FastOpCode::SeekIndex1,
                         .flags = sflags,
                         .a = static_cast<std::uint16_t>(sidx.cursor.value()),
                         .b = static_cast<std::uint16_t>(sidx.first_key.value()),
                         .c = st.pending_steps,
                         .d = sidx.missing_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::CheckIndexRange: {
      const auto& chk = InstructionGet<CheckIndexRangeInstruction>(ins);
      const ReadCursorDescriptor& cdesc = st.ctx.program.cursor(chk.cursor);
      const bool has_index_keys = !cdesc.index_columns.empty();
      const bool has_rel_keys = cdesc.storage == CursorStorageKind::EphemeralIndex &&
                                cdesc.relation.has_value() &&
                                !st.ctx.program.relation(*cdesc.relation).key_columns.empty();
      if ((chk.key_count != 1U && chk.key_count != 2U) || (!has_index_keys && !has_rel_keys)) {
        return false;
      }
      const std::size_t avail_keys =
          has_index_keys ? cdesc.index_columns.size()
                         : st.ctx.program.relation(*cdesc.relation).key_columns.size();
      if (avail_keys < chk.key_count) {
        return false;
      }
      ++st.pending_steps;
      auto flags = static_cast<std::uint8_t>((static_cast<std::uint8_t>(chk.mode) & 0x03U) << 1U);
      const auto col_ord = [&](std::size_t idx) noexcept -> BytecodeSortOrder {
        return has_index_keys ? cdesc.index_columns[idx].order
                              : st.ctx.program.relation(*cdesc.relation).key_columns[idx].order;
      };
      const auto col_coll = [&](std::size_t idx) noexcept -> std::uint32_t {
        return has_index_keys
                   ? cdesc.index_columns[idx].collation.value()
                   : st.ctx.program.relation(*cdesc.relation).key_columns[idx].collation.value();
      };
      if (col_ord(0U) == BytecodeSortOrder::Descending) {
        flags |= kFastOpFlagIndexDesc;
      }
      const std::uint32_t cidx0 = col_coll(0U);
      if (cidx0 < st.ctx.resolved_collations.size() &&
          st.ctx.resolved_collations[cidx0] == &BinaryCollation()) {
        flags |= kFastOpFlagIndexBin;
      }
      if (chk.key_count == 2U) {
        flags |= kFastOpFlagIndex2Keys;
        if (col_ord(1U) == BytecodeSortOrder::Descending) {
          flags |= kFastOpFlagIndexDesc1;
        }
        const std::uint32_t cidx1 = col_coll(1U);
        if (cidx1 < st.ctx.resolved_collations.size() &&
            st.ctx.resolved_collations[cidx1] == &BinaryCollation()) {
          flags |= kFastOpFlagIndexBin1;
        }
      }
      st.EmitSync(FastOp{.op = FastOpCode::CheckIndexRange1,
                         .flags = flags,
                         .a = static_cast<std::uint16_t>(chk.cursor.value()),
                         .b = static_cast<std::uint16_t>(chk.first_key.value()),
                         .c = st.pending_steps,
                         .d = chk.end_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::OpenRead: {
      const auto& orc = InstructionGet<OpenReadCursorInstruction>(ins);
      const ReadCursorDescriptor& cdesc = st.ctx.program.cursor(orc.cursor);
      if (cdesc.record_field_count > kMaxFastId) {
        return false;
      }
      if (cdesc.database_index == 0U && (cdesc.storage == CursorStorageKind::RowIdTable ||
                                         cdesc.storage == CursorStorageKind::Index)) {
        ++st.pending_steps;
        st.EmitSync(FastOp{.op = FastOpCode::OpenRead,
                           .flags = cdesc.storage == CursorStorageKind::RowIdTable
                                        ? kFastOpFlagOpenReadTable
                                        : std::uint8_t{0U},
                           .a = static_cast<std::uint16_t>(orc.cursor.value()),
                           .b = st.pending_steps,
                           .c = static_cast<std::uint16_t>(cdesc.record_field_count),
                           .d = cdesc.root_page.value(),
                           .orig_pc = pc});
        return true;
      }
      if ((cdesc.storage == CursorStorageKind::EphemeralTable ||
           cdesc.storage == CursorStorageKind::EphemeralIndex) &&
          cdesc.relation.has_value()) {
        ++st.pending_steps;
        st.EmitSync(FastOp{.op = FastOpCode::OpenRead,
                           .flags = kFastOpFlagOpenReadRelation,
                           .a = static_cast<std::uint16_t>(orc.cursor.value()),
                           .b = st.pending_steps,
                           .c = static_cast<std::uint16_t>(cdesc.record_field_count),
                           .d = cdesc.relation->value(),
                           .orig_pc = pc});
        return true;
      }
      return false;
    }
    case InstructionKind::Close: {
      const auto& cc = InstructionGet<CloseCursorInstruction>(ins);
      const CursorStorageKind storage = st.ctx.program.cursor(cc.cursor).storage;
      if (storage != CursorStorageKind::RowIdTable && storage != CursorStorageKind::Index &&
          storage != CursorStorageKind::EphemeralTable &&
          storage != CursorStorageKind::EphemeralIndex) {
        return false;
      }
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::Close,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(cc.cursor.value()),
                         .b = st.pending_steps,
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::NullRow: {
      const auto& nr = InstructionGet<NullRowInstruction>(ins);
      const CursorStorageKind storage = st.ctx.program.cursor(nr.cursor).storage;
      if (storage != CursorStorageKind::RowIdTable && storage != CursorStorageKind::Index &&
          storage != CursorStorageKind::EphemeralTable &&
          storage != CursorStorageKind::EphemeralIndex) {
        return false;
      }
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::NullRow,
                         .flags = nr.enabled ? std::uint8_t{1U} : std::uint8_t{0U},
                         .a = static_cast<std::uint16_t>(nr.cursor.value()),
                         .b = st.pending_steps,
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    default:
      return false;
  }
}

[[nodiscard]] bool TryLowerCapabilityOp(FastOpEmitState& st, InstructionKind kind,
                                        const Instruction& ins, std::uint32_t& pc) {
  const std::span<const Instruction> insns = st.ctx.program.instructions();
  switch (kind) {
    case InstructionKind::StepAggregate: {
      const auto& sa = InstructionGet<StepAggregateInstruction>(ins);
      if (sa.effect_output.has_value()) {
        return false;
      }
      const AggregateDescriptor& desc = st.ctx.program.aggregate(sa.aggregate);
      // A custom aggregate could re-entrantly mutate cursors; conservatively clear CSE cache.
      st.EmitPure(FastOp{.op = FastOpCode::StepAggregate,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(sa.aggregate.value()),
                         .b = static_cast<std::uint16_t>(sa.first_argument.value()),
                         .c = static_cast<std::uint16_t>(desc.argument_count),
                         .d = 0U,
                         .orig_pc = pc},
                  true);
      return true;
    }
    case InstructionKind::StepHashGroup: {
      const auto& shg = InstructionGet<StepHashGroupInstruction>(ins);
      const auto& cfg = st.ctx.hash_groups[shg.hash_group.value()];
      const bool pure_hg = cfg.all_aggregates_pure_builtin && cfg.all_keys_builtin_collation;
      st.EmitPure(FastOp{.op = FastOpCode::StepHashGroup,
                         .flags = pure_hg ? vm_detail::kFastOpFlagHashGroupPure : std::uint8_t{0U},
                         .a = static_cast<std::uint16_t>(shg.hash_group.value()),
                         .b = static_cast<std::uint16_t>(shg.first_value.value()),
                         .c = static_cast<std::uint16_t>(shg.value_count),
                         .d = 0U,
                         .orig_pc = pc},
                  !pure_hg);
      return true;
    }
    case InstructionKind::ReadHashGroupField: {
      const auto& rhf = InstructionGet<ReadHashGroupFieldInstruction>(ins);
      if (rhf.field > kMaxFastId) {
        return false;
      }
      st.EmitPure(FastOp{.op = FastOpCode::ReadHashGroupField,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(rhf.hash_group.value()),
                         .b = static_cast<std::uint16_t>(rhf.field),
                         .c = static_cast<std::uint16_t>(rhf.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::NextHashGroup: {
      const auto& nhg = InstructionGet<NextHashGroupInstruction>(ins);
      const auto& cfg = st.ctx.hash_groups[nhg.hash_group.value()];
      const bool pure_hg = cfg.all_aggregates_pure_builtin && cfg.all_keys_builtin_collation;
      std::uint8_t flags = pure_hg ? vm_detail::kFastOpFlagHashGroupPure : std::uint8_t{0U};
      if (cfg.any_defer_integer_overflow) {
        flags |= vm_detail::kFastOpFlagHashGroupDeferOverflow;
      }
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::NextHashGroup,
                         .flags = flags,
                         .a = static_cast<std::uint16_t>(nhg.hash_group.value()),
                         .b = 0U,
                         .c = st.pending_steps,
                         .d = nhg.next_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::OpenAggregate:
    case InstructionKind::FinalizeAggregate:
    case InstructionKind::ResetAggregate:
    case InstructionKind::CloseAggregate: {
      std::uint8_t aflag = kFastOpFlagAggOpen;
      std::uint32_t agg_id = 0U;
      std::uint32_t out_reg = 0U;
      if (kind == InstructionKind::OpenAggregate) {
        agg_id = InstructionGet<OpenAggregateInstruction>(ins).aggregate.value();
      } else if (kind == InstructionKind::FinalizeAggregate) {
        const auto& op = InstructionGet<FinalizeAggregateInstruction>(ins);
        aflag = kFastOpFlagAggFinalize;
        agg_id = op.aggregate.value();
        out_reg = op.output.value();
      } else if (kind == InstructionKind::ResetAggregate) {
        aflag = kFastOpFlagAggReset;
        agg_id = InstructionGet<ResetAggregateInstruction>(ins).aggregate.value();
      } else {
        aflag = kFastOpFlagAggClose;
        agg_id = InstructionGet<CloseAggregateInstruction>(ins).aggregate.value();
      }
      if (agg_id >= st.ctx.aggregates.size() || st.ctx.aggregates[agg_id].function == nullptr ||
          st.ctx.aggregates[agg_id].function->builtin_kind() == BuiltinAggregateKind::Other) {
        return false;
      }
      st.EmitPure(FastOp{.op = FastOpCode::AggregateControl,
                         .flags = aflag,
                         .a = static_cast<std::uint16_t>(agg_id),
                         .b = 0U,
                         .c = static_cast<std::uint16_t>(out_reg),
                         .d = 0U,
                         .orig_pc = pc},
                  true);
      return true;
    }
    case InstructionKind::CheckHashJoin: {
      const auto& chj = InstructionGet<CheckHashJoinInstruction>(ins);
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::CheckHashJoin,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(chj.hash_join.value()),
                         .b = static_cast<std::uint16_t>(chj.ready_target.value()),
                         .c = st.pending_steps,
                         .d = chj.empty_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::BuildHashJoin: {
      const auto& bhj = InstructionGet<BuildHashJoinInstruction>(ins);
      const bool pure_hj = st.ctx.hash_joins[bhj.hash_join.value()].all_keys_builtin_collation;
      st.EmitPure(FastOp{.op = FastOpCode::BuildHashJoin,
                         .flags = pure_hj ? kFastOpFlagHashJoinPure : std::uint8_t{0U},
                         .a = static_cast<std::uint16_t>(bhj.hash_join.value()),
                         .b = static_cast<std::uint16_t>(bhj.first_value.value()),
                         .c = static_cast<std::uint16_t>(bhj.value_count),
                         .d = 0U,
                         .orig_pc = pc},
                  !pure_hj);
      return true;
    }
    case InstructionKind::ProbeHashJoin: {
      const auto& phj = InstructionGet<ProbeHashJoinInstruction>(ins);
      const bool pure_hj = st.ctx.hash_joins[phj.hash_join.value()].all_keys_builtin_collation;
      // Flush pending steps (including this probe) BEFORE emitting the branch so miss jumps
      // never drop step counts.
      ++st.pending_steps;
      st.EmitFlushBefore(FastOp{.op = FastOpCode::ProbeHashJoin,
                                .flags = pure_hj ? kFastOpFlagHashJoinPure : std::uint8_t{0U},
                                .a = static_cast<std::uint16_t>(phj.hash_join.value()),
                                .b = static_cast<std::uint16_t>(phj.first_key.value()),
                                .c = static_cast<std::uint16_t>(phj.key_count),
                                .d = phj.missing_target.value(),
                                .orig_pc = pc});
      return true;
    }
    case InstructionKind::NextHashJoin: {
      const auto& nhj = InstructionGet<NextHashJoinInstruction>(ins);
      const bool pure_hj = st.ctx.hash_joins[nhj.hash_join.value()].all_keys_builtin_collation;
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::NextHashJoin,
                         .flags = pure_hj ? kFastOpFlagHashJoinPure : std::uint8_t{0U},
                         .a = static_cast<std::uint16_t>(nhj.hash_join.value()),
                         .b = st.pending_steps,
                         .c = 0U,
                         .d = nhj.next_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::ReadHashJoinField: {
      const auto& rhj = InstructionGet<ReadHashJoinFieldInstruction>(ins);
      if (rhj.field > kMaxFastId) {
        return false;
      }
      std::uint8_t flags = 0U;
      bool fused_real = false;
      if (static_cast<std::size_t>(pc) + 1U < insns.size() &&
          st.insn_info[pc + 1U].is_leader == 0U) {
        if (const auto* real_aff_ins = InstructionAs<RealAffinityInstruction>(&insns[pc + 1U]);
            real_aff_ins != nullptr && real_aff_ins->input == rhj.output &&
            real_aff_ins->output == rhj.output) {
          flags |= kFastOpFlagReadFieldRealAffinity;
          fused_real = true;
        }
      }
      st.fast_ops.ops.push_back(FastOp{.op = FastOpCode::ReadHashJoinField,
                                       .flags = flags,
                                       .a = static_cast<std::uint16_t>(rhj.hash_join.value()),
                                       .b = static_cast<std::uint16_t>(rhj.field),
                                       .c = static_cast<std::uint16_t>(rhj.output.value()),
                                       .d = 0U,
                                       .orig_pc = pc});
      if (fused_real) {
        st.fast_ops.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(st.fast_ops.ops.size());
        ++pc;
        st.AccountSteps(2U, InstructionAddress{pc});
      } else {
        st.AccountSteps(1U, InstructionAddress{pc});
      }
      return true;
    }
    case InstructionKind::NullHashJoin: {
      const auto& nl = InstructionGet<NullHashJoinInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::NullHashJoin,
                         .flags = nl.enabled ? std::uint8_t{1U} : std::uint8_t{0U},
                         .a = static_cast<std::uint16_t>(nl.hash_join.value()),
                         .b = 0U,
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::InsertRelation: {
      const auto& irel = InstructionGet<InsertRelationInstruction>(ins);
      const auto& rdesc = st.ctx.program.relation(irel.relation);
      const bool rel_mem = vm_detail::IsMembershipRelationPurpose(rdesc.relation_purpose) ||
                           rdesc.relation_purpose == RelationPurpose::OrderedLookup;
      const bool rel_mat = rdesc.relation_purpose == RelationPurpose::Materialized;
      const bool rel_queue = rdesc.relation_purpose == RelationPurpose::Queue;
      if (!rel_mem && !rel_mat && !rel_queue) {
        return false;
      }
      const bool pure_rel = AllBuiltinCollations(rdesc.key_columns, st.ctx.resolved_collations);
      std::uint8_t flags = pure_rel ? kFastOpFlagRelPure : std::uint8_t{0U};
      if (rel_mat) {
        flags |= kFastOpFlagRelMaterialized;
      } else if (rel_queue) {
        flags |= kFastOpFlagRelQueue;
      } else if (irel.mode == RelationInsertMode::ReplaceExisting) {
        flags |= kFastOpFlagRelReplace;
      }
      st.EmitFlushBefore(FastOp{.op = FastOpCode::InsertRelation,
                                .flags = flags,
                                .a = static_cast<std::uint16_t>(irel.relation.value()),
                                .b = static_cast<std::uint16_t>(irel.first_value.value()),
                                .c = static_cast<std::uint16_t>(irel.value_count),
                                .d = irel.duplicate_target.value(),
                                .orig_pc = pc});
      return true;
    }
    case InstructionKind::DeleteRelation: {
      const auto& drel = InstructionGet<DeleteRelationInstruction>(ins);
      const bool pure_rel = AllBuiltinCollations(st.ctx.program.relation(drel.relation).key_columns,
                                                 st.ctx.resolved_collations);
      st.EmitFlushBefore(FastOp{.op = FastOpCode::DeleteRelation,
                                .flags = pure_rel ? kFastOpFlagRelPure : std::uint8_t{0U},
                                .a = static_cast<std::uint16_t>(drel.relation.value()),
                                .b = static_cast<std::uint16_t>(drel.first_key.value()),
                                .c = static_cast<std::uint16_t>(drel.key_count),
                                .d = 0U,
                                .orig_pc = pc});
      return true;
    }
    case InstructionKind::PopRelation: {
      const auto& pop = InstructionGet<PopRelationInstruction>(ins);
      st.EmitFlushBefore(FastOp{.op = FastOpCode::PopRelation,
                                .flags = 0U,
                                .a = static_cast<std::uint16_t>(pop.relation.value()),
                                .b = static_cast<std::uint16_t>(pop.first_output.value()),
                                .c = static_cast<std::uint16_t>(pop.output_count),
                                .d = pop.empty_target.value(),
                                .orig_pc = pc});
      return true;
    }
    case InstructionKind::SealRelation: {
      const auto& seal = InstructionGet<SealRelationInstruction>(ins);
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::SealRelation,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(seal.relation.value()),
                         .b = st.pending_steps,
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::ResetRelation: {
      const auto& rst = InstructionGet<ResetRelationInstruction>(ins);
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::ResetRelation,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(rst.relation.value()),
                         .b = st.pending_steps,
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::ContainsRelation: {
      const auto& crel = InstructionGet<ContainsRelationInstruction>(ins);
      const bool pure_rel = AllBuiltinCollations(st.ctx.program.relation(crel.relation).key_columns,
                                                 st.ctx.resolved_collations);
      st.EmitFlushBefore(FastOp{.op = FastOpCode::ContainsRelation,
                                .flags = pure_rel ? kFastOpFlagRelPure : std::uint8_t{0U},
                                .a = static_cast<std::uint16_t>(crel.relation.value()),
                                .b = static_cast<std::uint16_t>(crel.first_key.value()),
                                .c = static_cast<std::uint16_t>(crel.key_count),
                                .d = crel.found_target.value(),
                                .orig_pc = pc});
      return true;
    }
    case InstructionKind::CheckRelationMembership: {
      const auto& crm = InstructionGet<CheckRelationMembershipInstruction>(ins);
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::CheckRelationMembership,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(crm.relation.value()),
                         .b = st.pending_steps,
                         .c = 0U,
                         .d = crm.ready_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::ProbeRelationMembership: {
      const auto& prm = InstructionGet<ProbeRelationMembershipInstruction>(ins);
      const bool pure_rel = AllBuiltinCollations(st.ctx.program.relation(prm.relation).key_columns,
                                                 st.ctx.resolved_collations);
      std::uint8_t flags = pure_rel ? kFastOpFlagRelPure : std::uint8_t{0U};
      if (prm.missing_target == prm.null_target) {
        flags |= kFastOpFlagProbeRelSameNull;
      }
      st.EmitFlushBefore(FastOp{.op = FastOpCode::ProbeRelationMembership,
                                .flags = flags,
                                .a = static_cast<std::uint16_t>(prm.relation.value()),
                                .b = static_cast<std::uint16_t>(prm.key.value()),
                                .c = static_cast<std::uint16_t>(prm.found_target.value()),
                                .d = prm.missing_target.value(),
                                .orig_pc = pc});
      return true;
    }
    case InstructionKind::InsertSorter: {
      const auto& isrt = InstructionGet<InsertSorterInstruction>(ins);
      const bool pure_srt = AllBuiltinCollations(st.ctx.program.sorter(isrt.sorter).key_columns,
                                                 st.ctx.resolved_collations);
      st.EmitFlushBefore(FastOp{.op = FastOpCode::InsertSorter,
                                .flags = pure_srt ? kFastOpFlagSorterPure : std::uint8_t{0U},
                                .a = static_cast<std::uint16_t>(isrt.sorter.value()),
                                .b = static_cast<std::uint16_t>(isrt.first_value.value()),
                                .c = static_cast<std::uint16_t>(isrt.value_count),
                                .d = 0U,
                                .orig_pc = pc});
      return true;
    }
    case InstructionKind::ReadSorterField: {
      const auto& rsf = InstructionGet<ReadSorterFieldInstruction>(ins);
      if (rsf.field > kMaxFastId) {
        return false;
      }
      st.EmitPure(FastOp{.op = FastOpCode::ReadSorterField,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(rsf.sorter.value()),
                         .b = static_cast<std::uint16_t>(rsf.field),
                         .c = static_cast<std::uint16_t>(rsf.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::NextSorter: {
      const auto& nsrt = InstructionGet<NextSorterInstruction>(ins);
      const bool pure_srt = AllBuiltinCollations(st.ctx.program.sorter(nsrt.sorter).key_columns,
                                                 st.ctx.resolved_collations);
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::NextSorter,
                         .flags = pure_srt ? kFastOpFlagSorterPure : std::uint8_t{0U},
                         .a = static_cast<std::uint16_t>(nsrt.sorter.value()),
                         .b = 0U,
                         .c = st.pending_steps,
                         .d = nsrt.next_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::CheckTopN: {
      const auto& ctn = InstructionGet<CheckTopNInstruction>(ins);
      const bool pure_topn = AllBuiltinCollations(st.ctx.program.top_n(ctn.top_n).key_columns,
                                                  st.ctx.resolved_collations);
      st.EmitFlushBefore(FastOp{.op = FastOpCode::CheckTopN,
                                .flags = pure_topn ? kFastOpFlagTopNPure : std::uint8_t{0U},
                                .a = static_cast<std::uint16_t>(ctn.top_n.value()),
                                .b = static_cast<std::uint16_t>(ctn.first_key.value()),
                                .c = static_cast<std::uint16_t>(ctn.key_count),
                                .d = ctn.rejected_target.value(),
                                .orig_pc = pc});
      return true;
    }
    case InstructionKind::InsertTopN: {
      const auto& itn = InstructionGet<InsertTopNInstruction>(ins);
      const bool pure_topn = AllBuiltinCollations(st.ctx.program.top_n(itn.top_n).key_columns,
                                                  st.ctx.resolved_collations);
      st.EmitFlushBefore(FastOp{.op = FastOpCode::InsertTopN,
                                .flags = pure_topn ? kFastOpFlagTopNPure : std::uint8_t{0U},
                                .a = static_cast<std::uint16_t>(itn.top_n.value()),
                                .b = static_cast<std::uint16_t>(itn.first_value.value()),
                                .c = static_cast<std::uint16_t>(itn.value_count),
                                .d = 0U,
                                .orig_pc = pc});
      return true;
    }
    default:
      return false;
  }
}

[[nodiscard]] bool TryLowerWriteOp(FastOpEmitState& st, InstructionKind kind,
                                   const Instruction& ins, std::uint32_t pc) {
  switch (kind) {
    case InstructionKind::OpenWrite: {
      const auto& ow = InstructionGet<OpenWriteCursorInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::OpenWrite,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(ow.cursor.value()),
                         .b = 0U,
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc},
                  true);
      return true;
    }
    case InstructionKind::CloseWrite: {
      const auto& cw = InstructionGet<CloseWriteCursorInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::CloseWrite,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(cw.cursor.value()),
                         .b = 0U,
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc},
                  true);
      return true;
    }
    case InstructionKind::ResolveInsertRowId: {
      const auto& rir = InstructionGet<ResolveInsertRowIdInstruction>(ins);
      if (rir.autoinc_max.has_value()) {
        return false;
      }
      st.EmitPure(FastOp{.op = FastOpCode::ResolveInsertRowId,
                         .flags = 0U,
                         .a = st.ResolveReg(rir.input),
                         .b = 0U,
                         .c = static_cast<std::uint16_t>(rir.output.value()),
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::CheckInsertRowId: {
      const auto& cir = InstructionGet<CheckInsertRowIdInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::CheckInsertRowId,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(cir.cursor.value()),
                         .b = st.ResolveReg(cir.rowid),
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::BuildTableRecord: {
      const auto& btr = InstructionGet<BuildTableRecordInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::BuildTableRecord,
                         .flags = static_cast<std::uint8_t>(btr.affinity_mode),
                         .a = static_cast<std::uint16_t>(btr.cursor.value()),
                         .b = static_cast<std::uint16_t>(btr.first_value.value()),
                         .c = static_cast<std::uint16_t>(btr.output.value()),
                         .d = btr.value_count,
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::InsertTable: {
      const auto& it = InstructionGet<InsertTableInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::InsertTable,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(it.cursor.value()),
                         .b = st.ResolveReg(it.rowid),
                         .c = st.ResolveReg(it.record),
                         .d = 0U,
                         .orig_pc = pc},
                  true);
      return true;
    }
    case InstructionKind::UpdateTable: {
      const auto& ut = InstructionGet<UpdateTableInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::UpdateTable,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(ut.cursor.value()),
                         .b = st.ResolveReg(ut.old_rowid),
                         .c = st.ResolveReg(ut.record),
                         .d = st.ResolveReg(ut.new_rowid),
                         .orig_pc = pc},
                  true);
      return true;
    }
    case InstructionKind::UpdateCurrentTable: {
      const auto& uct = InstructionGet<UpdateCurrentTableInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::UpdateCurrentTable,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(uct.cursor.value()),
                         .b = st.ResolveReg(uct.record),
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc},
                  true);
      return true;
    }
    case InstructionKind::DeleteTable: {
      const auto& dt = InstructionGet<DeleteTableInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::DeleteTable,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(dt.cursor.value()),
                         .b = st.ResolveReg(dt.rowid),
                         .c = 0U,
                         .d = 0U,
                         .orig_pc = pc},
                  true);
      return true;
    }
    case InstructionKind::InsertIndex: {
      const auto& ii = InstructionGet<InsertIndexInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::InsertIndex,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(ii.cursor.value()),
                         .b = static_cast<std::uint16_t>(ii.first_value.value()),
                         .c = static_cast<std::uint16_t>(ii.value_count),
                         .d = 0U,
                         .orig_pc = pc},
                  true);
      return true;
    }
    case InstructionKind::DeleteIndex: {
      const auto& di = InstructionGet<DeleteIndexInstruction>(ins);
      st.EmitPure(FastOp{.op = FastOpCode::DeleteIndex,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(di.cursor.value()),
                         .b = static_cast<std::uint16_t>(di.first_value.value()),
                         .c = static_cast<std::uint16_t>(di.value_count),
                         .d = 0U,
                         .orig_pc = pc},
                  true);
      return true;
    }
    case InstructionKind::CheckRowIdExists: {
      const auto& cre = InstructionGet<CheckRowIdExistsInstruction>(ins);
      if (cre.ignored_rowid.has_value()) {
        return false;
      }
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::CheckRowIdExists,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(cre.cursor.value()),
                         .b = st.ResolveReg(cre.rowid),
                         .c = st.pending_steps,
                         .d = cre.not_found_target.value(),
                         .orig_pc = pc});
      return true;
    }
    case InstructionKind::DeleteCurrentTable: {
      const auto& dct = InstructionGet<DeleteCurrentTableInstruction>(ins);
      ++st.pending_steps;
      st.EmitSync(FastOp{.op = FastOpCode::DeleteCurrentTable,
                         .flags = 0U,
                         .a = static_cast<std::uint16_t>(dct.cursor.value()),
                         .b = 0U,
                         .c = st.pending_steps,
                         .d = dct.exhausted_target.value(),
                         .orig_pc = pc});
      return true;
    }
    default:
      return false;
  }
}

}  // namespace

bool Vm::Impl::TryBuildFastOpsSafe() noexcept {
  fast_ops_attempted_ = true;
  try {
    BuildFastOps();
    return true;
  } catch (const std::bad_alloc&) {
    fast_ops_.ops.clear();
    fast_ops_.orig_to_fast_pc.clear();
    fast_ops_.hoisted_constants.clear();
    return false;
  } catch (const std::length_error&) {
    fast_ops_.ops.clear();
    fast_ops_.orig_to_fast_pc.clear();
    fast_ops_.hoisted_constants.clear();
    return false;
  }
}

void Vm::Impl::BuildFastOps() {
  fast_ops_.ops.clear();
  fast_ops_.orig_to_fast_pc.clear();
  fast_ops_.hoisted_constants.clear();

  const std::span<const Instruction> insns = program_->instructions();
  if (!program_->subroutines().empty() || !program_->coroutines().empty() || insns.empty() ||
      insns.size() > kMaxFastId || program_->register_count() > kMaxFastId ||
      program_->constants().size() > kMaxFastId || program_->parameter_count() > kMaxFastId ||
      program_->cursors().size() > kMaxFastId || program_->write_cursors().size() > kMaxFastId ||
      program_->aggregates().size() > kMaxFastId || program_->relations().size() > kMaxFastId ||
      program_->sorters().size() > kMaxFastId || program_->top_ns().size() > kMaxFastId ||
      program_->hash_groups().size() > kMaxFastId || program_->hash_joins().size() > kMaxFastId ||
      !HasFastWork(insns)) {
    return;
  }

  const std::size_t n = insns.size();
  const std::size_t nregs = program_->register_count();
  const FastOpBuildContext ctx{
      .program = *program_,
      .resolved_call_slots = resolved_call_slots_,
      .resolved_calls = resolved_calls_,
      .resolved_collations = resolved_collations_,
      .hash_groups = hash_group_configs_,
      .hash_joins = hash_join_configs_,
      .aggregates = aggregates_,
      .cursors = cursors_,
  };

  SmallBuffer<InsnPass1, 256U> insn_info(n, InsnPass1{});
  SmallBuffer<RegPass1, 64U> reg_info(nregs, RegPass1{});
  SmallBuffer<std::uint32_t, 16U> cursor_record_reads(program_->cursors().size(), 0U);
  SmallBuffer<std::uint8_t, 16U> cursor_peek_eligible(program_->cursors().size(), 0U);

  RunFastOpsPass1(ctx,
                  FastOpPass1Buffers{
                      .insn_info = insn_info.span(),
                      .reg_info = reg_info.span(),
                      .cursor_record_reads = cursor_record_reads.span(),
                      .cursor_peek_eligible = cursor_peek_eligible.span(),
                  },
                  fast_ops_.hoisted_constants);

  fast_ops_.orig_to_fast_pc.assign(n + 1U, 0U);
  fast_ops_.ops.reserve(n);

  FastOpEmitState emit{
      .ctx = ctx,
      .insn_info = insn_info.span(),
      .reg_info = reg_info.span(),
      .cursor_record_reads = cursor_record_reads.span(),
      .cursor_peek_eligible = cursor_peek_eligible.span(),
      .fast_ops = fast_ops_,
  };

  for (std::uint32_t pc = 0U; pc < n; ++pc) {
    if (pc > 0U && insn_info[pc].is_leader != 0U) {
      emit.FlushPendingSteps(pc);
      emit.ClearFieldCache();
    }
    fast_ops_.orig_to_fast_pc[pc] = static_cast<std::uint32_t>(fast_ops_.ops.size());

    if (insn_info[pc].elided_const != 0U) {
      emit.AccountSteps(1U, InstructionAddress{pc});
      continue;
    }

    const Instruction& ins = insns[pc];
    const auto kind = static_cast<InstructionKind>(ins.index());
    if (kind == InstructionKind::ReadField) {
      LowerReadField(emit, InstructionGet<ReadFieldInstruction>(ins), pc);
      continue;
    }
    if (TryLowerValueOrControlOp(emit, kind, ins, pc) || TryLowerCursorOp(emit, kind, ins, pc) ||
        TryLowerCapabilityOp(emit, kind, ins, pc) || TryLowerWriteOp(emit, kind, ins, pc)) {
      continue;
    }
    emit.EmitFallback(pc, !IsPureValueInstruction(kind));
  }

  emit.FlushPendingSteps(static_cast<std::uint32_t>(n));
  fast_ops_.orig_to_fast_pc[n] = static_cast<std::uint32_t>(fast_ops_.ops.size());

  RunFastOpsPostPass(ctx, insn_info.span(), cursor_peek_eligible.span(), reg_info.span(),
                     fast_ops_);
}

}  // namespace modern_sqlite
