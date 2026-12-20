#include "tests/unit/session/write_session_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace write_session_test_support;

TEST(WriteSession, SkipsIneffectiveInsertValuesAcrossResetsAndErrors) {
  SessionFixture fixture;
  auto& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE items(id INTEGER PRIMARY KEY,a,b)");
  auto insert = PrepareOne(session,
                           "INSERT INTO items(id,a,a,b,id) "
                           "VALUES(abs(-9223372036854775808),?1,(SELECT 1,2),?2,?3)");
  EXPECT_EQ(3U, insert.parameter_count());
  RequireStatus(insert.Bind(1, SqlValue::Text("first")));
  RequireStatus(insert.Bind(2, SqlValue::Integer(9)));
  RequireStatus(insert.Bind(3, SqlValue::Integer(31)));
  EXPECT_EQ(WriteStep::Done, TakeValue(insert.Step()));
  RequireStatus(insert.Reset());
  RequireStatus(insert.Bind(1, SqlValue::Text("second")));
  RequireStatus(insert.Bind(2, SqlValue::Integer(10)));
  RequireStatus(insert.Bind(3, SqlValue::Integer(32)));
  EXPECT_EQ(WriteStep::Done, TakeValue(insert.Step()));
  RequireStatus(insert.Finalize());
  EXPECT_EQ(32, session.last_insert_rowid());
  auto rows = QueryRows(session, "SELECT id,a,b FROM items ORDER BY id");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(31, rows[0][0].integer_value());
  EXPECT_EQ("first", Text(rows[0][1]));
  EXPECT_EQ(9, rows[0][2].integer_value());
  EXPECT_EQ(32, rows[1][0].integer_value());
  EXPECT_EQ("second", Text(rows[1][1]));
  EXPECT_EQ(10, rows[1][2].integer_value());

  auto failing =
      PrepareOne(session, "INSERT INTO items(id,a,a,b) VALUES(33,abs(-9223372036854775808),7,9)");
  const auto rejected = failing.Step();
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  EXPECT_EQ(0U, session.changes());
  EXPECT_FALSE(failing.Finalize().has_value());
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(2U, QueryRows(session, "SELECT id FROM items").size());
  ExecuteDone(session, "INSERT INTO items(id,a,a,b) VALUES(33,7,abs(-9223372036854775808),9)");
  rows = QueryRows(session, "SELECT id,a,b FROM items WHERE id=33");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(33, rows[0][0].integer_value());
  EXPECT_EQ(7, rows[0][1].integer_value());
  EXPECT_EQ(9, rows[0][2].integer_value());
}

TEST(WriteSession, CreatesLiteralDefaultsWithoutGeneratingUnselectedValues) {
  SessionFixture fixture;
  auto& session = fixture.Get();
  constexpr std::string_view sql =
      "CREATE TABLE declared(a DEFAULT(0x10000000000000000),b DEFAULT(-'5.0'),"
      "c DEFAULT(-x'352e30'),d DEFAULT(-NULL),e DEFAULT(-0x8000000000000000),"
      "f TEXT DEFAULT(5.00))";
  ExecuteDone(session, sql);
  const auto schema = QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='declared'");
  ASSERT_EQ(1U, schema.size());
  EXPECT_EQ(sql, Text(schema[0][0]));
  ExecuteDone(session, "INSERT INTO declared VALUES(1,2,3,NULL,5,'kept')");
  ExecuteDone(session, "INSERT INTO declared(a,b,c,d,e) VALUES(7,8,9,NULL,11)");
  const auto rows = QueryRows(session, "SELECT * FROM declared ORDER BY rowid");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[0][1].integer_value());
  EXPECT_EQ(3, rows[0][2].integer_value());
  EXPECT_EQ(SqlValueType::Null, rows[0][3].type());
  EXPECT_EQ(5, rows[0][4].integer_value());
  EXPECT_EQ("kept", Text(rows[0][5]));
  EXPECT_EQ("5.0", Text(rows[1][5]));
  const auto rejected =
      session.Prepare(Utf8View{"INSERT INTO declared(b,c,d,e,f) VALUES(2,3,NULL,5,'ignored')"});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  EXPECT_NE(std::string_view::npos, rejected.error().message().find("hex literal too big"));
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(2U, QueryRows(session, "SELECT a FROM declared").size());
  const auto writes = fixture.vfs->total_database_writes();
  ExecuteDone(session, "CREATE TABLE IF NOT EXISTS declared(a DEFAULT(\"FALSE\"))");
  EXPECT_EQ(writes, fixture.vfs->total_database_writes());
}

TEST(WriteSession, RejectsNonconstantCreateDefaultsBeforeDatabaseMutation) {
  SessionFixture fixture;
  auto& session = fixture.Get();
  const auto writes = fixture.vfs->total_database_writes();
  const auto syncs = fixture.vfs->total_database_syncs();
  for (const std::string_view expression : {"(\"FALSE\")", "(a)", "(?)", "(-(\"TRUE\"))"}) {
    SCOPED_TRACE(expression);
    const std::string sql = "CREATE TABLE rejected(a DEFAULT" + std::string{expression} + ")";
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
    EXPECT_NE(std::string_view::npos,
              rejected.error().message().find("default value of column [a] is not constant"));
    EXPECT_TRUE(session.autocommit());
    EXPECT_EQ(writes, fixture.vfs->total_database_writes());
    EXPECT_EQ(syncs, fixture.vfs->total_database_syncs());
  }
  EXPECT_TRUE(QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='rejected'").empty());
  ExecuteDone(session,
              "CREATE TABLE admitted(FALSE INTEGER,a DEFAULT(-FALSE),b DEFAULT \"FALSE\")");
  ExecuteDone(session, "INSERT INTO admitted(FALSE) VALUES(7)");
  const auto rows = QueryRows(session, "SELECT * FROM admitted");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(7, rows[0][0].integer_value());
  EXPECT_EQ(0, rows[0][1].integer_value());
  EXPECT_EQ("FALSE", Text(rows[0][2]));
}

TEST(WriteSession, KeepsLastDeclaredDefaultAcrossCatalogReloads) {
  const TemporaryDirectory directory;
  const auto path = directory.DatabasePath();
  constexpr std::string_view sql =
      "CREATE TABLE repeated(a DEFAULT(0x10000000000000000) DEFAULT 2,"
      "b TEXT DEFAULT 'discarded' DEFAULT(5.00),c DEFAULT 1 DEFAULT NULL)";
  {
    auto session = TakeValue(WriteSession::Open(path.string()));
    ExecuteDone(session, sql);
    ExecuteDone(session, "INSERT INTO repeated DEFAULT VALUES");
  }
  {
    auto session = TakeValue(WriteSession::Open(path.string()));
    ExecuteDone(session, "INSERT INTO repeated DEFAULT VALUES");
    const auto rows = QueryRows(session, "SELECT * FROM repeated ORDER BY rowid");
    ASSERT_EQ(2U, rows.size());
    for (const auto& row : rows) {
      EXPECT_EQ(2, row[0].integer_value());
      EXPECT_EQ("5.0", Text(row[1]));
      EXPECT_EQ(SqlValueType::Null, row[2].type());
    }
    const auto schema = QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='repeated'");
    ASSERT_EQ(1U, schema.size());
    EXPECT_EQ(sql, Text(schema[0][0]));
  }
}

TEST(WriteSession, KeepsGeneratedDefaultsIndependentOfMissingRecordExtraction) {
  const TemporaryDirectory directory;
  const std::filesystem::path path = directory.DatabasePath();
  std::filesystem::copy_file(DefaultFixturePath(), path);
  WriteSession session = TakeValue(WriteSession::Open(path.string()));
  ExecuteDone(session, "INSERT INTO spelling(a) VALUES(3)");
  auto rows = QueryRows(session, "SELECT real_text,minimum_text FROM spelling ORDER BY a");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ("5.00", Text(rows[0][0]));
  EXPECT_EQ("-0009223372036854775808", Text(rows[0][1]));
  EXPECT_EQ(SqlValueType::Null, rows[1][0].type());
  EXPECT_EQ(SqlValueType::Null, rows[1][1].type());
  EXPECT_EQ("5.0", Text(rows[2][0]));
  EXPECT_EQ("-9223372036854775808", Text(rows[2][1]));
  ExecuteDone(session, "UPDATE spelling SET a=4 WHERE a=1");
  rows = QueryRows(session, "SELECT real_text,minimum_text FROM spelling WHERE a=4");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("5.00", Text(rows[0][0]));
  EXPECT_EQ("-0009223372036854775808", Text(rows[0][1]));
}

TEST(WriteSession, SelectsWideHexadecimalGenerationErrorsOnlyForOmittedDefaults) {
  const TemporaryDirectory directory;
  const std::filesystem::path path = directory.DatabasePath();
  std::filesystem::copy_file(DefaultFixturePath("sqlite-3.54.0-hex-default-extraction.db"), path);
  WriteSession session = TakeValue(WriteSession::Open(path.string()));
  ExecuteDone(session, "INSERT INTO hexadecimal VALUES(3,'supplied',7,9)");
  ExecuteDone(session, "UPDATE hexadecimal SET a=4 WHERE a=1");
  const auto old_row = QueryRows(session, "SELECT positive,negative FROM hexadecimal WHERE a=4");
  ASSERT_EQ(1U, old_row.size());
  EXPECT_EQ("0x10000000000000000", Text(old_row[0][0]));
  EXPECT_EQ(0, old_row[0][1].integer_value());
  const auto rejected =
      session.Prepare(Utf8View{"INSERT INTO hexadecimal(a,negative,signed_minimum) VALUES(5,0,9)"});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  EXPECT_NE(std::string_view::npos, rejected.error().message().find("hex literal too big"));
  EXPECT_TRUE(session.autocommit());
  const auto rows = QueryRows(session, "SELECT a FROM hexadecimal ORDER BY a");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
  EXPECT_EQ(3, rows[1][0].integer_value());
  EXPECT_EQ(4, rows[2][0].integer_value());
  ExecuteDone(session, "DELETE FROM hexadecimal WHERE a=3");
  EXPECT_EQ(1U, session.changes());
}

TEST(WriteSession, GeneratesUnaryDefaultsIndependentlyOfOldRecordExtraction) {
  const TemporaryDirectory directory;
  const std::filesystem::path path = directory.DatabasePath();
  std::filesystem::copy_file(DefaultFixturePath(), path);
  WriteSession session = TakeValue(WriteSession::Open(path.string()));
  ExecuteDone(
      session,
      "INSERT INTO unary_defaults VALUES(3,'supplied',7,X'00','8',NULL,NULL,'owned',X'00')");
  ExecuteDone(session, "UPDATE unary_defaults SET a=4 WHERE a=1");
  const auto old_row = QueryRows(
      session, "SELECT negative_text,negative_blob,negative_null FROM unary_defaults WHERE a=4");
  ASSERT_EQ(1U, old_row.size());
  EXPECT_EQ(-5, old_row[0][0].integer_value());
  EXPECT_EQ("-5", Text(old_row[0][1]));
  EXPECT_EQ(SqlValueType::Null, old_row[0][2].type());
  ExecuteDone(session, "INSERT INTO unary_defaults(a) VALUES(5)");
  const auto generated = QueryRows(
      session, "SELECT negative_text,negative_blob,negative_null FROM unary_defaults WHERE a=5");
  ASSERT_EQ(1U, generated.size());
  EXPECT_EQ(-5.0, generated[0][0].real_value());
  EXPECT_EQ("-5.0", Text(generated[0][1]));
  EXPECT_EQ(SqlValueType::Null, generated[0][2].type());
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(4U, QueryRows(session, "SELECT a FROM unary_defaults").size());
  ExecuteDone(session, "DELETE FROM unary_defaults WHERE a=3");
  EXPECT_EQ(1U, session.changes());
}

TEST(WriteSession, PreservesNativeGeneratedDefaultZeroSignsAndErrors) {
  SessionFixture fixture;
  auto& session = fixture.Get();
  ExecuteDone(session,
              "CREATE TABLE generated(a BLOB DEFAULT(-0.0),b BLOB DEFAULT(-(-(-0.0))),"
              "c BLOB DEFAULT(-'0.0'),d TEXT DEFAULT(-'5.0'))");
  ExecuteDone(session, "INSERT INTO generated DEFAULT VALUES");
  const auto rows = QueryRows(session, "SELECT * FROM generated");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(0x8000000000000000ULL,
            std::bit_cast<std::uint64_t>(TakeOptional(rows[0][0].real_value(), "expected REAL")));
  for (const std::size_t column : {1U, 2U}) {
    EXPECT_EQ(0U, std::bit_cast<std::uint64_t>(
                      TakeOptional(rows[0][column].real_value(), "expected REAL")));
  }
  EXPECT_EQ("-5.0", Text(rows[0][3]));
  ExecuteDone(session, "CREATE TABLE invalid_default(a DEFAULT(-0x8000000000000000))");
  const auto writes = fixture.vfs->total_database_writes();
  const auto rejected = session.Prepare(Utf8View{"INSERT INTO invalid_default DEFAULT VALUES"});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_NE(std::string_view::npos,
            rejected.error().message().find("hex literal too big: -0x8000000000000000"));
  EXPECT_EQ(writes, fixture.vfs->total_database_writes());
  ExecuteDone(session, "INSERT INTO invalid_default VALUES(7)");
  const auto supplied = QueryRows(session, "SELECT a FROM invalid_default");
  ASSERT_EQ(1U, supplied.size());
  EXPECT_EQ(7, supplied[0][0].integer_value());
}

TEST(WriteSession, PreservesNativeExpressionConstructorErrorCodesWithoutRelaxingLimits) {
  SessionFixture fixture;
  std::string depth = "SELECT 1";
  for (std::size_t index = 0; index < kMaximumExpressionConstructionDepth; ++index) {
    depth += "+1";
  }
  const auto rejected_depth = fixture.Get().Prepare(Utf8View{depth});
  ASSERT_FALSE(rejected_depth.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected_depth.error().code());
}

TEST(WriteSession, AppliesValuesConstructionBeforeMutationNameAndValueBinding) {
  SessionFixture fixture;
  auto& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE u(TRUE INTEGER,v INTEGER)");
  ExecuteDone(session, "INSERT INTO u VALUES(0,7)");
  ExecuteDone(session, "UPDATE u SET v=(VALUES(TRUE),(2))");
  auto rows = QueryRows(session, "SELECT v FROM u");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  const auto rejected =
      session.Prepare(Utf8View{"UPDATE u SET v=(VALUES(min('a' COLLATE missing,'b')),(2)),v=9"});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  EXPECT_NE(std::string::npos, rejected.error().ToString().find("missing"));
  rows = QueryRows(session, "SELECT v FROM u");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  ExecuteDone(session, "INSERT INTO u VALUES(1,8)");
  {
    auto failing = PrepareOne(
        session, "UPDATE u SET v=iif(TRUE=0,v+1,EXISTS(VALUES(abs(-9223372036854775808)),(2)))");
    const auto failed = failing.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    const auto reset = failing.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(ErrorCode::Generic, reset.error().code());
  }
  rows = QueryRows(session, "SELECT TRUE,v FROM u ORDER BY rowid");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[0][1].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
  EXPECT_EQ(8, rows[1][1].integer_value());
  EXPECT_TRUE(session.autocommit());
  EXPECT_GT(fixture.vfs->total_database_syncs(), 0U);
  EXPECT_GT(fixture.vfs->total_journal_syncs(), 0U);
}

TEST(WriteSession, RetainsValuesMetadataFailuresAndPriorMutationScope) {
  for (const std::string_view begin : {"", "BEGIN", "SAVEPOINT kept"}) {
    SCOPED_TRACE(begin);
    SessionFixture fixture;
    auto& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY,x INT)");
    ExecuteDone(session, "INSERT INTO t VALUES(1,11)");
    if (!begin.empty()) {
      ExecuteDone(session, begin);
    }
    ExecuteDone(session, "UPDATE t SET x=x+100");
    const auto changes = session.changes();
    const auto rowid = session.last_insert_rowid();
    for (const std::string_view sql : {
             "SELECT EXISTS(VALUES('a' COLLATE missing_collation),('b'))",
             "UPDATE t SET x=(VALUES('a' COLLATE missing_collation),('b'))",
             "UPDATE t SET x=(VALUES('a' COLLATE missing_collation),('b')),x=9",
             "UPDATE t SET x=1 OR (VALUES('a' COLLATE missing_collation),('b'))",
             "UPDATE t SET x=(VALUES('a' COLLATE missing_collation),('b')) WHERE 0",
             "INSERT INTO t VALUES(2,(VALUES('a' COLLATE missing_collation),('b')))",
             "DELETE FROM t WHERE EXISTS(VALUES('a' COLLATE missing_collation),('b'))",
         }) {
      SCOPED_TRACE(sql);
      const auto rejected = session.Prepare(Utf8View{sql});
      ASSERT_FALSE(rejected.has_value());
      EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
      EXPECT_NE(std::string::npos,
                rejected.error().ToString().find("no such collation sequence: missing_collation"));
      EXPECT_EQ(changes, session.changes());
      EXPECT_EQ(rowid, session.last_insert_rowid());
      EXPECT_EQ(begin.empty(), session.autocommit());
      const auto rows = QueryRows(session, "SELECT id,x FROM t");
      ASSERT_EQ(1U, rows.size());
      EXPECT_EQ(1, rows[0][0].integer_value());
      EXPECT_EQ(111, rows[0][1].integer_value());
    }
    ExecuteDone(session, "UPDATE t SET x=x+1");
    if (begin == "BEGIN") {
      ExecuteDone(session, "ROLLBACK");
    } else if (!begin.empty()) {
      ExecuteDone(session, "ROLLBACK TO kept");
      ExecuteDone(session, "RELEASE kept");
    }
    EXPECT_TRUE(session.autocommit());
    const auto rows = QueryRows(session, "SELECT x FROM t");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(begin.empty() ? 112 : 11, rows[0][0].integer_value());
  }
}

TEST(WriteSession, CompletesEachMutationSelectNameRootBeforeLaterNames) {
  struct Case {
    std::string_view sql;
    std::string_view diagnostic;
  };
  const std::array cases{
      Case{.sql = "UPDATE t SET x=(VALUES('a' COLLATE missing_collation),('b')),id=missing_name",
           .diagnostic = "no such collation sequence: missing_collation"},
      Case{.sql = "UPDATE t SET x=(VALUES('a' COLLATE missing_collation),('b')) WHERE missing_name",
           .diagnostic = "no such collation sequence: missing_collation"},
      Case{
          .sql = "INSERT INTO t VALUES((VALUES('a' COLLATE missing_collation),('b')),missing_name)",
          .diagnostic = "no such collation sequence: missing_collation"},
      Case{.sql =
               "DELETE FROM t WHERE (VALUES('a' COLLATE missing_collation),('b')) OR missing_name",
           .diagnostic = "no such collation sequence: missing_collation"},
      Case{.sql =
               "UPDATE t SET x=(SELECT (VALUES('a' COLLATE missing_collation),('b')),missing_name)",
           .diagnostic = "no such column: missing_name"},
      Case{.sql = "UPDATE t SET x=(SELECT (VALUES('a' COLLATE missing_collation),('b')) "
                  "WHERE missing_name)",
           .diagnostic = "no such column: missing_name"},
      Case{.sql = "SELECT (VALUES('a' COLLATE missing_collation),('b')),missing_name",
           .diagnostic = "no such column: missing_name"},
  };
  SessionFixture fixture;
  auto& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY,x INT)");
  ExecuteDone(session, "INSERT INTO t VALUES(1,11)");
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto rejected = session.Prepare(Utf8View{test.sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
    EXPECT_NE(std::string::npos, rejected.error().ToString().find(test.diagnostic));
  }
  const auto rows = QueryRows(session, "SELECT x FROM t");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(11, rows[0][0].integer_value());
}

TEST(WriteSession, ExecutesNativeInListsInMutationsAndPreservesStatementRollback) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{
        WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
    auto& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY,v INTEGER)");
    ExecuteDone(session, "INSERT INTO t VALUES(1,2 IN (1,2,3))");
    ExecuteDone(session, "INSERT INTO t VALUES(2,5 IN (1,2,3))");
    ExecuteDone(session, "INSERT INTO t VALUES(3,NULL IN (1,2,3))");
    ExecuteDone(session, "UPDATE t SET v=id IN (1,2,3) WHERE id IN (1,3,9)");
    ExecuteDone(session, "DELETE FROM t WHERE id IN (2,4,6)");
    {
      auto failing = PrepareOne(
          session, "UPDATE t SET v=10+(id IN (1,iif(id=3,abs(-9223372036854775808),0),99))");
      const auto result = failing.Step();
      ASSERT_FALSE(result.has_value());
      EXPECT_EQ(ErrorCode::Generic, result.error().code());
    }
    const auto rows = QueryRows(session, "SELECT id,v FROM t ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(1, rows[0][1].integer_value());
    EXPECT_EQ(3, rows[1][0].integer_value());
    EXPECT_EQ(1, rows[1][1].integer_value());
    EXPECT_GT(fixture.vfs->total_database_syncs(), 0U);
    EXPECT_GT(fixture.vfs->total_journal_syncs(), 0U);
  }
}

TEST(WriteSession, SharesNativeIgnoredLiteralDemandAndRetainsAtomicFailure) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{
        WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
    auto& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
    ExecuteDone(session, "INSERT INTO u VALUES(1,7)");
    ExecuteDone(session, "UPDATE u SET v=0x10000000000000000,v=9");
    ExecuteDone(session, "UPDATE u SET v=-0x10000000000000000,v=10");
    const auto required = session.Prepare(Utf8View{"UPDATE u SET v=0x10000000000000000 WHERE 0"});
    ASSERT_FALSE(required.has_value());
    EXPECT_EQ(ErrorCode::Generic, required.error().code());
    EXPECT_NE(std::string::npos, required.error().ToString().find("hex literal too big"));
    const auto missing =
        session.Prepare(Utf8View{"UPDATE u SET missing_column=0x10000000000000000,v=11"});
    ASSERT_FALSE(missing.has_value());
    EXPECT_NE(std::string::npos, missing.error().ToString().find("missing_column"));
    ExecuteDone(session, "INSERT INTO u VALUES(2,20)");
    {
      auto failing = PrepareOne(session,
                                "UPDATE u SET v=iif(id=1,EXISTS(SELECT 0x10000000000000000),"
                                "abs(-9223372036854775808))");
      const auto failed = failing.Step();
      ASSERT_FALSE(failed.has_value());
      EXPECT_EQ(ErrorCode::Generic, failed.error().code());
      const auto reset = failing.Reset();
      ASSERT_FALSE(reset.has_value());
      EXPECT_EQ(ErrorCode::Generic, reset.error().code());
    }
    auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(10, rows[0][1].integer_value());
    EXPECT_EQ(20, rows[1][1].integer_value());
    ExecuteDone(session, "UPDATE u SET v=EXISTS(SELECT 0x10000000000000000)");
    rows = QueryRows(session, "SELECT v FROM u ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(1, rows[1][0].integer_value());
    ExecuteDone(session, "DELETE FROM u WHERE EXISTS(SELECT 0x10000000000000000)");
    EXPECT_TRUE(QueryRows(session, "SELECT id,v FROM u").empty());
    EXPECT_TRUE(session.autocommit());
  }
}

TEST(WriteSession, RetainsNativeQueryFlagErrorsAndStatementRollbackAcrossMutationHosts) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{
        WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
    auto& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
    ExecuteDone(session, "INSERT INTO u VALUES(1,10)");
    ExecuteDone(session, "INSERT INTO u VALUES(2,20)");
    ExecuteDone(session, "BEGIN");
    ExecuteDone(session, "UPDATE u SET v=v+100 WHERE id=1");
    for (const std::string_view sql : {
             "UPDATE u SET v=iif(id=1,v+1,"
             "iif(((SELECT abs(-9223372036854775808)) COLLATE BINARY) OR abs(1),99,98))",
             "INSERT INTO u VALUES(3,(SELECT 7 WHERE "
             "((SELECT abs(-9223372036854775808)) COLLATE BINARY) OR abs(1)))",
             "DELETE FROM u WHERE "
             "((SELECT abs(-9223372036854775808)) COLLATE BINARY) OR abs(1)",
         }) {
      SCOPED_TRACE(sql);
      {
        auto statement = PrepareOne(session, sql);
        const auto failed = statement.Step();
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(ErrorCode::Generic, failed.error().code());
        EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
      }
      const auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
      ASSERT_EQ(2U, rows.size());
      EXPECT_EQ(110, rows[0][1].integer_value());
      EXPECT_EQ(20, rows[1][1].integer_value());
      EXPECT_FALSE(session.autocommit());
    }
    ExecuteDone(session, "ROLLBACK");
    const auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(10, rows[0][1].integer_value());
    EXPECT_EQ(20, rows[1][1].integer_value());
    EXPECT_TRUE(session.autocommit());
  }
}

TEST(WriteSession, SharesNativeLogicalQueryValuesAndKeepsStatementRollback) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{
        WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
    auto& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
    ExecuteDone(session, "INSERT INTO u VALUES(1,10)");
    ExecuteDone(session, "INSERT INTO u VALUES(2,20)");
    ExecuteDone(session, "INSERT INTO u VALUES(3,abs(1) OR (SELECT abs(-9223372036854775808)))");
    ExecuteDone(session, "INSERT INTO u VALUES(4,abs(-9223372036854775808) OR (0 OR 1))");
    ExecuteDone(session, "DELETE FROM u WHERE id=4 AND (abs(-9223372036854775808) OR (0 OR 1))");
    ExecuteDone(session, "UPDATE u SET v=(SELECT abs(-9223372036854775808)) OR abs(1)");
    ExecuteDone(session, "UPDATE u SET v=(SELECT abs(-9223372036854775808) OR (0 OR 1))");
    auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
    ASSERT_EQ(3U, rows.size());
    for (const auto& row : rows) {
      EXPECT_EQ(1, row[1].integer_value());
    }
    ExecuteDone(session, "BEGIN");
    ExecuteDone(session, "UPDATE u SET v=v+100 WHERE id=1");
    {
      auto failing = PrepareOne(
          session, "UPDATE u SET v=iif(id=1,v+1,abs(0) OR (SELECT abs(-9223372036854775808)))");
      const auto failed = failing.Step();
      ASSERT_FALSE(failed.has_value());
      EXPECT_EQ(ErrorCode::Generic, failed.error().code());
      EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
    }
    rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
    ASSERT_EQ(3U, rows.size());
    EXPECT_EQ(101, rows[0][1].integer_value());
    EXPECT_EQ(1, rows[1][1].integer_value());
    EXPECT_EQ(1, rows[2][1].integer_value());
    EXPECT_FALSE(session.autocommit());
    ExecuteDone(session, "ROLLBACK");
    ExecuteDone(session, "DELETE FROM u WHERE abs(abs(1) OR (SELECT abs(-9223372036854775808)))");
    EXPECT_TRUE(QueryRows(session, "SELECT id,v FROM u").empty());
    EXPECT_TRUE(session.autocommit());
  }
}

TEST(WriteSession, ConstructsNativeExpressionsAcrossMutationHostsAndRollback) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{
        WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
    auto& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
    ExecuteDone(session, "INSERT INTO u VALUES(1,missing_name AND 0)");
    auto rows = QueryRows(session, "SELECT id,v FROM u");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(0, rows[0][1].integer_value());
    ExecuteDone(session, "UPDATE u SET v=0x10000000000000000 IS NOT NULL");
    ExecuteDone(session, "DELETE FROM u WHERE missing_name AND 0");
    rows = QueryRows(session, "SELECT id,v FROM u");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows[0][1].integer_value());
    for (const std::string_view sql : {
             "UPDATE u SET v=0 AND missing_function(1)",
             "UPDATE u SET v=0 AND (VALUES(0x10000000000000000),(2))",
         }) {
      SCOPED_TRACE(sql);
      const auto rejected = session.Prepare(Utf8View{sql});
      ASSERT_FALSE(rejected.has_value());
      EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
    }
    ExecuteDone(session, "INSERT INTO u VALUES(2,7)");
    {
      auto failing = PrepareOne(
          session, "UPDATE u SET v=iif(id=1,missing_name AND 0,abs(-9223372036854775808))");
      const auto failed = failing.Step();
      ASSERT_FALSE(failed.has_value());
      EXPECT_EQ(ErrorCode::Generic, failed.error().code());
      const auto reset = failing.Reset();
      ASSERT_FALSE(reset.has_value());
      EXPECT_EQ(ErrorCode::Generic, reset.error().code());
    }
    rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(1, rows[0][1].integer_value());
    EXPECT_EQ(7, rows[1][1].integer_value());
    EXPECT_TRUE(session.autocommit());
  }
}

TEST(WriteSession, RetainsNativeWrapperFailuresAndStatementRollback) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    for (const bool explicit_transaction : {false, true}) {
      SCOPED_TRACE(explicit_transaction);
      SessionFixture fixture{
          WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
      auto& session = fixture.Get();
      ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
      ExecuteDone(session, "INSERT INTO u VALUES(1,10)");
      ExecuteDone(session, "INSERT INTO u VALUES(2,20)");
      if (explicit_transaction) {
        ExecuteDone(session, "BEGIN");
        ExecuteDone(session, "UPDATE u SET v=11 WHERE id=1");
      }
      for (const std::string_view sql : {
               "INSERT INTO u VALUES(3,iif(likely(NULL AND abs(-9223372036854775808)),7,8))",
               "INSERT INTO u VALUES(3,iif(unlikely(NULL AND abs(-9223372036854775808)),7,8))",
               "INSERT INTO u VALUES(3,iif(likelihood(NULL AND "
               "abs(-9223372036854775808),0.25),7,8))",
               "INSERT INTO u VALUES(3,iif((NULL AND abs(-9223372036854775808)) COLLATE "
               "BINARY,7,8))",
               "UPDATE u SET v=iif(id=1,v+1,iif(likely(NULL AND abs(-9223372036854775808)),7,8))",
               "UPDATE u SET v=iif(id=1,v+1,"
               "iif((NULL AND abs(-9223372036854775808)) COLLATE BINARY,7,8))",
           }) {
        SCOPED_TRACE(sql);
        {
          auto statement = PrepareOne(session, sql);
          const auto failed = statement.Step();
          ASSERT_FALSE(failed.has_value());
          EXPECT_EQ(ErrorCode::Generic, failed.error().code());
          EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
        }
        const auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
        ASSERT_EQ(2U, rows.size());
        EXPECT_EQ(1, rows[0][0].integer_value());
        EXPECT_EQ(explicit_transaction ? 11 : 10, rows[0][1].integer_value());
        EXPECT_EQ(2, rows[1][0].integer_value());
        EXPECT_EQ(20, rows[1][1].integer_value());
        EXPECT_EQ(!explicit_transaction, session.autocommit());
      }
      if (explicit_transaction) {
        ExecuteDone(session, "ROLLBACK");
        const auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
        ASSERT_EQ(2U, rows.size());
        EXPECT_EQ(10, rows[0][1].integer_value());
        EXPECT_EQ(20, rows[1][1].integer_value());
        EXPECT_TRUE(session.autocommit());
      }
    }
  }
}

TEST(WriteSession, ExecutesUncorrelatedMutationQueriesThroughSharedReadProducers) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{
        WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
    auto& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
    ExecuteDone(session, "INSERT INTO u VALUES(1,10)");
    ExecuteDone(session, "INSERT INTO u VALUES(2,20)");
    ExecuteDone(session, "INSERT INTO u VALUES(3,30)");
    ExecuteDone(session, "INSERT INTO u VALUES(4,(SELECT max(v) FROM u))");
    ExecuteDone(session, "UPDATE u SET v=(SELECT max(v) FROM u)+id");
    ExecuteDone(session, "UPDATE u SET v=v+100 WHERE (SELECT count(*) FROM u)=4");
    {
      const auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
      ASSERT_EQ(4U, rows.size());
      for (std::size_t index = 0; index < rows.size(); ++index) {
        EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][0].integer_value());
        EXPECT_EQ(static_cast<std::int64_t>(index + 131U), rows[index][1].integer_value());
      }
    }
    ExecuteDone(session, "DELETE FROM u WHERE id<=(SELECT max(id)-2 FROM u)");
    ExecuteDone(session,
                "DELETE FROM u WHERE id=4 AND EXISTS("
                "SELECT abs(-9223372036854775808) FROM u)");
    const auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(3, rows[0][0].integer_value());
    EXPECT_EQ(133, rows[0][1].integer_value());
    EXPECT_TRUE(session.autocommit());
    EXPECT_GT(fixture.vfs->total_database_syncs(), 0U);
    EXPECT_GT(fixture.vfs->total_journal_syncs(), 0U);
  }
}

TEST(WriteSession, ResetsSharedMutationQueryCachesAndBindsEveryQueryParameter) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{
        WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
    auto& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
    ExecuteDone(session, "INSERT INTO u VALUES(1,10)");
    ExecuteDone(session, "INSERT INTO u VALUES(2,20)");
    auto statement = PrepareOne(session, "UPDATE u SET v=(SELECT ?1)+(SELECT count(*) FROM u)");
    EXPECT_EQ(1U, statement.parameter_count());
    RequireStatus(statement.Bind(1, SqlValue::Integer(10)));
    EXPECT_EQ(WriteStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ(2U, session.changes());
    RequireStatus(statement.Reset());
    ExecuteDone(session, "INSERT INTO u VALUES(3,30)");
    RequireStatus(statement.Bind(1, SqlValue::Integer(20)));
    EXPECT_EQ(WriteStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ(3U, session.changes());
    RequireStatus(statement.Finalize());
    const auto updated = QueryRows(session, "SELECT v FROM u ORDER BY id");
    ASSERT_EQ(3U, updated.size());
    for (const auto& row : updated) {
      EXPECT_EQ(23, row[0].integer_value());
    }
    ExecuteDone(session, "INSERT INTO u VALUES(4,(SELECT v FROM u WHERE 0))");
    const auto empty = QueryRows(session, "SELECT v FROM u WHERE id=4");
    ASSERT_EQ(1U, empty.size());
    EXPECT_EQ(SqlValueType::Null, empty[0][0].type());
    EXPECT_GT(fixture.vfs->total_database_syncs(), 0U);
    EXPECT_GT(fixture.vfs->total_journal_syncs(), 0U);
  }
}

TEST(WriteSession, RollsBackLatePrivateQueryErrorsAndRetainsEarlierExplicitWrites) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    for (const bool explicit_transaction : {false, true}) {
      SCOPED_TRACE(static_cast<unsigned>(mode));
      SCOPED_TRACE(explicit_transaction);
      SessionFixture fixture{
          WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
      auto& session = fixture.Get();
      ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
      ExecuteDone(session, "INSERT INTO u VALUES(1,10)");
      ExecuteDone(session, "INSERT INTO u VALUES(2,20)");
      ExecuteDone(session, "INSERT INTO u VALUES(3,30)");
      if (explicit_transaction) {
        ExecuteDone(session, "BEGIN");
        ExecuteDone(session, "INSERT INTO u VALUES(9,90)");
      }
      auto failing =
          PrepareOne(session, "UPDATE u SET v=iif(id=3,(SELECT abs(-9223372036854775808)),v+1)");
      const auto failure = failing.Step();
      ASSERT_FALSE(failure.has_value());
      EXPECT_EQ(ErrorCode::Generic, failure.error().code());
      EXPECT_EQ(!explicit_transaction, session.autocommit());
      EXPECT_EQ(0U, session.changes());
      const auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
      ASSERT_EQ(explicit_transaction ? 4U : 3U, rows.size());
      for (const auto& row : rows) {
        ASSERT_TRUE(row[0].integer_value().has_value());
        EXPECT_EQ(*row[0].integer_value() * 10, row[1].integer_value());
      }
      const auto reset = failing.Reset();
      ASSERT_FALSE(reset.has_value());
      EXPECT_EQ(ErrorCode::Generic, reset.error().code());
      if (explicit_transaction) {
        ExecuteDone(session, "ROLLBACK");
      }
      EXPECT_TRUE(session.autocommit());
      EXPECT_EQ(3U, QueryRows(session, "SELECT id FROM u").size());
      EXPECT_GT(fixture.vfs->total_database_syncs(), 0U);
      EXPECT_GT(fixture.vfs->total_journal_syncs(), 0U);
    }
  }
}

TEST(WriteSession, ReusesNestedLocalCapturesAggregatesAndCompoundQueryProducersInMutations) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{
        WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
    auto& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
    ExecuteDone(session, "INSERT INTO u VALUES(1,10)");
    ExecuteDone(session, "INSERT INTO u VALUES(2,20)");
    ExecuteDone(session, "INSERT INTO u VALUES(3,30)");
    ExecuteDone(session, "UPDATE u SET v=(SELECT (SELECT q.v) FROM u q ORDER BY q.id DESC)");
    ExecuteDone(session,
                "UPDATE u SET v=(SELECT sum(a.id) FROM u a JOIN u b ON b.id=a.id "
                "GROUP BY a.v ORDER BY sum(a.id) DESC LIMIT 1)");
    {
      const auto grouped = QueryRows(session, "SELECT v FROM u ORDER BY id");
      ASSERT_EQ(3U, grouped.size());
      for (const auto& row : grouped) {
        EXPECT_EQ(6, row[0].integer_value());
      }
    }
    ExecuteDone(session, "UPDATE u SET v=(SELECT 2 UNION SELECT 9 ORDER BY 1 DESC LIMIT 1)");
    ExecuteDone(session, "INSERT INTO u VALUES(4,(VALUES(7),(8)))");
    ExecuteDone(session,
                "DELETE FROM u WHERE id=2 AND EXISTS("
                "SELECT abs(-9223372036854775808) FROM u ORDER BY abs(-9223372036854775808))");
    const auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
    ASSERT_EQ(3U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(9, rows[0][1].integer_value());
    EXPECT_EQ(3, rows[1][0].integer_value());
    EXPECT_EQ(9, rows[1][1].integer_value());
    EXPECT_EQ(4, rows[2][0].integer_value());
    EXPECT_EQ(7, rows[2][1].integer_value());
    EXPECT_GT(fixture.vfs->total_database_syncs(), 0U);
    EXPECT_GT(fixture.vfs->total_journal_syncs(), 0U);
  }
}

TEST(WriteSession, RejectsMutationTargetCapturesWithoutPublishingPartialWrites) {
  SessionFixture fixture;
  auto& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
  ExecuteDone(session, "INSERT INTO u VALUES(1,10)");
  for (const std::string_view sql : {
           "UPDATE u SET v=(SELECT u.v)",
           "DELETE FROM u WHERE EXISTS(SELECT u.v FROM u inner_q WHERE 0)",
           "UPDATE u SET v=(SELECT 1,2)",
           "UPDATE u SET v=(SELECT sum(u.v))",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
    EXPECT_TRUE(session.autocommit());
  }
  const auto rows = QueryRows(session, "SELECT id,v FROM u");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(10, rows[0][1].integer_value());
}

TEST(WriteSession, ChecksAllUpdateNamesButEvaluatesOnlyRightmostValues) {
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{
        WriteSessionOptions{.temporary_storage = TemporaryStorageOptions{.mode = mode}}};
    auto& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
    ExecuteDone(session, "INSERT INTO u VALUES(1,10)");
    ExecuteDone(session, "INSERT INTO u VALUES(2,20)");
    for (const std::string_view sql : {
             "UPDATE u SET v=(SELECT abs(-9223372036854775808)),v=7",
             "UPDATE u SET v=abs(-9223372036854775808),v=7",
             "UPDATE u SET rowid=(SELECT abs(-9223372036854775808)),id=id",
             "UPDATE u SET v=(SELECT 1,2),v=7",
             "UPDATE u SET v=(SELECT 1 FROM u ORDER BY v COLLATE missing),v=7",
             "UPDATE u SET v=('a' COLLATE missing)='A',v=7",
         }) {
      SCOPED_TRACE(sql);
      ExecuteDone(session, sql);
    }
    for (const std::string_view sql : {
             "UPDATE u SET v=(SELECT missing_rhs FROM u),v=7",
             "UPDATE u SET v=(SELECT abs()),v=7",
             "UPDATE u SET v=(SELECT 1 UNION SELECT 1,2),v=7",
             "UPDATE u SET v=(SELECT 1,2) WHERE 0",
             "UPDATE u SET v=('a' COLLATE missing)='A' WHERE 0",
         }) {
      SCOPED_TRACE(sql);
      const auto rejected = session.Prepare(Utf8View{sql});
      ASSERT_FALSE(rejected.has_value());
      EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
    }
    const auto missing =
        session.Prepare(Utf8View{"UPDATE u SET missing_target=(SELECT missing_rhs),v=7"});
    ASSERT_FALSE(missing.has_value());
    EXPECT_NE(std::string::npos, missing.error().ToString().find("missing_rhs"));
    const auto rows = QueryRows(session, "SELECT id,v FROM u ORDER BY id");
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(2, rows[1][0].integer_value());
    EXPECT_EQ(7, rows[0][1].integer_value());
    EXPECT_EQ(7, rows[1][1].integer_value());
    EXPECT_GT(fixture.vfs->total_database_syncs(), 0U);
    EXPECT_GT(fixture.vfs->total_journal_syncs(), 0U);
  }
}

TEST(WriteSession, ChecksNewRowidsBeforeEvaluatingOrdinaryUpdateQueries) {
  SessionFixture fixture;
  auto& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
  ExecuteDone(session, "INSERT INTO u VALUES(1,10)");
  struct Case {
    std::string_view sql;
    ErrorCode expected;
  };
  for (const Case test : {
           Case{.sql = "UPDATE u SET v=(SELECT 1 LIMIT 'x'),id=(SELECT abs(-9223372036854775808))",
                .expected = ErrorCode::Generic},
           Case{.sql = "UPDATE u SET v=(SELECT abs(-9223372036854775808)),id=(SELECT 'x')",
                .expected = ErrorCode::TypeMismatch},
       }) {
    SCOPED_TRACE(test.sql);
    {
      auto statement = PrepareOne(session, test.sql);
      const auto rejected = statement.Step();
      ASSERT_FALSE(rejected.has_value());
      EXPECT_EQ(test.expected, rejected.error().code());
    }
    EXPECT_TRUE(session.autocommit());
  }
  const auto rows = QueryRows(session, "SELECT id,v FROM u");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(10, rows[0][1].integer_value());
  EXPECT_GT(fixture.vfs->total_database_syncs(), 0U);
  EXPECT_GT(fixture.vfs->total_journal_syncs(), 0U);
}

TEST(WriteSession, ReportsAggregateMisuseTransitivelyDuringUpdateNameOnlyBinding) {
  SessionFixture fixture;
  auto& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE u(id INTEGER PRIMARY KEY,v INTEGER)");
  for (const std::string_view sql : {
           "UPDATE u SET missing_target=sum((SELECT 1,2))",
           "UPDATE u SET v=sum((SELECT 1,2)),v=7",
           "UPDATE u SET v=(SELECT 1,2)+sum((SELECT 3,4))",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
    EXPECT_NE(std::string::npos,
              rejected.error().ToString().find("misuse of aggregate function sum()"));
    EXPECT_TRUE(session.autocommit());
  }
}

TEST(WriteSession, UsesConfiguredAutomaticLookupAndReleasesItAcrossResetAndFinalize) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::File, TemporaryStoreMode::Memory}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    SessionFixture fixture{
        WriteSessionOptions{
            .temporary_storage =
                TemporaryStorageOptions{
                    .mode = mode,
                    .sorter_memory_threshold =
                        mode == TemporaryStoreMode::File ? ByteCount{1024} : ByteCount{1},
                },
        },
    };
    WriteSession& session = fixture.Get();
    ExecuteDone(session, "CREATE TABLE p(id INTEGER PRIMARY KEY,k TEXT)");
    ExecuteDone(session,
                "CREATE TABLE r(id INTEGER PRIMARY KEY,k TEXT,payload TEXT,v REAL DEFAULT 2)");
    ExecuteDone(session, "INSERT INTO p VALUES(1,'A')");
    ExecuteDone(session, "INSERT INTO p VALUES(2,'missing')");
    ExecuteDone(session, "INSERT INTO p VALUES(3,NULL)");
    ExecuteDone(session, "INSERT INTO r(id,k,payload) VALUES(10,'a','first')");
    ExecuteDone(session, "INSERT INTO r(id,k,payload) VALUES(11,'A','second')");
    ExecuteDone(session, "INSERT INTO r(id,k,payload) VALUES(12,NULL,'null-key')");
    ASSERT_FALSE(fixture.vfs->pathless_file_present());
    WriteStatement statement = PrepareOne(session,
                                          "SELECT p.id,r.id,r.payload,r.v FROM p LEFT JOIN r "
                                          "ON r.k=p.k COLLATE NOCASE WHERE p.id<=?1");
    RequireStatus(statement.Bind(1, SqlValue::Integer(3)));
    ASSERT_EQ(WriteStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, statement.row()[0].integer_value());
    EXPECT_EQ(10, statement.row()[1].integer_value());
    EXPECT_EQ("first", Text(statement.row()[2]));
    EXPECT_EQ(SqlValueType::Real, statement.row()[3].type());
    EXPECT_EQ(2.0, statement.row()[3].real_value());
    EXPECT_EQ(mode == TemporaryStoreMode::File, fixture.vfs->pathless_file_present());
    const SqlValue retained = statement.row()[2].Clone();
    ASSERT_EQ(WriteStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(11, statement.row()[1].integer_value());
    EXPECT_EQ("second", Text(statement.row()[2]));
    for (const std::int64_t id : {2, 3}) {
      ASSERT_EQ(WriteStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(id, statement.row()[0].integer_value());
      for (std::size_t field = 1; field < statement.row().size(); ++field) {
        EXPECT_EQ(SqlValueType::Null, statement.row()[field].type());
      }
    }
    EXPECT_EQ(WriteStep::Done, TakeValue(statement.Step()));
    EXPECT_FALSE(fixture.vfs->pathless_file_present());
    EXPECT_EQ("first", Text(retained));
    RequireStatus(statement.Reset());
    RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
    ASSERT_EQ(WriteStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(10, statement.row()[1].integer_value());
    RequireStatus(statement.Reset());
    EXPECT_FALSE(fixture.vfs->pathless_file_present());
    RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
    EXPECT_EQ(WriteStep::Done, TakeValue(statement.Step()));
    EXPECT_FALSE(fixture.vfs->pathless_file_present());
    RequireStatus(statement.Finalize());

    const auto unmatched = QueryRows(session,
                                     "SELECT p.id FROM p LEFT JOIN r ON r.k=p.k COLLATE NOCASE "
                                     "WHERE r.id IS NULL OR r.id<0");
    ASSERT_EQ(2U, unmatched.size());
    EXPECT_EQ(2, unmatched[0][0].integer_value());
    EXPECT_EQ(3, unmatched[1][0].integer_value());
    const auto nulls = QueryRows(
        session, "SELECT count(r.id),sum(r.v) FROM p LEFT JOIN r ON r.k IS p.k COLLATE NOCASE");
    ASSERT_EQ(1U, nulls.size());
    EXPECT_EQ(3, nulls[0][0].integer_value());
    EXPECT_EQ(SqlValueType::Real, nulls[0][1].type());
    EXPECT_EQ(6.0, nulls[0][1].real_value());
    EXPECT_FALSE(fixture.vfs->pathless_file_present());
    EXPECT_TRUE(session.autocommit());
  }
}

TEST(WriteSession, JoinsEmptyAndNewlyWrittenSourcesWithoutInventingRows) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE a(id INTEGER PRIMARY KEY)");
  ExecuteDone(session, "CREATE TABLE b(id INTEGER PRIMARY KEY)");
  ExecuteDone(session, "INSERT INTO a VALUES(1)");
  ExecuteDone(session, "INSERT INTO a VALUES(2)");
  EXPECT_TRUE(QueryRows(session, "SELECT a.id,b.id FROM a INNER JOIN b ON a.id=b.id").empty());
  EXPECT_TRUE(QueryRows(session, "SELECT b.id,a.id FROM b LEFT JOIN a ON a.id=b.id").empty());
  EXPECT_TRUE(QueryRows(session, "SELECT a.id,b.id FROM a RIGHT JOIN b ON a.id=b.id").empty());
  EXPECT_TRUE(QueryRows(session, "SELECT a.id,b.id FROM b a FULL JOIN b b ON a.id=b.id").empty());
  const auto full_empty_right =
      QueryRows(session, "SELECT a.id,b.id FROM a FULL JOIN b ON a.id=b.id ORDER BY a.id");
  ASSERT_EQ(2U, full_empty_right.size());
  for (std::size_t index = 0; index < full_empty_right.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), full_empty_right[index][0].integer_value());
    EXPECT_EQ(SqlValueType::Null, full_empty_right[index][1].type());
  }
  const auto full_empty_left =
      QueryRows(session, "SELECT b.id,a.id FROM b FULL JOIN a ON a.id=b.id ORDER BY a.id");
  ASSERT_EQ(2U, full_empty_left.size());
  for (std::size_t index = 0; index < full_empty_left.size(); ++index) {
    EXPECT_EQ(SqlValueType::Null, full_empty_left[index][0].type());
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), full_empty_left[index][1].integer_value());
  }
  const auto right_empty_prefix =
      QueryRows(session, "SELECT b.id,a.id FROM b RIGHT JOIN a ON a.id=b.id ORDER BY a.id");
  ASSERT_EQ(2U, right_empty_prefix.size());
  for (std::size_t index = 0; index < right_empty_prefix.size(); ++index) {
    EXPECT_EQ(SqlValueType::Null, right_empty_prefix[index][0].type());
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), right_empty_prefix[index][1].integer_value());
  }
  for (const std::string_view condition : {"", " ON a.id=b.id", " USING(id)"}) {
    const auto rows = QueryRows(session, "SELECT a.id,b.id,b._rowid_ FROM a LEFT JOIN b" +
                                             std::string{condition} + " ORDER BY a.id");
    ASSERT_EQ(2U, rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][0].integer_value());
      EXPECT_EQ(SqlValueType::Null, rows[index][1].type());
      EXPECT_EQ(SqlValueType::Null, rows[index][2].type());
    }
  }
  ExecuteDone(session, "INSERT INTO b VALUES(2)");
  const auto matched =
      QueryRows(session, "SELECT a.id,b.id FROM a LEFT JOIN b ON a.id=b.id ORDER BY a.id");
  ASSERT_EQ(2U, matched.size());
  EXPECT_EQ(SqlValueType::Null, matched[0][1].type());
  EXPECT_EQ(2, matched[1][1].integer_value());
  EXPECT_TRUE(
      QueryRows(session, "SELECT a.id FROM a LEFT JOIN b ON a.id=b.id WHERE b.id>99").empty());
  const auto empty = QueryRows(session, "SELECT count(),count(b.id) FROM a LEFT JOIN b ON 0");
  ASSERT_EQ(1U, empty.size());
  EXPECT_EQ(2, empty[0][0].integer_value());
  EXPECT_EQ(0, empty[0][1].integer_value());
  EXPECT_TRUE(session.autocommit());
}

TEST(WriteSession, ComparesUsingColumnsWithCanonicalAffinityAndNullSemantics) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE l(k TEXT,lvalue INTEGER)");
  ExecuteDone(session, "CREATE TABLE r(k TEXT,rvalue INTEGER)");
  ExecuteDone(session, "INSERT INTO l VALUES('A',1)");
  ExecuteDone(session, "INSERT INTO l VALUES('n',2)");
  ExecuteDone(session, "INSERT INTO l VALUES(NULL,3)");
  ExecuteDone(session, "INSERT INTO r VALUES('a',10)");
  ExecuteDone(session, "INSERT INTO r VALUES(NULL,30)");
  const auto forward =
      QueryRows(session, "SELECT k,r.k,lvalue,rvalue FROM l LEFT JOIN r USING(k) ORDER BY lvalue");
  ASSERT_EQ(3U, forward.size());
  EXPECT_EQ("A", Text(forward[0][0]));
  EXPECT_EQ("n", Text(forward[1][0]));
  for (const auto& row : forward) {
    EXPECT_EQ(SqlValueType::Null, row[1].type());
    EXPECT_EQ(SqlValueType::Null, row[3].type());
  }
  EXPECT_EQ(SqlValueType::Null, forward[2][0].type());
  const auto reversed =
      QueryRows(session, "SELECT k,l.k,rvalue,lvalue FROM r LEFT JOIN l USING(k) ORDER BY rvalue");
  ASSERT_EQ(2U, reversed.size());
  for (const auto& row : reversed) {
    EXPECT_EQ(SqlValueType::Null, row[1].type());
    EXPECT_EQ(SqlValueType::Null, row[3].type());
  }
  ExecuteDone(session, "CREATE TABLE numeric_key(k INTEGER,rvalue INTEGER)");
  ExecuteDone(session, "INSERT INTO numeric_key VALUES(1,40)");
  ExecuteDone(session, "INSERT INTO l VALUES('01',4)");
  const auto numeric = QueryRows(session, "SELECT k,n.k,lvalue FROM l JOIN numeric_key n USING(k)");
  ASSERT_EQ(1U, numeric.size());
  EXPECT_EQ("01", Text(numeric[0][0]));
  EXPECT_EQ(1, numeric[0][1].integer_value());
  EXPECT_EQ(4, numeric[0][2].integer_value());
}

TEST(WriteSession, ExecutesWritablePipelineAndPublishesConnectionState) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(0U, session.changes());
  EXPECT_EQ(0, session.last_insert_rowid());

  ExecuteDone(session,
              "CREATE TABLE Items("
              "id INTEGER PRIMARY KEY, "
              "Name TEXT NOT NULL DEFAULT 'seed', "
              "Score REAL"
              ")");
  EXPECT_EQ(0U, session.changes());

  WriteStatement insert = PrepareOne(session, "INSERT INTO Items(Name,Score) VALUES(?1,?2)");
  EXPECT_EQ(2U, insert.parameter_count());
  RequireStatus(insert.Bind(1, SqlValue::Text("alpha")));
  RequireStatus(insert.Bind(2, SqlValue::Integer(7)));
  EXPECT_EQ(WriteStep::Done, TakeValue(insert.Step()));
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(1, session.last_insert_rowid());

  WriteStatement duplicate =
      PrepareOne(session, "INSERT INTO Items(id,Name) VALUES(1,'duplicate')");
  const auto duplicate_result = duplicate.Step();
  ASSERT_FALSE(duplicate_result.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate_result.error().code());
  EXPECT_EQ(0U, session.changes());
  EXPECT_EQ(1, session.last_insert_rowid());
  const Status duplicate_finalize = duplicate.Finalize();
  ASSERT_FALSE(duplicate_finalize.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate_finalize.error().code());

  auto rows = QueryRows(session, "SELECT id,Name,Score FROM Items");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ("alpha", Text(rows[0][1]));
  EXPECT_EQ(7.0, rows[0][2].real_value());

  ExecuteDone(session, "UPDATE Items SET Name='updated' WHERE id=1");
  EXPECT_EQ(1U, session.changes());
  rows = QueryRows(session, "SELECT Name FROM Items WHERE id=1");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("updated", Text(rows[0][0]));

  ExecuteDone(session, "DELETE FROM Items WHERE id=1");
  EXPECT_EQ(1U, session.changes());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM Items").empty());

  ExecuteDone(session, "CREATE TABLE IF NOT EXISTS Items(a UNIQUE)");
  EXPECT_EQ(1U, session.changes());
}

TEST(WriteSession, JournalFreeFullErrorRollsBackTheExplicitTransaction) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY,Name TEXT)");
  ExecuteDone(session, "BEGIN");
  ExecuteDone(session, "INSERT INTO Items VALUES(1,'prior')");
  ExecuteDone(session, "INSERT INTO Items VALUES(9223372036854775807,'maximum')");
  fixture.vfs->SetRandomByte(std::byte{0});

  WriteStatement insert = PrepareOne(session, "INSERT INTO Items(Name) VALUES('full')");
  const auto failed = insert.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Full, failed.error().code());
  EXPECT_TRUE(session.autocommit());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM Items").empty());
}

TEST(WriteSession, NoOpDdlKeepsReadAdmissionAndPriorScope) {
  for (const bool indexed : {false, true}) {
    for (unsigned scope = 0U; scope < 4U; ++scope) {
      SCOPED_TRACE(indexed);
      SCOPED_TRACE(scope);
      SessionFixture fixture;
      auto& session = fixture.Get();
      ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY,v TEXT)");
      ExecuteDone(session, "INSERT INTO t VALUES(1,'one')");
      ExecuteDone(session, "CREATE INDEX t_v ON t(v)");
      auto statement =
          PrepareOne(session, indexed ? "CREATE INDEX IF NOT EXISTS t_v ON t(no_such_column)"
                                      : "CREATE TABLE IF NOT EXISTS t(a UNIQUE)");
      if (scope == 1U || scope == 3U) {
        ExecuteDone(session, "BEGIN");
      } else if (scope == 2U) {
        ExecuteDone(session, "SAVEPOINT kept");
      }
      if (scope == 3U) {
        ExecuteDone(session, "INSERT INTO t VALUES(2,'two')");
      }
      const auto writes = fixture.vfs->total_database_writes();
      const auto syncs = fixture.vfs->total_database_syncs();
      const auto journals = fixture.vfs->total_journal_writes();
      fixture.vfs->FailNextDatabaseLock(DatabaseLock::Reserved, ErrorCode::Busy);
      ASSERT_EQ(WriteStep::Done, TakeValue(statement.Step()));
      EXPECT_EQ(scope == 0U   ? DatabaseLock::None
                : scope == 3U ? DatabaseLock::Reserved
                              : DatabaseLock::Shared,
                fixture.vfs->database_lock());
      EXPECT_EQ(scope == 0U, session.autocommit());
      EXPECT_EQ(writes, fixture.vfs->total_database_writes());
      EXPECT_EQ(syncs, fixture.vfs->total_database_syncs());
      EXPECT_EQ(journals, fixture.vfs->total_journal_writes());
      EXPECT_EQ(1U, session.changes());
      EXPECT_EQ(scope == 3U ? 2 : 1, session.last_insert_rowid());
      RequireStatus(statement.Reset());
      EXPECT_EQ(WriteStep::Done, TakeValue(statement.Step()));
      RequireStatus(statement.Finalize());
      const auto rows = QueryRows(session, "SELECT id,v FROM t ORDER BY id");
      ASSERT_EQ(scope == 3U ? 2U : 1U, rows.size());
      EXPECT_EQ("one", Text(rows[0][1]));
      if (scope == 3U) {
        EXPECT_EQ("two", Text(rows[1][1]));
      } else {
        auto actual_write = PrepareOne(session, "INSERT INTO t VALUES(3,'blocked')");
        const auto blocked = actual_write.Step();
        ASSERT_FALSE(blocked.has_value());
        EXPECT_EQ(ErrorCode::Busy, blocked.error().code());
      }
      if (scope != 0U) {
        if (scope == 2U) {
          ExecuteDone(session, "ROLLBACK TO kept");
        }
        ExecuteDone(session, "ROLLBACK");
      }
    }
  }
}

TEST(WriteSession, RepreparesDdlUsingReplacementAccess) {
  for (const bool indexed : {false, true}) {
    for (const bool becomes_no_op : {false, true}) {
      SCOPED_TRACE(indexed);
      SCOPED_TRACE(becomes_no_op);
      SessionFixture fixture;
      auto& session = fixture.Get();
      ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY,v TEXT)");
      ExecuteDone(session, "INSERT INTO t VALUES(1,'one')");
      const std::string_view create =
          indexed ? "CREATE INDEX IF NOT EXISTS target ON t(v)"
                  : "CREATE TABLE IF NOT EXISTS target(id INTEGER PRIMARY KEY)";
      if (!becomes_no_op) {
        ExecuteDone(session, "BEGIN");
        ExecuteDone(session, create);
      }
      auto statement = PrepareOne(session, create);
      if (becomes_no_op) {
        ExecuteDone(session, create);
      } else {
        ExecuteDone(session, "ROLLBACK");
      }
      if (!becomes_no_op) {
        fixture.vfs->FailNextDatabaseLock(DatabaseLock::Reserved, ErrorCode::Busy);
      }
      const auto first = statement.Step();
      if (becomes_no_op) {
        ASSERT_TRUE(first.has_value());
        EXPECT_EQ(WriteStep::Done, *first);
        RequireStatus(statement.Reset());
        fixture.vfs->FailNextDatabaseLock(DatabaseLock::Reserved, ErrorCode::Busy);
      } else {
        ASSERT_FALSE(first.has_value());
        EXPECT_EQ(ErrorCode::Busy, first.error().code());
        const auto reset = statement.Reset();
        ASSERT_FALSE(reset.has_value());
        EXPECT_EQ(ErrorCode::Busy, reset.error().code());
      }
      EXPECT_EQ(WriteStep::Done, TakeValue(statement.Step()));
      RequireStatus(statement.Finalize());
      const auto schema = QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='target'");
      ASSERT_EQ(1U, schema.size());
      EXPECT_EQ("target", Text(schema[0][0]));
      EXPECT_EQ(1U, session.changes());
      EXPECT_EQ(1, session.last_insert_rowid());
      const auto rows = QueryRows(session, "SELECT v FROM t");
      ASSERT_EQ(1U, rows.size());
      EXPECT_EQ("one", Text(rows[0][0]));
    }
  }
}

TEST(WriteSession, NoOpDdlReadFailuresRetainNativeRollbackPolicy) {
  for (const auto* const sql :
       {"CREATE TABLE IF NOT EXISTS t(a UNIQUE)",
        "CREATE INDEX IF NOT EXISTS t_v ON t(no_such_column)", "SELECT id FROM t"}) {
    for (const auto failure :
         {ErrorCode::Interrupted, ErrorCode::Io, ErrorCode::Full, ErrorCode::OutOfMemory}) {
      SCOPED_TRACE(sql);
      SCOPED_TRACE(static_cast<unsigned>(failure));
      SessionFixture fixture;
      auto& session = fixture.Get();
      ExecuteDone(session, "CREATE TABLE t(id INTEGER PRIMARY KEY,v TEXT)");
      ExecuteDone(session, "INSERT INTO t VALUES(1,'one')");
      ExecuteDone(session, "CREATE INDEX t_v ON t(v)");
      auto statement = PrepareOne(session, sql);
      ExecuteDone(session, "BEGIN");
      const auto writes = fixture.vfs->total_database_writes();
      const auto syncs = fixture.vfs->total_database_syncs();
      fixture.vfs->FailDatabaseReadAfter(0U, failure);
      const auto failed = statement.Step();
      ASSERT_FALSE(failed.has_value());
      EXPECT_EQ(failure, failed.error().code());
      const bool read_only = std::string_view{sql}.starts_with("SELECT");
      const bool full = failure != ErrorCode::Interrupted || !read_only;
      EXPECT_EQ(full, session.autocommit());
      EXPECT_EQ(writes, fixture.vfs->total_database_writes());
      EXPECT_EQ(syncs, fixture.vfs->total_database_syncs());
      EXPECT_EQ(1U, session.changes());
      EXPECT_EQ(1, session.last_insert_rowid());
      const auto reset = statement.Reset();
      ASSERT_FALSE(reset.has_value());
      EXPECT_EQ(failure, reset.error().code());
      EXPECT_EQ(read_only ? WriteStep::Row : WriteStep::Done, TakeValue(statement.Step()));
      RequireStatus(statement.Finalize());
      if (!full) {
        ExecuteDone(session, "ROLLBACK");
      }
    }
  }
}

TEST(WriteSession, ConditionalJournalsPreserveOuterWorkAfterOrdinaryAbort) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY,n INTEGER)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1,1)");
  ExecuteDone(session, "INSERT INTO Items VALUES(2,-9223372036854775808)");
  ExecuteDone(session, "BEGIN");
  ExecuteDone(session, "INSERT INTO Items VALUES(3,3)");

  for (const std::string_view sql :
       {"INSERT INTO Items VALUES(1,99)", "UPDATE Items SET n=abs(n)+10 WHERE id=2",
        "UPDATE Items SET n=abs(n)+10"}) {
    SCOPED_TRACE(sql);
    WriteStatement statement = PrepareOne(session, sql);
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_FALSE(session.autocommit());
    EXPECT_EQ(0U, session.changes());
    const auto reset = statement.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(failed.error().code(), reset.error().code());
    const auto rows = QueryRows(session, "SELECT id,n FROM Items ORDER BY id");
    ASSERT_EQ(3U, rows.size());
    EXPECT_EQ(1, rows[0][1].integer_value());
    EXPECT_EQ(3, rows[2][1].integer_value());
  }
  ExecuteDone(session, "COMMIT");
}

TEST(WriteSession, MapsTransactionsSavepointsAndRollbackVisibility) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT)");

  ExecuteDone(session, "BEGIN");
  ExecuteDone(session, "INSERT INTO Items VALUES(9,'kept')");
  WriteStatement duplicate = PrepareOne(session, "INSERT INTO Items VALUES(9,'duplicate')");
  const auto duplicate_result = duplicate.Step();
  ASSERT_FALSE(duplicate_result.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate_result.error().code());
  EXPECT_EQ(0U, session.changes());
  EXPECT_FALSE(session.autocommit());
  auto retained = QueryRows(session, "SELECT Name FROM Items WHERE id=9");
  ASSERT_EQ(1U, retained.size());
  EXPECT_EQ("kept", Text(retained[0][0]));
  ExecuteDone(session, "COMMIT");
  EXPECT_TRUE(session.autocommit());
  ExecuteDone(session, "DELETE FROM Items WHERE id=9");

  ExecuteDone(session, "BEGIN IMMEDIATE");
  EXPECT_FALSE(session.autocommit());
  ExecuteDone(session, "INSERT INTO Items VALUES(1,'rolled back')");
  EXPECT_EQ(1, session.last_insert_rowid());
  ExecuteDone(session, "ROLLBACK");
  EXPECT_TRUE(session.autocommit());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM Items").empty());
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(1, session.last_insert_rowid());

  ExecuteDone(session, "SAVEPOINT outer");
  EXPECT_FALSE(session.autocommit());
  ExecuteDone(session, "INSERT INTO Items VALUES(2,'savepoint')");
  ExecuteDone(session, "ROLLBACK TO outer");
  ExecuteDone(session, "RELEASE outer");
  EXPECT_TRUE(session.autocommit());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM Items").empty());

  WriteStatement invalid_commit = PrepareOne(session, "COMMIT");
  const auto failed = invalid_commit.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
}

TEST(WriteSession, EnforcesStatementLifecycleResetAndBusyRules) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1,'one')");
  ExecuteDone(session, "INSERT INTO Items VALUES(2,'two')");

  WriteStatement select = PrepareOne(session, "SELECT id FROM Items ORDER BY id");
  EXPECT_EQ(WriteStep::Row, TakeValue(select.Step()));
  EXPECT_EQ(1, select.row()[0].integer_value());
  // Interleaved DELETE on the same table succeeds while SELECT is mid-row;
  // row 2 is deleted so the next step finishes cleanly.
  WriteStatement interleaved = PrepareOne(session, "DELETE FROM Items WHERE id=2");
  EXPECT_EQ(WriteStep::Done, TakeValue(interleaved.Step()));
  EXPECT_EQ(WriteStep::Done, TakeValue(select.Step()));
  RequireStatus(select.Reset());
  RequireStatus(interleaved.Reset());

  WriteStatement reusable = PrepareOne(session, "INSERT INTO Items VALUES(?1,?2)");
  RequireStatus(reusable.Bind(1, SqlValue::Integer(3)));
  RequireStatus(reusable.Bind(2, SqlValue::Text("three")));
  EXPECT_EQ(WriteStep::Done, TakeValue(reusable.Step()));
  RequireStatus(reusable.Reset());
  RequireStatus(reusable.Bind(1, SqlValue::Integer(4)));
  RequireStatus(reusable.Bind(2, SqlValue::Text("four")));
  EXPECT_EQ(WriteStep::Done, TakeValue(reusable.Step()));

  const auto rows = QueryRows(session, "SELECT id FROM Items");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(3, rows[1][0].integer_value());
  EXPECT_EQ(4, rows[2][0].integer_value());
}

TEST(WriteSession, AcceptsTemporaryStorageOptionsAndRejectsInvalidConfiguration) {
  const WriteSessionOptions options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::Memory,
              .sorter_memory_threshold = ByteCount{8192},
          },
  };
  WriteSession session = TakeValue(WriteSession::Open(
      std::make_unique<test::WritePagerFixedVfs>(false), test::kWritePagerDatabasePath, options));
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT)");
  ExecuteDone(session, "INSERT INTO Items VALUES(2,'beta')");
  ExecuteDone(session, "INSERT INTO Items VALUES(1,'alpha')");
  ExecuteDone(session, "INSERT INTO Items VALUES(3,'gamma')");
  const auto rows = QueryRows(session, "SELECT id, Name FROM Items ORDER BY Name DESC LIMIT 2");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ("gamma", Text(rows[0][1]));
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ("beta", Text(rows[1][1]));

  WriteSessionOptions invalid = options;
  invalid.temporary_storage.sorter_memory_threshold = ByteCount{0};
  const TemporaryDirectory directory;
  const std::filesystem::path path = directory.DatabasePath();
  const auto path_rejected = WriteSession::Open(path.string(), invalid);
  ASSERT_FALSE(path_rejected.has_value());
  EXPECT_EQ(ErrorCode::Misuse, path_rejected.error().code());
  EXPECT_FALSE(std::filesystem::exists(path));

  const auto rejected = WriteSession::Open(std::make_unique<test::WritePagerFixedVfs>(false),
                                           test::kWritePagerDatabasePath, invalid);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Misuse, rejected.error().code());
}

TEST(WriteSession, PropagatesTemporaryStoreModeToStatementJournalSpillPolicy) {
  constexpr std::size_t kRowCount = 300;
  constexpr std::size_t kPayloadBytes = 400;
  constexpr std::size_t kFileCapacity = std::size_t{256U} * 1024U;
  using LargeWriteVfs = test::WritePagerMemoryVfs<kFileCapacity>;

  for (const TemporaryStoreMode mode : {TemporaryStoreMode::File, TemporaryStoreMode::Memory}) {
    SCOPED_TRACE(static_cast<unsigned>(mode));
    auto owned_vfs = std::make_unique<LargeWriteVfs>(false);
    const LargeWriteVfs* const vfs = owned_vfs.get();
    WriteSession session =
        TakeValue(WriteSession::Open(std::move(owned_vfs), test::kWritePagerDatabasePath,
                                     WriteSessionOptions{
                                         .temporary_storage =
                                             TemporaryStorageOptions{
                                                 .mode = mode,
                                             },
                                     }));
    ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, payload TEXT)");
    ExecuteDone(session, "BEGIN");
    const std::string original(kPayloadBytes, 'x');
    for (std::size_t index = 0; index < kRowCount; ++index) {
      ExecuteDone(session, "INSERT INTO Items VALUES(" + std::to_string(index + 1U) + ",'" +
                               original + "')");
    }
    ExecuteDone(session, "COMMIT");

    ExecuteDone(session, "BEGIN");
    const std::string replacement(kPayloadBytes, 'y');
    ExecuteDone(session, "UPDATE Items SET payload='" + replacement + "'");
    ExecuteDone(session, "SAVEPOINT retained");
    const std::string savepoint_replacement(kPayloadBytes, 'z');
    ExecuteDone(session, "UPDATE Items SET payload='" + savepoint_replacement + "'");
    EXPECT_EQ(mode == TemporaryStoreMode::File, vfs->pathless_open_count() > 0U);
    ExecuteDone(session, "ROLLBACK TO retained");
    ExecuteDone(session, "RELEASE retained");
    ExecuteDone(session, "ROLLBACK");
  }
}

TEST(WriteSession, MaintainsIndexesForDmlStatements) {
  const TemporaryDirectory directory;
  const std::filesystem::path path = directory.DatabasePath();
  std::filesystem::copy_file(IndexFixturePath(), path);
  WriteSession session = TakeValue(WriteSession::Open(path.string()));

  ExecuteDone(session,
              "INSERT INTO items(id,category,score,flag,payload) "
              "VALUES(5000,'category-new',42,0,x'00')");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(5000, session.last_insert_rowid());

  const auto category_rows =
      QueryRows(session, "SELECT id,score FROM items WHERE category='category-new'");
  ASSERT_EQ(1U, category_rows.size());
  EXPECT_EQ(5000, category_rows[0][0].integer_value());
  EXPECT_EQ(42, category_rows[0][1].integer_value());

  const auto score_rows = QueryRows(session, "SELECT id FROM items WHERE score=42 AND id=5000");
  ASSERT_EQ(1U, score_rows.size());
  EXPECT_EQ(5000, score_rows[0][0].integer_value());

  const auto flag_rows = QueryRows(session, "SELECT id FROM items WHERE flag=0 AND id=5000");
  ASSERT_EQ(1U, flag_rows.size());
  EXPECT_EQ(5000, flag_rows[0][0].integer_value());

  WriteStatement duplicate = PrepareOne(session,
                                        "INSERT INTO items(id,category,score,flag,payload) "
                                        "VALUES(5000,'category-other',7,1,x'01')");
  const auto duplicate_step = duplicate.Step();
  ASSERT_FALSE(duplicate_step.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate_step.error().code());
  EXPECT_EQ(0U, session.changes());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM items WHERE category='category-other'").empty());

  ExecuteDone(session,
              "UPDATE items "
              "SET id=5001,category='category-updated',score=43,flag=7 "
              "WHERE id=5000");
  EXPECT_EQ(1U, session.changes());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM items WHERE category='category-new'").empty());
  const auto updated_category =
      QueryRows(session, "SELECT id,score FROM items WHERE category='category-updated'");
  ASSERT_EQ(1U, updated_category.size());
  EXPECT_EQ(5001, updated_category[0][0].integer_value());
  EXPECT_EQ(43, updated_category[0][1].integer_value());
  ASSERT_EQ(1U, QueryRows(session, "SELECT id FROM items WHERE score=43 AND id=5001").size());
  ASSERT_EQ(1U, QueryRows(session, "SELECT id FROM items WHERE flag=7 AND id=5001").size());

  ExecuteDone(session, "DELETE FROM items WHERE category='category-updated'");
  EXPECT_EQ(1U, session.changes());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM items WHERE category='category-updated'").empty());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM items WHERE score=43 AND id=5001").empty());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM items WHERE flag=7 AND id=5001").empty());
}

TEST(WriteSession, CreatesPopulatesAndPublishesIndexes) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT, Score REAL)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1,'alpha',7)");
  ExecuteDone(session, "INSERT INTO Items VALUES(2,'beta',8)");
  ExecuteDone(session, "INSERT INTO Items VALUES(3,NULL,9)");
  ExecuteDone(session, "INSERT INTO Items VALUES(4,NULL,9)");
  WriteStatement prepared = PrepareOne(
      session, "SELECT id,Score FROM Items WHERE Name COLLATE NOCASE='ALPHA' AND Score=7");

  ExecuteDone(session,
              "CREATE UNIQUE INDEX IF NOT EXISTS main.items_name_score "
              "ON Items(Name COLLATE NOCASE DESC,Score)");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(4, session.last_insert_rowid());

  const auto schema = QueryRows(
      session, "SELECT sql FROM sqlite_schema WHERE name='items_name_score' AND type='index'");
  ASSERT_EQ(1U, schema.size());
  EXPECT_EQ("CREATE UNIQUE INDEX items_name_score ON Items(Name COLLATE NOCASE DESC,Score)",
            Text(schema[0][0]));

  ASSERT_EQ(WriteStep::Row, TakeValue(prepared.Step()));
  ASSERT_EQ(2U, prepared.row().size());
  EXPECT_EQ(1, prepared.row()[0].integer_value());
  EXPECT_EQ(7.0, prepared.row()[1].real_value());
  EXPECT_EQ(WriteStep::Done, TakeValue(prepared.Step()));

  ExecuteDone(session,
              "CREATE UNIQUE INDEX IF NOT EXISTS items_name_score "
              "ON Items(no_such_column)");
  EXPECT_EQ(1U, session.changes());

  WriteStatement duplicate = PrepareOne(session, "INSERT INTO Items VALUES(5,'ALPHA',7)");
  const auto duplicate_step = duplicate.Step();
  ASSERT_FALSE(duplicate_step.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate_step.error().code());
  EXPECT_EQ(0U, session.changes());
  EXPECT_TRUE(QueryRows(session, "SELECT id FROM Items WHERE id=5").empty());
}

TEST(WriteSession, RollsBackCreatedIndexesAndCatalogs) {
  SessionFixture fixture;
  WriteSession& session = fixture.Get();
  ExecuteDone(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT)");
  ExecuteDone(session, "INSERT INTO Items VALUES(1,'same')");

  ExecuteDone(session, "BEGIN");
  ExecuteDone(session, "CREATE UNIQUE INDEX items_name ON Items(Name)");
  ASSERT_EQ(1U,
            QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='items_name'").size());
  ExecuteDone(session, "ROLLBACK");
  EXPECT_TRUE(QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='items_name'").empty());
  ExecuteDone(session, "INSERT INTO Items VALUES(2,'same')");
  EXPECT_EQ(1U, session.changes());

  ExecuteDone(session, "SAVEPOINT s");
  ExecuteDone(session, "CREATE INDEX items_name ON Items(Name DESC)");
  ASSERT_EQ(1U,
            QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='items_name'").size());
  ExecuteDone(session, "ROLLBACK TO s");
  ExecuteDone(session, "RELEASE s");
  EXPECT_TRUE(QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='items_name'").empty());
}
}  // namespace
}  // namespace modern_sqlite
