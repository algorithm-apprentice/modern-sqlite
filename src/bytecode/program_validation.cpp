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
                     std::optional<InstructionOwnership> ownership_state) noexcept
      : input(input_program), ownership(ownership_state) {}

  [[nodiscard]] ProgramResult<void> Run();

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
          ErrorAt(ProgramErrorCode::InvalidSubroutineControl, instruction, id.value()));
    }
    owner = region;
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckRegister(RegisterId id, std::size_t instruction) const {
    if (id.value() >= input.register_count) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidRegister, instruction, id.value()));
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckRange(RegisterId first, std::uint32_t count,
                                               InstructionAddress instruction) const {
    const std::uint64_t begin = first.value();
    const std::uint64_t end = begin + count;
    if (begin > input.register_count || end > input.register_count) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::InvalidRegisterRange, instruction.value(), end));
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckCursor(
      CursorId id, std::size_t instruction,
      CursorOperandAccess access = CursorOperandAccess::Exclusive) {
    if (id.value() >= input.cursors.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursor, instruction, id.value()));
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
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursor, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->write_cursors, id, instruction)
                                 : ProgramResult<void>{};
  }

  [[nodiscard]] ProgramResult<void> CheckSorter(SorterId id, std::size_t instruction) {
    if (id.value() >= input.sorters.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidSorter, instruction, id.value()));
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
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidTopN, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->top_ns, id, instruction)
                                 : ProgramResult<void>{};
  }

  [[nodiscard]] ProgramResult<void> CheckHashGroup(HashGroupId id, std::size_t instruction) {
    if (id.value() >= input.hash_groups.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashGroup, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->hash_groups, id, instruction)
                                 : ProgramResult<void>{};
  }
  [[nodiscard]] ProgramResult<void> CheckHashJoin(
      HashJoinId id, std::size_t instruction,
      CursorOperandAccess access = CursorOperandAccess::Exclusive) {
    if (id.value() >= input.hash_joins.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidHashJoin, instruction, id.value()));
    }
    if (ownership.has_value() &&
        (access == CursorOperandAccess::Exclusive || input.coroutines.empty())) {
      return CheckOwner(ownership->hash_joins, id, instruction);
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckRelation(RelationId id, std::size_t instruction) {
    if (id.value() >= input.relations.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidRelation, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->relations, id, instruction)
                                 : ProgramResult<void>{};
  }

  [[nodiscard]] ProgramResult<void> CheckRecordComparison(RecordComparisonId id,
                                                          std::size_t instruction) const {
    if (id.value() >= input.record_comparisons.size()) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::InvalidRecordComparison, instruction, id.value()));
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckAggregate(AggregateId id, std::size_t instruction) {
    if (id.value() >= input.aggregates.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidAggregate, instruction, id.value()));
    }
    return ownership.has_value() ? CheckOwner(ownership->aggregates, id, instruction)
                                 : ProgramResult<void>{};
  }

  [[nodiscard]] ProgramResult<void> CheckSymbol(SymbolId id, std::size_t instruction) const {
    if (id.value() >= input.symbols.size()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidSymbol, instruction, id.value()));
    }
    return {};
  }

  [[nodiscard]] ProgramResult<void> CheckTarget(InstructionAddress address,
                                                std::size_t instruction) const {
    if (address.value() >= input.instructions.size()) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::InvalidBranchTarget, instruction, address.value()));
    }
    return {};
  }

  template <typename Operation>
  [[nodiscard]] ProgramResult<void> CheckControlAndValues(const Operation& operation,
                                                          std::size_t index) {
    if constexpr (std::is_same_v<Operation, HaltInstruction>) {
      return {};
    } else if constexpr (std::is_same_v<Operation, CurrentTimeInstruction>) {
      if (!IsValid(operation.kind)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, HaltConstraintInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::Delete) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (!IsValid(operation.action) || operation.action == BytecodeConflictAction::Ignore) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (operation.message.value() >= input.constants.size() ||
          input.constants[operation.message.value()].type() != SqlValueType::Text) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidConstant, index, operation.message.value()));
      }
      return {};
    } else if constexpr (std::is_same_v<Operation, RaiseInstruction>) {
      if (!IsValid(operation.action)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (operation.action == BytecodeConflictAction::Ignore) {
        if (operation.message.has_value()) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidRegister, index));
        }
      } else {
        if (!operation.message.has_value()) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidRegister, index));
        }
        if (auto result = CheckRegister(*operation.message, index); !result) {
          return result;
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, StrictTypeCheckInstruction>) {
      if (!IsValid(operation.type)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (operation.message.value() >= input.constants.size() ||
          input.constants[operation.message.value()].type() != SqlValueType::Text) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidConstant, index, operation.message.value()));
      }
      return CheckRegister(operation.value, index);
    } else if constexpr (std::is_same_v<Operation, CallSubroutineInstruction> ||
                         std::is_same_v<Operation, ReturnSubroutineInstruction>) {
      if (operation.subroutine.value() >= input.subroutines.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidSubroutine, index, operation.subroutine.value()));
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
            return std::unexpected(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index));
          }
        }
        return CheckTarget(operation.exhausted_target, index);
      } else {
        return {};
      }
    } else if constexpr (std::is_same_v<Operation, LoadConstantInstruction>) {
      if (operation.constant.value() >= input.constants.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidConstant, index, operation.constant.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, LoadParameterInstruction>) {
      if (operation.parameter.value() >= input.parameter_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidParameter, index, operation.parameter.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CopyInstruction>) {
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, EncodeRecordInstruction>) {
      if (operation.value_count == 0U) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index));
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index));
      }
      return {};
    } else if constexpr (std::is_same_v<Operation, MoveInstruction>) {
      if (operation.count == 0U) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index));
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidRegisterRange, index));
      }
      return {};
    } else if constexpr (std::is_same_v<Operation, UnaryInstruction>) {
      if (!IsValid(operation.operation)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, BinaryInstruction>) {
      if (!IsValid(operation.operation)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CompareInstruction>) {
      if (!IsValid(operation.comparison) || !IsValid(operation.affinity)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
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
      if (input.statement_kind != ProgramStatementKind::Select) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (operation.count != input.result_columns.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::ResultShapeMismatch, index, operation.count));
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
      if (IsMutationCursor(operation.cursor.value())) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index, operation.cursor.value()));
      }
      return {};
    } else if constexpr (std::is_same_v<Operation, OpenMutationCursorInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Delete &&
          input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::SchemaDdl) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (input.transaction_access != ProgramTransactionAccess::Write) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
                                       operation.cursor.value()));
      }
      return ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, OpenWriteCursorInstruction>) {
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].pending_root) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, CloseWriteCursorInstruction>) {
      return CheckWriteCursor(operation.cursor, index);
    } else if constexpr (std::is_same_v<Operation, FilterVirtualCursorInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::VirtualTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (operation.has_idx_str) {
        if (auto result = CheckSymbol(operation.idx_str, index); !result) {
          return result;
        }
      }
      if (operation.argument_count > 0U) {
        if (operation.first_argument.value() > input.register_count ||
            operation.argument_count > input.register_count - operation.first_argument.value()) {
          return std::unexpected(
              ErrorAt(ProgramErrorCode::InvalidRegister, index, operation.first_argument.value()));
        }
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, RewindInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex ||
          input.cursors[operation.cursor.value()].storage == CursorStorageKind::VirtualTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, NextInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      const ReadCursorDescriptor& next_cursor = input.cursors[operation.cursor.value()];
      const bool ordered_ephemeral =
          next_cursor.storage == CursorStorageKind::EphemeralIndex &&
          next_cursor.relation.has_value() &&
          input.relations[next_cursor.relation->value()].relation_purpose ==
              RelationPurpose::OrderedLookup;
      if (next_cursor.storage == CursorStorageKind::EphemeralIndex && !ordered_ephemeral) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, LastInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex ||
          input.cursors[operation.cursor.value()].storage == CursorStorageKind::VirtualTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, PreviousInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex ||
          input.cursors[operation.cursor.value()].storage == CursorStorageKind::VirtualTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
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
      const ReadCursorDescriptor& cursor = input.cursors[operation.cursor.value()];
      if (operation.without_rowid_pk_count > 0U) {
        if (cursor.storage != CursorStorageKind::Index ||
            operation.without_rowid_pk_count != cursor.index_key_field_count) {
          return std::unexpected(ErrorAt(ProgramErrorCode::IndexOperationRequiresIndex, index,
                                         operation.cursor.value()));
        }
        return CheckRange(operation.key, operation.without_rowid_pk_count,
                          InstructionAddress(static_cast<std::uint32_t>(index)));
      }
      if (cursor.storage != CursorStorageKind::RowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
                                       operation.cursor.value()));
      }
      return CheckRegister(operation.key, index);
    } else if constexpr (std::is_same_v<Operation, SeekIndexInstruction> ||
                         std::is_same_v<Operation, CheckIndexRangeInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (!IsValid(operation.mode)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      const ReadCursorDescriptor& cursor = input.cursors[operation.cursor.value()];
      const bool ordered_ephemeral = cursor.storage == CursorStorageKind::EphemeralIndex &&
                                     cursor.relation.has_value() &&
                                     input.relations[cursor.relation->value()].relation_purpose ==
                                         RelationPurpose::OrderedLookup;
      if (cursor.storage != CursorStorageKind::Index && !ordered_ephemeral) {
        return std::unexpected(ErrorAt(ProgramErrorCode::IndexOperationRequiresIndex, index,
                                       operation.cursor.value()));
      }
      const std::size_t key_limit = ordered_ephemeral ? 1U : cursor.index_columns.size();
      if (operation.key_count == 0U || operation.key_count > key_limit) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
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
      if (cursor.storage != CursorStorageKind::EphemeralIndex || !cursor.relation.has_value()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      const OrderingRecordDescriptor& relation = input.relations[cursor.relation->value()];
      if (relation.relation_purpose == RelationPurpose::OrderedLookup) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index, cursor.relation->value()));
      }
      if (operation.key_count == 0U || operation.key_count > relation.key_field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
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
            ErrorAt(ProgramErrorCode::InvalidField, index, operation.field.value()));
      }
      if constexpr (std::is_same_v<Operation, ReadFieldInstruction>) {
        if (operation.missing_value_affinity.has_value() &&
            !IsValid(*operation.missing_value_affinity)) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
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
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable &&
          input.cursors[operation.cursor.value()].storage != CursorStorageKind::EphemeralTable &&
          input.cursors[operation.cursor.value()].storage != CursorStorageKind::VirtualTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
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
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::CreateTable &&
          input.statement_kind != ProgramStatementKind::CreateIndex &&
          input.statement_kind != ProgramStatementKind::SchemaDdl &&
          input.statement_kind != ProgramStatementKind::Analyze) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (auto result = CheckRegister(operation.input, index); !result) {
        return result;
      }
      if (operation.autoinc_max.has_value()) {
        if (input.statement_kind != ProgramStatementKind::Insert) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
        }
        if (auto result = CheckRegister(*operation.autoinc_max, index); !result) {
          return result;
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CheckRowIdExistsInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (auto result = CheckRegister(operation.rowid, index); !result) {
        return result;
      }
      if (operation.ignored_rowid.has_value()) {
        if (auto result = CheckRegister(*operation.ignored_rowid, index); !result) {
          return result;
        }
      }
      return CheckTarget(operation.not_found_target, index);
    } else if constexpr (std::is_same_v<Operation, FindUniqueIndexConflictInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::Index || !cursor.unique) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (auto result = CheckRange(operation.first_key, cursor.key_term_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      if (operation.ignored_rowid.has_value()) {
        if (auto result = CheckRegister(*operation.ignored_rowid, index); !result) {
          return result;
        }
      }
      if (auto result = CheckRegister(operation.conflict_rowid_output, index); !result) {
        return result;
      }
      return CheckTarget(operation.no_conflict_target, index);
    } else if constexpr (std::is_same_v<Operation, DeleteConflictingRowInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (operation.descriptor.value() >= input.conflict_deletes.size()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index,
                                       operation.descriptor.value()));
      }
      const ConflictDeleteDescriptor& desc = input.conflict_deletes[operation.descriptor.value()];
      if (auto result = CheckWriteCursor(desc.table_cursor, index); !result) {
        return result;
      }
      for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
        if (auto result = CheckWriteCursor(entry.index_cursor, index); !result) {
          return result;
        }
      }
      return CheckRegister(operation.rowid, index);
    } else if constexpr (std::is_same_v<Operation, LoadAutoIncrementInstruction> ||
                         std::is_same_v<Operation, StoreAutoIncrementInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.sequence_cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.sequence_cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index,
                                       operation.sequence_cursor.value()));
      }
      if (operation.table_name.value() >= input.constants.size() ||
          input.constants[operation.table_name.value()].type() != SqlValueType::Text) {
        return std::unexpected(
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckRegister(operation.max_register, index); !result) {
        return result;
      }
      return CheckRegister(operation.candidate_rowid, index);
    } else if constexpr (std::is_same_v<Operation, CheckInsertRowIdInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.rowid, index);
    } else if constexpr (std::is_same_v<Operation, CheckUpdateRowIdInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::Insert) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (auto result = CheckRegister(operation.old_rowid, index); !result) {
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (!IsValid(operation.affinity_mode)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (operation.value_count != input.write_cursors[operation.cursor.value()].columns.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      if (auto result = CheckRange(operation.first_value, operation.value_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CheckUniqueIndexInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::CreateIndex) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::Index || !cursor.unique) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (operation.key_count != cursor.key_term_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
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
      if ((insert && input.statement_kind != ProgramStatementKind::Insert &&
           input.statement_kind != ProgramStatementKind::Update &&
           input.statement_kind != ProgramStatementKind::CreateIndex) ||
          (!insert && input.statement_kind != ProgramStatementKind::Delete &&
           input.statement_kind != ProgramStatementKind::Update &&
           input.statement_kind != ProgramStatementKind::Insert)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::Index ||
          operation.value_count != cursor.index_columns.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, InsertSorterIndexInstruction>) {
      if (auto result = CheckSorter(operation.sorter, index); !result) {
        return result;
      }
      if (!input.sorters[operation.sorter.value()].index_refill_cursor.has_value()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index, operation.sorter.value()));
      }
      return ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, InsertTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Insert &&
          input.statement_kind != ProgramStatementKind::CreateTable &&
          input.statement_kind != ProgramStatementKind::CreateIndex &&
          input.statement_kind != ProgramStatementKind::SchemaDdl &&
          input.statement_kind != ProgramStatementKind::Analyze) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (auto result = CheckRegister(operation.rowid, index); !result) {
        return result;
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, DeleteTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Delete) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.rowid, index);
    } else if constexpr (std::is_same_v<Operation, DeleteCurrentTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Delete &&
          input.statement_kind != ProgramStatementKind::SchemaDdl) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
                                       operation.cursor.value()));
      }
      return CheckTarget(operation.exhausted_target, index);
    } else if constexpr (std::is_same_v<Operation, UpdateCurrentTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Update) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::RowIdOperationRequiresRowIdTable, index,
                                       operation.cursor.value()));
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, UpdateTableInstruction>) {
      if (input.statement_kind != ProgramStatementKind::Update &&
          input.statement_kind != ProgramStatementKind::Insert) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.cursor.value()].storage !=
          WriteCursorStorageKind::RowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if (auto result = CheckRegister(operation.old_rowid, index); !result) {
        return result;
      }
      if (auto result = CheckRegister(operation.new_rowid, index); !result) {
        return result;
      }
      return CheckRegister(operation.record, index);
    } else if constexpr (std::is_same_v<Operation, EnsureDatabaseInitializedInstruction>) {
      if ((input.statement_kind != ProgramStatementKind::CreateTable &&
           input.statement_kind != ProgramStatementKind::SchemaDdl) ||
          input.transaction_access != ProgramTransactionAccess::Write) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      return ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, CreateTableRootInstruction>) {
      const bool create_table = input.statement_kind == ProgramStatementKind::CreateTable &&
                                !operation.cursor.has_value();
      const bool analyze =
          input.statement_kind == ProgramStatementKind::Analyze && operation.cursor.has_value();
      if ((!create_table && !analyze) ||
          input.transaction_access != ProgramTransactionAccess::Write) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (operation.cursor.has_value()) {
        if (auto result = CheckWriteCursor(*operation.cursor, index); !result) {
          return result;
        }
        const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor->value()];
        if (cursor.storage != WriteCursorStorageKind::RowIdTable || !cursor.pending_root) {
          return std::unexpected(
              ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor->value()));
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CreateIndexRootInstruction>) {
      if ((input.statement_kind != ProgramStatementKind::CreateIndex &&
           input.statement_kind != ProgramStatementKind::CreateTable) ||
          input.transaction_access != ProgramTransactionAccess::Write) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::Index || !cursor.pending_root) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, ClearStat1Instruction>) {
      if (input.statement_kind != ProgramStatementKind::Analyze || !IsValid(operation.scope)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.cursor, index); !result) {
        return result;
      }
      const WriteCursorDescriptor& cursor = input.write_cursors[operation.cursor.value()];
      if (cursor.storage != WriteCursorStorageKind::RowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      if ((operation.scope == Stat1ClearScope::Database) != !operation.name.has_value()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidRegister, index));
      }
      return operation.name.has_value() ? CheckRegister(*operation.name, index)
                                        : ProgramResult<void>{};
    } else if constexpr (std::is_same_v<Operation, ComputeIndexStat1Instruction>) {
      if (input.statement_kind != ProgramStatementKind::Analyze) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (!IsValid(operation.policy)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      const ReadCursorDescriptor& cursor = input.cursors[operation.cursor.value()];
      if (cursor.storage != CursorStorageKind::Index || operation.key_term_count == 0U ||
          operation.key_term_count > cursor.index_columns.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, ComputeTableStat1Instruction>) {
      if (input.statement_kind != ProgramStatementKind::Analyze) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
      }
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::RowIdTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, IncrementSchemaCookieInstruction>) {
      if ((input.statement_kind != ProgramStatementKind::CreateTable &&
           input.statement_kind != ProgramStatementKind::CreateIndex &&
           input.statement_kind != ProgramStatementKind::SchemaDdl &&
           input.statement_kind != ProgramStatementKind::Analyze) ||
          input.transaction_access != ProgramTransactionAccess::Write) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidExecutionMetadata, index));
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
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field));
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
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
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
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field));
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
    } else if constexpr (std::is_same_v<Operation, OpenHashGroupInstruction> ||
                         std::is_same_v<Operation, CloseHashGroupInstruction>) {
      return CheckHashGroup(operation.hash_group, index);
    } else if constexpr (std::is_same_v<Operation, StepHashGroupInstruction>) {
      if (auto result = CheckHashGroup(operation.hash_group, index); !result) {
        return result;
      }
      const HashGroupDescriptor& descriptor = input.hash_groups[operation.hash_group.value()];
      if (operation.value_count != descriptor.step_value_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, RewindHashGroupInstruction>) {
      if (auto result = CheckHashGroup(operation.hash_group, index); !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadHashGroupFieldInstruction>) {
      if (auto result = CheckHashGroup(operation.hash_group, index); !result) {
        return result;
      }
      if (operation.field >= input.hash_groups[operation.hash_group.value()].output_field_count()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextHashGroupInstruction>) {
      if (auto result = CheckHashGroup(operation.hash_group, index); !result) {
        return result;
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, OpenHashJoinInstruction> ||
                         std::is_same_v<Operation, SealHashJoinInstruction> ||
                         std::is_same_v<Operation, NullHashJoinInstruction> ||
                         std::is_same_v<Operation, CloseHashJoinInstruction>) {
      return CheckHashJoin(operation.hash_join, index);
    } else if constexpr (std::is_same_v<Operation, CheckHashJoinInstruction>) {
      if (auto result = CheckHashJoin(operation.hash_join, index); !result) {
        return result;
      }
      if (auto result = CheckTarget(operation.ready_target, index); !result) {
        return result;
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, BuildHashJoinInstruction>) {
      if (auto result = CheckHashJoin(operation.hash_join, index); !result) {
        return result;
      }
      const HashJoinDescriptor& descriptor = input.hash_joins[operation.hash_join.value()];
      if (operation.value_count != descriptor.total_field_count()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
      }
      return CheckRange(operation.first_value, operation.value_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, ProbeHashJoinInstruction>) {
      if (auto result = CheckHashJoin(operation.hash_join, index); !result) {
        return result;
      }
      const HashJoinDescriptor& descriptor = input.hash_joins[operation.hash_join.value()];
      if (operation.key_count != descriptor.key_columns.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
      }
      if (auto result = CheckRange(operation.first_key, operation.key_count,
                                   InstructionAddress(static_cast<std::uint32_t>(index)));
          !result) {
        return result;
      }
      return CheckTarget(operation.missing_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadHashJoinFieldInstruction>) {
      if (auto result = CheckHashJoin(operation.hash_join, index, CursorOperandAccess::ReadOnly);
          !result) {
        return result;
      }
      if (operation.field >= input.hash_joins[operation.hash_join.value()].total_field_count()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextHashJoinInstruction>) {
      if (auto result = CheckHashJoin(operation.hash_join, index); !result) {
        return result;
      }
      return CheckTarget(operation.next_target, index);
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
      if (purpose != RelationPurpose::Lookup && purpose != RelationPurpose::OrderedLookup &&
          !(std::is_same_v<Operation, SealRelationInstruction> &&
            (purpose == RelationPurpose::ReusableMembership ||
             purpose == RelationPurpose::ScopedMembership ||
             purpose == RelationPurpose::Materialized))) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if constexpr (std::is_same_v<Operation, CheckRelationMembershipInstruction>) {
        return CheckTarget(operation.ready_target, index);
      } else {
        if (!descriptor.track_nulls && operation.missing_target != operation.null_target) {
          return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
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
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, index));
      }
      const OrderingRecordDescriptor& descriptor = input.relations[operation.relation.value()];
      if ((descriptor.relation_purpose == RelationPurpose::Materialized ||
           descriptor.relation_purpose == RelationPurpose::Queue ||
           descriptor.relation_purpose == RelationPurpose::OrderedLookup) &&
          operation.mode != RelationInsertMode::KeepExisting) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if (operation.value_count != descriptor.field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.value_count));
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
      if (descriptor.relation_purpose == RelationPurpose::Materialized ||
          descriptor.relation_purpose == RelationPurpose::Queue ||
          descriptor.relation_purpose == RelationPurpose::OrderedLookup) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if (operation.key_count != descriptor.key_field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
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
      if (descriptor.relation_purpose == RelationPurpose::Materialized ||
          descriptor.relation_purpose == RelationPurpose::Queue ||
          descriptor.relation_purpose == RelationPurpose::OrderedLookup) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if (operation.key_count != descriptor.key_field_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.key_count));
      }
      return CheckRange(operation.first_key, operation.key_count,
                        InstructionAddress(static_cast<std::uint32_t>(index)));
    } else if constexpr (std::is_same_v<Operation, RewindRelationInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (input.relations[operation.relation.value()].relation_purpose !=
          RelationPurpose::Membership) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, ReadRelationFieldInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (input.relations[operation.relation.value()].relation_purpose !=
          RelationPurpose::Membership) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      if (operation.field >= input.relations[operation.relation.value()].field_count) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidField, index, operation.field));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, NextRelationInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      if (input.relations[operation.relation.value()].relation_purpose !=
          RelationPurpose::Membership) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      return CheckTarget(operation.next_target, index);
    } else if constexpr (std::is_same_v<Operation, PopRelationInstruction>) {
      if (auto result = CheckRelation(operation.relation, index); !result) {
        return result;
      }
      const OrderingRecordDescriptor& descriptor = input.relations[operation.relation.value()];
      if (descriptor.relation_purpose != RelationPurpose::Queue) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                                       operation.relation.value()));
      }
      const std::uint32_t payload_count = descriptor.field_count + 1U - descriptor.key_field_count;
      if (operation.output_count != payload_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.output_count));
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
            ErrorAt(ProgramErrorCode::InvalidAggregate, index, operation.window.value()));
      }
      if (auto result = CheckRelation(operation.input_relation, index); !result) {
        return result;
      }
      if (auto result = CheckRelation(operation.output_relation, index); !result) {
        return result;
      }
      if (operation.input_relation == operation.output_relation) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index,
                                       operation.output_relation.value()));
      }
      const WindowDescriptor& win = input.windows[operation.window.value()];
      const OrderingRecordDescriptor& in_rel = input.relations[operation.input_relation.value()];
      const OrderingRecordDescriptor& out_rel = input.relations[operation.output_relation.value()];
      if (in_rel.relation_purpose != RelationPurpose::Materialized ||
          out_rel.relation_purpose != RelationPurpose::Materialized ||
          in_rel.field_count != win.input_field_count ||
          out_rel.field_count != win.passthrough_count + win.invocations.size()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidOrderingDescriptor, index, operation.window.value()));
      }
      if (operation.bound_count != win.bound_count) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidRegisterRange, index, operation.bound_count));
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
  bool mutation_cursors_scanned = false;
  std::uint64_t inline_mutation_cursors = 0;
  std::vector<std::uint8_t> overflow_mutation_cursors;
};

ProgramResult<void> InstructionChecker::Run() {
  for (std::size_t index = 0; index < input.instructions.size(); ++index) {
    const auto checked = DispatchInstruction(input.instructions[index],
                                             [&](const auto& operation) -> ProgramResult<void> {
                                               return CheckOperation(operation, index);
                                             });
    if (!checked) {
      return checked;
    }
  }
  return {};
}

}  // namespace

ProgramResult<void> CheckInstructions(const ProgramInput& input,
                                      std::optional<InstructionOwnership> ownership) {
  return InstructionChecker(input, ownership).Run();
}

}  // namespace modern_sqlite::bytecode_detail
