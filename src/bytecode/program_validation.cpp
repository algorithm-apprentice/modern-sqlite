#include "program_internal.hpp"

namespace modern_sqlite::bytecode_detail {
namespace {

template <typename T>
inline constexpr bool kIsControlAndValues = kIsBaseValueOrControlOp<T>;

template <typename T>
inline constexpr bool kIsCursorInstructions = kIsCursorOp<T>;

template <typename T>
inline constexpr bool kIsMutationAndSchemaInstructions =
    kIsBaseMutationOrSchemaOp<T> || kIsSchemaMetadataOp<T> ||
    std::is_same_v<T, InsertSorterIndexInstruction>;

template <typename T>
inline constexpr bool kIsSorterAndTopNInstructions = kIsBaseSorterOrTopNOp<T>;

template <typename T>
inline constexpr bool kIsRelationAndAggregateInstructions = kIsRelationOrAggregateOp<T>;

class InstructionChecker final {
 public:
  InstructionChecker(const ProgramInput& input_program,
                     std::optional<InstructionOwnership> ownership_state,
                     std::span<std::uint64_t> merge_targets_out = {},
                     bool* has_rowid_list_out = nullptr,
                     ProgramExecutionSummary* execution_summary_out = nullptr) noexcept
      : input(input_program),
        ownership(ownership_state),
        merge_targets(merge_targets_out),
        has_rowid_list(has_rowid_list_out),
        execution_summary(execution_summary_out),
        peek_is_write(input_program.transaction_access == ProgramTransactionAccess::Write ||
                      !input_program.write_cursors.empty()) {}

  [[nodiscard]] ProgramResult<void> Run();

 private:
  [[nodiscard]] bool Fail(ProgramError error) noexcept {
    error_ = error;
    return false;
  }

  template <typename Id>
  [[nodiscard]] bool CheckOwner(std::span<std::optional<std::uint32_t>> owners, Id id,
                                std::size_t instruction) {
    if (!ownership.has_value()) {
      return true;
    }
    const std::uint32_t region = ownership->regions[instruction];
    auto& owner = owners[id.value()];
    if (owner.has_value() && *owner != region) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidSubroutineControl, instruction, id.value()));
    }
    owner = region;
    return true;
  }

  [[nodiscard]] bool CheckRegister(RegisterId id, std::size_t instruction) noexcept {
    if (id.value() >= input.register_count) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidRegister, instruction, id.value()));
    }
    return true;
  }

  [[nodiscard]] bool CheckRange(RegisterId first, std::uint32_t count,
                                InstructionAddress instruction) noexcept {
    const std::uint64_t begin = first.value();
    const std::uint64_t end = begin + count;
    if (begin > input.register_count || end > input.register_count) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, instruction.value(), end));
    }
    return true;
  }

  [[nodiscard]] bool CheckCursor(CursorId id, std::size_t instruction,
                                 CursorOperandAccess access = CursorOperandAccess::Exclusive) {
    if (id.value() >= input.cursors.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidCursor, instruction, id.value()));
    }
    if (ownership.has_value() &&
        (access == CursorOperandAccess::Exclusive || input.coroutines.empty())) {
      const InstructionOwnership active_ownership = *ownership;
      if (const auto checked = CheckOwner(active_ownership.cursors, id, instruction); !checked) {
        return checked;
      }
      if (const auto relation = input.cursors[id.value()].relation; relation.has_value()) {
        return CheckOwner(active_ownership.relations, *relation, instruction);
      }
    }
    return true;
  }

  [[nodiscard]] bool CheckWriteCursor(WriteCursorId id, std::size_t instruction) {
    if (id.value() >= input.write_cursors.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidCursor, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->write_cursors, id, instruction) : true;
  }

  [[nodiscard]] bool CheckSorter(SorterId id, std::size_t instruction) {
    if (id.value() >= input.sorters.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidSorter, instruction, id.value()));
    }
    if (ownership.has_value()) {
      const InstructionOwnership active_ownership = *ownership;
      if (const auto checked = CheckOwner(active_ownership.sorters, id, instruction); !checked) {
        return checked;
      }
      if (const auto refill_cursor = input.sorters[id.value()].index_refill_cursor;
          refill_cursor.has_value()) {
        return CheckOwner(active_ownership.write_cursors, *refill_cursor, instruction);
      }
    }
    return true;
  }

  [[nodiscard]] bool CheckTopN(TopNId id, std::size_t instruction) {
    if (id.value() >= input.top_ns.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidTopN, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->top_ns, id, instruction) : true;
  }

  [[nodiscard]] bool CheckHashGroup(HashGroupId id, std::size_t instruction) {
    if (id.value() >= input.hash_groups.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidHashGroup, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->hash_groups, id, instruction) : true;
  }
  [[nodiscard]] bool CheckHashJoin(HashJoinId id, std::size_t instruction,
                                   CursorOperandAccess access = CursorOperandAccess::Exclusive) {
    if (id.value() >= input.hash_joins.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidHashJoin, instruction, id.value()));
    }
    if (ownership.has_value() &&
        (access == CursorOperandAccess::Exclusive || input.coroutines.empty())) {
      return CheckOwner(ownership->hash_joins, id, instruction);
    }
    return true;
  }

  [[nodiscard]] bool CheckRelation(RelationId id, std::size_t instruction) {
    if (id.value() >= input.relations.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidRelation, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->relations, id, instruction) : true;
  }

  [[nodiscard]] bool CheckRecordComparison(RecordComparisonId id,
                                           std::size_t instruction) noexcept {
    if (id.value() >= input.record_comparisons.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidRecordComparison, instruction, id.value()));
    }
    return true;
  }

  [[nodiscard]] bool CheckAggregate(AggregateId id, std::size_t instruction) {
    if (id.value() >= input.aggregates.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidAggregate, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->aggregates, id, instruction) : true;
  }

  [[nodiscard]] bool CheckSymbol(SymbolId id, std::size_t instruction) noexcept {
    if (id.value() >= input.symbols.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidSymbol, instruction, id.value()));
    }
    return true;
  }

  [[nodiscard]] bool CheckTarget(InstructionAddress address, std::size_t instruction) noexcept {
    if (address.value() >= input.instructions.size()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidBranchTarget, instruction, address.value()));
    }
    if (!merge_targets.empty()) {
      SetBit(merge_targets, address.value(), true);
    }
    return true;
  }

  template <typename Operation>
  [[nodiscard]] bool CheckControlAndValues(const Operation& operation, std::size_t index) {
    if constexpr (std::is_same_v<Operation, HaltInstruction>) {
      return true;
    } else if constexpr (std::is_same_v<Operation, CurrentTimeInstruction>) {
      if (!IsValid(operation.kind)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, HaltConstraintInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::Delete) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (!IsValid(operation.action) || operation.action == BytecodeConflictAction::Ignore) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (operation.message.value() >= input.constants.size() ||
          input.constants[operation.message.value()].type() != SqlValueType::Text) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidConstant, index, operation.message.value()));
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, RaiseInstruction>) {
      if (!IsValid(operation.action)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (operation.action == BytecodeConflictAction::Ignore) {
        if (operation.message.has_value()) {
          return Fail(ErrorAt(ProgramErrorCode::InvalidRegister, index));
        }
      } else {
        if (!operation.message.has_value()) {
          return Fail(ErrorAt(ProgramErrorCode::InvalidRegister, index));
        }
        if (const auto result = CheckRegister(*operation.message, index); !result) {
          return result;
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, StrictTypeCheckInstruction>) {
      if (!IsValid(operation.type)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (operation.message.value() >= input.constants.size() ||
          input.constants[operation.message.value()].type() != SqlValueType::Text) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidConstant, index, operation.message.value()));
      }
      return CheckRegister(operation.value, index);
    } else if constexpr (std::is_same_v<Operation, CallSubroutineInstruction> ||
                         std::is_same_v<Operation, ReturnSubroutineInstruction>) {
      if (operation.subroutine.value() >= input.subroutines.size()) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidSubroutine, index, operation.subroutine.value()));
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, InitCoroutineInstruction> ||
                         std::is_same_v<Operation, ResumeCoroutineInstruction> ||
                         std::is_same_v<Operation, YieldCoroutineInstruction> ||
                         std::is_same_v<Operation, EndCoroutineInstruction> ||
                         std::is_same_v<Operation, CancelCoroutineInstruction>) {
      if (operation.coroutine.value() >= input.coroutines.size()) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCoroutine, index, operation.coroutine.value()));
      }
      if constexpr (std::is_same_v<Operation, ResumeCoroutineInstruction>) {
        if (operation.first_destination.has_value()) {
          const auto& descriptor = input.coroutines[operation.coroutine.value()];
          if (const auto range = CheckRange(*operation.first_destination, descriptor.output_count,
                                            InstructionAddress{static_cast<std::uint32_t>(index)});
              !range) {
            return range;
          }
          const std::uint64_t source = descriptor.first_output.value();
          const std::uint64_t destination = operation.first_destination->value();
          if (source < destination + descriptor.output_count &&
              destination < source + descriptor.output_count) {
            return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index));
          }
        }
        return CheckTarget(operation.exhausted_target, index);
      } else {
        return true;
      }
    } else if constexpr (std::is_same_v<Operation, LoadConstantInstruction>) {
      if (operation.constant.value() >= input.constants.size()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidConstant, index, operation.constant.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, LoadParameterInstruction>) {
      if (operation.parameter.value() >= input.parameter_count) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidParameter, index, operation.parameter.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CopyInstruction>) {
      if (const auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, EncodeRecordInstruction>) {
      if (operation.value_count == 0U) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index));
      }
      if (const auto result = CheckRange(operation.first_value, operation.value_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      if (const auto result = CheckRegister(operation.output, index); !result) {
        return result;
      }
      if (operation.output.value() >= operation.first_value.value() &&
          operation.output.value() - operation.first_value.value() < operation.value_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index));
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, MoveInstruction>) {
      if (operation.count == 0U) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index));
      }
      const InstructionAddress address{static_cast<std::uint32_t>(index)};
      if (const auto result = CheckRange(operation.first_input, operation.count, address);
          !result) {
        return result;
      }
      if (const auto result = CheckRange(operation.first_output, operation.count, address);
          !result) {
        return result;
      }
      if (operation.first_input.value() < operation.first_output.value() + operation.count &&
          operation.first_output.value() < operation.first_input.value() + operation.count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index));
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, UnaryInstruction>) {
      if (!IsValid(operation.operation)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (const auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, BinaryInstruction>) {
      if (!IsValid(operation.operation)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (const auto result = CheckRegister(operation.left, index); !result) {
        return result;
      }
      if (const auto result = CheckRegister(operation.right, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, ApplyAffinityInstruction>) {
      if (!IsValid(operation.affinity)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (const auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, MustBeIntegerInstruction> ||
                         std::is_same_v<Operation, RealAffinityInstruction> ||
                         std::is_same_v<Operation, RealStorageAffinityInstruction>) {
      if (const auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CastInstruction>) {
      if (!IsValid(operation.target)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (const auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CompareInstruction>) {
      if (!IsValid(operation.comparison) || !IsValid(operation.affinity)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (const auto result = CheckSymbol(operation.collation, index); !result) {
        return result;
      }
      if (const auto result = CheckRegister(operation.left, index); !result) {
        return result;
      }
      if (const auto result = CheckRegister(operation.right, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CallScalarInstruction>) {
      if (const auto result = CheckSymbol(operation.function, index); !result) {
        return result;
      }
      if (const auto result = CheckSymbol(operation.collation, index); !result) {
        return result;
      }
      if (const auto result = CheckRange(operation.first_argument, operation.argument_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, JumpInstruction>) {
      return CheckTarget(operation.target, index);
    } else if constexpr (std::is_same_v<Operation, JumpIfInstruction>) {
      if (!IsValid(operation.condition)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (const auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckTarget(operation.target, index);
    } else if constexpr (std::is_same_v<Operation, OnceInstruction>) {
      if (operation.site.value() >= input.once_site_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOnceSite, index, operation.site.value()));
      }
      return CheckTarget(operation.already_seen_target, index);
    } else if constexpr (std::is_same_v<Operation, ResultRowInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Select) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (operation.count != input.result_columns.size()) {
        return Fail(ErrorAt(ProgramErrorCode::ResultShapeMismatch, index, operation.count));
      }
      return CheckRange(operation.first, operation.count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }
  template <typename Operation>
  [[nodiscard]] bool CheckCursorInstructions(const Operation& operation, std::size_t index) {
    if constexpr (std::is_same_v<Operation, OpenReadCursorInstruction> ||
                  std::is_same_v<Operation, CloseCursorInstruction>) {
      return CheckCursor(operation.cursor, index);
    } else if constexpr (std::is_same_v<Operation, NullRowInstruction>) {
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (IsMutationCursor(operation.cursor.value())) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index, operation.cursor.value()));
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, OpenMutationCursorInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Delete &&
          input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::SchemaDdl) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (input.transaction_access != ProgramTransactionAccess::Write) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable) {
        return Fail(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
                            operation.cursor.value()));
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, OpenWriteCursorInstruction>) {
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].pending_root) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, CloseWriteCursorInstruction>) {
      return CheckWriteCursor(operation.cursor, index);
    } else if constexpr (std::is_same_v<Operation, FilterVirtualCursorInstruction>) {
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::VirtualTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (operation.has_idx_str) {
        if (const auto result = CheckSymbol(operation.idx_str, index); !result) {
          return result;
        }
      }
      if (operation.argument_count > 0U) {
        if (operation.first_argument.value() > input.register_count ||
            operation.argument_count > input.register_count - operation.first_argument.value()) {
          return Fail(
              ErrorAt(ProgramErrorCode::InvalidRegister, index, operation.first_argument.value()));
        }
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, RewindInstruction>) {
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex ||
          input.cursors[operation.cursor.value()].storage == CursorStorageKind::VirtualTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, NextInstruction>) {
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      const ReadCursorDescriptor& next_cursor = input.cursors[operation.cursor.value()];
      const bool ordered_ephemeral =
          next_cursor.storage == CursorStorageKind::EphemeralIndex &&
          next_cursor.relation.has_value() &&
          input.relations[next_cursor.relation->value()].relation_purpose ==
              RelationPurpose::OrderedLookup;
      if (next_cursor.storage == CursorStorageKind::EphemeralIndex && !ordered_ephemeral) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, LastInstruction>) {
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex ||
          input.cursors[operation.cursor.value()].storage == CursorStorageKind::VirtualTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, PreviousInstruction>) {
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex ||
          input.cursors[operation.cursor.value()].storage == CursorStorageKind::VirtualTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.previous_target, index);
    } else if constexpr (std::is_same_v<Operation, ClearRowIdListInstruction>) {
      if (has_rowid_list != nullptr) {
        *has_rowid_list = true;
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, AppendRowIdListInstruction>) {
      if (has_rowid_list != nullptr) {
        *has_rowid_list = true;
      }
      return CheckRegister(operation.input, index);
    } else if constexpr (std::is_same_v<Operation, RewindRowIdListInstruction>) {
      if (has_rowid_list != nullptr) {
        *has_rowid_list = true;
      }
      if (const auto result = CheckRegister(operation.output, index); !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, NextRowIdListInstruction>) {
      if (has_rowid_list != nullptr) {
        *has_rowid_list = true;
      }
      if (const auto result = CheckRegister(operation.output, index); !result) {
        return result;
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, SeekRowIdInstruction>) {
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (!IsValid(operation.mode)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable) {
        return Fail(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
                            operation.cursor.value()));
      }
      if (const auto result = CheckRegister(operation.key, index); !result) {
        return result;
      }
      return CheckTarget(operation.missing_target, index);
    } else if constexpr (std::is_same_v<Operation, SeekTableRowIdInstruction>) {
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      const ReadCursorDescriptor& cursor = input.cursors[operation.cursor.value()];
      if (operation.without_rowid_pk_count > 0U) {
        if (cursor.storage != CursorStorageKind::Index ||
            operation.without_rowid_pk_count != cursor.index_key_field_count) {
          return Fail(ErrorAt(ProgramErrorCode::IndexOperationRequiresIndex, index,
                              operation.cursor.value()));
        }
        return CheckRange(operation.key, operation.without_rowid_pk_count,
                          InstructionAddress(static_cast<std::uint32_t>(index)));
      }
      if (cursor.storage != CursorStorageKind::RowIdTable) {
        return Fail(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
                            operation.cursor.value()));
      }
      return CheckRegister(operation.key, index);
    } else if constexpr (std::is_same_v<Operation, SeekIndexInstruction> ||
                         std::is_same_v<Operation, CheckIndexRangeInstruction>) {
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (!IsValid(operation.mode)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      const ReadCursorDescriptor& cursor = input.cursors[operation.cursor.value()];
      const bool ordered_ephemeral = cursor.storage == CursorStorageKind::EphemeralIndex &&
                                     cursor.relation.has_value() &&
                                     input.relations[cursor.relation->value()].relation_purpose ==
                                         RelationPurpose::OrderedLookup;
      if (cursor.storage != CursorStorageKind::Index && !ordered_ephemeral) {
        return Fail(ErrorAt(ProgramErrorCode::IndexOperationRequiresIndex, index,
                            operation.cursor.value()));
      }
      const std::size_t key_limit = ordered_ephemeral ? 1U : cursor.index_columns.size();
      if (operation.key_count == 0U || operation.key_count > key_limit) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
      }
      if (const auto result = CheckRange(operation.first_key, operation.key_count,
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
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      const ReadCursorDescriptor& cursor = input.cursors[operation.cursor.value()];
      if (cursor.storage != CursorStorageKind::EphemeralIndex || !cursor.relation.has_value()) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      const OrderingRecordDescriptor& relation = input.relations[cursor.relation->value()];
      if (relation.relation_purpose == RelationPurpose::OrderedLookup) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index, cursor.relation->value()));
      }
      if (operation.key_count == 0U || operation.key_count > relation.key_field_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
      }
      if (const auto result = CheckRange(operation.first_key, operation.key_count,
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
      if (const auto result = CheckCursor(operation.cursor, index, CursorOperandAccess::ReadOnly);
          !result) {
        return result;
      }
      if (operation.field.value() >= input.cursors[operation.cursor.value()].fields.size()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field.value()));
      }
      if constexpr (std::is_same_v<Operation, ReadFieldInstruction>) {
        if (operation.missing_value_affinity.has_value() &&
            !IsValid(*operation.missing_value_affinity)) {
          return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
        }
      } else {
        if (const auto result = CheckSymbol(operation.function, index); !result) {
          return result;
        }
        if (const auto result = CheckRegister(operation.argument, index); !result) {
          return result;
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, ReadRowIdInstruction>) {
      if (const auto result = CheckCursor(operation.cursor, index, CursorOperandAccess::ReadOnly);
          !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable &&
          input.cursors[operation.cursor.value()].storage != CursorStorageKind::EphemeralTable &&
          input.cursors[operation.cursor.value()].storage != CursorStorageKind::VirtualTable) {
        return Fail(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
                            operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }
  template <typename Operation>
  [[nodiscard]] bool CheckMutationAndSchemaInstructions(const Operation& operation,
                                                        std::size_t index) {
    if constexpr (std::is_same_v<Operation, ResolveInsertRowIdInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::CreateTable &&
          input.statement_kind != ProgramStatementKind::CreateIndex &&
          input.statement_kind != ProgramStatementKind::SchemaDdl &&
          input.statement_kind != ProgramStatementKind::Analyze) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (const auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      if (operation.autoinc_max.has_value()) {
        if (input.statement_kind != ProgramStatementKind::Insert) {
          return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
        }
        if (const auto result = CheckRegister(*operation.autoinc_max, index); !result) {
          return result;
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CheckRowIdExistsInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (const auto result = CheckRegister(operation.rowid, index); !result) {
        return result;
      }
      if (operation.ignored_rowid.has_value()) {
        if (const auto result = CheckRegister(*operation.ignored_rowid, index); !result) {
          return result;
        }
      }
      return CheckTarget(operation.not_found_target, index);
    } else if constexpr (std::is_same_v<Operation, FindUniqueIndexConflictInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::Index || !cursor.unique) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (const auto result = CheckRange(operation.first_key, cursor.key_term_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      if (operation.ignored_rowid.has_value()) {
        if (const auto result = CheckRegister(*operation.ignored_rowid, index); !result) {
          return result;
        }
      }
      if (const auto result = CheckRegister(operation.conflict_rowid_output, index); !result) {
        return result;
      }
      return CheckTarget(operation.no_conflict_target, index);
    } else if constexpr (std::is_same_v<Operation, DeleteConflictingRowInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (operation.descriptor.value() >= input.conflict_deletes.size()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index,
                            operation.descriptor.value()));
      }
      const ConflictDeleteDescriptor& desc = input.conflict_deletes[operation.descriptor.value()];
      if (const auto result = CheckWriteCursor(desc.table_cursor, index); !result) {
        return result;
      }
      for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
        if (const auto result = CheckWriteCursor(entry.index_cursor, index); !result) {
          return result;
        }
      }
      return CheckRegister(operation.rowid, index);
    } else if constexpr (std::is_same_v<Operation, LoadAutoIncrementInstruction> ||
                         std::is_same_v<Operation, StoreAutoIncrementInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.sequence_cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.sequence_cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index,
                            operation.sequence_cursor.value()));
      }
      if (operation.table_name.value() >= input.constants.size() ||
          input.constants[operation.table_name.value()].type() != SqlValueType::Text) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidConstant, index, operation.table_name.value()));
      }
      const RegisterId first = [&]() {
        if constexpr (std::is_same_v<Operation, LoadAutoIncrementInstruction>) {
          return operation.first_output;
        } else {
          return operation.first_state;
        }
      }();
      return CheckRange(first, 3U, InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, UpdateAutoIncrementMaxInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckRegister(operation.max_register, index); !result) {
        return result;
      }
      return CheckRegister(operation.candidate_rowid, index);
    } else if constexpr (std::is_same_v<Operation, CheckInsertRowIdInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.rowid, index);
    } else if constexpr (std::is_same_v<Operation, CheckUpdateRowIdInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::Insert) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (const auto result = CheckRegister(operation.old_rowid, index); !result) {
        return result;
      }
      return CheckRegister(operation.new_rowid, index);
    } else if constexpr (std::is_same_v<Operation, BuildTableRecordInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::CreateTable &&
          input.statement_kind != ProgramStatementKind::CreateIndex &&
          input.statement_kind != ProgramStatementKind::SchemaDdl &&
          input.statement_kind != ProgramStatementKind::Analyze) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (!IsValid(operation.affinity_mode)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (operation.value_count != input.write_cursors[operation.cursor.value()].columns.size()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      if (const auto result = CheckRange(operation.first_value, operation.value_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CheckUniqueIndexInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::CreateIndex) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::Index || !cursor.unique) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (operation.key_count != cursor.key_term_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
      }
      if (const auto result = CheckRange(operation.first_key, operation.key_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      if (operation.ignored_rowid.has_value()) {
        return CheckRegister(*operation.ignored_rowid, index);
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, InsertIndexInstruction> ||
                         std::is_same_v<Operation, DeleteIndexInstruction>) {
      const bool insert = std::is_same_v<Operation, InsertIndexInstruction>;
      if ((insert && input.statement_kind != ProgramStatementKind::Insert &&
           input.statement_kind != ProgramStatementKind::Update &&
           input.statement_kind != ProgramStatementKind::CreateIndex) ||
          (!insert && input.statement_kind != ProgramStatementKind::Delete &&
           input.statement_kind != ProgramStatementKind::Update &&
           input.statement_kind != ProgramStatementKind::Insert)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::Index ||
          operation.value_count != cursor.index_columns.size()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, InsertSorterIndexInstruction>) {
      if (const auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      if (!input.sorters[operation.sorter.value()].index_refill_cursor.has_value()) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index, operation.sorter.value()));
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, InsertTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::CreateTable &&
          input.statement_kind != ProgramStatementKind::CreateIndex &&
          input.statement_kind != ProgramStatementKind::SchemaDdl &&
          input.statement_kind != ProgramStatementKind::Analyze) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (const auto result = CheckRegister(operation.rowid, index); !result) {
        return result;
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, DeleteTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Delete) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.rowid, index);
    } else if constexpr (std::is_same_v<Operation, DeleteCurrentTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Delete &&
          input.statement_kind != ProgramStatementKind::SchemaDdl) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable) {
        return Fail(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
                            operation.cursor.value()));
      }
      return CheckTarget(operation.exhausted_target, index);
    } else if constexpr (std::is_same_v<Operation, UpdateCurrentTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Update) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable) {
        return Fail(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
                            operation.cursor.value()));
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, UpdateTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::Insert) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (const auto result = CheckRegister(operation.old_rowid, index); !result) {
        return result;
      }
      if (const auto result = CheckRegister(operation.new_rowid, index); !result) {
        return result;
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, EnsureDatabaseInitializedInstruction>) {
      if ((input.statement_kind != ProgramStatementKind::CreateTable &&
           input.statement_kind != ProgramStatementKind::SchemaDdl) ||
          input.transaction_access != ProgramTransactionAccess::Write) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, CreateTableRootInstruction>) {
      const bool create_table = input.statement_kind == ProgramStatementKind::CreateTable &&
                                !operation.cursor.has_value();
      const bool analyze =
          input.statement_kind == ProgramStatementKind::Analyze && operation.cursor.has_value();
      if ((!create_table && !analyze) ||
          input.transaction_access != ProgramTransactionAccess::Write) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (operation.cursor.has_value()) {
        if (const auto result = CheckWriteCursor(*operation.cursor, index); !result) {
          return result;
        }
        const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor->value()];
        if (cursor.storage != WriteCursorStorageKind::RowIdTable || !cursor.pending_root) {
          return Fail(
              ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor->value()));
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CreateIndexRootInstruction>) {
      if ((input.statement_kind != ProgramStatementKind::CreateIndex &&
           input.statement_kind != ProgramStatementKind::CreateTable) ||
          input.transaction_access != ProgramTransactionAccess::Write) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::Index || !cursor.pending_root) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, ClearStat1Instruction>) {
      if (input.statement_kind != ProgramStatementKind::Analyze || !IsValid(operation.scope)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::RowIdTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if ((operation.scope == Stat1ClearScope::Database) != !operation.name.has_value()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegister, index));
      }
      return operation.name.has_value() ? CheckRegister(*operation.name, index) : true;
    } else if constexpr (std::is_same_v<Operation, ComputeIndexStat1Instruction>) {
      if (input.statement_kind != ProgramStatementKind::Analyze) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (!IsValid(operation.policy)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      const ReadCursorDescriptor& cursor = input.cursors[operation.cursor.value()];
      if (cursor.storage != CursorStorageKind::Index || operation.key_term_count == 0U ||
          operation.key_term_count > cursor.index_columns.size()) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, ComputeTableStat1Instruction>) {
      if (input.statement_kind != ProgramStatementKind::Analyze) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (const auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, IncrementSchemaCookieInstruction>) {
      if ((input.statement_kind != ProgramStatementKind::CreateTable &&
           input.statement_kind != ProgramStatementKind::CreateIndex &&
           input.statement_kind != ProgramStatementKind::SchemaDdl &&
           input.statement_kind != ProgramStatementKind::Analyze) ||
          input.transaction_access != ProgramTransactionAccess::Write) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      return CheckRegister(operation.output, index);
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }
  template <typename Operation>
  [[nodiscard]] bool CheckSorterAndTopNInstructions(const Operation& operation, std::size_t index) {
    if constexpr (std::is_same_v<Operation, OpenSorterInstruction> ||
                  std::is_same_v<Operation, ResetSorterInstruction> ||
                  std::is_same_v<Operation, CloseSorterInstruction>) {
      return CheckSorter(operation.sorter, index);
    } else if constexpr (std::is_same_v<Operation, InsertSorterInstruction>) {
      if (const auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.sorters[operation.sorter.value()];
      if (operation.value_count != descriptor.field_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, InsertEncodedSorterInstruction>) {
      if (const auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, RewindSorterInstruction>) {
      if (const auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadSorterFieldInstruction>) {
      if (const auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      if (operation.field >= input.sorters[operation.sorter.value()].field_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextSorterInstruction>) {
      if (const auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, OpenTopNInstruction>) {
      if (const auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      return CheckRegister(operation.bound, index);
    } else if constexpr (std::is_same_v<Operation, CheckTopNInstruction>) {
      if (const auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.top_ns[operation.top_n.value()];
      if (operation.key_count != descriptor.key_field_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
      }
      if (const auto result = CheckRange(operation.first_key, operation.key_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckTarget(operation.rejected_target, index);
    } else if constexpr (std::is_same_v<Operation, InsertTopNInstruction>) {
      if (const auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.top_ns[operation.top_n.value()];
      if (operation.value_count != descriptor.field_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, InsertEncodedTopNInstruction>) {
      if (const auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, RewindTopNInstruction>) {
      if (const auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadTopNFieldInstruction>) {
      if (const auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      if (operation.field >= input.top_ns[operation.top_n.value()].field_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextTopNInstruction>) {
      if (const auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, ResetTopNInstruction>) {
      if (const auto result = CheckTopN(operation.top_n, index); !result) {
        return result;
      }
      return operation.residual_bound.has_value() ? CheckRegister(*operation.residual_bound, index)
                                                  : true;
    } else if constexpr (std::is_same_v<Operation, CloseTopNInstruction>) {
      return CheckTopN(operation.top_n, index);
    } else if constexpr (std::is_same_v<Operation, OpenHashGroupInstruction> ||
                         std::is_same_v<Operation, CloseHashGroupInstruction>) {
      return CheckHashGroup(operation.hash_group, index);
    } else if constexpr (std::is_same_v<Operation, StepHashGroupInstruction>) {
      if (const auto result = CheckHashGroup(operation.hash_group, index); !result) {
        return result;
      }
      const HashGroupDescriptor& descriptor = input.hash_groups[operation.hash_group.value()];
      if (operation.value_count != descriptor.step_value_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, RewindHashGroupInstruction>) {
      if (const auto result = CheckHashGroup(operation.hash_group, index); !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadHashGroupFieldInstruction>) {
      if (const auto result = CheckHashGroup(operation.hash_group, index); !result) {
        return result;
      }
      if (operation.field >= input.hash_groups[operation.hash_group.value()].output_field_count()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextHashGroupInstruction>) {
      if (const auto result = CheckHashGroup(operation.hash_group, index); !result) {
        return result;
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, OpenHashJoinInstruction> ||
                         std::is_same_v<Operation, SealHashJoinInstruction> ||
                         std::is_same_v<Operation, NullHashJoinInstruction> ||
                         std::is_same_v<Operation, CloseHashJoinInstruction>) {
      return CheckHashJoin(operation.hash_join, index);
    } else if constexpr (std::is_same_v<Operation, CheckHashJoinInstruction>) {
      if (const auto result = CheckHashJoin(operation.hash_join, index); !result) {
        return result;
      }
      if (const auto result = CheckTarget(operation.ready_target, index); !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, BuildHashJoinInstruction>) {
      if (const auto result = CheckHashJoin(operation.hash_join, index); !result) {
        return result;
      }
      const HashJoinDescriptor& descriptor = input.hash_joins[operation.hash_join.value()];
      if (operation.value_count != descriptor.total_field_count()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, ProbeHashJoinInstruction>) {
      if (const auto result = CheckHashJoin(operation.hash_join, index); !result) {
        return result;
      }
      const HashJoinDescriptor& descriptor = input.hash_joins[operation.hash_join.value()];
      if (operation.key_count != descriptor.key_columns.size()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
      }
      if (const auto result = CheckRange(operation.first_key, operation.key_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckTarget(operation.missing_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadHashJoinFieldInstruction>) {
      if (const auto result =
              CheckHashJoin(operation.hash_join, index, CursorOperandAccess::ReadOnly);
          !result) {
        return result;
      }
      if (operation.field >= input.hash_joins[operation.hash_join.value()].total_field_count()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextHashJoinInstruction>) {
      if (const auto result = CheckHashJoin(operation.hash_join, index); !result) {
        return result;
      }
      return CheckTarget(operation.next_target, index);
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }
  template <typename Operation>
  [[nodiscard]] bool CheckRelationAndAggregateInstructions(const Operation& operation,
                                                           std::size_t index) {
    if constexpr (std::is_same_v<Operation, OpenRelationInstruction> ||
                  std::is_same_v<Operation, ResetRelationInstruction> ||
                  std::is_same_v<Operation, CloseRelationInstruction>) {
      return CheckRelation(operation.relation, index);
    } else if constexpr (std::is_same_v<Operation, SealRelationInstruction> ||
                         std::is_same_v<Operation, CheckRelationLookupInstruction>) {
      if (const auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const auto purpose = input.relations[operation.relation.value()].relation_purpose;
      if (purpose != RelationPurpose::Lookup && purpose != RelationPurpose::OrderedLookup &&
          !(std::is_same_v<Operation, SealRelationInstruction> &&
            (purpose == RelationPurpose::ReusableMembership ||
             purpose == RelationPurpose::ScopedMembership ||
             purpose == RelationPurpose::Materialized))) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                            operation.relation.value()));
      }
      if constexpr (std::is_same_v<Operation, CheckRelationLookupInstruction>) {
        if (const auto result = CheckTarget(operation.ready_target, index); !result) {
          return result;
        }
        return CheckTarget(operation.empty_target, index);
      } else {
        return true;
      }
    } else if constexpr (std::is_same_v<Operation, CheckRelationMembershipInstruction> ||
                         std::is_same_v<Operation, ProbeRelationMembershipInstruction>) {
      if (const auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const auto& descriptor = input.relations[operation.relation.value()];
      const bool valid_purpose =
          descriptor.relation_purpose == RelationPurpose::ReusableMembership ||
          (std::is_same_v<Operation, ProbeRelationMembershipInstruction> &&
           descriptor.relation_purpose == RelationPurpose::ScopedMembership);
      if (!valid_purpose) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                            operation.relation.value()));
      }
      if constexpr (std::is_same_v<Operation, CheckRelationMembershipInstruction>) {
        return CheckTarget(operation.ready_target, index);
      } else {
        if (!descriptor.track_nulls && operation.missing_target != operation.null_target) {
          return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                              operation.relation.value()));
        }
        if (const auto result = CheckRegister(operation.key, index); !result) {
          return result;
        }
        for (const InstructionAddress target :
             {operation.found_target, operation.missing_target, operation.null_target}) {
          if (const auto result = CheckTarget(target, index); !result) {
            return result;
          }
        }
        return true;
      }
    } else if constexpr (std::is_same_v<Operation, InsertRelationInstruction>) {
      if (const auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (!IsValid(operation.mode)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      const OrderingRecordDescriptor& descriptor = input.relations[operation.relation.value()];
      if ((descriptor.relation_purpose == RelationPurpose::Materialized ||
           descriptor.relation_purpose == RelationPurpose::Queue ||
           descriptor.relation_purpose == RelationPurpose::OrderedLookup) &&
          operation.mode != RelationInsertMode::KeepExisting) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                            operation.relation.value()));
      }
      if (operation.value_count != descriptor.field_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      if (const auto result = CheckRange(operation.first_value, operation.value_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckTarget(operation.duplicate_target, index);
    } else if constexpr (std::is_same_v<Operation, ContainsRelationInstruction>) {
      if (const auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.relations[operation.relation.value()];
      if (descriptor.relation_purpose == RelationPurpose::Materialized ||
          descriptor.relation_purpose == RelationPurpose::Queue ||
          descriptor.relation_purpose == RelationPurpose::OrderedLookup) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                            operation.relation.value()));
      }
      if (operation.key_count != descriptor.key_field_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
      }
      if (const auto result = CheckRange(operation.first_key, operation.key_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckTarget(operation.found_target, index);
    } else if constexpr (std::is_same_v<Operation, DeleteRelationInstruction>) {
      if (const auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.relations[operation.relation.value()];
      if (descriptor.relation_purpose == RelationPurpose::Materialized ||
          descriptor.relation_purpose == RelationPurpose::Queue ||
          descriptor.relation_purpose == RelationPurpose::OrderedLookup) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                            operation.relation.value()));
      }
      if (operation.key_count != descriptor.key_field_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
      }
      return CheckRange(operation.first_key, operation.key_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, RewindRelationInstruction>) {
      if (const auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (input.relations[operation.relation.value()].relation_purpose !=
          RelationPurpose::Membership) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                            operation.relation.value()));
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadRelationFieldInstruction>) {
      if (const auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (input.relations[operation.relation.value()].relation_purpose !=
          RelationPurpose::Membership) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                            operation.relation.value()));
      }
      if (operation.field >= input.relations[operation.relation.value()].field_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextRelationInstruction>) {
      if (const auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (input.relations[operation.relation.value()].relation_purpose !=
          RelationPurpose::Membership) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                            operation.relation.value()));
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, PopRelationInstruction>) {
      if (const auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.relations[operation.relation.value()];
      if (descriptor.relation_purpose != RelationPurpose::Queue) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                            operation.relation.value()));
      }
      const std::uint32_t payload_count = descriptor.field_count + 1U - descriptor.key_field_count;
      if (operation.output_count != payload_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.output_count));
      }
      if (const auto result = CheckRange(operation.first_output, operation.output_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, EvaluateWindowInstruction>) {
      if (operation.window.value() >= input.windows.size()) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidAggregate, index, operation.window.value()));
      }
      if (const auto result = CheckRelation(operation.input_relation, index); !result) {
        return result;
      }
      if (const auto result = CheckRelation(operation.output_relation, index); !result) {
        return result;
      }
      if (operation.input_relation == operation.output_relation) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                            operation.output_relation.value()));
      }
      const WindowDescriptor& win = input.windows[operation.window.value()];
      const OrderingRecordDescriptor& in_rel = input.relations[operation.input_relation.value()];
      const OrderingRecordDescriptor& out_rel = input.relations[operation.output_relation.value()];
      if (in_rel.relation_purpose != RelationPurpose::Materialized ||
          out_rel.relation_purpose != RelationPurpose::Materialized ||
          in_rel.field_count != win.input_field_count ||
          out_rel.field_count != win.passthrough_count + win.invocations.size()) {
        return Fail(
            ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index, operation.window.value()));
      }
      if (operation.bound_count != win.bound_count) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.bound_count));
      }
      if (operation.bound_count > 0U) {
        return CheckRange(operation.first_bound, operation.bound_count,
                          InstructionAddress(static_cast<std::uint32_t>(index)));
      }
      return true;
    } else if constexpr (std::is_same_v<Operation, CompareRecordsInstruction>) {
      if (const auto result = CheckRecordComparison(operation.comparison, index); !result) {
        return result;
      }
      const std::uint32_t field_count =
          input.record_comparisons[operation.comparison.value()].field_count;
      if (const auto result = CheckRange(operation.left_first, field_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      if (const auto result = CheckRange(operation.right_first, field_count,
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
      if (const auto result = CheckAggregate(operation.aggregate, index); !result) {
        return result;
      }
      const AggregateDescriptor& descriptor = input.aggregates[operation.aggregate.value()];
      if (const auto result = CheckRange(operation.first_argument, descriptor.argument_count,
                                         InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return operation.effect_output.has_value() ? CheckRegister(*operation.effect_output, index)
                                                 : true;
    } else if constexpr (std::is_same_v<Operation, FinalizeAggregateInstruction>) {
      if (const auto result = CheckAggregate(operation.aggregate, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
  }

  template <typename Operation>
  void NoteSummaryForOp(const Operation& operation) noexcept {
    if constexpr (std::is_same_v<Operation, CompareInstruction>) {
      if (operation.collation.value() < 64U) [[likely]] {
        compare_collation_mask_ |= (std::uint64_t{1} << operation.collation.value());
      } else {
        compare_collation_overflow_ = true;
      }
    } else if constexpr (std::is_same_v<Operation, CallScalarInstruction> ||
                         std::is_same_v<Operation, CallColumnScalarInstruction>) {
      has_scalar_calls_ = true;
    } else if constexpr (std::is_same_v<Operation, RewindInstruction> ||
                         std::is_same_v<Operation, LastInstruction> ||
                         std::is_same_v<Operation, NextInstruction> ||
                         std::is_same_v<Operation, PreviousInstruction> ||
                         std::is_same_v<Operation, OpenMutationCursorInstruction> ||
                         std::is_same_v<Operation, DeleteCurrentTableInstruction> ||
                         std::is_same_v<Operation, UpdateCurrentTableInstruction>) {
      if (operation.cursor.value() < 64U) {
        peek_disqualified_mask_ |= (std::uint64_t{1} << operation.cursor.value());
      }
    } else if constexpr (std::is_same_v<Operation, SeekRowIdInstruction>) {
      if (operation.mode != RowIdSeekMode::Equal && operation.cursor.value() < 64U) {
        peek_disqualified_mask_ |= (std::uint64_t{1} << operation.cursor.value());
      }
    } else if constexpr (std::is_same_v<Operation, SeekTableRowIdInstruction>) {
      if ((peek_is_write || operation.without_rowid_pk_count != 0U) &&
          operation.cursor.value() < 64U) {
        peek_disqualified_mask_ |= (std::uint64_t{1} << operation.cursor.value());
      }
    }
  }

  template <typename Operation>
  [[nodiscard]] bool CheckOperation(const Operation& operation, std::size_t index) {
    bool ok = false;
    if constexpr (kIsControlAndValues<Operation>) {
      ok = CheckControlAndValues(operation, index);
    } else if constexpr (kIsCursorInstructions<Operation>) {
      ok = CheckCursorInstructions(operation, index);
    } else if constexpr (kIsMutationAndSchemaInstructions<Operation>) {
      ok = CheckMutationAndSchemaInstructions(operation, index);
    } else if constexpr (kIsSorterAndTopNInstructions<Operation>) {
      ok = CheckSorterAndTopNInstructions(operation, index);
    } else if constexpr (kIsRelationAndAggregateInstructions<Operation>) {
      ok = CheckRelationAndAggregateInstructions(operation, index);
    } else {
      static_assert(std::is_same_v<Operation, void>);
    }
    if (ok && execution_summary != nullptr) {
      NoteSummaryForOp(operation);
    }
    return ok;
  }

  [[nodiscard]] bool IsMutationCursor(std::size_t cursor_index) {
    if (!mutation_cursors_scanned) {
      mutation_cursors_scanned = true;
      if (input.cursors.size() > 64U) {
        overflow_mutation_cursors.assign(input.cursors.size(), 0U);
      }
      for (const Instruction& instruction : input.instructions) {
        if (const auto* mutation = InstructionAs<OpenMutationCursorInstruction>(&instruction);
            mutation != nullptr && mutation->cursor.value() < input.cursors.size()) {
          const std::size_t id = mutation->cursor.value();
          if (id < 64U) {
            inline_mutation_cursors |= std::uint64_t{1U} << id;
          } else {
            overflow_mutation_cursors[id] = 1U;
          }
        }
      }
    }
    if (cursor_index < 64U) {
      return (inline_mutation_cursors & (std::uint64_t{1U} << cursor_index)) != 0U;
    }
    return cursor_index < overflow_mutation_cursors.size() &&
           overflow_mutation_cursors[cursor_index] != 0U;
  }

  const ProgramInput& input;
  std::optional<InstructionOwnership> ownership;
  std::span<std::uint64_t> merge_targets;
  bool* has_rowid_list = nullptr;
  ProgramExecutionSummary* execution_summary = nullptr;
  bool peek_is_write = false;
  bool mutation_cursors_scanned = false;
  std::uint64_t inline_mutation_cursors = 0;
  std::vector<std::uint8_t> overflow_mutation_cursors;
  std::uint64_t peek_disqualified_mask_ = 0U;
  std::uint64_t compare_collation_mask_ = 0U;
  bool compare_collation_overflow_ = false;
  bool has_scalar_calls_ = false;
  ProgramError error_{};
};

ProgramResult<void> InstructionChecker::Run() {
  for (std::size_t index = 0; index < input.instructions.size(); ++index) {
    const bool checked = DispatchInstruction(
        input.instructions[index],
        [&](const auto& operation) -> bool { return CheckOperation(operation, index); });
    if (!checked) {
      return std::unexpected(error_);
    }
  }
  if (execution_summary != nullptr && input.cursors.size() <= 64U) {
    std::uint64_t peek_mask = 0U;
    if (!input.cursors.empty() &&
        (!peek_is_write || (input.cursors.size() == 1U && !input.write_cursors.empty()))) {
      for (std::size_t i = 0U; i < input.cursors.size(); ++i) {
        if (input.cursors[i].database_index == 0U &&
            input.cursors[i].storage == CursorStorageKind::RowIdTable) {
          peek_mask |= (std::uint64_t{1} << i);
        }
      }
    }
    execution_summary->peek_single_row_cursor_mask = peek_mask & ~peek_disqualified_mask_;
    execution_summary->compare_collation_mask = compare_collation_mask_;
    execution_summary->instruction_summary_valid = true;
    execution_summary->compare_collation_overflow = compare_collation_overflow_;
    execution_summary->has_scalar_calls = has_scalar_calls_;
  }
  return {};
}

}  // namespace

ProgramResult<void> CheckInstructions(const ProgramInput& input,
                                      std::optional<InstructionOwnership> ownership,
                                      std::span<std::uint64_t> merge_targets, bool* has_rowid_list,
                                      ProgramExecutionSummary* execution_summary_out) {
  return InstructionChecker(input, ownership, merge_targets, has_rowid_list, execution_summary_out)
      .Run();
}

bool TryFinalizeTrustedSimpleRead(ProgramInput& input, ProgramLimits limits,
                                  const TrustedBuilderSummary& tracked,
                                  ProgramAnalysis& out) noexcept {
  const std::size_t insn_count = input.instructions.size();
  const std::size_t max_bytes = limits.maximum_owned_bytes;
  if (insn_count == 0U || insn_count > 256U ||
      input.statement_kind != ProgramStatementKind::Select ||
      input.transaction_access != ProgramTransactionAccess::Read ||
      input.rollback_mode != ProgramRollbackMode::TransactionScope ||
      input.write_effects.multi_write || input.write_effects.may_abort ||
      input.mutation_result.publishes_changes ||
      input.mutation_result.publishes_last_insert_rowid || input.register_count > 64U ||
      input.cursors.size() > 32U ||
      (input.sorters.size() + input.top_ns.size() + input.aggregates.size() +
       input.hash_groups.size()) > 16U ||
      max_bytes < (std::size_t{1} << 20U)) {
    return false;
  }
  const std::size_t empty_aux_sizes = input.write_cursors.size() | input.hash_joins.size() |
                                      input.windows.size() | input.conflict_deletes.size() |
                                      input.subroutines.size() | input.coroutines.size() |
                                      input.relations.size();
  const std::size_t aux_caps = input.write_cursors.capacity() | input.hash_joins.capacity() |
                               input.record_comparisons.capacity() | input.windows.capacity() |
                               input.conflict_deletes.capacity() | input.subroutines.capacity() |
                               input.coroutines.capacity() | input.sorters.capacity() |
                               input.top_ns.capacity() | input.relations.capacity() |
                               input.hash_groups.capacity();
  if (empty_aux_sizes != 0U || aux_caps > 64U) {
    return false;
  }
  const std::size_t combined_sizes =
      insn_count | input.cursors.size() | input.sorters.size() | input.top_ns.size() |
      input.hash_groups.size() | input.record_comparisons.size() | input.constants.size() |
      input.symbols.size() | input.result_columns.size() | input.aggregates.size() |
      static_cast<std::size_t>(input.register_count) |
      static_cast<std::size_t>(input.parameter_count);
  if (combined_sizes > 256U || input.once_site_count > insn_count ||
      limits.maximum_instructions < 256U || limits.maximum_registers < 256U ||
      limits.maximum_cursors < 512U || limits.maximum_sorters < 256U ||
      limits.maximum_top_ns < 256U || limits.maximum_hash_groups < 256U ||
      limits.maximum_hash_joins < 256U || limits.maximum_relations < 256U ||
      limits.maximum_record_comparisons < 256U || limits.maximum_parameters < 256U ||
      limits.maximum_constants < 256U || limits.maximum_symbols < 256U ||
      limits.maximum_result_columns < 256U || limits.maximum_aggregates < 256U ||
      limits.maximum_analysis_words < ProgramLimits{}.maximum_analysis_words ||
      limits.maximum_analysis_edge_words < ProgramLimits{}.maximum_analysis_edge_words ||
      input.instructions.capacity() > 4096U || input.constants.capacity() > 4096U ||
      input.symbols.capacity() > 4096U || input.cursors.capacity() > 256U ||
      input.result_columns.capacity() > 256U || input.aggregates.capacity() > 256U) {
    return false;
  }

  std::size_t rb = (input.constants.capacity() * sizeof(SqlValue)) +
                   (input.symbols.capacity() * sizeof(std::string)) +
                   (input.cursors.capacity() * sizeof(ReadCursorDescriptor)) +
                   (input.write_cursors.capacity() * sizeof(WriteCursorDescriptor)) +
                   (input.sorters.capacity() * sizeof(OrderingRecordDescriptor)) +
                   (input.top_ns.capacity() * sizeof(OrderingRecordDescriptor)) +
                   (input.hash_groups.capacity() * sizeof(HashGroupDescriptor)) +
                   (input.hash_joins.capacity() * sizeof(HashJoinDescriptor)) +
                   (input.relations.capacity() * sizeof(OrderingRecordDescriptor)) +
                   (input.record_comparisons.capacity() * sizeof(RecordComparisonDescriptor)) +
                   (input.result_columns.capacity() * sizeof(ResultColumnMetadata)) +
                   (input.instructions.capacity() * sizeof(Instruction)) +
                   (input.aggregates.capacity() * sizeof(AggregateDescriptor)) +
                   (input.windows.capacity() * sizeof(WindowDescriptor)) +
                   (input.conflict_deletes.capacity() * sizeof(ConflictDeleteDescriptor)) +
                   (input.subroutines.capacity() * sizeof(SubroutineDescriptor)) +
                   (input.coroutines.capacity() * sizeof(CoroutineDescriptor));

  std::size_t max_const_bytes = 0U;
  for (const auto& value : input.constants) {
    const SqlValueType t = value.type();
    if (t == SqlValueType::Text || t == SqlValueType::Blob || value.has_pointer()) [[unlikely]] {
      if (const auto text = value.text_value(); text.has_value()) {
        max_const_bytes = std::max(max_const_bytes, text->bytes().size());
      } else if (const auto blob = value.blob_value(); blob.has_value()) {
        max_const_bytes = std::max(max_const_bytes, blob->size());
      }
      const std::size_t dyn_r = value.owned_capacity_bytes();
      if (dyn_r > (std::size_t{1} << 18U)) {
        return false;
      }
      rb += dyn_r;
    }
  }
  for (const auto& symbol : input.symbols) {
    if (symbol.capacity() > 4096U) {
      return false;
    }
    rb += symbol.capacity();
  }
  bool uses_extra_databases = false;
  std::uint64_t peek_mask = 0U;
  const std::size_t cursor_count = input.cursors.size();
  for (std::size_t i = 0U; i < cursor_count; ++i) {
    const auto& cursor = input.cursors[i];
    if ((cursor.storage != CursorStorageKind::RowIdTable &&
         cursor.storage != CursorStorageKind::Index) ||
        cursor.virtual_table.has_value() || cursor.relation.has_value() ||
        cursor.fields.capacity() > 4096U || cursor.index_columns.capacity() > 4096U) [[unlikely]] {
      return false;
    }
    if (cursor.database_index != 0U) {
      uses_extra_databases = true;
    } else if (cursor.storage == CursorStorageKind::RowIdTable) {
      peek_mask |= (std::uint64_t{1} << i);
    }
    rb += (cursor.fields.capacity() * sizeof(CursorFieldSource)) +
          (cursor.index_columns.capacity() * sizeof(IndexColumnMetadata));
  }
  for (const auto& sorter : input.sorters) {
    if (sorter.key_columns.capacity() > 1024U) {
      return false;
    }
    rb += sorter.key_columns.capacity() * sizeof(OrderingColumnMetadata);
  }
  for (const auto& top_n : input.top_ns) {
    if (top_n.key_columns.capacity() > 1024U) {
      return false;
    }
    rb += top_n.key_columns.capacity() * sizeof(OrderingColumnMetadata);
  }
  for (const auto& hg : input.hash_groups) {
    if (hg.key_columns.capacity() > 1024U || hg.aggregates.capacity() > 1024U ||
        hg.aggregate_has_filter.capacity() > 1024U) {
      return false;
    }
    rb += (hg.key_columns.capacity() * sizeof(OrderingColumnMetadata)) +
          (hg.aggregates.capacity() * sizeof(AggregateDescriptor)) +
          (hg.aggregate_has_filter.capacity() * sizeof(std::uint8_t));
  }
  for (const auto& cmp : input.record_comparisons) {
    if (cmp.key_columns.capacity() > 1024U) {
      return false;
    }
    rb += cmp.key_columns.capacity() * sizeof(RecordComparisonColumnMetadata);
  }
  for (const auto& column : input.result_columns) {
    if (column.name.capacity() > 4096U || !IsValidText(column.name, true) ||
        !IsValid(column.affinity)) [[unlikely]] {
      return false;
    }
    rb += column.name.capacity();
    if (column.declared_type.has_value()) {
      if (column.declared_type->capacity() > 4096U || !IsValidText(*column.declared_type, true))
          [[unlikely]] {
        return false;
      }
      rb += column.declared_type->capacity();
    }
  }
  if (rb > max_bytes) [[unlikely]] {
    return false;
  }

  if (cursor_count != 0U) {
    input.requires_database_snapshot = true;
  }
  out.metrics = ProgramVerificationMetrics{
      .owned_bytes = rb,
      .analysis_words = 0U,
      .processed_edge_words = 0U,
      .reachable_instruction_count = insn_count,
      .maximum_subroutine_depth = 0U,
  };
  out.execution_summary = ProgramExecutionSummary{
      .peek_single_row_cursor_mask = peek_mask & ~tracked.peek_disqualified_mask,
      .compare_collation_mask = tracked.compare_collation_mask,
      .max_constant_bytes = max_const_bytes,
      .instruction_summary_valid = true,
      .compare_collation_overflow = tracked.compare_collation_overflow,
      .has_scalar_calls = tracked.has_scalar_calls,
      .has_max_constant_bytes = true,
      .uses_extra_databases = uses_extra_databases,
  };
  return true;
}

}  // namespace modern_sqlite::bytecode_detail
