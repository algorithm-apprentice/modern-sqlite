#ifndef MODERN_SQLITE_SRC_BYTECODE_PROGRAM_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_BYTECODE_PROGRAM_INTERNAL_HPP_

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/bytecode/program.hpp"

namespace modern_sqlite::bytecode_detail {

inline constexpr std::size_t kUnboundLabel = std::numeric_limits<std::size_t>::max();
inline constexpr std::size_t kBitsPerWord = 64;
inline constexpr std::size_t kCursorsPerWord = 32;

template <typename T>
void ReserveBuilderAppend(std::vector<T>& values) {
  if (values.size() < values.capacity()) {
    return;
  }
  const std::size_t size = values.size();
  const std::size_t maximum = values.max_size();
  if (size == maximum) {
    throw std::length_error{"bytecode builder array is full"};
  }
  const std::size_t growth = std::min(std::max(size, std::size_t{1}), maximum - size);
  values.reserve(size + growth);
}

enum class CursorState : std::uint8_t {
  kClosed = 0,
  kUnpositioned = 1,
  kPositioned = 2,
  IndexAppend = 3,
};

enum class CapabilityState : std::uint8_t {
  kClosed = 0,
  kWriting = 1,
  kCandidatePending = 2,
  kPositioned = 3,
  kExhausted = 4,
  kLookupReady = 5,
  kLookupMaybeReady = 6,
  MembershipMaybeReady = 7,
};

enum class AggregateCapabilityState : std::uint8_t {
  kClosed = 0,
  kAccumulating = 1,
  kFinalized = 2,
};

[[nodiscard]] inline bool IsLookupReadinessState(CapabilityState state) noexcept {
  return state == CapabilityState::kWriting || state == CapabilityState::kLookupReady ||
         state == CapabilityState::kLookupMaybeReady;
}

[[nodiscard]] inline bool IsMembershipReadinessState(CapabilityState state) noexcept {
  return state == CapabilityState::kClosed || state == CapabilityState::kLookupReady ||
         state == CapabilityState::MembershipMaybeReady;
}

[[nodiscard]] inline constexpr ProgramError MakeProgramError(ProgramErrorCode code) noexcept {
  return ProgramError{.code = code};
}

[[nodiscard]] inline constexpr ProgramError ErrorAt(ProgramErrorCode code, std::size_t instruction,
                                                    std::uint64_t detail = 0) noexcept {
  return ProgramError{
      .code = code,
      .instruction = instruction,
      .detail = detail,
  };
}

[[nodiscard]] inline bool CheckedAdd(std::size_t value, std::size_t* total) noexcept {
  if (value > std::numeric_limits<std::size_t>::max() - *total) {
    return false;
  }
  *total += value;
  return true;
}

[[nodiscard]] inline bool CheckedMultiply(std::size_t left, std::size_t right,
                                          std::size_t* result) noexcept {
  if (left != 0 && right > std::numeric_limits<std::size_t>::max() / left) {
    return false;
  }
  *result = left * right;
  return true;
}

[[nodiscard]] inline constexpr std::size_t CeilingDivide(std::size_t value,
                                                         std::size_t divisor) noexcept {
  return (value / divisor) + static_cast<std::size_t>(value % divisor != 0);
}

template <typename T>
[[nodiscard]] inline bool AddArrayBytes(std::size_t count, std::size_t* total) noexcept {
  std::size_t bytes = 0;
  return CheckedMultiply(count, sizeof(T), &bytes) && CheckedAdd(bytes, total);
}

[[nodiscard]] inline constexpr bool IsEphemeralCursor(CursorStorageKind kind) noexcept {
  return kind == CursorStorageKind::kEphemeralIndex || kind == CursorStorageKind::kEphemeralTable;
}

[[nodiscard]] inline bool IsValid(SubroutineKind kind) noexcept {
  switch (kind) {
    case SubroutineKind::kValue:
    case SubroutineKind::kRead:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValidText(std::string_view text, bool allow_empty) noexcept {
  if ((!allow_empty && text.empty()) || text.find('\0') != std::string_view::npos) {
    return false;
  }
  return ValidateUtf8(Utf8View{text}).has_value();
}

enum class OwnedByteMeasure : std::uint8_t {
  kLogicalSize,
  kRetainedCapacity,
};

template <typename T>
[[nodiscard]] inline std::size_t ElementCount(const std::vector<T>& values,
                                              OwnedByteMeasure measure) noexcept {
  return measure == OwnedByteMeasure::kRetainedCapacity ? values.capacity() : values.size();
}

[[nodiscard]] inline std::size_t StringBytes(const std::string& value,
                                             OwnedByteMeasure measure) noexcept {
  return measure == OwnedByteMeasure::kRetainedCapacity ? value.capacity() : value.size();
}

[[nodiscard]] inline std::size_t DynamicValueBytes(const SqlValue& value,
                                                   OwnedByteMeasure measure) noexcept {
  if (measure == OwnedByteMeasure::kRetainedCapacity) {
    return value.owned_capacity_bytes();
  }
  if (const auto text = value.text_value(); text.has_value()) {
    return text->size_bytes();
  }
  if (const auto blob = value.blob_value(); blob.has_value()) {
    return blob->size();
  }
  return 0;
}

[[nodiscard]] inline bool IsValid(TypeAffinity affinity) noexcept {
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

[[nodiscard]] inline bool IsValid(TableRecordAffinityMode mode) noexcept {
  switch (mode) {
    case TableRecordAffinityMode::kApplyColumnAffinity:
    case TableRecordAffinityMode::kAffinityPreapplied:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(CastTarget target) noexcept {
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

[[nodiscard]] inline bool IsValid(SqlComparison comparison) noexcept {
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

[[nodiscard]] inline bool IsValid(CursorStorageKind kind) noexcept {
  switch (kind) {
    case CursorStorageKind::kRowIdTable:
    case CursorStorageKind::kIndex:
    case CursorStorageKind::kEphemeralIndex:
    case CursorStorageKind::kEphemeralTable:
    case CursorStorageKind::kVirtualTable:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(WriteCursorStorageKind kind) noexcept {
  switch (kind) {
    case WriteCursorStorageKind::kRowIdTable:
    case WriteCursorStorageKind::kIndex:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(ProgramStatementKind kind) noexcept {
  switch (kind) {
    case ProgramStatementKind::kSelect:
    case ProgramStatementKind::kInsert:
    case ProgramStatementKind::kUpdate:
    case ProgramStatementKind::kDelete:
    case ProgramStatementKind::kCreateTable:
    case ProgramStatementKind::kCreateIndex:
    case ProgramStatementKind::kSchemaDdl:
    case ProgramStatementKind::kAnalyze:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(Stat1ClearScope scope) noexcept {
  switch (scope) {
    case Stat1ClearScope::kDatabase:
    case Stat1ClearScope::kTable:
    case Stat1ClearScope::kIndex:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(Stat1IndexPolicy policy) noexcept {
  switch (policy) {
    case Stat1IndexPolicy::Ordinary:
    case Stat1IndexPolicy::UniqueNullable:
    case Stat1IndexPolicy::UniqueNotNull:
    case Stat1IndexPolicy::PrimaryWithoutRowid:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(ProgramTransactionAccess access) noexcept {
  switch (access) {
    case ProgramTransactionAccess::kRead:
    case ProgramTransactionAccess::kWrite:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(ProgramRollbackMode mode) noexcept {
  switch (mode) {
    case ProgramRollbackMode::kTransaction:
    case ProgramRollbackMode::kStatement:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(CursorFieldSourceKind kind) noexcept {
  switch (kind) {
    case CursorFieldSourceKind::kRecordField:
    case CursorFieldSourceKind::kRowId:
    case CursorFieldSourceKind::kNull:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(MissingFieldValueKind kind) noexcept {
  switch (kind) {
    case MissingFieldValueKind::kNull:
    case MissingFieldValueKind::kConstant:
    case MissingFieldValueKind::kUnsupported:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(BytecodeSortOrder order) noexcept {
  switch (order) {
    case BytecodeSortOrder::kAscending:
    case BytecodeSortOrder::kDescending:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(BytecodeNullPlacement placement) noexcept {
  switch (placement) {
    case BytecodeNullPlacement::kFirst:
    case BytecodeNullPlacement::kLast:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(RelationInsertMode mode) noexcept {
  switch (mode) {
    case RelationInsertMode::kKeepExisting:
    case RelationInsertMode::kReplaceExisting:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(RowIdSeekMode mode) noexcept {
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

[[nodiscard]] inline bool IsValid(IndexSeekMode mode) noexcept {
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

[[nodiscard]] inline bool IsValid(IndexRangeEndMode mode) noexcept {
  switch (mode) {
    case IndexRangeEndMode::kInclusive:
    case IndexRangeEndMode::kExclusive:
    case IndexRangeEndMode::kReverseInclusive:
    case IndexRangeEndMode::kReverseExclusive:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(UnaryOperation operation) noexcept {
  switch (operation) {
    case UnaryOperation::kNegate:
    case UnaryOperation::kBitwiseNot:
    case UnaryOperation::kLogicalNot:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(BinaryOperation operation) noexcept {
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

[[nodiscard]] inline bool IsValid(JumpCondition condition) noexcept {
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

[[nodiscard]] inline bool IsValid(BytecodeConflictAction action) noexcept {
  switch (action) {
    case BytecodeConflictAction::kAbort:
    case BytecodeConflictAction::kRollback:
    case BytecodeConflictAction::kFail:
    case BytecodeConflictAction::kIgnore:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(StrictColumnType type) noexcept {
  switch (type) {
    case StrictColumnType::kInt:
    case StrictColumnType::kReal:
    case StrictColumnType::kText:
    case StrictColumnType::kBlob:
    case StrictColumnType::kAny:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(CurrentTimeKind kind) noexcept {
  switch (kind) {
    case CurrentTimeKind::kDate:
    case CurrentTimeKind::kTime:
    case CurrentTimeKind::kTimestamp:
      return true;
  }
  return false;
}

struct InstructionOwnership {
  std::span<const std::uint32_t> regions;
  std::span<std::optional<std::uint32_t>> cursors;
  std::span<std::optional<std::uint32_t>> write_cursors;
  std::span<std::optional<std::uint32_t>> sorters;
  std::span<std::optional<std::uint32_t>> top_ns;
  std::span<std::optional<std::uint32_t>> relations;
  std::span<std::optional<std::uint32_t>> aggregates;
};

enum class CursorOperandAccess : std::uint8_t {
  Exclusive,
  ReadOnly,
};

[[nodiscard]] inline bool BitIsSet(std::span<const std::uint64_t> words, std::size_t bit) noexcept {
  return (words[bit / kBitsPerWord] & (std::uint64_t{1} << (bit % kBitsPerWord))) != 0;
}

inline void SetBit(std::span<std::uint64_t> words, std::size_t bit, bool value) noexcept {
  const std::uint64_t mask = std::uint64_t{1} << (bit % kBitsPerWord);
  if (value) {
    words[bit / kBitsPerWord] |= mask;
  } else {
    words[bit / kBitsPerWord] &= ~mask;
  }
}

[[nodiscard]] inline CursorState GetCursorState(std::span<const std::uint64_t> state,
                                                std::size_t register_words,
                                                std::size_t index) noexcept {
  const std::size_t shift = (index % kCursorsPerWord) * 2;
  const std::uint64_t word = state[register_words + (index / kCursorsPerWord)];
  return static_cast<CursorState>((word >> shift) & 0x3U);
}

inline void SetCursorState(std::span<std::uint64_t> state, std::size_t register_words,
                           CursorId cursor, CursorState value) noexcept {
  const std::size_t index = cursor.value();
  const std::size_t shift = (index % kCursorsPerWord) * 2;
  const std::size_t word_index = register_words + (index / kCursorsPerWord);
  const std::uint64_t mask = std::uint64_t{0x3} << shift;
  state[word_index] = (state[word_index] & ~mask) | (static_cast<std::uint64_t>(value) << shift);
}

inline void SetCursorState(std::span<std::uint64_t> state, std::size_t register_words,
                           std::size_t index, CursorState value) noexcept {
  const std::size_t shift = (index % kCursorsPerWord) * 2;
  const std::size_t word_index = register_words + (index / kCursorsPerWord);
  const std::uint64_t mask = std::uint64_t{0x3} << shift;
  state[word_index] = (state[word_index] & ~mask) | (static_cast<std::uint64_t>(value) << shift);
}

struct SubroutineAnalysis {
  std::vector<std::uint32_t> owners;
  std::vector<std::uint32_t> order;
  std::vector<std::uint64_t> inputs;
  std::vector<std::uint64_t> outputs;
  std::vector<std::uint64_t> invalidations;
  std::vector<std::uint64_t> positioned_cursor_inputs;
  std::vector<std::uint64_t> returned;
  std::vector<std::uint64_t> reads;
  std::vector<std::uint64_t> writes;
  std::vector<std::uint64_t> yielded;
  std::vector<std::optional<std::uint32_t>> coroutine_ownership;
  std::vector<std::uint64_t> coroutine_contexts;
  std::size_t analysis_words = 0;
  std::size_t processed_edge_words = 0;
  std::size_t maximum_depth = 0;
};

[[nodiscard]] inline std::size_t PrivateRegionCount(const ProgramInput& input) noexcept {
  return input.subroutines.size() + input.coroutines.size();
}

[[nodiscard]] inline bool IsCoroutineRegion(const ProgramInput& input,
                                            std::size_t region) noexcept {
  return region >= input.subroutines.size() && region < PrivateRegionCount(input);
}

[[nodiscard]] inline InstructionAddress PrivateRegionEntry(const ProgramInput& input,
                                                           std::size_t region) noexcept {
  return region < input.subroutines.size()
             ? input.subroutines[region].entry
             : input.coroutines[region - input.subroutines.size()].entry;
}

[[nodiscard]] inline InstructionAddress PrivateRegionEnd(const ProgramInput& input,
                                                         std::size_t region) noexcept {
  return region < input.subroutines.size()
             ? input.subroutines[region].end
             : input.coroutines[region - input.subroutines.size()].end;
}

inline constexpr std::size_t kCoroutineIntervalFields = 2U;

struct ProgramAnalysis {
  ProgramVerificationMetrics metrics;
  std::vector<std::optional<CursorId>> relation_borrowers;
  std::vector<std::optional<std::uint32_t>> coroutine_ownership;
};

inline constexpr std::uint64_t kCoroutineNotInitialized = 1U;
inline constexpr std::uint64_t kCoroutineLive = 2U;
inline constexpr std::uint64_t kCoroutineEnded = 4U;

[[nodiscard]] ProgramResult<std::size_t> ComputeOwnedBytes(const ProgramInput& input,
                                                           const ProgramLimits& limits,
                                                           OwnedByteMeasure measure);
void NormalizeRequiresDatabaseSnapshot(ProgramInput& input) noexcept;
[[nodiscard]] ProgramInput CloneProgramInput(const ProgramInput& input);
[[nodiscard]] ProgramResult<void> CheckCounts(const ProgramInput& input,
                                              const ProgramLimits& limits);
[[nodiscard]] ProgramResult<void> CheckExecutionMetadata(const ProgramInput& input);
[[nodiscard]] ProgramResult<void> CheckDescriptors(const ProgramInput& input);
[[nodiscard]] ProgramResult<void> CheckTextAndMetadata(const ProgramInput& input);
[[nodiscard]] ProgramResult<void> CheckInstructions(
    const ProgramInput& input, std::optional<InstructionOwnership> ownership = std::nullopt);

[[nodiscard]] bool CoroutineContains(const ProgramInput& input,
                                     std::span<const std::optional<std::uint32_t>> ownership,
                                     CoroutineId parent, CoroutineId child) noexcept;
[[nodiscard]] std::optional<CoroutineId> ReferencedCoroutine(
    const Instruction& instruction) noexcept;
[[nodiscard]] ProgramResult<SubroutineAnalysis> AnalyzeSubroutineGraph(
    const ProgramInput& input, const ProgramLimits& limits, std::size_t existing_analysis_words);
[[nodiscard]] ProgramResult<ProgramAnalysis> AnalyzeProgram(const ProgramInput& input,
                                                            const ProgramLimits& limits,
                                                            std::size_t owned_bytes);

class ProgramAnalyzer final {
 public:
  ProgramAnalyzer(const ProgramInput& input_program, const ProgramLimits& program_limits,
                  std::size_t initial_owned_bytes) noexcept
      : input(input_program), limits(program_limits), owned_bytes(initial_owned_bytes) {}

  [[nodiscard]] ProgramResult<ProgramAnalysis> Run();

 private:
  [[nodiscard]] ProgramResult<void> Initialize();
  [[nodiscard]] ProgramResult<void> DiscoverInvocationCandidates();
  [[nodiscard]] ProgramResult<void> DiscoverEntryConstants();
  [[nodiscard]] ProgramResult<void> RunWorklist();
  [[nodiscard]] ProgramResult<void> StepInstruction();
  [[nodiscard]] ProgramResult<void> VerifyCoroutineRegisterOwnership();

  [[nodiscard]] bool ChargeAnalysisWork() noexcept;
  [[nodiscard]] bool InvocationCandidate(std::size_t scope) const noexcept;
  [[nodiscard]] bool IsEntryConstant(std::size_t instruction) const noexcept;
  [[nodiscard]] std::span<std::uint64_t> StateAt(std::size_t instruction) noexcept;
  [[nodiscard]] std::span<const std::uint64_t> ConstStateAt(std::size_t instruction) const noexcept;
  [[nodiscard]] ProgramResult<void> MergeState(std::size_t target,
                                               std::span<const std::uint64_t> incoming,
                                               bool from_fallthrough = false,
                                               bool from_entry_jump = false);
  [[nodiscard]] ProgramResult<void> EnterScope();

  [[nodiscard]] ProgramResult<void> RequireInitialized(RegisterId id, bool record_read = true);
  [[nodiscard]] ProgramResult<void> RequireRange(RegisterId first, std::uint32_t count);
  [[nodiscard]] ProgramResult<void> RequireStoppedCoroutines() const;
  [[nodiscard]] ProgramResult<void> RequirePrivateResources(bool closing) const;
  void SetRegisterDefined(RegisterId id, bool defined) noexcept;
  void InitializeRegister(RegisterId id) noexcept;
  [[nodiscard]] CursorState CursorStateOf(CursorId cursor) const noexcept;
  void SetCursorStateOf(CursorId cursor, CursorState value) noexcept;
  [[nodiscard]] std::size_t WriteCursorIndex(WriteCursorId cursor) const noexcept;
  [[nodiscard]] CursorState WriteCursorStateOf(WriteCursorId cursor) const noexcept;
  void SetWriteCursorStateOf(WriteCursorId cursor, CursorState value) noexcept;
  [[nodiscard]] CursorState RowIdListState() const noexcept;
  void SetRowIdListState(CursorState value) noexcept;
  [[nodiscard]] CapabilityState SorterState(SorterId sorter) const noexcept;
  void SetSorterState(SorterId sorter, CapabilityState value) noexcept;
  [[nodiscard]] CapabilityState TopNState(TopNId top_n) const noexcept;
  void SetTopNState(TopNId top_n, CapabilityState value) noexcept;
  [[nodiscard]] CapabilityState RelationState(RelationId relation) const noexcept;
  void SetRelationState(RelationId relation, CapabilityState value) noexcept;
  [[nodiscard]] AggregateCapabilityState AggregateState(AggregateId aggregate) const noexcept;
  void SetAggregateState(AggregateId aggregate, AggregateCapabilityState value) noexcept;
  [[nodiscard]] ProgramResult<void> Fallthrough();
  [[nodiscard]] ProgramResult<void> RequireOpen(CursorId cursor) const;
  [[nodiscard]] ProgramResult<void> RequirePositioned(CursorId cursor);
  [[nodiscard]] ProgramResult<void> RequireCursorInputs(std::size_t producer);
  [[nodiscard]] ProgramResult<void> RequireWriteOpen(WriteCursorId cursor) const;
  [[nodiscard]] ProgramResult<void> RequireRowIdListOpen() const;
  [[nodiscard]] ProgramResult<void> RequireRowIdListPositioned() const;
  [[nodiscard]] ProgramResult<void> RequireSorterOpen(SorterId sorter) const;
  [[nodiscard]] ProgramResult<void> RequireSorterWriting(SorterId sorter) const;
  [[nodiscard]] ProgramResult<void> RequireSorterPositioned(SorterId sorter) const;
  [[nodiscard]] ProgramResult<void> RequireTopNOpen(TopNId top_n) const;
  [[nodiscard]] ProgramResult<void> RequireTopNWriting(TopNId top_n) const;
  [[nodiscard]] ProgramResult<void> RequireTopNPositioned(TopNId top_n) const;
  [[nodiscard]] ProgramResult<void> RequireRelationOpen(RelationId relation) const;
  [[nodiscard]] ProgramResult<void> RequireRelationWriting(RelationId relation) const;
  [[nodiscard]] ProgramResult<void> RequireRelationPositioned(RelationId relation) const;
  [[nodiscard]] ProgramResult<void> RequireRelationLookupReady(RelationId relation) const;
  [[nodiscard]] ProgramResult<void> RequireRelationBorrower(RelationId relation, bool closed) const;
  [[nodiscard]] ProgramResult<void> RequireAggregateOpen(AggregateId aggregate) const;
  [[nodiscard]] ProgramResult<void> RequireAggregateAccumulating(AggregateId aggregate) const;
  [[nodiscard]] ProgramResult<void> RequireAggregateFinalized(AggregateId aggregate) const;

  template <typename Operation>
  [[nodiscard]] ProgramResult<void> TransferSorterOrTopN(const Operation& operation);
  template <typename Operation>
  [[nodiscard]] ProgramResult<void> TransferRelationOrAggregate(const Operation& operation);
  template <typename Operation>
  [[nodiscard]] ProgramResult<void> TransferCursorOp(const Operation& operation);
  template <typename Operation>
  [[nodiscard]] ProgramResult<void> TransferMutationOrSchemaOp(const Operation& operation);
  template <typename Operation>
  [[nodiscard]] ProgramResult<void> TransferValueOrControlOp(const Operation& operation);

  const ProgramInput& input;
  const ProgramLimits& limits;
  std::size_t owned_bytes = 0;

  std::size_t instruction_count = 0;
  std::size_t register_words = 0;
  bool has_rowid_list = false;
  std::size_t storage_cursor_count = 0;
  std::size_t state_cursor_count = 0;
  std::size_t rowid_list_state_index = 0;
  std::size_t cursor_words = 0;
  std::size_t capability_count = 0;
  std::size_t capability_offset = 0;
  std::size_t top_n_offset = 0;
  std::size_t relation_offset = 0;
  std::size_t aggregate_offset = 0;
  std::size_t coroutine_offset = 0;
  std::size_t invalidation_offset = 0;
  std::size_t invalidation_words = 0;
  std::size_t state_words = 0;
  std::size_t stored_state_words = 0;
  std::size_t bitset_words = 0;
  std::size_t analysis_words = 0;
  std::size_t processed_edge_words = 0;
  std::uint32_t main_scope = 0;
  std::size_t entry_constants_begin = 0;
  std::size_t entry_constants_end = 0;
  std::size_t reachable_count = 0;
  std::size_t cursor_input_words = 0;
  std::uint32_t active_scope = 0;
  bool has_private_regions = false;
  std::size_t scope_count = 0;
  std::size_t next_scope = 0;
  std::size_t instruction_index = 0;

  std::vector<std::optional<CursorId>> relation_borrowers;
  SubroutineAnalysis subroutines;
  std::vector<std::uint64_t> invocation_candidates;
  std::vector<std::uint64_t> entry_initializers;
  std::optional<std::size_t> entry_reentry;
  std::vector<std::uint64_t> states;
  std::vector<std::uint64_t> reachable;
  std::vector<std::uint64_t> queued;
  std::vector<std::uint32_t> worklist;
  std::vector<std::uint64_t> scratch;
  std::span<std::uint64_t> state;
};

}  // namespace modern_sqlite::bytecode_detail

#endif  // MODERN_SQLITE_SRC_BYTECODE_PROGRAM_INTERNAL_HPP_
