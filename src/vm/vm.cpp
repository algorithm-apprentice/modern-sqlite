#include <chrono>
#include <cstdio>

#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::ApplyRealStorageAffinity;
using vm_detail::BitwiseAnd;
using vm_detail::BitwiseNot;
using vm_detail::BitwiseOr;
using vm_detail::ColumnFunctionConsumer;
using vm_detail::ConcatenationBytes;
using vm_detail::DispatchResult;
using vm_detail::EqualAsciiCaseInsensitive;
using vm_detail::LogicalBinary;
using vm_detail::LosslessRowId;
using vm_detail::NumericAsDouble;
using vm_detail::NumericAsInteger;
using vm_detail::ResolvedCall;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::ShiftArguments;
using vm_detail::ShiftInteger;
using vm_detail::TruthValue;
using vm_detail::ValueByteSize;
using vm_detail::VmError;
}  // namespace

Vm::Impl::Impl(const BytecodeProgram& program, VmEnvironment environment, VmLimits limits)
    : program_(&program),
      functions_(environment.functions_),
      available_collations_(environment.collations_),
      virtual_tables_(environment.virtual_tables_),
      limits_(limits),
      registers_(program.register_count()),
      parameters_(program.parameter_count()),
      cursors_(program.cursors().size()),
      write_cursors_(program.write_cursors().size()),
      sorters_(program.sorters().size()),
      top_ns_(program.top_ns().size()),
      relations_(program.relations().size()),
      aggregates_(program.aggregates().size()),
      windows_(program.windows().size()),
      record_comparison_columns_(program.record_comparisons().size()),
      coroutines_(program.coroutines().size()),
      once_epochs_(program.once_site_count()),
      resolved_collations_(program.symbols().size(), nullptr) {}
Vm::Impl::~Impl() { ClearExecution(); }
Status Vm::Impl::AttachExecutionContext(VmExecutionContext context) {
  if (state_ != VmState::Ready || pager_ != nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "execution context can only attach to a detached ready VM"));
  }
  if (context.pager_ == nullptr) {
    return std::unexpected(VmError(ErrorCode::Misuse, "VM execution context is incomplete"));
  }
  if (context.temporary_storage_ != nullptr &&
      !context.temporary_storage_->attached_to(*context.pager_)) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "temporary storage factory does not match the VM pager"));
  }
  if (program_->transaction_access() == ProgramTransactionAccess::Write &&
      context.writer_ == nullptr) {
    bool has_extra_writer = false;
    for (const VmAttachedDatabase& extra : context.extra_databases_) {
      if (extra.writer != nullptr) {
        has_extra_writer = true;
        break;
      }
    }
    if (!has_extra_writer) {
      return std::unexpected(
          VmError(ErrorCode::Misuse, "write bytecode requires a transaction writer"));
    }
  }
  const SchemaVersionRequirement expected = program_->schema_version();
  bool schema_fast_ok = false;
  if (context.catalog_generation_.has_value() &&
      *context.catalog_generation_ == expected.generation &&
      context.pager_->in_read_transaction()) {
    const DatabaseHeader* header = context.pager_->header();
    const std::uint32_t cookie = header == nullptr ? 0U : header->schema_cookie();
    const std::uint32_t fmt = header == nullptr ? 0U : header->schema_format();
    const std::uint32_t enc = header == nullptr ? 0U : header->text_encoding();
    if (cookie == expected.schema_cookie && fmt == 4U && enc == 1U) {
      schema_expired_ = false;
      record_options_.schema_format = DatabaseSchemaFormat::Four;
      schema_fast_ok = true;
    }
  }
  if (!schema_fast_ok) {
    Status schema = ValidateSchema(*context.pager_, context.catalog_generation_);
    if (!schema.has_value()) {
      return schema;
    }
  }
  database_ = context.database_;
  pager_ = context.pager_;
  catalog_generation_ = context.catalog_generation_;
  writer_ = context.writer_;
  temporary_storage_ = context.temporary_storage_;
  interrupt_flag_ = context.interrupt_flag_;
  progress_handler_ = context.progress_handler_;
  update_hook_ = context.update_hook_;
  progress_op_accum_ = 0U;
  extra_databases_.assign(context.extra_databases_.begin(), context.extra_databases_.end());
  attached_data_version_ = program_->requires_database_snapshot()
                               ? std::optional<std::uint64_t>{pager_->data_version()}
                               : std::nullopt;
  return {};
}
Status Vm::Impl::DetachExecutionContext() {
  if (pager_ == nullptr) {
    return std::unexpected(VmError(ErrorCode::Misuse, "VM execution context is not attached"));
  }
  if (state_ == VmState::Row || state_ == VmState::Running) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "cannot detach an executing or row-suspended VM"));
  }
  ClearExecution();
  pager_ = nullptr;
  database_ = nullptr;
  catalog_generation_.reset();
  writer_ = nullptr;
  temporary_storage_ = nullptr;
  interrupt_flag_ = nullptr;
  progress_handler_ = nullptr;
  update_hook_ = nullptr;
  progress_op_accum_ = 0U;
  extra_databases_.clear();
  attached_data_version_.reset();
  return {};
}
Status Vm::Impl::BindInt64(ParameterId parameter, std::int64_t value) {
  if (state_ != VmState::Ready) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "parameters can only be bound while the VM is ready"));
  }
  if (parameter.value() >= parameters_.size()) {
    return std::unexpected(VmError(ErrorCode::OutOfRange, "parameter ID is out of range"));
  }
  SqlValueAccess::SetInteger(parameters_[parameter.value()], value);
  return {};
}
Status Vm::Impl::Bind(ParameterId parameter, const SqlValue& value) {
  if (state_ != VmState::Ready) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "parameters can only be bound while the VM is ready"));
  }
  if (parameter.value() >= parameters_.size()) {
    return std::unexpected(VmError(ErrorCode::OutOfRange, "parameter ID is out of range"));
  }
  if (const auto iv = value.integer_value(); iv.has_value()) {
    SqlValueAccess::SetInteger(parameters_[parameter.value()], *iv);
    return {};
  }
  if (value.type() == SqlValueType::Null) {
    SqlValueAccess::SetNull(parameters_[parameter.value()]);
    return {};
  }
  if (const auto rv = value.real_value(); rv.has_value()) {
    SqlValueAccess::SetReal(parameters_[parameter.value()], *rv);
    return {};
  }
  if (ValueByteSize(value) > limits_.maximum_value_bytes) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "bound value exceeds the VM value limit"));
  }
  SqlValue replacement = value.Clone();
  parameters_[parameter.value()] = std::move(replacement);
  return {};
}
Status Vm::Impl::TransferBindingsFrom(Impl& source) {
  if (this == &source) {
    return std::unexpected(VmError(ErrorCode::Misuse, "binding owners must be distinct"));
  }
  if (state_ != VmState::Ready || source.state_ != VmState::Ready || pager_ != nullptr ||
      source.pager_ != nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "binding transfer requires detached ready VMs"));
  }
  if (parameters_.size() != source.parameters_.size()) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "binding transfer requires equal parameter counts"));
  }
  for (const SqlValue& value : source.parameters_) {
    if (ValueByteSize(value) > limits_.maximum_value_bytes) {
      return std::unexpected(
          VmError(ErrorCode::TooLarge, "transferred binding exceeds the VM value limit"));
    }
  }
  for (std::size_t index = 0; index < parameters_.size(); ++index) {
    parameters_[index] = std::move(source.parameters_[index]);
  }
  return {};
}
Status Vm::Impl::ClearBindings() {
  if (state_ != VmState::Ready) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "parameter bindings can only be cleared while the VM is ready"));
  }
  for (SqlValue& parameter : parameters_) {
    parameter = {};
  }
  return {};
}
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
  }

  std::uint64_t step_instruction_count = 0;
  if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_acquire)) {
    return FailFast(VmError(ErrorCode::Interrupted, "VM execution was interrupted"));
  }
  if (!first_step && fast_stream_.kind != vm_detail::FastStreamKind::None) {
    if (fast_stream_.kind == vm_detail::FastStreamKind::SingleRowDone) {
      const std::uint32_t first = fast_stream_.single_row_first;
      const std::uint8_t count = fast_stream_.single_row_count;
      for (std::uint8_t i = 0U; i < count; ++i) {
        SqlValueAccess::ClearForReuse(registers_[first + i]);
      }
      fast_stream_.kind = vm_detail::FastStreamKind::None;
      fast_stream_.single_row_first = 0U;
      fast_stream_.single_row_count = 0U;
      execution_data_version_.reset();
      execution_dirty_ = false;
      state_ = VmState::Done;
      step_out = VmStep::Done;
      return true;
    }
    auto streamed = TryStepFastStream();
    if (!streamed.has_value()) {
      return FailFast(std::move(streamed.error()));
    }
    if (streamed->has_value()) {
      step_out = **streamed;
      return true;
    }
  }
  const bool has_progress = progress_handler_ != nullptr &&
                            progress_handler_->callback != nullptr &&
                            progress_handler_->interval > 0U;
  if (first_step && !has_progress &&
      limits_.maximum_instructions_per_step == std::numeric_limits<std::uint64_t>::max()) {
    if (fast_kernels_.kind == vm_detail::FastKernelKind::PeekTablePointLookup ||
        fast_kernels_.kind == vm_detail::FastKernelKind::PeekIndexPointLookup) {
      if (TryRunZeroPinPointLookupFast(step_out)) {
        return true;
      }
      if (pending_fast_error_.has_value()) {
        return false;
      }
    }
    if (fast_kernels_.kind == vm_detail::FastKernelKind::PeekCompositeIndexRangeAgg) {
      if (TryRunZeroPinCompositeRangeAggFast(step_out)) {
        return true;
      }
      if (pending_fast_error_.has_value()) {
        return false;
      }
    }
    if ((fast_kernels_.kind == vm_detail::FastKernelKind::FastTablePointInsert ||
         fast_kernels_.kind == vm_detail::FastKernelKind::FastTablePointUpdate) &&
        TryRunZeroPinPointMutationFast(step_out)) {
      return true;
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
      std::is_same_v<std::variant_alternative_t<static_cast<std::size_t>(InstructionKind::Binary),
                                                Instruction>,
                     BinaryInstruction>);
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
  const Instruction* fast_entry_ptr =
      (!has_progress && max_instructions == std::numeric_limits<std::uint64_t>::max() &&
       fast_kernels_.entry_pc != vm_detail::kNoFastPc &&
       fast_kernels_.kind != vm_detail::FastKernelKind::PeekTablePointLookup &&
       fast_kernels_.kind != vm_detail::FastKernelKind::PeekIndexPointLookup &&
       fast_kernels_.kind != vm_detail::FastKernelKind::PeekCompositeIndexRangeAgg &&
       fast_kernels_.kind != vm_detail::FastKernelKind::FastTablePointInsert &&
       fast_kernels_.kind != vm_detail::FastKernelKind::FastTablePointUpdate)
          ? (instructions + fast_kernels_.entry_pc)
          : nullptr;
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
    if (pc == fast_entry_ptr) [[unlikely]] {
      auto kernel_res = TryRunFastKernel(step_instruction_count);
      if (!kernel_res.has_value()) {
        return fail_step(std::move(kernel_res.error()));
      }
      if (kernel_res->kind == FastKernelOutcome::Kind::ReturnStep) {
        flush_counters();
        step_out = kernel_res->step;
        return true;
      }
      if (kernel_res->kind == FastKernelOutcome::Kind::JumpToPc) {
        pc = instructions + kernel_res->next_pc;
        continue;
      }
      if (kernel_res->disable_fast_entry) {
        fast_entry_ptr = nullptr;
      }
    }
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
      }
      check_limit = (max_instructions - step_instruction_count > check_stride)
                        ? (step_instruction_count + check_stride)
                        : max_instructions;
    }
    ++step_instruction_count;

    const Instruction& instruction = *pc++;

    const auto kind = static_cast<InstructionKind>(instruction.index());
    switch (kind) {
      case InstructionKind::Jump:
        pc = instructions + std::get<JumpInstruction>(instruction).target.value();
        continue;
      case InstructionKind::JumpIf: {
        const auto& op = std::get<JumpIfInstruction>(instruction);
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
        const auto& op = std::get<LoadConstantInstruction>(instruction);
        SqlValueAccess::BorrowStable(regs[op.output.value()], program_->constant(op.constant));
        continue;
      }
      case InstructionKind::LoadParameter: {
        const auto& op = std::get<LoadParameterInstruction>(instruction);
        SqlValueAccess::BorrowStable(regs[op.output.value()], parameters_[op.parameter.value()]);
        continue;
      }
      case InstructionKind::Copy: {
        const auto& op = std::get<CopyInstruction>(instruction);
        const SqlValue& src = regs[op.input.value()];
        const SqlValueType type = src.type();
        if (type == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.output.value()], SqlValueAccess::Integer(src));
          continue;
        }
        if (type == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.output.value()]);
          continue;
        }
        if (type == SqlValueType::Real) {
          SqlValueAccess::SetReal(regs[op.output.value()], SqlValueAccess::Real(src));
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
        const auto& op = std::get<MoveInstruction>(instruction);
        MoveRegisters(op.first_input, op.first_output, op.count);
        continue;
      }
      case InstructionKind::Compare: {
        const auto& op = std::get<CompareInstruction>(instruction);
        const SqlValue& lhs = regs[op.left.value()];
        const SqlValue& rhs = regs[op.right.value()];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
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
        break;
      }
      case InstructionKind::Binary: {
        const auto& op = std::get<BinaryInstruction>(instruction);
        const SqlValue& lhs = regs[op.left.value()];
        const SqlValue& rhs = regs[op.right.value()];
        if (lhs.type() == SqlValueType::Integer && rhs.type() == SqlValueType::Integer) {
          const std::int64_t lv = SqlValueAccess::Integer(lhs);
          const std::int64_t rv = SqlValueAccess::Integer(rhs);
          if (op.operation == BinaryOperation::Add) {
            if (const auto r = CheckedAdd(lv, rv); r.has_value()) {
              SqlValueAccess::SetInteger(regs[op.output.value()], *r);
              continue;
            }
          } else if (op.operation == BinaryOperation::Subtract) {
            if (const auto r = CheckedSubtract(lv, rv); r.has_value()) {
              SqlValueAccess::SetInteger(regs[op.output.value()], *r);
              continue;
            }
          } else if (op.operation == BinaryOperation::Multiply) {
            if (const auto r = CheckedMultiply(lv, rv); r.has_value()) {
              SqlValueAccess::SetInteger(regs[op.output.value()], *r);
              continue;
            }
          } else if (op.operation == BinaryOperation::BitwiseAnd) {
            SqlValueAccess::SetInteger(regs[op.output.value()], BitwiseAnd(lv, rv));
            continue;
          } else if (op.operation == BinaryOperation::BitwiseOr) {
            SqlValueAccess::SetInteger(regs[op.output.value()], BitwiseOr(lv, rv));
            continue;
          } else if (op.operation == BinaryOperation::ShiftLeft) {
            SqlValueAccess::SetInteger(
                regs[op.output.value()],
                ShiftInteger(ShiftArguments{.value = lv, .count = rv}, true));
            continue;
          } else if (op.operation == BinaryOperation::ShiftRight) {
            SqlValueAccess::SetInteger(
                regs[op.output.value()],
                ShiftInteger(ShiftArguments{.value = lv, .count = rv}, false));
            continue;
          }
        }
        break;
      }
      case InstructionKind::OpenRead: {
        const auto& op = std::get<OpenReadCursorInstruction>(instruction);
        const ReadCursorDescriptor& desc = program_->cursor(op.cursor);
        if (desc.database_index == 0U && desc.storage == CursorStorageKind::RowIdTable) {
          RuntimeCursor& rt = cursors_[op.cursor.value()];
          if (rt.reusable_table_cursor.has_value()) {
            rt.row_state = RuntimeCursor::RowState::Ordinary;
            rt.row_bytes = {};
            rt.column_cache_status = 0;
            rt.fast_row_counter = 0;
            rt.has_fast_local_row = false;
            rt.has_fast_rowid = false;
            rt.fast_columns_ready = false;
            if (rt.column_cache.bytes != nullptr) {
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
            if (rt.column_cache.bytes != nullptr) {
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
        const auto& op = std::get<CloseCursorInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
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
        const auto& op = std::get<NullRowInstruction>(instruction);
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
        const auto& op = std::get<SeekRowIdInstruction>(instruction);
        const SqlValue& key = regs[op.key.value()];
        RuntimeCursor& rt = cursors_[op.cursor.value()];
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
              rt.row_bytes = seek_res.local_payload;
              rt.fast_rowid = seek_res.rowid;
              rt.column_cache_status = 0;
              rt.fast_row_counter = fast_row_epoch_;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = true;
              rt.fast_columns_ready = false;
              if (!write_cursors_.empty() && seek_res.leaf_page.value() != 0U &&
                  pager_ != nullptr) {
                last_table_root_ = PageNumber(program_->cursor(op.cursor).root_page.value());
                last_table_leaf_ = seek_res.leaf_page;
                last_table_cell_index_ = seek_res.cell_index;
                last_table_rowid_ = seek_res.rowid;
                last_table_write_counter_ = column_write_counter_;
                last_table_data_version_ = pager_->data_version();
                has_last_table_leaf_hint_ = true;
              }
            }
            continue;
          }
        }
        break;
      }
      case InstructionKind::SeekTableRowId: {
        const auto& op = std::get<SeekTableRowIdInstruction>(instruction);
        const SqlValue& key = regs[op.key.value()];
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        if (key.type() == SqlValueType::Integer) {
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
        const auto& op = std::get<SeekIndexInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        auto& idx = rt.VerifiedStorage<IndexBtreeCursor>();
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
        const auto& op = std::get<CheckIndexRangeInstruction>(instruction);
        RuntimeCursor& rt = cursors_[op.cursor.value()];
        if (rt.row_state == RuntimeCursor::RowState::Ordinary) {
          auto& idx = rt.VerifiedStorage<IndexBtreeCursor>();
          assert(idx.valid());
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
                  bool ended = false;
                  switch (op.mode) {
                    case IndexRangeEndMode::Inclusive:
                      ended = cmp > 0;
                      break;
                    case IndexRangeEndMode::Exclusive:
                      ended = cmp >= 0;
                      break;
                    case IndexRangeEndMode::ReverseInclusive:
                      ended = cmp < 0;
                      break;
                    case IndexRangeEndMode::ReverseExclusive:
                      ended = cmp <= 0;
                      break;
                    default:
                      assert(false && "BytecodeProgram::Build validates IndexRangeEndMode");
                      std::unreachable();
                  }
                  if (ended) {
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
          bool ended = false;
          switch (op.mode) {
            case IndexRangeEndMode::Inclusive:
              ended = *comparison == std::weak_ordering::greater;
              break;
            case IndexRangeEndMode::Exclusive:
              ended = *comparison != std::weak_ordering::less;
              break;
            case IndexRangeEndMode::ReverseInclusive:
              ended = *comparison == std::weak_ordering::less;
              break;
            case IndexRangeEndMode::ReverseExclusive:
              ended = *comparison != std::weak_ordering::greater;
              break;
            default:
              assert(false && "BytecodeProgram::Build validates IndexRangeEndMode");
              std::unreachable();
          }
          if (ended) {
            pc = instructions + op.end_target.value();
          }
          continue;
        }
        break;
      }
      case InstructionKind::Next: {
        const auto& op = std::get<NextInstruction>(instruction);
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
              continue;
            }
          }
        }
        break;
      }
      case InstructionKind::ReadField: {
        const auto& op = std::get<ReadFieldInstruction>(instruction);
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
                rt.columns.Invalidate();
                rt.row_bytes = local;
                rt.fast_rowid = rid;
                rt.column_cache_status = 0;
                rt.fast_row_counter = fast_row_epoch_;
                rt.has_fast_local_row = true;
                rt.has_fast_rowid = true;
                rt.fast_columns_ready = false;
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
        const auto& op = std::get<ReadRowIdInstruction>(instruction);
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
              rt.columns.Invalidate();
              rt.row_bytes = local;
              rt.fast_rowid = rid;
              rt.column_cache_status = 0;
              rt.fast_row_counter = fast_row_epoch_;
              rt.has_fast_local_row = true;
              rt.has_fast_rowid = true;
              rt.fast_columns_ready = false;
              SqlValueAccess::SetInteger(regs[op.output.value()], rid);
              continue;
            }
          }
        }
        break;
      }
      case InstructionKind::StepAggregate: {
        const auto& op = std::get<StepAggregateInstruction>(instruction);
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
        const auto& op = std::get<CheckTopNInstruction>(instruction);
        BoundedTopN& rt = vm_detail::VerifiedOpen(top_ns_[op.top_n.value()]);
        const std::span<const SqlValue> key{regs + op.first_key.value(), op.key_count};
        auto checked = rt.CheckCandidateValues(key);
        if (!checked.has_value()) {
          return fail_step(std::move(checked.error()));
        }
        if (*checked == TopNCheckResult::Rejected) {
          pc = instructions + op.rejected_target.value();
        }
        continue;
      }
      case InstructionKind::InsertSorter: {
        const auto& op = std::get<InsertSorterInstruction>(instruction);
        RecordSorter& rt = vm_detail::VerifiedOpen(sorters_[op.sorter.value()]);
        const std::span<const SqlValue> vals{regs + op.first_value.value(), op.value_count};
        auto inserted = rt.Insert(vals);
        if (!inserted.has_value()) {
          return fail_step(std::move(inserted.error()));
        }
        continue;
      }
      case InstructionKind::ReadSorterField: {
        const auto& op = std::get<ReadSorterFieldInstruction>(instruction);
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
        const auto& op = std::get<NextSorterInstruction>(instruction);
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
        const auto& op = std::get<CompareRecordsInstruction>(instruction);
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
        const auto& op = std::get<ResumeCoroutineInstruction>(instruction);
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
        const auto& op = std::get<YieldCoroutineInstruction>(instruction);
        auto& coro = coroutines_[op.coroutine.value()];
        const auto& desc = program_->coroutine(op.coroutine);
        const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
        const std::uint32_t address = next_pc - 1U;
        if (coro.phase == CoroutinePhase::Running && address >= desc.entry.value() &&
            address < desc.end.value()) {
          const std::uint32_t returned = coro.return_address.value();
          if (returned != 0U && returned <= program_->instructions().size()) {
            if (const auto* receiver =
                    std::get_if<ResumeCoroutineInstruction>(&instructions[returned - 1U]);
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
        const auto& op = std::get<ResolveInsertRowIdInstruction>(instruction);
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
        const auto& op = std::get<CheckInsertRowIdInstruction>(instruction);
        const SqlValue& rid = regs[op.rowid.value()];
        if (rid.type() == SqlValueType::Integer) {
          auto& runtime = write_cursors_[op.cursor.value()];
          if (runtime.table.has_value()) {
            auto found = runtime.table->ContainsRowId(SqlValueAccess::Integer(rid));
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
        const auto& op = std::get<ApplyAffinityInstruction>(instruction);
        const SqlValue& src = regs[op.input.value()];
        const SqlValueType t = src.type();
        if (t == SqlValueType::Null) {
          SqlValueAccess::SetNull(regs[op.output.value()]);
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
            continue;
          }
        } else if (t == SqlValueType::Real) {
          if (op.affinity == TypeAffinity::None || op.affinity == TypeAffinity::Blob ||
              op.affinity == TypeAffinity::Real) {
            SqlValueAccess::SetReal(regs[op.output.value()], SqlValueAccess::Real(src));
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
        const auto& op = std::get<MustBeIntegerInstruction>(instruction);
        const SqlValue& src = regs[op.input.value()];
        if (src.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(regs[op.output.value()], SqlValueAccess::Integer(src));
          continue;
        }
        break;
      }
      case InstructionKind::OpenWrite: {
        const auto& op = std::get<OpenWriteCursorInstruction>(instruction);
        const WriteCursorDescriptor& desc = program_->write_cursor(op.cursor);
        if (desc.database_index == 0U && writer_ != nullptr && !desc.pending_root &&
            desc.storage == WriteCursorStorageKind::RowIdTable &&
            writer_->TryOpenTableBtreeFast(PageNumber(desc.root_page.value()),
                                           write_cursors_[op.cursor.value()].table)) {
          continue;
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
        const auto& op = std::get<CloseWriteCursorInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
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
        const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
        program_counter_ = next_pc;
        auto res = Execute(next_pc - 1U, std::get<BuildTableRecordInstruction>(instruction));
        pc = instructions + program_counter_;
        if (!res.has_value()) {
          return fail_step(std::move(res.error()));
        }
        continue;
      }
      case InstructionKind::InsertTable: {
        const auto& op = std::get<InsertTableInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        const SqlValue& rid_reg = regs[op.rowid.value()];
        const SqlValue& rec_reg = regs[op.record.value()];
        if (rt.table.has_value() && rid_reg.type() == SqlValueType::Integer &&
            rec_reg.type() == SqlValueType::Blob &&
            rt.table->TryInsertRightmostFast(SqlValueAccess::Integer(rid_reg),
                                             SqlValueAccess::Blob(rec_reg))) {
          ++column_write_counter_;
          if (program_->mutation_result().publishes_changes) {
            if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
              return fail_step(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
            }
            ++change_count_;
          }
          if (program_->mutation_result().publishes_last_insert_rowid) {
            last_insert_rowid_event_ = SqlValueAccess::Integer(rid_reg);
          }
          if (program_->write_cursor(op.cursor).emits_update_hook) {
            NotifyUpdateHook(18, SqlValueAccess::Integer(rid_reg));
          }
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
          continue;
        }
        const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
        program_counter_ = next_pc;
        auto res = Execute(next_pc - 1U, op);
        pc = instructions + program_counter_;
        if (!res.has_value()) {
          return fail_step(std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        continue;
      }
      case InstructionKind::UpdateTable: {
        const auto& op = std::get<UpdateTableInstruction>(instruction);
        auto& rt = write_cursors_[op.cursor.value()];
        const SqlValue& old_reg = regs[op.old_rowid.value()];
        const SqlValue& new_reg = regs[op.new_rowid.value()];
        const SqlValue& rec_reg = regs[op.record.value()];
        if (rt.table.has_value() && has_last_table_leaf_hint_ &&
            old_reg.type() == SqlValueType::Integer && new_reg.type() == SqlValueType::Integer &&
            rec_reg.type() == SqlValueType::Blob) {
          const std::int64_t old_id = SqlValueAccess::Integer(old_reg);
          if (SqlValueAccess::Integer(new_reg) == old_id &&
              last_table_root_ == rt.table->root_page() && last_table_rowid_ == old_id &&
              last_table_write_counter_ == column_write_counter_ && pager_ != nullptr &&
              last_table_data_version_ == pager_->data_version() &&
              rt.table->TryUpdateExistingInPlaceFast(old_id, SqlValueAccess::Blob(rec_reg),
                                                     TableLeafHint{
                                                         .leaf_page = last_table_leaf_,
                                                         .cell_index = last_table_cell_index_,
                                                     })) {
            ++column_write_counter_;
            if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
              return fail_step(VmError(ErrorCode::TooLarge, "VM change count is exhausted"));
            }
            ++change_count_;
            if (program_->write_cursor(op.cursor).emits_update_hook) {
              NotifyUpdateHook(23, old_id);
            }
            fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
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
        continue;
      }
      case InstructionKind::InsertSorterIndex: {
        const auto next_pc = static_cast<std::uint32_t>(pc - instructions);
        program_counter_ = next_pc;
        auto res = Execute(next_pc - 1U, std::get<InsertSorterIndexInstruction>(instruction));
        pc = instructions + program_counter_;
        if (!res.has_value()) {
          return fail_step(std::move(res.error()));
        }
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
        continue;
      }
      case InstructionKind::ResultRow: {
        const auto& op = std::get<ResultRowInstruction>(instruction);
        program_counter_ = static_cast<std::uint32_t>(pc - instructions);
        flush_counters();
        column_cache_counter_ = (column_cache_counter_ + 2U) | 1U;
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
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
    if (kind != InstructionKind::ReadField && kind != InstructionKind::ReadRowId) {
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    }
    if (result->has_value()) {
      flush_counters();
      step_out = **result;
      return true;
    }
  }
}
Status Vm::Impl::Reset() {
  if (state_ == VmState::Running) {
    return std::unexpected(VmError(ErrorCode::Misuse, "cannot reset a running VM"));
  }
  pending_fast_error_.reset();
  if (state_ == VmState::Done && pager_ == nullptr && !execution_dirty_ && rowid_list_.empty()) {
    program_counter_ = 0;
    executed_instruction_count_ = 0;
    change_count_ = 0;
    last_insert_rowid_event_.reset();
    state_ = VmState::Ready;
    failure_action_ = VmFailureAction::Abort;
    return {};
  }
  ClearExecution();
  program_counter_ = 0;
  executed_instruction_count_ = 0;
  change_count_ = 0;
  last_insert_rowid_event_.reset();
  rowid_list_.clear();
  rowid_list_index_ = 0;
  rowid_list_positioned_ = false;
  state_ = VmState::Ready;
  failure_action_ = VmFailureAction::Abort;
  database_ = nullptr;
  pager_ = nullptr;
  catalog_generation_.reset();
  writer_ = nullptr;
  temporary_storage_ = nullptr;
  interrupt_flag_ = nullptr;
  progress_handler_ = nullptr;
  update_hook_ = nullptr;
  progress_op_accum_ = 0U;
  attached_data_version_.reset();
  return {};
}
std::span<const SqlValue> Vm::Impl::row() const noexcept {
  if (state_ != VmState::Row || row_count_ == 0U) {
    return {};
  }
  return std::span<const SqlValue>{registers_}.subspan(row_first_, row_count_);
}
std::span<const SqlValue> Vm::Impl::bindings() const noexcept { return parameters_; }
Result<VmStep> Vm::Impl::Fail(Error error) noexcept {
  ClearExecution();
  state_ = VmState::Error;
  return std::unexpected(std::move(error));
}
void Vm::Impl::FailForException() noexcept {
  ClearExecution();
  state_ = VmState::Error;
}
Result<const Collation*> Vm::Impl::RegisteredCollation(std::string_view name) const {
  for (const Collation* collation : available_collations_) {
    if (EqualAsciiCaseInsensitive(name, collation->name())) {
      return collation;
    }
  }
  return std::unexpected(VmError(ErrorCode::Generic, "required collation is not registered"));
}
Result<const Collation*> Vm::Impl::ResolveCollation(SymbolId symbol) {
  const std::size_t index = symbol.value();
  if (resolved_collations_[index] != nullptr) {
    return resolved_collations_[index];
  }
  auto collation = RegisteredCollation(program_->symbol(symbol));
  if (!collation.has_value()) {
    return std::unexpected(std::move(collation.error()));
  }
  resolved_collations_[index] = *collation;
  return *collation;
}
const Collation& Vm::Impl::CollationFor(SymbolId symbol) const noexcept {
  return *resolved_collations_[symbol.value()];
}
Result<IndexComparisonInfo> Vm::Impl::RuntimeIndexInfo(
    std::span<const IndexColumnMetadata> metadata, std::size_t key_field_count, bool creating) const
    try {
  std::vector<IndexColumnOrder> columns;
  columns.reserve(metadata.size());
  const bool legacy = creating && record_options_.schema_format != DatabaseSchemaFormat::Four;
  for (const IndexColumnMetadata& column : metadata) {
    const bool descending = !legacy && column.order == BytecodeSortOrder::Descending;
    columns.emplace_back(
        CollationFor(column.collation),
        descending ? IndexSortDirection::Descending : IndexSortDirection::Ascending,
        descending ? IndexNullPlacement::Last : IndexNullPlacement::First);
  }
  return IndexComparisonInfo::CopyOf(columns, IndexKeyShape{.key_field_count = key_field_count,
                                                            .all_field_count = metadata.size()});
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}
IndexColumnOrder Vm::Impl::RuntimeOrderingColumn(const OrderingColumnMetadata& column,
                                                 bool legacy_index) const noexcept {
  return IndexColumnOrder{
      CollationFor(column.collation),
      !legacy_index && column.order == BytecodeSortOrder::Descending
          ? IndexSortDirection::Descending
          : IndexSortDirection::Ascending,
      !legacy_index && column.null_placement == BytecodeNullPlacement::Last
          ? IndexNullPlacement::Last
          : IndexNullPlacement::First,
  };
}
std::vector<IndexColumnOrder> Vm::Impl::RuntimeOrderingColumns(
    std::span<const OrderingColumnMetadata> metadata, bool legacy_index) const {
  std::vector<IndexColumnOrder> columns;
  columns.reserve(metadata.size());
  for (const OrderingColumnMetadata& column : metadata) {
    columns.push_back(RuntimeOrderingColumn(column, legacy_index));
  }
  return columns;
}
RecordSorterDescriptor Vm::Impl::RuntimeOrderingDescriptor(
    const OrderingRecordDescriptor& descriptor) const {
  RecordSorterDescriptor runtime{
      .field_count = descriptor.field_count,
      .key_field_count = descriptor.key_field_count,
  };
  const bool legacy_index = descriptor.index_refill_cursor.has_value() &&
                            record_options_.schema_format != DatabaseSchemaFormat::Four;
  runtime.key_columns = RuntimeOrderingColumns(descriptor.key_columns, legacy_index);
  runtime.record_options = record_options_;
  return runtime;
}
EphemeralRelationDescriptor Vm::Impl::RuntimeRelationDescriptor(
    const OrderingRecordDescriptor& descriptor) const {
  const bool materialized = descriptor.relation_purpose == RelationPurpose::Materialized;
  const bool queue = descriptor.relation_purpose == RelationPurpose::Queue;
  EphemeralRelationDescriptor runtime{
      .field_count = (materialized || queue) ? descriptor.field_count + 1U : descriptor.field_count,
      .key_field_count = descriptor.key_field_count,
      .purpose = (descriptor.relation_purpose == RelationPurpose::ReusableMembership ||
                  descriptor.relation_purpose == RelationPurpose::ScopedMembership)
                     ? EphemeralRelationPurpose::ReusableMembership
                     : (descriptor.relation_purpose == RelationPurpose::Lookup
                            ? EphemeralRelationPurpose::Lookup
                            : (materialized ? EphemeralRelationPurpose::Materialized
                                            : (queue ? EphemeralRelationPurpose::Queue
                                                     : EphemeralRelationPurpose::Membership))),
      .track_nulls = descriptor.track_nulls,
      .prefer_in_memory_hash = descriptor.relation_purpose == RelationPurpose::Membership ||
                               descriptor.relation_purpose == RelationPurpose::ReusableMembership ||
                               descriptor.relation_purpose == RelationPurpose::ScopedMembership ||
                               descriptor.relation_purpose == RelationPurpose::Materialized ||
                               (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0 &&
                                descriptor.relation_purpose == RelationPurpose::Lookup),
  };
  runtime.key_columns = RuntimeOrderingColumns(descriptor.key_columns);
  runtime.record_options = record_options_;
  return runtime;
}
DispatchResult Vm::Impl::Dispatch(std::uint32_t address, const Instruction& instruction) {
  return std::visit([this, address](const auto& operation) { return Execute(address, operation); },
                    instruction);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const LoadConstantInstruction& operation) {
  SqlValueAccess::BorrowStable(registers_[operation.output.value()],
                               program_->constant(operation.constant));
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const LoadParameterInstruction& operation) {
  SqlValueAccess::BorrowStable(registers_[operation.output.value()],
                               parameters_[operation.parameter.value()]);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CurrentTimeInstruction& operation) {
  const auto now = std::chrono::system_clock::now();
  const auto days = std::chrono::floor<std::chrono::days>(now);
  const std::chrono::year_month_day ymd{days};
  const std::chrono::hh_mm_ss<std::chrono::seconds> hms{
      std::chrono::floor<std::chrono::seconds>(now - days)};
  std::array<char, 32> buffer{};
  int written = 0;
  const int year = static_cast<int>(ymd.year());
  const unsigned month = static_cast<unsigned>(ymd.month());
  const unsigned day = static_cast<unsigned>(ymd.day());
  const auto hours = static_cast<long long>(hms.hours().count());
  const auto minutes = static_cast<long long>(hms.minutes().count());
  const auto seconds = static_cast<long long>(hms.seconds().count());
  switch (operation.kind) {
    case CurrentTimeKind::Date:
      written = std::snprintf(buffer.data(), buffer.size(), "%04d-%02u-%02u", year, month, day);
      break;
    case CurrentTimeKind::Time:
      written = std::snprintf(buffer.data(), buffer.size(), "%02lld:%02lld:%02lld", hours, minutes,
                              seconds);
      break;
    case CurrentTimeKind::Timestamp:
      written = std::snprintf(buffer.data(), buffer.size(), "%04d-%02u-%02u %02lld:%02lld:%02lld",
                              year, month, day, hours, minutes, seconds);
      break;
  }
  if (written <= 0 || static_cast<std::size_t>(written) >= buffer.size()) {
    return std::unexpected(VmError(ErrorCode::Internal, "failed to format current UTC timestamp"));
  }
  return SetRegister(operation.output,
                     SqlValue::Text(std::string(buffer.data(), static_cast<std::size_t>(written))));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const HaltConstraintInstruction& operation) {
  switch (operation.action) {
    case BytecodeConflictAction::Abort:
      failure_action_ = VmFailureAction::Abort;
      break;
    case BytecodeConflictAction::Rollback:
      failure_action_ = VmFailureAction::Rollback;
      break;
    case BytecodeConflictAction::Fail:
      failure_action_ = VmFailureAction::Fail;
      break;
    case BytecodeConflictAction::Ignore:
      failure_action_ = VmFailureAction::Ignore;
      break;
  }
  const SqlValue& msg_val = program_->constant(operation.message);
  std::string message{"constraint failed"};
  if (const auto text = msg_val.text_value(); text.has_value()) {
    message.assign(text->bytes());
  }
  return std::unexpected(VmError(ErrorCode::Constraint, std::move(message)));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RaiseInstruction& operation) {
  switch (operation.action) {
    case BytecodeConflictAction::Ignore:
      failure_action_ = VmFailureAction::Ignore;
      return std::unexpected(VmError(ErrorCode::Constraint, "RAISE(IGNORE)"));
    case BytecodeConflictAction::Abort:
      failure_action_ = VmFailureAction::Abort;
      break;
    case BytecodeConflictAction::Rollback:
      failure_action_ = VmFailureAction::Rollback;
      break;
    case BytecodeConflictAction::Fail:
      failure_action_ = VmFailureAction::Fail;
      break;
  }
  std::string message{"constraint failed"};
  if (operation.message.has_value()) {
    const SqlValue& raw = Register(*operation.message);
    if (raw.type() != SqlValueType::Null) {
      const SqlValue text_val = CastValue(raw.Clone(), CastTarget::Text);
      if (const auto text = text_val.text_value(); text.has_value()) {
        message.assign(text->bytes());
      }
    }
  }
  return std::unexpected(VmError(ErrorCode::Constraint, std::move(message)));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const StrictTypeCheckInstruction& operation) {
  const SqlValue& val = Register(operation.value);
  if (val.type() == SqlValueType::Null || operation.type == StrictColumnType::Any) {
    return std::nullopt;
  }
  bool valid = false;
  switch (operation.type) {
    case StrictColumnType::Int:
      valid = (val.type() == SqlValueType::Integer);
      break;
    case StrictColumnType::Real:
      if (val.type() == SqlValueType::Integer) {
        if (const auto iv = val.integer_value(); iv.has_value()) {
          return SetRegister(operation.value, SqlValue::Real(static_cast<double>(*iv)));
        }
        valid = true;
      } else {
        valid = (val.type() == SqlValueType::Real);
      }
      break;
    case StrictColumnType::Text:
      valid = (val.type() == SqlValueType::Text);
      break;
    case StrictColumnType::Blob:
      valid = (val.type() == SqlValueType::Blob);
      break;
    case StrictColumnType::Any:
      valid = true;
      break;
  }
  if (valid) {
    return std::nullopt;
  }
  failure_action_ = VmFailureAction::Abort;
  const SqlValue& msg_val = program_->constant(operation.message);
  std::string message{"cannot store value in STRICT column"};
  if (const auto text = msg_val.text_value(); text.has_value()) {
    message.assign(text->bytes());
  }
  return std::unexpected(VmError(ErrorCode::Constraint, std::move(message)));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CopyInstruction& operation) {
  return CopyRegister(operation.output, Register(operation.input));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const EncodeRecordInstruction& operation) {
  const auto values = std::span<const SqlValue>{registers_}.subspan(operation.first_value.value(),
                                                                    operation.value_count);
  auto size = EncodedRecordSize(values, record_options_);
  if (!size.has_value()) {
    return std::unexpected(std::move(size.error()));
  }
  if (size->value() > limits_.maximum_value_bytes) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "encoded record exceeds value limit"));
  }
  SqlValue& output = registers_[operation.output.value()];
  auto destination = SqlValueAccess::PrepareBytes(output, *size);
  if (!destination.has_value()) {
    return std::unexpected(std::move(destination.error()));
  }
  auto encoded = EncodeRecordInto(values, *destination, record_options_);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  SqlValueAccess::CommitBytes(output, *encoded, SqlValueType::Blob);
  return std::nullopt;
}
void Vm::Impl::MoveRegisters(RegisterId first_input, RegisterId first_output,
                             std::uint32_t count) noexcept {
  for (std::uint32_t index = 0; index < count; ++index) {
    registers_[first_output.value() + index] = std::move(registers_[first_input.value() + index]);
  }
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const MoveInstruction& operation) {
  MoveRegisters(operation.first_input, operation.first_output, operation.count);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const UnaryInstruction& operation) {
  const SqlValue& input = Register(operation.input);
  switch (operation.operation) {
    case UnaryOperation::Negate: {
      std::optional<SqlValue> converted;
      const SqlValue& numeric = SqlValueAccess::NumericOperand(
          input, converted, SqlValueAccess::NumericOperandPolicy::Arithmetic);
      if (numeric.type() == SqlValueType::Null) {
        return SetNullRegister(operation.output);
      }
      if (const auto integer = numeric.integer_value(); integer.has_value()) {
        if (*integer == std::numeric_limits<std::int64_t>::min()) {
          return SetRegister(operation.output, -static_cast<double>(*integer));
        }
        return SetRegister(operation.output, -*integer);
      }
      return SetRegister(operation.output, -SqlValueAccess::Real(numeric));
    }
    case UnaryOperation::BitwiseNot:
      if (input.type() == SqlValueType::Null) {
        return SetNullRegister(operation.output);
      }
      return SetRegister(operation.output, BitwiseNot(NumericAsInteger(input)));
    case UnaryOperation::LogicalNot: {
      const SqlTruthValue truth = TruthValue(input);
      if (truth == SqlTruthValue::Null) {
        return SetNullRegister(operation.output);
      }
      return SetRegister(operation.output,
                         static_cast<std::int64_t>(truth == SqlTruthValue::False));
    }
  }
  assert(false && "BytecodeProgram::Build validates UnaryOperation");
  std::unreachable();
}
DispatchResult Vm::Impl::ExecuteArithmetic(const BinaryInstruction& operation) {
  const SqlValue& original_left = Register(operation.left);
  const SqlValue& original_right = Register(operation.right);
  if (original_left.type() == SqlValueType::Null || original_right.type() == SqlValueType::Null) {
    return SetNullRegister(operation.output);
  }
  std::optional<SqlValue> converted_left;
  std::optional<SqlValue> converted_right;
  const SqlValue& left = SqlValueAccess::NumericOperand(
      original_left, converted_left, SqlValueAccess::NumericOperandPolicy::Arithmetic);
  const SqlValue& right = SqlValueAccess::NumericOperand(
      original_right, converted_right, SqlValueAccess::NumericOperandPolicy::Arithmetic);

  const auto left_integer = left.integer_value();
  const auto right_integer = right.integer_value();
  if (operation.operation == BinaryOperation::Remainder) {
    const std::int64_t divisor = NumericAsInteger(right);
    if (divisor == 0) {
      return SetNullRegister(operation.output);
    }
    const std::int64_t dividend = NumericAsInteger(left);
    const std::int64_t remainder =
        dividend == std::numeric_limits<std::int64_t>::min() && divisor == -1 ? 0
                                                                              : dividend % divisor;
    if (left.type() == SqlValueType::Real || right.type() == SqlValueType::Real) {
      return SetRegister(operation.output, static_cast<double>(remainder));
    }
    return SetRegister(operation.output, remainder);
  }

  if (left_integer.has_value() && right_integer.has_value()) {
    switch (operation.operation) {
      case BinaryOperation::Add:
        if (const auto checked = CheckedAdd(*left_integer, *right_integer); checked.has_value()) {
          return SetRegister(operation.output, *checked);
        }
        break;
      case BinaryOperation::Multiply:
        if (const auto checked = CheckedMultiply(*left_integer, *right_integer);
            checked.has_value()) {
          return SetRegister(operation.output, *checked);
        }
        break;
      case BinaryOperation::Divide:
        if (*right_integer == 0) {
          return SetNullRegister(operation.output);
        }
        if (*left_integer != std::numeric_limits<std::int64_t>::min() || *right_integer != -1) {
          return SetRegister(operation.output, *left_integer / *right_integer);
        }
        break;
      case BinaryOperation::Subtract:
      case BinaryOperation::Remainder:
      case BinaryOperation::Concatenate:
      case BinaryOperation::BitwiseAnd:
      case BinaryOperation::BitwiseOr:
      case BinaryOperation::ShiftLeft:
      case BinaryOperation::ShiftRight:
      case BinaryOperation::LogicalAnd:
      case BinaryOperation::LogicalOr:
        assert(false && "ExecuteArithmetic called for non-arithmetic operation");
        std::unreachable();
    }
  }

  const double left_real = NumericAsDouble(left);
  const double right_real = NumericAsDouble(right);
  switch (operation.operation) {
    case BinaryOperation::Add:
      return SetRegister(operation.output, left_real + right_real);
    case BinaryOperation::Multiply:
      return SetRegister(operation.output, left_real * right_real);
    case BinaryOperation::Divide:
      if (right_real == 0.0) {
        return SetNullRegister(operation.output);
      }
      return SetRegister(operation.output, left_real / right_real);
    case BinaryOperation::Subtract:
    case BinaryOperation::Remainder:
    case BinaryOperation::Concatenate:
    case BinaryOperation::BitwiseAnd:
    case BinaryOperation::BitwiseOr:
    case BinaryOperation::ShiftLeft:
    case BinaryOperation::ShiftRight:
    case BinaryOperation::LogicalAnd:
    case BinaryOperation::LogicalOr:
      assert(false && "ExecuteArithmetic called for non-arithmetic operation");
      std::unreachable();
  }
  assert(false && "BytecodeProgram::Build validates BinaryOperation");
  std::unreachable();
}
DispatchResult Vm::Impl::ExecuteConcatenate(const BinaryInstruction& operation) {
  const SqlValue& left = Register(operation.left);
  const SqlValue& right = Register(operation.right);
  SqlValue output;
  if (left.type() == SqlValueType::Null || right.type() == SqlValueType::Null) {
    return SetNullRegister(operation.output);
  }
  std::optional<SqlValue> converted_left;
  std::optional<SqlValue> converted_right;
  const std::string_view left_bytes = ConcatenationBytes(left, converted_left);
  const std::string_view right_bytes = ConcatenationBytes(right, converted_right);
  if (left_bytes.size() > limits_.maximum_value_bytes ||
      right_bytes.size() > limits_.maximum_value_bytes - left_bytes.size()) {
    return std::unexpected(
        VmError(ErrorCode::TooLarge, "concatenated value exceeds the VM value limit"));
  }
  std::string bytes;
  bytes.reserve(left_bytes.size() + right_bytes.size());
  bytes.append(left_bytes);
  bytes.append(right_bytes);
  output = SqlValue::Text(std::move(bytes));
  return SetRegister(operation.output, std::move(output));
}
DispatchResult Vm::Impl::ExecuteBitwise(const BinaryInstruction& operation) {
  const SqlValue& left = Register(operation.left);
  const SqlValue& right = Register(operation.right);
  if (left.type() == SqlValueType::Null || right.type() == SqlValueType::Null) {
    return SetNullRegister(operation.output);
  }
  const std::int64_t left_integer = NumericAsInteger(left);
  const std::int64_t right_integer = NumericAsInteger(right);
  switch (operation.operation) {
    case BinaryOperation::BitwiseAnd:
      return SetRegister(operation.output, BitwiseAnd(left_integer, right_integer));
    case BinaryOperation::BitwiseOr:
      return SetRegister(operation.output, BitwiseOr(left_integer, right_integer));
    case BinaryOperation::ShiftLeft:
      return SetRegister(
          operation.output,
          ShiftInteger(ShiftArguments{.value = left_integer, .count = right_integer}, true));
    case BinaryOperation::ShiftRight:
      return SetRegister(
          operation.output,
          ShiftInteger(ShiftArguments{.value = left_integer, .count = right_integer}, false));
    case BinaryOperation::Add:
    case BinaryOperation::Subtract:
    case BinaryOperation::Multiply:
    case BinaryOperation::Divide:
    case BinaryOperation::Remainder:
    case BinaryOperation::Concatenate:
    case BinaryOperation::LogicalAnd:
    case BinaryOperation::LogicalOr:
      assert(false && "ExecuteBitwise called for non-bitwise operation");
      std::unreachable();
  }
  assert(false && "BytecodeProgram::Build validates BinaryOperation");
  std::unreachable();
}
DispatchResult Vm::Impl::ExecuteLogical(const BinaryInstruction& operation) {
  return SetRegister(
      operation.output,
      LogicalBinary(TruthValue(Register(operation.left)), TruthValue(Register(operation.right)),
                    operation.operation == BinaryOperation::LogicalAnd));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const BinaryInstruction& operation) {
  switch (operation.operation) {
    case BinaryOperation::Subtract:
      SqlValueAccess::Subtract(registers_[operation.output.value()], Register(operation.left),
                               Register(operation.right));
      return std::nullopt;
    case BinaryOperation::Add:
    case BinaryOperation::Multiply:
    case BinaryOperation::Divide:
    case BinaryOperation::Remainder:
      return ExecuteArithmetic(operation);
    case BinaryOperation::Concatenate:
      return ExecuteConcatenate(operation);
    case BinaryOperation::BitwiseAnd:
    case BinaryOperation::BitwiseOr:
    case BinaryOperation::ShiftLeft:
    case BinaryOperation::ShiftRight:
      return ExecuteBitwise(operation);
    case BinaryOperation::LogicalAnd:
    case BinaryOperation::LogicalOr:
      return ExecuteLogical(operation);
  }
  assert(false && "BytecodeProgram::Build validates BinaryOperation");
  std::unreachable();
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ApplyAffinityInstruction& operation) {
  SqlValue output =
      modern_sqlite::ApplyAffinity(Register(operation.input).Clone(), operation.affinity);
  return SetRegister(operation.output, std::move(output));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const MustBeIntegerInstruction& operation) {
  const std::optional<std::int64_t> integer = LosslessRowId(Register(operation.input));
  if (!integer.has_value()) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
  }
  return SetRegister(operation.output, *integer);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RealAffinityInstruction& operation) {
  const SqlValue& input = Register(operation.input);
  if (input.type() == SqlValueType::Integer) {
    return SetRegister(operation.output, static_cast<double>(SqlValueAccess::Integer(input)));
  }
  return CopyRegister(operation.output, input);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RealStorageAffinityInstruction& operation) {
  return SetRegister(operation.output, ApplyRealStorageAffinity(Register(operation.input).Clone()));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CastInstruction& operation) {
  SqlValue output = CastValue(Register(operation.input).Clone(), operation.target);
  return SetRegister(operation.output, std::move(output));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CompareInstruction& operation) {
  const SqlValue& original_left = Register(operation.left);
  const SqlValue& original_right = Register(operation.right);
  const SqlValue* left = &original_left;
  const SqlValue* right = &original_right;
  std::optional<SqlValue> converted_left;
  std::optional<SqlValue> converted_right;

  if (original_left.type() != SqlValueType::Null && original_right.type() != SqlValueType::Null &&
      !(original_left.type() == SqlValueType::Integer &&
        original_right.type() == SqlValueType::Integer)) {
    if (operation.affinity == TypeAffinity::Numeric ||
        operation.affinity == TypeAffinity::Integer || operation.affinity == TypeAffinity::Real) {
      if (original_left.type() == SqlValueType::Text) {
        converted_left.emplace(
            modern_sqlite::ApplyAffinity(original_left.Clone(), TypeAffinity::Numeric));
        left = &*converted_left;
      }
      if (original_right.type() == SqlValueType::Text) {
        converted_right.emplace(
            modern_sqlite::ApplyAffinity(original_right.Clone(), TypeAffinity::Numeric));
        right = &*converted_right;
      }
    } else if (operation.affinity == TypeAffinity::Text &&
               (original_left.type() == SqlValueType::Text ||
                original_right.type() == SqlValueType::Text)) {
      if (original_left.type() == SqlValueType::Integer ||
          original_left.type() == SqlValueType::Real) {
        converted_left.emplace(
            modern_sqlite::ApplyAffinity(original_left.Clone(), TypeAffinity::Text));
        left = &*converted_left;
      }
      if (original_right.type() == SqlValueType::Integer ||
          original_right.type() == SqlValueType::Real) {
        converted_right.emplace(
            modern_sqlite::ApplyAffinity(original_right.Clone(), TypeAffinity::Text));
        right = &*converted_right;
      }
    }
  }

  const SqlTruthValue comparison =
      EvaluateSqlComparison(*left, *right, operation.comparison, CollationFor(operation.collation));
  return SetRegister(operation.output, comparison);
}
Result<const ResolvedCall*> Vm::Impl::ResolvedScalarCall(std::uint32_t address) const {
  const auto iterator =
      std::ranges::lower_bound(resolved_calls_, address, {}, &ResolvedCall::address);
  if (iterator == resolved_calls_.end() || iterator->address != address) {
    return std::unexpected(
        VmError(ErrorCode::Internal, "resolved scalar function call is missing"));
  }
  return &*iterator;
}
DispatchResult Vm::Impl::InvokeScalar(const ResolvedCall& call, std::span<const SqlValue> arguments,
                                      RegisterId output) {
  const ScalarFunctionContext context(*call.collation);
  auto value = call.function->Invoke(context, arguments);
  if (!value.has_value()) {
    return std::unexpected(std::move(value.error()));
  }
  return SetRegister(output, std::move(*value));
}
DispatchResult Vm::Impl::Execute(std::uint32_t address, const CallScalarInstruction& operation) {
  auto call = ResolvedScalarCall(address);
  if (!call.has_value()) {
    return std::unexpected(std::move(call.error()));
  }
  const std::span<const SqlValue> arguments =
      operation.argument_count == 0U
          ? std::span<const SqlValue>{}
          : std::span<const SqlValue>{registers_}.subspan(operation.first_argument.value(),
                                                          operation.argument_count);
  return InvokeScalar(**call, arguments, operation.output);
}
DispatchResult Vm::Impl::Execute(std::uint32_t address,
                                 const CallColumnScalarInstruction& operation) {
  auto call = ResolvedScalarCall(address);
  if (!call.has_value()) {
    return std::unexpected(std::move(call.error()));
  }
  ColumnFunctionConsumer consumer{
      .function = *(*call)->function,
      .output = operation.output,
      .real_affinity = operation.real_affinity,
  };
  auto read = Execute(
      address,
      ReadFieldInstruction{
          .cursor = operation.cursor, .field = operation.field, .output = operation.argument},
      &consumer);
  if (!read.has_value()) {
    return std::unexpected(std::move(read.error()));
  }
  if (consumer.completed) {
    return std::nullopt;
  }
  if (operation.real_affinity) {
    auto applied = Execute(address, RealAffinityInstruction{.input = operation.argument,
                                                            .output = operation.argument});
    if (!applied.has_value()) {
      return std::unexpected(std::move(applied.error()));
    }
  }
  return InvokeScalar(**call,
                      std::span<const SqlValue>{registers_}.subspan(operation.argument.value(), 1),
                      operation.output);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const JumpInstruction& operation) {
  program_counter_ = operation.target.value();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const JumpIfInstruction& operation) {
  const SqlValue& input = Register(operation.input);
  bool should_jump = false;
  switch (operation.condition) {
    case JumpCondition::IfTrue:
      should_jump = TruthValue(input) == SqlTruthValue::True;
      break;
    case JumpCondition::IfFalse:
      should_jump = TruthValue(input) == SqlTruthValue::False;
      break;
    case JumpCondition::IfTrueOrNull:
      should_jump = TruthValue(input) != SqlTruthValue::False;
      break;
    case JumpCondition::IfFalseOrNull:
      should_jump = TruthValue(input) != SqlTruthValue::True;
      break;
    case JumpCondition::IfNull:
      should_jump = input.type() == SqlValueType::Null;
      break;
    case JumpCondition::IfNotNull:
      should_jump = input.type() != SqlValueType::Null;
      break;
  }
  if (should_jump) {
    program_counter_ = operation.target.value();
  }
  return std::nullopt;
}

VmExecutionContext::VmExecutionContext(BtreeDatabase& database,
                                       std::optional<std::uint64_t> catalog_generation,
                                       const std::atomic<bool>* interrupt_flag) noexcept
    : database_(&database),
      pager_(&database.pager()),
      catalog_generation_(catalog_generation),
      interrupt_flag_(interrupt_flag) {}

VmExecutionContext::VmExecutionContext(BtreeDatabase& database,
                                       std::optional<std::uint64_t> catalog_generation,
                                       const TemporaryStorageFactory& temporary_storage,
                                       const std::atomic<bool>* interrupt_flag) noexcept
    : VmExecutionContext(database, catalog_generation, interrupt_flag) {
  temporary_storage_ = &temporary_storage;
}

VmExecutionContext::VmExecutionContext(TransactionWriter& writer,
                                       std::optional<std::uint64_t> catalog_generation,
                                       const std::atomic<bool>* interrupt_flag) noexcept
    : VmExecutionContext(writer.database(), catalog_generation, interrupt_flag) {
  writer_ = &writer;
}

VmExecutionContext::VmExecutionContext(TransactionWriter& writer,
                                       std::optional<std::uint64_t> catalog_generation,
                                       const TemporaryStorageFactory& temporary_storage,
                                       const std::atomic<bool>* interrupt_flag) noexcept
    : VmExecutionContext(writer, catalog_generation, interrupt_flag) {
  temporary_storage_ = &temporary_storage;
}

VmEnvironment VmEnvironment::Core() noexcept {
  static const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  return {CoreFunctionRegistry(), collations, nullptr};
}

Result<Vm> Vm::Create(const BytecodeProgram& program, VmEnvironment environment, VmLimits limits) {
  try {
    auto impl = std::make_unique<Impl>(program, environment, limits);
    Status initialized = impl->Initialize();
    if (!initialized.has_value()) {
      return std::unexpected(std::move(initialized.error()));
    }
    return Vm(std::move(impl));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Vm::Vm(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Vm::Vm(Vm&&) noexcept = default;

Vm& Vm::operator=(Vm&&) noexcept = default;

Vm::~Vm() = default;

Result<VmStep> Vm::Step() {
  const bool owns_execution =
      impl_ != nullptr && (impl_->state_ == VmState::Ready || impl_->state_ == VmState::Row);
  try {
    if (impl_ == nullptr) {
      return std::unexpected(VmError(ErrorCode::Misuse, "cannot step a moved-from VM"));
    }
    return impl_->Step();
  } catch (const std::bad_alloc&) {
    if (owns_execution && impl_ != nullptr) {
      impl_->FailForException();
    }
    return std::unexpected(Error::OutOfMemory());
  } catch (...) {
    if (owns_execution && impl_ != nullptr) {
      impl_->FailForException();
    }
    throw;
  }
}

bool Vm::TryStepFast(VmStep& out) noexcept {
  if (impl_ == nullptr) {
    return false;
  }
  try {
    return impl_->StepFast(out);
  } catch (const std::bad_alloc&) {
    impl_->FailForExceptionWithOom();
    return false;
  } catch (const std::length_error&) {
    impl_->FailForExceptionWithOom();
    return false;
  } catch (...) {
    std::terminate();
  }
}

bool Vm::has_pending_fast_error() const noexcept {
  return impl_ != nullptr && impl_->has_pending_fast_error();
}

Error Vm::TakePendingFastError() {
  if (impl_ == nullptr) {
    return VmError(ErrorCode::Misuse, "cannot read pending error from a moved-from VM");
  }
  return impl_->TakePendingFastError();
}

Status Vm::Reset() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(VmError(ErrorCode::Misuse, "cannot reset a moved-from VM"));
    }
    return impl_->Reset();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
