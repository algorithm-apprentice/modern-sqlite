#include "program_internal.hpp"

namespace modern_sqlite::bytecode_detail {
namespace {

[[nodiscard]] bool IsValid(TypeAffinity affinity) noexcept {
  switch (affinity) {
    case TypeAffinity::kNone:
    case TypeAffinity::kBlob:
    case TypeAffinity::kText:
    case TypeAffinity::kNumeric:
    case TypeAffinity::kInteger:
    case TypeAffinity::kReal:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(TableRecordAffinityMode mode) noexcept {
  switch (mode) {
    case TableRecordAffinityMode::kApplyColumnAffinity:
    case TableRecordAffinityMode::kAffinityPreapplied:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(CastTarget target) noexcept {
  switch (target) {
    case CastTarget::kInteger:
    case CastTarget::kReal:
    case CastTarget::kNumeric:
    case CastTarget::kText:
    case CastTarget::kBlob:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(SqlComparison comparison) noexcept {
  switch (comparison) {
    case SqlComparison::kEqual:
    case SqlComparison::kNotEqual:
    case SqlComparison::kLess:
    case SqlComparison::kLessEqual:
    case SqlComparison::kGreater:
    case SqlComparison::kGreaterEqual:
    case SqlComparison::kIs:
    case SqlComparison::kIsNot:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(CursorStorageKind kind) noexcept {
  switch (kind) {
    case CursorStorageKind::kRowIdTable:
    case CursorStorageKind::kIndex:
    case CursorStorageKind::kEphemeralIndex:
    case CursorStorageKind::kEphemeralTable:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(WriteCursorStorageKind kind) noexcept {
  switch (kind) {
    case WriteCursorStorageKind::kRowIdTable:
    case WriteCursorStorageKind::kIndex:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(ProgramStatementKind kind) noexcept {
  switch (kind) {
    case ProgramStatementKind::kSelect:
    case ProgramStatementKind::kInsert:
    case ProgramStatementKind::kUpdate:
    case ProgramStatementKind::kDelete:
    case ProgramStatementKind::kCreateTable:
    case ProgramStatementKind::kCreateIndex:
    case ProgramStatementKind::kAnalyze:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(Stat1ClearScope scope) noexcept {
  switch (scope) {
    case Stat1ClearScope::kDatabase:
    case Stat1ClearScope::kTable:
    case Stat1ClearScope::kIndex:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(Stat1IndexPolicy policy) noexcept {
  switch (policy) {
    case Stat1IndexPolicy::Ordinary:
    case Stat1IndexPolicy::UniqueNullable:
    case Stat1IndexPolicy::UniqueNotNull:
    case Stat1IndexPolicy::PrimaryWithoutRowid:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(ProgramTransactionAccess access) noexcept {
  switch (access) {
    case ProgramTransactionAccess::kRead:
    case ProgramTransactionAccess::kWrite:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(ProgramRollbackMode mode) noexcept {
  switch (mode) {
    case ProgramRollbackMode::kTransaction:
    case ProgramRollbackMode::kStatement:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(CursorFieldSourceKind kind) noexcept {
  switch (kind) {
    case CursorFieldSourceKind::kRecordField:
    case CursorFieldSourceKind::kRowId:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(MissingFieldValueKind kind) noexcept {
  switch (kind) {
    case MissingFieldValueKind::kNull:
    case MissingFieldValueKind::kConstant:
    case MissingFieldValueKind::kUnsupported:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(BytecodeSortOrder order) noexcept {
  switch (order) {
    case BytecodeSortOrder::kAscending:
    case BytecodeSortOrder::kDescending:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(BytecodeNullPlacement placement) noexcept {
  switch (placement) {
    case BytecodeNullPlacement::kFirst:
    case BytecodeNullPlacement::kLast:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(RelationInsertMode mode) noexcept {
  switch (mode) {
    case RelationInsertMode::kKeepExisting:
    case RelationInsertMode::kReplaceExisting:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(RowIdSeekMode mode) noexcept {
  switch (mode) {
    case RowIdSeekMode::kEqual:
    case RowIdSeekMode::kGreaterOrEqual:
    case RowIdSeekMode::kGreater:
    case RowIdSeekMode::kLessOrEqual:
    case RowIdSeekMode::kLess:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(IndexSeekMode mode) noexcept {
  switch (mode) {
    case IndexSeekMode::kEqual:
    case IndexSeekMode::kGreaterOrEqual:
    case IndexSeekMode::kGreater:
    case IndexSeekMode::kLessOrEqual:
    case IndexSeekMode::kLess:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(IndexRangeEndMode mode) noexcept {
  switch (mode) {
    case IndexRangeEndMode::kInclusive:
    case IndexRangeEndMode::kExclusive:
    case IndexRangeEndMode::kReverseInclusive:
    case IndexRangeEndMode::kReverseExclusive:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(UnaryOperation operation) noexcept {
  switch (operation) {
    case UnaryOperation::kNegate:
    case UnaryOperation::kBitwiseNot:
    case UnaryOperation::kLogicalNot:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(BinaryOperation operation) noexcept {
  switch (operation) {
    case BinaryOperation::kAdd:
    case BinaryOperation::kSubtract:
    case BinaryOperation::kMultiply:
    case BinaryOperation::kDivide:
    case BinaryOperation::kRemainder:
    case BinaryOperation::kConcatenate:
    case BinaryOperation::kBitwiseAnd:
    case BinaryOperation::kBitwiseOr:
    case BinaryOperation::kShiftLeft:
    case BinaryOperation::kShiftRight:
    case BinaryOperation::kLogicalAnd:
    case BinaryOperation::kLogicalOr:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(JumpCondition condition) noexcept {
  switch (condition) {
    case JumpCondition::kIfTrue:
    case JumpCondition::kIfFalse:
    case JumpCondition::kIfTrueOrNull:
    case JumpCondition::kIfFalseOrNull:
    case JumpCondition::kIfNull:
    case JumpCondition::kIfNotNull:
      return true;
  }
  return false;
}

template <typename T>
inline constexpr bool kIsControlAndValues =
    std::is_same_v<T, ApplyAffinityInstruction> || std::is_same_v<T, BinaryInstruction> ||
    std::is_same_v<T, CallScalarInstruction> || std::is_same_v<T, CallSubroutineInstruction> ||
    std::is_same_v<T, CancelCoroutineInstruction> || std::is_same_v<T, CastInstruction> ||
    std::is_same_v<T, CompareInstruction> || std::is_same_v<T, CopyInstruction> ||
    std::is_same_v<T, EncodeRecordInstruction> || std::is_same_v<T, EndCoroutineInstruction> ||
    std::is_same_v<T, HaltInstruction> || std::is_same_v<T, InitCoroutineInstruction> ||
    std::is_same_v<T, JumpIfInstruction> || std::is_same_v<T, JumpInstruction> ||
    std::is_same_v<T, LoadConstantInstruction> || std::is_same_v<T, LoadParameterInstruction> ||
    std::is_same_v<T, MoveInstruction> || std::is_same_v<T, MustBeIntegerInstruction> ||
    std::is_same_v<T, OnceInstruction> || std::is_same_v<T, RealAffinityInstruction> ||
    std::is_same_v<T, RealStorageAffinityInstruction> || std::is_same_v<T, ResultRowInstruction> ||
    std::is_same_v<T, ResumeCoroutineInstruction> ||
    std::is_same_v<T, ReturnSubroutineInstruction> || std::is_same_v<T, UnaryInstruction> ||
    std::is_same_v<T, YieldCoroutineInstruction>;

template <typename T>
inline constexpr bool kIsCursorInstructions =
    std::is_same_v<T, AppendRowIdListInstruction> ||
    std::is_same_v<T, CallColumnScalarInstruction> ||
    std::is_same_v<T, CheckIndexRangeInstruction> || std::is_same_v<T, ClearRowIdListInstruction> ||
    std::is_same_v<T, CloseCursorInstruction> || std::is_same_v<T, CloseWriteCursorInstruction> ||
    std::is_same_v<T, LastInstruction> || std::is_same_v<T, NextInstruction> ||
    std::is_same_v<T, NextRelationPrefixInstruction> ||
    std::is_same_v<T, NextRowIdListInstruction> || std::is_same_v<T, NullRowInstruction> ||
    std::is_same_v<T, OpenMutationCursorInstruction> ||
    std::is_same_v<T, OpenReadCursorInstruction> || std::is_same_v<T, OpenWriteCursorInstruction> ||
    std::is_same_v<T, PreviousInstruction> || std::is_same_v<T, ReadFieldInstruction> ||
    std::is_same_v<T, ReadRowIdInstruction> || std::is_same_v<T, RewindInstruction> ||
    std::is_same_v<T, RewindRowIdListInstruction> || std::is_same_v<T, SeekIndexInstruction> ||
    std::is_same_v<T, SeekRelationPrefixInstruction> || std::is_same_v<T, SeekRowIdInstruction> ||
    std::is_same_v<T, SeekTableRowIdInstruction>;

template <typename T>
inline constexpr bool kIsMutationAndSchemaInstructions =
    std::is_same_v<T, BuildTableRecordInstruction> ||
    std::is_same_v<T, CheckInsertRowIdInstruction> ||
    std::is_same_v<T, CheckUniqueIndexInstruction> ||
    std::is_same_v<T, CheckUpdateRowIdInstruction> || std::is_same_v<T, ClearStat1Instruction> ||
    std::is_same_v<T, ComputeIndexStat1Instruction> ||
    std::is_same_v<T, ComputeTableStat1Instruction> ||
    std::is_same_v<T, CreateIndexRootInstruction> ||
    std::is_same_v<T, CreateTableRootInstruction> ||
    std::is_same_v<T, DeleteCurrentTableInstruction> || std::is_same_v<T, DeleteIndexInstruction> ||
    std::is_same_v<T, DeleteTableInstruction> ||
    std::is_same_v<T, EnsureDatabaseInitializedInstruction> ||
    std::is_same_v<T, IncrementSchemaCookieInstruction> ||
    std::is_same_v<T, InsertIndexInstruction> || std::is_same_v<T, InsertSorterIndexInstruction> ||
    std::is_same_v<T, InsertTableInstruction> || std::is_same_v<T, ResolveInsertRowIdInstruction> ||
    std::is_same_v<T, UpdateCurrentTableInstruction> || std::is_same_v<T, UpdateTableInstruction>;

template <typename T>
inline constexpr bool kIsSorterAndTopNInstructions =
    std::is_same_v<T, CheckTopNInstruction> || std::is_same_v<T, CloseSorterInstruction> ||
    std::is_same_v<T, CloseTopNInstruction> || std::is_same_v<T, InsertEncodedSorterInstruction> ||
    std::is_same_v<T, InsertEncodedTopNInstruction> || std::is_same_v<T, InsertSorterInstruction> ||
    std::is_same_v<T, InsertTopNInstruction> || std::is_same_v<T, NextSorterInstruction> ||
    std::is_same_v<T, NextTopNInstruction> || std::is_same_v<T, OpenSorterInstruction> ||
    std::is_same_v<T, OpenTopNInstruction> || std::is_same_v<T, ReadSorterFieldInstruction> ||
    std::is_same_v<T, ReadTopNFieldInstruction> || std::is_same_v<T, ResetSorterInstruction> ||
    std::is_same_v<T, ResetTopNInstruction> || std::is_same_v<T, RewindSorterInstruction> ||
    std::is_same_v<T, RewindTopNInstruction>;

template <typename T>
inline constexpr bool kIsRelationAndAggregateInstructions =
    std::is_same_v<T, CheckRelationLookupInstruction> ||
    std::is_same_v<T, CheckRelationMembershipInstruction> ||
    std::is_same_v<T, CloseAggregateInstruction> || std::is_same_v<T, CloseRelationInstruction> ||
    std::is_same_v<T, CompareRecordsInstruction> ||
    std::is_same_v<T, ContainsRelationInstruction> ||
    std::is_same_v<T, DeleteRelationInstruction> ||
    std::is_same_v<T, FinalizeAggregateInstruction> ||
    std::is_same_v<T, InsertRelationInstruction> || std::is_same_v<T, NextRelationInstruction> ||
    std::is_same_v<T, OpenAggregateInstruction> || std::is_same_v<T, OpenRelationInstruction> ||
    std::is_same_v<T, PopRelationInstruction> ||
    std::is_same_v<T, ProbeRelationMembershipInstruction> ||
    std::is_same_v<T, ReadRelationFieldInstruction> ||
    std::is_same_v<T, ResetAggregateInstruction> || std::is_same_v<T, ResetRelationInstruction> ||
    std::is_same_v<T, RewindRelationInstruction> || std::is_same_v<T, SealRelationInstruction> ||
    std::is_same_v<T, StepAggregateInstruction> || std::is_same_v<T, EvaluateWindowInstruction>;

class InstructionChecker final {
 public:
  InstructionChecker(const ProgramInput& input_program,
                     std::optional<InstructionOwnership> ownership_state) noexcept
      : input(input_program), ownership(ownership_state) {}

  [[nodiscard]] ProgramResult<void> Run() {
    const bool has_null_rows =
        std::ranges::any_of(input.instructions, [](const Instruction& instruction) {
          return std::holds_alternative<NullRowInstruction>(instruction);
        });
    mutation_cursor_ids.assign(has_null_rows ? input.cursors.size() : 0U, false);
    if (has_null_rows) {
      for (const Instruction& instruction : input.instructions) {
        if (const auto* mutation = std::get_if<OpenMutationCursorInstruction>(&instruction);
            mutation != nullptr && mutation->cursor.value() < mutation_cursor_ids.size()) {
          mutation_cursor_ids[mutation->cursor.value()] = true;
        }
      }
    }
    for (std::size_t index = 0; index < input.instructions.size(); ++index) {
      const auto checked = std::visit(
          [&](const auto& operation) -> ProgramResult<void> {
            return CheckOperation(operation, index);
          },
          input.instructions[index]);
      if (!checked) {
        return checked;
      }
    }
    return {};
  }

 private:
  template <typename Id>
  [[nodiscard]] ProgramResult<void> CheckOwner(std::span<std::optional<std::uint32_t>> owners,
                                               Id id, std::size_t instruction) {
    if (!ownership.has_value()) {
      return {};
    }
    const std::uint32_t region = ownership->regions[instruction];
    auto& owner = owners[id.value()];
    if (owner.has_value() && *owner != region) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidSubroutineControl, instruction, id.value()));
    }
    owner = region;
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckRegister(RegisterId id, std::size_t instruction) const {
    if (id.value() >= input.register_count) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidRegister, instruction, id.value()));
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckRange(RegisterId first, std::uint32_t count,
                                               InstructionAddress instruction) const {
    const std::uint64_t begin = first.value();
    const std::uint64_t end = begin + count;
    if (begin > input.register_count || end > input.register_count) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidRegisterRange, instruction.value(), end));
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckCursor(
      CursorId id, std::size_t instruction,
      CursorOperandAccess access = CursorOperandAccess::Exclusive) {
    if (id.value() >= input.cursors.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursor, instruction, id.value()));
    }
    if (ownership.has_value() &&
        (access == CursorOperandAccess::Exclusive || input.coroutines.empty())) {
      const InstructionOwnership active_ownership = *ownership;
      if (auto checked = CheckOwner(active_ownership.cursors, id, instruction); !checked) {
        return checked;
      }
      if (const auto relation = input.cursors[id.value()].relation; relation.has_value()) {
        return CheckOwner(active_ownership.relations, *relation, instruction);
      }
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckWriteCursor(WriteCursorId id, std::size_t instruction) {
    if (id.value() >= input.write_cursors.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursor, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->write_cursors, id, instruction)
                                 : ProgramResult<void>{};
  }

  [[nodiscard]] ProgramResult<void> CheckSorter(SorterId id, std::size_t instruction) {
    if (id.value() >= input.sorters.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidSorter, instruction, id.value()));
    }
    if (ownership.has_value()) {
      const InstructionOwnership active_ownership = *ownership;
      if (auto checked = CheckOwner(active_ownership.sorters, id, instruction); !checked) {
        return checked;
      }
      if (const auto refill_cursor = input.sorters[id.value()].index_refill_cursor;
          refill_cursor.has_value()) {
        return CheckOwner(active_ownership.write_cursors, *refill_cursor, instruction);
      }
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckTopN(TopNId id, std::size_t instruction) {
    if (id.value() >= input.top_ns.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidTopN, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->top_ns, id, instruction)
                                 : ProgramResult<void>{};
  }

  [[nodiscard]] ProgramResult<void> CheckRelation(RelationId id, std::size_t instruction) {
    if (id.value() >= input.relations.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidRelation, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->relations, id, instruction)
                                 : ProgramResult<void>{};
  }

  [[nodiscard]] ProgramResult<void> CheckRecordComparison(RecordComparisonId id,
                                                          std::size_t instruction) const {
    if (id.value() >= input.record_comparisons.size()) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidRecordComparison, instruction, id.value()));
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckAggregate(AggregateId id, std::size_t instruction) {
    if (id.value() >= input.aggregates.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregate, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->aggregates, id, instruction)
                                 : ProgramResult<void>{};
  }

  [[nodiscard]] ProgramResult<void> CheckSymbol(SymbolId id, std::size_t instruction) const {
    if (id.value() >= input.symbols.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidSymbol, instruction, id.value()));
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckTarget(InstructionAddress address,
                                                std::size_t instruction) const {
    if (address.value() >= input.instructions.size()) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidBranchTarget, instruction, address.value()));
    }
    return {};
  }

  template <typename Operation>
  [[nodiscard]] ProgramResult<void> CheckOperation(const Operation& operation, std::size_t index) {
    if constexpr (kIsControlAndValues<Operation>) {
      return CheckControlAndValues(operation, index);
    } else if constexpr (kIsCursorInstructions<Operation>) {
      return CheckCursorInstructions(operation, index);
    } else if constexpr (kIsMutationAndSchemaInstructions<Operation>) {
      return CheckMutationAndSchemaInstructions(operation, index);
    } else if constexpr (kIsSorterAndTopNInstructions<Operation>) {
      return CheckSorterAndTopNInstructions(operation, index);
    } else if constexpr (kIsRelationAndAggregateInstructions<Operation>) {
      return CheckRelationAndAggregateInstructions(operation, index);
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }

  template <typename Operation>
  [[nodiscard]] ProgramResult<void> CheckControlAndValues(const Operation& operation,
                                                          std::size_t index) {
    if constexpr (std::is_same_v<Operation, HaltInstruction>) {
      return {};
    } else if constexpr (std::is_same_v<Operation, CallSubroutineInstruction> ||
                         std::is_same_v<Operation, ReturnSubroutineInstruction>) {
      if (operation.subroutine.value() >= input.subroutines.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidSubroutine, index, operation.subroutine.value()));
      }
      return {};
    } else if constexpr (std::is_same_v<Operation, InitCoroutineInstruction> ||
                         std::is_same_v<Operation, ResumeCoroutineInstruction> ||
                         std::is_same_v<Operation, YieldCoroutineInstruction> ||
                         std::is_same_v<Operation, EndCoroutineInstruction> ||
                         std::is_same_v<Operation, CancelCoroutineInstruction>) {
      if (operation.coroutine.value() >= input.coroutines.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCoroutine, index, operation.coroutine.value()));
      }
      if constexpr (std::is_same_v<Operation, ResumeCoroutineInstruction>) {
        if (operation.first_destination.has_value()) {
          const auto& descriptor = input.coroutines[operation.coroutine.value()];
          if (auto range = CheckRange(*operation.first_destination, descriptor.output_count,
                                      InstructionAddress{static_cast<std::uint32_t>(index)});
              !range) {
            return range;
          }
          const std::uint64_t source = descriptor.first_output.value();
          const std::uint64_t destination = operation.first_destination->value();
          if (source < destination + descriptor.output_count &&
              destination < source + descriptor.output_count) {
            return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index));
          }
        }
        return CheckTarget(operation.exhausted_target, index);
      } else {
        return {};
      }
    } else if constexpr (std::is_same_v<Operation, LoadConstantInstruction>) {
      if (operation.constant.value() >= input.constants.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidConstant, index, operation.constant.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, LoadParameterInstruction>) {
      if (operation.parameter.value() >= input.parameter_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidParameter, index, operation.parameter.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CopyInstruction>) {
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, EncodeRecordInstruction>) {
      if (operation.value_count == 0U) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index));
      }
      if (auto result = CheckRange(operation.first_value, operation.value_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      if (auto result = CheckRegister(operation.output, index); !result) {
        return result;
      }
      if (operation.output.value() >= operation.first_value.value() &&
          operation.output.value() - operation.first_value.value() < operation.value_count) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index));
      }
      return {};
    } else if constexpr (std::is_same_v<Operation, MoveInstruction>) {
      if (operation.count == 0U) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index));
      }
      const InstructionAddress address{static_cast<std::uint32_t>(index)};
      if (auto result = CheckRange(operation.first_input, operation.count, address); !result) {
        return result;
      }
      if (auto result = CheckRange(operation.first_output, operation.count, address); !result) {
        return result;
      }
      if (operation.first_input.value() < operation.first_output.value() + operation.count &&
          operation.first_output.value() < operation.first_input.value() + operation.count) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index));
      }
      return {};
    } else if constexpr (std::is_same_v<Operation, UnaryInstruction>) {
      if (!IsValid(operation.operation)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, BinaryInstruction>) {
      if (!IsValid(operation.operation)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (auto result = CheckRegister(operation.left, index); !result) {
        return result;
      }
      if (auto result = CheckRegister(operation.right, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, ApplyAffinityInstruction>) {
      if (!IsValid(operation.affinity)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, MustBeIntegerInstruction> ||
                         std::is_same_v<Operation, RealAffinityInstruction> ||
                         std::is_same_v<Operation, RealStorageAffinityInstruction>) {
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CastInstruction>) {
      if (!IsValid(operation.target)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CompareInstruction>) {
      if (!IsValid(operation.comparison) || !IsValid(operation.affinity)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (auto result = CheckSymbol(operation.collation, index); !result) {
        return result;
      }
      if (auto result = CheckRegister(operation.left, index); !result) {
        return result;
      }
      if (auto result = CheckRegister(operation.right, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CallScalarInstruction>) {
      if (auto result = CheckSymbol(operation.function, index); !result) {
        return result;
      }
      if (auto result = CheckSymbol(operation.collation, index); !result) {
        return result;
      }
      if (auto result = CheckRange(operation.first_argument, operation.argument_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, JumpInstruction>) {
      return CheckTarget(operation.target, index);
    } else if constexpr (std::is_same_v<Operation, JumpIfInstruction>) {
      if (!IsValid(operation.condition)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckTarget(operation.target, index);
    } else if constexpr (std::is_same_v<Operation, OnceInstruction>) {
      if (operation.site.value() >= input.once_site_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidOnceSite, index, operation.site.value()));
      }
      return CheckTarget(operation.already_seen_target, index);
    } else if constexpr (std::is_same_v<Operation, ResultRowInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kSelect) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (operation.count != input.result_columns.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kResultShapeMismatch, index, operation.count));
      }
      return CheckRange(operation.first, operation.count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }
  template <typename Operation>
  [[nodiscard]] ProgramResult<void> CheckCursorInstructions(const Operation& operation,
                                                            std::size_t index) {
    if constexpr (std::is_same_v<Operation, OpenReadCursorInstruction> ||
                  std::is_same_v<Operation, CloseCursorInstruction>) {
      return CheckCursor(operation.cursor, index);
    } else if constexpr (std::is_same_v<Operation, NullRowInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (mutation_cursor_ids[operation.cursor.value()]) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index, operation.cursor.value()));
      }
      return {};
    } else if constexpr (std::is_same_v<Operation, OpenMutationCursorInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kDelete &&
          input.statement_kind != ProgramStatementKind::kUpdate) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (input.transaction_access != ProgramTransactionAccess::kWrite) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::kRowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kRowIdOperationRequiresRowIdTable, index,
                                       operation.cursor.value()));
      }
      return ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, OpenWriteCursorInstruction>) {
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].pending_root) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, CloseWriteCursorInstruction>) {
      return CheckWriteCursor(operation.cursor, index);
    } else if constexpr (std::is_same_v<Operation, RewindInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralIndex) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, NextInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralIndex) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, LastInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralIndex) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, PreviousInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralIndex) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.previous_target, index);
    } else if constexpr (std::is_same_v<Operation, ClearRowIdListInstruction>) {
      return ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, AppendRowIdListInstruction>) {
      return CheckRegister(operation.input, index);
    } else if constexpr (std::is_same_v<Operation, RewindRowIdListInstruction>) {
      if (auto result = CheckRegister(operation.output, index); !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, NextRowIdListInstruction>) {
      if (auto result = CheckRegister(operation.output, index); !result) {
        return result;
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, SeekRowIdInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (!IsValid(operation.mode)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::kRowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kRowIdOperationRequiresRowIdTable, index,
                                       operation.cursor.value()));
      }
      if (auto result = CheckRegister(operation.key, index); !result) {
        return result;
      }
      return CheckTarget(operation.missing_target, index);
    } else if constexpr (std::is_same_v<Operation, SeekTableRowIdInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::kRowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kRowIdOperationRequiresRowIdTable, index,
                                       operation.cursor.value()));
      }
      return CheckRegister(operation.key, index);
    } else if constexpr (std::is_same_v<Operation, SeekIndexInstruction> ||
                         std::is_same_v<Operation, CheckIndexRangeInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (!IsValid(operation.mode)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::kIndex) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kIndexOperationRequiresIndex, index,
                                       operation.cursor.value()));
      }
      const ReadCursorDescriptor& cursor = input.cursors[operation.cursor.value()];
      if (operation.key_count == 0U || operation.key_count > cursor.index_columns.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.key_count));
      }
      if (auto result = CheckRange(operation.first_key, operation.key_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      if constexpr (std::is_same_v<Operation, SeekIndexInstruction>) {
        return CheckTarget(operation.missing_target, index);
      } else {
        return CheckTarget(operation.end_target, index);
      }
    } else if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction> ||
                         std::is_same_v<Operation, NextRelationPrefixInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      const ReadCursorDescriptor& cursor = input.cursors[operation.cursor.value()];
      if (cursor.storage != CursorStorageKind::kEphemeralIndex || !cursor.relation.has_value()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      const OrderingRecordDescriptor& relation = input.relations[cursor.relation->value()];
      if (operation.key_count == 0U || operation.key_count > relation.key_field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.key_count));
      }
      if (auto result = CheckRange(operation.first_key, operation.key_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction>) {
        return CheckTarget(operation.missing_target, index);
      } else {
        return CheckTarget(operation.next_target, index);
      }
    } else if constexpr (std::is_same_v<Operation, ReadFieldInstruction> ||
                         std::is_same_v<Operation, CallColumnScalarInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index, CursorOperandAccess::ReadOnly);
          !result) {
        return result;
      }
      if (operation.field.value() >= input.cursors[operation.cursor.value()].fields.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidField, index, operation.field.value()));
      }
      if constexpr (std::is_same_v<Operation, ReadFieldInstruction>) {
        if (operation.missing_value_affinity.has_value() &&
            !IsValid(*operation.missing_value_affinity)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
        }
      } else {
        if (auto result = CheckSymbol(operation.function, index); !result) {
          return result;
        }
        if (auto result = CheckRegister(operation.argument, index); !result) {
          return result;
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, ReadRowIdInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index, CursorOperandAccess::ReadOnly);
          !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::kRowIdTable &&
          input.cursors[operation.cursor.value()].storage != CursorStorageKind::kEphemeralTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kRowIdOperationRequiresRowIdTable, index,
                                       operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }
  template <typename Operation>
  [[nodiscard]] ProgramResult<void> CheckMutationAndSchemaInstructions(const Operation& operation,
                                                                       std::size_t index) {
    if constexpr (std::is_same_v<Operation, ResolveInsertRowIdInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kInsert &&
          input.statement_kind != ProgramStatementKind::kCreateTable &&
          input.statement_kind != ProgramStatementKind::kCreateIndex &&
          input.statement_kind != ProgramStatementKind::kAnalyze) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::kRowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CheckInsertRowIdInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kInsert) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::kRowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.rowid, index);
    } else if constexpr (std::is_same_v<Operation, CheckUpdateRowIdInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kUpdate) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::kRowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (auto result = CheckRegister(operation.old_rowid, index); !result) {
        return result;
      }
      return CheckRegister(operation.new_rowid, index);
    } else if constexpr (std::is_same_v<Operation, BuildTableRecordInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kInsert &&
          input.statement_kind != ProgramStatementKind::kUpdate &&
          input.statement_kind != ProgramStatementKind::kCreateTable &&
          input.statement_kind != ProgramStatementKind::kCreateIndex &&
          input.statement_kind != ProgramStatementKind::kAnalyze) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (!IsValid(operation.affinity_mode)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::kRowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (operation.value_count != input.write_cursors[operation.cursor.value()].columns.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.value_count));
      }
      if (auto result = CheckRange(operation.first_value, operation.value_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CheckUniqueIndexInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kInsert &&
          input.statement_kind != ProgramStatementKind::kUpdate &&
          input.statement_kind != ProgramStatementKind::kCreateIndex) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::kIndex || !cursor.unique) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (operation.key_count != cursor.key_term_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.key_count));
      }
      if (auto result = CheckRange(operation.first_key, operation.key_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      if (operation.ignored_rowid.has_value()) {
        return CheckRegister(*operation.ignored_rowid, index);
      }
      return ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, InsertIndexInstruction> ||
                         std::is_same_v<Operation, DeleteIndexInstruction>) {
      const bool insert = std::is_same_v<Operation, InsertIndexInstruction>;
      if ((insert && input.statement_kind != ProgramStatementKind::kInsert &&
           input.statement_kind != ProgramStatementKind::kUpdate &&
           input.statement_kind != ProgramStatementKind::kCreateIndex) ||
          (!insert && input.statement_kind != ProgramStatementKind::kDelete &&
           input.statement_kind != ProgramStatementKind::kUpdate)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::kIndex ||
          operation.value_count != cursor.index_columns.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, InsertSorterIndexInstruction>) {
      if (auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      if (!input.sorters[operation.sorter.value()].index_refill_cursor.has_value()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index, operation.sorter.value()));
      }
      return ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, InsertTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kInsert &&
          input.statement_kind != ProgramStatementKind::kCreateTable &&
          input.statement_kind != ProgramStatementKind::kCreateIndex &&
          input.statement_kind != ProgramStatementKind::kAnalyze) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::kRowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (auto result = CheckRegister(operation.rowid, index); !result) {
        return result;
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, DeleteTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kDelete) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::kRowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.rowid, index);
    } else if constexpr (std::is_same_v<Operation, DeleteCurrentTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kDelete) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::kRowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kRowIdOperationRequiresRowIdTable, index,
                                       operation.cursor.value()));
      }
      return CheckTarget(operation.exhausted_target, index);
    } else if constexpr (std::is_same_v<Operation, UpdateCurrentTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kUpdate) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::kRowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kRowIdOperationRequiresRowIdTable, index,
                                       operation.cursor.value()));
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, UpdateTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kUpdate) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::kRowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (auto result = CheckRegister(operation.old_rowid, index); !result) {
        return result;
      }
      if (auto result = CheckRegister(operation.new_rowid, index); !result) {
        return result;
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, EnsureDatabaseInitializedInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kCreateTable ||
          input.transaction_access != ProgramTransactionAccess::kWrite) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      return ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, CreateTableRootInstruction>) {
      const bool create_table = input.statement_kind == ProgramStatementKind::kCreateTable &&
                                !operation.cursor.has_value();
      const bool analyze =
          input.statement_kind == ProgramStatementKind::kAnalyze && operation.cursor.has_value();
      if ((!create_table && !analyze) ||
          input.transaction_access != ProgramTransactionAccess::kWrite) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (operation.cursor.has_value()) {
        if (auto result = CheckWriteCursor(*operation.cursor, index); !result) {
          return result;
        }
        const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor->value()];
        if (cursor.storage != WriteCursorStorageKind::kRowIdTable || !cursor.pending_root) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index,
                                         operation.cursor->value()));
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CreateIndexRootInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kCreateIndex ||
          input.transaction_access != ProgramTransactionAccess::kWrite) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::kIndex || !cursor.pending_root) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, ClearStat1Instruction>) {
      if (input.statement_kind != ProgramStatementKind::kAnalyze || !IsValid(operation.scope)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::kRowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if ((operation.scope == Stat1ClearScope::kDatabase) != !operation.name.has_value()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidRegister, index));
      }
      return operation.name.has_value() ? CheckRegister(*operation.name, index)
                                        : ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, ComputeIndexStat1Instruction>) {
      if (input.statement_kind != ProgramStatementKind::kAnalyze) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (!IsValid(operation.policy)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      const ReadCursorDescriptor& cursor = input.cursors[operation.cursor.value()];
      if (cursor.storage != CursorStorageKind::kIndex || operation.key_term_count == 0U ||
          operation.key_term_count > cursor.index_columns.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, ComputeTableStat1Instruction>) {
      if (input.statement_kind != ProgramStatementKind::kAnalyze) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::kRowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, IncrementSchemaCookieInstruction>) {
      if ((input.statement_kind != ProgramStatementKind::kCreateTable &&
           input.statement_kind != ProgramStatementKind::kCreateIndex &&
           input.statement_kind != ProgramStatementKind::kAnalyze) ||
          input.transaction_access != ProgramTransactionAccess::kWrite) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      return CheckRegister(operation.output, index);
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }
  template <typename Operation>
  [[nodiscard]] ProgramResult<void> CheckSorterAndTopNInstructions(const Operation& operation,
                                                                   std::size_t index) {
    if constexpr (std::is_same_v<Operation, OpenSorterInstruction> ||
                  std::is_same_v<Operation, ResetSorterInstruction> ||
                  std::is_same_v<Operation, CloseSorterInstruction>) {
      return CheckSorter(operation.sorter, index);
    } else if constexpr (std::is_same_v<Operation, InsertSorterInstruction>) {
      if (auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.sorters[operation.sorter.value()];
      if (operation.value_count != descriptor.field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, InsertEncodedSorterInstruction>) {
      if (auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, RewindSorterInstruction>) {
      if (auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadSorterFieldInstruction>) {
      if (auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      if (operation.field >= input.sorters[operation.sorter.value()].field_count) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextSorterInstruction>) {
      if (auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, OpenTopNInstruction>) {
      if (auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      return CheckRegister(operation.bound, index);
    } else if constexpr (std::is_same_v<Operation, CheckTopNInstruction>) {
      if (auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.top_ns[operation.top_n.value()];
      if (operation.key_count != descriptor.key_field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.key_count));
      }
      if (auto result = CheckRange(operation.first_key, operation.key_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckTarget(operation.rejected_target, index);
    } else if constexpr (std::is_same_v<Operation, InsertTopNInstruction>) {
      if (auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.top_ns[operation.top_n.value()];
      if (operation.value_count != descriptor.field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, InsertEncodedTopNInstruction>) {
      if (auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, RewindTopNInstruction>) {
      if (auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadTopNFieldInstruction>) {
      if (auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      if (operation.field >= input.top_ns[operation.top_n.value()].field_count) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextTopNInstruction>) {
      if (auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, ResetTopNInstruction>) {
      if (auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      return operation.residual_bound.has_value() ? CheckRegister(*operation.residual_bound, index)
                                                  : std::expected<void, ProgramError>{};
    } else if constexpr (std::is_same_v<Operation, CloseTopNInstruction>) {
      return CheckTopN(operation.top_n, index);
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }
  template <typename Operation>
  [[nodiscard]] ProgramResult<void> CheckRelationAndAggregateInstructions(
      const Operation& operation, std::size_t index) {
    if constexpr (std::is_same_v<Operation, OpenRelationInstruction> ||
                  std::is_same_v<Operation, ResetRelationInstruction> ||
                  std::is_same_v<Operation, CloseRelationInstruction>) {
      return CheckRelation(operation.relation, index);
    } else if constexpr (std::is_same_v<Operation, SealRelationInstruction> ||
                         std::is_same_v<Operation, CheckRelationLookupInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const auto purpose = input.relations[operation.relation.value()].relation_purpose;
      if (purpose != RelationPurpose::kLookup &&
          !(std::is_same_v<Operation, SealRelationInstruction> &&
            (purpose == RelationPurpose::ReusableMembership ||
             purpose == RelationPurpose::ScopedMembership ||
             purpose == RelationPurpose::kMaterialized))) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if constexpr (std::is_same_v<Operation, CheckRelationLookupInstruction>) {
        if (auto result = CheckTarget(operation.ready_target, index); !result) {
          return result;
        }
        return CheckTarget(operation.empty_target, index);
      } else {
        return {};
      }
    } else if constexpr (std::is_same_v<Operation, CheckRelationMembershipInstruction> ||
                         std::is_same_v<Operation, ProbeRelationMembershipInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const auto& descriptor = input.relations[operation.relation.value()];
      const bool valid_purpose =
          descriptor.relation_purpose == RelationPurpose::ReusableMembership ||
          (std::is_same_v<Operation, ProbeRelationMembershipInstruction> &&
           descriptor.relation_purpose == RelationPurpose::ScopedMembership);
      if (!valid_purpose) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if constexpr (std::is_same_v<Operation, CheckRelationMembershipInstruction>) {
        return CheckTarget(operation.ready_target, index);
      } else {
        if (!descriptor.track_nulls && operation.missing_target != operation.null_target) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                         operation.relation.value()));
        }
        if (auto result = CheckRegister(operation.key, index); !result) {
          return result;
        }
        for (const InstructionAddress target :
             {operation.found_target, operation.missing_target, operation.null_target}) {
          if (auto result = CheckTarget(target, index); !result) {
            return result;
          }
        }
        return {};
      }
    } else if constexpr (std::is_same_v<Operation, InsertRelationInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (!IsValid(operation.mode)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      const OrderingRecordDescriptor& descriptor = input.relations[operation.relation.value()];
      if ((descriptor.relation_purpose == RelationPurpose::kMaterialized ||
           descriptor.relation_purpose == RelationPurpose::kQueue) &&
          operation.mode != RelationInsertMode::kKeepExisting) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if (operation.value_count != descriptor.field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.value_count));
      }
      if (auto result = CheckRange(operation.first_value, operation.value_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckTarget(operation.duplicate_target, index);
    } else if constexpr (std::is_same_v<Operation, ContainsRelationInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.relations[operation.relation.value()];
      if (descriptor.relation_purpose == RelationPurpose::kMaterialized ||
          descriptor.relation_purpose == RelationPurpose::kQueue) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if (operation.key_count != descriptor.key_field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.key_count));
      }
      if (auto result = CheckRange(operation.first_key, operation.key_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckTarget(operation.found_target, index);
    } else if constexpr (std::is_same_v<Operation, DeleteRelationInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.relations[operation.relation.value()];
      if (descriptor.relation_purpose == RelationPurpose::kMaterialized ||
          descriptor.relation_purpose == RelationPurpose::kQueue) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if (operation.key_count != descriptor.key_field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.key_count));
      }
      return CheckRange(operation.first_key, operation.key_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, RewindRelationInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (input.relations[operation.relation.value()].relation_purpose !=
          RelationPurpose::kMembership) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadRelationFieldInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (input.relations[operation.relation.value()].relation_purpose !=
          RelationPurpose::kMembership) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if (operation.field >= input.relations[operation.relation.value()].field_count) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextRelationInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (input.relations[operation.relation.value()].relation_purpose !=
          RelationPurpose::kMembership) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, PopRelationInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.relations[operation.relation.value()];
      if (descriptor.relation_purpose != RelationPurpose::kQueue) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      const std::uint32_t payload_count = descriptor.field_count + 1U - descriptor.key_field_count;
      if (operation.output_count != payload_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.output_count));
      }
      if (auto result = CheckRange(operation.first_output, operation.output_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, EvaluateWindowInstruction>) {
      if (operation.window.value() >= input.windows.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidAggregate, index, operation.window.value()));
      }
      if (auto result = CheckRelation(operation.input_relation, index); !result) {
        return result;
      }
      if (auto result = CheckRelation(operation.output_relation, index); !result) {
        return result;
      }
      if (operation.input_relation == operation.output_relation) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index,
                                       operation.output_relation.value()));
      }
      const WindowDescriptor& win = input.windows[operation.window.value()];
      const OrderingRecordDescriptor& in_rel = input.relations[operation.input_relation.value()];
      const OrderingRecordDescriptor& out_rel = input.relations[operation.output_relation.value()];
      if (in_rel.relation_purpose != RelationPurpose::kMaterialized ||
          out_rel.relation_purpose != RelationPurpose::kMaterialized ||
          in_rel.field_count != win.input_field_count ||
          out_rel.field_count != win.passthrough_count + win.invocations.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor, index, operation.window.value()));
      }
      if (operation.bound_count != win.bound_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidRegisterRange, index, operation.bound_count));
      }
      if (operation.bound_count > 0U) {
        return CheckRange(operation.first_bound, operation.bound_count,
                          InstructionAddress(static_cast<std::uint32_t>(index)));
      }
      return {};
    } else if constexpr (std::is_same_v<Operation, CompareRecordsInstruction>) {
      if (auto result = CheckRecordComparison(operation.comparison, index); !result) {
        return result;
      }
      const std::uint32_t field_count =
          input.record_comparisons[operation.comparison.value()].field_count;
      if (auto result = CheckRange(operation.left_first, field_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      if (auto result = CheckRange(operation.right_first, field_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, OpenAggregateInstruction> ||
                         std::is_same_v<Operation, ResetAggregateInstruction> ||
                         std::is_same_v<Operation, CloseAggregateInstruction>) {
      return CheckAggregate(operation.aggregate, index);
    } else if constexpr (std::is_same_v<Operation, StepAggregateInstruction>) {
      if (auto result = CheckAggregate(operation.aggregate, index); !result) {
        return result;
      }
      const AggregateDescriptor& descriptor = input.aggregates[operation.aggregate.value()];
      if (auto result = CheckRange(operation.first_argument, descriptor.argument_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return operation.effect_output.has_value() ? CheckRegister(*operation.effect_output, index)
                                                 : ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, FinalizeAggregateInstruction>) {
      if (auto result = CheckAggregate(operation.aggregate, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }

  const ProgramInput& input;
  std::optional<InstructionOwnership> ownership;
  std::vector<bool> mutation_cursor_ids;
};

}  // namespace

ProgramResult<std::size_t> ComputeOwnedBytes(const ProgramInput& input, const ProgramLimits& limits,
                                             OwnedByteMeasure measure) {
  std::size_t total = 0;
  const auto add = [&](std::size_t bytes) -> bool {
    return CheckedAdd(bytes, &total) && total <= limits.maximum_owned_bytes;
  };

  if (!AddArrayBytes<SqlValue>(ElementCount(input.constants, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& value : input.constants) {
    if (!add(DynamicValueBytes(value, measure))) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<std::string>(ElementCount(input.symbols, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& symbol : input.symbols) {
    if (!add(StringBytes(symbol, measure))) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<ReadCursorDescriptor>(ElementCount(input.cursors, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& cursor : input.cursors) {
    if (!AddArrayBytes<CursorFieldSource>(ElementCount(cursor.fields, measure), &total) ||
        !AddArrayBytes<IndexColumnMetadata>(ElementCount(cursor.index_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<WriteCursorDescriptor>(ElementCount(input.write_cursors, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& cursor : input.write_cursors) {
    if (!AddArrayBytes<WriteColumnDescriptor>(ElementCount(cursor.columns, measure), &total) ||
        !AddArrayBytes<IndexColumnMetadata>(ElementCount(cursor.index_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<OrderingRecordDescriptor>(ElementCount(input.sorters, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& sorter : input.sorters) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(sorter.key_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<OrderingRecordDescriptor>(ElementCount(input.top_ns, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& top_n : input.top_ns) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(top_n.key_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<OrderingRecordDescriptor>(ElementCount(input.relations, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& relation : input.relations) {
    if (!AddArrayBytes<OrderingColumnMetadata>(ElementCount(relation.key_columns, measure),
                                               &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<RecordComparisonDescriptor>(ElementCount(input.record_comparisons, measure),
                                                 &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& comparison : input.record_comparisons) {
    if (!AddArrayBytes<RecordComparisonColumnMetadata>(
            ElementCount(comparison.key_columns, measure), &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<ResultColumnMetadata>(ElementCount(input.result_columns, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const auto& column : input.result_columns) {
    const std::size_t declared_type_bytes =
        column.declared_type
            .transform([measure](const std::string& value) { return StringBytes(value, measure); })
            .value_or(0);
    if (!add(StringBytes(column.name, measure)) || !add(declared_type_bytes)) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
  }

  if (!AddArrayBytes<Instruction>(ElementCount(input.instructions, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  if (!AddArrayBytes<AggregateDescriptor>(ElementCount(input.aggregates, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  if (!AddArrayBytes<WindowDescriptor>(ElementCount(input.windows, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  for (const WindowDescriptor& win : input.windows) {
    if (!AddArrayBytes<WindowInvocationDescriptor>(ElementCount(win.invocations, measure),
                                                   &total) ||
        total > limits.maximum_owned_bytes) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
    }
    for (const WindowInvocationDescriptor& inv : win.invocations) {
      if (!AddArrayBytes<WindowColumnKeyDescriptor>(ElementCount(inv.partition_by, measure),
                                                    &total) ||
          !AddArrayBytes<WindowColumnKeyDescriptor>(ElementCount(inv.order_by, measure), &total) ||
          !AddArrayBytes<std::uint32_t>(ElementCount(inv.argument_fields, measure), &total) ||
          total > limits.maximum_owned_bytes) {
        return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
      }
    }
  }
  if (!AddArrayBytes<SubroutineDescriptor>(ElementCount(input.subroutines, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  if (!AddArrayBytes<CoroutineDescriptor>(ElementCount(input.coroutines, measure), &total) ||
      total > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kOwnedBytesLimitExceeded));
  }
  return total;
}

ProgramInput CloneProgramInput(const ProgramInput& input) {
  ProgramInput clone;
  clone.schema_version = input.schema_version;
  clone.statement_kind = input.statement_kind;
  clone.transaction_access = input.transaction_access;
  clone.rollback_mode = input.rollback_mode;
  clone.write_effects = input.write_effects;
  clone.mutation_result = input.mutation_result;
  clone.register_count = input.register_count;
  clone.parameter_count = input.parameter_count;
  clone.once_site_count = input.once_site_count;
  clone.requires_database_snapshot =
      input.requires_database_snapshot ||
      input.transaction_access == ProgramTransactionAccess::kWrite ||
      std::ranges::any_of(
          input.cursors,
          [](const ReadCursorDescriptor& cursor) { return !IsEphemeralCursor(cursor.storage); }) ||
      !input.write_cursors.empty();

  clone.constants.reserve(input.constants.size());
  for (const auto& value : input.constants) {
    clone.constants.push_back(value.Clone());
  }

  clone.symbols.reserve(input.symbols.size());
  for (const auto& symbol : input.symbols) {
    clone.symbols.emplace_back(symbol.data(), symbol.size());
  }

  clone.cursors.reserve(input.cursors.size());
  for (const auto& cursor : input.cursors) {
    clone.cursors.push_back(ReadCursorDescriptor{
        .root_page = cursor.root_page,
        .storage = cursor.storage,
        .record_field_count = cursor.record_field_count,
        .fields = std::vector<CursorFieldSource>(cursor.fields.begin(), cursor.fields.end()),
        .index_columns = std::vector<IndexColumnMetadata>(cursor.index_columns.begin(),
                                                          cursor.index_columns.end()),
        .relation = cursor.relation,
        .index_key_field_count = cursor.index_key_field_count,
    });
  }

  clone.write_cursors.reserve(input.write_cursors.size());
  for (const auto& cursor : input.write_cursors) {
    clone.write_cursors.push_back(WriteCursorDescriptor{
        .root_page = cursor.root_page,
        .columns = std::vector<WriteColumnDescriptor>(cursor.columns.begin(), cursor.columns.end()),
        .rowid_alias = cursor.rowid_alias,
        .index_columns = std::vector<IndexColumnMetadata>(cursor.index_columns.begin(),
                                                          cursor.index_columns.end()),
        .key_term_count = cursor.key_term_count,
        .unique = cursor.unique,
        .unique_not_null = cursor.unique_not_null,
        .pending_root = cursor.pending_root,
        .storage = cursor.storage,
    });
  }

  clone.sorters.reserve(input.sorters.size());
  for (const auto& sorter : input.sorters) {
    clone.sorters.push_back(OrderingRecordDescriptor{
        .field_count = sorter.field_count,
        .key_field_count = sorter.key_field_count,
        .key_columns = std::vector<OrderingColumnMetadata>(sorter.key_columns.begin(),
                                                           sorter.key_columns.end()),
        .relation_purpose = sorter.relation_purpose,
        .index_refill_cursor = sorter.index_refill_cursor,
        .track_nulls = sorter.track_nulls,
    });
  }

  clone.top_ns.reserve(input.top_ns.size());
  for (const auto& top_n : input.top_ns) {
    clone.top_ns.push_back(OrderingRecordDescriptor{
        .field_count = top_n.field_count,
        .key_field_count = top_n.key_field_count,
        .key_columns =
            std::vector<OrderingColumnMetadata>(top_n.key_columns.begin(), top_n.key_columns.end()),
        .relation_purpose = top_n.relation_purpose,
        .index_refill_cursor = top_n.index_refill_cursor,
        .track_nulls = top_n.track_nulls,
    });
  }

  clone.relations.reserve(input.relations.size());
  for (const auto& relation : input.relations) {
    clone.relations.push_back(OrderingRecordDescriptor{
        .field_count = relation.field_count,
        .key_field_count = relation.key_field_count,
        .key_columns = std::vector<OrderingColumnMetadata>(relation.key_columns.begin(),
                                                           relation.key_columns.end()),
        .relation_purpose = relation.relation_purpose,
        .index_refill_cursor = relation.index_refill_cursor,
        .track_nulls = relation.track_nulls,
    });
  }

  clone.record_comparisons.reserve(input.record_comparisons.size());
  for (const auto& comparison : input.record_comparisons) {
    clone.record_comparisons.push_back(RecordComparisonDescriptor{
        .field_count = comparison.field_count,
        .key_columns = std::vector<RecordComparisonColumnMetadata>(comparison.key_columns.begin(),
                                                                   comparison.key_columns.end()),
    });
  }

  clone.result_columns.reserve(input.result_columns.size());
  for (const auto& column : input.result_columns) {
    clone.result_columns.push_back(ResultColumnMetadata{
        .name = std::string(column.name.data(), column.name.size()),
        .declared_type = column.declared_type.transform(
            [](const std::string& value) { return std::string(value.data(), value.size()); }),
        .affinity = column.affinity,
    });
  }

  clone.instructions.assign(input.instructions.begin(), input.instructions.end());
  clone.aggregates.assign(input.aggregates.begin(), input.aggregates.end());
  clone.windows.assign(input.windows.begin(), input.windows.end());
  clone.subroutines.assign(input.subroutines.begin(), input.subroutines.end());
  clone.coroutines.assign(input.coroutines.begin(), input.coroutines.end());
  return clone;
}

ProgramResult<void> CheckCounts(const ProgramInput& input, const ProgramLimits& limits) {
  if (input.instructions.empty()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kEmptyProgram));
  }
  if (input.instructions.size() > limits.maximum_instructions ||
      input.instructions.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kInstructionLimitExceeded));
  }
  if (input.once_site_count > input.instructions.size()) {
    return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOnceSite, ProgramError::kNoInstruction,
                                   input.once_site_count));
  }
  if (static_cast<std::size_t>(input.register_count) > limits.maximum_registers) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kRegisterLimitExceeded));
  }
  if (input.cursors.size() > limits.maximum_cursors ||
      input.write_cursors.size() > limits.maximum_cursors - input.cursors.size() ||
      input.cursors.size() > std::numeric_limits<std::uint32_t>::max() ||
      input.write_cursors.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kCursorLimitExceeded));
  }
  if (input.sorters.size() > limits.maximum_sorters ||
      input.sorters.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kSorterLimitExceeded));
  }
  if (input.top_ns.size() > limits.maximum_top_ns ||
      input.top_ns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kTopNLimitExceeded));
  }
  if (input.relations.size() > limits.maximum_relations ||
      input.relations.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kRelationLimitExceeded));
  }
  if (input.record_comparisons.size() > limits.maximum_record_comparisons ||
      input.record_comparisons.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kRecordComparisonLimitExceeded));
  }
  if (static_cast<std::size_t>(input.parameter_count) > limits.maximum_parameters) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kParameterLimitExceeded));
  }
  if (input.constants.size() > limits.maximum_constants ||
      input.constants.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kConstantLimitExceeded));
  }
  if (input.symbols.size() > limits.maximum_symbols ||
      input.symbols.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kSymbolLimitExceeded));
  }
  if (input.result_columns.size() > limits.maximum_result_columns ||
      input.result_columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kResultColumnLimitExceeded));
  }
  if (input.aggregates.size() > limits.maximum_aggregates ||
      input.aggregates.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kAggregateLimitExceeded));
  }
  if (input.windows.size() > limits.maximum_aggregates ||
      input.windows.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kAggregateLimitExceeded));
  }
  if (input.subroutines.size() > input.instructions.size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kInvalidSubroutineDescriptor));
  }
  if (input.coroutines.size() > input.instructions.size() - input.subroutines.size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidCoroutineDescriptor));
  }
  return {};
}

ProgramResult<void> CheckExecutionMetadata(const ProgramInput& input) {
  if (!IsValid(input.statement_kind) || !IsValid(input.transaction_access) ||
      !IsValid(input.rollback_mode)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kInvalidEnumValue));
  }
  const bool is_select = input.statement_kind == ProgramStatementKind::kSelect;
  const bool is_insert = input.statement_kind == ProgramStatementKind::kInsert;
  const bool is_update = input.statement_kind == ProgramStatementKind::kUpdate;
  const bool is_delete = input.statement_kind == ProgramStatementKind::kDelete;
  const bool is_create_table = input.statement_kind == ProgramStatementKind::kCreateTable;
  const bool is_create_index = input.statement_kind == ProgramStatementKind::kCreateIndex;
  const bool is_analyze = input.statement_kind == ProgramStatementKind::kAnalyze;
  const bool read_ddl = (is_create_table || is_create_index) &&
                        input.transaction_access == ProgramTransactionAccess::kRead;
  const bool mutation_results_valid =
      (is_select && !input.mutation_result.publishes_changes &&
       !input.mutation_result.publishes_last_insert_rowid) ||
      (is_insert && input.mutation_result.publishes_changes &&
       input.mutation_result.publishes_last_insert_rowid) ||
      ((is_update || is_delete) && input.mutation_result.publishes_changes &&
       !input.mutation_result.publishes_last_insert_rowid) ||
      ((is_create_table || is_create_index || is_analyze) &&
       !input.mutation_result.publishes_changes &&
       !input.mutation_result.publishes_last_insert_rowid);
  if ((is_select && input.transaction_access != ProgramTransactionAccess::kRead) ||
      (!is_select && !read_ddl && input.transaction_access != ProgramTransactionAccess::kWrite) ||
      (read_ddl &&
       (!input.requires_database_snapshot ||
        input.rollback_mode != ProgramRollbackMode::kStatement ||
        input.write_effects != ProgramWriteEffects{} || !input.write_cursors.empty())) ||
      (is_select && input.rollback_mode != ProgramRollbackMode::kTransaction) ||
      (is_select && (input.write_effects.multi_write || input.write_effects.may_abort)) ||
      (is_select && !input.write_cursors.empty()) ||
      (!is_select && !input.result_columns.empty()) || !mutation_results_valid) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::kInvalidExecutionMetadata));
  }
  return {};
}

ProgramResult<void> CheckDescriptors(const ProgramInput& input) {
  const auto check_ordering_columns = [&](std::span<const OrderingColumnMetadata> columns,
                                          std::size_t descriptor_index) -> ProgramResult<void> {
    for (const OrderingColumnMetadata& column : columns) {
      if (column.collation.value() >= input.symbols.size() || !IsValid(column.order) ||
          !IsValid(column.null_placement)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor,
                                       ProgramError::kNoInstruction, descriptor_index));
      }
    }
    return {};
  };
  const auto check_ordering_descriptor = [&](const OrderingRecordDescriptor& descriptor,
                                             std::size_t descriptor_index, bool relation = false,
                                             bool sorter = false) -> ProgramResult<void> {
    const bool probe_membership =
        descriptor.relation_purpose == RelationPurpose::ReusableMembership ||
        descriptor.relation_purpose == RelationPurpose::ScopedMembership;
    const bool materialized = descriptor.relation_purpose == RelationPurpose::kMaterialized;
    const bool queue = descriptor.relation_purpose == RelationPurpose::kQueue;
    if (descriptor.field_count == 0U || descriptor.key_field_count == 0U ||
        descriptor.key_field_count > descriptor.field_count ||
        descriptor.key_columns.size() != descriptor.key_field_count ||
        (descriptor.relation_purpose == RelationPurpose::kLookup &&
         descriptor.key_field_count != descriptor.field_count) ||
        (descriptor.relation_purpose != RelationPurpose::kMembership &&
         (!relation || (descriptor.relation_purpose != RelationPurpose::kLookup &&
                        !probe_membership && !materialized && !queue))) ||
        (descriptor.track_nulls && !probe_membership) ||
        (probe_membership &&
         (descriptor.field_count != 1U ||
          descriptor.key_columns.front().order != BytecodeSortOrder::kAscending ||
          descriptor.key_columns.front().null_placement != BytecodeNullPlacement::kFirst)) ||
        (materialized &&
         (descriptor.field_count >= kMaximumRecordFieldCount || descriptor.key_field_count != 1U ||
          descriptor.key_columns.front().order != BytecodeSortOrder::kAscending ||
          descriptor.key_columns.front().null_placement != BytecodeNullPlacement::kFirst)) ||
        (queue &&
         (descriptor.field_count >= kMaximumRecordFieldCount ||
          descriptor.key_columns.back().order != BytecodeSortOrder::kAscending ||
          descriptor.key_columns.back().null_placement != BytecodeNullPlacement::kFirst)) ||
        (descriptor.index_refill_cursor.has_value() && !sorter)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor,
                                     ProgramError::kNoInstruction, descriptor_index));
    }
    return check_ordering_columns(descriptor.key_columns, descriptor_index);
  };

  for (std::size_t cursor_index = 0; cursor_index < input.cursors.size(); ++cursor_index) {
    const auto& cursor = input.cursors[cursor_index];
    const bool ephemeral = IsEphemeralCursor(cursor.storage);
    if (ephemeral ? cursor.root_page.value() != 0U : cursor.root_page.value() == 0U) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidRootPage, ProgramError::kNoInstruction, cursor_index));
    }
    if (!IsValid(cursor.storage) || cursor.record_field_count == 0 ||
        cursor.fields.size() > std::numeric_limits<std::uint32_t>::max() ||
        cursor.index_columns.size() > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }
    if (cursor.storage == CursorStorageKind::kIndex
            ? cursor.index_key_field_count == 0U ||
                  cursor.index_key_field_count >= std::numeric_limits<std::uint16_t>::max() ||
                  cursor.index_key_field_count > cursor.index_columns.size() ||
                  cursor.index_columns.size() > std::numeric_limits<std::uint16_t>::max()
            : cursor.index_key_field_count != 0U) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }

    if (ephemeral) {
      if (!cursor.relation.has_value() || cursor.relation->value() >= input.relations.size() ||
          !cursor.index_columns.empty()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      const OrderingRecordDescriptor& owner = input.relations[cursor.relation->value()];
      const bool valid_owner = cursor.storage == CursorStorageKind::kEphemeralIndex
                                   ? (owner.relation_purpose == RelationPurpose::kLookup &&
                                      owner.field_count == cursor.record_field_count)
                                   : (owner.relation_purpose == RelationPurpose::kMaterialized &&
                                      owner.field_count < kMaximumRecordFieldCount &&
                                      cursor.record_field_count == owner.field_count + 1U);
      if (!valid_owner) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    } else if (cursor.relation.has_value() ||
               (cursor.storage == CursorStorageKind::kRowIdTable
                    ? !cursor.index_columns.empty()
                    : cursor.index_columns.size() != cursor.record_field_count)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }

    for (const auto& field : cursor.fields) {
      if (!IsValid(field.kind) || !IsValid(field.missing_value_kind)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      if (field.kind == CursorFieldSourceKind::kRecordField) {
        const bool constant_is_valid =
            field.missing_value_kind == MissingFieldValueKind::kConstant &&
            field.missing_value.has_value() &&
            field.missing_value->value() < input.constants.size();
        const bool no_constant_is_valid =
            field.missing_value_kind != MissingFieldValueKind::kConstant &&
            !field.missing_value.has_value();
        if (field.record_field >= cursor.record_field_count ||
            (!constant_is_valid && !no_constant_is_valid)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
      } else if (cursor.storage != CursorStorageKind::kRowIdTable || field.record_field != 0 ||
                 field.missing_value_kind != MissingFieldValueKind::kNull ||
                 field.missing_value.has_value()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    }

    for (const auto& column : cursor.index_columns) {
      if (column.collation.value() >= input.symbols.size() || !IsValid(column.order)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    }
  }
  for (std::size_t cursor_index = 0; cursor_index < input.write_cursors.size(); ++cursor_index) {
    const WriteCursorDescriptor& cursor = input.write_cursors[cursor_index];
    const bool root_is_valid =
        cursor.pending_root ? cursor.root_page.value() == 0 : cursor.root_page.value() != 0;
    if (!root_is_valid) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidRootPage, ProgramError::kNoInstruction, cursor_index));
    }
    if (!IsValid(cursor.storage)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                     ProgramError::kNoInstruction, cursor_index));
    }
    if (cursor.storage == WriteCursorStorageKind::kRowIdTable) {
      if (cursor.columns.empty() ||
          cursor.columns.size() > std::numeric_limits<std::uint32_t>::max() ||
          (cursor.rowid_alias.has_value() && *cursor.rowid_alias >= cursor.columns.size()) ||
          !cursor.index_columns.empty() || cursor.key_term_count != 0U || cursor.unique ||
          cursor.unique_not_null) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      std::optional<std::uint32_t> rowid_alias;
      for (std::size_t column_index = 0; column_index < cursor.columns.size(); ++column_index) {
        const WriteColumnDescriptor& column = cursor.columns[column_index];
        if (!IsValid(column.affinity) ||
            (column.default_value.has_value() &&
             column.default_value->value() >= input.constants.size())) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
        if (column.rowid_alias) {
          if (rowid_alias.has_value()) {
            return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                           ProgramError::kNoInstruction, cursor_index));
          }
          rowid_alias = static_cast<std::uint32_t>(column_index);
        }
      }
      if (cursor.rowid_alias != rowid_alias) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
    } else {
      if (!cursor.columns.empty() || cursor.rowid_alias.has_value() ||
          cursor.index_columns.empty() ||
          cursor.index_columns.size() > std::numeric_limits<std::uint32_t>::max() ||
          cursor.key_term_count == 0U || cursor.key_term_count >= cursor.index_columns.size() ||
          (cursor.unique_not_null && !cursor.unique)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                       ProgramError::kNoInstruction, cursor_index));
      }
      for (const IndexColumnMetadata& column : cursor.index_columns) {
        if (column.collation.value() >= input.symbols.size() || !IsValid(column.order)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor,
                                         ProgramError::kNoInstruction, cursor_index));
        }
      }
    }
  }
  std::vector<bool> index_refill_targets;
  for (std::size_t sorter_index = 0; sorter_index < input.sorters.size(); ++sorter_index) {
    const OrderingRecordDescriptor& sorter = input.sorters[sorter_index];
    if (auto checked = check_ordering_descriptor(sorter, sorter_index, false, true); !checked) {
      return checked;
    }
    if (!sorter.index_refill_cursor.has_value()) {
      continue;
    }
    const std::size_t target = sorter.index_refill_cursor->value();
    const auto invalid_refill = [&]() {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor,
                                     ProgramError::kNoInstruction, sorter_index));
    };
    if (input.statement_kind != ProgramStatementKind::kCreateIndex ||
        !input.write_effects.multi_write || !input.write_effects.may_abort ||
        target >= input.write_cursors.size()) {
      return invalid_refill();
    }
    const WriteCursorDescriptor& cursor = input.write_cursors[target];
    if (cursor.storage != WriteCursorStorageKind::kIndex || !cursor.pending_root ||
        sorter.field_count != cursor.index_columns.size() ||
        sorter.key_field_count != cursor.key_term_count ||
        sorter.field_count - sorter.key_field_count != 1U ||
        cursor.index_columns.back().order != BytecodeSortOrder::kAscending) {
      return invalid_refill();
    }
    for (std::size_t term = 0; term < sorter.key_columns.size(); ++term) {
      const OrderingColumnMetadata& column = sorter.key_columns[term];
      const IndexColumnMetadata& index_column = cursor.index_columns[term];
      const BytecodeNullPlacement nulls = column.order == BytecodeSortOrder::kDescending
                                              ? BytecodeNullPlacement::kLast
                                              : BytecodeNullPlacement::kFirst;
      if (column.collation != index_column.collation || column.order != index_column.order ||
          column.null_placement != nulls) {
        return invalid_refill();
      }
    }
    if (index_refill_targets.empty()) {
      index_refill_targets.resize(input.write_cursors.size(), false);
    }
    if (index_refill_targets[target]) {
      return invalid_refill();
    }
    index_refill_targets[target] = true;
  }
  for (std::size_t top_n_index = 0; top_n_index < input.top_ns.size(); ++top_n_index) {
    if (auto checked = check_ordering_descriptor(input.top_ns[top_n_index], top_n_index);
        !checked) {
      return checked;
    }
  }
  for (std::size_t relation_index = 0; relation_index < input.relations.size(); ++relation_index) {
    if (auto checked =
            check_ordering_descriptor(input.relations[relation_index], relation_index, true);
        !checked) {
      return checked;
    }
  }
  for (std::size_t comparison_index = 0; comparison_index < input.record_comparisons.size();
       ++comparison_index) {
    const RecordComparisonDescriptor& descriptor = input.record_comparisons[comparison_index];
    if (descriptor.field_count == 0U || descriptor.key_columns.empty() ||
        descriptor.key_columns.size() > std::numeric_limits<std::uint32_t>::max() ||
        std::ranges::any_of(descriptor.key_columns, [&](const RecordComparisonColumnMetadata& key) {
          return key.field_index >= descriptor.field_count;
        })) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidOrderingDescriptor,
                                     ProgramError::kNoInstruction, comparison_index));
    }
    for (const RecordComparisonColumnMetadata& key : descriptor.key_columns) {
      if (auto checked = check_ordering_columns(std::span{&key.ordering, 1}, comparison_index);
          !checked) {
        return checked;
      }
    }
  }
  for (std::size_t aggregate_index = 0; aggregate_index < input.aggregates.size();
       ++aggregate_index) {
    const AggregateDescriptor& descriptor = input.aggregates[aggregate_index];
    if (descriptor.function.value() >= input.symbols.size() ||
        descriptor.collation.value() >= input.symbols.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                     ProgramError::kNoInstruction, aggregate_index));
    }
  }
  for (std::size_t win_index = 0; win_index < input.windows.size(); ++win_index) {
    const WindowDescriptor& win = input.windows[win_index];
    if (win.input_field_count == 0U || win.passthrough_count > win.input_field_count ||
        win.invocations.empty()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                     ProgramError::kNoInstruction, win_index));
    }
    for (const WindowInvocationDescriptor& inv : win.invocations) {
      if (static_cast<std::uint8_t>(inv.kind) >
              static_cast<std::uint8_t>(BytecodeWindowFunctionKind::kLead) ||
          static_cast<std::uint8_t>(inv.frame_units) >
              static_cast<std::uint8_t>(BytecodeWindowFrameUnits::kGroups) ||
          static_cast<std::uint8_t>(inv.start_kind) >
              static_cast<std::uint8_t>(BytecodeWindowFrameBoundKind::kUnboundedFollowing) ||
          static_cast<std::uint8_t>(inv.end_kind) >
              static_cast<std::uint8_t>(BytecodeWindowFrameBoundKind::kUnboundedFollowing) ||
          static_cast<std::uint8_t>(inv.exclude) >
              static_cast<std::uint8_t>(BytecodeWindowFrameExclude::kTies)) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidEnumValue, ProgramError::kNoInstruction, win_index));
      }
      const bool start_needs_offset = inv.start_kind == BytecodeWindowFrameBoundKind::kPreceding ||
                                      inv.start_kind == BytecodeWindowFrameBoundKind::kFollowing;
      const bool end_needs_offset = inv.end_kind == BytecodeWindowFrameBoundKind::kPreceding ||
                                    inv.end_kind == BytecodeWindowFrameBoundKind::kFollowing;
      const std::size_t argc = inv.argument_fields.size();
      const bool valid_arity = inv.kind == BytecodeWindowFunctionKind::kAggregate ||
                               ((inv.kind == BytecodeWindowFunctionKind::kRowNumber ||
                                 inv.kind == BytecodeWindowFunctionKind::kRank ||
                                 inv.kind == BytecodeWindowFunctionKind::kDenseRank ||
                                 inv.kind == BytecodeWindowFunctionKind::kPercentRank ||
                                 inv.kind == BytecodeWindowFunctionKind::kCumeDist) &&
                                argc == 0U) ||
                               ((inv.kind == BytecodeWindowFunctionKind::kNtile ||
                                 inv.kind == BytecodeWindowFunctionKind::kFirstValue ||
                                 inv.kind == BytecodeWindowFunctionKind::kLastValue) &&
                                argc == 1U) ||
                               (inv.kind == BytecodeWindowFunctionKind::kNthValue && argc == 2U) ||
                               ((inv.kind == BytecodeWindowFunctionKind::kLag ||
                                 inv.kind == BytecodeWindowFunctionKind::kLead) &&
                                argc >= 1U && argc <= 3U);
      const bool range_offset_valid = inv.frame_units != BytecodeWindowFrameUnits::kRange ||
                                      (!start_needs_offset && !end_needs_offset) ||
                                      inv.order_by.size() == 1U;
      if (!valid_arity || !range_offset_valid ||
          inv.start_bound_slot.has_value() != start_needs_offset ||
          inv.end_bound_slot.has_value() != end_needs_offset ||
          (inv.kind != BytecodeWindowFunctionKind::kAggregate &&
           (inv.aggregate_function.has_value() || inv.filter_field.has_value())) ||
          inv.aggregate_collation.value() >= input.symbols.size() ||
          (inv.kind == BytecodeWindowFunctionKind::kAggregate &&
           (!inv.aggregate_function.has_value() ||
            inv.aggregate_function->value() >= input.symbols.size())) ||
          (inv.filter_field.has_value() && *inv.filter_field >= win.input_field_count) ||
          (inv.start_bound_slot.has_value() && *inv.start_bound_slot >= win.bound_count) ||
          (inv.end_bound_slot.has_value() && *inv.end_bound_slot >= win.bound_count)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                       ProgramError::kNoInstruction, win_index));
      }
      for (const WindowColumnKeyDescriptor& key : inv.partition_by) {
        if (!IsValid(key.order) || !IsValid(key.null_placement)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue,
                                         ProgramError::kNoInstruction, win_index));
        }
        if (key.field_index >= win.input_field_count ||
            key.collation.value() >= input.symbols.size()) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                         ProgramError::kNoInstruction, win_index));
        }
      }
      for (const WindowColumnKeyDescriptor& key : inv.order_by) {
        if (!IsValid(key.order) || !IsValid(key.null_placement)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue,
                                         ProgramError::kNoInstruction, win_index));
        }
        if (key.field_index >= win.input_field_count ||
            key.collation.value() >= input.symbols.size()) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                         ProgramError::kNoInstruction, win_index));
        }
      }
      for (const std::uint32_t arg : inv.argument_fields) {
        if (arg >= win.input_field_count) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidAggregateDescriptor,
                                         ProgramError::kNoInstruction, win_index));
        }
      }
    }
  }
  return {};
}

ProgramResult<void> CheckTextAndMetadata(const ProgramInput& input) {
  for (std::size_t index = 0; index < input.symbols.size(); ++index) {
    if (!IsValidText(input.symbols[index], false)) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidText, ProgramError::kNoInstruction, index));
    }
  }
  for (std::size_t index = 0; index < input.result_columns.size(); ++index) {
    const auto& column = input.result_columns[index];
    const bool declared_type_is_valid =
        column.declared_type
            .transform([](const std::string& value) { return IsValidText(value, true); })
            .value_or(true);
    if (!IsValidText(column.name, true) || !declared_type_is_valid || !IsValid(column.affinity)) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidText, ProgramError::kNoInstruction, index));
    }
  }
  return {};
}

ProgramResult<void> CheckInstructions(const ProgramInput& input,
                                      std::optional<InstructionOwnership> ownership) {
  return InstructionChecker(input, ownership).Run();
}

}  // namespace modern_sqlite::bytecode_detail
