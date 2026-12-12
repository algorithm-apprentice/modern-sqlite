#include "vm_fast_ops.hpp"

#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::BitwiseAnd;
using vm_detail::BitwiseNot;
using vm_detail::BitwiseOr;
using vm_detail::CountSqliteUtf8Chars;
using vm_detail::DispatchResult;
using vm_detail::EvaluateOrdering;
using vm_detail::FastOp;
using vm_detail::FastOpCode;
using vm_detail::FindSqliteInstrText;
using vm_detail::HoistedConstant;
using vm_detail::IsPureValueInstruction;
using vm_detail::kFastOpFlagBackward;
using vm_detail::kFastOpFlagBinaryNonNumericCmp;
using vm_detail::kFastOpFlagReadFieldRealAffinity;
using vm_detail::kFastOpFlagReadFieldRecord;
using vm_detail::kFastOpFlagReadFieldRowId;
using vm_detail::kNoResolvedCallSlot;
using vm_detail::ResolvedCall;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::ShiftArguments;
using vm_detail::ShiftInteger;
using vm_detail::SliceSqliteSubstrPositive;
using vm_detail::TruthValue;
using vm_detail::ValueByteSize;
using vm_detail::VmError;

constexpr std::uint32_t kNoPc = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint16_t kMaxFastId = 65534U;
constexpr std::uint16_t kStepFlushThreshold = 60000U;

struct FieldKey {
  std::uint16_t cursor = 0;
  std::uint32_t field = 0;
  std::uint16_t reg = 0;
};

[[nodiscard]] std::optional<std::uint16_t> LookupFieldCache(const std::vector<FieldKey>& cache,
                                                            std::uint16_t cursor,
                                                            std::uint32_t field) noexcept {
  for (const FieldKey& entry : cache) {
    if (entry.cursor == cursor && entry.field == field) {
      return entry.reg;
    }
  }
  return std::nullopt;
}

[[nodiscard]] bool IsBuiltinCollationPtr(const Collation* collation) noexcept {
  return collation == &BinaryCollation() || collation == &NoCaseCollation() ||
         collation == &RTrimCollation();
}

struct InstructionLocation {
  std::uint32_t pc = 0;
  std::uint32_t bb = 0;
};

// Exhaustive jump-target / basic-block-boundary collector.
void MarkBasicBlockLeaders(const Instruction& ins, std::uint32_t pc, std::size_t insn_count,
                           std::vector<std::uint8_t>& leaders) {
  const auto mark = [&](InstructionAddress target) noexcept {
    if (target.value() < insn_count) {
      leaders[target.value()] = 1U;
    }
  };
  const auto mark_next = [&]() noexcept {
    if (static_cast<std::size_t>(pc) + 1U < insn_count) {
      leaders[pc + 1U] = 1U;
    }
  };

  std::visit(
      [&]<typename Op>(const Op& op) noexcept {
        if constexpr (std::is_same_v<Op, JumpInstruction> ||
                      std::is_same_v<Op, JumpIfInstruction>) {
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
                             std::is_same_v<Op, RewindRelationInstruction> ||
                             std::is_same_v<Op, PopRelationInstruction> ||
                             std::is_same_v<Op, FilterVirtualCursorInstruction>) {
          mark(op.empty_target);
          mark_next();
        } else if constexpr (std::is_same_v<Op, NextInstruction> ||
                             std::is_same_v<Op, NextRowIdListInstruction> ||
                             std::is_same_v<Op, NextSorterInstruction> ||
                             std::is_same_v<Op, NextTopNInstruction> ||
                             std::is_same_v<Op, NextRelationInstruction> ||
                             std::is_same_v<Op, NextRelationPrefixInstruction>) {
          mark(op.next_target);
          mark_next();
        } else if constexpr (std::is_same_v<Op, PreviousInstruction>) {
          mark(op.previous_target);
          mark_next();
        } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction> ||
                             std::is_same_v<Op, SeekIndexInstruction> ||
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
        } else if constexpr (std::is_same_v<Op, CheckRelationLookupInstruction>) {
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
      },
      ins);
}

struct RegisterAnalysis {
  std::vector<std::uint32_t> write_count;
  std::vector<std::uint32_t> sole_const_pc;
  std::vector<std::uint32_t> def_bb;
  std::vector<std::uint32_t> min_read_bb;
  std::vector<std::uint32_t> max_read_bb;
  std::vector<std::uint8_t> disqualified_cse;
};

// Exhaustively record every register write and read across all Instruction variants so that
// constant hoisting (write_count == 1) and basic-block ReadField CSE are provably sound.
void AnalyzeInstructionRegisters(const BytecodeProgram& program, const Instruction& ins,
                                 InstructionLocation loc, RegisterAnalysis& out) {
  const std::uint32_t pc = loc.pc;
  const std::uint32_t bb = loc.bb;
  const auto note_write = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.write_count.size()) {
      ++out.write_count[r];
      out.def_bb[r] = bb;
    }
  };
  const auto note_write_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      note_write(RegisterId{first.value() + i});
    }
  };
  const auto note_native_read = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.min_read_bb.size()) {
      if (bb < out.min_read_bb[r]) {
        out.min_read_bb[r] = bb;
      }
      if (bb > out.max_read_bb[r]) {
        out.max_read_bb[r] = bb;
      }
    }
  };
  const auto disqualify = [&](RegisterId reg) noexcept {
    const std::uint32_t r = reg.value();
    if (r < out.disqualified_cse.size()) {
      out.disqualified_cse[r] = 1U;
    }
  };
  const auto disqualify_range = [&](RegisterId first, std::uint32_t count) noexcept {
    for (std::uint32_t i = 0U; i < count; ++i) {
      disqualify(RegisterId{first.value() + i});
    }
  };

  std::visit(
      [&]<typename Op>(const Op& op) noexcept {
        if constexpr (std::is_same_v<Op, LoadConstantInstruction>) {
          const std::uint32_t r = op.output.value();
          if (r < out.write_count.size()) {
            ++out.write_count[r];
            out.def_bb[r] = bb;
            out.sole_const_pc[r] = pc;
          }
        } else if constexpr (std::is_same_v<Op, LoadParameterInstruction> ||
                             std::is_same_v<Op, ReadFieldInstruction> ||
                             std::is_same_v<Op, ReadRowIdInstruction> ||
                             std::is_same_v<Op, CurrentTimeInstruction> ||
                             std::is_same_v<Op, RewindRowIdListInstruction> ||
                             std::is_same_v<Op, NextRowIdListInstruction> ||
                             std::is_same_v<Op, ReadSorterFieldInstruction> ||
                             std::is_same_v<Op, ReadTopNFieldInstruction> ||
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
          disqualify_range(op.first_argument, op.argument_count);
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
        } else if constexpr (std::is_same_v<Op, InsertSorterInstruction> ||
                             std::is_same_v<Op, InsertTopNInstruction> ||
                             std::is_same_v<Op, InsertRelationInstruction> ||
                             std::is_same_v<Op, InsertIndexInstruction> ||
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
        } else if constexpr (std::is_same_v<Op, CheckTopNInstruction> ||
                             std::is_same_v<Op, SeekIndexInstruction> ||
                             std::is_same_v<Op, CheckIndexRangeInstruction> ||
                             std::is_same_v<Op, ContainsRelationInstruction> ||
                             std::is_same_v<Op, DeleteRelationInstruction> ||
                             std::is_same_v<Op, SeekRelationPrefixInstruction> ||
                             std::is_same_v<Op, NextRelationPrefixInstruction>) {
          disqualify_range(op.first_key, op.key_count);
        } else if constexpr (std::is_same_v<Op, SeekRowIdInstruction> ||
                             std::is_same_v<Op, ProbeRelationMembershipInstruction>) {
          disqualify(op.key);
        } else if constexpr (std::is_same_v<Op, SeekTableRowIdInstruction>) {
          const std::uint32_t count =
              op.without_rowid_pk_count == 0U ? 1U : op.without_rowid_pk_count;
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
      },
      ins);
}

[[nodiscard]] FastOpCode MapBinaryOp(BinaryOperation op) noexcept {
  switch (op) {
    case BinaryOperation::Add:
      return FastOpCode::Add;
    case BinaryOperation::Subtract:
      return FastOpCode::Subtract;
    case BinaryOperation::Multiply:
      return FastOpCode::Multiply;
    case BinaryOperation::Divide:
      return FastOpCode::Divide;
    case BinaryOperation::Remainder:
      return FastOpCode::Remainder;
    case BinaryOperation::BitwiseAnd:
      return FastOpCode::BitwiseAnd;
    case BinaryOperation::BitwiseOr:
      return FastOpCode::BitwiseOr;
    case BinaryOperation::ShiftLeft:
      return FastOpCode::ShiftLeft;
    case BinaryOperation::ShiftRight:
      return FastOpCode::ShiftRight;
    case BinaryOperation::LogicalAnd:
      return FastOpCode::LogicalAnd;
    case BinaryOperation::LogicalOr:
      return FastOpCode::LogicalOr;
    case BinaryOperation::Concatenate:
      return FastOpCode::FallbackOrig;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] FastOpCode MapCompareOp(SqlComparison cmp) noexcept {
  switch (cmp) {
    case SqlComparison::Equal:
      return FastOpCode::CmpEq;
    case SqlComparison::NotEqual:
      return FastOpCode::CmpNe;
    case SqlComparison::Less:
      return FastOpCode::CmpLt;
    case SqlComparison::LessEqual:
      return FastOpCode::CmpLe;
    case SqlComparison::Greater:
      return FastOpCode::CmpGt;
    case SqlComparison::GreaterEqual:
      return FastOpCode::CmpGe;
    case SqlComparison::Is:
      return FastOpCode::CmpIs;
    case SqlComparison::IsNot:
      return FastOpCode::CmpIsNot;
  }
  return FastOpCode::FallbackOrig;
}

[[nodiscard]] FastOpCode MapJumpIfOp(JumpCondition cond) noexcept {
  switch (cond) {
    case JumpCondition::IfTrue:
      return FastOpCode::JumpIfTrue;
    case JumpCondition::IfFalse:
      return FastOpCode::JumpIfFalse;
    case JumpCondition::IfTrueOrNull:
      return FastOpCode::JumpIfTrueOrNull;
    case JumpCondition::IfFalseOrNull:
      return FastOpCode::JumpIfFalseOrNull;
    case JumpCondition::IfNull:
      return FastOpCode::JumpIfNull;
    case JumpCondition::IfNotNull:
      return FastOpCode::JumpIfNotNull;
  }
  return FastOpCode::FallbackOrig;
}

}  // namespace

void Vm::Impl::BuildFastOps() noexcept {
  fast_ops_.ops.clear();
  fast_ops_.orig_to_fast_pc.clear();
  fast_ops_.hoisted_constants.clear();

  if (fast_kernels_.kind != vm_detail::FastKernelKind::None) {
    return;
  }
  if (!program_->subroutines().empty() || !program_->coroutines().empty() ||
      !program_->write_cursors().empty()) {
    return;
  }
  const std::span<const Instruction> insns = program_->instructions();
  if (insns.empty() || insns.size() > kMaxFastId || program_->register_count() > kMaxFastId ||
      program_->constants().size() > kMaxFastId || program_->parameter_count() > kMaxFastId ||
      program_->cursors().size() > kMaxFastId || program_->aggregates().size() > kMaxFastId) {
    return;
  }

  // Only build FastOp stream when the program contains an actual scan loop.
  bool has_scan_loop = false;
  for (const Instruction& ins : insns) {
    if (std::holds_alternative<NextInstruction>(ins) ||
        std::holds_alternative<PreviousInstruction>(ins)) {
      has_scan_loop = true;
      break;
    }
  }
  if (!has_scan_loop) {
    return;
  }

  try {
    const std::size_t n = insns.size();
    const std::size_t nregs = program_->register_count();

    std::vector<std::uint8_t> is_leader(n, 0U);
    is_leader[0] = 1U;
    for (std::uint32_t pc = 0U; pc < n; ++pc) {
      MarkBasicBlockLeaders(insns[pc], pc, n, is_leader);
    }

    std::vector<std::uint32_t> bb_of(n, 0U);
    std::uint32_t current_bb = 0U;
    for (std::size_t pc = 0U; pc < n; ++pc) {
      if (pc > 0U && is_leader[pc] != 0U) {
        ++current_bb;
      }
      bb_of[pc] = current_bb;
    }

    RegisterAnalysis reg_info{
        .write_count = std::vector<std::uint32_t>(nregs, 0U),
        .sole_const_pc = std::vector<std::uint32_t>(nregs, kNoPc),
        .def_bb = std::vector<std::uint32_t>(nregs, 0U),
        .min_read_bb = std::vector<std::uint32_t>(nregs, std::numeric_limits<std::uint32_t>::max()),
        .max_read_bb = std::vector<std::uint32_t>(nregs, 0U),
        .disqualified_cse = std::vector<std::uint8_t>(nregs, 0U),
    };
    for (std::uint32_t pc = 0U; pc < n; ++pc) {
      AnalyzeInstructionRegisters(*program_, insns[pc],
                                  InstructionLocation{.pc = pc, .bb = bb_of[pc]}, reg_info);
    }

    // Identify loop-invariant constants: single-write registers written solely by LoadConstant.
    std::vector<std::uint8_t> elided_const_pc(n, 0U);
    for (std::size_t r = 0U; r < nregs; ++r) {
      if (reg_info.write_count[r] == 1U && reg_info.sole_const_pc[r] != kNoPc) {
        const std::uint32_t cpc = reg_info.sole_const_pc[r];
        const auto& lc = std::get<LoadConstantInstruction>(insns[cpc]);
        fast_ops_.hoisted_constants.push_back(HoistedConstant{
            .reg = static_cast<std::uint16_t>(r),
            .constant = static_cast<std::uint16_t>(lc.constant.value()),
        });
        elided_const_pc[cpc] = 1U;
      }
    }

    std::vector<std::uint16_t> reg_alias(nregs);
    for (std::size_t r = 0U; r < nregs; ++r) {
      reg_alias[r] = static_cast<std::uint16_t>(r);
    }
    const auto resolve_reg = [&](RegisterId reg) noexcept -> std::uint16_t {
      return reg_alias[reg.value()];
    };

    const auto can_cse_dup = [&](std::uint32_t reg, std::uint32_t expected_writes,
                                 std::uint32_t bb) noexcept -> bool {
      return reg_info.write_count[reg] == expected_writes && reg_info.disqualified_cse[reg] == 0U &&
             reg_info.def_bb[reg] == bb &&
             (reg_info.min_read_bb[reg] > reg_info.max_read_bb[reg] ||
              (reg_info.min_read_bb[reg] == bb && reg_info.max_read_bb[reg] == bb));
    };

    fast_ops_.orig_to_fast_pc.assign(n + 1U, 0U);
    fast_ops_.ops.reserve(n);

    std::vector<FieldKey> raw_field_cache;
    std::vector<FieldKey> real_field_cache;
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
      if (pc > 0U && is_leader[pc] != 0U) {
        flush_pending_steps(pc);
        raw_field_cache.clear();
        real_field_cache.clear();
      }
      fast_ops_.orig_to_fast_pc[pc] = static_cast<std::uint32_t>(fast_ops_.ops.size());

      if (elided_const_pc[pc] != 0U) {
        ++pending_steps;
        if (pending_steps >= kStepFlushThreshold) {
          flush_pending_steps(pc);
        }
        continue;
      }

      const Instruction& ins = insns[pc];
      const auto kind = static_cast<InstructionKind>(ins.index());

      // ReadField (+ optional in-place RealAffinity fusion & intra-BB local CSE).
      if (const auto* rf = std::get_if<ReadFieldInstruction>(&ins); rf != nullptr) {
        const ReadCursorDescriptor& desc = program_->cursor(rf->cursor);
        const CursorFieldSource& src = desc.fields[rf->field.value()];
        const bool non_vtab = desc.storage == CursorStorageKind::RowIdTable ||
                              desc.storage == CursorStorageKind::Index;
        const bool is_record_field = non_vtab && src.kind == CursorFieldSourceKind::RecordField &&
                                     src.record_field <= kMaxFastId &&
                                     !rf->missing_value_affinity.has_value();
        const bool is_rowid_field = desc.storage == CursorStorageKind::RowIdTable &&
                                    src.kind == CursorFieldSourceKind::RowId;

        if (is_record_field) {
          const auto cur_id = static_cast<std::uint16_t>(rf->cursor.value());
          const std::uint32_t field_desc_id = rf->field.value();
          const auto fld_id = static_cast<std::uint16_t>(src.record_field);
          const std::uint32_t out_r = rf->output.value();
          const bool fused_real =
              (static_cast<std::size_t>(pc) + 1U < n) && is_leader[pc + 1U] == 0U &&
              std::holds_alternative<RealAffinityInstruction>(insns[pc + 1U]) &&
              std::get<RealAffinityInstruction>(insns[pc + 1U]).input == rf->output &&
              std::get<RealAffinityInstruction>(insns[pc + 1U]).output == rf->output;

          if (fused_real) {
            if (const auto prev = LookupFieldCache(real_field_cache, cur_id, field_desc_id);
                prev.has_value() && can_cse_dup(out_r, 2U, bb_of[pc])) {
              reg_alias[out_r] = *prev;
              pending_steps += 2U;
              fast_ops_.orig_to_fast_pc[pc + 1U] = static_cast<std::uint32_t>(fast_ops_.ops.size());
              ++pc;
              if (pending_steps >= kStepFlushThreshold) {
                flush_pending_steps(pc);
              }
              continue;
            }
            fast_ops_.ops.push_back(FastOp{
                .op = FastOpCode::ReadField,
                .flags = static_cast<std::uint8_t>(kFastOpFlagReadFieldRecord |
                                                   kFastOpFlagReadFieldRealAffinity),
                .a = cur_id,
                .b = fld_id,
                .c = static_cast<std::uint16_t>(out_r),
                .d = 0U,
                .orig_pc = pc,
            });
            if (reg_info.write_count[out_r] == 2U) {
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

          if (const auto prev = LookupFieldCache(raw_field_cache, cur_id, field_desc_id);
              prev.has_value() && can_cse_dup(out_r, 1U, bb_of[pc])) {
            reg_alias[out_r] = *prev;
            ++pending_steps;
            if (pending_steps >= kStepFlushThreshold) {
              flush_pending_steps(pc);
            }
            continue;
          }
          fast_ops_.ops.push_back(FastOp{
              .op = FastOpCode::ReadField,
              .flags = kFastOpFlagReadFieldRecord,
              .a = cur_id,
              .b = fld_id,
              .c = static_cast<std::uint16_t>(out_r),
              .d = 0U,
              .orig_pc = pc,
          });
          if (reg_info.write_count[out_r] == 1U) {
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

      if (const auto* rr = std::get_if<ReadRowIdInstruction>(&ins); rr != nullptr) {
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
      } else if (const auto* bin = std::get_if<BinaryInstruction>(&ins); bin != nullptr) {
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
      } else if (const auto* un = std::get_if<UnaryInstruction>(&ins); un != nullptr) {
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
      } else if (const auto* cmp = std::get_if<CompareInstruction>(&ins); cmp != nullptr) {
        const bool binary_non_numeric =
            (cmp->affinity == TypeAffinity::None || cmp->affinity == TypeAffinity::Blob ||
             cmp->affinity == TypeAffinity::Text) &&
            resolved_collations_[cmp->collation.value()] == &BinaryCollation();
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
      } else if (const auto* jmp = std::get_if<JumpInstruction>(&ins); jmp != nullptr) {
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
      } else if (const auto* jif = std::get_if<JumpIfInstruction>(&ins); jif != nullptr) {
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
      } else if (const auto* lc = std::get_if<LoadConstantInstruction>(&ins); lc != nullptr) {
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
      } else if (const auto* lp = std::get_if<LoadParameterInstruction>(&ins); lp != nullptr) {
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
      } else if (const auto* cp = std::get_if<CopyInstruction>(&ins); cp != nullptr) {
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
      } else if (const auto* ra = std::get_if<RealAffinityInstruction>(&ins); ra != nullptr) {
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
      } else if (const auto* nxt = std::get_if<NextInstruction>(&ins); nxt != nullptr) {
        const ReadCursorDescriptor& desc = program_->cursor(nxt->cursor);
        if (desc.storage == CursorStorageKind::RowIdTable ||
            desc.storage == CursorStorageKind::Index) {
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
      } else if (const auto* cs = std::get_if<CallScalarInstruction>(&ins); cs != nullptr) {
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
      } else if (const auto* ccs = std::get_if<CallColumnScalarInstruction>(&ins); ccs != nullptr) {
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
              const auto flags = static_cast<std::uint8_t>(
                  (static_cast<std::uint32_t>(bkind) << 1U) | (ccs->real_affinity ? 1U : 0U));
              fast_ops_.ops.push_back(FastOp{
                  .op = FastOpCode::CallColumnScalar,
                  .flags = flags,
                  .a = static_cast<std::uint16_t>(ccs->cursor.value()),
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
      } else if (const auto* sa = std::get_if<StepAggregateInstruction>(&ins); sa != nullptr) {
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
      } else if (const auto* row = std::get_if<ResultRowInstruction>(&ins); row != nullptr) {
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
      } else if (std::holds_alternative<HaltInstruction>(ins)) {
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
    for (std::uint32_t fpc = 0U; fpc < fast_ops_.ops.size(); ++fpc) {
      FastOp& fop = fast_ops_.ops[fpc];
      switch (fop.op) {
        case FastOpCode::Jump:
        case FastOpCode::JumpIfTrue:
        case FastOpCode::JumpIfFalse:
        case FastOpCode::JumpIfTrueOrNull:
        case FastOpCode::JumpIfFalseOrNull:
        case FastOpCode::JumpIfNull:
        case FastOpCode::JumpIfNotNull:
        case FastOpCode::Next: {
          const std::uint32_t target = fast_ops_.orig_to_fast_pc[fop.d];
          fop.d = target;
          if (target <= fpc) {
            fop.flags |= kFastOpFlagBackward;
          }
          break;
        }
        default:
          break;
      }
    }
  } catch (const std::bad_alloc&) {
    fast_ops_.ops.clear();
    fast_ops_.orig_to_fast_pc.clear();
    fast_ops_.hoisted_constants.clear();
  } catch (const std::length_error&) {
    fast_ops_.ops.clear();
    fast_ops_.orig_to_fast_pc.clear();
    fast_ops_.hoisted_constants.clear();
  } catch (const std::bad_variant_access&) {
    fast_ops_.ops.clear();
    fast_ops_.orig_to_fast_pc.clear();
    fast_ops_.hoisted_constants.clear();
  }
}

bool Vm::Impl::TryRunFastOps(VmStep& step_out) {
  const FastOp* const ops = fast_ops_.ops.data();
  const Instruction* const orig_insns = program_->instructions().data();
  const std::uint32_t* const orig_to_fast = fast_ops_.orig_to_fast_pc.data();
  SqlValue* const regs = registers_.data();
  const bool allow_format4_ints = record_options_.schema_format >= RecordSchemaFormat::Four;

  if (!fast_ops_constants_loaded_) {
    for (const HoistedConstant& hc : fast_ops_.hoisted_constants) {
      SqlValueAccess::BorrowStable(regs[hc.reg], program_->constant(ConstantId{hc.constant}));
    }
    fast_ops_constants_loaded_ = true;
  }

  const FastOp* pc = ops + orig_to_fast[program_counter_];
  std::uint64_t step_instruction_count = 0U;

  const auto flush_counters = [&]() noexcept {
    if (step_instruction_count != 0U) {
      constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
      if (step_instruction_count >= kMaxU64 - executed_instruction_count_) {
        executed_instruction_count_ = kMaxU64;
      } else {
        executed_instruction_count_ += step_instruction_count;
      }
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::VmInstructions,
                                   step_instruction_count);
    }
  };
  const auto fail_step = [&](std::uint32_t orig_pc, Error error) noexcept -> bool {
    program_counter_ = orig_pc + 1U;
    flush_counters();
    return FailFast(std::move(error));
  };
  const auto check_backward_interrupt = [&](const FastOp& op) noexcept -> bool {
    if ((op.flags & kFastOpFlagBackward) != 0U && interrupt_flag_ != nullptr &&
        interrupt_flag_->load(std::memory_order_relaxed)) [[unlikely]] {
      program_counter_ = op.orig_pc;
      flush_counters();
      return FailFast(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
    }
    return true;
  };
  const auto fallback_binary = [&](const FastOp& op) -> bool {
    BinaryInstruction patched = std::get<BinaryInstruction>(orig_insns[op.orig_pc]);
    patched.left = RegisterId{op.a};
    patched.right = RegisterId{op.b};
    patched.output = RegisterId{op.c};
    DispatchResult res = Execute(op.orig_pc, patched);
    if (!res.has_value()) {
      return fail_step(op.orig_pc, std::move(res.error()));
    }
    return true;
  };
  const auto fallback_unary = [&](const FastOp& op) -> bool {
    UnaryInstruction patched = std::get<UnaryInstruction>(orig_insns[op.orig_pc]);
    patched.input = RegisterId{op.a};
    patched.output = RegisterId{op.c};
    DispatchResult res = Execute(op.orig_pc, patched);
    if (!res.has_value()) {
      return fail_step(op.orig_pc, std::move(res.error()));
    }
    return true;
  };
  const auto fallback_compare = [&](const FastOp& op) -> bool {
    CompareInstruction patched = std::get<CompareInstruction>(orig_insns[op.orig_pc]);
    patched.left = RegisterId{op.a};
    patched.right = RegisterId{op.b};
    patched.output = RegisterId{op.c};
    DispatchResult res = Execute(op.orig_pc, patched);
    if (!res.has_value()) {
      return fail_step(op.orig_pc, std::move(res.error()));
    }
    if (!IsBuiltinCollationPtr(resolved_collations_[patched.collation.value()])) {
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
      SyncExternalCursorInvalidation();
    }
    return true;
  };

  const auto exec_compare = [&]<SqlComparison Cmp>(const FastOp& op) -> bool {
    const SqlValue& lhs = regs[op.a];
    const SqlValue& rhs = regs[op.b];
    const SqlValueType lt = lhs.type();
    const SqlValueType rt = rhs.type();
    const auto apply_cmp = [](auto lv, auto rv) constexpr noexcept -> bool {
      if constexpr (Cmp == SqlComparison::Equal || Cmp == SqlComparison::Is) {
        return lv == rv;
      } else if constexpr (Cmp == SqlComparison::NotEqual || Cmp == SqlComparison::IsNot) {
        return lv != rv;
      } else if constexpr (Cmp == SqlComparison::Less) {
        return lv < rv;
      } else if constexpr (Cmp == SqlComparison::LessEqual) {
        return lv <= rv;
      } else if constexpr (Cmp == SqlComparison::Greater) {
        return lv > rv;
      } else {
        return lv >= rv;
      }
    };
    if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
      SqlValueAccess::SetInteger(
          regs[op.c],
          apply_cmp(SqlValueAccess::Integer(lhs), SqlValueAccess::Integer(rhs)) ? 1 : 0);
      return true;
    }
    if (lt == SqlValueType::Real && rt == SqlValueType::Real) {
      SqlValueAccess::SetInteger(
          regs[op.c], apply_cmp(SqlValueAccess::Real(lhs), SqlValueAccess::Real(rhs)) ? 1 : 0);
      return true;
    }
    if (lt == SqlValueType::Integer && rt == SqlValueType::Real) {
      const std::strong_ordering ord =
          CompareSqlIntegerAndReal(SqlValueAccess::Integer(lhs), SqlValueAccess::Real(rhs));
      SqlValueAccess::SetInteger(regs[op.c], EvaluateOrdering(ord, Cmp) ? 1 : 0);
      return true;
    }
    if (lt == SqlValueType::Real && rt == SqlValueType::Integer) {
      const std::strong_ordering ord =
          CompareSqlRealAndInteger(SqlValueAccess::Real(lhs), SqlValueAccess::Integer(rhs));
      SqlValueAccess::SetInteger(regs[op.c], EvaluateOrdering(ord, Cmp) ? 1 : 0);
      return true;
    }
    if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
      if constexpr (Cmp == SqlComparison::Is) {
        SqlValueAccess::SetInteger(regs[op.c], lt == rt ? 1 : 0);
      } else if constexpr (Cmp == SqlComparison::IsNot) {
        SqlValueAccess::SetInteger(regs[op.c], lt != rt ? 1 : 0);
      } else {
        SqlValueAccess::SetNull(regs[op.c]);
      }
      return true;
    }
    if (lt == SqlValueType::Text && rt == SqlValueType::Text &&
        (op.flags & kFastOpFlagBinaryNonNumericCmp) != 0U) {
      const std::string_view lv = SqlValueAccess::Text(lhs).bytes();
      const std::string_view rv = SqlValueAccess::Text(rhs).bytes();
      const int c = lv.compare(rv);
      const std::strong_ordering ord = c < 0   ? std::strong_ordering::less
                                       : c > 0 ? std::strong_ordering::greater
                                               : std::strong_ordering::equal;
      SqlValueAccess::SetInteger(regs[op.c], EvaluateOrdering(ord, Cmp) ? 1 : 0);
      return true;
    }
    return fallback_compare(op);
  };

  while (true) {
    const FastOp op = *pc++;
    switch (op.op) {
      case FastOpCode::Add: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (const auto r = CheckedAdd(lv, rv); r.has_value()) {
            SqlValueAccess::SetInteger(regs[op.c], *r);
          } else {
            SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) + static_cast<double>(rv));
          }
          continue;
        }
        if ((lt == SqlValueType::Real || lt == SqlValueType::Integer) &&
            (rt == SqlValueType::Real || rt == SqlValueType::Integer)) {
          const double lv = lt == SqlValueType::Real
                                ? SqlValueAccess::Real(lhs)
                                : static_cast<double>(SqlValueAccess::Integer(lhs));
          const double rv = rt == SqlValueType::Real
                                ? SqlValueAccess::Real(rhs)
                                : static_cast<double>(SqlValueAccess::Integer(rhs));
          SqlValueAccess::SetReal(regs[op.c], lv + rv);
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Subtract: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (const auto r = CheckedSubtract(lv, rv); r.has_value()) {
            SqlValueAccess::SetInteger(regs[op.c], *r);
          } else {
            SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) - static_cast<double>(rv));
          }
          continue;
        }
        if ((lt == SqlValueType::Real || lt == SqlValueType::Integer) &&
            (rt == SqlValueType::Real || rt == SqlValueType::Integer)) {
          const double lv = lt == SqlValueType::Real
                                ? SqlValueAccess::Real(lhs)
                                : static_cast<double>(SqlValueAccess::Integer(lhs));
          const double rv = rt == SqlValueType::Real
                                ? SqlValueAccess::Real(rhs)
                                : static_cast<double>(SqlValueAccess::Integer(rhs));
          SqlValueAccess::SetReal(regs[op.c], lv - rv);
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Multiply: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (const auto r = CheckedMultiply(lv, rv); r.has_value()) {
            SqlValueAccess::SetInteger(regs[op.c], *r);
          } else {
            SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) * static_cast<double>(rv));
          }
          continue;
        }
        if ((lt == SqlValueType::Real || lt == SqlValueType::Integer) &&
            (rt == SqlValueType::Real || rt == SqlValueType::Integer)) {
          const double lv = lt == SqlValueType::Real
                                ? SqlValueAccess::Real(lhs)
                                : static_cast<double>(SqlValueAccess::Integer(lhs));
          const double rv = rt == SqlValueType::Real
                                ? SqlValueAccess::Real(rhs)
                                : static_cast<double>(SqlValueAccess::Integer(rhs));
          SqlValueAccess::SetReal(regs[op.c], lv * rv);
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Divide: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (rv == 0) {
            SqlValueAccess::SetNull(regs[op.c]);
          } else if (lv == std::numeric_limits<std::int64_t>::min() && rv == -1) {
            SqlValueAccess::SetReal(regs[op.c], static_cast<double>(lv) / static_cast<double>(rv));
          } else {
            SqlValueAccess::SetInteger(regs[op.c], lv / rv);
          }
          continue;
        }
        if ((lt == SqlValueType::Real || lt == SqlValueType::Integer) &&
            (rt == SqlValueType::Real || rt == SqlValueType::Integer)) {
          const double lv = lt == SqlValueType::Real
                                ? SqlValueAccess::Real(lhs)
                                : static_cast<double>(SqlValueAccess::Integer(lhs));
          const double rv = rt == SqlValueType::Real
                                ? SqlValueAccess::Real(rhs)
                                : static_cast<double>(SqlValueAccess::Integer(rhs));
          if (rv == 0.0) {
            SqlValueAccess::SetNull(regs[op.c]);
          } else {
            SqlValueAccess::SetReal(regs[op.c], lv / rv);
          }
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Remainder: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (rv == 0) {
            SqlValueAccess::SetNull(regs[op.c]);
          } else {
            const std::int64_t rem =
                (lv == std::numeric_limits<std::int64_t>::min() && rv == -1) ? 0 : (lv % rv);
            SqlValueAccess::SetInteger(regs[op.c], rem);
          }
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::BitwiseAnd: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c], BitwiseAnd(SqlValueAccess::Integer(lhs), SqlValueAccess::Integer(rhs)));
          continue;
        }
        if (lhs.type() == SqlValueType::Null || rhs.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::BitwiseOr: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c], BitwiseOr(SqlValueAccess::Integer(lhs), SqlValueAccess::Integer(rhs)));
          continue;
        }
        if (lhs.type() == SqlValueType::Null || rhs.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::ShiftLeft: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c], ShiftInteger(ShiftArguments{.value = SqlValueAccess::Integer(lhs),
                                                      .count = SqlValueAccess::Integer(rhs)},
                                       true));
          continue;
        }
        if (lhs.type() == SqlValueType::Null || rhs.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::ShiftRight: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c], ShiftInteger(ShiftArguments{.value = SqlValueAccess::Integer(lhs),
                                                      .count = SqlValueAccess::Integer(rhs)},
                                       false));
          continue;
        }
        if (lhs.type() == SqlValueType::Null || rhs.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::LogicalAnd: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c],
              (SqlValueAccess::Integer(lhs) != 0 && SqlValueAccess::Integer(rhs) != 0) ? 1 : 0);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::LogicalOr: {
        const SqlValue& lhs = regs[op.a];
        const SqlValue& rhs = regs[op.b];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(
              regs[op.c],
              (SqlValueAccess::Integer(lhs) != 0 || SqlValueAccess::Integer(rhs) != 0) ? 1 : 0);
          continue;
        }
        if (!fallback_binary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::Negate: {
        const SqlValue& src = regs[op.a];
        const SqlValueType st = src.type();
        if (st == SqlValueType::Integer) {
          const std::int64_t v = SqlValueAccess::Integer(src);
          if (v == std::numeric_limits<std::int64_t>::min()) {
            SqlValueAccess::SetReal(regs[op.c], -static_cast<double>(v));
          } else {
            SqlValueAccess::SetInteger(regs[op.c], -v);
          }
          continue;
        }
        if (st == SqlValueType::Real) {
          SqlValueAccess::SetReal(regs[op.c], -SqlValueAccess::Real(src));
          continue;
        }
        if (st == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_unary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::BitwiseNot: {
        const SqlValue& src = regs[op.a];
        if (src.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.c], BitwiseNot(SqlValueAccess::Integer(src)));
          continue;
        }
        if (src.type() == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_unary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::LogicalNot: {
        const SqlValue& src = regs[op.a];
        const SqlValueType st = src.type();
        if (st == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(src) == 0 ? 1 : 0);
          continue;
        }
        if (st == SqlValueType::Real) {
          SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Real(src) == 0.0 ? 1 : 0);
          continue;
        }
        if (st == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.c]);
          continue;
        }
        if (!fallback_unary(op)) {
          return false;
        }
        continue;
      }
      case FastOpCode::CmpEq:
        if (!exec_compare.template operator()<SqlComparison::Equal>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpNe:
        if (!exec_compare.template operator()<SqlComparison::NotEqual>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpLt:
        if (!exec_compare.template operator()<SqlComparison::Less>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpLe:
        if (!exec_compare.template operator()<SqlComparison::LessEqual>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpGt:
        if (!exec_compare.template operator()<SqlComparison::Greater>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpGe:
        if (!exec_compare.template operator()<SqlComparison::GreaterEqual>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpIs:
        if (!exec_compare.template operator()<SqlComparison::Is>(op)) {
          return false;
        }
        continue;
      case FastOpCode::CmpIsNot:
        if (!exec_compare.template operator()<SqlComparison::IsNot>(op)) {
          return false;
        }
        continue;
      case FastOpCode::Jump:
        step_instruction_count += op.a;
        if (!check_backward_interrupt(op)) {
          return false;
        }
        pc = ops + op.d;
        continue;
      case FastOpCode::JumpIfTrue: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) != 0)
                               : (TruthValue(input) == SqlTruthValue::True);
        if (taken) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::JumpIfFalse: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) == 0)
                               : (TruthValue(input) == SqlTruthValue::False);
        if (taken) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::JumpIfTrueOrNull: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) != 0)
                               : (TruthValue(input) != SqlTruthValue::False);
        if (taken) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::JumpIfFalseOrNull: {
        step_instruction_count += op.b;
        const SqlValue& input = regs[op.a];
        const bool taken = input.type() == SqlValueType::Integer
                               ? (SqlValueAccess::Integer(input) == 0)
                               : (TruthValue(input) != SqlTruthValue::True);
        if (taken) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::JumpIfNull: {
        step_instruction_count += op.b;
        if (regs[op.a].type() == SqlValueType::Null) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::JumpIfNotNull: {
        step_instruction_count += op.b;
        if (regs[op.a].type() != SqlValueType::Null) {
          if (!check_backward_interrupt(op)) {
            return false;
          }
          pc = ops + op.d;
        }
        continue;
      }
      case FastOpCode::LoadConstant:
        SqlValueAccess::BorrowStable(regs[op.c], program_->constant(ConstantId{op.a}));
        continue;
      case FastOpCode::LoadParameter:
        SqlValueAccess::BorrowStable(regs[op.c], parameters_[op.a]);
        continue;
      case FastOpCode::Copy: {
        const SqlValue& src = regs[op.a];
        const SqlValueType t = src.type();
        const std::uint8_t st = src.subtype();
        if (t == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(src));
          regs[op.c].set_subtype(st);
          continue;
        }
        if (t == SqlValueType::Real) {
          SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(src));
          regs[op.c].set_subtype(st);
          continue;
        }
        if (t == SqlValueType::Null && !src.has_pointer()) {
          SqlValueAccess::SetNull(regs[op.c]);
          regs[op.c].set_subtype(st);
          continue;
        }
        if (ValueByteSize(src) <= limits_.maximum_value_bytes) {
          auto copied = SqlValueAccess::Copy(regs[op.c], src);
          if (!copied.has_value()) {
            return fail_step(op.orig_pc, std::move(copied.error()));
          }
          continue;
        }
        const CopyInstruction patched{.input = RegisterId{op.a}, .output = RegisterId{op.c}};
        DispatchResult res = Execute(op.orig_pc, patched);
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        continue;
      }
      case FastOpCode::RealAffinity: {
        const SqlValue& src = regs[op.a];
        const SqlValueType t = src.type();
        if (t == SqlValueType::Integer) {
          SqlValueAccess::SetReal(regs[op.c], static_cast<double>(SqlValueAccess::Integer(src)));
          continue;
        }
        if (t == SqlValueType::Real) {
          if (op.a != op.c) {
            const std::uint8_t st = src.subtype();
            SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(src));
            regs[op.c].set_subtype(st);
          }
          continue;
        }
        if (t == SqlValueType::Null && !src.has_pointer()) {
          if (op.a != op.c) {
            const std::uint8_t st = src.subtype();
            SqlValueAccess::SetNull(regs[op.c]);
            regs[op.c].set_subtype(st);
          }
          continue;
        }
        if (op.a == op.c && (t == SqlValueType::Text || t == SqlValueType::Blob) &&
            ValueByteSize(src) <= limits_.maximum_value_bytes) {
          continue;
        }
        const RealAffinityInstruction patched{.input = RegisterId{op.a},
                                              .output = RegisterId{op.c}};
        DispatchResult res = Execute(op.orig_pc, patched);
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        continue;
      }
      case FastOpCode::ReadField: {
        RuntimeCursor& rt = cursors_[op.a];
        const bool real_aff = (op.flags & kFastOpFlagReadFieldRealAffinity) != 0U;
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if ((op.flags & kFastOpFlagReadFieldRecord) != 0U) {
            bool ready = rt.has_fast_local_row && rt.fast_row_counter == fast_row_epoch_;
            if (!ready) {
              if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
                ByteView local{};
                std::int64_t rid = 0;
                if (tbl->TryBorrowLocalPayload(local, &rid)) {
                  if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                    rt.columns.Invalidate();
                  }
                  rt.row_bytes = local;
                  rt.fast_rowid = rid;
                  rt.column_cache_status = 0;
                  rt.fast_row_counter = fast_row_epoch_;
                  rt.has_fast_local_row = true;
                  rt.has_fast_rowid = true;
                  rt.fast_columns_ready = false;
                  ready = true;
                }
              } else if (const auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage);
                         idx != nullptr) {
                ByteView local{};
                if (idx->TryBorrowLocalPayload(local)) {
                  if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                    rt.columns.Invalidate();
                  }
                  rt.row_bytes = local;
                  rt.column_cache_status = 0;
                  rt.fast_row_counter = fast_row_epoch_;
                  rt.has_fast_local_row = true;
                  rt.has_fast_rowid = false;
                  rt.fast_columns_ready = false;
                  ready = true;
                }
              }
            }
            if (ready) {
              const bool already_reset =
                  rt.fast_columns_ready || (rt.column_cache_status == column_cache_counter_);
              const bool use_inline = !already_reset && op.b <= 3U;
              const FastRecordScalar col =
                  use_inline ? TryReadInlineRecordField(rt.row_bytes, op.b, allow_format4_ints)
                             : rt.columns.TryReadLocalScalar(rt.row_bytes, op.b, already_reset,
                                                             allow_format4_ints);
              if (col.kind == FastRecordScalarKind::Integer) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                if (real_aff) {
                  SqlValueAccess::SetReal(regs[op.c], static_cast<double>(col.integer_value));
                } else {
                  SqlValueAccess::SetInteger(regs[op.c], col.integer_value);
                }
                continue;
              }
              if (col.kind == FastRecordScalarKind::Real) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                SqlValueAccess::SetReal(regs[op.c], col.real_value);
                continue;
              }
              if (col.kind == FastRecordScalarKind::Null) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (col.kind == FastRecordScalarKind::Text) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                if (col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  auto copied =
                      SqlValueAccess::CopyText(regs[op.c], Utf8View{AsStringView(col.bytes_value)});
                  if (!copied.has_value()) {
                    return fail_step(op.orig_pc, std::move(copied.error()));
                  }
                  continue;
                }
              }
              if (col.kind == FastRecordScalarKind::Blob) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                if (col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  auto copied = SqlValueAccess::CopyBlob(regs[op.c], col.bytes_value);
                  if (!copied.has_value()) {
                    return fail_step(op.orig_pc, std::move(copied.error()));
                  }
                  continue;
                }
              }
            }
          } else if ((op.flags & kFastOpFlagReadFieldRowId) != 0U) {
            if (rt.has_fast_rowid && rt.fast_row_counter == fast_row_epoch_) {
              SqlValueAccess::SetInteger(regs[op.c], rt.fast_rowid);
              continue;
            }
            if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
              ByteView local{};
              std::int64_t rid = 0;
              if (tbl->TryBorrowLocalPayload(local, &rid)) {
                rt.columns.Invalidate();
                rt.row_bytes = local;
                rt.column_cache_status = 0;
                rt.fast_row_counter = fast_row_epoch_;
                rt.fast_rowid = rid;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = true;
                rt.fast_columns_ready = false;
                SqlValueAccess::SetInteger(regs[op.c], rid);
                continue;
              }
            }
          }
        }
        DispatchResult res =
            Execute(op.orig_pc, std::get<ReadFieldInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        SyncExternalCursorInvalidation();
        if (real_aff) {
          DispatchResult ra_res = Execute(
              op.orig_pc + 1U,
              RealAffinityInstruction{.input = RegisterId{op.c}, .output = RegisterId{op.c}});
          if (!ra_res.has_value()) {
            return fail_step(op.orig_pc + 1U, std::move(ra_res.error()));
          }
        }
        continue;
      }
      case FastOpCode::ReadRowId: {
        RuntimeCursor& rt = cursors_[op.a];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if (rt.has_fast_rowid && rt.fast_row_counter == fast_row_epoch_) {
            SqlValueAccess::SetInteger(regs[op.c], rt.fast_rowid);
            continue;
          }
          if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
            ByteView local{};
            std::int64_t rid = 0;
            if (tbl->TryBorrowLocalPayload(local, &rid)) {
              rt.columns.Invalidate();
              rt.row_bytes = local;
              rt.column_cache_status = 0;
              rt.fast_row_counter = fast_row_epoch_;
              rt.fast_rowid = rid;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = true;
              rt.fast_columns_ready = false;
              SqlValueAccess::SetInteger(regs[op.c], rid);
              continue;
            }
          }
        }
        DispatchResult res =
            Execute(op.orig_pc, std::get<ReadRowIdInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        SyncExternalCursorInvalidation();
        continue;
      }
      case FastOpCode::Next: {
        step_instruction_count += op.b;
        RuntimeCursor& rt = cursors_[op.a];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
            ByteView local{};
            std::int64_t rid = 0;
            if (tbl->TryNextLeafLocal(local, &rid)) {
              if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                rt.columns.Invalidate();
              }
              rt.row_bytes = local;
              rt.column_cache_status = 0;
              rt.fast_row_counter = fast_row_epoch_;
              rt.fast_rowid = rid;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = true;
              rt.fast_columns_ready = false;
              if (!check_backward_interrupt(op)) {
                return false;
              }
              pc = ops + op.d;
              continue;
            }
          } else if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
            ByteView local{};
            if (idx->TryNextLeafLocal(local)) {
              if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                rt.columns.Invalidate();
              }
              rt.row_bytes = local;
              rt.column_cache_status = 0;
              rt.fast_row_counter = fast_row_epoch_;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = false;
              rt.fast_columns_ready = false;
              if (!check_backward_interrupt(op)) {
                return false;
              }
              pc = ops + op.d;
              continue;
            }
          }
        }
        program_counter_ = op.orig_pc + 1U;
        DispatchResult res = Execute(op.orig_pc, std::get<NextInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        if (program_counter_ <= op.orig_pc && !check_backward_interrupt(op)) {
          return false;
        }
        pc = ops + orig_to_fast[program_counter_];
        continue;
      }
      case FastOpCode::CallColumnScalar: {
        const auto bkind = static_cast<BuiltinScalarKind>(op.flags >> 1U);
        const bool real_aff = (op.flags & 1U) != 0U;
        RuntimeCursor& rt = cursors_[op.a];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          bool ready = rt.has_fast_local_row && rt.fast_row_counter == fast_row_epoch_;
          if (!ready) {
            if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
              ByteView local{};
              std::int64_t rid = 0;
              if (tbl->TryBorrowLocalPayload(local, &rid)) {
                if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                  rt.columns.Invalidate();
                }
                rt.row_bytes = local;
                rt.fast_rowid = rid;
                rt.column_cache_status = 0;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = true;
                rt.fast_columns_ready = false;
                ready = true;
              }
            } else if (const auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage);
                       idx != nullptr) {
              ByteView local{};
              if (idx->TryBorrowLocalPayload(local)) {
                if (rt.column_cache_status != 0U || rt.fast_columns_ready) {
                  rt.columns.Invalidate();
                }
                rt.row_bytes = local;
                rt.column_cache_status = 0;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = false;
                rt.fast_columns_ready = false;
                ready = true;
              }
            }
          }
          if (ready) {
            const bool already_reset =
                rt.fast_columns_ready || (rt.column_cache_status == column_cache_counter_);
            const bool use_inline = !already_reset && op.b <= 3U;
            const FastRecordScalar col =
                use_inline ? TryReadInlineRecordField(rt.row_bytes, op.b, allow_format4_ints)
                           : rt.columns.TryReadLocalScalar(rt.row_bytes, op.b, already_reset,
                                                           allow_format4_ints);
            if (col.kind != FastRecordScalarKind::Fallback &&
                col.kind != FastRecordScalarKind::Missing) {
              if (!use_inline) {
                rt.fast_columns_ready = true;
              }
              if (bkind == BuiltinScalarKind::Length) {
                if (col.kind == FastRecordScalarKind::Null) {
                  SqlValueAccess::SetNull(regs[op.d]);
                  SqlValueAccess::SetNull(regs[op.c]);
                  continue;
                }
                if (col.kind == FastRecordScalarKind::Text &&
                    col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  const std::size_t nchars = CountSqliteUtf8Chars(AsStringView(col.bytes_value));
                  SqlValueAccess::SetNull(regs[op.d]);
                  SqlValueAccess::SetInteger(regs[op.c], static_cast<std::int64_t>(nchars));
                  continue;
                }
                if (col.kind == FastRecordScalarKind::Blob &&
                    col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  SqlValueAccess::SetNull(regs[op.d]);
                  SqlValueAccess::SetInteger(regs[op.c],
                                             static_cast<std::int64_t>(col.bytes_value.size()));
                  continue;
                }
              } else if (bkind == BuiltinScalarKind::OctetLength) {
                if (col.kind == FastRecordScalarKind::Null) {
                  SqlValueAccess::SetNull(regs[op.d]);
                  SqlValueAccess::SetNull(regs[op.c]);
                  continue;
                }
                if ((col.kind == FastRecordScalarKind::Text ||
                     col.kind == FastRecordScalarKind::Blob) &&
                    col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  SqlValueAccess::SetNull(regs[op.d]);
                  SqlValueAccess::SetInteger(regs[op.c],
                                             static_cast<std::int64_t>(col.bytes_value.size()));
                  continue;
                }
              } else if (bkind == BuiltinScalarKind::Typeof) {
                if ((col.kind != FastRecordScalarKind::Text &&
                     col.kind != FastRecordScalarKind::Blob) ||
                    col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  std::string_view type_name;
                  switch (col.kind) {
                    case FastRecordScalarKind::Null:
                      type_name = "null";
                      break;
                    case FastRecordScalarKind::Integer:
                      type_name = real_aff ? "real" : "integer";
                      break;
                    case FastRecordScalarKind::Real:
                      type_name = "real";
                      break;
                    case FastRecordScalarKind::Text:
                      type_name = "text";
                      break;
                    case FastRecordScalarKind::Blob:
                      type_name = "blob";
                      break;
                    case FastRecordScalarKind::Missing:
                    case FastRecordScalarKind::Fallback:
                      break;
                  }
                  if (type_name.size() <= limits_.maximum_value_bytes) {
                    SqlValueAccess::SetNull(regs[op.d]);
                    auto copied = SqlValueAccess::CopyText(regs[op.c], Utf8View{type_name});
                    if (!copied.has_value()) {
                      return fail_step(op.orig_pc, std::move(copied.error()));
                    }
                    continue;
                  }
                }
              }
            }
          }
        }
        DispatchResult res =
            Execute(op.orig_pc, std::get<CallColumnScalarInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        SyncExternalCursorInvalidation();
        continue;
      }
      case FastOpCode::CallScalar: {
        const ResolvedCall& call = resolved_calls_[op.d];
        const auto bkind = static_cast<BuiltinScalarKind>(op.flags);
        const std::uint32_t arg_base = op.a;
        const std::uint32_t arg_count = op.b;
        switch (bkind) {
          case BuiltinScalarKind::Abs:
            if (arg_count == 1U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValueType t0 = a0.type();
              if (t0 == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (t0 == SqlValueType::Integer) {
                const std::int64_t v = SqlValueAccess::Integer(a0);
                if (v != std::numeric_limits<std::int64_t>::min()) {
                  SqlValueAccess::SetInteger(regs[op.c], v < 0 ? -v : v);
                  continue;
                }
              } else if (t0 == SqlValueType::Real) {
                const auto bits = std::bit_cast<std::uint64_t>(SqlValueAccess::Real(a0));
                constexpr std::uint64_t kMagnitudeMask = 0x7fffffffffffffffULL;
                const std::uint64_t mag = bits & kMagnitudeMask;
                const auto abs_val = std::bit_cast<double>(mag != 0ULL ? mag : bits);
                SqlValueAccess::SetReal(regs[op.c], abs_val);
                continue;
              }
            }
            break;
          case BuiltinScalarKind::Sqrt:
            if (arg_count == 1U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValueType t0 = a0.type();
              if (t0 == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (t0 == SqlValueType::Real || t0 == SqlValueType::Integer) {
                const double d = t0 == SqlValueType::Real
                                     ? SqlValueAccess::Real(a0)
                                     : static_cast<double>(SqlValueAccess::Integer(a0));
                if (d < 0.0) {
                  SqlValueAccess::SetNull(regs[op.c]);
                } else {
                  SqlValueAccess::SetReal(regs[op.c], std::sqrt(d));
                }
                continue;
              }
            }
            break;
          case BuiltinScalarKind::Length:
            if (arg_count == 1U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValueType t0 = a0.type();
              if (t0 == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (t0 == SqlValueType::Text) {
                const std::size_t nchars = CountSqliteUtf8Chars(SqlValueAccess::Text(a0).bytes());
                SqlValueAccess::SetInteger(regs[op.c], static_cast<std::int64_t>(nchars));
                continue;
              }
              if (t0 == SqlValueType::Blob) {
                SqlValueAccess::SetInteger(
                    regs[op.c], static_cast<std::int64_t>(SqlValueAccess::Blob(a0).size()));
                continue;
              }
            }
            break;
          case BuiltinScalarKind::OctetLength:
            if (arg_count == 1U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValueType t0 = a0.type();
              if (t0 == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (t0 == SqlValueType::Text) {
                SqlValueAccess::SetInteger(
                    regs[op.c], static_cast<std::int64_t>(SqlValueAccess::Text(a0).bytes().size()));
                continue;
              }
              if (t0 == SqlValueType::Blob) {
                SqlValueAccess::SetInteger(
                    regs[op.c], static_cast<std::int64_t>(SqlValueAccess::Blob(a0).size()));
                continue;
              }
            }
            break;
          case BuiltinScalarKind::Substr:
            if ((arg_count == 2U || arg_count == 3U) &&
                (op.c < arg_base || op.c >= arg_base + arg_count)) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValue& a1 = regs[arg_base + 1U];
              const bool has_len = arg_count == 3U;
              if (a0.type() == SqlValueType::Null || a1.type() == SqlValueType::Null ||
                  (has_len && regs[arg_base + 2U].type() == SqlValueType::Null)) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (a0.type() == SqlValueType::Text && a1.type() == SqlValueType::Integer &&
                  (!has_len || regs[arg_base + 2U].type() == SqlValueType::Integer)) {
                const std::int64_t start = SqlValueAccess::Integer(a1);
                const std::optional<std::int64_t> len =
                    has_len
                        ? std::optional<std::int64_t>{SqlValueAccess::Integer(regs[arg_base + 2U])}
                        : std::nullopt;
                if (start >= 1 && (!len.has_value() || *len >= 0)) {
                  const std::string_view slice =
                      SliceSqliteSubstrPositive(SqlValueAccess::Text(a0).bytes(), start, len);
                  if (slice.size() <= limits_.maximum_value_bytes) {
                    auto copied = SqlValueAccess::CopyText(regs[op.c], Utf8View{slice});
                    if (!copied.has_value()) {
                      return fail_step(op.orig_pc, std::move(copied.error()));
                    }
                    continue;
                  }
                }
              }
            }
            break;
          case BuiltinScalarKind::Instr:
            if (arg_count == 2U) {
              const SqlValue& a0 = regs[arg_base];
              const SqlValue& a1 = regs[arg_base + 1U];
              if (a0.type() == SqlValueType::Null || a1.type() == SqlValueType::Null) {
                SqlValueAccess::SetNull(regs[op.c]);
                continue;
              }
              if (a0.type() == SqlValueType::Text && a1.type() == SqlValueType::Text) {
                const std::int64_t found = FindSqliteInstrText(SqlValueAccess::Text(a0).bytes(),
                                                               SqlValueAccess::Text(a1).bytes());
                SqlValueAccess::SetInteger(regs[op.c], found);
                continue;
              }
            }
            break;
          case BuiltinScalarKind::Typeof:
          case BuiltinScalarKind::Other:
            break;
        }
        const std::span<const SqlValue> args =
            arg_count == 0U ? std::span<const SqlValue>{}
                            : std::span<const SqlValue>{regs + arg_base, arg_count};
        const ScalarFunctionContext ctx(*call.collation, ByteCount{limits_.maximum_value_bytes});
        auto value = call.function->Invoke(ctx, args);
        if (!value.has_value()) {
          return fail_step(op.orig_pc, std::move(value.error()));
        }
        auto stored = SetRegister(RegisterId{op.c}, std::move(*value));
        if (!stored.has_value()) {
          return fail_step(op.orig_pc, std::move(stored.error()));
        }
        continue;
      }
      case FastOpCode::StepAggregate: {
        RuntimeAggregate& rt = aggregates_[op.a];
        AggregateState& state = vm_detail::VerifiedOpen(rt.state);
        const std::span<const SqlValue> args =
            op.c == 0U ? std::span<const SqlValue>{} : std::span<const SqlValue>{regs + op.b, op.c};
        AggregateStepEffect effect = AggregateStepEffect::NoRepresentativePreference;
        if (rt.function->TryStepFast(state, args, effect)) {
          MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Step);
          continue;
        }
        DispatchResult res =
            Execute(op.orig_pc, std::get<StepAggregateInstruction>(orig_insns[op.orig_pc]));
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        continue;
      }
      case FastOpCode::AddSteps:
        step_instruction_count += op.a;
        continue;
      case FastOpCode::ResultRow:
        step_instruction_count += op.c;
        program_counter_ = op.orig_pc + 1U;
        flush_counters();
        column_cache_counter_ = (column_cache_counter_ + 2U) | 1U;
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        has_last_table_leaf_hint_ = false;
        row_first_ = op.a;
        row_count_ = op.b;
        state_ = VmState::Row;
        step_out = VmStep::Row;
        return true;
      case FastOpCode::Halt:
        step_instruction_count += op.a;
        program_counter_ = op.orig_pc + 1U;
        flush_counters();
        ClearExecution();
        state_ = VmState::Done;
        step_out = VmStep::Done;
        return true;
      case FastOpCode::FallbackOrig: {
        step_instruction_count += op.a;
        program_counter_ = op.orig_pc + 1U;
        DispatchResult res = Dispatch(op.orig_pc, orig_insns[op.orig_pc]);
        if (!res.has_value()) {
          return fail_step(op.orig_pc, std::move(res.error()));
        }
        const auto orig_kind = static_cast<InstructionKind>(orig_insns[op.orig_pc].index());
        if (!IsPureValueInstruction(orig_kind)) {
          if (orig_kind != InstructionKind::ReadField && orig_kind != InstructionKind::ReadRowId) {
            fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          }
          SyncExternalCursorInvalidation();
        }
        if (res->has_value()) {
          flush_counters();
          step_out = **res;
          return true;
        }
        if (program_counter_ <= op.orig_pc && interrupt_flag_ != nullptr &&
            interrupt_flag_->load(std::memory_order_relaxed)) [[unlikely]] {
          flush_counters();
          return FailFast(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
        }
        pc = ops + orig_to_fast[program_counter_];
        continue;
      }
    }
  }
}

}  // namespace modern_sqlite
