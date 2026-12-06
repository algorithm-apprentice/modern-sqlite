#ifndef MODERN_SQLITE_BYTECODE_PROGRAM_HPP_
#define MODERN_SQLITE_BYTECODE_PROGRAM_HPP_

#include <compare>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite {

template <typename Tag>
class BytecodeId final {
 public:
  constexpr explicit BytecodeId(std::uint32_t value) noexcept : value_(value) {}

  [[nodiscard]] constexpr std::uint32_t value() const noexcept { return value_; }

  constexpr auto operator<=>(const BytecodeId&) const noexcept = default;

 private:
  std::uint32_t value_;
};

struct InstructionAddressTag;
struct RegisterIdTag;
struct CursorIdTag;
struct WriteCursorIdTag;
struct SorterIdTag;
struct TopNIdTag;
struct RelationIdTag;
struct RecordComparisonIdTag;
struct AggregateIdTag;
struct WindowIdTag;
struct ConflictDeleteIdTag;
struct ParameterIdTag;
struct ConstantIdTag;
struct SymbolIdTag;
struct RootPageNumberTag;
struct CursorFieldIdTag;
struct SubroutineIdTag;
struct CoroutineIdTag;
struct OnceIdTag;

using InstructionAddress = BytecodeId<InstructionAddressTag>;
using RegisterId = BytecodeId<RegisterIdTag>;
using CursorId = BytecodeId<CursorIdTag>;
using WriteCursorId = BytecodeId<WriteCursorIdTag>;
using SorterId = BytecodeId<SorterIdTag>;
using TopNId = BytecodeId<TopNIdTag>;
using RelationId = BytecodeId<RelationIdTag>;
using RecordComparisonId = BytecodeId<RecordComparisonIdTag>;
using AggregateId = BytecodeId<AggregateIdTag>;
using WindowId = BytecodeId<WindowIdTag>;
using ConflictDeleteId = BytecodeId<ConflictDeleteIdTag>;
using ParameterId = BytecodeId<ParameterIdTag>;
using ConstantId = BytecodeId<ConstantIdTag>;
using SymbolId = BytecodeId<SymbolIdTag>;
using RootPageNumber = BytecodeId<RootPageNumberTag>;
using CursorFieldId = BytecodeId<CursorFieldIdTag>;
using SubroutineId = BytecodeId<SubroutineIdTag>;
using CoroutineId = BytecodeId<CoroutineIdTag>;
using OnceId = BytecodeId<OnceIdTag>;

enum class SubroutineKind : std::uint8_t {
  kValue,
  kRead,
};

struct SubroutineDescriptor {
  InstructionAddress entry;
  InstructionAddress end;
  SubroutineKind kind = SubroutineKind::kValue;

  constexpr auto operator<=>(const SubroutineDescriptor&) const noexcept = default;
};

enum class CoroutineKind : std::uint8_t {
  Value,
  Read,
};

struct CoroutineDescriptor {
  InstructionAddress entry;
  InstructionAddress end;
  RegisterId first_output;
  std::uint32_t output_count;
  CoroutineKind kind = CoroutineKind::Value;

  constexpr auto operator<=>(const CoroutineDescriptor&) const noexcept = default;
};

enum class CursorStorageKind : std::uint8_t {
  kRowIdTable,
  kIndex,
  kEphemeralIndex,
  kEphemeralTable,
  kVirtualTable,
};

enum class WriteCursorStorageKind : std::uint8_t {
  kRowIdTable,
  kIndex,
};

enum class ProgramStatementKind : std::uint8_t {
  kSelect,
  kInsert,
  kUpdate,
  kDelete,
  kCreateTable,
  kCreateIndex,
  kSchemaDdl,
  kAnalyze,
};

enum class ProgramTransactionAccess : std::uint8_t {
  kRead,
  kWrite,
};

enum class ProgramRollbackMode : std::uint8_t {
  kTransaction,
  kStatement,
};

struct ProgramWriteEffects {
  bool multi_write = false;
  bool may_abort = false;

  constexpr bool operator==(const ProgramWriteEffects&) const noexcept = default;
};

enum class CursorFieldSourceKind : std::uint8_t {
  kRecordField,
  kRowId,
  kNull,
};

enum class MissingFieldValueKind : std::uint8_t {
  kNull,
  kConstant,
  kUnsupported,
};

enum class BytecodeSortOrder : std::uint8_t {
  kAscending,
  kDescending,
};

enum class BytecodeNullPlacement : std::uint8_t {
  kFirst,
  kLast,
};

enum class UnaryOperation : std::uint8_t {
  kNegate,
  kBitwiseNot,
  kLogicalNot,
};

enum class BinaryOperation : std::uint8_t {
  kAdd,
  kSubtract,
  kMultiply,
  kDivide,
  kRemainder,
  kConcatenate,
  kBitwiseAnd,
  kBitwiseOr,
  kShiftLeft,
  kShiftRight,
  kLogicalAnd,
  kLogicalOr,
};

enum class JumpCondition : std::uint8_t {
  kIfTrue,
  kIfFalse,
  kIfTrueOrNull,
  kIfFalseOrNull,
  kIfNull,
  kIfNotNull,
};

enum class Stat1ClearScope : std::uint8_t {
  kDatabase,
  kTable,
  kIndex,
};

enum class Stat1IndexPolicy : std::uint8_t {
  Ordinary,
  UniqueNullable,
  UniqueNotNull,
  PrimaryWithoutRowid,
};

enum class RelationInsertMode : std::uint8_t {
  kKeepExisting,
  kReplaceExisting,
};

enum class RelationPurpose : std::uint8_t {
  kMembership,
  kLookup,
  ReusableMembership,
  ScopedMembership,
  kMaterialized,
  kQueue,
};

struct CursorFieldSource {
  CursorFieldSourceKind kind;
  std::uint32_t record_field;
  MissingFieldValueKind missing_value_kind = MissingFieldValueKind::kNull;
  std::optional<ConstantId> missing_value{};

  constexpr auto operator<=>(const CursorFieldSource&) const noexcept = default;
};

struct IndexColumnMetadata {
  SymbolId collation;
  BytecodeSortOrder order;

  constexpr auto operator<=>(const IndexColumnMetadata&) const noexcept = default;
};

struct OrderingColumnMetadata {
  SymbolId collation;
  BytecodeSortOrder order = BytecodeSortOrder::kAscending;
  BytecodeNullPlacement null_placement = BytecodeNullPlacement::kFirst;

  constexpr auto operator<=>(const OrderingColumnMetadata&) const noexcept = default;
};

struct OrderingRecordDescriptor {
  std::uint32_t field_count = 0;
  std::uint32_t key_field_count = 0;
  std::vector<OrderingColumnMetadata> key_columns;
  RelationPurpose relation_purpose = RelationPurpose::kMembership;
  std::optional<WriteCursorId> index_refill_cursor{};
  bool track_nulls = false;
};

struct RecordComparisonColumnMetadata {
  std::uint32_t field_index;
  OrderingColumnMetadata ordering;
};

struct RecordComparisonDescriptor {
  std::uint32_t field_count = 0;
  std::vector<RecordComparisonColumnMetadata> key_columns;
};

struct AggregateDescriptor {
  SymbolId function;
  SymbolId collation;
  std::uint32_t argument_count = 0;

  constexpr auto operator<=>(const AggregateDescriptor&) const noexcept = default;
};

enum class BytecodeWindowFunctionKind : std::uint8_t {
  kAggregate,
  kRowNumber,
  kRank,
  kDenseRank,
  kPercentRank,
  kCumeDist,
  kNtile,
  kFirstValue,
  kLastValue,
  kNthValue,
  kLag,
  kLead,
};

enum class BytecodeWindowFrameUnits : std::uint8_t {
  kRange,
  kRows,
  kGroups,
};

enum class BytecodeWindowFrameBoundKind : std::uint8_t {
  kUnboundedPreceding,
  kPreceding,
  kCurrentRow,
  kFollowing,
  kUnboundedFollowing,
};

enum class BytecodeWindowFrameExclude : std::uint8_t {
  kNoOthers,
  kCurrentRow,
  kGroup,
  kTies,
};

struct WindowColumnKeyDescriptor {
  std::uint32_t field_index = 0;
  SymbolId collation{0};
  BytecodeSortOrder order = BytecodeSortOrder::kAscending;
  BytecodeNullPlacement null_placement = BytecodeNullPlacement::kFirst;

  constexpr auto operator<=>(const WindowColumnKeyDescriptor&) const noexcept = default;
};

struct WindowInvocationDescriptor {
  BytecodeWindowFunctionKind kind = BytecodeWindowFunctionKind::kAggregate;
  std::optional<SymbolId> aggregate_function{};
  SymbolId aggregate_collation{0};
  std::vector<WindowColumnKeyDescriptor> partition_by{};
  std::vector<WindowColumnKeyDescriptor> order_by{};
  std::vector<std::uint32_t> argument_fields{};
  std::optional<std::uint32_t> filter_field{};
  BytecodeWindowFrameUnits frame_units = BytecodeWindowFrameUnits::kRange;
  BytecodeWindowFrameBoundKind start_kind = BytecodeWindowFrameBoundKind::kUnboundedPreceding;
  std::optional<std::uint32_t> start_bound_slot{};
  BytecodeWindowFrameBoundKind end_kind = BytecodeWindowFrameBoundKind::kCurrentRow;
  std::optional<std::uint32_t> end_bound_slot{};
  BytecodeWindowFrameExclude exclude = BytecodeWindowFrameExclude::kNoOthers;
};

struct WindowDescriptor {
  std::uint32_t input_field_count = 0;
  std::uint32_t passthrough_count = 0;
  std::uint32_t bound_count = 0;
  std::vector<WindowInvocationDescriptor> invocations{};
};

enum class BytecodeConflictAction : std::uint8_t {
  kAbort,
  kRollback,
  kFail,
  kIgnore,
};

enum class CurrentTimeKind : std::uint8_t {
  kDate,
  kTime,
  kTimestamp,
};

struct ConflictDeleteIndexEntry {
  WriteCursorId index_cursor;
  // Nullopt means table rowid; otherwise 0-based table column index.
  std::vector<std::optional<std::uint32_t>> term_columns{};
};

struct ConflictDeleteDescriptor {
  WriteCursorId table_cursor;
  std::vector<std::optional<ConstantId>> missing_column_constants{};
  std::vector<ConflictDeleteIndexEntry> indexes{};
};

struct VirtualTableCursorInfo {
  SymbolId table_name;
  SymbolId module_name;
  bool eponymous = false;
};

struct ReadCursorDescriptor {
  RootPageNumber root_page;
  CursorStorageKind storage;
  std::uint32_t record_field_count;
  std::vector<CursorFieldSource> fields;
  std::vector<IndexColumnMetadata> index_columns;
  std::optional<RelationId> relation{};
  std::uint32_t index_key_field_count = 0;
  std::optional<VirtualTableCursorInfo> virtual_table{};
  std::uint16_t database_index = 0;
};

struct WriteColumnDescriptor {
  TypeAffinity affinity = TypeAffinity::kNone;
  bool not_null = false;
  bool rowid_alias = false;
  bool is_virtual = false;
  std::optional<std::uint32_t> storage_index{};
  std::optional<ConstantId> default_value{};
};

struct WriteCursorDescriptor {
  RootPageNumber root_page;
  std::vector<WriteColumnDescriptor> columns;
  std::optional<std::uint32_t> rowid_alias{};
  std::vector<IndexColumnMetadata> index_columns;
  std::uint32_t key_term_count = 0;
  bool unique = false;
  bool unique_not_null = false;
  bool pending_root = false;
  WriteCursorStorageKind storage = WriteCursorStorageKind::kRowIdTable;
  std::uint16_t database_index = 0;
};

struct MutationResultMetadata {
  bool publishes_changes = false;
  bool publishes_last_insert_rowid = false;

  constexpr auto operator<=>(const MutationResultMetadata&) const noexcept = default;
};

struct ResultColumnMetadata {
  std::string name;
  std::optional<std::string> declared_type;
  TypeAffinity affinity;
};

struct SchemaVersionRequirement {
  std::uint32_t schema_cookie = 0;
  std::uint64_t generation = 0;

  constexpr auto operator<=>(const SchemaVersionRequirement&) const noexcept = default;
};

struct ProgramResourceCounts {
  std::uint32_t registers = 0;
  std::uint32_t parameters = 0;

  constexpr auto operator<=>(const ProgramResourceCounts&) const noexcept = default;
};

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
  kEqual,
  kGreaterOrEqual,
  kGreater,
  kLessOrEqual,
  kLess,
};

struct SeekRowIdInstruction {
  CursorId cursor;
  RegisterId key;
  InstructionAddress missing_target;
  RowIdSeekMode mode = RowIdSeekMode::kEqual;
};

struct SeekTableRowIdInstruction {
  CursorId cursor;
  RegisterId key;
};

enum class IndexSeekMode : std::uint8_t {
  kEqual,
  kGreaterOrEqual,
  kGreater,
  kLessOrEqual,
  kLess,
};

struct SeekIndexInstruction {
  CursorId cursor;
  RegisterId first_key;
  std::uint32_t key_count;
  InstructionAddress missing_target;
  IndexSeekMode mode = IndexSeekMode::kEqual;
};

enum class IndexRangeEndMode : std::uint8_t {
  kInclusive,
  kExclusive,
  kReverseInclusive,
  kReverseExclusive,
};

struct CheckIndexRangeInstruction {
  CursorId cursor;
  RegisterId first_key;
  std::uint32_t key_count;
  InstructionAddress end_target;
  IndexRangeEndMode mode = IndexRangeEndMode::kInclusive;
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
  CurrentTimeKind kind = CurrentTimeKind::kTimestamp;
  RegisterId output;
};

struct HaltConstraintInstruction {
  BytecodeConflictAction action = BytecodeConflictAction::kAbort;
  ConstantId message;
};

enum class StrictColumnType : std::uint8_t {
  kInt,
  kReal,
  kText,
  kBlob,
  kAny,
};

struct StrictTypeCheckInstruction {
  RegisterId value;
  ConstantId message;
  StrictColumnType type = StrictColumnType::kAny;
};

struct RaiseInstruction {
  BytecodeConflictAction action = BytecodeConflictAction::kIgnore;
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
  kApplyColumnAffinity,
  kAffinityPreapplied,
};

struct BuildTableRecordInstruction {
  WriteCursorId cursor;
  RegisterId first_value;
  std::uint32_t value_count;
  RegisterId output;
  TableRecordAffinityMode affinity_mode = TableRecordAffinityMode::kApplyColumnAffinity;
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
  Stat1ClearScope scope = Stat1ClearScope::kDatabase;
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

struct OpenRelationInstruction {
  RelationId relation;
};

struct InsertRelationInstruction {
  RelationId relation;
  RegisterId first_value;
  std::uint32_t value_count;
  RelationInsertMode mode = RelationInsertMode::kKeepExisting;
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
  kNoRepresentativePreference = 0,
  kKeepRepresentative = 1,
  kReplaceRepresentative = 2,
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
    StrictTypeCheckInstruction, FilterVirtualCursorInstruction>;

static_assert(sizeof(FindUniqueIndexConflictInstruction) <= 24);
static_assert(sizeof(RaiseInstruction) <= 24);
static_assert(sizeof(StrictTypeCheckInstruction) <= 24);
static_assert(sizeof(FilterVirtualCursorInstruction) <= 24);
static_assert(sizeof(Instruction) <= 32);

enum class InstructionKind : std::uint8_t {
  kHalt,
  kLoadConstant,
  kLoadParameter,
  kCopy,
  kUnary,
  kBinary,
  kApplyAffinity,
  kMustBeInteger,
  kRealAffinity,
  kRealStorageAffinity,
  kCast,
  kOpenRead,
  kOpenMutation,
  kOpenWrite,
  kClose,
  kCloseWrite,
  kRewind,
  kNext,
  kClearRowIdList,
  kAppendRowIdList,
  kRewindRowIdList,
  kNextRowIdList,
  kSeekRowId,
  kSeekTableRowId,
  kSeekIndex,
  kCheckIndexRange,
  kReadField,
  kReadRowId,
  kResolveInsertRowId,
  kCheckInsertRowId,
  kCheckUpdateRowId,
  kBuildTableRecord,
  kCheckUniqueIndex,
  kInsertIndex,
  kDeleteIndex,
  kInsertTable,
  kDeleteTable,
  kDeleteCurrentTable,
  kUpdateCurrentTable,
  kUpdateTable,
  kEnsureDatabaseInitialized,
  kCreateTableRoot,
  kCreateIndexRoot,
  kClearStat1,
  kComputeIndexStat1,
  kComputeTableStat1,
  kIncrementSchemaCookie,
  kCompare,
  kCallScalar,
  kJump,
  kJumpIf,
  kResultRow,
  kOpenSorter,
  kInsertSorter,
  kRewindSorter,
  kReadSorterField,
  kNextSorter,
  kResetSorter,
  kCloseSorter,
  kOpenTopN,
  kCheckTopN,
  kInsertTopN,
  kRewindTopN,
  kReadTopNField,
  kNextTopN,
  kResetTopN,
  kCloseTopN,
  kOpenRelation,
  kInsertRelation,
  kContainsRelation,
  kDeleteRelation,
  kRewindRelation,
  kReadRelationField,
  kNextRelation,
  kResetRelation,
  kCloseRelation,
  kCompareRecords,
  kOpenAggregate,
  kStepAggregate,
  kFinalizeAggregate,
  kResetAggregate,
  kCloseAggregate,
  kLast,
  kPrevious,
  kNullRow,
  kCallSubroutine,
  kReturnSubroutine,
  kCheckRelationLookup,
  kSealRelation,
  kSeekRelationPrefix,
  kNextRelationPrefix,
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
  kPopRelation,
  kEvaluateWindow,
  kCurrentTime,
  kHaltConstraint,
  kCheckRowIdExists,
  kFindUniqueIndexConflict,
  kDeleteConflictingRow,
  kLoadAutoIncrement,
  kUpdateAutoIncrementMax,
  kStoreAutoIncrement,
  kRaise,
  kStrictTypeCheck,
  kFilterVirtualCursor,
};

[[nodiscard]] InstructionKind InstructionKindOf(const Instruction& instruction) noexcept;
[[nodiscard]] std::string_view InstructionKindName(InstructionKind kind) noexcept;

struct ProgramInput {
  SchemaVersionRequirement schema_version;
  ProgramStatementKind statement_kind = ProgramStatementKind::kSelect;
  ProgramTransactionAccess transaction_access = ProgramTransactionAccess::kRead;
  ProgramRollbackMode rollback_mode = ProgramRollbackMode::kTransaction;
  ProgramWriteEffects write_effects{};
  MutationResultMetadata mutation_result{};
  std::uint32_t register_count = 0;
  std::uint32_t parameter_count = 0;
  std::uint32_t once_site_count = 0;
  bool requires_database_snapshot = false;
  std::vector<SqlValue> constants;
  std::vector<std::string> symbols;
  std::vector<ReadCursorDescriptor> cursors;
  std::vector<WriteCursorDescriptor> write_cursors;
  std::vector<OrderingRecordDescriptor> sorters;
  std::vector<OrderingRecordDescriptor> top_ns;
  std::vector<OrderingRecordDescriptor> relations;
  std::vector<RecordComparisonDescriptor> record_comparisons;
  std::vector<ResultColumnMetadata> result_columns;
  std::vector<Instruction> instructions;
  std::vector<AggregateDescriptor> aggregates;
  std::vector<WindowDescriptor> windows;
  std::vector<ConflictDeleteDescriptor> conflict_deletes;
  std::vector<SubroutineDescriptor> subroutines;
  std::vector<CoroutineDescriptor> coroutines;
};

struct ProgramLimits {
  std::size_t maximum_instructions = 250'000'000;
  std::size_t maximum_registers = 1'000'000;
  std::size_t maximum_cursors = 100'000;
  std::size_t maximum_sorters = 100'000;
  std::size_t maximum_top_ns = 100'000;
  std::size_t maximum_relations = 100'000;
  std::size_t maximum_record_comparisons = 100'000;
  std::size_t maximum_parameters = 32'766;
  std::size_t maximum_constants = 1'000'000;
  std::size_t maximum_symbols = 1'000'000;
  std::size_t maximum_result_columns = 2'000;
  std::size_t maximum_labels = 10'000'000;
  std::size_t maximum_owned_bytes = 1'000'000'000;
  std::size_t maximum_analysis_words = 16'000'000;
  std::size_t maximum_analysis_edge_words = 250'000'000;
  std::size_t maximum_aggregates = 100'000;
};

enum class ProgramErrorCode : std::uint8_t {
  kEmptyProgram,
  kInstructionLimitExceeded,
  kRegisterLimitExceeded,
  kCursorLimitExceeded,
  kSorterLimitExceeded,
  kTopNLimitExceeded,
  kRelationLimitExceeded,
  kRecordComparisonLimitExceeded,
  kParameterLimitExceeded,
  kConstantLimitExceeded,
  kSymbolLimitExceeded,
  kResultColumnLimitExceeded,
  kLabelLimitExceeded,
  kOwnedBytesLimitExceeded,
  kAnalysisLimitExceeded,
  kAnalysisWorkLimitExceeded,
  kInvalidRootPage,
  kInvalidCursorDescriptor,
  kInvalidExecutionMetadata,
  kInvalidRegister,
  kInvalidRegisterRange,
  kInvalidParameter,
  kInvalidConstant,
  kInvalidSymbol,
  kInvalidCursor,
  kInvalidSorter,
  kInvalidTopN,
  kInvalidRelation,
  kInvalidRecordComparison,
  kInvalidOrderingDescriptor,
  kInvalidField,
  kInvalidBranchTarget,
  kInvalidEnumValue,
  kInvalidText,
  kResultShapeMismatch,
  kBranchRequiresLabel,
  kInvalidBuilder,
  kForeignLabel,
  kInvalidLabel,
  kLabelAlreadyBound,
  kUnboundLabel,
  kLabelTargetOutOfRange,
  kUninitializedRegister,
  kCursorAlreadyOpen,
  kCursorAlreadyClosed,
  kCursorNotOpen,
  kCursorNotPositioned,
  kCursorStateConflict,
  kCapabilityAlreadyOpen,
  kCapabilityAlreadyClosed,
  kCapabilityNotOpen,
  kCapabilityNotWriting,
  kCapabilityNotPositioned,
  kCapabilityStateConflict,
  kTopNCandidatePending,
  kTopNCandidateRequired,
  kRowIdOperationRequiresRowIdTable,
  kIndexOperationRequiresIndex,
  kFallthroughPastEnd,
  kUnreachableInstruction,
  kAggregateLimitExceeded,
  kInvalidAggregate,
  kInvalidAggregateDescriptor,
  kInvalidSubroutine,
  kInvalidSubroutineDescriptor,
  kRecursiveSubroutine,
  kInvalidSubroutineControl,
  InvalidCoroutine,
  InvalidCoroutineDescriptor,
  InvalidCoroutineControl,
  UninitializedCoroutine,
  CoroutineStateConflict,
  CoroutineRegisterConflict,
  InvalidOnceSite,
};

struct ProgramError {
  static constexpr std::size_t kNoInstruction = static_cast<std::size_t>(-1);

  ProgramErrorCode code;
  std::size_t instruction = kNoInstruction;
  std::uint64_t detail = 0;

  [[nodiscard]] ErrorCode base_error_code() const noexcept;

  constexpr auto operator<=>(const ProgramError&) const noexcept = default;
};

template <typename T>
using ProgramResult = std::expected<T, ProgramError>;

struct ProgramVerificationMetrics {
  std::size_t owned_bytes = 0;
  std::size_t analysis_words = 0;
  std::size_t processed_edge_words = 0;
  std::size_t reachable_instruction_count = 0;
  std::size_t maximum_subroutine_depth = 0;

  constexpr auto operator<=>(const ProgramVerificationMetrics&) const noexcept = default;
};

[[nodiscard]] ProgramResult<ProgramVerificationMetrics> VerifyProgram(const ProgramInput& input,
                                                                      ProgramLimits limits = {});

class BytecodeProgram final {
 public:
  BytecodeProgram(const BytecodeProgram&) = delete;
  BytecodeProgram& operator=(const BytecodeProgram&) = delete;
  BytecodeProgram(BytecodeProgram&&) noexcept = default;
  BytecodeProgram& operator=(BytecodeProgram&&) noexcept = default;
  ~BytecodeProgram() = default;

  [[nodiscard]] static ProgramResult<BytecodeProgram> Create(const ProgramInput& input,
                                                             ProgramLimits limits = {});
  [[nodiscard]] static ProgramResult<BytecodeProgram> Create(ProgramInput&& input,
                                                             ProgramLimits limits = {});

  [[nodiscard]] const SchemaVersionRequirement& schema_version() const noexcept {
    return input_.schema_version;
  }
  [[nodiscard]] ProgramStatementKind statement_kind() const noexcept {
    return input_.statement_kind;
  }
  [[nodiscard]] bool read_only() const noexcept {
    return input_.statement_kind == ProgramStatementKind::kSelect;
  }
  [[nodiscard]] ProgramTransactionAccess transaction_access() const noexcept {
    return input_.transaction_access;
  }
  [[nodiscard]] ProgramRollbackMode rollback_mode() const noexcept { return input_.rollback_mode; }
  [[nodiscard]] ProgramWriteEffects write_effects() const noexcept { return input_.write_effects; }
  [[nodiscard]] bool uses_statement_journal() const noexcept {
    return input_.transaction_access == ProgramTransactionAccess::kWrite &&
           input_.write_effects.multi_write && input_.write_effects.may_abort;
  }
  [[nodiscard]] const MutationResultMetadata& mutation_result() const noexcept {
    return input_.mutation_result;
  }
  [[nodiscard]] std::uint32_t register_count() const noexcept { return input_.register_count; }
  [[nodiscard]] std::uint32_t parameter_count() const noexcept { return input_.parameter_count; }
  [[nodiscard]] std::uint32_t once_site_count() const noexcept { return input_.once_site_count; }
  [[nodiscard]] bool requires_database_snapshot() const noexcept {
    return input_.requires_database_snapshot;
  }
  [[nodiscard]] bool uses_extra_databases() const noexcept {
    for (const ReadCursorDescriptor& c : input_.cursors) {
      if (c.database_index != 0U) {
        return true;
      }
    }
    for (const WriteCursorDescriptor& wc : input_.write_cursors) {
      if (wc.database_index != 0U) {
        return true;
      }
    }
    return false;
  }
  [[nodiscard]] bool writes_database(std::uint16_t database_index) const noexcept {
    if (input_.transaction_access != ProgramTransactionAccess::kWrite) {
      return false;
    }
    for (const WriteCursorDescriptor& wc : input_.write_cursors) {
      if (wc.database_index == database_index) {
        return true;
      }
    }
    for (const Instruction& inst : input_.instructions) {
      if (const auto* mut = std::get_if<OpenMutationCursorInstruction>(&inst); mut != nullptr) {
        if (input_.cursors[mut->cursor.value()].database_index == database_index) {
          return true;
        }
      } else if (const auto* init = std::get_if<EnsureDatabaseInitializedInstruction>(&inst);
                 init != nullptr) {
        if (init->database_index == database_index) {
          return true;
        }
      } else if (const auto* ct = std::get_if<CreateTableRootInstruction>(&inst); ct != nullptr) {
        if (ct->database_index == database_index) {
          return true;
        }
      } else if (const auto* ci = std::get_if<CreateIndexRootInstruction>(&inst); ci != nullptr) {
        if (ci->database_index == database_index) {
          return true;
        }
      } else if (const auto* inc = std::get_if<IncrementSchemaCookieInstruction>(&inst);
                 inc != nullptr) {
        if (inc->database_index == database_index) {
          return true;
        }
      }
    }
    return false;
  }
  [[nodiscard]] std::optional<std::uint16_t> extra_write_database_index() const noexcept {
    if (input_.transaction_access != ProgramTransactionAccess::kWrite) {
      return std::nullopt;
    }
    for (const WriteCursorDescriptor& wc : input_.write_cursors) {
      if (wc.database_index != 0U) {
        return wc.database_index;
      }
    }
    for (const Instruction& inst : input_.instructions) {
      if (const auto* mut = std::get_if<OpenMutationCursorInstruction>(&inst); mut != nullptr) {
        const std::uint16_t idx = input_.cursors[mut->cursor.value()].database_index;
        if (idx != 0U) {
          return idx;
        }
      } else if (const auto* init = std::get_if<EnsureDatabaseInitializedInstruction>(&inst);
                 init != nullptr && init->database_index != 0U) {
        return init->database_index;
      } else if (const auto* ct = std::get_if<CreateTableRootInstruction>(&inst);
                 ct != nullptr && ct->database_index != 0U) {
        return ct->database_index;
      } else if (const auto* ci = std::get_if<CreateIndexRootInstruction>(&inst);
                 ci != nullptr && ci->database_index != 0U) {
        return ci->database_index;
      } else if (const auto* inc = std::get_if<IncrementSchemaCookieInstruction>(&inst);
                 inc != nullptr && inc->database_index != 0U) {
        return inc->database_index;
      }
    }
    return std::nullopt;
  }
  [[nodiscard]] bool writes_main_database() const noexcept {
    if (input_.transaction_access != ProgramTransactionAccess::kWrite) {
      return false;
    }
    return writes_database(0U) || !uses_extra_databases();
  }
  [[nodiscard]] std::span<const SqlValue> constants() const noexcept { return input_.constants; }
  [[nodiscard]] std::span<const std::string> symbols() const noexcept { return input_.symbols; }
  [[nodiscard]] std::span<const ReadCursorDescriptor> cursors() const noexcept {
    return input_.cursors;
  }
  [[nodiscard]] std::span<const WriteCursorDescriptor> write_cursors() const noexcept {
    return input_.write_cursors;
  }
  [[nodiscard]] std::span<const OrderingRecordDescriptor> sorters() const noexcept {
    return input_.sorters;
  }
  [[nodiscard]] std::span<const OrderingRecordDescriptor> top_ns() const noexcept {
    return input_.top_ns;
  }
  [[nodiscard]] std::span<const OrderingRecordDescriptor> relations() const noexcept {
    return input_.relations;
  }
  [[nodiscard]] std::span<const RecordComparisonDescriptor> record_comparisons() const noexcept {
    return input_.record_comparisons;
  }
  [[nodiscard]] std::span<const ResultColumnMetadata> result_columns() const noexcept {
    return input_.result_columns;
  }
  [[nodiscard]] std::span<const Instruction> instructions() const noexcept {
    return input_.instructions;
  }
  [[nodiscard]] std::span<const AggregateDescriptor> aggregates() const noexcept {
    return input_.aggregates;
  }
  [[nodiscard]] std::span<const WindowDescriptor> windows() const noexcept {
    return input_.windows;
  }
  [[nodiscard]] std::span<const ConflictDeleteDescriptor> conflict_deletes() const noexcept {
    return input_.conflict_deletes;
  }
  [[nodiscard]] std::span<const SubroutineDescriptor> subroutines() const noexcept {
    return input_.subroutines;
  }
  [[nodiscard]] std::span<const CoroutineDescriptor> coroutines() const noexcept {
    return input_.coroutines;
  }
  [[nodiscard]] const ProgramVerificationMetrics& verification_metrics() const noexcept {
    return metrics_;
  }

  [[nodiscard]] const SqlValue& constant(ConstantId id) const noexcept;
  [[nodiscard]] std::string_view symbol(SymbolId id) const noexcept;
  [[nodiscard]] const ReadCursorDescriptor& cursor(CursorId id) const noexcept;
  [[nodiscard]] const WriteCursorDescriptor& write_cursor(WriteCursorId id) const noexcept;
  [[nodiscard]] const OrderingRecordDescriptor& sorter(SorterId id) const noexcept;
  [[nodiscard]] const OrderingRecordDescriptor& top_n(TopNId id) const noexcept;
  [[nodiscard]] const OrderingRecordDescriptor& relation(RelationId id) const noexcept;
  [[nodiscard]] std::optional<CursorId> relation_borrower(RelationId id) const noexcept {
    return relation_borrowers_.empty() ? std::nullopt : relation_borrowers_[id.value()];
  }
  [[nodiscard]] const RecordComparisonDescriptor& record_comparison(
      RecordComparisonId id) const noexcept;
  [[nodiscard]] const Instruction& instruction(InstructionAddress address) const noexcept;
  [[nodiscard]] const AggregateDescriptor& aggregate(AggregateId id) const noexcept;
  [[nodiscard]] const WindowDescriptor& window(WindowId id) const noexcept;
  [[nodiscard]] const ConflictDeleteDescriptor& conflict_delete(ConflictDeleteId id) const noexcept;
  [[nodiscard]] const SubroutineDescriptor& subroutine(SubroutineId id) const noexcept;
  [[nodiscard]] const CoroutineDescriptor& coroutine(CoroutineId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_parent(CoroutineId id) const noexcept;
  [[nodiscard]] bool coroutine_contains(CoroutineId parent, CoroutineId child) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(CursorId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(SorterId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(TopNId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(RelationId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(AggregateId id) const noexcept;

 private:
  BytecodeProgram(ProgramInput input, ProgramVerificationMetrics metrics,
                  std::vector<std::optional<CursorId>> relation_borrowers,
                  std::vector<std::optional<std::uint32_t>> coroutine_ownership) noexcept
      : input_(std::move(input)),
        metrics_(metrics),
        relation_borrowers_(std::move(relation_borrowers)),
        coroutine_ownership_(std::move(coroutine_ownership)) {}

  [[nodiscard]] std::optional<CoroutineId> coroutine_owner_at(std::size_t offset) const noexcept;

  ProgramInput input_;
  ProgramVerificationMetrics metrics_;
  std::vector<std::optional<CursorId>> relation_borrowers_;
  std::vector<std::optional<std::uint32_t>> coroutine_ownership_;
};

class Label final {
 public:
  constexpr auto operator<=>(const Label&) const noexcept = default;

 private:
  friend class ProgramBuilder;

  constexpr Label(std::uint64_t owner, std::uint32_t index) noexcept
      : owner_(owner), index_(index) {}

  std::uint64_t owner_;
  std::uint32_t index_;
};

class ProgramBuilder final {
 public:
  ProgramBuilder(const ProgramBuilder&) = delete;
  ProgramBuilder& operator=(const ProgramBuilder&) = delete;
  ProgramBuilder(ProgramBuilder&& other) noexcept;
  ProgramBuilder& operator=(ProgramBuilder&& other) noexcept;
  ~ProgramBuilder() = default;

  [[nodiscard]] static ProgramResult<ProgramBuilder> Create(SchemaVersionRequirement schema_version,
                                                            ProgramResourceCounts resources,
                                                            ProgramLimits limits = {});

  [[nodiscard]] ProgramResult<RegisterId> AllocateRegisters(std::size_t count);
  [[nodiscard]] ProgramResult<OnceId> AddOnceSite();
  [[nodiscard]] ProgramResult<ConstantId> AddConstant(SqlValue value);
  [[nodiscard]] ProgramResult<SymbolId> AddSymbol(std::string symbol);
  [[nodiscard]] ProgramResult<CursorId> AddCursor(ReadCursorDescriptor cursor);
  [[nodiscard]] ProgramResult<WriteCursorId> AddWriteCursor(WriteCursorDescriptor cursor);
  [[nodiscard]] ProgramResult<SorterId> AddSorter(OrderingRecordDescriptor sorter);
  [[nodiscard]] ProgramResult<TopNId> AddTopN(OrderingRecordDescriptor top_n);
  [[nodiscard]] ProgramResult<RelationId> AddRelation(OrderingRecordDescriptor relation);
  [[nodiscard]] ProgramResult<RecordComparisonId> AddRecordComparison(
      RecordComparisonDescriptor comparison);
  [[nodiscard]] ProgramResult<AggregateId> AddAggregate(AggregateDescriptor aggregate);
  [[nodiscard]] ProgramResult<WindowId> AddWindow(WindowDescriptor window);
  [[nodiscard]] ProgramResult<ConflictDeleteId> AddConflictDelete(
      ConflictDeleteDescriptor descriptor);
  [[nodiscard]] ProgramResult<SubroutineId> AddSubroutine(
      Label entry, Label last, SubroutineKind kind = SubroutineKind::kValue);
  [[nodiscard]] ProgramResult<CoroutineId> AddCoroutine(Label entry, Label last,
                                                        RegisterId first_output,
                                                        std::uint32_t output_count,
                                                        CoroutineKind kind = CoroutineKind::Value);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitResumeCoroutine(
      CoroutineId coroutine, Label exhausted_target,
      std::optional<RegisterId> first_destination = {});
  [[nodiscard]] ProgramResult<void> SetExecutionMetadata(
      ProgramStatementKind statement_kind, ProgramTransactionAccess transaction_access,
      ProgramRollbackMode rollback_mode, MutationResultMetadata mutation_result = {},
      ProgramWriteEffects write_effects = {});
  [[nodiscard]] ProgramResult<void> MarkMayAbort();
  [[nodiscard]] ProgramResult<void> RequireDatabaseSnapshot();
  [[nodiscard]] ProgramResult<void> ReserveInstructionCapacity(std::size_t count);
  [[nodiscard]] ProgramResult<void> ReserveLabelCapacity(std::size_t count);

  [[nodiscard]] ProgramResult<Label> CreateLabel();
  [[nodiscard]] ProgramResult<void> BindLabel(Label label);

  [[nodiscard]] ProgramResult<InstructionAddress> Append(Instruction instruction);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewind(CursorId cursor, Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitFilterVirtualCursor(
      CursorId cursor, std::int32_t idx_num, std::optional<SymbolId> idx_str,
      RegisterId first_argument, std::uint16_t argument_count, Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNext(CursorId cursor, Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitLast(CursorId cursor, Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitPrevious(CursorId cursor,
                                                               Label previous_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewindRowIdList(RegisterId output,
                                                                      Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextRowIdList(RegisterId output,
                                                                    Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewindSorter(SorterId sorter,
                                                                   Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextSorter(SorterId sorter,
                                                                 Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckTopN(TopNId top_n, RegisterId first_key,
                                                                std::uint32_t key_count,
                                                                Label rejected_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewindTopN(TopNId top_n, Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextTopN(TopNId top_n, Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitInsertRelation(RelationId relation,
                                                                     RegisterId first_value,
                                                                     std::uint32_t value_count,
                                                                     RelationInsertMode mode,
                                                                     Label duplicate_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitContainsRelation(RelationId relation,
                                                                       RegisterId first_key,
                                                                       std::uint32_t key_count,
                                                                       Label found_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewindRelation(RelationId relation,
                                                                     Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextRelation(RelationId relation,
                                                                   Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitPopRelation(RelationId relation,
                                                                  RegisterId first_output,
                                                                  std::uint32_t output_count,
                                                                  Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckRelationLookup(RelationId relation,
                                                                          Label ready_target,
                                                                          Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckRelationMembership(RelationId relation,
                                                                              Label ready_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitProbeRelationMembership(RelationId relation,
                                                                              RegisterId key,
                                                                              Label found_target,
                                                                              Label missing_target,
                                                                              Label null_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitSeekRelationPrefix(CursorId cursor,
                                                                         RegisterId first_key,
                                                                         std::uint32_t key_count,
                                                                         Label missing_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextRelationPrefix(CursorId cursor,
                                                                         RegisterId first_key,
                                                                         std::uint32_t key_count,
                                                                         Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitSeekRowId(
      CursorId cursor, RegisterId key, Label missing_target,
      RowIdSeekMode mode = RowIdSeekMode::kEqual);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitSeekIndex(
      CursorId cursor, RegisterId first_key, std::uint32_t key_count, Label missing_target,
      IndexSeekMode mode = IndexSeekMode::kEqual);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckIndexRange(
      CursorId cursor, RegisterId first_key, std::uint32_t key_count, Label end_target,
      IndexRangeEndMode mode = IndexRangeEndMode::kInclusive);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitDeleteCurrentTable(CursorId cursor,
                                                                         Label exhausted_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckRowIdExists(
      WriteCursorId cursor, RegisterId rowid, std::optional<RegisterId> ignored_rowid,
      Label not_found_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitFindUniqueIndexConflict(
      WriteCursorId cursor, RegisterId first_key, std::optional<RegisterId> ignored_rowid,
      RegisterId conflict_rowid_output, Label no_conflict_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitJump(Label target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitJumpIf(RegisterId input,
                                                             JumpCondition condition, Label target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitOnce(OnceId site, Label already_seen_target);

  [[nodiscard]] ProgramResult<BytecodeProgram> Build(
      std::vector<ResultColumnMetadata> result_columns) &&;

 private:
  struct PendingRewind {
    CursorId cursor;
    Label target;
  };
  struct PendingFilterVirtualCursor {
    CursorId cursor;
    std::int32_t idx_num = 0;
    SymbolId idx_str;
    bool has_idx_str = false;
    RegisterId first_argument;
    std::uint16_t argument_count = 0;
    Label target;
  };
  struct PendingNext {
    CursorId cursor;
    Label target;
  };
  struct PendingLast {
    CursorId cursor;
    Label target;
  };
  struct PendingPrevious {
    CursorId cursor;
    Label target;
  };
  struct PendingRewindRowIdList {
    RegisterId output;
    Label target;
  };
  struct PendingNextRowIdList {
    RegisterId output;
    Label target;
  };
  struct PendingRewindSorter {
    SorterId sorter;
    Label target;
  };
  struct PendingNextSorter {
    SorterId sorter;
    Label target;
  };
  struct PendingCheckTopN {
    TopNId top_n;
    RegisterId first_key;
    std::uint32_t key_count;
    Label target;
  };
  struct PendingRewindTopN {
    TopNId top_n;
    Label target;
  };
  struct PendingNextTopN {
    TopNId top_n;
    Label target;
  };
  struct PendingInsertRelation {
    RelationId relation;
    RegisterId first_value;
    std::uint32_t value_count;
    RelationInsertMode mode;
    Label target;
  };
  struct PendingContainsRelation {
    RelationId relation;
    RegisterId first_key;
    std::uint32_t key_count;
    Label target;
  };
  struct PendingRewindRelation {
    RelationId relation;
    Label target;
  };
  struct PendingNextRelation {
    RelationId relation;
    Label target;
  };
  struct PendingPopRelation {
    RelationId relation;
    RegisterId first_output;
    std::uint32_t output_count;
    Label target;
  };
  struct PendingCheckRelationLookup {
    RelationId relation;
    Label ready_target;
    Label empty_target;
  };
  struct PendingCheckRelationMembership {
    RelationId relation;
    Label ready_target;
  };
  struct PendingProbeRelationMembership {
    RelationId relation;
    RegisterId key;
    Label found_target;
    Label missing_target;
    Label null_target;
  };
  struct PendingSeekRelationPrefix {
    CursorId cursor;
    RegisterId first_key;
    std::uint32_t key_count;
    Label target;
  };
  struct PendingNextRelationPrefix {
    CursorId cursor;
    RegisterId first_key;
    std::uint32_t key_count;
    Label target;
  };
  struct PendingSeekRowId {
    CursorId cursor;
    RegisterId key;
    Label target;
    RowIdSeekMode mode;
  };
  struct PendingSeekIndex {
    CursorId cursor;
    RegisterId first_key;
    std::uint32_t key_count;
    Label target;
    IndexSeekMode mode;
  };
  struct PendingCheckIndexRange {
    CursorId cursor;
    RegisterId first_key;
    std::uint32_t key_count;
    Label target;
    IndexRangeEndMode mode;
  };
  struct PendingDeleteCurrentTable {
    CursorId cursor;
    Label target;
  };
  struct PendingCheckRowIdExists {
    WriteCursorId cursor;
    RegisterId rowid;
    std::optional<RegisterId> ignored_rowid{};
    Label target;
  };
  struct PendingFindUniqueIndexConflict {
    WriteCursorId cursor;
    RegisterId first_key;
    std::optional<RegisterId> ignored_rowid{};
    RegisterId conflict_rowid_output;
    Label target;
  };
  struct PendingJump {
    Label target;
  };
  struct PendingJumpIf {
    RegisterId input;
    JumpCondition condition;
    Label target;
  };
  struct PendingOnce {
    OnceId site;
    Label target;
  };
  struct PendingSubroutine {
    Label entry;
    Label last;
    SubroutineKind kind;
  };

  struct PendingResumeCoroutine {
    CoroutineId coroutine;
    Label target;
    std::optional<RegisterId> first_destination{};
  };

  struct PendingCoroutine {
    Label entry;
    Label last;
    RegisterId first_output;
    std::uint32_t output_count;
    CoroutineKind kind;
  };

  using PendingInstruction =
      std::variant<Instruction, PendingRewind, PendingFilterVirtualCursor, PendingNext, PendingLast,
                   PendingPrevious, PendingRewindRowIdList, PendingNextRowIdList,
                   PendingRewindSorter, PendingNextSorter, PendingCheckTopN, PendingRewindTopN,
                   PendingNextTopN, PendingInsertRelation, PendingContainsRelation,
                   PendingRewindRelation, PendingNextRelation, PendingPopRelation, PendingSeekRowId,
                   PendingSeekIndex, PendingCheckIndexRange, PendingDeleteCurrentTable,
                   PendingCheckRowIdExists, PendingFindUniqueIndexConflict, PendingJump,
                   PendingJumpIf, PendingCheckRelationLookup, PendingSeekRelationPrefix,
                   PendingNextRelationPrefix, PendingResumeCoroutine,
                   PendingCheckRelationMembership, PendingProbeRelationMembership, PendingOnce>;

  ProgramBuilder(std::uint64_t owner, SchemaVersionRequirement schema_version,
                 ProgramResourceCounts resources, ProgramLimits limits) noexcept;

  [[nodiscard]] ProgramResult<void> CheckLabel(Label label) const noexcept;
  [[nodiscard]] ProgramResult<void> CheckUsable() const noexcept;
  [[nodiscard]] ProgramResult<InstructionAddress> AppendPending(PendingInstruction instruction);
  [[nodiscard]] ProgramResult<void> ReserveOwnedBytes(std::size_t bytes) noexcept;

  std::uint64_t owner_;
  ProgramLimits limits_;
  std::size_t owned_bytes_ = 0;
  ProgramInput input_;
  std::vector<PendingInstruction> pending_;
  std::vector<std::size_t> label_addresses_;
  std::vector<PendingSubroutine> subroutine_regions_;
  std::vector<PendingCoroutine> coroutine_regions_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BYTECODE_PROGRAM_HPP_
