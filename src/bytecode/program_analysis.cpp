#include "program_internal.hpp"

namespace modern_sqlite::bytecode_detail {
namespace {

struct SubroutineGraphFrame {
  std::uint32_t scope;
  std::size_t next_instruction;
};

enum class SubroutineVisitState : std::uint8_t {
  Unvisited,
  Active,
  Complete,
};

[[nodiscard]] std::optional<std::uint32_t> PrivateCallTarget(
    const ProgramInput& input, const Instruction& instruction) noexcept {
  if (const auto* call = InstructionAs<CallSubroutineInstruction>(&instruction); call != nullptr) {
    return call->subroutine.value();
  }
  if (const auto* resume = InstructionAs<ResumeCoroutineInstruction>(&instruction);
      resume != nullptr) {
    return static_cast<std::uint32_t>(input.subroutines.size()) + resume->coroutine.value();
  }
  return std::nullopt;
}

[[nodiscard]] bool IsValueSubroutineInstruction(const Instruction& instruction) noexcept {
  switch (InstructionKindOf(instruction)) {
    case InstructionKind::LoadConstant:
    case InstructionKind::LoadParameter:
    case InstructionKind::CurrentTime:
    case InstructionKind::Raise:
    case InstructionKind::Copy:
    case InstructionKind::EncodeRecord:
    case InstructionKind::Move:
    case InstructionKind::Unary:
    case InstructionKind::Binary:
    case InstructionKind::ApplyAffinity:
    case InstructionKind::MustBeInteger:
    case InstructionKind::RealAffinity:
    case InstructionKind::RealStorageAffinity:
    case InstructionKind::Cast:
    case InstructionKind::Compare:
    case InstructionKind::CompareRecords:
    case InstructionKind::CallScalar:
    case InstructionKind::Jump:
    case InstructionKind::JumpIf:
    case InstructionKind::Once:
    case InstructionKind::CallSubroutine:
    case InstructionKind::ReturnSubroutine:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] bool IsReadSubroutineInstruction(const Instruction& instruction) noexcept {
  if (IsValueSubroutineInstruction(instruction)) {
    return true;
  }
  switch (InstructionKindOf(instruction)) {
    case InstructionKind::OpenRead:
    case InstructionKind::Close:
    case InstructionKind::FilterVirtualCursor:
    case InstructionKind::Rewind:
    case InstructionKind::Next:
    case InstructionKind::Last:
    case InstructionKind::Previous:
    case InstructionKind::SeekRowId:
    case InstructionKind::SeekTableRowId:
    case InstructionKind::SeekIndex:
    case InstructionKind::CheckIndexRange:
    case InstructionKind::ReadField:
    case InstructionKind::CallColumnScalar:
    case InstructionKind::ReadRowId:
    case InstructionKind::NullRow:
    case InstructionKind::OpenSorter:
    case InstructionKind::InsertSorter:
    case InstructionKind::InsertEncodedSorter:
    case InstructionKind::RewindSorter:
    case InstructionKind::ReadSorterField:
    case InstructionKind::NextSorter:
    case InstructionKind::ResetSorter:
    case InstructionKind::CloseSorter:
    case InstructionKind::OpenTopN:
    case InstructionKind::CheckTopN:
    case InstructionKind::InsertTopN:
    case InstructionKind::InsertEncodedTopN:
    case InstructionKind::RewindTopN:
    case InstructionKind::ReadTopNField:
    case InstructionKind::NextTopN:
    case InstructionKind::ResetTopN:
    case InstructionKind::CloseTopN:
    case InstructionKind::OpenHashGroup:
    case InstructionKind::StepHashGroup:
    case InstructionKind::RewindHashGroup:
    case InstructionKind::ReadHashGroupField:
    case InstructionKind::NextHashGroup:
    case InstructionKind::CloseHashGroup:
    case InstructionKind::OpenHashJoin:
    case InstructionKind::CheckHashJoin:
    case InstructionKind::BuildHashJoin:
    case InstructionKind::SealHashJoin:
    case InstructionKind::ProbeHashJoin:
    case InstructionKind::NextHashJoin:
    case InstructionKind::ReadHashJoinField:
    case InstructionKind::NullHashJoin:
    case InstructionKind::CloseHashJoin:
    case InstructionKind::OpenRelation:
    case InstructionKind::InsertRelation:
    case InstructionKind::ContainsRelation:
    case InstructionKind::DeleteRelation:
    case InstructionKind::RewindRelation:
    case InstructionKind::ReadRelationField:
    case InstructionKind::NextRelation:
    case InstructionKind::PopRelation:
    case InstructionKind::ResetRelation:
    case InstructionKind::CloseRelation:
    case InstructionKind::CheckRelationLookup:
    case InstructionKind::CheckRelationMembership:
    case InstructionKind::ProbeRelationMembership:
    case InstructionKind::SealRelation:
    case InstructionKind::SeekRelationPrefix:
    case InstructionKind::NextRelationPrefix:
    case InstructionKind::OpenAggregate:
    case InstructionKind::StepAggregate:
    case InstructionKind::FinalizeAggregate:
    case InstructionKind::ResetAggregate:
    case InstructionKind::CloseAggregate:
    case InstructionKind::EvaluateWindow:
      return true;
    default:
      return false;
  }
}

void MarkMergeTargets(const ProgramInput& input, std::span<std::uint64_t> merge_targets) {
  const std::size_t count = input.instructions.size();
  const auto mark = [&](std::size_t address) noexcept {
    if (address < count) {
      SetBit(merge_targets, address, true);
    }
  };
  mark(0U);
  for (std::size_t region = 0; region < PrivateRegionCount(input); ++region) {
    mark(PrivateRegionEntry(input, region).value());
  }
  for (const Instruction& inst : input.instructions) {
    switch (InstructionKindOf(inst)) {
      case InstructionKind::Jump:
        mark(InstructionGet<JumpInstruction>(inst).target.value());
        break;
      case InstructionKind::JumpIf:
        mark(InstructionGet<JumpIfInstruction>(inst).target.value());
        break;
      case InstructionKind::Once:
        mark(InstructionGet<OnceInstruction>(inst).already_seen_target.value());
        break;
      case InstructionKind::Rewind:
        mark(InstructionGet<RewindInstruction>(inst).empty_target.value());
        break;
      case InstructionKind::FilterVirtualCursor:
        mark(InstructionGet<FilterVirtualCursorInstruction>(inst).empty_target.value());
        break;
      case InstructionKind::Next:
        mark(InstructionGet<NextInstruction>(inst).next_target.value());
        break;
      case InstructionKind::Last:
        mark(InstructionGet<LastInstruction>(inst).empty_target.value());
        break;
      case InstructionKind::Previous:
        mark(InstructionGet<PreviousInstruction>(inst).previous_target.value());
        break;
      case InstructionKind::RewindRowIdList:
        mark(InstructionGet<RewindRowIdListInstruction>(inst).empty_target.value());
        break;
      case InstructionKind::NextRowIdList:
        mark(InstructionGet<NextRowIdListInstruction>(inst).next_target.value());
        break;
      case InstructionKind::RewindSorter:
        mark(InstructionGet<RewindSorterInstruction>(inst).empty_target.value());
        break;
      case InstructionKind::NextSorter:
        mark(InstructionGet<NextSorterInstruction>(inst).next_target.value());
        break;
      case InstructionKind::CheckTopN:
        mark(InstructionGet<CheckTopNInstruction>(inst).rejected_target.value());
        break;
      case InstructionKind::RewindTopN:
        mark(InstructionGet<RewindTopNInstruction>(inst).empty_target.value());
        break;
      case InstructionKind::NextTopN:
        mark(InstructionGet<NextTopNInstruction>(inst).next_target.value());
        break;
      case InstructionKind::RewindHashGroup:
        mark(InstructionGet<RewindHashGroupInstruction>(inst).empty_target.value());
        break;
      case InstructionKind::NextHashGroup:
        mark(InstructionGet<NextHashGroupInstruction>(inst).next_target.value());
        break;
      case InstructionKind::CheckHashJoin: {
        const auto& op = InstructionGet<CheckHashJoinInstruction>(inst);
        mark(op.ready_target.value());
        mark(op.empty_target.value());
        break;
      }
      case InstructionKind::ProbeHashJoin:
        mark(InstructionGet<ProbeHashJoinInstruction>(inst).missing_target.value());
        break;
      case InstructionKind::NextHashJoin:
        mark(InstructionGet<NextHashJoinInstruction>(inst).next_target.value());
        break;
      case InstructionKind::InsertRelation:
        mark(InstructionGet<InsertRelationInstruction>(inst).duplicate_target.value());
        break;
      case InstructionKind::ContainsRelation:
        mark(InstructionGet<ContainsRelationInstruction>(inst).found_target.value());
        break;
      case InstructionKind::RewindRelation:
        mark(InstructionGet<RewindRelationInstruction>(inst).empty_target.value());
        break;
      case InstructionKind::NextRelation:
        mark(InstructionGet<NextRelationInstruction>(inst).next_target.value());
        break;
      case InstructionKind::PopRelation:
        mark(InstructionGet<PopRelationInstruction>(inst).empty_target.value());
        break;
      case InstructionKind::CheckRelationLookup: {
        const auto& op = InstructionGet<CheckRelationLookupInstruction>(inst);
        mark(op.ready_target.value());
        mark(op.empty_target.value());
        break;
      }
      case InstructionKind::CheckRelationMembership:
        mark(InstructionGet<CheckRelationMembershipInstruction>(inst).ready_target.value());
        break;
      case InstructionKind::ProbeRelationMembership: {
        const auto& op = InstructionGet<ProbeRelationMembershipInstruction>(inst);
        mark(op.found_target.value());
        mark(op.missing_target.value());
        mark(op.null_target.value());
        break;
      }
      case InstructionKind::SeekRelationPrefix:
        mark(InstructionGet<SeekRelationPrefixInstruction>(inst).missing_target.value());
        break;
      case InstructionKind::NextRelationPrefix:
        mark(InstructionGet<NextRelationPrefixInstruction>(inst).next_target.value());
        break;
      case InstructionKind::SeekRowId:
        mark(InstructionGet<SeekRowIdInstruction>(inst).missing_target.value());
        break;
      case InstructionKind::SeekIndex:
        mark(InstructionGet<SeekIndexInstruction>(inst).missing_target.value());
        break;
      case InstructionKind::CheckIndexRange:
        mark(InstructionGet<CheckIndexRangeInstruction>(inst).end_target.value());
        break;
      case InstructionKind::DeleteCurrentTable:
        mark(InstructionGet<DeleteCurrentTableInstruction>(inst).exhausted_target.value());
        break;
      case InstructionKind::CheckRowIdExists:
        mark(InstructionGet<CheckRowIdExistsInstruction>(inst).not_found_target.value());
        break;
      case InstructionKind::FindUniqueIndexConflict:
        mark(InstructionGet<FindUniqueIndexConflictInstruction>(inst).no_conflict_target.value());
        break;
      case InstructionKind::ResumeCoroutine:
        mark(InstructionGet<ResumeCoroutineInstruction>(inst).exhausted_target.value());
        break;
      default:
        break;
    }
  }
}

}  // namespace

bool CoroutineContains(const ProgramInput& input,
                       std::span<const std::optional<std::uint32_t>> ownership, CoroutineId parent,
                       CoroutineId child) noexcept {
  if (ownership.empty()) {
    return parent == child;
  }
  const auto intervals = ownership.last(input.coroutines.size() * kCoroutineIntervalFields);
  const auto begins = intervals.first(input.coroutines.size());
  const auto ends = intervals.last(input.coroutines.size());
  const auto parent_begin = begins[parent.value()];
  const auto child_begin = begins[child.value()];
  const auto parent_end = ends[parent.value()];
  assert(parent_begin.has_value() && child_begin.has_value() && parent_end.has_value());
  return parent_begin.has_value() && child_begin.has_value() && parent_end.has_value() &&
         *parent_begin <= *child_begin && *child_begin < *parent_end;
}

std::optional<CoroutineId> ReferencedCoroutine(const Instruction& instruction) noexcept {
  if (const auto* operation = InstructionAs<InitCoroutineInstruction>(&instruction)) {
    return operation->coroutine;
  }
  if (const auto* operation = InstructionAs<ResumeCoroutineInstruction>(&instruction)) {
    return operation->coroutine;
  }
  if (const auto* operation = InstructionAs<YieldCoroutineInstruction>(&instruction)) {
    return operation->coroutine;
  }
  if (const auto* operation = InstructionAs<EndCoroutineInstruction>(&instruction)) {
    return operation->coroutine;
  }
  if (const auto* operation = InstructionAs<CancelCoroutineInstruction>(&instruction)) {
    return operation->coroutine;
  }
  return std::nullopt;
}

ProgramResult<SubroutineAnalysis> AnalyzeSubroutineGraph(const ProgramInput& input,
                                                         const ProgramLimits& limits,
                                                         std::size_t existing_analysis_words) {
  SubroutineAnalysis result;
  const std::size_t count = PrivateRegionCount(input);
  if (count == 0U) {
    return result;
  }
  const std::size_t register_words =
      CeilingDivide(static_cast<std::size_t>(input.register_count), kBitsPerWord);
  const bool has_read =
      std::ranges::any_of(
          input.subroutines,
          [](const SubroutineDescriptor& region) { return region.kind == SubroutineKind::Read; }) ||
      std::ranges::any_of(input.coroutines, [](const CoroutineDescriptor& region) {
        return region.kind == CoroutineKind::Read;
      });
  std::size_t resource_owner_count = 0;
  const bool needs_resource_ownership = has_read || !input.coroutines.empty();
  if (needs_resource_ownership) {
    for (const std::size_t size :
         {input.cursors.size(), input.write_cursors.size(), input.sorters.size(),
          input.top_ns.size(), input.hash_groups.size(), input.hash_joins.size(),
          input.relations.size(), input.aggregates.size()}) {
      if (!CheckedAdd(size, &resource_owner_count)) {
        return std::unexpected(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
      }
    }
  }
  const auto main = static_cast<std::uint32_t>(count);
  std::size_t summary_words = 0;
  std::size_t positioned_input_count = 0U;
  if (!CheckedAdd(input.cursors.size(), &positioned_input_count) ||
      !CheckedAdd(input.hash_joins.size(), &positioned_input_count)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }
  const std::size_t cursor_input_words =
      input.coroutines.empty() ? 0U : CeilingDivide(positioned_input_count, kBitsPerWord);
  std::size_t cursor_summary_words = 0;
  std::size_t effect_words = 0;
  const std::size_t coroutine_words = CeilingDivide(input.coroutines.size(), kBitsPerWord);
  std::size_t context_words = 0;
  std::size_t coroutine_ownership_count = 0;
  std::size_t bytes = 0;
  if (!input.coroutines.empty() && !CheckedMultiply(count + 1U, register_words, &effect_words)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }
  if (!CheckedMultiply(count + 1U, coroutine_words, &context_words)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }
  if (!input.coroutines.empty() &&
      (!CheckedMultiply(input.coroutines.size(), kCoroutineIntervalFields + 1U,
                        &coroutine_ownership_count) ||
       !CheckedAdd(resource_owner_count, &coroutine_ownership_count))) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }
  if (!CheckedMultiply(count, register_words, &summary_words) ||
      !CheckedMultiply(count, cursor_input_words, &cursor_summary_words) ||
      !AddArrayBytes<std::uint32_t>(input.instructions.size(), &bytes) ||
      !AddArrayBytes<std::uint32_t>(count + 1U, &bytes) ||
      !AddArrayBytes<SubroutineVisitState>(count + 1U, &bytes) ||
      !AddArrayBytes<std::size_t>(count + 1U, &bytes) ||
      !AddArrayBytes<SubroutineGraphFrame>(count + 1U, &bytes) ||
      !AddArrayBytes<std::uint64_t>(summary_words, &bytes) ||
      !AddArrayBytes<std::uint64_t>(summary_words, &bytes) ||
      !AddArrayBytes<std::uint64_t>(input.coroutines.empty() ? 0U : summary_words, &bytes) ||
      !AddArrayBytes<std::uint64_t>(cursor_summary_words, &bytes) ||
      !AddArrayBytes<std::uint64_t>(effect_words, &bytes) ||
      !AddArrayBytes<std::uint64_t>(effect_words, &bytes) ||
      !AddArrayBytes<std::optional<std::uint32_t>>(
          input.coroutines.empty() ? 0U : input.register_count, &bytes) ||
      !AddArrayBytes<std::optional<std::uint32_t>>(coroutine_ownership_count, &bytes) ||
      !AddArrayBytes<std::uint64_t>(context_words, &bytes) ||
      !AddArrayBytes<std::uint64_t>(CeilingDivide(input.coroutines.size(), kBitsPerWord), &bytes) ||
      !AddArrayBytes<std::optional<std::uint32_t>>(
          input.coroutines.empty() ? resource_owner_count : 0U, &bytes) ||
      !AddArrayBytes<std::uint64_t>(CeilingDivide(count, kBitsPerWord), &bytes)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }
  result.analysis_words = CeilingDivide(bytes, sizeof(std::uint64_t));
  if (result.analysis_words > limits.maximum_analysis_words - existing_analysis_words) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }
  result.owners.resize(input.instructions.size(), main);
  result.coroutine_ownership.resize(coroutine_ownership_count);
  for (std::size_t index = 0; index < count; ++index) {
    const InstructionAddress entry = PrivateRegionEntry(input, index);
    const InstructionAddress end = PrivateRegionEnd(input, index);
    const bool coroutine = IsCoroutineRegion(input, index);
    if (!coroutine && !IsValid(input.subroutines[index].kind)) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, entry.value(), index));
    }
    const auto invalid_region = coroutine ? ProgramErrorCode::InvalidCoroutineDescriptor
                                          : ProgramErrorCode::InvalidSubroutineDescriptor;
    if (entry.value() == 0U || entry >= end || end.value() > input.instructions.size()) {
      return std::unexpected(ErrorAt(invalid_region, entry.value(), index));
    }
    if (coroutine) {
      const auto& descriptor = input.coroutines[index - input.subroutines.size()];
      if (descriptor.kind != CoroutineKind::Value && descriptor.kind != CoroutineKind::Read) {
        return std::unexpected(ErrorAt(ProgramErrorCode::InvalidEnumValue, entry.value(), index));
      }
      if (descriptor.first_output.value() > input.register_count ||
          descriptor.output_count > input.register_count - descriptor.first_output.value()) {
        return std::unexpected(ErrorAt(invalid_region, entry.value(), index));
      }
    }
    for (std::size_t address = entry.value(); address < end.value(); ++address) {
      if (result.owners[address] != main) {
        return std::unexpected(ErrorAt(invalid_region, address, index));
      }
      result.owners[address] = static_cast<std::uint32_t>(index);
    }
  }
  for (std::size_t address = 0; address < input.instructions.size(); ++address) {
    const Instruction& instruction = input.instructions[address];
    const auto* returned = InstructionAs<ReturnSubroutineInstruction>(&instruction);
    const auto* called = InstructionAs<CallSubroutineInstruction>(&instruction);
    const std::uint32_t owner = result.owners[address];
    const auto coroutine = ReferencedCoroutine(instruction);
    const bool owner_is_coroutine = IsCoroutineRegion(input, owner);
    const bool owner_is_read =
        owner != main &&
        (owner_is_coroutine
             ? input.coroutines[owner - input.subroutines.size()].kind == CoroutineKind::Read
             : input.subroutines[owner].kind == SubroutineKind::Read);
    const bool producer_control = IsInstruction<YieldCoroutineInstruction>(instruction) ||
                                  IsInstruction<EndCoroutineInstruction>(instruction);
    if (coroutine.has_value()) {
      const std::size_t producer = input.subroutines.size() + coroutine->value();
      const bool caller_permitted = owner == main || owner_is_coroutine || owner_is_read;
      const bool indirect_read_coroutine =
          owner != main && !owner_is_read &&
          input.coroutines[coroutine->value()].kind == CoroutineKind::Read;
      if ((producer_control && owner != producer) ||
          (!producer_control && (!caller_permitted || indirect_read_coroutine))) {
        return std::unexpected(
            ErrorAt(ProgramErrorCode::InvalidCoroutineControl, address, coroutine->value()));
      }
      if (!producer_control) {
        auto& caller = result.coroutine_ownership[coroutine->value()];
        if (caller.has_value() && *caller != owner) {
          return std::unexpected(
              ErrorAt(ProgramErrorCode::InvalidCoroutineControl, address, coroutine->value()));
        }
        caller = owner;
      }
    }
    const bool permitted =
        owner == main || (coroutine.has_value() && !producer_control) ||
        (owner_is_coroutine
             ? producer_control || ((owner_is_read ? IsReadSubroutineInstruction(instruction)
                                                   : IsValueSubroutineInstruction(instruction)) &&
                                    returned == nullptr)
         : owner_is_read ? IsReadSubroutineInstruction(instruction)
                         : IsValueSubroutineInstruction(instruction));
    const bool indirect_read =
        owner != main && !owner_is_read && called != nullptr &&
        input.subroutines[called->subroutine.value()].kind == SubroutineKind::Read;
    if (!permitted || indirect_read ||
        (returned != nullptr && returned->subroutine.value() != result.owners[address])) {
      return std::unexpected(ErrorAt(ProgramErrorCode::InvalidSubroutineControl, address));
    }
  }
  if (needs_resource_ownership) {
    std::vector<std::optional<std::uint32_t>> ordinary_resource_owners(
        input.coroutines.empty() ? resource_owner_count : 0U);
    const auto resource_owners =
        input.coroutines.empty()
            ? std::span<std::optional<std::uint32_t>>{ordinary_resource_owners}
            : std::span<std::optional<std::uint32_t>>{result.coroutine_ownership}.subspan(
                  input.coroutines.size(), resource_owner_count);
    std::size_t offset = 0;
    const auto take = [&](std::size_t size) {
      const auto owners = resource_owners.subspan(offset, size);
      offset += size;
      return owners;
    };
    const InstructionOwnership ownership{
        .regions = result.owners,
        .cursors = take(input.cursors.size()),
        .write_cursors = take(input.write_cursors.size()),
        .sorters = take(input.sorters.size()),
        .top_ns = take(input.top_ns.size()),
        .hash_groups = take(input.hash_groups.size()),
        .hash_joins = take(input.hash_joins.size()),
        .relations = take(input.relations.size()),
        .aggregates = take(input.aggregates.size()),
    };
    if (auto checked = CheckInstructions(input, ownership); !checked) {
      return std::unexpected(checked.error());
    }
  }

  std::vector<SubroutineVisitState> colors(count + 1U);
  std::vector<std::size_t> depths(count + 1U);
  std::vector<SubroutineGraphFrame> stack;
  stack.reserve(count + 1U);
  result.order.reserve(count + 1U);
  stack.push_back(SubroutineGraphFrame{.scope = main, .next_instruction = 0});
  colors[main] = SubroutineVisitState::Active;
  while (!stack.empty()) {
    SubroutineGraphFrame& frame = stack.back();
    const std::size_t end = frame.scope == main ? input.instructions.size()
                                                : PrivateRegionEnd(input, frame.scope).value();
    if (frame.next_instruction == end) {
      const std::uint32_t completed = frame.scope;
      result.order.push_back(completed);
      colors[completed] = SubroutineVisitState::Complete;
      stack.pop_back();
      if (!stack.empty()) {
        depths[stack.back().scope] = std::max(depths[stack.back().scope], depths[completed] + 1U);
      }
      continue;
    }
    const std::size_t address = frame.next_instruction++;
    if (result.processed_edge_words >= limits.maximum_analysis_edge_words) {
      return std::unexpected(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, address));
    }
    ++result.processed_edge_words;
    if (result.owners[address] != frame.scope) {
      continue;
    }
    const auto called = PrivateCallTarget(input, input.instructions[address]);
    if (!called.has_value()) {
      continue;
    }
    const std::uint32_t target = *called;
    if (colors[target] == SubroutineVisitState::Active) {
      return std::unexpected(ErrorAt(ProgramErrorCode::RecursiveSubroutine, address, target));
    }
    if (colors[target] == SubroutineVisitState::Unvisited) {
      colors[target] = SubroutineVisitState::Active;
      stack.push_back(SubroutineGraphFrame{
          .scope = target,
          .next_instruction = PrivateRegionEntry(input, target).value(),
      });
    } else {
      depths[frame.scope] = std::max(depths[frame.scope], depths[target] + 1U);
    }
  }
  for (std::size_t index = 0; index < count; ++index) {
    if (colors[index] == SubroutineVisitState::Unvisited) {
      return std::unexpected(ErrorAt(ProgramErrorCode::UnreachableInstruction,
                                     PrivateRegionEntry(input, index).value()));
    }
  }
  result.maximum_depth = depths[main];
  const auto intervals = std::span<std::optional<std::uint32_t>>{result.coroutine_ownership}.last(
      input.coroutines.size() * kCoroutineIntervalFields);
  const auto begins = intervals.first(input.coroutines.size());
  const auto ends = intervals.last(input.coroutines.size());
  std::uint32_t ordinal = 0;
  for (std::size_t root = 0; root < input.coroutines.size(); ++root) {
    if (result.processed_edge_words >= limits.maximum_analysis_edge_words) {
      return std::unexpected(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded,
                                     input.coroutines[root].entry.value()));
    }
    ++result.processed_edge_words;
    const auto caller = result.coroutine_ownership[root];
    if (begins[root].has_value() || (caller.has_value() && IsCoroutineRegion(input, *caller))) {
      continue;
    }
    begins[root] = ordinal++;
    stack.push_back(SubroutineGraphFrame{
        .scope = static_cast<std::uint32_t>(input.subroutines.size() + root),
        .next_instruction = input.coroutines[root].entry.value(),
    });
    while (!stack.empty()) {
      SubroutineGraphFrame& frame = stack.back();
      if (result.processed_edge_words >= limits.maximum_analysis_edge_words) {
        return std::unexpected(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded,
                                       PrivateRegionEntry(input, frame.scope).value()));
      }
      ++result.processed_edge_words;
      const auto coroutine = frame.scope - input.subroutines.size();
      if (frame.next_instruction == input.coroutines[coroutine].end.value()) {
        ends[coroutine] = ordinal;
        stack.pop_back();
        continue;
      }
      const auto* resume =
          InstructionAs<ResumeCoroutineInstruction>(&input.instructions[frame.next_instruction++]);
      if (resume == nullptr || begins[resume->coroutine.value()].has_value()) {
        continue;
      }
      begins[resume->coroutine.value()] = ordinal++;
      stack.push_back(SubroutineGraphFrame{
          .scope = static_cast<std::uint32_t>(input.subroutines.size()) + resume->coroutine.value(),
          .next_instruction = input.coroutines[resume->coroutine.value()].entry.value(),
      });
    }
  }
  if (ordinal != input.coroutines.size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidCoroutineControl));
  }
  result.inputs.resize(summary_words);
  result.outputs.resize(summary_words);
  result.invalidations.resize(input.coroutines.empty() ? 0U : summary_words);
  result.positioned_cursor_inputs.resize(cursor_summary_words);
  result.returned.resize(CeilingDivide(count, kBitsPerWord));
  result.reads.resize(effect_words);
  result.writes.resize(effect_words);
  result.yielded.resize(CeilingDivide(input.coroutines.size(), kBitsPerWord));
  result.coroutine_contexts.resize(context_words);
  // Only ancestors common to every activation path may authorize private captures.
  std::ranges::fill(
      std::span<std::uint64_t>{result.coroutine_contexts}.first(count * coroutine_words),
      std::numeric_limits<std::uint64_t>::max());
  for (const std::uint32_t scope : result.order | std::views::reverse) {
    const std::size_t begin = scope == main ? 0U : PrivateRegionEntry(input, scope).value();
    const std::size_t end =
        scope == main ? input.instructions.size() : PrivateRegionEnd(input, scope).value();
    for (std::size_t address = begin; coroutine_words != 0U && address < end; ++address) {
      if (result.owners[address] != scope) {
        continue;
      }
      const auto called = PrivateCallTarget(input, input.instructions[address]);
      if (!called.has_value()) {
        continue;
      }
      for (std::size_t word = 0; word < coroutine_words; ++word) {
        if (result.processed_edge_words >= limits.maximum_analysis_edge_words) {
          return std::unexpected(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, address));
        }
        ++result.processed_edge_words;
        auto inherited =
            result.coroutine_contexts[static_cast<std::size_t>(scope) * coroutine_words + word];
        if (IsCoroutineRegion(input, *called)) {
          const std::size_t coroutine = *called - input.subroutines.size();
          if (word == coroutine / kBitsPerWord) {
            inherited |= std::uint64_t{1} << (coroutine % kBitsPerWord);
          }
        }
        result.coroutine_contexts[static_cast<std::size_t>(*called) * coroutine_words + word] &=
            inherited;
      }
    }
  }
  return result;
}

bool ProgramAnalyzer::Initialize() {
  instruction_count = input.instructions.size();
  register_words = CeilingDivide(static_cast<std::size_t>(input.register_count), kBitsPerWord);
  has_rowid_list =
      precomputed_has_rowid_list_.has_value()
          ? *precomputed_has_rowid_list_
          : std::ranges::any_of(input.instructions, [](const Instruction& instruction) {
              return IsInstruction<ClearRowIdListInstruction>(instruction) ||
                     IsInstruction<AppendRowIdListInstruction>(instruction) ||
                     IsInstruction<RewindRowIdListInstruction>(instruction) ||
                     IsInstruction<NextRowIdListInstruction>(instruction);
            });
  storage_cursor_count = input.cursors.size() + input.write_cursors.size();
  state_cursor_count = storage_cursor_count + (has_rowid_list ? 1U : 0U);
  rowid_list_state_index = storage_cursor_count;
  cursor_words = CeilingDivide(state_cursor_count, kCursorsPerWord);
  capability_count = input.sorters.size() + input.top_ns.size() + input.hash_groups.size() +
                     input.hash_joins.size() + input.relations.size() + input.aggregates.size();
  capability_word_offset = register_words + cursor_words;
  capability_words = CeilingDivide(capability_count, kCapabilitiesPerWord);
  top_n_base = input.sorters.size();
  hash_group_base = top_n_base + input.top_ns.size();
  hash_join_base = hash_group_base + input.hash_groups.size();
  relation_base = hash_join_base + input.hash_joins.size();
  aggregate_base = relation_base + input.relations.size();
  coroutine_word_offset = capability_word_offset + capability_words;
  coroutine_state_words = CeilingDivide(input.coroutines.size(), kCoroutinesPerWord);
  invalidation_offset = coroutine_word_offset + coroutine_state_words;
  invalidation_words = input.coroutines.empty() ? 0U : register_words;
  state_words = invalidation_offset;
  if (!CheckedAdd(invalidation_words, &state_words)) {
    return Fail(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }

  stored_state_words = 0;
  if (!CheckedMultiply(instruction_count, state_words, &stored_state_words)) {
    return Fail(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }
  bitset_words = CeilingDivide(instruction_count, kBitsPerWord);
  const bool has_relation_borrowers = std::ranges::any_of(
      input.cursors,
      [](const ReadCursorDescriptor& cursor) { return IsEphemeralCursor(cursor.storage); });
  std::size_t borrower_bytes = 0;
  if (!AddArrayBytes<std::optional<CursorId>>(has_relation_borrowers ? input.relations.size() : 0U,
                                              &borrower_bytes)) {
    return Fail(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }
  analysis_words = stored_state_words;
  if (!CheckedAdd(bitset_words, &analysis_words) || !CheckedAdd(bitset_words, &analysis_words) ||
      !CheckedAdd(bitset_words, &analysis_words) ||
      !CheckedAdd(CeilingDivide(instruction_count, 2), &analysis_words) ||
      !CheckedAdd(state_words, &analysis_words) ||
      !CheckedAdd(CeilingDivide(borrower_bytes, sizeof(std::uint64_t)), &analysis_words) ||
      analysis_words > limits.maximum_analysis_words) {
    return Fail(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }
  relation_borrowers.resize(has_relation_borrowers ? input.relations.size() : 0U);
  for (std::size_t index = 0; index < input.cursors.size(); ++index) {
    const ReadCursorDescriptor& cursor = input.cursors[index];
    if (!cursor.relation.has_value()) {
      continue;
    }
    std::optional<CursorId>& borrower = relation_borrowers[cursor.relation->value()];
    if (borrower.has_value()) {
      return Fail(
          ErrorAt(ProgramErrorCode::InvalidCursorDescriptor, ProgramError::kNoInstruction, index));
    }
    borrower = CursorId{static_cast<std::uint32_t>(index)};
  }
  if (PrivateRegionCount(input) != 0U) {
    auto analyzed_subroutines = AnalyzeSubroutineGraph(input, limits, analysis_words);
    if (!analyzed_subroutines) {
      return Fail(analyzed_subroutines.error());
    }
    subroutines = std::move(*analyzed_subroutines);
    analysis_words += subroutines.analysis_words;
  }

  main_scope = static_cast<std::uint32_t>(PrivateRegionCount(input));
  processed_edge_words = subroutines.processed_edge_words;
  return true;
}

bool ProgramAnalyzer::DiscoverInvocationCandidates() {
  const std::size_t once_words = CeilingDivide(input.once_site_count, kBitsPerWord);
  if (!input.coroutines.empty() && input.once_site_count != 0U) {
    for (std::size_t scope = 0; scope < input.subroutines.size(); ++scope) {
      if (!ChargeAnalysisWork()) {
        return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
      }
      const auto& region = input.subroutines[scope];
      const auto* once = InstructionAs<OnceInstruction>(&input.instructions[region.entry.value()]);
      const auto* returned =
          InstructionAs<ReturnSubroutineInstruction>(&input.instructions[region.end.value() - 1U]);
      if (once == nullptr || returned == nullptr || returned->subroutine.value() != scope ||
          once->already_seen_target.value() != region.end.value() - 1U) {
        continue;
      }
      bool eligible = true;
      for (std::size_t address = region.entry.value() + 1U; address + 1U < region.end.value();
           ++address) {
        if (!ChargeAnalysisWork()) {
          return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, address));
        }
        const auto& instruction = input.instructions[address];
        if (IsInstruction<CallSubroutineInstruction>(instruction) ||
            IsInstruction<MoveInstruction>(instruction) ||
            ReferencedCoroutine(instruction).has_value()) {
          eligible = false;
          break;
        }
      }
      if (!eligible) {
        continue;
      }
      if (invocation_candidates.empty()) {
        const std::size_t candidate_words = CeilingDivide(input.subroutines.size(), kBitsPerWord);
        std::size_t discovery_words = candidate_words;
        if (!CheckedAdd(once_words, &discovery_words) ||
            !CheckedAdd(once_words, &discovery_words) ||
            !CheckedAdd(discovery_words, &analysis_words) ||
            analysis_words > limits.maximum_analysis_words) {
          return Fail(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
        }
        invocation_candidates.resize(candidate_words);
      }
      SetBit(invocation_candidates, scope, true);
    }
  }
  if (!invocation_candidates.empty()) {
    std::vector<std::uint64_t> seen(once_words);
    std::vector<std::uint64_t> repeated(once_words);
    for (std::size_t address = 0; address < instruction_count; ++address) {
      if (!ChargeAnalysisWork()) {
        return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, address));
      }
      const auto* once = InstructionAs<OnceInstruction>(&input.instructions[address]);
      if (once == nullptr) {
        continue;
      }
      if (BitIsSet(seen, once->site.value())) {
        SetBit(repeated, once->site.value(), true);
      }
      SetBit(seen, once->site.value(), true);
    }
    for (std::size_t scope = 0; scope < input.subroutines.size(); ++scope) {
      if (!ChargeAnalysisWork()) {
        return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
      }
      if (BitIsSet(invocation_candidates, scope)) {
        const auto& once = InstructionGet<OnceInstruction>(
            input.instructions[input.subroutines[scope].entry.value()]);
        if (BitIsSet(repeated, once.site.value())) {
          SetBit(invocation_candidates, scope, false);
        }
      }
    }
  }
  return true;
}

bool ProgramAnalyzer::DiscoverEntryConstants() {
  if (!input.coroutines.empty() && instruction_count != 0U) {
    const auto* entry_jump = InstructionAs<JumpInstruction>(&input.instructions.front());
    bool inspect_constants = true;
    if (entry_jump != nullptr) {
      if (!ChargeAnalysisWork()) {
        return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, 0));
      }
      const std::size_t target = entry_jump->target.value();
      inspect_constants = target > 1U && target < instruction_count &&
                          subroutines.owners[0] == main_scope &&
                          subroutines.owners[1] == main_scope;
      if (inspect_constants) {
        entry_constants_begin = target;
      }
    }
    if (inspect_constants) {
      entry_constants_end = entry_constants_begin;
      while (entry_constants_end < instruction_count) {
        if (entry_jump != nullptr && !ChargeAnalysisWork()) {
          return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, entry_constants_end));
        }
        if (subroutines.owners[entry_constants_end] != main_scope ||
            !IsInstruction<LoadConstantInstruction>(input.instructions[entry_constants_end])) {
          break;
        }
        ++entry_constants_end;
      }
      if (entry_jump != nullptr) {
        const auto* continuation =
            entry_constants_end < instruction_count
                ? InstructionAs<JumpInstruction>(&input.instructions[entry_constants_end])
                : nullptr;
        if (entry_constants_end == entry_constants_begin || continuation == nullptr ||
            continuation->target.value() != 1U ||
            subroutines.owners[entry_constants_end] != main_scope) {
          entry_constants_begin = 0;
          entry_constants_end = 0;
        }
      }
    }
  }
  const std::size_t construction_words =
      entry_constants_begin == entry_constants_end ? 0U : register_words;
  if (!CheckedAdd(construction_words, &analysis_words) ||
      analysis_words > limits.maximum_analysis_words) {
    return Fail(MakeProgramError(ProgramErrorCode::AnalysisLimitExceeded));
  }
  const std::size_t total_flat_words =
      construction_words + stored_state_words + (bitset_words * 3U) + state_words;
  std::span<std::uint64_t> backing;
  if (total_flat_words <= kInlineStorageWords) {
    std::fill_n(inline_storage_.data(), total_flat_words, std::uint64_t{0});
    backing = std::span<std::uint64_t>{inline_storage_}.first(total_flat_words);
  } else {
    heap_storage_.assign(total_flat_words, 0U);
    backing = std::span<std::uint64_t>{heap_storage_};
  }
  std::size_t off = 0U;
  entry_initializers = backing.subspan(off, construction_words);
  off += construction_words;
  states = backing.subspan(off, stored_state_words);
  off += stored_state_words;
  reachable = backing.subspan(off, bitset_words);
  off += bitset_words;
  queued = backing.subspan(off, bitset_words);
  off += bitset_words;
  merge_targets = backing.subspan(off, bitset_words);
  off += bitset_words;
  scratch = backing.subspan(off, state_words);
  state = scratch;
  if (!precomputed_merge_targets_.empty() && precomputed_merge_targets_.size() == bitset_words) {
    std::copy_n(precomputed_merge_targets_.data(), bitset_words, merge_targets.data());
    if (instruction_count != 0U) {
      SetBit(merge_targets, 0U, true);
    }
    for (std::size_t region = 0; region < PrivateRegionCount(input); ++region) {
      const std::size_t addr = PrivateRegionEntry(input, region).value();
      if (addr < instruction_count) {
        SetBit(merge_targets, addr, true);
      }
    }
  } else {
    MarkMergeTargets(input, merge_targets);
  }
  if (instruction_count <= kInlineWorklistSize) {
    worklist = std::span<std::uint32_t>{inline_worklist_}.first(instruction_count);
  } else {
    heap_worklist_.resize(instruction_count);
    worklist = std::span<std::uint32_t>{heap_worklist_};
  }
  worklist_size = 0U;
  for (std::size_t index = entry_constants_begin; index < entry_constants_end; ++index) {
    if (!ChargeAnalysisWork()) {
      return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, index));
    }
    const auto& constant = InstructionGet<LoadConstantInstruction>(input.instructions[index]);
    SetBit(entry_initializers, constant.output.value(), true);
  }
  cursor_input_words =
      input.coroutines.empty()
          ? 0U
          : CeilingDivide(input.cursors.size() + input.hash_joins.size(), kBitsPerWord);
  active_scope = main_scope;
  has_private_regions = PrivateRegionCount(input) != 0U;
  scope_count = has_private_regions ? subroutines.order.size() : 1U;
  next_scope = 0;
  return true;
}

bool ProgramAnalyzer::VerifyCoroutineRegisterOwnership() {
  std::vector<std::optional<std::uint32_t>> coroutine_register_owners(
      input.coroutines.empty() ? 0U : input.register_count);
  if (!invocation_candidates.empty()) {
    for (std::size_t scope = 0; scope < input.subroutines.size(); ++scope) {
      if (!ChargeAnalysisWork()) {
        return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
      }
      if (!InvocationCandidate(scope)) {
        continue;
      }
      for (std::size_t word = 0; word < register_words; ++word) {
        if (!ChargeAnalysisWork()) {
          return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
        }
        auto written = subroutines.writes[scope * register_words + word];
        while (written != 0U) {
          if (!ChargeAnalysisWork()) {
            return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
          }
          const auto bit = static_cast<std::size_t>(std::countr_zero(written));
          const auto id = word * kBitsPerWord + bit;
          auto& owner = coroutine_register_owners[id];
          if (owner.has_value() && *owner != scope) {
            SetBit(invocation_candidates, scope, false);
            if (*owner != main_scope) {
              SetBit(invocation_candidates, *owner, false);
            }
            owner = main_scope;
          } else {
            owner = static_cast<std::uint32_t>(scope);
          }
          if (entry_reentry.has_value() && !entry_initializers.empty() &&
              BitIsSet(entry_initializers, id)) {
            SetBit(invocation_candidates, scope, false);
          }
          written &= written - 1U;
        }
      }
    }
    for (std::size_t scope = 0; scope <= PrivateRegionCount(input); ++scope) {
      if (!ChargeAnalysisWork()) {
        return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
      }
      for (std::size_t word = 0; word < register_words; ++word) {
        if (!ChargeAnalysisWork()) {
          return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
        }
        auto written = subroutines.writes[scope * register_words + word];
        while (written != 0U) {
          if (!ChargeAnalysisWork()) {
            return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
          }
          const auto bit = static_cast<std::size_t>(std::countr_zero(written));
          const auto owner = coroutine_register_owners[word * kBitsPerWord + bit];
          if (owner.has_value() && *owner != main_scope && *owner != scope) {
            SetBit(invocation_candidates, *owner, false);
          }
          written &= written - 1U;
        }
      }
    }
    for (const auto& coroutine : input.coroutines) {
      if (!ChargeAnalysisWork()) {
        return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
      }
      for (std::uint32_t offset = 0; offset < coroutine.output_count; ++offset) {
        if (!ChargeAnalysisWork()) {
          return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
        }
        const auto owner = coroutine_register_owners[coroutine.first_output.value() + offset];
        if (owner.has_value() && *owner != main_scope) {
          SetBit(invocation_candidates, *owner, false);
        }
      }
    }
    for (auto& owner : coroutine_register_owners) {
      if (!ChargeAnalysisWork()) {
        return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
      }
      owner.reset();
    }
    // Rebuild ordinary effects after failed candidates lose their provisional exemption.
    for (const auto scope : subroutines.order) {
      const std::size_t begin = scope == main_scope ? 0U : PrivateRegionEntry(input, scope).value();
      const std::size_t end =
          scope == main_scope ? instruction_count : PrivateRegionEnd(input, scope).value();
      for (std::size_t address = begin; address < end; ++address) {
        if (!ChargeAnalysisWork()) {
          return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, address));
        }
        if (subroutines.owners[address] != scope) {
          continue;
        }
        const auto* call = InstructionAs<CallSubroutineInstruction>(&input.instructions[address]);
        if (call == nullptr || InvocationCandidate(call->subroutine.value())) {
          continue;
        }
        for (std::size_t word = 0; word < register_words; ++word) {
          if (!ChargeAnalysisWork()) {
            return Fail(ErrorAt(ProgramErrorCode::AnalysisWorkLimitExceeded, address));
          }
          subroutines.writes[static_cast<std::size_t>(scope) * register_words + word] |=
              subroutines
                  .writes[static_cast<std::size_t>(call->subroutine.value()) * register_words +
                          word];
        }
      }
    }
    for (std::size_t scope = 0; scope < input.subroutines.size(); ++scope) {
      if (!ChargeAnalysisWork()) {
        return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
      }
      if (!InvocationCandidate(scope)) {
        continue;
      }
      for (std::size_t word = 0; word < register_words; ++word) {
        if (!ChargeAnalysisWork()) {
          return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
        }
        auto written = subroutines.writes[scope * register_words + word];
        while (written != 0U) {
          if (!ChargeAnalysisWork()) {
            return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
          }
          const auto bit = static_cast<std::size_t>(std::countr_zero(written));
          coroutine_register_owners[word * kBitsPerWord + bit] = static_cast<std::uint32_t>(scope);
          written &= written - 1U;
        }
      }
    }
  }
  std::optional<std::uint32_t> constructed_private_register;
  const auto low_bits = [](std::size_t count) noexcept {
    return count == kBitsPerWord ? std::numeric_limits<std::uint64_t>::max()
                                 : (std::uint64_t{1} << count) - 1U;
  };
  for (std::size_t coroutine = 0; coroutine < input.coroutines.size(); ++coroutine) {
    const auto& descriptor = input.coroutines[coroutine];
    const std::size_t producer = input.subroutines.size() + coroutine;
    const std::size_t output_begin = descriptor.first_output.value();
    const std::size_t output_end = output_begin + descriptor.output_count;
    for (std::size_t word = 0; word < register_words; ++word) {
      if (!ChargeAnalysisWork()) {
        return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
      }
      const std::size_t word_begin = word * kBitsPerWord;
      const std::size_t begin =
          output_begin <= word_begin ? 0U : std::min(output_begin - word_begin, kBitsPerWord);
      const std::size_t end =
          output_end <= word_begin ? 0U : std::min(output_end - word_begin, kBitsPerWord);
      auto owned =
          subroutines.writes[producer * register_words + word] | (low_bits(end) & ~low_bits(begin));
      while (owned != 0U) {
        if (!ChargeAnalysisWork()) {
          return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
        }
        const auto bit = static_cast<std::size_t>(std::countr_zero(owned));
        const auto id = word_begin + bit;
        if (!entry_initializers.empty() && BitIsSet(entry_initializers, id)) {
          if (id >= output_begin && id < output_end) {
            return Fail(
                ErrorAt(ProgramErrorCode::CoroutineRegisterConflict, descriptor.entry.value(), id));
          }
          constructed_private_register = static_cast<std::uint32_t>(id);
        }
        auto& owner = coroutine_register_owners[id];
        if (owner.has_value() && *owner != producer) {
          return Fail(ErrorAt(ProgramErrorCode::CoroutineRegisterConflict, descriptor.entry.value(),
                              word_begin + bit));
        }
        owner = static_cast<std::uint32_t>(producer);
        owned &= owned - 1U;
      }
    }
    if (constructed_private_register.has_value() && entry_reentry.has_value()) {
      return Fail(ErrorAt(ProgramErrorCode::CoroutineRegisterConflict, *entry_reentry,
                          *constructed_private_register));
    }
  }
  for (std::size_t scope = 0; !input.coroutines.empty() && scope <= PrivateRegionCount(input);
       ++scope) {
    for (std::size_t word = 0; word < register_words; ++word) {
      if (!ChargeAnalysisWork()) {
        return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
      }
      auto accessed = subroutines.reads[scope * register_words + word] |
                      subroutines.writes[scope * register_words + word];
      while (accessed != 0U) {
        if (!ChargeAnalysisWork()) {
          return Fail(MakeProgramError(ProgramErrorCode::AnalysisWorkLimitExceeded));
        }
        const auto bit = static_cast<std::size_t>(std::countr_zero(accessed));
        const auto id = word * kBitsPerWord + bit;
        const auto owner = coroutine_register_owners[id];
        if (owner.has_value() && *owner < input.subroutines.size()) {
          const bool written =
              (subroutines.writes[scope * register_words + word] & (std::uint64_t{1} << bit)) != 0U;
          if (*owner != scope && written) {
            return Fail(ErrorAt(ProgramErrorCode::CoroutineRegisterConflict,
                                PrivateRegionEntry(input, *owner).value(), id));
          }
          accessed &= accessed - 1U;
          continue;
        }
        const std::size_t coroutine_words = CeilingDivide(input.coroutines.size(), kBitsPerWord);
        const bool inherited_context =
            owner.has_value() &&
            BitIsSet(std::span<const std::uint64_t>{subroutines.coroutine_contexts}.subspan(
                         scope * coroutine_words, coroutine_words),
                     *owner - input.subroutines.size());
        const bool private_callee = !IsCoroutineRegion(input, scope) && inherited_context;
        if (owner.has_value() && *owner != scope && !private_callee) {
          const auto& descriptor = input.coroutines[*owner - input.subroutines.size()];
          const bool written =
              (subroutines.writes[scope * register_words + word] & (std::uint64_t{1} << bit)) != 0U;
          if (written || (!inherited_context &&
                          (id < descriptor.first_output.value() ||
                           id - descriptor.first_output.value() >= descriptor.output_count))) {
            return Fail(
                ErrorAt(ProgramErrorCode::CoroutineRegisterConflict, descriptor.entry.value(), id));
          }
        }
        accessed &= accessed - 1U;
      }
    }
  }
  return true;
}

ProgramResult<ProgramAnalysis> ProgramAnalyzer::Run() {
  if (!Initialize()) {
    return std::unexpected(error_);
  }
  if (!input.coroutines.empty() && input.once_site_count != 0U && !DiscoverInvocationCandidates()) {
    return std::unexpected(error_);
  }
  if (!DiscoverEntryConstants()) {
    return std::unexpected(error_);
  }
  if (!RunWorklist()) {
    return std::unexpected(error_);
  }
  if (reachable_count != instruction_count) {
    for (std::size_t index = 0; index < instruction_count; ++index) {
      if (!BitIsSet(reachable, index)) {
        return std::unexpected(ErrorAt(ProgramErrorCode::UnreachableInstruction, index));
      }
    }
  }
  if (!input.coroutines.empty() && !VerifyCoroutineRegisterOwnership()) {
    return std::unexpected(error_);
  }
  std::vector<std::optional<std::uint32_t>> retained_coroutine_ownership;
  const bool needs_cancellation_ownership =
      std::ranges::any_of(input.coroutines,
                          [](const CoroutineDescriptor& descriptor) {
                            return descriptor.kind == CoroutineKind::Read;
                          }) ||
      std::ranges::any_of(
          std::span<const std::optional<std::uint32_t>>{subroutines.coroutine_ownership}.first(
              input.coroutines.size()),
          [&](const auto owner) { return owner.has_value() && IsCoroutineRegion(input, *owner); });
  if (needs_cancellation_ownership) {
    retained_coroutine_ownership = std::move(subroutines.coroutine_ownership);
  }
  if (!AddArrayBytes<std::optional<std::uint32_t>>(retained_coroutine_ownership.size(),
                                                   &owned_bytes) ||
      owned_bytes > limits.maximum_owned_bytes) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  return ProgramAnalysis{
      .metrics =
          ProgramVerificationMetrics{
              .owned_bytes = owned_bytes,
              .analysis_words = analysis_words,
              .processed_edge_words = processed_edge_words,
              .reachable_instruction_count = reachable_count,
              .maximum_subroutine_depth = subroutines.maximum_depth,
          },
      .relation_borrowers = std::move(relation_borrowers),
      .coroutine_ownership = std::move(retained_coroutine_ownership),
  };
}

ProgramResult<ProgramAnalysis> AnalyzeProgram(
    const ProgramInput& input, const ProgramLimits& limits, std::size_t owned_bytes,
    std::span<const std::uint64_t> precomputed_merge_targets,
    std::optional<bool> precomputed_has_rowid_list) {
  return ProgramAnalyzer(input, limits, owned_bytes, precomputed_merge_targets,
                         precomputed_has_rowid_list)
      .Run();
}

}  // namespace modern_sqlite::bytecode_detail
