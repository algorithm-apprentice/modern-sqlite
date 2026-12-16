#ifndef MODERN_SQLITE_BYTECODE_PROGRAM_HPP_
#define MODERN_SQLITE_BYTECODE_PROGRAM_HPP_

#include <array>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/result_column_metadata.hpp"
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

using InstructionAddress = BytecodeId<struct InstructionAddressTag>;
using RegisterId = BytecodeId<struct RegisterIdTag>;
using CursorId = BytecodeId<struct CursorIdTag>;
using WriteCursorId = BytecodeId<struct WriteCursorIdTag>;
using SorterId = BytecodeId<struct SorterIdTag>;
using TopNId = BytecodeId<struct TopNIdTag>;
using HashGroupId = BytecodeId<struct HashGroupIdTag>;
using HashJoinId = BytecodeId<struct HashJoinIdTag>;
using RelationId = BytecodeId<struct RelationIdTag>;
using RecordComparisonId = BytecodeId<struct RecordComparisonIdTag>;
using AggregateId = BytecodeId<struct AggregateIdTag>;
using WindowId = BytecodeId<struct WindowIdTag>;
using ConflictDeleteId = BytecodeId<struct ConflictDeleteIdTag>;
using ParameterId = BytecodeId<struct ParameterIdTag>;
using ConstantId = BytecodeId<struct ConstantIdTag>;
using SymbolId = BytecodeId<struct SymbolIdTag>;
using RootPageNumber = BytecodeId<struct RootPageNumberTag>;
using CursorFieldId = BytecodeId<struct CursorFieldIdTag>;
using SubroutineId = BytecodeId<struct SubroutineIdTag>;
using CoroutineId = BytecodeId<struct CoroutineIdTag>;
using OnceId = BytecodeId<struct OnceIdTag>;

enum class SubroutineKind : std::uint8_t {
  Value,
  Read,
};

struct SubroutineDescriptor {
  InstructionAddress entry;
  InstructionAddress end;
  SubroutineKind kind = SubroutineKind::Value;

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
  RowIdTable,
  Index,
  EphemeralIndex,
  EphemeralTable,
  VirtualTable,
};

enum class WriteCursorStorageKind : std::uint8_t {
  RowIdTable,
  Index,
};

enum class ProgramStatementKind : std::uint8_t {
  Select,
  Insert,
  Update,
  Delete,
  CreateTable,
  CreateIndex,
  SchemaDdl,
  Analyze,
};

enum class ProgramTransactionAccess : std::uint8_t {
  Read,
  Write,
};

enum class ProgramRollbackMode : std::uint8_t {
  TransactionScope,
  StatementScope,
};

struct ProgramWriteEffects {
  bool multi_write = false;
  bool may_abort = false;

  constexpr bool operator==(const ProgramWriteEffects&) const noexcept = default;
};

enum class CursorFieldSourceKind : std::uint8_t {
  RecordField,
  RowId,
  Null,
};

enum class MissingFieldValueKind : std::uint8_t {
  Null,
  Constant,
  Unsupported,
};

using BytecodeSortOrder = SortDirection;
using BytecodeNullPlacement = NullPlacement;

enum class UnaryOperation : std::uint8_t {
  Negate,
  BitwiseNot,
  LogicalNot,
};

enum class BinaryOperation : std::uint8_t {
  Add,
  Subtract,
  Multiply,
  Divide,
  Remainder,
  Concatenate,
  BitwiseAnd,
  BitwiseOr,
  ShiftLeft,
  ShiftRight,
  LogicalAnd,
  LogicalOr,
};

enum class JumpCondition : std::uint8_t {
  IfTrue,
  IfFalse,
  IfTrueOrNull,
  IfFalseOrNull,
  IfNull,
  IfNotNull,
};

enum class Stat1ClearScope : std::uint8_t {
  Database,
  Table,
  Index,
};

enum class Stat1IndexPolicy : std::uint8_t {
  Ordinary,
  UniqueNullable,
  UniqueNotNull,
  PrimaryWithoutRowid,
};

enum class RelationInsertMode : std::uint8_t {
  KeepExisting,
  ReplaceExisting,
};

enum class RelationPurpose : std::uint8_t {
  Membership,
  Lookup,
  OrderedLookup,
  ReusableMembership,
  ScopedMembership,
  Materialized,
  Queue,
};

struct CursorFieldSource {
  CursorFieldSourceKind kind;
  std::uint32_t record_field;
  MissingFieldValueKind missing_value_kind = MissingFieldValueKind::Null;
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
  BytecodeSortOrder order = BytecodeSortOrder::Ascending;
  BytecodeNullPlacement null_placement = BytecodeNullPlacement::First;

  constexpr auto operator<=>(const OrderingColumnMetadata&) const noexcept = default;
};

struct OrderingRecordDescriptor {
  std::uint32_t field_count = 0;
  std::uint32_t key_field_count = 0;
  std::vector<OrderingColumnMetadata> key_columns;
  RelationPurpose relation_purpose = RelationPurpose::Membership;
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
  bool defer_integer_overflow = false;

  constexpr auto operator<=>(const AggregateDescriptor&) const noexcept = default;
};

struct HashGroupDescriptor {
  std::vector<OrderingColumnMetadata> key_columns{};
  std::uint32_t representative_count = 0;
  std::vector<AggregateDescriptor> aggregates{};
  std::vector<std::uint8_t> aggregate_has_filter{};
  std::uint32_t step_value_count = 0;

  [[nodiscard]] std::size_t output_field_count() const noexcept {
    return key_columns.size() + static_cast<std::size_t>(representative_count) + aggregates.size();
  }
};

struct HashJoinDescriptor {
  std::vector<OrderingColumnMetadata> key_columns{};
  std::vector<std::uint8_t> key_reject_null{};
  std::uint32_t payload_field_count = 0;
  bool check_deferred_overflow = false;

  [[nodiscard]] std::size_t total_field_count() const noexcept {
    return key_columns.size() + static_cast<std::size_t>(payload_field_count);
  }
};

enum class BytecodeWindowFunctionKind : std::uint8_t {
  Aggregate,
  RowNumber,
  Rank,
  DenseRank,
  PercentRank,
  CumeDist,
  Ntile,
  FirstValue,
  LastValue,
  NthValue,
  Lag,
  Lead,
};

enum class BytecodeWindowFrameUnits : std::uint8_t {
  Range,
  Rows,
  Groups,
};

enum class BytecodeWindowFrameBoundKind : std::uint8_t {
  UnboundedPreceding,
  Preceding,
  CurrentRow,
  Following,
  UnboundedFollowing,
};

enum class BytecodeWindowFrameExclude : std::uint8_t {
  NoOthers,
  CurrentRow,
  Group,
  Ties,
};

struct WindowColumnKeyDescriptor {
  std::uint32_t field_index = 0;
  SymbolId collation{0};
  BytecodeSortOrder order = BytecodeSortOrder::Ascending;
  BytecodeNullPlacement null_placement = BytecodeNullPlacement::First;

  constexpr auto operator<=>(const WindowColumnKeyDescriptor&) const noexcept = default;
};

struct WindowInvocationDescriptor {
  BytecodeWindowFunctionKind kind = BytecodeWindowFunctionKind::Aggregate;
  std::optional<SymbolId> aggregate_function{};
  SymbolId aggregate_collation{0};
  std::vector<WindowColumnKeyDescriptor> partition_by{};
  std::vector<WindowColumnKeyDescriptor> order_by{};
  std::vector<std::uint32_t> argument_fields{};
  std::optional<std::uint32_t> filter_field{};
  BytecodeWindowFrameUnits frame_units = BytecodeWindowFrameUnits::Range;
  BytecodeWindowFrameBoundKind start_kind = BytecodeWindowFrameBoundKind::UnboundedPreceding;
  std::optional<std::uint32_t> start_bound_slot{};
  BytecodeWindowFrameBoundKind end_kind = BytecodeWindowFrameBoundKind::CurrentRow;
  std::optional<std::uint32_t> end_bound_slot{};
  BytecodeWindowFrameExclude exclude = BytecodeWindowFrameExclude::NoOthers;
};

struct WindowDescriptor {
  std::uint32_t input_field_count = 0;
  std::uint32_t passthrough_count = 0;
  std::uint32_t bound_count = 0;
  std::vector<WindowInvocationDescriptor> invocations{};
};

enum class BytecodeConflictAction : std::uint8_t {
  Abort,
  Rollback,
  Fail,
  Ignore,
};

enum class CurrentTimeKind : std::uint8_t {
  Date,
  Time,
  Timestamp,
};

struct ConflictDeleteIndexEntry {
  WriteCursorId index_cursor;
  // Nullopt means table rowid; otherwise 0-based table column index.
  std::vector<std::optional<std::uint32_t>> term_columns{};
  bool partial = false;
  bool has_virtual_column = false;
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
  TypeAffinity affinity = TypeAffinity::None;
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
  bool emits_update_hook = false;
  bool without_rowid_index = false;
  WriteCursorStorageKind storage = WriteCursorStorageKind::RowIdTable;
  std::uint16_t database_index = 0;
};

struct MutationResultMetadata {
  bool publishes_changes = false;
  bool publishes_last_insert_rowid = false;
  std::string target_schema_name{};
  std::string target_table_name{};

  [[nodiscard]] bool operator==(const MutationResultMetadata&) const noexcept = default;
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

template <typename T>
[[nodiscard]] constexpr const T& InstructionGet(const Instruction& instruction) {
  static_assert(kInstructionIndex<T> < std::variant_size_v<Instruction>);
  return std::get<kInstructionIndex<T>>(instruction);
}

template <typename T>
[[nodiscard]] constexpr T& InstructionGet(Instruction& instruction) {
  static_assert(kInstructionIndex<T> < std::variant_size_v<Instruction>);
  return std::get<kInstructionIndex<T>>(instruction);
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

struct ProgramInput {
  SchemaVersionRequirement schema_version;
  ProgramStatementKind statement_kind = ProgramStatementKind::Select;
  ProgramTransactionAccess transaction_access = ProgramTransactionAccess::Read;
  ProgramRollbackMode rollback_mode = ProgramRollbackMode::TransactionScope;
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
  std::vector<HashGroupDescriptor> hash_groups;
  std::vector<HashJoinDescriptor> hash_joins;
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
  std::size_t maximum_hash_groups = 100'000;
  std::size_t maximum_hash_joins = 100'000;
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
  EmptyProgram,
  InstructionLimitExceeded,
  RegisterLimitExceeded,
  CursorLimitExceeded,
  SorterLimitExceeded,
  TopNLimitExceeded,
  RelationLimitExceeded,
  RecordComparisonLimitExceeded,
  ParameterLimitExceeded,
  ConstantLimitExceeded,
  SymbolLimitExceeded,
  ResultColumnLimitExceeded,
  LabelLimitExceeded,
  OwnedBytesLimitExceeded,
  AnalysisLimitExceeded,
  AnalysisWorkLimitExceeded,
  InvalidRootPage,
  InvalidCursorDescriptor,
  InvalidExecutionMetadata,
  InvalidRegister,
  InvalidRegisterRange,
  InvalidParameter,
  InvalidConstant,
  InvalidSymbol,
  InvalidCursor,
  InvalidSorter,
  InvalidTopN,
  InvalidRelation,
  InvalidRecordComparison,
  InvalidOrderingDescriptor,
  InvalidField,
  InvalidBranchTarget,
  InvalidEnumValue,
  InvalidText,
  ResultShapeMismatch,
  BranchRequiresLabel,
  InvalidBuilder,
  ForeignLabel,
  InvalidLabel,
  LabelAlreadyBound,
  UnboundLabel,
  LabelTargetOutOfRange,
  UninitializedRegister,
  CursorAlreadyOpen,
  CursorAlreadyClosed,
  CursorNotOpen,
  CursorNotPositioned,
  CursorStateConflict,
  CapabilityAlreadyOpen,
  CapabilityAlreadyClosed,
  CapabilityNotOpen,
  CapabilityNotWriting,
  CapabilityNotPositioned,
  CapabilityStateConflict,
  TopNCandidatePending,
  TopNCandidateRequired,
  RowIdOperationRequiresRowIdTable,
  IndexOperationRequiresIndex,
  FallthroughPastEnd,
  UnreachableInstruction,
  AggregateLimitExceeded,
  InvalidAggregate,
  InvalidAggregateDescriptor,
  InvalidSubroutine,
  InvalidSubroutineDescriptor,
  RecursiveSubroutine,
  InvalidSubroutineControl,
  InvalidCoroutine,
  InvalidCoroutineDescriptor,
  InvalidCoroutineControl,
  UninitializedCoroutine,
  CoroutineStateConflict,
  CoroutineRegisterConflict,
  InvalidOnceSite,
  HashGroupLimitExceeded,
  InvalidHashGroup,
  InvalidHashGroupDescriptor,
  HashJoinLimitExceeded,
  InvalidHashJoin,
  InvalidHashJoinDescriptor,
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

// Static execution facts extracted during verification so VM init avoids redundant full scans.
struct ProgramExecutionSummary {
  std::uint64_t peek_single_row_cursor_mask = 0U;
  std::uint64_t compare_collation_mask = 0U;
  std::size_t max_constant_bytes = 0U;
  bool instruction_summary_valid = false;
  bool compare_collation_overflow = false;
  bool has_scalar_calls = false;
  bool has_max_constant_bytes = false;

  constexpr bool operator==(const ProgramExecutionSummary&) const noexcept = default;
};

struct EmissionCapacityHint {
  std::size_t instructions = 0;
  std::size_t labels = 0;
  std::size_t constants = 0;
  std::size_t symbols = 0;
  std::size_t cursors = 0;
  std::size_t write_cursors = 0;
  std::size_t aggregates = 0;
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
    return input_.statement_kind == ProgramStatementKind::Select;
  }
  [[nodiscard]] ProgramTransactionAccess transaction_access() const noexcept {
    return input_.transaction_access;
  }
  [[nodiscard]] ProgramRollbackMode rollback_mode() const noexcept { return input_.rollback_mode; }
  [[nodiscard]] ProgramWriteEffects write_effects() const noexcept { return input_.write_effects; }
  [[nodiscard]] bool uses_statement_journal() const noexcept {
    return input_.transaction_access == ProgramTransactionAccess::Write &&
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
  [[nodiscard]] bool uses_extra_databases() const noexcept;
  [[nodiscard]] bool writes_database(std::uint16_t database_index) const noexcept;
  [[nodiscard]] std::optional<std::uint16_t> extra_write_database_index() const noexcept;
  [[nodiscard]] bool writes_main_database() const noexcept;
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
  [[nodiscard]] std::span<const HashGroupDescriptor> hash_groups() const noexcept {
    return input_.hash_groups;
  }
  [[nodiscard]] std::span<const HashJoinDescriptor> hash_joins() const noexcept {
    return input_.hash_joins;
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
  [[nodiscard]] const ProgramExecutionSummary& execution_summary() const noexcept {
    return execution_summary_;
  }

  [[nodiscard]] const SqlValue& constant(ConstantId id) const noexcept;
  [[nodiscard]] std::string_view symbol(SymbolId id) const noexcept;
  [[nodiscard]] const ReadCursorDescriptor& cursor(CursorId id) const noexcept;
  [[nodiscard]] const WriteCursorDescriptor& write_cursor(WriteCursorId id) const noexcept;
  [[nodiscard]] const OrderingRecordDescriptor& sorter(SorterId id) const noexcept;
  [[nodiscard]] const OrderingRecordDescriptor& top_n(TopNId id) const noexcept;
  [[nodiscard]] const HashGroupDescriptor& hash_group(HashGroupId id) const noexcept;
  [[nodiscard]] const HashJoinDescriptor& hash_join(HashJoinId id) const noexcept;
  [[nodiscard]] const OrderingRecordDescriptor& relation(RelationId id) const noexcept;
  [[nodiscard]] std::optional<CursorId> relation_borrower(RelationId id) const noexcept {
    return relation_borrowers_.empty() ? std::nullopt : relation_borrowers_[id.value()];
  }
  [[nodiscard]] const RecordComparisonDescriptor& record_comparison(
      RecordComparisonId id) const noexcept;
  [[nodiscard]] const Instruction& instruction(InstructionAddress address) const noexcept {
    return input_.instructions[address.value()];
  }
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
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(HashGroupId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(HashJoinId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(RelationId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(AggregateId id) const noexcept;

 private:
  friend class ProgramBuilder;
  friend class RecycledProgramStorage;
  struct ConstructTag final {
    explicit ConstructTag() = default;
  };

  [[nodiscard]] static ProgramResult<BytecodeProgram> CreateFromBuilder(
      ProgramInput&& input, ProgramLimits limits, bool reserved_instruction_capacity);
  [[nodiscard]] static ProgramResult<std::shared_ptr<BytecodeProgram>> CreateSharedFromBuilder(
      ProgramInput&& input, ProgramLimits limits, bool reserved_instruction_capacity);

 public:
  BytecodeProgram(ConstructTag, ProgramInput input, ProgramVerificationMetrics metrics,
                  std::vector<std::optional<CursorId>> relation_borrowers,
                  std::vector<std::optional<std::uint32_t>> coroutine_ownership,
                  ProgramExecutionSummary execution_summary = {}) noexcept
      : BytecodeProgram(std::move(input), metrics, std::move(relation_borrowers),
                        std::move(coroutine_ownership), execution_summary) {}

 private:
  BytecodeProgram(ProgramInput input, ProgramVerificationMetrics metrics,
                  std::vector<std::optional<CursorId>> relation_borrowers,
                  std::vector<std::optional<std::uint32_t>> coroutine_ownership,
                  ProgramExecutionSummary execution_summary = {}) noexcept
      : input_(std::move(input)),
        metrics_(metrics),
        execution_summary_(execution_summary),
        relation_borrowers_(std::move(relation_borrowers)),
        coroutine_ownership_(std::move(coroutine_ownership)) {}

  [[nodiscard]] std::optional<CoroutineId> coroutine_owner_at(std::size_t offset) const noexcept;

  ProgramInput input_;
  ProgramVerificationMetrics metrics_;
  ProgramExecutionSummary execution_summary_{};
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
  ~ProgramBuilder() noexcept;

  [[nodiscard]] static ProgramResult<ProgramBuilder> Create(SchemaVersionRequirement schema_version,
                                                            ProgramResourceCounts resources,
                                                            ProgramLimits limits = {});
  [[nodiscard]] static ProgramResult<void> EmplaceInto(std::optional<ProgramBuilder>& target,
                                                       SchemaVersionRequirement schema_version,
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
  [[nodiscard]] ProgramResult<HashGroupId> AddHashGroup(HashGroupDescriptor hash_group);
  [[nodiscard]] ProgramResult<HashJoinId> AddHashJoin(HashJoinDescriptor hash_join);
  [[nodiscard]] ProgramResult<RelationId> AddRelation(OrderingRecordDescriptor relation);
  [[nodiscard]] ProgramResult<RecordComparisonId> AddRecordComparison(
      RecordComparisonDescriptor comparison);
  [[nodiscard]] ProgramResult<AggregateId> AddAggregate(AggregateDescriptor aggregate);
  [[nodiscard]] ProgramResult<WindowId> AddWindow(WindowDescriptor window);
  [[nodiscard]] ProgramResult<ConflictDeleteId> AddConflictDelete(
      ConflictDeleteDescriptor descriptor);
  [[nodiscard]] ProgramResult<SubroutineId> AddSubroutine(
      Label entry, Label last, SubroutineKind kind = SubroutineKind::Value);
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
  void HintEmissionCapacity(EmissionCapacityHint hint);
  [[nodiscard]] std::span<const std::string> symbols() const noexcept {
    return input_ != nullptr ? std::span<const std::string>{input_->symbols}
                             : std::span<const std::string>{};
  }

  [[nodiscard]] ProgramResult<Label> CreateLabel();
  [[nodiscard]] ProgramResult<void> BindLabel(Label label);
  [[nodiscard]] std::optional<Label> TryCreateLabelFast() noexcept {
    if (owner_ == 0U || input_ == nullptr || label_addresses_on_heap_ ||
        label_address_count_ >= kInlineLabelAddresses ||
        label_address_count_ >= limits_.maximum_labels) [[unlikely]] {
      return std::nullopt;
    }
    inline_label_addresses_[label_address_count_] = kUnboundLabel;
    return Label(owner_, static_cast<std::uint32_t>(label_address_count_++));
  }
  [[nodiscard]] bool TryBindLabelFast(Label label) noexcept {
    if (owner_ == 0U || input_ == nullptr || label_addresses_on_heap_ || label.owner_ != owner_ ||
        label.index_ >= label_address_count_ ||
        inline_label_addresses_[label.index_] != kUnboundLabel) [[unlikely]] {
      return false;
    }
    inline_label_addresses_[label.index_] = input_->instructions.size();
    return true;
  }
  [[nodiscard]] ProgramResult<InstructionAddress> Append(Instruction instruction);
  template <typename Op>
    requires(!std::is_same_v<std::decay_t<Op>, Instruction> &&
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
                 requires(const std::decay_t<Op>& x) { x.already_seen_target; }))
  [[nodiscard]] bool TryAppendSimpleFast(Op&& op) noexcept {
    if (owner_ == 0U || input_ == nullptr ||
        input_->instructions.size() >= input_->instructions.capacity() ||
        input_->instructions.size() >= limits_.maximum_instructions ||
        input_->instructions.size() >= std::numeric_limits<std::uint32_t>::max() ||
        sizeof(Instruction) > limits_.maximum_owned_bytes - owned_bytes_) [[unlikely]] {
      return false;
    }
    owned_bytes_ += sizeof(Instruction);
    input_->instructions.emplace_back(std::in_place_type<std::decay_t<Op>>, std::forward<Op>(op));
    return true;
  }
  template <typename Op>
  [[nodiscard]] bool TryAppendPatchedFast(Op&& op, Label target) noexcept {
    if (owner_ == 0U || input_ == nullptr || target.owner_ != owner_ ||
        target.index_ >= label_address_count_ || label_patches_on_heap_ ||
        label_patch_count_ >= kInlineLabelPatches ||
        input_->instructions.size() >= input_->instructions.capacity() ||
        input_->instructions.size() >= limits_.maximum_instructions ||
        input_->instructions.size() >= std::numeric_limits<std::uint32_t>::max() ||
        sizeof(Instruction) > limits_.maximum_owned_bytes - owned_bytes_) [[unlikely]] {
      return false;
    }
    const auto idx = static_cast<std::uint32_t>(input_->instructions.size());
    owned_bytes_ += sizeof(Instruction);
    input_->instructions.emplace_back(std::in_place_type<std::decay_t<Op>>, std::forward<Op>(op));
    inline_label_patches_[label_patch_count_++] = {idx, target.index_, 0U};
    return true;
  }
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
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewindHashGroup(HashGroupId hash_group,
                                                                      Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextHashGroup(HashGroupId hash_group,
                                                                    Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckHashJoin(HashJoinId hash_join,
                                                                    Label ready_target,
                                                                    Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitProbeHashJoin(HashJoinId hash_join,
                                                                    RegisterId first_key,
                                                                    std::uint32_t key_count,
                                                                    Label missing_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextHashJoin(HashJoinId hash_join,
                                                                   Label next_target);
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
      RowIdSeekMode mode = RowIdSeekMode::Equal);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitSeekIndex(
      CursorId cursor, RegisterId first_key, std::uint32_t key_count, Label missing_target,
      IndexSeekMode mode = IndexSeekMode::Equal);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckIndexRange(
      CursorId cursor, RegisterId first_key, std::uint32_t key_count, Label end_target,
      IndexRangeEndMode mode = IndexRangeEndMode::Inclusive);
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

 private:
  struct ConstructTag final {
    explicit ConstructTag() = default;
  };

 public:
  ProgramBuilder(ConstructTag, std::uint64_t owner, SchemaVersionRequirement schema_version,
                 ProgramResourceCounts resources, ProgramLimits limits,
                 std::shared_ptr<BytecodeProgram> borrowed_slot = nullptr,
                 std::unique_ptr<ProgramInput> owned_input = nullptr) noexcept
      : ProgramBuilder(owner, schema_version, resources, limits, std::move(borrowed_slot),
                       std::move(owned_input)) {}

  [[nodiscard]] ProgramResult<BytecodeProgram> Build(
      std::vector<ResultColumnMetadata> result_columns) &&;
  [[nodiscard]] ProgramResult<std::shared_ptr<BytecodeProgram>> BuildShared(
      std::vector<ResultColumnMetadata> result_columns) &&;

 private:
  friend class RecycledProgramStorage;
  struct ColdState;
  [[nodiscard]] static ProgramResult<void> EmplaceIntoWithSlot(
      std::optional<ProgramBuilder>& target, SchemaVersionRequirement schema_version,
      ProgramResourceCounts resources, ProgramLimits limits,
      std::shared_ptr<BytecodeProgram> borrowed_slot);
  [[nodiscard]] ProgramResult<void> PrepareForBuild(
      std::vector<ResultColumnMetadata> result_columns);
  [[nodiscard]] ColdState& EnsureColdState();

  struct LabelPatch {
    std::uint32_t instruction_index = 0;
    std::uint32_t label_index = 0;
    std::uint8_t slot = 0;
  };

  ProgramBuilder(std::uint64_t owner, SchemaVersionRequirement schema_version,
                 ProgramResourceCounts resources, ProgramLimits limits,
                 std::shared_ptr<BytecodeProgram> borrowed_slot,
                 std::unique_ptr<ProgramInput> owned_input) noexcept;

  [[nodiscard]] ProgramResult<void> CheckLabel(Label label) const noexcept;
  [[nodiscard]] ProgramResult<void> CheckUsable() const noexcept;
  [[nodiscard]] ProgramResult<InstructionAddress> AppendInstruction(const Instruction& instruction);
  [[nodiscard]] ProgramResult<InstructionAddress> AppendPatched(const Instruction& instruction,
                                                                Label target);
  [[nodiscard]] ProgramResult<InstructionAddress> AppendPatched2(const Instruction& instruction,
                                                                 Label target0, Label target1);
  [[nodiscard]] ProgramResult<InstructionAddress> AppendPatched3(const Instruction& instruction,
                                                                 Label target0, Label target1,
                                                                 Label target2);
  [[nodiscard]] ProgramResult<void> ReserveOwnedBytes(std::size_t bytes) noexcept;
  void ReserveLabelAddresses(std::size_t count);
  void PushLabelAddress(std::size_t address);
  void ReserveLabelPatches(std::size_t count);
  void PushLabelPatch(LabelPatch patch);

  static constexpr std::size_t kInlineLabelPatches = 32U;
  static constexpr std::size_t kInlineLabelAddresses = 32U;
  static constexpr std::size_t kUnboundLabel = std::numeric_limits<std::size_t>::max();

  std::uint64_t owner_;
  ProgramLimits limits_;
  std::size_t owned_bytes_ = 0;
  bool reserved_instruction_capacity_ = false;
  std::unique_ptr<ProgramInput> owned_input_;
  std::shared_ptr<BytecodeProgram> borrowed_slot_;
  ProgramInput* input_ = nullptr;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<LabelPatch, kInlineLabelPatches> inline_label_patches_;
  std::size_t label_patch_count_ = 0U;
  bool label_patches_on_heap_ = false;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::size_t, kInlineLabelAddresses> inline_label_addresses_;
  std::size_t label_address_count_ = 0U;
  bool label_addresses_on_heap_ = false;
  std::unique_ptr<ColdState> cold_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BYTECODE_PROGRAM_HPP_
