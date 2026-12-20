#include "tests/unit/binder/bound_select_test_support.hpp"

namespace modern_sqlite::binder_test_support {

const BindEnvironment kStaticInitializationEnvironment = BindEnvironment::Core();

[[nodiscard]] SourceSpan Span(std::size_t begin, std::size_t end) {
  const auto span = SourceSpan::FromBounds(ByteOffset{begin}, ByteOffset{end});
  if (!span.has_value()) {
    throw std::logic_error{"invalid binder test source span"};
  }
  return *span;
}

[[nodiscard]] SyntaxTree ParseTree(std::string_view sql) {
  ParseResult parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value()) {
    throw std::runtime_error{std::string{ParseErrorMessage(parsed.error())}};
  }
  if (!parsed->tree.has_value()) {
    throw std::runtime_error{"binder test SQL did not produce a statement"};
  }
  return std::move(*parsed->tree);
}

[[nodiscard]] CatalogIndexTerm ColumnTerm(std::size_t column, std::string collation) {
  return CatalogIndexTerm{
      .target = ColumnId{column},
      .collation_name = std::move(collation),
      .order = SortOrder::Ascending,
  };
}

[[nodiscard]] CatalogSnapshotPtr TestCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 17, .generation = 9},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items("
                "id INTEGER PRIMARY KEY, "
                "Name TEXT COLLATE NOCASE, "
                "Score REAL, "
                "rowid TEXT, "
                "TRUE INTEGER"
                ")"));
  input.definitions.push_back(
      ParseTree("CREATE TABLE CustomCollation(Value TEXT COLLATE missing)"));
  input.definitions.push_back(ParseTree("CREATE TABLE wr(key TEXT PRIMARY KEY) WITHOUT ROWID"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{
                  .name = "Name",
                  .declared_type = "TEXT",
                  .collation_name = "NOCASE",
              },
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "REAL",
              },
              CatalogColumnInput{
                  .name = "rowid",
                  .declared_type = "TEXT",
              },
              CatalogColumnInput{
                  .name = "TRUE",
                  .declared_type = "INTEGER",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{1},
      .name = "CustomCollation",
      .root_page = RootPageId{3},
      .columns =
          {
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "TEXT",
                  .collation_name = "missing",
              },
          },
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{2},
      .name = "wr",
      .root_page = RootPageId{4},
      .columns =
          {
              CatalogColumnInput{
                  .name = "key",
                  .declared_type = "TEXT",
                  .primary_key = true,
              },
          },
      .without_rowid = true,
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{2},
      .name = "sqlite_autoindex_wr_1",
      .table = TableId{2},
      .root_page = RootPageId{4},
      .origin = IndexOrigin::PrimaryKey,
      .unique = true,
      .conflict_action = ConflictAction::Default,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(0),
          },
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr CollatedRowIdCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 19, .generation = 10},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY COLLATE NOCASE)"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .collation_name = "NOCASE",
                  .primary_key = true,
              },
          },
      .rowid_alias = ColumnId{0},
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] ExpressionId ColumnDefaultExpression(const SyntaxTree& tree,
                                                   std::size_t column_index) {
  const auto& table = std::get<CreateTableStatement>(tree.statement());
  for (const ColumnConstraint& constraint : table.columns.at(column_index).constraints) {
    if (const auto* default_value = std::get_if<DefaultColumnConstraint>(&constraint.payload);
        default_value != nullptr) {
      return default_value->expression;
    }
  }
  throw std::runtime_error{"test column has no default expression"};
}

[[nodiscard]] std::string_view CreateDefaultText(const BoundCreateTable& table, ColumnId column) {
  const auto expression = table.columns()[column.value].default_expression;
  if (!expression.has_value()) {
    throw std::runtime_error{"bound test column has no default expression"};
  }
  const auto text = Slice(table.source(), *expression);
  if (!text.has_value()) {
    throw std::runtime_error{"bound test default is outside its source"};
  }
  return text->bytes();
}

[[nodiscard]] CatalogSnapshotPtr DefaultOwnerCatalog(
    SyntaxTree definition, std::vector<std::shared_ptr<const SqlValue>> extracted_values) {
  const auto& columns = std::get<CreateTableStatement>(definition.statement()).columns;
  if (columns.size() != extracted_values.size()) {
    throw std::runtime_error{"default-owner fixture column count differs"};
  }
  CatalogTableInput table{
      .definition = SchemaDefinitionId{0},
      .name = "DefaultOwner",
      .root_page = RootPageId{2},
  };
  for (std::size_t index = 0; index < columns.size(); ++index) {
    const auto name = Slice(definition.source(), columns[index].name);
    if (!name.has_value()) {
      throw std::runtime_error{"default-owner fixture name is invalid"};
    }
    std::optional<std::string> declared_type;
    const auto& type_name = columns[index].type_name;
    if (type_name.has_value()) {
      const auto type = Slice(definition.source(), *type_name);
      if (!type.has_value()) {
        throw std::runtime_error{"default-owner fixture type is invalid"};
      }
      declared_type = type->bytes();
    }
    table.columns.push_back(CatalogColumnInput{
        .name = std::string{name->bytes()},
        .declared_type = std::move(declared_type),
        .default_expression =
            SchemaExpression{.definition = SchemaDefinitionId{0},
                             .expression = ColumnDefaultExpression(definition, index)},
        .missing_record_value = std::move(extracted_values[index]),
    });
  }
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 23, .generation = 11},
  };
  input.definitions.push_back(std::move(definition));
  input.tables.push_back(std::move(table));
  auto created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return std::move(*created);
}

[[nodiscard]] CatalogSnapshotPtr MutationCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 23, .generation = 11},
  };

  SyntaxTree items = ParseTree(
      "CREATE TABLE Items("
      "id INTEGER PRIMARY KEY, "
      "Name TEXT NOT NULL DEFAULT 'seed', "
      "Score REAL"
      ")");
  const ExpressionId name_default = ColumnDefaultExpression(items, 1);
  input.definitions.push_back(std::move(items));
  input.definitions.push_back(
      ParseTree("CREATE TABLE IndexedItems(id INTEGER PRIMARY KEY, Value TEXT)"));
  input.definitions.push_back(ParseTree("CREATE TABLE wr(key TEXT PRIMARY KEY) WITHOUT ROWID"));
  input.definitions.push_back(ParseTree("CREATE INDEX idx_items_value ON IndexedItems(Value)"));
  input.definitions.push_back(ParseTree("CREATE TABLE Shadowed(rowid TEXT, Value TEXT)"));
  SyntaxTree dynamic_default =
      ParseTree("CREATE TABLE DynamicDefault(Value TEXT DEFAULT CURRENT_DATE)");
  const ExpressionId dynamic_default_expression = ColumnDefaultExpression(dynamic_default, 0);
  input.definitions.push_back(std::move(dynamic_default));

  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{
                  .name = "Name",
                  .declared_type = "TEXT",
                  .not_null_conflict = ConflictAction::Default,
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{0},
                          .expression = name_default,
                      },
                  .missing_record_value = std::make_shared<const SqlValue>(SqlValue::Text("seed")),
              },
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{1},
      .name = "IndexedItems",
      .root_page = RootPageId{3},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "TEXT",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{2},
      .name = "wr",
      .root_page = RootPageId{4},
      .columns =
          {
              CatalogColumnInput{
                  .name = "key",
                  .declared_type = "TEXT",
                  .primary_key = true,
              },
          },
      .without_rowid = true,
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{4},
      .name = "Shadowed",
      .root_page = RootPageId{6},
      .columns =
          {
              CatalogColumnInput{
                  .name = "rowid",
                  .declared_type = "TEXT",
              },
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "TEXT",
              },
          },
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{5},
      .name = "DynamicDefault",
      .root_page = RootPageId{7},
      .columns =
          {
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "TEXT",
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{5},
                          .expression = dynamic_default_expression,
                      },
              },
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{3},
      .name = "idx_items_value",
      .table = TableId{1},
      .root_page = RootPageId{5},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(1),
              CatalogIndexTerm{
                  .target = RowIdIndexTerm{},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{2},
      .name = "sqlite_autoindex_wr_1",
      .table = TableId{2},
      .root_page = RootPageId{4},
      .origin = IndexOrigin::PrimaryKey,
      .unique = true,
      .conflict_action = ConflictAction::Default,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(0),
          },
  });

  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] BoundSelect BindOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                      BindEnvironment environment, BindOptions options) {
  BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog, environment, options);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  return std::move(*bound);
}

[[nodiscard]] BoundStatement BindStatementOrThrow(std::string_view sql,
                                                  const CatalogSnapshotPtr& catalog,
                                                  BindEnvironment environment,
                                                  BindOptions options) {
  BindStatementResult bound = BindStatement(ParseTree(sql), catalog, environment, options);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  return std::move(*bound);
}

void ExpectStatementBindError(std::string_view sql, const CatalogSnapshotPtr& catalog,
                              BindErrorCode code, ErrorCode base_code,
                              std::string_view detail_fragment) {
  const BindStatementResult bound = BindStatement(ParseTree(sql), catalog);
  ASSERT_FALSE(bound.has_value()) << sql;
  EXPECT_EQ(code, bound.error().code) << sql;
  EXPECT_EQ(base_code, bound.error().base_error_code()) << sql;
  EXPECT_NE(std::string_view::npos, bound.error().detail.find(detail_fragment)) << sql;
}

void ExpectBindError(std::string_view sql, const CatalogSnapshotPtr& catalog, BindErrorCode code,
                     std::string_view detail, BindEnvironment environment, BindOptions options) {
  const BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog, environment, options);
  ASSERT_FALSE(bound.has_value());
  EXPECT_EQ(code, bound.error().code);
  EXPECT_EQ(detail, bound.error().detail);
}

void ExpectPreparationError(std::string_view sql, const CatalogSnapshotPtr& catalog,
                            BindErrorCode code, std::string_view detail, bool schema_check,
                            BindOptions options) {
  SCOPED_TRACE(sql);
  const auto check = [&](const auto& bound) {
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(code, bound.error().code);
    EXPECT_EQ(detail, bound.error().detail);
    EXPECT_EQ(schema_check, bound.error().requires_schema_check);
  };
  check(BindSelectStatement(ParseTree(sql), catalog, BindEnvironment::Core(), options));
  check(BindStatement(ParseTree(sql), catalog, BindEnvironment::Core(), options));
}

[[nodiscard]] const BoundExpression& ResultExpression(const BoundSelect& select,
                                                      std::size_t index) {
  return select.expression(select.result_columns()[index].expression);
}

[[nodiscard]] std::string_view CollationName(const BoundSelect& select, BoundCollationId id) {
  return select.collations()[id.value()].name;
}

[[nodiscard]] std::string_view FunctionName(const BoundSelect& select, BoundFunctionId id) {
  return select.functions()[id.value()].name;
}

[[nodiscard]] Result<SqlValue> StubScalar(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue{};
}

[[nodiscard]] std::string DeepInspectionExpression(std::string_view leaf) {
  std::string expression;
  for (std::size_t depth = 0; depth < 500U; ++depth) {
    expression += "abs(";
  }
  expression += leaf;
  for (std::size_t depth = 0; depth < 480U; ++depth) {
    expression += "+0";
  }
  expression.append(500U, ')');
  return expression;
}

}  // namespace modern_sqlite::binder_test_support
