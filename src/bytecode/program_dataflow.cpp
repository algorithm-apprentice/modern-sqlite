#include "program_internal.hpp"

namespace modern_sqlite::bytecode_detail {
namespace {

template <typename T>
inline constexpr bool kIsSorterOrTopN =
    std::is_same_v<T, CheckTopNInstruction> || std::is_same_v<T, CloseSorterInstruction> ||
    std::is_same_v<T, CloseTopNInstruction> || std::is_same_v<T, InsertEncodedSorterInstruction> ||
    std::is_same_v<T, InsertEncodedTopNInstruction> ||
    std::is_same_v<T, InsertSorterIndexInstruction> || std::is_same_v<T, InsertSorterInstruction> ||
    std::is_same_v<T, InsertTopNInstruction> || std::is_same_v<T, NextSorterInstruction> ||
    std::is_same_v<T, NextTopNInstruction> || std::is_same_v<T, OpenSorterInstruction> ||
    std::is_same_v<T, OpenTopNInstruction> || std::is_same_v<T, ReadSorterFieldInstruction> ||
    std::is_same_v<T, ReadTopNFieldInstruction> || std::is_same_v<T, ResetSorterInstruction> ||
    std::is_same_v<T, ResetTopNInstruction> || std::is_same_v<T, RewindSorterInstruction> ||
    std::is_same_v<T, RewindTopNInstruction>;

template <typename T>
inline constexpr bool kIsRelationOrAggregate =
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

template <typename T>
inline constexpr bool kIsCursorOp =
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
inline constexpr bool kIsMutationOrSchemaOp =
    std::is_same_v<T, BuildTableRecordInstruction> ||
    std::is_same_v<T, CheckInsertRowIdInstruction> ||
    std::is_same_v<T, CheckRowIdExistsInstruction> ||
    std::is_same_v<T, CheckUniqueIndexInstruction> ||
    std::is_same_v<T, CheckUpdateRowIdInstruction> || std::is_same_v<T, ClearStat1Instruction> ||
    std::is_same_v<T, CreateIndexRootInstruction> ||
    std::is_same_v<T, CreateTableRootInstruction> ||
    std::is_same_v<T, DeleteConflictingRowInstruction> ||
    std::is_same_v<T, DeleteCurrentTableInstruction> || std::is_same_v<T, DeleteIndexInstruction> ||
    std::is_same_v<T, DeleteTableInstruction> ||
    std::is_same_v<T, EnsureDatabaseInitializedInstruction> ||
    std::is_same_v<T, FindUniqueIndexConflictInstruction> ||
    std::is_same_v<T, InsertIndexInstruction> || std::is_same_v<T, InsertTableInstruction> ||
    std::is_same_v<T, LoadAutoIncrementInstruction> ||
    std::is_same_v<T, ResolveInsertRowIdInstruction> ||
    std::is_same_v<T, StoreAutoIncrementInstruction> ||
    std::is_same_v<T, UpdateAutoIncrementMaxInstruction> ||
    std::is_same_v<T, UpdateCurrentTableInstruction> || std::is_same_v<T, UpdateTableInstruction>;

template <typename T>
inline constexpr bool kIsValueOrControlOp =
    std::is_same_v<T, ApplyAffinityInstruction> || std::is_same_v<T, BinaryInstruction> ||
    std::is_same_v<T, CallScalarInstruction> || std::is_same_v<T, CallSubroutineInstruction> ||
    std::is_same_v<T, CancelCoroutineInstruction> || std::is_same_v<T, CastInstruction> ||
    std::is_same_v<T, CompareInstruction> || std::is_same_v<T, ComputeIndexStat1Instruction> ||
    std::is_same_v<T, ComputeTableStat1Instruction> || std::is_same_v<T, CopyInstruction> ||
    std::is_same_v<T, CurrentTimeInstruction> || std::is_same_v<T, EncodeRecordInstruction> ||
    std::is_same_v<T, EndCoroutineInstruction> || std::is_same_v<T, HaltConstraintInstruction> ||
    std::is_same_v<T, RaiseInstruction> || std::is_same_v<T, StrictTypeCheckInstruction> ||
    std::is_same_v<T, HaltInstruction> || std::is_same_v<T, IncrementSchemaCookieInstruction> ||
    std::is_same_v<T, InitCoroutineInstruction> || std::is_same_v<T, JumpIfInstruction> ||
    std::is_same_v<T, JumpInstruction> || std::is_same_v<T, LoadConstantInstruction> ||
    std::is_same_v<T, LoadParameterInstruction> || std::is_same_v<T, MoveInstruction> ||
    std::is_same_v<T, MustBeIntegerInstruction> || std::is_same_v<T, OnceInstruction> ||
    std::is_same_v<T, RealAffinityInstruction> ||
    std::is_same_v<T, RealStorageAffinityInstruction> || std::is_same_v<T, ResultRowInstruction> ||
    std::is_same_v<T, ResumeCoroutineInstruction> ||
    std::is_same_v<T, ReturnSubroutineInstruction> || std::is_same_v<T, UnaryInstruction> ||
    std::is_same_v<T, YieldCoroutineInstruction>;

}  // namespace

ProgramResult<void> ProgramAnalyzer::RequireInitialized(RegisterId id, bool record_read) {
  if (record_read && !subroutines.reads.empty()) {
    SetBit(std::span<std::uint64_t>{subroutines.reads}.subspan(
               static_cast<std::size_t>(active_scope) * register_words, register_words),
           id.value(), true);
  }
  if (!BitIsSet(std::span<const std::uint64_t>{state}.first(register_words), id.value())) {
    if (active_scope != main_scope) {
      if (invalidation_words != 0U &&
          BitIsSet(state.subspan(invalidation_offset, invalidation_words), id.value())) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kUninitializedRegister, instruction_index, id.value()));
      }
      // Callee bits track definite writes; other reads become caller requirements.
      SetBit(std::span<std::uint64_t>{subroutines.inputs}.subspan(
                 static_cast<std::size_t>(active_scope) * register_words, register_words),
             id.value(), true);
      return {};
    }
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kUninitializedRegister, instruction_index, id.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRange(RegisterId first, std::uint32_t count) {
  for (std::uint32_t offset = 0; offset < count; ++offset) {
    const auto id = RegisterId(first.value() + offset);
    if (auto result = RequireInitialized(id); !result) {
      return result;
    }
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireStoppedCoroutines() const {
  for (std::size_t coroutine = 0; coroutine < input.coroutines.size(); ++coroutine) {
    if ((state[coroutine_offset + coroutine] & kCoroutineLive) != 0U) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::CoroutineStateConflict, instruction_index, coroutine));
    }
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequirePrivateResources(bool closing) const {
  if (closing) {
    for (std::size_t cursor = 0; cursor < state_cursor_count; ++cursor) {
      if (GetCursorState(state, register_words, cursor) != CursorState::kClosed) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kCursorStateConflict, instruction_index, cursor));
      }
    }
  }
  for (std::size_t capability = 0; capability < capability_count; ++capability) {
    const std::size_t index = capability_offset + capability;
    const bool reusable = index >= relation_offset && index < aggregate_offset &&
                          input.relations[index - relation_offset].relation_purpose ==
                              RelationPurpose::ReusableMembership;
    if (reusable && IsMembershipReadinessState(static_cast<CapabilityState>(state[index]))) {
      continue;
    }
    if (state[index] != 0U && (closing || reusable)) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kCapabilityStateConflict, instruction_index, capability));
    }
  }
  return {};
}

void ProgramAnalyzer::SetRegisterDefined(RegisterId id, bool defined) noexcept {
  SetBit(state.first(register_words), id.value(), defined);
  if (invalidation_words != 0U) {
    SetBit(state.subspan(invalidation_offset, invalidation_words), id.value(), !defined);
  }
}

void ProgramAnalyzer::InitializeRegister(RegisterId id) noexcept {
  SetRegisterDefined(id, true);
  if (!subroutines.writes.empty() &&
      !(active_scope == main_scope && IsEntryConstant(instruction_index))) {
    SetBit(std::span<std::uint64_t>{subroutines.writes}.subspan(
               static_cast<std::size_t>(active_scope) * register_words, register_words),
           id.value(), true);
  }
}

CursorState ProgramAnalyzer::CursorStateOf(CursorId cursor) const noexcept {
  return GetCursorState(state, register_words, cursor.value());
}

void ProgramAnalyzer::SetCursorStateOf(CursorId cursor, CursorState value) noexcept {
  SetCursorState(state, register_words, cursor, value);
}

std::size_t ProgramAnalyzer::WriteCursorIndex(WriteCursorId cursor) const noexcept {
  return input.cursors.size() + cursor.value();
}

CursorState ProgramAnalyzer::WriteCursorStateOf(WriteCursorId cursor) const noexcept {
  return GetCursorState(state, register_words, WriteCursorIndex(cursor));
}

void ProgramAnalyzer::SetWriteCursorStateOf(WriteCursorId cursor, CursorState value) noexcept {
  SetCursorState(state, register_words, WriteCursorIndex(cursor), value);
}

CursorState ProgramAnalyzer::RowIdListState() const noexcept {
  return GetCursorState(state, register_words, rowid_list_state_index);
}

void ProgramAnalyzer::SetRowIdListState(CursorState value) noexcept {
  SetCursorState(state, register_words, rowid_list_state_index, value);
}

CapabilityState ProgramAnalyzer::SorterState(SorterId sorter) const noexcept {
  return static_cast<CapabilityState>(state[capability_offset + sorter.value()]);
}

void ProgramAnalyzer::SetSorterState(SorterId sorter, CapabilityState value) noexcept {
  state[capability_offset + sorter.value()] = static_cast<std::uint64_t>(value);
}

CapabilityState ProgramAnalyzer::TopNState(TopNId top_n) const noexcept {
  return static_cast<CapabilityState>(state[top_n_offset + top_n.value()]);
}

void ProgramAnalyzer::SetTopNState(TopNId top_n, CapabilityState value) noexcept {
  state[top_n_offset + top_n.value()] = static_cast<std::uint64_t>(value);
}

CapabilityState ProgramAnalyzer::RelationState(RelationId relation) const noexcept {
  return static_cast<CapabilityState>(state[relation_offset + relation.value()]);
}

void ProgramAnalyzer::SetRelationState(RelationId relation, CapabilityState value) noexcept {
  state[relation_offset + relation.value()] = static_cast<std::uint64_t>(value);
}

AggregateCapabilityState ProgramAnalyzer::AggregateState(AggregateId aggregate) const noexcept {
  return static_cast<AggregateCapabilityState>(state[aggregate_offset + aggregate.value()]);
}

void ProgramAnalyzer::SetAggregateState(AggregateId aggregate,
                                        AggregateCapabilityState value) noexcept {
  state[aggregate_offset + aggregate.value()] = static_cast<std::uint64_t>(value);
}

ProgramResult<void> ProgramAnalyzer::Fallthrough() {
  if (instruction_index + 1 >= instruction_count) {
    return std::unexpected(ErrorAt(ProgramErrorCode::kFallthroughPastEnd, instruction_index));
  }
  return MergeState(instruction_index + 1, state, true);
}

ProgramResult<void> ProgramAnalyzer::RequireOpen(CursorId cursor) const {
  if (CursorStateOf(cursor) == CursorState::kClosed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCursorNotOpen, instruction_index, cursor.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequirePositioned(CursorId cursor) {
  if (active_scope != main_scope && cursor_input_words != 0U) {
    const auto owner = subroutines.coroutine_ownership[input.coroutines.size() + cursor.value()];
    if (owner.has_value() && *owner != active_scope) {
      SetBit(std::span<std::uint64_t>{subroutines.positioned_cursor_inputs}.subspan(
                 static_cast<std::size_t>(active_scope) * cursor_input_words, cursor_input_words),
             cursor.value(), true);
      return {};
    }
  }
  if (CursorStateOf(cursor) != CursorState::kPositioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCursorNotPositioned, instruction_index, cursor.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireCursorInputs(std::size_t producer) {
  const auto inputs = std::span<const std::uint64_t>{subroutines.positioned_cursor_inputs}.subspan(
      producer * cursor_input_words, cursor_input_words);
  for (std::size_t word = 0; word < cursor_input_words; ++word) {
    if (!ChargeAnalysisWork()) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kAnalysisWorkLimitExceeded, instruction_index));
    }
    auto required = inputs[word];
    while (required != 0U) {
      if (!ChargeAnalysisWork()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kAnalysisWorkLimitExceeded, instruction_index));
      }
      const auto bit = static_cast<std::size_t>(std::countr_zero(required));
      if (auto checked =
              RequirePositioned(CursorId{static_cast<std::uint32_t>(word * kBitsPerWord + bit)});
          !checked) {
        return checked;
      }
      required &= required - 1U;
    }
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireWriteOpen(WriteCursorId cursor) const {
  if (WriteCursorStateOf(cursor) == CursorState::kClosed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCursorNotOpen, instruction_index, cursor.value()));
  }
  if (WriteCursorStateOf(cursor) != CursorState::kUnpositioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCursorStateConflict, instruction_index, cursor.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRowIdListOpen() const {
  if (!has_rowid_list || RowIdListState() == CursorState::kClosed) {
    return std::unexpected(ErrorAt(ProgramErrorCode::kCursorNotOpen, instruction_index,
                                   static_cast<std::uint64_t>(rowid_list_state_index)));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRowIdListPositioned() const {
  if (!has_rowid_list || RowIdListState() != CursorState::kPositioned) {
    return std::unexpected(ErrorAt(ProgramErrorCode::kCursorNotPositioned, instruction_index,
                                   static_cast<std::uint64_t>(rowid_list_state_index)));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireSorterOpen(SorterId sorter) const {
  if (SorterState(sorter) == CapabilityState::kClosed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityNotOpen, instruction_index, sorter.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireSorterWriting(SorterId sorter) const {
  if (SorterState(sorter) != CapabilityState::kWriting) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityNotWriting, instruction_index, sorter.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireSorterPositioned(SorterId sorter) const {
  if (SorterState(sorter) != CapabilityState::kPositioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityNotPositioned, instruction_index, sorter.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireTopNOpen(TopNId top_n) const {
  if (TopNState(top_n) == CapabilityState::kClosed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityNotOpen, instruction_index, top_n.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireTopNWriting(TopNId top_n) const {
  if (TopNState(top_n) != CapabilityState::kWriting) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityNotWriting, instruction_index, top_n.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireTopNPositioned(TopNId top_n) const {
  if (TopNState(top_n) != CapabilityState::kPositioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityNotPositioned, instruction_index, top_n.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRelationOpen(RelationId relation) const {
  if (RelationState(relation) == CapabilityState::kClosed ||
      RelationState(relation) == CapabilityState::MembershipMaybeReady) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityNotOpen, instruction_index, relation.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRelationWriting(RelationId relation) const {
  if (RelationState(relation) != CapabilityState::kWriting) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityNotWriting, instruction_index, relation.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRelationPositioned(RelationId relation) const {
  if (RelationState(relation) != CapabilityState::kPositioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityNotPositioned, instruction_index, relation.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRelationLookupReady(RelationId relation) const {
  if (auto result = RequireRelationOpen(relation); !result) {
    return result;
  }
  if (RelationState(relation) != CapabilityState::kLookupReady) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityStateConflict, instruction_index, relation.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRelationBorrower(RelationId relation,
                                                             bool closed) const {
  if (relation_borrowers.empty()) {
    return {};
  }
  const auto borrower = relation_borrowers[relation.value()];
  if (!borrower.has_value()) {
    return {};
  }
  const CursorState actual = CursorStateOf(*borrower);
  if (closed ? actual != CursorState::kClosed : actual == CursorState::kPositioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCursorStateConflict, instruction_index, borrower->value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireAggregateOpen(AggregateId aggregate) const {
  if (AggregateState(aggregate) == AggregateCapabilityState::kClosed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityNotOpen, instruction_index, aggregate.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireAggregateAccumulating(AggregateId aggregate) const {
  if (auto result = RequireAggregateOpen(aggregate); !result) {
    return result;
  }
  if (AggregateState(aggregate) != AggregateCapabilityState::kAccumulating) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityStateConflict, instruction_index, aggregate.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireAggregateFinalized(AggregateId aggregate) const {
  if (auto result = RequireAggregateOpen(aggregate); !result) {
    return result;
  }
  if (AggregateState(aggregate) != AggregateCapabilityState::kFinalized) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::kCapabilityStateConflict, instruction_index, aggregate.value()));
  }
  return {};
}

template <typename Operation>
ProgramResult<void> ProgramAnalyzer::TransferSorterOrTopN(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, OpenSorterInstruction>) {
    if (SorterState(operation.sorter) != CapabilityState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCapabilityAlreadyOpen, instruction_index,
                                     operation.sorter.value()));
    }
    SetSorterState(operation.sorter, CapabilityState::kWriting);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertSorterInstruction>) {
    if (auto result = RequireSorterWriting(operation.sorter); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_value, operation.value_count); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertEncodedSorterInstruction>) {
    if (auto result = RequireSorterWriting(operation.sorter); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.record); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindSorterInstruction>) {
    if (auto result = RequireSorterWriting(operation.sorter); !result) {
      return result;
    }
    const auto target = input.sorters[operation.sorter.value()].index_refill_cursor;
    if (target.has_value()) {
      if (auto result = RequireWriteOpen(*target); !result) {
        return result;
      }
      SetWriteCursorStateOf(*target, CursorState::IndexAppend);
    }
    SetSorterState(operation.sorter, CapabilityState::kPositioned);
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetSorterState(operation.sorter, CapabilityState::kExhausted);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, InsertSorterIndexInstruction>) {
    if (auto result = RequireSorterPositioned(operation.sorter); !result) {
      return result;
    }
    const auto target = input.sorters[operation.sorter.value()].index_refill_cursor;
    if (!target.has_value()) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kInvalidSorter, instruction_index, operation.sorter.value()));
    }
    if (WriteCursorStateOf(*target) != CursorState::IndexAppend) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kCursorStateConflict, instruction_index, target->value()));
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ReadSorterFieldInstruction>) {
    if (auto result = RequireSorterPositioned(operation.sorter); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NextSorterInstruction>) {
    if (auto result = RequireSorterPositioned(operation.sorter); !result) {
      return result;
    }
    if (auto result = MergeState(operation.next_target.value(), state); !result) {
      return result;
    }
    SetSorterState(operation.sorter, CapabilityState::kExhausted);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResetSorterInstruction>) {
    if (auto result = RequireSorterOpen(operation.sorter); !result) {
      return result;
    }
    const auto target = input.sorters[operation.sorter.value()].index_refill_cursor;
    if (target.has_value() && WriteCursorStateOf(*target) == CursorState::IndexAppend) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::kCursorStateConflict, instruction_index, target->value()));
    }
    SetSorterState(operation.sorter, CapabilityState::kWriting);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseSorterInstruction>) {
    if (SorterState(operation.sorter) == CapabilityState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCapabilityAlreadyClosed, instruction_index,
                                     operation.sorter.value()));
    }
    SetSorterState(operation.sorter, CapabilityState::kClosed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OpenTopNInstruction>) {
    if (TopNState(operation.top_n) != CapabilityState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCapabilityAlreadyOpen, instruction_index,
                                     operation.top_n.value()));
    }
    if (auto result = RequireInitialized(operation.bound); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::kWriting);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckTopNInstruction>) {
    if (TopNState(operation.top_n) == CapabilityState::kCandidatePending) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kTopNCandidatePending, instruction_index,
                                     operation.top_n.value()));
    }
    if (auto result = RequireTopNWriting(operation.top_n); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::kCandidatePending);
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::kWriting);
    return MergeState(operation.rejected_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, InsertTopNInstruction>) {
    if (TopNState(operation.top_n) != CapabilityState::kCandidatePending) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kTopNCandidateRequired, instruction_index,
                                     operation.top_n.value()));
    }
    if (auto result = RequireRange(operation.first_value, operation.value_count); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::kWriting);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertEncodedTopNInstruction>) {
    if (TopNState(operation.top_n) != CapabilityState::kCandidatePending) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kTopNCandidateRequired, instruction_index,
                                     operation.top_n.value()));
    }
    if (auto result = RequireInitialized(operation.record); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::kWriting);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindTopNInstruction>) {
    if (auto result = RequireTopNWriting(operation.top_n); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::kPositioned);
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::kExhausted);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, ReadTopNFieldInstruction>) {
    if (auto result = RequireTopNPositioned(operation.top_n); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NextTopNInstruction>) {
    if (auto result = RequireTopNPositioned(operation.top_n); !result) {
      return result;
    }
    if (auto result = MergeState(operation.next_target.value(), state); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::kExhausted);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResetTopNInstruction>) {
    if (auto result = RequireTopNOpen(operation.top_n); !result) {
      return result;
    }
    if (operation.residual_bound.has_value()) {
      if (auto result = RequireInitialized(*operation.residual_bound); !result) {
        return result;
      }
    }
    SetTopNState(operation.top_n, CapabilityState::kWriting);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseTopNInstruction>) {
    if (TopNState(operation.top_n) == CapabilityState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCapabilityAlreadyClosed, instruction_index,
                                     operation.top_n.value()));
    }
    SetTopNState(operation.top_n, CapabilityState::kClosed);
    return Fallthrough();
  } else {
    static_assert(std::is_same_v<Operation, void>);
  }
}
template <typename Operation>
ProgramResult<void> ProgramAnalyzer::TransferRelationOrAggregate(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, OpenRelationInstruction>) {
    if (RelationState(operation.relation) != CapabilityState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCapabilityAlreadyOpen, instruction_index,
                                     operation.relation.value()));
    }
    SetRelationState(operation.relation, CapabilityState::kWriting);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertRelationInstruction>) {
    if (auto result = RequireRelationWriting(operation.relation); !result) {
      return result;
    }
    if (auto result = RequireRelationBorrower(operation.relation, false); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_value, operation.value_count); !result) {
      return result;
    }
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    return MergeState(operation.duplicate_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, ContainsRelationInstruction>) {
    if (auto result = RequireRelationWriting(operation.relation); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    return MergeState(operation.found_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, DeleteRelationInstruction>) {
    if (auto result = RequireRelationWriting(operation.relation); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindRelationInstruction>) {
    if (auto result = RequireRelationWriting(operation.relation); !result) {
      return result;
    }
    SetRelationState(operation.relation, CapabilityState::kPositioned);
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetRelationState(operation.relation, CapabilityState::kExhausted);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, ReadRelationFieldInstruction>) {
    if (auto result = RequireRelationPositioned(operation.relation); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NextRelationInstruction>) {
    if (auto result = RequireRelationPositioned(operation.relation); !result) {
      return result;
    }
    if (auto result = MergeState(operation.next_target.value(), state); !result) {
      return result;
    }
    SetRelationState(operation.relation, CapabilityState::kExhausted);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, PopRelationInstruction>) {
    if (auto result = RequireRelationWriting(operation.relation); !result) {
      return result;
    }
    if (auto result = MergeState(operation.empty_target.value(), state); !result) {
      return result;
    }
    for (std::uint32_t offset = 0; offset < operation.output_count; ++offset) {
      InitializeRegister(RegisterId(operation.first_output.value() + offset));
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResetRelationInstruction>) {
    const auto purpose = input.relations[operation.relation.value()].relation_purpose;
    if (purpose == RelationPurpose::ReusableMembership ||
        purpose == RelationPurpose::ScopedMembership) {
      if (auto result = RequireRelationWriting(operation.relation); !result) {
        return result;
      }
    }
    if (auto result = RequireRelationOpen(operation.relation); !result) {
      return result;
    }
    if (auto result = RequireRelationBorrower(operation.relation, true); !result) {
      return result;
    }
    SetRelationState(operation.relation, CapabilityState::kWriting);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseRelationInstruction>) {
    if (RelationState(operation.relation) == CapabilityState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCapabilityAlreadyClosed, instruction_index,
                                     operation.relation.value()));
    }
    if (auto result = RequireRelationOpen(operation.relation); !result) {
      return result;
    }
    if (auto result = RequireRelationBorrower(operation.relation, true); !result) {
      return result;
    }
    SetRelationState(operation.relation, CapabilityState::kClosed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckRelationLookupInstruction>) {
    if (auto result = RequireRelationOpen(operation.relation); !result) {
      return result;
    }
    const CapabilityState readiness = RelationState(operation.relation);
    if (!IsLookupReadinessState(readiness)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCapabilityStateConflict, instruction_index,
                                     operation.relation.value()));
    }
    if (readiness != CapabilityState::kWriting) {
      SetRelationState(operation.relation, CapabilityState::kLookupReady);
      if (auto result = MergeState(operation.ready_target.value(), state); !result) {
        return result;
      }
      if (auto result = MergeState(operation.empty_target.value(), state); !result) {
        return result;
      }
    }
    if (readiness != CapabilityState::kLookupReady) {
      SetRelationState(operation.relation, CapabilityState::kWriting);
      return Fallthrough();
    }
    return {};
  } else if constexpr (std::is_same_v<Operation, SealRelationInstruction>) {
    if (auto result = RequireRelationWriting(operation.relation); !result) {
      return result;
    }
    if (auto result = RequireRelationBorrower(operation.relation, false); !result) {
      return result;
    }
    SetRelationState(operation.relation, CapabilityState::kLookupReady);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, EvaluateWindowInstruction>) {
    if (auto result = RequireRelationLookupReady(operation.input_relation); !result) {
      return result;
    }
    if (auto result = RequireRelationBorrower(operation.input_relation, false); !result) {
      return result;
    }
    if (auto result = RequireRelationWriting(operation.output_relation); !result) {
      return result;
    }
    if (auto result = RequireRelationBorrower(operation.output_relation, false); !result) {
      return result;
    }
    if (operation.bound_count > 0U) {
      if (auto result = RequireRange(operation.first_bound, operation.bound_count); !result) {
        return result;
      }
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckRelationMembershipInstruction>) {
    const CapabilityState readiness = RelationState(operation.relation);
    if (!IsMembershipReadinessState(readiness)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCapabilityStateConflict, instruction_index,
                                     operation.relation.value()));
    }
    if (readiness != CapabilityState::kClosed) {
      SetRelationState(operation.relation, CapabilityState::kLookupReady);
      if (auto result = MergeState(operation.ready_target.value(), state); !result) {
        return result;
      }
    }
    if (readiness != CapabilityState::kLookupReady) {
      SetRelationState(operation.relation, CapabilityState::kWriting);
      return Fallthrough();
    }
    return {};
  } else if constexpr (std::is_same_v<Operation, ProbeRelationMembershipInstruction>) {
    if (auto result = RequireRelationLookupReady(operation.relation); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.key); !result) {
      return result;
    }
    for (const InstructionAddress target :
         {operation.found_target, operation.missing_target, operation.null_target}) {
      if (auto result = MergeState(target.value(), state); !result) {
        return result;
      }
    }
    return {};
  } else if constexpr (std::is_same_v<Operation, OpenAggregateInstruction>) {
    if (AggregateState(operation.aggregate) != AggregateCapabilityState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCapabilityAlreadyOpen, instruction_index,
                                     operation.aggregate.value()));
    }
    SetAggregateState(operation.aggregate, AggregateCapabilityState::kAccumulating);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, StepAggregateInstruction>) {
    if (auto result = RequireAggregateAccumulating(operation.aggregate); !result) {
      return result;
    }
    const AggregateDescriptor& descriptor = input.aggregates[operation.aggregate.value()];
    if (auto result = RequireRange(operation.first_argument, descriptor.argument_count); !result) {
      return result;
    }
    if (operation.effect_output.has_value()) {
      InitializeRegister(*operation.effect_output);
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, FinalizeAggregateInstruction>) {
    if (auto result = RequireAggregateAccumulating(operation.aggregate); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    SetAggregateState(operation.aggregate, AggregateCapabilityState::kFinalized);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResetAggregateInstruction>) {
    if (auto result = RequireAggregateFinalized(operation.aggregate); !result) {
      return result;
    }
    SetAggregateState(operation.aggregate, AggregateCapabilityState::kAccumulating);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseAggregateInstruction>) {
    if (AggregateState(operation.aggregate) == AggregateCapabilityState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCapabilityAlreadyClosed, instruction_index,
                                     operation.aggregate.value()));
    }
    if (auto result = RequireAggregateFinalized(operation.aggregate); !result) {
      return result;
    }
    SetAggregateState(operation.aggregate, AggregateCapabilityState::kClosed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CompareRecordsInstruction>) {
    for (const RecordComparisonColumnMetadata& key :
         input.record_comparisons[operation.comparison.value()].key_columns) {
      if (!ChargeAnalysisWork()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kAnalysisWorkLimitExceeded, instruction_index));
      }
      if (auto result =
              RequireInitialized(RegisterId{operation.left_first.value() + key.field_index});
          !result) {
        return result;
      }
      if (auto result =
              RequireInitialized(RegisterId{operation.right_first.value() + key.field_index});
          !result) {
        return result;
      }
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else {
    static_assert(std::is_same_v<Operation, void>);
  }
}
template <typename Operation>
ProgramResult<void> ProgramAnalyzer::TransferCursorOp(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, OpenReadCursorInstruction> ||
                std::is_same_v<Operation, OpenMutationCursorInstruction>) {
    if (CursorStateOf(operation.cursor) != CursorState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCursorAlreadyOpen, instruction_index,
                                     operation.cursor.value()));
    }
    if (const auto relation = input.cursors[operation.cursor.value()].relation;
        relation.has_value()) {
      if (auto result = RequireRelationOpen(*relation); !result) {
        return result;
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OpenWriteCursorInstruction>) {
    if (WriteCursorStateOf(operation.cursor) != CursorState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCursorAlreadyOpen, instruction_index,
                                     operation.cursor.value()));
    }
    SetWriteCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseCursorInstruction>) {
    if (CursorStateOf(operation.cursor) == CursorState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCursorAlreadyClosed, instruction_index,
                                     operation.cursor.value()));
    }
    SetCursorStateOf(operation.cursor, CursorState::kClosed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseWriteCursorInstruction>) {
    if (WriteCursorStateOf(operation.cursor) == CursorState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCursorAlreadyClosed, instruction_index,
                                     operation.cursor.value()));
    }
    SetWriteCursorStateOf(operation.cursor, CursorState::kClosed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NullRowInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor,
                     operation.enabled ? CursorState::kPositioned : CursorState::kUnpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, FilterVirtualCursorInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    for (std::uint32_t i = 0U; i < operation.argument_count; ++i) {
      if (auto result = RequireInitialized(RegisterId{operation.first_argument.value() + i});
          !result) {
        return result;
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::kPositioned);
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, RewindInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralTable) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (auto result = RequireRelationLookupReady(*relation); !result) {
          return result;
        }
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::kPositioned);
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, NextInstruction>) {
    if (auto result = RequirePositioned(operation.cursor); !result) {
      return result;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralTable) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (auto result = RequireRelationLookupReady(*relation); !result) {
          return result;
        }
      }
    }
    if (auto result = MergeState(operation.next_target.value(), state); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, LastInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralTable) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (auto result = RequireRelationLookupReady(*relation); !result) {
          return result;
        }
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::kPositioned);
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, PreviousInstruction>) {
    if (auto result = RequirePositioned(operation.cursor); !result) {
      return result;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::kEphemeralTable) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (auto result = RequireRelationLookupReady(*relation); !result) {
          return result;
        }
      }
    }
    if (auto result = MergeState(operation.previous_target.value(), state); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ClearRowIdListInstruction>) {
    if (RowIdListState() != CursorState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCursorAlreadyOpen, instruction_index,
                                     static_cast<std::uint64_t>(rowid_list_state_index)));
    }
    SetRowIdListState(CursorState::kUnpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, AppendRowIdListInstruction>) {
    if (auto result = RequireRowIdListOpen(); !result) {
      return result;
    }
    if (RowIdListState() != CursorState::kUnpositioned) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCursorStateConflict, instruction_index,
                                     static_cast<std::uint64_t>(rowid_list_state_index)));
    }
    if (auto result = RequireInitialized(operation.input); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindRowIdListInstruction>) {
    if (auto result = RequireRowIdListOpen(); !result) {
      return result;
    }
    if (RowIdListState() != CursorState::kUnpositioned) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCursorStateConflict, instruction_index,
                                     static_cast<std::uint64_t>(rowid_list_state_index)));
    }
    const bool output_was_initialized =
        BitIsSet(state.first(register_words), operation.output.value());
    InitializeRegister(operation.output);
    SetRowIdListState(CursorState::kPositioned);
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetRegisterDefined(operation.output, output_was_initialized);
    SetRowIdListState(CursorState::kUnpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, NextRowIdListInstruction>) {
    if (auto result = RequireRowIdListPositioned(); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.output); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    if (auto result = MergeState(operation.next_target.value(), state); !result) {
      return result;
    }
    SetRowIdListState(CursorState::kUnpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, SeekRowIdInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.key); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kPositioned);
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return MergeState(operation.missing_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, SeekTableRowIdInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.key); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kPositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction> ||
                       std::is_same_v<Operation, NextRelationPrefixInstruction>) {
    const auto relation = input.cursors[operation.cursor.value()].relation;
    if (!relation.has_value()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidCursorDescriptor, instruction_index,
                                     operation.cursor.value()));
    }
    if (auto result = RequireRelationLookupReady(*relation); !result) {
      return result;
    }
    if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction>) {
      if (auto result = RequireOpen(operation.cursor); !result) {
        return result;
      }
    } else {
      if (auto result = RequirePositioned(operation.cursor); !result) {
        return result;
      }
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kPositioned);
    if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction>) {
      if (auto result = Fallthrough(); !result) {
        return result;
      }
      SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
      return MergeState(operation.missing_target.value(), state);
    } else {
      if (auto result = MergeState(operation.next_target.value(), state); !result) {
        return result;
      }
      SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
      return Fallthrough();
    }
  } else if constexpr (std::is_same_v<Operation, SeekIndexInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kPositioned);
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return MergeState(operation.missing_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, CheckIndexRangeInstruction>) {
    if (auto result = RequirePositioned(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return MergeState(operation.end_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, ReadFieldInstruction> ||
                       std::is_same_v<Operation, ReadRowIdInstruction> ||
                       std::is_same_v<Operation, CallColumnScalarInstruction>) {
    if (auto result = RequirePositioned(operation.cursor); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    if constexpr (std::is_same_v<Operation, CallColumnScalarInstruction>) {
      InitializeRegister(operation.argument);
    }
    return Fallthrough();
  } else {
    static_assert(std::is_same_v<Operation, void>);
  }
}
template <typename Operation>
ProgramResult<void> ProgramAnalyzer::TransferMutationOrSchemaOp(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, CreateTableRootInstruction>) {
    if (operation.cursor.has_value()) {
      if (WriteCursorStateOf(*operation.cursor) != CursorState::kClosed) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kCursorAlreadyOpen, instruction_index,
                                       operation.cursor->value()));
      }
      SetWriteCursorStateOf(*operation.cursor, CursorState::kUnpositioned);
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CreateIndexRootInstruction>) {
    if (WriteCursorStateOf(operation.cursor) != CursorState::kClosed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::kCursorAlreadyOpen, instruction_index,
                                     operation.cursor.value()));
    }
    SetWriteCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ClearStat1Instruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (operation.name.has_value()) {
      if (auto result = RequireInitialized(*operation.name); !result) {
        return result;
      }
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResolveInsertRowIdInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.input); !result) {
      return result;
    }
    if (operation.autoinc_max.has_value()) {
      if (auto result = RequireInitialized(*operation.autoinc_max); !result) {
        return result;
      }
      InitializeRegister(*operation.autoinc_max);
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckRowIdExistsInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.rowid); !result) {
      return result;
    }
    if (operation.ignored_rowid.has_value()) {
      if (auto result = RequireInitialized(*operation.ignored_rowid); !result) {
        return result;
      }
    }
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    return MergeState(operation.not_found_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, FindUniqueIndexConflictInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_key,
                                   input.write_cursors[operation.cursor.value()].key_term_count);
        !result) {
      return result;
    }
    if (operation.ignored_rowid.has_value()) {
      if (auto result = RequireInitialized(*operation.ignored_rowid); !result) {
        return result;
      }
    }
    if (auto result = MergeState(operation.no_conflict_target.value(), state); !result) {
      return result;
    }
    InitializeRegister(operation.conflict_rowid_output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, DeleteConflictingRowInstruction>) {
    const ConflictDeleteDescriptor& desc = input.conflict_deletes[operation.descriptor.value()];
    if (auto result = RequireWriteOpen(desc.table_cursor); !result) {
      return result;
    }
    for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
      if (auto result = RequireWriteOpen(entry.index_cursor); !result) {
        return result;
      }
    }
    if (auto result = RequireInitialized(operation.rowid); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, LoadAutoIncrementInstruction>) {
    if (auto result = RequireWriteOpen(operation.sequence_cursor); !result) {
      return result;
    }
    for (std::uint32_t offset = 0; offset < 3U; ++offset) {
      InitializeRegister(RegisterId{operation.first_output.value() + offset});
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, UpdateAutoIncrementMaxInstruction>) {
    if (auto result = RequireInitialized(operation.max_register); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.candidate_rowid); !result) {
      return result;
    }
    InitializeRegister(operation.max_register);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, StoreAutoIncrementInstruction>) {
    if (auto result = RequireWriteOpen(operation.sequence_cursor); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_state, 3U); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckInsertRowIdInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.rowid); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckUpdateRowIdInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.old_rowid); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.new_rowid); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, BuildTableRecordInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_value, operation.value_count); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckUniqueIndexInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    if (operation.ignored_rowid.has_value()) {
      if (auto result = RequireInitialized(*operation.ignored_rowid); !result) {
        return result;
      }
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertIndexInstruction> ||
                       std::is_same_v<Operation, DeleteIndexInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_value, operation.value_count); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertTableInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.rowid); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.record); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, DeleteTableInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.rowid); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, DeleteCurrentTableInstruction>) {
    if (auto result = RequirePositioned(operation.cursor); !result) {
      return result;
    }
    if (auto result = Fallthrough(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::kUnpositioned);
    return MergeState(operation.exhausted_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, UpdateCurrentTableInstruction>) {
    if (auto result = RequirePositioned(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.record); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, UpdateTableInstruction>) {
    if (auto result = RequireWriteOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.old_rowid); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.new_rowid); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.record); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, EnsureDatabaseInitializedInstruction>) {
    return Fallthrough();
  } else {
    static_assert(std::is_same_v<Operation, void>);
  }
}
template <typename Operation>
ProgramResult<void> ProgramAnalyzer::TransferValueOrControlOp(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, HaltInstruction> ||
                std::is_same_v<Operation, HaltConstraintInstruction>) {
    for (std::size_t aggregate = 0; aggregate < input.aggregates.size(); ++aggregate) {
      if (AggregateState(AggregateId(static_cast<std::uint32_t>(aggregate))) ==
          AggregateCapabilityState::kAccumulating) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kCapabilityStateConflict, instruction_index, aggregate));
      }
    }
    return {};
  } else if constexpr (std::is_same_v<Operation, RaiseInstruction>) {
    if (operation.message.has_value()) {
      if (auto result = RequireInitialized(*operation.message); !result) {
        return result;
      }
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, StrictTypeCheckInstruction>) {
    if (auto result = RequireInitialized(operation.value); !result) {
      return result;
    }
    InitializeRegister(operation.value);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, LoadConstantInstruction> ||
                       std::is_same_v<Operation, LoadParameterInstruction> ||
                       std::is_same_v<Operation, CurrentTimeInstruction> ||
                       std::is_same_v<Operation, ComputeIndexStat1Instruction> ||
                       std::is_same_v<Operation, ComputeTableStat1Instruction> ||
                       std::is_same_v<Operation, IncrementSchemaCookieInstruction>) {
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, EncodeRecordInstruction>) {
    if (auto result = RequireRange(operation.first_value, operation.value_count); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, MoveInstruction>) {
    if (auto result = RequireRange(operation.first_input, operation.count); !result) {
      return result;
    }
    for (std::uint32_t index = 0; index < operation.count; ++index) {
      InitializeRegister(RegisterId{operation.first_input.value() + index});
      InitializeRegister(RegisterId{operation.first_output.value() + index});
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CopyInstruction> ||
                       std::is_same_v<Operation, UnaryInstruction> ||
                       std::is_same_v<Operation, ApplyAffinityInstruction> ||
                       std::is_same_v<Operation, MustBeIntegerInstruction> ||
                       std::is_same_v<Operation, RealAffinityInstruction> ||
                       std::is_same_v<Operation, RealStorageAffinityInstruction> ||
                       std::is_same_v<Operation, CastInstruction>) {
    if (auto result = RequireInitialized(operation.input); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, BinaryInstruction>) {
    if (auto result = RequireInitialized(operation.left); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.right); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CompareInstruction>) {
    if (auto result = RequireInitialized(operation.left); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.right); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CallScalarInstruction>) {
    if (auto result = RequireRange(operation.first_argument, operation.argument_count); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CallSubroutineInstruction>) {
    const std::size_t offset =
        static_cast<std::size_t>(operation.subroutine.value()) * register_words;
    for (std::size_t word = 0; word < register_words; ++word) {
      std::uint64_t missing = subroutines.inputs[offset + word] & ~state[word];
      while (missing != 0U) {
        const auto bit = static_cast<std::size_t>(std::countr_zero(missing));
        if (auto checked = RequireInitialized(
                RegisterId{static_cast<std::uint32_t>(word * kBitsPerWord + bit)}, false);
            !checked) {
          return checked;
        }
        missing &= missing - 1U;
      }
      if (invalidation_words != 0U) {
        state[word] &= ~subroutines.invalidations[offset + word];
        state[invalidation_offset + word] =
            (state[invalidation_offset + word] | subroutines.invalidations[offset + word]) &
            ~subroutines.outputs[offset + word];
      }
      state[word] |= subroutines.outputs[offset + word];
      if (!subroutines.writes.empty()) {
        const std::size_t caller = static_cast<std::size_t>(active_scope) * register_words;
        if (!InvocationCandidate(operation.subroutine.value())) {
          subroutines.writes[caller + word] |= subroutines.writes[offset + word];
        }
        subroutines.reads[caller + word] |= subroutines.reads[offset + word];
      }
    }
    if (auto captured = RequireCursorInputs(operation.subroutine.value()); !captured) {
      return captured;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InitCoroutineInstruction> ||
                       std::is_same_v<Operation, CancelCoroutineInstruction>) {
    const auto& descriptor = input.coroutines[operation.coroutine.value()];
    const std::size_t slot = coroutine_offset + operation.coroutine.value();
    if constexpr (std::is_same_v<Operation, InitCoroutineInstruction>) {
      if ((state[slot] & kCoroutineLive) != 0U) {
        return std::unexpected(ErrorAt(ProgramErrorCode::CoroutineStateConflict, instruction_index,
                                       operation.coroutine.value()));
      }
      state[slot] = kCoroutineLive;
    } else {
      for (std::uint32_t child = 0; child < input.coroutines.size(); ++child) {
        if (!ChargeAnalysisWork()) {
          return std::unexpected(
              ErrorAt(ProgramErrorCode::kAnalysisWorkLimitExceeded, instruction_index));
        }
        if (!CoroutineContains(input, subroutines.coroutine_ownership, operation.coroutine,
                               CoroutineId{child})) {
          continue;
        }
        state[coroutine_offset + child] = kCoroutineNotInitialized;
        const auto& child_descriptor = input.coroutines[child];
        for (std::uint32_t index = 0; index < child_descriptor.output_count; ++index) {
          SetRegisterDefined(RegisterId{child_descriptor.first_output.value() + index}, false);
        }
      }
    }
    for (std::uint32_t index = 0; index < descriptor.output_count; ++index) {
      SetRegisterDefined(RegisterId{descriptor.first_output.value() + index}, false);
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResumeCoroutineInstruction>) {
    const std::size_t slot = coroutine_offset + operation.coroutine.value();
    const std::uint64_t phase = state[slot];
    if ((phase & kCoroutineNotInitialized) != 0U || phase == 0U) {
      return std::unexpected(ErrorAt(ProgramErrorCode::UninitializedCoroutine, instruction_index,
                                     operation.coroutine.value()));
    }
    const std::size_t producer = input.subroutines.size() + operation.coroutine.value();
    const std::size_t offset = producer * register_words;
    if ((phase & kCoroutineLive) != 0U) {
      for (std::size_t word = 0; word < register_words; ++word) {
        std::uint64_t missing = subroutines.inputs[offset + word] & ~state[word];
        while (missing != 0U) {
          const auto bit = static_cast<std::size_t>(std::countr_zero(missing));
          if (auto required = RequireInitialized(
                  RegisterId{static_cast<std::uint32_t>(word * kBitsPerWord + bit)}, false);
              !required) {
            return required;
          }
          missing &= missing - 1U;
        }
      }
      if (auto captured = RequireCursorInputs(producer); !captured) {
        return captured;
      }
    }
    const auto& descriptor = input.coroutines[operation.coroutine.value()];
    for (std::uint32_t index = 0; index < descriptor.output_count; ++index) {
      SetRegisterDefined(RegisterId{descriptor.first_output.value() + index}, false);
      if (operation.first_destination.has_value()) {
        SetRegisterDefined(RegisterId{operation.first_destination->value() + index}, false);
      }
    }
    state[slot] = kCoroutineEnded;
    if (auto exhausted = MergeState(operation.exhausted_target.value(), state); !exhausted) {
      return exhausted;
    }
    if ((phase & kCoroutineLive) == 0U ||
        !BitIsSet(subroutines.yielded, operation.coroutine.value())) {
      return {};
    }
    state[slot] = kCoroutineLive;
    for (std::uint32_t index = 0; index < descriptor.output_count; ++index) {
      SetRegisterDefined(RegisterId{descriptor.first_output.value() + index}, true);
      if (operation.first_destination.has_value()) {
        InitializeRegister(RegisterId{operation.first_destination->value() + index});
      }
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, YieldCoroutineInstruction>) {
    if (auto ready = RequirePrivateResources(false); !ready) {
      return ready;
    }
    const auto& descriptor = input.coroutines[operation.coroutine.value()];
    for (std::uint32_t index = 0; index < descriptor.output_count; ++index) {
      const std::uint32_t output = descriptor.first_output.value() + index;
      if (!BitIsSet(state.first(register_words), output)) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::kUninitializedRegister, instruction_index, output));
      }
    }
    SetBit(subroutines.yielded, operation.coroutine.value(), true);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, EndCoroutineInstruction>) {
    if (input.coroutines[operation.coroutine.value()].kind == CoroutineKind::Read) {
      if (auto closed = RequirePrivateResources(true); !closed) {
        return closed;
      }
    }
    if (auto stopped = RequireStoppedCoroutines(); !stopped) {
      return stopped;
    }
    SetBit(subroutines.returned, active_scope, true);
    return {};
  } else if constexpr (std::is_same_v<Operation, ReturnSubroutineInstruction>) {
    if (input.subroutines[operation.subroutine.value()].kind == SubroutineKind::kRead) {
      if (auto closed = RequirePrivateResources(true); !closed) {
        return closed;
      }
      if (auto stopped = RequireStoppedCoroutines(); !stopped) {
        return stopped;
      }
    }
    const std::size_t offset =
        static_cast<std::size_t>(operation.subroutine.value()) * register_words;
    if (!BitIsSet(subroutines.returned, operation.subroutine.value())) {
      std::ranges::copy(state.first(register_words),
                        subroutines.outputs.begin() + static_cast<std::ptrdiff_t>(offset));
      SetBit(subroutines.returned, operation.subroutine.value(), true);
    } else {
      for (std::size_t word = 0; word < register_words; ++word) {
        subroutines.outputs[offset + word] &= state[word];
      }
    }
    for (std::size_t word = 0; word < invalidation_words; ++word) {
      subroutines.invalidations[offset + word] |= state[invalidation_offset + word];
    }
    return {};
  } else if constexpr (std::is_same_v<Operation, JumpInstruction>) {
    return MergeState(operation.target.value(), state, false, instruction_index == 0U);
  } else if constexpr (std::is_same_v<Operation, JumpIfInstruction>) {
    if (auto result = RequireInitialized(operation.input); !result) {
      return result;
    }
    if (auto result = MergeState(operation.target.value(), state); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OnceInstruction>) {
    if (auto result = MergeState(operation.already_seen_target.value(), state); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResultRowInstruction>) {
    if (auto result = RequireRange(operation.first, operation.count); !result) {
      return result;
    }
    return Fallthrough();
  } else {
    static_assert(std::is_same_v<Operation, void>);
  }
}

ProgramResult<void> ProgramAnalyzer::StepInstruction() {
  return std::visit(
      [this](const auto& operation) -> ProgramResult<void> {
        using Operation = std::decay_t<decltype(operation)>;
        if constexpr (kIsSorterOrTopN<Operation>) {
          return TransferSorterOrTopN(operation);
        } else if constexpr (kIsRelationOrAggregate<Operation>) {
          return TransferRelationOrAggregate(operation);
        } else if constexpr (kIsCursorOp<Operation>) {
          return TransferCursorOp(operation);
        } else if constexpr (kIsMutationOrSchemaOp<Operation>) {
          return TransferMutationOrSchemaOp(operation);
        } else if constexpr (kIsValueOrControlOp<Operation>) {
          return TransferValueOrControlOp(operation);
        } else {
          static_assert(std::is_same_v<Operation, void>);
        }
      },
      input.instructions[instruction_index]);
}

ProgramResult<void> ProgramAnalyzer::RunWorklist() {
  if (auto entered = EnterScope(); !entered) {
    return std::unexpected(entered.error());
  }
  while (!worklist.empty()) {
    instruction_index = worklist.back();
    worklist.pop_back();
    SetBit(queued, instruction_index, false);
    std::ranges::copy(ConstStateAt(instruction_index), scratch.begin());
    state = std::span<std::uint64_t>{scratch};

    if (auto transferred = StepInstruction(); !transferred) {
      return std::unexpected(transferred.error());
    }
    if (worklist.empty()) {
      if (active_scope != main_scope && !BitIsSet(subroutines.returned, active_scope)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::kInvalidSubroutineControl,
                                       PrivateRegionEntry(input, active_scope).value()));
      }
      if (next_scope < scope_count) {
        if (auto entered = EnterScope(); !entered) {
          return std::unexpected(entered.error());
        }
      }
    }
  }
  return {};
}

}  // namespace modern_sqlite::bytecode_detail
