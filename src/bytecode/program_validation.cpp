#include "program_internal.hpp"

namespace modern_sqlite::bytecode_detail {
namespace {

template <typename T>
inline constexpr bool kIsControlAndValues =
    std::is_same_v<T, ApplyAffinityInstruction> || std::is_same_v<T, BinaryInstruction> ||
    std::is_same_v<T, CallScalarInstruction> || std::is_same_v<T, CallSubroutineInstruction> ||
    std::is_same_v<T, CancelCoroutineInstruction> || std::is_same_v<T, CastInstruction> ||
    std::is_same_v<T, CompareInstruction> || std::is_same_v<T, CopyInstruction> ||
    std::is_same_v<T, CurrentTimeInstruction> || std::is_same_v<T, EncodeRecordInstruction> ||
    std::is_same_v<T, EndCoroutineInstruction> || std::is_same_v<T, HaltConstraintInstruction> ||
    std::is_same_v<T, RaiseInstruction> || std::is_same_v<T, StrictTypeCheckInstruction> ||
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
    std::is_same_v<T, FilterVirtualCursorInstruction> || std::is_same_v<T, LastInstruction> ||
    std::is_same_v<T, NextInstruction> || std::is_same_v<T, NextRelationPrefixInstruction> ||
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
    std::is_same_v<T, CheckRowIdExistsInstruction> ||
    std::is_same_v<T, CheckUniqueIndexInstruction> ||
    std::is_same_v<T, CheckUpdateRowIdInstruction> || std::is_same_v<T, ClearStat1Instruction> ||
    std::is_same_v<T, ComputeIndexStat1Instruction> ||
    std::is_same_v<T, ComputeTableStat1Instruction> ||
    std::is_same_v<T, CreateIndexRootInstruction> ||
    std::is_same_v<T, CreateTableRootInstruction> ||
    std::is_same_v<T, DeleteConflictingRowInstruction> ||
    std::is_same_v<T, DeleteCurrentTableInstruction> || std::is_same_v<T, DeleteIndexInstruction> ||
    std::is_same_v<T, DeleteTableInstruction> ||
    std::is_same_v<T, EnsureDatabaseInitializedInstruction> ||
    std::is_same_v<T, FindUniqueIndexConflictInstruction> ||
    std::is_same_v<T, IncrementSchemaCookieInstruction> ||
    std::is_same_v<T, InsertIndexInstruction> || std::is_same_v<T, InsertSorterIndexInstruction> ||
    std::is_same_v<T, InsertTableInstruction> || std::is_same_v<T, LoadAutoIncrementInstruction> ||
    std::is_same_v<T, ResolveInsertRowIdInstruction> ||
    std::is_same_v<T, StoreAutoIncrementInstruction> ||
    std::is_same_v<T, UpdateAutoIncrementMaxInstruction> ||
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
    } else if constexpr (std::is_same_v<Operation, CurrentTimeInstruction>) {
      if (!IsValid(operation.kind)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, HaltConstraintInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kInsert &&
          input.statement_kind != ProgramStatementKind::kUpdate &&
          input.statement_kind != ProgramStatementKind::kDelete) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (!IsValid(operation.action) || operation.action == BytecodeConflictAction::kIgnore) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (operation.message.value() >= input.constants.size() ||
          input.constants[operation.message.value()].type() != SqlValueType::kText) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidConstant, index, operation.message.value()));
      }
      return {};
    } else if constexpr (std::is_same_v<Operation, RaiseInstruction>) {
      if (!IsValid(operation.action)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (operation.action == BytecodeConflictAction::kIgnore) {
        if (operation.message.has_value()) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidRegister, index));
        }
      } else {
        if (!operation.message.has_value()) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidRegister, index));
        }
        if (auto result = CheckRegister(*operation.message, index); !result) {
          return result;
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, StrictTypeCheckInstruction>) {
      if (!IsValid(operation.type)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidEnumValue, index));
      }
      if (operation.message.value() >= input.constants.size() ||
          input.constants[operation.message.value()].type() != SqlValueType::kText) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidConstant, index, operation.message.value()));
      }
      return CheckRegister(operation.value, index);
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
          input.statement_kind != ProgramStatementKind::kUpdate &&
          input.statement_kind != ProgramStatementKind::kSchemaDdl) {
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
    } else if constexpr (std::is_same_v<Operation, FilterVirtualCursorInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage != CursorStorageKind::kVirtualTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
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
              ErrorAt(ProgramErrorCode::kInvalidRegister, index, operation.first_argument.value()));
        }
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, RewindInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralIndex ||
          input.cursors[operation.cursor.value()].storage == CursorStorageKind::kVirtualTable) {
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
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralIndex ||
          input.cursors[operation.cursor.value()].storage == CursorStorageKind::kVirtualTable) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index, operation.cursor.value()));
      }
      return CheckTarget(operation.empty_target, index);
    } else if constexpr (std::is_same_v<Operation, PreviousInstruction>) {
      if (auto result = CheckCursor(operation.cursor, index); !result) {
        return result;
      }
      if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralIndex ||
          input.cursors[operation.cursor.value()].storage == CursorStorageKind::kVirtualTable) {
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
          input.cursors[operation.cursor.value()].storage != CursorStorageKind::kEphemeralTable &&
          input.cursors[operation.cursor.value()].storage != CursorStorageKind::kVirtualTable) {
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
          input.statement_kind != ProgramStatementKind::kSchemaDdl &&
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
      if (operation.autoinc_max.has_value()) {
        if (input.statement_kind != ProgramStatementKind::kInsert) {
          return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
        }
        if (auto result = CheckRegister(*operation.autoinc_max, index); !result) {
          return result;
        }
      }
      return CheckRegister(operation.output, index);
    } else if constexpr (std::is_same_v<Operation, CheckRowIdExistsInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kInsert &&
          input.statement_kind != ProgramStatementKind::kUpdate) {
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
      if (operation.ignored_rowid.has_value()) {
        if (auto result = CheckRegister(*operation.ignored_rowid, index); !result) {
          return result;
        }
      }
      return CheckTarget(operation.not_found_target, index);
    } else if constexpr (std::is_same_v<Operation, FindUniqueIndexConflictInstruction>) {
      if (input.statement_kind != ProgramStatementKind::kInsert &&
          input.statement_kind != ProgramStatementKind::kUpdate) {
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
      if (input.statement_kind != ProgramStatementKind::kInsert &&
          input.statement_kind != ProgramStatementKind::kUpdate) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (operation.descriptor.value() >= input.conflict_deletes.size()) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index,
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
      if (input.statement_kind != ProgramStatementKind::kInsert) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckWriteCursor(operation.sequence_cursor, index); !result) {
        return result;
      }
      if (input.write_cursors[operation.sequence_cursor.value()].storage !=
          WriteCursorStorageKind::kRowIdTable) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, index,
                                       operation.sequence_cursor.value()));
      }
      if (operation.table_name.value() >= input.constants.size() ||
          input.constants[operation.table_name.value()].type() != SqlValueType::kText) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kInvalidConstant, index, operation.table_name.value()));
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
      if (input.statement_kind != ProgramStatementKind::kInsert) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidExecutionMetadata, index));
      }
      if (auto result = CheckRegister(operation.max_register, index); !result) {
        return result;
      }
      return CheckRegister(operation.candidate_rowid, index);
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
          input.statement_kind != ProgramStatementKind::kSchemaDdl &&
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
          input.statement_kind != ProgramStatementKind::kSchemaDdl &&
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
      if (input.statement_kind != ProgramStatementKind::kDelete &&
          input.statement_kind != ProgramStatementKind::kSchemaDdl) {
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
      if ((input.statement_kind != ProgramStatementKind::kCreateTable &&
           input.statement_kind != ProgramStatementKind::kSchemaDdl) ||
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
      if ((input.statement_kind != ProgramStatementKind::kCreateIndex &&
           input.statement_kind != ProgramStatementKind::kCreateTable) ||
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
           input.statement_kind != ProgramStatementKind::kSchemaDdl &&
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

ProgramResult<void> CheckInstructions(const ProgramInput& input,
                                      std::optional<InstructionOwnership> ownership) {
  return InstructionChecker(input, ownership).Run();
}

}  // namespace modern_sqlite::bytecode_detail
