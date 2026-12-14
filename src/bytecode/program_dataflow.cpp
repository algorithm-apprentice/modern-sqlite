#include "program_internal.hpp"

namespace modern_sqlite::bytecode_detail {
namespace {

template <typename T>
inline constexpr bool kIsSorterOrTopN =
    kIsBaseSorterOrTopNOp<T> || std::is_same_v<T, InsertSorterIndexInstruction>;

template <typename T>
inline constexpr bool kIsRelationOrAggregate = kIsRelationOrAggregateOp<T>;

template <typename T>
inline constexpr bool kIsMutationOrSchemaOp = kIsBaseMutationOrSchemaOp<T>;

template <typename T>
inline constexpr bool kIsValueOrControlOp = kIsBaseValueOrControlOp<T> || kIsSchemaMetadataOp<T>;

inline void CopyStateWords(std::uint64_t* dst, const std::uint64_t* src,
                           std::size_t count) noexcept {
  if (count <= 4U) {
    for (std::size_t i = 0; i < count; ++i) {
      dst[i] = src[i];
    }
  } else {
    std::memcpy(dst, src, count * sizeof(std::uint64_t));
  }
}

}  // namespace

bool ProgramAnalyzer::RequireInitialized(RegisterId id, bool record_read) {
  if (record_read && !subroutines.reads.empty()) {
    SetBit(std::span<std::uint64_t>{subroutines.reads}.subspan(
               static_cast<std::size_t>(active_scope) * register_words, register_words),
           id.value(), true);
  }
  if (!BitIsSet(std::span<const std::uint64_t>{state}.first(register_words), id.value())) {
    if (active_scope != main_scope) {
      if (invalidation_words != 0U &&
          BitIsSet(state.subspan(invalidation_offset, invalidation_words), id.value())) {
        return Fail(
            ErrorAt(ProgramErrorCode::UninitializedRegister, instruction_index, id.value()));
      }
      // Callee bits track definite writes; other reads become caller requirements.
      SetBit(std::span<std::uint64_t>{subroutines.inputs}.subspan(
                 static_cast<std::size_t>(active_scope) * register_words, register_words),
             id.value(), true);
      return true;
    }
    return Fail(ErrorAt(ProgramErrorCode::UninitializedRegister, instruction_index, id.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireRange(RegisterId first, std::uint32_t count) {
  for (std::uint32_t offset = 0; offset < count; ++offset) {
    const auto id = RegisterId(first.value() + offset);
    if (!RequireInitialized(id)) {
      return false;
    }
  }
  return true;
}

bool ProgramAnalyzer::RequireStoppedCoroutines() {
  for (std::size_t word = 0; word < coroutine_state_words; ++word) {
    const std::uint64_t live = state[coroutine_word_offset + word] & 0x2222222222222222ULL;
    if (live != 0U) {
      const std::size_t nibble = static_cast<std::size_t>(std::countr_zero(live)) / 4U;
      const std::size_t coroutine = (word * kCoroutinesPerWord) + nibble;
      return Fail(ErrorAt(ProgramErrorCode::CoroutineStateConflict, instruction_index, coroutine));
    }
  }
  return true;
}

bool ProgramAnalyzer::RequirePrivateResources(bool closing) {
  if (closing) {
    for (std::size_t word = 0; word < cursor_words; ++word) {
      if (state[register_words + word] != 0U) {
        std::size_t cursor = word * kCursorsPerWord;
        for (; cursor < state_cursor_count; ++cursor) {
          if (GetCursorState(state, register_words, cursor) != CursorState::Closed) {
            return Fail(ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index, cursor));
          }
        }
      }
    }
  }
  for (std::size_t word = 0; word < capability_words; ++word) {
    const std::uint64_t packed = state[capability_word_offset + word];
    if (packed == 0U) {
      continue;
    }
    const std::size_t base_cap = word * kCapabilitiesPerWord;
    const std::size_t limit_cap = std::min(capability_count, base_cap + kCapabilitiesPerWord);
    for (std::size_t capability = base_cap; capability < limit_cap; ++capability) {
      const std::uint64_t raw = (packed >> ((capability - base_cap) * 4U)) & 0xFU;
      if (raw == 0U) {
        continue;
      }
      const bool reusable = capability >= relation_base && capability < aggregate_base &&
                            input.relations[capability - relation_base].relation_purpose ==
                                RelationPurpose::ReusableMembership;
      if (reusable && IsMembershipReadinessState(static_cast<CapabilityState>(raw))) {
        continue;
      }
      if (closing || reusable) {
        return Fail(
            ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, capability));
      }
    }
  }
  return true;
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
  return static_cast<CapabilityState>(
      GetPackedNibble(state, capability_word_offset, sorter.value()));
}

void ProgramAnalyzer::SetSorterState(SorterId sorter, CapabilityState value) noexcept {
  SetPackedNibble(state, capability_word_offset, sorter.value(), static_cast<std::uint64_t>(value));
}

CapabilityState ProgramAnalyzer::TopNState(TopNId top_n) const noexcept {
  return static_cast<CapabilityState>(
      GetPackedNibble(state, capability_word_offset, top_n_base + top_n.value()));
}

void ProgramAnalyzer::SetTopNState(TopNId top_n, CapabilityState value) noexcept {
  SetPackedNibble(state, capability_word_offset, top_n_base + top_n.value(),
                  static_cast<std::uint64_t>(value));
}

CapabilityState ProgramAnalyzer::HashGroupState(HashGroupId hash_group) const noexcept {
  return static_cast<CapabilityState>(
      GetPackedNibble(state, capability_word_offset, hash_group_base + hash_group.value()));
}

void ProgramAnalyzer::SetHashGroupState(HashGroupId hash_group, CapabilityState value) noexcept {
  SetPackedNibble(state, capability_word_offset, hash_group_base + hash_group.value(),
                  static_cast<std::uint64_t>(value));
}

CapabilityState ProgramAnalyzer::HashJoinState(HashJoinId hash_join) const noexcept {
  return static_cast<CapabilityState>(
      GetPackedNibble(state, capability_word_offset, hash_join_base + hash_join.value()));
}

void ProgramAnalyzer::SetHashJoinState(HashJoinId hash_join, CapabilityState value) noexcept {
  SetPackedNibble(state, capability_word_offset, hash_join_base + hash_join.value(),
                  static_cast<std::uint64_t>(value));
}

CapabilityState ProgramAnalyzer::RelationState(RelationId relation) const noexcept {
  return static_cast<CapabilityState>(
      GetPackedNibble(state, capability_word_offset, relation_base + relation.value()));
}

void ProgramAnalyzer::SetRelationState(RelationId relation, CapabilityState value) noexcept {
  SetPackedNibble(state, capability_word_offset, relation_base + relation.value(),
                  static_cast<std::uint64_t>(value));
}

AggregateCapabilityState ProgramAnalyzer::AggregateState(AggregateId aggregate) const noexcept {
  return static_cast<AggregateCapabilityState>(
      GetPackedNibble(state, capability_word_offset, aggregate_base + aggregate.value()));
}

void ProgramAnalyzer::SetAggregateState(AggregateId aggregate,
                                        AggregateCapabilityState value) noexcept {
  SetPackedNibble(state, capability_word_offset, aggregate_base + aggregate.value(),
                  static_cast<std::uint64_t>(value));
}

bool ProgramAnalyzer::Fallthrough() {
  if (instruction_index + 1 >= instruction_count) {
    return Fail(ErrorAt(ProgramErrorCode::FallthroughPastEnd, instruction_index));
  }
  const std::size_t target = instruction_index + 1U;
  if (!BitIsSet(merge_targets, target)) {
    if (!subroutines.owners.empty() && subroutines.owners[target] != active_scope) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidSubroutineControl, target));
    }
    const std::size_t edge_words = std::max<std::size_t>(state_words, 1U);
    if (edge_words > limits.maximum_analysis_edge_words - processed_edge_words) {
      return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, target));
    }
    processed_edge_words += edge_words;
    if (!BitIsSet(reachable, target)) {
      SetBit(reachable, target, true);
      ++reachable_count;
    }
    inline_next = target;
    return true;
  }
  return MergeState(target, state, true);
}

bool ProgramAnalyzer::FallthroughAndContinue() {
  if (instruction_index + 1 >= instruction_count) {
    return Fail(ErrorAt(ProgramErrorCode::FallthroughPastEnd, instruction_index));
  }
  return MergeState(instruction_index + 1U, state, true);
}

bool ProgramAnalyzer::RequireOpen(CursorId cursor) {
  if (CursorStateOf(cursor) == CursorState::Closed) {
    return Fail(ErrorAt(ProgramErrorCode::CursorNotOpen, instruction_index, cursor.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequirePositioned(CursorId cursor) {
  if (active_scope != main_scope && cursor_input_words != 0U) {
    const auto owner = subroutines.coroutine_ownership[input.coroutines.size() + cursor.value()];
    if (owner.has_value() && *owner != active_scope) {
      SetBit(std::span<std::uint64_t>{subroutines.positioned_cursor_inputs}.subspan(
                 static_cast<std::size_t>(active_scope) * cursor_input_words, cursor_input_words),
             cursor.value(), true);
      return true;
    }
  }
  if (CursorStateOf(cursor) != CursorState::Positioned) {
    return Fail(ErrorAt(ProgramErrorCode::CursorNotPositioned, instruction_index, cursor.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireCursorInputs(std::size_t producer) {
  const auto inputs = std::span<const std::uint64_t>{subroutines.positioned_cursor_inputs}.subspan(
      producer * cursor_input_words, cursor_input_words);
  for (std::size_t word = 0; word < cursor_input_words; ++word) {
    if (!ChargeAnalysisWork()) {
      return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, instruction_index));
    }
    auto required = inputs[word];
    while (required != 0U) {
      if (!ChargeAnalysisWork()) {
        return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, instruction_index));
      }
      const auto bit = static_cast<std::size_t>(std::countr_zero(required));
      const std::size_t idx = word * kBitsPerWord + bit;
      if (idx < input.cursors.size()) {
        if (!RequirePositioned(CursorId{static_cast<std::uint32_t>(idx)})) {
          return false;
        }
      } else {
        if (!RequireHashJoinPositioned(
                HashJoinId{static_cast<std::uint32_t>(idx - input.cursors.size())})) {
          return false;
        }
      }
      required &= required - 1U;
    }
  }
  return true;
}

bool ProgramAnalyzer::RequireWriteOpen(WriteCursorId cursor) {
  if (WriteCursorStateOf(cursor) == CursorState::Closed) {
    return Fail(ErrorAt(ProgramErrorCode::CursorNotOpen, instruction_index, cursor.value()));
  }
  if (WriteCursorStateOf(cursor) != CursorState::Unpositioned) {
    return Fail(ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index, cursor.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireRowIdListOpen() {
  if (!has_rowid_list || RowIdListState() == CursorState::Closed) {
    return Fail(ErrorAt(ProgramErrorCode::CursorNotOpen, instruction_index,
                        static_cast<std::uint64_t>(rowid_list_state_index)));
  }
  return true;
}

bool ProgramAnalyzer::RequireRowIdListPositioned() {
  if (!has_rowid_list || RowIdListState() != CursorState::Positioned) {
    return Fail(ErrorAt(ProgramErrorCode::CursorNotPositioned, instruction_index,
                        static_cast<std::uint64_t>(rowid_list_state_index)));
  }
  return true;
}

bool ProgramAnalyzer::RequireSorterOpen(SorterId sorter) {
  if (SorterState(sorter) == CapabilityState::Closed) {
    return Fail(ErrorAt(ProgramErrorCode::CapabilityNotOpen, instruction_index, sorter.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireSorterWriting(SorterId sorter) {
  if (SorterState(sorter) != CapabilityState::Writing) {
    return Fail(ErrorAt(ProgramErrorCode::CapabilityNotWriting, instruction_index, sorter.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireSorterPositioned(SorterId sorter) {
  if (SorterState(sorter) != CapabilityState::Positioned) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index, sorter.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireTopNOpen(TopNId top_n) {
  if (TopNState(top_n) == CapabilityState::Closed) {
    return Fail(ErrorAt(ProgramErrorCode::CapabilityNotOpen, instruction_index, top_n.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireTopNWriting(TopNId top_n) {
  if (TopNState(top_n) != CapabilityState::Writing) {
    return Fail(ErrorAt(ProgramErrorCode::CapabilityNotWriting, instruction_index, top_n.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireTopNPositioned(TopNId top_n) {
  if (TopNState(top_n) != CapabilityState::Positioned) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index, top_n.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireHashGroupWriting(HashGroupId hash_group) {
  if (HashGroupState(hash_group) != CapabilityState::Writing) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityNotWriting, instruction_index, hash_group.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireHashGroupPositioned(HashGroupId hash_group) {
  if (HashGroupState(hash_group) != CapabilityState::Positioned) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index, hash_group.value()));
  }
  return true;
}
bool ProgramAnalyzer::RequireHashJoinOpen(HashJoinId hash_join) {
  if (HashJoinState(hash_join) == CapabilityState::Closed) {
    return Fail(ErrorAt(ProgramErrorCode::CapabilityNotOpen, instruction_index, hash_join.value()));
  }
  return true;
}
bool ProgramAnalyzer::RequireHashJoinWriting(HashJoinId hash_join) {
  if (HashJoinState(hash_join) != CapabilityState::Writing) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityNotWriting, instruction_index, hash_join.value()));
  }
  return true;
}
bool ProgramAnalyzer::RequireHashJoinLookupReady(HashJoinId hash_join) {
  if (HashJoinState(hash_join) != CapabilityState::LookupReady) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, hash_join.value()));
  }
  return true;
}
bool ProgramAnalyzer::RequireHashJoinPositioned(HashJoinId hash_join) {
  if (active_scope != main_scope && cursor_input_words != 0U) {
    const std::size_t owner_idx =
        input.coroutines.size() + input.cursors.size() + input.write_cursors.size() +
        input.sorters.size() + input.top_ns.size() + input.hash_groups.size() + hash_join.value();
    const auto owner = subroutines.coroutine_ownership[owner_idx];
    if (owner.has_value() && *owner != active_scope) {
      SetBit(std::span<std::uint64_t>{subroutines.positioned_cursor_inputs}.subspan(
                 static_cast<std::size_t>(active_scope) * cursor_input_words, cursor_input_words),
             input.cursors.size() + hash_join.value(), true);
      return true;
    }
  }
  if (HashJoinState(hash_join) != CapabilityState::Positioned) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index, hash_join.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireRelationOpen(RelationId relation) {
  if (RelationState(relation) == CapabilityState::Closed ||
      RelationState(relation) == CapabilityState::MembershipMaybeReady) {
    return Fail(ErrorAt(ProgramErrorCode::CapabilityNotOpen, instruction_index, relation.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireRelationWriting(RelationId relation) {
  if (RelationState(relation) != CapabilityState::Writing) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityNotWriting, instruction_index, relation.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireRelationPositioned(RelationId relation) {
  if (RelationState(relation) != CapabilityState::Positioned) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index, relation.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireRelationLookupReady(RelationId relation) {
  if (!RequireRelationOpen(relation)) {
    return false;
  }
  if (RelationState(relation) != CapabilityState::LookupReady) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, relation.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireRelationBorrower(RelationId relation, bool closed) {
  if (relation_borrowers.empty()) {
    return true;
  }
  const auto borrower = relation_borrowers[relation.value()];
  if (!borrower.has_value()) {
    return true;
  }
  const CursorState actual = CursorStateOf(*borrower);
  if (closed ? actual != CursorState::Closed : actual == CursorState::Positioned) {
    return Fail(
        ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index, borrower->value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireAggregateOpen(AggregateId aggregate) {
  if (AggregateState(aggregate) == AggregateCapabilityState::Closed) {
    return Fail(ErrorAt(ProgramErrorCode::CapabilityNotOpen, instruction_index, aggregate.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireAggregateAccumulating(AggregateId aggregate) {
  if (!RequireAggregateOpen(aggregate)) {
    return false;
  }
  if (AggregateState(aggregate) != AggregateCapabilityState::Accumulating) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, aggregate.value()));
  }
  return true;
}

bool ProgramAnalyzer::RequireAggregateFinalized(AggregateId aggregate) {
  if (!RequireAggregateOpen(aggregate)) {
    return false;
  }
  if (AggregateState(aggregate) != AggregateCapabilityState::Finalized) {
    return Fail(
        ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, aggregate.value()));
  }
  return true;
}

template <typename Operation>
bool ProgramAnalyzer::TransferSorterOrTopN(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, OpenSorterInstruction>) {
    if (SorterState(operation.sorter) != CapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                          operation.sorter.value()));
    }
    SetSorterState(operation.sorter, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertSorterInstruction>) {
    if (!RequireSorterWriting(operation.sorter)) {
      return false;
    }
    if (!RequireRange(operation.first_value, operation.value_count)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertEncodedSorterInstruction>) {
    if (!RequireSorterWriting(operation.sorter)) {
      return false;
    }
    if (!RequireInitialized(operation.record)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindSorterInstruction>) {
    if (!RequireSorterWriting(operation.sorter)) {
      return false;
    }
    const auto target = input.sorters[operation.sorter.value()].index_refill_cursor;
    if (target.has_value()) {
      if (!RequireWriteOpen(*target)) {
        return false;
      }
      SetWriteCursorStateOf(*target, CursorState::IndexAppend);
    }
    SetSorterState(operation.sorter, CapabilityState::Positioned);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetSorterState(operation.sorter, CapabilityState::Exhausted);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, InsertSorterIndexInstruction>) {
    if (!RequireSorterPositioned(operation.sorter)) {
      return false;
    }
    const auto target = input.sorters[operation.sorter.value()].index_refill_cursor;
    if (!target.has_value()) {
      return Fail(
          ErrorAt(ProgramErrorCode::InvalidSorter, instruction_index, operation.sorter.value()));
    }
    if (WriteCursorStateOf(*target) != CursorState::IndexAppend) {
      return Fail(
          ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index, target->value()));
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ReadSorterFieldInstruction>) {
    if (!RequireSorterPositioned(operation.sorter)) {
      return false;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NextSorterInstruction>) {
    if (!RequireSorterPositioned(operation.sorter)) {
      return false;
    }
    if (!MergeState(operation.next_target.value(), state)) {
      return false;
    }
    SetSorterState(operation.sorter, CapabilityState::Exhausted);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResetSorterInstruction>) {
    if (!RequireSorterOpen(operation.sorter)) {
      return false;
    }
    const auto target = input.sorters[operation.sorter.value()].index_refill_cursor;
    if (target.has_value() && WriteCursorStateOf(*target) == CursorState::IndexAppend) {
      return Fail(
          ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index, target->value()));
    }
    SetSorterState(operation.sorter, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseSorterInstruction>) {
    if (SorterState(operation.sorter) == CapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                          operation.sorter.value()));
    }
    SetSorterState(operation.sorter, CapabilityState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OpenTopNInstruction>) {
    if (TopNState(operation.top_n) != CapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                          operation.top_n.value()));
    }
    if (!RequireInitialized(operation.bound)) {
      return false;
    }
    SetTopNState(operation.top_n, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckTopNInstruction>) {
    if (TopNState(operation.top_n) == CapabilityState::CandidatePending) {
      return Fail(ErrorAt(ProgramErrorCode::TopNCandidatePending, instruction_index,
                          operation.top_n.value()));
    }
    if (!RequireTopNWriting(operation.top_n)) {
      return false;
    }
    if (!RequireRange(operation.first_key, operation.key_count)) {
      return false;
    }
    SetTopNState(operation.top_n, CapabilityState::CandidatePending);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetTopNState(operation.top_n, CapabilityState::Writing);
    return MergeState(operation.rejected_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, InsertTopNInstruction>) {
    if (TopNState(operation.top_n) != CapabilityState::CandidatePending) {
      return Fail(ErrorAt(ProgramErrorCode::TopNCandidateRequired, instruction_index,
                          operation.top_n.value()));
    }
    if (!RequireRange(operation.first_value, operation.value_count)) {
      return false;
    }
    SetTopNState(operation.top_n, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertEncodedTopNInstruction>) {
    if (TopNState(operation.top_n) != CapabilityState::CandidatePending) {
      return Fail(ErrorAt(ProgramErrorCode::TopNCandidateRequired, instruction_index,
                          operation.top_n.value()));
    }
    if (!RequireInitialized(operation.record)) {
      return false;
    }
    SetTopNState(operation.top_n, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindTopNInstruction>) {
    if (!RequireTopNWriting(operation.top_n)) {
      return false;
    }
    SetTopNState(operation.top_n, CapabilityState::Positioned);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetTopNState(operation.top_n, CapabilityState::Exhausted);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, ReadTopNFieldInstruction>) {
    if (!RequireTopNPositioned(operation.top_n)) {
      return false;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NextTopNInstruction>) {
    if (!RequireTopNPositioned(operation.top_n)) {
      return false;
    }
    if (!MergeState(operation.next_target.value(), state)) {
      return false;
    }
    SetTopNState(operation.top_n, CapabilityState::Exhausted);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResetTopNInstruction>) {
    if (!RequireTopNOpen(operation.top_n)) {
      return false;
    }
    if (operation.residual_bound.has_value()) {
      if (!RequireInitialized(*operation.residual_bound)) {
        return false;
      }
    }
    SetTopNState(operation.top_n, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseTopNInstruction>) {
    if (TopNState(operation.top_n) == CapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                          operation.top_n.value()));
    }
    SetTopNState(operation.top_n, CapabilityState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OpenHashGroupInstruction>) {
    if (HashGroupState(operation.hash_group) != CapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                          operation.hash_group.value()));
    }
    SetHashGroupState(operation.hash_group, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, StepHashGroupInstruction>) {
    if (!RequireHashGroupWriting(operation.hash_group)) {
      return false;
    }
    if (!RequireRange(operation.first_value, operation.value_count)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindHashGroupInstruction>) {
    if (!RequireHashGroupWriting(operation.hash_group)) {
      return false;
    }
    SetHashGroupState(operation.hash_group, CapabilityState::Positioned);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetHashGroupState(operation.hash_group, CapabilityState::Exhausted);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, ReadHashGroupFieldInstruction>) {
    if (!RequireHashGroupPositioned(operation.hash_group)) {
      return false;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NextHashGroupInstruction>) {
    if (!RequireHashGroupPositioned(operation.hash_group)) {
      return false;
    }
    if (!MergeState(operation.next_target.value(), state)) {
      return false;
    }
    SetHashGroupState(operation.hash_group, CapabilityState::Exhausted);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseHashGroupInstruction>) {
    if (HashGroupState(operation.hash_group) == CapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                          operation.hash_group.value()));
    }
    SetHashGroupState(operation.hash_group, CapabilityState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OpenHashJoinInstruction>) {
    if (HashJoinState(operation.hash_join) != CapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                          operation.hash_join.value()));
    }
    SetHashJoinState(operation.hash_join, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckHashJoinInstruction>) {
    if (!RequireHashJoinOpen(operation.hash_join)) {
      return false;
    }
    const CapabilityState readiness = HashJoinState(operation.hash_join);
    if (!IsLookupReadinessState(readiness)) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index,
                          operation.hash_join.value()));
    }
    if (readiness != CapabilityState::Writing) {
      SetHashJoinState(operation.hash_join, CapabilityState::LookupReady);
      if (!MergeState(operation.ready_target.value(), state)) {
        return false;
      }
      if (!MergeState(operation.empty_target.value(), state)) {
        return false;
      }
    }
    if (readiness != CapabilityState::LookupReady) {
      SetHashJoinState(operation.hash_join, CapabilityState::Writing);
      return Fallthrough();
    }
    return true;
  } else if constexpr (std::is_same_v<Operation, BuildHashJoinInstruction>) {
    if (!RequireHashJoinWriting(operation.hash_join)) {
      return false;
    }
    if (!RequireRange(operation.first_value, operation.value_count)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, SealHashJoinInstruction>) {
    if (!RequireHashJoinWriting(operation.hash_join)) {
      return false;
    }
    SetHashJoinState(operation.hash_join, CapabilityState::LookupReady);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ProbeHashJoinInstruction>) {
    if (!RequireHashJoinLookupReady(operation.hash_join)) {
      return false;
    }
    if (!RequireRange(operation.first_key, operation.key_count)) {
      return false;
    }
    if (!MergeState(operation.missing_target.value(), state)) {
      return false;
    }
    SetHashJoinState(operation.hash_join, CapabilityState::Positioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NextHashJoinInstruction>) {
    if (HashJoinState(operation.hash_join) != CapabilityState::Positioned) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index,
                          operation.hash_join.value()));
    }
    if (!MergeState(operation.next_target.value(), state)) {
      return false;
    }
    SetHashJoinState(operation.hash_join, CapabilityState::LookupReady);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ReadHashJoinFieldInstruction>) {
    if (!RequireHashJoinPositioned(operation.hash_join)) {
      return false;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NullHashJoinInstruction>) {
    if (operation.enabled) {
      if (!RequireHashJoinLookupReady(operation.hash_join)) {
        return false;
      }
      SetHashJoinState(operation.hash_join, CapabilityState::Positioned);
      return Fallthrough();
    }
    const CapabilityState cur = HashJoinState(operation.hash_join);
    if (cur != CapabilityState::LookupReady && cur != CapabilityState::Positioned) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index,
                          operation.hash_join.value()));
    }
    SetHashJoinState(operation.hash_join, CapabilityState::LookupReady);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseHashJoinInstruction>) {
    if (HashJoinState(operation.hash_join) == CapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                          operation.hash_join.value()));
    }
    SetHashJoinState(operation.hash_join, CapabilityState::Closed);
    return Fallthrough();
  } else {
    static_assert(std::is_same_v<Operation, void>);
  }
}
template <typename Operation>
bool ProgramAnalyzer::TransferRelationOrAggregate(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, OpenRelationInstruction>) {
    if (RelationState(operation.relation) != CapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                          operation.relation.value()));
    }
    SetRelationState(operation.relation, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertRelationInstruction>) {
    if (!RequireRelationWriting(operation.relation)) {
      return false;
    }
    if (!RequireRelationBorrower(operation.relation, false)) {
      return false;
    }
    if (!RequireRange(operation.first_value, operation.value_count)) {
      return false;
    }
    if (!FallthroughAndContinue()) {
      return false;
    }
    return MergeState(operation.duplicate_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, ContainsRelationInstruction>) {
    if (!RequireRelationWriting(operation.relation)) {
      return false;
    }
    if (!RequireRange(operation.first_key, operation.key_count)) {
      return false;
    }
    if (!FallthroughAndContinue()) {
      return false;
    }
    return MergeState(operation.found_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, DeleteRelationInstruction>) {
    if (!RequireRelationWriting(operation.relation)) {
      return false;
    }
    if (!RequireRange(operation.first_key, operation.key_count)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindRelationInstruction>) {
    if (!RequireRelationWriting(operation.relation)) {
      return false;
    }
    SetRelationState(operation.relation, CapabilityState::Positioned);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetRelationState(operation.relation, CapabilityState::Exhausted);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, ReadRelationFieldInstruction>) {
    if (!RequireRelationPositioned(operation.relation)) {
      return false;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NextRelationInstruction>) {
    if (!RequireRelationPositioned(operation.relation)) {
      return false;
    }
    if (!MergeState(operation.next_target.value(), state)) {
      return false;
    }
    SetRelationState(operation.relation, CapabilityState::Exhausted);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, PopRelationInstruction>) {
    if (!RequireRelationWriting(operation.relation)) {
      return false;
    }
    if (!MergeState(operation.empty_target.value(), state)) {
      return false;
    }
    for (std::uint32_t offset = 0; offset < operation.output_count; ++offset) {
      InitializeRegister(RegisterId(operation.first_output.value() + offset));
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResetRelationInstruction>) {
    const auto purpose = input.relations[operation.relation.value()].relation_purpose;
    if (purpose == RelationPurpose::ReusableMembership ||
        purpose == RelationPurpose::ScopedMembership) {
      if (!RequireRelationWriting(operation.relation)) {
        return false;
      }
    }
    if (!RequireRelationOpen(operation.relation)) {
      return false;
    }
    if (!RequireRelationBorrower(operation.relation, true)) {
      return false;
    }
    SetRelationState(operation.relation, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseRelationInstruction>) {
    if (RelationState(operation.relation) == CapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                          operation.relation.value()));
    }
    if (!RequireRelationOpen(operation.relation)) {
      return false;
    }
    if (!RequireRelationBorrower(operation.relation, true)) {
      return false;
    }
    SetRelationState(operation.relation, CapabilityState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckRelationLookupInstruction>) {
    if (!RequireRelationOpen(operation.relation)) {
      return false;
    }
    const CapabilityState readiness = RelationState(operation.relation);
    if (!IsLookupReadinessState(readiness)) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index,
                          operation.relation.value()));
    }
    if (readiness != CapabilityState::Writing) {
      SetRelationState(operation.relation, CapabilityState::LookupReady);
      if (!MergeState(operation.ready_target.value(), state)) {
        return false;
      }
      if (!MergeState(operation.empty_target.value(), state)) {
        return false;
      }
    }
    if (readiness != CapabilityState::LookupReady) {
      SetRelationState(operation.relation, CapabilityState::Writing);
      return Fallthrough();
    }
    return true;
  } else if constexpr (std::is_same_v<Operation, SealRelationInstruction>) {
    if (!RequireRelationWriting(operation.relation)) {
      return false;
    }
    if (!RequireRelationBorrower(operation.relation, false)) {
      return false;
    }
    SetRelationState(operation.relation, CapabilityState::LookupReady);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, EvaluateWindowInstruction>) {
    if (!RequireRelationLookupReady(operation.input_relation)) {
      return false;
    }
    if (!RequireRelationBorrower(operation.input_relation, false)) {
      return false;
    }
    if (!RequireRelationWriting(operation.output_relation)) {
      return false;
    }
    if (!RequireRelationBorrower(operation.output_relation, false)) {
      return false;
    }
    if (operation.bound_count > 0U) {
      if (!RequireRange(operation.first_bound, operation.bound_count)) {
        return false;
      }
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckRelationMembershipInstruction>) {
    const CapabilityState readiness = RelationState(operation.relation);
    if (!IsMembershipReadinessState(readiness)) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index,
                          operation.relation.value()));
    }
    if (readiness != CapabilityState::Closed) {
      SetRelationState(operation.relation, CapabilityState::LookupReady);
      if (!MergeState(operation.ready_target.value(), state)) {
        return false;
      }
    }
    if (readiness != CapabilityState::LookupReady) {
      SetRelationState(operation.relation, CapabilityState::Writing);
      return Fallthrough();
    }
    return true;
  } else if constexpr (std::is_same_v<Operation, ProbeRelationMembershipInstruction>) {
    if (!RequireRelationLookupReady(operation.relation)) {
      return false;
    }
    if (!RequireInitialized(operation.key)) {
      return false;
    }
    for (const InstructionAddress target :
         {operation.found_target, operation.missing_target, operation.null_target}) {
      if (!MergeState(target.value(), state)) {
        return false;
      }
    }
    return true;
  } else if constexpr (std::is_same_v<Operation, OpenAggregateInstruction>) {
    if (AggregateState(operation.aggregate) != AggregateCapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                          operation.aggregate.value()));
    }
    SetAggregateState(operation.aggregate, AggregateCapabilityState::Accumulating);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, StepAggregateInstruction>) {
    if (!RequireAggregateAccumulating(operation.aggregate)) {
      return false;
    }
    const AggregateDescriptor& descriptor = input.aggregates[operation.aggregate.value()];
    if (!RequireRange(operation.first_argument, descriptor.argument_count)) {
      return false;
    }
    if (operation.effect_output.has_value()) {
      InitializeRegister(*operation.effect_output);
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, FinalizeAggregateInstruction>) {
    if (!RequireAggregateAccumulating(operation.aggregate)) {
      return false;
    }
    InitializeRegister(operation.output);
    SetAggregateState(operation.aggregate, AggregateCapabilityState::Finalized);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResetAggregateInstruction>) {
    if (!RequireAggregateFinalized(operation.aggregate)) {
      return false;
    }
    SetAggregateState(operation.aggregate, AggregateCapabilityState::Accumulating);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseAggregateInstruction>) {
    if (AggregateState(operation.aggregate) == AggregateCapabilityState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                          operation.aggregate.value()));
    }
    if (!RequireAggregateFinalized(operation.aggregate)) {
      return false;
    }
    SetAggregateState(operation.aggregate, AggregateCapabilityState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CompareRecordsInstruction>) {
    for (const RecordComparisonColumnMetadata& key :
         input.record_comparisons[operation.comparison.value()].key_columns) {
      if (!ChargeAnalysisWork()) {
        return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, instruction_index));
      }
      if (!RequireInitialized(RegisterId{operation.left_first.value() + key.field_index})) {
        return false;
      }
      if (!RequireInitialized(RegisterId{operation.right_first.value() + key.field_index})) {
        return false;
      }
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else {
    static_assert(std::is_same_v<Operation, void>);
  }
}
template <typename Operation>
bool ProgramAnalyzer::TransferCursorOp(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, OpenReadCursorInstruction> ||
                std::is_same_v<Operation, OpenMutationCursorInstruction>) {
    if (CursorStateOf(operation.cursor) != CursorState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CursorAlreadyOpen, instruction_index,
                          operation.cursor.value()));
    }
    if (const auto relation = input.cursors[operation.cursor.value()].relation;
        relation.has_value()) {
      if (!RequireRelationOpen(*relation)) {
        return false;
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OpenWriteCursorInstruction>) {
    if (WriteCursorStateOf(operation.cursor) != CursorState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CursorAlreadyOpen, instruction_index,
                          operation.cursor.value()));
    }
    SetWriteCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseCursorInstruction>) {
    if (CursorStateOf(operation.cursor) == CursorState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CursorAlreadyClosed, instruction_index,
                          operation.cursor.value()));
    }
    SetCursorStateOf(operation.cursor, CursorState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseWriteCursorInstruction>) {
    if (WriteCursorStateOf(operation.cursor) == CursorState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CursorAlreadyClosed, instruction_index,
                          operation.cursor.value()));
    }
    SetWriteCursorStateOf(operation.cursor, CursorState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NullRowInstruction>) {
    if (!RequireOpen(operation.cursor)) {
      return false;
    }
    SetCursorStateOf(operation.cursor,
                     operation.enabled ? CursorState::Positioned : CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, FilterVirtualCursorInstruction>) {
    if (!RequireOpen(operation.cursor)) {
      return false;
    }
    for (std::uint32_t i = 0U; i < operation.argument_count; ++i) {
      if (!RequireInitialized(RegisterId{operation.first_argument.value() + i})) {
        return false;
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, RewindInstruction>) {
    if (!RequireOpen(operation.cursor)) {
      return false;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralTable) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (!RequireRelationLookupReady(*relation)) {
          return false;
        }
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, NextInstruction>) {
    if (!RequirePositioned(operation.cursor)) {
      return false;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralTable ||
        input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (!RequireRelationLookupReady(*relation)) {
          return false;
        }
      }
    }
    if (!MergeState(operation.next_target.value(), state)) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, LastInstruction>) {
    if (!RequireOpen(operation.cursor)) {
      return false;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralTable) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (!RequireRelationLookupReady(*relation)) {
          return false;
        }
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, PreviousInstruction>) {
    if (!RequirePositioned(operation.cursor)) {
      return false;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralTable) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (!RequireRelationLookupReady(*relation)) {
          return false;
        }
      }
    }
    if (!MergeState(operation.previous_target.value(), state)) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ClearRowIdListInstruction>) {
    if (RowIdListState() != CursorState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CursorAlreadyOpen, instruction_index,
                          static_cast<std::uint64_t>(rowid_list_state_index)));
    }
    SetRowIdListState(CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, AppendRowIdListInstruction>) {
    if (!RequireRowIdListOpen()) {
      return false;
    }
    if (RowIdListState() != CursorState::Unpositioned) {
      return Fail(ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index,
                          static_cast<std::uint64_t>(rowid_list_state_index)));
    }
    if (!RequireInitialized(operation.input)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindRowIdListInstruction>) {
    if (!RequireRowIdListOpen()) {
      return false;
    }
    if (RowIdListState() != CursorState::Unpositioned) {
      return Fail(ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index,
                          static_cast<std::uint64_t>(rowid_list_state_index)));
    }
    const bool output_was_initialized =
        BitIsSet(state.first(register_words), operation.output.value());
    InitializeRegister(operation.output);
    SetRowIdListState(CursorState::Positioned);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetRegisterDefined(operation.output, output_was_initialized);
    SetRowIdListState(CursorState::Unpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, NextRowIdListInstruction>) {
    if (!RequireRowIdListPositioned()) {
      return false;
    }
    if (!RequireInitialized(operation.output)) {
      return false;
    }
    InitializeRegister(operation.output);
    if (!MergeState(operation.next_target.value(), state)) {
      return false;
    }
    SetRowIdListState(CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, SeekRowIdInstruction>) {
    if (!RequireOpen(operation.cursor)) {
      return false;
    }
    if (!RequireInitialized(operation.key)) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.missing_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, SeekTableRowIdInstruction>) {
    if (!RequireOpen(operation.cursor)) {
      return false;
    }
    if (operation.without_rowid_pk_count > 0U) {
      if (!RequireRange(operation.key, operation.without_rowid_pk_count)) {
        return false;
      }
    } else if (!RequireInitialized(operation.key)) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction> ||
                       std::is_same_v<Operation, NextRelationPrefixInstruction>) {
    const auto relation = input.cursors[operation.cursor.value()].relation;
    if (!relation.has_value()) {
      return Fail(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, instruction_index,
                          operation.cursor.value()));
    }
    if (!RequireRelationLookupReady(*relation)) {
      return false;
    }
    if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction>) {
      if (!RequireOpen(operation.cursor)) {
        return false;
      }
    } else {
      if (!RequirePositioned(operation.cursor)) {
        return false;
      }
    }
    if (!RequireRange(operation.first_key, operation.key_count)) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction>) {
      if (!FallthroughAndContinue()) {
        return false;
      }
      SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
      return MergeState(operation.missing_target.value(), state);
    } else {
      if (!MergeState(operation.next_target.value(), state)) {
        return false;
      }
      SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
      return Fallthrough();
    }
  } else if constexpr (std::is_same_v<Operation, SeekIndexInstruction>) {
    if (!RequireOpen(operation.cursor)) {
      return false;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (!RequireRelationLookupReady(*relation)) {
          return false;
        }
      }
    }
    if (!RequireRange(operation.first_key, operation.key_count)) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.missing_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, CheckIndexRangeInstruction>) {
    if (!RequirePositioned(operation.cursor)) {
      return false;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (!RequireRelationLookupReady(*relation)) {
          return false;
        }
      }
    }
    if (!RequireRange(operation.first_key, operation.key_count)) {
      return false;
    }
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.end_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, ReadFieldInstruction> ||
                       std::is_same_v<Operation, ReadRowIdInstruction> ||
                       std::is_same_v<Operation, CallColumnScalarInstruction>) {
    if (!RequirePositioned(operation.cursor)) {
      return false;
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
bool ProgramAnalyzer::TransferMutationOrSchemaOp(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, CreateTableRootInstruction>) {
    if (operation.cursor.has_value()) {
      if (WriteCursorStateOf(*operation.cursor) != CursorState::Closed) {
        return Fail(ErrorAt(ProgramErrorCode::CursorAlreadyOpen, instruction_index,
                            operation.cursor->value()));
      }
      SetWriteCursorStateOf(*operation.cursor, CursorState::Unpositioned);
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CreateIndexRootInstruction>) {
    if (WriteCursorStateOf(operation.cursor) != CursorState::Closed) {
      return Fail(ErrorAt(ProgramErrorCode::CursorAlreadyOpen, instruction_index,
                          operation.cursor.value()));
    }
    SetWriteCursorStateOf(operation.cursor, CursorState::Unpositioned);
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ClearStat1Instruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (operation.name.has_value()) {
      if (!RequireInitialized(*operation.name)) {
        return false;
      }
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResolveInsertRowIdInstruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (!RequireInitialized(operation.input)) {
      return false;
    }
    if (operation.autoinc_max.has_value()) {
      if (!RequireInitialized(*operation.autoinc_max)) {
        return false;
      }
      InitializeRegister(*operation.autoinc_max);
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckRowIdExistsInstruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (!RequireInitialized(operation.rowid)) {
      return false;
    }
    if (operation.ignored_rowid.has_value()) {
      if (!RequireInitialized(*operation.ignored_rowid)) {
        return false;
      }
    }
    if (!FallthroughAndContinue()) {
      return false;
    }
    return MergeState(operation.not_found_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, FindUniqueIndexConflictInstruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (!RequireRange(operation.first_key,
                      input.write_cursors[operation.cursor.value()].key_term_count)) {
      return false;
    }
    if (operation.ignored_rowid.has_value()) {
      if (!RequireInitialized(*operation.ignored_rowid)) {
        return false;
      }
    }
    if (!MergeState(operation.no_conflict_target.value(), state)) {
      return false;
    }
    InitializeRegister(operation.conflict_rowid_output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, DeleteConflictingRowInstruction>) {
    const ConflictDeleteDescriptor& desc = input.conflict_deletes[operation.descriptor.value()];
    if (!RequireWriteOpen(desc.table_cursor)) {
      return false;
    }
    for (const ConflictDeleteIndexEntry& entry : desc.indexes) {
      if (!RequireWriteOpen(entry.index_cursor)) {
        return false;
      }
    }
    if (!RequireInitialized(operation.rowid)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, LoadAutoIncrementInstruction>) {
    if (!RequireWriteOpen(operation.sequence_cursor)) {
      return false;
    }
    for (std::uint32_t offset = 0; offset < 3U; ++offset) {
      InitializeRegister(RegisterId{operation.first_output.value() + offset});
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, UpdateAutoIncrementMaxInstruction>) {
    if (!RequireInitialized(operation.max_register)) {
      return false;
    }
    if (!RequireInitialized(operation.candidate_rowid)) {
      return false;
    }
    InitializeRegister(operation.max_register);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, StoreAutoIncrementInstruction>) {
    if (!RequireWriteOpen(operation.sequence_cursor)) {
      return false;
    }
    if (!RequireRange(operation.first_state, 3U)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckInsertRowIdInstruction> ||
                       std::is_same_v<Operation, DeleteTableInstruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (!RequireInitialized(operation.rowid)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckUpdateRowIdInstruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (!RequireInitialized(operation.old_rowid)) {
      return false;
    }
    if (!RequireInitialized(operation.new_rowid)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, BuildTableRecordInstruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (!RequireRange(operation.first_value, operation.value_count)) {
      return false;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckUniqueIndexInstruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (!RequireRange(operation.first_key, operation.key_count)) {
      return false;
    }
    if (operation.ignored_rowid.has_value()) {
      if (!RequireInitialized(*operation.ignored_rowid)) {
        return false;
      }
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertIndexInstruction> ||
                       std::is_same_v<Operation, DeleteIndexInstruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (!RequireRange(operation.first_value, operation.value_count)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertTableInstruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (!RequireInitialized(operation.rowid)) {
      return false;
    }
    if (!RequireInitialized(operation.record)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, DeleteCurrentTableInstruction>) {
    if (!RequirePositioned(operation.cursor)) {
      return false;
    }
    if (!FallthroughAndContinue()) {
      return false;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.exhausted_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, UpdateCurrentTableInstruction>) {
    if (!RequirePositioned(operation.cursor)) {
      return false;
    }
    if (!RequireInitialized(operation.record)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, UpdateTableInstruction>) {
    if (!RequireWriteOpen(operation.cursor)) {
      return false;
    }
    if (!RequireInitialized(operation.old_rowid)) {
      return false;
    }
    if (!RequireInitialized(operation.new_rowid)) {
      return false;
    }
    if (!RequireInitialized(operation.record)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, EnsureDatabaseInitializedInstruction>) {
    return Fallthrough();
  } else {
    static_assert(std::is_same_v<Operation, void>);
  }
}
template <typename Operation>
bool ProgramAnalyzer::TransferValueOrControlOp(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, HaltInstruction> ||
                std::is_same_v<Operation, HaltConstraintInstruction>) {
    for (std::size_t aggregate = 0; aggregate < input.aggregates.size(); ++aggregate) {
      if (AggregateState(AggregateId(static_cast<std::uint32_t>(aggregate))) ==
          AggregateCapabilityState::Accumulating) {
        return Fail(
            ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, aggregate));
      }
    }
    return true;
  } else if constexpr (std::is_same_v<Operation, RaiseInstruction>) {
    if (operation.message.has_value()) {
      if (!RequireInitialized(*operation.message)) {
        return false;
      }
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, StrictTypeCheckInstruction>) {
    if (!RequireInitialized(operation.value)) {
      return false;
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
    if (!RequireRange(operation.first_value, operation.value_count)) {
      return false;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, MoveInstruction>) {
    if (!RequireRange(operation.first_input, operation.count)) {
      return false;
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
    if (!RequireInitialized(operation.input)) {
      return false;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, BinaryInstruction> ||
                       std::is_same_v<Operation, CompareInstruction>) {
    if (!RequireInitialized(operation.left)) {
      return false;
    }
    if (!RequireInitialized(operation.right)) {
      return false;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CallScalarInstruction>) {
    if (!RequireRange(operation.first_argument, operation.argument_count)) {
      return false;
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
        if (!RequireInitialized(RegisterId{static_cast<std::uint32_t>(word * kBitsPerWord + bit)},
                                false)) {
          return false;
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
    if (!RequireCursorInputs(operation.subroutine.value())) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InitCoroutineInstruction> ||
                       std::is_same_v<Operation, CancelCoroutineInstruction>) {
    const auto& descriptor = input.coroutines[operation.coroutine.value()];
    if constexpr (std::is_same_v<Operation, InitCoroutineInstruction>) {
      if ((GetPackedNibble(state, coroutine_word_offset, operation.coroutine.value()) &
           kCoroutineLive) != 0U) {
        return Fail(ErrorAt(ProgramErrorCode::CoroutineStateConflict, instruction_index,
                            operation.coroutine.value()));
      }
      SetPackedNibble(state, coroutine_word_offset, operation.coroutine.value(), kCoroutineLive);
    } else {
      for (std::uint32_t child = 0; child < input.coroutines.size(); ++child) {
        if (!ChargeAnalysisWork()) {
          return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, instruction_index));
        }
        if (!CoroutineContains(input, subroutines.coroutine_ownership, operation.coroutine,
                               CoroutineId{child})) {
          continue;
        }
        SetPackedNibble(state, coroutine_word_offset, child, kCoroutineNotInitialized);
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
    const std::uint64_t phase =
        GetPackedNibble(state, coroutine_word_offset, operation.coroutine.value());
    if ((phase & kCoroutineNotInitialized) != 0U || phase == 0U) {
      return Fail(ErrorAt(ProgramErrorCode::UninitializedCoroutine, instruction_index,
                          operation.coroutine.value()));
    }
    const std::size_t producer = input.subroutines.size() + operation.coroutine.value();
    const std::size_t offset = producer * register_words;
    if ((phase & kCoroutineLive) != 0U) {
      for (std::size_t word = 0; word < register_words; ++word) {
        std::uint64_t missing = subroutines.inputs[offset + word] & ~state[word];
        while (missing != 0U) {
          const auto bit = static_cast<std::size_t>(std::countr_zero(missing));
          if (!RequireInitialized(RegisterId{static_cast<std::uint32_t>(word * kBitsPerWord + bit)},
                                  false)) {
            return false;
          }
          missing &= missing - 1U;
        }
      }
      if (!RequireCursorInputs(producer)) {
        return false;
      }
    }
    const auto& descriptor = input.coroutines[operation.coroutine.value()];
    for (std::uint32_t index = 0; index < descriptor.output_count; ++index) {
      SetRegisterDefined(RegisterId{descriptor.first_output.value() + index}, false);
      if (operation.first_destination.has_value()) {
        SetRegisterDefined(RegisterId{operation.first_destination->value() + index}, false);
      }
    }
    SetPackedNibble(state, coroutine_word_offset, operation.coroutine.value(), kCoroutineEnded);
    if (!MergeState(operation.exhausted_target.value(), state)) {
      return false;
    }
    if ((phase & kCoroutineLive) == 0U ||
        !BitIsSet(subroutines.yielded, operation.coroutine.value())) {
      return true;
    }
    SetPackedNibble(state, coroutine_word_offset, operation.coroutine.value(), kCoroutineLive);
    for (std::uint32_t index = 0; index < descriptor.output_count; ++index) {
      SetRegisterDefined(RegisterId{descriptor.first_output.value() + index}, true);
      if (operation.first_destination.has_value()) {
        InitializeRegister(RegisterId{operation.first_destination->value() + index});
      }
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, YieldCoroutineInstruction>) {
    if (!RequirePrivateResources(false)) {
      return false;
    }
    const auto& descriptor = input.coroutines[operation.coroutine.value()];
    for (std::uint32_t index = 0; index < descriptor.output_count; ++index) {
      const std::uint32_t output = descriptor.first_output.value() + index;
      if (!BitIsSet(state.first(register_words), output)) {
        return Fail(ErrorAt(ProgramErrorCode::UninitializedRegister, instruction_index, output));
      }
    }
    SetBit(subroutines.yielded, operation.coroutine.value(), true);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, EndCoroutineInstruction>) {
    if (input.coroutines[operation.coroutine.value()].kind == CoroutineKind::Read) {
      if (!RequirePrivateResources(true)) {
        return false;
      }
    }
    if (!RequireStoppedCoroutines()) {
      return false;
    }
    SetBit(subroutines.returned, active_scope, true);
    return true;
  } else if constexpr (std::is_same_v<Operation, ReturnSubroutineInstruction>) {
    if (input.subroutines[operation.subroutine.value()].kind == SubroutineKind::Read) {
      if (!RequirePrivateResources(true)) {
        return false;
      }
      if (!RequireStoppedCoroutines()) {
        return false;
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
    return true;
  } else if constexpr (std::is_same_v<Operation, JumpInstruction>) {
    return MergeState(operation.target.value(), state, false, instruction_index == 0U);
  } else if constexpr (std::is_same_v<Operation, JumpIfInstruction>) {
    if (!RequireInitialized(operation.input)) {
      return false;
    }
    if (!MergeState(operation.target.value(), state)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OnceInstruction>) {
    if (!MergeState(operation.already_seen_target.value(), state)) {
      return false;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResultRowInstruction>) {
    if (!RequireRange(operation.first, operation.count)) {
      return false;
    }
    return Fallthrough();
  } else {
    static_assert(std::is_same_v<Operation, void>);
  }
}

bool ProgramAnalyzer::MergeState(std::size_t target, std::span<const std::uint64_t> incoming,
                                 bool from_fallthrough, bool from_entry_jump) {
  if (!subroutines.owners.empty() && subroutines.owners[target] != active_scope) {
    return Fail(ErrorAt(ProgramErrorCode::InvalidSubroutineControl, target));
  }
  const bool out_of_line = entry_constants_begin != 0U;
  const bool initial_entry = from_entry_jump && out_of_line && target == entry_constants_begin;
  const bool reenters_constants =
      IsEntryConstant(target) &&
      (!from_fallthrough || (out_of_line && target == entry_constants_begin));
  if (active_scope == main_scope && !initial_entry &&
      (reenters_constants || (out_of_line && target == 0U))) {
    entry_reentry = target;
  }
  const std::size_t edge_words = std::max<std::size_t>(state_words, 1);
  if (edge_words > limits.maximum_analysis_edge_words - processed_edge_words) {
    return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, target));
  }
  processed_edge_words += edge_words;

  bool changed = false;
  if (!BitIsSet(reachable, target)) {
    SetBit(reachable, target, true);
    ++reachable_count;
    if (state_words != 0U) {
      CopyStateWords(StateAt(target).data(), incoming.data(), state_words);
    }
    changed = true;
  } else {
    const auto current = StateAt(target);
    for (std::size_t word = 0; word < cursor_words; ++word) {
      const std::size_t index = register_words + word;
      if (current[index] != incoming[index]) {
        std::size_t cursor_index = word * kCursorsPerWord;
        for (; cursor_index < state_cursor_count; ++cursor_index) {
          if (GetCursorState(current, register_words, cursor_index) !=
              GetCursorState(incoming, register_words, cursor_index)) {
            break;
          }
        }
        return Fail(ErrorAt(ProgramErrorCode::CursorStateConflict, target, cursor_index));
      }
    }
    for (std::size_t word = 0; word < capability_words; ++word) {
      const std::size_t index = capability_word_offset + word;
      if (current[index] == incoming[index]) {
        continue;
      }
      const std::uint64_t diff = current[index] ^ incoming[index];
      const std::size_t base_cap = word * kCapabilitiesPerWord;
      const std::size_t limit_cap = std::min(capability_count, base_cap + kCapabilitiesPerWord);
      for (std::size_t capability = base_cap; capability < limit_cap; ++capability) {
        const std::size_t shift = (capability - base_cap) * 4U;
        if (((diff >> shift) & 0xFU) == 0U) {
          continue;
        }
        const auto cur_state = static_cast<CapabilityState>((current[index] >> shift) & 0xFU);
        const auto inc_state = static_cast<CapabilityState>((incoming[index] >> shift) & 0xFU);
        if (capability >= hash_join_base && capability < relation_base &&
            IsLookupReadinessState(cur_state) && IsLookupReadinessState(inc_state)) {
          if (cur_state != CapabilityState::LookupMaybeReady) {
            current[index] =
                (current[index] & ~(std::uint64_t{0xFU} << shift)) |
                (static_cast<std::uint64_t>(CapabilityState::LookupMaybeReady) << shift);
            changed = true;
          }
          continue;
        }
        if (capability >= relation_base && capability < aggregate_base &&
            (input.relations[capability - relation_base].relation_purpose ==
                 RelationPurpose::Lookup ||
             input.relations[capability - relation_base].relation_purpose ==
                 RelationPurpose::OrderedLookup) &&
            IsLookupReadinessState(cur_state) && IsLookupReadinessState(inc_state)) {
          if (cur_state != CapabilityState::LookupMaybeReady) {
            current[index] =
                (current[index] & ~(std::uint64_t{0xFU} << shift)) |
                (static_cast<std::uint64_t>(CapabilityState::LookupMaybeReady) << shift);
            changed = true;
          }
          continue;
        }
        if (capability >= relation_base && capability < aggregate_base &&
            input.relations[capability - relation_base].relation_purpose ==
                RelationPurpose::ReusableMembership &&
            IsMembershipReadinessState(cur_state) && IsMembershipReadinessState(inc_state)) {
          if (cur_state != CapabilityState::MembershipMaybeReady) {
            current[index] =
                (current[index] & ~(std::uint64_t{0xFU} << shift)) |
                (static_cast<std::uint64_t>(CapabilityState::MembershipMaybeReady) << shift);
            changed = true;
          }
          continue;
        }
        return Fail(ErrorAt(ProgramErrorCode::CapabilityStateConflict, target, capability));
      }
    }
    for (std::size_t word = 0; word < coroutine_state_words; ++word) {
      const std::size_t index = coroutine_word_offset + word;
      const auto merged = current[index] | incoming[index];
      if (merged != current[index]) {
        current[index] = merged;
        changed = true;
      }
    }
    for (std::size_t word = 0; word < register_words; ++word) {
      const std::uint64_t merged = current[word] & incoming[word];
      if (merged != current[word]) {
        current[word] = merged;
        changed = true;
      }
    }
    for (std::size_t word = 0; word < invalidation_words; ++word) {
      const std::size_t index = invalidation_offset + word;
      const std::uint64_t merged = current[index] | incoming[index];
      if (merged != current[index]) {
        current[index] = merged;
        changed = true;
      }
    }
  }

  if (changed && !BitIsSet(queued, target)) {
    SetBit(queued, target, true);
    worklist[worklist_size++] = static_cast<std::uint32_t>(target);
  }
  return true;
}

bool ProgramAnalyzer::EnterScope() {
  active_scope = has_private_regions ? subroutines.order[next_scope] : main_scope;
  ++next_scope;
  const std::size_t entry =
      active_scope == main_scope ? 0U : PrivateRegionEntry(input, active_scope).value();
  if (active_scope != main_scope) {
    for (std::size_t relation = 0; relation < input.relations.size(); ++relation) {
      if (input.relations[relation].relation_purpose == RelationPurpose::ReusableMembership) {
        SetPackedNibble(StateAt(entry), capability_word_offset, relation_base + relation,
                        static_cast<std::uint64_t>(CapabilityState::MembershipMaybeReady));
      }
    }
  }
  for (std::size_t coroutine = 0; coroutine < input.coroutines.size(); ++coroutine) {
    SetPackedNibble(StateAt(entry), coroutine_word_offset, coroutine, kCoroutineNotInitialized);
  }
  ++reachable_count;
  SetBit(reachable, entry, true);
  SetBit(queued, entry, true);
  worklist[worklist_size++] = static_cast<std::uint32_t>(entry);
  return true;
}

bool ProgramAnalyzer::StepInstruction() {
  return DispatchInstruction(input.instructions[instruction_index],
                             [this](const auto& operation) -> bool {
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
                             });
}

bool ProgramAnalyzer::RunWorklist() {
  if (!EnterScope()) {
    return false;
  }
  while (worklist_size > 0U) {
    instruction_index = worklist[--worklist_size];
    SetBit(queued, instruction_index, false);
    if (state_words != 0U) {
      CopyStateWords(scratch.data(), ConstStateAt(instruction_index).data(), state_words);
    }
    state = scratch;

    while (true) {
      inline_next = kNoInlineNext;
      if (!StepInstruction()) {
        return false;
      }
      if (inline_next == kNoInlineNext) {
        break;
      }
      instruction_index = inline_next;
    }
    if (worklist_size == 0U) {
      if (active_scope != main_scope && !BitIsSet(subroutines.returned, active_scope)) {
        return Fail(ErrorAt(ProgramErrorCode::InvalidSubroutineControl,
                            PrivateRegionEntry(input, active_scope).value()));
      }
      if (next_scope < scope_count) {
        if (!EnterScope()) {
          return false;
        }
      }
    }
  }
  return true;
}

}  // namespace modern_sqlite::bytecode_detail
