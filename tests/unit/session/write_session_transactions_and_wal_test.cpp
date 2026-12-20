#include "tests/unit/session/write_session_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace write_session_test_support;

TEST(WriteSession, RollsBackFailedUniqueIndexPopulation) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1,'same')");
  ExecuteDone(session, "INSERT INTO Items VALUES(2,'same')");

  WriteStatement unique = PrepareOne(session, "CREATE UNIQUE INDEX items_name ON Items(Name)");
  const auto failed = unique.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Constraint, failed.error().code());
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(2, session.last_insert_rowid());
  EXPECT_TRUE(QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='items_name'").empty());
  EXPECT_EQ(2U, QueryRows(session, "SELECT id FROM Items").size());

  ExecuteDone(session, "CREATE INDEX items_name ON Items(Name)");
  EXPECT_EQ(1U,
            QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='items_name'").size());
}

TEST(WriteSession, AnalyzesIndexPrefixesAndPublishesStatistics) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Score INT)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1,'a',1)");
  ExecuteDone(session, "INSERT INTO Items VALUES(2,'A',2)");
  ExecuteDone(session, "INSERT INTO Items VALUES(3,'b',3)");
  ExecuteDone(session, "INSERT INTO Items VALUES(4,NULL,4)");
  ExecuteDone(session, "INSERT INTO Items VALUES(5,NULL,5)");
  ExecuteDone(session, "CREATE INDEX items_name_score ON Items(Name COLLATE NOCASE DESC,Score)");

  ExecuteDone(session, "ANALYZE items_name_score");
  EXPECT_EQ(1U, session.changes());
  const auto rows =
      QueryRows(session, "SELECT tbl,idx,stat FROM sqlite_stat1 WHERE idx='items_name_score'");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("Items", Text(rows[0][0]));
  EXPECT_EQ("items_name_score", Text(rows[0][1]));
  EXPECT_EQ("5 2 1", Text(rows[0][2]));

  ExecuteDone(session, "CREATE INDEX items_score ON Items(Score DESC)");
  ExecuteDone(session, "INSERT INTO Items VALUES(6,'b',4)");
  ExecuteDone(session, "ANALYZE Items");
  const auto table_rows = QueryRows(session, "SELECT idx,stat FROM sqlite_stat1 WHERE tbl='Items'");
  ASSERT_EQ(2U, table_rows.size());
  EXPECT_EQ("items_name_score", Text(table_rows[0][0]));
  EXPECT_EQ("6 2 1", Text(table_rows[0][1]));
  EXPECT_EQ("items_score", Text(table_rows[1][0]));
  EXPECT_EQ("6 2", Text(table_rows[1][1]));

  ExecuteDone(session, "CREATE TABLE Plain(id INTEGER PRIMARY KEY, Value TEXT)");
  ExecuteDone(session, "CREATE TABLE Empty(id INTEGER PRIMARY KEY)");
  ExecuteDone(session, "CREATE INDEX empty_id ON Empty(id)");
  ExecuteDone(session, "INSERT INTO Plain VALUES(1,'one')");
  ExecuteDone(session, "INSERT INTO Plain VALUES(2,'two')");
  ExecuteDone(session, "INSERT INTO Plain VALUES(3,'three')");
  ExecuteDone(session, "ANALYZE main");
  const auto plain = QueryRows(session, "SELECT idx,stat FROM sqlite_stat1 WHERE tbl='Plain'");
  ASSERT_EQ(1U, plain.size());
  EXPECT_EQ(SqlValueType::Null, plain[0][0].type());
  EXPECT_EQ("3", Text(plain[0][1]));
  EXPECT_TRUE(QueryRows(session, "SELECT stat FROM sqlite_stat1 WHERE tbl='Empty'").empty());

  ExecuteDone(session, "DELETE FROM Items WHERE id=6");
  ExecuteDone(session, "ANALYZE main.items_score");
  const auto score = QueryRows(session, "SELECT stat FROM sqlite_stat1 WHERE idx='items_score'");
  ASSERT_EQ(1U, score.size());
  EXPECT_EQ("5 1", Text(score[0][0]));

  std::unique_ptr<BtreeDatabase> pager_database =
      test::OpenWriteDatabase<BtreeDatabase>(*fixture.vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 101}));
  const IndexId name_index =
      TakeOptional(catalog->FindIndex("items_name_score"), "missing analyzed name index");
  const IndexId score_index =
      TakeOptional(catalog->FindIndex("items_score"), "missing analyzed score index");
  EXPECT_EQ((std::vector<std::uint64_t>{6, 2, 1}),
            catalog->index(name_index).statistics.rows_per_prefix);
  EXPECT_EQ((std::vector<std::uint64_t>{5, 1}),
            catalog->index(score_index).statistics.rows_per_prefix);
  const TableId plain_table =
      TakeOptional(catalog->FindTable("Plain"), "missing analyzed plain table");
  EXPECT_EQ(std::optional<std::uint64_t>{3}, catalog->table(plain_table).statistics.estimated_rows);
  RequireStatus(pager->EndRead());
}

TEST(WriteSession, NormalizesNearUniqueAnalyzeEstimate) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Value INT)");
  for (std::int64_t rowid = 1; rowid <= 11; ++rowid) {
    const std::int64_t value = rowid == 11 ? 10 : rowid;
    ExecuteDone(session, "INSERT INTO Items VALUES(" + std::to_string(rowid) + "," +
                             std::to_string(value) + ")");
  }
  ExecuteDone(session, "CREATE INDEX items_value ON Items(Value)");
  ExecuteDone(session, "ANALYZE items_value");
  const auto rows = QueryRows(session, "SELECT stat FROM sqlite_stat1 WHERE idx='items_value'");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("11 1", Text(rows[0][0]));
}

TEST(WriteSession, UsesNativeUniqueDescendingNullTailAnalyzeShortcut) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(Value INTEGER)");
  ExecuteDone(session, "INSERT INTO Items VALUES(NULL)");
  ExecuteDone(session, "INSERT INTO Items VALUES(NULL)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1)");
  ExecuteDone(session, "CREATE UNIQUE INDEX items_value ON Items(Value DESC)");
  ExecuteDone(session, "ANALYZE items_value");
  const auto rows = QueryRows(session, "SELECT stat FROM sqlite_stat1 WHERE idx='items_value'");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("3 1", Text(rows[0][0]));
  ExecuteDone(session, "CREATE UNIQUE INDEX items_value_asc ON Items(Value)");
  ExecuteDone(session, "ANALYZE items_value_asc");
  const auto ascending =
      QueryRows(session, "SELECT stat FROM sqlite_stat1 WHERE idx='items_value_asc'");
  ASSERT_EQ(1U, ascending.size());
  EXPECT_EQ("3 2", Text(ascending[0][0]));
}

TEST(WriteSession, AnalyzesSingleUniqueNotNullKeyWithoutPreviousFields) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(Value INTEGER NOT NULL)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1)");
  ExecuteDone(session, "INSERT INTO Items VALUES(2)");
  ExecuteDone(session, "INSERT INTO Items VALUES(3)");
  ExecuteDone(session, "CREATE UNIQUE INDEX items_value ON Items(Value)");
  ExecuteDone(session, "ANALYZE items_value");
  const auto rows = QueryRows(session, "SELECT stat FROM sqlite_stat1 WHERE idx='items_value'");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("3 1", Text(rows[0][0]));
}

TEST(WriteSession, RunsSourceFreeProgramsWithoutDatabaseAdmission) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1)");
  WriteStatement scalar = PrepareOne(session, "SELECT ?1");
  const std::size_t reads_before = fixture.vfs->total_database_reads();
  fixture.vfs->FailDatabaseReadAfter(0U, ErrorCode::Io);

  for (const std::int64_t value : {7, 9}) {
    RequireStatus(scalar.Bind(1, SqlValue::Integer(value)));
    EXPECT_EQ(WriteStep::Row, TakeValue(scalar.Step()));
    ASSERT_EQ(1U, scalar.row().size());
    EXPECT_EQ(value, scalar.row()[0].integer_value());
    EXPECT_EQ(WriteStep::Done, TakeValue(scalar.Step()));
    RequireStatus(scalar.Reset());
    EXPECT_EQ(reads_before, fixture.vfs->total_database_reads());
    EXPECT_EQ(1U, session.changes());
    EXPECT_EQ(1, session.last_insert_rowid());
  }
  RequireStatus(scalar.Finalize());

  WriteStatement reader = PrepareOne(session, "SELECT id FROM Items");
  const auto failed = reader.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_EQ(reads_before + 1U, fixture.vfs->total_database_reads());
}

TEST(WriteSession, ExecutesDeferredTransactionCommandsWithoutCatalogReadPreflight) {
  for (const std::string_view sql : {"BEGIN", "SAVEPOINT s"}) {
    SCOPED_TRACE(sql);
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    const std::size_t reads_before = fixture.vfs->total_database_reads();
    fixture.vfs->FailDatabaseReadAfter(0U, ErrorCode::Io);

    ExecuteDone(session, sql);
    EXPECT_FALSE(session.autocommit());
    ExecuteDone(session, "ROLLBACK");
    EXPECT_TRUE(session.autocommit());
    EXPECT_EQ(reads_before, fixture.vfs->total_database_reads());

    WriteStatement reader = PrepareOne(session, "SELECT id FROM Items");
    const auto failed = reader.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_EQ(reads_before + 1U, fixture.vfs->total_database_reads());
  }
}

TEST(WriteSession, BeginsImmediateTransactionsWithOnlyTheirRequiredDatabaseRead) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  const std::size_t reads_before = fixture.vfs->total_database_reads();
  fixture.vfs->FailDatabaseReadAfter(1U, ErrorCode::Io);

  ExecuteDone(session, "BEGIN IMMEDIATE");
  EXPECT_FALSE(session.autocommit());
  EXPECT_EQ(reads_before + 1U, fixture.vfs->total_database_reads());
  ExecuteDone(session, "ROLLBACK");
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(reads_before + 1U, fixture.vfs->total_database_reads());
}

TEST(WriteSession, KeepsSuspendedReadersWhileSourceFreeSortersUseTheirConfiguredStorage) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{WriteSessionOptions{
        .temporary_storage = TemporaryStorageOptions{
            .mode = mode,
            .sorter_memory_threshold =
                mode == TemporaryStoreMode::Memory ? ByteCount{4096} : ByteCount{256}}}};
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    ExecuteDone(session, "INSERT INTO Items VALUES(2)");
    WriteStatement reader = PrepareOne(session, "SELECT id FROM Items ORDER BY id");
    WriteStatement scalar = PrepareOne(session, "VALUES(?1),(?2) UNION ALL SELECT ?3 ORDER BY 1");
    const std::string first(128U, 'a');
    const std::string second(128U, 'b');
    const std::string third(128U, 'c');
    RequireStatus(scalar.Bind(1, SqlValue::Text(second)));
    RequireStatus(scalar.Bind(2, SqlValue::Text(first)));
    RequireStatus(scalar.Bind(3, SqlValue::Text(third)));
    ASSERT_EQ(WriteStep::Row, TakeValue(reader.Step()));
    EXPECT_EQ(1, reader.row()[0].integer_value());
    const std::size_t reads_before = fixture.vfs->total_database_reads();

    ASSERT_EQ(WriteStep::Row, TakeValue(scalar.Step()));
    EXPECT_EQ(first, Text(scalar.row()[0]));
    EXPECT_EQ(mode == TemporaryStoreMode::File, fixture.vfs->pathless_file_present());
    RequireStatus(scalar.Reset());
    EXPECT_FALSE(fixture.vfs->pathless_file_present());
    for (const auto* expected : {&first, &second, &third}) {
      ASSERT_EQ(WriteStep::Row, TakeValue(scalar.Step()));
      EXPECT_EQ(*expected, Text(scalar.row()[0]));
    }
    EXPECT_EQ(WriteStep::Done, TakeValue(scalar.Step()));
    RequireStatus(scalar.Finalize());
    EXPECT_FALSE(fixture.vfs->pathless_file_present());
    EXPECT_EQ(reads_before, fixture.vfs->total_database_reads());

    ASSERT_EQ(WriteStep::Row, TakeValue(reader.Step()));
    EXPECT_EQ(2, reader.row()[0].integer_value());
    EXPECT_EQ(WriteStep::Done, TakeValue(reader.Step()));
    EXPECT_EQ(1U, session.changes());
    EXPECT_EQ(2, session.last_insert_rowid());
  }
}

TEST(WriteSession, DoesNotLetNonReadersFinishAnotherStatementsPendingCommit) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1)");
  WriteStatement insert = PrepareOne(session, "INSERT INTO Items VALUES(2)");
  fixture.vfs->FailNextDatabaseUnlock(DatabaseLock::None, ErrorCode::Io);
  const auto failed = insert.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  const std::size_t reads_before = fixture.vfs->total_database_reads();
  const std::size_t writes_before = fixture.vfs->total_database_writes();
  const std::size_t deletes_before = fixture.vfs->total_journal_deletes();

  WriteStatement scalar = PrepareOne(session, "SELECT 7");
  const auto blocked = scalar.Step();
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::Misuse, blocked.error().code());
  EXPECT_EQ("transaction cleanup must finish before a new statement", blocked.error().message());
  EXPECT_EQ(reads_before, fixture.vfs->total_database_reads());
  EXPECT_EQ(writes_before, fixture.vfs->total_database_writes());
  EXPECT_EQ(deletes_before, fixture.vfs->total_journal_deletes());

  for (const auto* const sql : {"CREATE TABLE IF NOT EXISTS Items(id INTEGER)",
                                "CREATE INDEX IF NOT EXISTS absent ON Items(id)"}) {
    WriteStatement ddl = PrepareOne(session, sql);
    const auto blocked_ddl = ddl.Step();
    ASSERT_FALSE(blocked_ddl.has_value());
    EXPECT_EQ(ErrorCode::Misuse, blocked_ddl.error().code());
    EXPECT_EQ(reads_before, fixture.vfs->total_database_reads());
    EXPECT_EQ(writes_before, fixture.vfs->total_database_writes());
    EXPECT_EQ(deletes_before, fixture.vfs->total_journal_deletes());
  }

  const auto reset = insert.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(ErrorCode::Io, reset.error().code());
  EXPECT_EQ(writes_before, fixture.vfs->total_database_writes());
  const auto scalar_reset = scalar.Reset();
  ASSERT_FALSE(scalar_reset.has_value());
  EXPECT_EQ(ErrorCode::Misuse, scalar_reset.error().code());
  ASSERT_EQ(WriteStep::Row, TakeValue(scalar.Step()));
  EXPECT_EQ(7, scalar.row()[0].integer_value());
  EXPECT_EQ(WriteStep::Done, TakeValue(scalar.Step()));
  const auto rows = QueryRows(session, "SELECT id FROM Items ORDER BY id");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
}

TEST(WriteSession, DefersWarmPreparationReadFailuresToExecution) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1)");
  const std::size_t reads_before = fixture.vfs->total_database_reads();
  fixture.vfs->FailDatabaseReadAfter(0U, ErrorCode::Io);

  auto prepared = session.Prepare(Utf8View{"SELECT id FROM Items WHERE id=?1"});
  ASSERT_TRUE(prepared.has_value());
  ASSERT_TRUE(prepared->statement.has_value());
  EXPECT_EQ(reads_before, fixture.vfs->total_database_reads());
  ASSERT_EQ(1U, prepared->statement->result_columns().size());
  ASSERT_EQ(1U, prepared->statement->parameter_count());
  RequireStatus(prepared->statement->Bind(1, SqlValue::Integer(1)));

  const auto failed = prepared->statement->Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_GT(fixture.vfs->total_database_reads(), reads_before);
  const auto finalized = prepared->statement->Finalize();
  ASSERT_FALSE(finalized.has_value());
  EXPECT_EQ(ErrorCode::Io, finalized.error().code());

  WriteStatement retried = PrepareOne(session, "SELECT id FROM Items");
  ASSERT_EQ(WriteStep::Row, TakeValue(retried.Step()));
  EXPECT_EQ(1, retried.row()[0].integer_value());
  RequireStatus(retried.Finalize());
}

TEST(WriteSession, KeepsInitializedSchemasAfterDmlRollback) {
  for (const bool named : {false, true}) {
    SCOPED_TRACE(named);
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "BEGIN");
    if (named) {
      ExecuteDone(session, "SAVEPOINT s");
    }
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    if (named) {
      ExecuteDone(session, "ROLLBACK TO s");
      ExecuteDone(session, "RELEASE s");
      ExecuteDone(session, "COMMIT");
    } else {
      ExecuteDone(session, "ROLLBACK");
    }
    const std::size_t reads_before = fixture.vfs->total_database_reads();
    fixture.vfs->FailDatabaseReadAfter(0U, ErrorCode::Io);
    auto prepared = session.Prepare(Utf8View{"SELECT id FROM Items"});
    ASSERT_TRUE(prepared.has_value());
    ASSERT_TRUE(prepared->statement.has_value());
    EXPECT_EQ(reads_before, fixture.vfs->total_database_reads());
    RequireStatus(prepared->statement->Finalize());
  }
}

TEST(WriteSession, InvalidatesInitializedSchemasAfterDdlRollback) {
  for (const bool named : {false, true}) {
    SCOPED_TRACE(named);
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    WriteStatement retained = PrepareOne(session, "SELECT id FROM Items");
    ExecuteDone(session, "BEGIN");
    if (named) {
      ExecuteDone(session, "SAVEPOINT s");
    }
    ExecuteDone(session, "CREATE TABLE Removed(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, named ? "ROLLBACK TO s" : "ROLLBACK");
    const auto missing = session.Prepare(Utf8View{"SELECT id FROM Removed"});
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(ErrorCode::Generic, missing.error().code());
    EXPECT_EQ(WriteStep::Done, TakeValue(retained.Step()));
    RequireStatus(retained.Finalize());
    if (named) {
      ExecuteDone(session, "ROLLBACK");
    }
  }
}

TEST(WriteSession, ReloadsAfterSchemaRollbackRatherThanUsingRetainedMetadata) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  ExecuteDone(session, "BEGIN");
  ExecuteDone(session, "CREATE TABLE Removed(id INTEGER PRIMARY KEY)");
  ExecuteDone(session, "ROLLBACK");
  fixture.vfs->FailDatabaseReadAfter(0U, ErrorCode::Io);
  const auto failed = session.Prepare(Utf8View{"SELECT id FROM Items"});
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  auto recovered = session.Prepare(Utf8View{"SELECT id FROM Items"});
  ASSERT_TRUE(recovered.has_value());
  ASSERT_TRUE(recovered->statement.has_value());
  RequireStatus(recovered->statement->Finalize());
}

TEST(WriteSession, PreservesExplicitTransactionsAcrossPreparationProbeFailures) {
  for (const ErrorCode failure : {ErrorCode::Io, ErrorCode::OutOfMemory}) {
    SCOPED_TRACE(static_cast<unsigned>(failure));
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "BEGIN");
    fixture.vfs->FailDatabaseReadAfter(0U, failure);
    const auto failed = session.Prepare(Utf8View{"INSERT INTO absent_table VALUES(1)"});
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failure == ErrorCode::OutOfMemory ? ErrorCode::OutOfMemory : ErrorCode::Generic,
              failed.error().code());
    EXPECT_FALSE(session.autocommit());
    WriteStatement valid = PrepareOne(session, "SELECT id FROM Items");
    EXPECT_EQ(WriteStep::Done, TakeValue(valid.Step()));
    RequireStatus(valid.Finalize());
    EXPECT_FALSE(session.autocommit());
    ExecuteDone(session, "ROLLBACK");
  }
}

TEST(WriteSession, RetriesNativeWritableTargetLookupsAfterSchemaChanges) {
  for (const std::string_view sql : {
           "INSERT INTO Added(id) VALUES(?1)",
           "UPDATE Added SET id=?1",
           "DELETE FROM Added WHERE id=?1",
           "CREATE INDEX candidate ON Added(id)",
           "ANALYZE Added",
       }) {
    SCOPED_TRACE(sql);
    SessionFixture fixture;
    ExecuteDone(fixture.Get(), "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    SessionFixture replacement;
    ExecuteDone(replacement.Get(), "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(replacement.Get(), "CREATE TABLE Added(id INTEGER PRIMARY KEY)");
    fixture.vfs->LoadDatabase(replacement.vfs->database_bytes());
    auto prepared = fixture.Get().Prepare(Utf8View{sql});
    ASSERT_TRUE(prepared.has_value());
    ASSERT_TRUE(prepared->statement.has_value());
    RequireStatus(prepared->statement->Finalize());
  }
}

TEST(WriteSession, RetriesExplicitWritableColumnsAfterSchemaChanges) {
  for (const std::string_view sql : {
           "INSERT INTO Items(Added) VALUES(?1)",
           "UPDATE Items SET Added=?1",
           "CREATE INDEX candidate ON Items(Added)",
       }) {
    SCOPED_TRACE(sql);
    SessionFixture fixture;
    ExecuteDone(fixture.Get(), "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    SessionFixture replacement;
    ExecuteDone(replacement.Get(), "CREATE TABLE Items(id INTEGER PRIMARY KEY,Added INT)");
    ExecuteDone(replacement.Get(), "CREATE TABLE Marker(id INTEGER PRIMARY KEY)");
    fixture.vfs->LoadDatabase(replacement.vfs->database_bytes());
    auto prepared = fixture.Get().Prepare(Utf8View{sql});
    ASSERT_TRUE(prepared.has_value());
    ASSERT_TRUE(prepared->statement.has_value());
    RequireStatus(prepared->statement->Finalize());
  }
}

TEST(WriteSession, DistinguishesEarlyTableErrorsFromIndexCollisionProvenance) {
  for (const bool table_error : {false, true}) {
    SCOPED_TRACE(table_error);
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    const std::size_t reads_before = fixture.vfs->total_database_reads();
    fixture.vfs->FailDatabaseReadAfter(0U, ErrorCode::OutOfMemory);
    const auto failed = session.Prepare(
        Utf8View{table_error ? "CREATE TABLE Items(x)" : "CREATE INDEX Items ON Items(id)"});
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(table_error ? ErrorCode::OutOfMemory : ErrorCode::Generic, failed.error().code());
    EXPECT_EQ(reads_before + (table_error ? 1U : 0U), fixture.vfs->total_database_reads());
  }
}

TEST(WriteSession, RetainsCleanupAndInvalidityAfterKnownSchemaProbeFailure) {
  SessionFixture fixture;
  ExecuteDone(fixture.Get(), "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  SessionFixture replacement;
  ExecuteDone(replacement.Get(), "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  ExecuteDone(replacement.Get(), "CREATE TABLE Added(id INTEGER PRIMARY KEY)");
  fixture.vfs->LoadDatabase(replacement.vfs->database_bytes());
  fixture.vfs->FailNextDatabaseUnlock(DatabaseLock::None, ErrorCode::Io);
  const auto failed = fixture.Get().Prepare(Utf8View{"SELECT id FROM Added"});
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  fixture.vfs->FailDatabaseReadAfter(0U, ErrorCode::Io);
  const auto stale = fixture.Get().Prepare(Utf8View{"SELECT id FROM Items"});
  ASSERT_FALSE(stale.has_value());
  EXPECT_EQ(ErrorCode::Io, stale.error().code());
  auto recovered = fixture.Get().Prepare(Utf8View{"SELECT id FROM Added"});
  ASSERT_TRUE(recovered.has_value());
  ASSERT_TRUE(recovered->statement.has_value());
  RequireStatus(recovered->statement->Finalize());
}

TEST(WriteSession, PublishesSchemaBeforeTerminalCleanupCompletes) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  WriteStatement create = PrepareOne(session, "CREATE TABLE Added(id INTEGER PRIMARY KEY)");
  fixture.vfs->FailNextDatabaseUnlock(DatabaseLock::None, ErrorCode::Io);
  const auto failed = create.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  auto visible = session.Prepare(Utf8View{"SELECT id FROM Added"});
  ASSERT_TRUE(visible.has_value());
  ASSERT_TRUE(visible->statement.has_value());
  RequireStatus(visible->statement->Finalize());
  const auto reset = create.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(ErrorCode::Io, reset.error().code());
  RequireStatus(create.Finalize());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM Added").empty());
}

TEST(WriteSession, RepreparesAcrossSchemaChangesAndReloadsRolledBackCatalogs) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1,'one')");
  WriteStatement prepared = PrepareOne(session, "SELECT Name FROM Items WHERE id=1");

  ExecuteDone(session, "BEGIN");
  ExecuteDone(session, "CREATE TABLE Temp(id INTEGER PRIMARY KEY)");
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM Temp").empty());
  EXPECT_EQ(WriteStep::Row, TakeValue(prepared.Step()));
  EXPECT_EQ("one", Text(prepared.row()[0]));
  EXPECT_EQ(WriteStep::Done, TakeValue(prepared.Step()));
  ExecuteDone(session, "ROLLBACK");

  const auto rows = QueryRows(session, "SELECT Name FROM Items WHERE id=1");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("one", Text(rows[0][0]));
  const auto missing = session.Prepare(Utf8View{"SELECT id FROM Temp"});
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(ErrorCode::Generic, missing.error().code());
}

TEST(WriteSession, PreparedStatementsRetainZombieSessionState) {
  std::optional<WriteStatement> survivor;
  {
    auto vfs = std::make_unique<test::WritePagerFixedVfs>(false);
    WriteSession session =
        TakeValue(WriteSession::Open(std::move(vfs), test::kWritePagerDatabasePath));
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1,'one')");
    survivor.emplace(PrepareOne(session, "SELECT Name FROM Items"));
  }

  ASSERT_TRUE(survivor.has_value());
  EXPECT_EQ(WriteStep::Row, TakeValue(survivor->Step()));
  EXPECT_EQ("one", Text(survivor->row()[0]));
  EXPECT_EQ(WriteStep::Done, TakeValue(survivor->Step()));
  RequireStatus(survivor->Finalize());
}

TEST(WriteSession, RetiresImplicitSuccessAfterAutomaticCommitRollback) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1)");
  WriteStatement insert = PrepareOne(session, "INSERT INTO Items VALUES(?1)");
  RequireStatus(insert.Bind(1, SqlValue::Integer(2)));

  fixture.vfs->FailNextDatabaseLock(DatabaseLock::Exclusive, ErrorCode::Busy);
  const auto failed = insert.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Busy, failed.error().code());
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(0U, session.changes());
  EXPECT_EQ(2, session.last_insert_rowid());
  const auto old_rows = QueryRows(session, "SELECT id FROM Items ORDER BY id");
  ASSERT_EQ(1U, old_rows.size());
  EXPECT_EQ(1, old_rows[0][0].integer_value());

  const auto reset = insert.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(ErrorCode::Busy, reset.error().code());
  EXPECT_EQ(failed.error().ToString(), reset.error().ToString());
  ASSERT_TRUE(insert.Bind(1, SqlValue::Integer(2)).has_value());
  EXPECT_EQ(WriteStep::Done, TakeValue(insert.Step()));
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(1U, session.changes());
  const auto retried_rows = QueryRows(session, "SELECT id FROM Items ORDER BY id");
  ASSERT_EQ(2U, retried_rows.size());
  EXPECT_EQ(2, retried_rows[1][0].integer_value());
}

TEST(WriteSession, RebindsAfterRetiredImplicitCompletion) {
  for (const ErrorCode failure : {ErrorCode::Busy, ErrorCode::Io}) {
    SCOPED_TRACE(static_cast<int>(failure));
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    WriteStatement insert = PrepareOne(session, "INSERT INTO Items VALUES(?1)");
    RequireStatus(insert.Bind(1, SqlValue::Integer(2)));
    fixture.vfs->FailNextDatabaseLock(DatabaseLock::Exclusive, failure);
    const auto failed = insert.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failure, failed.error().code());
    EXPECT_EQ(0U, session.changes());

    const auto reset = insert.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(failed.error().ToString(), reset.error().ToString());
    ASSERT_TRUE(insert.Bind(1, SqlValue::Integer(3)).has_value());
    EXPECT_EQ(WriteStep::Done, TakeValue(insert.Step()));
    EXPECT_EQ(3, session.last_insert_rowid());
    EXPECT_EQ(1U, session.changes());
    const auto rows = QueryRows(session, "SELECT id FROM Items ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(3, rows[1][0].integer_value());
  }
}

TEST(WriteSession, ReexecutesAfterRetiredImplicitCompletionWithoutReset) {
  for (const ErrorCode failure : {ErrorCode::Busy, ErrorCode::Io}) {
    SCOPED_TRACE(static_cast<int>(failure));
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    WriteStatement insert = PrepareOne(session, "INSERT INTO Items VALUES(?1)");
    RequireStatus(insert.Bind(1, SqlValue::Integer(2)));
    fixture.vfs->FailNextDatabaseLock(DatabaseLock::Exclusive, failure);
    const auto failed = insert.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failure, failed.error().code());
    EXPECT_EQ(0U, session.changes());
    EXPECT_TRUE(session.autocommit());

    EXPECT_EQ(WriteStep::Done, TakeValue(insert.Step()));
    EXPECT_EQ(1U, session.changes());
    EXPECT_EQ(2, session.last_insert_rowid());
    const auto rows = QueryRows(session, "SELECT id FROM Items ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(2, rows[1][0].integer_value());
  }
}

TEST(WriteSession, FinalizesRetiredImplicitCompletionWithOriginalError) {
  for (const ErrorCode failure : {ErrorCode::Busy, ErrorCode::Io}) {
    SCOPED_TRACE(static_cast<int>(failure));
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    WriteStatement insert = PrepareOne(session, "INSERT INTO Items VALUES(2)");
    fixture.vfs->FailNextDatabaseLock(DatabaseLock::Exclusive, failure);
    const auto failed = insert.Step();
    ASSERT_FALSE(failed.has_value());
    const auto finalized = insert.Finalize();
    ASSERT_FALSE(finalized.has_value());
    EXPECT_EQ(failed.error().ToString(), finalized.error().ToString());
    EXPECT_FALSE(insert.valid());
    EXPECT_EQ(0U, session.changes());
    EXPECT_EQ(2, session.last_insert_rowid());
    EXPECT_TRUE(session.autocommit());
    RequireStatus(insert.Finalize());
    const auto old_rows = QueryRows(session, "SELECT id FROM Items");
    ASSERT_EQ(1U, old_rows.size());
    EXPECT_EQ(1, old_rows[0][0].integer_value());
    ExecuteDone(session, "INSERT INTO Items VALUES(2)");
    EXPECT_EQ(1U, session.changes());
  }
}

TEST(WriteSession, DiscardsRolledBackCatalogCompletionBeforeReexecution) {
  for (const ErrorCode failure : {ErrorCode::Busy, ErrorCode::Io}) {
    SCOPED_TRACE(static_cast<int>(failure));
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    WriteStatement create = PrepareOne(session, "CREATE TABLE New(id INTEGER PRIMARY KEY)");
    fixture.vfs->FailNextDatabaseLock(DatabaseLock::Exclusive, failure);
    const auto failed = create.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failure, failed.error().code());
    EXPECT_TRUE(session.autocommit());
    EXPECT_EQ(1U, session.changes());
    EXPECT_EQ(1, session.last_insert_rowid());
    const auto missing = session.Prepare(Utf8View{"SELECT id FROM New"});
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(ErrorCode::Generic, missing.error().code());

    const auto reset = create.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(failed.error().ToString(), reset.error().ToString());
    EXPECT_EQ(WriteStep::Done, TakeValue(create.Step()));
    EXPECT_EQ(1U, session.changes());
    EXPECT_EQ(1, session.last_insert_rowid());
    EXPECT_TRUE(QueryRows(session, "SELECT id FROM New").empty());
  }
}

TEST(WriteSession, RetainsDurableDmlCompletionAcrossCleanupFailures) {
  for (const DatabaseLock lock : {DatabaseLock::Shared, DatabaseLock::None}) {
    SCOPED_TRACE(static_cast<int>(lock));
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Value INT)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1,10)");
    ExecuteDone(session, "INSERT INTO Items VALUES(2,20)");
    WriteStatement update = PrepareOne(session, "UPDATE Items SET Value=Value+1");
    fixture.vfs->FailNextDatabaseUnlock(lock, ErrorCode::Io);
    const auto failed = update.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_EQ(1U, session.changes());
    const std::size_t writes = fixture.vfs->total_database_writes();

    const auto reset = update.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(failed.error().ToString(), reset.error().ToString());
    EXPECT_EQ(writes, fixture.vfs->total_database_writes());
    EXPECT_TRUE(session.autocommit());
    EXPECT_EQ(2U, session.changes());
    EXPECT_EQ(2, session.last_insert_rowid());
    const auto rows = QueryRows(session, "SELECT Value FROM Items ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(11, rows[0][0].integer_value());
    EXPECT_EQ(21, rows[1][0].integer_value());
    RequireStatus(update.Reset());
  }
}

TEST(WriteSession, RetainsDurableCatalogCompletionAcrossCleanupFailures) {
  for (const DatabaseLock lock : {DatabaseLock::Shared, DatabaseLock::None}) {
    SCOPED_TRACE(static_cast<int>(lock));
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    WriteStatement create = PrepareOne(session, "CREATE TABLE New(id INTEGER PRIMARY KEY)");
    fixture.vfs->FailNextDatabaseUnlock(lock, ErrorCode::Io);
    const auto failed = create.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    const std::size_t writes = fixture.vfs->total_database_writes();

    const auto reset = create.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(failed.error().ToString(), reset.error().ToString());
    EXPECT_EQ(writes, fixture.vfs->total_database_writes());
    EXPECT_TRUE(session.autocommit());
    EXPECT_EQ(1U, session.changes());
    EXPECT_EQ(1, session.last_insert_rowid());
    EXPECT_TRUE(QueryRows(session, "SELECT id FROM New").empty());
    const auto schema = QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='New'");
    ASSERT_EQ(1U, schema.size());
    EXPECT_EQ("New", Text(schema[0][0]));
    RequireStatus(create.Reset());
  }
}

TEST(WriteSession, ClearsEveryRolledBackDmlChangeCount) {
  for (const std::string_view sql :
       {"INSERT INTO Items VALUES(3,30)", "UPDATE Items SET Value=Value+1", "DELETE FROM Items"}) {
    SCOPED_TRACE(sql);
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Value INT)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1,10)");
    ExecuteDone(session, "INSERT INTO Items VALUES(2,20)");
    WriteStatement mutation = PrepareOne(session, sql);
    fixture.vfs->FailNextDatabaseLock(DatabaseLock::Exclusive, ErrorCode::Io);
    const auto failed = mutation.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_TRUE(session.autocommit());
    EXPECT_EQ(0U, session.changes());
    EXPECT_EQ(sql.starts_with("INSERT") ? 3 : 2, session.last_insert_rowid());
    const auto rows = QueryRows(session, "SELECT id,Value FROM Items ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(10, rows[0][1].integer_value());
    EXPECT_EQ(2, rows[1][0].integer_value());
    EXPECT_EQ(20, rows[1][1].integer_value());
  }
}

TEST(WriteSession, RollsBackCommandResourceErrorsBeforeCommitBecomesDurable) {
  for (const ErrorCode failure : {ErrorCode::OutOfMemory, ErrorCode::Full, ErrorCode::Io}) {
    SCOPED_TRACE(static_cast<unsigned>(failure));
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    ExecuteDone(session, "BEGIN");
    ExecuteDone(session, "INSERT INTO Items VALUES(2)");
    WriteStatement commit = PrepareOne(session, "COMMIT");
    fixture.vfs->FailDatabaseWriteAfter(0U, failure);
    const auto failed = commit.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failure, failed.error().code());
    EXPECT_TRUE(session.autocommit());
    const auto reset = commit.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(failure, reset.error().code());
    const auto rows = QueryRows(session, "SELECT id FROM Items");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(1U, session.changes());
    EXPECT_EQ(2, session.last_insert_rowid());
  }
}

TEST(WriteSession, RetainsDurableCommandCleanupAcrossResourceErrors) {
  for (const ErrorCode failure : {ErrorCode::OutOfMemory, ErrorCode::Full, ErrorCode::Io}) {
    SCOPED_TRACE(static_cast<unsigned>(failure));
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    ExecuteDone(session, "BEGIN");
    ExecuteDone(session, "INSERT INTO Items VALUES(2)");
    WriteStatement commit = PrepareOne(session, "COMMIT");
    fixture.vfs->FailNextDatabaseUnlock(DatabaseLock::None, failure);
    const auto failed = commit.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failure, failed.error().code());
    EXPECT_FALSE(session.autocommit());
    const std::size_t writes = fixture.vfs->total_database_writes();
    const std::size_t deletes = fixture.vfs->total_journal_deletes();

    EXPECT_EQ(WriteStep::Done, TakeValue(commit.Step()));
    EXPECT_TRUE(session.autocommit());
    EXPECT_EQ(writes, fixture.vfs->total_database_writes());
    EXPECT_EQ(deletes, fixture.vfs->total_journal_deletes());
    const auto rows = QueryRows(session, "SELECT id FROM Items ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(2, rows[1][0].integer_value());
    EXPECT_EQ(1U, session.changes());
    EXPECT_EQ(2, session.last_insert_rowid());
  }
}

TEST(WriteSession, RetriesTransactionControlCleanupBeforeCatalogRefresh) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  ExecuteDone(session, "BEGIN");
  ExecuteDone(session, "INSERT INTO Items VALUES(1)");

  WriteStatement commit = PrepareOne(session, "COMMIT");
  fixture.vfs->FailNextDatabaseUnlock(DatabaseLock::None, ErrorCode::Io);
  const auto failed = commit.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_EQ(WriteStep::Done, TakeValue(commit.Step()));
  EXPECT_TRUE(session.autocommit());

  const auto rows = QueryRows(session, "SELECT id FROM Items");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
}

TEST(WriteSession, RetriesOnlyPendingFullRollbackCleanupBeforeFreshExecution) {
  for (const auto lock : {DatabaseLock::Shared, DatabaseLock::None}) {
    SCOPED_TRACE(static_cast<int>(lock));
    SessionFixture fixture;
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "BEGIN");
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    auto rollback = PrepareOne(session, "ROLLBACK");
    fixture.vfs->FailNextDatabaseUnlock(lock, ErrorCode::Io);

    const auto first = rollback.Step();

    ASSERT_FALSE(first.has_value());
    EXPECT_EQ(ErrorCode::Io, first.error().code());
    EXPECT_FALSE(session.autocommit());
    const auto deletes = fixture.vfs->total_journal_deletes();
    EXPECT_EQ(WriteStep::Done, TakeValue(rollback.Step()));
    EXPECT_TRUE(session.autocommit());
    EXPECT_EQ(deletes, fixture.vfs->total_journal_deletes());
    EXPECT_TRUE(QueryRows(session, "SELECT id FROM Items").empty());

    const auto fresh = rollback.Step();

    ASSERT_FALSE(fresh.has_value());
    EXPECT_EQ(ErrorCode::Generic, fresh.error().code());
    EXPECT_TRUE(session.autocommit());
  }
}

TEST(WriteSession, RollsBackAbandonedTransactionWhenTheFinalOwnerIsDestroyed) {
  const TemporaryDirectory directory;
  const std::filesystem::path path = directory.DatabasePath();
  {
    WriteSession session = TakeValue(WriteSession::Open(path.string()));
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
    ExecuteDone(session, "BEGIN");
    ExecuteDone(session, "INSERT INTO Items VALUES(1)");
    EXPECT_FALSE(session.autocommit());
  }

  WriteSession reopened = TakeValue(WriteSession::Open(path.string()));
  EXPECT_TRUE(reopened.autocommit());
  EXPECT_TRUE(QueryRows(reopened, "SELECT id FROM Items").empty());
}

TEST(WriteSession, ZeroPinPointLookupsHandleEdgeCasesMutationsAndEarlyReset) {
  WriteSession session = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, k INT, v INT, pad TEXT)");
  ExecuteDone(session, "CREATE INDEX idx_k ON t(k)");
  ExecuteDone(session, "CREATE INDEX idx_k_desc ON t(k DESC)");
  ExecuteDone(session, "BEGIN");
  for (std::int64_t i = 1; i <= 400; ++i) {
    auto ins = PrepareOne(session, "INSERT INTO t VALUES (?1, ?2, ?3, 'pad_text_value')");
    ASSERT_TRUE(ins.TryBindInt64Fast(1, i));
    ASSERT_TRUE(ins.TryBindInt64Fast(2, i * 10));
    ASSERT_TRUE(ins.TryBindInt64Fast(3, i * 100));
    WriteStep step = WriteStep::Done;
    if (!ins.TryStepFast(step)) {
      step = TakeValue(ins.Step());
    }
    ASSERT_EQ(WriteStep::Done, step);
  }
  // Insert duplicate key, REAL key, and NULL key to exercise fallback & mixed-type boundaries.
  ExecuteDone(session, "INSERT INTO t VALUES (401, 2000, 99999, 'dup')");
  ExecuteDone(session, "INSERT INTO t VALUES (402, NULL, 777, 'nullkey')");
  ExecuteDone(session, "INSERT INTO t VALUES (403, 2500.5, 888, 'realkey')");
  ExecuteDone(session, "COMMIT");

  const auto step_fast_or_slow = [](WriteStatement& st) -> WriteStep {
    WriteStep out = WriteStep::Done;
    if (st.TryStepFast(out)) {
      return out;
    }
    return TakeValue(st.Step());
  };

  // 1. Table rowid point lookup: hit, miss, NULL, REAL, early Reset() after kRow.
  auto pt = PrepareOne(session, "SELECT v FROM t WHERE id = ?1");
  ASSERT_TRUE(pt.TryBindInt64Fast(1, 200));
  ASSERT_EQ(WriteStep::Row, step_fast_or_slow(pt));
  EXPECT_EQ(20000, pt.row()[0].integer_value());
  // Early reset without stepping to kDone must clean up fast single-row stream state cleanly.
  RequireStatus(pt.Reset());
  ASSERT_TRUE(pt.TryBindInt64Fast(1, 999999));
  EXPECT_EQ(WriteStep::Done, step_fast_or_slow(pt));
  ASSERT_TRUE(pt.TryResetFast());
  RequireStatus(pt.Bind(1, SqlValue{}));
  EXPECT_EQ(WriteStep::Done, step_fast_or_slow(pt));
  RequireStatus(pt.Reset());
  RequireStatus(pt.Bind(1, SqlValue::Real(200.0)));
  ASSERT_EQ(WriteStep::Row, step_fast_or_slow(pt));
  EXPECT_EQ(20000, pt.row()[0].integer_value());
  EXPECT_EQ(WriteStep::Done, step_fast_or_slow(pt));
  RequireStatus(pt.Reset());

  // 2. Index covering & non-covering point lookup: warm PivotHint, check unique hit, dup fallback,
  //    miss, NULL, and UPDATE invalidating PivotHint.
  auto idx_pt = PrepareOne(session, "SELECT v FROM t WHERE k = ?1");
  for (std::int64_t probe : {10, 100, 500, 1500, 3990, 4000}) {
    ASSERT_TRUE(idx_pt.TryBindInt64Fast(1, probe));
    ASSERT_EQ(WriteStep::Row, step_fast_or_slow(idx_pt));
    EXPECT_EQ(probe * 10, idx_pt.row()[0].integer_value());
    EXPECT_EQ(WriteStep::Done, step_fast_or_slow(idx_pt));
    ASSERT_TRUE(idx_pt.TryResetFast());
  }
  // Duplicate key k=2000 must fall back and return BOTH rows!
  ASSERT_TRUE(idx_pt.TryBindInt64Fast(1, 2000));
  std::vector<std::int64_t> dup_vals;
  while (step_fast_or_slow(idx_pt) == WriteStep::Row) {
    dup_vals.push_back(TakeOptional(idx_pt.row()[0].integer_value(), "expected integer"));
  }
  ASSERT_EQ(2U, dup_vals.size());
  EXPECT_EQ(20000, dup_vals[0]);
  EXPECT_EQ(99999, dup_vals[1]);
  RequireStatus(idx_pt.Reset());

  // Mutate indexed key to verify PivotHint + HeaderHint invalidation!
  ExecuteDone(session, "UPDATE t SET k = 1505, v = 54321 WHERE id = 150");
  ASSERT_TRUE(idx_pt.TryBindInt64Fast(1, 1500));
  EXPECT_EQ(WriteStep::Done, step_fast_or_slow(idx_pt));
  RequireStatus(idx_pt.Reset());
  ASSERT_TRUE(idx_pt.TryBindInt64Fast(1, 1505));
  ASSERT_EQ(WriteStep::Row, step_fast_or_slow(idx_pt));
  EXPECT_EQ(54321, idx_pt.row()[0].integer_value());
  EXPECT_EQ(WriteStep::Done, step_fast_or_slow(idx_pt));
}

TEST(WriteSession, ZeroPinRangeAndJoinAggregatesHandleDuplicatesNullsAndFallbackAtomicity) {
  WriteSession session = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, k INT, v INT)");
  ExecuteDone(session, "CREATE TABLE t2(id INTEGER PRIMARY KEY, k INT, w INT)");
  ExecuteDone(session, "BEGIN");
  std::int64_t expected_range_sum = 0;
  for (std::int64_t i = 1; i <= 500; ++i) {
    const std::int64_t k = (i * 37) % 1000;
    const std::int64_t v = i * 3;
    auto ins = PrepareOne(session, "INSERT INTO t VALUES (?1, ?2, ?3)");
    ASSERT_TRUE(ins.TryBindInt64Fast(1, i));
    ASSERT_TRUE(ins.TryBindInt64Fast(2, k));
    ASSERT_TRUE(ins.TryBindInt64Fast(3, v));
    ASSERT_EQ(WriteStep::Done, TakeValue(ins.Step()));
    if (k >= 200 && k <= 600) {
      expected_range_sum += v;
    }
  }
  ExecuteDone(session, "COMMIT");
  ExecuteDone(session, "CREATE INDEX idx_k ON t(k)");

  const auto range_rows = QueryRows(session, "SELECT sum(v) FROM t WHERE k BETWEEN 200 AND 600");
  ASSERT_EQ(1U, range_rows.size());
  EXPECT_EQ(expected_range_sum, range_rows[0][0].integer_value());

  // Populate t2 with keys (> 1000 so disjoint from the initial 500 rows) that match 0, 1, and
  // multiple rows in t, plus NULL key and a row whose second inner match triggers arithmetic
  // fallback (REAL value in t.v) to verify zero double-count.
  ExecuteDone(session, "INSERT INTO t VALUES (501, 7777, 10)");
  ExecuteDone(session, "INSERT INTO t VALUES (502, 7777, 2.5)");
  ExecuteDone(session, "INSERT INTO t VALUES (503, 8888, 100)");
  ExecuteDone(session, "INSERT INTO t VALUES (504, 8888, 200)");
  ExecuteDone(session, "INSERT INTO t2 VALUES (1, NULL, 50)");
  ExecuteDone(session, "INSERT INTO t2 VALUES (2, 8888, 5)");
  ExecuteDone(session, "INSERT INTO t2 VALUES (3, 7777, 1)");
  ExecuteDone(session, "INSERT INTO t2 VALUES (4, 99999, 7)");

  // Expected join rows:
  //   k=8888 -> (100+5) + (200+5) = 310 (2 rows)
  //   k=7777 -> (10+1)  + (2.5+1) = 14.5 (2 rows)
  //   total count=4, sum=324.5
  const auto join_rows =
      QueryRows(session, "SELECT count(*), sum(t.v + t2.w) FROM t2 JOIN t ON t.k = t2.k");
  ASSERT_EQ(1U, join_rows.size());
  EXPECT_EQ(4, join_rows[0][0].integer_value());
  const auto join_sum = join_rows[0][1].real_value();
  ASSERT_TRUE(join_sum.has_value());
  EXPECT_DOUBLE_EQ(324.5, *join_sum);
}

TEST(WriteSession, FastPointInsertUpdateAndBulkIndexBuildMaintainExactSemantics) {
  // Use 512-byte pages so 1,500 rows exercise height-3 bulk index construction and multi-page
  // rightmost inserts + in-place updates + savepoint rollback.
  WriteSession session = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(session, "PRAGMA page_size = 512");
  ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, k INT, v INT NOT NULL, pad TEXT)");
  ExecuteDone(session, "BEGIN");
  auto ins = PrepareOne(session, "INSERT INTO t VALUES (?1, ?2, ?3, 'pad_payload_text')");
  constexpr std::int64_t kRows = 1500;
  for (std::int64_t i = 1; i <= kRows; ++i) {
    ASSERT_TRUE(ins.TryBindInt64Fast(1, i));
    const std::int64_t k = (i % 9 == 0) ? 0 : ((i % 13 == 0) ? 1 : ((i * 7919) % 500) - 250);
    const std::int64_t v = (i % 5 == 0) ? 127 : ((i % 11 == 0) ? 0 : i * 2);
    ASSERT_TRUE(ins.TryBindInt64Fast(2, k));
    ASSERT_TRUE(ins.TryBindInt64Fast(3, v));
    WriteStep step = WriteStep::Done;
    if (!ins.TryStepFast(step)) {
      step = TakeValue(ins.Step());
    }
    ASSERT_EQ(WriteStep::Done, step);
    if (!ins.TryResetFast()) {
      RequireStatus(ins.Reset());
    }
  }
  // NOT NULL constraint violation on fast-insert-eligible statement must fall back and error.
  ASSERT_TRUE(ins.TryBindInt64Fast(1, kRows + 1));
  ASSERT_TRUE(ins.TryBindInt64Fast(2, 42));
  RequireStatus(ins.Bind(3, SqlValue{}));
  const auto nn_err = ins.Step();
  ASSERT_FALSE(nn_err.has_value());
  EXPECT_EQ(ErrorCode::Constraint, nn_err.error().code());
  const auto nn_reset = ins.Reset();
  ASSERT_FALSE(nn_reset.has_value());
  EXPECT_EQ(ErrorCode::Constraint, nn_reset.error().code());
  ExecuteDone(session, "COMMIT");

  // Build both ASC and DESC indexes via bottom-up bulk builder (height-3 on 512-byte pages!).
  ExecuteDone(session, "CREATE INDEX idx_k_asc ON t(k)");
  ExecuteDone(session, "CREATE INDEX idx_k_desc ON t(k DESC)");

  // Verify UNIQUE violation detection in bulk index builder.
  auto dup_idx = PrepareOne(session, "CREATE UNIQUE INDEX idx_k_uniq ON t(k)");
  const auto uniq_err = dup_idx.Step();
  ASSERT_FALSE(uniq_err.has_value());
  EXPECT_EQ(ErrorCode::Constraint, uniq_err.error().code());

  // Verify fast in-place UPDATE across clean->dirty transition, 0->1 / 127->128 width transitions,
  // missing rowid, NULL rowid, and savepoint rollback.
  ExecuteDone(session, "BEGIN");
  auto upd = PrepareOne(session, "UPDATE t SET v = v + 1 WHERE id = ?1");
  for (std::int64_t i = 1; i <= kRows; i += 2) {
    ASSERT_TRUE(upd.TryBindInt64Fast(1, i));
    WriteStep step = WriteStep::Done;
    if (!upd.TryStepFast(step)) {
      step = TakeValue(upd.Step());
    }
    ASSERT_EQ(WriteStep::Done, step);
    if (!upd.TryResetFast()) {
      RequireStatus(upd.Reset());
    }
  }
  // Missing rowid and NULL rowid must be no-ops.
  ASSERT_TRUE(upd.TryBindInt64Fast(1, kRows + 999));
  WriteStep miss_step = WriteStep::Done;
  if (!upd.TryStepFast(miss_step)) {
    miss_step = TakeValue(upd.Step());
  }
  ASSERT_EQ(WriteStep::Done, miss_step);
  EXPECT_EQ(0U, session.changes());
  RequireStatus(upd.Reset());
  RequireStatus(upd.Bind(1, SqlValue{}));
  ASSERT_EQ(WriteStep::Done, TakeValue(upd.Step()));
  EXPECT_EQ(0U, session.changes());
  RequireStatus(upd.Reset());

  // Savepoint rollback after dirty-page updates must restore pre-savepoint bytes.
  ExecuteDone(session, "SAVEPOINT sp_fast");
  for (std::int64_t i = 2; i <= kRows; i += 4) {
    ASSERT_TRUE(upd.TryBindInt64Fast(1, i));
    WriteStep step = WriteStep::Done;
    if (!upd.TryStepFast(step)) {
      step = TakeValue(upd.Step());
    }
    ASSERT_EQ(WriteStep::Done, step);
    RequireStatus(upd.Reset());
  }
  ExecuteDone(session, "ROLLBACK TO sp_fast");
  ExecuteDone(session, "RELEASE sp_fast");
  ExecuteDone(session, "COMMIT");

  std::int64_t expected_sum = 0;
  for (std::int64_t i = 1; i <= kRows; ++i) {
    std::int64_t v = (i % 5 == 0) ? 127 : ((i % 11 == 0) ? 0 : i * 2);
    if (i % 2 == 1) {
      ++v;
    }
    expected_sum += v;
  }
  const auto check = QueryRows(session, "SELECT count(*), sum(v) FROM t");
  ASSERT_EQ(1U, check.size());
  EXPECT_EQ(kRows, check[0][0].integer_value());
  EXPECT_EQ(expected_sum, check[0][1].integer_value());

  const auto ic = QueryRows(session, "PRAGMA integrity_check");
  ASSERT_EQ(1U, ic.size());
  EXPECT_EQ("ok", Text(ic[0][0]));
}

TEST(WriteSession, FastFilteredScanAndLikeAggregatesHandleEdgeCasesAndFallback) {
  auto session = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, k INT, v INT, pad TEXT)");
  ExecuteDone(session, "CREATE TABLE users(id INTEGER PRIMARY KEY, email TEXT, v INT)");
  ExecuteDone(session, "BEGIN");
  for (int i = 1; i <= 100; ++i) {
    ExecuteDone(session, "INSERT INTO t VALUES(" + std::to_string(i) + "," +
                             std::to_string(i * 10) + "," + std::to_string(i * 100) + ",'p')");
    const std::string email = (i <= 20) ? ("user_01" + std::to_string(i) + "@x")
                                        : ((i == 21) ? std::string{"user\xC3\xA9"
                                                                   "01@x"}
                                                     : ("user_02" + std::to_string(i) + "@x"));
    ExecuteDone(session, "INSERT INTO users VALUES(" + std::to_string(i) + ",'" + email + "'," +
                             std::to_string(i) + ")");
  }
  ExecuteDone(session, "INSERT INTO t VALUES(101, NULL, 99999, 'null_k')");
  ExecuteDone(session, "INSERT INTO t VALUES(102, 50, NULL, 'null_v')");
  ExecuteDone(session, "INSERT INTO users VALUES(101, NULL, 10)");
  ExecuteDone(session, "COMMIT");
  ExecuteDone(session, "CREATE INDEX idx_users_email ON users(email)");

  // Multi-predicate integer filtered scan aggregate (skips NULLs).
  {
    const auto rows = QueryRows(
        session, "SELECT count(*), sum(v), min(v), max(v) FROM t WHERE v > 2000 AND k < 600");
    ASSERT_EQ(1U, rows.size());
    // i in [21..59] => 39 rows; sum(i*100) = 100 * (21+59)*39/2 = 156000.
    EXPECT_EQ(39, rows[0][0].integer_value());
    EXPECT_EQ(156000, rows[0][1].integer_value());
    EXPECT_EQ(2100, rows[0][2].integer_value());
    EXPECT_EQ(5900, rows[0][3].integer_value());
  }

  // Covering-index LIKE aggregate with '_' wildcard matching both ASCII (20) and UTF-8 'é' (1).
  {
    const auto rows = QueryRows(session, "SELECT count(*) FROM users WHERE email LIKE 'user_01%'");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(21, rows[0][0].integer_value());
  }
  // Match-all '%' skips NULL rows (100 non-NULL rows).
  {
    const auto rows = QueryRows(session, "SELECT count(*) FROM users WHERE email LIKE '%'");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(100, rows[0][0].integer_value());
  }

  // ALTER TABLE ADD COLUMN introduces trailing missing fields (treated as NULL).
  ExecuteDone(session, "ALTER TABLE t ADD COLUMN extra INT");
  ExecuteDone(session, "INSERT INTO t VALUES(103, 100, 3000, 'new', 77)");
  {
    const auto rows = QueryRows(
        session, "SELECT count(*), count(extra), sum(extra) FROM t WHERE v >= 3000 AND k < 600");
    ASSERT_EQ(1U, rows.size());
    // i in [30..59] (30 rows) + row 103 (1 row) = 31 rows; only row 103 has non-NULL extra=77.
    EXPECT_EQ(31, rows[0][0].integer_value());
    EXPECT_EQ(1, rows[0][1].integer_value());
    EXPECT_EQ(77, rows[0][2].integer_value());
  }

  // Mixed-type values trigger seamless mid-scan fallback with exact SQLite semantics.
  ExecuteDone(session, "INSERT INTO t VALUES(104, 100, 3500.5, 'real_v', 10)");
  ExecuteDone(session, "INSERT INTO users VALUES(102, 12345, 5)");
  {
    const auto rows =
        QueryRows(session, "SELECT count(*), sum(v) FROM t WHERE v > 2000 AND k < 600");
    ASSERT_EQ(1U, rows.size());
    // 39 original + row 103 (3000) + row 104 (3500.5) = 41 rows; sum = 162500.5.
    EXPECT_EQ(41, rows[0][0].integer_value());
    const auto sum_val = rows[0][1].real_value();
    ASSERT_TRUE(sum_val.has_value());
    EXPECT_DOUBLE_EQ(162500.5, *sum_val);
  }
  {
    const auto rows = QueryRows(session, "SELECT count(*) FROM users WHERE email LIKE '123%'");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
  }
}

TEST(WriteSession, FastHashJoinAggregatesHandleNullsDuplicatesOverflowAndFallback) {
  auto session = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(session, "CREATE TABLE a(id INTEGER PRIMARY KEY, k INT, v INT)");
  ExecuteDone(session, "CREATE TABLE b(id INTEGER PRIMARY KEY, k INT, w INT)");
  ExecuteDone(session, "BEGIN");
  for (int i = 1; i <= 50; ++i) {
    ExecuteDone(session, "INSERT INTO a VALUES(" + std::to_string(i) + "," +
                             std::to_string(i % 10) + "," + std::to_string(i * 2) + ")");
  }
  ExecuteDone(session, "INSERT INTO a VALUES(51, NULL, 1000)");
  for (int j = 1; j <= 10; ++j) {
    // Duplicate key 3 in build table + NULL key + NULL payload.
    const std::string k_sql = (j == 10) ? "NULL" : std::to_string(j == 9 ? 3 : j % 5);
    const std::string w_sql = (j == 8) ? "NULL" : std::to_string(j * 10);
    std::string sql = "INSERT INTO b VALUES(";
    sql += std::to_string(j);
    sql += ',';
    sql += k_sql;
    sql += ',';
    sql += w_sql;
    sql += ')';
    ExecuteDone(session, sql);
  }
  ExecuteDone(session, "COMMIT");

  // Compute exact expected join result via nested loop in C++.
  struct RowA {
    std::optional<std::int64_t> k;
    std::int64_t v = 0;
  };
  struct RowB {
    std::optional<std::int64_t> k;
    std::optional<std::int64_t> w;
  };
  std::vector<RowA> va;
  va.reserve(51U);
  for (int i = 1; i <= 50; ++i) {
    va.push_back(RowA{.k = i % 10, .v = static_cast<std::int64_t>(i) * 2});
  }
  va.push_back(RowA{.k = std::nullopt, .v = 1000});
  std::vector<RowB> vb;
  vb.reserve(10U);
  for (int j = 1; j <= 10; ++j) {
    vb.push_back(RowB{
        .k = (j == 10) ? std::nullopt : std::optional<std::int64_t>{j == 9 ? 3 : j % 5},
        .w = (j == 8) ? std::nullopt : std::optional<std::int64_t>{j * 10},
    });
  }
  std::int64_t exp_cnt = 0;
  std::int64_t exp_sum = 0;
  for (const auto& ra : va) {
    if (!ra.k.has_value()) {
      continue;
    }
    const std::int64_t rak = *ra.k;
    for (const auto& rb : vb) {
      if (rb.k.has_value() && rak == *rb.k) {
        ++exp_cnt;
        if (rb.w.has_value()) {
          exp_sum += ra.v + *rb.w;
        }
      }
    }
  }

  const auto rows =
      QueryRows(session, "SELECT count(*), sum(a.v + b.w) FROM a JOIN b ON a.k = b.k");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(exp_cnt, rows[0][0].integer_value());
  EXPECT_EQ(exp_sum, rows[0][1].integer_value());

  // Empty build table yields count=0, sum=NULL.
  ExecuteDone(session, "CREATE TABLE empty_b(id INTEGER PRIMARY KEY, k INT, w INT)");
  const auto empty_rows = QueryRows(
      session, "SELECT count(*), sum(a.v + empty_b.w) FROM a JOIN empty_b ON a.k = empty_b.k");
  ASSERT_EQ(1U, empty_rows.size());
  EXPECT_EQ(0, empty_rows[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Null, empty_rows[0][1].type());

  // Arithmetic overflow promotes to REAL via seamless fallback.
  ExecuteDone(session, "INSERT INTO a VALUES(52, 777, 9223372036854775800)");
  ExecuteDone(session, "INSERT INTO b VALUES(11, 777, 100)");
  const auto ovf_rows =
      QueryRows(session, "SELECT count(*), sum(a.v + b.w) FROM a JOIN b ON a.k = b.k");
  ASSERT_EQ(1U, ovf_rows.size());
  EXPECT_EQ(exp_cnt + 1, ovf_rows[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Real, ovf_rows[0][1].type());
}

TEST(WriteSession, FastWindowQueriesHandlePartitionsOrderingLimitPeerTiesAndOverflow) {
  auto session = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(session, "CREATE TABLE w(id INTEGER PRIMARY KEY, tag TEXT, grp INT, ord INT, v INT)");
  ExecuteDone(session, "BEGIN");
  // Insert rows out-of-order on `ord` with duplicate peer keys and NULL values.
  ExecuteDone(session, "INSERT INTO w VALUES(1, 'b', 2, 20, 10)");
  ExecuteDone(session, "INSERT INTO w VALUES(2, 'a', 1, 30, 100)");
  ExecuteDone(session, "INSERT INTO w VALUES(3, 'a', 1, 10, 5)");
  ExecuteDone(session, "INSERT INTO w VALUES(4, 'a', 1, 10, 15)");
  ExecuteDone(session, "INSERT INTO w VALUES(5, 'b', 2, 10, NULL)");
  ExecuteDone(session, "INSERT INTO w VALUES(6, 'b', 2, 10, 7)");
  ExecuteDone(session, "COMMIT");

  // 1. Default RANGE frame (peer ties share cumulative sum) with TEXT partition + LIMIT
  // mid-partition.
  {
    const auto rows =
        QueryRows(session, "SELECT id, sum(v) OVER (PARTITION BY tag ORDER BY ord) FROM w LIMIT 4");
    ASSERT_EQ(4U, rows.size());
    // Partition 'a': ord=10 (id=3, v=5; id=4, v=15 -> peer sum 20), ord=30 (id=2, v=100 -> 120)
    // Partition 'b': ord=10 (id=5, NULL; id=6, 7 -> peer sum 7), LIMIT 4 stops at id=5!
    EXPECT_EQ(3, rows[0][0].integer_value());
    EXPECT_EQ(20, rows[0][1].integer_value());
    EXPECT_EQ(4, rows[1][0].integer_value());
    EXPECT_EQ(20, rows[1][1].integer_value());
    EXPECT_EQ(2, rows[2][0].integer_value());
    EXPECT_EQ(120, rows[2][1].integer_value());
    EXPECT_EQ(5, rows[3][0].integer_value());
    EXPECT_EQ(7, rows[3][1].integer_value());
  }

  // 2. ROWS frame (row-by-row running sum, no peer grouping) with INTEGER partition DESC.
  {
    const auto rows = QueryRows(
        session,
        "SELECT id, sum(v) OVER (PARTITION BY grp ORDER BY ord ROWS BETWEEN UNBOUNDED PRECEDING "
        "AND CURRENT ROW) FROM w");
    ASSERT_EQ(6U, rows.size());
    // grp=1: id=3 (5), id=4 (20), id=2 (120); grp=2: id=5 (NULL), id=6 (7), id=1 (17).
    EXPECT_EQ(3, rows[0][0].integer_value());
    EXPECT_EQ(5, rows[0][1].integer_value());
    EXPECT_EQ(4, rows[1][0].integer_value());
    EXPECT_EQ(20, rows[1][1].integer_value());
    EXPECT_EQ(2, rows[2][0].integer_value());
    EXPECT_EQ(120, rows[2][1].integer_value());
    EXPECT_EQ(5, rows[3][0].integer_value());
    EXPECT_EQ(SqlValueType::Null, rows[3][1].type());
    EXPECT_EQ(6, rows[4][0].integer_value());
    EXPECT_EQ(7, rows[4][1].integer_value());
    EXPECT_EQ(1, rows[5][0].integer_value());
    EXPECT_EQ(17, rows[5][1].integer_value());
  }

  // 3. RANK(), DENSE_RANK(), ROW_NUMBER(), and LIMIT 0.
  {
    const auto rk =
        QueryRows(session, "SELECT id, rank() OVER (PARTITION BY tag ORDER BY ord) FROM w");
    ASSERT_EQ(6U, rk.size());
    EXPECT_EQ(1, rk[0][1].integer_value());
    EXPECT_EQ(1, rk[1][1].integer_value());
    EXPECT_EQ(3, rk[2][1].integer_value());
    const auto drk =
        QueryRows(session, "SELECT id, dense_rank() OVER (PARTITION BY tag ORDER BY ord) FROM w");
    ASSERT_EQ(6U, drk.size());
    EXPECT_EQ(1, drk[0][1].integer_value());
    EXPECT_EQ(1, drk[1][1].integer_value());
    EXPECT_EQ(2, drk[2][1].integer_value());
    const auto lim0 = QueryRows(
        session, "SELECT id, row_number() OVER (PARTITION BY tag ORDER BY ord) FROM w LIMIT 0");
    EXPECT_TRUE(lim0.empty());
  }

  // 4. NULL partition fallback and integer overflow error.
  ExecuteDone(session, "INSERT INTO w VALUES(7, NULL, NULL, 1, 50)");
  {
    const auto rows =
        QueryRows(session, "SELECT id, sum(v) OVER (PARTITION BY tag ORDER BY ord) FROM w");
    ASSERT_EQ(7U, rows.size());
    EXPECT_EQ(7, rows[0][0].integer_value());
    EXPECT_EQ(50, rows[0][1].integer_value());
  }
  ExecuteDone(session, "CREATE TABLE ovf(id INTEGER PRIMARY KEY, tag TEXT, v INT)");
  ExecuteDone(session, "INSERT INTO ovf VALUES(1, 'a', 9223372036854775807)");
  ExecuteDone(session, "INSERT INTO ovf VALUES(2, 'a', 1)");
  {
    auto prepared =
        PrepareOne(session, "SELECT id, sum(v) OVER (PARTITION BY tag ORDER BY id) FROM ovf");
    const auto first = prepared.Step();
    ASSERT_FALSE(first.has_value());
    EXPECT_NE(std::string::npos, first.error().message().find("integer overflow"));
  }
}

TEST(WriteSession, PreparedReadCacheReusesProgramsRecyclesVmsAndInvalidatesCleanly) {
  auto session = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, v INT)");
  ExecuteDone(session, "INSERT INTO t VALUES(1, 100), (2, 200), (3, 300)");

  // 1. Repeated prepare/bind/step/finalize recycles VM and clears stale bindings.
  for (int i = 1; i <= 3; ++i) {
    auto st = PrepareOne(session, "SELECT v FROM t WHERE id = ?1");
    RequireStatus(st.Bind(1, SqlValue::Integer(i)));
    ASSERT_EQ(WriteStep::Row, TakeValue(st.Step()));
    EXPECT_EQ(i * 100, st.row()[0].integer_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(st.Step()));
    RequireStatus(st.Finalize());
  }
  {
    // Unbound parameter on recycled VM must evaluate as NULL (0 matching rows).
    auto st = PrepareOne(session, "SELECT v FROM t WHERE id = ?1");
    EXPECT_EQ(WriteStep::Done, TakeValue(st.Step()));
    RequireStatus(st.Finalize());
  }

  // 2. Concurrent live statements for the same SQL keep independent bindings and VMs.
  {
    auto st1 = PrepareOne(session, "SELECT v FROM t WHERE id = ?1");
    auto st2 = PrepareOne(session, "SELECT v FROM t WHERE id = ?1");
    RequireStatus(st1.Bind(1, SqlValue::Integer(1)));
    RequireStatus(st2.Bind(1, SqlValue::Integer(3)));
    ASSERT_EQ(WriteStep::Row, TakeValue(st1.Step()));
    EXPECT_EQ(100, st1.row()[0].integer_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(st1.Step()));
    ASSERT_EQ(WriteStep::Row, TakeValue(st2.Step()));
    EXPECT_EQ(300, st2.row()[0].integer_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(st2.Step()));
    RequireStatus(st1.Finalize());
    RequireStatus(st2.Finalize());
  }

  // 3. Multi-statement SQL tail offset is preserved across cache miss and cache hit.
  constexpr std::string_view kMultiSql = "SELECT v FROM t WHERE id = ?1; SELECT 99;";
  for (int round = 0; round < 2; ++round) {
    auto out = TakeValue(session.Prepare(Utf8View{kMultiSql}));
    ASSERT_TRUE(out.statement.has_value());
    EXPECT_EQ(" SELECT 99;", kMultiSql.substr(out.next_offset.value()));
    RequireStatus(out.statement->Bind(1, SqlValue::Integer(2)));
    ASSERT_EQ(WriteStep::Row, TakeValue(out.statement->Step()));
    EXPECT_EQ(200, out.statement->row()[0].integer_value());
    RequireStatus(out.statement->Finalize());
  }

  // 4. Schema change invalidates cached SELECT * and sees the newly added column.
  {
    auto st = PrepareOne(session, "SELECT * FROM t WHERE id = 1");
    EXPECT_EQ(2U, st.result_columns().size());
    RequireStatus(st.Finalize());
  }
  ExecuteDone(session, "ALTER TABLE t ADD COLUMN extra INT DEFAULT 42");
  {
    auto st = PrepareOne(session, "SELECT * FROM t WHERE id = 1");
    ASSERT_EQ(3U, st.result_columns().size());
    ASSERT_EQ(WriteStep::Row, TakeValue(st.Step()));
    EXPECT_EQ(42, st.row()[2].integer_value());
    RequireStatus(st.Finalize());
  }

  // 5. Capacity overflow (> 64 distinct cached queries) evicts cleanly without corruption.
  for (int i = 0; i < 80; ++i) {
    const std::string q = "SELECT " + std::to_string(i) + " + v FROM t WHERE id = 1";
    auto st = PrepareOne(session, q);
    ASSERT_EQ(WriteStep::Row, TakeValue(st.Step()));
    EXPECT_EQ(100 + i, st.row()[0].integer_value());
    RequireStatus(st.Finalize());
  }
}

TEST(WriteSession, TieredFastOpsOsrMatchesAcrossRowCountBoundariesAndReset) {
  auto session = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(session, "CREATE TABLE nums(id INTEGER PRIMARY KEY, g INT, v INT, label TEXT)");
  ExecuteDone(session, "BEGIN");
  for (int i = 1; i <= 200; ++i) {
    ExecuteDone(session, "INSERT INTO nums VALUES(" + std::to_string(i) + ", " +
                             std::to_string(i % 7) + ", " + std::to_string(i * 3) + ", 'row_" +
                             std::to_string(i) + "')");
  }
  ExecuteDone(session, "COMMIT");

  // Cross the 64-iteration OSR back-edge threshold (5, 63, 64, 65, 200 rows) and reuse via Reset().
  auto st = PrepareOne(
      session,
      "SELECT COUNT(*), SUM(v), SUM(LENGTH(label)) FROM nums WHERE id <= ?1 AND v % 2 = 0");
  for (const int bound : {5, 63, 64, 65, 200, 12}) {
    RequireStatus(st.Reset());
    RequireStatus(st.Bind(1, SqlValue::Integer(bound)));
    ASSERT_EQ(WriteStep::Row, TakeValue(st.Step()));
    std::int64_t expected_cnt = 0;
    std::int64_t expected_sum = 0;
    std::int64_t expected_len = 0;
    for (int i = 1; i <= bound; ++i) {
      if ((i * 3) % 2 == 0) {
        ++expected_cnt;
        expected_sum += static_cast<std::int64_t>(i) * 3;
        expected_len += static_cast<std::int64_t>(("row_" + std::to_string(i)).size());
      }
    }
    EXPECT_EQ(expected_cnt, st.row()[0].integer_value());
    if (expected_cnt == 0) {
      EXPECT_EQ(SqlValueType::Null, st.row()[1].type());
      EXPECT_EQ(SqlValueType::Null, st.row()[2].type());
    } else {
      EXPECT_EQ(expected_sum, st.row()[1].integer_value());
      EXPECT_EQ(expected_len, st.row()[2].integer_value());
    }
    ASSERT_EQ(WriteStep::Done, TakeValue(st.Step()));
  }
  RequireStatus(st.Finalize());

  // Also test row-yielding scan crossing the 64-row OSR boundary mid-stream.
  auto scan = PrepareOne(session, "SELECT id, v FROM nums WHERE id <= 150 ORDER BY id");
  int seen = 0;
  while (TakeValue(scan.Step()) == WriteStep::Row) {
    ++seen;
    EXPECT_EQ(seen, scan.row()[0].integer_value());
    EXPECT_EQ(seen * 3, scan.row()[1].integer_value());
  }
  EXPECT_EQ(150, seen);
  RequireStatus(scan.Finalize());
}

TEST(WriteSession, InterleavedReadWriteTransactionsSavepointsAndSchemaInRollbackAndWal) {
  for (const bool use_wal : {false, true}) {
    SCOPED_TRACE(use_wal ? "wal" : "rollback");
    const TemporaryDirectory dir;
    WriteSession session = TakeValue(WriteSession::Open(dir.DatabasePath().string()));
    if (use_wal) {
      const auto mode = QueryRows(session, "PRAGMA journal_mode = wal");
      ASSERT_EQ(1U, mode.size());
      EXPECT_EQ("wal", Text(mode[0][0]));
    }
    ExecuteDone(session, "PRAGMA cache_size = 8");
    ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, k INT, v TEXT)");
    ExecuteDone(session, "CREATE INDEX idx_t_k ON t(k)");
    ExecuteDone(session, "CREATE TABLE other(x INT)");
    for (int i = 1; i <= 10; ++i) {
      ExecuteDone(session, "INSERT INTO t VALUES (" + std::to_string(i) + ", " +
                               std::to_string(i * 10) + ", 'v" + std::to_string(i) + "')");
    }

    // 1. Interleaved SELECT + SELECT + UPDATE/DELETE/INSERT on same table (full scan + index
    // range).
    {
      WriteStatement s_tbl = PrepareOne(session, "SELECT id, v FROM t ORDER BY id");
      WriteStatement s_idx =
          PrepareOne(session, "SELECT k, id FROM t WHERE k >= 20 AND k <= 80 ORDER BY k");
      ASSERT_EQ(WriteStep::Row, TakeValue(s_tbl.Step()));
      EXPECT_EQ(1, s_tbl.row()[0].integer_value());
      ASSERT_EQ(WriteStep::Row, TakeValue(s_idx.Step()));
      EXPECT_EQ(20, s_idx.row()[0].integer_value());

      // Delete current index row (k=20) and next table row (id=2), update id=3, insert id=11.
      ExecuteDone(session, "DELETE FROM t WHERE id = 2");
      ExecuteDone(session, "UPDATE t SET v = 'updated3' WHERE id = 3");
      ExecuteDone(session, "INSERT INTO t VALUES (11, 55, 'v11')");

      // Resume both cursors cleanly after mutations and verify no skipped/corrupted rows.
      ASSERT_EQ(WriteStep::Row, TakeValue(s_tbl.Step()));
      EXPECT_EQ(3, s_tbl.row()[0].integer_value());
      EXPECT_EQ("updated3", s_tbl.row()[1].text_value()->bytes());
      std::vector<std::int64_t> idx_keys{20};
      while (TakeValue(s_idx.Step()) == WriteStep::Row) {
        idx_keys.push_back(*s_idx.row()[0].integer_value());
      }
      EXPECT_EQ((std::vector<std::int64_t>{20, 30, 40, 50, 55, 60, 70, 80}), idx_keys);
      RequireStatus(s_tbl.Finalize());
      RequireStatus(s_idx.Finalize());
    }

    // 2. SELECT FROM sqlite_schema interleaved with CREATE TABLE & multi-page INSERT (Page 1 pins).
    {
      WriteStatement schema_q =
          PrepareOne(session, "SELECT name FROM sqlite_schema WHERE type='table' ORDER BY name");
      ASSERT_EQ(WriteStep::Row, TakeValue(schema_q.Step()));
      ExecuteDone(session, "CREATE TABLE z_new(id INTEGER PRIMARY KEY, pad TEXT)");
      for (int i = 1; i <= 20; ++i) {
        ExecuteDone(session,
                    "INSERT INTO z_new VALUES (" + std::to_string(i) + ", hex(zeroblob(400)))");
      }
      int seen = 1;
      while (TakeValue(schema_q.Step()) == WriteStep::Row) {
        ++seen;
      }
      EXPECT_GE(seen, 2);
      RequireStatus(schema_q.Finalize());
    }

    // 3. Explicit BEGIN while autocommit SELECT is open; COMMIT while SELECT is open;
    //    SAVEPOINT/ROLLBACK TO/RELEASE while SELECT pins dirty pages (especially WAL mode!).
    {
      WriteStatement rd = PrepareOne(session, "SELECT id FROM t ORDER BY id");
      ASSERT_EQ(WriteStep::Row, TakeValue(rd.Step()));
      ExecuteDone(session, "BEGIN");
      ExecuteDone(session, "INSERT INTO other VALUES (100)");
      ExecuteDone(session, "SAVEPOINT sp1");
      ExecuteDone(session, "INSERT INTO other VALUES (200)");
      ExecuteDone(session, "ROLLBACK TO sp1");
      ExecuteDone(session, "RELEASE sp1");
      ExecuteDone(session, "COMMIT");
      // Reader survives COMMIT seamlessly!
      int count = 1;
      while (TakeValue(rd.Step()) == WriteStep::Row) {
        ++count;
      }
      EXPECT_EQ(10, count);
      RequireStatus(rd.Finalize());
      const auto other_rows = QueryRows(session, "SELECT x FROM other");
      ASSERT_EQ(1U, other_rows.size());
      EXPECT_EQ(100, other_rows[0][0].integer_value());
    }

    // 4. Data-only ROLLBACK preserves active reader; schema-changing ROLLBACK trips active reader.
    {
      ExecuteDone(session, "BEGIN");
      ExecuteDone(session, "INSERT INTO other VALUES (999)");
      WriteStatement rd = PrepareOne(session, "SELECT id FROM t ORDER BY id");
      ASSERT_EQ(WriteStep::Row, TakeValue(rd.Step()));
      ExecuteDone(session, "ROLLBACK");
      EXPECT_EQ(WriteStep::Row, TakeValue(rd.Step()));
      RequireStatus(rd.Finalize());
      EXPECT_EQ(1U, QueryRows(session, "SELECT x FROM other").size());
    }
    {
      ExecuteDone(session, "BEGIN");
      ExecuteDone(session, "CREATE TABLE doomed(a INT)");
      WriteStatement rd = PrepareOne(session, "SELECT id FROM t ORDER BY id");
      ASSERT_EQ(WriteStep::Row, TakeValue(rd.Step()));
      ExecuteDone(session, "ROLLBACK");
      const auto aborted = rd.Step();
      ASSERT_FALSE(aborted.has_value());
      EXPECT_EQ(ErrorCode::Aborted, aborted.error().code());
      EXPECT_EQ(516, aborted.error().sqlite_code());
      const auto fin = rd.Finalize();
      ASSERT_FALSE(fin.has_value());
      EXPECT_EQ(ErrorCode::Aborted, fin.error().code());
    }

    // 5. Active INSERT ... RETURNING: blocks COMMIT/SAVEPOINT/RELEASE with Busy, allows nested
    //    succeeding & failing INSERT (preserving RETURNING work), and cleans up cleanly on
    //    ROLLBACK.
    {
      ExecuteDone(session, "CREATE TABLE uq(id INTEGER PRIMARY KEY, code INT UNIQUE)");
      WriteStatement ret =
          PrepareOne(session, "INSERT INTO uq VALUES (1, 10), (2, 20) RETURNING id, code");
      ASSERT_EQ(WriteStep::Row, TakeValue(ret.Step()));
      EXPECT_EQ(1, ret.row()[0].integer_value());

      // Failing multi-row INSERT rolls back ONLY itself; RETURNING rows stay intact.
      WriteStatement bad = PrepareOne(session, "INSERT INTO uq VALUES (3, 30), (4, 10)");
      const auto bad_res = bad.Step();
      ASSERT_FALSE(bad_res.has_value());
      EXPECT_EQ(ErrorCode::Constraint, bad_res.error().code());
      const auto bad_fin = bad.Finalize();
      ASSERT_FALSE(bad_fin.has_value());
      EXPECT_EQ(ErrorCode::Constraint, bad_fin.error().code());

      // Succeeding interleaved INSERT commits with outer autocommit when RETURNING finishes.
      ExecuteDone(session, "INSERT INTO uq VALUES (5, 50)");

      // COMMIT/SAVEPOINT/RELEASE fail with Busy while write statement is in progress.
      ExecuteDone(session, "BEGIN");
      EXPECT_EQ(ErrorCode::Busy, PrepareOne(session, "COMMIT").Step().error().code());
      EXPECT_EQ(ErrorCode::Busy, PrepareOne(session, "SAVEPOINT blocked").Step().error().code());

      ASSERT_EQ(WriteStep::Row, TakeValue(ret.Step()));
      EXPECT_EQ(2, ret.row()[0].integer_value());
      ASSERT_EQ(WriteStep::Done, TakeValue(ret.Step()));
      RequireStatus(ret.Finalize());
      ExecuteDone(session, "COMMIT");

      const auto uq_rows = QueryRows(session, "SELECT id FROM uq ORDER BY id");
      ASSERT_EQ(3U, uq_rows.size());
      EXPECT_EQ(1, uq_rows[0][0].integer_value());
      EXPECT_EQ(2, uq_rows[1][0].integer_value());
      EXPECT_EQ(5, uq_rows[2][0].integer_value());

      // ROLLBACK while RETURNING is mid-row: Reset/Finalize succeeds cleanly without SchemaChanged.
      ExecuteDone(session, "BEGIN");
      WriteStatement ret2 =
          PrepareOne(session, "INSERT INTO uq VALUES (6, 60), (7, 70) RETURNING id");
      ASSERT_EQ(WriteStep::Row, TakeValue(ret2.Step()));
      ExecuteDone(session, "ROLLBACK");
      RequireStatus(ret2.Reset());
      RequireStatus(ret2.Finalize());
      EXPECT_EQ(3U, QueryRows(session, "SELECT id FROM uq").size());
    }

    // 6. Interleaved autocommit deferred FK violations must NEVER commit silently.
    {
      ExecuteDone(session, "PRAGMA foreign_keys = ON");
      ExecuteDone(session, "CREATE TABLE fk_p(id INTEGER PRIMARY KEY)");
      ExecuteDone(session,
                  "CREATE TABLE fk_c(id INTEGER PRIMARY KEY, "
                  "pid INT REFERENCES fk_p(id) DEFERRABLE INITIALLY DEFERRED)");
      WriteStatement p_ret = PrepareOne(session, "INSERT INTO fk_p VALUES (1) RETURNING id");
      ASSERT_EQ(WriteStep::Row, TakeValue(p_ret.Step()));
      EXPECT_EQ(1, p_ret.row()[0].integer_value());
      // Interleaved child insert violates deferred FK while autocommit tx is kept open by p_ret.
      ExecuteDone(session, "INSERT INTO fk_c VALUES (1, 999)");
      // Finalizing the autocommit transaction when p_ret finishes MUST reject with Constraint
      // and roll back the invalid FK rows!
      const auto fk_commit = p_ret.Step();
      ASSERT_FALSE(fk_commit.has_value());
      EXPECT_EQ(ErrorCode::Constraint, fk_commit.error().code());
      const auto fk_fin = p_ret.Finalize();
      ASSERT_FALSE(fk_fin.has_value());
      EXPECT_EQ(ErrorCode::Constraint, fk_fin.error().code());
      EXPECT_TRUE(QueryRows(session, "SELECT id FROM fk_c").empty());
      EXPECT_TRUE(QueryRows(session, "SELECT id FROM fk_p").empty());
      ExecuteDone(session, "PRAGMA foreign_keys = OFF");
    }

    // 7. Lock enforcement while SELECT is active: DROP TABLE/INDEX -> Locked, VACUUM -> Generic,
    //    ATTACH -> succeeds.
    {
      WriteStatement rd = PrepareOne(session, "SELECT id FROM t ORDER BY id");
      ASSERT_EQ(WriteStep::Row, TakeValue(rd.Step()));
      EXPECT_EQ(ErrorCode::Locked, PrepareOne(session, "DROP TABLE other").Step().error().code());
      EXPECT_EQ(ErrorCode::Locked, PrepareOne(session, "DROP INDEX idx_t_k").Step().error().code());
      EXPECT_EQ(ErrorCode::Generic, PrepareOne(session, "VACUUM").Step().error().code());
      ExecuteDone(session, "ATTACH DATABASE ':memory:' AS extra_a");
      EXPECT_EQ(ErrorCode::Locked,
                PrepareOne(session, "DETACH DATABASE extra_a").Step().error().code());
      RequireStatus(rd.Finalize());
      ExecuteDone(session, "DETACH DATABASE extra_a");
    }

    const auto check = QueryRows(session, "PRAGMA integrity_check");
    ASSERT_EQ(1U, check.size());
    EXPECT_EQ("ok", check[0][0].text_value()->bytes());
  }
}
}  // namespace
}  // namespace modern_sqlite
