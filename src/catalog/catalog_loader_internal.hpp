#ifndef MODERN_SQLITE_SRC_CATALOG_CATALOG_LOADER_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_CATALOG_CATALOG_LOADER_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../syntax/token_text.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::catalog_loader_detail {

enum class SchemaExpressionContext : std::uint8_t {
  Default,
  Check,
  Index,
  PartialIndex,
  Generated,
};

struct SchemaRow {
  std::int64_t rowid = 0;
  std::optional<std::string> type;
  std::string name;
  std::optional<std::string> table_name;
  std::uint32_t root_page = 0;
  std::optional<std::string> sql;
};

struct ParsedStat1 {
  std::vector<std::uint64_t> values;
  std::optional<std::uint64_t> average_row_size;
  bool unordered = false;
  bool no_skip_scan = false;
};

struct DeferredRowIdPrimary {
  std::vector<CatalogIndexTerm> terms;
  ConflictAction conflict = ConflictAction::Default;
};

struct TableBuildContext {
  const SyntaxTree& tree;
  SchemaDefinitionId definition;
  TableId table_id;
  CatalogTableInput& table;
  std::unordered_map<std::string, ColumnId>& columns;
  std::vector<CatalogIndexInput>& indexes;
  bool primary_seen = false;
  std::optional<DeferredRowIdPrimary> deferred_rowid_primary{};
};

struct PrimaryKeyRegistration {
  std::vector<CatalogIndexTerm> terms;
  ConflictAction conflict = ConflictAction::Default;
  bool autoincrement = false;
  std::optional<ColumnId> possible_alias{};
  bool declared_descending = false;
};

[[nodiscard]] inline Error LoaderError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] inline Error Corruption(std::string message) {
  return LoaderError(ErrorCode::Corruption, std::move(message));
}

[[nodiscard]] inline Error Protocol(std::string message) {
  return LoaderError(ErrorCode::Protocol, std::move(message));
}

[[nodiscard]] inline Error TooLarge(std::string message) {
  return LoaderError(ErrorCode::TooLarge, std::move(message));
}

[[nodiscard]] inline Error Misuse(std::string message) {
  return LoaderError(ErrorCode::Misuse, std::move(message));
}

[[nodiscard]] inline bool EqualsAsciiCaseInsensitive(std::string_view left,
                                                     std::string_view right) noexcept {
  return CatalogNamesEqual(left, right);
}

[[nodiscard]] inline std::string FoldName(std::string_view value) {
  std::string folded{value};
  for (char& byte : folded) {
    const auto unsigned_byte = static_cast<std::uint8_t>(static_cast<unsigned char>(byte));
    byte = static_cast<char>(SqliteToLower(unsigned_byte));
  }
  return folded;
}

[[nodiscard]] inline std::string_view SpanText(const SyntaxTree& tree, SourceSpan span) {
  const auto text = Slice(tree.source(), span);
  if (!text.has_value()) {
    return {};
  }
  return text->bytes();
}

[[nodiscard]] inline Result<std::string> Dequote(std::string_view value) {
  std::expected<std::string, internal::DequoteSqlTokenError> dequoted =
      internal::DequoteSqlToken(value);
  if (!dequoted.has_value()) {
    return std::unexpected(Corruption("schema contains an unterminated quoted name"));
  }
  return std::move(*dequoted);
}

[[nodiscard]] inline Result<std::string> DequoteSpan(const SyntaxTree& tree, SourceSpan span) {
  return Dequote(SpanText(tree, span));
}

[[nodiscard]] inline std::optional<std::string> CoerceText(const RecordFieldView& field) {
  if (field.type() == SqlValueType::Null) {
    return std::nullopt;
  }
  const SqlValue text = CastValue(field.ToOwned(), CastTarget::Text);
  const std::optional<Utf8View> value = text.text_value();
  if (!value.has_value()) {
    std::terminate();
  }
  std::string bytes{value->bytes()};
  if (const std::size_t nul = bytes.find('\0'); nul != std::string::npos) {
    bytes.resize(nul);
  }
  return bytes;
}

class CatalogLoader final {
 public:
  CatalogLoader(BtreeDatabase& database, CatalogLoadOptions options);

  [[nodiscard]] Result<CatalogSnapshotPtr> Run();

 private:
  [[nodiscard]] Status LoadCurrentDatabase(bool is_main);
  [[nodiscard]] Status LoadExtraDatabases();
  [[nodiscard]] Result<CatalogSnapshotPtr> Publish();
  [[nodiscard]] Status LoadTempEntries();
  [[nodiscard]] Status BuildTempView(const TempSchemaEntry& entry, SchemaDefinitionId definition,
                                     const SyntaxTree& tree, const CreateViewStatement& statement);
  [[nodiscard]] Status BuildTempTrigger(const TempSchemaEntry& entry, SchemaDefinitionId definition,
                                        const SyntaxTree& tree,
                                        const CreateTriggerStatement& statement);
  [[nodiscard]] Status ConsumeObject();
  [[nodiscard]] Status ValidateRoot(std::uint32_t root) const;
  [[nodiscard]] Status ScanSchemaRows();
  [[nodiscard]] Result<SyntaxTree> ParseDefinition(std::string_view sql) const;
  [[nodiscard]] Status ProcessDefinitionRow(const SchemaRow& row);
  [[nodiscard]] Status BuildVirtualTable(const SchemaRow& row, SchemaDefinitionId definition,
                                         const SyntaxTree& tree,
                                         const CreateVirtualTableStatement& statement);
  [[nodiscard]] Status BuildView(const SchemaRow& row, SchemaDefinitionId definition,
                                 const SyntaxTree& tree, const CreateViewStatement& statement);
  [[nodiscard]] Status BuildTrigger(const SchemaRow& row, SchemaDefinitionId definition,
                                    const SyntaxTree& tree,
                                    const CreateTriggerStatement& statement);
  [[nodiscard]] Result<ColumnId> ResolveColumn(
      const SyntaxTree& tree, const QualifiedName& name,
      const std::unordered_map<std::string, ColumnId>& columns) const;
  [[nodiscard]] Status ValidateKnownFunction(const SyntaxTree& tree,
                                             const FunctionCallExpression& function,
                                             SchemaExpressionContext context) const;
  [[nodiscard]] Status RejectAggregateFunction(const SyntaxTree& tree,
                                               const FunctionCallExpression& function) const;
  [[nodiscard]] Status ValidateExpression(const SyntaxTree& tree, ExpressionId root,
                                          SchemaExpressionContext context,
                                          const std::unordered_map<std::string, ColumnId>& columns,
                                          bool has_rowid, std::string_view table_name = {}) const;

  [[nodiscard]] Result<CatalogIndexTerm> ResolveIndexedTerm(
      const SyntaxTree& tree, const IndexedTerm& term, SchemaExpressionContext context,
      SchemaDefinitionId definition, const CatalogTableInput& table,
      const std::unordered_map<std::string, ColumnId>& columns, bool require_column) const;
  [[nodiscard]] Result<std::vector<CatalogIndexTerm>> ResolveTableConstraintTerms(
      const TableBuildContext& ctx, std::span<const IndexedTerm> source_terms) const;
  [[nodiscard]] Status MergeConflictAction(CatalogIndexInput& existing,
                                           ConflictAction incoming) const;
  [[nodiscard]] Result<std::size_t> AddAutomaticIndex(std::vector<CatalogIndexInput>& indexes,
                                                      std::string_view table_name,
                                                      SchemaDefinitionId definition, TableId table,
                                                      IndexOrigin origin, ConflictAction conflict,
                                                      std::vector<CatalogIndexTerm> terms);
  [[nodiscard]] Status FinalizeAutomaticIndexes(CatalogTableInput& table,
                                                std::vector<CatalogIndexInput>& indexes) const;
  [[nodiscard]] Status PopulateTableColumns(TableBuildContext& ctx,
                                            std::span<const ColumnDefinition> source_columns) const;
  [[nodiscard]] Status RegisterTablePrimaryKey(TableBuildContext& ctx,
                                               PrimaryKeyRegistration registration);
  [[nodiscard]] Status ApplyTableColumnConstraints(
      TableBuildContext& ctx, std::span<const ColumnDefinition> source_columns);
  [[nodiscard]] Status ApplyTableConstraints(TableBuildContext& ctx,
                                             std::span<const TableConstraint> constraints);
  [[nodiscard]] Status BuildTable(const SchemaRow& row, SchemaDefinitionId definition,
                                  const SyntaxTree& tree, const CreateTableStatement& statement);
  [[nodiscard]] Status AppendIndex(CatalogIndexInput index);
  [[nodiscard]] const CatalogIndexInput* PrimaryIndex(TableId table) const;
  [[nodiscard]] Status AppendSecondarySuffix(CatalogIndexInput& index,
                                             const CatalogTableInput& table,
                                             bool preserve_primary_order) const;
  [[nodiscard]] Status BuildExplicitIndex(const SchemaRow& row, SchemaDefinitionId definition,
                                          const SyntaxTree& tree,
                                          const CreateIndexStatement& statement);
  [[nodiscard]] Status AttachAutomaticIndexRoot(const SchemaRow& row);
  void ApplyDecodedStatistics(IndexStatistics& statistics, const ParsedStat1& decoded) const;
  void ApplyDecodedStatistics(TableStatistics& statistics, const ParsedStat1& decoded) const;
  [[nodiscard]] Status ApplyStat1Row(std::optional<std::string> table_name,
                                     std::optional<std::string> index_name,
                                     std::optional<std::string> stat);
  [[nodiscard]] Status LoadStatistics();

  BtreeDatabase* database_;
  Pager* pager_;
  std::uint16_t current_db_index_ = kMainDatabaseIndex;
  std::string current_schema_name_{"main"};
  CatalogLoadOptions options_;
  CatalogInput input_;
  DatabaseSchemaFormat schema_format_ = DatabaseSchemaFormat::Four;
  RecordCodecOptions record_options_{};
  std::size_t object_count_ = 0;
  std::unordered_map<std::string, TableId> table_lookup_;
  std::unordered_map<std::string, IndexId> index_lookup_;
};

}  // namespace modern_sqlite::catalog_loader_detail

#endif  // MODERN_SQLITE_SRC_CATALOG_CATALOG_LOADER_INTERNAL_HPP_
