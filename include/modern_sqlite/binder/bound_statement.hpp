#ifndef MODERN_SQLITE_BINDER_BOUND_STATEMENT_HPP_
#define MODERN_SQLITE_BINDER_BOUND_STATEMENT_HPP_

#include <compare>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_select.hpp"

namespace modern_sqlite {

namespace binder_detail {
class StatementBinder;
}  // namespace binder_detail

struct BoundMutationColumn {
  ColumnId column{};
  std::string_view name{};
  std::optional<std::string_view> declared_type{};
  TypeAffinity affinity = TypeAffinity::None;
  bool not_null = false;
  ConflictAction not_null_conflict = ConflictAction::Default;
  bool has_default = false;
  bool omitted_in_insert = false;
  std::shared_ptr<const SqlValue> default_value{};
  std::optional<BoundExpressionId> default_expression{};
  std::shared_ptr<const SqlValue> missing_record_value{};
  bool rowid_alias = false;
  GeneratedColumnKind generated_kind = GeneratedColumnKind::None;
  std::optional<std::uint32_t> storage_index{};
};

struct BoundGeneratedColumn {
  ColumnId column{};
  GeneratedColumnKind kind = GeneratedColumnKind::Virtual;
  BoundExpressionId expression{0};
};

struct BoundIndexTerm {
  std::optional<ColumnId> column{};
  std::optional<BoundExpressionId> expression{};
  std::vector<bool> references_column{};
  bool references_rowid = false;
  bool rowid = false;
  std::string_view collation_name = "BINARY";
  SortOrder order = SortOrder::Ascending;
};

struct BoundIndexMaintenance {
  IndexId index{};
  RootPageId root_page{};
  bool unique = false;
  bool unique_not_null = false;
  bool is_primary_key = false;
  ConflictAction conflict_action = ConflictAction::Default;
  std::uint32_t key_term_count = 0;
  std::vector<BoundIndexTerm> terms{};
  std::optional<BoundExpressionId> partial_predicate{};
  std::vector<bool> partial_references_column{};
  bool partial_references_rowid = false;
};

struct BoundCheckConstraint {
  BoundExpressionId expression{0};
  std::vector<bool> references_column{};
  bool references_rowid = false;
};

struct BoundMutationTarget {
  TableId table{};
  RootPageId root_page{};
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string_view table_name{};
  SourceSpan span{};
  std::vector<BoundMutationColumn> columns{};
  std::optional<ColumnId> rowid_alias{};
  ConflictAction rowid_primary_key_conflict = ConflictAction::Default;
  bool autoincrement = false;
  bool without_rowid = false;
  bool strict = false;
  bool has_virtual_columns = false;
  std::uint32_t stored_column_count = 0;
  std::optional<RootPageId> sequence_root_page{};
  std::vector<BoundIndexMaintenance> indexes{};
  std::vector<BoundCheckConstraint> check_constraints{};
  std::vector<BoundGeneratedColumn> generated_columns{};
  std::size_t check_source_column_begin = 0;
  std::optional<BoundSourceId> check_source_id{};
  bool not_indexed = false;
  std::optional<IndexId> indexed_by{};
};

struct BoundMutationField {
  std::optional<ColumnId> column{};
  bool rowid = false;

  constexpr auto operator<=>(const BoundMutationField&) const noexcept = default;
};

struct BoundInsertValue {
  BoundMutationField target{};
  BoundExpressionId expression;
  bool effective = true;
};

struct BoundInsertTargetField {
  BoundMutationField target{};
  bool effective = true;
};

struct BoundUpdateAssignment {
  BoundMutationField target{};
  BoundExpressionId expression;
  bool effective = true;
};

enum class BoundUpsertTargetKind : std::uint8_t {
  CatchAll,
  RowId,
  Index,
};

struct BoundUpsertClause {
  BoundUpsertTargetKind target_kind = BoundUpsertTargetKind::CatchAll;
  std::optional<std::size_t> target_index{};
  bool is_do_update = false;
  bool changes_rowid = false;
  std::vector<BoundMutationField> conflict_target_fields{};
  std::vector<BoundUpdateAssignment> assignments{};
  std::optional<BoundExpressionId> where{};
};

struct BoundUpsertAssignmentRef {
  std::size_t clause_index = 0;
  std::size_t assignment_index = 0;
};

class BoundInsert final {
 public:
  BoundInsert(const BoundInsert&) = delete;
  BoundInsert& operator=(const BoundInsert&) = delete;
  BoundInsert(BoundInsert&&) noexcept;
  BoundInsert& operator=(BoundInsert&&) noexcept;
  ~BoundInsert();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] Utf8View source() const noexcept;
  [[nodiscard]] const CatalogSnapshot* catalog() const noexcept;
  [[nodiscard]] CatalogVersion required_catalog_version() const noexcept;
  [[nodiscard]] std::uint64_t registration_generation() const noexcept;
  [[nodiscard]] const BoundMutationTarget& target() const noexcept;
  [[nodiscard]] std::span<const BoundSourceColumn> source_columns() const noexcept;
  [[nodiscard]] std::span<const BoundParameter> parameters() const noexcept;
  [[nodiscard]] std::span<const BoundCollation> collations() const noexcept;
  [[nodiscard]] std::span<const BoundScalarFunction> functions() const noexcept;
  [[nodiscard]] std::span<const BoundExpression> expressions() const noexcept;
  [[nodiscard]] const BoundExpression& expression(BoundExpressionId id) const noexcept;
  [[nodiscard]] const BoundSelect* query_owner() const noexcept;
  [[nodiscard]] ConflictAction conflict_action() const noexcept;
  [[nodiscard]] std::span<const BoundInsertValue> values() const noexcept;
  [[nodiscard]] std::optional<BoundQueryId> source_query() const noexcept;
  [[nodiscard]] std::span<const BoundInsertTargetField> target_fields() const noexcept;
  [[nodiscard]] bool default_values() const noexcept;
  [[nodiscard]] bool explicit_columns() const noexcept;
  [[nodiscard]] std::span<const BoundUpsertClause> upserts() const noexcept;
  [[nodiscard]] std::optional<BoundSourceId> target_source_id() const noexcept;
  [[nodiscard]] std::size_t target_source_column_begin() const noexcept;
  [[nodiscard]] std::optional<BoundSourceId> excluded_source_id() const noexcept;
  [[nodiscard]] std::size_t excluded_source_column_begin() const noexcept;
  void IgnoreUpsertAssignment(BoundUpsertAssignmentRef ref) noexcept;

 private:
  friend class binder_detail::StatementBinder;

  struct Impl;

  explicit BoundInsert(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

class BoundUpdate final {
 public:
  BoundUpdate(const BoundUpdate&) = delete;
  BoundUpdate& operator=(const BoundUpdate&) = delete;
  BoundUpdate(BoundUpdate&&) noexcept;
  BoundUpdate& operator=(BoundUpdate&&) noexcept;
  ~BoundUpdate();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] Utf8View source() const noexcept;
  [[nodiscard]] const CatalogSnapshot* catalog() const noexcept;
  [[nodiscard]] CatalogVersion required_catalog_version() const noexcept;
  [[nodiscard]] std::uint64_t registration_generation() const noexcept;
  [[nodiscard]] const BoundMutationTarget& target() const noexcept;
  [[nodiscard]] std::span<const BoundSourceColumn> source_columns() const noexcept;
  [[nodiscard]] std::span<const BoundParameter> parameters() const noexcept;
  [[nodiscard]] std::span<const BoundCollation> collations() const noexcept;
  [[nodiscard]] std::span<const BoundScalarFunction> functions() const noexcept;
  [[nodiscard]] std::span<const BoundExpression> expressions() const noexcept;
  [[nodiscard]] const BoundExpression& expression(BoundExpressionId id) const noexcept;
  [[nodiscard]] const BoundSelect* query_owner() const noexcept;
  [[nodiscard]] ConflictAction conflict_action() const noexcept;
  [[nodiscard]] std::span<const BoundUpdateAssignment> assignments() const noexcept;
  void IgnoreAssignment(std::size_t index) noexcept;
  [[nodiscard]] std::optional<BoundExpressionId> where_expression() const noexcept;
  [[nodiscard]] bool changes_rowid() const noexcept;

 private:
  friend class binder_detail::StatementBinder;

  struct Impl;

  explicit BoundUpdate(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

class BoundDelete final {
 public:
  BoundDelete(const BoundDelete&) = delete;
  BoundDelete& operator=(const BoundDelete&) = delete;
  BoundDelete(BoundDelete&&) noexcept;
  BoundDelete& operator=(BoundDelete&&) noexcept;
  ~BoundDelete();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] Utf8View source() const noexcept;
  [[nodiscard]] const CatalogSnapshot* catalog() const noexcept;
  [[nodiscard]] CatalogVersion required_catalog_version() const noexcept;
  [[nodiscard]] std::uint64_t registration_generation() const noexcept;
  [[nodiscard]] const BoundMutationTarget& target() const noexcept;
  [[nodiscard]] std::span<const BoundSourceColumn> source_columns() const noexcept;
  [[nodiscard]] std::span<const BoundParameter> parameters() const noexcept;
  [[nodiscard]] std::span<const BoundCollation> collations() const noexcept;
  [[nodiscard]] std::span<const BoundScalarFunction> functions() const noexcept;
  [[nodiscard]] std::span<const BoundExpression> expressions() const noexcept;
  [[nodiscard]] const BoundExpression& expression(BoundExpressionId id) const noexcept;
  [[nodiscard]] const BoundSelect* query_owner() const noexcept;
  [[nodiscard]] std::optional<BoundExpressionId> where_expression() const noexcept;

 private:
  friend class binder_detail::StatementBinder;

  struct Impl;

  explicit BoundDelete(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

struct BoundCreateColumn {
  ColumnId column{};
  std::string name{};
  std::optional<std::string> declared_type{};
  TypeAffinity affinity = TypeAffinity::None;
  bool not_null = false;
  // Offsets refer to the owning BoundCreateTable::source().
  std::optional<SourceSpan> default_expression{};
  bool rowid_alias = false;
};

struct BoundCreateIndexTerm {
  ColumnId column{};
  std::optional<BoundExpressionId> expression{};
  TypeAffinity affinity = TypeAffinity::None;
  std::string collation_name{};
  SortOrder order = SortOrder::Ascending;
  bool rowid = false;
};

struct BoundCreateAutoIndex {
  std::string name{};
  bool is_primary_key = false;
  bool unique_not_null = false;
  std::vector<BoundCreateIndexTerm> terms{};
};

class BoundCreateTable final {
 public:
  BoundCreateTable(const BoundCreateTable&) = delete;
  BoundCreateTable& operator=(const BoundCreateTable&) = delete;
  BoundCreateTable(BoundCreateTable&&) noexcept;
  BoundCreateTable& operator=(BoundCreateTable&&) noexcept;
  ~BoundCreateTable();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] Utf8View source() const noexcept;
  [[nodiscard]] const CatalogSnapshot* catalog() const noexcept;
  [[nodiscard]] CatalogVersion required_catalog_version() const noexcept;
  [[nodiscard]] std::string_view table_name() const noexcept;
  [[nodiscard]] std::uint16_t database_index() const noexcept;
  [[nodiscard]] std::string_view schema_name() const noexcept;
  [[nodiscard]] bool if_not_exists() const noexcept;
  [[nodiscard]] bool no_op() const noexcept;
  [[nodiscard]] std::string_view canonical_sql() const noexcept;
  [[nodiscard]] std::span<const BoundCreateColumn> columns() const noexcept;
  [[nodiscard]] std::optional<ColumnId> rowid_alias() const noexcept;
  [[nodiscard]] std::span<const BoundCreateAutoIndex> auto_indexes() const noexcept;
  [[nodiscard]] bool autoincrement() const noexcept;
  [[nodiscard]] bool creates_sqlite_sequence() const noexcept;
  [[nodiscard]] bool without_rowid() const noexcept;

 private:
  friend class binder_detail::StatementBinder;

  struct Impl;

  explicit BoundCreateTable(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

class BoundCreateIndex final {
 public:
  BoundCreateIndex(const BoundCreateIndex&) = delete;
  BoundCreateIndex& operator=(const BoundCreateIndex&) = delete;
  BoundCreateIndex(BoundCreateIndex&&) noexcept;
  BoundCreateIndex& operator=(BoundCreateIndex&&) noexcept;
  ~BoundCreateIndex();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] Utf8View source() const noexcept;
  [[nodiscard]] const CatalogSnapshot* catalog() const noexcept;
  [[nodiscard]] CatalogVersion required_catalog_version() const noexcept;
  [[nodiscard]] TableId table() const noexcept;
  [[nodiscard]] RootPageId table_root_page() const noexcept;
  [[nodiscard]] std::string_view index_name() const noexcept;
  [[nodiscard]] std::string_view table_name() const noexcept;
  [[nodiscard]] std::uint16_t database_index() const noexcept;
  [[nodiscard]] std::string_view schema_name() const noexcept;
  [[nodiscard]] bool unique() const noexcept;
  [[nodiscard]] bool unique_not_null() const noexcept;
  [[nodiscard]] bool if_not_exists() const noexcept;
  [[nodiscard]] bool no_op() const noexcept;
  [[nodiscard]] std::string_view canonical_sql() const noexcept;
  [[nodiscard]] std::span<const BoundCreateIndexTerm> terms() const noexcept;
  [[nodiscard]] std::span<const BoundCreateIndexTerm> suffix_terms() const noexcept;
  [[nodiscard]] bool without_rowid() const noexcept;
  [[nodiscard]] const BoundSelect* query_owner() const noexcept;
  [[nodiscard]] const BoundMutationTarget* virtual_target() const noexcept;
  [[nodiscard]] std::optional<BoundExpressionId> partial_predicate() const noexcept;

 private:
  friend class binder_detail::StatementBinder;

  struct Impl;

  explicit BoundCreateIndex(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

enum class BoundAnalyzeScope : std::uint8_t {
  Database,
  Table,
  Index,
};

struct BoundAnalyzeIndexColumn {
  std::string collation_name{};
  SortOrder order = SortOrder::Ascending;
};

struct BoundAnalyzeIndex {
  RootPageId root_page{};
  std::string table_name{};
  std::string index_name{};
  std::uint32_t key_term_count = 0;
  std::vector<BoundAnalyzeIndexColumn> columns{};
  bool unique = false;
  bool unique_not_null = false;
  bool primary_without_rowid = false;
  bool partial = false;
};

struct BoundAnalyzeTable {
  RootPageId root_page{};
  std::string table_name{};
  std::uint32_t record_field_count = 0;
};

class BoundAnalyze final {
 public:
  BoundAnalyze(const BoundAnalyze&) = delete;
  BoundAnalyze& operator=(const BoundAnalyze&) = delete;
  BoundAnalyze(BoundAnalyze&&) noexcept;
  BoundAnalyze& operator=(BoundAnalyze&&) noexcept;
  ~BoundAnalyze();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] Utf8View source() const noexcept;
  [[nodiscard]] const CatalogSnapshot* catalog() const noexcept;
  [[nodiscard]] CatalogVersion required_catalog_version() const noexcept;
  [[nodiscard]] BoundAnalyzeScope scope() const noexcept;
  [[nodiscard]] std::string_view scope_name() const noexcept;
  [[nodiscard]] std::optional<RootPageId> stat1_root_page() const noexcept;
  [[nodiscard]] std::span<const BoundAnalyzeIndex> indexes() const noexcept;
  [[nodiscard]] std::span<const BoundAnalyzeTable> tables() const noexcept;

 private:
  friend class binder_detail::StatementBinder;

  struct Impl;

  explicit BoundAnalyze(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

enum class BoundSchemaDdlKind : std::uint8_t {
  CreateView,
  DropView,
  CreateTrigger,
  DropTrigger,
};

struct BoundSchemaDdl {
  CatalogSnapshotPtr catalog{};
  CatalogVersion required_catalog_version{};
  BoundSchemaDdlKind kind = BoundSchemaDdlKind::CreateView;
  SchemaScope scope = SchemaScope::Main;
  SchemaScope target_scope = SchemaScope::Main;
  std::string object_type{};
  std::string object_name{};
  std::string target_name{};
  std::string canonical_sql{};
  bool no_op = false;
};

enum class BoundPragmaKind : std::uint8_t {
  NoOp,
  RecursiveTriggers,
  ForeignKeys,
  DeferForeignKeys,
  ReverseUnorderedSelects,
  ForeignKeyCheck,
  ForeignKeyList,
  TableInfo,
  TableXInfo,
  IndexList,
  IndexInfo,
  IndexXInfo,
  TableList,
  DatabaseList,
  IntegrityCheck,
  QuickCheck,
  JournalMode,
  WalCheckpoint,
  WalAutoCheckpoint,
  Synchronous,
  PageSize,
  CacheSize,
  PageCount,
  FreelistCount,
  AutoVacuum,
  IncrementalVacuum,
  Optimize,
  UserVersion,
  SchemaVersion,
  ApplicationId,
  Encoding,
  BusyTimeout,
  CompileOptions,
  CollationList,
  FunctionList,
  ModuleList,
  PragmaList,
};

struct BoundPragma {
  BoundPragmaKind kind = BoundPragmaKind::NoOp;
  std::optional<bool> bool_value{};
  std::optional<std::int64_t> int_value{};
  std::optional<std::string> text_value{};
  std::optional<std::string> target_name{};
  std::optional<SchemaScope> schema_scope{};
  std::optional<std::string> attached_schema_name{};
  bool has_argument = false;
  bool schema_qualified = false;
};

enum class BoundAlterTableKind : std::uint8_t {
  RenameTable,
  RenameColumn,
  AddColumn,
  DropColumn,
};

struct BoundAlterTable {
  CatalogSnapshotPtr catalog{};
  CatalogVersion required_catalog_version{};
  BoundAlterTableKind kind = BoundAlterTableKind::RenameTable;
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  TableId table_id{};
  std::string table_name{};
  std::string new_table_name{};
  bool quote_new_table_name = false;
  std::size_t old_column_index = 0U;
  std::string old_column_name{};
  std::string new_column_name{};
  bool quote_new_column_name = false;
  std::string column_def_sql{};
  std::string added_column_name{};
  bool add_requires_empty_table = false;
  std::string add_non_empty_error{};
  bool add_fk_non_null_default = false;
  bool add_needs_row_check = false;
  std::size_t drop_column_index = 0U;
  std::string drop_column_name{};
  bool drop_is_virtual = false;
  std::optional<std::uint32_t> drop_storage_index{};
};

enum class BoundDropObjectKind : std::uint8_t {
  Table,
  Index,
};

struct BoundDropObject {
  CatalogSnapshotPtr catalog{};
  CatalogVersion required_catalog_version{};
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  std::string object_name{};
  std::vector<RootPageId> root_pages_to_drop{};
  std::optional<TableId> table_id{};
  std::optional<VirtualTableId> virtual_table_id{};
  BoundDropObjectKind kind = BoundDropObjectKind::Table;
  bool no_op = false;
  bool clear_sqlite_sequence = false;
  bool is_sqlite_stat_table = false;
  bool is_virtual_table = false;

  [[nodiscard]] bool valid() const noexcept { return catalog != nullptr && !object_name.empty(); }
};

struct BoundReindex {
  CatalogSnapshotPtr catalog{};
  CatalogVersion required_catalog_version{};
  std::vector<IndexId> indexes{};

  [[nodiscard]] bool valid() const noexcept { return catalog != nullptr; }
};

struct BoundCreateVirtualTable {
  CatalogSnapshotPtr catalog{};
  CatalogVersion required_catalog_version{};
  bool if_not_exists = false;
  bool no_op = false;
  std::string table_name{};
  std::string module_name{};
  std::vector<std::string> module_arguments{};
  std::string canonical_sql{};

  [[nodiscard]] bool valid() const noexcept {
    return catalog != nullptr && !table_name.empty() && !module_name.empty();
  }
};

struct BoundCreateTableAsSelectColumn {
  TypeAffinity affinity = TypeAffinity::Blob;
  bool flex_numeric = false;
};

struct BoundCreateTableAsSelect {
  CatalogSnapshotPtr catalog{};
  CatalogVersion required_catalog_version{};
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  std::string table_name{};
  std::string canonical_sql{};
  std::vector<BoundCreateTableAsSelectColumn> columns{};
  std::vector<std::optional<std::string>> parameter_names{};
  std::optional<BoundSelect> query{};
  bool no_op = false;

  [[nodiscard]] bool valid() const noexcept {
    return catalog != nullptr && !table_name.empty() &&
           (no_op || (query.has_value() && query->valid()));
  }
};

struct TriggerRowValues {
  std::vector<std::string> column_names{};
  std::vector<TypeAffinity> column_affinities{};
  std::vector<std::string> column_collations{};
  std::vector<bool> merged_using_hidden{};
  std::vector<std::optional<SqlValue>> unqualified_values{};
  std::optional<std::size_t> rowid_alias{};
  bool has_rowid = true;
  bool duplicate_columns_ambiguous = false;
  std::vector<SqlValue> values{};
  std::int64_t rowid = -1;
};

struct TriggerNamedRow {
  std::string_view schema_name{};
  std::string_view qualifier{};
  const TriggerRowValues* row = nullptr;
};

enum class TriggerRowSource : std::uint8_t {
  Old,
  New,
  Excluded,
  Returning,
  ExtraOuter,
};

struct TriggerBoundValueSlot {
  TriggerRowSource source = TriggerRowSource::Old;
  std::uint32_t extra_index = 0U;
  std::uint32_t column_index = 0U;
  bool is_rowid = false;
  bool prefer_unqualified = false;
  BoundParameterId parameter{0U};
};

struct TriggerParameterSlots {
  std::vector<TriggerBoundValueSlot> slots{};
  bool literal_fallback = false;
};

struct TriggerBindContext {
  const TriggerRowValues* old_row = nullptr;
  const TriggerRowValues* new_row = nullptr;
  const TriggerRowValues* excluded_row = nullptr;
  const TriggerRowValues* returning_row = nullptr;
  std::string_view returning_schema_name{};
  std::string_view returning_table_name{};
  std::span<const TriggerNamedRow> extra_outer_rows{};
  ConflictAction conflict_override = ConflictAction::Default;
  TriggerParameterSlots* parameter_slots = nullptr;
};

struct BoundBeginTransaction {
  BeginTransactionMode mode = BeginTransactionMode::Deferred;
};

struct BoundCommitTransaction {
  CommitTransactionSyntax syntax = CommitTransactionSyntax::Commit;
};

struct BoundRollbackTransaction {};

struct BoundSavepoint {
  std::string name{};
};

struct BoundReleaseSavepoint {
  std::string name{};
};

struct BoundRollbackToSavepoint {
  std::string name{};
};

struct BoundAttachDatabase {
  std::optional<std::string> literal_path{};
  std::optional<BoundSelect> path_query{};
  std::vector<std::optional<std::string>> parameter_names{};
  std::string schema_name{};
};

struct BoundDetachDatabase {
  std::string schema_name{};
};

struct BoundVacuum {
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  bool has_into = false;
  std::optional<std::string> into_literal_path{};
  std::optional<BoundSelect> into_path_query{};
  std::vector<std::optional<std::string>> parameter_names{};
};

using BoundStatement =
    std::variant<BoundSelect, BoundInsert, BoundUpdate, BoundDelete, BoundCreateTable,
                 BoundCreateTableAsSelect, BoundCreateIndex, BoundCreateVirtualTable,
                 BoundSchemaDdl, BoundDropObject, BoundReindex, BoundPragma, BoundAlterTable,
                 BoundAnalyze, BoundBeginTransaction, BoundCommitTransaction,
                 BoundRollbackTransaction, BoundSavepoint, BoundReleaseSavepoint,
                 BoundRollbackToSavepoint, BoundAttachDatabase, BoundDetachDatabase, BoundVacuum>;

using BindStatementResult = std::expected<BoundStatement, BindError>;

[[nodiscard]] const BoundSelect* BoundStatementQueryOwner(const BoundStatement& statement) noexcept;

[[nodiscard]] BindStatementResult BindStatement(
    SyntaxTree tree, CatalogSnapshotPtr catalog,
    BindEnvironment environment = BindEnvironment::Core(), BindOptions options = {},
    const TriggerBindContext* trigger_context = nullptr);

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BINDER_BOUND_STATEMENT_HPP_
