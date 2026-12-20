#ifndef MODERN_SQLITE_SRC_BYTECODE_PROGRAM_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_BYTECODE_PROGRAM_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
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
inline constexpr std::size_t kCapabilitiesPerWord = 16;
inline constexpr std::size_t kCoroutinesPerWord = 16;
static_assert(kCapabilitiesPerWord == 16U && kCoroutinesPerWord == 16U,
              "packed nibble helpers assume 4 bits (16 entries) per 64-bit word");

template <typename Container>
void ReserveBuilderAppend(Container& values) {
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
  Closed = 0,
  Unpositioned = 1,
  Positioned = 2,
  IndexAppend = 3,
};

enum class CapabilityState : std::uint8_t {
  Closed = 0,
  Writing = 1,
  CandidatePending = 2,
  Positioned = 3,
  Exhausted = 4,
  LookupReady = 5,
  LookupMaybeReady = 6,
  MembershipMaybeReady = 7,
};

enum class AggregateCapabilityState : std::uint8_t {
  Closed = 0,
  Accumulating = 1,
  Finalized = 2,
};

[[nodiscard]] inline bool IsLookupReadinessState(CapabilityState state) noexcept {
  return state == CapabilityState::Writing || state == CapabilityState::LookupReady ||
         state == CapabilityState::LookupMaybeReady;
}

[[nodiscard]] inline bool IsMembershipReadinessState(CapabilityState state) noexcept {
  return state == CapabilityState::Closed || state == CapabilityState::LookupReady ||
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
  return kind == CursorStorageKind::EphemeralIndex || kind == CursorStorageKind::EphemeralTable;
}

[[nodiscard]] inline bool IsValid(SubroutineKind kind) noexcept {
  switch (kind) {
    case SubroutineKind::Value:
    case SubroutineKind::Read:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValidText(std::string_view text, bool allow_empty) noexcept {
  const std::size_t n = text.size();
  if (!allow_empty && n == 0U) {
    return false;
  }
  const char* const p = text.data();
  std::size_t i = 0U;
  while (i + 8U <= n) {
    std::uint64_t w = 0ULL;
    std::memcpy(&w, p + i, sizeof(w));
    if ((((w - 0x0101010101010101ULL) | w) & 0x8080808080808080ULL) != 0ULL) [[unlikely]] {
      break;
    }
    i += 8U;
  }
  for (; i < n; ++i) {
    const auto c = static_cast<unsigned char>(p[i]);
    if (static_cast<unsigned char>(c - 1U) >= 0x7FU) [[unlikely]] {
      if (c == 0U) {
        return false;
      }
      return text.find('\0', i) == std::string_view::npos &&
             ValidateUtf8(Utf8View{text}).has_value();
    }
  }
  return true;
}

enum class OwnedByteMeasure : std::uint8_t {
  LogicalSize,
  RetainedCapacity,
};

template <typename T>
[[nodiscard]] inline std::size_t ElementCount(const std::vector<T>& values,
                                              OwnedByteMeasure measure) noexcept {
  return measure == OwnedByteMeasure::RetainedCapacity ? values.capacity() : values.size();
}

[[nodiscard]] inline std::size_t StringBytes(const std::string& value,
                                             OwnedByteMeasure measure) noexcept {
  return measure == OwnedByteMeasure::RetainedCapacity ? value.capacity() : value.size();
}

[[nodiscard]] inline std::size_t DynamicValueBytes(const SqlValue& value,
                                                   OwnedByteMeasure measure) noexcept {
  if (measure == OwnedByteMeasure::RetainedCapacity) {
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
    case TypeAffinity::None:
    case TypeAffinity::Blob:
    case TypeAffinity::Text:
    case TypeAffinity::Numeric:
    case TypeAffinity::Integer:
    case TypeAffinity::Real:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(TableRecordAffinityMode mode) noexcept {
  switch (mode) {
    case TableRecordAffinityMode::ApplyColumnAffinity:
    case TableRecordAffinityMode::AffinityPreapplied:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(CastTarget target) noexcept {
  switch (target) {
    case CastTarget::Integer:
    case CastTarget::Real:
    case CastTarget::Numeric:
    case CastTarget::Text:
    case CastTarget::Blob:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(SqlComparison comparison) noexcept {
  switch (comparison) {
    case SqlComparison::Equal:
    case SqlComparison::NotEqual:
    case SqlComparison::Less:
    case SqlComparison::LessEqual:
    case SqlComparison::Greater:
    case SqlComparison::GreaterEqual:
    case SqlComparison::Is:
    case SqlComparison::IsNot:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(CursorStorageKind kind) noexcept {
  switch (kind) {
    case CursorStorageKind::RowIdTable:
    case CursorStorageKind::Index:
    case CursorStorageKind::EphemeralIndex:
    case CursorStorageKind::EphemeralTable:
    case CursorStorageKind::VirtualTable:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(WriteCursorStorageKind kind) noexcept {
  switch (kind) {
    case WriteCursorStorageKind::RowIdTable:
    case WriteCursorStorageKind::Index:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(ProgramStatementKind kind) noexcept {
  switch (kind) {
    case ProgramStatementKind::Select:
    case ProgramStatementKind::Insert:
    case ProgramStatementKind::Update:
    case ProgramStatementKind::Delete:
    case ProgramStatementKind::CreateTable:
    case ProgramStatementKind::CreateIndex:
    case ProgramStatementKind::SchemaDdl:
    case ProgramStatementKind::Analyze:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(Stat1ClearScope scope) noexcept {
  switch (scope) {
    case Stat1ClearScope::Database:
    case Stat1ClearScope::Table:
    case Stat1ClearScope::Index:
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
    case ProgramTransactionAccess::Read:
    case ProgramTransactionAccess::Write:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(ProgramRollbackMode mode) noexcept {
  switch (mode) {
    case ProgramRollbackMode::TransactionScope:
    case ProgramRollbackMode::StatementScope:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(CursorFieldSourceKind kind) noexcept {
  switch (kind) {
    case CursorFieldSourceKind::RecordField:
    case CursorFieldSourceKind::RowId:
    case CursorFieldSourceKind::Null:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(MissingFieldValueKind kind) noexcept {
  switch (kind) {
    case MissingFieldValueKind::Null:
    case MissingFieldValueKind::Constant:
    case MissingFieldValueKind::Unsupported:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(BytecodeSortOrder order) noexcept {
  switch (order) {
    case BytecodeSortOrder::Ascending:
    case BytecodeSortOrder::Descending:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(BytecodeNullPlacement placement) noexcept {
  switch (placement) {
    case BytecodeNullPlacement::First:
    case BytecodeNullPlacement::Last:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(RelationInsertMode mode) noexcept {
  switch (mode) {
    case RelationInsertMode::KeepExisting:
    case RelationInsertMode::ReplaceExisting:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(RowIdSeekMode mode) noexcept {
  switch (mode) {
    case RowIdSeekMode::Equal:
    case RowIdSeekMode::GreaterOrEqual:
    case RowIdSeekMode::Greater:
    case RowIdSeekMode::LessOrEqual:
    case RowIdSeekMode::Less:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(IndexSeekMode mode) noexcept {
  switch (mode) {
    case IndexSeekMode::Equal:
    case IndexSeekMode::GreaterOrEqual:
    case IndexSeekMode::Greater:
    case IndexSeekMode::LessOrEqual:
    case IndexSeekMode::Less:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(IndexRangeEndMode mode) noexcept {
  switch (mode) {
    case IndexRangeEndMode::Inclusive:
    case IndexRangeEndMode::Exclusive:
    case IndexRangeEndMode::ReverseInclusive:
    case IndexRangeEndMode::ReverseExclusive:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(UnaryOperation operation) noexcept {
  switch (operation) {
    case UnaryOperation::Negate:
    case UnaryOperation::BitwiseNot:
    case UnaryOperation::LogicalNot:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(BinaryOperation operation) noexcept {
  switch (operation) {
    case BinaryOperation::Add:
    case BinaryOperation::Subtract:
    case BinaryOperation::Multiply:
    case BinaryOperation::Divide:
    case BinaryOperation::Remainder:
    case BinaryOperation::Concatenate:
    case BinaryOperation::BitwiseAnd:
    case BinaryOperation::BitwiseOr:
    case BinaryOperation::ShiftLeft:
    case BinaryOperation::ShiftRight:
    case BinaryOperation::LogicalAnd:
    case BinaryOperation::LogicalOr:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(JumpCondition condition) noexcept {
  switch (condition) {
    case JumpCondition::IfTrue:
    case JumpCondition::IfFalse:
    case JumpCondition::IfTrueOrNull:
    case JumpCondition::IfFalseOrNull:
    case JumpCondition::IfNull:
    case JumpCondition::IfNotNull:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(BytecodeConflictAction action) noexcept {
  switch (action) {
    case BytecodeConflictAction::Abort:
    case BytecodeConflictAction::Rollback:
    case BytecodeConflictAction::Fail:
    case BytecodeConflictAction::Ignore:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(StrictColumnType type) noexcept {
  switch (type) {
    case StrictColumnType::Int:
    case StrictColumnType::Real:
    case StrictColumnType::Text:
    case StrictColumnType::Blob:
    case StrictColumnType::Any:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(CurrentTimeKind kind) noexcept {
  switch (kind) {
    case CurrentTimeKind::Date:
    case CurrentTimeKind::Time:
    case CurrentTimeKind::Timestamp:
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
  std::span<std::optional<std::uint32_t>> hash_groups;
  std::span<std::optional<std::uint32_t>> hash_joins;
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

[[nodiscard]] inline std::uint64_t GetPackedNibble(std::span<const std::uint64_t> state,
                                                   std::size_t word_offset,
                                                   std::size_t index) noexcept {
  const std::size_t shift = (index % kCapabilitiesPerWord) * 4U;
  return (state[word_offset + (index / kCapabilitiesPerWord)] >> shift) & 0xFU;
}

inline void SetPackedNibble(std::span<std::uint64_t> state, std::size_t word_offset,
                            std::size_t index, std::uint64_t value) noexcept {
  const std::size_t shift = (index % kCapabilitiesPerWord) * 4U;
  const std::size_t word_index = word_offset + (index / kCapabilitiesPerWord);
  const std::uint64_t mask = std::uint64_t{0xFU} << shift;
  state[word_index] = (state[word_index] & ~mask) | ((value & 0xFU) << shift);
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
  ProgramExecutionSummary execution_summary{};
  std::vector<std::optional<CursorId>> relation_borrowers;
  std::vector<std::optional<std::uint32_t>> coroutine_ownership;
};

inline constexpr std::uint64_t kCoroutineNotInitialized = 1U;
inline constexpr std::uint64_t kCoroutineLive = 2U;
inline constexpr std::uint64_t kCoroutineEnded = 4U;

template <typename T>
inline constexpr bool kIsBaseSorterOrTopNOp =
    std::is_same_v<T, BuildHashJoinInstruction> || std::is_same_v<T, CheckHashJoinInstruction> ||
    std::is_same_v<T, CheckTopNInstruction> || std::is_same_v<T, CloseHashGroupInstruction> ||
    std::is_same_v<T, CloseHashJoinInstruction> || std::is_same_v<T, CloseSorterInstruction> ||
    std::is_same_v<T, CloseTopNInstruction> || std::is_same_v<T, InsertEncodedSorterInstruction> ||
    std::is_same_v<T, InsertEncodedTopNInstruction> || std::is_same_v<T, InsertSorterInstruction> ||
    std::is_same_v<T, InsertTopNInstruction> || std::is_same_v<T, NextHashGroupInstruction> ||
    std::is_same_v<T, NextHashJoinInstruction> || std::is_same_v<T, NextSorterInstruction> ||
    std::is_same_v<T, NextTopNInstruction> || std::is_same_v<T, NullHashJoinInstruction> ||
    std::is_same_v<T, OpenHashGroupInstruction> || std::is_same_v<T, OpenHashJoinInstruction> ||
    std::is_same_v<T, OpenSorterInstruction> || std::is_same_v<T, OpenTopNInstruction> ||
    std::is_same_v<T, ProbeHashJoinInstruction> ||
    std::is_same_v<T, ReadHashGroupFieldInstruction> ||
    std::is_same_v<T, ReadHashJoinFieldInstruction> ||
    std::is_same_v<T, ReadSorterFieldInstruction> || std::is_same_v<T, ReadTopNFieldInstruction> ||
    std::is_same_v<T, ResetSorterInstruction> || std::is_same_v<T, ResetTopNInstruction> ||
    std::is_same_v<T, RewindHashGroupInstruction> || std::is_same_v<T, RewindSorterInstruction> ||
    std::is_same_v<T, RewindTopNInstruction> || std::is_same_v<T, SealHashJoinInstruction> ||
    std::is_same_v<T, StepHashGroupInstruction>;

template <typename T>
inline constexpr bool kIsRelationOrAggregateOp =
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
inline constexpr bool kIsBaseMutationOrSchemaOp =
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
inline constexpr bool kIsBaseValueOrControlOp =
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
inline constexpr bool kIsSchemaMetadataOp = std::is_same_v<T, ComputeIndexStat1Instruction> ||
                                            std::is_same_v<T, ComputeTableStat1Instruction> ||
                                            std::is_same_v<T, IncrementSchemaCookieInstruction>;

template <typename Variant>
struct AllInstructionsClassified;

template <typename... Ts>
struct AllInstructionsClassified<std::variant<Ts...>> {
  static constexpr bool value =
      (((static_cast<int>(kIsBaseSorterOrTopNOp<Ts>) +
         static_cast<int>(kIsRelationOrAggregateOp<Ts>) + static_cast<int>(kIsCursorOp<Ts>) +
         static_cast<int>(kIsBaseMutationOrSchemaOp<Ts>) +
         static_cast<int>(kIsBaseValueOrControlOp<Ts>) + static_cast<int>(kIsSchemaMetadataOp<Ts>) +
         static_cast<int>(std::is_same_v<Ts, InsertSorterIndexInstruction>)) == 1) &&
       ...);
};

static_assert(AllInstructionsClassified<Instruction>::value,
              "every Instruction alternative must belong to exactly one opcode trait family");

struct OwnedBytesSummary {
  std::size_t logical = 0;
  std::size_t retained = 0;
  std::size_t max_constant_bytes = 0;
  bool logical_ok = true;
  bool retained_ok = true;
  bool has_max_constant_bytes = false;
};

[[nodiscard]] ProgramResult<std::size_t> ComputeOwnedBytes(const ProgramInput& input,
                                                           const ProgramLimits& limits,
                                                           OwnedByteMeasure measure);
[[nodiscard]] OwnedBytesSummary ComputeOwnedBytesSummary(const ProgramInput& input,
                                                         const ProgramLimits& limits) noexcept;
struct TrustedBuilderSummary {
  std::uint64_t peek_disqualified_mask = 0U;
  std::uint64_t compare_collation_mask = 0U;
  bool compare_collation_overflow = false;
  bool has_scalar_calls = false;
};

[[nodiscard]] bool TryFinalizeTrustedSimpleRead(ProgramInput& input, ProgramLimits limits,
                                                const TrustedBuilderSummary& tracked,
                                                ProgramAnalysis& out) noexcept;

[[nodiscard]] bool TryVerifySimpleReadBuilderFrontDoor(const ProgramInput& input,
                                                       const ProgramLimits& limits,
                                                       OwnedBytesSummary& owned_out,
                                                       bool& uses_extra_databases_out) noexcept;
void NormalizeRequiresDatabaseSnapshot(ProgramInput& input) noexcept;
void MoveProgramInputForReuse(ProgramInput& dst, ProgramInput& src) noexcept;
void ResetProgramInputForPool(ProgramInput& input) noexcept;
[[nodiscard]] ProgramResult<void> VerifyBuilderInput(
    ProgramInput& input, ProgramLimits limits, ProgramAnalysis& out,
    std::span<const std::size_t> bound_label_addresses = {},
    bool has_bound_label_addresses = false);
[[nodiscard]] ProgramInput CloneProgramInput(const ProgramInput& input);
[[nodiscard]] ProgramResult<void> CheckCounts(const ProgramInput& input,
                                              const ProgramLimits& limits);
[[nodiscard]] ProgramResult<void> CheckExecutionMetadata(const ProgramInput& input);
[[nodiscard]] ProgramResult<void> CheckDescriptors(const ProgramInput& input,
                                                   bool* uses_extra_databases_out = nullptr);
[[nodiscard]] ProgramResult<void> CheckResultColumnsTextAndMetadata(const ProgramInput& input);
[[nodiscard]] ProgramResult<void> CheckTextAndMetadata(const ProgramInput& input);
[[nodiscard]] ProgramResult<void> CheckInstructions(
    const ProgramInput& input, std::optional<InstructionOwnership> ownership = std::nullopt,
    std::span<std::uint64_t> merge_targets = {}, bool* has_rowid_list = nullptr);

[[nodiscard]] bool CoroutineContains(const ProgramInput& input,
                                     std::span<const std::optional<std::uint32_t>> ownership,
                                     CoroutineId parent, CoroutineId child) noexcept;
[[nodiscard]] std::optional<CoroutineId> ReferencedCoroutine(
    const Instruction& instruction) noexcept;
[[nodiscard]] ProgramResult<SubroutineAnalysis> AnalyzeSubroutineGraph(
    const ProgramInput& input, const ProgramLimits& limits, std::size_t existing_analysis_words);
[[nodiscard]] ProgramResult<ProgramAnalysis> AnalyzeProgram(
    const ProgramInput& input, const ProgramLimits& limits, std::size_t owned_bytes,
    std::span<const std::uint64_t> precomputed_merge_targets = {},
    std::optional<bool> precomputed_has_rowid_list = std::nullopt);
[[nodiscard]] bool TryVerifyAndAnalyzeSingleScopeFast(
    const ProgramInput& input, const ProgramLimits& limits, std::size_t owned_bytes,
    ProgramAnalysis& out, std::span<const std::size_t> bound_label_addresses = {},
    bool has_bound_label_addresses = false);

class ProgramAnalyzer final {
 public:
  ProgramAnalyzer(const ProgramInput& input_program, const ProgramLimits& program_limits,
                  std::size_t initial_owned_bytes,
                  std::span<const std::uint64_t> precomputed_targets = {},
                  std::optional<bool> precomputed_rowid_list = std::nullopt) noexcept
      : input(input_program),
        limits(program_limits),
        owned_bytes(initial_owned_bytes),
        precomputed_merge_targets_(precomputed_targets),
        precomputed_has_rowid_list_(precomputed_rowid_list) {}

  [[nodiscard]] ProgramResult<ProgramAnalysis> Run();

 private:
  [[nodiscard]] bool Fail(ProgramError error) noexcept {
    error_ = error;
    return false;
  }

  [[nodiscard]] bool Initialize();
  [[nodiscard]] bool DiscoverInvocationCandidates();
  [[nodiscard]] bool DiscoverEntryConstants();
  [[nodiscard]] bool RunWorklist();
  [[nodiscard]] bool StepInstruction();
  [[nodiscard]] bool VerifyCoroutineRegisterOwnership();

  [[nodiscard]] bool ChargeAnalysisWork() noexcept {
    if (processed_edge_words >= limits.maximum_analysis_edge_words) {
      return false;
    }
    ++processed_edge_words;
    return true;
  }
  [[nodiscard]] bool InvocationCandidate(std::size_t scope) const noexcept {
    return scope < input.subroutines.size() && !invocation_candidates.empty() &&
           BitIsSet(invocation_candidates, scope);
  }
  [[nodiscard]] bool IsEntryConstant(std::size_t instruction) const noexcept {
    return instruction >= entry_constants_begin && instruction < entry_constants_end;
  }
  [[nodiscard]] std::span<std::uint64_t> StateAt(std::size_t instruction) noexcept {
    if (state_words == 0) {
      return {};
    }
    return states.subspan(instruction * state_words, state_words);
  }
  [[nodiscard]] std::span<const std::uint64_t> ConstStateAt(
      std::size_t instruction) const noexcept {
    if (state_words == 0) {
      return {};
    }
    return states.subspan(instruction * state_words, state_words);
  }
  [[nodiscard]] bool MergeState(std::size_t target, std::span<const std::uint64_t> incoming,
                                bool from_fallthrough = false, bool from_entry_jump = false);
  [[nodiscard]] bool EnterScope();

  [[nodiscard]] bool RequireInitialized(RegisterId id, bool record_read = true);
  [[nodiscard]] bool RequireRange(RegisterId first, std::uint32_t count);
  [[nodiscard]] bool RequireStoppedCoroutines();
  [[nodiscard]] bool RequirePrivateResources(bool closing);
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
  [[nodiscard]] CapabilityState HashGroupState(HashGroupId hash_group) const noexcept;
  void SetHashGroupState(HashGroupId hash_group, CapabilityState value) noexcept;
  [[nodiscard]] CapabilityState HashJoinState(HashJoinId hash_join) const noexcept;
  void SetHashJoinState(HashJoinId hash_join, CapabilityState value) noexcept;
  [[nodiscard]] CapabilityState RelationState(RelationId relation) const noexcept;
  void SetRelationState(RelationId relation, CapabilityState value) noexcept;
  [[nodiscard]] AggregateCapabilityState AggregateState(AggregateId aggregate) const noexcept;
  void SetAggregateState(AggregateId aggregate, AggregateCapabilityState value) noexcept;
  [[nodiscard]] bool Fallthrough();
  [[nodiscard]] bool FallthroughAndContinue();
  [[nodiscard]] bool RequireOpen(CursorId cursor);
  [[nodiscard]] bool RequirePositioned(CursorId cursor);
  [[nodiscard]] bool RequireCursorInputs(std::size_t producer);
  [[nodiscard]] bool RequireWriteOpen(WriteCursorId cursor);
  [[nodiscard]] bool RequireRowIdListOpen();
  [[nodiscard]] bool RequireRowIdListPositioned();
  [[nodiscard]] bool RequireSorterOpen(SorterId sorter);
  [[nodiscard]] bool RequireSorterWriting(SorterId sorter);
  [[nodiscard]] bool RequireSorterPositioned(SorterId sorter);
  [[nodiscard]] bool RequireTopNOpen(TopNId top_n);
  [[nodiscard]] bool RequireTopNWriting(TopNId top_n);
  [[nodiscard]] bool RequireTopNPositioned(TopNId top_n);
  [[nodiscard]] bool RequireHashGroupWriting(HashGroupId hash_group);
  [[nodiscard]] bool RequireHashGroupPositioned(HashGroupId hash_group);
  [[nodiscard]] bool RequireHashJoinOpen(HashJoinId hash_join);
  [[nodiscard]] bool RequireHashJoinWriting(HashJoinId hash_join);
  [[nodiscard]] bool RequireHashJoinLookupReady(HashJoinId hash_join);
  [[nodiscard]] bool RequireHashJoinPositioned(HashJoinId hash_join);
  [[nodiscard]] bool RequireRelationOpen(RelationId relation);
  [[nodiscard]] bool RequireRelationWriting(RelationId relation);
  [[nodiscard]] bool RequireRelationPositioned(RelationId relation);
  [[nodiscard]] bool RequireRelationLookupReady(RelationId relation);
  [[nodiscard]] bool RequireRelationBorrower(RelationId relation, bool closed);
  [[nodiscard]] bool RequireAggregateOpen(AggregateId aggregate);
  [[nodiscard]] bool RequireAggregateAccumulating(AggregateId aggregate);
  [[nodiscard]] bool RequireAggregateFinalized(AggregateId aggregate);

  template <typename Operation>
  [[nodiscard]] bool TransferSorterOrTopN(const Operation& operation);
  template <typename Operation>
  [[nodiscard]] bool TransferRelationOrAggregate(const Operation& operation);
  template <typename Operation>
  [[nodiscard]] bool TransferCursorOp(const Operation& operation);
  template <typename Operation>
  [[nodiscard]] bool TransferMutationOrSchemaOp(const Operation& operation);
  template <typename Operation>
  [[nodiscard]] bool TransferValueOrControlOp(const Operation& operation);

  const ProgramInput& input;
  const ProgramLimits& limits;
  std::size_t owned_bytes = 0;
  std::span<const std::uint64_t> precomputed_merge_targets_{};
  std::optional<bool> precomputed_has_rowid_list_{};
  ProgramError error_{};

  std::size_t instruction_count = 0;
  std::size_t register_words = 0;
  bool has_rowid_list = false;
  std::size_t storage_cursor_count = 0;
  std::size_t state_cursor_count = 0;
  std::size_t rowid_list_state_index = 0;
  std::size_t cursor_words = 0;
  std::size_t capability_count = 0;
  std::size_t capability_word_offset = 0;
  std::size_t capability_words = 0;
  std::size_t top_n_base = 0;
  std::size_t hash_group_base = 0;
  std::size_t hash_join_base = 0;
  std::size_t relation_base = 0;
  std::size_t aggregate_base = 0;
  std::size_t coroutine_word_offset = 0;
  std::size_t coroutine_state_words = 0;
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
  static constexpr std::size_t kNoInlineNext = std::numeric_limits<std::size_t>::max();
  std::size_t inline_next = kNoInlineNext;

  static constexpr std::size_t kInlineStorageWords = 1024U;
  static constexpr std::size_t kInlineWorklistSize = 256U;

  std::vector<std::optional<CursorId>> relation_borrowers;
  SubroutineAnalysis subroutines;
  std::vector<std::uint64_t> invocation_candidates;
  std::optional<std::size_t> entry_reentry;
  // Intentionally uninitialized: DiscoverEntryConstants zero-fills only total_flat_words.
  std::array<std::uint64_t, kInlineStorageWords> inline_storage_;
  std::vector<std::uint64_t> heap_storage_;
  std::array<std::uint32_t, kInlineWorklistSize> inline_worklist_;
  std::vector<std::uint32_t> heap_worklist_;
  std::span<std::uint64_t> entry_initializers;
  std::span<std::uint64_t> states;
  std::span<std::uint64_t> reachable;
  std::span<std::uint64_t> queued;
  std::span<std::uint64_t> merge_targets;
  std::span<std::uint64_t> scratch;
  std::span<std::uint64_t> state;
  std::span<std::uint32_t> worklist;
  std::size_t worklist_size = 0;
};

}  // namespace modern_sqlite::bytecode_detail

#endif  // MODERN_SQLITE_SRC_BYTECODE_PROGRAM_INTERNAL_HPP_
