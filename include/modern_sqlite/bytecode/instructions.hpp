#ifndef MODERN_SQLITE_BYTECODE_INSTRUCTIONS_HPP_
#define MODERN_SQLITE_BYTECODE_INSTRUCTIONS_HPP_

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "modern_sqlite/bytecode/descriptors.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite {

struct HaltInstruction {};

struct CallSubroutineInstruction {
  SubroutineId subroutine;
};

struct ReturnSubroutineInstruction {
  SubroutineId subroutine;
};

struct InitCoroutineInstruction {
  CoroutineId coroutine;
};

struct ResumeCoroutineInstruction {
  CoroutineId coroutine;
  InstructionAddress exhausted_target;
  std::optional<RegisterId> first_destination{};
};

struct YieldCoroutineInstruction {
  CoroutineId coroutine;
};

struct EndCoroutineInstruction {
  CoroutineId coroutine;
};

struct CancelCoroutineInstruction {
  CoroutineId coroutine;
};

struct LoadConstantInstruction {
  ConstantId constant;
  RegisterId output;
};

struct LoadParameterInstruction {
  ParameterId parameter;
  RegisterId output;
};

struct CopyInstruction {
  RegisterId input;
  RegisterId output;
};

struct EncodeRecordInstruction {
  RegisterId first_value;
  std::uint32_t value_count;
  RegisterId output;
};

// Transfers owners and leaves the nonoverlapping input range as SQL NULL.
struct MoveInstruction {
  RegisterId first_input;
  RegisterId first_output;
  std::uint32_t count;
};

struct UnaryInstruction {
  UnaryOperation operation;
  RegisterId input;
  RegisterId output;
};

struct BinaryInstruction {
  BinaryOperation operation;
  RegisterId left;
  RegisterId right;
  RegisterId output;
};

struct ApplyAffinityInstruction {
  RegisterId input;
  TypeAffinity affinity;
  RegisterId output;
};

struct MustBeIntegerInstruction {
  RegisterId input;
  RegisterId output;
};

struct RealAffinityInstruction {
  RegisterId input;
  RegisterId output;
};

struct RealStorageAffinityInstruction {
  RegisterId input;
  RegisterId output;
};

struct CastInstruction {
  RegisterId input;
  CastTarget target;
  RegisterId output;
};

struct OpenReadCursorInstruction {
  CursorId cursor;
};

struct OpenMutationCursorInstruction {
  CursorId cursor;
};

struct OpenWriteCursorInstruction {
  WriteCursorId cursor;
};

struct CloseCursorInstruction {
  CursorId cursor;
};

struct CloseWriteCursorInstruction {
  WriteCursorId cursor;
};

struct RewindInstruction {
  CursorId cursor;
  InstructionAddress empty_target;
};

struct NextInstruction {
  CursorId cursor;
  InstructionAddress next_target;
};

struct LastInstruction {
  CursorId cursor;
  InstructionAddress empty_target;
};

struct PreviousInstruction {
  CursorId cursor;
  InstructionAddress previous_target;
};

struct ClearRowIdListInstruction {};

struct AppendRowIdListInstruction {
  RegisterId input;
};

struct RewindRowIdListInstruction {
  RegisterId output;
  InstructionAddress empty_target;
};

struct NextRowIdListInstruction {
  RegisterId output;
  InstructionAddress next_target;
};

enum class RowIdSeekMode : std::uint8_t {
  Equal,
  GreaterOrEqual,
  Greater,
  LessOrEqual,
  Less,
};

struct SeekRowIdInstruction {
  CursorId cursor;
  RegisterId key;
  InstructionAddress missing_target;
  RowIdSeekMode mode = RowIdSeekMode::Equal;
};

struct SeekTableRowIdInstruction {
  CursorId cursor;
  RegisterId key;
  std::uint32_t without_rowid_pk_count = 0;
};

enum class IndexSeekMode : std::uint8_t {
  Equal,
  GreaterOrEqual,
  Greater,
  LessOrEqual,
  Less,
};

struct SeekIndexInstruction {
  CursorId cursor;
  RegisterId first_key;
  std::uint32_t key_count;
  InstructionAddress missing_target;
  IndexSeekMode mode = IndexSeekMode::Equal;
};

enum class IndexRangeEndMode : std::uint8_t {
  Inclusive,
  Exclusive,
  ReverseInclusive,
  ReverseExclusive,
};

struct CheckIndexRangeInstruction {
  CursorId cursor;
  RegisterId first_key;
  std::uint32_t key_count;
  InstructionAddress end_target;
  IndexRangeEndMode mode = IndexRangeEndMode::Inclusive;
};

struct ReadFieldInstruction {
  CursorId cursor;
  CursorFieldId field;
  RegisterId output;
  std::optional<TypeAffinity> missing_value_affinity{};
};

struct ReadRowIdInstruction {
  CursorId cursor;
  RegisterId output;
};

struct NullRowInstruction {
  CursorId cursor;
  bool enabled = true;
};

struct ResolveInsertRowIdInstruction {
  WriteCursorId cursor;
  RegisterId input;
  RegisterId output;
  std::optional<RegisterId> autoinc_max{};
};

struct CheckInsertRowIdInstruction {
  WriteCursorId cursor;
  RegisterId rowid;
};

struct CheckUpdateRowIdInstruction {
  WriteCursorId cursor;
  RegisterId old_rowid;
  RegisterId new_rowid;
};

struct CurrentTimeInstruction {
  CurrentTimeKind kind = CurrentTimeKind::Timestamp;
  RegisterId output;
};

struct HaltConstraintInstruction {
  BytecodeConflictAction action = BytecodeConflictAction::Abort;
  ConstantId message;
};

enum class StrictColumnType : std::uint8_t {
  Int,
  Real,
  Text,
  Blob,
  Any,
};

struct StrictTypeCheckInstruction {
  RegisterId value;
  ConstantId message;
  StrictColumnType type = StrictColumnType::Any;
};

struct RaiseInstruction {
  BytecodeConflictAction action = BytecodeConflictAction::Ignore;
  RegisterId output;
  std::optional<RegisterId> message{};
};

struct CheckRowIdExistsInstruction {
  WriteCursorId cursor;
  RegisterId rowid;
  std::optional<RegisterId> ignored_rowid{};
  InstructionAddress not_found_target;
};

struct FindUniqueIndexConflictInstruction {
  WriteCursorId cursor;
  RegisterId first_key;
  std::optional<RegisterId> ignored_rowid{};
  RegisterId conflict_rowid_output;
  InstructionAddress no_conflict_target;
};

struct DeleteConflictingRowInstruction {
  ConflictDeleteId descriptor;
  RegisterId rowid;
};

struct LoadAutoIncrementInstruction {
  WriteCursorId sequence_cursor;
  ConstantId table_name;
  RegisterId first_output;
};

struct UpdateAutoIncrementMaxInstruction {
  RegisterId max_register;
  RegisterId candidate_rowid;
};

struct StoreAutoIncrementInstruction {
  WriteCursorId sequence_cursor;
  ConstantId table_name;
  RegisterId first_state;
};

enum class TableRecordAffinityMode : std::uint8_t {
  ApplyColumnAffinity,
  AffinityPreapplied,
};

struct BuildTableRecordInstruction {
  WriteCursorId cursor;
  RegisterId first_value;
  std::uint32_t value_count;
  RegisterId output;
  TableRecordAffinityMode affinity_mode = TableRecordAffinityMode::ApplyColumnAffinity;
};

struct CheckUniqueIndexInstruction {
  WriteCursorId cursor;
  RegisterId first_key;
  std::uint32_t key_count;
  std::optional<RegisterId> ignored_rowid{};
};

struct InsertIndexInstruction {
  WriteCursorId cursor;
  RegisterId first_value;
  std::uint32_t value_count;
};

struct InsertSorterIndexInstruction {
  SorterId sorter;
};

struct DeleteIndexInstruction {
  WriteCursorId cursor;
  RegisterId first_value;
  std::uint32_t value_count;
};

struct InsertTableInstruction {
  WriteCursorId cursor;
  RegisterId rowid;
  RegisterId record;
};

struct DeleteTableInstruction {
  WriteCursorId cursor;
  RegisterId rowid;
};

struct DeleteCurrentTableInstruction {
  CursorId cursor;
  InstructionAddress exhausted_target;
};

struct UpdateCurrentTableInstruction {
  CursorId cursor;
  RegisterId record;
};

struct UpdateTableInstruction {
  WriteCursorId cursor;
  RegisterId old_rowid;
  RegisterId new_rowid;
  RegisterId record;
};

struct EnsureDatabaseInitializedInstruction {
  std::uint16_t database_index = 0;
};

struct CreateTableRootInstruction {
  std::optional<WriteCursorId> cursor{};
  RegisterId output;
  std::uint16_t database_index = 0;
};

struct CreateIndexRootInstruction {
  WriteCursorId cursor;
  RegisterId output;
  std::uint16_t database_index = 0;
};

struct ClearStat1Instruction {
  WriteCursorId cursor;
  Stat1ClearScope scope = Stat1ClearScope::Database;
  std::optional<RegisterId> name{};
};

struct ComputeIndexStat1Instruction {
  CursorId cursor;
  std::uint32_t key_term_count;
  bool emit_empty = false;
  Stat1IndexPolicy policy = Stat1IndexPolicy::Ordinary;
  RegisterId output;
};

struct ComputeTableStat1Instruction {
  CursorId cursor;
  RegisterId output;
};

struct IncrementSchemaCookieInstruction {
  RegisterId output;
  std::uint16_t database_index = 0;
};

struct CompareInstruction {
  SqlComparison comparison;
  TypeAffinity affinity;
  SymbolId collation;
  RegisterId left;
  RegisterId right;
  RegisterId output;
};

struct CallScalarInstruction {
  SymbolId function;
  SymbolId collation;
  RegisterId first_argument;
  std::uint32_t argument_count;
  RegisterId output;
};

struct CallColumnScalarInstruction {
  SymbolId function;
  CursorId cursor;
  CursorFieldId field;
  RegisterId argument;
  RegisterId output;
  bool real_affinity = false;
};

struct JumpInstruction {
  InstructionAddress target;
};

struct JumpIfInstruction {
  JumpCondition condition;
  RegisterId input;
  InstructionAddress target;
};

struct OnceInstruction {
  OnceId site;
  InstructionAddress already_seen_target;
};

struct ResultRowInstruction {
  RegisterId first;
  std::uint32_t count;
};

struct OpenSorterInstruction {
  SorterId sorter;
};

struct InsertSorterInstruction {
  SorterId sorter;
  RegisterId first_value;
  std::uint32_t value_count;
};

struct InsertEncodedSorterInstruction {
  SorterId sorter;
  RegisterId record;
};

struct RewindSorterInstruction {
  SorterId sorter;
  InstructionAddress empty_target;
};

struct ReadSorterFieldInstruction {
  SorterId sorter;
  std::uint32_t field;
  RegisterId output;
};

struct NextSorterInstruction {
  SorterId sorter;
  InstructionAddress next_target;
};

struct ResetSorterInstruction {
  SorterId sorter;
};

struct CloseSorterInstruction {
  SorterId sorter;
};

struct OpenTopNInstruction {
  TopNId top_n;
  RegisterId bound;
};

struct CheckTopNInstruction {
  TopNId top_n;
  RegisterId first_key;
  std::uint32_t key_count;
  InstructionAddress rejected_target;
};

struct InsertTopNInstruction {
  TopNId top_n;
  RegisterId first_value;
  std::uint32_t value_count;
};

struct InsertEncodedTopNInstruction {
  TopNId top_n;
  RegisterId record;
};

struct RewindTopNInstruction {
  TopNId top_n;
  InstructionAddress empty_target;
};

struct ReadTopNFieldInstruction {
  TopNId top_n;
  std::uint32_t field;
  RegisterId output;
};

struct NextTopNInstruction {
  TopNId top_n;
  InstructionAddress next_target;
};

struct ResetTopNInstruction {
  TopNId top_n;
  std::optional<RegisterId> residual_bound{};
};

struct CloseTopNInstruction {
  TopNId top_n;
};

struct OpenHashGroupInstruction {
  HashGroupId hash_group;
};

struct StepHashGroupInstruction {
  HashGroupId hash_group;
  RegisterId first_value;
  std::uint32_t value_count;
};

struct RewindHashGroupInstruction {
  HashGroupId hash_group;
  InstructionAddress empty_target;
};

struct ReadHashGroupFieldInstruction {
  HashGroupId hash_group;
  std::uint32_t field;
  RegisterId output;
};

struct NextHashGroupInstruction {
  HashGroupId hash_group;
  InstructionAddress next_target;
};

struct CloseHashGroupInstruction {
  HashGroupId hash_group;
};

struct OpenHashJoinInstruction {
  HashJoinId hash_join;
};

struct CheckHashJoinInstruction {
  HashJoinId hash_join;
  InstructionAddress ready_target;
  InstructionAddress empty_target;
};

struct BuildHashJoinInstruction {
  HashJoinId hash_join;
  RegisterId first_value;
  std::uint32_t value_count;
};

struct SealHashJoinInstruction {
  HashJoinId hash_join;
};

struct ProbeHashJoinInstruction {
  HashJoinId hash_join;
  RegisterId first_key;
  std::uint32_t key_count;
  InstructionAddress missing_target;
};

struct NextHashJoinInstruction {
  HashJoinId hash_join;
  InstructionAddress next_target;
};

struct ReadHashJoinFieldInstruction {
  HashJoinId hash_join;
  std::uint32_t field;
  RegisterId output;
};

struct NullHashJoinInstruction {
  HashJoinId hash_join;
  bool enabled = true;
};

struct CloseHashJoinInstruction {
  HashJoinId hash_join;
};

struct OpenRelationInstruction {
  RelationId relation;
};

struct InsertRelationInstruction {
  RelationId relation;
  RegisterId first_value;
  std::uint32_t value_count;
  RelationInsertMode mode = RelationInsertMode::KeepExisting;
  InstructionAddress duplicate_target;
};

struct ContainsRelationInstruction {
  RelationId relation;
  RegisterId first_key;
  std::uint32_t key_count;
  InstructionAddress found_target;
};

struct DeleteRelationInstruction {
  RelationId relation;
  RegisterId first_key;
  std::uint32_t key_count;
};

struct RewindRelationInstruction {
  RelationId relation;
  InstructionAddress empty_target;
};

struct ReadRelationFieldInstruction {
  RelationId relation;
  std::uint32_t field;
  RegisterId output;
};

struct NextRelationInstruction {
  RelationId relation;
  InstructionAddress next_target;
};

struct PopRelationInstruction {
  RelationId relation;
  RegisterId first_output;
  std::uint32_t output_count = 0;
  InstructionAddress empty_target;
};

struct ResetRelationInstruction {
  RelationId relation;
};

struct CloseRelationInstruction {
  RelationId relation;
};

struct CheckRelationLookupInstruction {
  RelationId relation;
  InstructionAddress ready_target;
  InstructionAddress empty_target;
};

struct SealRelationInstruction {
  RelationId relation;
};

struct CheckRelationMembershipInstruction {
  RelationId relation;
  InstructionAddress ready_target;
};

struct ProbeRelationMembershipInstruction {
  RelationId relation;
  RegisterId key;
  InstructionAddress found_target;
  InstructionAddress missing_target;
  InstructionAddress null_target;
};

struct SeekRelationPrefixInstruction {
  CursorId cursor;
  RegisterId first_key;
  std::uint32_t key_count;
  InstructionAddress missing_target;
};

struct NextRelationPrefixInstruction {
  CursorId cursor;
  RegisterId first_key;
  std::uint32_t key_count;
  InstructionAddress next_target;
};

struct CompareRecordsInstruction {
  RecordComparisonId comparison;
  RegisterId left_first;
  RegisterId right_first;
  RegisterId output;
};

enum class BytecodeAggregateStepEffect : std::int64_t {
  NoRepresentativePreference = 0,
  KeepRepresentative = 1,
  ReplaceRepresentative = 2,
};

struct OpenAggregateInstruction {
  AggregateId aggregate;
};

struct StepAggregateInstruction {
  AggregateId aggregate;
  RegisterId first_argument;
  std::optional<RegisterId> effect_output{};
};

struct FinalizeAggregateInstruction {
  AggregateId aggregate;
  RegisterId output;
};

struct ResetAggregateInstruction {
  AggregateId aggregate;
};

struct CloseAggregateInstruction {
  AggregateId aggregate;
};

struct EvaluateWindowInstruction {
  WindowId window;
  RelationId input_relation;
  RelationId output_relation;
  RegisterId first_bound;
  std::uint32_t bound_count = 0;
};

struct FilterVirtualCursorInstruction {
  CursorId cursor;
  std::int32_t idx_num = 0;
  SymbolId idx_str;
  RegisterId first_argument;
  InstructionAddress empty_target;
  std::uint16_t argument_count = 0;
  bool has_idx_str = false;
};

using Instruction = std::variant<
    HaltInstruction, LoadConstantInstruction, LoadParameterInstruction, CopyInstruction,
    UnaryInstruction, BinaryInstruction, ApplyAffinityInstruction, MustBeIntegerInstruction,
    RealAffinityInstruction, RealStorageAffinityInstruction, CastInstruction,
    OpenReadCursorInstruction, OpenMutationCursorInstruction, OpenWriteCursorInstruction,
    CloseCursorInstruction, CloseWriteCursorInstruction, RewindInstruction, NextInstruction,
    ClearRowIdListInstruction, AppendRowIdListInstruction, RewindRowIdListInstruction,
    NextRowIdListInstruction, SeekRowIdInstruction, SeekTableRowIdInstruction, SeekIndexInstruction,
    CheckIndexRangeInstruction, ReadFieldInstruction, ReadRowIdInstruction,
    ResolveInsertRowIdInstruction, CheckInsertRowIdInstruction, CheckUpdateRowIdInstruction,
    BuildTableRecordInstruction, CheckUniqueIndexInstruction, InsertIndexInstruction,
    DeleteIndexInstruction, InsertTableInstruction, DeleteTableInstruction,
    DeleteCurrentTableInstruction, UpdateCurrentTableInstruction, UpdateTableInstruction,
    EnsureDatabaseInitializedInstruction, CreateTableRootInstruction, CreateIndexRootInstruction,
    ClearStat1Instruction, ComputeIndexStat1Instruction, ComputeTableStat1Instruction,
    IncrementSchemaCookieInstruction, CompareInstruction, CallScalarInstruction, JumpInstruction,
    JumpIfInstruction, ResultRowInstruction, OpenSorterInstruction, InsertSorterInstruction,
    RewindSorterInstruction, ReadSorterFieldInstruction, NextSorterInstruction,
    ResetSorterInstruction, CloseSorterInstruction, OpenTopNInstruction, CheckTopNInstruction,
    InsertTopNInstruction, RewindTopNInstruction, ReadTopNFieldInstruction, NextTopNInstruction,
    ResetTopNInstruction, CloseTopNInstruction, OpenRelationInstruction, InsertRelationInstruction,
    ContainsRelationInstruction, DeleteRelationInstruction, RewindRelationInstruction,
    ReadRelationFieldInstruction, NextRelationInstruction, ResetRelationInstruction,
    CloseRelationInstruction, CompareRecordsInstruction, OpenAggregateInstruction,
    StepAggregateInstruction, FinalizeAggregateInstruction, ResetAggregateInstruction,
    CloseAggregateInstruction, LastInstruction, PreviousInstruction, NullRowInstruction,
    CallSubroutineInstruction, ReturnSubroutineInstruction, CheckRelationLookupInstruction,
    SealRelationInstruction, SeekRelationPrefixInstruction, NextRelationPrefixInstruction,
    InsertSorterIndexInstruction, CallColumnScalarInstruction, InitCoroutineInstruction,
    ResumeCoroutineInstruction, YieldCoroutineInstruction, EndCoroutineInstruction,
    CancelCoroutineInstruction, EncodeRecordInstruction, MoveInstruction,
    InsertEncodedSorterInstruction, InsertEncodedTopNInstruction,
    CheckRelationMembershipInstruction, ProbeRelationMembershipInstruction, OnceInstruction,
    PopRelationInstruction, EvaluateWindowInstruction, CurrentTimeInstruction,
    HaltConstraintInstruction, CheckRowIdExistsInstruction, FindUniqueIndexConflictInstruction,
    DeleteConflictingRowInstruction, LoadAutoIncrementInstruction,
    UpdateAutoIncrementMaxInstruction, StoreAutoIncrementInstruction, RaiseInstruction,
    StrictTypeCheckInstruction, FilterVirtualCursorInstruction, OpenHashGroupInstruction,
    StepHashGroupInstruction, RewindHashGroupInstruction, ReadHashGroupFieldInstruction,
    NextHashGroupInstruction, CloseHashGroupInstruction, OpenHashJoinInstruction,
    CheckHashJoinInstruction, BuildHashJoinInstruction, SealHashJoinInstruction,
    ProbeHashJoinInstruction, NextHashJoinInstruction, ReadHashJoinFieldInstruction,
    NullHashJoinInstruction, CloseHashJoinInstruction>;

static_assert(sizeof(FindUniqueIndexConflictInstruction) <= 24);
static_assert(sizeof(RaiseInstruction) <= 24);
static_assert(sizeof(StrictTypeCheckInstruction) <= 24);
static_assert(sizeof(FilterVirtualCursorInstruction) <= 24);
static_assert(sizeof(Instruction) <= 32);

enum class InstructionKind : std::uint8_t {
  Halt,
  LoadConstant,
  LoadParameter,
  Copy,
  Unary,
  Binary,
  ApplyAffinity,
  MustBeInteger,
  RealAffinity,
  RealStorageAffinity,
  Cast,
  OpenRead,
  OpenMutation,
  OpenWrite,
  Close,
  CloseWrite,
  Rewind,
  Next,
  ClearRowIdList,
  AppendRowIdList,
  RewindRowIdList,
  NextRowIdList,
  SeekRowId,
  SeekTableRowId,
  SeekIndex,
  CheckIndexRange,
  ReadField,
  ReadRowId,
  ResolveInsertRowId,
  CheckInsertRowId,
  CheckUpdateRowId,
  BuildTableRecord,
  CheckUniqueIndex,
  InsertIndex,
  DeleteIndex,
  InsertTable,
  DeleteTable,
  DeleteCurrentTable,
  UpdateCurrentTable,
  UpdateTable,
  EnsureDatabaseInitialized,
  CreateTableRoot,
  CreateIndexRoot,
  ClearStat1,
  ComputeIndexStat1,
  ComputeTableStat1,
  IncrementSchemaCookie,
  Compare,
  CallScalar,
  Jump,
  JumpIf,
  ResultRow,
  OpenSorter,
  InsertSorter,
  RewindSorter,
  ReadSorterField,
  NextSorter,
  ResetSorter,
  CloseSorter,
  OpenTopN,
  CheckTopN,
  InsertTopN,
  RewindTopN,
  ReadTopNField,
  NextTopN,
  ResetTopN,
  CloseTopN,
  OpenRelation,
  InsertRelation,
  ContainsRelation,
  DeleteRelation,
  RewindRelation,
  ReadRelationField,
  NextRelation,
  ResetRelation,
  CloseRelation,
  CompareRecords,
  OpenAggregate,
  StepAggregate,
  FinalizeAggregate,
  ResetAggregate,
  CloseAggregate,
  Last,
  Previous,
  NullRow,
  CallSubroutine,
  ReturnSubroutine,
  CheckRelationLookup,
  SealRelation,
  SeekRelationPrefix,
  NextRelationPrefix,
  InsertSorterIndex,
  CallColumnScalar,
  InitCoroutine,
  ResumeCoroutine,
  YieldCoroutine,
  EndCoroutine,
  CancelCoroutine,
  EncodeRecord,
  Move,
  InsertEncodedSorter,
  InsertEncodedTopN,
  CheckRelationMembership,
  ProbeRelationMembership,
  Once,
  PopRelation,
  EvaluateWindow,
  CurrentTime,
  HaltConstraint,
  CheckRowIdExists,
  FindUniqueIndexConflict,
  DeleteConflictingRow,
  LoadAutoIncrement,
  UpdateAutoIncrementMax,
  StoreAutoIncrement,
  Raise,
  StrictTypeCheck,
  FilterVirtualCursor,
  OpenHashGroup,
  StepHashGroup,
  RewindHashGroup,
  ReadHashGroupField,
  NextHashGroup,
  CloseHashGroup,
  OpenHashJoin,
  CheckHashJoin,
  BuildHashJoin,
  SealHashJoin,
  ProbeHashJoin,
  NextHashJoin,
  ReadHashJoinField,
  NullHashJoin,
  CloseHashJoin,
};

static_assert(static_cast<std::size_t>(InstructionKind::CloseHashJoin) + 1U ==
              std::variant_size_v<Instruction>);

[[nodiscard]] inline constexpr InstructionKind InstructionKindOf(
    const Instruction& instruction) noexcept {
  return static_cast<InstructionKind>(instruction.index());
}

// Compile-time alternative index for Instruction (133 alternatives). Using index-based
// std::get_if<I> / std::get<I> avoids libstdc++'s runtime linear pack-scan fallback when
// std::variant has >~64 alternatives under Clang.
template <typename T>
inline constexpr std::size_t kInstructionIndex =
    []<std::size_t... Is>(std::index_sequence<Is...>) constexpr noexcept {
      std::size_t found = sizeof...(Is);
      static_cast<void>(
          ((std::is_same_v<T, std::variant_alternative_t<Is, Instruction>> ? (found = Is, true)
                                                                           : false) ||
           ...));
      return found;
    }(std::make_index_sequence<std::variant_size_v<Instruction>>{});

template <typename T>
[[nodiscard]] constexpr bool IsInstruction(const Instruction& instruction) noexcept {
  static_assert(kInstructionIndex<T> < std::variant_size_v<Instruction>);
  return instruction.index() == kInstructionIndex<T>;
}

template <typename T>
[[nodiscard]] constexpr const T* InstructionAs(const Instruction* instruction) noexcept {
  static_assert(kInstructionIndex<T> < std::variant_size_v<Instruction>);
  return std::get_if<kInstructionIndex<T>>(instruction);
}

template <typename T>
[[nodiscard]] constexpr T* InstructionAs(Instruction* instruction) noexcept {
  static_assert(kInstructionIndex<T> < std::variant_size_v<Instruction>);
  return std::get_if<kInstructionIndex<T>>(instruction);
}

template <typename T, typename Inst>
  requires std::is_same_v<std::remove_const_t<Inst>, Instruction>
[[nodiscard]] constexpr auto& InstructionGet(Inst& instruction) noexcept {
  static_assert(kInstructionIndex<T> < std::variant_size_v<Instruction>);
  if (auto* ptr = std::get_if<kInstructionIndex<T>>(&instruction); ptr != nullptr) {
    return *ptr;
  }
  assert(false && "InstructionGet called with mismatched Instruction alternative");
  std::unreachable();
}

namespace bytecode_dispatch_detail {

template <std::size_t Base, typename Fn>
[[nodiscard]] inline decltype(auto) DispatchChunk(const Instruction& ins, std::size_t idx,
                                                  Fn&& fn) {
  using R = std::invoke_result_t<Fn&, const std::variant_alternative_t<0, Instruction>&>;
  constexpr std::size_t kSize = std::variant_size_v<Instruction>;
  auto call = [&]<std::size_t I>() -> R {
    if constexpr (I < kSize) {
      const auto* ptr = std::get_if<I>(&ins);
      if (ptr == nullptr) {
        std::terminate();
      }
      return fn(*ptr);
    } else {
      std::terminate();
    }
  };
  switch (idx - Base) {
    case 0:
      return call.template operator()<Base + 0>();
    case 1:
      return call.template operator()<Base + 1>();
    case 2:
      return call.template operator()<Base + 2>();
    case 3:
      return call.template operator()<Base + 3>();
    case 4:
      return call.template operator()<Base + 4>();
    case 5:
      return call.template operator()<Base + 5>();
    case 6:
      return call.template operator()<Base + 6>();
    case 7:
      return call.template operator()<Base + 7>();
    case 8:
      return call.template operator()<Base + 8>();
    case 9:
      return call.template operator()<Base + 9>();
    case 10:
      return call.template operator()<Base + 10>();
    case 11:
      return call.template operator()<Base + 11>();
    case 12:
      return call.template operator()<Base + 12>();
    case 13:
      return call.template operator()<Base + 13>();
    case 14:
      return call.template operator()<Base + 14>();
    case 15:
      return call.template operator()<Base + 15>();
    default:
      std::terminate();
  }
}

}  // namespace bytecode_dispatch_detail

// Fast index-switched visitor for Instruction that avoids libstdc++'s 133-entry
// std::visit vtable indirect call table.
template <typename Fn>
[[nodiscard]] inline decltype(auto) DispatchInstruction(const Instruction& ins, Fn&& fn) {
  static_assert(std::variant_size_v<Instruction> <= 144U,
                "extend DispatchInstruction chunks when adding instructions past 144");
  const std::size_t idx = ins.index();
  switch (idx >> 4U) {
    case 0:
      return bytecode_dispatch_detail::DispatchChunk<0>(ins, idx, std::forward<Fn>(fn));
    case 1:
      return bytecode_dispatch_detail::DispatchChunk<16>(ins, idx, std::forward<Fn>(fn));
    case 2:
      return bytecode_dispatch_detail::DispatchChunk<32>(ins, idx, std::forward<Fn>(fn));
    case 3:
      return bytecode_dispatch_detail::DispatchChunk<48>(ins, idx, std::forward<Fn>(fn));
    case 4:
      return bytecode_dispatch_detail::DispatchChunk<64>(ins, idx, std::forward<Fn>(fn));
    case 5:
      return bytecode_dispatch_detail::DispatchChunk<80>(ins, idx, std::forward<Fn>(fn));
    case 6:
      return bytecode_dispatch_detail::DispatchChunk<96>(ins, idx, std::forward<Fn>(fn));
    case 7:
      return bytecode_dispatch_detail::DispatchChunk<112>(ins, idx, std::forward<Fn>(fn));
    case 8:
      return bytecode_dispatch_detail::DispatchChunk<128>(ins, idx, std::forward<Fn>(fn));
    default:
      std::terminate();
  }
}
[[nodiscard]] std::string_view InstructionKindName(InstructionKind kind) noexcept;

// Matches concrete bytecode instruction payloads that carry no branch-target InstructionAddress
// field and can therefore be appended without label-patching metadata.
template <typename Op>
concept NonBranchInstructionOp =
    !std::is_same_v<std::decay_t<Op>, Instruction> &&
    !(
        requires(const std::decay_t<Op>& x) { x.target; } ||
        requires(const std::decay_t<Op>& x) { x.empty_target; } ||
        requires(const std::decay_t<Op>& x) { x.next_target; } ||
        requires(const std::decay_t<Op>& x) { x.previous_target; } ||
        requires(const std::decay_t<Op>& x) { x.rejected_target; } ||
        requires(const std::decay_t<Op>& x) { x.missing_target; } ||
        requires(const std::decay_t<Op>& x) { x.duplicate_target; } ||
        requires(const std::decay_t<Op>& x) { x.found_target; } ||
        requires(const std::decay_t<Op>& x) { x.ready_target; } ||
        requires(const std::decay_t<Op>& x) { x.end_target; } ||
        requires(const std::decay_t<Op>& x) { x.exhausted_target; } ||
        requires(const std::decay_t<Op>& x) { x.not_found_target; } ||
        requires(const std::decay_t<Op>& x) { x.no_conflict_target; } ||
        requires(const std::decay_t<Op>& x) { x.already_seen_target; });

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BYTECODE_INSTRUCTIONS_HPP_
