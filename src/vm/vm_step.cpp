#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <utility>
#include <variant>

#include "vm_internal.hpp"
#include "vm_record_fast.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::ColumnFunctionConsumer;
using vm_detail::ConvertRowIdSeek;
using vm_detail::DispatchResult;
using vm_detail::IsPureValueInstruction;
using vm_detail::RowIdSeekDisposition;
using vm_detail::RowIdSeekTarget;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::TruthValue;
using vm_detail::VerifiedOpen;

template <InstructionKind Kind, typename ExpectedOp>
consteval bool CheckInstructionKindAlignment() noexcept {
  return std::is_same_v<std::variant_alternative_t<static_cast<std::size_t>(Kind), Instruction>,
                        ExpectedOp>;
}

static_assert(CheckInstructionKindAlignment<InstructionKind::Halt, HaltInstruction>());
static_assert(
    CheckInstructionKindAlignment<InstructionKind::LoadConstant, LoadConstantInstruction>());
static_assert(
    CheckInstructionKindAlignment<InstructionKind::LoadParameter, LoadParameterInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::Copy, CopyInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::Move, MoveInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::Jump, JumpInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::JumpIf, JumpIfInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::ResultRow, ResultRowInstruction>());
static_assert(
    CheckInstructionKindAlignment<InstructionKind::OpenRead, OpenReadCursorInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::Close, CloseCursorInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::NullRow, NullRowInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::SeekRowId, SeekRowIdInstruction>());
static_assert(
    CheckInstructionKindAlignment<InstructionKind::SeekTableRowId, SeekTableRowIdInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::SeekIndex, SeekIndexInstruction>());
static_assert(
    CheckInstructionKindAlignment<InstructionKind::CheckIndexRange, CheckIndexRangeInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::Next, NextInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::Previous, PreviousInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::ReadField, ReadFieldInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::ReadRowId, ReadRowIdInstruction>());
static_assert(
    CheckInstructionKindAlignment<InstructionKind::StepAggregate, StepAggregateInstruction>());
static_assert(
    CheckInstructionKindAlignment<InstructionKind::StepHashGroup, StepHashGroupInstruction>());
static_assert(CheckInstructionKindAlignment<InstructionKind::Compare, CompareInstruction>());
static_assert(
    CheckInstructionKindAlignment<InstructionKind::ResumeCoroutine, ResumeCoroutineInstruction>());
static_assert(
    CheckInstructionKindAlignment<InstructionKind::YieldCoroutine, YieldCoroutineInstruction>());

template <typename Impl, std::size_t I>
DispatchResult DispatchAt(Impl& vm, std::uint32_t address, const Instruction& instruction) {
  return vm.Execute(address,
                    InstructionGet<std::variant_alternative_t<I, Instruction>>(instruction));
}

template <typename Impl, std::size_t... Is>
constexpr std::array<DispatchResult (*)(Impl&, std::uint32_t, const Instruction&), sizeof...(Is)>
MakeDispatchTable(std::index_sequence<Is...>) noexcept {
  return {&DispatchAt<Impl, Is>...};
}

template <typename Impl>
constexpr auto kDispatchTable =
    MakeDispatchTable<Impl>(std::make_index_sequence<std::variant_size_v<Instruction>>{});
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
    pending_fast_error_ =
        Error::Create(ErrorCode::Misuse, "the VM cannot step from its current state");
    return false;
  }
  if (pager_ == nullptr) {
    pending_fast_error_ =
        Error::Create(ErrorCode::Misuse, "the VM has no attached execution context");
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
      return FailFast(Error::Create(ErrorCode::Misuse,
                                    "the database snapshot ended while the VM was suspended"));
    }
    if (program_->requires_database_snapshot() &&
        (!execution_data_version_.has_value() ||
         pager_->data_version() != *execution_data_version_)) {
      return FailFast(Error::Create(ErrorCode::SchemaChanged,
                                    "the database snapshot changed while the VM was suspended"));
    }
    SyncExternalCursorInvalidation();
  }

  std::uint64_t step_instruction_count = 0;
  if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_acquire)) {
    return FailFast(Error::Create(ErrorCode::Interrupted, "VM execution was interrupted"));
  }
  const bool has_progress = progress_handler_ != nullptr &&
                            progress_handler_->callback != nullptr &&
                            progress_handler_->interval > 0U;
  const bool allow_fast_ops = !has_progress && limits_.maximum_instructions_per_step ==
                                                   std::numeric_limits<std::uint64_t>::max();
  if (first_step && allow_fast_ops && !fast_ops_attempted_ && ++fast_ops_loop_ticks_ >= 16U) {
    if (!TryBuildFastOpsSafe()) {
      return FailFast(Error::OutOfMemory());
    }
  }
  if (!first_step && peek_single_row_active_count_ != 0U) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  }
  if (!fast_ops_.ops.empty() && allow_fast_ops) {
    return TryRunFastOps(step_out);
  }
  struct ActiveWriteSessionGuard {
    BtreeWriteSession*& active_session;
    ~ActiveWriteSessionGuard() noexcept { active_session = nullptr; }
  };
  active_write_session_ = writer_ != nullptr ? writer_->TryActiveWriteSessionFast() : nullptr;
  const ActiveWriteSessionGuard active_session_guard{.active_session = active_write_session_};
  if (!first_step) {
    for (RuntimeCursor& rt : cursors_) {
      if (rt.has_deferred_peek_rowid) {
        rt.has_deferred_peek_rowid = false;
        if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
          auto found = tbl->Seek(rt.fast_rowid, BtreeSeekMode::Equal);
          if (!found.has_value()) {
            return FailFast(std::move(found.error()));
          }
        } else if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
          const std::size_t first = rt.deferred_peek_key_first;
          const std::size_t count = rt.deferred_peek_key_count;
          rt.deferred_peek_key_count = 0U;
          if (count > 0U && first <= registers_.size() && count <= registers_.size() - first) {
            const std::span<const SqlValue> key{registers_.data() + first, count};
            auto found = idx->Seek(key, BtreeSeekMode::Equal);
            if (!found.has_value()) {
              return FailFast(std::move(found.error()));
            }
          }
        }
      }
    }
  }

  const Instruction* const instructions = program_->instructions().data();
  const Instruction* pc = instructions + program_counter_;
  SqlValue* const regs = registers_.data();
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
  const auto fail_code = [&](ErrorCode code, const char* message) -> bool {
    return FailStepCode(static_cast<std::uint32_t>(pc - instructions), code, step_instruction_count,
                        message);
  };
  const auto maybe_promote_fast_ops = [&](std::uint32_t target, std::uint32_t cur_next) -> int {
    if (target < cur_next && allow_fast_ops && !fast_ops_attempted_ &&
        ++fast_ops_loop_ticks_ >= 64U) {
      if (!TryBuildFastOpsSafe()) {
        flush_counters();
        static_cast<void>(FailFast(Error::OutOfMemory()));
        return -1;
      }
      if (!fast_ops_.ops.empty() && target < fast_ops_.orig_to_fast_pc.size() &&
          fast_ops_.orig_to_fast_pc[target] < fast_ops_.ops.size()) {
        program_counter_ = target;
        flush_counters();
        return TryRunFastOps(step_out) ? 1 : -1;
      }
    }
    return 0;
  };

  while (true) {
    if (step_instruction_count >= check_limit) [[unlikely]] {
      if (step_instruction_count >= max_instructions) {
        return fail_code(ErrorCode::Interrupted, "VM instruction budget exhausted");
      }
      if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
        return fail_code(ErrorCode::Interrupted, "VM execution was interrupted");
      }
      if (has_progress) {
        const std::uint64_t delta = step_instruction_count - last_progress_count;
        last_progress_count = step_instruction_count;
        if (CheckProgressCallback(delta)) {
          return fail_code(ErrorCode::Interrupted, "interrupted");
        }
        if (writer_ != nullptr) {
          RefreshActiveWriteSession();
        }
        if (peek_single_row_active_count_ != 0U) {
          fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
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
        SqlValue& dst = regs[op.output.value()];
        const std::uint8_t sub = src.subtype();
        if (src.type() == SqlValueType::Integer) {
          SqlValueAccess::SetInteger(dst, SqlValueAccess::Integer(src));
          dst.set_subtype(sub);
          continue;
        }
        if (src.type() == SqlValueType::Null && !src.has_pointer()) {
          SqlValueAccess::SetNull(dst);
          dst.set_subtype(sub);
          continue;
        }
        if (src.type() == SqlValueType::Real) {
          SqlValueAccess::SetReal(dst, SqlValueAccess::Real(src));
          dst.set_subtype(sub);
          continue;
        }
        break;
      }
      case InstructionKind::Move: {
        const auto& op = InstructionGet<MoveInstruction>(instruction);
        MoveRegisters(op.first_input, op.first_output, op.count);
        continue;
      }
      case InstructionKind::Jump: {
        const std::uint32_t target = InstructionGet<JumpInstruction>(instruction).target.value();
        const auto cur_next = static_cast<std::uint32_t>(pc - instructions);
        if (const int p = maybe_promote_fast_ops(target, cur_next); p != 0) {
          return p > 0;
        }
        pc = instructions + target;
        continue;
      }
      case InstructionKind::JumpIf: {
        const auto& op = InstructionGet<JumpIfInstruction>(instruction);
        const SqlValue& input = regs[op.input.value()];
        bool taken = false;
        switch (op.condition) {
          case JumpCondition::IfTrue:
            taken = TruthValue(input) == SqlTruthValue::True;
            break;
          case JumpCondition::IfFalse:
            taken = TruthValue(input) == SqlTruthValue::False;
            break;
          case JumpCondition::IfTrueOrNull:
            taken = TruthValue(input) != SqlTruthValue::False;
            break;
          case JumpCondition::IfFalseOrNull:
            taken = TruthValue(input) != SqlTruthValue::True;
            break;
          case JumpCondition::IfNull:
            taken = input.type() == SqlValueType::Null;
            break;
          case JumpCondition::IfNotNull:
            taken = input.type() != SqlValueType::Null;
            break;
        }
        if (taken) {
          const std::uint32_t target = op.target.value();
          const auto cur_next = static_cast<std::uint32_t>(pc - instructions);
          if (const int p = maybe_promote_fast_ops(target, cur_next); p != 0) {
            return p > 0;
          }
          pc = instructions + target;
        }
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
    const std::uint32_t addr = next_pc - 1U;
    program_counter_ = next_pc;
    last_execute_was_pure_fast_ = false;
    bool pure_fast = false;
    DispatchResult result;
    switch (kind) {
      case InstructionKind::OpenRead:
        result = Execute(addr, InstructionGet<OpenReadCursorInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::Close:
        result = Execute(addr, InstructionGet<CloseCursorInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::NullRow:
        result = Execute(addr, InstructionGet<NullRowInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::SeekRowId:
        result = Execute(addr, InstructionGet<SeekRowIdInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::SeekTableRowId:
        result = Execute(addr, InstructionGet<SeekTableRowIdInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::SeekIndex:
        result = Execute(addr, InstructionGet<SeekIndexInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::CheckIndexRange:
        result = Execute(addr, InstructionGet<CheckIndexRangeInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::Next:
        result = Execute(addr, InstructionGet<NextInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::Previous:
        result = Execute(addr, InstructionGet<PreviousInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::ReadField:
        result = Execute(addr, InstructionGet<ReadFieldInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::ReadRowId:
        result = Execute(addr, InstructionGet<ReadRowIdInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::StepAggregate:
        result = Execute(addr, InstructionGet<StepAggregateInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::StepHashGroup:
        result = Execute(addr, InstructionGet<StepHashGroupInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::Compare:
        result = Execute(addr, InstructionGet<CompareInstruction>(instruction));
        pure_fast = last_execute_was_pure_fast_;
        break;
      case InstructionKind::ResumeCoroutine:
        result = Execute(addr, InstructionGet<ResumeCoroutineInstruction>(instruction));
        pure_fast = true;
        break;
      case InstructionKind::YieldCoroutine:
        result = Execute(addr, InstructionGet<YieldCoroutineInstruction>(instruction));
        pure_fast = true;
        break;
      default: {
        const auto idx = static_cast<std::size_t>(kind);
        if (idx >= kDispatchTable<Vm::Impl>.size()) [[unlikely]] {
          std::terminate();
        }
        result = kDispatchTable<Vm::Impl>[idx](*this, addr, instruction);
        pure_fast = IsPureValueInstruction(kind);
        break;
      }
    }
    if (!pure_fast) {
      if (writer_ != nullptr) {
        RefreshActiveWriteSession();
      }
      if (peek_single_row_active_count_ != 0U) {
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
      }
    }
    if (!result.has_value()) {
      return FailFastStep(addr, std::move(result.error()), step_instruction_count);
    }
    if (!IsPureValueInstruction(kind)) {
      SyncExternalCursorInvalidation();
    }
    if (result->has_value()) {
      flush_counters();
      step_out = **result;
      return true;
    }
    if (const int p = maybe_promote_fast_ops(program_counter_, next_pc); p != 0) {
      return p > 0;
    }
    pc = instructions + program_counter_;
  }
}

DispatchResult Vm::Impl::Dispatch(std::uint32_t address, const Instruction& instruction) {
  const std::size_t idx = instruction.index();
  if (idx >= kDispatchTable<Vm::Impl>.size()) [[unlikely]] {
    std::terminate();
  }
  return kDispatchTable<Vm::Impl>[idx](*this, address, instruction);
}

DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenReadCursorInstruction& operation) {
  const ReadCursorDescriptor& descriptor = program_->cursor(operation.cursor);
  if (descriptor.database_index == 0U && descriptor.storage == CursorStorageKind::RowIdTable &&
      Cursor(operation.cursor).peek_single_row_eligible) {
    auto opened = TryOpenPeekSingleRowCursor(operation.cursor);
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    if (*opened) {
      last_execute_was_pure_fast_ = true;
      return std::nullopt;
    }
  }
  if (auto opened = OpenReadCursorMaterialized(operation.cursor); !opened.has_value()) {
    return std::unexpected(std::move(opened.error()));
  }
  return std::nullopt;
}

Status Vm::Impl::OpenReadCursorMaterialized(CursorId cursor_id) {
  RuntimeCursor& runtime = Cursor(cursor_id);
  const ReadCursorDescriptor& descriptor = program_->cursor(cursor_id);
  if (peek_single_row_active_count_ != 0U) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  }
  runtime.ClearRecordCache();
  runtime.column_cache.bytes.reset();
  if (descriptor.storage == CursorStorageKind::RowIdTable) {
    BtreeDatabase* const db = DatabaseFor(descriptor.database_index);
    if (db == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Misuse, "attached database is not available in VM context"));
    }
    const PageNumber root_page(descriptor.root_page.value());
    if (runtime.closed_reusable && std::holds_alternative<TableBtreeCursor>(runtime.storage)) {
      auto& tbl = std::get<TableBtreeCursor>(runtime.storage);
      if (!tbl.TryReopenFast(*db, root_page)) {
        auto reopened = tbl.Reopen(*db, root_page);
        if (!reopened.has_value()) {
          return std::unexpected(std::move(reopened.error()));
        }
      }
      runtime.closed_reusable = false;
    } else if (recycled_table_cursor_.has_value()) {
      if (!recycled_table_cursor_->TryReopenFast(*db, root_page)) {
        auto reopened = recycled_table_cursor_->Reopen(*db, root_page);
        if (!reopened.has_value()) {
          return std::unexpected(std::move(reopened.error()));
        }
      }
      runtime.storage = std::move(*recycled_table_cursor_);
      recycled_table_cursor_.reset();
      runtime.closed_reusable = false;
    } else {
      auto cursor = TableBtreeCursor::Open(*db, root_page);
      if (!cursor.has_value()) {
        return std::unexpected(std::move(cursor.error()));
      }
      runtime.storage = std::move(*cursor);
      runtime.closed_reusable = false;
    }
  } else if (descriptor.storage == CursorStorageKind::EphemeralIndex ||
             descriptor.storage == CursorStorageKind::EphemeralTable) {
    const RelationId relation_id = VerifiedOpen(descriptor.relation);
    static_cast<void>(Relation(relation_id));
    runtime.storage = relation_id;
    runtime.closed_reusable = false;
  } else if (descriptor.storage == CursorStorageKind::VirtualTable) {
    const auto& vinfo = VerifiedOpen(descriptor.virtual_table);
    const VirtualTableRegistry* reg =
        virtual_tables_ != nullptr ? virtual_tables_ : &CoreVirtualTableRegistry();
    const std::shared_ptr<VirtualTable> vtab =
        vinfo.eponymous ? reg->FindEponymousTable(program_->symbol(vinfo.module_name))
                        : reg->FindConnectedTable(program_->symbol(vinfo.table_name));
    if (vtab == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic,
                        "no such module: " + std::string{program_->symbol(vinfo.module_name)}));
    }
    auto vcursor = vtab->OpenCursor();
    if (!vcursor.has_value()) {
      return std::unexpected(std::move(vcursor.error()));
    }
    runtime.storage = std::move(*vcursor);
    runtime.closed_reusable = false;
    return {};
  } else {
    BtreeDatabase* const db = DatabaseFor(descriptor.database_index);
    if (db == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Misuse, "attached database is not available in VM context"));
    }
    const PageNumber root_page(descriptor.root_page.value());
    if (runtime.closed_reusable && std::holds_alternative<IndexBtreeCursor>(runtime.storage)) {
      auto& idx = std::get<IndexBtreeCursor>(runtime.storage);
      if (!idx.TryReopenFast(*db, root_page)) {
        auto reopened = idx.Reopen(*db, root_page);
        if (!reopened.has_value()) {
          return std::unexpected(std::move(reopened.error()));
        }
      }
      runtime.closed_reusable = false;
    } else if (recycled_index_cursor_.has_value()) {
      auto info = RuntimeIndexInfo(descriptor.index_columns, descriptor.index_key_field_count);
      if (!info.has_value()) {
        return std::unexpected(std::move(info.error()));
      }
      if (!recycled_index_cursor_->TryReopenFast(*db, root_page, *info)) {
        auto reopened = recycled_index_cursor_->Reopen(*db, root_page, std::move(*info));
        if (!reopened.has_value()) {
          return std::unexpected(std::move(reopened.error()));
        }
      }
      runtime.storage = std::move(*recycled_index_cursor_);
      recycled_index_cursor_.reset();
      runtime.closed_reusable = false;
    } else {
      auto info = RuntimeIndexInfo(descriptor.index_columns, descriptor.index_key_field_count);
      if (!info.has_value()) {
        return std::unexpected(std::move(info.error()));
      }
      auto cursor = IndexBtreeCursor::Open(*db, root_page, std::move(*info));
      if (!cursor.has_value()) {
        return std::unexpected(std::move(cursor.error()));
      }
      runtime.storage = std::move(*cursor);
      runtime.closed_reusable = false;
    }
  }
  if (runtime.columns.prepared_field_count() != descriptor.record_field_count) {
    auto prepared = runtime.columns.Prepare(descriptor.record_field_count);
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
  }
  return {};
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseCursorInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  const bool pure_non_vtab = runtime.peek_single_row_active ||
                             std::holds_alternative<TableBtreeCursor>(runtime.storage) ||
                             std::holds_alternative<IndexBtreeCursor>(runtime.storage);
  DeactivatePeekSingleRowCursor(runtime);
  runtime.ClearRecordCache();
  runtime.column_cache.bytes.reset();
  if (const auto* id = std::get_if<RelationId>(&runtime.storage); id != nullptr) {
    auto cleared = Relation(*id).ClearPosition();
    if (!cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
  }
  runtime.ReleaseStorageToReusePool();
  last_execute_was_pure_fast_ = pure_non_vtab;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NullRowInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  if (runtime.peek_single_row_active) {
    runtime.peek_single_row_rowid.reset();
    runtime.row_state = operation.enabled ? RuntimeCursor::RowState::VirtualNull
                                          : RuntimeCursor::RowState::Ordinary;
    last_execute_was_pure_fast_ = true;
    return std::nullopt;
  }
  const bool can_park = !operation.enabled && write_cursors_.empty() &&
                        program_->cursor(operation.cursor).database_index == 0U &&
                        pager_ != nullptr &&
                        pager_->cache_page_count() < pager_->cache_capacity_pages();
  const bool pure_btree = std::holds_alternative<TableBtreeCursor>(runtime.storage) ||
                          std::holds_alternative<IndexBtreeCursor>(runtime.storage);
  auto cleared = std::visit(
      [this, can_park](auto& cursor) -> Status {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, TableBtreeCursor> || std::is_same_v<T, IndexBtreeCursor>) {
          if (can_park) {
            cursor.ParkPosition();
            return {};
          }
          return cursor.ClearPosition();
        } else if constexpr (std::is_same_v<T, std::unique_ptr<VirtualTableCursor>>) {
          return {};
        } else if constexpr (std::is_same_v<T, RelationId>) {
          return Relation(cursor).ClearPosition();
        } else {
          assert(false && "BytecodeProgram::Build proves NULL-row cursor is open read cursor");
          std::unreachable();
        }
      },
      runtime.storage);
  if (!cleared.has_value()) {
    return std::unexpected(std::move(cleared.error()));
  }
  runtime.row_state =
      operation.enabled ? RuntimeCursor::RowState::VirtualNull : RuntimeCursor::RowState::Ordinary;
  last_execute_was_pure_fast_ = pure_btree;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RewindInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto has_entry = std::visit(
      [this](auto& cursor) -> Result<bool> {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, std::monostate> ||
                      std::is_same_v<T, std::unique_ptr<VirtualTableCursor>>) {
          assert(false && "BytecodeProgram::Build proves rewindable open cursor");
          std::unreachable();
        } else if constexpr (std::is_same_v<T, RelationId>) {
          return Relation(cursor).First();
        } else {
          return cursor.First();
        }
      },
      runtime.storage);
  if (!has_entry.has_value()) {
    return std::unexpected(std::move(has_entry.error()));
  }
  if (!*has_entry) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const FilterVirtualCursorInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto& vcursor = runtime.VerifiedStorage<std::unique_ptr<VirtualTableCursor>>();
  assert(vcursor != nullptr);
  const std::span<const SqlValue> args =
      operation.argument_count > 0U
          ? std::span<const SqlValue>{registers_}.subspan(operation.first_argument.value(),
                                                          operation.argument_count)
          : std::span<const SqlValue>{};
  const std::string_view idx_str =
      operation.has_idx_str ? program_->symbol(operation.idx_str) : std::string_view{};
  auto st = vcursor->Filter(operation.idx_num, idx_str, args);
  if (!st.has_value()) {
    return std::unexpected(std::move(st.error()));
  }
  if (vcursor->Eof()) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NextInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  if (runtime.row_state == RuntimeCursor::RowState::Ordinary) {
    if (auto* tbl = std::get_if<TableBtreeCursor>(&runtime.storage); tbl != nullptr) {
      ByteView local{};
      std::int64_t rid = 0;
      if (tbl->TryNextLeafLocal(local, &rid)) {
        PrimeFastLocalRow(runtime, local, rid);
        program_counter_ = operation.next_target.value();
        last_execute_was_pure_fast_ = true;
        return std::nullopt;
      }
      runtime.ClearRecordCache();
      auto has_entry = tbl->Next();
      if (!has_entry.has_value()) {
        return std::unexpected(std::move(has_entry.error()));
      }
      if (peek_single_row_active_count_ != 0U) {
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
      }
      if (*has_entry) {
        program_counter_ = operation.next_target.value();
      }
      return std::nullopt;
    }
    if (auto* mut = std::get_if<TableBtreeMutationCursor>(&runtime.storage); mut != nullptr) {
      bool has_next = false;
      ByteView local{};
      std::int64_t rid = 0;
      if (mut->TryNextLocalFast(has_next, local, rid)) {
        if (has_next) {
          PrimeFastLocalRow(runtime, local, rid);
          program_counter_ = operation.next_target.value();
        } else {
          runtime.ClearRecordCache();
        }
        last_execute_was_pure_fast_ = true;
        return std::nullopt;
      }
    }
    if (auto* idx = std::get_if<IndexBtreeCursor>(&runtime.storage); idx != nullptr) {
      ByteView local{};
      if (idx->TryNextLeafLocal(local)) {
        PrimeFastLocalRow(runtime, local, std::nullopt);
        program_counter_ = operation.next_target.value();
        last_execute_was_pure_fast_ = true;
        return std::nullopt;
      }
      runtime.ClearRecordCache();
      auto has_entry = idx->Next();
      if (!has_entry.has_value()) {
        return std::unexpected(std::move(has_entry.error()));
      }
      if (peek_single_row_active_count_ != 0U) {
        fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
      }
      if (*has_entry) {
        program_counter_ = operation.next_target.value();
      }
      return std::nullopt;
    }
  }
  auto ready = PrepareCursorStep(runtime);
  if (!ready.has_value()) {
    return std::unexpected(std::move(ready.error()));
  }
  if (!*ready) {
    runtime.ClearRecordCache();
    return std::nullopt;
  }
  runtime.ClearRecordCache();
  auto has_entry = std::visit(
      [this](auto& cursor) -> Result<bool> {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          assert(false && "BytecodeProgram::Build proves next cursor is open");
          std::unreachable();
        } else if constexpr (std::is_same_v<T, std::unique_ptr<VirtualTableCursor>>) {
          assert(cursor != nullptr);
          if (auto st = cursor->Next(); !st.has_value()) {
            return std::unexpected(std::move(st.error()));
          }
          return !cursor->Eof();
        } else if constexpr (std::is_same_v<T, RelationId>) {
          const auto purpose = program_->relation(cursor).relation_purpose;
          return purpose == RelationPurpose::OrderedLookup ? Relation(cursor).AdvanceOrdered()
                                                           : Relation(cursor).Advance();
        } else {
          return cursor.Next();
        }
      },
      runtime.storage);
  if (!has_entry.has_value()) {
    return std::unexpected(std::move(has_entry.error()));
  }
  if (peek_single_row_active_count_ != 0U) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  }
  if (*has_entry) {
    program_counter_ = operation.next_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const LastInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  auto has_entry = std::visit(
      [this](auto& cursor) -> Result<bool> {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, std::monostate> ||
                      std::is_same_v<T, std::unique_ptr<VirtualTableCursor>> ||
                      std::is_same_v<T, TableBtreeMutationCursor>) {
          assert(false && "BytecodeProgram::Build proves Last cursor supports reverse scan");
          std::unreachable();
        } else if constexpr (std::is_same_v<T, RelationId>) {
          return Relation(cursor).Last();
        } else {
          return cursor.Last();
        }
      },
      runtime.storage);
  if (!has_entry.has_value()) {
    return std::unexpected(std::move(has_entry.error()));
  }
  if (!*has_entry) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const PreviousInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  if (runtime.row_state == RuntimeCursor::RowState::Ordinary) {
    if (auto* tbl = std::get_if<TableBtreeCursor>(&runtime.storage); tbl != nullptr) {
      ByteView local{};
      std::int64_t rid = 0;
      if (tbl->TryPreviousLeafLocal(local, &rid)) {
        PrimeFastLocalRow(runtime, local, rid);
        program_counter_ = operation.previous_target.value();
        last_execute_was_pure_fast_ = true;
        return std::nullopt;
      }
    } else if (auto* idx = std::get_if<IndexBtreeCursor>(&runtime.storage); idx != nullptr) {
      ByteView local{};
      if (idx->TryPreviousLeafLocal(local)) {
        PrimeFastLocalRow(runtime, local, std::nullopt);
        program_counter_ = operation.previous_target.value();
        last_execute_was_pure_fast_ = true;
        return std::nullopt;
      }
    }
  }
  auto ready = PrepareCursorStep(runtime);
  if (!ready.has_value()) {
    return std::unexpected(std::move(ready.error()));
  }
  if (!*ready) {
    runtime.ClearRecordCache();
    return std::nullopt;
  }
  runtime.ClearRecordCache();
  auto has_entry = std::visit(
      [this](auto& cursor) -> Result<bool> {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, std::monostate> ||
                      std::is_same_v<T, std::unique_ptr<VirtualTableCursor>> ||
                      std::is_same_v<T, TableBtreeMutationCursor>) {
          assert(false && "BytecodeProgram::Build proves Previous cursor supports reverse scan");
          std::unreachable();
        } else if constexpr (std::is_same_v<T, RelationId>) {
          return Relation(cursor).Previous();
        } else {
          return cursor.Previous();
        }
      },
      runtime.storage);
  if (!has_entry.has_value()) {
    return std::unexpected(std::move(has_entry.error()));
  }
  if (peek_single_row_active_count_ != 0U) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  }
  if (*has_entry) {
    program_counter_ = operation.previous_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const SeekRowIdInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  const SqlValue& key_reg = Register(operation.key);
  if (runtime.peek_single_row_active) {
    if (operation.mode == RowIdSeekMode::Equal && key_reg.type() == SqlValueType::Integer) {
      bool found = false;
      if (TryPeekSingleRowLookup(operation.cursor, SqlValueAccess::Integer(key_reg), found))
          [[likely]] {
        if (!found) {
          program_counter_ = operation.missing_target.value();
        }
        last_execute_was_pure_fast_ = true;
        return std::nullopt;
      }
    }
    if (auto mat = MaterializePeekSingleRowCursor(operation.cursor, std::nullopt);
        !mat.has_value()) {
      return std::unexpected(std::move(mat.error()));
    }
  }
  runtime.ClearRecordCache();
  if (auto* mut = std::get_if<TableBtreeMutationCursor>(&runtime.storage); mut != nullptr) {
    const RowIdSeekTarget target = ConvertRowIdSeek(key_reg, operation.mode);
    if (target.disposition == RowIdSeekDisposition::Missing) {
      program_counter_ = operation.missing_target.value();
      return std::nullopt;
    }
    const auto position = [&]() -> Result<bool> {
      switch (target.disposition) {
        case RowIdSeekDisposition::Seek:
          return mut->Seek(target.rowid, target.mode);
        case RowIdSeekDisposition::First:
          return mut->First();
        case RowIdSeekDisposition::Last:
          return mut->Seek(std::numeric_limits<std::int64_t>::max(), BtreeSeekMode::LessOrEqual);
        case RowIdSeekDisposition::Missing:
          break;
      }
      return false;
    };
    auto found = position();
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!*found) {
      program_counter_ = operation.missing_target.value();
    }
    return std::nullopt;
  }
  auto& cursor = runtime.VerifiedStorage<TableBtreeCursor>();
  if (operation.mode == RowIdSeekMode::Equal && key_reg.type() == SqlValueType::Integer) {
    const std::int64_t key_int = SqlValueAccess::Integer(key_reg);
    BtreeSeekLocalResult seek_res{};
    if (!cursor.TrySeekEqualLocalFast(key_int, seek_res)) {
      auto found = cursor.SeekWithLocal(key_int, BtreeSeekMode::Equal);
      if (!found.has_value()) {
        return std::unexpected(std::move(found.error()));
      }
      seek_res = *found;
    }
    if (peek_single_row_active_count_ != 0U) {
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    }
    if (!seek_res.found) {
      program_counter_ = operation.missing_target.value();
    } else if (seek_res.has_local && !seek_res.local_payload.empty()) {
      PrimeFastLocalRow(runtime, seek_res.local_payload, seek_res.rowid);
      if (!write_cursors_.empty() && program_->cursor(operation.cursor).database_index == 0U) {
        RecordTableLeafHint(
            PageNumber(program_->cursor(operation.cursor).root_page.value()),
            TableLeafHint{.leaf_page = seek_res.leaf_page, .cell_index = seek_res.cell_index},
            seek_res.rowid);
      }
    }
    return std::nullopt;
  }
  const RowIdSeekTarget target = ConvertRowIdSeek(key_reg, operation.mode);
  if (target.disposition == RowIdSeekDisposition::Missing) {
    program_counter_ = operation.missing_target.value();
    return std::nullopt;
  }
  const auto position = [&]() -> Result<bool> {
    switch (target.disposition) {
      case RowIdSeekDisposition::Seek:
        return cursor.Seek(target.rowid, target.mode);
      case RowIdSeekDisposition::First:
        return cursor.First();
      case RowIdSeekDisposition::Last:
        return cursor.Last();
      case RowIdSeekDisposition::Missing:
        break;
    }
    return false;
  };
  auto found = position();
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    program_counter_ = operation.missing_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const SeekTableRowIdInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  if (runtime.peek_single_row_active) {
    if (operation.without_rowid_pk_count == 0U) {
      const SqlValue& key_reg = Register(operation.key);
      if (key_reg.type() == SqlValueType::Null) {
        runtime.ClearRecordCache();
        runtime.peek_single_row_rowid.reset();
        runtime.row_state = RuntimeCursor::RowState::VirtualNull;
        last_execute_was_pure_fast_ = true;
        return std::nullopt;
      }
      const std::optional<std::int64_t> rowid = key_reg.integer_value();
      if (!rowid.has_value()) {
        return std::unexpected(Error::Create(ErrorCode::Corruption,
                                             "index record contains a non-integer table rowid"));
      }
      bool found = false;
      if (TryPeekSingleRowLookup(operation.cursor, *rowid, found)) [[likely]] {
        if (!found) {
          return std::unexpected(Error::Create(ErrorCode::Corruption,
                                               "index rowid does not resolve to a table record"));
        }
        last_execute_was_pure_fast_ = true;
        return std::nullopt;
      }
    }
    if (auto mat = MaterializePeekSingleRowCursor(operation.cursor, std::nullopt);
        !mat.has_value()) {
      return std::unexpected(std::move(mat.error()));
    }
  }
  runtime.ClearRecordCache();
  if (operation.without_rowid_pk_count > 0U) {
    auto& cursor = runtime.VerifiedStorage<IndexBtreeCursor>();
    const std::span<const SqlValue> key = std::span<const SqlValue>{registers_}.subspan(
        operation.key.value(), operation.without_rowid_pk_count);
    for (const SqlValue& part : key) {
      if (part.type() == SqlValueType::Null) {
        runtime.row_state = RuntimeCursor::RowState::VirtualNull;
        return std::nullopt;
      }
    }
    auto found = cursor.Seek(key, BtreeSeekMode::Equal);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!*found) {
      return std::unexpected(Error::Create(ErrorCode::Corruption,
                                           "index primary key does not resolve to a table record"));
    }
    return std::nullopt;
  }
  auto& cursor = runtime.VerifiedStorage<TableBtreeCursor>();
  const SqlValue& key_reg = Register(operation.key);
  if (key_reg.type() == SqlValueType::Null) {
    runtime.row_state = RuntimeCursor::RowState::VirtualNull;
    return std::nullopt;
  }
  const std::optional<std::int64_t> rowid = key_reg.integer_value();
  if (!rowid.has_value()) {
    return std::unexpected(
        Error::Create(ErrorCode::Corruption, "index record contains a non-integer table rowid"));
  }
  BtreeSeekLocalResult seek_res{};
  if (!cursor.TrySeekEqualLocalFast(*rowid, seek_res)) {
    auto found = cursor.SeekWithLocal(*rowid, BtreeSeekMode::Equal);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    seek_res = *found;
  }
  if (peek_single_row_active_count_ != 0U) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  }
  if (!seek_res.found) {
    return std::unexpected(
        Error::Create(ErrorCode::Corruption, "index rowid does not resolve to a table record"));
  }
  if (seek_res.has_local && !seek_res.local_payload.empty()) {
    PrimeFastLocalRow(runtime, seek_res.local_payload, seek_res.rowid);
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const SeekIndexInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  runtime.ClearRecordCache();
  BtreeSeekMode mode = BtreeSeekMode::Equal;
  switch (operation.mode) {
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
  const std::span<const SqlValue> key = std::span<const SqlValue>{registers_}.subspan(
      operation.first_key.value(), operation.key_count);
  if (const auto* rel = std::get_if<RelationId>(&runtime.storage); rel != nullptr) {
    auto found = Relation(*rel).SeekOrdered(key, mode);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!*found) {
      program_counter_ = operation.missing_target.value();
    } else {
      ByteView local{};
      if (Relation(*rel).TryBorrowCurrentBytes(local)) {
        PrimeFastLocalRow(runtime, local, std::nullopt);
      }
    }
    return std::nullopt;
  }
  auto& cursor = runtime.VerifiedStorage<IndexBtreeCursor>();
  BtreeSeekLocalResult seek_res{};
  bool fast_done = false;
  if (operation.mode == IndexSeekMode::Equal) {
    fast_done = (operation.key_count == 1U && key[0].type() == SqlValueType::Integer)
                    ? cursor.TrySeekInt64EqualLocalFast(SqlValueAccess::Integer(key[0]), seek_res)
                    : cursor.TrySeekEqualLocalFast(key, seek_res);
  } else if (operation.key_count == 1U && key[0].type() == SqlValueType::Integer) {
    if (operation.mode == IndexSeekMode::GreaterOrEqual) {
      fast_done = cursor.TrySeekInt64GeLocalFast(SqlValueAccess::Integer(key[0]), seek_res);
    } else if (operation.mode == IndexSeekMode::LessOrEqual) {
      fast_done = cursor.TrySeekInt64LeLocalFast(SqlValueAccess::Integer(key[0]), seek_res);
    }
  }
  if (!fast_done) {
    auto found = cursor.SeekWithLocal(key, mode);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    seek_res = *found;
  }
  if (peek_single_row_active_count_ != 0U) {
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  }
  if (!seek_res.found) {
    program_counter_ = operation.missing_target.value();
  } else if (seek_res.has_local) {
    PrimeFastLocalRow(runtime, seek_res.local_payload, std::nullopt);
  }
  // Int64 GE/LE fast seek invokes no callbacks and already invalidated prior peek epochs above.
  last_execute_was_pure_fast_ = fast_done;
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckIndexRangeInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  if (runtime.row_state == RuntimeCursor::RowState::Ordinary && operation.key_count == 1U &&
      runtime.has_fast_local_row && runtime.fast_row_counter == fast_row_epoch_ &&
      std::holds_alternative<IndexBtreeCursor>(runtime.storage)) {
    const SqlValue& kv = registers_[operation.first_key.value()];
    const ReadCursorDescriptor& desc = program_->cursor(operation.cursor);
    if (kv.type() == SqlValueType::Integer && !desc.index_columns.empty()) {
      const FastRecordScalar col = TryReadInlineRecordField(
          runtime.row_bytes, 0U, record_options_.schema_format == DatabaseSchemaFormat::Four);
      if (col.kind == FastRecordScalarKind::Integer) {
        const std::int64_t lv = col.integer_value;
        const std::int64_t rv = SqlValueAccess::Integer(kv);
        int cmp = lv < rv ? -1 : (lv > rv ? 1 : 0);
        if (desc.index_columns[0].order == BytecodeSortOrder::Descending) {
          cmp = -cmp;
        }
        MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
        const bool ended = (operation.mode == IndexRangeEndMode::Inclusive && cmp > 0) ||
                           (operation.mode == IndexRangeEndMode::Exclusive && cmp >= 0) ||
                           (operation.mode == IndexRangeEndMode::ReverseInclusive && cmp < 0) ||
                           (operation.mode == IndexRangeEndMode::ReverseExclusive && cmp <= 0);
        if (ended) {
          program_counter_ = operation.end_target.value();
        }
        last_execute_was_pure_fast_ = true;
        return std::nullopt;
      }
    }
  }
  auto restored = RestoreMovedCursor(runtime);
  if (!restored.has_value()) {
    return std::unexpected(std::move(restored.error()));
  }
  if (runtime.row_state == RuntimeCursor::RowState::VirtualNull) {
    runtime.ClearRecordCache();
    program_counter_ = operation.end_target.value();
    return std::nullopt;
  }
  if (runtime.row_state == RuntimeCursor::RowState::DeletedNull) {
    runtime.has_fast_local_row = false;
    runtime.has_fast_rowid = false;
    runtime.fast_columns_ready = false;
    runtime.column_cache_status = 0U;
    runtime.row_bytes = {};
    runtime.columns.Invalidate();
    if (!HasPhysicalNeighbor(runtime)) {
      program_counter_ = operation.end_target.value();
    }
    return std::nullopt;
  }
  const std::span<const SqlValue> key = std::span<const SqlValue>{registers_}.subspan(
      operation.first_key.value(), operation.key_count);
  Result<std::weak_ordering> comparison = std::weak_ordering::equivalent;
  if (const auto* rel = std::get_if<RelationId>(&runtime.storage); rel != nullptr) {
    comparison = Relation(*rel).CompareCurrentOrdered(key);
  } else {
    auto& cursor = runtime.VerifiedStorage<IndexBtreeCursor>();
    assert(cursor.valid());
    comparison = cursor.CompareCurrent(key);
  }
  if (!comparison.has_value()) {
    return std::unexpected(std::move(comparison.error()));
  }
  bool ended = false;
  switch (operation.mode) {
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
    program_counter_ = operation.end_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReadFieldInstruction& operation,
                                 ColumnFunctionConsumer* consumer) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  const ReadCursorDescriptor& descriptor = program_->cursor(operation.cursor);
  const CursorFieldSource& source = descriptor.fields[operation.field.value()];
  if (runtime.row_state == RuntimeCursor::RowState::Ordinary) {
    if (source.kind == CursorFieldSourceKind::Null) {
      SqlValueAccess::SetNull(registers_[operation.output.value()]);
      last_execute_was_pure_fast_ = true;
      return std::nullopt;
    }
    if (source.kind == CursorFieldSourceKind::RecordField && consumer == nullptr &&
        (relation_subtypes_.empty() || !std::holds_alternative<RelationId>(runtime.storage))) {
      bool ready = runtime.has_fast_local_row && runtime.fast_row_counter == fast_row_epoch_;
      if (!ready) {
        ready = TryPopulateFastRowForReadField(operation.cursor, runtime);
      }
      if (ready) {
        std::optional<Error> copy_error;
        const auto status = vm_detail::TryReadFastLocalRecordField(
            runtime, source.record_field, column_cache_counter_,
            record_options_.schema_format == DatabaseSchemaFormat::Four,
            limits_.maximum_value_bytes, registers_[operation.output.value()], copy_error);
        if (status == vm_detail::FastReadFieldStatus::Handled) [[likely]] {
          last_execute_was_pure_fast_ = true;
          return std::nullopt;
        }
        if (status == vm_detail::FastReadFieldStatus::Error) {
          return std::unexpected(copy_error.has_value() ? std::move(*copy_error)
                                                        : Error::OutOfMemory());
        }
      }
    } else if (source.kind == CursorFieldSourceKind::RowId) {
      if ((runtime.has_fast_rowid && runtime.fast_row_counter == fast_row_epoch_) ||
          (TryPopulateFastRowForReadField(operation.cursor, runtime) && runtime.has_fast_rowid)) {
        SqlValueAccess::SetInteger(registers_[operation.output.value()], runtime.fast_rowid);
        last_execute_was_pure_fast_ = true;
        return std::nullopt;
      }
    }
  }
  return ExecuteReadFieldSlow(operation, consumer);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReadRowIdInstruction& operation) {
  RuntimeCursor& runtime = Cursor(operation.cursor);
  if (runtime.row_state == RuntimeCursor::RowState::Ordinary &&
      ((runtime.has_fast_rowid && runtime.fast_row_counter == fast_row_epoch_) ||
       (TryPopulateFastRowForReadField(operation.cursor, runtime) && runtime.has_fast_rowid))) {
    SqlValueAccess::SetInteger(registers_[operation.output.value()], runtime.fast_rowid);
    last_execute_was_pure_fast_ = true;
    return std::nullopt;
  }
  if (runtime.peek_single_row_active) {
    if (runtime.row_state != RuntimeCursor::RowState::Ordinary) {
      return SetNullRegister(operation.output);
    }
    const std::optional<std::int64_t> rid = runtime.peek_single_row_rowid;
    if (auto mat = MaterializePeekSingleRowCursor(operation.cursor, rid); !mat.has_value()) {
      return std::unexpected(std::move(mat.error()));
    }
  }
  auto restored = RestoreMovedCursor(runtime);
  if (!restored.has_value()) {
    return std::unexpected(std::move(restored.error()));
  }
  if (runtime.row_state != RuntimeCursor::RowState::Ordinary) {
    return SetNullRegister(operation.output);
  }
  if (const auto* read_cursor = std::get_if<TableBtreeCursor>(&runtime.storage);
      read_cursor != nullptr) {
    assert(read_cursor->valid());
    auto rowid = read_cursor->rowid();
    if (!rowid.has_value()) {
      return std::unexpected(std::move(rowid.error()));
    }
    return SetRegister(operation.output, *rowid);
  }
  if (auto* mutation_cursor = std::get_if<TableBtreeMutationCursor>(&runtime.storage);
      mutation_cursor != nullptr) {
    assert(mutation_cursor->valid());
    auto rowid = mutation_cursor->rowid();
    if (!rowid.has_value()) {
      return std::unexpected(std::move(rowid.error()));
    }
    return SetRegister(operation.output, *rowid);
  }
  if (auto* vcursor = std::get_if<std::unique_ptr<VirtualTableCursor>>(&runtime.storage);
      vcursor != nullptr) {
    assert(*vcursor != nullptr);
    auto rowid = (*vcursor)->Rowid();
    if (!rowid.has_value()) {
      return std::unexpected(std::move(rowid.error()));
    }
    return SetRegister(operation.output, *rowid);
  }
  assert(std::holds_alternative<RelationId>(runtime.storage) &&
         program_->cursor(operation.cursor).storage == CursorStorageKind::EphemeralTable);
  auto field = ReadRecordField(runtime, 0U, operation.output);
  if (!field.has_value()) {
    return std::unexpected(std::move(field.error()));
  }
  if (!*field) {
    return std::unexpected(
        Error::Create(ErrorCode::Corruption, "materialized row is missing its sequence key"));
  }
  return std::nullopt;
}

DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenAggregateInstruction& operation) {
  RuntimeAggregate& runtime = aggregates_[operation.aggregate.value()];
  assert(runtime.function != nullptr && runtime.collation != nullptr && !runtime.state.has_value());
  runtime.state.emplace(runtime.function->CreateState());
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Open);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const StepAggregateInstruction& operation) {
  RuntimeAggregate& runtime = aggregates_[operation.aggregate.value()];
  assert(runtime.function != nullptr && runtime.collation != nullptr);
  AggregateState& state = VerifiedOpen(runtime.state);
  assert(!state.finalized());
  const AggregateDescriptor& descriptor = program_->aggregate(operation.aggregate);
  const std::span<const SqlValue> arguments =
      descriptor.argument_count == 0U
          ? std::span<const SqlValue>{}
          : std::span<const SqlValue>{registers_}.subspan(operation.first_argument.value(),
                                                          descriptor.argument_count);
  AggregateStepEffect step_effect = AggregateStepEffect::NoRepresentativePreference;
  if (runtime.function->TryStepFast(state, arguments, step_effect)) {
    last_execute_was_pure_fast_ = true;
  } else {
    const AggregateFunctionContext context(*runtime.collation,
                                           ByteCount{limits_.maximum_value_bytes});
    auto effect = runtime.function->Step(state, context, arguments);
    if (!effect.has_value()) {
      return std::unexpected(std::move(effect.error()));
    }
    step_effect = *effect;
  }
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Step);
  if (!operation.effect_output.has_value()) {
    return std::nullopt;
  }
  BytecodeAggregateStepEffect output = BytecodeAggregateStepEffect::NoRepresentativePreference;
  switch (step_effect) {
    case AggregateStepEffect::NoRepresentativePreference:
      break;
    case AggregateStepEffect::KeepRepresentative:
      output = BytecodeAggregateStepEffect::KeepRepresentative;
      break;
    case AggregateStepEffect::ReplaceRepresentative:
      output = BytecodeAggregateStepEffect::ReplaceRepresentative;
      break;
  }
  return SetRegister(*operation.effect_output, static_cast<std::int64_t>(output));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const FinalizeAggregateInstruction& operation) {
  RuntimeAggregate& runtime = aggregates_[operation.aggregate.value()];
  assert(runtime.function != nullptr);
  AggregateState& state = VerifiedOpen(runtime.state);
  assert(!state.finalized());
  if (limits_.maximum_value_bytes >= 8U &&
      runtime.function->TryFinalizeFast(state, registers_[operation.output.value()])) [[likely]] {
    MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Finalize);
    return std::nullopt;
  }
  bool overflowed = false;
  auto result =
      runtime.function->Finalize(state, runtime.defer_integer_overflow ? &overflowed : nullptr);
  if (!result.has_value()) {
    return std::unexpected(std::move(result.error()));
  }
  if (overflowed) {
    deferred_sum_overflow_ = true;
  }
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Finalize);
  return SetRegister(operation.output, std::move(*result));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ResetAggregateInstruction& operation) {
  RuntimeAggregate& runtime = aggregates_[operation.aggregate.value()];
  AggregateState& state = VerifiedOpen(runtime.state);
  assert(state.finalized());
  state.Reset();
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Reset);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseAggregateInstruction& operation) {
  RuntimeAggregate& runtime = aggregates_[operation.aggregate.value()];
  assert(VerifiedOpen(runtime.state).finalized());
  runtime.state.reset();
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Close);
  return std::nullopt;
}

}  // namespace modern_sqlite
