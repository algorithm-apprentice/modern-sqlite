#include "modern_sqlite/catalog/catalog_loader.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "catalog_loader_internal.hpp"
#include "default_expression.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/lexer.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::catalog_loader_detail {
namespace {

[[nodiscard]] std::optional<std::uint32_t> ParseRootPage(std::string_view value) {
  if (value.empty()) {
    return std::nullopt;
  }
  std::uint64_t root = 0;
  for (const char byte : value) {
    if (byte < '0' || byte > '9') {
      return std::nullopt;
    }
    const auto digit = static_cast<std::uint64_t>(byte - '0');
    constexpr std::uint64_t kMaximum = std::numeric_limits<std::uint32_t>::max();
    if (root > (kMaximum - digit) / 10U) {
      return std::nullopt;
    }
    root = root * 10U + digit;
  }
  return static_cast<std::uint32_t>(root);
}

[[nodiscard]] Result<std::array<RecordFieldView, 5>> DecodeSchemaFields(
    const ByteBuffer& payload, RecordCodecOptions options) {
  auto record = RecordView::Parse(payload.view(), options);
  if (!record.has_value() || record->field_count() != 5U) {
    return std::unexpected(Error::Corruption("sqlite_schema row has an invalid record shape"));
  }
  std::array<RecordFieldView, 5> fields;
  for (std::size_t index = 0; index < fields.size(); ++index) {
    auto field = record->field(index);
    if (!field.has_value()) {
      return std::unexpected(Error::Corruption("sqlite_schema field cannot be decoded"));
    }
    fields[index] = *field;
  }
  return fields;
}

[[nodiscard]] bool ExpressionContainsVariable(const SyntaxTree& tree, ExpressionId root) {
  std::vector<ExpressionId> pending{root};
  while (!pending.empty()) {
    const ExpressionId id = pending.back();
    pending.pop_back();
    const Expression& expression = tree.expression(id);
    if (std::holds_alternative<VariableExpression>(expression.payload)) {
      return true;
    }
    ForEachDirectExpressionChild(expression, [&](ExpressionId child) { pending.push_back(child); });
  }
  return false;
}

[[nodiscard]] bool HasOnlyStatementTail(Utf8View source, ByteOffset offset) {
  Lexer lexer{Utf8View{source.bytes().substr(offset.value())}};
  while (true) {
    const Token token = lexer.Next();
    if (token.kind == TokenKind::EndOfInput) {
      return true;
    }
    if (!IsTrivia(token.kind) && token.kind != TokenKind::Semicolon) {
      return false;
    }
  }
}

void NormalizeDefaultVariables(std::vector<Expression>& expressions, ExpressionId root) {
  std::vector<ExpressionId> pending{root};
  while (!pending.empty()) {
    const ExpressionId id = pending.back();
    pending.pop_back();
    Expression& expression = expressions[id.value];
    if (const auto* variable = std::get_if<VariableExpression>(&expression.payload);
        variable != nullptr) {
      expression.payload = LiteralExpression{.kind = LiteralKind::Null, .token = variable->token};
      continue;
    }
    ForEachDirectExpressionChild(expression, [&](ExpressionId child) { pending.push_back(child); });
  }
}

}  // namespace

CatalogLoader::CatalogLoader(BtreeDatabase& database, CatalogLoadOptions options)
    : database_(&database), pager_(&database.pager()), options_(std::move(options)) {
  input_.schema_name = options_.schema_name;
  input_.version.generation = options_.generation;
  current_schema_name_ = options_.schema_name;
}

Result<CatalogSnapshotPtr> CatalogLoader::Run() {
  if (!pager_->in_read_transaction()) {
    return std::unexpected(Error::Misuse("catalog loading requires an active read transaction"));
  }
  if (options_.maximum_schema_objects < 1U) {
    return std::unexpected(Error::TooLarge("schema object limit excludes sqlite_schema"));
  }
  object_count_ = 1U;

  if (pager_->page_count() > 0U) {
    if (auto main_st = LoadCurrentDatabase(true); !main_st.has_value()) {
      return std::unexpected(std::move(main_st.error()));
    }
  }
  return Publish();
}

Status CatalogLoader::LoadCurrentDatabase(bool is_main) {
  if (!pager_->in_read_transaction()) {
    return std::unexpected(Error::Misuse("catalog loading requires an active read transaction"));
  }
  if (pager_->page_count() == 0U) {
    return {};
  }
  const DatabaseHeader* header = pager_->header();
  if (header == nullptr) {
    return std::unexpected(Error::Corruption("nonempty database has no database header"));
  }
  if (is_main) {
    input_.version.schema_cookie = header->schema_cookie();
  }
  auto schema_format = NormalizeSchemaFormat(header->schema_format());
  if (!schema_format.has_value()) {
    return std::unexpected(std::move(schema_format.error()));
  }
  schema_format_ = *schema_format;
  auto text_encoding = NormalizeTextEncoding(header->text_encoding());
  if (!text_encoding.has_value()) {
    return std::unexpected(std::move(text_encoding.error()));
  }
  if (*text_encoding != DatabaseTextEncoding::Utf8) {
    return std::unexpected(Error::Protocol("UTF-16 catalog loading is not implemented"));
  }
  record_options_.schema_format = schema_format_;
  const std::size_t index_start = input_.indexes.size();
  auto schema = ScanSchemaRows();
  if (!schema.has_value()) {
    return schema;
  }
  for (std::size_t i = index_start; i < input_.indexes.size(); ++i) {
    if (input_.indexes[i].root_page.value == 0U) {
      return std::unexpected(Error::Corruption("automatic index has no sqlite_schema root row: " +
                                               input_.indexes[i].name));
    }
  }
  return LoadStatistics();
}

Status CatalogLoader::LoadExtraDatabases() {
  const auto load_one = [&](BtreeDatabase* db, std::uint16_t db_idx, std::string_view sname,
                            std::string_view path) -> Status {
    input_.attached_schemas.push_back(CatalogAttachedSchema{
        .database_index = db_idx,
        .schema_name = std::string{sname},
        .file_path = std::string{path},
    });
    if (db == nullptr) {
      return {};
    }
    Pager& extra_pager = db->pager();
    const bool started_read = !extra_pager.in_read_transaction();
    if (started_read) {
      if (auto br = extra_pager.BeginRead(); !br.has_value()) {
        return br;
      }
    }
    database_ = db;
    pager_ = &extra_pager;
    current_db_index_ = db_idx;
    current_schema_name_ = std::string{sname};
    table_lookup_.clear();
    index_lookup_.clear();
    Status st = LoadCurrentDatabase(false);
    if (started_read) {
      [[maybe_unused]] const Status end_status = extra_pager.EndRead();
    }
    return st;
  };
  if (options_.temp_database != nullptr) {
    if (auto st = load_one(options_.temp_database, kTempDatabaseIndex, "temp", "");
        !st.has_value()) {
      return st;
    }
  }
  for (const AttachedCatalogDatabase& extra : options_.attached_databases) {
    if (auto st =
            load_one(extra.database, extra.database_index, extra.schema_name, extra.file_path);
        !st.has_value()) {
      return st;
    }
  }
  return {};
}

Result<CatalogSnapshotPtr> CatalogLoader::Publish() {
  if (auto extra = LoadExtraDatabases(); !extra.has_value()) {
    return std::unexpected(std::move(extra.error()));
  }
  if (auto temp = LoadTempEntries(); !temp.has_value()) {
    return std::unexpected(std::move(temp.error()));
  }
  CatalogSnapshotResult snapshot = CatalogSnapshot::Create(std::move(input_));
  if (!snapshot.has_value()) {
    return std::unexpected(
        Error::Corruption("catalog model rejected loader output: " + snapshot.error().detail));
  }
  return std::move(*snapshot);
}

Status CatalogLoader::LoadTempEntries() {
  for (const TempSchemaEntry& entry : options_.temp_entries) {
    auto tree = ParseDefinition(entry.sql);
    if (!tree.has_value()) {
      return std::unexpected(std::move(tree.error()));
    }
    const SchemaDefinitionId definition{input_.definitions.size()};
    input_.definitions.push_back(std::move(*tree));
    const SyntaxTree& stored_tree = input_.definitions.back();
    if (const auto* view = std::get_if<CreateViewStatement>(&stored_tree.statement());
        view != nullptr) {
      if (!EqualsAsciiCaseInsensitive(entry.object_type, "view")) {
        return std::unexpected(
            Error::Corruption("temp CREATE VIEW entry has a non-view object type"));
      }
      if (auto built = BuildTempView(entry, definition, stored_tree, *view); !built.has_value()) {
        return built;
      }
      continue;
    }
    if (const auto* trigger = std::get_if<CreateTriggerStatement>(&stored_tree.statement());
        trigger != nullptr) {
      if (!EqualsAsciiCaseInsensitive(entry.object_type, "trigger")) {
        return std::unexpected(
            Error::Corruption("temp CREATE TRIGGER entry has a non-trigger object type"));
      }
      if (auto built = BuildTempTrigger(entry, definition, stored_tree, *trigger);
          !built.has_value()) {
        return built;
      }
      continue;
    }
    return std::unexpected(Error::Protocol("temporary schema definition is not supported"));
  }
  return {};
}

Status CatalogLoader::BuildTempView(const TempSchemaEntry& entry, SchemaDefinitionId definition,
                                    const SyntaxTree& tree, const CreateViewStatement& statement) {
  if (statement.name.parts.empty() || statement.name.parts.size() > 2U) {
    return std::unexpected(Error::Corruption("temporary CREATE VIEW name is invalid"));
  }
  auto view_name = DequoteSpan(tree, statement.name.parts.back());
  if (!view_name.has_value()) {
    return std::unexpected(std::move(view_name.error()));
  }
  if (!EqualsAsciiCaseInsensitive(*view_name, entry.object_name)) {
    return std::unexpected(
        Error::Corruption("temporary CREATE VIEW identity disagrees with entry"));
  }
  for (const Expression& expr : tree.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(Error::Corruption("temporary view must not contain parameters"));
    }
  }
  auto consumed = ConsumeObject();
  if (!consumed.has_value()) {
    return consumed;
  }
  std::vector<std::string> column_names;
  column_names.reserve(statement.columns.size());
  for (const SourceSpan col : statement.columns) {
    auto decoded = DequoteSpan(tree, col);
    if (!decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    column_names.push_back(std::move(*decoded));
  }
  input_.views.push_back(CatalogViewInput{
      .definition = definition,
      .name = std::move(*view_name),
      .column_names = std::move(column_names),
      .scope = SchemaScope::Temp,
  });
  return {};
}

Status CatalogLoader::BuildTempTrigger(const TempSchemaEntry& entry, SchemaDefinitionId definition,
                                       const SyntaxTree& tree,
                                       const CreateTriggerStatement& statement) {
  if (statement.name.parts.empty() || statement.name.parts.size() > 2U ||
      statement.target.parts.empty() || statement.target.parts.size() > 2U) {
    return std::unexpected(Error::Corruption("temporary CREATE TRIGGER name or target is invalid"));
  }
  auto trigger_name = DequoteSpan(tree, statement.name.parts.back());
  if (!trigger_name.has_value()) {
    return std::unexpected(std::move(trigger_name.error()));
  }
  auto target_name = DequoteSpan(tree, statement.target.parts.back());
  if (!target_name.has_value()) {
    return std::unexpected(std::move(target_name.error()));
  }
  if (!EqualsAsciiCaseInsensitive(*trigger_name, entry.object_name) ||
      !EqualsAsciiCaseInsensitive(*target_name, entry.target_name)) {
    return std::unexpected(
        Error::Corruption("temporary CREATE TRIGGER identity disagrees with entry"));
  }
  for (const Expression& expr : tree.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(Error::Corruption("temporary trigger must not contain parameters"));
    }
  }
  auto consumed = ConsumeObject();
  if (!consumed.has_value()) {
    return consumed;
  }
  std::vector<std::string> update_columns;
  update_columns.reserve(statement.update_columns.size());
  for (const SourceSpan col : statement.update_columns) {
    auto decoded = DequoteSpan(tree, col);
    if (!decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    update_columns.push_back(std::move(*decoded));
  }
  std::optional<SchemaExpression> when_expr;
  if (statement.when.has_value()) {
    when_expr = SchemaExpression{.definition = definition, .expression = *statement.when};
  }
  input_.triggers.push_back(CatalogTriggerInput{
      .definition = definition,
      .name = std::move(*trigger_name),
      .target_name = std::move(*target_name),
      .timing = statement.timing,
      .event = statement.event,
      .update_columns = std::move(update_columns),
      .when_expression = when_expr,
      .scope = SchemaScope::Temp,
      .target_scope = entry.target_scope,
  });
  return {};
}

Status CatalogLoader::ConsumeObject() {
  if (object_count_ >= options_.maximum_schema_objects) {
    return std::unexpected(Error::TooLarge("schema object limit exceeded"));
  }
  ++object_count_;
  return {};
}

Status CatalogLoader::ValidateRoot(std::uint32_t root) const {
  if (root < 2U || root == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(Error::Corruption("schema object has an invalid root page"));
  }
  auto valid = pager_->ValidatePageNumber(PageNumber{root});
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return {};
}

Status CatalogLoader::ScanSchemaRows() {
  auto opened = TableBtreeCursor::Open(*database_, PageNumber{1});
  if (!opened.has_value()) {
    return std::unexpected(std::move(opened.error()));
  }
  TableBtreeCursor cursor = std::move(*opened);
  auto positioned = cursor.First();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }

  std::size_t row_count = 0;
  while (*positioned) {
    if (row_count >= options_.maximum_schema_rows) {
      return std::unexpected(Error::TooLarge("sqlite_schema row limit exceeded"));
    }
    ++row_count;
    auto rowid = cursor.rowid();
    if (!rowid.has_value()) {
      return std::unexpected(std::move(rowid.error()));
    }
    auto payload = cursor.CopyPayload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    auto fields = DecodeSchemaFields(*payload, record_options_);
    if (!fields.has_value()) {
      return std::unexpected(std::move(fields.error()));
    }

    std::optional<std::string> name = CoerceText((*fields)[1]);
    std::optional<std::string> root_text = CoerceText((*fields)[3]);
    if (!name.has_value() || !root_text.has_value()) {
      return std::unexpected(Error::Corruption("sqlite_schema name or root page is NULL"));
    }
    const std::optional<std::uint32_t> root = ParseRootPage(*root_text);
    if (!root.has_value()) {
      return std::unexpected(
          Error::Corruption("sqlite_schema root page is not an unsigned decimal value"));
    }
    SchemaRow row{
        .rowid = *rowid,
        .type = CoerceText((*fields)[0]),
        .name = std::move(*name),
        .table_name = CoerceText((*fields)[2]),
        .root_page = *root,
        .sql = CoerceText((*fields)[4]),
    };
    const bool blank_sql = !row.sql.has_value() || row.sql->empty();
    auto processed = blank_sql ? AttachAutomaticIndexRoot(row) : ProcessDefinitionRow(row);
    if (!processed.has_value()) {
      return processed;
    }

    positioned = cursor.Next();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
  }
  return {};
}

Result<SyntaxTree> CatalogLoader::ParseDefinition(std::string_view sql) const {
  if (sql.size() > options_.maximum_sql_bytes) {
    return std::unexpected(Error::TooLarge("stored schema SQL exceeds the configured limit"));
  }
  if (sql.size() < 2U ||
      SqliteToLower(static_cast<std::uint8_t>(static_cast<unsigned char>(sql[0]))) != 'c' ||
      SqliteToLower(static_cast<std::uint8_t>(static_cast<unsigned char>(sql[1]))) != 'r') {
    return std::unexpected(Error::Corruption("stored schema SQL does not begin with CREATE"));
  }
  ParseResult parsed =
      ParseOne(Utf8View{sql}, ParseOptions{.maximum_source_bytes = options_.maximum_sql_bytes,
                                           .maximum_columns = options_.maximum_columns});
  if (!parsed.has_value()) {
    if (parsed.error().code == ParseErrorCode::ResourceLimitExceeded) {
      return std::unexpected(Error::TooLarge("stored schema SQL exceeds a parser resource limit"));
    }
    if (parsed.error().code == ParseErrorCode::UnsupportedSyntax) {
      return std::unexpected(Error::Protocol("stored schema SQL uses an unsupported feature"));
    }
    return std::unexpected(Error::Corruption("stored schema SQL cannot be parsed"));
  }
  if (!parsed->tree.has_value() || !HasOnlyStatementTail(Utf8View{sql}, parsed->next_offset)) {
    return std::unexpected(Error::Corruption("stored schema SQL contains extra statements"));
  }

  const SyntaxTree& original = *parsed->tree;
  std::vector<ExpressionId> defaults_to_normalize;
  if (const auto* table = std::get_if<CreateTableStatement>(&original.statement());
      table != nullptr) {
    for (const ColumnDefinition& column : table->columns) {
      for (const ColumnConstraint& constraint : column.constraints) {
        if (const auto* default_constraint =
                std::get_if<DefaultColumnConstraint>(&constraint.payload);
            default_constraint != nullptr &&
            ExpressionContainsVariable(original, default_constraint->expression)) {
          defaults_to_normalize.push_back(default_constraint->expression);
        }
      }
    }
  }
  if (defaults_to_normalize.empty()) {
    return std::move(*parsed->tree);
  }

  std::string source{original.source().bytes()};
  std::vector<Expression> expressions{original.expressions().begin(), original.expressions().end()};
  Statement statement = original.statement();
  for (const ExpressionId expression : defaults_to_normalize) {
    NormalizeDefaultVariables(expressions, expression);
  }
  auto tree = SyntaxTree::Create(std::move(source), std::move(expressions), std::move(statement));
  if (!tree.has_value()) {
    return std::unexpected(Error::Corruption("normalized schema syntax tree is invalid"));
  }
  return std::move(*tree);
}

Status CatalogLoader::ProcessDefinitionRow(const SchemaRow& row) {
  if (!row.type.has_value() || !row.table_name.has_value() || !row.sql.has_value()) {
    return std::unexpected(
        Error::Corruption("nonblank sqlite_schema row has NULL required fields"));
  }
  auto tree = ParseDefinition(*row.sql);
  if (!tree.has_value()) {
    return std::unexpected(std::move(tree.error()));
  }
  const SchemaDefinitionId definition{input_.definitions.size()};
  input_.definitions.push_back(std::move(*tree));
  const SyntaxTree& stored_tree = input_.definitions.back();

  if (const auto* table = std::get_if<CreateTableStatement>(&stored_tree.statement());
      table != nullptr) {
    if (!EqualsAsciiCaseInsensitive(*row.type, "table")) {
      return std::unexpected(Error::Corruption("CREATE TABLE row has a non-table object type"));
    }
    return BuildTable(row, definition, stored_tree, *table);
  }
  if (const auto* index = std::get_if<CreateIndexStatement>(&stored_tree.statement());
      index != nullptr) {
    if (!EqualsAsciiCaseInsensitive(*row.type, "index")) {
      return std::unexpected(Error::Corruption("CREATE INDEX row has a non-index object type"));
    }
    return BuildExplicitIndex(row, definition, stored_tree, *index);
  }
  if (const auto* view = std::get_if<CreateViewStatement>(&stored_tree.statement());
      view != nullptr) {
    if (!EqualsAsciiCaseInsensitive(*row.type, "view")) {
      return std::unexpected(Error::Corruption("CREATE VIEW row has a non-view object type"));
    }
    return BuildView(row, definition, stored_tree, *view);
  }
  if (const auto* trigger = std::get_if<CreateTriggerStatement>(&stored_tree.statement());
      trigger != nullptr) {
    if (!EqualsAsciiCaseInsensitive(*row.type, "trigger")) {
      return std::unexpected(Error::Corruption("CREATE TRIGGER row has a non-trigger object type"));
    }
    return BuildTrigger(row, definition, stored_tree, *trigger);
  }
  if (const auto* vtab = std::get_if<CreateVirtualTableStatement>(&stored_tree.statement());
      vtab != nullptr) {
    if (!EqualsAsciiCaseInsensitive(*row.type, "table")) {
      return std::unexpected(
          Error::Corruption("CREATE VIRTUAL TABLE row has a non-table object type"));
    }
    return BuildVirtualTable(row, definition, stored_tree, *vtab);
  }
  return std::unexpected(Error::Protocol("persistent schema definition is not supported"));
}

Status CatalogLoader::BuildVirtualTable(const SchemaRow& row, SchemaDefinitionId definition,
                                        const SyntaxTree& tree,
                                        const CreateVirtualTableStatement& statement) {
  if (row.root_page != 0U) {
    return std::unexpected(Error::Corruption("persistent virtual table must have rootpage 0"));
  }
  if (statement.name.parts.size() != 1U) {
    return std::unexpected(
        Error::Corruption("persistent CREATE VIRTUAL TABLE must not be schema-qualified"));
  }
  auto table_name = DequoteSpan(tree, statement.name.parts.front());
  if (!table_name.has_value()) {
    return std::unexpected(std::move(table_name.error()));
  }
  if (!row.table_name.has_value() || !EqualsAsciiCaseInsensitive(*table_name, row.name) ||
      !EqualsAsciiCaseInsensitive(*table_name, *row.table_name)) {
    return std::unexpected(
        Error::Corruption("CREATE VIRTUAL TABLE identity disagrees with sqlite_schema"));
  }
  auto module_name = DequoteSpan(tree, statement.module_name);
  if (!module_name.has_value()) {
    return std::unexpected(std::move(module_name.error()));
  }
  auto consumed = ConsumeObject();
  if (!consumed.has_value()) {
    return consumed;
  }
  std::vector<std::string> module_arguments;
  module_arguments.reserve(statement.module_arguments.size());
  for (const SourceSpan arg_span : statement.module_arguments) {
    if (arg_span.empty()) {
      module_arguments.emplace_back();
    } else {
      module_arguments.emplace_back(
          tree.source().bytes().substr(arg_span.begin().value(), arg_span.length().value()));
    }
  }
  input_.virtual_tables.push_back(CatalogVirtualTableInput{
      .definition = definition,
      .name = std::move(*table_name),
      .module_name = std::move(*module_name),
      .module_arguments = std::move(module_arguments),
  });
  return {};
}

Status CatalogLoader::BuildView(const SchemaRow& row, SchemaDefinitionId definition,
                                const SyntaxTree& tree, const CreateViewStatement& statement) {
  if (statement.temporary) {
    return std::unexpected(Error::Corruption("persistent CREATE VIEW must not be TEMPORARY"));
  }
  if (row.root_page != 0U) {
    return std::unexpected(Error::Corruption("persistent view must have rootpage 0"));
  }
  if (statement.name.parts.size() != 1U) {
    return std::unexpected(
        Error::Corruption("persistent CREATE VIEW must not be schema-qualified"));
  }
  auto view_name = DequoteSpan(tree, statement.name.parts.front());
  if (!view_name.has_value()) {
    return std::unexpected(std::move(view_name.error()));
  }
  if (!row.table_name.has_value() || !EqualsAsciiCaseInsensitive(*view_name, row.name) ||
      !EqualsAsciiCaseInsensitive(*view_name, *row.table_name)) {
    return std::unexpected(Error::Corruption("CREATE VIEW identity disagrees with sqlite_schema"));
  }
  for (const Expression& expr : tree.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(Error::Corruption("persistent view must not contain parameters"));
    }
  }
  auto consumed = ConsumeObject();
  if (!consumed.has_value()) {
    return consumed;
  }
  std::vector<std::string> column_names;
  column_names.reserve(statement.columns.size());
  for (const SourceSpan col : statement.columns) {
    auto decoded = DequoteSpan(tree, col);
    if (!decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    column_names.push_back(std::move(*decoded));
  }
  input_.views.push_back(CatalogViewInput{
      .definition = definition,
      .name = std::move(*view_name),
      .column_names = std::move(column_names),
  });
  return {};
}

Status CatalogLoader::BuildTrigger(const SchemaRow& row, SchemaDefinitionId definition,
                                   const SyntaxTree& tree,
                                   const CreateTriggerStatement& statement) {
  if (statement.temporary) {
    return std::unexpected(Error::Corruption("persistent CREATE TRIGGER must not be TEMPORARY"));
  }
  if (row.root_page != 0U) {
    return std::unexpected(Error::Corruption("persistent trigger must have rootpage 0"));
  }
  if (statement.name.parts.size() != 1U || statement.target.parts.size() != 1U) {
    return std::unexpected(
        Error::Corruption("persistent CREATE TRIGGER must not be schema-qualified"));
  }
  auto trigger_name = DequoteSpan(tree, statement.name.parts.front());
  if (!trigger_name.has_value()) {
    return std::unexpected(std::move(trigger_name.error()));
  }
  auto target_name = DequoteSpan(tree, statement.target.parts.front());
  if (!target_name.has_value()) {
    return std::unexpected(std::move(target_name.error()));
  }
  if (!row.table_name.has_value() || !EqualsAsciiCaseInsensitive(*trigger_name, row.name) ||
      !EqualsAsciiCaseInsensitive(*target_name, *row.table_name)) {
    return std::unexpected(
        Error::Corruption("CREATE TRIGGER identity disagrees with sqlite_schema"));
  }
  for (const Expression& expr : tree.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(Error::Corruption("persistent trigger must not contain parameters"));
    }
  }
  auto consumed = ConsumeObject();
  if (!consumed.has_value()) {
    return consumed;
  }
  std::vector<std::string> update_columns;
  update_columns.reserve(statement.update_columns.size());
  for (const SourceSpan col : statement.update_columns) {
    auto decoded = DequoteSpan(tree, col);
    if (!decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    update_columns.push_back(std::move(*decoded));
  }
  std::optional<SchemaExpression> when_expr;
  if (statement.when.has_value()) {
    when_expr = SchemaExpression{.definition = definition, .expression = *statement.when};
  }
  input_.triggers.push_back(CatalogTriggerInput{
      .definition = definition,
      .name = std::move(*trigger_name),
      .target_name = std::move(*target_name),
      .timing = statement.timing,
      .event = statement.event,
      .update_columns = std::move(update_columns),
      .when_expression = when_expr,
  });
  return {};
}

Result<ColumnId> CatalogLoader::ResolveColumn(
    const SyntaxTree& tree, const QualifiedName& name,
    const std::unordered_map<std::string, ColumnId>& columns) const {
  if (name.parts.size() != 1U) {
    return std::unexpected(
        Error::Corruption("schema expression contains a qualified column reference"));
  }
  auto dequoted = DequoteSpan(tree, name.parts.front());
  if (!dequoted.has_value()) {
    return std::unexpected(std::move(dequoted.error()));
  }
  const auto found = columns.find(FoldName(*dequoted));
  if (found == columns.end()) {
    return std::unexpected(Error::Corruption("schema expression references a nonexistent column"));
  }
  return found->second;
}

Status CatalogLoader::ValidateKnownFunction(const SyntaxTree& tree,
                                            const FunctionCallExpression& function,
                                            SchemaExpressionContext context) const {
  if (function.name.parts.size() != 1U) {
    return std::unexpected(
        Error::Corruption("schema expression contains a qualified function name"));
  }
  auto name = DequoteSpan(tree, function.name.parts.front());
  if (!name.has_value()) {
    return std::unexpected(std::move(name.error()));
  }
  const ScalarFunction* selected = nullptr;
  bool name_found = false;
  for (const ScalarFunction& candidate : CoreFunctionRegistry().functions()) {
    if (!CatalogNamesEqual(candidate.name(), *name)) {
      continue;
    }
    name_found = true;
    if (!candidate.arity().Accepts(function.arguments.size())) {
      continue;
    }
    if (selected == nullptr || (!selected->arity().is_exact() && candidate.arity().is_exact())) {
      selected = &candidate;
    }
  }
  if (name_found && selected == nullptr) {
    return std::unexpected(
        Error::Corruption("schema expression calls a known function with invalid arity"));
  }
  const bool requires_determinism = context == SchemaExpressionContext::Index ||
                                    context == SchemaExpressionContext::PartialIndex ||
                                    context == SchemaExpressionContext::Generated;
  if (selected != nullptr && requires_determinism && !selected->is_deterministic()) {
    return std::unexpected(
        Error::Corruption("index schema expression calls a nondeterministic function"));
  }
  return {};
}

Status CatalogLoader::RejectAggregateFunction(const SyntaxTree& tree,
                                              const FunctionCallExpression& function) const {
  if (function.name.parts.size() != 1U) {
    return {};
  }
  auto name = DequoteSpan(tree, function.name.parts.front());
  if (!name.has_value()) {
    return std::unexpected(std::move(name.error()));
  }
  const std::size_t argument_count = function.arguments.size();
  const bool scalar = std::ranges::any_of(CoreFunctionRegistry().functions(),
                                          [&name, argument_count](const ScalarFunction& candidate) {
                                            return CatalogNamesEqual(candidate.name(), *name) &&
                                                   candidate.arity().Accepts(argument_count);
                                          });
  const bool aggregate = std::ranges::any_of(CoreFunctionRegistry().aggregate_functions(),
                                             [&name](const AggregateFunction& candidate) {
                                               return CatalogNamesEqual(candidate.name(), *name);
                                             });
  if (aggregate && !scalar) {
    return std::unexpected(Error::Corruption("schema expression calls an aggregate function"));
  }
  return {};
}

Status CatalogLoader::ValidateExpression(const SyntaxTree& tree, ExpressionId root,
                                         SchemaExpressionContext context,
                                         const std::unordered_map<std::string, ColumnId>& columns,
                                         bool has_rowid, std::string_view table_name) const {
  std::vector<ExpressionId> pending{root};
  while (!pending.empty()) {
    const ExpressionId id = pending.back();
    pending.pop_back();
    const Expression& expression = tree.expression(id);
    if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
        literal != nullptr) {
      const bool current_time = literal->kind == LiteralKind::CurrentDate ||
                                literal->kind == LiteralKind::CurrentTime ||
                                literal->kind == LiteralKind::CurrentTimestamp;
      if (current_time && (context == SchemaExpressionContext::Index ||
                           context == SchemaExpressionContext::PartialIndex ||
                           context == SchemaExpressionContext::Generated)) {
        return std::unexpected(
            Error::Corruption("schema expression uses a nondeterministic time value"));
      }
      continue;
    }
    if (std::holds_alternative<VariableExpression>(expression.payload)) {
      return std::unexpected(Error::Corruption("schema expression contains a variable"));
    }
    if (std::holds_alternative<SubqueryExpression>(expression.payload)) {
      return std::unexpected(Error::Corruption("schema expression contains a subquery"));
    }
    if (std::holds_alternative<RaiseExpression>(expression.payload)) {
      return std::unexpected(Error::Corruption("schema expression contains RAISE()"));
    }
    if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
        identifier != nullptr) {
      if (context == SchemaExpressionContext::Default) {
        if (internal::DefaultBooleanValue(tree, *identifier).has_value()) {
          continue;
        }
        return std::unexpected(Error::Corruption("DEFAULT expression contains a column reference"));
      }
      SourceSpan column_span{};
      if (identifier->name.parts.size() == 1U) {
        column_span = identifier->name.parts.front();
      } else if (context == SchemaExpressionContext::PartialIndex &&
                 identifier->name.parts.size() == 2U && !table_name.empty()) {
        auto qualifier = DequoteSpan(tree, identifier->name.parts[0]);
        if (!qualifier.has_value()) {
          return std::unexpected(std::move(qualifier.error()));
        }
        if (!CatalogNamesEqual(*qualifier, table_name)) {
          return std::unexpected(
              Error::Corruption("schema expression contains a qualified column reference"));
        }
        column_span = identifier->name.parts[1];
      } else {
        return std::unexpected(
            Error::Corruption("schema expression contains a qualified column reference"));
      }
      auto name = DequoteSpan(tree, column_span);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      if (columns.contains(FoldName(*name))) {
        continue;
      }
      if (identifier->name.parts.size() == 1U &&
          (context == SchemaExpressionContext::Generated ||
           context == SchemaExpressionContext::Index ||
           context == SchemaExpressionContext::PartialIndex ||
           context == SchemaExpressionContext::Check)) {
        if (internal::DefaultBooleanValue(tree, *identifier).has_value()) {
          continue;
        }
      }
      if (identifier->name.parts.size() == 1U &&
          (context == SchemaExpressionContext::Generated ||
           context == SchemaExpressionContext::Index ||
           context == SchemaExpressionContext::PartialIndex)) {
        const std::string_view raw_tok = SpanText(tree, identifier->name.parts.front());
        if (!raw_tok.empty() && raw_tok.front() == '"') {
          continue;
        }
      }
      const bool rowid_context = context == SchemaExpressionContext::Check ||
                                 context == SchemaExpressionContext::PartialIndex;
      const bool rowid_name = CatalogNamesEqual(*name, "rowid") ||
                              CatalogNamesEqual(*name, "_rowid_") ||
                              CatalogNamesEqual(*name, "oid");
      if (has_rowid && rowid_context && rowid_name) {
        continue;
      }
      return std::unexpected(
          Error::Corruption("schema expression references a nonexistent column"));
    }
    if (std::holds_alternative<WildcardExpression>(expression.payload)) {
      return std::unexpected(Error::Corruption("schema expression contains a wildcard"));
    }
    if (const auto* function = std::get_if<FunctionCallExpression>(&expression.payload);
        function != nullptr) {
      if (function->distinct) {
        return std::unexpected(
            Error::Corruption("schema expression contains a DISTINCT function call"));
      }
      if (!function->order_by.empty() || function->filter.has_value() ||
          function->over.has_value()) {
        return std::unexpected(
            Error::Corruption("schema expression contains aggregate or window function modifiers"));
      }
      auto nonaggregate = RejectAggregateFunction(tree, *function);
      if (!nonaggregate.has_value()) {
        return nonaggregate;
      }
      if (context != SchemaExpressionContext::Default) {
        auto valid = ValidateKnownFunction(tree, *function, context);
        if (!valid.has_value()) {
          return valid;
        }
      }
    }
    ForEachDirectExpressionChild(expression, [&](ExpressionId child) { pending.push_back(child); });
  }
  return {};
}

}  // namespace modern_sqlite::catalog_loader_detail

namespace modern_sqlite {

Result<CatalogSnapshotPtr> LoadCatalog(BtreeDatabase& database) {
  try {
    return catalog_loader_detail::CatalogLoader{database, CatalogLoadOptions{}}.Run();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<CatalogSnapshotPtr> LoadCatalog(BtreeDatabase& database, const CatalogLoadOptions& options) {
  try {
    return catalog_loader_detail::CatalogLoader{database, CatalogLoadOptions{options}}.Run();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> CatalogRequiresReload(const Pager& pager, const CatalogSnapshot& catalog) {
  if (!pager.in_read_transaction()) {
    return std::unexpected(
        Error::Misuse("catalog reload detection requires an active read transaction"));
  }
  const DatabaseHeader* header = pager.header();
  const std::uint32_t schema_cookie = header == nullptr ? 0U : header->schema_cookie();
  return schema_cookie != catalog.version().schema_cookie;
}

}  // namespace modern_sqlite
