#include "tests/unit/lowering/plan_lowering_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace lowering_test_support;

TEST(MutationLowering, PreservesPrivateReadRegionsAndStatementOwnedQueryEffects) {
  const auto catalog = MutationCatalog();
  struct Case {
    std::string_view sql;
    ProgramWriteEffects effects;
  };
  const std::array cases{
      Case{"UPDATE Items SET Score=(SELECT 2)", {true, false}},
      Case{"UPDATE Items SET Score=(SELECT abs(Score) FROM Items WHERE id=1)", {true, true}},
      Case{"UPDATE Items SET Score=iif(id=3,(SELECT abs(-9223372036854775808)),Score+1)",
           {true, true}},
      Case{"UPDATE Items SET Score=(SELECT abs(2)) WHERE id=1", {false, true}},
      Case{"UPDATE Items SET Score=(SELECT abs(2)) WHERE 0", {true, true}},
      Case{"DELETE FROM Items WHERE EXISTS(SELECT abs(-9223372036854775808))", {true, false}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto program = LowerMutationOrThrow(test.sql, catalog);
    ASSERT_FALSE(program.subroutines().empty());
    for (const auto& region : program.subroutines()) {
      EXPECT_EQ(SubroutineKind::Read, region.kind);
    }
    EXPECT_EQ(test.effects, program.write_effects());
    EXPECT_EQ(test.effects.multi_write && test.effects.may_abort, program.uses_statement_journal());
  }
}

TEST(MutationLowering, RetainsGuardedBodiesWithoutExecutingUnreachedCallbacks) {
  const auto catalog = MutationCatalog();
  const CustomEnvironment custom;
  struct Case {
    std::string_view sql;
    bool multi_write;
  };
  const std::array cases{
      Case{"UPDATE Items SET Score=deterministic_trace(7) WHERE 0", true},
      Case{"UPDATE Items SET Score=deterministic_trace(7) WHERE NULL", true},
      Case{"UPDATE Items SET id=deterministic_trace(7) WHERE NULL", true},
      Case{"UPDATE Items SET Score=(SELECT deterministic_trace(7)) WHERE 0", true},
      Case{"UPDATE Items SET Score=deterministic_trace(7) WHERE NULL AND id=1", false},
      Case{"DELETE FROM Items WHERE NULL AND deterministic_failing()", true},
      Case{"DELETE FROM Items WHERE failing() AND NULL", true},
      Case{"DELETE FROM Items WHERE NULL AND deterministic_counter(Score)>0", true},
      Case{"DELETE FROM Items WHERE NULL AND (SELECT deterministic_trace(7))", true},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    test::WritePagerFixedVfs vfs{false};
    InitializeMutationDatabase(vfs);
    const std::array fields{SqlValue{}, SqlValue::Text("kept"), SqlValue::Real(1.25)};
    InsertRawMutationRow(vfs, 1, fields);
    callback_count = 0;
    const auto program = LowerMutationOrThrow(test.sql, catalog, custom.Binder());
    EXPECT_EQ(0U, callback_count);
    EXPECT_FALSE(program.cursors().empty());
    EXPECT_TRUE(std::ranges::any_of(program.instructions(), [](const Instruction& instruction) {
      return std::holds_alternative<CallScalarInstruction>(instruction) ||
             std::holds_alternative<CallColumnScalarInstruction>(instruction);
    }));
    EXPECT_EQ((ProgramWriteEffects{test.multi_write, true}), program.write_effects());
    EXPECT_EQ(test.multi_write, program.uses_statement_journal());
    const auto outcome = TakeValue(ExecuteMutationProgram(program, vfs, {}, custom.Vm()));
    EXPECT_EQ(0U, outcome.changes);
    EXPECT_FALSE(outcome.last_insert_rowid.has_value());
    EXPECT_EQ(0U, callback_count);
    const auto rows = ReadMutationRows(vfs);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows.front().first);
    ASSERT_EQ(3U, rows.front().second.size());
    EXPECT_EQ(SqlValueType::Null, rows.front().second[0].type());
    EXPECT_EQ("kept", TextBytes(rows.front().second[1]));
    ExpectReal(rows.front().second[2], 1.25);
  }
}

TEST(MutationLowering, PreservesPriorWorkWhenGuardErrorsRepeatAfterReset) {
  const auto catalog = MutationCatalog();
  struct Case {
    std::string_view sql;
    bool journaled;
  };
  const std::array cases{
      Case{"UPDATE Items SET Score=Score WHERE abs(-9223372036854775808)>0 AND NULL", true},
      Case{"DELETE FROM Items WHERE abs(-9223372036854775808)>0 AND NULL", true},
      Case{"DELETE FROM Items WHERE id=1 AND abs(-9223372036854775808)>0 AND NULL", false},
  };
  for (const Case& test : cases) {
    for (const bool named : {false, true}) {
      SCOPED_TRACE(test.sql);
      SCOPED_TRACE(named);
      test::WritePagerFixedVfs vfs{false};
      InitializeMutationDatabase(vfs);
      const std::array base{SqlValue{}, SqlValue::Text("base"), SqlValue::Real(1.25)};
      InsertRawMutationRow(vfs, 1, base);
      const auto program = LowerMutationOrThrow(test.sql, catalog);
      EXPECT_EQ(test.journaled, program.uses_statement_journal());
      const std::uint64_t journal_delta = test.journaled ? 1U : 0U;
      {
        auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
        ASSERT_NE(nullptr, database);
        BtreeDatabase& borrowed = *database;
        auto coordinator = TakeValue(TransactionCoordinator::Open(std::move(database)));
        RequireStatus(coordinator.Begin(TransactionMode::Immediate));
        const std::array prior{SqlValue{}, SqlValue::Text("prior"), SqlValue::Real(2.5)};
        InsertRawMutationRow(coordinator, 2, prior);
        if (named) {
          RequireStatus(coordinator.Savepoint(Utf8View{"kept"}));
        }
        Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
        for (std::size_t attempt = 0; attempt < 2U; ++attempt) {
          SCOPED_TRACE(attempt);
          const auto before = coordinator.work_counters();
          auto statement = TakeValue(coordinator.BeginStatement(MutationStatementOptions(program)));
          ASSERT_NE(nullptr, statement.writer());
          RequireStatus(vm.AttachExecutionContext(
              VmExecutionContext{*statement.writer(), program.schema_version().generation}));
          const auto failed = vm.Step();
          ASSERT_FALSE(failed.has_value());
          EXPECT_EQ(ErrorCode::Generic, failed.error().code());
          EXPECT_EQ("integer overflow", failed.error().message());
          EXPECT_EQ(0U, vm.change_count());
          RequireStatus(vm.DetachExecutionContext());
          RequireStatus(statement.Rollback(failed.error().code()));
          EXPECT_FALSE(statement.valid());
          EXPECT_FALSE(coordinator.statement_active());
          EXPECT_FALSE(coordinator.pending_completion().has_value());
          EXPECT_FALSE(coordinator.autocommit());
          EXPECT_EQ(named ? 1U : 0U, coordinator.savepoint_count());
          const auto after = coordinator.work_counters();
          EXPECT_EQ(before.pager_savepoint_creates + journal_delta, after.pager_savepoint_creates);
          EXPECT_EQ(before.pager_savepoint_releases + journal_delta,
                    after.pager_savepoint_releases);
          EXPECT_EQ(before.pager_savepoint_rollbacks + journal_delta,
                    after.pager_savepoint_rollbacks);
          EXPECT_EQ(before.pager_rollbacks, after.pager_rollbacks);
          {
            auto read = TakeValue(coordinator.BeginStatement());
            const auto rows = ReadMutationRows(borrowed);
            ASSERT_EQ(2U, rows.size());
            EXPECT_EQ(1, rows[0].first);
            EXPECT_EQ(2, rows[1].first);
            EXPECT_EQ("base", TextBytes(rows[0].second[1]));
            EXPECT_EQ("prior", TextBytes(rows[1].second[1]));
            RequireStatus(read.Succeed());
          }
          RequireStatus(vm.Reset());
        }
        RequireStatus(coordinator.Commit());
        EXPECT_TRUE(coordinator.autocommit());
        EXPECT_EQ(0U, coordinator.savepoint_count());
      }
      vfs.Crash();
      const auto rows = ReadMutationRows(vfs);
      ASSERT_EQ(2U, rows.size());
      EXPECT_EQ(1, rows[0].first);
      EXPECT_EQ(2, rows[1].first);
      EXPECT_EQ("base", TextBytes(rows[0].second[1]));
      EXPECT_EQ("prior", TextBytes(rows[1].second[1]));
    }
  }
}

TEST(MutationLowering, CachesReachedQueryCallbacksAndSkipsUnusedQueryValues) {
  const auto catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto insert = LowerMutationOrThrow("INSERT INTO Items(id) VALUES(?1)", catalog);
  for (std::int64_t id = 1; id <= 3; ++id) {
    const std::array parameters{SqlValue::Integer(id)};
    EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs, parameters)).changes);
  }
  const auto cached = LowerMutationOrThrow("UPDATE Items SET Score=(SELECT volatile_counter())",
                                           catalog, custom.Binder());
  callback_count = 0;
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(cached, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ(1U, callback_count);
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(cached, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ(2U, callback_count);

  const auto skipped = LowerMutationOrThrow("UPDATE Items SET Score=iif(0,(SELECT failing()),7)",
                                            catalog, custom.Binder());
  callback_count = 0;
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(skipped, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ(0U, callback_count);
  const auto existence = LowerMutationOrThrow(
      "DELETE FROM Items WHERE EXISTS(SELECT failing() FROM Items)", catalog, custom.Binder());
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(existence, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ(0U, callback_count);
}

TEST(MutationLowering, IncludesPrivateQueryLayoutsInTheExactRegisterLimit) {
  const auto plan = OptimizeMutationOrThrow(
      "UPDATE Items SET Score=(SELECT sum(Score) FROM Items) WHERE EXISTS(SELECT 1)",
      MutationCatalog());
  const auto baseline = LowerPlan(plan);
  ASSERT_TRUE(baseline.has_value());
  ASSERT_GT(baseline->register_count(), 0U);
  ProgramLimits limit;
  limit.maximum_registers = baseline->register_count();
  EXPECT_TRUE(LowerPlan(plan, limit).has_value());
  --limit.maximum_registers;
  const auto rejected = LowerPlan(plan, limit);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, rejected.error().code);
  const auto* program_error = rejected.error().program_error();
  ASSERT_NE(nullptr, program_error);
  EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, program_error->code);
}

TEST(MutationLowering, EmitsEffectiveQueryValuesInSchemaOrderWithoutOverwrittenCalls) {
  const auto catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto insert = LowerMutationOrThrow("INSERT INTO Items(id) VALUES(1)", catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs)).changes);
  const auto ordered = LowerMutationOrThrow(
      "UPDATE Items SET Score=(SELECT trace_key(2)),Name=(SELECT trace_argument('x')) WHERE id=1",
      catalog, custom.Binder());
  callback_trace.clear();
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(ordered, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ((std::vector<std::string>{"argument", "key"}), callback_trace);
  const auto overwritten = LowerMutationOrThrow(
      "UPDATE Items SET Score=(SELECT abs(-9223372036854775808)),Score=7", catalog);
  EXPECT_TRUE(overwritten.subroutines().empty());
  EXPECT_FALSE(overwritten.write_effects().may_abort);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(overwritten, vfs)).changes);
}

TEST(AnalyzeLowering, DistinguishesDatabaseAndScopedCleanupEffects) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog(false, true);
  for (const std::string_view sql : {"ANALYZE", "ANALYZE Items", "ANALYZE items_name"}) {
    SCOPED_TRACE(sql);
    const BytecodeProgram program = LowerMutationOrThrow(sql, catalog);
    EXPECT_TRUE(program.write_effects().may_abort);
    EXPECT_EQ(sql != "ANALYZE", program.write_effects().multi_write);
    EXPECT_EQ(sql != "ANALYZE", program.uses_statement_journal());
  }
  const BytecodeProgram creating = LowerMutationOrThrow("ANALYZE", IndexedMutationCatalog());
  EXPECT_TRUE(creating.uses_statement_journal());
}

TEST(InsertLowering, WritesGeneratedDefaultSpellingInsteadOfTheOldRecordExtractionValue) {
  auto catalog = MutationCatalog("5.00", std::make_shared<const SqlValue>(SqlValue::Text("5.00")));
  const BytecodeProgram program = LowerMutationOrThrow("INSERT INTO Items DEFAULT VALUES", catalog);
  catalog.reset();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto outcome = TakeValue(ExecuteMutationProgram(program, vfs));
  EXPECT_EQ(1U, outcome.changes);
  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(3U, rows[0].second.size());
  EXPECT_EQ("5.0", TextBytes(rows[0].second[1]));
}

TEST(InsertLowering, EmitsOnlyEffectiveValuesInNativeFieldOrder) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  callback_count = 0;
  callback_trace.clear();
  const BytecodeProgram program = LowerMutationOrThrow(
      "INSERT INTO Items(Score,id,Name,name,Score) "
      "VALUES(trace_key(7),trace_filter(31),trace_argument('kept'),"
      "failing(),0x10000000000000000)",
      catalog, custom.Binder());
  EXPECT_EQ(0U, callback_count);
  EXPECT_TRUE(callback_trace.empty());
  const auto outcome = ExecuteMutationProgram(program, vfs, {}, custom.Vm());
  ASSERT_TRUE(outcome.has_value()) << outcome.error().ToString();
  EXPECT_EQ((std::vector<std::string>{"argument", "key", "filter"}), callback_trace);
  EXPECT_EQ(0U, callback_count);
  EXPECT_EQ(1U, outcome->changes);
  EXPECT_EQ(std::optional<std::int64_t>{31}, outcome->last_insert_rowid);
  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(31, rows[0].first);
  ASSERT_EQ(3U, rows[0].second.size());
  EXPECT_EQ(SqlValueType::Null, rows[0].second[0].type());
  EXPECT_EQ("kept", TextBytes(rows[0].second[1]));
  EXPECT_EQ(7, rows[0].second[2].integer_value());
}

TEST(InsertLowering, ExecutesDefaultsAffinityDuplicateTargetsAndRowidAliases) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);

  callback_count = 0;
  const BytecodeProgram duplicate = LowerMutationOrThrow(
      "INSERT INTO Items(Name,name,Score) "
      "VALUES(volatile_counter(),volatile_counter(),?1)",
      catalog, custom.Binder());
  std::vector<SqlValue> duplicate_parameters;
  duplicate_parameters.push_back(SqlValue::Integer(7));
  const MutationOutcome duplicate_outcome =
      TakeValue(ExecuteMutationProgram(duplicate, vfs, duplicate_parameters, custom.Vm()));
  EXPECT_EQ(1U, callback_count);
  EXPECT_EQ(1U, duplicate_outcome.changes);
  EXPECT_EQ(std::optional<std::int64_t>{1}, duplicate_outcome.last_insert_rowid);

  const BytecodeProgram defaults =
      LowerMutationOrThrow("INSERT INTO Items DEFAULT VALUES", catalog);
  const MutationOutcome default_outcome = TakeValue(ExecuteMutationProgram(defaults, vfs));
  EXPECT_EQ(1U, default_outcome.changes);
  EXPECT_EQ(std::optional<std::int64_t>{2}, default_outcome.last_insert_rowid);

  const BytecodeProgram rowid =
      LowerMutationOrThrow("INSERT INTO Items(rowid,id,Name) VALUES(?1,?2,?3)", catalog);
  std::vector<SqlValue> rowid_parameters;
  rowid_parameters.push_back(SqlValue::Integer(10));
  rowid_parameters.push_back(SqlValue::Text("11"));
  rowid_parameters.push_back(SqlValue::Text("alias"));
  const MutationOutcome rowid_outcome =
      TakeValue(ExecuteMutationProgram(rowid, vfs, rowid_parameters));
  EXPECT_EQ(1U, rowid_outcome.changes);
  EXPECT_EQ(std::optional<std::int64_t>{11}, rowid_outcome.last_insert_rowid);

  const BytecodeProgram plain_default =
      LowerMutationOrThrow("INSERT INTO Plain DEFAULT VALUES", catalog);
  const MutationOutcome plain_default_outcome =
      TakeValue(ExecuteMutationProgram(plain_default, vfs));
  EXPECT_EQ(std::optional<std::int64_t>{1}, plain_default_outcome.last_insert_rowid);

  const BytecodeProgram plain_explicit =
      LowerMutationOrThrow("INSERT INTO Plain(rowid,Value) VALUES(?1,?2)", catalog);
  std::vector<SqlValue> plain_parameters;
  plain_parameters.push_back(SqlValue::Text("20"));
  plain_parameters.push_back(SqlValue::Integer(42));
  const MutationOutcome plain_explicit_outcome =
      TakeValue(ExecuteMutationProgram(plain_explicit, vfs, plain_parameters));
  EXPECT_EQ(std::optional<std::int64_t>{20}, plain_explicit_outcome.last_insert_rowid);

  const BytecodeProgram null_plain =
      LowerMutationOrThrow("INSERT INTO Plain(Value) VALUES(NULL)", catalog);
  const Result<MutationOutcome> null_failed = ExecuteMutationProgram(null_plain, vfs);
  ASSERT_FALSE(null_failed.has_value());
  EXPECT_EQ(ErrorCode::Constraint, null_failed.error().code());

  callback_count = 0;
  const BytecodeProgram ignored_failure = LowerMutationOrThrow(
      "INSERT INTO Items(Name,name) VALUES('kept',failing())", catalog, custom.Binder());
  const auto ignored_outcome =
      TakeValue(ExecuteMutationProgram(ignored_failure, vfs, {}, custom.Vm()));
  EXPECT_EQ(1U, ignored_outcome.changes);
  EXPECT_EQ(std::optional<std::int64_t>{12}, ignored_outcome.last_insert_rowid);
  EXPECT_EQ(0U, callback_count);

  const BytecodeProgram failing = LowerMutationOrThrow(
      "INSERT INTO Items(Name,name) VALUES(failing(),'ignored')", catalog, custom.Binder());
  const Result<MutationOutcome> failed = ExecuteMutationProgram(failing, vfs, {}, custom.Vm());
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(1U, callback_count);

  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(4U, rows.size());

  EXPECT_EQ(1, rows[0].first);
  ASSERT_EQ(3U, rows[0].second.size());
  EXPECT_EQ(SqlValueType::Null, rows[0].second[0].type());
  EXPECT_EQ("1", TextBytes(rows[0].second[1]));
  EXPECT_EQ(7, rows[0].second[2].integer_value());

  EXPECT_EQ(2, rows[1].first);
  EXPECT_EQ(SqlValueType::Null, rows[1].second[0].type());
  EXPECT_EQ("seed", TextBytes(rows[1].second[1]));
  EXPECT_EQ(SqlValueType::Null, rows[1].second[2].type());

  EXPECT_EQ(11, rows[2].first);
  EXPECT_EQ(SqlValueType::Null, rows[2].second[0].type());
  EXPECT_EQ("alias", TextBytes(rows[2].second[1]));
  EXPECT_EQ(SqlValueType::Null, rows[2].second[2].type());

  EXPECT_EQ(12, rows[3].first);
  EXPECT_EQ(SqlValueType::Null, rows[3].second[0].type());
  EXPECT_EQ("kept", TextBytes(rows[3].second[1]));
  EXPECT_EQ(SqlValueType::Null, rows[3].second[2].type());

  const auto plain_rows = ReadMutationRows(vfs, PageNumber{3});
  ASSERT_EQ(2U, plain_rows.size());
  EXPECT_EQ(1, plain_rows[0].first);
  ASSERT_EQ(1U, plain_rows[0].second.size());
  EXPECT_EQ("plain", TextBytes(plain_rows[0].second[0]));
  EXPECT_EQ(20, plain_rows[1].first);
  EXPECT_EQ("42", TextBytes(plain_rows[1].second[0]));
}

TEST(InsertLowering, MaintainsIndexesAndEnforcesUniquePrefixes) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const std::vector<InstructionKind> kinds = InstructionKinds(insert);
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::CheckInsertRowId), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::CheckUniqueIndex), kinds.end());
  EXPECT_EQ(3U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::InsertIndex)));
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(kinds, InstructionKind::RealStorageAffinity)));
  const auto build_record =
      std::ranges::find_if(insert.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<BuildTableRecordInstruction>(instruction);
      });
  ASSERT_NE(insert.instructions().end(), build_record);
  EXPECT_EQ(TableRecordAffinityMode::AffinityPreapplied,
            std::get<BuildTableRecordInstruction>(*build_record).affinity_mode);
  const auto table_insert = std::ranges::find(kinds, InstructionKind::InsertTable);
  const auto first_index_insert = std::ranges::find(kinds, InstructionKind::InsertIndex);
  ASSERT_NE(kinds.end(), table_insert);
  ASSERT_NE(kinds.end(), first_index_insert);
  EXPECT_LT(first_index_insert, table_insert);

  const auto execute = [&](std::int64_t rowid, SqlValue name, SqlValue score) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(std::move(name));
    parameters.push_back(std::move(score));
    return ExecuteMutationProgram(insert, vfs, parameters);
  };

  EXPECT_EQ(1U, TakeValue(execute(1, SqlValue::Text("alpha"), SqlValue::Integer(7))).changes);
  const auto duplicate = execute(2, SqlValue::Text("alpha"), SqlValue::Integer(8));
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate.error().code());
  EXPECT_EQ(1U, ReadMutationRows(vfs).size());

  EXPECT_EQ(1U, TakeValue(execute(2, SqlValue{}, SqlValue::Integer(8))).changes);
  EXPECT_EQ(1U, TakeValue(execute(3, SqlValue{}, SqlValue::Integer(9))).changes);
  const auto table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(3U, table_rows.size());
  ExpectReal(table_rows[0].second[2], 7.0);

  const std::array<IndexColumnOrder, 2> name_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto name_rows = ReadIndexRows(vfs, PageNumber{3}, name_columns);
  ASSERT_EQ(3U, name_rows.size());
  EXPECT_EQ(SqlValueType::Null, name_rows[0][0].type());
  EXPECT_EQ(SqlValueType::Null, name_rows[1][0].type());
  EXPECT_EQ("alpha", TextBytes(name_rows[2][0]));
  EXPECT_EQ(1, name_rows[2][1].integer_value());

  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(3U, score_rows.size());
  ExpectReal(score_rows[0][0], 9.0);
  ExpectReal(score_rows[1][0], 8.0);
  ExpectReal(score_rows[2][0], 7.0);

  const std::array<IndexColumnOrder, 2> id_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto id_rows = ReadIndexRows(vfs, PageNumber{5}, id_columns);
  ASSERT_EQ(3U, id_rows.size());
  EXPECT_EQ(1, id_rows[0][0].integer_value());
  EXPECT_EQ(1, id_rows[0][1].integer_value());
  EXPECT_EQ(2, id_rows[1][0].integer_value());
  EXPECT_EQ(2, id_rows[1][1].integer_value());
  EXPECT_EQ(3, id_rows[2][0].integer_value());
  EXPECT_EQ(3, id_rows[2][1].integer_value());
}

TEST(InsertLowering, UsesMakeRecordIntRealOnlyWithoutAffectedIndexes) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto build_record =
      std::ranges::find_if(insert.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<BuildTableRecordInstruction>(instruction);
      });
  ASSERT_NE(insert.instructions().end(), build_record);
  EXPECT_EQ(TableRecordAffinityMode::ApplyColumnAffinity,
            std::get<BuildTableRecordInstruction>(*build_record).affinity_mode);
  EXPECT_EQ(0U, static_cast<std::size_t>(std::ranges::count(InstructionKinds(insert),
                                                            InstructionKind::RealStorageAffinity)));
  const auto execute = [&](std::int64_t rowid, SqlValue score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        SqlValue::Text("row-" + std::to_string(rowid)),
        std::move(score),
    };
    return ExecuteMutationProgram(insert, vfs, parameters);
  };

  EXPECT_EQ(1U, TakeValue(execute(1, SqlValue::Integer(42))).changes);
  EXPECT_EQ(1U, TakeValue(execute(2, SqlValue::Integer(INT64_C(9007199254740993)))).changes);
  EXPECT_EQ(1U, TakeValue(execute(3, SqlValue::Real(-0.0))).changes);
  EXPECT_EQ(1U, TakeValue(execute(4, SqlValue::Real(-9223372036854775808.0))).changes);

  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(4U, rows.size());
  ExpectInteger(rows[0].second[2], 42);
  ExpectReal(rows[1].second[2], 9007199254740992.0);
  ExpectInteger(rows[2].second[2], 0);
  ExpectReal(rows[3].second[2], -9223372036854775808.0);
}

TEST(IndexedMutationLowering, AppliesStorageAffinityOnlyForAffectedIndexes) {
  const CatalogSnapshotPtr catalog = NameIndexedMutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(1,'alpha',42)", catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs)).changes);
  auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, rows.size());
  ExpectReal(rows[0].second[2], 42.0);

  const BytecodeProgram unaffected =
      LowerMutationOrThrow("UPDATE Items SET Score=43 WHERE id=1", catalog);
  const std::vector<InstructionKind> unaffected_kinds = InstructionKinds(unaffected);
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(unaffected_kinds, InstructionKind::DeleteIndex)));
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(unaffected_kinds, InstructionKind::InsertIndex)));
  EXPECT_EQ(0U, static_cast<std::size_t>(
                    std::ranges::count(unaffected_kinds, InstructionKind::RealStorageAffinity)));
  const auto unaffected_record =
      std::ranges::find_if(unaffected.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<BuildTableRecordInstruction>(instruction);
      });
  ASSERT_NE(unaffected.instructions().end(), unaffected_record);
  EXPECT_EQ(TableRecordAffinityMode::ApplyColumnAffinity,
            std::get<BuildTableRecordInstruction>(*unaffected_record).affinity_mode);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(unaffected, vfs)).changes);
  rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, rows.size());
  ExpectInteger(rows[0].second[2], 43);

  const BytecodeProgram affected =
      LowerMutationOrThrow("UPDATE Items SET Name='beta' WHERE id=1", catalog);
  const std::vector<InstructionKind> affected_kinds = InstructionKinds(affected);
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(affected_kinds, InstructionKind::DeleteIndex)));
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(affected_kinds, InstructionKind::InsertIndex)));
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(affected_kinds, InstructionKind::RealStorageAffinity)));
  const auto affected_record =
      std::ranges::find_if(affected.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<BuildTableRecordInstruction>(instruction);
      });
  ASSERT_NE(affected.instructions().end(), affected_record);
  EXPECT_EQ(TableRecordAffinityMode::AffinityPreapplied,
            std::get<BuildTableRecordInstruction>(*affected_record).affinity_mode);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(affected, vfs)).changes);
  rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, rows.size());
  ExpectReal(rows[0].second[2], 43.0);
}

TEST(IndexedMutationLowering, MaintainsIndexesForExactUpdateAndDelete) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto execute_insert = [&](std::int64_t rowid, std::string name, std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        SqlValue::Text(std::move(name)),
        SqlValue::Integer(score),
    };
    return ExecuteMutationProgram(insert, vfs, parameters);
  };
  EXPECT_EQ(1U, TakeValue(execute_insert(1, "alpha", 7)).changes);
  EXPECT_EQ(1U, TakeValue(execute_insert(2, "beta", 8)).changes);

  const BytecodeProgram update =
      LowerMutationOrThrow("UPDATE Items SET id=?1,Name=?2,Score=?3 WHERE id=?4", catalog);
  const std::vector<InstructionKind> update_kinds = InstructionKinds(update);
  EXPECT_EQ(
      3U, static_cast<std::size_t>(std::ranges::count(update_kinds, InstructionKind::DeleteIndex)));
  EXPECT_EQ(
      3U, static_cast<std::size_t>(std::ranges::count(update_kinds, InstructionKind::InsertIndex)));
  const auto rowid_check = std::ranges::find(update_kinds, InstructionKind::CheckUpdateRowId);
  const auto first_index_delete = std::ranges::find(update_kinds, InstructionKind::DeleteIndex);
  const auto last_unique_check = std::ranges::find(update_kinds.rbegin(), update_kinds.rend(),
                                                   InstructionKind::CheckUniqueIndex);
  ASSERT_NE(update_kinds.end(), rowid_check);
  ASSERT_NE(update_kinds.end(), first_index_delete);
  ASSERT_NE(update_kinds.rend(), last_unique_check);
  EXPECT_LT(rowid_check, first_index_delete);
  EXPECT_LT(std::prev(last_unique_check.base()), first_index_delete);
  const auto table_update = std::ranges::find(update_kinds, InstructionKind::UpdateTable);
  const auto last_index_insert =
      std::ranges::find(update_kinds.rbegin(), update_kinds.rend(), InstructionKind::InsertIndex);
  ASSERT_NE(update_kinds.end(), table_update);
  ASSERT_NE(update_kinds.rend(), last_index_insert);
  EXPECT_LT(std::distance(update_kinds.begin(), std::prev(last_index_insert.base())),
            std::distance(update_kinds.begin(), table_update));

  const std::array rowid_conflict_parameters{
      SqlValue::Integer(2),
      SqlValue::Text("zeta"),
      SqlValue::Integer(12),
      SqlValue::Integer(1),
  };
  const Result<MutationOutcome> rowid_conflict =
      ExecuteMutationProgram(update, vfs, rowid_conflict_parameters);
  ASSERT_FALSE(rowid_conflict.has_value());
  EXPECT_EQ(ErrorCode::Constraint, rowid_conflict.error().code());

  const std::array update_parameters{
      SqlValue::Integer(4),
      SqlValue::Text("delta"),
      SqlValue::Integer(11),
      SqlValue::Integer(1),
  };
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(update, vfs, update_parameters)).changes);

  const BytecodeProgram duplicate =
      LowerMutationOrThrow("UPDATE Items SET Name=?1 WHERE id=?2", catalog);
  const std::array duplicate_parameters{
      SqlValue::Text("delta"),
      SqlValue::Integer(2),
  };
  const Result<MutationOutcome> duplicate_result =
      ExecuteMutationProgram(duplicate, vfs, duplicate_parameters);
  ASSERT_FALSE(duplicate_result.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate_result.error().code());

  auto table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(2U, table_rows.size());
  EXPECT_EQ(2, table_rows[0].first);
  EXPECT_EQ("beta", TextBytes(table_rows[0].second[1]));
  ExpectReal(table_rows[0].second[2], 8.0);
  EXPECT_EQ(4, table_rows[1].first);
  EXPECT_EQ("delta", TextBytes(table_rows[1].second[1]));
  ExpectReal(table_rows[1].second[2], 11.0);

  const std::array<IndexColumnOrder, 2> name_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto name_rows = ReadIndexRows(vfs, PageNumber{3}, name_columns);
  ASSERT_EQ(2U, name_rows.size());
  EXPECT_EQ("beta", TextBytes(name_rows[0][0]));
  EXPECT_EQ(2, name_rows[0][1].integer_value());
  EXPECT_EQ("delta", TextBytes(name_rows[1][0]));
  EXPECT_EQ(4, name_rows[1][1].integer_value());

  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  auto score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(2U, score_rows.size());
  ExpectReal(score_rows[0][0], 11.0);
  EXPECT_EQ(4, score_rows[0][1].integer_value());
  ExpectReal(score_rows[1][0], 8.0);
  EXPECT_EQ(2, score_rows[1][1].integer_value());

  const std::array<IndexColumnOrder, 2> id_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto id_rows = ReadIndexRows(vfs, PageNumber{5}, id_columns);
  ASSERT_EQ(2U, id_rows.size());
  EXPECT_EQ(2, id_rows[0][0].integer_value());
  EXPECT_EQ(2, id_rows[0][1].integer_value());
  EXPECT_EQ(4, id_rows[1][0].integer_value());
  EXPECT_EQ(4, id_rows[1][1].integer_value());

  const BytecodeProgram delete_program =
      LowerMutationOrThrow("DELETE FROM Items WHERE id=?1", catalog);
  const std::vector<InstructionKind> delete_kinds = InstructionKinds(delete_program);
  EXPECT_EQ(
      3U, static_cast<std::size_t>(std::ranges::count(delete_kinds, InstructionKind::DeleteIndex)));
  const auto table_delete = std::ranges::find(delete_kinds, InstructionKind::DeleteTable);
  const auto last_index_delete =
      std::ranges::find(delete_kinds.rbegin(), delete_kinds.rend(), InstructionKind::DeleteIndex);
  ASSERT_NE(delete_kinds.end(), table_delete);
  ASSERT_NE(delete_kinds.rend(), last_index_delete);
  EXPECT_LT(std::distance(delete_kinds.begin(), std::prev(last_index_delete.base())),
            std::distance(delete_kinds.begin(), table_delete));

  const std::array delete_parameters{SqlValue::Integer(4)};
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(delete_program, vfs, delete_parameters)).changes);
  table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(1U, table_rows.size());
  EXPECT_EQ(2, table_rows[0].first);
  EXPECT_EQ("beta", TextBytes(table_rows[0].second[1]));

  name_rows = ReadIndexRows(vfs, PageNumber{3}, name_columns);
  ASSERT_EQ(1U, name_rows.size());
  EXPECT_EQ("beta", TextBytes(name_rows[0][0]));
  EXPECT_EQ(2, name_rows[0][1].integer_value());
  score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(1U, score_rows.size());
  ExpectReal(score_rows[0][0], 8.0);
  EXPECT_EQ(2, score_rows[0][1].integer_value());
  id_rows = ReadIndexRows(vfs, PageNumber{5}, id_columns);
  ASSERT_EQ(1U, id_rows.size());
  EXPECT_EQ(2, id_rows[0][0].integer_value());
  EXPECT_EQ(2, id_rows[0][1].integer_value());
}

TEST(IndexedMutationLowering, CollectsScanRowidsAndRollsBackPartialIndexWork) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto execute_insert = [&](std::int64_t rowid, SqlValue name, std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(rowid),
        std::move(name),
        SqlValue::Integer(score),
    };
    return ExecuteMutationProgram(insert, vfs, parameters);
  };
  EXPECT_EQ(1U, TakeValue(execute_insert(1, SqlValue::Text("alpha"), 7)).changes);
  EXPECT_EQ(1U, TakeValue(execute_insert(2, SqlValue::Text("beta"), 8)).changes);
  EXPECT_EQ(1U, TakeValue(execute_insert(3, SqlValue::Text("gamma"), 9)).changes);
  EXPECT_EQ(1U, TakeValue(execute_insert(4, SqlValue{}, 10)).changes);
  EXPECT_EQ(1U, TakeValue(execute_insert(5, SqlValue{}, 11)).changes);

  const BytecodeProgram conflicting =
      LowerMutationOrThrow("UPDATE Items SET Name='same' WHERE Score>=7", catalog);
  const Result<MutationOutcome> conflict = ExecuteMutationProgram(conflicting, vfs);
  ASSERT_FALSE(conflict.has_value());
  EXPECT_EQ(ErrorCode::Constraint, conflict.error().code());
  auto table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(5U, table_rows.size());
  EXPECT_EQ("alpha", TextBytes(table_rows[0].second[1]));
  EXPECT_EQ("beta", TextBytes(table_rows[1].second[1]));

  const BytecodeProgram stable_scan =
      LowerMutationOrThrow("UPDATE Items SET Score=Score+10 WHERE Score>=9", catalog);
  const std::vector<InstructionKind> update_kinds = InstructionKinds(stable_scan);
  EXPECT_EQ(std::ranges::find(update_kinds, InstructionKind::ClearRowIdList), update_kinds.end());
  EXPECT_EQ(std::ranges::find(update_kinds, InstructionKind::AppendRowIdList), update_kinds.end());
  EXPECT_EQ(std::ranges::find(update_kinds, InstructionKind::UpdateTable), update_kinds.end());
  EXPECT_NE(std::ranges::find(update_kinds, InstructionKind::OpenMutation), update_kinds.end());
  EXPECT_NE(std::ranges::find(update_kinds, InstructionKind::UpdateCurrentTable),
            update_kinds.end());
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(stable_scan, vfs)).changes);

  const BytecodeProgram moving_scan =
      LowerMutationOrThrow("UPDATE Items SET id=id+10 WHERE Score>=20", catalog);
  const std::vector<InstructionKind> moving_kinds = InstructionKinds(moving_scan);
  EXPECT_NE(std::ranges::find(moving_kinds, InstructionKind::ClearRowIdList), moving_kinds.end());
  EXPECT_NE(std::ranges::find(moving_kinds, InstructionKind::AppendRowIdList), moving_kinds.end());
  EXPECT_NE(std::ranges::find(moving_kinds, InstructionKind::UpdateTable), moving_kinds.end());
  EXPECT_EQ(2U, TakeValue(ExecuteMutationProgram(moving_scan, vfs)).changes);
  table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(5U, table_rows.size());
  EXPECT_EQ(1, table_rows[0].first);
  EXPECT_EQ(2, table_rows[1].first);
  EXPECT_EQ(3, table_rows[2].first);
  EXPECT_EQ(14, table_rows[3].first);
  EXPECT_EQ(15, table_rows[4].first);

  const std::array<IndexColumnOrder, 2> name_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto name_rows = ReadIndexRows(vfs, PageNumber{3}, name_columns);
  ASSERT_EQ(5U, name_rows.size());
  EXPECT_EQ(SqlValueType::Null, name_rows[0][0].type());
  EXPECT_EQ(14, name_rows[0][1].integer_value());
  EXPECT_EQ(SqlValueType::Null, name_rows[1][0].type());
  EXPECT_EQ(15, name_rows[1][1].integer_value());

  const std::array<IndexColumnOrder, 2> id_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto id_rows = ReadIndexRows(vfs, PageNumber{5}, id_columns);
  ASSERT_EQ(5U, id_rows.size());
  EXPECT_EQ(1, id_rows[0][0].integer_value());
  EXPECT_EQ(2, id_rows[1][0].integer_value());
  EXPECT_EQ(3, id_rows[2][0].integer_value());
  EXPECT_EQ(14, id_rows[3][0].integer_value());
  EXPECT_EQ(15, id_rows[4][0].integer_value());
  for (const auto& row : id_rows) {
    EXPECT_EQ(row[0].integer_value(), row[1].integer_value());
  }

  const BytecodeProgram delete_scan =
      LowerMutationOrThrow("DELETE FROM Items WHERE Score>=20", catalog);
  const std::vector<InstructionKind> delete_kinds = InstructionKinds(delete_scan);
  EXPECT_EQ(std::ranges::find(delete_kinds, InstructionKind::ClearRowIdList), delete_kinds.end());
  EXPECT_EQ(std::ranges::find(delete_kinds, InstructionKind::AppendRowIdList), delete_kinds.end());
  EXPECT_EQ(std::ranges::find(delete_kinds, InstructionKind::DeleteTable), delete_kinds.end());
  EXPECT_NE(std::ranges::find(delete_kinds, InstructionKind::OpenMutation), delete_kinds.end());
  EXPECT_NE(std::ranges::find(delete_kinds, InstructionKind::DeleteCurrentTable),
            delete_kinds.end());
  EXPECT_EQ(2U, TakeValue(ExecuteMutationProgram(delete_scan, vfs)).changes);

  table_rows = ReadMutationRows(vfs);
  ASSERT_EQ(3U, table_rows.size());
  EXPECT_EQ(1, table_rows[0].first);
  EXPECT_EQ("alpha", TextBytes(table_rows[0].second[1]));
  ExpectReal(table_rows[0].second[2], 7.0);
  EXPECT_EQ(2, table_rows[1].first);
  EXPECT_EQ("beta", TextBytes(table_rows[1].second[1]));
  ExpectReal(table_rows[1].second[2], 8.0);
  EXPECT_EQ(3, table_rows[2].first);
  EXPECT_EQ("gamma", TextBytes(table_rows[2].second[1]));
  ExpectReal(table_rows[2].second[2], 19.0);

  name_rows = ReadIndexRows(vfs, PageNumber{3}, name_columns);
  ASSERT_EQ(3U, name_rows.size());
  EXPECT_EQ("alpha", TextBytes(name_rows[0][0]));
  EXPECT_EQ(1, name_rows[0][1].integer_value());
  EXPECT_EQ("beta", TextBytes(name_rows[1][0]));
  EXPECT_EQ(2, name_rows[1][1].integer_value());
  EXPECT_EQ("gamma", TextBytes(name_rows[2][0]));
  EXPECT_EQ(3, name_rows[2][1].integer_value());

  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(3U, score_rows.size());
  ExpectReal(score_rows[0][0], 19.0);
  EXPECT_EQ(3, score_rows[0][1].integer_value());
  ExpectReal(score_rows[1][0], 8.0);
  EXPECT_EQ(2, score_rows[1][1].integer_value());
  ExpectReal(score_rows[2][0], 7.0);
  EXPECT_EQ(1, score_rows[2][1].integer_value());
  id_rows = ReadIndexRows(vfs, PageNumber{5}, id_columns);
  ASSERT_EQ(3U, id_rows.size());
  EXPECT_EQ(1, id_rows[0][0].integer_value());
  EXPECT_EQ(2, id_rows[1][0].integer_value());
  EXPECT_EQ(3, id_rows[2][0].integer_value());
  for (const auto& row : id_rows) {
    EXPECT_EQ(row[0].integer_value(), row[1].integer_value());
  }
}

TEST(IndexedMutationLowering, RoundsRealAffinityBeforeBuildingPhysicalKeys) {
  constexpr std::int64_t kInput = INT64_C(9007199254740993);
  constexpr std::int64_t kRounded = INT64_C(9007199254740992);
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const std::array insert_parameters{
      SqlValue::Integer(1),
      SqlValue::Text("large"),
      SqlValue::Integer(kInput),
  };
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs, insert_parameters)).changes);

  const BytecodeProgram select =
      LowerOrThrow("SELECT id FROM Items WHERE Score=9007199254740993", catalog);
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const auto rows = ExecuteRows(select, *pager_database, catalog->version().generation);
  RequireStatus(pager->EndRead());
  EXPECT_TRUE(rows.empty());

  const BytecodeProgram rounded_select =
      LowerOrThrow("SELECT id FROM Items WHERE Score=9007199254740992", catalog);
  RequireStatus(pager->BeginRead());
  const auto rounded_rows =
      ExecuteRows(rounded_select, *pager_database, catalog->version().generation);
  RequireStatus(pager->EndRead());
  ASSERT_EQ(1U, rounded_rows.size());
  EXPECT_EQ(1, rounded_rows[0][0].integer_value());

  const BytecodeProgram update =
      LowerMutationOrThrow("UPDATE Items SET id=2,Name='updated' WHERE id=1", catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(update, vfs)).changes);
  const std::array<IndexColumnOrder, 2> score_columns{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto score_rows = ReadIndexRows(vfs, PageNumber{4}, score_columns);
  ASSERT_EQ(1U, score_rows.size());
  ExpectReal(score_rows[0][0], static_cast<double>(kRounded));
  EXPECT_EQ(2, score_rows[0][1].integer_value());

  const BytecodeProgram delete_program =
      LowerMutationOrThrow("DELETE FROM Items WHERE id=2", catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(delete_program, vfs)).changes);
  EXPECT_TRUE(ReadIndexRows(vfs, PageNumber{4}, score_columns).empty());
}

TEST(InsertLowering, RetainsLimitsAndRejectsMovedFromPlans) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  PhysicalMutationPlan plan = OptimizeMutationOrThrow("INSERT INTO Items DEFAULT VALUES", catalog);

  ProgramLimits limits;
  limits.maximum_constants = 1;
  LowerPlanResult limited = LowerPlan(plan, limits);
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, limited.error().code);
  const auto* program_error = limited.error().program_error();
  ASSERT_NE(nullptr, program_error);
  EXPECT_EQ(ProgramErrorCode::ConstantLimitExceeded, program_error->code);

  const PhysicalMutationPlan moved = std::move(plan);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  LowerPlanResult invalid = LowerPlan(plan);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::InvalidInput, invalid.error().code);
  EXPECT_TRUE(LowerPlan(moved).has_value());
}

TEST(DeleteLowering, EmitsEmptyExactAndSafeScanPrograms) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;

  const BytecodeProgram empty = LowerMutationOrThrow("DELETE FROM Items WHERE 0", catalog);
  EXPECT_EQ(ProgramStatementKind::Delete, empty.statement_kind());
  EXPECT_EQ(ProgramTransactionAccess::Write, empty.transaction_access());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, empty.rollback_mode());
  EXPECT_EQ((ProgramWriteEffects{true, false}), empty.write_effects());
  EXPECT_FALSE(empty.uses_statement_journal());
  EXPECT_TRUE(empty.mutation_result().publishes_changes);
  EXPECT_FALSE(empty.mutation_result().publishes_last_insert_rowid);
  EXPECT_EQ(1U, empty.cursors().size());
  EXPECT_TRUE(empty.write_cursors().empty());
  EXPECT_TRUE(std::ranges::any_of(empty.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<DeleteCurrentTableInstruction>(instruction);
  }));

  const BytecodeProgram exact =
      LowerMutationOrThrow("DELETE FROM Items WHERE id=?1 AND Name=?2", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, exact.rollback_mode());
  ASSERT_EQ(1U, exact.cursors().size());
  ASSERT_EQ(1U, exact.write_cursors().size());
  EXPECT_EQ(RootPageNumber{2}, exact.cursor(CursorId{0}).root_page);
  EXPECT_EQ(RootPageNumber{2}, exact.write_cursor(WriteCursorId{0}).root_page);
  bool exact_seek = false;
  bool exact_delete = false;
  std::optional<std::size_t> exact_close;
  std::optional<std::size_t> exact_delete_index;
  for (std::size_t index = 0; index < exact.instructions().size(); ++index) {
    const Instruction& instruction = exact.instructions()[index];
    if (const auto* seek = std::get_if<SeekRowIdInstruction>(&instruction); seek != nullptr) {
      exact_seek = true;
      EXPECT_EQ(RowIdSeekMode::Equal, seek->mode);
    }
    if (!exact_close.has_value() && std::holds_alternative<CloseCursorInstruction>(instruction)) {
      exact_close = index;
    }
    if (std::holds_alternative<DeleteTableInstruction>(instruction)) {
      exact_delete = true;
      exact_delete_index = index;
    }
  }
  EXPECT_TRUE(exact_seek);
  EXPECT_TRUE(exact_delete);
  ASSERT_TRUE(exact_close.has_value());
  ASSERT_TRUE(exact_delete_index.has_value());
  EXPECT_LT(TakeOptional(exact_close, "missing exact read close"),
            TakeOptional(exact_delete_index, "missing exact delete"));

  const BytecodeProgram scan = LowerMutationOrThrow("DELETE FROM Items WHERE Score>=?1", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, scan.rollback_mode());
  ASSERT_EQ(1U, scan.cursors().size());
  EXPECT_TRUE(scan.write_cursors().empty());
  EXPECT_TRUE(std::ranges::any_of(scan.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<RewindInstruction>(instruction);
  }));
  bool mutation_open = false;
  bool scan_delete = false;
  std::optional<std::size_t> scan_close;
  std::optional<std::size_t> scan_delete_index;
  for (std::size_t index = 0; index < scan.instructions().size(); ++index) {
    const Instruction& instruction = scan.instructions()[index];
    if (std::holds_alternative<OpenMutationCursorInstruction>(instruction)) {
      mutation_open = true;
    }
    if (!scan_close.has_value() && std::holds_alternative<CloseCursorInstruction>(instruction)) {
      scan_close = index;
    }
    if (std::holds_alternative<DeleteCurrentTableInstruction>(instruction)) {
      scan_delete = true;
      scan_delete_index = index;
    }
    EXPECT_FALSE(std::holds_alternative<OpenWriteCursorInstruction>(instruction));
    EXPECT_FALSE(std::holds_alternative<DeleteTableInstruction>(instruction));
    if (const auto* seek = std::get_if<SeekRowIdInstruction>(&instruction); seek != nullptr) {
      EXPECT_NE(RowIdSeekMode::Greater, seek->mode);
    }
  }
  EXPECT_TRUE(mutation_open);
  EXPECT_TRUE(scan_delete);
  ASSERT_TRUE(scan_close.has_value());
  ASSERT_TRUE(scan_delete_index.has_value());
  EXPECT_LT(TakeOptional(scan_delete_index, "missing scan delete"),
            TakeOptional(scan_close, "missing scan cursor close"));

  const PhysicalMutationPlan limited_plan =
      OptimizeMutationOrThrow("DELETE FROM Items WHERE Score>=?1", catalog);
  ProgramLimits limits;
  limits.maximum_cursors = 0;
  LowerPlanResult limited = LowerPlan(limited_plan, limits);
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, limited.error().code);
  const auto* program_error = limited.error().program_error();
  ASSERT_NE(nullptr, program_error);
  EXPECT_EQ(ProgramErrorCode::CursorLimitExceeded, program_error->code);

  const BytecodeProgram function_scan = LowerMutationOrThrow(
      "DELETE FROM Items WHERE fail_after_one(Score)", catalog, custom.Binder());
  std::optional<std::size_t> function_close;
  std::optional<std::size_t> function_call;
  std::optional<std::size_t> function_delete;
  for (std::size_t index = 0; index < function_scan.instructions().size(); ++index) {
    const Instruction& instruction = function_scan.instructions()[index];
    if (!function_close.has_value() &&
        std::holds_alternative<CloseCursorInstruction>(instruction)) {
      function_close = index;
    }
    if (!function_call.has_value() && std::holds_alternative<CallScalarInstruction>(instruction)) {
      function_call = index;
    }
    if (!function_delete.has_value() &&
        std::holds_alternative<DeleteCurrentTableInstruction>(instruction)) {
      function_delete = index;
    }
  }
  EXPECT_LT(TakeOptional(function_call, "missing function scan call"),
            TakeOptional(function_delete, "missing function scan delete"));
  EXPECT_LT(TakeOptional(function_delete, "missing function scan delete"),
            TakeOptional(function_close, "missing function scan cursor close"));
}

TEST(DeleteLowering, ExecutesExactAndScanDeletesWithStatementRollback) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto insert_item = [&](std::int64_t rowid, std::string name, std::int64_t score) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(SqlValue::Text(std::move(name)));
    parameters.push_back(SqlValue::Integer(score));
    return TakeValue(ExecuteMutationProgram(insert, vfs, parameters));
  };
  static_cast<void>(insert_item(1, "alpha", 1));
  static_cast<void>(insert_item(2, "beta", 2));
  static_cast<void>(insert_item(3, "gamma", 3));
  static_cast<void>(insert_item(4, "beta", 4));

  const BytecodeProgram exact =
      LowerMutationOrThrow("DELETE FROM Items WHERE id=?1 AND Name=?2", catalog);
  std::vector<SqlValue> exact_parameters;
  exact_parameters.push_back(SqlValue::Integer(2));
  exact_parameters.push_back(SqlValue::Text("beta"));
  const MutationOutcome exact_outcome =
      TakeValue(ExecuteMutationProgram(exact, vfs, exact_parameters));
  EXPECT_EQ(1U, exact_outcome.changes);
  EXPECT_FALSE(exact_outcome.last_insert_rowid.has_value());

  std::vector<SqlValue> rejected_parameters;
  rejected_parameters.push_back(SqlValue::Integer(3));
  rejected_parameters.push_back(SqlValue::Text("not-gamma"));
  const MutationOutcome rejected =
      TakeValue(ExecuteMutationProgram(exact, vfs, rejected_parameters));
  EXPECT_EQ(0U, rejected.changes);

  std::vector<SqlValue> invalid_key_parameters;
  invalid_key_parameters.push_back(SqlValue::Text("not-rowid"));
  invalid_key_parameters.push_back(SqlValue::Text("alpha"));
  const MutationOutcome invalid_key =
      TakeValue(ExecuteMutationProgram(exact, vfs, invalid_key_parameters));
  EXPECT_EQ(0U, invalid_key.changes);

  const BytecodeProgram scan = LowerMutationOrThrow("DELETE FROM Items WHERE Score>=?1", catalog);
  std::vector<SqlValue> scan_parameters;
  scan_parameters.push_back(SqlValue::Integer(3));
  const MutationOutcome scan_outcome =
      TakeValue(ExecuteMutationProgram(scan, vfs, scan_parameters));
  EXPECT_EQ(2U, scan_outcome.changes);

  callback_count = 0;
  const BytecodeProgram guarded = LowerMutationOrThrow(
      "DELETE FROM Items WHERE stable_guard(?1)=0 AND failing()", catalog, custom.Binder());
  std::vector<SqlValue> guard_parameters;
  guard_parameters.push_back(SqlValue::Integer(1));
  const MutationOutcome guard_outcome =
      TakeValue(ExecuteMutationProgram(guarded, vfs, guard_parameters, custom.Vm()));
  EXPECT_EQ(0U, guard_outcome.changes);
  EXPECT_EQ(0U, callback_count);

  const auto remaining = ReadMutationRows(vfs);
  ASSERT_EQ(1U, remaining.size());
  EXPECT_EQ(1, remaining[0].first);
  EXPECT_EQ("alpha", TextBytes(remaining[0].second[1]));

  const BytecodeProgram plain_insert =
      LowerMutationOrThrow("INSERT INTO Plain(rowid,Value) VALUES(?1,?2)", catalog);
  const auto insert_plain = [&](std::int64_t rowid, std::string value) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(SqlValue::Text(std::move(value)));
    return TakeValue(ExecuteMutationProgram(plain_insert, vfs, parameters));
  };
  static_cast<void>(insert_plain(5, "five"));
  static_cast<void>(insert_plain(6, "six"));

  const BytecodeProgram plain_exact =
      LowerMutationOrThrow("DELETE FROM Plain WHERE rowid=?1", catalog);
  std::vector<SqlValue> plain_key;
  plain_key.push_back(SqlValue::Integer(5));
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(plain_exact, vfs, plain_key)).changes);
  const BytecodeProgram plain_scan = LowerMutationOrThrow("DELETE FROM Plain", catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(plain_scan, vfs)).changes);
  EXPECT_TRUE(ReadMutationRows(vfs, PageNumber{3}).empty());

  test::WritePagerFixedVfs rollback_vfs{false};
  InitializeMutationDatabase(rollback_vfs);
  const auto seed_rollback = [&](std::int64_t rowid, std::string name) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(SqlValue::Text(std::move(name)));
    parameters.push_back(SqlValue::Integer(rowid));
    return TakeValue(ExecuteMutationProgram(insert, rollback_vfs, parameters));
  };
  static_cast<void>(seed_rollback(1, "first"));
  static_cast<void>(seed_rollback(2, "second"));

  callback_count = 0;
  const BytecodeProgram failing = LowerMutationOrThrow(
      "DELETE FROM Items WHERE fail_after_one(Score)", catalog, custom.Binder());
  const Result<MutationOutcome> failed =
      ExecuteMutationProgram(failing, rollback_vfs, {}, custom.Vm());
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(2U, callback_count);

  const auto restored = ReadMutationRows(rollback_vfs);
  ASSERT_EQ(2U, restored.size());
  EXPECT_EQ(1, restored[0].first);
  EXPECT_EQ(2, restored[1].first);
}

TEST(DeleteLowering, ShortCircuitsDeadLogicalPredicateBranches) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  for (std::int64_t rowid = 1; rowid <= 3; ++rowid) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(SqlValue::Text("row-" + std::to_string(rowid)));
    parameters.push_back(SqlValue::Integer(rowid));
    static_cast<void>(TakeValue(ExecuteMutationProgram(insert, vfs, parameters)));
  }

  callback_count = 0;
  const BytecodeProgram remove =
      LowerMutationOrThrow("DELETE FROM Items WHERE id>0 OR failing()", catalog, custom.Binder());
  const MutationOutcome outcome = TakeValue(ExecuteMutationProgram(remove, vfs, {}, custom.Vm()));
  EXPECT_EQ(3U, outcome.changes);
  EXPECT_EQ(0U, callback_count);
  EXPECT_TRUE(ReadMutationRows(vfs).empty());
}

TEST(UpdateLowering, EmitsEmptyExactAndSafeStableRowidScanPrograms) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;

  const BytecodeProgram empty =
      LowerMutationOrThrow("UPDATE Items SET Name='unused' WHERE 0", catalog);
  EXPECT_EQ(ProgramStatementKind::Update, empty.statement_kind());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, empty.rollback_mode());
  EXPECT_EQ((ProgramWriteEffects{true, true}), empty.write_effects());
  EXPECT_TRUE(empty.uses_statement_journal());
  EXPECT_EQ(1U, empty.cursors().size());
  EXPECT_EQ(1U, empty.write_cursors().size());
  EXPECT_TRUE(std::ranges::any_of(empty.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<UpdateCurrentTableInstruction>(instruction);
  }));

  const BytecodeProgram exact =
      LowerMutationOrThrow("UPDATE Items SET Name=?1 WHERE id=?2", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, exact.rollback_mode());
  EXPECT_TRUE(std::ranges::any_of(exact.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<UpdateTableInstruction>(instruction);
  }));

  const BytecodeProgram moving =
      LowerMutationOrThrow("UPDATE Items SET id=?1 WHERE id=?2", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, moving.rollback_mode());
  EXPECT_TRUE(std::ranges::any_of(moving.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<MustBeIntegerInstruction>(instruction);
  }));

  const BytecodeProgram scan =
      LowerMutationOrThrow("UPDATE Items SET Name=Name||?1 WHERE Score>=?2", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, scan.rollback_mode());
  bool mutation_open = false;
  bool update = false;
  for (const Instruction& instruction : scan.instructions()) {
    mutation_open =
        mutation_open || std::holds_alternative<OpenMutationCursorInstruction>(instruction);
    if (const auto* seek = std::get_if<SeekRowIdInstruction>(&instruction); seek != nullptr) {
      EXPECT_NE(RowIdSeekMode::Greater, seek->mode);
    }
    EXPECT_FALSE(std::holds_alternative<UpdateTableInstruction>(instruction));
    update = update || std::holds_alternative<UpdateCurrentTableInstruction>(instruction);
  }
  EXPECT_TRUE(mutation_open);
  EXPECT_TRUE(update);

  const BytecodeProgram function_scan = LowerMutationOrThrow(
      "UPDATE Items SET Name=volatile_counter() WHERE Score>=0", catalog, custom.Binder());
  std::optional<std::size_t> close;
  std::optional<std::size_t> call;
  std::optional<std::size_t> update_index;
  for (std::size_t index = 0; index < function_scan.instructions().size(); ++index) {
    const Instruction& instruction = function_scan.instructions()[index];
    if (!close.has_value() && std::holds_alternative<CloseCursorInstruction>(instruction)) {
      close = index;
    }
    if (!call.has_value() && std::holds_alternative<CallScalarInstruction>(instruction)) {
      call = index;
    }
    if (!update_index.has_value() &&
        std::holds_alternative<UpdateCurrentTableInstruction>(instruction)) {
      update_index = index;
    }
  }
  EXPECT_LT(TakeOptional(call, "missing UPDATE assignment call"),
            TakeOptional(update_index, "missing UPDATE current mutation"));
  EXPECT_LT(TakeOptional(update_index, "missing UPDATE current mutation"),
            TakeOptional(close, "missing UPDATE mutation cursor close"));

  const BytecodeProgram moving_scan =
      LowerMutationOrThrow("UPDATE Items SET id=id+10 WHERE Score>=?1", catalog);
  EXPECT_EQ(ProgramRollbackMode::StatementScope, moving_scan.rollback_mode());
  const auto kinds = InstructionKinds(moving_scan);
  const auto has_kind = [&](InstructionKind kind) {
    return std::ranges::find(kinds, kind) != kinds.end();
  };
  EXPECT_TRUE(has_kind(InstructionKind::ClearRowIdList));
  EXPECT_TRUE(has_kind(InstructionKind::AppendRowIdList));
  EXPECT_TRUE(has_kind(InstructionKind::RewindRowIdList));
  EXPECT_TRUE(has_kind(InstructionKind::NextRowIdList));
  EXPECT_TRUE(has_kind(InstructionKind::UpdateTable));
  EXPECT_FALSE(has_kind(InstructionKind::UpdateCurrentTable));
}

TEST(UpdateLowering, ExecutesAssignmentsRowidMovesAndStatementRollback) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);

  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto insert_item = [&](test::WritePagerFixedVfs& target_vfs, std::int64_t rowid,
                               std::string name, std::int64_t score) {
    std::vector<SqlValue> parameters;
    parameters.push_back(SqlValue::Integer(rowid));
    parameters.push_back(SqlValue::Text(std::move(name)));
    parameters.push_back(SqlValue::Integer(score));
    return TakeValue(ExecuteMutationProgram(insert, target_vfs, parameters));
  };
  static_cast<void>(insert_item(vfs, 1, "alpha", 1));
  static_cast<void>(insert_item(vfs, 2, "beta", 2));
  static_cast<void>(insert_item(vfs, 3, "gamma", 3));

  const BytecodeProgram exact =
      LowerMutationOrThrow("UPDATE Items SET Name=?1 WHERE id=?2", catalog);
  std::vector<SqlValue> exact_parameters;
  exact_parameters.push_back(SqlValue::Integer(42));
  exact_parameters.push_back(SqlValue::Integer(2));
  const MutationOutcome exact_outcome =
      TakeValue(ExecuteMutationProgram(exact, vfs, exact_parameters));
  EXPECT_EQ(1U, exact_outcome.changes);
  EXPECT_FALSE(exact_outcome.last_insert_rowid.has_value());

  const BytecodeProgram move = LowerMutationOrThrow("UPDATE Items SET id=?1 WHERE id=?2", catalog);
  std::vector<SqlValue> move_parameters;
  move_parameters.push_back(SqlValue::Text("5"));
  move_parameters.push_back(SqlValue::Integer(3));
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(move, vfs, move_parameters)).changes);

  callback_count = 0;
  const BytecodeProgram duplicates = LowerMutationOrThrow(
      "UPDATE Items SET Name=volatile_counter(),name=volatile_counter() WHERE id=1", catalog,
      custom.Binder());
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(duplicates, vfs, {}, custom.Vm())).changes);
  EXPECT_EQ(1U, callback_count);

  const BytecodeProgram scan =
      LowerMutationOrThrow("UPDATE Items SET Score=Score+10 WHERE Score>=?1", catalog);
  std::vector<SqlValue> scan_parameters;
  scan_parameters.push_back(SqlValue::Integer(2));
  EXPECT_EQ(2U, TakeValue(ExecuteMutationProgram(scan, vfs, scan_parameters)).changes);

  std::vector<SqlValue> conflict_parameters;
  conflict_parameters.push_back(SqlValue::Integer(2));
  conflict_parameters.push_back(SqlValue::Integer(1));
  const Result<MutationOutcome> conflict = ExecuteMutationProgram(move, vfs, conflict_parameters);
  ASSERT_FALSE(conflict.has_value());
  EXPECT_EQ(ErrorCode::Constraint, conflict.error().code());

  std::vector<SqlValue> null_parameters;
  null_parameters.emplace_back();
  null_parameters.push_back(SqlValue::Integer(1));
  const Result<MutationOutcome> null_rowid = ExecuteMutationProgram(move, vfs, null_parameters);
  ASSERT_FALSE(null_rowid.has_value());
  EXPECT_EQ(ErrorCode::TypeMismatch, null_rowid.error().code());

  std::vector<SqlValue> missing_parameters;
  missing_parameters.push_back(SqlValue::Text("missing"));
  missing_parameters.push_back(SqlValue::Integer(99));
  EXPECT_EQ(0U, TakeValue(ExecuteMutationProgram(exact, vfs, missing_parameters)).changes);

  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(1, rows[0].first);
  EXPECT_EQ("1", TextBytes(rows[0].second[1]));
  EXPECT_EQ(1, rows[0].second[2].integer_value());
  EXPECT_EQ(2, rows[1].first);
  EXPECT_EQ("42", TextBytes(rows[1].second[1]));
  EXPECT_EQ(12, rows[1].second[2].integer_value());
  EXPECT_EQ(5, rows[2].first);
  EXPECT_EQ("gamma", TextBytes(rows[2].second[1]));
  EXPECT_EQ(13, rows[2].second[2].integer_value());

  const BytecodeProgram plain_insert =
      LowerMutationOrThrow("INSERT INTO Plain(rowid,Value) VALUES(?1,?2)", catalog);
  std::vector<SqlValue> plain_insert_parameters;
  plain_insert_parameters.push_back(SqlValue::Integer(5));
  plain_insert_parameters.push_back(SqlValue::Text("five"));
  static_cast<void>(TakeValue(ExecuteMutationProgram(plain_insert, vfs, plain_insert_parameters)));
  const BytecodeProgram plain_update =
      LowerMutationOrThrow("UPDATE Plain SET Value=?1 WHERE rowid=?2", catalog);
  std::vector<SqlValue> plain_update_parameters;
  plain_update_parameters.push_back(SqlValue::Integer(42));
  plain_update_parameters.push_back(SqlValue::Integer(5));
  EXPECT_EQ(1U,
            TakeValue(ExecuteMutationProgram(plain_update, vfs, plain_update_parameters)).changes);
  const BytecodeProgram plain_move =
      LowerMutationOrThrow("UPDATE Plain SET rowid=?1 WHERE rowid=?2", catalog);
  std::vector<SqlValue> plain_move_parameters;
  plain_move_parameters.push_back(SqlValue::Integer(6));
  plain_move_parameters.push_back(SqlValue::Integer(5));
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(plain_move, vfs, plain_move_parameters)).changes);
  const auto plain_rows = ReadMutationRows(vfs, PageNumber{3});
  ASSERT_EQ(1U, plain_rows.size());
  EXPECT_EQ(6, plain_rows[0].first);
  EXPECT_EQ("42", TextBytes(plain_rows[0].second[0]));

  test::WritePagerFixedVfs moving_vfs{false};
  InitializeMutationDatabase(moving_vfs);
  static_cast<void>(insert_item(moving_vfs, 1, "one", 1));
  static_cast<void>(insert_item(moving_vfs, 2, "two", 2));
  static_cast<void>(insert_item(moving_vfs, 3, "three", 3));
  const BytecodeProgram moving_scan =
      LowerMutationOrThrow("UPDATE Items SET id=id+10,Name=Name||'x' WHERE Score>=1", catalog);
  EXPECT_EQ(3U, TakeValue(ExecuteMutationProgram(moving_scan, moving_vfs)).changes);
  const auto moved_rows = ReadMutationRows(moving_vfs);
  ASSERT_EQ(3U, moved_rows.size());
  EXPECT_EQ(11, moved_rows[0].first);
  EXPECT_EQ("onex", TextBytes(moved_rows[0].second[1]));
  EXPECT_EQ(12, moved_rows[1].first);
  EXPECT_EQ("twox", TextBytes(moved_rows[1].second[1]));
  EXPECT_EQ(13, moved_rows[2].first);
  EXPECT_EQ("threex", TextBytes(moved_rows[2].second[1]));

  test::WritePagerFixedVfs conflict_vfs{false};
  InitializeMutationDatabase(conflict_vfs);
  static_cast<void>(insert_item(conflict_vfs, 1, "one", 1));
  static_cast<void>(insert_item(conflict_vfs, 2, "two", 2));
  const BytecodeProgram moving_conflict = LowerMutationOrThrow("UPDATE Items SET id=id+1", catalog);
  const Result<MutationOutcome> moving_conflict_result =
      ExecuteMutationProgram(moving_conflict, conflict_vfs);
  ASSERT_FALSE(moving_conflict_result.has_value());
  EXPECT_EQ(ErrorCode::Constraint, moving_conflict_result.error().code());
  const auto conflict_rows = ReadMutationRows(conflict_vfs);
  ASSERT_EQ(2U, conflict_rows.size());
  EXPECT_EQ(1, conflict_rows[0].first);
  EXPECT_EQ(2, conflict_rows[1].first);

  test::WritePagerFixedVfs collection_failure_vfs{false};
  InitializeMutationDatabase(collection_failure_vfs);
  static_cast<void>(insert_item(collection_failure_vfs, 1, "one", 1));
  static_cast<void>(insert_item(collection_failure_vfs, 2, "two", 2));
  callback_count = 0;
  const BytecodeProgram collection_failure = LowerMutationOrThrow(
      "UPDATE Items SET id=id+10 WHERE fail_after_one(Score)", catalog, custom.Binder());
  const Result<MutationOutcome> collection_failed =
      ExecuteMutationProgram(collection_failure, collection_failure_vfs, {}, custom.Vm());
  ASSERT_FALSE(collection_failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, collection_failed.error().code());
  EXPECT_EQ(2U, callback_count);
  const auto collection_restored = ReadMutationRows(collection_failure_vfs);
  ASSERT_EQ(2U, collection_restored.size());
  EXPECT_EQ(1, collection_restored[0].first);
  EXPECT_EQ(2, collection_restored[1].first);

  test::WritePagerFixedVfs moving_failure_vfs{false};
  InitializeMutationDatabase(moving_failure_vfs);
  static_cast<void>(insert_item(moving_failure_vfs, 1, "one", 1));
  static_cast<void>(insert_item(moving_failure_vfs, 2, "two", 2));
  callback_count = 0;
  const BytecodeProgram moving_failure = LowerMutationOrThrow(
      "UPDATE Items SET id=id+10,Name=fail_after_one(Name)", catalog, custom.Binder());
  const Result<MutationOutcome> moving_failed =
      ExecuteMutationProgram(moving_failure, moving_failure_vfs, {}, custom.Vm());
  ASSERT_FALSE(moving_failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, moving_failed.error().code());
  EXPECT_EQ(2U, callback_count);
  const auto moving_restored = ReadMutationRows(moving_failure_vfs);
  ASSERT_EQ(2U, moving_restored.size());
  EXPECT_EQ(1, moving_restored[0].first);
  EXPECT_EQ("one", TextBytes(moving_restored[0].second[1]));
  EXPECT_EQ(2, moving_restored[1].first);
  EXPECT_EQ("two", TextBytes(moving_restored[1].second[1]));

  test::WritePagerFixedVfs rollback_vfs{false};
  InitializeMutationDatabase(rollback_vfs);
  static_cast<void>(insert_item(rollback_vfs, 1, "first", 1));
  static_cast<void>(insert_item(rollback_vfs, 2, "second", 2));
  callback_count = 0;
  const BytecodeProgram failing =
      LowerMutationOrThrow("UPDATE Items SET Name=fail_after_one(Name)", catalog, custom.Binder());
  const Result<MutationOutcome> failed =
      ExecuteMutationProgram(failing, rollback_vfs, {}, custom.Vm());
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(2U, callback_count);
  const auto restored = ReadMutationRows(rollback_vfs);
  ASSERT_EQ(2U, restored.size());
  EXPECT_EQ("first", TextBytes(restored[0].second[1]));
  EXPECT_EQ("second", TextBytes(restored[1].second[1]));
}

TEST(CreateTableLowering, EmitsSchemaMutationAndNoOpPrograms) {
  const CatalogSnapshotPtr catalog = EmptyCatalog();
  const BytecodeProgram program = LowerMutationOrThrow(
      "CREATE TABLE main.NewItems("
      "id INTEGER PRIMARY KEY, "
      "Name TEXT NOT NULL DEFAULT 'seed'"
      ")",
      catalog);
  EXPECT_EQ(ProgramStatementKind::CreateTable, program.statement_kind());
  EXPECT_EQ(ProgramTransactionAccess::Write, program.transaction_access());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, program.rollback_mode());
  EXPECT_FALSE(program.mutation_result().publishes_changes);
  EXPECT_FALSE(program.mutation_result().publishes_last_insert_rowid);
  EXPECT_EQ(8U, program.register_count());
  ASSERT_EQ(1U, program.write_cursors().size());
  const WriteCursorDescriptor& schema = program.write_cursor(WriteCursorId{0});
  EXPECT_EQ(RootPageNumber{1}, schema.root_page);
  ASSERT_EQ(5U, schema.columns.size());
  EXPECT_EQ(TypeAffinity::Integer, schema.columns[3].affinity);
  EXPECT_FALSE(schema.rowid_alias.has_value());
  EXPECT_EQ((std::vector{
                InstructionKind::EnsureDatabaseInitialized,
                InstructionKind::CreateTableRoot,
                InstructionKind::LoadConstant,
                InstructionKind::LoadConstant,
                InstructionKind::LoadConstant,
                InstructionKind::LoadConstant,
                InstructionKind::LoadConstant,
                InstructionKind::OpenWrite,
                InstructionKind::ResolveInsertRowId,
                InstructionKind::BuildTableRecord,
                InstructionKind::InsertTable,
                InstructionKind::CloseWrite,
                InstructionKind::IncrementSchemaCookie,
                InstructionKind::Halt,
            }),
            InstructionKinds(program));

  const CatalogSnapshotPtr existing = MutationCatalog();
  const BytecodeProgram no_op =
      LowerMutationOrThrow("CREATE TABLE IF NOT EXISTS Items(a UNIQUE)", existing);
  EXPECT_EQ(ProgramStatementKind::CreateTable, no_op.statement_kind());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, no_op.rollback_mode());
  EXPECT_EQ(ProgramTransactionAccess::Read, no_op.transaction_access());
  EXPECT_FALSE(no_op.read_only());
  EXPECT_TRUE(no_op.requires_database_snapshot());
  EXPECT_EQ(MutationResultMetadata{}, no_op.mutation_result());
  EXPECT_EQ(ProgramWriteEffects{}, no_op.write_effects());
  EXPECT_FALSE(no_op.uses_statement_journal());
  EXPECT_EQ(existing->version().schema_cookie, no_op.schema_version().schema_cookie);
  EXPECT_EQ(existing->version().generation, no_op.schema_version().generation);
  EXPECT_EQ(0U, no_op.register_count());
  EXPECT_TRUE(no_op.constants().empty());
  EXPECT_TRUE(no_op.write_cursors().empty());
  EXPECT_EQ((std::vector{InstructionKind::Halt}), InstructionKinds(no_op));
}

TEST(CreateTableLowering, WritesLoadableCanonicalSchema) {
  const CatalogSnapshotPtr catalog = EmptyCatalog();
  test::WritePagerFixedVfs vfs{false};
  const BytecodeProgram program = LowerMutationOrThrow(
      "CREATE TABLE main.NewItems("
      "id INTEGER PRIMARY KEY, "
      "Name TEXT NOT NULL DEFAULT 'seed'"
      ")",
      catalog);
  CatalogSnapshotPtr candidate;
  {
    std::unique_ptr<BtreeDatabase> active_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, active_database);
    BtreeDatabase* const database_identity = active_database.get();
    TransactionCoordinator coordinator =
        TakeValue(TransactionCoordinator::Open(std::move(active_database)));
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::StatementScope,
        }));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 11}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(0U, vm.change_count());
    EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
    RequireStatus(vm.DetachExecutionContext());
    candidate = TakeValue(LoadCatalog(*database_identity, CatalogLoadOptions{.generation = 12}));
    RequireStatus(statement.Succeed());
  }

  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr durable =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 12}));
  const auto expect_catalog = [&](const CatalogSnapshotPtr& loaded) {
    EXPECT_EQ((CatalogVersion{.schema_cookie = 1, .generation = 12}), loaded->version());
    const std::optional<TableId> table_id = loaded->FindTable("newitems");
    ASSERT_TRUE(table_id.has_value());
    const CatalogTable& table = loaded->table(TakeOptional(table_id, "missing created table"));
    EXPECT_EQ(RootPageId{2}, table.root_page);
    ASSERT_EQ(2U, table.columns.size());
    EXPECT_EQ(std::optional<ColumnId>{ColumnId{0}}, table.rowid_alias);
    ASSERT_NE(nullptr, table.columns[1].missing_record_value);
    EXPECT_EQ("seed", TextBytes(*table.columns[1].missing_record_value));
    EXPECT_EQ("CREATE TABLE NewItems(id INTEGER PRIMARY KEY, Name TEXT NOT NULL DEFAULT 'seed')",
              loaded->definition(table.definition).source().bytes());
  };
  expect_catalog(candidate);
  expect_catalog(durable);
  RequireStatus(pager->EndRead());
}

TEST(CreateIndexLowering, SortsLogicalKeysBeforePopulation) {
  const BytecodeProgram program = LowerMutationOrThrow(
      "CREATE UNIQUE INDEX items_name_score ON Items(Name COLLATE NOCASE DESC,Score)",
      CreateIndexCatalog());
  ASSERT_EQ(1U, program.sorters().size());
  const OrderingRecordDescriptor& sorter = program.sorters()[0];
  EXPECT_EQ(std::optional{WriteCursorId{1}}, sorter.index_refill_cursor);
  EXPECT_EQ(3U, sorter.field_count);
  EXPECT_EQ(2U, sorter.key_field_count);
  ASSERT_EQ(2U, sorter.key_columns.size());
  EXPECT_EQ("NOCASE", program.symbol(sorter.key_columns[0].collation));
  EXPECT_EQ(BytecodeSortOrder::Descending, sorter.key_columns[0].order);
  EXPECT_EQ(BytecodeNullPlacement::Last, sorter.key_columns[0].null_placement);
  EXPECT_EQ("BINARY", program.symbol(sorter.key_columns[1].collation));
  EXPECT_EQ(BytecodeSortOrder::Ascending, sorter.key_columns[1].order);
  EXPECT_TRUE(program.write_effects().multi_write);
  EXPECT_TRUE(program.write_effects().may_abort);
  const auto kinds = InstructionKinds(program);
  EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::OpenSorter));
  EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::InsertSorter));
  EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::RewindSorter));
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::InsertIndex));
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::CheckUniqueIndex));
}
}  // namespace
}  // namespace modern_sqlite
