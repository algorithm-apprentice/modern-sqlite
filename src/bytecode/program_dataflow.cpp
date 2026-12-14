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
            ErrorAt(ProgramErrorCode::UninitializedRegister, instruction_index, id.value()));
      }
      // Callee bits track definite writes; other reads become caller requirements.
      SetBit(std::span<std::uint64_t>{subroutines.inputs}.subspan(
                 static_cast<std::size_t>(active_scope) * register_words, register_words),
             id.value(), true);
      return {};
    }
    return std::unexpected(
        ErrorAt(ProgramErrorCode::UninitializedRegister, instruction_index, id.value()));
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
  for (std::size_t word = 0; word < coroutine_state_words; ++word) {
    const std::uint64_t live = state[coroutine_word_offset + word] & 0x2222222222222222ULL;
    if (live != 0U) {
      const std::size_t nibble = static_cast<std::size_t>(std::countr_zero(live)) / 4U;
      const std::size_t coroutine = (word * kCoroutinesPerWord) + nibble;
      return std::unexpected(
          ErrorAt(ProgramErrorCode::CoroutineStateConflict, instruction_index, coroutine));
    }
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequirePrivateResources(bool closing) const {
  if (closing) {
    for (std::size_t word = 0; word < cursor_words; ++word) {
      if (state[register_words + word] != 0U) {
        std::size_t cursor = word * kCursorsPerWord;
        for (; cursor < state_cursor_count; ++cursor) {
          if (GetCursorState(state, register_words, cursor) != CursorState::Closed) {
            return std::unexpected(
                ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index, cursor));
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
        return std::unexpected(
            ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, capability));
      }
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

ProgramResult<void> ProgramAnalyzer::Fallthrough() {
  if (instruction_index + 1 >= instruction_count) {
    return std::unexpected(ErrorAt(ProgramErrorCode::FallthroughPastEnd, instruction_index));
  }
  const std::size_t target = instruction_index + 1U;
  if (!BitIsSet(merge_targets, target)) {
    if (!subroutines.owners.empty() && subroutines.owners[target] != active_scope) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidSubroutineControl, target));
    }
    const std::size_t edge_words = std::max<std::size_t>(state_words, 1U);
    if (edge_words > limits.maximum_analysis_edge_words - processed_edge_words) {
      return std::unexpected(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, target));
    }
    processed_edge_words += edge_words;
    if (!BitIsSet(reachable, target)) {
      SetBit(reachable, target, true);
      ++reachable_count;
    }
    inline_next = target;
    return {};
  }
  return MergeState(target, state, true);
}

ProgramResult<void> ProgramAnalyzer::FallthroughAndContinue() {
  if (instruction_index + 1 >= instruction_count) {
    return std::unexpected(ErrorAt(ProgramErrorCode::FallthroughPastEnd, instruction_index));
  }
  return MergeState(instruction_index + 1U, state, true);
}

ProgramResult<void> ProgramAnalyzer::RequireOpen(CursorId cursor) const {
  if (CursorStateOf(cursor) == CursorState::Closed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CursorNotOpen, instruction_index, cursor.value()));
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
  if (CursorStateOf(cursor) != CursorState::Positioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CursorNotPositioned, instruction_index, cursor.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireCursorInputs(std::size_t producer) {
  const auto inputs = std::span<const std::uint64_t>{subroutines.positioned_cursor_inputs}.subspan(
      producer * cursor_input_words, cursor_input_words);
  for (std::size_t word = 0; word < cursor_input_words; ++word) {
    if (!ChargeAnalysisWork()) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, instruction_index));
    }
    auto required = inputs[word];
    while (required != 0U) {
      if (!ChargeAnalysisWork()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, instruction_index));
      }
      const auto bit = static_cast<std::size_t>(std::countr_zero(required));
      const std::size_t idx = word * kBitsPerWord + bit;
      if (idx < input.cursors.size()) {
        if (auto checked = RequirePositioned(CursorId{static_cast<std::uint32_t>(idx)}); !checked) {
          return checked;
        }
      } else {
        if (auto checked = RequireHashJoinPositioned(
                HashJoinId{static_cast<std::uint32_t>(idx - input.cursors.size())});
            !checked) {
          return checked;
        }
      }
      required &= required - 1U;
    }
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireWriteOpen(WriteCursorId cursor) const {
  if (WriteCursorStateOf(cursor) == CursorState::Closed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CursorNotOpen, instruction_index, cursor.value()));
  }
  if (WriteCursorStateOf(cursor) != CursorState::Unpositioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index, cursor.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRowIdListOpen() const {
  if (!has_rowid_list || RowIdListState() == CursorState::Closed) {
    return std::unexpected(ErrorAt(ProgramErrorCode::CursorNotOpen, instruction_index,
                                   static_cast<std::uint64_t>(rowid_list_state_index)));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRowIdListPositioned() const {
  if (!has_rowid_list || RowIdListState() != CursorState::Positioned) {
    return std::unexpected(ErrorAt(ProgramErrorCode::CursorNotPositioned, instruction_index,
                                   static_cast<std::uint64_t>(rowid_list_state_index)));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireSorterOpen(SorterId sorter) const {
  if (SorterState(sorter) == CapabilityState::Closed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotOpen, instruction_index, sorter.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireSorterWriting(SorterId sorter) const {
  if (SorterState(sorter) != CapabilityState::Writing) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotWriting, instruction_index, sorter.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireSorterPositioned(SorterId sorter) const {
  if (SorterState(sorter) != CapabilityState::Positioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index, sorter.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireTopNOpen(TopNId top_n) const {
  if (TopNState(top_n) == CapabilityState::Closed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotOpen, instruction_index, top_n.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireTopNWriting(TopNId top_n) const {
  if (TopNState(top_n) != CapabilityState::Writing) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotWriting, instruction_index, top_n.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireTopNPositioned(TopNId top_n) const {
  if (TopNState(top_n) != CapabilityState::Positioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index, top_n.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireHashGroupWriting(HashGroupId hash_group) const {
  if (HashGroupState(hash_group) != CapabilityState::Writing) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotWriting, instruction_index, hash_group.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireHashGroupPositioned(HashGroupId hash_group) const {
  if (HashGroupState(hash_group) != CapabilityState::Positioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index, hash_group.value()));
  }
  return {};
}
ProgramResult<void> ProgramAnalyzer::RequireHashJoinOpen(HashJoinId hash_join) const {
  if (HashJoinState(hash_join) == CapabilityState::Closed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotOpen, instruction_index, hash_join.value()));
  }
  return {};
}
ProgramResult<void> ProgramAnalyzer::RequireHashJoinWriting(HashJoinId hash_join) const {
  if (HashJoinState(hash_join) != CapabilityState::Writing) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotWriting, instruction_index, hash_join.value()));
  }
  return {};
}
ProgramResult<void> ProgramAnalyzer::RequireHashJoinLookupReady(HashJoinId hash_join) const {
  if (HashJoinState(hash_join) != CapabilityState::LookupReady) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, hash_join.value()));
  }
  return {};
}
ProgramResult<void> ProgramAnalyzer::RequireHashJoinPositioned(HashJoinId hash_join) {
  if (active_scope != main_scope && cursor_input_words != 0U) {
    const std::size_t owner_idx =
        input.coroutines.size() + input.cursors.size() + input.write_cursors.size() +
        input.sorters.size() + input.top_ns.size() + input.hash_groups.size() + hash_join.value();
    const auto owner = subroutines.coroutine_ownership[owner_idx];
    if (owner.has_value() && *owner != active_scope) {
      SetBit(std::span<std::uint64_t>{subroutines.positioned_cursor_inputs}.subspan(
                 static_cast<std::size_t>(active_scope) * cursor_input_words, cursor_input_words),
             input.cursors.size() + hash_join.value(), true);
      return {};
    }
  }
  if (HashJoinState(hash_join) != CapabilityState::Positioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index, hash_join.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRelationOpen(RelationId relation) const {
  if (RelationState(relation) == CapabilityState::Closed ||
      RelationState(relation) == CapabilityState::MembershipMaybeReady) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotOpen, instruction_index, relation.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRelationWriting(RelationId relation) const {
  if (RelationState(relation) != CapabilityState::Writing) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotWriting, instruction_index, relation.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRelationPositioned(RelationId relation) const {
  if (RelationState(relation) != CapabilityState::Positioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index, relation.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireRelationLookupReady(RelationId relation) const {
  if (auto result = RequireRelationOpen(relation); !result) {
    return result;
  }
  if (RelationState(relation) != CapabilityState::LookupReady) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, relation.value()));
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
  if (closed ? actual != CursorState::Closed : actual == CursorState::Positioned) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index, borrower->value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireAggregateOpen(AggregateId aggregate) const {
  if (AggregateState(aggregate) == AggregateCapabilityState::Closed) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityNotOpen, instruction_index, aggregate.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireAggregateAccumulating(AggregateId aggregate) const {
  if (auto result = RequireAggregateOpen(aggregate); !result) {
    return result;
  }
  if (AggregateState(aggregate) != AggregateCapabilityState::Accumulating) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, aggregate.value()));
  }
  return {};
}

ProgramResult<void> ProgramAnalyzer::RequireAggregateFinalized(AggregateId aggregate) const {
  if (auto result = RequireAggregateOpen(aggregate); !result) {
    return result;
  }
  if (AggregateState(aggregate) != AggregateCapabilityState::Finalized) {
    return std::unexpected(
        ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, aggregate.value()));
  }
  return {};
}

template <typename Operation>
ProgramResult<void> ProgramAnalyzer::TransferSorterOrTopN(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, OpenSorterInstruction>) {
    if (SorterState(operation.sorter) != CapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                                     operation.sorter.value()));
    }
    SetSorterState(operation.sorter, CapabilityState::Writing);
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
    SetSorterState(operation.sorter, CapabilityState::Positioned);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetSorterState(operation.sorter, CapabilityState::Exhausted);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, InsertSorterIndexInstruction>) {
    if (auto result = RequireSorterPositioned(operation.sorter); !result) {
      return result;
    }
    const auto target = input.sorters[operation.sorter.value()].index_refill_cursor;
    if (!target.has_value()) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::InvalidSorter, instruction_index, operation.sorter.value()));
    }
    if (WriteCursorStateOf(*target) != CursorState::IndexAppend) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index, target->value()));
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
    SetSorterState(operation.sorter, CapabilityState::Exhausted);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResetSorterInstruction>) {
    if (auto result = RequireSorterOpen(operation.sorter); !result) {
      return result;
    }
    const auto target = input.sorters[operation.sorter.value()].index_refill_cursor;
    if (target.has_value() && WriteCursorStateOf(*target) == CursorState::IndexAppend) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index, target->value()));
    }
    SetSorterState(operation.sorter, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseSorterInstruction>) {
    if (SorterState(operation.sorter) == CapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                                     operation.sorter.value()));
    }
    SetSorterState(operation.sorter, CapabilityState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OpenTopNInstruction>) {
    if (TopNState(operation.top_n) != CapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                                     operation.top_n.value()));
    }
    if (auto result = RequireInitialized(operation.bound); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckTopNInstruction>) {
    if (TopNState(operation.top_n) == CapabilityState::CandidatePending) {
      return std::unexpected(ErrorAt(ProgramErrorCode::TopNCandidatePending, instruction_index,
                                     operation.top_n.value()));
    }
    if (auto result = RequireTopNWriting(operation.top_n); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::CandidatePending);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::Writing);
    return MergeState(operation.rejected_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, InsertTopNInstruction>) {
    if (TopNState(operation.top_n) != CapabilityState::CandidatePending) {
      return std::unexpected(ErrorAt(ProgramErrorCode::TopNCandidateRequired, instruction_index,
                                     operation.top_n.value()));
    }
    if (auto result = RequireRange(operation.first_value, operation.value_count); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, InsertEncodedTopNInstruction>) {
    if (TopNState(operation.top_n) != CapabilityState::CandidatePending) {
      return std::unexpected(ErrorAt(ProgramErrorCode::TopNCandidateRequired, instruction_index,
                                     operation.top_n.value()));
    }
    if (auto result = RequireInitialized(operation.record); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindTopNInstruction>) {
    if (auto result = RequireTopNWriting(operation.top_n); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::Positioned);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetTopNState(operation.top_n, CapabilityState::Exhausted);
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
    SetTopNState(operation.top_n, CapabilityState::Exhausted);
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
    SetTopNState(operation.top_n, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseTopNInstruction>) {
    if (TopNState(operation.top_n) == CapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                                     operation.top_n.value()));
    }
    SetTopNState(operation.top_n, CapabilityState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OpenHashGroupInstruction>) {
    if (HashGroupState(operation.hash_group) != CapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                                     operation.hash_group.value()));
    }
    SetHashGroupState(operation.hash_group, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, StepHashGroupInstruction>) {
    if (auto result = RequireHashGroupWriting(operation.hash_group); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_value, operation.value_count); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, RewindHashGroupInstruction>) {
    if (auto result = RequireHashGroupWriting(operation.hash_group); !result) {
      return result;
    }
    SetHashGroupState(operation.hash_group, CapabilityState::Positioned);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetHashGroupState(operation.hash_group, CapabilityState::Exhausted);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, ReadHashGroupFieldInstruction>) {
    if (auto result = RequireHashGroupPositioned(operation.hash_group); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NextHashGroupInstruction>) {
    if (auto result = RequireHashGroupPositioned(operation.hash_group); !result) {
      return result;
    }
    if (auto result = MergeState(operation.next_target.value(), state); !result) {
      return result;
    }
    SetHashGroupState(operation.hash_group, CapabilityState::Exhausted);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseHashGroupInstruction>) {
    if (HashGroupState(operation.hash_group) == CapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                                     operation.hash_group.value()));
    }
    SetHashGroupState(operation.hash_group, CapabilityState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OpenHashJoinInstruction>) {
    if (HashJoinState(operation.hash_join) != CapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                                     operation.hash_join.value()));
    }
    SetHashJoinState(operation.hash_join, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckHashJoinInstruction>) {
    if (auto result = RequireHashJoinOpen(operation.hash_join); !result) {
      return result;
    }
    const CapabilityState readiness = HashJoinState(operation.hash_join);
    if (!IsLookupReadinessState(readiness)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index,
                                     operation.hash_join.value()));
    }
    if (readiness != CapabilityState::Writing) {
      SetHashJoinState(operation.hash_join, CapabilityState::LookupReady);
      if (auto result = MergeState(operation.ready_target.value(), state); !result) {
        return result;
      }
      if (auto result = MergeState(operation.empty_target.value(), state); !result) {
        return result;
      }
    }
    if (readiness != CapabilityState::LookupReady) {
      SetHashJoinState(operation.hash_join, CapabilityState::Writing);
      return Fallthrough();
    }
    return {};
  } else if constexpr (std::is_same_v<Operation, BuildHashJoinInstruction>) {
    if (auto result = RequireHashJoinWriting(operation.hash_join); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_value, operation.value_count); !result) {
      return result;
    }
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, SealHashJoinInstruction>) {
    if (auto result = RequireHashJoinWriting(operation.hash_join); !result) {
      return result;
    }
    SetHashJoinState(operation.hash_join, CapabilityState::LookupReady);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ProbeHashJoinInstruction>) {
    if (auto result = RequireHashJoinLookupReady(operation.hash_join); !result) {
      return result;
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    if (auto result = MergeState(operation.missing_target.value(), state); !result) {
      return result;
    }
    SetHashJoinState(operation.hash_join, CapabilityState::Positioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NextHashJoinInstruction>) {
    if (HashJoinState(operation.hash_join) != CapabilityState::Positioned) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityNotPositioned, instruction_index,
                                     operation.hash_join.value()));
    }
    if (auto result = MergeState(operation.next_target.value(), state); !result) {
      return result;
    }
    SetHashJoinState(operation.hash_join, CapabilityState::LookupReady);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ReadHashJoinFieldInstruction>) {
    if (auto result = RequireHashJoinPositioned(operation.hash_join); !result) {
      return result;
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NullHashJoinInstruction>) {
    if (operation.enabled) {
      if (auto result = RequireHashJoinLookupReady(operation.hash_join); !result) {
        return result;
      }
      SetHashJoinState(operation.hash_join, CapabilityState::Positioned);
      return Fallthrough();
    }
    const CapabilityState cur = HashJoinState(operation.hash_join);
    if (cur != CapabilityState::LookupReady && cur != CapabilityState::Positioned) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index,
                                     operation.hash_join.value()));
    }
    SetHashJoinState(operation.hash_join, CapabilityState::LookupReady);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseHashJoinInstruction>) {
    if (HashJoinState(operation.hash_join) == CapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                                     operation.hash_join.value()));
    }
    SetHashJoinState(operation.hash_join, CapabilityState::Closed);
    return Fallthrough();
  } else {
    static_assert(std::is_same_v<Operation, void>);
  }
}
template <typename Operation>
ProgramResult<void> ProgramAnalyzer::TransferRelationOrAggregate(const Operation& operation) {
  if constexpr (std::is_same_v<Operation, OpenRelationInstruction>) {
    if (RelationState(operation.relation) != CapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                                     operation.relation.value()));
    }
    SetRelationState(operation.relation, CapabilityState::Writing);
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
    if (auto result = FallthroughAndContinue(); !result) {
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
    if (auto result = FallthroughAndContinue(); !result) {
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
    SetRelationState(operation.relation, CapabilityState::Positioned);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetRelationState(operation.relation, CapabilityState::Exhausted);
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
    SetRelationState(operation.relation, CapabilityState::Exhausted);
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
    SetRelationState(operation.relation, CapabilityState::Writing);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseRelationInstruction>) {
    if (RelationState(operation.relation) == CapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                                     operation.relation.value()));
    }
    if (auto result = RequireRelationOpen(operation.relation); !result) {
      return result;
    }
    if (auto result = RequireRelationBorrower(operation.relation, true); !result) {
      return result;
    }
    SetRelationState(operation.relation, CapabilityState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CheckRelationLookupInstruction>) {
    if (auto result = RequireRelationOpen(operation.relation); !result) {
      return result;
    }
    const CapabilityState readiness = RelationState(operation.relation);
    if (!IsLookupReadinessState(readiness)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index,
                                     operation.relation.value()));
    }
    if (readiness != CapabilityState::Writing) {
      SetRelationState(operation.relation, CapabilityState::LookupReady);
      if (auto result = MergeState(operation.ready_target.value(), state); !result) {
        return result;
      }
      if (auto result = MergeState(operation.empty_target.value(), state); !result) {
        return result;
      }
    }
    if (readiness != CapabilityState::LookupReady) {
      SetRelationState(operation.relation, CapabilityState::Writing);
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
    SetRelationState(operation.relation, CapabilityState::LookupReady);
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
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index,
                                     operation.relation.value()));
    }
    if (readiness != CapabilityState::Closed) {
      SetRelationState(operation.relation, CapabilityState::LookupReady);
      if (auto result = MergeState(operation.ready_target.value(), state); !result) {
        return result;
      }
    }
    if (readiness != CapabilityState::LookupReady) {
      SetRelationState(operation.relation, CapabilityState::Writing);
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
    if (AggregateState(operation.aggregate) != AggregateCapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyOpen, instruction_index,
                                     operation.aggregate.value()));
    }
    SetAggregateState(operation.aggregate, AggregateCapabilityState::Accumulating);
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
    SetAggregateState(operation.aggregate, AggregateCapabilityState::Finalized);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ResetAggregateInstruction>) {
    if (auto result = RequireAggregateFinalized(operation.aggregate); !result) {
      return result;
    }
    SetAggregateState(operation.aggregate, AggregateCapabilityState::Accumulating);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseAggregateInstruction>) {
    if (AggregateState(operation.aggregate) == AggregateCapabilityState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CapabilityAlreadyClosed, instruction_index,
                                     operation.aggregate.value()));
    }
    if (auto result = RequireAggregateFinalized(operation.aggregate); !result) {
      return result;
    }
    SetAggregateState(operation.aggregate, AggregateCapabilityState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CompareRecordsInstruction>) {
    for (const RecordComparisonColumnMetadata& key :
         input.record_comparisons[operation.comparison.value()].key_columns) {
      if (!ChargeAnalysisWork()) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, instruction_index));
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
    if (CursorStateOf(operation.cursor) != CursorState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CursorAlreadyOpen, instruction_index,
                                     operation.cursor.value()));
    }
    if (const auto relation = input.cursors[operation.cursor.value()].relation;
        relation.has_value()) {
      if (auto result = RequireRelationOpen(*relation); !result) {
        return result;
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, OpenWriteCursorInstruction>) {
    if (WriteCursorStateOf(operation.cursor) != CursorState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CursorAlreadyOpen, instruction_index,
                                     operation.cursor.value()));
    }
    SetWriteCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseCursorInstruction>) {
    if (CursorStateOf(operation.cursor) == CursorState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CursorAlreadyClosed, instruction_index,
                                     operation.cursor.value()));
    }
    SetCursorStateOf(operation.cursor, CursorState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CloseWriteCursorInstruction>) {
    if (WriteCursorStateOf(operation.cursor) == CursorState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CursorAlreadyClosed, instruction_index,
                                     operation.cursor.value()));
    }
    SetWriteCursorStateOf(operation.cursor, CursorState::Closed);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, NullRowInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor,
                     operation.enabled ? CursorState::Positioned : CursorState::Unpositioned);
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
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, RewindInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralTable) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (auto result = RequireRelationLookupReady(*relation); !result) {
          return result;
        }
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, NextInstruction>) {
    if (auto result = RequirePositioned(operation.cursor); !result) {
      return result;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralTable ||
        input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex) {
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
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, LastInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralTable) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (auto result = RequireRelationLookupReady(*relation); !result) {
          return result;
        }
      }
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.empty_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, PreviousInstruction>) {
    if (auto result = RequirePositioned(operation.cursor); !result) {
      return result;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralTable) {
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
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, ClearRowIdListInstruction>) {
    if (RowIdListState() != CursorState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CursorAlreadyOpen, instruction_index,
                                     static_cast<std::uint64_t>(rowid_list_state_index)));
    }
    SetRowIdListState(CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, AppendRowIdListInstruction>) {
    if (auto result = RequireRowIdListOpen(); !result) {
      return result;
    }
    if (RowIdListState() != CursorState::Unpositioned) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index,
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
    if (RowIdListState() != CursorState::Unpositioned) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CursorStateConflict, instruction_index,
                                     static_cast<std::uint64_t>(rowid_list_state_index)));
    }
    const bool output_was_initialized =
        BitIsSet(state.first(register_words), operation.output.value());
    InitializeRegister(operation.output);
    SetRowIdListState(CursorState::Positioned);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetRegisterDefined(operation.output, output_was_initialized);
    SetRowIdListState(CursorState::Unpositioned);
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
    SetRowIdListState(CursorState::Unpositioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, SeekRowIdInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    if (auto result = RequireInitialized(operation.key); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.missing_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, SeekTableRowIdInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    if (operation.without_rowid_pk_count > 0U) {
      if (auto result = RequireRange(operation.key, operation.without_rowid_pk_count); !result) {
        return result;
      }
    } else if (auto result = RequireInitialized(operation.key); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction> ||
                       std::is_same_v<Operation, NextRelationPrefixInstruction>) {
    const auto relation = input.cursors[operation.cursor.value()].relation;
    if (!relation.has_value()) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, instruction_index,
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
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction>) {
      if (auto result = FallthroughAndContinue(); !result) {
        return result;
      }
      SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
      return MergeState(operation.missing_target.value(), state);
    } else {
      if (auto result = MergeState(operation.next_target.value(), state); !result) {
        return result;
      }
      SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
      return Fallthrough();
    }
  } else if constexpr (std::is_same_v<Operation, SeekIndexInstruction>) {
    if (auto result = RequireOpen(operation.cursor); !result) {
      return result;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (auto result = RequireRelationLookupReady(*relation); !result) {
          return result;
        }
      }
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::Positioned);
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
    return MergeState(operation.missing_target.value(), state);
  } else if constexpr (std::is_same_v<Operation, CheckIndexRangeInstruction>) {
    if (auto result = RequirePositioned(operation.cursor); !result) {
      return result;
    }
    if (input.cursors[operation.cursor.value()].storage == CursorStorageKind::EphemeralIndex) {
      if (const auto relation = input.cursors[operation.cursor.value()].relation;
          relation.has_value()) {
        if (auto result = RequireRelationLookupReady(*relation); !result) {
          return result;
        }
      }
    }
    if (auto result = RequireRange(operation.first_key, operation.key_count); !result) {
      return result;
    }
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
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
      if (WriteCursorStateOf(*operation.cursor) != CursorState::Closed) {
        return std::unexpected(ErrorAt(ProgramErrorCode::CursorAlreadyOpen, instruction_index,
                                       operation.cursor->value()));
      }
      SetWriteCursorStateOf(*operation.cursor, CursorState::Unpositioned);
    }
    InitializeRegister(operation.output);
    return Fallthrough();
  } else if constexpr (std::is_same_v<Operation, CreateIndexRootInstruction>) {
    if (WriteCursorStateOf(operation.cursor) != CursorState::Closed) {
      return std::unexpected(ErrorAt(ProgramErrorCode::CursorAlreadyOpen, instruction_index,
                                     operation.cursor.value()));
    }
    SetWriteCursorStateOf(operation.cursor, CursorState::Unpositioned);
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
    if (auto result = FallthroughAndContinue(); !result) {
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
    if (auto result = FallthroughAndContinue(); !result) {
      return result;
    }
    SetCursorStateOf(operation.cursor, CursorState::Unpositioned);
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
          AggregateCapabilityState::Accumulating) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::CapabilityStateConflict, instruction_index, aggregate));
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
    if constexpr (std::is_same_v<Operation, InitCoroutineInstruction>) {
      if ((GetPackedNibble(state, coroutine_word_offset, operation.coroutine.value()) &
           kCoroutineLive) != 0U) {
        return std::unexpected(ErrorAt(ProgramErrorCode::CoroutineStateConflict, instruction_index,
                                       operation.coroutine.value()));
      }
      SetPackedNibble(state, coroutine_word_offset, operation.coroutine.value(), kCoroutineLive);
    } else {
      for (std::uint32_t child = 0; child < input.coroutines.size(); ++child) {
        if (!ChargeAnalysisWork()) {
          return std::unexpected(
              ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, instruction_index));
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
    SetPackedNibble(state, coroutine_word_offset, operation.coroutine.value(), kCoroutineEnded);
    if (auto exhausted = MergeState(operation.exhausted_target.value(), state); !exhausted) {
      return exhausted;
    }
    if ((phase & kCoroutineLive) == 0U ||
        !BitIsSet(subroutines.yielded, operation.coroutine.value())) {
      return {};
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
    if (auto ready = RequirePrivateResources(false); !ready) {
      return ready;
    }
    const auto& descriptor = input.coroutines[operation.coroutine.value()];
    for (std::uint32_t index = 0; index < descriptor.output_count; ++index) {
      const std::uint32_t output = descriptor.first_output.value() + index;
      if (!BitIsSet(state.first(register_words), output)) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::UninitializedRegister, instruction_index, output));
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
    if (input.subroutines[operation.subroutine.value()].kind == SubroutineKind::Read) {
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

ProgramResult<void> ProgramAnalyzer::MergeState(std::size_t target,
                                                std::span<const std::uint64_t> incoming,
                                                bool from_fallthrough, bool from_entry_jump) {
  if (!subroutines.owners.empty() && subroutines.owners[target] != active_scope) {
    return std::unexpected(ErrorAt(ProgramErrorCode::InvalidSubroutineControl, target));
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
    return std::unexpected(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, target));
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
        return std::unexpected(
            ErrorAt(ProgramErrorCode::CursorStateConflict, target, cursor_index));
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
        return std::unexpected(
            ErrorAt(ProgramErrorCode::CapabilityStateConflict, target, capability));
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
  return {};
}

ProgramResult<void> ProgramAnalyzer::EnterScope() {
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
  return {};
}

ProgramResult<void> ProgramAnalyzer::StepInstruction() {
  return DispatchInstruction(input.instructions[instruction_index],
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
                             });
}

ProgramResult<void> ProgramAnalyzer::RunWorklist() {
  if (auto entered = EnterScope(); !entered) {
    return std::unexpected(entered.error());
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
      if (auto transferred = StepInstruction(); !transferred) {
        return std::unexpected(transferred.error());
      }
      if (inline_next == kNoInlineNext) {
        break;
      }
      instruction_index = inline_next;
    }
    if (worklist_size == 0U) {
      if (active_scope != main_scope && !BitIsSet(subroutines.returned, active_scope)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidSubroutineControl,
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
