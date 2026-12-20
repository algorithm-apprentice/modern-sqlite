#include "tests/unit/lowering/plan_lowering_test_support.hpp"

namespace modern_sqlite::lowering_test_support {

std::size_t callback_count = 0;

std::vector<std::string> callback_trace;

[[nodiscard]] std::string_view TextBytes(const SqlValue& value) {
  return TakeOptional(value.text_value(), "expected SQL text").bytes();
}

[[nodiscard]] ByteView BlobBytes(const SqlValue& value) {
  return TakeOptional(value.blob_value(), "expected SQL blob");
}

void ExpectInteger(const SqlValue& value, std::int64_t expected) {
  EXPECT_EQ(SqlValueType::Integer, value.type());
  EXPECT_EQ(expected, value.integer_value());
}

void ExpectReal(const SqlValue& value, double expected) {
  EXPECT_EQ(SqlValueType::Real, value.type());
  ASSERT_TRUE(value.real_value().has_value());
  EXPECT_DOUBLE_EQ(expected, *value.real_value());
}

void RequireStatus(Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

[[nodiscard]] SyntaxTree ParseTree(std::string_view sql) {
  ParseResult parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value()) {
    throw std::runtime_error{std::string{ParseErrorMessage(parsed.error())}};
  }
  if (!parsed->tree.has_value()) {
    throw std::runtime_error{"lowering test SQL did not produce a statement"};
  }
  return std::move(*parsed->tree);
}

[[nodiscard]] CatalogSnapshotPtr TestCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 31, .generation = 17},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT, score REAL)"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{
                  .name = "name",
                  .declared_type = "TEXT",
              },
              CatalogColumnInput{
                  .name = "score",
                  .declared_type = "REAL",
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

[[nodiscard]] CatalogSnapshotPtr MutationCatalog(
    std::string_view name_default_sql, std::shared_ptr<const SqlValue> name_missing_value) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 11},
  };
  SyntaxTree definition = ParseTree(
      "CREATE TABLE Items("
      "id INTEGER PRIMARY KEY NOT NULL DEFAULT 9, "
      "Name TEXT NOT NULL DEFAULT " +
      std::string{name_default_sql} +
      ", "
      "Score REAL"
      ")");
  const ExpressionId id_default = ColumnDefaultExpression(definition, 0);
  const ExpressionId name_default = ColumnDefaultExpression(definition, 1);
  input.definitions.push_back(std::move(definition));
  SyntaxTree plain_definition =
      ParseTree("CREATE TABLE Plain(Value TEXT NOT NULL DEFAULT 'plain')");
  const ExpressionId plain_default = ColumnDefaultExpression(plain_definition, 0);
  input.definitions.push_back(std::move(plain_definition));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .not_null_conflict = ConflictAction::Default,
                  .primary_key = true,
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{0},
                          .expression = id_default,
                      },
                  .missing_record_value = std::make_shared<const SqlValue>(SqlValue::Integer(9)),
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
                  .missing_record_value = std::move(name_missing_value),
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
      .name = "Plain",
      .root_page = RootPageId{3},
      .columns =
          {
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "TEXT",
                  .not_null_conflict = ConflictAction::Default,
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{1},
                          .expression = plain_default,
                      },
                  .missing_record_value = std::make_shared<const SqlValue>(SqlValue::Text("plain")),
              },
          },
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr IndexedMutationCatalog(bool name_not_null, bool has_stat1) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 17},
  };
  input.definitions.push_back(ParseTree(
      name_not_null ? "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT NOT NULL, Score REAL)"
                    : "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Score REAL)"));
  input.definitions.push_back(ParseTree("CREATE UNIQUE INDEX items_name ON Items(Name)"));
  input.definitions.push_back(ParseTree("CREATE INDEX items_score ON Items(Score DESC)"));
  input.definitions.push_back(ParseTree("CREATE INDEX items_id ON Items(id)"));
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
                  .not_null_conflict =
                      name_not_null ? std::optional{ConflictAction::Default} : std::nullopt,
              },
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  if (has_stat1) {
    input.definitions.push_back(ParseTree("CREATE TABLE sqlite_stat1(tbl,idx,stat)"));
    input.tables.push_back(CatalogTableInput{
        .definition = SchemaDefinitionId{4},
        .name = "sqlite_stat1",
        .root_page = RootPageId{6},
        .columns =
            {
                CatalogColumnInput{.name = "tbl"},
                CatalogColumnInput{.name = "idx"},
                CatalogColumnInput{.name = "stat"},
            },
    });
  }
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "items_name",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .origin = IndexOrigin::CreateIndex,
      .unique = true,
      .conflict_action = ConflictAction::Default,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target = ColumnId{1},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
              CatalogIndexTerm{
                  .target = RowIdIndexTerm{},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{2},
      .name = "items_score",
      .table = TableId{0},
      .root_page = RootPageId{4},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target = ColumnId{2},
                  .collation_name = "BINARY",
                  .order = SortOrder::Descending,
              },
              CatalogIndexTerm{
                  .target = RowIdIndexTerm{},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{3},
      .name = "items_id",
      .table = TableId{0},
      .root_page = RootPageId{5},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target = ColumnId{0},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
              CatalogIndexTerm{
                  .target = RowIdIndexTerm{},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
          },
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr NameIndexedMutationCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 18},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Score REAL)"));
  input.definitions.push_back(ParseTree("CREATE UNIQUE INDEX items_name ON Items(Name)"));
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
                  .name = "Score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "items_name",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .origin = IndexOrigin::CreateIndex,
      .unique = true,
      .conflict_action = ConflictAction::Default,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target = ColumnId{1},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
              CatalogIndexTerm{
                  .target = RowIdIndexTerm{},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
          },
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr ScoreIndexedMutationCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 1, .generation = 20},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Score REAL)"));
  input.definitions.push_back(ParseTree("CREATE INDEX items_score ON Items(Score)"));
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
                  .name = "Score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "items_score",
      .table = TableId{0},
      .root_page = RootPageId{4},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target = ColumnId{2},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
              CatalogIndexTerm{
                  .target = RowIdIndexTerm{},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
          },
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr MissingRealCreateIndexCatalog(std::string_view default_sql,
                                                               SqlValue missing_value) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 21},
  };
  SyntaxTree definition =
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY, Score REAL DEFAULT " +
                std::string{default_sql} + ")");
  const ExpressionId default_expression = ColumnDefaultExpression(definition, 1);
  input.definitions.push_back(std::move(definition));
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
                  .name = "Score",
                  .declared_type = "REAL",
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{0},
                          .expression = default_expression,
                      },
                  .missing_record_value =
                      std::make_shared<const SqlValue>(std::move(missing_value)),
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

[[nodiscard]] CatalogSnapshotPtr CreateIndexCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 19},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Score REAL)"));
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
                  .name = "Score",
                  .declared_type = "REAL",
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

[[nodiscard]] CatalogSnapshotPtr EmptyCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 11},
  };
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] PhysicalPlan OptimizeOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                           BindEnvironment environment, OptimizerOptions options) {
  BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog, environment);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  BuildLogicalPlanResult logical = BuildLogicalPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{logical.error().detail};
  }
  OptimizeLogicalPlanResult physical = OptimizeLogicalPlan(std::move(*logical), options);
  if (!physical.has_value()) {
    throw std::runtime_error{physical.error().detail};
  }
  return std::move(*physical);
}

[[nodiscard]] PhysicalMutationPlan OptimizeMutationOrThrow(std::string_view sql,
                                                           const CatalogSnapshotPtr& catalog,
                                                           BindEnvironment environment) {
  BindStatementResult bound = BindStatement(ParseTree(sql), catalog, environment);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error{logical.error().detail};
  }
  OptimizeLogicalStatementPlanResult physical = OptimizeLogicalStatementPlan(std::move(*logical));
  if (!physical.has_value()) {
    throw std::runtime_error{physical.error().detail};
  }
  if (!std::holds_alternative<PhysicalMutationPlan>(*physical)) {
    throw std::runtime_error{"lowering test statement did not produce a mutation plan"};
  }
  return std::get<PhysicalMutationPlan>(std::move(*physical));
}

[[nodiscard]] BytecodeProgram LowerOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                           BindEnvironment environment, OptimizerOptions options) {
  const PhysicalPlan plan = OptimizeOrThrow(sql, catalog, environment, options);
  LowerPlanResult lowered = LowerPlan(plan);
  if (!lowered.has_value()) {
    std::string detail = lowered.error().detail;
    if (const auto* program_error = lowered.error().program_error(); program_error != nullptr) {
      detail.append(": ");
      detail.append(std::to_string(static_cast<unsigned>(program_error->code)));
      detail.append(" at ");
      detail.append(std::to_string(program_error->instruction));
      detail.append(" detail ");
      detail.append(std::to_string(program_error->detail));
    }
    throw std::runtime_error(std::string{sql} + ": " + detail);
  }
  return std::move(*lowered);
}

[[nodiscard]] BytecodeProgram LowerMutationOrThrow(std::string_view sql,
                                                   const CatalogSnapshotPtr& catalog,
                                                   BindEnvironment environment) {
  const PhysicalMutationPlan plan = OptimizeMutationOrThrow(sql, catalog, environment);
  LowerPlanResult lowered = LowerPlan(plan);
  if (!lowered.has_value()) {
    throw std::runtime_error(lowered.error().detail);
  }
  return std::move(*lowered);
}

[[nodiscard]] std::vector<InstructionKind> InstructionKinds(const BytecodeProgram& program) {
  std::vector<InstructionKind> result;
  result.reserve(program.instructions().size());
  for (const Instruction& instruction : program.instructions()) {
    result.push_back(InstructionKindOf(instruction));
  }
  return result;
}

[[nodiscard]] std::vector<IndexSeekMode> IndexSeekModes(const BytecodeProgram& program) {
  std::vector<IndexSeekMode> result;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* seek = std::get_if<SeekIndexInstruction>(&instruction); seek != nullptr) {
      result.push_back(seek->mode);
    }
  }
  return result;
}

[[nodiscard]] std::vector<IndexRangeEndMode> IndexRangeEndModes(const BytecodeProgram& program) {
  std::vector<IndexRangeEndMode> result;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* check = std::get_if<CheckIndexRangeInstruction>(&instruction);
        check != nullptr) {
      result.push_back(check->mode);
    }
  }
  return result;
}

[[nodiscard]] std::filesystem::path FixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "catalog_loader" / "sqlite-3.54.0-catalog.db";
}

[[nodiscard]] std::filesystem::path IndexFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "index_performance" / "indexed.db";
}

[[nodiscard]] std::filesystem::path JoinedIndexFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "joined_index" / "sqlite-3.54.0-joined-index.db";
}

[[nodiscard]] std::filesystem::path ReadCompatibilityFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "read_compatibility" / "sqlite-3.54.0-read-compatibility.db";
}

[[nodiscard]] std::filesystem::path AlterDefaultsFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "lowering" / "sqlite-3.54.0-alter-defaults.db";
}

[[nodiscard]] std::filesystem::path MembershipFixturePath() {
  return AlterDefaultsFixturePath().parent_path().parent_path() / "in_membership" /
         "sqlite-3.54.0-in-membership.db";
}

[[nodiscard]] std::vector<std::vector<SqlValue>> ExecuteRows(
    const BytecodeProgram& program, BtreeDatabase& database, std::uint64_t catalog_generation,
    VmEnvironment environment, const TemporaryStorageFactory* temporary_storage,
    std::span<const SqlValue> parameters) {
  Vm vm = TakeValue(Vm::Create(program, environment));
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    RequireStatus(vm.Bind(ParameterId{static_cast<std::uint32_t>(index)}, parameters[index]));
  }
  if (temporary_storage == nullptr) {
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{database, catalog_generation}));
  } else {
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{database, catalog_generation, *temporary_storage}));
  }
  std::vector<std::vector<SqlValue>> rows;
  while (true) {
    const VmStep step = TakeValue(vm.Step());
    if (step == VmStep::Done) {
      return rows;
    }
    std::vector<SqlValue> row;
    row.reserve(vm.row().size());
    for (const SqlValue& value : vm.row()) {
      row.push_back(value.Clone());
    }
    rows.push_back(std::move(row));
  }
}

[[nodiscard]] TransactionCoordinator OpenWriteCoordinator(test::WritePagerFixedVfs& vfs) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error{"failed to open lowering write-test pager"};
  }
  return TakeValue(TransactionCoordinator::Open(std::move(pager_database)));
}

void InitializeMutationDatabase(test::WritePagerFixedVfs& vfs) {
  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  RequireStatus(statement.writer()->InitializeDatabase());
  const TableBtreeWriter table = TakeValue(statement.writer()->CreateTableBtree());
  if (table.root_page() != PageNumber{2}) {
    throw std::runtime_error{"lowering write-test table root is not page 2"};
  }
  const TableBtreeWriter plain = TakeValue(statement.writer()->CreateTableBtree());
  if (plain.root_page() != PageNumber{3}) {
    throw std::runtime_error{"lowering write-test table root is not page 3"};
  }
  RequireStatus(statement.Succeed());
}

void InitializeIndexedMutationDatabase(test::WritePagerFixedVfs& vfs) {
  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  RequireStatus(statement.writer()->InitializeDatabase());
  const TableBtreeWriter table = TakeValue(statement.writer()->CreateTableBtree());
  if (table.root_page() != PageNumber{2}) {
    throw std::runtime_error{"indexed mutation table root is not page 2"};
  }
  const std::array<IndexColumnOrder, 2> name_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const IndexBtreeWriter name = TakeValue(modern_sqlite::test::CreateIndexBtree(
      *(statement.writer()), name_columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (name_columns).size(),
                                   .all_field_count = (name_columns).size()}));
  if (name.root_page() != PageNumber{3}) {
    throw std::runtime_error{"indexed mutation name root is not page 3"};
  }
  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const IndexBtreeWriter score = TakeValue(modern_sqlite::test::CreateIndexBtree(
      *(statement.writer()), score_columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (score_columns).size(),
                                   .all_field_count = (score_columns).size()}));
  if (score.root_page() != PageNumber{4}) {
    throw std::runtime_error{"indexed mutation score root is not page 4"};
  }
  const std::array<IndexColumnOrder, 2> id_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const IndexBtreeWriter id = TakeValue(modern_sqlite::test::CreateIndexBtree(
      *(statement.writer()), id_columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (id_columns).size(),
                                   .all_field_count = (id_columns).size()}));
  if (id.root_page() != PageNumber{5}) {
    throw std::runtime_error{"indexed mutation id root is not page 5"};
  }
  RequireStatus(statement.Succeed());
}

void InsertRawMutationRow(TransactionCoordinator& coordinator, std::int64_t rowid,
                          std::span<const SqlValue> fields) {
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  TableBtreeWriter table = TakeValue(statement.writer()->OpenTableBtree(PageNumber{2}));
  const ByteBuffer record = TakeValue(EncodeRecord(fields));
  RequireStatus(table.Insert(rowid, record.view()));
  RequireStatus(statement.Succeed());
}

void InsertRawMutationRow(test::WritePagerFixedVfs& vfs, std::int64_t rowid,
                          std::span<const SqlValue> fields) {
  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  InsertRawMutationRow(coordinator, rowid, fields);
}

[[nodiscard]] TransactionStatementOptions MutationStatementOptions(const BytecodeProgram& program) {
  return TransactionStatementOptions{
      .access = program.transaction_access() == ProgramTransactionAccess::Write
                    ? StatementAccess::Write
                    : StatementAccess::Read,
      .rollback = program.rollback_mode() == ProgramRollbackMode::StatementScope
                      ? StatementRollbackMode::StatementScope
                      : StatementRollbackMode::TransactionScope,
      .uses_statement_journal = program.uses_statement_journal(),
      .read_only = program.read_only(),
  };
}

[[nodiscard]] Result<MutationOutcome> ExecuteMutationProgram(const BytecodeProgram& program,
                                                             test::WritePagerFixedVfs& vfs,
                                                             std::span<const SqlValue> parameters,
                                                             VmEnvironment environment) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error{"failed to open lowering write-test pager"};
  }
  Pager& execution_pager = *pager;
  BtreeDatabase& execution_database = *pager_database;
  TransactionCoordinator coordinator =
      TakeValue(TransactionCoordinator::Open(std::move(pager_database)));
  TransactionStatement statement =
      TakeValue(coordinator.BeginStatement(MutationStatementOptions(program)));
  const TemporaryStorageFactory temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, execution_pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  Vm vm = TakeValue(Vm::Create(program, environment));
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    RequireStatus(vm.Bind(ParameterId{static_cast<std::uint32_t>(index)}, parameters[index]));
  }
  RequireStatus(vm.AttachExecutionContext(
      statement.writer() != nullptr
          ? VmExecutionContext{*statement.writer(), program.schema_version().generation, temporary}
          : VmExecutionContext{execution_database, program.schema_version().generation,
                               temporary}));
  Result<VmStep> stepped = vm.Step();
  if (!stepped.has_value()) {
    const Error error = std::move(stepped.error());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Rollback());
    return std::unexpected(error);
  }
  if (*stepped != VmStep::Done) {
    throw std::runtime_error{"mutation program unexpectedly produced a row"};
  }
  MutationOutcome outcome{
      .changes = vm.change_count(),
      .last_insert_rowid = vm.last_insert_rowid_event(),
  };
  RequireStatus(vm.DetachExecutionContext());
  RequireStatus(statement.Succeed());
  return outcome;
}

[[nodiscard]] CatalogSnapshotPtr InitializeCorrelatedSourceDatabase(test::WritePagerFixedVfs& vfs) {
  InitializeMutationDatabase(vfs);
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name) VALUES(?1,?2)", catalog);
  for (std::int64_t id = 1; id <= 3; ++id) {
    ByteBuffer payload{ByteCount{4096}};
    payload.mutable_view()[0] = static_cast<std::byte>(id);
    const std::array parameters{SqlValue::Integer(id), SqlValue::Blob(std::move(payload))};
    [[maybe_unused]] const auto inserted =
        TakeValue(ExecuteMutationProgram(insert, vfs, parameters));
  }
  [[maybe_unused]] const auto inserted = TakeValue(ExecuteMutationProgram(
      LowerMutationOrThrow("INSERT INTO Plain(Value) VALUES('left')", catalog), vfs));
  return catalog;
}

[[nodiscard]] std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> ReadMutationRows(
    BtreeDatabase& database, PageNumber root_page) {
  std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> rows;
  TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(database, root_page));
  bool has_row = TakeValue(cursor.First());
  while (has_row) {
    const std::int64_t rowid = TakeValue(cursor.rowid());
    const ByteBuffer payload = TakeValue(cursor.CopyPayload());
    rows.emplace_back(rowid, TakeValue(DecodeRecord(payload.view())));
    has_row = TakeValue(cursor.Next());
  }
  return rows;
}

[[nodiscard]] std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> ReadMutationRows(
    test::WritePagerFixedVfs& vfs, PageNumber root_page) {
  const std::unique_ptr<BtreeDatabase> database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  if (database == nullptr) {
    throw std::runtime_error{"failed to reopen lowering write-test pager"};
  }
  Pager* const pager = &database->pager();
  RequireStatus(pager->BeginRead());
  auto rows = ReadMutationRows(*database, root_page);
  RequireStatus(pager->EndRead());
  return rows;
}

void ExpectMutationSchemaGuardRetainsPriorWork(std::string_view sql,
                                               const CatalogSnapshotPtr& catalog, bool indexed,
                                               bool named, bool retry, bool journaled) {
  SCOPED_TRACE(sql);
  SCOPED_TRACE(named);
  SCOPED_TRACE(retry);
  const auto expect_rows = [](const auto& rows, std::size_t count) {
    const std::array<std::string_view, 3> names{"base", "prior", "retry"};
    ASSERT_EQ(count, rows.size());
    for (std::size_t index = 0; index < count; ++index) {
      EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index].first);
      const auto& fields = rows[index].second;
      ASSERT_EQ(3U, fields.size());
      EXPECT_EQ(SqlValueType::Null, fields[0].type());
      EXPECT_EQ(names[index], TextBytes(fields[1]));
      ExpectReal(fields[2], 1.25 * static_cast<double>(index + 1U));
    }
  };
  test::WritePagerFixedVfs vfs{false};
  if (indexed) {
    InitializeIndexedMutationDatabase(vfs);
  } else {
    InitializeMutationDatabase(vfs);
  }
  const std::array base{SqlValue{}, SqlValue::Text("base"), SqlValue::Real(1.25)};
  InsertRawMutationRow(vfs, 1, base);
  const BytecodeProgram program = LowerMutationOrThrow(sql, catalog);
  EXPECT_EQ(journaled, program.uses_statement_journal());
  const std::uint64_t journal_delta = journaled ? 1U : 0U;
  {
    std::unique_ptr<BtreeDatabase> database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    BtreeDatabase& borrowed = *database;
    TransactionCoordinator coordinator =
        TakeValue(TransactionCoordinator::Open(std::move(database)));
    RequireStatus(coordinator.Begin(TransactionMode::Immediate));
    const std::array prior{SqlValue{}, SqlValue::Text("prior"), SqlValue::Real(2.5)};
    InsertRawMutationRow(coordinator, 2, prior);
    if (named) {
      RequireStatus(coordinator.Savepoint(Utf8View{"kept"}));
    }
    const TransactionWorkCounters before = coordinator.work_counters();
    const std::size_t database_writes = vfs.total_database_writes();
    const std::size_t journal_writes = vfs.total_journal_writes();
    const std::size_t subjournal_writes = vfs.total_subjournal_writes();
    const TransactionStatementOptions options = MutationStatementOptions(program);
    TransactionStatement statement = TakeValue(coordinator.BeginStatement(options));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    const auto attach = [&](TransactionStatement& token, std::uint64_t generation) {
      return vm.AttachExecutionContext(token.writer() != nullptr
                                           ? VmExecutionContext{*token.writer(), generation}
                                           : VmExecutionContext{borrowed, generation});
    };
    const auto attached = attach(statement, program.schema_version().generation + 1U);
    ASSERT_FALSE(attached.has_value());
    EXPECT_EQ(ErrorCode::SchemaChanged, attached.error().code());
    EXPECT_EQ(0U, vm.executed_instruction_count());
    EXPECT_FALSE(vm.has_execution_context());
    RequireStatus(statement.Rollback(attached.error().code()));
    EXPECT_FALSE(statement.valid());
    EXPECT_FALSE(coordinator.statement_active());
    EXPECT_FALSE(coordinator.pending_completion().has_value());
    ASSERT_FALSE(coordinator.autocommit());
    EXPECT_EQ(named ? 1U : 0U, coordinator.savepoint_count());
    const TransactionWorkCounters after = coordinator.work_counters();
    EXPECT_EQ(before.pager_savepoint_creates + journal_delta, after.pager_savepoint_creates);
    EXPECT_EQ(before.pager_savepoint_releases + journal_delta, after.pager_savepoint_releases);
    EXPECT_EQ(before.pager_savepoint_rollbacks + journal_delta, after.pager_savepoint_rollbacks);
    EXPECT_EQ(before.pager_rollbacks, after.pager_rollbacks);
    EXPECT_EQ(database_writes, vfs.total_database_writes());
    EXPECT_EQ(journal_writes, vfs.total_journal_writes());
    EXPECT_EQ(subjournal_writes, vfs.total_subjournal_writes());
    {
      TransactionStatement read = TakeValue(coordinator.BeginStatement());
      expect_rows(ReadMutationRows(borrowed), 2U);
      RequireStatus(read.Succeed());
    }
    if (named) {
      RequireStatus(coordinator.RollbackTo(Utf8View{"kept"}));
      EXPECT_EQ(1U, coordinator.savepoint_count());
    }
    if (retry) {
      const TransactionWorkCounters retry_before = coordinator.work_counters();
      TransactionStatement retried = TakeValue(coordinator.BeginStatement(options));
      RequireStatus(attach(retried, program.schema_version().generation));
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      EXPECT_EQ(0U, vm.change_count());
      EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
      RequireStatus(vm.DetachExecutionContext());
      RequireStatus(retried.Succeed());
      const TransactionWorkCounters retry_after = coordinator.work_counters();
      EXPECT_EQ(retry_before.pager_savepoint_creates + journal_delta,
                retry_after.pager_savepoint_creates);
      EXPECT_EQ(retry_before.pager_savepoint_releases + journal_delta,
                retry_after.pager_savepoint_releases);
      EXPECT_EQ(retry_before.pager_savepoint_rollbacks, retry_after.pager_savepoint_rollbacks);
      const std::array added{SqlValue{}, SqlValue::Text("retry"), SqlValue::Real(3.75)};
      InsertRawMutationRow(coordinator, 3, added);
    }
    {
      TransactionStatement read = TakeValue(coordinator.BeginStatement());
      expect_rows(ReadMutationRows(borrowed), retry ? 3U : 2U);
      RequireStatus(read.Succeed());
    }
    RequireStatus(coordinator.Commit());
    EXPECT_TRUE(coordinator.autocommit());
    EXPECT_EQ(0U, coordinator.savepoint_count());
    EXPECT_FALSE(coordinator.statement_active());
    EXPECT_FALSE(coordinator.pending_completion().has_value());
  }
  vfs.Crash();
  expect_rows(ReadMutationRows(vfs), retry ? 3U : 2U);
}

[[nodiscard]] std::vector<std::vector<SqlValue>> ReadIndexRows(
    test::WritePagerFixedVfs& vfs, PageNumber root_page,
    std::span<const IndexColumnOrder> columns) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error{"failed to reopen indexed lowering test pager"};
  }
  RequireStatus(pager->BeginRead());
  std::vector<std::vector<SqlValue>> rows;
  {
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *pager_database, root_page, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    bool has_row = TakeValue(cursor.First());
    while (has_row) {
      const ByteBuffer payload = TakeValue(cursor.CopyPayload());
      rows.push_back(TakeValue(DecodeRecord(payload.view())));
      has_row = TakeValue(cursor.Next());
    }
  }
  RequireStatus(pager->EndRead());
  return rows;
}

[[nodiscard]] Result<SqlValue> ReturnOne(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue::Integer(1);
}

[[nodiscard]] Result<SqlValue> ReturnTwo(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue::Integer(2);
}

[[nodiscard]] Result<SqlValue> CountCall(const ScalarFunctionContext&, std::span<const SqlValue>) {
  ++callback_count;
  return SqlValue::Integer(static_cast<std::int64_t>(callback_count));
}

[[nodiscard]] Result<SqlValue> NumericRepresentative(const ScalarFunctionContext&,
                                                     std::span<const SqlValue>) {
  ++callback_count;
  return callback_count == 1U ? SqlValue::Integer(1) : SqlValue::Real(1.0);
}

[[nodiscard]] Result<SqlValue> TextRepresentative(const ScalarFunctionContext&,
                                                  std::span<const SqlValue>) {
  ++callback_count;
  if (callback_count == 1U) {
    return SqlValue::Text("A");
  }
  if (callback_count == 2U) {
    return SqlValue::Text("a");
  }
  return SqlValue::Text("B");
}

[[nodiscard]] Result<SqlValue> ReverseTextRepresentative(const ScalarFunctionContext&,
                                                         std::span<const SqlValue>) {
  ++callback_count;
  if (callback_count == 1U) {
    return SqlValue::Text("a");
  }
  if (callback_count == 2U) {
    return SqlValue::Text("A");
  }
  return SqlValue::Text("B");
}

[[nodiscard]] Result<SqlValue> FailCall(const ScalarFunctionContext&, std::span<const SqlValue>) {
  ++callback_count;
  return std::unexpected(Error::Create(ErrorCode::Generic, "failing function executed"));
}

[[nodiscard]] Result<SqlValue> DeterministicFailCall(const ScalarFunctionContext&,
                                                     std::span<const SqlValue>) {
  ++callback_count;
  return std::unexpected(
      Error::Create(ErrorCode::Generic, "deterministic failing function executed"));
}

[[nodiscard]] Result<SqlValue> FailAfterOne(const ScalarFunctionContext&,
                                            std::span<const SqlValue>) {
  ++callback_count;
  if (callback_count > 1U) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "second function call failed"));
  }
  return SqlValue::Integer(1);
}

[[nodiscard]] Result<SqlValue> TraceFilter(const ScalarFunctionContext&,
                                           std::span<const SqlValue> arguments) {
  callback_trace.emplace_back("filter");
  return arguments.front().Clone();
}

[[nodiscard]] Result<SqlValue> TraceKey(const ScalarFunctionContext&,
                                        std::span<const SqlValue> arguments) {
  callback_trace.emplace_back("key");
  return arguments.front().Clone();
}

[[nodiscard]] Result<SqlValue> TraceArgument(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  callback_trace.emplace_back("argument");
  return arguments.front().Clone();
}

[[nodiscard]] Result<SqlValue> DeterministicTrace(const ScalarFunctionContext&,
                                                  std::span<const SqlValue> arguments) {
  ++callback_count;
  return arguments.front().Clone();
}

[[nodiscard]] Result<SqlValue> TraceZeroSign(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  const auto value = arguments.front().real_value();
  if (!value.has_value() || *value != 0.0) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "expected REAL zero"));
  }
  callback_trace.emplace_back(std::signbit(*value) ? "negative" : "positive");
  return arguments.front().Clone();
}

void ExerciseJoinedIndexSuffixFailures(std::string_view predicate) {
  NativeVfs source_vfs;
  std::unique_ptr<BtreeDatabase> source_database =
      TakeValue(BtreeDatabase::Open(source_vfs, JoinedIndexFixturePath().string()));
  Pager* source = source_database == nullptr ? nullptr : &source_database->pager();
  RequireStatus(source->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*source_database, CatalogLoadOptions{.generation = 167}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT p.id,b.payload FROM probe_rows p JOIN key_rows b "
      "ON " +
          std::string{predicate} + " WHERE p.id=2",
      catalog);
  ASSERT_EQ(3U, program.cursors().size());
  ASSERT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
  const PageNumber root{program.cursors()[1].root_page.value()};
  ASSERT_EQ(ByteCount{512}, source->page_size());
  const auto geometry = TakeValue(BtreePageGeometry::Create(ByteCount{512}, ByteCount{512}));
  const auto size = std::filesystem::file_size(JoinedIndexFixturePath());
  ASSERT_LE(size, test::kWritePagerFileCapacity);
  ByteBuffer image{ByteCount{static_cast<std::size_t>(size)}};
  {
    std::ifstream input(JoinedIndexFixturePath(), std::ios::binary);
    ASSERT_TRUE(input);
    input.read(reinterpret_cast<char*>(image.mutable_view().data()),
               static_cast<std::streamsize>(size));
    ASSERT_TRUE(input);
  }
  enum class Fault {
    None,
    DanglingRowid,
    NonintegerRowid,
    MalformedRecord,
  };
  for (const Fault fault :
       {Fault::None, Fault::DanglingRowid, Fault::NonintegerRowid, Fault::MalformedRecord}) {
    SCOPED_TRACE(static_cast<int>(fault));
    ByteBuffer corrupted = image.Clone();
    const std::size_t page_offset = (root.value() - 1U) * 512U;
    const MutableByteView bytes = corrupted.mutable_view().subspan(page_offset, 512U);
    const auto page = TakeValue(BtreePageView::Parse(bytes, root, geometry));
    ASSERT_EQ(BtreePageType::LeafIndex, page.type());
    bool patched = false;
    for (std::size_t index = 0; index < page.cell_count(); ++index) {
      const auto cell = TakeValue(page.cell(index));
      const ByteView payload = cell.local_payload();
      const auto record = TakeValue(RecordView::Parse(payload));
      ASSERT_EQ(3U, record.field_count());
      if (TakeValue(record.field(2)).integer_value() != 4) {
        continue;
      }
      const auto offset = static_cast<std::size_t>(payload.data() - bytes.data());
      ASSERT_EQ(std::byte{1}, payload[record.header_size().value() - 1U]);
      ASSERT_EQ(std::byte{4}, payload.back());
      if (fault == Fault::DanglingRowid) {
        bytes[offset + payload.size() - 1U] = std::byte{127};
      } else if (fault == Fault::NonintegerRowid) {
        bytes[offset + record.header_size().value() - 1U] = std::byte{15};
      } else if (fault == Fault::MalformedRecord) {
        bytes[offset + record.header_size().value() - 1U] = std::byte{7};
      }
      patched = true;
      break;
    }
    ASSERT_TRUE(patched);
    test::WritePagerFixedVfs vfs{false};
    vfs.LoadDatabase(corrupted.view());
    std::unique_ptr<BtreeDatabase> pager_database =
        TakeValue(BtreeDatabase::Open(vfs, test::kWritePagerInputPath));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation}));
    if (fault == Fault::None) {
      for (const std::string_view payload : {"alpha", "upper-alpha"}) {
        ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
        EXPECT_EQ(2, vm.row()[0].integer_value());
        EXPECT_EQ(payload, TextBytes(vm.row()[1]));
      }
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    } else {
      const auto failed = vm.Step();
      ASSERT_FALSE(failed.has_value());
      EXPECT_EQ(ErrorCode::Corruption, failed.error().code());
      EXPECT_TRUE(vm.row().empty());
    }
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(pager->EndRead());
  }
}

}  // namespace modern_sqlite::lowering_test_support
