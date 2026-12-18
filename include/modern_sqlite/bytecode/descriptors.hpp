#ifndef MODERN_SQLITE_BYTECODE_DESCRIPTORS_HPP_
#define MODERN_SQLITE_BYTECODE_DESCRIPTORS_HPP_

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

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

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BYTECODE_DESCRIPTORS_HPP_
