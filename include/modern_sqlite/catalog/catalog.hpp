#ifndef MODERN_SQLITE_CATALOG_CATALOG_HPP_
#define MODERN_SQLITE_CATALOG_CATALOG_HPP_

#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/ast.hpp"

namespace modern_sqlite {

struct TableId {
  std::size_t value = 0;

  constexpr auto operator<=>(const TableId&) const noexcept = default;
};

struct ColumnId {
  std::size_t value = 0;

  constexpr auto operator<=>(const ColumnId&) const noexcept = default;
};

struct IndexId {
  std::size_t value = 0;

  constexpr auto operator<=>(const IndexId&) const noexcept = default;
};

struct ViewId {
  std::size_t value = 0;

  constexpr auto operator<=>(const ViewId&) const noexcept = default;
};

struct TriggerId {
  std::size_t value = 0;

  constexpr auto operator<=>(const TriggerId&) const noexcept = default;
};

struct VirtualTableId {
  std::size_t value = 0;

  constexpr auto operator<=>(const VirtualTableId&) const noexcept = default;
};

struct SchemaDefinitionId {
  std::size_t value = 0;

  constexpr auto operator<=>(const SchemaDefinitionId&) const noexcept = default;
};

struct RootPageId {
  std::uint32_t value = 0;

  constexpr auto operator<=>(const RootPageId&) const noexcept = default;
};

struct CatalogVersion {
  std::uint32_t schema_cookie = 0;
  std::uint64_t generation = 0;

  constexpr auto operator<=>(const CatalogVersion&) const noexcept = default;
};

enum class CatalogValidationCode : std::uint8_t {
  InvalidString,
  DuplicateName,
  InvalidReference,
  DefinitionMismatch,
  InvalidTableShape,
  InvalidIndexShape,
  InvalidRootPage,
  InvalidStatistics,
  UnownedDefinition,
};

enum class CatalogObjectKind : std::uint8_t {
  Schema,
  Definition,
  Table,
  Index,
  View,
  Trigger,
};

enum class CatalogMemberKind : std::uint8_t {
  None,
  Column,
  CheckExpression,
  DefaultExpression,
  IndexTerm,
  PartialPredicate,
  StatisticValue,
};

struct CatalogValidationLocation {
  CatalogObjectKind owner_kind = CatalogObjectKind::Schema;
  std::size_t owner_index = 0;
  CatalogMemberKind member_kind = CatalogMemberKind::None;
  std::size_t member_index = 0;

  constexpr auto operator<=>(const CatalogValidationLocation&) const noexcept = default;
};

struct CatalogValidationError {
  CatalogValidationCode code = CatalogValidationCode::InvalidReference;
  CatalogValidationLocation location{};
  std::string detail{};
};

struct SchemaExpression {
  SchemaDefinitionId definition{};
  ExpressionId expression{};

  constexpr auto operator<=>(const SchemaExpression&) const noexcept = default;
};

struct RowIdIndexTerm {
  constexpr auto operator<=>(const RowIdIndexTerm&) const noexcept = default;
};

using CatalogIndexTermTarget = std::variant<ColumnId, SchemaExpression, RowIdIndexTerm>;

struct CatalogIndexTerm {
  CatalogIndexTermTarget target = ColumnId{};
  std::string collation_name = "BINARY";
  SortOrder order = SortOrder::Ascending;
};

enum class IndexOrigin : std::uint8_t {
  CreateIndex,
  UniqueConstraint,
  PrimaryKey,
};

struct TableStatistics {
  bool has_stat1 = false;
  std::optional<std::uint64_t> estimated_rows{};
  std::optional<std::uint64_t> average_row_size{};
};

struct IndexStatistics {
  bool has_stat1 = false;
  std::vector<std::uint64_t> rows_per_prefix{};
  std::optional<std::uint64_t> average_row_size{};
  bool unordered = false;
  bool no_skip_scan = false;
};

enum class GeneratedColumnKind : std::uint8_t {
  None,
  Virtual,
  Stored,
};

struct CatalogColumnInput {
  std::string name{};
  std::optional<std::string> declared_type{};
  std::string collation_name = "BINARY";
  std::optional<ConflictAction> not_null_conflict{};
  bool primary_key = false;
  std::optional<SchemaExpression> default_expression{};
  std::shared_ptr<const SqlValue> missing_record_value{};
  GeneratedColumnKind generated_kind = GeneratedColumnKind::None;
  std::optional<SchemaExpression> generated_expression{};
};

struct CatalogForeignKey {
  std::vector<ColumnId> child_columns{};
  std::string parent_table{};
  std::vector<std::string> parent_columns{};
  ForeignKeyAction on_delete = ForeignKeyAction::NoAction;
  ForeignKeyAction on_update = ForeignKeyAction::NoAction;
  ForeignKeyDeferrable deferrable = ForeignKeyDeferrable::None;
  std::uint32_t fkid = 0;
};

inline constexpr std::uint16_t kMainDatabaseIndex = 0U;
inline constexpr std::uint16_t kTempDatabaseIndex = 1U;

struct CatalogAttachedSchema {
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name{};
  std::string file_path{};
};

struct CatalogTableInput {
  SchemaDefinitionId definition{};
  std::string name{};
  RootPageId root_page{};
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  std::vector<CatalogColumnInput> columns{};
  std::vector<SchemaExpression> check_constraints{};
  std::vector<CatalogForeignKey> foreign_keys{};
  std::optional<ColumnId> rowid_alias{};
  ConflictAction rowid_primary_key_conflict = ConflictAction::Default;
  bool without_rowid = false;
  bool strict = false;
  bool autoincrement = false;
  TableStatistics statistics{};
};

struct CatalogIndexInput {
  SchemaDefinitionId definition{};
  std::string name{};
  TableId table{};
  RootPageId root_page{};
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  IndexOrigin origin = IndexOrigin::CreateIndex;
  bool unique = false;
  std::optional<ConflictAction> conflict_action{};
  std::size_t key_term_count = 0;
  std::vector<CatalogIndexTerm> terms{};
  std::optional<SchemaExpression> partial_predicate{};
  IndexStatistics statistics{};
};

struct CatalogColumn {
  std::string name{};
  std::optional<std::string> declared_type{};
  TypeAffinity affinity = TypeAffinity::Blob;
  std::string collation_name = "BINARY";
  std::optional<ConflictAction> declared_not_null_conflict{};
  std::optional<ConflictAction> effective_not_null_conflict{};
  bool primary_key = false;
  std::optional<SchemaExpression> default_expression{};
  std::shared_ptr<const SqlValue> missing_record_value{};
  GeneratedColumnKind generated_kind = GeneratedColumnKind::None;
  std::optional<SchemaExpression> generated_expression{};
  // Dense on-disk B-tree record index for non-virtual (ordinary and STORED) columns; nullopt for
  // VIRTUAL columns.
  std::optional<std::uint32_t> storage_index{};
  bool binary_collation = true;

  [[nodiscard]] bool is_generated() const noexcept {
    return generated_kind != GeneratedColumnKind::None;
  }
  [[nodiscard]] bool is_virtual() const noexcept {
    return generated_kind == GeneratedColumnKind::Virtual;
  }
  [[nodiscard]] bool is_stored() const noexcept {
    return generated_kind == GeneratedColumnKind::Stored;
  }
};

struct CatalogColumnHotView {
  std::string_view name{};
  std::string_view collation_name{};
  const char* declared_type_data = nullptr;
  std::size_t declared_type_size = 0U;
  TypeAffinity affinity = TypeAffinity::Blob;
  bool rowid_alias = false;
  bool is_virtual = false;
  bool binary_collation = true;

  [[nodiscard]] constexpr bool has_declared_type() const noexcept {
    return declared_type_data != nullptr;
  }
  [[nodiscard]] constexpr std::string_view declared_type() const noexcept {
    return std::string_view{declared_type_data, declared_type_size};
  }
};
static_assert(sizeof(CatalogColumnHotView) <= 64U);

struct CatalogTable {
  SchemaDefinitionId definition{};
  std::string name{};
  RootPageId root_page{};
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  std::string_view effective_database_name{};
  std::vector<CatalogColumn> columns{};
  std::vector<SchemaExpression> check_constraints{};
  std::vector<CatalogForeignKey> foreign_keys{};
  std::optional<ColumnId> rowid_alias{};
  ConflictAction rowid_primary_key_conflict = ConflictAction::Default;
  bool without_rowid = false;
  bool strict = false;
  bool autoincrement = false;
  bool has_generated_columns = false;
  bool has_virtual_columns = false;
  std::uint32_t stored_column_count = 0;
  std::uint64_t derived_row_size = 0;
  TableStatistics statistics{};
};

struct CatalogIndex {
  SchemaDefinitionId definition{};
  std::string name{};
  TableId table{};
  RootPageId root_page{};
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  IndexOrigin origin = IndexOrigin::CreateIndex;
  bool unique = false;
  bool unique_not_null = false;
  bool standard_builtin_shape = false;
  bool all_binary_collations = false;
  bool covers_rowid = false;
  bool has_expression_term = false;
  bool can_use_fast_cover_mask = false;
  std::optional<ConflictAction> conflict_action{};
  std::size_t key_term_count = 0;
  std::vector<CatalogIndexTerm> terms{};
  std::optional<SchemaExpression> partial_predicate{};
  std::uint64_t derived_row_size = 0;
  std::uint64_t covered_column_mask_64 = 0;
  IndexStatistics statistics{};
};

enum class SchemaScope : std::uint8_t {
  Main = 0,
  Temp = 1,
};

struct CatalogViewInput {
  SchemaDefinitionId definition{};
  std::string name{};
  std::vector<std::string> column_names{};
  SchemaScope scope = SchemaScope::Main;
};

struct CatalogTriggerInput {
  SchemaDefinitionId definition{};
  std::string name{};
  std::string target_name{};
  TriggerTiming timing = TriggerTiming::Before;
  TriggerEvent event = TriggerEvent::Insert;
  std::vector<std::string> update_columns{};
  std::optional<SchemaExpression> when_expression{};
  SchemaScope scope = SchemaScope::Main;
  SchemaScope target_scope = SchemaScope::Main;
};

struct CatalogVirtualTableInput {
  SchemaDefinitionId definition{};
  std::string name{};
  std::string module_name{};
  std::vector<std::string> module_arguments{};
};

struct CatalogView {
  SchemaDefinitionId definition{};
  std::string name{};
  std::vector<std::string> column_names{};
  SchemaScope scope = SchemaScope::Main;
};

struct CatalogTrigger {
  SchemaDefinitionId definition{};
  std::string name{};
  std::string target_name{};
  TriggerTiming timing = TriggerTiming::Before;
  TriggerEvent event = TriggerEvent::Insert;
  std::vector<std::string> update_columns{};
  std::optional<SchemaExpression> when_expression{};
  SchemaScope scope = SchemaScope::Main;
  SchemaScope target_scope = SchemaScope::Main;
};

struct CatalogVirtualTable {
  SchemaDefinitionId definition{};
  std::string name{};
  std::string module_name{};
  std::vector<std::string> module_arguments{};
};

// Canonical records derived by the catalog loader. Create() validates model
// invariants but does not replay identifier dequoting or constraint positions.
struct CatalogInput {
  std::string schema_name{};
  CatalogVersion version{};
  std::vector<SyntaxTree> definitions{};
  std::vector<CatalogTableInput> tables{};
  std::vector<CatalogIndexInput> indexes{};
  std::vector<CatalogViewInput> views{};
  std::vector<CatalogTriggerInput> triggers{};
  std::vector<CatalogVirtualTableInput> virtual_tables{};
  std::vector<CatalogAttachedSchema> attached_schemas{};
};

class CatalogSnapshot;

using CatalogSnapshotPtr = std::shared_ptr<const CatalogSnapshot>;
using CatalogSnapshotResult = std::expected<CatalogSnapshotPtr, CatalogValidationError>;

[[nodiscard]] inline constexpr bool CatalogNamesEqual(std::string_view left,
                                                      std::string_view right) noexcept {
  return EqualAsciiCaseInsensitive(left, right);
}
[[nodiscard]] inline constexpr bool IsRowIdAliasName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "rowid") || CatalogNamesEqual(name, "_rowid_") ||
         CatalogNamesEqual(name, "oid");
}

[[nodiscard]] inline constexpr bool IsMainSchemaTableName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "sqlite_schema") || CatalogNamesEqual(name, "sqlite_master");
}

[[nodiscard]] inline constexpr bool IsTempSchemaTableName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "sqlite_temp_schema") ||
         CatalogNamesEqual(name, "sqlite_temp_master");
}

[[nodiscard]] inline std::string QuoteSqlIdentifier(std::string_view name) {
  std::string out;
  out.reserve(name.size() + 2U);
  out.push_back('"');
  for (const char ch : name) {
    if (ch == '"') {
      out.push_back('"');
    }
    out.push_back(ch);
  }
  out.push_back('"');
  return out;
}

[[nodiscard]] TypeAffinity DetermineTypeAffinity(
    std::optional<std::string_view> declared_type) noexcept;

class CatalogSnapshot final {
 public:
  [[nodiscard]] static CatalogSnapshotResult Create(CatalogInput input);

  CatalogSnapshot(const CatalogSnapshot&) = delete;
  CatalogSnapshot& operator=(const CatalogSnapshot&) = delete;
  CatalogSnapshot(CatalogSnapshot&&) = delete;
  CatalogSnapshot& operator=(CatalogSnapshot&&) = delete;
  ~CatalogSnapshot() = default;

  [[nodiscard]] std::string_view schema_name() const noexcept { return schema_name_; }
  [[nodiscard]] CatalogVersion version() const noexcept { return version_; }
  [[nodiscard]] std::span<const SyntaxTree> definitions() const noexcept { return definitions_; }
  [[nodiscard]] std::span<const CatalogTable> tables() const noexcept { return tables_; }
  [[nodiscard]] std::span<const CatalogIndex> indexes() const noexcept { return indexes_; }
  [[nodiscard]] std::span<const CatalogView> views() const noexcept { return views_; }
  [[nodiscard]] std::span<const CatalogTrigger> triggers() const noexcept { return triggers_; }
  [[nodiscard]] std::span<const CatalogVirtualTable> virtual_tables() const noexcept {
    return virtual_tables_;
  }
  [[nodiscard]] std::span<const CatalogAttachedSchema> attached_schemas() const noexcept {
    return attached_schemas_;
  }

  [[nodiscard]] const SyntaxTree& definition(SchemaDefinitionId id) const noexcept {
    assert(id.value < definitions_.size());
    return definitions_[id.value];
  }
  [[nodiscard]] const Expression& expression(SchemaExpression expression_ref) const noexcept {
    return definition(expression_ref.definition).expression(expression_ref.expression);
  }
  [[nodiscard]] const CatalogTable& table(TableId id) const noexcept {
    assert(id.value < tables_.size());
    return tables_[id.value];
  }
  [[nodiscard]] std::span<const CatalogColumnHotView> table_column_hot_views(
      TableId id) const noexcept {
    assert(id.value < table_column_name_ranges_.size());
    const ColumnNameRange range = table_column_name_ranges_[id.value];
    return std::span<const CatalogColumnHotView>{column_hot_views_.data() + range.begin,
                                                 range.count};
  }
  [[nodiscard]] const CatalogColumn& column(TableId table_id, ColumnId column_id) const noexcept {
    const CatalogTable& catalog_table = table(table_id);
    assert(column_id.value < catalog_table.columns.size());
    return catalog_table.columns[column_id.value];
  }
  [[nodiscard]] const CatalogIndex& index(IndexId id) const noexcept {
    assert(id.value < indexes_.size());
    return indexes_[id.value];
  }
  [[nodiscard]] const CatalogView& view(ViewId id) const noexcept {
    assert(id.value < views_.size());
    return views_[id.value];
  }
  [[nodiscard]] const CatalogTrigger& trigger(TriggerId id) const noexcept {
    assert(id.value < triggers_.size());
    return triggers_[id.value];
  }
  [[nodiscard]] const CatalogVirtualTable& virtual_table(VirtualTableId id) const noexcept {
    assert(id.value < virtual_tables_.size());
    return virtual_tables_[id.value];
  }
  [[nodiscard]] std::span<const IndexId> table_indexes(TableId table_id) const noexcept {
    assert(table_id.value < table_indexes_.size());
    return table_indexes_[table_id.value];
  }
  [[nodiscard]] std::optional<IndexId> primary_key_index(TableId table_id) const noexcept {
    assert(table_id.value < primary_key_indexes_.size());
    return primary_key_indexes_[table_id.value];
  }

  [[nodiscard]] std::optional<std::uint16_t> FindSchemaDatabaseIndex(
      std::string_view schema_name) const noexcept;
  [[nodiscard]] std::optional<std::string_view> SchemaNameForDatabase(
      std::uint16_t database_index) const noexcept;
  [[nodiscard]] std::optional<TableId> FindTable(std::string_view name) const noexcept;
  [[nodiscard]] std::optional<TableId> FindTable(std::string_view name,
                                                 std::uint16_t database_index) const noexcept;
  [[nodiscard]] std::optional<IndexId> FindIndex(std::string_view name) const noexcept;
  [[nodiscard]] std::optional<IndexId> FindIndex(std::string_view name,
                                                 std::uint16_t database_index) const noexcept;
  [[nodiscard]] std::optional<ViewId> FindView(std::string_view name) const noexcept;
  [[nodiscard]] std::optional<ViewId> FindView(std::string_view name,
                                               SchemaScope scope) const noexcept;
  [[nodiscard]] std::optional<TriggerId> FindTrigger(std::string_view name) const noexcept;
  [[nodiscard]] std::optional<TriggerId> FindTrigger(std::string_view name,
                                                     SchemaScope scope) const noexcept;
  [[nodiscard]] std::optional<VirtualTableId> FindVirtualTable(
      std::string_view name) const noexcept;
  [[nodiscard]] std::optional<ColumnId> FindColumn(TableId table,
                                                   std::string_view name) const noexcept;
  [[nodiscard]] bool has_temp_objects() const noexcept {
    return has_temp_views_ || has_temp_triggers_ || has_temp_tables_;
  }
  [[nodiscard]] bool has_extra_database_objects() const noexcept { return has_extra_db_objects_; }

 private:
  struct TempFlags {
    bool has_temp_views = false;
    bool has_temp_triggers = false;
    bool has_temp_tables = false;
    bool has_extra_db_objects = false;
  };

  struct ColumnNameRange {
    std::size_t begin = 0U;
    std::size_t count = 0U;
  };

  void BuildColumnNameViews();

  CatalogSnapshot(std::string schema_name, CatalogVersion version,
                  std::vector<SyntaxTree> definitions, std::vector<CatalogTable> tables,
                  std::vector<CatalogIndex> indexes, std::vector<CatalogView> views,
                  std::vector<CatalogTrigger> triggers,
                  std::vector<CatalogVirtualTable> virtual_tables,
                  std::vector<CatalogAttachedSchema> attached_schemas,
                  std::vector<TableId> table_lookup, std::vector<IndexId> index_lookup,
                  std::vector<ViewId> view_lookup, std::vector<ViewId> temp_view_lookup,
                  std::vector<TriggerId> trigger_lookup, std::vector<TriggerId> temp_trigger_lookup,
                  std::vector<VirtualTableId> virtual_table_lookup,
                  std::vector<std::vector<ColumnId>> column_lookups,
                  std::vector<std::vector<IndexId>> table_indexes,
                  std::vector<std::optional<IndexId>> primary_key_indexes,
                  TempFlags flags) noexcept;

  std::string schema_name_;
  CatalogVersion version_;
  std::vector<SyntaxTree> definitions_;
  std::vector<CatalogTable> tables_;
  std::vector<CatalogIndex> indexes_;
  std::vector<CatalogView> views_;
  std::vector<CatalogTrigger> triggers_;
  std::vector<CatalogVirtualTable> virtual_tables_;
  std::vector<CatalogAttachedSchema> attached_schemas_;
  std::vector<TableId> table_lookup_;
  std::vector<IndexId> index_lookup_;
  std::vector<ViewId> view_lookup_;
  std::vector<ViewId> temp_view_lookup_;
  std::vector<TriggerId> trigger_lookup_;
  std::vector<TriggerId> temp_trigger_lookup_;
  std::vector<VirtualTableId> virtual_table_lookup_;
  std::vector<std::vector<ColumnId>> column_lookups_;
  std::vector<std::string_view> column_name_views_;
  std::vector<CatalogColumnHotView> column_hot_views_;
  std::vector<ColumnNameRange> table_column_name_ranges_;
  std::vector<std::vector<IndexId>> table_indexes_;
  std::vector<std::optional<IndexId>> primary_key_indexes_;
  bool has_temp_views_ = false;
  bool has_temp_triggers_ = false;
  bool has_temp_tables_ = false;
  bool has_extra_db_objects_ = false;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_CATALOG_CATALOG_HPP_
