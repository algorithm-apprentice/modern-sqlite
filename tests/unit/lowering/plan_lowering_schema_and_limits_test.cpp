#include "tests/unit/lowering/plan_lowering_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace lowering_test_support;

TEST(CreateIndexLowering, EmitsSchemaPopulationProgram) {
  const CatalogSnapshotPtr catalog = CreateIndexCatalog();
  const BytecodeProgram program = LowerMutationOrThrow(
      "CREATE UNIQUE INDEX items_name_score ON Items(Name COLLATE NOCASE DESC,Score)", catalog);
  EXPECT_EQ(ProgramStatementKind::CreateIndex, program.statement_kind());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, program.rollback_mode());
  EXPECT_TRUE(program.requires_database_snapshot());
  EXPECT_FALSE(program.mutation_result().publishes_changes);
  EXPECT_EQ(11U, program.register_count());
  ASSERT_EQ(1U, program.cursors().size());
  ASSERT_EQ(2U, program.write_cursors().size());
  EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursors()[0].storage);
  EXPECT_EQ(WriteCursorStorageKind::RowIdTable, program.write_cursors()[0].storage);
  EXPECT_EQ(WriteCursorStorageKind::Index, program.write_cursors()[1].storage);
  EXPECT_TRUE(program.write_cursors()[1].pending_root);
  EXPECT_EQ(RootPageNumber{0}, program.write_cursors()[1].root_page);
  EXPECT_EQ(2U, program.write_cursors()[1].key_term_count);
  EXPECT_TRUE(program.write_cursors()[1].unique);
  ASSERT_EQ(3U, program.write_cursors()[1].index_columns.size());
  EXPECT_EQ(BytecodeSortOrder::Descending, program.write_cursors()[1].index_columns[0].order);

  const std::vector<InstructionKind> kinds = InstructionKinds(program);
  EXPECT_EQ(0U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::ApplyAffinity)));
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(kinds, InstructionKind::RealStorageAffinity)));
  const auto create_root = std::ranges::find(kinds, InstructionKind::CreateIndexRoot);
  const auto schema_insert = std::ranges::find(kinds, InstructionKind::InsertTable);
  const auto index_insert = std::ranges::find(kinds, InstructionKind::InsertSorterIndex);
  const auto cookie = std::ranges::find(kinds, InstructionKind::IncrementSchemaCookie);
  ASSERT_NE(kinds.end(), create_root);
  ASSERT_NE(kinds.end(), schema_insert);
  ASSERT_NE(kinds.end(), index_insert);
  ASSERT_NE(kinds.end(), cookie);
  EXPECT_LT(create_root, schema_insert);
  EXPECT_LT(schema_insert, index_insert);
  EXPECT_LT(index_insert, cookie);

  const CatalogSnapshotPtr indexed = IndexedMutationCatalog();
  const BytecodeProgram no_op = LowerMutationOrThrow(
      "CREATE INDEX IF NOT EXISTS items_name ON Items(no_such_column)", indexed);
  EXPECT_EQ(ProgramStatementKind::CreateIndex, no_op.statement_kind());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, no_op.rollback_mode());
  EXPECT_EQ(ProgramTransactionAccess::Read, no_op.transaction_access());
  EXPECT_FALSE(no_op.read_only());
  EXPECT_TRUE(no_op.requires_database_snapshot());
  EXPECT_EQ(MutationResultMetadata{}, no_op.mutation_result());
  EXPECT_EQ(ProgramWriteEffects{}, no_op.write_effects());
  EXPECT_FALSE(no_op.uses_statement_journal());
  EXPECT_EQ(indexed->version().schema_cookie, no_op.schema_version().schema_cookie);
  EXPECT_EQ(indexed->version().generation, no_op.schema_version().generation);
  EXPECT_EQ(0U, no_op.register_count());
  EXPECT_TRUE(no_op.cursors().empty());
  EXPECT_TRUE(no_op.write_cursors().empty());
  EXPECT_TRUE(no_op.sorters().empty());
  EXPECT_EQ((std::vector{InstructionKind::Halt}), InstructionKinds(no_op));
}

TEST(CreateIndexLowering, PopulatesPhysicalRecordsAndRollsBackUniqueFailure) {
  const CatalogSnapshotPtr catalog = CreateIndexCatalog();
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const BytecodeProgram create = LowerMutationOrThrow(
      "CREATE UNIQUE INDEX items_name_score ON Items(Name COLLATE NOCASE DESC,Score)", catalog);
  const auto insert_row = [&](test::WritePagerFixedVfs& vfs, std::int64_t rowid, SqlValue name,
                              std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        std::move(name),
        SqlValue::Integer(score),
    };
    return ExecuteMutationProgram(insert, vfs, parameters);
  };

  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  EXPECT_EQ(1U, TakeValue(insert_row(vfs, 1, SqlValue::Text("alpha"), 7)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(vfs, 2, SqlValue::Text("beta"), 8)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(vfs, 3, SqlValue{}, 9)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(vfs, 4, SqlValue{}, 9)).changes);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);

  const auto schema_rows = ReadMutationRows(vfs, PageNumber{1});
  ASSERT_EQ(1U, schema_rows.size());
  ASSERT_EQ(5U, schema_rows[0].second.size());
  EXPECT_EQ("index", TextBytes(schema_rows[0].second[0]));
  EXPECT_EQ("items_name_score", TextBytes(schema_rows[0].second[1]));
  EXPECT_EQ("Items", TextBytes(schema_rows[0].second[2]));
  EXPECT_EQ(4, schema_rows[0].second[3].integer_value());
  EXPECT_EQ("CREATE UNIQUE INDEX items_name_score ON Items(Name COLLATE NOCASE DESC,Score)",
            TextBytes(schema_rows[0].second[4]));

  const std::array<IndexColumnOrder, 3> columns{
      IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto index_rows = ReadIndexRows(vfs, PageNumber{4}, columns);
  ASSERT_EQ(4U, index_rows.size());
  EXPECT_EQ("beta", TextBytes(index_rows[0][0]));
  EXPECT_EQ(8, index_rows[0][1].integer_value());
  EXPECT_EQ(2, index_rows[0][2].integer_value());
  EXPECT_EQ("alpha", TextBytes(index_rows[1][0]));
  EXPECT_EQ(7, index_rows[1][1].integer_value());
  EXPECT_EQ(1, index_rows[1][2].integer_value());
  EXPECT_EQ(SqlValueType::Null, index_rows[2][0].type());
  EXPECT_EQ(3, index_rows[2][2].integer_value());
  EXPECT_EQ(SqlValueType::Null, index_rows[3][0].type());
  EXPECT_EQ(4, index_rows[3][2].integer_value());

  {
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    ASSERT_NE(nullptr, pager->header());
    EXPECT_EQ(1U, pager->header()->schema_cookie());
    RequireStatus(pager->EndRead());
  }

  test::WritePagerFixedVfs conflict_vfs{false};
  InitializeMutationDatabase(conflict_vfs);
  EXPECT_EQ(1U, TakeValue(insert_row(conflict_vfs, 1, SqlValue::Text("alpha"), 7)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(conflict_vfs, 2, SqlValue::Text("ALPHA"), 7)).changes);
  const Result<MutationOutcome> conflict = ExecuteMutationProgram(create, conflict_vfs);
  ASSERT_FALSE(conflict.has_value());
  EXPECT_EQ(ErrorCode::Constraint, conflict.error().code());
  EXPECT_TRUE(ReadMutationRows(conflict_vfs, PageNumber{1}).empty());

  const BytecodeProgram nonunique = LowerMutationOrThrow(
      "CREATE INDEX items_name_score_nonunique "
      "ON Items(Name COLLATE NOCASE DESC,Score)",
      catalog);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(nonunique, conflict_vfs)).changes);
  const auto restored_schema = ReadMutationRows(conflict_vfs, PageNumber{1});
  ASSERT_EQ(1U, restored_schema.size());
  EXPECT_EQ(4, restored_schema[0].second[3].integer_value());

  test::WritePagerFixedVfs empty_vfs{false};
  InitializeMutationDatabase(empty_vfs);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(nonunique, empty_vfs)).changes);
  EXPECT_TRUE(ReadIndexRows(empty_vfs, PageNumber{4}, columns).empty());
}

TEST(CreateIndexLowering, PreservesRawRealStorageAcrossMixedWriteHistory) {
  const CatalogSnapshotPtr initial_catalog = CreateIndexCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);

  const BytecodeProgram initial_insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", initial_catalog);
  const auto insert_initial = [&](std::int64_t rowid, std::string name, SqlValue score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        SqlValue::Text(std::move(name)),
        std::move(score),
    };
    return ExecuteMutationProgram(initial_insert, vfs, parameters);
  };
  EXPECT_EQ(1U, TakeValue(insert_initial(1, "compact", SqlValue::Integer(42))).changes);
  EXPECT_EQ(
      1U,
      TakeValue(insert_initial(2, "wide", SqlValue::Integer(INT64_C(9007199254740993)))).changes);

  const BytecodeProgram create =
      LowerMutationOrThrow("CREATE INDEX items_score ON Items(Score)", initial_catalog);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);

  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(2U, table_rows.size());
  ExpectInteger(table_rows[0].second[2], 42);
  ExpectReal(table_rows[1].second[2], 9007199254740992.0);
  auto score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(2U, score_rows.size());
  ExpectInteger(score_rows[0][0], 42);
  ExpectReal(score_rows[1][0], 9007199254740992.0);

  const CatalogSnapshotPtr indexed_catalog = ScoreIndexedMutationCatalog();
  const BytecodeProgram indexed_insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", indexed_catalog);
  const auto insert_indexed = [&](std::int64_t rowid, std::string name, SqlValue score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        SqlValue::Text(std::move(name)),
        std::move(score),
    };
    return ExecuteMutationProgram(indexed_insert, vfs, parameters);
  };
  EXPECT_EQ(1U, TakeValue(insert_indexed(3, "post-index", SqlValue::Integer(43))).changes);
  EXPECT_EQ(1U, TakeValue(insert_indexed(4, "negative-zero", SqlValue::Real(-0.0))).changes);

  table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(4U, table_rows.size());
  ExpectReal(table_rows[2].second[2], 43.0);
  ExpectReal(table_rows[3].second[2], 0.0);
  ASSERT_TRUE(table_rows[3].second[2].real_value().has_value());
  EXPECT_FALSE(std::signbit(*table_rows[3].second[2].real_value()));
  score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(4U, score_rows.size());
  ExpectReal(score_rows[0][0], 0.0);
  ASSERT_TRUE(score_rows[0][0].real_value().has_value());
  EXPECT_FALSE(std::signbit(*score_rows[0][0].real_value()));
  ExpectInteger(score_rows[1][0], 42);
  ExpectReal(score_rows[2][0], 43.0);
  ExpectReal(score_rows[3][0], 9007199254740992.0);

  const BytecodeProgram unaffected =
      LowerMutationOrThrow("UPDATE Items SET Name='renamed' WHERE id=1", indexed_catalog);
  const std::vector<InstructionKind> unaffected_kinds = InstructionKinds(unaffected);
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(unaffected_kinds, InstructionKind::DeleteIndex)));
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(unaffected_kinds, InstructionKind::InsertIndex)));
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(unaffected, vfs)).changes);
  table_rows = ReadMutationRows(vfs);
  ExpectInteger(table_rows[0].second[2], 42);

  const BytecodeProgram delete_program =
      LowerMutationOrThrow("DELETE FROM Items WHERE id=1", indexed_catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(delete_program, vfs)).changes);
  score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(3U, score_rows.size());
  ExpectReal(score_rows[0][0], 0.0);
  ExpectReal(score_rows[1][0], 43.0);
  ExpectReal(score_rows[2][0], 9007199254740992.0);

  const BytecodeProgram affected =
      LowerMutationOrThrow("UPDATE Items SET Score=44 WHERE id=2", indexed_catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(affected, vfs)).changes);
  table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(3U, table_rows.size());
  ExpectReal(table_rows[0].second[2], 44.0);
  score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(3U, score_rows.size());
  ExpectReal(score_rows[0][0], 0.0);
  ExpectReal(score_rows[1][0], 43.0);
  ExpectReal(score_rows[2][0], 44.0);
}

TEST(CreateIndexLowering, NormalizesOnlySynthesizedRealDefaults) {
  {
    const CatalogSnapshotPtr catalog = MissingRealCreateIndexCatalog("42", SqlValue::Integer(42));
    test::WritePagerFixedVfs vfs{false};
    InitializeMutationDatabase(vfs);
    const std::array missing_fields{SqlValue{}};
    const std::array physical_fields{SqlValue{}, SqlValue::Real(42.0)};
    InsertRawMutationRow(vfs, 1, missing_fields);
    InsertRawMutationRow(vfs, 2, physical_fields);

    const BytecodeProgram create =
        LowerMutationOrThrow("CREATE INDEX items_score ON Items(Score)", catalog);
    EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);
    const std::array<IndexColumnOrder, 2> score_columns{
        IndexColumnOrder{BinaryCollation()},
        IndexColumnOrder{BinaryCollation()},
    };
    const auto rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
    ASSERT_EQ(2U, rows.size());
    ExpectInteger(rows[0][0], 42);
    EXPECT_EQ(1, rows[0][1].integer_value());
    ExpectReal(rows[1][0], 42.0);
    EXPECT_EQ(2, rows[1][1].integer_value());
  }

  struct Case {
    std::string_view default_sql;
    SqlValue missing_value;
    bool expect_integer;
    double expected_real;
  };
  std::vector<Case> cases;
  cases.push_back(Case{
      .default_sql = "-0.0",
      .missing_value = SqlValue::Real(-0.0),
      .expect_integer = true,
      .expected_real = 0.0,
  });
  cases.push_back(Case{
      .default_sql = "9007199254740993",
      .missing_value = SqlValue::Integer(INT64_C(9007199254740993)),
      .expect_integer = false,
      .expected_real = 9007199254740992.0,
  });
  for (Case& test_case : cases) {
    SCOPED_TRACE(test_case.default_sql);
    const CatalogSnapshotPtr catalog =
        MissingRealCreateIndexCatalog(test_case.default_sql, std::move(test_case.missing_value));
    test::WritePagerFixedVfs vfs{false};
    InitializeMutationDatabase(vfs);
    const std::array fields{SqlValue{}};
    InsertRawMutationRow(vfs, 1, fields);
    const BytecodeProgram create =
        LowerMutationOrThrow("CREATE INDEX items_score ON Items(Score)", catalog);
    EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);
    const std::array<IndexColumnOrder, 2> score_columns{
        IndexColumnOrder{BinaryCollation()},
        IndexColumnOrder{BinaryCollation()},
    };
    const auto rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
    ASSERT_EQ(1U, rows.size());
    if (test_case.expect_integer) {
      ExpectInteger(rows[0][0], 0);
    } else {
      ExpectReal(rows[0][0], test_case.expected_real);
    }
  }
}

TEST(CreateIndexLowering, PreservesTableScanAcrossIndexPageSplits) {
  const CatalogSnapshotPtr catalog = CreateIndexCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  for (std::int64_t index = 0; index < 96; ++index) {
    const std::array parameters{
        SqlValue::Integer(index + 1),
        SqlValue::Text("name-" + std::to_string(196 - index)),
        SqlValue::Integer(index),
    };
    EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs, parameters)).changes);
  }

  const BytecodeProgram create =
      LowerMutationOrThrow("CREATE INDEX items_name ON Items(Name)", catalog);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto schema_rows = ReadMutationRows(vfs, PageNumber{1});
  ASSERT_EQ(1U, schema_rows.size());
  const std::optional<std::int64_t> root_page = schema_rows[0].second[3].integer_value();
  ASSERT_TRUE(root_page.has_value());
  ASSERT_GT(*root_page, 0);
  const auto rows = ReadIndexRows(vfs, PageNumber{static_cast<std::uint32_t>(*root_page)}, columns);
  ASSERT_EQ(96U, rows.size());
  EXPECT_EQ("name-101", TextBytes(rows.front()[0]));
  EXPECT_EQ("name-196", TextBytes(rows.back()[0]));
  for (std::size_t index = 1; index < rows.size(); ++index) {
    EXPECT_LT(TextBytes(rows[index - 1U][0]), TextBytes(rows[index][0]));
  }
}

TEST(CreateIndexLowering, PopulatesIntegerPrimaryKeyTermsFromRowids) {
  const CatalogSnapshotPtr catalog = CreateIndexCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  for (const std::int64_t rowid : std::array<std::int64_t, 3>{1, 3, 2}) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        SqlValue::Text("row"),
        SqlValue::Integer(rowid),
    };
    EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs, parameters)).changes);
  }

  const BytecodeProgram create =
      LowerMutationOrThrow("CREATE INDEX items_id ON Items(id DESC)", catalog);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(create, vfs)).changes);
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto rows = ReadIndexRows(vfs, PageNumber{4}, columns);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ(3, rows[0][1].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(2, rows[1][1].integer_value());
  EXPECT_EQ(1, rows[2][0].integer_value());
  EXPECT_EQ(1, rows[2][1].integer_value());
}

TEST(CreateIndexLowering, RetainsResourceLimitsAndMoveSafety) {
  const CatalogSnapshotPtr catalog = CreateIndexCatalog();
  PhysicalMutationPlan plan =
      OptimizeMutationOrThrow("CREATE INDEX items_name ON Items(Name)", catalog);

  ProgramLimits limits;
  limits.maximum_cursors = 2;
  LowerPlanResult limited = LowerPlan(plan, limits);
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, limited.error().code);
  const auto* program_error = limited.error().program_error();
  ASSERT_NE(nullptr, program_error);
  EXPECT_EQ(ProgramErrorCode::CursorLimitExceeded, program_error->code);

  const PhysicalMutationPlan moved = std::move(plan);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  LowerPlanResult invalid = LowerPlan(plan);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::InvalidInput, invalid.error().code);
  EXPECT_TRUE(LowerPlan(moved).has_value());
}

TEST(ReadLowering, SeparatesRangeEndFromPositionedLimitCompletion) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  const auto expect_separate = [&](std::string_view sql) {
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    std::vector<InstructionAddress> range_targets;
    std::vector<InstructionAddress> limit_targets;
    for (const Instruction& instruction : program.instructions()) {
      if (const auto* range = std::get_if<CheckIndexRangeInstruction>(&instruction);
          range != nullptr) {
        range_targets.push_back(range->end_target);
      }
      if (const auto* jump = std::get_if<JumpIfInstruction>(&instruction);
          jump != nullptr && jump->condition == JumpCondition::IfFalse) {
        limit_targets.push_back(jump->target);
      }
    }
    ASSERT_FALSE(range_targets.empty());
    ASSERT_FALSE(limit_targets.empty());
    EXPECT_EQ(0U,
              static_cast<std::size_t>(std::ranges::count(limit_targets, range_targets.back())));
  };

  expect_separate("SELECT Score FROM Items WHERE Score>=1 AND Score<5 LIMIT 2");
  expect_separate("SELECT Name FROM Items WHERE Score>=1 AND Score<5 LIMIT 2");
}

TEST(AnalyzeLowering, CreatesStat1AndComputesIndexPrefixes) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  const BytecodeProgram program = LowerMutationOrThrow("ANALYZE items_name", catalog);
  EXPECT_EQ(ProgramStatementKind::Analyze, program.statement_kind());
  const std::vector<InstructionKind> kinds = InstructionKinds(program);
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::CreateTableRoot), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::ClearStat1), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::ComputeIndexStat1), kinds.end());

  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto insert_row = [&](std::int64_t rowid, SqlValue name, std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        std::move(name),
        SqlValue::Integer(score),
    };
    return ExecuteMutationProgram(insert, vfs, parameters);
  };
  EXPECT_EQ(1U, TakeValue(insert_row(1, SqlValue::Text("alpha"), 7)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(2, SqlValue::Text("beta"), 8)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(3, SqlValue{}, 9)).changes);
  EXPECT_EQ(1U, TakeValue(insert_row(4, SqlValue{}, 10)).changes);
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(program, vfs)).changes);

  const auto schema_rows = ReadMutationRows(vfs, PageNumber{1});
  ASSERT_EQ(1U, schema_rows.size());
  EXPECT_EQ("sqlite_stat1", TextBytes(schema_rows[0].second[1]));
  EXPECT_EQ(6, schema_rows[0].second[3].integer_value());
  EXPECT_EQ("CREATE TABLE sqlite_stat1(tbl,idx,stat)", TextBytes(schema_rows[0].second[4]));
  const auto stat_rows = ReadMutationRows(vfs, PageNumber{6});
  ASSERT_EQ(1U, stat_rows.size());
  EXPECT_EQ("Items", TextBytes(stat_rows[0].second[0]));
  EXPECT_EQ("items_name", TextBytes(stat_rows[0].second[1]));
  EXPECT_EQ("4 2", TextBytes(stat_rows[0].second[2]));
}

TEST(AnalyzeLowering, PropagatesNativeIndexDistinctnessPolicies) {
  struct Case {
    std::string_view sql;
    bool not_null;
    Stat1IndexPolicy policy;
  };
  for (const Case& test : {
           Case{"ANALYZE items_name", false, Stat1IndexPolicy::UniqueNullable},
           Case{"ANALYZE items_name", true, Stat1IndexPolicy::UniqueNotNull},
           Case{"ANALYZE items_score", false, Stat1IndexPolicy::Ordinary},
       }) {
    const BytecodeProgram program =
        LowerMutationOrThrow(test.sql, IndexedMutationCatalog(test.not_null));
    bool found = false;
    for (const Instruction& instruction : program.instructions()) {
      if (const auto* compute = std::get_if<ComputeIndexStat1Instruction>(&instruction);
          compute != nullptr) {
        found = true;
        EXPECT_EQ(test.policy, compute->policy);
      }
    }
    EXPECT_TRUE(found);
  }
}

TEST(ReadLowering, EmitsStableCanonicalAccessPathShapes) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const BytecodeProgram empty = LowerOrThrow("SELECT name FROM items WHERE 0", catalog);
  EXPECT_EQ((std::vector<InstructionKind>{
                InstructionKind::LoadConstant,
                InstructionKind::JumpIf,
                InstructionKind::OpenRead,
                InstructionKind::Rewind,
                InstructionKind::ReadField,
                InstructionKind::ResultRow,
                InstructionKind::Next,
                InstructionKind::Halt,
                InstructionKind::Halt,
            }),
            InstructionKinds(empty));

  const BytecodeProgram scan = LowerOrThrow("SELECT name FROM items", catalog);
  EXPECT_EQ((std::vector<InstructionKind>{
                InstructionKind::OpenRead,
                InstructionKind::Rewind,
                InstructionKind::ReadField,
                InstructionKind::ResultRow,
                InstructionKind::Next,
                InstructionKind::Halt,
            }),
            InstructionKinds(scan));

  const BytecodeProgram lookup = LowerOrThrow("SELECT name FROM items WHERE rowid=2", catalog);
  EXPECT_EQ((std::vector<InstructionKind>{
                InstructionKind::OpenRead,
                InstructionKind::LoadConstant,
                InstructionKind::SeekRowId,
                InstructionKind::ReadField,
                InstructionKind::ResultRow,
                InstructionKind::Halt,
                InstructionKind::Halt,
            }),
            InstructionKinds(lookup));
}

TEST(ReadLowering, RetainsExactProgramLimitFailuresAndRejectsMovedFromPlans) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  PhysicalPlan plan = OptimizeOrThrow("SELECT 1", catalog);

  ProgramLimits limits;
  limits.maximum_instructions = 2;
  LowerPlanResult limited = LowerPlan(plan, limits);
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, limited.error().code);
  const auto* program_error = limited.error().program_error();
  ASSERT_NE(nullptr, program_error);
  EXPECT_EQ(ProgramErrorCode::InstructionLimitExceeded, program_error->code);

  const PhysicalPlan moved = std::move(plan);
  // NOLINTNEXTLINE(bugprone-use-after-move)
  ASSERT_FALSE(LowerPlan(plan).has_value());
  EXPECT_TRUE(LowerPlan(moved).has_value());
}

TEST(ReadLowering, PreservesNestedProgramResourceLimitCodes) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const auto expect_limit = [&](std::string_view sql, ProgramLimits limits,
                                ProgramErrorCode expected) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    LowerPlanResult lowered = LowerPlan(plan, limits);
    ASSERT_FALSE(lowered.has_value());
    EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, lowered.error().code);
    const auto* program_error = lowered.error().program_error();
    ASSERT_NE(nullptr, program_error);
    EXPECT_EQ(expected, program_error->code);
  };

  ProgramLimits register_limit;
  register_limit.maximum_registers = 0;
  expect_limit("SELECT 1", register_limit, ProgramErrorCode::RegisterLimitExceeded);

  ProgramLimits parameter_limit;
  parameter_limit.maximum_parameters = 0;
  expect_limit("SELECT ?1", parameter_limit, ProgramErrorCode::ParameterLimitExceeded);

  ProgramLimits constant_limit;
  constant_limit.maximum_constants = 0;
  expect_limit("SELECT 1", constant_limit, ProgramErrorCode::ConstantLimitExceeded);

  ProgramLimits symbol_limit;
  symbol_limit.maximum_symbols = 0;
  expect_limit("SELECT name FROM items", symbol_limit, ProgramErrorCode::SymbolLimitExceeded);

  ProgramLimits cursor_limit;
  cursor_limit.maximum_cursors = 0;
  expect_limit("SELECT name FROM items", cursor_limit, ProgramErrorCode::CursorLimitExceeded);

  ProgramLimits sorter_limit;
  sorter_limit.maximum_sorters = 0;
  expect_limit("SELECT name FROM items ORDER BY name", sorter_limit,
               ProgramErrorCode::SorterLimitExceeded);

  ProgramLimits top_n_limit;
  top_n_limit.maximum_top_ns = 0;
  expect_limit("SELECT name FROM items ORDER BY name LIMIT 1", top_n_limit,
               ProgramErrorCode::TopNLimitExceeded);

  ProgramLimits relation_limit;
  relation_limit.maximum_relations = 0;
  expect_limit("SELECT DISTINCT name FROM items", relation_limit,
               ProgramErrorCode::RelationLimitExceeded);

  ProgramLimits result_limit;
  result_limit.maximum_result_columns = 0;
  expect_limit("SELECT 1", result_limit, ProgramErrorCode::ResultColumnLimitExceeded);

  ProgramLimits label_limit;
  label_limit.maximum_labels = 0;
  expect_limit("SELECT 1", label_limit, ProgramErrorCode::LabelLimitExceeded);

  ProgramLimits owned_bytes_limit;
  owned_bytes_limit.maximum_owned_bytes = 0;
  expect_limit("SELECT 1", owned_bytes_limit, ProgramErrorCode::OwnedBytesLimitExceeded);

  ProgramLimits analysis_limit;
  analysis_limit.maximum_analysis_words = 0;
  expect_limit("SELECT 1", analysis_limit, ProgramErrorCode::AnalysisLimitExceeded);

  ProgramLimits analysis_work_limit;
  analysis_work_limit.maximum_analysis_edge_words = 0;
  expect_limit("SELECT 1", analysis_work_limit, ProgramErrorCode::AnalysisWorkLimitExceeded);
}

TEST(ReadLowering, LowersCursorDescriptorsAndSourceOrdering) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog = TakeValue(LoadCatalog(*pager_database));

  const BytecodeProgram table = LowerOrThrow("SELECT id, name, score FROM items", catalog);
  EXPECT_TRUE(table.requires_database_snapshot());
  ASSERT_EQ(1U, table.cursors().size());
  EXPECT_EQ(CursorStorageKind::RowIdTable, table.cursors()[0].storage);
  ASSERT_EQ(4U, table.cursors()[0].fields.size());
  EXPECT_EQ(CursorFieldSourceKind::RowId, table.cursors()[0].fields[0].kind);
  EXPECT_EQ(CursorFieldSourceKind::RecordField, table.cursors()[0].fields[2].kind);
  const std::vector<InstructionKind> table_kinds = InstructionKinds(table);
  EXPECT_NE(std::ranges::find(table_kinds, InstructionKind::RealAffinity), table_kinds.end());

  const BytecodeProgram without_rowid = LowerOrThrow("SELECT a, b, c, payload FROM wr", catalog);
  ASSERT_EQ(1U, without_rowid.cursors().size());
  const ReadCursorDescriptor& descriptor = without_rowid.cursors()[0];
  EXPECT_EQ(CursorStorageKind::Index, descriptor.storage);
  EXPECT_EQ(4U, descriptor.record_field_count);
  ASSERT_EQ(4U, descriptor.index_columns.size());
  ASSERT_EQ(4U, descriptor.fields.size());
  for (std::uint32_t index = 0; index < 4U; ++index) {
    EXPECT_EQ(index, descriptor.fields[index].record_field);
  }

  const CustomEnvironment custom;
  const BytecodeProgram lookup = LowerOrThrow(
      "SELECT name FROM items "
      "WHERE stable_guard(?)=1 AND rowid=volatile_key()",
      catalog, custom.Binder());
  std::optional<std::size_t> guard_call;
  std::optional<std::size_t> open;
  std::optional<std::size_t> key_call;
  std::optional<std::size_t> seek;
  for (std::size_t index = 0; index < lookup.instructions().size(); ++index) {
    const Instruction& instruction = lookup.instructions()[index];
    if (const auto* call = std::get_if<CallScalarInstruction>(&instruction); call != nullptr) {
      if (lookup.symbol(call->function) == "stable_guard") {
        guard_call = index;
      } else if (lookup.symbol(call->function) == "volatile_key") {
        key_call = index;
      }
    } else if (std::holds_alternative<OpenReadCursorInstruction>(instruction)) {
      open = index;
    } else if (std::holds_alternative<SeekRowIdInstruction>(instruction)) {
      seek = index;
    }
  }
  ASSERT_TRUE(guard_call.has_value());
  ASSERT_TRUE(open.has_value());
  ASSERT_TRUE(key_call.has_value());
  ASSERT_TRUE(seek.has_value());
  EXPECT_LT(*guard_call, *open);
  EXPECT_LT(*open, *key_call);
  EXPECT_LT(*key_call, *seek);
}

TEST(ReadLowering, MarksTableDependentEmptyPlansButNotConstantRowsAsSnapshotRequired) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const BytecodeProgram constant = LowerOrThrow("SELECT 1", catalog);
  const BytecodeProgram empty = LowerOrThrow("SELECT name FROM items WHERE 0", catalog);

  EXPECT_FALSE(constant.requires_database_snapshot());
  EXPECT_TRUE(empty.requires_database_snapshot());
  EXPECT_EQ(1U, empty.cursors().size());
}

TEST(ReadLowering, ExecutesScansLookupsLimitsAndRealAffinity) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 73}));

  const BytecodeProgram scan = LowerOrThrow("SELECT id, name, score FROM items", catalog);
  const auto rows = ExecuteRows(scan, *pager_database, catalog->version().generation);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ("alpha", TextBytes(rows[0][1]));
  EXPECT_EQ(1.5, rows[0][2].real_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(3.0, rows[1][2].real_value());
  EXPECT_EQ(SqlValueType::Null, rows[2][2].type());

  const BytecodeProgram lookup = LowerOrThrow("SELECT name FROM items WHERE rowid=2", catalog);
  const auto lookup_rows = ExecuteRows(lookup, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, lookup_rows.size());
  EXPECT_EQ("beta", TextBytes(lookup_rows[0][0]));

  const BytecodeProgram limited =
      LowerOrThrow("SELECT name FROM items LIMIT ?1 OFFSET ?2", catalog);
  Vm limited_vm = TakeValue(Vm::Create(limited, VmEnvironment::Core()));
  RequireStatus(limited_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const SqlValue one = SqlValue::Integer(1);
  RequireStatus(limited_vm.Bind(ParameterId{0}, one));
  RequireStatus(limited_vm.Bind(ParameterId{1}, one));
  ASSERT_EQ(VmStep::Row, TakeValue(limited_vm.Step()));
  EXPECT_EQ("beta", TextBytes(limited_vm.row()[0]));
  EXPECT_EQ(VmStep::Done, TakeValue(limited_vm.Step()));

  const BytecodeProgram negative =
      LowerOrThrow("SELECT name FROM items LIMIT -1 OFFSET -2", catalog);
  const auto negative_rows = ExecuteRows(negative, *pager_database, catalog->version().generation);
  ASSERT_EQ(3U, negative_rows.size());
  EXPECT_EQ("alpha", TextBytes(negative_rows[0][0]));

  const BytecodeProgram without_rowid = LowerOrThrow("SELECT a, b, c, payload FROM wr", catalog);
  const auto wr_rows = ExecuteRows(without_rowid, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, wr_rows.size());
  EXPECT_EQ("right", TextBytes(wr_rows[0][0]));
  EXPECT_EQ(2, wr_rows[0][1].integer_value());
  EXPECT_EQ("second", TextBytes(wr_rows[0][2]));
  EXPECT_EQ("left", TextBytes(wr_rows[1][0]));
}

TEST(ReadLowering, LowersAndExecutesIndexRanges) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 97}));

  const BytecodeProgram equality =
      LowerOrThrow("SELECT id, score FROM items WHERE category='category-000a'", catalog);
  ASSERT_EQ(1U, equality.cursors().size());
  const ReadCursorDescriptor& equality_cursor = equality.cursors()[0];
  EXPECT_EQ(CursorStorageKind::Index, equality_cursor.storage);
  const IndexId category_index =
      TakeOptional(catalog->FindIndex("items_category_score"), "missing category index");
  EXPECT_EQ(catalog->index(category_index).root_page.value, equality_cursor.root_page.value());
  EXPECT_EQ(3U, equality_cursor.record_field_count);
  ASSERT_EQ(3U, equality_cursor.fields.size());
  ASSERT_EQ(3U, equality_cursor.index_columns.size());
  const std::vector<InstructionKind> equality_kinds = InstructionKinds(equality);
  EXPECT_NE(std::ranges::find(equality_kinds, InstructionKind::ApplyAffinity),
            equality_kinds.end());
  EXPECT_NE(std::ranges::find(equality_kinds, InstructionKind::SeekIndex), equality_kinds.end());
  EXPECT_NE(std::ranges::find(equality_kinds, InstructionKind::CheckIndexRange),
            equality_kinds.end());

  const auto equality_rows = ExecuteRows(equality, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, equality_rows.size());
  EXPECT_EQ(10, equality_rows[0][0].integer_value());
  EXPECT_EQ(10, equality_rows[0][1].integer_value());

  const BytecodeProgram is_equality =
      LowerOrThrow("SELECT id, score FROM items WHERE category IS 'category-000a'", catalog);
  const auto is_rows = ExecuteRows(is_equality, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, is_rows.size());
  EXPECT_EQ(10, is_rows[0][0].integer_value());

  const BytecodeProgram is_null =
      LowerOrThrow("SELECT id FROM items WHERE category IS NULL", catalog);
  EXPECT_TRUE(ExecuteRows(is_null, *pager_database, catalog->version().generation).empty());

  const BytecodeProgram range = LowerOrThrow(
      "SELECT id, score FROM items "
      "WHERE category>='category-000a' AND category<'category-000e'",
      catalog);
  const auto range_rows = ExecuteRows(range, *pager_database, catalog->version().generation);
  ASSERT_EQ(4U, range_rows.size());
  for (std::size_t index = 0; index < range_rows.size(); ++index) {
    const auto expected = static_cast<std::int64_t>(index) + 10;
    EXPECT_EQ(expected, range_rows[index][0].integer_value());
    EXPECT_EQ(expected, range_rows[index][1].integer_value());
  }

  const BytecodeProgram reordered =
      LowerOrThrow("SELECT id FROM items WHERE score=?2 AND category=?1", catalog);
  std::vector<std::uint32_t> key_parameter_order;
  for (const Instruction& instruction : reordered.instructions()) {
    if (std::holds_alternative<OpenReadCursorInstruction>(instruction)) {
      break;
    }
    if (const auto* parameter = std::get_if<LoadParameterInstruction>(&instruction);
        parameter != nullptr) {
      key_parameter_order.push_back(parameter->parameter.value());
    }
  }
  EXPECT_EQ((std::vector<std::uint32_t>{0, 1}), key_parameter_order);
  const auto reordered_seek = std::ranges::find_if(
      reordered.instructions(),
      [](const Instruction& value) { return std::holds_alternative<SeekIndexInstruction>(value); });
  ASSERT_NE(reordered.instructions().end(), reordered_seek);
  EXPECT_EQ(2U, std::get<SeekIndexInstruction>(*reordered_seek).key_count);

  const BytecodeProgram descending =
      LowerOrThrow("SELECT id, score FROM items WHERE score>=250 AND score<252", catalog);
  const auto seek = std::ranges::find_if(descending.instructions(), [](const Instruction& value) {
    return std::holds_alternative<SeekIndexInstruction>(value);
  });
  ASSERT_NE(descending.instructions().end(), seek);
  EXPECT_EQ(IndexSeekMode::Greater, std::get<SeekIndexInstruction>(*seek).mode);
  const auto end = std::ranges::find_if(descending.instructions(), [](const Instruction& value) {
    return std::holds_alternative<CheckIndexRangeInstruction>(value);
  });
  ASSERT_NE(descending.instructions().end(), end);
  EXPECT_EQ(IndexRangeEndMode::Inclusive, std::get<CheckIndexRangeInstruction>(*end).mode);

  const auto descending_rows =
      ExecuteRows(descending, *pager_database, catalog->version().generation);
  ASSERT_EQ(32U, descending_rows.size());
  EXPECT_EQ(251, descending_rows.front()[1].integer_value());
  EXPECT_EQ(251, descending_rows[15][1].integer_value());
  EXPECT_EQ(250, descending_rows[16][1].integer_value());
  EXPECT_EQ(250, descending_rows.back()[1].integer_value());

  const BytecodeProgram reversed =
      LowerOrThrow("SELECT id, score FROM items WHERE 249<score AND 251>=score", catalog);
  const auto reversed_rows = ExecuteRows(reversed, *pager_database, catalog->version().generation);
  ASSERT_EQ(32U, reversed_rows.size());
  EXPECT_EQ(251, reversed_rows.front()[1].integer_value());
  EXPECT_EQ(250, reversed_rows.back()[1].integer_value());

  const BytecodeProgram affinity = LowerOrThrow("SELECT id FROM items WHERE score='250'", catalog);
  const auto affinity_rows = ExecuteRows(affinity, *pager_database, catalog->version().generation);
  ASSERT_EQ(16U, affinity_rows.size());
  EXPECT_EQ(250, affinity_rows.front()[0].integer_value());

  const BytecodeProgram residual =
      LowerOrThrow("SELECT id FROM items WHERE flag=0 AND id>10", catalog);
  const auto residual_rows = ExecuteRows(residual, *pager_database, catalog->version().generation);
  ASSERT_EQ(2043U, residual_rows.size());
  EXPECT_EQ(12, residual_rows.front()[0].integer_value());
  EXPECT_EQ(4096, residual_rows.back()[0].integer_value());

  const BytecodeProgram limited =
      LowerOrThrow("SELECT id FROM items WHERE flag=0 LIMIT 2 OFFSET 1", catalog);
  const auto limited_rows = ExecuteRows(limited, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, limited_rows.size());
  EXPECT_EQ(4, limited_rows[0][0].integer_value());
  EXPECT_EQ(6, limited_rows[1][0].integer_value());

  const BytecodeProgram hidden_rowid =
      LowerOrThrow("SELECT rowid FROM items WHERE flag=0 LIMIT 2", catalog);
  const auto hidden_rowid_rows =
      ExecuteRows(hidden_rowid, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, hidden_rowid_rows.size());
  EXPECT_EQ(2, hidden_rowid_rows[0][0].integer_value());
  EXPECT_EQ(4, hidden_rowid_rows[1][0].integer_value());

  const BytecodeProgram full = LowerOrThrow("SELECT id, score FROM items LIMIT 3", catalog);
  const auto full_rows = ExecuteRows(full, *pager_database, catalog->version().generation);
  ASSERT_EQ(3U, full_rows.size());
  EXPECT_EQ(255, full_rows[0][0].integer_value());
  EXPECT_EQ(255, full_rows[0][1].integer_value());
  EXPECT_EQ(511, full_rows[1][0].integer_value());
  EXPECT_EQ(767, full_rows[2][0].integer_value());

  const BytecodeProgram nullable = LowerOrThrow("SELECT id FROM items WHERE category=?1", catalog);
  Vm null_vm = TakeValue(Vm::Create(nullable, VmEnvironment::Core()));
  RequireStatus(null_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  RequireStatus(null_vm.Bind(ParameterId{0}, SqlValue{}));
  EXPECT_EQ(VmStep::Done, TakeValue(null_vm.Step()));

  const BytecodeProgram missing =
      LowerOrThrow("SELECT id FROM items WHERE category='missing'", catalog);
  EXPECT_TRUE(ExecuteRows(missing, *pager_database, catalog->version().generation).empty());

  const BytecodeProgram noncovering =
      LowerOrThrow("SELECT payload FROM items WHERE category='category-000a'", catalog);
  ASSERT_EQ(2U, noncovering.cursors().size());
  EXPECT_EQ(CursorStorageKind::Index, noncovering.cursors()[0].storage);
  EXPECT_EQ(CursorStorageKind::RowIdTable, noncovering.cursors()[1].storage);
  const std::vector<InstructionKind> noncovering_kinds = InstructionKinds(noncovering);
  EXPECT_EQ(2U, static_cast<std::size_t>(
                    std::ranges::count(noncovering_kinds, InstructionKind::OpenRead)));
  EXPECT_NE(std::ranges::find(noncovering_kinds, InstructionKind::ReadField),
            noncovering_kinds.end());
  EXPECT_NE(std::ranges::find(noncovering_kinds, InstructionKind::SeekTableRowId),
            noncovering_kinds.end());
  const auto noncovering_rows =
      ExecuteRows(noncovering, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, noncovering_rows.size());
  EXPECT_EQ(128U, BlobBytes(noncovering_rows[0][0]).size());

  const BytecodeProgram noncovering_range = LowerOrThrow(
      "SELECT payload FROM items "
      "WHERE category>='category-000a' AND category<'category-000e'",
      catalog);
  const auto noncovering_range_rows =
      ExecuteRows(noncovering_range, *pager_database, catalog->version().generation);
  ASSERT_EQ(4U, noncovering_range_rows.size());
  for (const auto& row : noncovering_range_rows) {
    EXPECT_EQ(128U, BlobBytes(row[0]).size());
  }

  const BytecodeProgram upper_only =
      LowerOrThrow("SELECT payload FROM items WHERE category<'category-0003'", catalog);
  EXPECT_EQ(2U, ExecuteRows(upper_only, *pager_database, catalog->version().generation).size());

  const BytecodeProgram descending_noncovering =
      LowerOrThrow("SELECT payload FROM items WHERE score>=250", catalog);
  EXPECT_EQ(
      96U,
      ExecuteRows(descending_noncovering, *pager_database, catalog->version().generation).size());

  const BytecodeProgram noncovering_residual = LowerOrThrow(
      "SELECT payload FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' AND flag=0",
      catalog);
  EXPECT_EQ(
      2U, ExecuteRows(noncovering_residual, *pager_database, catalog->version().generation).size());

  const BytecodeProgram noncovering_limit = LowerOrThrow(
      "SELECT payload FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' LIMIT 2 OFFSET 1",
      catalog);
  EXPECT_EQ(2U,
            ExecuteRows(noncovering_limit, *pager_database, catalog->version().generation).size());

  const BytecodeProgram unselective_noncovering =
      LowerOrThrow("SELECT payload FROM items WHERE flag=0", catalog);
  ASSERT_EQ(1U, unselective_noncovering.cursors().size());
  EXPECT_EQ(CursorStorageKind::RowIdTable, unselective_noncovering.cursors()[0].storage);

  const CustomEnvironment custom;
  callback_count = 0;
  const BytecodeProgram ordered_keys = LowerOrThrow(
      "SELECT id, score FROM items "
      "WHERE score>=volatile_counter() AND score<volatile_counter()",
      catalog, custom.Binder());
  const auto ordered_rows =
      ExecuteRows(ordered_keys, *pager_database, catalog->version().generation, custom.Vm());
  EXPECT_EQ(2U, callback_count);
  EXPECT_TRUE(ordered_rows.empty());

  callback_count = 0;
  const BytecodeProgram reversed_keys = LowerOrThrow(
      "SELECT id, score FROM items "
      "WHERE score>=volatile_counter() AND score<volatile_counter() ORDER BY score ASC",
      catalog, custom.Binder());
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  const auto reversed_key_rows = ExecuteRows(
      reversed_keys, *pager_database, catalog->version().generation, custom.Vm(), &temporary);
  EXPECT_EQ(2U, callback_count);
  ASSERT_EQ(16U, reversed_key_rows.size());
  for (const auto& row : reversed_key_rows) {
    EXPECT_EQ(1, row[1].integer_value());
  }

  callback_count = 0;
  const BytecodeProgram zero_limit = LowerOrThrow(
      "SELECT id FROM items WHERE score=volatile_counter() LIMIT 0", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero_limit, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram rejected_guard = LowerOrThrow(
      "SELECT id FROM items "
      "WHERE stable_guard(1)=0 AND score=volatile_counter()",
      catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(rejected_guard, *pager_database, catalog->version().generation, custom.Vm())
          .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST(ReadLowering, PreservesLazyExpressionsAndNoFromEffects) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 79}));
  const CustomEnvironment custom;

  callback_count = 0;
  const BytecodeProgram guarded =
      LowerOrThrow("SELECT 1 WHERE volatile_counter() AND 0", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(guarded, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram lazy = LowerOrThrow(
      "SELECT 0 AND failing(), coalesce('ok', failing()), "
      "iif(0, failing(), 'chosen')",
      catalog, custom.Binder());
  const auto rows = ExecuteRows(lazy, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ("ok", TextBytes(rows[0][1]));
  EXPECT_EQ("chosen", TextBytes(rows[0][2]));
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram zero_limit =
      LowerOrThrow("SELECT 1 LIMIT 0 OFFSET failing()", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero_limit, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);

  const BytecodeProgram barrier = LowerOrThrow("SELECT +0 AND failing()", catalog, custom.Binder());
  Vm barrier_vm = TakeValue(Vm::Create(barrier, custom.Vm()));
  RequireStatus(barrier_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto failed = barrier_vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram high_bit_hex =
      LowerOrThrow("SELECT 0xffffffffffffffff OR failing()", catalog, custom.Binder());
  Vm high_bit_hex_vm = TakeValue(Vm::Create(high_bit_hex, custom.Vm()));
  RequireStatus(high_bit_hex_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto high_bit_hex_failed = high_bit_hex_vm.Step();
  ASSERT_FALSE(high_bit_hex_failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, high_bit_hex_failed.error().code());
  EXPECT_EQ(1U, callback_count);
}

TEST(ReadLowering, ReportsStrictLimitTypeMismatchBeforeRowWork) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 83}));

  const BytecodeProgram program =
      LowerOrThrow("SELECT name FROM items LIMIT 'not-an-integer'", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto stepped = vm.Step();
  ASSERT_FALSE(stepped.has_value());
  EXPECT_EQ(ErrorCode::TypeMismatch, stepped.error().code());
  EXPECT_EQ("datatype mismatch", stepped.error().message());
}

TEST(ReadLowering, SubstitutesAlterDefaultsOnlyForPhysicallyMissingFields) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, AlterDefaultsFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 89}));

  const BytecodeProgram program = LowerOrThrow(
      "SELECT id, existing, text_default, real_default, null_default, "
      "blob_default, negative_default FROM altered",
      catalog);
  ASSERT_EQ(1U, program.cursors().size());
  const ReadCursorDescriptor& descriptor = program.cursors()[0];
  ASSERT_EQ(7U, descriptor.fields.size());
  EXPECT_EQ(MissingFieldValueKind::Constant, descriptor.fields[2].missing_value_kind);
  EXPECT_EQ(MissingFieldValueKind::Constant, descriptor.fields[3].missing_value_kind);
  EXPECT_EQ(MissingFieldValueKind::Constant, descriptor.fields[4].missing_value_kind);
  EXPECT_EQ(MissingFieldValueKind::Constant, descriptor.fields[5].missing_value_kind);
  EXPECT_EQ(MissingFieldValueKind::Constant, descriptor.fields[6].missing_value_kind);

  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ("old", TextBytes(rows[0][1]));
  EXPECT_EQ("legacy", TextBytes(rows[0][2]));
  EXPECT_EQ(7.0, rows[0][3].real_value());
  EXPECT_EQ(SqlValueType::Null, rows[0][4].type());
  const ByteView blob = BlobBytes(rows[0][5]);
  ASSERT_EQ(2U, blob.size());
  EXPECT_EQ(std::byte{0x01}, blob[0]);
  EXPECT_EQ(std::byte{0x02}, blob[1]);
  EXPECT_EQ(-5, rows[0][6].integer_value());

  EXPECT_EQ(2, rows[1][0].integer_value());
  for (std::size_t index = 2; index < rows[1].size(); ++index) {
    EXPECT_EQ(SqlValueType::Null, rows[1][index].type()) << index;
  }

  const BytecodeProgram without_rowid =
      LowerOrThrow("SELECT key, existing, added FROM wr", catalog);
  const auto wr_rows = ExecuteRows(without_rowid, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, wr_rows.size());
  EXPECT_EQ("new", TextBytes(wr_rows[0][0]));
  EXPECT_EQ(SqlValueType::Null, wr_rows[0][2].type());
  EXPECT_EQ("old", TextBytes(wr_rows[1][0]));
  EXPECT_EQ("wr-default", TextBytes(wr_rows[1][2]));
}

TEST_F(ReadLoweringAggregateIntegration, KeepsSharedValuesScratchPrivateAcrossOrderedAliases) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view values;
    std::array<std::int64_t, 3> expected;
  };
  for (const Case& test : {
           Case{"VALUES(deterministic_trace(7)),(8)", {2, 1, 3}},
           Case{"VALUES(1+6),(8)", {2, 1, 3}},
           Case{"VALUES(-(1+6)),(8)", {-7, -7, -7}},
           Case{"VALUES(7 IN (7,8)),(8)", {1, 1, 1}},
           Case{"VALUES(7 IN (7,8,9)),(8)", {1, 1, 1}},
           Case{"VALUES(iif(0,deterministic_failing(),7)),(8)", {2, 1, 3}},
           Case{"VALUES(deterministic_trace(7))", {2, 1, 3}},
       }) {
    SCOPED_TRACE(test.values);
    const std::string sql = "SELECT (" + std::string{test.values} +
                            " UNION ALL SELECT items.id ORDER BY 1) AS v FROM items WHERE v";
    const auto rows = Execute(sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(test.expected.size(), rows.size());
    for (std::size_t index = 0; index < test.expected.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.expected[index]);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, AccountsForPrivateExpressionRegisterGrowthAtItsLimit) {
  const CustomEnvironment environment;
  const auto plan = OptimizeOrThrow(
      "SELECT (VALUES(deterministic_trace(7)),(8) "
      "UNION ALL SELECT items.id ORDER BY 1) AS v FROM items WHERE v",
      catalog(), environment.Binder());
  const auto baseline = LowerPlan(plan);
  ASSERT_TRUE(baseline.has_value());
  ASSERT_GT(baseline->register_count(), 0U);
  ProgramLimits limits;
  limits.maximum_registers = baseline->register_count();
  EXPECT_TRUE(LowerPlan(plan, limits).has_value());
  --limits.maximum_registers;
  const auto rejected = LowerPlan(plan, limits);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, rejected.error().code);
  const auto* cause = rejected.error().program_error();
  ASSERT_NE(nullptr, cause);
  EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, cause->code);
}

TEST(PlanLowering, BoundsPrivateGlobalAggregateRangeExpressionHomes) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT (SELECT min(id) FROM Items WHERE id>?1 AND id<?2)",
           "SELECT (SELECT max(id) FROM Items WHERE id>?1 AND id<?2)",
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    const auto baseline = LowerPlan(plan);
    ASSERT_TRUE(baseline.has_value());
    ASSERT_GT(baseline->register_count(), 0U);
    ProgramLimits limits;
    limits.maximum_registers = baseline->register_count();
    EXPECT_TRUE(LowerPlan(plan, limits).has_value());
    --limits.maximum_registers;
    const auto rejected = LowerPlan(plan, limits);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, rejected.error().code);
    const auto* cause = rejected.error().program_error();
    ASSERT_NE(nullptr, cause);
    EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, cause->code);
  }
}

TEST_F(ReadLoweringAggregateIntegration, DoesNotCacheVolatileCapturedQueryBodies) {
  const CustomEnvironment custom;
  const auto rows = Execute("SELECT o.id,(SELECT o.id+volatile_counter()) FROM Items o",
                            custom.Binder(), custom.Vm());
  ASSERT_GT(rows.size(), 1U);
  EXPECT_EQ(rows.size(), callback_count);
  for (std::size_t index = 0; index < rows.size(); ++index) {
    ASSERT_EQ(2U, rows[index].size());
    ASSERT_TRUE(rows[index][0].integer_value().has_value());
    EXPECT_EQ(*rows[index][0].integer_value() + static_cast<std::int64_t>(index) + 1,
              rows[index][1].integer_value());
  }
}

TEST(PlanLowering, NonCoveringMultiColumnIndexCursorRegistersSingleRowIdField) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 1, .generation = 1},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE items(id INTEGER PRIMARY KEY, a INT, b INT, payload TEXT)"));
  input.definitions.push_back(ParseTree("CREATE INDEX idx_ab ON items(a, b)"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true},
              CatalogColumnInput{.name = "a", .declared_type = "INT"},
              CatalogColumnInput{.name = "b", .declared_type = "INT"},
              CatalogColumnInput{.name = "payload", .declared_type = "TEXT"},
          },
      .rowid_alias = ColumnId{0},
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "idx_ab",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .key_term_count = 2U,
      .terms =
          {
              CatalogIndexTerm{.target = ColumnId{1}, .collation_name = "BINARY"},
              CatalogIndexTerm{.target = ColumnId{2}, .collation_name = "BINARY"},
              CatalogIndexTerm{.target = RowIdIndexTerm{}, .collation_name = "BINARY"},
          },
  });
  auto catalog = CatalogSnapshot::Create(std::move(input));
  ASSERT_TRUE(catalog.has_value());
  const PhysicalPlan plan =
      OptimizeOrThrow("SELECT payload FROM items WHERE a = 1 AND b = 2", *catalog);
  const auto program = LowerPlan(plan);
  ASSERT_TRUE(program.has_value());
  bool found_index_cursor = false;
  for (const ReadCursorDescriptor& cursor : program->cursors()) {
    if (cursor.storage == CursorStorageKind::Index) {
      found_index_cursor = true;
      ASSERT_EQ(1U, cursor.fields.size());
      EXPECT_EQ(CursorFieldSourceKind::RecordField, cursor.fields[0].kind);
      EXPECT_EQ(2U, cursor.fields[0].record_field);
    }
  }
  EXPECT_TRUE(found_index_cursor);
}

TEST(PlanLowering, SelectsHashGroupModeWhenEligibleAndFallsBackOtherwise) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  // Eligible expression, multi-column, NOCASE, RTRIM, and FILTER queries lower to HashGroup
  // without any sorter.
  for (const std::string_view sql : {
           "SELECT name, count(*), sum(id) FROM items GROUP BY name",
           "SELECT name COLLATE NOCASE, count(*) FROM items GROUP BY name COLLATE NOCASE",
           "SELECT name COLLATE RTRIM, sum(id) FROM items GROUP BY name COLLATE RTRIM",
           "SELECT (id % 3), name, count(*) FILTER (WHERE id > 1) FROM items "
           "GROUP BY (id % 3), name",
       }) {
    SCOPED_TRACE(sql);
    const BytecodeProgram prog = LowerOrThrow(sql, catalog);
    EXPECT_EQ(1U, prog.hash_groups().size());
    EXPECT_TRUE(prog.sorters().empty());
  }

  // Non-streaming outer ORDER BY + LIMIT forces full group materialization, so HashGroup stays
  // enabled (alongside the outer ordering capability).
  const BytecodeProgram ordered_limit = LowerOrThrow(
      "SELECT name, sum(id) FROM items GROUP BY name ORDER BY sum(id) DESC LIMIT 1", catalog);
  EXPECT_EQ(1U, ordered_limit.hash_groups().size());

  // Ineligible queries cleanly fall back to SortedGroup (DISTINCT, ORDER BY inside agg,
  // bare-column MIN/MAX representative controller, LIMIT without outer ORDER BY, EXISTS/scalar).
  for (const std::string_view sql : {
           "SELECT name, count(DISTINCT id) FROM items GROUP BY name",
           "SELECT name, group_concat(id ORDER BY id) FROM items GROUP BY name",
           "SELECT name, id, min(id) FROM items GROUP BY name",
           "SELECT name, sum(id) FROM items GROUP BY name LIMIT 1",
           "SELECT name, sum(id) FROM items GROUP BY name ORDER BY name LIMIT 1",
           "SELECT EXISTS(SELECT name, sum(id) FROM items GROUP BY name)",
       }) {
    SCOPED_TRACE(sql);
    const BytecodeProgram prog = LowerOrThrow(sql, catalog);
    EXPECT_TRUE(prog.hash_groups().empty());
    EXPECT_FALSE(prog.sorters().empty());
  }
}

TEST(PlanLowering, SelectsHashJoinModeWhenEligibleAndFallsBackOtherwise) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const OptimizerOptions auto_opts{.allow_file_backed_automatic_indexes = true};

  // Eligible forward built-in collation joins (BINARY, NOCASE, RTRIM, LEFT JOIN, IS) -> HashJoin.
  for (const std::string_view sql : {
           "SELECT a.id, b.id FROM items a JOIN items b ON b.name = a.name",
           "SELECT a.id, b.id FROM items a LEFT JOIN items b ON b.name = a.name COLLATE NOCASE",
           "SELECT a.id, b.id FROM items a JOIN items b ON b.name = a.name COLLATE RTRIM",
           "SELECT a.id, b.id FROM items a JOIN items b ON b.name IS a.name",
       }) {
    SCOPED_TRACE(sql);
    const BytecodeProgram prog = LowerOrThrow(sql, catalog, BindEnvironment::Core(), auto_opts);
    EXPECT_EQ(1U, prog.hash_joins().size());
    EXPECT_TRUE(prog.relations().empty());
  }

  // Reverse automatic scan (PRAGMA reverse_unordered_selects) falls back to Lookup relation.
  const BytecodeProgram reversed =
      LowerOrThrow("SELECT a.id, b.id FROM items a JOIN items b ON b.name = a.name", catalog,
                   BindEnvironment::Core(),
                   OptimizerOptions{
                       .allow_file_backed_automatic_indexes = true,
                       .reverse_unordered_selects = true,
                   });
  EXPECT_TRUE(reversed.hash_joins().empty());
  EXPECT_EQ(1U, reversed.relations().size());
  EXPECT_EQ(RelationPurpose::Lookup, reversed.relation(RelationId{0}).relation_purpose);
}

TEST(PlanLowering, LowerPlanSharedMatchesLowerPlan) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT name, score FROM items WHERE id = 2",
           "SELECT a.id, b.name FROM items a JOIN items b ON b.id = a.id ORDER BY a.id DESC LIMIT "
           "2",
           "SELECT name, count(*), sum(score) FROM items GROUP BY name HAVING count(*) > 0",
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    const auto by_value = LowerPlan(plan);
    ASSERT_TRUE(by_value.has_value()) << by_value.error().detail;
    const auto by_shared = LowerPlanShared(plan);
    ASSERT_TRUE(by_shared.has_value()) << by_shared.error().detail;
    ASSERT_NE(nullptr, *by_shared);
    EXPECT_EQ(by_value->instructions().size(), (*by_shared)->instructions().size());
    EXPECT_EQ(by_value->cursors().size(), (*by_shared)->cursors().size());
    EXPECT_EQ(by_value->constants().size(), (*by_shared)->constants().size());
    EXPECT_EQ(by_value->symbols().size(), (*by_shared)->symbols().size());
    EXPECT_EQ(by_value->result_columns().size(), (*by_shared)->result_columns().size());
    EXPECT_EQ(by_value->verification_metrics(), (*by_shared)->verification_metrics());
  }
}

TEST(PlanLowering, LowerPlanSharedReusingReusesExclusiveProgramsAndResetsMetadata) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  RecycledProgramStorage pool;
  EXPECT_TRUE(pool.empty());

  const BytecodeProgram* first_addr = nullptr;
  for (int pass = 0; pass < 2; ++pass) {
    for (const std::string_view sql : {
             "SELECT name, score FROM items WHERE id = 2",
             "SELECT a.id, b.name, c.score FROM items a JOIN items b ON b.id = a.id "
             "JOIN items c ON c.id = b.id ORDER BY a.id DESC LIMIT 2",
             "SELECT name, count(*), sum(score) FROM items GROUP BY name HAVING count(*) > 0",
         }) {
      SCOPED_TRACE(sql);
      const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
      const auto fresh = LowerPlanShared(plan);
      ASSERT_TRUE(fresh.has_value()) << fresh.error().detail;

      auto reused = LowerPlanSharedReusing(pool, plan);
      ASSERT_TRUE(reused.has_value()) << reused.error().detail;
      ASSERT_NE(nullptr, *reused);
      if (first_addr == nullptr) {
        first_addr = reused->get();
      } else {
        EXPECT_EQ(first_addr, reused->get());
      }
      EXPECT_EQ((*fresh)->instructions().size(), (*reused)->instructions().size());
      EXPECT_EQ((*fresh)->cursors().size(), (*reused)->cursors().size());
      EXPECT_EQ((*fresh)->result_columns().size(), (*reused)->result_columns().size());
      EXPECT_EQ((*fresh)->verification_metrics().analysis_words,
                (*reused)->verification_metrics().analysis_words);
      EXPECT_EQ((*fresh)->verification_metrics().processed_edge_words,
                (*reused)->verification_metrics().processed_edge_words);
      EXPECT_EQ((*fresh)->verification_metrics().reachable_instruction_count,
                (*reused)->verification_metrics().reachable_instruction_count);
      EXPECT_EQ((*fresh)->verification_metrics().maximum_subroutine_depth,
                (*reused)->verification_metrics().maximum_subroutine_depth);
      EXPECT_GE((*reused)->verification_metrics().owned_bytes,
                (*fresh)->verification_metrics().owned_bytes);

      pool.TryRecycle(*reused);
      EXPECT_EQ(nullptr, *reused);
      EXPECT_FALSE(pool.empty());
    }
  }

  // Shared programs (use_count > 1) must NOT be reclaimed into the pool.
  const PhysicalPlan plan = OptimizeOrThrow("SELECT name FROM items WHERE id = 1", catalog);
  auto prog = LowerPlanSharedReusing(pool, plan);
  ASSERT_TRUE(prog.has_value());
  EXPECT_TRUE(pool.empty());
  const std::shared_ptr<BytecodeProgram> alias = *prog;
  pool.TryRecycle(*prog);
  EXPECT_TRUE(pool.empty());
  EXPECT_NE(nullptr, *prog);

  // Once exclusively owned again, recycling succeeds; Reset() clears the slot.
  std::shared_ptr<BytecodeProgram> exclusive = std::move(*prog);
  prog->reset();
  // Drop alias by scoping a fresh copy check: alias still holds 1 ref, so test with a fresh one.
  auto sole = LowerPlanShared(plan);
  ASSERT_TRUE(sole.has_value());
  pool.TryRecycle(*sole);
  EXPECT_FALSE(pool.empty());

  // Moving RecycledProgramStorage must zero moved-from slot counters and transfer ownership.
  RecycledProgramStorage moved_pool = std::move(pool);
  EXPECT_TRUE(pool.empty());
  EXPECT_FALSE(moved_pool.empty());

  // Tight maximum_owned_bytes after recycling a larger GROUP BY/ORDER BY program must shrink
  // unused auxiliary vector capacities and succeed identically to fresh LowerPlanShared.
  const PhysicalPlan big_plan = OptimizeOrThrow(
      "SELECT name, count(*), sum(score) FROM items GROUP BY name HAVING count(*) > 0", catalog);
  auto big_prog = LowerPlanSharedReusing(moved_pool, big_plan);
  ASSERT_TRUE(big_prog.has_value());
  moved_pool.TryRecycle(*big_prog);

  const PhysicalPlan small_plan = OptimizeOrThrow("SELECT name FROM items WHERE id = 1", catalog);
  const auto fresh_small = LowerPlanShared(small_plan);
  ASSERT_TRUE(fresh_small.has_value());
  ProgramLimits tight{};
  tight.maximum_owned_bytes = (*fresh_small)->verification_metrics().owned_bytes;
  const auto tight_fresh = LowerPlanShared(small_plan, tight);
  ASSERT_TRUE(tight_fresh.has_value());
  auto tight_reused = LowerPlanSharedReusing(moved_pool, small_plan, tight);
  ASSERT_TRUE(tight_reused.has_value()) << tight_reused.error().detail;
  EXPECT_LE((*tight_reused)->verification_metrics().owned_bytes, tight.maximum_owned_bytes);

  moved_pool.Reset();
  EXPECT_TRUE(moved_pool.empty());
  (void)alias;
  (void)exclusive;
}

TEST_F(ReadLoweringAggregateIntegration,
       Stage4LeafComparisonBranchFastPathAndGroupedAggregateReuse) {
  // Exercises EmitConditionalBranch leaf-comparison fast path across column, literal, parameter,
  // aggregate, representative-column, NULL, and non-leaf comparisons, plus CTE + GROUP BY + HAVING
  // lowering with RecycledProgramStorage reuse across distinct query shapes.
  const auto p3_rows = Execute(
      "WITH sub AS (SELECT Id, Score FROM Items WHERE Id >= ?1) "
      "SELECT Id, SUM(Score), COUNT(*) FROM sub GROUP BY Id HAVING COUNT(*) > 0 ORDER BY Id",
      BindEnvironment::Core(), VmEnvironment::Core(), std::array{SqlValue::Integer(1)});
  ASSERT_FALSE(p3_rows.empty());
  for (const auto& row : p3_rows) {
    ASSERT_EQ(3U, row.size());
    EXPECT_GT(row[2].integer_value().value_or(0), 0);
  }

  // Leaf comparisons with NULL and IS / IS NOT / != / < / > vs compound expression fallback.
  const auto null_eq = Execute("SELECT Id FROM Items WHERE Score = NULL ORDER BY Id");
  EXPECT_TRUE(null_eq.empty());
  const auto non_null_is =
      Execute("SELECT Id FROM Items WHERE Score IS NOT NULL AND Id + 0 >= 1 ORDER BY Id");
  const auto leaf_eq =
      Execute("SELECT Id FROM Items WHERE Score IS NOT NULL AND Id >= 1 ORDER BY Id");
  ASSERT_EQ(leaf_eq.size(), non_null_is.size());
  for (std::size_t i = 0U; i < leaf_eq.size(); ++i) {
    EXPECT_EQ(leaf_eq[i][0].integer_value(), non_null_is[i][0].integer_value());
  }

  // Many grouped expressions (> 8 expressions) exercising 32-slot inline
  // grouped_key_expression_registers and inline ReadRepresentativeVectors with pool reuse.
  const CatalogSnapshotPtr catalog = TestCatalog();
  RecycledProgramStorage pool;
  for (const std::string_view sql : {
           std::string_view{"SELECT name FROM items WHERE id = ?1"},
           std::string_view{"WITH s AS (SELECT id, name, score FROM items WHERE id >= ?1) "
                            "SELECT id, name, SUM(score), COUNT(*), MIN(score), MAX(score) "
                            "FROM s GROUP BY id, name HAVING COUNT(*) > 0 AND SUM(score) >= 0"},
           std::string_view{"SELECT name FROM items WHERE id = ?1"},
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    auto shared = LowerPlanSharedReusing(pool, plan);
    ASSERT_TRUE(shared.has_value()) << shared.error().detail;
    EXPECT_FALSE((*shared)->instructions().empty());
    pool.TryRecycle(*shared);
  }
}

TEST_F(ReadLoweringAggregateIntegration, KnownPositiveLiteralLimitFastPathAndBoundaries) {
  // Compile-time positive integer LIMIT without OFFSET/limit_input/non-Client destination elides
  // negative_limit_register and pre-loop <= 0 checks across all read emission paths.
  const CatalogSnapshotPtr catalog = TestCatalog();
  struct Pair {
    std::string_view literal_sql;
    std::string_view param_sql;
  };
  const std::array pairs{
      Pair{.literal_sql = "SELECT id FROM items LIMIT 2",
           .param_sql = "SELECT id FROM items LIMIT ?1"},
      Pair{.literal_sql = "SELECT id FROM items ORDER BY score DESC LIMIT 2",
           .param_sql = "SELECT id FROM items ORDER BY score DESC LIMIT ?1"},
      Pair{.literal_sql = "SELECT id, SUM(score) FROM items GROUP BY id LIMIT 2",
           .param_sql = "SELECT id, SUM(score) FROM items GROUP BY id LIMIT ?1"},
      Pair{.literal_sql = "SELECT DISTINCT score FROM items LIMIT 2",
           .param_sql = "SELECT DISTINCT score FROM items LIMIT ?1"},
      Pair{.literal_sql = "SELECT a.id FROM items a JOIN items b ON a.id = b.id LIMIT 2",
           .param_sql = "SELECT a.id FROM items a JOIN items b ON a.id = b.id LIMIT ?1"},
      Pair{.literal_sql = "SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT 2",
           .param_sql = "SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT ?1"},
  };
  for (const Pair& p : pairs) {
    SCOPED_TRACE(p.literal_sql);
    const BytecodeProgram lit_prog = LowerOrThrow(p.literal_sql, catalog);
    const BytecodeProgram par_prog = LowerOrThrow(p.param_sql, catalog);
    EXPECT_LT(lit_prog.instructions().size(), par_prog.instructions().size());
    EXPECT_LT(lit_prog.register_count(), par_prog.register_count());

    const auto lit_rows = Execute(p.literal_sql);
    const auto par_rows = Execute(p.param_sql, BindEnvironment::Core(), VmEnvironment::Core(),
                                  std::array{SqlValue::Integer(2)});
    ASSERT_EQ(lit_rows.size(), par_rows.size());
    EXPECT_EQ(2U, lit_rows.size());
    for (std::size_t i = 0U; i < lit_rows.size(); ++i) {
      EXPECT_EQ(lit_rows[i][0].integer_value(), par_rows[i][0].integer_value());
    }
  }

  // Boundary fallbacks: 0, negative, OFFSET, INT64_MAX, non-integer/overflow, and non-Client
  // nested.
  EXPECT_TRUE(Execute("SELECT id FROM items LIMIT 0").empty());
  EXPECT_EQ(3U, Execute("SELECT id FROM items LIMIT -1").size());
  EXPECT_EQ(2U, Execute("SELECT id FROM items ORDER BY id LIMIT 2 OFFSET 1").size());
  EXPECT_EQ(3U, Execute("SELECT id FROM items LIMIT 9223372036854775807").size());
  NativeVfs local_vfs;
  std::unique_ptr<BtreeDatabase> local_db =
      TakeValue(BtreeDatabase::Open(local_vfs, FixturePath().string()));
  RequireStatus(local_db->pager().BeginRead());
  const CatalogSnapshotPtr local_catalog =
      TakeValue(LoadCatalog(*local_db, CatalogLoadOptions{.generation = 84}));
  for (const std::string_view bad_limit : {
           std::string_view{"SELECT id FROM items LIMIT 9223372036854775808"},
           std::string_view{"SELECT id FROM items LIMIT 1.5"},
       }) {
    SCOPED_TRACE(bad_limit);
    const BytecodeProgram prog = LowerOrThrow(bad_limit, local_catalog);
    Vm vm = TakeValue(Vm::Create(prog, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*local_db, local_catalog->version().generation}));
    const auto stepped = vm.Step();
    ASSERT_FALSE(stepped.has_value());
    EXPECT_EQ(ErrorCode::TypeMismatch, stepped.error().code());
  }
  EXPECT_EQ(3U, Execute("SELECT (SELECT id FROM items ORDER BY id LIMIT 1) FROM items").size());
  EXPECT_EQ(2U,
            Execute("SELECT id FROM items WHERE id IN (SELECT id FROM items ORDER BY id LIMIT 2)")
                .size());
  EXPECT_EQ(
      2U, Execute("SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT 2 OFFSET 1")
              .size());
  EXPECT_TRUE(
      Execute("SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT 0").empty());
  EXPECT_EQ(
      6U,
      Execute("SELECT id FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT -1").size());
  EXPECT_TRUE(Execute("SELECT id FROM items LIMIT ?1", BindEnvironment::Core(),
                      VmEnvironment::Core(), std::array{SqlValue::Integer(0)})
                  .empty());
  EXPECT_EQ(3U, Execute("SELECT id FROM items LIMIT ?1", BindEnvironment::Core(),
                        VmEnvironment::Core(), std::array{SqlValue::Integer(-1)})
                    .size());
}

TEST_F(ReadLoweringAggregateIntegration,
       TrustedInternalReleaseMatchesCanonicalSummaryAndExecution) {
  const CatalogSnapshotPtr catalog = this->catalog();
  RecycledProgramStorage pool;
  const std::array queries{
      std::string_view{"SELECT name FROM items WHERE id = 1"},
      std::string_view{"SELECT id, score FROM items WHERE id >= 2 ORDER BY id"},
      std::string_view{"SELECT id, score FROM items"},
      std::string_view{"SELECT a.id, b.name FROM items a JOIN items b ON a.id = b.id "
                       "ORDER BY a.score DESC LIMIT 2"},
      std::string_view{"WITH sub AS (SELECT id, score FROM items WHERE id >= 1) "
                       "SELECT id, SUM(score), COUNT(*) FROM sub GROUP BY id HAVING COUNT(*) > 0"},
      std::string_view{"SELECT abs(score) FROM items WHERE name = 'alpha-long-constant'"},
      std::string_view{"SELECT length(CURRENT_TIMESTAMP), name FROM items WHERE id = 1"},
      std::string_view{"SELECT DISTINCT score FROM items LIMIT 2"},
      std::string_view{"SELECT id FROM items UNION SELECT id FROM items ORDER BY 1 LIMIT 2"},
      std::string_view{"SELECT (SELECT id FROM items ORDER BY id LIMIT 1) FROM items"},
  };
  for (const std::string_view sql : queries) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    auto full = LowerPlanShared(plan);
    ASSERT_TRUE(full.has_value()) << full.error().detail;
    auto trusted =
        LowerPlanSharedReusing(pool, plan, {}, ProgramVerificationMode::TrustedInternalRelease);
    ASSERT_TRUE(trusted.has_value()) << trusted.error().detail;

    EXPECT_EQ((*full)->execution_summary(), (*trusted)->execution_summary());
    EXPECT_EQ((*full)->requires_database_snapshot(), (*trusted)->requires_database_snapshot());
    EXPECT_EQ((*full)->uses_extra_databases(), (*trusted)->uses_extra_databases());
    EXPECT_EQ((*full)->verification_metrics().reachable_instruction_count,
              (*trusted)->verification_metrics().reachable_instruction_count);
    EXPECT_EQ((*full)->verification_metrics().maximum_subroutine_depth,
              (*trusted)->verification_metrics().maximum_subroutine_depth);

    const auto full_rows = Execute(**full);
    const auto trusted_rows = Execute(**trusted);
    ASSERT_EQ(full_rows.size(), trusted_rows.size());
    for (std::size_t r = 0U; r < full_rows.size(); ++r) {
      ASSERT_EQ(full_rows[r].size(), trusted_rows[r].size());
      for (std::size_t c = 0U; c < full_rows[r].size(); ++c) {
        EXPECT_EQ(full_rows[r][c].type(), trusted_rows[r][c].type());
        EXPECT_EQ(full_rows[r][c].integer_value(), trusted_rows[r][c].integer_value());
        EXPECT_EQ(full_rows[r][c].real_value(), trusted_rows[r][c].real_value());
        EXPECT_EQ(full_rows[r][c].text_value(), trusted_rows[r][c].text_value());
        const auto fb = full_rows[r][c].blob_value();
        const auto tb = trusted_rows[r][c].blob_value();
        EXPECT_EQ(fb.has_value(), tb.has_value());
        if (fb.has_value() && tb.has_value()) {
          EXPECT_TRUE(std::ranges::equal(*fb, *tb));
        }
      }
    }
    pool.TryRecycle(*trusted);
  }
}

TEST(PlanLowering, EmitsLoopFreeEqualSeekForUniqueExactIndexLookups) {
  const CatalogSnapshotPtr nullable_unique = IndexedMutationCatalog(/*name_not_null=*/false);
  const CatalogSnapshotPtr not_null_unique = IndexedMutationCatalog(/*name_not_null=*/true);

  const auto expect_loop_free_equal = [](const BytecodeProgram& program, bool expect_table_lookup) {
    const std::vector<InstructionKind> kinds = InstructionKinds(program);
    EXPECT_EQ((std::vector<IndexSeekMode>{IndexSeekMode::Equal}), IndexSeekModes(program));
    EXPECT_EQ(
        0U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::CheckIndexRange)));
    EXPECT_EQ(0U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::Next)));
    EXPECT_EQ(0U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::Previous)));
    EXPECT_EQ(expect_table_lookup ? 1U : 0U,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::SeekTableRowId)));
  };

  // Covering and non-covering unique equality lookups emit Equal seek with no range check/loop.
  expect_loop_free_equal(LowerOrThrow("SELECT id FROM items WHERE name = ?1", nullable_unique),
                         /*expect_table_lookup=*/false);
  expect_loop_free_equal(LowerOrThrow("SELECT score FROM items WHERE name = ?1", nullable_unique),
                         /*expect_table_lookup=*/true);
  expect_loop_free_equal(
      LowerOrThrow("SELECT score FROM items WHERE name = ?1 LIMIT 1", nullable_unique),
      /*expect_table_lookup=*/true);

  // Nullable UNIQUE with `IS NULL` / `IS ?` may return multiple NULL rows: keep range loop!
  const BytecodeProgram nullable_is =
      LowerOrThrow("SELECT id FROM items WHERE name IS ?1", nullable_unique);
  EXPECT_EQ((std::vector<IndexSeekMode>{IndexSeekMode::GreaterOrEqual}),
            IndexSeekModes(nullable_is));
  const std::vector<InstructionKind> nullable_is_kinds = InstructionKinds(nullable_is);
  EXPECT_NE(nullable_is_kinds.end(),
            std::ranges::find(nullable_is_kinds, InstructionKind::CheckIndexRange));
  EXPECT_NE(nullable_is_kinds.end(), std::ranges::find(nullable_is_kinds, InstructionKind::Next));

  // NOT NULL UNIQUE with `IS ?` can match at most one row: loop-free Equal seek!
  expect_loop_free_equal(LowerOrThrow("SELECT id FROM items WHERE name IS ?1", not_null_unique),
                         /*expect_table_lookup=*/false);

  // Joined unique exact lookup emits Equal seek without CheckIndexRange on the inner unique index.
  const BytecodeProgram joined_inner = LowerOrThrow(
      "SELECT a.id, b.score FROM items a NOT INDEXED "
      "JOIN items b INDEXED BY items_name ON b.name = a.name",
      nullable_unique);
  EXPECT_EQ((std::vector<IndexSeekMode>{IndexSeekMode::Equal}), IndexSeekModes(joined_inner));
  const std::vector<InstructionKind> joined_kinds = InstructionKinds(joined_inner);
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(joined_kinds, InstructionKind::CheckIndexRange)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(joined_kinds, InstructionKind::Next)));

  // WITHOUT ROWID PK covering exact lookup emits loop-free Equal seek.
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> db =
      TakeValue(BtreeDatabase::Open(vfs, AlterDefaultsFixturePath().string()));
  RequireStatus(db->pager().BeginRead());
  const CatalogSnapshotPtr wr_catalog =
      TakeValue(LoadCatalog(*db, CatalogLoadOptions{.generation = 91}));
  const BytecodeProgram wr_point =
      LowerOrThrow("SELECT existing, added FROM wr WHERE key = ?1", wr_catalog);
  expect_loop_free_equal(wr_point, /*expect_table_lookup=*/false);
  const auto wr_hit =
      ExecuteRows(wr_point, *db, wr_catalog->version().generation, VmEnvironment::Core(), nullptr,
                  std::array{SqlValue::Text("old")});
  ASSERT_EQ(1U, wr_hit.size());
  EXPECT_EQ("before", TextBytes(wr_hit[0][0]));
  EXPECT_EQ("wr-default", TextBytes(wr_hit[0][1]));
}
}  // namespace
}  // namespace modern_sqlite
