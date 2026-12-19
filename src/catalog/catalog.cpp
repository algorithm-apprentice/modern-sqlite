#include "modern_sqlite/catalog/catalog.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "type_affinity.hpp"

namespace modern_sqlite {
namespace {

using ValidationStatus = std::expected<void, CatalogValidationError>;

struct CatalogBuildData {
  std::string schema_name;
  CatalogVersion version;
  std::vector<SyntaxTree> definitions;
  std::vector<CatalogTable> tables;
  std::vector<CatalogIndex> indexes;
  std::vector<CatalogView> views;
  std::vector<CatalogTrigger> triggers;
  std::vector<CatalogVirtualTable> virtual_tables;
  std::vector<CatalogAttachedSchema> attached_schemas;
  std::vector<TableId> table_lookup;
  std::vector<IndexId> index_lookup;
  std::vector<ViewId> view_lookup;
  std::vector<ViewId> temp_view_lookup;
  std::vector<TriggerId> trigger_lookup;
  std::vector<TriggerId> temp_trigger_lookup;
  std::vector<VirtualTableId> virtual_table_lookup;
  std::vector<std::vector<ColumnId>> column_lookups;
  std::vector<std::vector<IndexId>> table_indexes;
  std::vector<std::optional<IndexId>> primary_key_indexes;
  bool has_temp_views = false;
  bool has_temp_triggers = false;
  bool has_temp_tables = false;
  bool has_extra_db_objects = false;
};

constexpr std::size_t kEmptyLookupValue = std::numeric_limits<std::size_t>::max();
constexpr std::uint32_t kMinimumCatalogRootPage = 2U;
constexpr std::uint32_t kMaximumCatalogRootPage = 0xfffffffeU;

[[nodiscard]] bool IsValidRootPage(RootPageId root_page) noexcept {
  return root_page.value >= kMinimumCatalogRootPage && root_page.value <= kMaximumCatalogRootPage;
}

[[nodiscard]] std::size_t CatalogNameHash(std::string_view name) noexcept {
  std::uint32_t hash = 0;
  for (const char character : name) {
    const auto byte = static_cast<std::uint8_t>(static_cast<unsigned char>(character));
    hash += SqliteToLower(byte);
    hash *= 0x9e3779b1U;
  }
  return hash;
}

template <typename Id>
[[nodiscard]] std::vector<Id> CreateLookup(std::size_t entry_count) {
  if (entry_count == 0) {
    return {};
  }
  assert(entry_count <= std::numeric_limits<std::size_t>::max() / 2U);
  const std::size_t capacity = std::bit_ceil(entry_count * 2U);
  return std::vector<Id>(capacity, Id{kEmptyLookupValue});
}

template <typename Id, typename NameAt>
[[nodiscard]] std::optional<Id> InsertLookup(std::vector<Id>& lookup, Id id, std::string_view name,
                                             NameAt name_at) noexcept {
  assert(!lookup.empty());
  const std::size_t mask = lookup.size() - 1U;
  std::size_t position = CatalogNameHash(name) & mask;
  while (lookup[position].value != kEmptyLookupValue) {
    if (CatalogNamesEqual(name_at(lookup[position]), name)) {
      return lookup[position];
    }
    position = (position + 1U) & mask;
  }
  lookup[position] = id;
  return std::nullopt;
}

template <typename Id, typename NameAt>
[[nodiscard]] std::optional<Id> FindLookup(std::span<const Id> lookup, std::string_view name,
                                           NameAt name_at) noexcept {
  if (lookup.empty()) {
    return std::nullopt;
  }
  const std::size_t mask = lookup.size() - 1U;
  std::size_t position = CatalogNameHash(name) & mask;
  while (lookup[position].value != kEmptyLookupValue) {
    if (CatalogNamesEqual(name_at(lookup[position]), name)) {
      return lookup[position];
    }
    position = (position + 1U) & mask;
  }
  return std::nullopt;
}

[[nodiscard]] bool ContainsFolded(std::string_view text, std::string_view needle) noexcept {
  if (needle.size() > text.size()) {
    return false;
  }
  for (std::size_t begin = 0; begin + needle.size() <= text.size(); ++begin) {
    bool matches = true;
    for (std::size_t offset = 0; offset < needle.size(); ++offset) {
      const auto text_byte =
          static_cast<std::uint8_t>(static_cast<unsigned char>(text[begin + offset]));
      const auto needle_byte =
          static_cast<std::uint8_t>(static_cast<unsigned char>(needle[offset]));
      if (SqliteToLower(text_byte) != SqliteToLower(needle_byte)) {
        matches = false;
        break;
      }
    }
    if (matches) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool ContainsNull(std::string_view value) noexcept {
  return value.find('\0') != std::string_view::npos;
}

[[nodiscard]] bool IsValid(ConflictAction action) noexcept {
  switch (action) {
    case ConflictAction::Default:
    case ConflictAction::Rollback:
    case ConflictAction::Abort:
    case ConflictAction::Fail:
    case ConflictAction::Ignore:
    case ConflictAction::Replace:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsEffectiveSortOrder(SortOrder order) noexcept {
  return order == SortOrder::Ascending || order == SortOrder::Descending;
}

[[nodiscard]] bool IsValid(IndexOrigin origin) noexcept {
  switch (origin) {
    case IndexOrigin::CreateIndex:
    case IndexOrigin::UniqueConstraint:
    case IndexOrigin::PrimaryKey:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(ForeignKeyAction value) noexcept {
  switch (value) {
    case ForeignKeyAction::NoAction:
    case ForeignKeyAction::Restrict:
    case ForeignKeyAction::SetNull:
    case ForeignKeyAction::SetDefault:
    case ForeignKeyAction::Cascade:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsValid(ForeignKeyDeferrable value) noexcept {
  switch (value) {
    case ForeignKeyDeferrable::None:
    case ForeignKeyDeferrable::DeferrableInitiallyImmediate:
    case ForeignKeyDeferrable::DeferrableInitiallyDeferred:
      return true;
  }
  return false;
}

[[nodiscard]] CatalogValidationError ValidationError(
    CatalogValidationCode code, CatalogObjectKind owner_kind, std::size_t owner_index,
    std::string detail, CatalogMemberKind member_kind = CatalogMemberKind::None,
    std::size_t member_index = 0) {
  return CatalogValidationError{
      .code = code,
      .location =
          CatalogValidationLocation{
              .owner_kind = owner_kind,
              .owner_index = owner_index,
              .member_kind = member_kind,
              .member_index = member_index,
          },
      .detail = std::move(detail),
  };
}

[[nodiscard]] ValidationStatus Success() { return {}; }

[[nodiscard]] ValidationStatus Failure(CatalogValidationError error) {
  return std::unexpected(std::move(error));
}

[[nodiscard]] std::optional<TypeAffinity> StrictAffinity(
    std::optional<std::string_view> declared_type) noexcept {
  if (!declared_type.has_value()) {
    return std::nullopt;
  }
  if (CatalogNamesEqual(*declared_type, "ANY") || CatalogNamesEqual(*declared_type, "BLOB")) {
    return TypeAffinity::Blob;
  }
  if (CatalogNamesEqual(*declared_type, "INT") || CatalogNamesEqual(*declared_type, "INTEGER")) {
    return TypeAffinity::Integer;
  }
  if (CatalogNamesEqual(*declared_type, "REAL")) {
    return TypeAffinity::Real;
  }
  if (CatalogNamesEqual(*declared_type, "TEXT")) {
    return TypeAffinity::Text;
  }
  return std::nullopt;
}

[[nodiscard]] bool SameColumnIdentity(const CatalogIndexTerm& left,
                                      const CatalogIndexTerm& right) noexcept {
  const auto* left_column = std::get_if<ColumnId>(&left.target);
  const auto* right_column = std::get_if<ColumnId>(&right.target);
  return left_column != nullptr && right_column != nullptr && *left_column == *right_column &&
         CatalogNamesEqual(left.collation_name, right.collation_name);
}

[[nodiscard]] bool ContainsColumn(std::span<const CatalogIndexTerm> terms,
                                  ColumnId column) noexcept {
  return std::ranges::any_of(terms, [column](const CatalogIndexTerm& term) {
    const auto* target = std::get_if<ColumnId>(&term.target);
    return target != nullptr && *target == column;
  });
}

[[nodiscard]] bool ContainsColumnIdentity(std::span<const CatalogIndexTerm> terms,
                                          const CatalogIndexTerm& candidate) noexcept {
  return std::ranges::any_of(terms, [&candidate](const CatalogIndexTerm& term) {
    return SameColumnIdentity(term, candidate);
  });
}

[[nodiscard]] bool TermsMatch(const CatalogIndexTerm& actual, const CatalogIndexTerm& expected) {
  return actual.target == expected.target &&
         CatalogNamesEqual(actual.collation_name, expected.collation_name) &&
         actual.order == expected.order;
}

class CatalogBuilder final {
 public:
  explicit CatalogBuilder(CatalogInput input)
      : input_(std::move(input)),
        definition_owner_counts_(input_.definitions.size(), 0),
        table_indexes_(input_.tables.size()),
        primary_key_indexes_(input_.tables.size()) {}

  [[nodiscard]] std::expected<CatalogBuildData, CatalogValidationError> Build() {
    if (ContainsNull(input_.schema_name)) {
      return std::unexpected(ValidationError(CatalogValidationCode::InvalidString,
                                             CatalogObjectKind::Schema, 0,
                                             "schema name contains an embedded NUL"));
    }

    if (auto status = BuildTables(); !status.has_value()) {
      return std::unexpected(std::move(status.error()));
    }
    if (auto status = BuildIndexes(); !status.has_value()) {
      return std::unexpected(std::move(status.error()));
    }
    if (auto status = BuildViews(); !status.has_value()) {
      return std::unexpected(std::move(status.error()));
    }
    if (auto status = BuildTriggers(); !status.has_value()) {
      return std::unexpected(std::move(status.error()));
    }
    if (auto status = BuildVirtualTables(); !status.has_value()) {
      return std::unexpected(std::move(status.error()));
    }
    if (auto status = ValidateObjectNames(); !status.has_value()) {
      return std::unexpected(std::move(status.error()));
    }
    if (auto status = ValidateRoots(); !status.has_value()) {
      return std::unexpected(std::move(status.error()));
    }
    if (auto status = ValidateIndexRelationships(); !status.has_value()) {
      return std::unexpected(std::move(status.error()));
    }
    if (auto status = ValidateDefinitionOwnership(); !status.has_value()) {
      return std::unexpected(std::move(status.error()));
    }

    return CatalogBuildData{
        .schema_name = std::move(input_.schema_name),
        .version = input_.version,
        .definitions = std::move(input_.definitions),
        .tables = std::move(tables_),
        .indexes = std::move(indexes_),
        .views = std::move(views_),
        .triggers = std::move(triggers_),
        .virtual_tables = std::move(virtual_tables_),
        .attached_schemas = std::move(input_.attached_schemas),
        .table_lookup = std::move(table_lookup_),
        .index_lookup = std::move(index_lookup_),
        .view_lookup = std::move(view_lookup_),
        .temp_view_lookup = std::move(temp_view_lookup_),
        .trigger_lookup = std::move(trigger_lookup_),
        .temp_trigger_lookup = std::move(temp_trigger_lookup_),
        .virtual_table_lookup = std::move(virtual_table_lookup_),
        .column_lookups = std::move(column_lookups_),
        .table_indexes = std::move(table_indexes_),
        .primary_key_indexes = std::move(primary_key_indexes_),
        .has_temp_views = has_temp_views_,
        .has_temp_triggers = has_temp_triggers_,
        .has_temp_tables = has_temp_tables_,
        .has_extra_db_objects = has_extra_db_objects_,
    };
  }

 private:
  [[nodiscard]] ValidationStatus ValidateDefinition(SchemaDefinitionId definition,
                                                    CatalogObjectKind owner_kind,
                                                    std::size_t owner_index, bool expect_table,
                                                    bool primary_owner) {
    if (definition.value >= input_.definitions.size()) {
      return Failure(ValidationError(CatalogValidationCode::InvalidReference, owner_kind,
                                     owner_index, "schema definition reference is out of range"));
    }
    const Statement& statement = input_.definitions[definition.value].statement();
    const bool matches = expect_table
                             ? (std::holds_alternative<CreateTableStatement>(statement) &&
                                !std::get<CreateTableStatement>(statement).as_query.has_value())
                             : std::holds_alternative<CreateIndexStatement>(statement);
    if (!matches) {
      return Failure(ValidationError(
          CatalogValidationCode::DefinitionMismatch, owner_kind, owner_index,
          expect_table ? "catalog table requires a CREATE TABLE definition"
                       : "explicit catalog index requires a CREATE INDEX definition"));
    }
    if (primary_owner) {
      if (definition_owner_counts_[definition.value] != 0U) {
        return Failure(
            ValidationError(CatalogValidationCode::DefinitionMismatch, owner_kind, owner_index,
                            "schema definition has more than one primary catalog owner"));
      }
      definition_owner_counts_[definition.value] = 1U;
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidateExpression(SchemaExpression expression,
                                                    SchemaDefinitionId expected_definition,
                                                    CatalogObjectKind owner_kind,
                                                    std::size_t owner_index,
                                                    CatalogMemberKind member_kind,
                                                    std::size_t member_index) const {
    if (expression.definition.value >= input_.definitions.size()) {
      return Failure(ValidationError(CatalogValidationCode::InvalidReference, owner_kind,
                                     owner_index, "schema expression definition is out of range",
                                     member_kind, member_index));
    }
    if (expression.definition != expected_definition) {
      return Failure(ValidationError(
          CatalogValidationCode::DefinitionMismatch, owner_kind, owner_index,
          "schema expression belongs to a different DDL definition", member_kind, member_index));
    }
    if (expression.expression.value >=
        input_.definitions[expression.definition.value].expressions().size()) {
      return Failure(ValidationError(CatalogValidationCode::InvalidReference, owner_kind,
                                     owner_index, "schema expression ID is out of range",
                                     member_kind, member_index));
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidateTableStatistics(const TableStatistics& statistics,
                                                         std::size_t table_index) const {
    if (!statistics.has_stat1 &&
        (statistics.estimated_rows.has_value() || statistics.average_row_size.has_value())) {
      return Failure(ValidationError(CatalogValidationCode::InvalidStatistics,
                                     CatalogObjectKind::Table, table_index,
                                     "table statistics exist without a STAT1 row"));
    }
    if (statistics.average_row_size.has_value() && *statistics.average_row_size < 2U) {
      return Failure(ValidationError(
          CatalogValidationCode::InvalidStatistics, CatalogObjectKind::Table, table_index,
          "table average row size must be at least two", CatalogMemberKind::StatisticValue, 0));
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidateIndexStatistics(const IndexStatistics& statistics,
                                                         std::size_t key_term_count,
                                                         std::size_t index) const {
    if (!statistics.has_stat1 &&
        (!statistics.rows_per_prefix.empty() || statistics.average_row_size.has_value() ||
         statistics.unordered || statistics.no_skip_scan)) {
      return Failure(ValidationError(CatalogValidationCode::InvalidStatistics,
                                     CatalogObjectKind::Index, index,
                                     "index statistics exist without a STAT1 row"));
    }
    if (statistics.rows_per_prefix.size() > key_term_count + 1U) {
      return Failure(ValidationError(CatalogValidationCode::InvalidStatistics,
                                     CatalogObjectKind::Index, index,
                                     "index STAT1 supplies too many prefix estimates",
                                     CatalogMemberKind::StatisticValue, key_term_count + 1U));
    }
    if (statistics.average_row_size.has_value() && *statistics.average_row_size < 2U) {
      return Failure(ValidationError(
          CatalogValidationCode::InvalidStatistics, CatalogObjectKind::Index, index,
          "index average row size must be at least two", CatalogMemberKind::StatisticValue, 0));
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus BuildTables() {
    tables_.reserve(input_.tables.size());
    column_lookups_.reserve(input_.tables.size());

    for (std::size_t table_index = 0; table_index < input_.tables.size(); ++table_index) {
      CatalogTableInput& input = input_.tables[table_index];
      if (ContainsNull(input.name)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                       CatalogObjectKind::Table, table_index,
                                       "table name contains an embedded NUL"));
      }
      if (!IsValidRootPage(input.root_page)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidRootPage,
                                       CatalogObjectKind::Table, table_index,
                                       "table root page is outside SQLite's usable range"));
      }
      if (input.columns.empty()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::Table, table_index,
                                       "table must contain at least one column"));
      }
      if (!IsValid(input.rowid_primary_key_conflict)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::Table, table_index,
                                       "rowid primary-key conflict action is invalid"));
      }
      if (input.without_rowid && input.rowid_alias.has_value()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::Table, table_index,
                                       "WITHOUT ROWID table cannot have a rowid alias"));
      }
      if (input.autoincrement && !input.rowid_alias.has_value()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::Table, table_index,
                                       "AUTOINCREMENT requires an INTEGER PRIMARY KEY alias"));
      }
      if (input.rowid_alias.has_value() && input.rowid_alias->value >= input.columns.size()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidReference,
                                       CatalogObjectKind::Table, table_index,
                                       "rowid alias column is out of range",
                                       CatalogMemberKind::Column, input.rowid_alias->value));
      }
      if (auto status = ValidateDefinition(input.definition, CatalogObjectKind::Table, table_index,
                                           true, true);
          !status.has_value()) {
        return status;
      }
      if (auto status = ValidateTableStatistics(input.statistics, table_index);
          !status.has_value()) {
        return status;
      }

      std::vector<CatalogColumn> columns;
      columns.reserve(input.columns.size());
      std::uint32_t next_storage_index = 0;
      std::size_t non_generated_count = 0;
      bool has_generated_columns = false;
      bool has_virtual_columns = false;
      for (std::size_t column_index = 0; column_index < input.columns.size(); ++column_index) {
        CatalogColumnInput& column = input.columns[column_index];
        if (ContainsNull(column.name) ||
            (column.declared_type.has_value() && ContainsNull(*column.declared_type)) ||
            ContainsNull(column.collation_name)) {
          return Failure(ValidationError(
              CatalogValidationCode::InvalidString, CatalogObjectKind::Table, table_index,
              "column metadata contains an embedded NUL", CatalogMemberKind::Column, column_index));
        }
        if (column.not_null_conflict.has_value() && !IsValid(*column.not_null_conflict)) {
          return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                         CatalogObjectKind::Table, table_index,
                                         "column NOT NULL conflict action is invalid",
                                         CatalogMemberKind::Column, column_index));
        }
        if (column.generated_kind != GeneratedColumnKind::None &&
            column.generated_kind != GeneratedColumnKind::Virtual &&
            column.generated_kind != GeneratedColumnKind::Stored) {
          return Failure(ValidationError(
              CatalogValidationCode::InvalidTableShape, CatalogObjectKind::Table, table_index,
              "generated column storage kind is invalid", CatalogMemberKind::Column, column_index));
        }
        if (column.generated_kind != GeneratedColumnKind::None) {
          has_generated_columns = true;
          if (column.generated_kind == GeneratedColumnKind::Virtual) {
            has_virtual_columns = true;
          }
          if (!column.generated_expression.has_value()) {
            return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                           CatalogObjectKind::Table, table_index,
                                           "generated column requires an expression",
                                           CatalogMemberKind::Column, column_index));
          }
          if (column.default_expression.has_value() || column.primary_key) {
            return Failure(ValidationError(
                CatalogValidationCode::InvalidTableShape, CatalogObjectKind::Table, table_index,
                "generated column cannot combine with DEFAULT or PRIMARY KEY",
                CatalogMemberKind::Column, column_index));
          }
          if (auto status = ValidateExpression(*column.generated_expression, input.definition,
                                               CatalogObjectKind::Table, table_index,
                                               CatalogMemberKind::DefaultExpression, column_index);
              !status.has_value()) {
            return status;
          }
        } else {
          ++non_generated_count;
          if (column.generated_expression.has_value()) {
            return Failure(ValidationError(
                CatalogValidationCode::InvalidTableShape, CatalogObjectKind::Table, table_index,
                "non-generated column cannot have a generated expression",
                CatalogMemberKind::Column, column_index));
          }
        }
        if (column.default_expression.has_value()) {
          if (auto status = ValidateExpression(*column.default_expression, input.definition,
                                               CatalogObjectKind::Table, table_index,
                                               CatalogMemberKind::DefaultExpression, column_index);
              !status.has_value()) {
            return status;
          }
        }
        if (column.missing_record_value != nullptr && !column.default_expression.has_value()) {
          return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                         CatalogObjectKind::Table, table_index,
                                         "missing-record value requires a default expression",
                                         CatalogMemberKind::Column, column_index));
        }

        const auto resolved_affinity = internal::DetermineColumnAffinity(
            column.declared_type ? std::optional<std::string_view>{*column.declared_type}
                                 : std::nullopt,
            input.strict);
        if (!resolved_affinity.has_value()) {
          return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                         CatalogObjectKind::Table, table_index,
                                         "STRICT column has a missing or unsupported declared type",
                                         CatalogMemberKind::Column, column_index));
        }
        const TypeAffinity affinity = *resolved_affinity;

        std::optional<ConflictAction> effective_not_null = column.not_null_conflict;
        const bool is_rowid_alias =
            input.rowid_alias.has_value() && input.rowid_alias->value == column_index;
        if (!effective_not_null.has_value() && column.primary_key &&
            (input.without_rowid || (input.strict && !is_rowid_alias))) {
          effective_not_null = ConflictAction::Abort;
        }

        std::shared_ptr<const SqlValue> missing_record_value;
        if (column.missing_record_value != nullptr) {
          missing_record_value = std::make_shared<const SqlValue>(
              ApplyAffinity(column.missing_record_value->Clone(), affinity));
        }

        std::optional<std::uint32_t> storage_index;
        if (column.generated_kind != GeneratedColumnKind::Virtual) {
          storage_index = next_storage_index++;
        }

        const bool binary_collation = (column.collation_name == "BINARY");
        columns.push_back(CatalogColumn{
            .name = std::move(column.name),
            .declared_type = std::move(column.declared_type),
            .affinity = affinity,
            .collation_name = std::move(column.collation_name),
            .declared_not_null_conflict = column.not_null_conflict,
            .effective_not_null_conflict = effective_not_null,
            .primary_key = column.primary_key,
            .default_expression = column.default_expression,
            .missing_record_value = std::move(missing_record_value),
            .generated_kind = column.generated_kind,
            .generated_expression = column.generated_expression,
            .storage_index = storage_index,
            .binary_collation = binary_collation,
        });
      }
      if (non_generated_count == 0U) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::Table, table_index,
                                       "table must have at least one non-generated column"));
      }

      if (input.rowid_alias.has_value()) {
        const CatalogColumn& alias = columns[input.rowid_alias->value];
        if (!alias.primary_key || !alias.declared_type.has_value() ||
            !CatalogNamesEqual(*alias.declared_type, "INTEGER")) {
          return Failure(ValidationError(
              CatalogValidationCode::InvalidTableShape, CatalogObjectKind::Table, table_index,
              "rowid alias must be a primary-key column declared exactly INTEGER",
              CatalogMemberKind::Column, input.rowid_alias->value));
        }
      }

      for (std::size_t check_index = 0; check_index < input.check_constraints.size();
           ++check_index) {
        if (auto status = ValidateExpression(input.check_constraints[check_index], input.definition,
                                             CatalogObjectKind::Table, table_index,
                                             CatalogMemberKind::CheckExpression, check_index);
            !status.has_value()) {
          return status;
        }
      }

      for (const CatalogForeignKey& fk : input.foreign_keys) {
        if (fk.child_columns.empty() || ContainsNull(fk.parent_table) ||
            (!fk.parent_columns.empty() && fk.parent_columns.size() != fk.child_columns.size()) ||
            !IsValid(fk.on_delete) || !IsValid(fk.on_update) || !IsValid(fk.deferrable)) {
          return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                         CatalogObjectKind::Table, table_index,
                                         "table foreign-key constraint is invalid"));
        }
        for (const ColumnId col_id : fk.child_columns) {
          if (col_id.value >= columns.size()) {
            return Failure(ValidationError(CatalogValidationCode::InvalidReference,
                                           CatalogObjectKind::Table, table_index,
                                           "foreign-key column index is out of range"));
          }
        }
        for (const std::string& pcol : fk.parent_columns) {
          if (ContainsNull(pcol)) {
            return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                           CatalogObjectKind::Table, table_index,
                                           "foreign-key parent column name is invalid"));
          }
        }
      }

      std::vector<ColumnId> column_lookup = CreateLookup<ColumnId>(columns.size());
      for (std::size_t index = 0; index < columns.size(); ++index) {
        if (InsertLookup(
                column_lookup, ColumnId{index}, columns[index].name,
                [&columns](ColumnId id) -> std::string_view { return columns[id.value].name; })
                .has_value()) {
          return Failure(ValidationError(
              CatalogValidationCode::DuplicateName, CatalogObjectKind::Table, table_index,
              "table contains duplicate column names", CatalogMemberKind::Column, index));
        }
      }

      if (input.database_index == kTempDatabaseIndex) {
        has_temp_tables_ = true;
      }
      if (input.database_index != kMainDatabaseIndex) {
        has_extra_db_objects_ = true;
      }
      const auto affinity_units = [](TypeAffinity aff) noexcept -> std::uint64_t {
        switch (aff) {
          case TypeAffinity::Integer:
          case TypeAffinity::Real:
          case TypeAffinity::Numeric:
            return 1U;
          case TypeAffinity::None:
          case TypeAffinity::Text:
          case TypeAffinity::Blob:
            return 5U;
        }
        return 5U;
      };
      std::uint64_t table_units = 0U;
      for (const CatalogColumn& col : columns) {
        const std::uint64_t add = affinity_units(col.affinity);
        table_units = (add > std::numeric_limits<std::uint64_t>::max() - table_units)
                          ? std::numeric_limits<std::uint64_t>::max()
                          : table_units + add;
      }
      if (!input.rowid_alias.has_value() &&
          table_units < std::numeric_limits<std::uint64_t>::max()) {
        ++table_units;
      }
      const std::uint64_t table_derived_row_size =
          table_units > std::numeric_limits<std::uint64_t>::max() / 4U
              ? std::numeric_limits<std::uint64_t>::max()
              : table_units * 4U;
      tables_.push_back(CatalogTable{
          .definition = input.definition,
          .name = std::move(input.name),
          .root_page = input.root_page,
          .database_index = input.database_index,
          .schema_name = std::move(input.schema_name),
          .columns = std::move(columns),
          .check_constraints = std::move(input.check_constraints),
          .foreign_keys = std::move(input.foreign_keys),
          .rowid_alias = input.rowid_alias,
          .rowid_primary_key_conflict = input.rowid_primary_key_conflict,
          .without_rowid = input.without_rowid,
          .strict = input.strict,
          .autoincrement = input.autoincrement,
          .has_generated_columns = has_generated_columns,
          .has_virtual_columns = has_virtual_columns,
          .stored_column_count = next_storage_index,
          .derived_row_size = table_derived_row_size,
          .statistics = input.statistics,
      });
      column_lookups_.push_back(std::move(column_lookup));
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus BuildIndexes() {
    indexes_.reserve(input_.indexes.size());
    for (std::size_t index = 0; index < input_.indexes.size(); ++index) {
      CatalogIndexInput& input = input_.indexes[index];
      if (ContainsNull(input.name)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                       CatalogObjectKind::Index, index,
                                       "index name contains an embedded NUL"));
      }
      if (input.table.value >= tables_.size()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidReference,
                                       CatalogObjectKind::Index, index,
                                       "index table reference is out of range"));
      }
      if (!IsValidRootPage(input.root_page)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidRootPage,
                                       CatalogObjectKind::Index, index,
                                       "index root page is outside SQLite's usable range"));
      }
      if (!IsValid(input.origin)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                       CatalogObjectKind::Index, index, "index origin is invalid"));
      }
      if (input.key_term_count == 0U || input.key_term_count > input.terms.size()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                       CatalogObjectKind::Index, index,
                                       "index key term count is invalid"));
      }
      if (input.unique != input.conflict_action.has_value() ||
          (input.conflict_action.has_value() && !IsValid(*input.conflict_action))) {
        return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                       CatalogObjectKind::Index, index,
                                       "index uniqueness and conflict metadata disagree"));
      }
      if (input.origin != IndexOrigin::CreateIndex && !input.unique) {
        return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                       CatalogObjectKind::Index, index,
                                       "automatic indexes must be unique"));
      }

      const CatalogTable& table = tables_[input.table.value];
      if (input.origin == IndexOrigin::CreateIndex) {
        if (auto status =
                ValidateDefinition(input.definition, CatalogObjectKind::Index, index, false, true);
            !status.has_value()) {
          return status;
        }
      } else {
        if (input.definition != table.definition) {
          return Failure(ValidationError(CatalogValidationCode::DefinitionMismatch,
                                         CatalogObjectKind::Index, index,
                                         "automatic index must use its table definition"));
        }
        if (auto status =
                ValidateDefinition(input.definition, CatalogObjectKind::Index, index, true, false);
            !status.has_value()) {
          return status;
        }
      }

      for (std::size_t term_index = 0; term_index < input.terms.size(); ++term_index) {
        CatalogIndexTerm& term = input.terms[term_index];
        if (ContainsNull(term.collation_name)) {
          return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                         CatalogObjectKind::Index, index,
                                         "index collation contains an embedded NUL",
                                         CatalogMemberKind::IndexTerm, term_index));
        }
        if (!IsEffectiveSortOrder(term.order)) {
          return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                         CatalogObjectKind::Index, index,
                                         "physical index term must have an effective sort order",
                                         CatalogMemberKind::IndexTerm, term_index));
        }
        if (const auto* column = std::get_if<ColumnId>(&term.target); column != nullptr) {
          if (column->value >= table.columns.size()) {
            return Failure(ValidationError(CatalogValidationCode::InvalidReference,
                                           CatalogObjectKind::Index, index,
                                           "index column reference is out of range",
                                           CatalogMemberKind::IndexTerm, term_index));
          }
        } else if (const auto* expression = std::get_if<SchemaExpression>(&term.target);
                   expression != nullptr) {
          if (input.origin != IndexOrigin::CreateIndex || term_index >= input.key_term_count) {
            return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                           CatalogObjectKind::Index, index,
                                           "only explicit index key terms may contain expressions",
                                           CatalogMemberKind::IndexTerm, term_index));
          }
          if (auto status =
                  ValidateExpression(*expression, input.definition, CatalogObjectKind::Index, index,
                                     CatalogMemberKind::IndexTerm, term_index);
              !status.has_value()) {
            return status;
          }
        } else if (term_index < input.key_term_count) {
          return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                         CatalogObjectKind::Index, index,
                                         "rowid cannot be a declared index key term",
                                         CatalogMemberKind::IndexTerm, term_index));
        }
      }

      if (input.partial_predicate.has_value()) {
        if (input.origin != IndexOrigin::CreateIndex) {
          return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                         CatalogObjectKind::Index, index,
                                         "automatic index cannot have a partial predicate",
                                         CatalogMemberKind::PartialPredicate, 0));
        }
        if (auto status = ValidateExpression(*input.partial_predicate, input.definition,
                                             CatalogObjectKind::Index, index,
                                             CatalogMemberKind::PartialPredicate, 0);
            !status.has_value()) {
          return status;
        }
      }
      if (auto status = ValidateIndexStatistics(input.statistics, input.key_term_count, index);
          !status.has_value()) {
        return status;
      }

      if (input.database_index != kMainDatabaseIndex) {
        has_extra_db_objects_ = true;
      }
      indexes_.push_back(CatalogIndex{
          .definition = input.definition,
          .name = std::move(input.name),
          .table = input.table,
          .root_page = input.root_page,
          .database_index = input.database_index,
          .schema_name = std::move(input.schema_name),
          .origin = input.origin,
          .unique = input.unique,
          .conflict_action = input.conflict_action,
          .key_term_count = input.key_term_count,
          .terms = std::move(input.terms),
          .partial_predicate = input.partial_predicate,
          .statistics = std::move(input.statistics),
      });
      table_indexes_[input.table.value].push_back(IndexId{index});
      if (input.origin == IndexOrigin::PrimaryKey) {
        if (primary_key_indexes_[input.table.value].has_value()) {
          return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                         CatalogObjectKind::Index, index,
                                         "table has more than one primary-key index"));
        }
        primary_key_indexes_[input.table.value] = IndexId{index};
      }
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus BuildViews() {
    views_.reserve(input_.views.size());
    for (std::size_t index = 0; index < input_.views.size(); ++index) {
      CatalogViewInput& input = input_.views[index];
      if (input.definition.value >= input_.definitions.size()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidReference,
                                       CatalogObjectKind::View, index,
                                       "view schema definition reference is out of range"));
      }
      if (!std::holds_alternative<CreateViewStatement>(
              input_.definitions[input.definition.value].statement())) {
        return Failure(ValidationError(CatalogValidationCode::DefinitionMismatch,
                                       CatalogObjectKind::View, index,
                                       "catalog view requires a CREATE VIEW definition"));
      }
      if (definition_owner_counts_[input.definition.value] != 0U) {
        return Failure(
            ValidationError(CatalogValidationCode::DefinitionMismatch, CatalogObjectKind::View,
                            index, "schema definition has more than one primary catalog owner"));
      }
      definition_owner_counts_[input.definition.value] = 1U;
      if (input.name.empty() || ContainsNull(input.name)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                       CatalogObjectKind::View, index, "view name is invalid"));
      }
      for (const std::string& col : input.column_names) {
        if (col.empty() || ContainsNull(col)) {
          return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                         CatalogObjectKind::View, index,
                                         "view column name is invalid"));
        }
      }
      if (input.scope != SchemaScope::Main && input.scope != SchemaScope::Temp) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::View, index,
                                       "view schema scope is invalid"));
      }
      if (input.scope == SchemaScope::Temp) {
        has_temp_views_ = true;
      }
      views_.push_back(CatalogView{
          .definition = input.definition,
          .name = std::move(input.name),
          .column_names = std::move(input.column_names),
          .scope = input.scope,
      });
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus BuildTriggers() {
    triggers_.reserve(input_.triggers.size());
    for (std::size_t index = 0; index < input_.triggers.size(); ++index) {
      CatalogTriggerInput& input = input_.triggers[index];
      if (input.definition.value >= input_.definitions.size()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidReference,
                                       CatalogObjectKind::Trigger, index,
                                       "trigger schema definition reference is out of range"));
      }
      if (!std::holds_alternative<CreateTriggerStatement>(
              input_.definitions[input.definition.value].statement())) {
        return Failure(ValidationError(CatalogValidationCode::DefinitionMismatch,
                                       CatalogObjectKind::Trigger, index,
                                       "catalog trigger requires a CREATE TRIGGER definition"));
      }
      if (definition_owner_counts_[input.definition.value] != 0U) {
        return Failure(
            ValidationError(CatalogValidationCode::DefinitionMismatch, CatalogObjectKind::Trigger,
                            index, "schema definition has more than one primary catalog owner"));
      }
      definition_owner_counts_[input.definition.value] = 1U;
      if (input.name.empty() || ContainsNull(input.name)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                       CatalogObjectKind::Trigger, index,
                                       "trigger name is invalid"));
      }
      if (input.target_name.empty() || ContainsNull(input.target_name)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                       CatalogObjectKind::Trigger, index,
                                       "trigger target table name is invalid"));
      }
      if ((input.timing != TriggerTiming::Before && input.timing != TriggerTiming::After &&
           input.timing != TriggerTiming::InsteadOf) ||
          (input.event != TriggerEvent::Insert && input.event != TriggerEvent::Delete &&
           input.event != TriggerEvent::Update)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::Trigger, index,
                                       "trigger timing or event is invalid"));
      }
      if (!input.update_columns.empty() && input.event != TriggerEvent::Update) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::Trigger, index,
                                       "trigger UPDATE OF columns require an UPDATE event"));
      }
      for (const std::string& col : input.update_columns) {
        if (col.empty() || ContainsNull(col)) {
          return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                         CatalogObjectKind::Trigger, index,
                                         "trigger UPDATE OF column name is invalid"));
        }
      }
      if (input.when_expression.has_value()) {
        if (auto status =
                ValidateExpression(*input.when_expression, input.definition,
                                   CatalogObjectKind::Trigger, index, CatalogMemberKind::None, 0);
            !status.has_value()) {
          return status;
        }
      }
      if ((input.scope != SchemaScope::Main && input.scope != SchemaScope::Temp) ||
          (input.target_scope != SchemaScope::Main && input.target_scope != SchemaScope::Temp) ||
          (input.scope == SchemaScope::Main && input.target_scope != SchemaScope::Main)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::Trigger, index,
                                       "trigger schema scope is invalid"));
      }
      if (input.scope == SchemaScope::Temp) {
        has_temp_triggers_ = true;
      }
      triggers_.push_back(CatalogTrigger{
          .definition = input.definition,
          .name = std::move(input.name),
          .target_name = std::move(input.target_name),
          .timing = input.timing,
          .event = input.event,
          .update_columns = std::move(input.update_columns),
          .when_expression = input.when_expression,
          .scope = input.scope,
          .target_scope = input.target_scope,
      });
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus BuildVirtualTables() {
    virtual_tables_.reserve(input_.virtual_tables.size());
    for (std::size_t index = 0; index < input_.virtual_tables.size(); ++index) {
      CatalogVirtualTableInput& input = input_.virtual_tables[index];
      if (input.definition.value >= input_.definitions.size()) {
        return Failure(
            ValidationError(CatalogValidationCode::InvalidReference, CatalogObjectKind::Table,
                            index, "virtual table schema definition reference is out of range"));
      }
      if (!std::holds_alternative<CreateVirtualTableStatement>(
              input_.definitions[input.definition.value].statement())) {
        return Failure(ValidationError(
            CatalogValidationCode::DefinitionMismatch, CatalogObjectKind::Table, index,
            "catalog virtual table requires a CREATE VIRTUAL TABLE definition"));
      }
      if (definition_owner_counts_[input.definition.value] != 0U) {
        return Failure(
            ValidationError(CatalogValidationCode::DefinitionMismatch, CatalogObjectKind::Table,
                            index, "schema definition has more than one primary catalog owner"));
      }
      definition_owner_counts_[input.definition.value] = 1U;
      if (input.name.empty() || ContainsNull(input.name)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                       CatalogObjectKind::Table, index,
                                       "virtual table name is invalid"));
      }
      if (input.module_name.empty() || ContainsNull(input.module_name)) {
        return Failure(ValidationError(CatalogValidationCode::InvalidString,
                                       CatalogObjectKind::Table, index,
                                       "virtual table module name is invalid"));
      }
      virtual_tables_.push_back(CatalogVirtualTable{
          .definition = input.definition,
          .name = std::move(input.name),
          .module_name = std::move(input.module_name),
          .module_arguments = std::move(input.module_arguments),
      });
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidateObjectNames() {
    std::size_t main_table_count = 0U;
    for (const CatalogTable& tbl : tables_) {
      if (tbl.database_index == kMainDatabaseIndex) {
        ++main_table_count;
      }
    }
    table_lookup_ = CreateLookup<TableId>(main_table_count);
    for (std::size_t index = 0; index < tables_.size(); ++index) {
      if (tables_[index].database_index == kMainDatabaseIndex) {
        if (InsertLookup(table_lookup_, TableId{index}, tables_[index].name,
                         [this](TableId id) -> std::string_view { return tables_[id.value].name; })
                .has_value()) {
          return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                         CatalogObjectKind::Table, index,
                                         "schema contains duplicate table names"));
        }
      } else {
        for (std::size_t prev = 0; prev < index; ++prev) {
          if (tables_[prev].database_index == tables_[index].database_index &&
              CatalogNamesEqual(tables_[prev].name, tables_[index].name)) {
            return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                           CatalogObjectKind::Table, index,
                                           "schema contains duplicate table names"));
          }
        }
      }
    }

    std::size_t main_index_count = 0U;
    for (const CatalogIndex& idx : indexes_) {
      if (idx.database_index == kMainDatabaseIndex) {
        ++main_index_count;
      }
    }
    index_lookup_ = CreateLookup<IndexId>(main_index_count);
    for (std::size_t index = 0; index < indexes_.size(); ++index) {
      if (indexes_[index].database_index == kMainDatabaseIndex) {
        if (InsertLookup(index_lookup_, IndexId{index}, indexes_[index].name,
                         [this](IndexId id) -> std::string_view { return indexes_[id.value].name; })
                .has_value()) {
          return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                         CatalogObjectKind::Index, index,
                                         "schema contains duplicate index names"));
        }
      } else {
        for (std::size_t prev = 0; prev < index; ++prev) {
          if (indexes_[prev].database_index == indexes_[index].database_index &&
              CatalogNamesEqual(indexes_[prev].name, indexes_[index].name)) {
            return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                           CatalogObjectKind::Index, index,
                                           "schema contains duplicate index names"));
          }
        }
      }
    }

    std::size_t main_view_count = 0U;
    std::size_t temp_view_count = 0U;
    for (const CatalogView& view : views_) {
      if (view.scope == SchemaScope::Temp) {
        ++temp_view_count;
      } else {
        ++main_view_count;
      }
    }
    view_lookup_ = CreateLookup<ViewId>(main_view_count);
    temp_view_lookup_ = CreateLookup<ViewId>(temp_view_count);
    for (std::size_t index = 0; index < views_.size(); ++index) {
      if (views_[index].scope == SchemaScope::Temp) {
        if (InsertLookup(temp_view_lookup_, ViewId{index}, views_[index].name,
                         [this](ViewId id) -> std::string_view { return views_[id.value].name; })
                .has_value()) {
          return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                         CatalogObjectKind::View, index,
                                         "temp schema contains duplicate view names"));
        }
        continue;
      }
      if (InsertLookup(view_lookup_, ViewId{index}, views_[index].name,
                       [this](ViewId id) -> std::string_view { return views_[id.value].name; })
              .has_value()) {
        return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                       CatalogObjectKind::View, index,
                                       "schema contains duplicate view names"));
      }
      if (FindLookup(std::span<const TableId>{table_lookup_}, views_[index].name,
                     [this](TableId id) -> std::string_view { return tables_[id.value].name; })
              .has_value()) {
        return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                       CatalogObjectKind::View, index,
                                       "table and view names share the schema namespace"));
      }
    }

    std::size_t main_trigger_count = 0U;
    std::size_t temp_trigger_count = 0U;
    for (const CatalogTrigger& trigger : triggers_) {
      if (trigger.scope == SchemaScope::Temp) {
        ++temp_trigger_count;
      } else {
        ++main_trigger_count;
      }
    }
    trigger_lookup_ = CreateLookup<TriggerId>(main_trigger_count);
    temp_trigger_lookup_ = CreateLookup<TriggerId>(temp_trigger_count);
    for (std::size_t index = 0; index < triggers_.size(); ++index) {
      auto& lookup =
          triggers_[index].scope == SchemaScope::Temp ? temp_trigger_lookup_ : trigger_lookup_;
      if (InsertLookup(
              lookup, TriggerId{index}, triggers_[index].name,
              [this](TriggerId id) -> std::string_view { return triggers_[id.value].name; })
              .has_value()) {
        return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                       CatalogObjectKind::Trigger, index,
                                       "schema contains duplicate trigger names"));
      }
    }

    virtual_table_lookup_ = CreateLookup<VirtualTableId>(virtual_tables_.size());
    for (std::size_t index = 0; index < virtual_tables_.size(); ++index) {
      const std::string_view vname = virtual_tables_[index].name;
      if (InsertLookup(virtual_table_lookup_, VirtualTableId{index}, vname,
                       [this](VirtualTableId id) -> std::string_view {
                         return virtual_tables_[id.value].name;
                       })
              .has_value()) {
        return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                       CatalogObjectKind::Table, index,
                                       "schema contains duplicate virtual table names"));
      }
      if (FindLookup(std::span<const TableId>{table_lookup_}, vname,
                     [this](TableId id) -> std::string_view { return tables_[id.value].name; })
              .has_value() ||
          FindLookup(std::span<const ViewId>{view_lookup_}, vname,
                     [this](ViewId id) -> std::string_view { return views_[id.value].name; })
              .has_value()) {
        return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                       CatalogObjectKind::Table, index,
                                       "virtual table name conflicts with table or view"));
      }
    }

    for (std::size_t index = 0; index < indexes_.size(); ++index) {
      const std::uint16_t idx_db = indexes_[index].database_index;
      if (idx_db == kMainDatabaseIndex) {
        if (FindLookup(std::span<const TableId>{table_lookup_}, indexes_[index].name,
                       [this](TableId id) -> std::string_view { return tables_[id.value].name; })
                .has_value()) {
          return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                         CatalogObjectKind::Index, index,
                                         "table and index names share the schema namespace"));
        }
        if (FindLookup(std::span<const ViewId>{view_lookup_}, indexes_[index].name,
                       [this](ViewId id) -> std::string_view { return views_[id.value].name; })
                .has_value()) {
          return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                         CatalogObjectKind::Index, index,
                                         "view and index names share the schema namespace"));
        }
        if (FindLookup(std::span<const VirtualTableId>{virtual_table_lookup_}, indexes_[index].name,
                       [this](VirtualTableId id) -> std::string_view {
                         return virtual_tables_[id.value].name;
                       })
                .has_value()) {
          return Failure(
              ValidationError(CatalogValidationCode::DuplicateName, CatalogObjectKind::Index, index,
                              "virtual table and index names share the schema namespace"));
        }
      } else {
        for (const CatalogTable& tbl : tables_) {
          if (tbl.database_index == idx_db && CatalogNamesEqual(tbl.name, indexes_[index].name)) {
            return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                           CatalogObjectKind::Index, index,
                                           "table and index names share the schema namespace"));
          }
        }
        if (idx_db == kTempDatabaseIndex &&
            FindLookup(std::span<const ViewId>{temp_view_lookup_}, indexes_[index].name,
                       [this](ViewId id) -> std::string_view { return views_[id.value].name; })
                .has_value()) {
          return Failure(ValidationError(CatalogValidationCode::DuplicateName,
                                         CatalogObjectKind::Index, index,
                                         "view and index names share the schema namespace"));
        }
      }
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidateRoots() const {
    for (std::size_t table = 0; table < tables_.size(); ++table) {
      for (std::size_t previous = 0; previous < table; ++previous) {
        if (tables_[table].database_index == tables_[previous].database_index &&
            tables_[table].root_page == tables_[previous].root_page) {
          return Failure(ValidationError(CatalogValidationCode::InvalidRootPage,
                                         CatalogObjectKind::Table, table,
                                         "two tables share the same root page"));
        }
      }
    }

    for (std::size_t index = 0; index < indexes_.size(); ++index) {
      const CatalogIndex& catalog_index = indexes_[index];
      const CatalogTable& table = tables_[catalog_index.table.value];
      if (catalog_index.database_index != table.database_index) {
        return Failure(ValidationError(CatalogValidationCode::InvalidReference,
                                       CatalogObjectKind::Index, index,
                                       "index and target table belong to different databases"));
      }
      const bool is_without_rowid_primary =
          table.without_rowid && catalog_index.origin == IndexOrigin::PrimaryKey;
      for (std::size_t table_index = 0; table_index < tables_.size(); ++table_index) {
        if (catalog_index.database_index != tables_[table_index].database_index ||
            catalog_index.root_page != tables_[table_index].root_page) {
          continue;
        }
        if (!is_without_rowid_primary || table_index != catalog_index.table.value) {
          return Failure(ValidationError(CatalogValidationCode::InvalidRootPage,
                                         CatalogObjectKind::Index, index,
                                         "index root page conflicts with a table root"));
        }
      }
      if (is_without_rowid_primary && catalog_index.root_page != table.root_page) {
        return Failure(ValidationError(CatalogValidationCode::InvalidRootPage,
                                       CatalogObjectKind::Index, index,
                                       "WITHOUT ROWID primary index must share the table root"));
      }
      for (std::size_t previous = 0; previous < index; ++previous) {
        if (catalog_index.database_index == indexes_[previous].database_index &&
            catalog_index.root_page == indexes_[previous].root_page) {
          return Failure(ValidationError(CatalogValidationCode::InvalidRootPage,
                                         CatalogObjectKind::Index, index,
                                         "two indexes share the same root page"));
        }
      }
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidatePrimaryKey(std::size_t table_index) const {
    const CatalogTable& table = tables_[table_index];
    const std::optional<IndexId> primary = primary_key_indexes_[table_index];
    const bool has_primary_columns = std::ranges::any_of(
        table.columns, [](const CatalogColumn& column) { return column.primary_key; });

    if (table.rowid_alias.has_value()) {
      if (primary.has_value()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::Table, table_index,
                                       "rowid-alias table must not have a primary-key index"));
      }
      for (std::size_t column = 0; column < table.columns.size(); ++column) {
        if (table.columns[column].primary_key != (column == table.rowid_alias->value)) {
          return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                         CatalogObjectKind::Table, table_index,
                                         "rowid alias must be the only primary-key column",
                                         CatalogMemberKind::Column, column));
        }
      }
      return Success();
    }

    if (table.without_rowid && !primary.has_value()) {
      return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                     CatalogObjectKind::Table, table_index,
                                     "WITHOUT ROWID table requires a primary-key index"));
    }
    if (has_primary_columns != primary.has_value()) {
      return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                     CatalogObjectKind::Table, table_index,
                                     "primary-key columns and primary-key index disagree"));
    }
    if (!primary.has_value()) {
      return Success();
    }

    const CatalogIndex& primary_index = indexes_[primary->value];
    for (std::size_t term = 0; term < primary_index.key_term_count; ++term) {
      const auto* column = std::get_if<ColumnId>(&primary_index.terms[term].target);
      if (column == nullptr || !table.columns[column->value].primary_key) {
        return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                       CatalogObjectKind::Index, primary->value,
                                       "primary-key term is not a declared primary-key column",
                                       CatalogMemberKind::IndexTerm, term));
      }
    }
    for (std::size_t column = 0; column < table.columns.size(); ++column) {
      if (!table.columns[column].primary_key) {
        continue;
      }
      const auto key_terms = std::span<const CatalogIndexTerm>{primary_index.terms.data(),
                                                               primary_index.key_term_count};
      if (!ContainsColumn(key_terms, ColumnId{column})) {
        return Failure(ValidationError(CatalogValidationCode::InvalidTableShape,
                                       CatalogObjectKind::Table, table_index,
                                       "primary-key column is absent from the primary index",
                                       CatalogMemberKind::Column, column));
      }
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidateAutomaticIndexes() const {
    std::vector<std::size_t> ordinal(tables_.size(), 0);
    for (std::size_t index = 0; index < indexes_.size(); ++index) {
      const CatalogIndex& current = indexes_[index];
      if (current.origin == IndexOrigin::CreateIndex) {
        continue;
      }
      ++ordinal[current.table.value];
      const std::string expected_name = "sqlite_autoindex_" + tables_[current.table.value].name +
                                        "_" + std::to_string(ordinal[current.table.value]);
      if (current.name != expected_name) {
        return Failure(
            ValidationError(CatalogValidationCode::InvalidIndexShape, CatalogObjectKind::Index,
                            index, "automatic index name does not match its surviving ordinal"));
      }
      for (std::size_t term = 0; term < current.key_term_count; ++term) {
        if (!std::holds_alternative<ColumnId>(current.terms[term].target)) {
          return Failure(ValidationError(
              CatalogValidationCode::InvalidIndexShape, CatalogObjectKind::Index, index,
              "automatic index key terms must be columns", CatalogMemberKind::IndexTerm, term));
        }
      }
      for (std::size_t previous = 0; previous < index; ++previous) {
        const CatalogIndex& candidate = indexes_[previous];
        if (candidate.origin == IndexOrigin::CreateIndex || candidate.table != current.table ||
            candidate.key_term_count != current.key_term_count) {
          continue;
        }
        bool equivalent = true;
        for (std::size_t term = 0; term < current.key_term_count; ++term) {
          if (!SameColumnIdentity(candidate.terms[term], current.terms[term])) {
            equivalent = false;
            break;
          }
        }
        if (equivalent) {
          return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                         CatalogObjectKind::Index, index,
                                         "equivalent automatic constraints must be folded"));
        }
      }
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidateTerm(std::size_t index, std::size_t term_index,
                                              const CatalogIndexTerm& expected) const {
    const CatalogIndexTerm& actual = indexes_[index].terms[term_index];
    if (!TermsMatch(actual, expected)) {
      return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                     CatalogObjectKind::Index, index,
                                     "physical index term does not match SQLite layout",
                                     CatalogMemberKind::IndexTerm, term_index));
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidatePhysicalIndexShape(std::size_t index) {
    CatalogIndex& catalog_index = indexes_[index];
    const CatalogTable& table = tables_[catalog_index.table.value];
    const auto key_terms =
        std::span<const CatalogIndexTerm>{catalog_index.terms.data(), catalog_index.key_term_count};

    if (!table.without_rowid) {
      if (catalog_index.terms.size() != catalog_index.key_term_count + 1U) {
        return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                       CatalogObjectKind::Index, index,
                                       "rowid-table index must contain one rowid suffix"));
      }
      if (auto status = ValidateTerm(index, catalog_index.key_term_count,
                                     CatalogIndexTerm{
                                         .target = RowIdIndexTerm{},
                                         .collation_name = "BINARY",
                                         .order = SortOrder::Ascending,
                                     });
          !status.has_value()) {
        return status;
      }
    } else {
      const std::optional<IndexId> primary = primary_key_indexes_[catalog_index.table.value];
      if (!primary.has_value()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                       CatalogObjectKind::Index, index,
                                       "WITHOUT ROWID table is missing a primary-key index"));
      }
      const CatalogIndex& primary_index = indexes_[primary->value];
      std::vector<CatalogIndexTerm> expected_auxiliary;

      if (catalog_index.origin == IndexOrigin::PrimaryKey) {
        for (std::size_t term = 0; term < catalog_index.key_term_count; ++term) {
          if (!std::holds_alternative<ColumnId>(catalog_index.terms[term].target)) {
            return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                           CatalogObjectKind::Index, index,
                                           "WITHOUT ROWID primary-key terms must be columns",
                                           CatalogMemberKind::IndexTerm, term));
          }
          for (std::size_t previous = 0; previous < term; ++previous) {
            if (SameColumnIdentity(catalog_index.terms[previous], catalog_index.terms[term])) {
              return Failure(ValidationError(
                  CatalogValidationCode::InvalidIndexShape, CatalogObjectKind::Index, index,
                  "WITHOUT ROWID primary-key duplicates were not normalized",
                  CatalogMemberKind::IndexTerm, term));
            }
          }
        }
        for (std::size_t column = 0; column < table.columns.size(); ++column) {
          if (table.columns[column].is_virtual()) {
            continue;
          }
          if (!ContainsColumn(key_terms, ColumnId{column})) {
            expected_auxiliary.push_back(CatalogIndexTerm{
                .target = ColumnId{column},
                .collation_name = table.columns[column].collation_name,
                .order = SortOrder::Ascending,
            });
          }
        }
      } else {
        const auto primary_keys = std::span<const CatalogIndexTerm>{primary_index.terms.data(),
                                                                    primary_index.key_term_count};
        for (const CatalogIndexTerm& primary_term : primary_keys) {
          if (!ContainsColumnIdentity(key_terms, primary_term)) {
            CatalogIndexTerm appended = primary_term;
            if (catalog_index.origin != IndexOrigin::CreateIndex) {
              appended.order = SortOrder::Ascending;
            }
            expected_auxiliary.push_back(std::move(appended));
          }
        }
      }

      if (catalog_index.terms.size() != catalog_index.key_term_count + expected_auxiliary.size()) {
        return Failure(ValidationError(CatalogValidationCode::InvalidIndexShape,
                                       CatalogObjectKind::Index, index,
                                       "WITHOUT ROWID index has the wrong auxiliary term count"));
      }
      for (std::size_t auxiliary = 0; auxiliary < expected_auxiliary.size(); ++auxiliary) {
        const std::size_t term_index = catalog_index.key_term_count + auxiliary;
        if (auto status = ValidateTerm(index, term_index, expected_auxiliary[auxiliary]);
            !status.has_value()) {
          return status;
        }
      }
    }

    bool unique_not_null = catalog_index.unique;
    if (unique_not_null &&
        !(table.without_rowid && catalog_index.origin == IndexOrigin::PrimaryKey)) {
      for (std::size_t term = 0; term < catalog_index.key_term_count; ++term) {
        const auto* column = std::get_if<ColumnId>(&catalog_index.terms[term].target);
        if (column == nullptr) {
          unique_not_null = false;
          break;
        }
        if (table.rowid_alias.has_value() && *table.rowid_alias == *column) {
          continue;
        }
        const CatalogColumn& catalog_column = table.columns[column->value];
        const bool non_null = catalog_index.origin == IndexOrigin::CreateIndex
                                  ? catalog_column.effective_not_null_conflict.has_value()
                                  : catalog_column.declared_not_null_conflict.has_value();
        if (!non_null) {
          unique_not_null = false;
          break;
        }
      }
    }
    if (table.without_rowid && catalog_index.origin == IndexOrigin::PrimaryKey) {
      unique_not_null = true;
    }
    catalog_index.unique_not_null = unique_not_null;
    bool standard_shape =
        catalog_index.key_term_count != 0U &&
        catalog_index.key_term_count <= std::numeric_limits<std::uint32_t>::max() &&
        catalog_index.terms.size() <= std::numeric_limits<std::uint32_t>::max() &&
        (table.without_rowid
             ? (catalog_index.key_term_count <= catalog_index.terms.size())
             : (catalog_index.key_term_count < catalog_index.terms.size() &&
                catalog_index.terms.size() == catalog_index.key_term_count + 1U &&
                std::holds_alternative<RowIdIndexTerm>(catalog_index.terms.back().target)));
    bool all_binary = !catalog_index.terms.empty();
    for (std::size_t ti = 0U; ti < catalog_index.terms.size(); ++ti) {
      const CatalogIndexTerm& term = catalog_index.terms[ti];
      const bool is_binary = CatalogNamesEqual(term.collation_name, "BINARY");
      if (!is_binary) {
        all_binary = false;
      }
      if (!standard_shape) {
        continue;
      }
      const bool core_coll = is_binary || CatalogNamesEqual(term.collation_name, "NOCASE") ||
                             CatalogNamesEqual(term.collation_name, "RTRIM");
      if (!core_coll) {
        standard_shape = false;
        continue;
      }
      if (ti < catalog_index.key_term_count) {
        if (const auto* col = std::get_if<ColumnId>(&term.target); col != nullptr) {
          if (col->value >= table.columns.size() || table.columns[col->value].is_virtual()) {
            standard_shape = false;
          }
        } else if (!std::holds_alternative<SchemaExpression>(term.target)) {
          standard_shape = false;
        }
      } else if (table.without_rowid) {
        const auto* col = std::get_if<ColumnId>(&term.target);
        if (col == nullptr || col->value >= table.columns.size() ||
            table.columns[col->value].is_virtual()) {
          standard_shape = false;
        }
      }
    }
    catalog_index.standard_builtin_shape = standard_shape;
    catalog_index.all_binary_collations = all_binary;
    std::uint64_t idx_units = 0U;
    for (const CatalogIndexTerm& term : catalog_index.terms) {
      std::uint64_t add = 5U;
      if (const auto* col = std::get_if<ColumnId>(&term.target);
          col != nullptr && col->value < table.columns.size()) {
        const TypeAffinity aff = table.columns[col->value].affinity;
        add = (aff == TypeAffinity::Integer || aff == TypeAffinity::Real ||
               aff == TypeAffinity::Numeric)
                  ? 1U
                  : 5U;
      } else if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
        add = 1U;
      }
      idx_units = (add > std::numeric_limits<std::uint64_t>::max() - idx_units)
                      ? std::numeric_limits<std::uint64_t>::max()
                      : idx_units + add;
    }
    catalog_index.derived_row_size = idx_units > std::numeric_limits<std::uint64_t>::max() / 4U
                                         ? std::numeric_limits<std::uint64_t>::max()
                                         : idx_units * 4U;
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidateIndexRelationships() {
    for (std::size_t table = 0; table < tables_.size(); ++table) {
      if (auto status = ValidatePrimaryKey(table); !status.has_value()) {
        return status;
      }
    }
    if (auto status = ValidateAutomaticIndexes(); !status.has_value()) {
      return status;
    }
    for (std::size_t index = 0; index < indexes_.size(); ++index) {
      if (auto status = ValidatePhysicalIndexShape(index); !status.has_value()) {
        return status;
      }
    }
    return Success();
  }

  [[nodiscard]] ValidationStatus ValidateDefinitionOwnership() const {
    for (std::size_t definition = 0; definition < definition_owner_counts_.size(); ++definition) {
      if (definition_owner_counts_[definition] == 0U) {
        return Failure(ValidationError(CatalogValidationCode::UnownedDefinition,
                                       CatalogObjectKind::Definition, definition,
                                       "schema definition has no catalog-object owner"));
      }
    }
    return Success();
  }

  CatalogInput input_;
  std::vector<std::size_t> definition_owner_counts_;
  std::vector<CatalogTable> tables_;
  std::vector<CatalogIndex> indexes_;
  std::vector<CatalogView> views_;
  std::vector<CatalogTrigger> triggers_;
  std::vector<CatalogVirtualTable> virtual_tables_;
  std::vector<TableId> table_lookup_;
  std::vector<IndexId> index_lookup_;
  std::vector<ViewId> view_lookup_;
  std::vector<ViewId> temp_view_lookup_;
  std::vector<TriggerId> trigger_lookup_;
  std::vector<TriggerId> temp_trigger_lookup_;
  std::vector<VirtualTableId> virtual_table_lookup_;
  std::vector<std::vector<ColumnId>> column_lookups_;
  std::vector<std::vector<IndexId>> table_indexes_;
  std::vector<std::optional<IndexId>> primary_key_indexes_;
  bool has_temp_views_ = false;
  bool has_temp_triggers_ = false;
  bool has_temp_tables_ = false;
  bool has_extra_db_objects_ = false;
};

[[nodiscard]] std::expected<CatalogBuildData, CatalogValidationError> BuildCatalog(
    CatalogInput input) {
  return CatalogBuilder{std::move(input)}.Build();
}

}  // namespace

TypeAffinity DetermineTypeAffinity(std::optional<std::string_view> declared_type) noexcept {
  if (!declared_type.has_value()) {
    return TypeAffinity::Blob;
  }
  const std::string_view type = *declared_type;
  if (ContainsFolded(type, "INT")) {
    return TypeAffinity::Integer;
  }
  if (ContainsFolded(type, "CHAR") || ContainsFolded(type, "CLOB") ||
      ContainsFolded(type, "TEXT")) {
    return TypeAffinity::Text;
  }
  if (ContainsFolded(type, "BLOB")) {
    return TypeAffinity::Blob;
  }
  if (ContainsFolded(type, "REAL") || ContainsFolded(type, "FLOA") ||
      ContainsFolded(type, "DOUB")) {
    return TypeAffinity::Real;
  }
  return TypeAffinity::Numeric;
}

std::optional<TypeAffinity> internal::DetermineColumnAffinity(
    std::optional<std::string_view> declared_type, bool strict) noexcept {
  if (strict) {
    return StrictAffinity(declared_type);
  }
  return DetermineTypeAffinity(declared_type);
}

CatalogSnapshotResult CatalogSnapshot::Create(CatalogInput input) {
  auto result = BuildCatalog(std::move(input));
  if (!result.has_value()) {
    return std::unexpected(std::move(result.error()));
  }
  CatalogBuildData data = std::move(*result);
  std::shared_ptr<CatalogSnapshot> snapshot{new CatalogSnapshot(
      std::move(data.schema_name), data.version, std::move(data.definitions),
      std::move(data.tables), std::move(data.indexes), std::move(data.views),
      std::move(data.triggers), std::move(data.virtual_tables), std::move(data.attached_schemas),
      std::move(data.table_lookup), std::move(data.index_lookup), std::move(data.view_lookup),
      std::move(data.temp_view_lookup), std::move(data.trigger_lookup),
      std::move(data.temp_trigger_lookup), std::move(data.virtual_table_lookup),
      std::move(data.column_lookups), std::move(data.table_indexes),
      std::move(data.primary_key_indexes),
      TempFlags{.has_temp_views = data.has_temp_views,
                .has_temp_triggers = data.has_temp_triggers,
                .has_temp_tables = data.has_temp_tables,
                .has_extra_db_objects = data.has_extra_db_objects})};
  snapshot->BuildColumnNameViews();
  return CatalogSnapshotPtr{std::move(snapshot)};
}

void CatalogSnapshot::BuildColumnNameViews() {
  std::size_t total_columns = 0U;
  for (const CatalogTable& tbl : tables_) {
    total_columns += tbl.columns.size();
  }
  column_name_views_.reserve(total_columns);
  column_hot_views_.reserve(total_columns);
  table_column_name_ranges_.reserve(tables_.size());
  for (CatalogTable& tbl : tables_) {
    tbl.effective_database_name =
        tbl.database_index == kMainDatabaseIndex
            ? std::string_view{schema_name_}
            : SchemaNameForDatabase(tbl.database_index).value_or(std::string_view{tbl.schema_name});
    const std::size_t begin = column_name_views_.size();
    const bool has_rid = tbl.rowid_alias.has_value();
    const std::size_t rid_idx = has_rid ? tbl.rowid_alias->value : 0U;
    for (std::size_t idx = 0U; idx < tbl.columns.size(); ++idx) {
      const CatalogColumn& col = tbl.columns[idx];
      column_name_views_.emplace_back(col.name);
      column_hot_views_.push_back(CatalogColumnHotView{
          .name = col.name,
          .collation_name = col.collation_name,
          .declared_type_data = col.declared_type.has_value() ? col.declared_type->data() : nullptr,
          .declared_type_size = col.declared_type.has_value() ? col.declared_type->size() : 0U,
          .affinity = col.affinity,
          .rowid_alias = has_rid && rid_idx == idx,
          .is_virtual = col.is_virtual(),
          .binary_collation = col.binary_collation,
      });
    }
    table_column_name_ranges_.push_back(
        ColumnNameRange{.begin = begin, .count = tbl.columns.size()});
  }
}

CatalogSnapshot::CatalogSnapshot(
    std::string schema_name, CatalogVersion version, std::vector<SyntaxTree> definitions,
    std::vector<CatalogTable> tables, std::vector<CatalogIndex> indexes,
    std::vector<CatalogView> views, std::vector<CatalogTrigger> triggers,
    std::vector<CatalogVirtualTable> virtual_tables,
    std::vector<CatalogAttachedSchema> attached_schemas, std::vector<TableId> table_lookup,
    std::vector<IndexId> index_lookup, std::vector<ViewId> view_lookup,
    std::vector<ViewId> temp_view_lookup, std::vector<TriggerId> trigger_lookup,
    std::vector<TriggerId> temp_trigger_lookup, std::vector<VirtualTableId> virtual_table_lookup,
    std::vector<std::vector<ColumnId>> column_lookups,
    std::vector<std::vector<IndexId>> table_indexes,
    std::vector<std::optional<IndexId>> primary_key_indexes, TempFlags flags) noexcept
    : schema_name_(std::move(schema_name)),
      version_(version),
      definitions_(std::move(definitions)),
      tables_(std::move(tables)),
      indexes_(std::move(indexes)),
      views_(std::move(views)),
      triggers_(std::move(triggers)),
      virtual_tables_(std::move(virtual_tables)),
      attached_schemas_(std::move(attached_schemas)),
      table_lookup_(std::move(table_lookup)),
      index_lookup_(std::move(index_lookup)),
      view_lookup_(std::move(view_lookup)),
      temp_view_lookup_(std::move(temp_view_lookup)),
      trigger_lookup_(std::move(trigger_lookup)),
      temp_trigger_lookup_(std::move(temp_trigger_lookup)),
      virtual_table_lookup_(std::move(virtual_table_lookup)),
      column_lookups_(std::move(column_lookups)),
      table_indexes_(std::move(table_indexes)),
      primary_key_indexes_(std::move(primary_key_indexes)),
      has_temp_views_(flags.has_temp_views),
      has_temp_triggers_(flags.has_temp_triggers),
      has_temp_tables_(flags.has_temp_tables),
      has_extra_db_objects_(flags.has_extra_db_objects) {}

const SyntaxTree& CatalogSnapshot::definition(SchemaDefinitionId id) const noexcept {
  assert(id.value < definitions_.size());
  return definitions_[id.value];
}

const Expression& CatalogSnapshot::expression(SchemaExpression expression_ref) const noexcept {
  return definition(expression_ref.definition).expression(expression_ref.expression);
}

const CatalogTable& CatalogSnapshot::table(TableId id) const noexcept {
  assert(id.value < tables_.size());
  return tables_[id.value];
}

std::span<const CatalogColumnHotView> CatalogSnapshot::table_column_hot_views(
    TableId id) const noexcept {
  assert(id.value < table_column_name_ranges_.size());
  const ColumnNameRange range = table_column_name_ranges_[id.value];
  return std::span<const CatalogColumnHotView>{column_hot_views_.data() + range.begin, range.count};
}

const CatalogColumn& CatalogSnapshot::column(TableId table_id, ColumnId column_id) const noexcept {
  const CatalogTable& catalog_table = table(table_id);
  assert(column_id.value < catalog_table.columns.size());
  return catalog_table.columns[column_id.value];
}

const CatalogIndex& CatalogSnapshot::index(IndexId id) const noexcept {
  assert(id.value < indexes_.size());
  return indexes_[id.value];
}

const CatalogView& CatalogSnapshot::view(ViewId id) const noexcept {
  assert(id.value < views_.size());
  return views_[id.value];
}

const CatalogTrigger& CatalogSnapshot::trigger(TriggerId id) const noexcept {
  assert(id.value < triggers_.size());
  return triggers_[id.value];
}

const CatalogVirtualTable& CatalogSnapshot::virtual_table(VirtualTableId id) const noexcept {
  assert(id.value < virtual_tables_.size());
  return virtual_tables_[id.value];
}

std::span<const IndexId> CatalogSnapshot::table_indexes(TableId table_id) const noexcept {
  assert(table_id.value < table_indexes_.size());
  return table_indexes_[table_id.value];
}

std::optional<IndexId> CatalogSnapshot::primary_key_index(TableId table_id) const noexcept {
  assert(table_id.value < primary_key_indexes_.size());
  return primary_key_indexes_[table_id.value];
}

std::optional<std::uint16_t> CatalogSnapshot::FindSchemaDatabaseIndex(
    std::string_view schema_name) const noexcept {
  if (CatalogNamesEqual(schema_name, schema_name_)) {
    return kMainDatabaseIndex;
  }
  if (CatalogNamesEqual(schema_name, "temp")) {
    return kTempDatabaseIndex;
  }
  for (const CatalogAttachedSchema& attached : attached_schemas_) {
    if (CatalogNamesEqual(schema_name, attached.schema_name)) {
      return attached.database_index;
    }
  }
  return std::nullopt;
}

std::optional<std::string_view> CatalogSnapshot::SchemaNameForDatabase(
    std::uint16_t database_index) const noexcept {
  if (database_index == kMainDatabaseIndex) {
    return schema_name_;
  }
  if (database_index == kTempDatabaseIndex) {
    return std::string_view{"temp"};
  }
  for (const CatalogAttachedSchema& attached : attached_schemas_) {
    if (attached.database_index == database_index) {
      return attached.schema_name;
    }
  }
  return std::nullopt;
}

std::optional<TableId> CatalogSnapshot::FindTable(std::string_view name,
                                                  std::uint16_t database_index) const noexcept {
  if (database_index == kMainDatabaseIndex) {
    return FindLookup(std::span<const TableId>{table_lookup_}, name,
                      [this](TableId id) -> std::string_view { return tables_[id.value].name; });
  }
  if (!has_extra_db_objects_) {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < tables_.size(); ++i) {
    if (tables_[i].database_index == database_index && CatalogNamesEqual(tables_[i].name, name)) {
      return TableId{i};
    }
  }
  return std::nullopt;
}

std::optional<TableId> CatalogSnapshot::FindTable(std::string_view name) const noexcept {
  if (!has_extra_db_objects_) [[likely]] {
    return FindTable(name, kMainDatabaseIndex);
  }
  if (const auto temp = FindTable(name, kTempDatabaseIndex); temp.has_value()) {
    return temp;
  }
  if (const auto main_tbl = FindTable(name, kMainDatabaseIndex); main_tbl.has_value()) {
    return main_tbl;
  }
  for (const CatalogAttachedSchema& attached : attached_schemas_) {
    if (attached.database_index <= kTempDatabaseIndex) {
      continue;
    }
    if (const auto found = FindTable(name, attached.database_index); found.has_value()) {
      return found;
    }
  }
  return std::nullopt;
}

std::optional<IndexId> CatalogSnapshot::FindIndex(std::string_view name,
                                                  std::uint16_t database_index) const noexcept {
  if (database_index == kMainDatabaseIndex) {
    return FindLookup(std::span<const IndexId>{index_lookup_}, name,
                      [this](IndexId id) -> std::string_view { return indexes_[id.value].name; });
  }
  if (!has_extra_db_objects_) {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < indexes_.size(); ++i) {
    if (indexes_[i].database_index == database_index && CatalogNamesEqual(indexes_[i].name, name)) {
      return IndexId{i};
    }
  }
  return std::nullopt;
}

std::optional<IndexId> CatalogSnapshot::FindIndex(std::string_view name) const noexcept {
  if (!has_extra_db_objects_) [[likely]] {
    return FindIndex(name, kMainDatabaseIndex);
  }
  if (const auto temp = FindIndex(name, kTempDatabaseIndex); temp.has_value()) {
    return temp;
  }
  if (const auto main_idx = FindIndex(name, kMainDatabaseIndex); main_idx.has_value()) {
    return main_idx;
  }
  for (const CatalogAttachedSchema& attached : attached_schemas_) {
    if (attached.database_index <= kTempDatabaseIndex) {
      continue;
    }
    if (const auto found = FindIndex(name, attached.database_index); found.has_value()) {
      return found;
    }
  }
  return std::nullopt;
}

std::optional<ViewId> CatalogSnapshot::FindView(std::string_view name) const noexcept {
  if (const auto temp = FindView(name, SchemaScope::Temp); temp.has_value()) {
    return temp;
  }
  return FindView(name, SchemaScope::Main);
}

std::optional<ViewId> CatalogSnapshot::FindView(std::string_view name,
                                                SchemaScope scope) const noexcept {
  const auto& lookup = scope == SchemaScope::Temp ? temp_view_lookup_ : view_lookup_;
  return FindLookup(std::span<const ViewId>{lookup}, name,
                    [this](ViewId id) -> std::string_view { return views_[id.value].name; });
}

std::optional<TriggerId> CatalogSnapshot::FindTrigger(std::string_view name) const noexcept {
  if (const auto temp = FindTrigger(name, SchemaScope::Temp); temp.has_value()) {
    return temp;
  }
  return FindTrigger(name, SchemaScope::Main);
}

std::optional<TriggerId> CatalogSnapshot::FindTrigger(std::string_view name,
                                                      SchemaScope scope) const noexcept {
  const auto& lookup = scope == SchemaScope::Temp ? temp_trigger_lookup_ : trigger_lookup_;
  return FindLookup(std::span<const TriggerId>{lookup}, name,
                    [this](TriggerId id) -> std::string_view { return triggers_[id.value].name; });
}

std::optional<VirtualTableId> CatalogSnapshot::FindVirtualTable(
    std::string_view name) const noexcept {
  return FindLookup(
      std::span<const VirtualTableId>{virtual_table_lookup_}, name,
      [this](VirtualTableId id) -> std::string_view { return virtual_tables_[id.value].name; });
}

std::optional<ColumnId> CatalogSnapshot::FindColumn(TableId table_id,
                                                    std::string_view name) const noexcept {
  assert(table_id.value < table_column_name_ranges_.size());
  const ColumnNameRange range = table_column_name_ranges_[table_id.value];
  const std::string_view* const views = column_name_views_.data() + range.begin;
  if (range.count <= 16U) [[likely]] {
    const std::size_t target_len = name.size();
    for (std::size_t idx = 0U; idx < range.count; ++idx) {
      const std::string_view col_name = views[idx];
      if (col_name.size() == target_len && EqualAsciiCaseInsensitive(col_name, name)) {
        return ColumnId{idx};
      }
    }
    return std::nullopt;
  }
  const std::vector<ColumnId>& lookup = column_lookups_[table_id.value];
  return FindLookup(std::span<const ColumnId>{lookup}, name,
                    [views](ColumnId id) noexcept -> std::string_view { return views[id.value]; });
}

}  // namespace modern_sqlite
