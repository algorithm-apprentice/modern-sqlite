#include <bit>
#include <cmath>
#include <compare>
#include <limits>
#include <optional>
#include <string_view>

#include "vm_record_fast.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::BitwiseAnd;
using vm_detail::BitwiseNot;
using vm_detail::BitwiseOr;
using vm_detail::CountSqliteUtf8Chars;
using vm_detail::DispatchResult;
using vm_detail::EvaluateOrdering;
using vm_detail::FindSqliteInstrText;
using vm_detail::IsPureValueInstruction;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::ShiftArguments;
using vm_detail::ShiftInteger;
using vm_detail::SliceSqliteSubstrPositive;
using vm_detail::TruthValue;
using vm_detail::ValueByteSize;
using vm_detail::VmError;
}  // namespace

Result<VmStep> Vm::Impl::Step() {
  VmStep out = VmStep::Done;
  if (StepFast(out)) {
    return out;
  }
  return std::unexpected(TakePendingFastError());
}

bool Vm::Impl::StepFast(VmStep& step_out) {
  pending_fast_error_.reset();
  if (state_ != VmState::Ready && state_ != VmState::Row) {
    pending_fast_error_ = VmError(ErrorCode::Misuse, "the VM cannot step from its current state");
    return false;
  }
  if (pager_ == nullptr) {
    pending_fast_error_ = VmError(ErrorCode::Misuse, "the VM has no attached execution context");
    return false;
  }

  const bool first_step = state_ == VmState::Ready;
  state_ = VmState::Running;
  execution_dirty_ = true;
  column_write_counter_ = 0;
  if (first_step) {
    if (!once_epochs_.empty()) {
      vm_internal::AdvanceInvocationEpoch(invocation_epoch_, once_epochs_);
    }
    const bool already_validated =
        program_->requires_database_snapshot() && attached_data_version_.has_value() &&
        pager_->in_read_transaction() && pager_->data_version() == *attached_data_version_;
    if (!already_validated) {
      Status schema = ValidateSchema(*pager_, catalog_generation_);
      if (!schema.has_value()) {
        return FailFast(std::move(schema.error()));
      }
    }
    if (program_->requires_database_snapshot()) {
      execution_data_version_ = pager_->data_version();
    } else {
      execution_data_version_.reset();
    }
    cursor_invalidation_epoch_ = CurrentCursorInvalidationEpoch();
  } else {
    ClearRow();
    if (program_->requires_database_snapshot() && !pager_->in_read_transaction()) {
      return FailFast(
          VmError(ErrorCode::Misuse, "the database snapshot ended while the VM was suspended"));
    }
    if (program_->requires_database_snapshot() &&
        (!execution_data_version_.has_value() ||
         pager_->data_version() != *execution_data_version_)) {
      return FailFast(VmError(ErrorCode::SchemaChanged,
                              "the database snapshot changed while the VM was suspended"));
    }
    SyncExternalCursorInvalidation();
  }

  std::uint64_t step_instruction_count = 0;
  if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_acquire)) {
    return FailFast(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
  }
  const bool has_progress = progress_handler_ != nullptr &&
                            progress_handler_->callback != nullptr &&
                            progress_handler_->interval > 0U;
  if (first_step && !fast_ops_attempted_ && ++fast_ops_loop_ticks_ >= 16U && !has_progress &&
      limits_.maximum_instructions_per_step == std::numeric_limits<std::uint64_t>::max()) {
    if (!TryBuildFastOpsSafe()) {
      return FailFast(Error::OutOfMemory());
    }
  }
  if (!fast_ops_.ops.empty() && !has_progress &&
      limits_.maximum_instructions_per_step == std::numeric_limits<std::uint64_t>::max()) {
    return TryRunFastOps(step_out);
  }
  if (!first_step) {
    for (RuntimeCursor& rt : cursors_) {
      if (rt.has_deferred_peek_rowid) {
        rt.has_deferred_peek_rowid = false;
        if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
          auto found = tbl->Seek(rt.fast_rowid, BtreeSeekMode::Equal);
          if (!found.has_value()) {
            return FailFast(std::move(found.error()));
          }
        }
      }
    }
  }

  static_assert(
      std::is_same_v<
          std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::Halt), Instruction>,
          HaltInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::LoadConstant), Instruction>,
                     LoadConstantInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::LoadParameter), Instruction>,
                     LoadParameterInstruction>);
  static_assert(
      std::is_same_v<
          std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::Copy), Instruction>,
          CopyInstruction>);
  static_assert(
      std::is_same_v<
          std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::Unary), Instruction>,
          UnaryInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::Binary),
                                                Instruction>,
                     BinaryInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::RealAffinity), Instruction>,
                     RealAffinityInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::CallScalar), Instruction>,
                     CallScalarInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::CallColumnScalar), Instruction>,
                     CallColumnScalarInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::OpenRead),
                                                Instruction>,
                     OpenReadCursorInstruction>);
  static_assert(
      std::is_same_v<
          std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::Close), Instruction>,
          CloseCursorInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::SeekRowId), Instruction>,
                     SeekRowIdInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::SeekTableRowId), Instruction>,
                     SeekTableRowIdInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::SeekIndex), Instruction>,
                     SeekIndexInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::CheckIndexRange), Instruction>,
                     CheckIndexRangeInstruction>);
  static_assert(
      std::is_same_v<
          std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::Next), Instruction>,
          NextInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::ReadField), Instruction>,
                     ReadFieldInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::ReadRowId), Instruction>,
                     ReadRowIdInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::Compare),
                                                Instruction>,
                     CompareInstruction>);
  static_assert(
      std::is_same_v<
          std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::Jump), Instruction>,
          JumpInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::JumpIf),
                                                Instruction>,
                     JumpIfInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::ResultRow), Instruction>,
                     ResultRowInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::CheckTopN), Instruction>,
                     CheckTopNInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::StepAggregate), Instruction>,
                     StepAggregateInstruction>);
  static_assert(
      std::is_same_v<
          std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::Move), Instruction>,
          MoveInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::NullRow),
                                                Instruction>,
                     NullRowInstruction>);
  static_assert(
      std::is_same_v<std::variant_alternative_t<
                         static_cast<std::size_t>(InstructionKind::CheckInsertRowId), Instruction>,
                     CheckInsertRowIdInstruction>);

  const Instruction* const instructions = program_->instructions().data();
  const Instruction* pc = instructions + program_counter_;
  SqlValue* const regs = registers_.data();
  const bool allow_format4_ints = record_options_.schema_format >= RecordSchemaFormat::Four;
  const std::uint64_t max_instructions = limits_.maximum_instructions_per_step;
  constexpr std::uint64_t kInterruptCheckStride = 256U;
  const std::uint64_t check_stride =
      has_progress ? std::min<std::uint64_t>(kInterruptCheckStride, progress_handler_->interval)
                   : kInterruptCheckStride;
  std::uint64_t check_limit = (interrupt_flag_ != nullptr || has_progress)
                                  ? std::min(max_instructions, check_stride)
                                  : max_instructions;
  std::uint64_t last_progress_count = 0U;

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
  const auto fail_step = [&](Error error) noexcept -> bool {
    program_counter_ = static_cast<std::uint32_t>(pc - instructions);
    flush_counters();
    return FailFast(std::move(error));
  };

  while (true) {
    if (step_instruction_count >= check_limit) [[unlikely]] {
      if (step_instruction_count >= max_instructions) {
        return fail_step(VmError(ErrorCode::Interrupted, "VM instruction budget exhausted"));
      }
      if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
        return fail_step(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
      }
      if (has_progress) {
        const std::uint64_t delta = step_instruction_count - last_progress_count;
        last_progress_count = step_instruction_count;
        if (CheckProgressCallback(delta)) {
          return fail_step(VmError(ErrorCode::Interrupted, "interrupted"));
        }
        SyncExternalCursorInvalidation();
      }
      check_limit = (max_instructions - step_instruction_count > check_stride)
                        ? (step_instruction_count + check_stride)
                        : max_instructions;
    }
    ++step_instruction_count;

    const Instruction& instruction = *pc++;

    const auto kind = static_cast<InstructionKind>(instruction.index());
    switch (kind) {
      case InstructionKind::Jump: {
        const std::uint32_t target = InstructionGet<JumpInstruction>(instruction).target.value();
        const auto cur_next_pc = static_cast<std::uint32_t>(pc - instructions);
        pc = instructions + target;
        if (target < cur_next_pc && !fast_ops_attempted_ && ++fast_ops_loop_ticks_ >= 64U &&
            !has_progress &&
            limits_.maximum_instructions_per_step == std::numeric_limits<std::uint64_t>::max()) {
          if (!TryBuildFastOpsSafe()) {
            flush_counters();
            return FailFast(Error::OutOfMemory());
          }
          if (!fast_ops_.ops.empty()) {
            program_counter_ = target;
            flush_counters();
            return TryRunFastOps(step_out);
          }
        }
        continue;
      }
      case InstructionKind::JumpIf: {
        const auto& op = InstructionGet<JumpIfInstruction>(instruction);
        const SqlValue& input = regs[op.input.value()];
        bool should_jump = false;
        const SqlValueType type = input.type();
        switch (op.condition) {
          case JumpCondition::IfTrue:
            should_jump = type == SqlValueType::Integer
                              ? (SqlValueAccess::Integer(input) != 0)
                              : (TruthValue(input) == SqlTruthValue::True);
            break;
          case JumpCondition::IfFalse:
            should_jump = type == SqlValueType::Integer
                              ? (SqlValueAccess::Integer(input) == 0)
                              : (TruthValue(input) == SqlTruthValue::False);
            break;
          case JumpCondition::IfTrueOrNull:
            should_jump = type == SqlValueType::Integer
                              ? (SqlValueAccess::Integer(input) != 0)
                              : (TruthValue(input) != SqlTruthValue::False);
            break;
          case JumpCondition::IfFalseOrNull:
            should_jump = type == SqlValueType::Integer
                              ? (SqlValueAccess::Integer(input) == 0)
                              : (TruthValue(input) != SqlTruthValue::True);
            break;
          case JumpCondition::IfNull:
            should_jump = type == SqlValueType::Null;
            break;
          case JumpCondition::IfNotNull:
            should_jump = type != SqlValueType::Null;
            break;
        }
        if (should_jump) {
          pc = instructions + op.target.value();
        }
        continue;
      }
      case InstructionKind::LoadConstant: {
        const auto& op = InstructionGet<LoadConstantInstruction>(instruction);
        SqlValueAccess::BorrowStable(regs[op.output.value()], program_->constant(op.constant));
        continue;
      }
      case InstructionKind::LoadParameter: {
        const auto& op = InstructionGet<LoadParameterInstruction>(instruction);
        SqlValueAccess::BorrowStable(regs[op.output.value()], parameters_[op.parameter.value()]);
        continue;
      }
      case InstructionKind::Copy: {
        const auto& op = InstructionGet<CopyInstruction>(instruction);
        const SqlValue& src = regs[op.input.value()];
        const SqlValueType type = src.type();
        const std::uint8_t st = src.subtype();
        if (type == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.output.value()], SqlValueAccess::Integer(src));
          regs[op.output.value()].set_subtype(st);
          continue;
        }
        if (type == SqlValueType::Null && !src.has_pointer()) {
          SqlValueAccess::SetNull(regs[op.output.value()]);
          regs[op.output.value()].set_subtype(st);
          continue;
        }
        if (type == SqlValueType::Real) {
          SqlValueAccess::SetReal(regs[op.output.value()], SqlValueAccess::Real(src));
          regs[op.output.value()].set_subtype(st);
          continue;
        }
        if (ValueByteSize(src) <= limits_.maximum_value_bytes) {
          auto copied = SqlValueAccess::Copy(regs[op.output.value()], src);
          if (!copied.has_value()) {
            return fail_step(std::move(copied.error()));
          }
          continue;
        }
        break;
      }
      case InstructionKind::Move: {
        const auto& op = InstructionGet<MoveInstruction>(instruction);
        MoveRegisters(op.first_input, op.first_output, op.count);
        continue;
      }
      case InstructionKind::Compare: {
        const auto& op = InstructionGet<CompareInstruction>(instruction);
        const SqlValue& lhs = regs[op.left.value()];
        const SqlValue& rhs = regs[op.right.value()];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          bool res = false;
          switch (op.comparison) {
            case SqlComparison::Equal:
            case SqlComparison::Is:
              res = (lv == rv);
              break;
            case SqlComparison::NotEqual:
            case SqlComparison::IsNot:
              res = (lv != rv);
              break;
            case SqlComparison::Less:
              res = (lv < rv);
              break;
            case SqlComparison::LessEqual:
              res = (lv <= rv);
              break;
            case SqlComparison::Greater:
              res = (lv > rv);
              break;
            case SqlComparison::GreaterEqual:
              res = (lv >= rv);
              break;
          }
          SqlValueAccess::SetInteger(regs[op.output.value()], res ? 1 : 0);
          continue;
        }
        if (lt == SqlValueType::Real && rt == SqlValueType::Real) {
          const double lv = SqlValueAccess::Real(lhs);
          const double rv = SqlValueAccess::Real(rhs);
          bool res = false;
          switch (op.comparison) {
            case SqlComparison::Equal:
            case SqlComparison::Is:
              res = (lv == rv);
              break;
            case SqlComparison::NotEqual:
            case SqlComparison::IsNot:
              res = (lv != rv);
              break;
            case SqlComparison::Less:
              res = (lv < rv);
              break;
            case SqlComparison::LessEqual:
              res = (lv <= rv);
              break;
            case SqlComparison::Greater:
              res = (lv > rv);
              break;
            case SqlComparison::GreaterEqual:
              res = (lv >= rv);
              break;
          }
          SqlValueAccess::SetInteger(regs[op.output.value()], res ? 1 : 0);
          continue;
        }
        if (lt == SqlValueType::Integer && rt == SqlValueType::Real) {
          const std::strong_ordering ord =
              CompareSqlIntegerAndReal(SqlValueAccess::Integer(lhs), SqlValueAccess::Real(rhs));
          SqlValueAccess::SetInteger(regs[op.output.value()],
                                     EvaluateOrdering(ord, op.comparison) ? 1 : 0);
          continue;
        }
        if (lt == SqlValueType::Real && rt == SqlValueType::Integer) {
          const std::strong_ordering ord =
              CompareSqlRealAndInteger(SqlValueAccess::Real(lhs), SqlValueAccess::Integer(rhs));
          SqlValueAccess::SetInteger(regs[op.output.value()],
                                     EvaluateOrdering(ord, op.comparison) ? 1 : 0);
          continue;
        }
        if (lt == SqlValueType::Null || rt == SqlValueType::Null) {
          if (op.comparison == SqlComparison::Is) {
            SqlValueAccess::SetInteger(regs[op.output.value()], lt == rt ? 1 : 0);
          } else if (op.comparison == SqlComparison::IsNot) {
            SqlValueAccess::SetInteger(regs[op.output.value()], lt != rt ? 1 : 0);
          } else {
            SqlValueAccess::SetNull(regs[op.output.value()]);
          }
          continue;
        }
        if (lt == SqlValueType::Text && rt == SqlValueType::Text &&
            (op.affinity == TypeAffinity::None || op.affinity == TypeAffinity::Blob ||
             op.affinity == TypeAffinity::Text) &&
            resolved_collations_[op.collation.value()] == &BinaryCollation()) {
          const std::string_view lv = SqlValueAccess::Text(lhs).bytes();
          const std::string_view rv = SqlValueAccess::Text(rhs).bytes();
          const int cmp = lv.compare(rv);
          const std::strong_ordering ord = cmp < 0   ? std::strong_ordering::less
                                           : cmp > 0 ? std::strong_ordering::greater
                                                     : std::strong_ordering::equal;
          SqlValueAccess::SetInteger(regs[op.output.value()],
                                     EvaluateOrdering(ord, op.comparison) ? 1 : 0);
          continue;
        }
        break;
      }
      case InstructionKind::Unary: {
        const auto& op = InstructionGet<UnaryInstruction>(instruction);
        const SqlValue& src = regs[op.input.value()];
        const SqlValueType st = src.type();
        if (st == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.output.value()]);
          continue;
        }
        switch (op.operation) {
          case UnaryOperation::Negate:
            if (st == SqlValueType::Integer) {
              const std::int64_t v = SqlValueAccess::Integer(src);
              if (v == std::numeric_limits<std::int64_t>::min()) {
                SqlValueAccess::SetReal(regs[op.output.value()], -static_cast<double>(v));
              } else {
                SqlValueAccess::SetInteger(regs[op.output.value()], -v);
              }
              continue;
            }
            if (st == SqlValueType::Real) {
              SqlValueAccess::SetReal(regs[op.output.value()], -SqlValueAccess::Real(src));
              continue;
            }
            break;
          case UnaryOperation::BitwiseNot:
            if (st == SqlValueType::Integer) {
              SqlValueAccess::SetInteger(regs[op.output.value()],
                                         BitwiseNot(SqlValueAccess::Integer(src)));
              continue;
            }
            break;
          case UnaryOperation::LogicalNot:
            if (st == SqlValueType::Integer) {
              SqlValueAccess::SetInteger(regs[op.output.value()],
                                         SqlValueAccess::Integer(src) == 0 ? 1 : 0);
              continue;
            }
            if (st == SqlValueType::Real) {
              SqlValueAccess::SetInteger(regs[op.output.value()],
                                         SqlValueAccess::Real(src) == 0.0 ? 1 : 0);
              continue;
            }
            break;
        }
        break;
      }
      case InstructionKind::RealAffinity: {
        const auto& op = InstructionGet<RealAffinityInstruction>(instruction);
        const SqlValue& src = regs[op.input.value()];
        const SqlValueType st = src.type();
        if (st == SqlValueType::Integer) {
          SqlValueAccess::SetReal(regs[op.output.value()],
                                  static_cast<double>(SqlValueAccess::Integer(src)));
          continue;
        }
        if (st == SqlValueType::Real) {
          if (op.input != op.output) {
            const std::uint8_t subtype = src.subtype();
            SqlValueAccess::SetReal(regs[op.output.value()], SqlValueAccess::Real(src));
            regs[op.output.value()].set_subtype(subtype);
          }
          continue;
        }
        if (st == SqlValueType::Null && !src.has_pointer()) {
          if (op.input != op.output) {
            const std::uint8_t subtype = src.subtype();
            SqlValueAccess::SetNull(regs[op.output.value()]);
            regs[op.output.value()].set_subtype(subtype);
          }
          continue;
        }
        if (op.input == op.output && (st == SqlValueType::Text || st == SqlValueType::Blob) &&
            ValueByteSize(src) <= limits_.maximum_value_bytes) {
          continue;
        }
        break;
      }
      case InstructionKind::Binary: {
        const auto& op = InstructionGet<BinaryInstruction>(instruction);
        const SqlValue& lhs = regs[op.left.value()];
        const SqlValue& rhs = regs[op.right.value()];
        const SqlValueType lt = lhs.type();
        const SqlValueType rt = rhs.type();
        if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          switch (op.operation) {
            case BinaryOperation::Add:
              if (const auto r = CheckedAdd(lv, rv); r.has_value()) {
                SqlValueAccess::SetInteger(regs[op.output.value()], *r);
              } else {
                SqlValueAccess::SetReal(regs[op.output.value()],
                                        static_cast<double>(lv) + static_cast<double>(rv));
              }
              continue;
            case BinaryOperation::Subtract:
              if (const auto r = CheckedSubtract(lv, rv); r.has_value()) {
                SqlValueAccess::SetInteger(regs[op.output.value()], *r);
              } else {
                SqlValueAccess::SetReal(regs[op.output.value()],
                                        static_cast<double>(lv) - static_cast<double>(rv));
              }
              continue;
            case BinaryOperation::Multiply:
              if (const auto r = CheckedMultiply(lv, rv); r.has_value()) {
                SqlValueAccess::SetInteger(regs[op.output.value()], *r);
              } else {
                SqlValueAccess::SetReal(regs[op.output.value()],
                                        static_cast<double>(lv) * static_cast<double>(rv));
              }
              continue;
            case BinaryOperation::Divide:
              if (rv == 0) {
                SqlValueAccess::SetNull(regs[op.output.value()]);
              } else if (lv == std::numeric_limits<std::int64_t>::min() && rv == -1) {
                SqlValueAccess::SetReal(regs[op.output.value()],
                                        static_cast<double>(lv) / static_cast<double>(rv));
              } else {
                SqlValueAccess::SetInteger(regs[op.output.value()], lv / rv);
              }
              continue;
            case BinaryOperation::Remainder:
              if (rv == 0) {
                SqlValueAccess::SetNull(regs[op.output.value()]);
              } else {
                const std::int64_t rem =
                    (lv == std::numeric_limits<std::int64_t>::min() && rv == -1) ? 0 : (lv % rv);
                SqlValueAccess::SetInteger(regs[op.output.value()], rem);
              }
              continue;
            case BinaryOperation::BitwiseAnd:
              SqlValueAccess::SetInteger(regs[op.output.value()], BitwiseAnd(lv, rv));
              continue;
            case BinaryOperation::BitwiseOr:
              SqlValueAccess::SetInteger(regs[op.output.value()], BitwiseOr(lv, rv));
              continue;
            case BinaryOperation::ShiftLeft:
              SqlValueAccess::SetInteger(
                  regs[op.output.value()],
                  ShiftInteger(ShiftArguments{.value = lv, .count = rv}, true));
              continue;
            case BinaryOperation::ShiftRight:
              SqlValueAccess::SetInteger(
                  regs[op.output.value()],
                  ShiftInteger(ShiftArguments{.value = lv, .count = rv}, false));
              continue;
            case BinaryOperation::LogicalAnd:
              SqlValueAccess::SetInteger(regs[op.output.value()], (lv != 0 && rv != 0) ? 1 : 0);
              continue;
            case BinaryOperation::LogicalOr:
              SqlValueAccess::SetInteger(regs[op.output.value()], (lv != 0 || rv != 0) ? 1 : 0);
              continue;
            case BinaryOperation::Concatenate:
              break;
          }
        } else if ((lt == SqlValueType::Real || lt == SqlValueType::Integer) &&
                   (rt == SqlValueType::Real || rt == SqlValueType::Integer)) {
          const double lv = (lt == SqlValueType::Real)
                                ? SqlValueAccess::Real(lhs)
                                : static_cast<double>(SqlValueAccess::Integer(lhs));
          const double rv = (rt == SqlValueType::Real)
                                ? SqlValueAccess::Real(rhs)
                                : static_cast<double>(SqlValueAccess::Integer(rhs));
          switch (op.operation) {
            case BinaryOperation::Add:
              SqlValueAccess::SetReal(regs[op.output.value()], lv + rv);
              continue;
            case BinaryOperation::Subtract:
              SqlValueAccess::SetReal(regs[op.output.value()], lv - rv);
              continue;
            case BinaryOperation::Multiply:
              SqlValueAccess::SetReal(regs[op.output.value()], lv * rv);
              continue;
            case BinaryOperation::Divide:
              if (rv == 0.0) {
                SqlValueAccess::SetNull(regs[op.output.value()]);
              } else {
                SqlValueAccess::SetReal(regs[op.output.value()], lv / rv);
              }
              continue;
            case BinaryOperation::LogicalAnd:
              SqlValueAccess::SetInteger(regs[op.output.value()], (lv != 0.0 && rv != 0.0) ? 1 : 0);
              continue;
            case BinaryOperation::LogicalOr:
              SqlValueAccess::SetInteger(regs[op.output.value()], (lv != 0.0 || rv != 0.0) ? 1 : 0);
              continue;
            case BinaryOperation::Remainder:
            case BinaryOperation::Concatenate:
            case BinaryOperation::BitwiseAnd:
            case BinaryOperation::BitwiseOr:
            case BinaryOperation::ShiftLeft:
            case BinaryOperation::ShiftRight:
              break;
          }
        } else if ((lt == SqlValueType::Null || rt == SqlValueType::Null) &&
                   op.operation != BinaryOperation::LogicalAnd &&
                   op.operation != BinaryOperation::LogicalOr) {
          SqlValueAccess::SetNull(regs[op.output.value()]);
          continue;
        }
        break;
      }
      case InstructionKind::OpenRead: {
        const auto& op = InstructionGet<OpenReadCursorInstruction>(instruction);
        const ReadCursorDescriptor& desc = program_->cursor(op.cursor);
        if (desc.database_index == 0U && desc.storage == CursorStorageKind::RowIdTable) {
          RuntimeCursor& rt = cursors_[op.cursor.value()];
          if (rt.peek_single_row_eligible && writer_ != nullptr) {
            rt.row_state = RuntimeCursor::RowState::Ordinary;
            rt.row_bytes = {};
            rt.column_cache_status = 0;
            rt.fast_row_counter = 0;
            rt.has_fast_local_row = false;
            rt.has_fast_rowid = false;
            rt.fast_columns_ready = false;
            rt.has_deferred_peek_rowid = false;
            if (rt.column_cache.bytes) {
              rt.column_cache.bytes.reset();
            }
            if (rt.columns.prepared_field_count() != desc.record_field_count) {
              auto prepared = rt.columns.Prepare(desc.record_field_count);
              if (!prepared.has_value()) {
                return fail_step(std::move(prepared.error()));
              }
            }
            rt.peek_single_row_active = true;
            rt.peek_single_row_rowid.reset();
            continue;
          }
          if (rt.reusable_table_cursor.has_value()) {
            rt.row_state = RuntimeCursor::RowState::Ordinary;
            rt.row_bytes = {};
            rt.column_cache_status = 0;
            rt.fast_row_counter = 0;
            rt.has_fast_local_row = false;
            rt.has_fast_rowid = false;
            rt.fast_columns_ready = false;
            rt.has_deferred_peek_rowid = false;
            if (rt.column_cache.bytes) {
              rt.column_cache.bytes.reset();
            }
            if (!rt.reusable_table_cursor->TryReopenFast(*database_,
                                                         PageNumber(desc.root_page.value()))) {
              auto reopened =
                  rt.reusable_table_cursor->Reopen(*database_, PageNumber(desc.root_page.value()));
              if (!reopened.has_value()) {
                return fail_step(std::move(reopened.error()));
              }
            }
            rt.storage = std::move(*rt.reusable_table_cursor);
            rt.reusable_table_cursor.reset();
            if (rt.columns.prepared_field_count() != desc.record_field_count) {
              auto prepared = rt.columns.Prepare(desc.record_field_count);
              if (!prepared.has_value()) {
                return fail_step(std::move(prepared.error()));
              }
            }
            continue;
          }
        } else if (desc.database_index == 0U && desc.storage == CursorStorageKind::Index) {
          RuntimeCursor& rt = cursors_[op.cursor.value()];
          if (rt.reusable_index_cursor.has_value()) {
            rt.row_state = RuntimeCursor::RowState::Ordinary;
            rt.row_bytes = {};
            rt.column_cache_status = 0;
            rt.fast_row_counter = 0;
            rt.has_fast_local_row = false;
            rt.has_fast_rowid = false;
            rt.fast_columns_ready = false;
            rt.has_deferred_peek_rowid = false;
            if (rt.column_cache.bytes) {
              rt.column_cache.bytes.reset();
            }
            if (!rt.reusable_index_cursor->TryReopenFast(*database_,
                                                         PageNumber(desc.root_page.value()))) {
              auto reopened =
                  rt.reusable_index_cursor->Reopen(*database_, PageNumber(desc.root_page.value()));
              if (!reopened.has_value()) {
                return fail_step(std::move(reopened.error()));
              }
            }
            rt.storage = std::move(*rt.reusable_index_cursor);
            rt.reusable_index_cursor.reset();
            if (rt.columns.prepared_field_count() != desc.record_field_count) {
              auto prepared = rt.columns.Prepare(desc.record_field_count);
              if (!prepared.has_value()) {
                return fail_step(std::move(prepared.error()));
              }
            }
            continue;
          }
        }
        break;
      }
      case InstructionKind::Close: {
        const auto& op = InstructionGet<CloseCursorInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        if (rt.peek_single_row_active) {
          rt.peek_single_row_active = false;
          rt.peek_single_row_rowid.reset();
          rt.ClearRecordCache();
          continue;
        }
        if (std::holds_alternative<TableBtreeCursor>(rt.storage) ||
            std::holds_alternative<IndexBtreeCursor>(rt.storage)) {
          rt.ClearRecordCache();
          rt.column_cache.bytes.reset();
          rt.ReleaseStorageToReusePool();
          continue;
        }
        break;
      }
      case InstructionKind::NullRow: {
        const auto& op = InstructionGet<NullRowInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        const bool can_park = !op.enabled && write_cursors_.empty() && pager_ != nullptr &&
                              pager_->cache_page_count() < pager_->cache_capacity_pages();
        if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
          rt.ClearRecordCache();
          if (can_park) {
            tbl->ParkPosition();
          } else if (auto cleared = tbl->ClearPosition(); !cleared.has_value()) {
            return fail_step(std::move(cleared.error()));
          }
          rt.row_state =
              op.enabled ? RuntimeCursor::RowState::VirtualNull : RuntimeCursor::RowState::Ordinary;
          continue;
        }
        if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
          rt.ClearRecordCache();
          if (can_park) {
            idx->ParkPosition();
          } else if (auto cleared = idx->ClearPosition(); !cleared.has_value()) {
            return fail_step(std::move(cleared.error()));
          }
          rt.row_state =
              op.enabled ? RuntimeCursor::RowState::VirtualNull : RuntimeCursor::RowState::Ordinary;
          continue;
        }
        break;
      }
      case InstructionKind::SeekRowId: {
        const auto& op = InstructionGet<SeekRowIdInstruction>(instruction);
        const SqlValue& key = regs[op.key.value()];
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        if (rt.peek_single_row_active) {
          if (op.mode == RowIdSeekMode::Equal && key.type() == SqlValueType::Integer &&
              writer_ != nullptr) {
            const std::int64_t key_int = SqlValueAccess::Integer(key);
            const PageNumber root_page(program_->cursor(op.cursor).root_page.value());
            const std::optional<TableLeafHint> leaf_hint =
                TryMatchTableLeafHint(root_page, key_int);
            bool found = false;
            ByteView local_payload{};
            TableLeafHint new_hint{};
            if (writer_->TryPeekTableRowFast(root_page, key_int, leaf_hint, found, local_payload,
                                             &new_hint)) {
              rt.ClearRecordCache();
              if (!found) {
                rt.peek_single_row_rowid.reset();
                pc = instructions + op.missing_target.value();
              } else {
                rt.peek_single_row_rowid = key_int;
                PrimeFastLocalRow(rt, local_payload, key_int);
                RecordTableLeafHint(root_page, new_hint, key_int);
              }
              continue;
            }
          }
          if (auto mat = MaterializePeekSingleRowCursor(op.cursor, std::nullopt);
              !mat.has_value()) {
            return fail_step(std::move(mat.error()));
          }
        }
        if (key.type() == SqlValueType::Integer) {
          if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
            rt.ClearRecordCache();
            BtreeSeekLocalResult seek_res{};
            const std::int64_t key_int = SqlValueAccess::Integer(key);
            if (op.mode != RowIdSeekMode::Equal || !tbl->TrySeekEqualLocalFast(key_int, seek_res)) {
              BtreeSeekMode mode = BtreeSeekMode::Equal;
              switch (op.mode) {
                case RowIdSeekMode::Equal:
                  break;
                case RowIdSeekMode::GreaterOrEqual:
                  mode = BtreeSeekMode::GreaterOrEqual;
                  break;
                case RowIdSeekMode::Greater:
                  mode = BtreeSeekMode::Greater;
                  break;
                case RowIdSeekMode::LessOrEqual:
                  mode = BtreeSeekMode::LessOrEqual;
                  break;
                case RowIdSeekMode::Less:
                  mode = BtreeSeekMode::Less;
                  break;
              }
              auto found = tbl->SeekWithLocal(key_int, mode);
              if (!found.has_value()) {
                return fail_step(std::move(found.error()));
              }
              seek_res = *found;
            }
            if (!seek_res.found) {
              pc = instructions + op.missing_target.value();
            } else if (seek_res.has_local) {
              PrimeFastLocalRow(rt, seek_res.local_payload, seek_res.rowid);
              if (!write_cursors_.empty() && program_->cursor(op.cursor).database_index == 0U) {
                RecordTableLeafHint(PageNumber(program_->cursor(op.cursor).root_page.value()),
                                    TableLeafHint{.leaf_page = seek_res.leaf_page,
                                                  .cell_index = seek_res.cell_index},
                                    seek_res.rowid);
              }
            }
            continue;
          }
          if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage); mut != nullptr) {
            rt.ClearRecordCache();
            BtreeSeekMode mode = BtreeSeekMode::Equal;
            switch (op.mode) {
              case RowIdSeekMode::Equal:
                break;
              case RowIdSeekMode::GreaterOrEqual:
                mode = BtreeSeekMode::GreaterOrEqual;
                break;
              case RowIdSeekMode::Greater:
                mode = BtreeSeekMode::Greater;
                break;
              case RowIdSeekMode::LessOrEqual:
                mode = BtreeSeekMode::LessOrEqual;
                break;
              case RowIdSeekMode::Less:
                mode = BtreeSeekMode::Less;
                break;
            }
            auto found = mut->Seek(SqlValueAccess::Integer(key), mode);
            if (!found.has_value()) {
              return fail_step(std::move(found.error()));
            }
            if (!*found) {
              pc = instructions + op.missing_target.value();
            } else {
              ByteView local{};
              std::int64_t rid = 0;
              if (mut->TryBorrowLocalPayload(local, &rid)) {
                PrimeFastLocalRow(rt, local, rid);
              }
            }
            continue;
          }
        }
        break;
      }
      case InstructionKind::SeekTableRowId: {
        const auto& op = InstructionGet<SeekTableRowIdInstruction>(instruction);
        const SqlValue& key = regs[op.key.value()];
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        if (op.without_rowid_pk_count == 0U && key.type() == SqlValueType::Integer) {
          const std::int64_t rowid = SqlValueAccess::Integer(key);
          auto& tbl = rt.VerifiedStorage<TableBtreeCursor>();
          rt.ClearRecordCache();
          BtreeSeekLocalResult seek_res{};
          if (!tbl.TrySeekEqualLocalFast(rowid, seek_res)) {
            auto found = tbl.SeekWithLocal(rowid, BtreeSeekMode::Equal);
            if (!found.has_value()) {
              return fail_step(std::move(found.error()));
            }
            seek_res = *found;
          }
          if (!seek_res.found) {
            return fail_step(
                VmError(ErrorCode::Corruption, "index rowid does not resolve to a table record"));
          }
          if (seek_res.has_local) {
            rt.row_bytes = seek_res.local_payload;
            rt.fast_rowid = seek_res.rowid;
            rt.column_cache_status = 0;
            rt.fast_row_counter = fast_row_epoch_;
            rt.has_fast_local_row = true;
            rt.has_fast_rowid = true;
            rt.fast_columns_ready = false;
          }
          continue;
        }
        break;
      }
      case InstructionKind::SeekIndex: {
        const auto& op = InstructionGet<SeekIndexInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        auto* const idx_ptr = std::get_if<IndexBtreeCursor>(&rt.storage);
        if (idx_ptr == nullptr) {
          break;
        }
        auto& idx = *idx_ptr;
        rt.ClearRecordCache();
        BtreeSeekLocalResult seek_res{};
        bool fast_done = false;
        if (op.mode == IndexSeekMode::GreaterOrEqual && op.key_count == 1U) {
          const SqlValue& k0 = regs[op.first_key.value()];
          if (k0.type() == SqlValueType::Integer) {
            fast_done = idx.TrySeekInt64GeLocalFast(SqlValueAccess::Integer(k0), seek_res);
          }
        }
        if (!fast_done) {
          BtreeSeekMode mode = BtreeSeekMode::Equal;
          switch (op.mode) {
            case IndexSeekMode::Equal:
              break;
            case IndexSeekMode::GreaterOrEqual:
              mode = BtreeSeekMode::GreaterOrEqual;
              break;
            case IndexSeekMode::Greater:
              mode = BtreeSeekMode::Greater;
              break;
            case IndexSeekMode::LessOrEqual:
              mode = BtreeSeekMode::LessOrEqual;
              break;
            case IndexSeekMode::Less:
              mode = BtreeSeekMode::Less;
              break;
            default:
              assert(false && "BytecodeProgram::Build validates IndexSeekMode");
              std::unreachable();
          }
          const std::span<const SqlValue> key{regs + op.first_key.value(), op.key_count};
          auto found = idx.SeekWithLocal(key, mode);
          if (!found.has_value()) {
            return fail_step(std::move(found.error()));
          }
          SyncExternalCursorInvalidation();
          seek_res = *found;
        }
        if (!seek_res.found) {
          pc = instructions + op.missing_target.value();
        } else if (seek_res.has_local) {
          rt.row_bytes = seek_res.local_payload;
          rt.column_cache_status = 0;
          rt.fast_row_counter = fast_row_epoch_;
          rt.has_fast_local_row = true;
          rt.has_fast_rowid = false;
          rt.fast_columns_ready = false;
        }
        continue;
      }
      case InstructionKind::CheckIndexRange: {
        const auto& op = InstructionGet<CheckIndexRangeInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          auto* const idx_ptr = std::get_if<IndexBtreeCursor>(&rt.storage);
          if (idx_ptr == nullptr || !idx_ptr->valid()) {
            break;
          }
          auto& idx = *idx_ptr;
          const auto check_end = [mode = op.mode](int cmp) noexcept -> bool {
            switch (mode) {
              case IndexRangeEndMode::Inclusive:
                return cmp > 0;
              case IndexRangeEndMode::Exclusive:
                return cmp >= 0;
              case IndexRangeEndMode::ReverseInclusive:
                return cmp < 0;
              case IndexRangeEndMode::ReverseExclusive:
                return cmp <= 0;
            }
            assert(false && "BytecodeProgram::Build validates IndexRangeEndMode");
            std::unreachable();
          };
          if (op.key_count == 1U && rt.has_fast_local_row &&
              rt.fast_row_counter == fast_row_epoch_) {
            const SqlValue& kv = regs[op.first_key.value()];
            if (kv.type() == SqlValueType::Integer) {
              const ReadCursorDescriptor& desc = program_->cursor(op.cursor);
              if (!desc.index_columns.empty()) {
                const FastRecordScalar col =
                    TryReadInlineRecordField(rt.row_bytes, 0U, allow_format4_ints);
                if (col.kind == FastRecordScalarKind::Integer) {
                  const std::int64_t lv = col.integer_value;
                  const std::int64_t rv = SqlValueAccess::Integer(kv);
                  int cmp = lv < rv ? -1 : (lv > rv ? 1 : 0);
                  if (desc.index_columns[0].order == BytecodeSortOrder::Descending) {
                    cmp = -cmp;
                  }
                  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
                  if (check_end(cmp)) {
                    pc = instructions + op.end_target.value();
                  }
                  continue;
                }
              }
            }
          }
          const std::span<const SqlValue> key{regs + op.first_key.value(), op.key_count};
          auto comparison = idx.CompareCurrent(key);
          if (!comparison.has_value()) {
            return fail_step(std::move(comparison.error()));
          }
          SyncExternalCursorInvalidation();
          const int cmp = *comparison == std::weak_ordering::less
                              ? -1
                              : (*comparison == std::weak_ordering::greater ? 1 : 0);
          if (check_end(cmp)) {
            pc = instructions + op.end_target.value();
          }
          continue;
        }
        break;
      }
      case InstructionKind::Next: {
        const auto& op = InstructionGet<NextInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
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
              pc = instructions + op.next_target.value();
              if (!fast_ops_attempted_ && ++fast_ops_loop_ticks_ >= 64U && !has_progress &&
                  limits_.maximum_instructions_per_step ==
                      std::numeric_limits<std::uint64_t>::max()) {
                if (!TryBuildFastOpsSafe()) {
                  flush_counters();
                  return FailFast(Error::OutOfMemory());
                }
                if (!fast_ops_.ops.empty()) {
                  program_counter_ = op.next_target.value();
                  flush_counters();
                  return TryRunFastOps(step_out);
                }
              }
              continue;
            }
          } else if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage);
                     mut != nullptr) {
            bool has_next = false;
            ByteView local{};
            std::int64_t rid = 0;
            if (mut->TryNextLocalFast(has_next, local, rid)) {
              PrimeFastLocalRow(rt, local, rid);
              if (has_next) {
                pc = instructions + op.next_target.value();
              }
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
              pc = instructions + op.next_target.value();
              if (!fast_ops_attempted_ && ++fast_ops_loop_ticks_ >= 64U && !has_progress &&
                  limits_.maximum_instructions_per_step ==
                      std::numeric_limits<std::uint64_t>::max()) {
                if (!TryBuildFastOpsSafe()) {
                  flush_counters();
                  return FailFast(Error::OutOfMemory());
                }
                if (!fast_ops_.ops.empty()) {
                  program_counter_ = op.next_target.value();
                  flush_counters();
                  return TryRunFastOps(step_out);
                }
              }
              continue;
            }
          }
        }
        break;
      }
      case InstructionKind::CallColumnScalar: {
        const auto& op = InstructionGet<CallColumnScalarInstruction>(instruction);
        const auto addr = static_cast<std::uint32_t>(pc - instructions) - 1U;
        if (addr < resolved_call_slots_.size()) {
          const std::uint32_t slot = resolved_call_slots_[addr];
          if (slot != vm_detail::kNoResolvedCallSlot) {
            const vm_detail::ResolvedCall& call = resolved_calls_[slot];
            if (call.is_pure_builtin && (call.builtin_kind == BuiltinScalarKind::Length ||
                                         call.builtin_kind == BuiltinScalarKind::OctetLength ||
                                         call.builtin_kind == BuiltinScalarKind::Typeof)) {
              RuntimeCursor& rt = cursors_[op.cursor.value()];
              if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
                const ReadCursorDescriptor& desc = program_->cursor(op.cursor);
                const CursorFieldSource& src = desc.fields[op.field.value()];
                if (src.kind == CursorFieldSourceKind::RecordField) {
                  bool ready = rt.has_fast_local_row && rt.fast_row_counter == fast_row_epoch_;
                  if (!ready) {
                    if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage);
                        tbl != nullptr) {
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
                    const bool use_inline = !already_reset && src.record_field <= 3U;
                    const FastRecordScalar col =
                        use_inline
                            ? TryReadInlineRecordField(rt.row_bytes, src.record_field,
                                                       allow_format4_ints)
                            : rt.columns.TryReadLocalScalar(rt.row_bytes, src.record_field,
                                                            already_reset, allow_format4_ints);
                    if (col.kind != FastRecordScalarKind::Fallback &&
                        col.kind != FastRecordScalarKind::Missing) {
                      if (!use_inline) {
                        rt.fast_columns_ready = true;
                      }
                      if (call.builtin_kind == BuiltinScalarKind::Length) {
                        if (col.kind == FastRecordScalarKind::Null) {
                          SqlValueAccess::SetNull(regs[op.argument.value()]);
                          SqlValueAccess::SetNull(regs[op.output.value()]);
                          continue;
                        }
                        if (col.kind == FastRecordScalarKind::Text &&
                            col.bytes_value.size() <= limits_.maximum_value_bytes) {
                          const std::size_t nchars =
                              CountSqliteUtf8Chars(AsStringView(col.bytes_value));
                          SqlValueAccess::SetNull(regs[op.argument.value()]);
                          SqlValueAccess::SetInteger(regs[op.output.value()],
                                                     static_cast<std::int64_t>(nchars));
                          continue;
                        }
                        if (col.kind == FastRecordScalarKind::Blob &&
                            col.bytes_value.size() <= limits_.maximum_value_bytes) {
                          SqlValueAccess::SetNull(regs[op.argument.value()]);
                          SqlValueAccess::SetInteger(
                              regs[op.output.value()],
                              static_cast<std::int64_t>(col.bytes_value.size()));
                          continue;
                        }
                      } else if (call.builtin_kind == BuiltinScalarKind::OctetLength) {
                        if (col.kind == FastRecordScalarKind::Null) {
                          SqlValueAccess::SetNull(regs[op.argument.value()]);
                          SqlValueAccess::SetNull(regs[op.output.value()]);
                          continue;
                        }
                        if ((col.kind == FastRecordScalarKind::Text ||
                             col.kind == FastRecordScalarKind::Blob) &&
                            col.bytes_value.size() <= limits_.maximum_value_bytes) {
                          SqlValueAccess::SetNull(regs[op.argument.value()]);
                          SqlValueAccess::SetInteger(
                              regs[op.output.value()],
                              static_cast<std::int64_t>(col.bytes_value.size()));
                          continue;
                        }
                      } else if (call.builtin_kind == BuiltinScalarKind::Typeof) {
                        if ((col.kind != FastRecordScalarKind::Text &&
                             col.kind != FastRecordScalarKind::Blob) ||
                            col.bytes_value.size() <= limits_.maximum_value_bytes) {
                          std::string_view type_name;
                          switch (col.kind) {
                            case FastRecordScalarKind::Null:
                              type_name = "null";
                              break;
                            case FastRecordScalarKind::Integer:
                              type_name = op.real_affinity ? "real" : "integer";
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
                            SqlValueAccess::SetNull(regs[op.argument.value()]);
                            auto copied = SqlValueAccess::CopyText(regs[op.output.value()],
                                                                   Utf8View{type_name});
                            if (!copied.has_value()) {
                              return fail_step(std::move(copied.error()));
                            }
                            continue;
                          }
                        }
                      }
                    }
                  }
                }
              }
            }
          }
        }
        break;
      }
      case InstructionKind::CallScalar: {
        const auto& op = InstructionGet<CallScalarInstruction>(instruction);
        const auto addr = static_cast<std::uint32_t>(pc - instructions) - 1U;
        if (addr < resolved_call_slots_.size()) {
          const std::uint32_t slot = resolved_call_slots_[addr];
          if (slot != vm_detail::kNoResolvedCallSlot) {
            const vm_detail::ResolvedCall& call = resolved_calls_[slot];
            if (call.is_pure_builtin) {
              const std::uint32_t arg_base = op.first_argument.value();
              const std::uint32_t arg_count = op.argument_count;
              switch (call.builtin_kind) {
                case BuiltinScalarKind::Abs:
                  if (arg_count == 1U) {
                    const SqlValue& a0 = regs[arg_base];
                    const SqlValueType t0 = a0.type();
                    if (t0 == SqlValueType::Null) {
                      SqlValueAccess::SetNull(regs[op.output.value()]);
                      continue;
                    }
                    if (t0 == SqlValueType::Integer) {
                      const std::int64_t v = SqlValueAccess::Integer(a0);
                      if (v != std::numeric_limits<std::int64_t>::min()) {
                        SqlValueAccess::SetInteger(regs[op.output.value()], v < 0 ? -v : v);
                        continue;
                      }
                    } else if (t0 == SqlValueType::Real) {
                      const auto bits = std::bit_cast<std::uint64_t>(SqlValueAccess::Real(a0));
                      constexpr std::uint64_t kMagnitudeMask = 0x7fffffffffffffffULL;
                      const std::uint64_t mag = bits & kMagnitudeMask;
                      const auto abs_val = std::bit_cast<double>(mag != 0ULL ? mag : bits);
                      SqlValueAccess::SetReal(regs[op.output.value()], abs_val);
                      continue;
                    }
                  }
                  break;
                case BuiltinScalarKind::Sqrt:
                  if (arg_count == 1U) {
                    const SqlValue& a0 = regs[arg_base];
                    const SqlValueType t0 = a0.type();
                    if (t0 == SqlValueType::Null) {
                      SqlValueAccess::SetNull(regs[op.output.value()]);
                      continue;
                    }
                    if (t0 == SqlValueType::Real || t0 == SqlValueType::Integer) {
                      const double d = t0 == SqlValueType::Real
                                           ? SqlValueAccess::Real(a0)
                                           : static_cast<double>(SqlValueAccess::Integer(a0));
                      if (d < 0.0) {
                        SqlValueAccess::SetNull(regs[op.output.value()]);
                      } else {
                        SqlValueAccess::SetReal(regs[op.output.value()], std::sqrt(d));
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
                      SqlValueAccess::SetNull(regs[op.output.value()]);
                      continue;
                    }
                    if (t0 == SqlValueType::Text) {
                      const std::size_t nchars =
                          CountSqliteUtf8Chars(SqlValueAccess::Text(a0).bytes());
                      SqlValueAccess::SetInteger(regs[op.output.value()],
                                                 static_cast<std::int64_t>(nchars));
                      continue;
                    }
                    if (t0 == SqlValueType::Blob) {
                      const std::size_t nbytes = SqlValueAccess::Blob(a0).size();
                      SqlValueAccess::SetInteger(regs[op.output.value()],
                                                 static_cast<std::int64_t>(nbytes));
                      continue;
                    }
                  }
                  break;
                case BuiltinScalarKind::OctetLength:
                  if (arg_count == 1U) {
                    const SqlValue& a0 = regs[arg_base];
                    const SqlValueType t0 = a0.type();
                    if (t0 == SqlValueType::Null) {
                      SqlValueAccess::SetNull(regs[op.output.value()]);
                      continue;
                    }
                    if (t0 == SqlValueType::Text) {
                      const std::size_t nbytes = SqlValueAccess::Text(a0).bytes().size();
                      SqlValueAccess::SetInteger(regs[op.output.value()],
                                                 static_cast<std::int64_t>(nbytes));
                      continue;
                    }
                    if (t0 == SqlValueType::Blob) {
                      const std::size_t nbytes = SqlValueAccess::Blob(a0).size();
                      SqlValueAccess::SetInteger(regs[op.output.value()],
                                                 static_cast<std::int64_t>(nbytes));
                      continue;
                    }
                  }
                  break;
                case BuiltinScalarKind::Substr:
                  if ((arg_count == 2U || arg_count == 3U) &&
                      (op.output.value() < arg_base || op.output.value() >= arg_base + arg_count)) {
                    const SqlValue& a0 = regs[arg_base];
                    const SqlValue& a1 = regs[arg_base + 1U];
                    const bool has_len = arg_count == 3U;
                    if (a0.type() == SqlValueType::Null || a1.type() == SqlValueType::Null ||
                        (has_len && regs[arg_base + 2U].type() == SqlValueType::Null)) {
                      SqlValueAccess::SetNull(regs[op.output.value()]);
                      continue;
                    }
                    if (a0.type() == SqlValueType::Text && a1.type() == SqlValueType::Integer &&
                        (!has_len || regs[arg_base + 2U].type() == SqlValueType::Integer)) {
                      const std::int64_t start = SqlValueAccess::Integer(a1);
                      const std::optional<std::int64_t> len =
                          has_len ? std::optional<std::int64_t>{SqlValueAccess::Integer(
                                        regs[arg_base + 2U])}
                                  : std::nullopt;
                      if (start >= 1 && (!len.has_value() || *len >= 0)) {
                        const std::string_view slice =
                            SliceSqliteSubstrPositive(SqlValueAccess::Text(a0).bytes(), start, len);
                        if (slice.size() <= limits_.maximum_value_bytes) {
                          auto copied =
                              SqlValueAccess::CopyText(regs[op.output.value()], Utf8View{slice});
                          if (!copied.has_value()) {
                            return fail_step(std::move(copied.error()));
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
                      SqlValueAccess::SetNull(regs[op.output.value()]);
                      continue;
                    }
                    if (a0.type() == SqlValueType::Text && a1.type() == SqlValueType::Text) {
                      const std::int64_t found = FindSqliteInstrText(
                          SqlValueAccess::Text(a0).bytes(), SqlValueAccess::Text(a1).bytes());
                      SqlValueAccess::SetInteger(regs[op.output.value()], found);
                      continue;
                    }
                  }
                  break;
                case BuiltinScalarKind::Typeof:
                case BuiltinScalarKind::Like:
                case BuiltinScalarKind::Other:
                  break;
              }
              const std::span<const SqlValue> args =
                  arg_count == 0U ? std::span<const SqlValue>{}
                                  : std::span<const SqlValue>{regs + arg_base, arg_count};
              const ScalarFunctionContext context(*call.collation,
                                                  ByteCount{limits_.maximum_value_bytes});
              auto value = call.function->Invoke(context, args);
              if (!value.has_value()) {
                return fail_step(std::move(value.error()));
              }
              auto stored = SetRegister(op.output, std::move(*value));
              if (!stored.has_value()) {
                return fail_step(std::move(stored.error()));
              }
              continue;
            }
          }
        }
        break;
      }
      case InstructionKind::ReadField: {
        const auto& op = InstructionGet<ReadFieldInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          const ReadCursorDescriptor& desc = program_->cursor(op.cursor);
          const CursorFieldSource& src = desc.fields[op.field.value()];
          if (src.kind == CursorFieldSourceKind::RecordField) {
            bool ready = rt.has_fast_local_row && rt.fast_row_counter == fast_row_epoch_;
            if (!ready) {
              if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
                ByteView local{};
                std::int64_t rid = 0;
                if (tbl->TryBorrowLocalPayload(local, &rid)) {
                  PrimeFastLocalRow(rt, local, rid);
                  ready = true;
                }
              } else if (const auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage);
                         mut != nullptr) {
                ByteView local{};
                std::int64_t rid = 0;
                if (mut->TryBorrowLocalPayload(local, &rid)) {
                  PrimeFastLocalRow(rt, local, rid);
                  ready = true;
                }
              } else if (const auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage);
                         idx != nullptr) {
                ByteView local{};
                if (idx->TryBorrowLocalPayload(local)) {
                  PrimeFastLocalRow(rt, local, std::nullopt);
                  ready = true;
                }
              }
            }
            if (ready) {
              const bool already_reset =
                  rt.fast_columns_ready || (rt.column_cache_status == column_cache_counter_);
              const bool use_inline = !already_reset && src.record_field <= 3U;
              const FastRecordScalar col =
                  use_inline
                      ? TryReadInlineRecordField(rt.row_bytes, src.record_field, allow_format4_ints)
                      : rt.columns.TryReadLocalScalar(rt.row_bytes, src.record_field, already_reset,
                                                      allow_format4_ints);
              if (col.kind == FastRecordScalarKind::Integer) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                SqlValueAccess::SetInteger(regs[op.output.value()], col.integer_value);
                continue;
              }
              if (col.kind == FastRecordScalarKind::Null) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                SqlValueAccess::SetNull(regs[op.output.value()]);
                continue;
              }
              if (col.kind == FastRecordScalarKind::Real) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                SqlValueAccess::SetReal(regs[op.output.value()], col.real_value);
                continue;
              }
              if (col.kind == FastRecordScalarKind::Text) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                if (col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  const Utf8View text{AsStringView(col.bytes_value)};
                  auto copied = SqlValueAccess::CopyText(regs[op.output.value()], text);
                  if (!copied.has_value()) {
                    return fail_step(std::move(copied.error()));
                  }
                  continue;
                }
              }
              if (col.kind == FastRecordScalarKind::Blob) {
                if (!use_inline) {
                  rt.fast_columns_ready = true;
                }
                if (col.bytes_value.size() <= limits_.maximum_value_bytes) {
                  auto copied = SqlValueAccess::CopyBlob(regs[op.output.value()], col.bytes_value);
                  if (!copied.has_value()) {
                    return fail_step(std::move(copied.error()));
                  }
                  continue;
                }
              }
            }
          } else if (src.kind == CursorFieldSourceKind::RowId) {
            if (rt.has_fast_rowid && rt.fast_row_counter == fast_row_epoch_) {
              SqlValueAccess::SetInteger(regs[op.output.value()], rt.fast_rowid);
              continue;
            }
            if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
              ByteView local{};
              std::int64_t rid = 0;
              if (tbl->TryBorrowLocalPayload(local, &rid)) {
                PrimeFastLocalRow(rt, local, rid);
                SqlValueAccess::SetInteger(regs[op.output.value()], rid);
                continue;
              }
            } else if (const auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage);
                       mut != nullptr) {
              ByteView local{};
              std::int64_t rid = 0;
              if (mut->TryBorrowLocalPayload(local, &rid)) {
                PrimeFastLocalRow(rt, local, rid);
                SqlValueAccess::SetInteger(regs[op.output.value()], rid);
                continue;
              }
            }
          } else if (src.kind == CursorFieldSourceKind::Null) {
            SqlValueAccess::SetNull(regs[op.output.value()]);
            continue;
          }
        }
        break;
      }
      case InstructionKind::ReadRowId: {
        const auto& op = InstructionGet<ReadRowIdInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          if (rt.has_fast_rowid && rt.fast_row_counter == fast_row_epoch_) {
            SqlValueAccess::SetInteger(regs[op.output.value()], rt.fast_rowid);
            continue;
          }
          if (const auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
            ByteView local{};
            std::int64_t rid = 0;
            if (tbl->TryBorrowLocalPayload(local, &rid)) {
              PrimeFastLocalRow(rt, local, rid);
              SqlValueAccess::SetInteger(regs[op.output.value()], rid);
              continue;
            }
          } else if (const auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage);
                     mut != nullptr) {
            ByteView local{};
            std::int64_t rid = 0;
            if (mut->TryBorrowLocalPayload(local, &rid)) {
              PrimeFastLocalRow(rt, local, rid);
              SqlValueAccess::SetInteger(regs[op.output.value()], rid);
              continue;
            }
          }
        }
        break;
      }
      case InstructionKind::StepAggregate: {
        const auto& op = InstructionGet<StepAggregateInstruction>(instruction);
        RuntimeAggregate& rt = aggregates_[op.aggregate.value()];
        assert(rt.function != nullptr);
        AggregateState& state = vm_detail::VerifiedOpen(rt.state);
        const AggregateDescriptor& desc = program_->aggregate(op.aggregate);
        const std::span<const SqlValue> args =
            desc.argument_count == 0U
                ? std::span<const SqlValue>{}
                : std::span<const SqlValue>{regs + op.first_argument.value(), desc.argument_count};
        AggregateStepEffect effect = AggregateStepEffect::NoRepresentativePreference;
        if (rt.function->TryStepFast(state, args, effect)) {
          MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Step);
          if (op.effect_output.has_value()) {
            BytecodeAggregateStepEffect out =
                BytecodeAggregateStepEffect::NoRepresentativePreference;
            if (effect == AggregateStepEffect::KeepRepresentative) {
              out = BytecodeAggregateStepEffect::KeepRepresentative;
            } else if (effect == AggregateStepEffect::ReplaceRepresentative) {
              out = BytecodeAggregateStepEffect::ReplaceRepresentative;
            }
            SqlValueAccess::SetInteger(regs[op.effect_output->value()],
                                       static_cast<std::int64_t>(out));
          }
          continue;
        }
        break;
      }
      case InstructionKind::CheckTopN: {
        const auto& op = InstructionGet<CheckTopNInstruction>(instruction);
        BoundedTopN& rt = vm_detail::VerifiedOpen(top_ns_[op.top_n.value()]);
        const std::span<const SqlValue> key{regs + op.first_key.value(), op.key_count};
        auto checked = rt.CheckCandidateValues(key);
        if (!checked.has_value()) {
          return fail_step(std::move(checked.error()));
        }
        SyncExternalCursorInvalidation();
        if (*checked == TopNCheckResult::Rejected) {
          pc = instructions + op.rejected_target.value();
        }
        continue;
      }
      case InstructionKind::InsertSorter: {
        const auto& op = InstructionGet<InsertSorterInstruction>(instruction);
        RecordSorter& rt = vm_detail::VerifiedOpen(sorters_[op.sorter.value()]);
        const std::span<const SqlValue> vals{regs + op.first_value.value(), op.value_count};
        auto inserted = rt.Insert(vals);
        if (!inserted.has_value()) {
          return fail_step(std::move(inserted.error()));
        }
        SyncExternalCursorInvalidation();
        continue;
      }
      case InstructionKind::ReadSorterField: {
        const auto& op = InstructionGet<ReadSorterFieldInstruction>(instruction);
        const RecordSorter& rt = vm_detail::VerifiedOpen(sorters_[op.sorter.value()]);
        ByteView raw_bytes{};
        if (rt.TryBorrowCurrentBytes(raw_bytes)) {
          const FastRecordScalar col =
              TryReadInlineRecordField(raw_bytes, op.field, allow_format4_ints);
          if (col.kind == FastRecordScalarKind::Integer) {
            SqlValueAccess::SetInteger(regs[op.output.value()], col.integer_value);
            continue;
          }
          if (col.kind == FastRecordScalarKind::Null) {
            SqlValueAccess::SetNull(regs[op.output.value()]);
            continue;
          }
          if (col.kind == FastRecordScalarKind::Real) {
            SqlValueAccess::SetReal(regs[op.output.value()], col.real_value);
            continue;
          }
          if (col.kind == FastRecordScalarKind::Text) {
            if (col.bytes_value.size() <= limits_.maximum_value_bytes) {
              const Utf8View text{AsStringView(col.bytes_value)};
              auto copied = SqlValueAccess::CopyText(regs[op.output.value()], text);
              if (!copied.has_value()) {
                return fail_step(std::move(copied.error()));
              }
              continue;
            }
          }
          if (col.kind == FastRecordScalarKind::Blob) {
            if (col.bytes_value.size() <= limits_.maximum_value_bytes) {
              auto copied = SqlValueAccess::CopyBlob(regs[op.output.value()], col.bytes_value);
              if (!copied.has_value()) {
                return fail_step(std::move(copied.error()));
              }
              continue;
            }
          }
        }
        auto rec = rt.current_record();
        if (!rec.has_value()) {
          return fail_step(std::move(rec.error()));
        }
        auto field = rec->field(op.field);
        if (!field.has_value()) {
          return fail_step(std::move(field.error()));
        }
        const SqlValueType ft = field->type();
        if (ft == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.output.value()],
                                     vm_detail::VerifiedOpen(field->integer_value()));
          continue;
        }
        if (ft == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.output.value()]);
          continue;
        }
        if (ft == SqlValueType::Real) {
          SqlValueAccess::SetReal(regs[op.output.value()],
                                  vm_detail::VerifiedOpen(field->real_value()));
          continue;
        }
        if (ft == SqlValueType::Text) {
          const Utf8View tv = vm_detail::VerifiedOpen(field->text_value());
          if (tv.bytes().size() <= limits_.maximum_value_bytes) {
            auto copied = SqlValueAccess::CopyText(regs[op.output.value()], tv);
            if (!copied.has_value()) {
              return fail_step(std::move(copied.error()));
            }
            continue;
          }
        }
        if (ft == SqlValueType::Blob) {
          const ByteView bv = vm_detail::VerifiedOpen(field->blob_value());
          if (bv.size() <= limits_.maximum_value_bytes) {
            auto copied = SqlValueAccess::CopyBlob(regs[op.output.value()], bv);
            if (!copied.has_value()) {
              return fail_step(std::move(copied.error()));
            }
            continue;
          }
        }
        break;
      }
      case InstructionKind::NextSorter: {
        const auto& op = InstructionGet<NextSorterInstruction>(instruction);
        RecordSorter& rt = vm_detail::VerifiedOpen(sorters_[op.sorter.value()]);
        bool advanced_fast = false;
        if (rt.TryNextInMemory(advanced_fast)) {
          if (advanced_fast) {
            pc = instructions + op.next_target.value();
          }
          continue;
        }
        auto advanced = rt.Next();
        if (!advanced.has_value()) {
          return fail_step(std::move(advanced.error()));
        }
        if (*advanced) {
          pc = instructions + op.next_target.value();
        }
        continue;
      }
      case InstructionKind::CompareRecords: {
        const auto& op = InstructionGet<CompareRecordsInstruction>(instruction);
        const auto& cols = record_comparison_columns_[op.comparison.value()];
        if (cols.size() == 1U) {
          const std::uint32_t fi = cols[0].field_index;
          const SqlValue& lv = regs[op.left_first.value() + fi];
          const SqlValue& rv = regs[op.right_first.value() + fi];
          if (lv.type() == SqlValueType::Integer && rv.type() == SqlValueType::Integer) {
            const std::int64_t li = SqlValueAccess::Integer(lv);
            const std::int64_t ri = SqlValueAccess::Integer(rv);
            std::int64_t cmp = (li < ri) ? -1 : (li > ri ? 1 : 0);
            if (cols[0].ordering.direction() == IndexSortDirection::Descending) {
              cmp = -cmp;
            }
            SqlValueAccess::SetInteger(regs[op.output.value()], cmp);
            continue;
          }
        }
        break;
      }
      case InstructionKind::ResumeCoroutine: {
        const auto& op = InstructionGet<ResumeCoroutineInstruction>(instruction);
        auto& coro = coroutines_[op.coroutine.value()];
        if (coro.phase == CoroutinePhase::Ended) {
          pc = instructions + op.exhausted_target.value();
          continue;
        }
        if (coro.phase == CoroutinePhase::Suspended) {
          coro.return_address = InstructionAddress{static_cast<std::uint32_t>(pc - instructions)};
          coro.exhausted_target = op.exhausted_target;
          coro.phase = CoroutinePhase::Running;
          pc = instructions + coro.resume_address.value();
          continue;
        }
        break;
      }
      case InstructionKind::YieldCoroutine: {
        const auto& op = InstructionGet<YieldCoroutineInstruction>(instruction);
        auto& coro = coroutines_[op.coroutine.value()];
        const auto& desc = program_->coroutine(op.coroutine);
        const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
        const std::uint32_t address = next_pc - 1U;
        if (coro.phase == CoroutinePhase::Running && address >= desc.entry.value() &&
            address < desc.end.value()) {
          const std::uint32_t returned = coro.return_address.value();
          if (returned != 0U && returned <= program_->instructions().size()) {
            if (const auto* receiver =
                    InstructionAs<ResumeCoroutineInstruction>(&instructions[returned - 1U]);
                receiver != nullptr && receiver->coroutine == op.coroutine) {
              if (receiver->first_destination.has_value()) {
                if (desc.output_count == 1U) {
                  const SqlValue& src_val = regs[desc.first_output.value()];
                  if (src_val.type() == SqlValueType::Integer) {
                    SqlValueAccess::SetInteger(regs[receiver->first_destination->value()],
                                               SqlValueAccess::Integer(src_val));
                    SqlValueAccess::SetNull(regs[desc.first_output.value()]);
                  } else {
                    MoveRegisters(desc.first_output, *receiver->first_destination, 1U);
                    regs[receiver->first_destination->value()].set_subtype(0U);
                  }
                } else {
                  MoveRegisters(desc.first_output, *receiver->first_destination, desc.output_count);
                  for (std::size_t idx = 0U; idx < desc.output_count; ++idx) {
                    regs[receiver->first_destination->value() + idx].set_subtype(0U);
                  }
                }
              }
              coro.resume_address = InstructionAddress{next_pc};
              coro.phase = CoroutinePhase::Suspended;
              pc = instructions + returned;
              continue;
            }
          }
        }
        break;
      }
      case InstructionKind::ResolveInsertRowId: {
        const auto& op = InstructionGet<ResolveInsertRowIdInstruction>(instruction);
        if (!op.autoinc_max.has_value()) {
          const SqlValue& in = regs[op.input.value()];
          if (in.type() == SqlValueType::Integer) {
            SqlValueAccess::SetInteger(regs[op.output.value()], SqlValueAccess::Integer(in));
            continue;
          }
        }
        break;
      }
      case InstructionKind::CheckInsertRowId: {
        const auto& op = InstructionGet<CheckInsertRowIdInstruction>(instruction);
        const SqlValue& rid = regs[op.rowid.value()];
        if (rid.type() == SqlValueType::Integer) {
          auto& runtime = write_cursors_[op.cursor.value()];
          if (runtime.fast_open && writer_ != nullptr) {
            const PageNumber root_page(program_->write_cursor(op.cursor).root_page.value());
            bool found_fast = false;
            if (writer_->TryContainsTableRowIdFast(root_page, SqlValueAccess::Integer(rid),
                                                   found_fast)) {
              if (found_fast) {
                return fail_step(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
              }
              continue;
            }
          } else if (runtime.table.has_value()) {
            bool found_fast = false;
            if (runtime.table->TryContainsRowIdFast(SqlValueAccess::Integer(rid), found_fast)) {
              if (found_fast) {
                return fail_step(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
              }
              continue;
            }
            auto found = runtime.table->ContainsRowId(SqlValueAccess::Integer(rid));
            fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
            if (!found.has_value()) {
              return fail_step(std::move(found.error()));
            }
            if (*found) {
              return fail_step(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
            }
            continue;
          }
        }
        break;
      }
      case InstructionKind::ApplyAffinity: {
        const auto& op = InstructionGet<ApplyAffinityInstruction>(instruction);
        const SqlValue& src = regs[op.input.value()];
        const SqlValueType t = src.type();
        const std::uint8_t st = src.subtype();
        if (t == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.output.value()]);
          regs[op.output.value()].set_subtype(st);
          continue;
        }
        if (t == SqlValueType::Integer) {
          if (op.affinity == TypeAffinity::Real) {
            SqlValueAccess::SetReal(regs[op.output.value()],
                                    static_cast<double>(SqlValueAccess::Integer(src)));
            continue;
          }
          if (op.affinity != TypeAffinity::Text) {
            SqlValueAccess::SetInteger(regs[op.output.value()], SqlValueAccess::Integer(src));
            regs[op.output.value()].set_subtype(st);
            continue;
          }
        } else if (t == SqlValueType::Real) {
          if (op.affinity == TypeAffinity::None || op.affinity == TypeAffinity::Blob ||
              op.affinity == TypeAffinity::Real) {
            SqlValueAccess::SetReal(regs[op.output.value()], SqlValueAccess::Real(src));
            regs[op.output.value()].set_subtype(st);
            continue;
          }
        } else if ((t == SqlValueType::Text &&
                    (op.affinity == TypeAffinity::None || op.affinity == TypeAffinity::Blob ||
                     op.affinity == TypeAffinity::Text)) ||
                   t == SqlValueType::Blob) {
          if (op.input == op.output) {
            if (ValueByteSize(src) <= limits_.maximum_value_bytes) {
              continue;
            }
          } else {
            auto copied = CopyRegister(op.output, src);
            if (!copied.has_value()) {
              return fail_step(std::move(copied.error()));
            }
            continue;
          }
        }
        break;
      }
      case InstructionKind::MustBeInteger: {
        const auto& op = InstructionGet<MustBeIntegerInstruction>(instruction);
        const SqlValue& src = regs[op.input.value()];
        if (src.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.output.value()], SqlValueAccess::Integer(src));
          continue;
        }
        break;
      }
      case InstructionKind::OpenWrite: {
        const auto& op = InstructionGet<OpenWriteCursorInstruction>(instruction);
        const WriteCursorDescriptor& desc = program_->write_cursor(op.cursor);
        auto& rt = write_cursors_[op.cursor.value()];
        if (desc.database_index == 0U && writer_ != nullptr && !desc.pending_root) {
          const PageNumber root_page(desc.root_page.value());
          if (desc.storage == WriteCursorStorageKind::RowIdTable) {
            if (writer_->TryOpenWriteRootFast(root_page, true)) {
              rt.fast_open = true;
              continue;
            }
          } else if (rt.cached_index_info.has_value() &&
                     writer_->TryOpenWriteRootFast(root_page, false)) {
            rt.fast_open = true;
            continue;
          }
        }
        const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
        program_counter_ = next_pc;
        auto res = Execute(next_pc - 1U, op);
        pc = instructions + program_counter_;
        if (!res.has_value()) {
          return fail_step(std::move(res.error()));
        }
        continue;
      }
      case InstructionKind::CloseWrite: {
        const auto& op = InstructionGet<CloseWriteCursorInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        rt.fast_open = false;
        if (rt.index_refill.has_value()) {
          rt.index_refill.reset();
        }
        if (rt.table.has_value()) {
          rt.table.reset();
        }
        if (rt.index.has_value()) {
          rt.index.reset();
        }
        continue;
      }
      case InstructionKind::BuildTableRecord: {
        const auto& op = InstructionGet<BuildTableRecordInstruction>(instruction);
        const auto status = vm_detail::TryBuildSmallTableRecord(
            program_->write_cursor(op.cursor), regs + op.first_value.value(), op.affinity_mode,
            allow_format4_ints, limits_.maximum_value_bytes, record_build_buffer_,
            regs[op.output.value()]);
        if (status == vm_detail::FastBuildRecordStatus::Built) [[likely]] {
          continue;
        }
        if (status == vm_detail::FastBuildRecordStatus::NotNullViolation) {
          return fail_step(VmError(ErrorCode::Constraint, "NOT NULL constraint failed"));
        }
        if (status == vm_detail::FastBuildRecordStatus::TooLarge) {
          return fail_step(VmError(ErrorCode::TooLarge, "encoded record exceeds value limit"));
        }
        const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
        program_counter_ = next_pc;
        auto res = Execute(next_pc - 1U, op);
        pc = instructions + program_counter_;
        if (!res.has_value()) {
          return fail_step(std::move(res.error()));
        }
        continue;
      }
      case InstructionKind::InsertTable: {
        const auto& op = InstructionGet<InsertTableInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        const SqlValue& rid_reg = regs[op.rowid.value()];
        const SqlValue& rec_reg = regs[op.record.value()];
        if (rid_reg.type() == SqlValueType::Integer && rec_reg.type() == SqlValueType::Blob) {
          const std::int64_t rid_val = SqlValueAccess::Integer(rid_reg);
          const ByteView rec_val = SqlValueAccess::Blob(rec_reg);
          const WriteCursorDescriptor& desc = program_->write_cursor(op.cursor);
          const bool inserted_fast =
              (rt.fast_open && writer_ != nullptr &&
               writer_->TryInsertTableRightmostFast(PageNumber(desc.root_page.value()), rid_val,
                                                    rec_val)) ||
              (rt.table.has_value() && rt.table->TryInsertRightmostFast(rid_val, rec_val));
          if (inserted_fast) {
            ++column_write_counter_;
            if (program_->mutation_result().publishes_changes) {
              if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
                return fail_step(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
              }
              ++change_count_;
            }
            if (program_->mutation_result().publishes_last_insert_rowid) {
              last_insert_rowid_event_ = rid_val;
            }
            if (desc.emits_update_hook) {
              NotifyUpdateHook(18, rid_val);
            }
            fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
            SyncExternalCursorInvalidation();
            continue;
          }
        }
        const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
        program_counter_ = next_pc;
        auto res = Execute(next_pc - 1U, op);
        pc = instructions + program_counter_;
        if (!res.has_value()) {
          return fail_step(std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        continue;
      }
      case InstructionKind::ClearRowIdList: {
        rowid_list_.clear();
        rowid_list_index_ = 0U;
        rowid_list_positioned_ = false;
        continue;
      }
      case InstructionKind::AppendRowIdList: {
        const auto& op = InstructionGet<AppendRowIdListInstruction>(instruction);
        const SqlValue& v = regs[op.input.value()];
        if (v.type() == SqlValueType::Integer &&
            rowid_list_.size() < limits_.maximum_value_bytes / sizeof(std::int64_t)) {
          rowid_list_.push_back(SqlValueAccess::Integer(v));
          continue;
        }
        break;
      }
      case InstructionKind::RewindRowIdList: {
        const auto& op = InstructionGet<RewindRowIdListInstruction>(instruction);
        if (rowid_list_.empty()) {
          pc = instructions + op.empty_target.value();
          continue;
        }
        rowid_list_index_ = 0U;
        rowid_list_positioned_ = true;
        SqlValueAccess::SetInteger(regs[op.output.value()], rowid_list_.front());
        continue;
      }
      case InstructionKind::NextRowIdList: {
        const auto& op = InstructionGet<NextRowIdListInstruction>(instruction);
        ++rowid_list_index_;
        if (rowid_list_index_ >= rowid_list_.size()) {
          rowid_list_positioned_ = false;
          continue;
        }
        SqlValueAccess::SetInteger(regs[op.output.value()], rowid_list_[rowid_list_index_]);
        pc = instructions + op.next_target.value();
        continue;
      }
      case InstructionKind::CheckRowIdExists: {
        const auto& op = InstructionGet<CheckRowIdExistsInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        const SqlValue& rid_reg = regs[op.rowid.value()];
        if (((rt.fast_open && writer_ != nullptr) || rt.table.has_value()) &&
            rid_reg.type() == SqlValueType::Integer) {
          const std::int64_t rid = SqlValueAccess::Integer(rid_reg);
          if (op.ignored_rowid.has_value()) {
            const SqlValue& ign_reg = regs[op.ignored_rowid->value()];
            if (ign_reg.type() != SqlValueType::Integer) {
              break;
            }
            if (rid == SqlValueAccess::Integer(ign_reg)) {
              pc = instructions + op.not_found_target.value();
              continue;
            }
          }
          const WriteCursorDescriptor& desc = program_->write_cursor(op.cursor);
          const PageNumber root_page(desc.root_page.value());
          bool found = false;
          TableLeafHint found_hint{};
          const bool ok =
              (rt.fast_open && writer_ != nullptr)
                  ? writer_->TryContainsTableRowIdFast(root_page, rid, found, &found_hint)
                  : (rt.table.has_value() &&
                     rt.table->TryContainsRowIdFast(rid, found, &found_hint));
          if (ok) {
            if (!found) {
              pc = instructions + op.not_found_target.value();
            } else if (desc.database_index == 0U) {
              RecordTableLeafHint(root_page, found_hint, rid);
            }
            continue;
          }
        }
        break;
      }
      case InstructionKind::CheckUniqueIndex: {
        const auto& op = InstructionGet<CheckUniqueIndexInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        if ((rt.fast_open && writer_ != nullptr && rt.cached_index_info.has_value()) ||
            rt.index.has_value()) {
          const std::span<const SqlValue> key{regs + op.first_key.value(), op.key_count};
          if (std::ranges::any_of(
                  key, [](const SqlValue& v) noexcept { return v.type() == SqlValueType::Null; })) {
            continue;
          }
          std::optional<std::int64_t> matched;
          const bool ok =
              (rt.fast_open && writer_ != nullptr && rt.cached_index_info.has_value())
                  ? writer_->TryFindIndexPrefixRowIdFast(
                        PageNumber(program_->write_cursor(op.cursor).root_page.value()), key,
                        *rt.cached_index_info, matched)
                  : (rt.index.has_value() && rt.index->TryFindPrefixRowIdFast(key, matched));
          if (ok) {
            if (!matched.has_value()) {
              continue;
            }
            if (op.ignored_rowid.has_value()) {
              const SqlValue& ign_reg = regs[op.ignored_rowid->value()];
              if (ign_reg.type() != SqlValueType::Integer) {
                break;
              }
              if (*matched == SqlValueAccess::Integer(ign_reg)) {
                continue;
              }
            }
            return fail_step(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
          }
        }
        break;
      }
      case InstructionKind::FindUniqueIndexConflict: {
        const auto& op = InstructionGet<FindUniqueIndexConflictInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        if ((rt.fast_open && writer_ != nullptr && rt.cached_index_info.has_value()) ||
            rt.index.has_value()) {
          const WriteCursorDescriptor& desc = program_->write_cursor(op.cursor);
          const std::uint32_t key_count = desc.key_term_count;
          const std::span<const SqlValue> key{regs + op.first_key.value(), key_count};
          if (std::ranges::any_of(
                  key, [](const SqlValue& v) noexcept { return v.type() == SqlValueType::Null; })) {
            pc = instructions + op.no_conflict_target.value();
            continue;
          }
          std::optional<std::int64_t> matched;
          const bool ok =
              (rt.fast_open && writer_ != nullptr && rt.cached_index_info.has_value())
                  ? writer_->TryFindIndexPrefixRowIdFast(PageNumber(desc.root_page.value()), key,
                                                         *rt.cached_index_info, matched)
                  : (rt.index.has_value() && rt.index->TryFindPrefixRowIdFast(key, matched));
          if (ok) {
            if (!matched.has_value()) {
              pc = instructions + op.no_conflict_target.value();
              continue;
            }
            if (op.ignored_rowid.has_value()) {
              const SqlValue& ign_reg = regs[op.ignored_rowid->value()];
              if (ign_reg.type() != SqlValueType::Integer) {
                break;
              }
              if (*matched == SqlValueAccess::Integer(ign_reg)) {
                pc = instructions + op.no_conflict_target.value();
                continue;
              }
            }
            SqlValueAccess::SetInteger(regs[op.conflict_rowid_output.value()], *matched);
            continue;
          }
        }
        break;
      }
      case InstructionKind::InsertIndex: {
        const auto& op = InstructionGet<InsertIndexInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        if ((rt.fast_open && writer_ != nullptr && rt.cached_index_info.has_value()) ||
            rt.index.has_value()) {
          const WriteCursorDescriptor& desc = program_->write_cursor(op.cursor);
          const std::span<const SqlValue> values{regs + op.first_value.value(), op.value_count};
          const std::optional<std::size_t> unique_key_count =
              desc.unique ? std::optional<std::size_t>{desc.key_term_count} : std::nullopt;
          const auto fast =
              (rt.fast_open && writer_ != nullptr && rt.cached_index_info.has_value())
                  ? writer_->TryInsertIndexFast(PageNumber(desc.root_page.value()), values,
                                                *rt.cached_index_info, unique_key_count)
                  : (rt.index.has_value() ? rt.index->TryInsertFast(values, unique_key_count)
                                          : IndexFastMutationStatus::Fallback);
          if (fast == IndexFastMutationStatus::Done) {
            fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
            SyncExternalCursorInvalidation();
            continue;
          }
          if (fast == IndexFastMutationStatus::Duplicate) {
            return fail_step(VmError(ErrorCode::Constraint, "UNIQUE constraint failed"));
          }
        }
        break;
      }
      case InstructionKind::DeleteIndex: {
        const auto& op = InstructionGet<DeleteIndexInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        if ((rt.fast_open && writer_ != nullptr && rt.cached_index_info.has_value()) ||
            rt.index.has_value()) {
          const std::span<const SqlValue> values{regs + op.first_value.value(), op.value_count};
          const auto fast =
              (rt.fast_open && writer_ != nullptr && rt.cached_index_info.has_value())
                  ? writer_->TryDeleteIndexFast(
                        PageNumber(program_->write_cursor(op.cursor).root_page.value()), values,
                        *rt.cached_index_info)
                  : (rt.index.has_value() ? rt.index->TryDeleteFast(values)
                                          : IndexFastMutationStatus::Fallback);
          if (fast == IndexFastMutationStatus::Done) {
            fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
            SyncExternalCursorInvalidation();
            continue;
          }
          if (fast == IndexFastMutationStatus::NotFound) {
            return fail_step(VmError(ErrorCode::Corruption, "old index key does not exist"));
          }
        }
        break;
      }
      case InstructionKind::DeleteTable: {
        const auto& op = InstructionGet<DeleteTableInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        const SqlValue& rid_reg = regs[op.rowid.value()];
        if (((rt.fast_open && writer_ != nullptr) || rt.table.has_value()) &&
            rid_reg.type() == SqlValueType::Integer) {
          const WriteCursorDescriptor& desc = program_->write_cursor(op.cursor);
          const PageNumber root_page(desc.root_page.value());
          const std::int64_t rid = SqlValueAccess::Integer(rid_reg);
          const std::optional<TableLeafHint> leaf_hint =
              desc.database_index == 0U ? TryMatchTableLeafHint(root_page, rid) : std::nullopt;
          bool deleted = false;
          const bool ok =
              (rt.fast_open && writer_ != nullptr)
                  ? writer_->TryDeleteTableFast(root_page, rid, deleted, leaf_hint)
                  : (rt.table.has_value() && rt.table->TryDeleteFast(rid, deleted, leaf_hint));
          if (ok) {
            if (deleted) {
              ++column_write_counter_;
              if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
                return fail_step(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
              }
              ++change_count_;
              if (desc.emits_update_hook) {
                NotifyUpdateHook(9, rid);
              }
              fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
              SyncExternalCursorInvalidation();
            }
            continue;
          }
        }
        break;
      }
      case InstructionKind::UpdateTable: {
        const auto& op = InstructionGet<UpdateTableInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        const SqlValue& old_reg = regs[op.old_rowid.value()];
        const SqlValue& new_reg = regs[op.new_rowid.value()];
        const SqlValue& rec_reg = regs[op.record.value()];
        if (((rt.fast_open && writer_ != nullptr) || rt.table.has_value()) &&
            old_reg.type() == SqlValueType::Integer && new_reg.type() == SqlValueType::Integer &&
            rec_reg.type() == SqlValueType::Blob) {
          const std::int64_t old_id = SqlValueAccess::Integer(old_reg);
          if (SqlValueAccess::Integer(new_reg) == old_id) {
            const WriteCursorDescriptor& desc = program_->write_cursor(op.cursor);
            const PageNumber root_page(desc.root_page.value());
            const std::optional<TableLeafHint> leaf_hint =
                desc.database_index == 0U ? TryMatchTableLeafHint(root_page, old_id) : std::nullopt;
            const ByteView rec_val = SqlValueAccess::Blob(rec_reg);
            const bool ok =
                (rt.fast_open && writer_ != nullptr)
                    ? writer_->TryUpdateTableInPlaceFast(root_page, old_id, rec_val, leaf_hint)
                    : (rt.table.has_value() &&
                       rt.table->TryUpdateExistingInPlaceFast(old_id, rec_val, leaf_hint));
            if (ok) {
              ++column_write_counter_;
              if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
                return fail_step(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
              }
              ++change_count_;
              if (desc.emits_update_hook) {
                NotifyUpdateHook(23, old_id);
              }
              fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
              SyncExternalCursorInvalidation();
              continue;
            }
          }
        }
        const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
        program_counter_ = next_pc;
        auto res = Execute(next_pc - 1U, op);
        pc = instructions + program_counter_;
        if (!res.has_value()) {
          return fail_step(std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        continue;
      }
      case InstructionKind::UpdateCurrentTable: {
        const auto& op = InstructionGet<UpdateCurrentTableInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        const SqlValue& rec_reg = regs[op.record.value()];
        if (rec_reg.type() == SqlValueType::Blob &&
            (update_hook_ == nullptr || update_hook_->callback == nullptr)) {
          if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage);
              mut != nullptr && mut->TryReplaceCurrentFast(SqlValueAccess::Blob(rec_reg))) {
            rt.ClearRecordCache();
            ++column_write_counter_;
            if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
              return fail_step(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
            }
            ++change_count_;
            fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
            SyncExternalCursorInvalidation();
            continue;
          }
        }
        break;
      }
      case InstructionKind::DeleteCurrentTable: {
        const auto& op = InstructionGet<DeleteCurrentTableInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        if (update_hook_ == nullptr || update_hook_->callback == nullptr) {
          if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage); mut != nullptr) {
            bool has_next = false;
            if (mut->TryDeleteAndNextFast(has_next)) {
              rt.ClearRecordCache();
              ++column_write_counter_;
              if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
                return fail_step(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
              }
              ++change_count_;
              fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
              SyncExternalCursorInvalidation();
              if (!has_next) {
                pc = instructions + op.exhausted_target.value();
              }
              continue;
            }
          }
        }
        break;
      }
      case InstructionKind::InsertSorterIndex: {
        const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
        program_counter_ = next_pc;
        auto res = Execute(next_pc - 1U, InstructionGet<InsertSorterIndexInstruction>(instruction));
        pc = instructions + program_counter_;
        if (!res.has_value()) {
          return fail_step(std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        SyncExternalCursorInvalidation();
        continue;
      }
      case InstructionKind::ResultRow: {
        const auto& op = InstructionGet<ResultRowInstruction>(instruction);
        program_counter_ = static_cast<std::uint32_t>(pc - instructions);
        flush_counters();
        column_cache_counter_ = (column_cache_counter_ + 2U) | 1U;
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        has_last_table_leaf_hint_ = false;
        row_first_ = op.first.value();
        row_count_ = op.count;
        state_ = VmState::Row;
        step_out = VmStep::Row;
        return true;
      }
      case InstructionKind::Halt:
        program_counter_ = static_cast<std::uint32_t>(pc - instructions);
        flush_counters();
        ClearExecution();
        state_ = VmState::Done;
        step_out = VmStep::Done;
        return true;
      default:
        break;
    }

    const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
    program_counter_ = next_pc;
    DispatchResult result = Dispatch(next_pc - 1U, instruction);
    pc = instructions + program_counter_;
    if (!result.has_value()) {
      return fail_step(std::move(result.error()));
    }
    if (!IsPureValueInstruction(kind)) {
      if ((kind != InstructionKind::ReadField && kind != InstructionKind::ReadRowId) ||
          (!cursors_.empty() && cursors_[0].peek_single_row_active)) {
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
      }
      SyncExternalCursorInvalidation();
    }
    if (result->has_value()) {
      flush_counters();
      step_out = **result;
      return true;
    }
    if ((kind == InstructionKind::Next || kind == InstructionKind::Previous) &&
        program_counter_ < next_pc && !fast_ops_attempted_ && ++fast_ops_loop_ticks_ >= 64U &&
        !has_progress &&
        limits_.maximum_instructions_per_step == std::numeric_limits<std::uint64_t>::max()) {
      if (!TryBuildFastOpsSafe()) {
        flush_counters();
        return FailFast(Error::OutOfMemory());
      }
      if (!fast_ops_.ops.empty()) {
        flush_counters();
        return TryRunFastOps(step_out);
      }
    }
  }
}

DispatchResult Vm::Impl::Dispatch(std::uint32_t address, const Instruction& instruction) {
  return DispatchInstruction(
      instruction, [this, address](const auto& operation) { return Execute(address, operation); });
}

}  // namespace modern_sqlite
