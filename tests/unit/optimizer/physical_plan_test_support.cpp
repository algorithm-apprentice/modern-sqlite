#include "tests/unit/optimizer/physical_plan_test_support.hpp"

namespace modern_sqlite::physical_plan_test_support {

[[nodiscard]] SyntaxTree ParseTree(std::string_view sql) {
  ParseResult parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value()) {
    throw std::runtime_error{std::string{ParseErrorMessage(parsed.error())}};
  }
  if (!parsed->tree.has_value()) {
    throw std::runtime_error{"optimizer test SQL did not produce a statement"};
  }
  return std::move(*parsed->tree);
}

[[nodiscard]] CatalogIndexTerm ColumnTerm(std::size_t column) {
  return CatalogIndexTerm{
      .target = ColumnId{column},
      .collation_name = "BINARY",
      .order = SortOrder::Ascending,
  };
}

[[nodiscard]] CatalogIndexTerm ColumnTerm(std::size_t column, std::string collation,
                                          SortOrder order) {
  return CatalogIndexTerm{
      .target = ColumnId{column},
      .collation_name = std::move(collation),
      .order = order,
  };
}

[[nodiscard]] CatalogIndexTerm RowIdTerm() {
  return CatalogIndexTerm{
      .target = RowIdIndexTerm{},
      .collation_name = "BINARY",
      .order = SortOrder::Ascending,
  };
}

[[nodiscard]] CatalogSnapshotPtr TestCatalog(std::string item_name, std::uint64_t item_rows) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 23, .generation = 11},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT COLLATE NOCASE, Value INT)"));
  input.definitions.push_back(ParseTree("CREATE TABLE Tiny(id INTEGER PRIMARY KEY)"));
  input.definitions.push_back(ParseTree("CREATE TABLE wr(key TEXT PRIMARY KEY) WITHOUT ROWID"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = std::move(item_name),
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
                  .name = "Value",
                  .declared_type = "INT",
              },
          },
      .rowid_alias = ColumnId{0},
      .statistics =
          TableStatistics{
              .has_stat1 = true,
              .estimated_rows = item_rows,
              .average_row_size = 24,
          },
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{1},
      .name = "Tiny",
      .root_page = RootPageId{3},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
          },
      .rowid_alias = ColumnId{0},
      .statistics =
          TableStatistics{
              .has_stat1 = true,
              .estimated_rows = 1,
              .average_row_size = 8,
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

[[nodiscard]] CatalogSnapshotPtr IndexedMutationCatalog(
    std::optional<std::uint64_t> estimated_rows) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 31, .generation = 17},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Value INT)"));
  input.definitions.push_back(ParseTree("CREATE INDEX items_name ON Items(Name)"));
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
              },
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "INT",
              },
          },
      .rowid_alias = ColumnId{0},
      .statistics =
          TableStatistics{
              .has_stat1 = estimated_rows.has_value(),
              .estimated_rows = estimated_rows,
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "items_name",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(1),
              RowIdTerm(),
          },
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr IndexedCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 29, .generation = 13},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items("
                "id INTEGER PRIMARY KEY, "
                "Category TEXT COLLATE NOCASE, "
                "Score INT, "
                "Flag INT, "
                "Code TEXT NOT NULL, "
                "Payload BLOB"
                ")"));
  input.definitions.push_back(
      ParseTree("CREATE INDEX items_category_score ON Items(Category COLLATE NOCASE, Score DESC)"));
  input.definitions.push_back(ParseTree("CREATE INDEX items_score_desc ON Items(Score DESC)"));
  input.definitions.push_back(ParseTree("CREATE INDEX items_flag ON Items(Flag)"));
  input.definitions.push_back(ParseTree("CREATE UNIQUE INDEX items_code_unique ON Items(Code)"));
  SyntaxTree partial_definition =
      ParseTree("CREATE INDEX items_partial ON Items(Category) WHERE Flag=1");
  const auto& partial_statement = std::get<CreateIndexStatement>(partial_definition.statement());
  if (!partial_statement.where.has_value()) {
    throw std::runtime_error{"partial index test definition has no predicate"};
  }
  const ExpressionId partial_predicate = *partial_statement.where;
  input.definitions.push_back(std::move(partial_definition));
  SyntaxTree expression_definition =
      ParseTree("CREATE INDEX items_expression ON Items(lower(Category))");
  const auto& expression_statement =
      std::get<CreateIndexStatement>(expression_definition.statement());
  const ExpressionId expression_term = expression_statement.terms[0].expression;
  input.definitions.push_back(std::move(expression_definition));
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
                  .name = "Category",
                  .declared_type = "TEXT",
                  .collation_name = "NOCASE",
              },
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "INT",
              },
              CatalogColumnInput{
                  .name = "Flag",
                  .declared_type = "INT",
              },
              CatalogColumnInput{
                  .name = "Code",
                  .declared_type = "TEXT",
                  .not_null_conflict = ConflictAction::Default,
              },
              CatalogColumnInput{
                  .name = "Payload",
                  .declared_type = "BLOB",
              },
          },
      .rowid_alias = ColumnId{0},
      .statistics =
          TableStatistics{
              .has_stat1 = true,
              .estimated_rows = 4096,
              .average_row_size = 512,
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "items_category_score",
      .table = TableId{0},
      .root_page = RootPageId{10},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 2,
      .terms =
          {
              ColumnTerm(1, "NOCASE"),
              ColumnTerm(2, "BINARY", SortOrder::Descending),
              RowIdTerm(),
          },
      .statistics =
          IndexStatistics{
              .has_stat1 = true,
              .rows_per_prefix = {4096, 16, 1},
              .average_row_size = 28,
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{2},
      .name = "items_score_desc",
      .table = TableId{0},
      .root_page = RootPageId{11},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(2, "BINARY", SortOrder::Descending),
              RowIdTerm(),
          },
      .statistics =
          IndexStatistics{
              .has_stat1 = true,
              .rows_per_prefix = {4096},
              .average_row_size = 8,
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{3},
      .name = "items_flag",
      .table = TableId{0},
      .root_page = RootPageId{12},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(3),
              RowIdTerm(),
          },
      .statistics =
          IndexStatistics{
              .has_stat1 = true,
              .rows_per_prefix = {4096, 4096},
              .average_row_size = 8,
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{4},
      .name = "items_code_unique",
      .table = TableId{0},
      .root_page = RootPageId{13},
      .origin = IndexOrigin::CreateIndex,
      .unique = true,
      .conflict_action = ConflictAction::Default,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(4),
              RowIdTerm(),
          },
      .statistics =
          IndexStatistics{
              .has_stat1 = true,
              .rows_per_prefix = {4096},
              .average_row_size = 24,
              .unordered = true,
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{5},
      .name = "items_partial",
      .table = TableId{0},
      .root_page = RootPageId{14},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(1, "NOCASE"),
              RowIdTerm(),
          },
      .partial_predicate =
          SchemaExpression{
              .definition = SchemaDefinitionId{5},
              .expression = partial_predicate,
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{6},
      .name = "items_expression",
      .table = TableId{0},
      .root_page = RootPageId{15},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{6},
                          .expression = expression_term,
                      },
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
              RowIdTerm(),
          },
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] Result<SqlValue> ReturnOne(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue::Integer(1);
}

[[nodiscard]] BindEnvironment TestEnvironment() {
  static const std::array<ScalarFunction, 2> functions{{
      ScalarFunction{"stable_guard", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, ReturnOne},
      ScalarFunction{"volatile_key", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, ReturnOne},
  }};
  static const FunctionRegistry registry{functions, CoreFunctionRegistry().aggregate_functions()};
  static const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  return BindEnvironment{registry, collations, 7};
}

[[nodiscard]] BindEnvironment CustomCollationEnvironment() {
  static const ReverseCollation reverse;
  static const std::array<const Collation*, 4> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
      &reverse,
  };
  return BindEnvironment{CoreFunctionRegistry(), collations, 19};
}

[[nodiscard]] CatalogSnapshotPtr CustomCollationCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 31, .generation = 17},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Custom(id INTEGER PRIMARY KEY, Value TEXT COLLATE REVERSE)"));
  input.definitions.push_back(
      ParseTree("CREATE INDEX custom_value ON Custom(Value COLLATE REVERSE)"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Custom",
      .root_page = RootPageId{2},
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
                  .collation_name = "REVERSE",
              },
          },
      .rowid_alias = ColumnId{0},
      .statistics =
          TableStatistics{
              .has_stat1 = true,
              .estimated_rows = 100,
              .average_row_size = 100,
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "custom_value",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(1, "REVERSE"),
              RowIdTerm(),
          },
      .statistics =
          IndexStatistics{
              .has_stat1 = true,
              .rows_per_prefix = {100, 1},
              .average_row_size = 20,
          },
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] BoundSelect BindOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                      BindEnvironment environment) {
  BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog, environment);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  return std::move(*bound);
}

[[nodiscard]] PhysicalPlan OptimizeOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                           BindEnvironment environment, OptimizerOptions options) {
  BuildLogicalPlanResult logical = BuildLogicalPlan(BindOrThrow(sql, catalog, environment));
  if (!logical.has_value()) {
    throw std::runtime_error{logical.error().detail};
  }
  OptimizeLogicalPlanResult physical = OptimizeLogicalPlan(std::move(*logical), options);
  if (!physical.has_value()) {
    throw std::runtime_error{physical.error().detail};
  }
  return std::move(*physical);
}

[[nodiscard]] const PhysicalAggregateNode& AggregateNode(const PhysicalPlan& plan) {
  const auto node = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& candidate) {
    return std::holds_alternative<PhysicalAggregateNode>(candidate.payload);
  });
  if (node == plan.nodes().end()) {
    throw std::runtime_error{"physical plan has no aggregate node"};
  }
  return std::get<PhysicalAggregateNode>(node->payload);
}

[[nodiscard]] const PhysicalSortNode& SortNode(const PhysicalPlan& plan) {
  const auto node = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& candidate) {
    return std::holds_alternative<PhysicalSortNode>(candidate.payload);
  });
  if (node == plan.nodes().end()) {
    throw std::runtime_error{"physical plan has no sort node"};
  }
  return std::get<PhysicalSortNode>(node->payload);
}

[[nodiscard]] const PhysicalAdvancedOrderNode& AdvancedOrderNode(const PhysicalPlan& plan) {
  const auto node = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& candidate) {
    return std::holds_alternative<PhysicalAdvancedOrderNode>(candidate.payload);
  });
  if (node == plan.nodes().end()) {
    throw std::runtime_error{"physical plan has no advanced order node"};
  }
  return std::get<PhysicalAdvancedOrderNode>(node->payload);
}

[[nodiscard]] PhysicalStatementPlan OptimizeStatementOrThrow(std::string_view sql,
                                                             const CatalogSnapshotPtr& catalog,
                                                             BindEnvironment environment,
                                                             OptimizerOptions options) {
  BindStatementResult bound = BindStatement(ParseTree(sql), catalog, environment);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{logical.error().detail};
  }
  OptimizeLogicalStatementPlanResult physical =
      OptimizeLogicalStatementPlan(std::move(*logical), options);
  if (!physical.has_value()) {
    throw std::runtime_error{physical.error().detail};
  }
  return std::move(*physical);
}

[[nodiscard]] std::string QuoteSqlIdentifier(std::string_view name) {
  std::string result{"\""};
  for (const char byte : name) {
    if (byte == '"') {
      result.push_back('"');
    }
    result.push_back(byte);
  }
  result.push_back('"');
  return result;
}

}  // namespace modern_sqlite::physical_plan_test_support
