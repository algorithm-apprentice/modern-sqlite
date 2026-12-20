#include "modern_sqlite/session/write_session.hpp"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"

namespace modern_sqlite {
namespace {

template <typename T>
[[nodiscard]] T TakeValue(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

template <typename T>
[[nodiscard]] T TakeOptional(std::optional<T> value, std::string_view message) {
  if (!value.has_value()) {
    throw std::runtime_error{std::string{message}};
  }
  return *value;
}

void RequireStatus(Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

[[nodiscard]] WriteStatement PrepareOne(WriteSession& session, std::string_view sql) {
  WritePrepareOutput prepared = TakeValue(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value() || prepared.next_offset.value() != sql.size()) {
    throw std::runtime_error{"write-session test failed to prepare exactly one statement"};
  }
  return std::move(*prepared.statement);
}

void ExecuteDone(WriteSession& session, std::string_view sql) {
  WriteStatement statement = PrepareOne(session, sql);
  EXPECT_EQ(WriteStep::Done, TakeValue(statement.Step()));
}

[[nodiscard]] std::vector<std::vector<SqlValue>> QueryRows(WriteSession& session,
                                                           std::string_view sql) {
  WriteStatement statement = PrepareOne(session, sql);
  std::vector<std::vector<SqlValue>> rows;
  while (true) {
    const WriteStep step = TakeValue(statement.Step());
    if (step == WriteStep::Done) {
      return rows;
    }
    std::vector<SqlValue> row;
    row.reserve(statement.row().size());
    for (const SqlValue& value : statement.row()) {
      row.push_back(value.Clone());
    }
    rows.push_back(std::move(row));
  }
}

[[nodiscard]] std::string_view Text(const SqlValue& value) {
  const std::optional<Utf8View> text = value.text_value();
  if (!text.has_value()) {
    throw std::runtime_error{"expected text value"};
  }
  return text->bytes();
}

[[nodiscard]] std::filesystem::path IndexFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "index_performance" / "indexed.db";
}

[[nodiscard]] std::filesystem::path DefaultFixturePath(
    std::string_view name = "sqlite-3.54.0-default-extraction.db") {
  return IndexFixturePath().parent_path().parent_path() / "catalog_loader" / name;
}

class TemporaryDirectory final {
 public:
  TemporaryDirectory() {
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("modern-sqlite-write-session-test-" + std::to_string(suffix));
    std::filesystem::create_directories(path_);
  }

  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

  ~TemporaryDirectory() noexcept {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  [[nodiscard]] std::filesystem::path DatabasePath() const { return path_ / "test.sqlite"; }

 private:
  std::filesystem::path path_;
};

struct SessionFixture {
  explicit SessionFixture(WriteSessionOptions options = {}) {
    auto owned = std::make_unique<test::WritePagerFixedVfs>(false);
    vfs = owned.get();
    session.emplace(
        TakeValue(WriteSession::Open(std::move(owned), test::kWritePagerDatabasePath, options)));
  }

  [[nodiscard]] WriteSession& Get() {
    if (!session.has_value()) {
      throw std::runtime_error{"write session fixture is uninitialized"};
    }
    return *session;
  }

  test::WritePagerFixedVfs* vfs = nullptr;
  std::optional<WriteSession> session;
};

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

TEST(WriteSession, Phase12PeekSingleRowLeftJoinCacheAdmissionAndRecursiveDirectWorkingRow) {
  auto session = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(session, "CREATE TABLE p(id INTEGER PRIMARY KEY, name TEXT, score REAL)");
  ExecuteDone(session, "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INTEGER, tag TEXT)");
  ExecuteDone(session, "CREATE INDEX idx_c_pid ON c(pid)");
  ExecuteDone(session, "INSERT INTO p VALUES (1,'alpha',10),(2,'beta',20),(3,'gamma',30)");
  ExecuteDone(session, "INSERT INTO c VALUES (1,1,'x'),(2,1,'yy'),(3,99,'orphan')");

  // 1. Multi-cursor read-only peek_single_row with LEFT JOIN VirtualNull and CallColumnScalar.
  {
    const auto rows = QueryRows(session,
                                "SELECT c.id, p.name, LENGTH(p.name), typeof(p.score) "
                                "FROM c LEFT JOIN p ON p.id = c.pid ORDER BY c.id");
    ASSERT_EQ(3U, rows.size());
    EXPECT_EQ("alpha", Text(rows[0][1]));
    EXPECT_EQ(5, rows[0][2].integer_value());
    EXPECT_EQ("real", Text(rows[0][3]));
    EXPECT_EQ(SqlValueType::Null, rows[2][1].type());
    EXPECT_EQ(SqlValueType::Null, rows[2][2].type());
    EXPECT_EQ("null", Text(rows[2][3]));
  }

  // 2. PreparedReadCache 2-hit admission: one-shot unique queries must not break hot reuse.
  {
    const std::string hot_sql = "SELECT name FROM p WHERE id = 2";
    EXPECT_EQ("beta", Text(QueryRows(session, hot_sql)[0][0]));
    EXPECT_EQ("beta", Text(QueryRows(session, hot_sql)[0][0]));
    for (int i = 0; i < 40; ++i) {
      const std::string cold_sql =
          "SELECT name FROM p WHERE id = 1 AND score > " + std::to_string(i - 50);
      EXPECT_EQ("alpha", Text(QueryRows(session, cold_sql)[0][0]));
    }
    EXPECT_EQ("beta", Text(QueryRows(session, hot_sql)[0][0]));
  }

  // 3. Recursive CTE direct working-row binding + hoisted read cursors + UNION / LIMIT / REAL.
  {
    ExecuteDone(session, "CREATE TABLE rtree(id INTEGER PRIMARY KEY, parent_id INTEGER, w REAL)");
    ExecuteDone(session, "CREATE INDEX idx_rtree_parent ON rtree(parent_id)");
    ExecuteDone(session,
                "INSERT INTO rtree VALUES (1,NULL,1),(2,1,2),(3,1,3),(4,2,4),(5,2,5),(6,3,6)");

    const auto full = QueryRows(
        session,
        "WITH RECURSIVE walk(id, depth, w) AS ("
        "  SELECT id, 0, w FROM rtree WHERE id = 1 "
        "  UNION ALL "
        "  SELECT t.id, walk.depth + 1, t.w FROM rtree t JOIN walk ON t.parent_id = walk.id"
        ") SELECT COUNT(*), MAX(depth), SUM(w) FROM walk");
    ASSERT_EQ(1U, full.size());
    EXPECT_EQ(6, full[0][0].integer_value());
    EXPECT_EQ(2, full[0][1].integer_value());
    EXPECT_DOUBLE_EQ(21.0, full[0][2].real_value().value_or(0.0));

    // Early LIMIT termination must cleanly close hoisted read cursors.
    const auto limited =
        QueryRows(session,
                  "WITH RECURSIVE walk(id, depth) AS ("
                  "  SELECT id, 0 FROM rtree WHERE id = 1 "
                  "  UNION ALL "
                  "  SELECT t.id, walk.depth + 1 FROM rtree t JOIN walk ON t.parent_id = walk.id"
                  ") SELECT id FROM walk LIMIT 3");
    EXPECT_EQ(3U, limited.size());

    // UNION deduplication + correlated subquery fallback path.
    const auto dedup =
        QueryRows(session,
                  "WITH RECURSIVE walk(id, d) AS ("
                  "  SELECT id, 0 FROM rtree WHERE id = 1 "
                  "  UNION "
                  "  SELECT t.id, walk.d + 1 FROM rtree t JOIN walk ON t.parent_id = walk.id "
                  "  WHERE walk.d < (SELECT 2)"
                  ") SELECT COUNT(*) FROM walk");
    ASSERT_EQ(1U, dedup.size());
    EXPECT_EQ(6, dedup[0][0].integer_value());

    // Direct working-row binding with CallColumnScalar (LENGTH / typeof / octet_length) + LEFT
    // JOIN.
    const auto rec_scalar =
        QueryRows(session,
                  "WITH RECURSIVE walk(id, path) AS ("
                  "  SELECT id, 'n1' FROM rtree WHERE id = 1 "
                  "  UNION ALL "
                  "  SELECT t.id, walk.path || '/' || CAST(t.id AS TEXT) "
                  "  FROM walk JOIN rtree t ON t.parent_id = walk.id "
                  "  WHERE LENGTH(walk.path) < 10 AND typeof(walk.id) = 'integer' "
                  "    AND octet_length(walk.path) >= 2"
                  ") SELECT COUNT(*), MAX(LENGTH(path)) FROM walk");
    ASSERT_EQ(1U, rec_scalar.size());
    EXPECT_EQ(6, rec_scalar[0][0].integer_value());
    EXPECT_EQ(6, rec_scalar[0][1].integer_value());
  }

  // 4. Multi-cursor peek_single_row under tight cache_size=2 with overflow columns,
  // CallColumnScalar,
  //    and text comparison on both StepFast (<64 rows) and TryRunFastOps (>=100 rows).
  {
    auto tight = TakeValue(WriteSession::Open(":memory:"));
    ExecuteDone(tight, "PRAGMA page_size = 512");
    ExecuteDone(tight, "PRAGMA cache_size = 2");
    ExecuteDone(tight, "CREATE TABLE p(id INTEGER PRIMARY KEY, name TEXT, tag TEXT, pad TEXT)");
    ExecuteDone(tight, "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INTEGER, tag TEXT, big TEXT)");
    ExecuteDone(tight, "BEGIN");
    const std::string big_pad(600U, 'Z');
    for (int i = 1; i <= 120; ++i) {
      std::string p_sql = "INSERT INTO p VALUES(";
      p_sql += std::to_string(i);
      p_sql += ",'name_";
      p_sql += std::to_string(i);
      p_sql += "','t";
      p_sql += std::to_string(i % 7);
      p_sql += "','";
      p_sql += big_pad;
      p_sql += "')";
      ExecuteDone(tight, p_sql);

      std::string c_sql = "INSERT INTO c VALUES(";
      c_sql += std::to_string(i);
      c_sql += ',';
      c_sql += std::to_string(((i * 13) % 120) + 1);
      c_sql += ",'t";
      c_sql += std::to_string((((i * 13) % 120) + 1) % 7);
      c_sql += "','";
      c_sql += big_pad;
      c_sql += "')";
      ExecuteDone(tight, c_sql);
    }
    ExecuteDone(tight, "COMMIT");

    // StepFast (< 64 rows) and TryRunFastOps (>= 100 rows) must both stay valid without UAF.
    const auto fast_small = QueryRows(
        tight,
        "SELECT COUNT(*), SUM(LENGTH(p.name)) FROM c JOIN p ON p.id = c.pid "
        "WHERE c.id <= 30 AND LENGTH(p.name) > 0 AND p.tag = c.tag AND LENGTH(c.big) = 600");
    ASSERT_EQ(1U, fast_small.size());
    EXPECT_EQ(30, fast_small[0][0].integer_value());

    const auto fast_osr =
        QueryRows(tight,
                  "SELECT COUNT(*), SUM(LENGTH(p.name)) FROM c JOIN p ON p.id = c.pid "
                  "WHERE LENGTH(p.name) > 0 AND p.tag = c.tag AND LENGTH(c.big) = 600");
    ASSERT_EQ(1U, fast_osr.size());
    EXPECT_EQ(120, fast_osr[0][0].integer_value());
  }

  // 5. Multi-sibling index leaf splits mixing short keys and >=128-byte/overflow keys (AppendPage
  //    staged-source rollback) + ASC/DESC int64 pivot seeks with heavy duplicates & mixed REALs.
  {
    auto idx_db = TakeValue(WriteSession::Open(":memory:"));
    ExecuteDone(idx_db, "PRAGMA page_size = 512");
    ExecuteDone(idx_db, "CREATE TABLE m(id INTEGER PRIMARY KEY, k INT, s TEXT)");
    ExecuteDone(idx_db, "CREATE INDEX idx_m_s ON m(s)");
    ExecuteDone(idx_db, "CREATE INDEX idx_m_k_asc ON m(k ASC)");
    ExecuteDone(idx_db, "CREATE INDEX idx_m_k_desc ON m(k DESC)");
    ExecuteDone(idx_db, "BEGIN");
    const std::string long_key(220U, 'q');
    for (int i = 1; i <= 240; ++i) {
      std::string sql = "INSERT INTO m VALUES(";
      sql += std::to_string(i);
      sql += ',';
      sql += (i % 25 == 0) ? "10.5" : std::to_string((i % 12) * 10);
      sql += ",'";
      if (i % 3 == 0) {
        sql += long_key;
        sql += std::to_string(i);
      } else {
        sql += "k_";
        sql += std::to_string((i * 37) % 500);
      }
      sql += "')";
      ExecuteDone(idx_db, sql);
    }
    ExecuteDone(idx_db, "COMMIT");
    const auto ic = QueryRows(idx_db, "PRAGMA integrity_check");
    ASSERT_EQ(1U, ic.size());
    EXPECT_EQ("ok", Text(ic[0][0]));

    const auto asc_ge = QueryRows(idx_db, "SELECT COUNT(*) FROM m WHERE k >= 10 AND k <= 30");
    const auto asc_gt = QueryRows(idx_db, "SELECT COUNT(*) FROM m WHERE k > 10 AND k < 30");
    ASSERT_EQ(1U, asc_ge.size());
    ASSERT_EQ(1U, asc_gt.size());
    EXPECT_EQ(QueryRows(idx_db, "SELECT COUNT(*) FROM m WHERE +k >= 10 AND +k <= 30")[0][0]
                  .integer_value(),
              asc_ge[0][0].integer_value());
    EXPECT_EQ(
        QueryRows(idx_db, "SELECT COUNT(*) FROM m WHERE +k > 10 AND +k < 30")[0][0].integer_value(),
        asc_gt[0][0].integer_value());
  }

  // 6. Single-core SELECT must preserve BoundSelectCore::result_columns metadata intact.
  {
    auto ddl = ParseOne(Utf8View{"CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT)"});
    ASSERT_TRUE(ddl.has_value());
    ASSERT_TRUE(ddl->tree.has_value());
    CatalogInput cat_in{
        .schema_name = "main",
        .version = CatalogVersion{.schema_cookie = 1, .generation = 1},
    };
    cat_in.definitions.push_back(std::move(*ddl->tree));
    cat_in.tables.push_back(CatalogTableInput{
        .definition = SchemaDefinitionId{0},
        .name = "Items",
        .root_page = RootPageId{2},
        .columns =
            {
                CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true},
                CatalogColumnInput{.name = "Name", .declared_type = "TEXT"},
            },
        .rowid_alias = ColumnId{0},
    });
    const auto catalog = CatalogSnapshot::Create(std::move(cat_in));
    ASSERT_TRUE(catalog.has_value());
    auto parsed = ParseOne(Utf8View{"SELECT id, Name FROM Items"});
    ASSERT_TRUE(parsed.has_value());
    ASSERT_TRUE(parsed->tree.has_value());
    const auto bound = BindSelectStatement(std::move(*parsed->tree), *catalog);
    ASSERT_TRUE(bound.has_value());
    ASSERT_EQ(1U, bound->query_cores().size());
    const auto& core = std::get<BoundSelectCore>(bound->query_cores().front());
    ASSERT_EQ(2U, core.result_columns.size());
    EXPECT_EQ(std::optional<std::string>{"INTEGER"}, core.result_columns[0].declared_type);
    EXPECT_EQ(std::optional<std::string>{"main"}, core.result_columns[0].database_name);
    EXPECT_EQ(std::optional<std::string>{"Items"}, core.result_columns[0].table_name);
    EXPECT_EQ(std::optional<std::string>{"id"}, core.result_columns[0].origin_name);
    EXPECT_EQ(std::optional<std::string>{"TEXT"}, core.result_columns[1].declared_type);
    EXPECT_EQ(std::optional<std::string>{"Name"}, core.result_columns[1].origin_name);
  }
}

TEST(WriteSessionTest, Phase13WriteFastOpsSorterIndexSearchAndColdCommands) {
  auto db_r = WriteSession::Open(":memory:");
  ASSERT_TRUE(db_r.has_value());
  WriteSession& db = *db_r;

  // 1. ColdCommandState boxing: alternate DDL, PRAGMA, EXPLAIN, SAVEPOINT, and hot SELECT/DML.
  ExecuteDone(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, k1 INT NOT NULL, tag TEXT, v REAL)");
  ExecuteDone(db, "CREATE INDEX idx_t_k1_v ON t(k1, v)");
  ExecuteDone(db, "CREATE INDEX idx_t_tag ON t(tag)");
  EXPECT_FALSE(QueryRows(db, "PRAGMA table_info(t)").empty());
  EXPECT_FALSE(QueryRows(db, "EXPLAIN SELECT * FROM t WHERE id = 1").empty());
  ExecuteDone(db, "SAVEPOINT sp1");
  ExecuteDone(db, "INSERT INTO t VALUES(1, 10, 'prefix_01_alpha', 1.5)");
  ExecuteDone(db, "ROLLBACK TO sp1");
  ExecuteDone(db, "RELEASE sp1");
  EXPECT_EQ(0, QueryRows(db, "SELECT COUNT(*) FROM t")[0][0].integer_value());

  // 2. Write FastOps (> 64 rows): bulk INSERT, auto-rowid fallback, constraints, and update hook.
  int hook_inserts = 0;
  int hook_updates = 0;
  int hook_deletes = 0;
  struct HookState {
    int* ins;
    int* upd;
    int* del;
  } hook_state{&hook_inserts, &hook_updates, &hook_deletes};
  db.SetUpdateHook(
      +[](void* ud, int op, const char*, const char*, std::int64_t) noexcept {
        auto* st = static_cast<HookState*>(ud);
        if (op == 18) {
          ++(*st->ins);
        } else if (op == 23) {
          ++(*st->upd);
        } else if (op == 9) {
          ++(*st->del);
        }
      },
      &hook_state);

  ExecuteDone(db, "BEGIN");
  {
    auto ins = db.Prepare(Utf8View{"INSERT INTO t VALUES(?, ?, ?, ?)"});
    ASSERT_TRUE(ins.has_value());
    ASSERT_TRUE(ins->statement.has_value());
    for (int i = 1; i <= 150; ++i) {
      // Keys of length 9..16 sharing an 8-byte prefix ("prefix00") to exercise target_w1 compare.
      const std::string tag = "prefix00" + std::string(1U + static_cast<std::size_t>(i % 8),
                                                       static_cast<char>('a' + (i % 26)));
      ASSERT_TRUE(ins->statement->BindInt64(1, i).has_value());
      ASSERT_TRUE(ins->statement->BindInt64(2, (i % 15) - 7).has_value());
      ASSERT_TRUE(ins->statement->Bind(3, SqlValue::Text(tag)).has_value());
      ASSERT_TRUE(
          ins->statement->Bind(4, SqlValue::Real(static_cast<double>(i) * 0.25)).has_value());
      const auto st = ins->statement->Step();
      ASSERT_TRUE(st.has_value());
      EXPECT_EQ(WriteStep::Done, *st);
      ASSERT_TRUE(ins->statement->Reset().has_value());
    }
    // Auto-rowid NULL fallback and NOT NULL / UNIQUE constraint failure paths.
    ASSERT_TRUE(ins->statement->Bind(1, SqlValue{}).has_value());
    ASSERT_TRUE(ins->statement->BindInt64(2, 99).has_value());
    ASSERT_TRUE(ins->statement->Bind(3, SqlValue::Text("prefix00_auto")).has_value());
    ASSERT_TRUE(ins->statement->Bind(4, SqlValue::Real(2.0)).has_value());
    ASSERT_TRUE(ins->statement->Step().has_value());
    ASSERT_TRUE(ins->statement->Reset().has_value());

    ASSERT_TRUE(ins->statement->BindInt64(1, 5).has_value());
    ASSERT_TRUE(ins->statement->BindInt64(2, 1).has_value());
    ASSERT_TRUE(ins->statement->Bind(3, SqlValue::Text("dup")).has_value());
    ASSERT_TRUE(ins->statement->Bind(4, SqlValue::Real(0.0)).has_value());
    EXPECT_FALSE(ins->statement->Step().has_value());
    EXPECT_FALSE(ins->statement->Reset().has_value());

    ASSERT_TRUE(ins->statement->BindInt64(1, 500).has_value());
    ASSERT_TRUE(ins->statement->Bind(2, SqlValue{}).has_value());
    ASSERT_TRUE(ins->statement->Bind(3, SqlValue::Text("null_k1")).has_value());
    ASSERT_TRUE(ins->statement->Bind(4, SqlValue::Real(0.0)).has_value());
    EXPECT_FALSE(ins->statement->Step().has_value());
    EXPECT_FALSE(ins->statement->Reset().has_value());
    ASSERT_TRUE(ins->statement->Finalize().has_value());
  }
  ExecuteDone(db, "COMMIT");
  EXPECT_EQ(151, hook_inserts);

  // 3. Peek single-row stale-epoch re-peek after intervening write.
  {
    auto peek = db.Prepare(Utf8View{"SELECT k1, tag FROM t WHERE id = ?"});
    ASSERT_TRUE(peek.has_value());
    ASSERT_TRUE(peek->statement.has_value());
    ASSERT_TRUE(peek->statement->BindInt64(1, 42).has_value());
    ASSERT_EQ(WriteStep::Row, *peek->statement->Step());
    const std::int64_t before = peek->statement->row()[0].integer_value().value_or(-999);
    ASSERT_EQ(WriteStep::Done, *peek->statement->Step());
    ASSERT_TRUE(peek->statement->Reset().has_value());

    ExecuteDone(db, "UPDATE t SET k1 = k1 + 100 WHERE id = 42");
    ASSERT_TRUE(peek->statement->BindInt64(1, 42).has_value());
    ASSERT_EQ(WriteStep::Row, *peek->statement->Step());
    EXPECT_EQ(before + 100, peek->statement->row()[0].integer_value().value_or(-999));
    ASSERT_TRUE(peek->statement->Finalize().has_value());
  }

  // 4. ALTER TABLE ADD COLUMN (missing_value_affinity) + bulk UPDATE via TableBtreeMutationCursor.
  ExecuteDone(db, "ALTER TABLE t ADD COLUMN extra INT DEFAULT 77");
  ExecuteDone(db, "UPDATE t SET k1 = k1 + 1, extra = extra + 3 WHERE id <= 120");
  EXPECT_EQ(121, hook_updates);
  EXPECT_EQ(80, QueryRows(db, "SELECT extra FROM t WHERE id = 10")[0][0].integer_value());
  EXPECT_EQ(77, QueryRows(db, "SELECT extra FROM t WHERE id = 140")[0][0].integer_value());

  // 5. Bulk UPSERT (> 64 rows) mixing conflict updates and fresh inserts.
  db.SetUpdateHook(nullptr, nullptr);
  ExecuteDone(db, "BEGIN");
  {
    auto up = db.Prepare(Utf8View{
        "INSERT INTO t(id, k1, tag, v, extra) VALUES(?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET k1 = excluded.k1, v = excluded.v, extra = excluded.extra"});
    ASSERT_TRUE(up.has_value());
    ASSERT_TRUE(up->statement.has_value());
    for (int i = 100; i <= 200; ++i) {
      ASSERT_TRUE(up->statement->BindInt64(1, i).has_value());
      ASSERT_TRUE(up->statement->BindInt64(2, i % 20).has_value());
      ASSERT_TRUE(up->statement->Bind(3, SqlValue::Text("prefix00_upsert_" + std::to_string(i % 9)))
                      .has_value());
      ASSERT_TRUE(up->statement->Bind(4, SqlValue::Real(static_cast<double>(i) * 0.5)).has_value());
      ASSERT_TRUE(up->statement->BindInt64(5, i).has_value());
      const auto st = up->statement->Step();
      ASSERT_TRUE(st.has_value());
      EXPECT_EQ(WriteStep::Done, *st);
      ASSERT_TRUE(up->statement->Reset().has_value());
    }
    ASSERT_TRUE(up->statement->Finalize().has_value());
  }
  ExecuteDone(db, "COMMIT");
  EXPECT_EQ(200, QueryRows(db, "SELECT COUNT(*) FROM t")[0][0].integer_value());

  // 6. Bulk DELETE via TableBtreeMutationCursor + self-INSERT SELECT (active_batch flush safety).
  ExecuteDone(db, "DELETE FROM t WHERE id > 150");
  EXPECT_EQ(150, QueryRows(db, "SELECT COUNT(*) FROM t")[0][0].integer_value());
  ExecuteDone(db,
              "INSERT INTO t(id, k1, tag, v, extra) "
              "SELECT id + 1000, k1, tag, v, extra FROM t WHERE id <= 100");
  EXPECT_EQ(250, QueryRows(db, "SELECT COUNT(*) FROM t")[0][0].integer_value());

  // 7. RecordSorter FastOps drain (TryNextInMemoryBytes + SorterRowCache) with multi-type columns
  //    and repeated Reset()/re-execute.
  {
    auto srt = db.Prepare(
        Utf8View{"SELECT id, k1, tag, v, extra FROM t ORDER BY k1 DESC, tag ASC, id ASC"});
    ASSERT_TRUE(srt.has_value());
    ASSERT_TRUE(srt->statement.has_value());
    std::int64_t first_pass_count = 0;
    std::int64_t prev_k1 = std::numeric_limits<std::int64_t>::max();
    while (true) {
      const auto st = srt->statement->Step();
      ASSERT_TRUE(st.has_value());
      if (*st != WriteStep::Row) {
        break;
      }
      const std::int64_t cur_k1 = srt->statement->row()[1].integer_value().value_or(0);
      EXPECT_LE(cur_k1, prev_k1);
      prev_k1 = cur_k1;
      ++first_pass_count;
    }
    EXPECT_EQ(250, first_pass_count);
    ASSERT_TRUE(srt->statement->Reset().has_value());
    std::int64_t second_pass_count = 0;
    while (*srt->statement->Step() == WriteStep::Row) {
      ++second_pass_count;
    }
    EXPECT_EQ(250, second_pass_count);
    ASSERT_TRUE(srt->statement->Finalize().has_value());
  }

  // 8. Index fast paths: 9..16-byte shared-prefix text binary search + 2-int64 lazy-v1 index.
  ExecuteDone(db, "CREATE TABLE p2(id INTEGER PRIMARY KEY, a INT, b INT)");
  ExecuteDone(db, "CREATE INDEX idx_p2_ab ON p2(a, b)");
  ExecuteDone(db, "BEGIN");
  for (int i = 1; i <= 200; ++i) {
    ExecuteDone(db, "INSERT INTO p2 VALUES(" + std::to_string(i) + ", " +
                        std::to_string((i % 10) - 5) + ", " + std::to_string((i * 7) % 30 - 15) +
                        ")");
  }
  ExecuteDone(db, "COMMIT");
  EXPECT_EQ(QueryRows(db, "SELECT COUNT(*) FROM p2 WHERE +a = -2 AND +b >= -5 AND +b <= 5")[0][0]
                .integer_value(),
            QueryRows(db, "SELECT COUNT(*) FROM p2 WHERE a = -2 AND b >= -5 AND b <= 5")[0][0]
                .integer_value());
  EXPECT_EQ(
      QueryRows(db, "SELECT COUNT(*) FROM t WHERE +tag = 'prefix00bbbb'")[0][0].integer_value(),
      QueryRows(db, "SELECT COUNT(*) FROM t WHERE tag = 'prefix00bbbb'")[0][0].integer_value());

  // 9. FixedSmallArray heap-spill path (> 32 registers, > 8 parameters, > 4 cursors).
  {
    auto wide = db.Prepare(
        Utf8View{"SELECT a.id + b.id + c.id + d.id + e.id + ? + ? + ? + ? + ? + ? + ? + ? + ? + ? "
                 "FROM p2 a JOIN p2 b ON b.id = a.id JOIN p2 c ON c.id = b.id "
                 "JOIN p2 d ON d.id = c.id JOIN p2 e ON e.id = d.id WHERE a.id = 1"});
    ASSERT_TRUE(wide.has_value());
    ASSERT_TRUE(wide->statement.has_value());
    for (int p = 1; p <= 10; ++p) {
      ASSERT_TRUE(wide->statement->BindInt64(static_cast<std::size_t>(p), p).has_value());
    }
    ASSERT_EQ(WriteStep::Row, *wide->statement->Step());
    EXPECT_EQ(5 + 55, wide->statement->row()[0].integer_value().value_or(0));
    ASSERT_TRUE(wide->statement->Finalize().has_value());
  }

  // 10. Paused multi-row peek_single_row JOIN + same-connection DELETE (both StepFast & FastOps):
  //     both rowid and non-rowid columns of the deleted peek cursor must read as NULL cleanly.
  for (const int delete_after_row : {1, 75}) {
    ExecuteDone(db, "BEGIN");
    ExecuteDone(db,
                "INSERT OR REPLACE INTO t(id, k1, tag, v, extra) VALUES(42, 7, 'alive', 1.0, 9)");
    auto paused = db.Prepare(
        Utf8View{"SELECT t1.id, t1.tag, p2.id FROM t t1 CROSS JOIN p2 WHERE t1.id = 42"});
    ASSERT_TRUE(paused.has_value());
    ASSERT_TRUE(paused->statement.has_value());
    for (int row_num = 1; row_num <= delete_after_row; ++row_num) {
      const auto st = paused->statement->Step();
      ASSERT_TRUE(st.has_value());
      ASSERT_EQ(WriteStep::Row, *st);
      EXPECT_EQ(42, paused->statement->row()[0].integer_value());
      EXPECT_EQ("alive", Text(paused->statement->row()[1]));
    }
    ExecuteDone(db, "DELETE FROM t WHERE id = 42");
    const auto after_del = paused->statement->Step();
    ASSERT_TRUE(after_del.has_value()) << after_del.error().ToString();
    ASSERT_EQ(WriteStep::Row, *after_del);
    EXPECT_EQ(SqlValueType::Null, paused->statement->row()[0].type());
    EXPECT_EQ(SqlValueType::Null, paused->statement->row()[1].type());
    ASSERT_TRUE(paused->statement->Finalize().has_value());
    ExecuteDone(db, "ROLLBACK");
  }

  const auto ic = QueryRows(db, "PRAGMA integrity_check");
  ASSERT_EQ(1U, ic.size());
  EXPECT_EQ("ok", Text(ic[0][0]));
}

TEST(WriteSession, RecycledVmStatementAndIndexCursorsPreserveIsolationAndDiagnostics) {
  auto db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db, "CREATE TABLE a(id INTEGER PRIMARY KEY, k INT, tag TEXT, v INT)");
  ExecuteDone(db, "CREATE INDEX idx_a_k_asc ON a(k ASC, id ASC)");
  ExecuteDone(db, "CREATE INDEX idx_a_k_desc ON a(k DESC, tag COLLATE NOCASE)");
  ExecuteDone(db, "BEGIN");
  for (int i = 1; i <= 40; ++i) {
    ExecuteDone(db, "INSERT INTO a VALUES(" + std::to_string(i) + ", " +
                        std::to_string((i * 7) % 13) + ", 'Tag_" + std::to_string(i % 5) + "', " +
                        std::to_string(i * 10) + ")");
  }
  ExecuteDone(db, "COMMIT");

  // 1. Sequential statements with distinct shapes & index directions reuse Vm + IndexBtreeCursor
  //    storage without leaking comparison info, register values, or aggregate state.
  {
    const auto r_desc = QueryRows(db, "SELECT id, k FROM a WHERE k = 5 ORDER BY id DESC LIMIT 3");
    ASSERT_FALSE(r_desc.empty());
    for (std::size_t i = 1U; i < r_desc.size(); ++i) {
      EXPECT_GT(r_desc[i - 1U][0].integer_value().value(), r_desc[i][0].integer_value().value());
    }
    const auto r_nocase =
        QueryRows(db, "SELECT COUNT(*), SUM(v) FROM a INDEXED BY idx_a_k_desc WHERE k = 5");
    ASSERT_EQ(1U, r_nocase.size());
    EXPECT_GT(r_nocase[0][0].integer_value().value(), 0);
    // Switch to a different aggregate + parameter + wide register count query.
    auto p =
        TakeValue(db.Prepare(Utf8View{"SELECT k, COUNT(*), SUM(v) FROM a WHERE k >= ?1 "
                                      "GROUP BY k HAVING COUNT(*) > 0 ORDER BY k DESC"}));
    ASSERT_TRUE(p.statement.has_value());
    RequireStatus(p.statement->BindInt64(1U, 10));
    std::int64_t prev_k = 999;
    std::size_t groups = 0U;
    while (TakeValue(p.statement->Step()) == WriteStep::Row) {
      const std::int64_t k = p.statement->row()[0].integer_value().value();
      EXPECT_LT(k, prev_k);
      prev_k = k;
      ++groups;
    }
    EXPECT_EQ(3U, groups);
    RequireStatus(p.statement->Finalize());

    // Finalized vs moved-from error diagnostics must remain distinct after Impl recycling.
    const auto step_fin = p.statement->Step();
    ASSERT_FALSE(step_fin.has_value());
    EXPECT_NE(std::string_view::npos, step_fin.error().message().find("finalized"));
    const auto reset_fin = p.statement->Reset();
    ASSERT_FALSE(reset_fin.has_value());
    EXPECT_NE(std::string_view::npos, reset_fin.error().message().find("finalized"));
    EXPECT_TRUE(p.statement->Finalize().has_value());

    WriteStatement moved_target = std::move(*p.statement);
    const auto step_moved = p.statement->Step();
    ASSERT_FALSE(step_moved.has_value());
    EXPECT_NE(std::string_view::npos, step_moved.error().message().find("moved-from"));
    const auto step_target = moved_target.Step();
    ASSERT_FALSE(step_target.has_value());
    EXPECT_NE(std::string_view::npos, step_target.error().message().find("finalized"));
  }

  // 2. Destructor recycling (without explicit Finalize) and lexer numeric/keyword boundaries.
  {
    auto p =
        TakeValue(db.Prepare(Utf8View{"SELECT 0, 12345, 1.5, 1e3, 0x10, id FROM a WHERE id = 7"}));
    ASSERT_TRUE(p.statement.has_value());
    ASSERT_EQ(WriteStep::Row, TakeValue(p.statement->Step()));
    EXPECT_EQ(0, p.statement->row()[0].integer_value());
    EXPECT_EQ(12345, p.statement->row()[1].integer_value());
    EXPECT_DOUBLE_EQ(1.5, p.statement->row()[2].real_value().value());
    EXPECT_DOUBLE_EQ(1000.0, p.statement->row()[3].real_value().value());
    EXPECT_EQ(16, p.statement->row()[4].integer_value());
    EXPECT_EQ(7, p.statement->row()[5].integer_value());
    // Intentionally drop p without calling Finalize() to exercise ~WriteStatement recycling.
  }

  // 3. Surviving reset statement finalized AFTER DeserializeDatabase (replacing
  // Pager/BtreeDatabase)
  //    must never trigger Pager* pointer-ABA on subsequent cursor reopen.
  auto survivor = TakeValue(db.Prepare(Utf8View{"SELECT id FROM a WHERE k = 5 ORDER BY id DESC"}));
  ASSERT_TRUE(survivor.statement.has_value());
  ASSERT_EQ(WriteStep::Row, TakeValue(survivor.statement->Step()));
  RequireStatus(survivor.statement->Reset());

  const auto img = TakeValue(db.SerializeDatabase("main"));
  RequireStatus(db.DeserializeDatabase("main", img.bytes.view(), false));
  // Finalize the surviving pre-deserialize statement into the recycled_vm pool, then run a fresh
  // indexed query on the new Pager.
  RequireStatus(survivor.statement->Finalize());
  const auto after_deser = QueryRows(db, "SELECT COUNT(*) FROM a WHERE k = 5");
  ASSERT_EQ(1U, after_deser.size());
  EXPECT_GT(after_deser[0][0].integer_value().value(), 0);
}

TEST(WriteSession, CompilerPipelineRecyclingPreservesIsolationAcrossUncachedSelectDmlAndDdl) {
  auto db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db, "CREATE TABLE accounts(id INTEGER PRIMARY KEY, name TEXT, bal INT)");
  ExecuteDone(db, "CREATE TABLE merchants(id INTEGER PRIMARY KEY, mname TEXT)");
  ExecuteDone(
      db,
      "CREATE TABLE txns(id INTEGER PRIMARY KEY, acct_id INT, merch_id INT, ts INT, amount INT)");
  ExecuteDone(db, "CREATE INDEX idx_txns_acct_ts ON txns(acct_id, ts)");
  ExecuteDone(db, "INSERT INTO accounts VALUES (1,'a1',100),(2,'a2',200),(3,'a3',300)");
  ExecuteDone(db, "INSERT INTO merchants VALUES (10,'m10'),(20,'m20')");
  ExecuteDone(
      db, "INSERT INTO txns VALUES (1,1,10,50,15),(2,1,20,60,25),(3,2,10,70,35),(4,3,20,80,45)");

  // Interleave unique-SQL uncached SELECT (PK, 3-way JOIN+ORDER+LIMIT, CTE+GROUP BY+HAVING),
  // DML (INSERT/UPDATE/DELETE — exercises statement_kind/rollback_mode reset on program pool),
  // and syntax/bind errors.
  for (int i = 1; i <= 3; ++i) {
    const auto pk = QueryRows(db, "SELECT name, bal FROM accounts WHERE id = " + std::to_string(i));
    ASSERT_EQ(1U, pk.size());
    EXPECT_EQ(i * 100, pk[0][1].integer_value());

    const auto joined =
        QueryRows(db,
                  "SELECT t.id, a.name, m.mname, t.amount FROM txns t "
                  "JOIN accounts a ON a.id = t.acct_id JOIN merchants m ON m.id = t.merch_id "
                  "WHERE t.acct_id = " +
                      std::to_string(i) + " ORDER BY t.ts DESC LIMIT 5");
    EXPECT_FALSE(joined.empty());

    const auto cte = QueryRows(
        db, "WITH sub AS (SELECT acct_id, amount FROM txns WHERE acct_id = " + std::to_string(i) +
                ") SELECT acct_id, SUM(amount), COUNT(*) FROM sub GROUP BY acct_id "
                "HAVING COUNT(*) > 0");
    ASSERT_EQ(1U, cte.size());
    EXPECT_EQ(i, cte[0][0].integer_value());

    ExecuteDone(db, "INSERT INTO txns VALUES (" + std::to_string(100 + i) + ", " +
                        std::to_string(i) + ", 10, " + std::to_string(200 + i) + ", 5)");
    ExecuteDone(db, "UPDATE accounts SET bal = bal + 1 WHERE id = " + std::to_string(i));
    ExecuteDone(db, "DELETE FROM txns WHERE id = " + std::to_string(100 + i));

    EXPECT_FALSE(db.Prepare(Utf8View{"SELECT FROM BAD"}).has_value());
    EXPECT_FALSE(db.Prepare(Utf8View{"SELECT no_such_col FROM accounts"}).has_value());
  }

  // Schema change clears all recycled pools and subsequent queries see the new schema cleanly.
  ExecuteDone(db, "ALTER TABLE accounts ADD COLUMN extra INT DEFAULT 7");
  const auto after_ddl = QueryRows(db, "SELECT bal, extra FROM accounts WHERE id = 2");
  ASSERT_EQ(1U, after_ddl.size());
  EXPECT_EQ(201, after_ddl[0][0].integer_value());
  EXPECT_EQ(7, after_ddl[0][1].integer_value());

  // Finalizing an uncached statement while recycled_vm is already occupied and recycled_program
  // is empty must destroy Vm before recycling BytecodeProgram.
  {
    auto s1 = TakeValue(db.Prepare(Utf8View{"SELECT name FROM accounts WHERE id = 1"}));
    auto s2 = TakeValue(db.Prepare(Utf8View{"SELECT bal FROM accounts WHERE id = 2"}));
    ASSERT_EQ(WriteStep::Row, TakeValue(s1.statement->Step()));
    ASSERT_EQ(WriteStep::Done, TakeValue(s1.statement->Step()));
    ASSERT_EQ(WriteStep::Row, TakeValue(s2.statement->Step()));
    ASSERT_EQ(WriteStep::Done, TakeValue(s2.statement->Step()));
    // Finalizing s1 occupies both recycled_vm and recycled_program.
    RequireStatus(s1.statement->Finalize());
    // Preparing s3 consumes recycled_program (and recycled_vm), then s4/finalize refills
    // recycled_vm while leaving recycled_program empty if s3 stays live.
    auto s3 = TakeValue(db.Prepare(Utf8View{"SELECT name, bal FROM accounts WHERE id = 3"}));
    // Re-occupy recycled_vm with a cached or finalized statement while recycled_program is empty.
    auto s4 = TakeValue(db.Prepare(Utf8View{"SELECT bal FROM accounts WHERE id = 1"}));
    ASSERT_EQ(WriteStep::Row, TakeValue(s4.statement->Step()));
    ASSERT_EQ(WriteStep::Done, TakeValue(s4.statement->Step()));
    RequireStatus(s4.statement->Finalize());
    auto s5 = TakeValue(db.Prepare(Utf8View{"SELECT name FROM accounts WHERE id = 2"}));
    // Finalize s2 (fast-path Done, uncached) while recycled_vm may already be occupied.
    RequireStatus(s2.statement->Finalize());
    RequireStatus(s3.statement->Finalize());
    RequireStatus(s5.statement->Finalize());
  }

  // DML referencing a VIRTUAL generated column must expand the virtual expression cleanly.
  ExecuteDone(db,
              "CREATE TABLE gvirt(id INTEGER PRIMARY KEY, a INT, "
              "v INT GENERATED ALWAYS AS (a * 3) VIRTUAL)");
  ExecuteDone(db, "INSERT INTO gvirt(id, a) VALUES (1, 10), (2, 20)");
  ExecuteDone(db, "UPDATE gvirt SET a = v + 1 WHERE v = 30");
  ExecuteDone(db, "DELETE FROM gvirt WHERE v = 60");
  const auto grows = QueryRows(db, "SELECT id, a, v FROM gvirt ORDER BY id");
  ASSERT_EQ(1U, grows.size());
  EXPECT_EQ(1, grows[0][0].integer_value());
  EXPECT_EQ(31, grows[0][1].integer_value());
  EXPECT_EQ(93, grows[0][2].integer_value());
}

TEST(WriteSession, PreparedResetReusesHoistedConstantsPeekBorrowAndHomogTextIndexLeaf) {
  auto db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db,
              "CREATE TABLE t(id INTEGER PRIMARY KEY, acct INT, ts INT, status TEXT, note TEXT)");
  ExecuteDone(db, "CREATE INDEX idx_acct_ts ON t(acct, ts)");
  ExecuteDone(db, "CREATE INDEX idx_status ON t(status)");
  ExecuteDone(db, "BEGIN");
  {
    auto prep = TakeValue(db.Prepare(Utf8View{"INSERT INTO t VALUES (?, ?, ?, ?, ?)"}));
    ASSERT_TRUE(prep.statement.has_value());
    WriteStatement& st = *prep.statement;
    const std::string long_note(400U, 'L');
    for (int i = 1; i <= 400; ++i) {
      RequireStatus(st.Reset());
      RequireStatus(st.Bind(1, SqlValue::Integer(i)));
      RequireStatus(st.Bind(2, SqlValue::Integer((i % 10) + 1)));
      RequireStatus(st.Bind(3, SqlValue::Integer(1000 + i)));
      // First 300 rows share identical short text 'ok' to exercise homogeneous (TEXT, INT64)
      // index leaf fence bounds; remaining rows mix short & embedded-NUL-length texts.
      const std::string status = i <= 300 ? "ok" : (i % 2 == 0 ? "ok2" : "a");
      RequireStatus(st.Bind(4, SqlValue::Text(status)));
      RequireStatus(st.Bind(
          5, SqlValue::Text(i % 25 == 0 ? long_note : ("inv_" + std::to_string(100000 + i)))));
      ASSERT_EQ(WriteStep::Done, TakeValue(st.Step()));
    }
    RequireStatus(st.Finalize());
  }
  ExecuteDone(db, "COMMIT");

  // Exercise VM pool reuse from a query leaving Retained (48B) buffers in registers into a
  // prepared query with hoisted constants, resetting mid-stream from WriteStep::Row and after Done.
  {
    const std::string med(48U, 'M');
    ExecuteDone(db,
                "CREATE TABLE retain_src(id INTEGER PRIMARY KEY, a TEXT, b TEXT, c TEXT, "
                "d TEXT, e TEXT, f TEXT, g TEXT, h TEXT)");
    ExecuteDone(db, "INSERT INTO retain_src VALUES (1,'" + med + "','" + med + "','" + med + "','" +
                        med + "','" + med + "','" + med + "','" + med + "','" + med + "')");
    auto warm = TakeValue(
        db.Prepare(Utf8View{"SELECT a, b, c, d, e, f, g, h FROM retain_src WHERE id = 1"}));
    ASSERT_TRUE(warm.statement.has_value());
    ASSERT_EQ(WriteStep::Row, TakeValue(warm.statement->Step()));
    ASSERT_EQ(WriteStep::Done, TakeValue(warm.statement->Step()));
    RequireStatus(warm.statement->Finalize());

    auto reused = TakeValue(
        db.Prepare(Utf8View{"SELECT id, SUBSTR(note, 1, 8), 'hoisted_const' FROM t "
                            "WHERE acct = ? AND status = 'ok' ORDER BY ts DESC LIMIT 5"}));
    ASSERT_TRUE(reused.statement.has_value());
    WriteStatement& rst = *reused.statement;
    RequireStatus(rst.Bind(1, SqlValue::Integer(1)));
    // Reset early from WriteStep::Row (forces ClearExecution while attached), then re-run twice.
    ASSERT_EQ(WriteStep::Row, TakeValue(rst.Step()));
    ASSERT_EQ(3U, rst.row().size());
    const auto first_hc = rst.row()[2].text_value();
    ASSERT_TRUE(first_hc.has_value());
    EXPECT_EQ("hoisted_const", first_hc->bytes());
    RequireStatus(rst.Reset());
    for (int pass = 0; pass < 2; ++pass) {
      RequireStatus(rst.Bind(1, SqlValue::Integer(2 + pass)));
      int rows = 0;
      while (TakeValue(rst.Step()) == WriteStep::Row) {
        ASSERT_EQ(3U, rst.row().size());
        const auto hc = rst.row()[2].text_value();
        ASSERT_TRUE(hc.has_value());
        EXPECT_EQ("hoisted_const", hc->bytes());
        ++rows;
      }
      EXPECT_EQ(5, rows);
      RequireStatus(rst.Reset());
    }
    RequireStatus(rst.Finalize());
  }

  // Repeated Reset()+Bind()+Step() on a prepared index range + peek-single-row query with
  // hoisted constants ('ok', 1, 8), ephemeral peek borrow on status & note, and mixed Inline +
  // Retained (>256B) note values.
  auto prep =
      TakeValue(db.Prepare(Utf8View{"SELECT id, SUBSTR(note, 1, 8), LENGTH(note) FROM t "
                                    "WHERE acct = ? AND status = 'ok' ORDER BY ts DESC LIMIT 5"}));
  ASSERT_TRUE(prep.statement.has_value());
  WriteStatement& st = *prep.statement;
  for (int acct = 1; acct <= 10; ++acct) {
    RequireStatus(st.Reset());
    RequireStatus(st.Bind(1, SqlValue::Integer(acct)));
    int count = 0;
    std::int64_t prev_id = 10000;
    while (TakeValue(st.Step()) == WriteStep::Row) {
      ASSERT_EQ(3U, st.row().size());
      const auto id = st.row()[0].integer_value();
      const auto sub = st.row()[1].text_value();
      const auto len = st.row()[2].integer_value();
      ASSERT_TRUE(id.has_value());
      ASSERT_TRUE(sub.has_value());
      ASSERT_TRUE(len.has_value());
      EXPECT_LT(*id, prev_id);
      EXPECT_LE(*id, 300);
      prev_id = *id;
      if (*id % 25 == 0) {
        EXPECT_EQ("LLLLLLLL", sub->bytes());
        EXPECT_EQ(400, *len);
      } else {
        EXPECT_EQ("inv_" + std::to_string(100000 + *id).substr(0, 4), sub->bytes());
        EXPECT_EQ(10, *len);
      }
      ++count;
    }
    EXPECT_EQ(5, count);
  }
  RequireStatus(st.Finalize());

  // Also verify embedded-NUL TEXT binary search ordering ('a' < 'a\0' < 'a\0b') on idx_status.
  ExecuteDone(db,
              "INSERT INTO t VALUES (501, 1, 2001, 'a' || char(0), 'n1'), "
              "(502, 1, 2002, 'a' || char(0) || 'b', 'n2')");
  const auto nul_rows = QueryRows(db, "SELECT id FROM t WHERE status = ('a' || char(0))");
  ASSERT_EQ(1U, nul_rows.size());
  EXPECT_EQ(501, nul_rows[0][0].integer_value());
  const auto nul_rows2 = QueryRows(db, "SELECT id FROM t WHERE status = ('a' || char(0) || 'b')");
  ASSERT_EQ(1U, nul_rows2.size());
  EXPECT_EQ(502, nul_rows2[0][0].integer_value());
  const auto a_rows = QueryRows(db, "SELECT COUNT(*) FROM t WHERE status = 'a'");
  ASSERT_EQ(1U, a_rows.size());
  EXPECT_EQ(50, a_rows[0][0].integer_value());
}

TEST(WriteSession, TextIndexLeafSamplePivotsStayExactAcrossInsertsDeletesAndDescending) {
  WriteSession db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, k TEXT NOT NULL)");
  ExecuteDone(db, "CREATE INDEX idx_asc ON t(k ASC)");
  ExecuteDone(db, "CREATE INDEX idx_desc ON t(k DESC)");

  // Insert 120 initial rows with common prefix 'tag_' so both ASC and DESC leaves populate
  // state==8 7-sample-pivot hints (cell_count >= 24).
  ExecuteDone(db, "BEGIN");
  for (int i = 1; i <= 120; ++i) {
    const std::string tag =
        "tag_" + std::string(i < 10 ? "00" : (i < 100 ? "0" : "")) + std::to_string(i);
    ExecuteDone(db, "INSERT INTO t VALUES (" + std::to_string(i) + ", '" + tag + "')");
  }
  ExecuteDone(db, "COMMIT");

  // Exercise interior inserts (shifting sample indices), boundary inserts (including prefix-break),
  // duplicate ties on sample keys, and embedded-NUL keys.
  ExecuteDone(db, "BEGIN");
  ExecuteDone(db, "INSERT INTO t VALUES (201, 'tag_000')");
  ExecuteDone(db, "INSERT INTO t VALUES (202, 'tag_999')");
  ExecuteDone(db, "INSERT INTO t VALUES (203, 'tag_015')");
  ExecuteDone(db, "INSERT INTO t VALUES (204, 'tag_030')");
  ExecuteDone(db, "INSERT INTO t VALUES (205, 'tag_045')");
  ExecuteDone(db, "INSERT INTO t VALUES (206, 'tag_060')");
  ExecuteDone(db, "INSERT INTO t VALUES (207, 'tag_075')");
  ExecuteDone(db, "INSERT INTO t VALUES (208, 'tag_090')");
  ExecuteDone(db, "INSERT INTO t VALUES (209, 'tag_105')");
  ExecuteDone(db, "INSERT INTO t VALUES (210, 'tag_050' || char(0))");
  ExecuteDone(db, "INSERT INTO t VALUES (211, 'tag_050' || char(0) || 'x')");
  ExecuteDone(db, "INSERT INTO t VALUES (212, 'aaa_prefix_break')");
  ExecuteDone(db, "INSERT INTO t VALUES (213, 'zzz_prefix_break')");
  ExecuteDone(db, "COMMIT");

  // Exercise interior deletes before, between, and directly ON sample pivot cells (triggering
  // both sample-index decrement and sample-invalidation fallback), followed by more inserts.
  ExecuteDone(db, "BEGIN");
  ExecuteDone(db, "DELETE FROM t WHERE id IN (5, 15, 16, 30, 45, 60, 75, 90, 105, 110)");
  ExecuteDone(db, "INSERT INTO t VALUES (214, 'tag_015')");
  ExecuteDone(db, "INSERT INTO t VALUES (215, 'tag_060a')");
  ExecuteDone(db, "UPDATE t SET k = 'tag_060b' WHERE id = 61");
  ExecuteDone(db, "COMMIT");

  const auto asc_rows = QueryRows(db, "SELECT id, k FROM t ORDER BY k ASC, id ASC");
  const auto desc_rows = QueryRows(db, "SELECT id, k FROM t ORDER BY k DESC, id DESC");
  ASSERT_EQ(125U, asc_rows.size());
  ASSERT_EQ(125U, desc_rows.size());
  for (std::size_t i = 0U; i < asc_rows.size(); ++i) {
    EXPECT_EQ(asc_rows[i][0].integer_value(),
              desc_rows[desc_rows.size() - 1U - i][0].integer_value());
    EXPECT_EQ(asc_rows[i][1].text_value()->bytes(),
              desc_rows[desc_rows.size() - 1U - i][1].text_value()->bytes());
    if (i > 0U) {
      EXPECT_LE(asc_rows[i - 1U][1].text_value()->bytes(), asc_rows[i][1].text_value()->bytes());
    }
  }

  const auto dup15 = QueryRows(db, "SELECT id FROM t WHERE k = 'tag_015' ORDER BY id");
  ASSERT_EQ(2U, dup15.size());
  EXPECT_EQ(203, dup15[0][0].integer_value());
  EXPECT_EQ(214, dup15[1][0].integer_value());

  const auto nul0 = QueryRows(db, "SELECT id FROM t WHERE k = ('tag_050' || char(0))");
  ASSERT_EQ(1U, nul0.size());
  EXPECT_EQ(210, nul0[0][0].integer_value());

  const auto nul1 = QueryRows(db, "SELECT id FROM t WHERE k = ('tag_050' || char(0) || 'x')");
  ASSERT_EQ(1U, nul1.size());
  EXPECT_EQ(211, nul1[0][0].integer_value());

  const auto ic = QueryRows(db, "PRAGMA integrity_check");
  ASSERT_EQ(1U, ic.size());
  EXPECT_EQ("ok", ic[0][0].text_value()->bytes());
}

TEST(WriteSession, Phase30FusedIndexAndSingleStatementDmlIntegrity) {
  WriteSession db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db,
              "CREATE TABLE p30_t(id INTEGER PRIMARY KEY, k1 INTEGER NOT NULL, k2 TEXT NOT NULL,"
              " b BLOB, r REAL, v INTEGER)");
  ExecuteDone(db, "CREATE INDEX p30_i1 ON p30_t(k1)");
  ExecuteDone(db, "CREATE INDEX p30_i2 ON p30_t(k2)");

  // 1. Bulk inserts exercising TryBuildSmallTableRecord across text/blob lengths 0..58,
  //    fused PrepareIndexKey + TryEncodePreparedIndexRecord, and multiple leaf splits
  //    (RebuildFromSnapshot HeaderHint refresh).
  ExecuteDone(db, "BEGIN");
  {
    auto prep = TakeValue(db.Prepare(Utf8View{"INSERT INTO p30_t VALUES (?, ?, ?, ?, ?, ?)"}));
    ASSERT_TRUE(prep.statement.has_value());
    WriteStatement& st = *prep.statement;
    for (int i = 1; i <= 1200; ++i) {
      const std::size_t len = static_cast<std::size_t>(i % 60);  // covers 0..59 (boundary 57/58)
      std::string txt(len, static_cast<char>('a' + (i % 26)));
      ByteBuffer blob{ByteCount{len}};
      for (std::size_t j = 0U; j < len; ++j) {
        blob.mutable_view()[j] = static_cast<std::byte>((i + static_cast<int>(j)) & 0x7F);
      }
      ASSERT_TRUE(st.Reset().has_value());
      ASSERT_TRUE(st.Bind(1, SqlValue::Integer(i)).has_value());
      ASSERT_TRUE(st.Bind(2, SqlValue::Integer((i * 37) % 500)).has_value());
      ASSERT_TRUE(st.Bind(3, SqlValue::Text(txt)).has_value());
      ASSERT_TRUE(st.Bind(4, SqlValue::Blob(std::move(blob))).has_value());
      ASSERT_TRUE(st.Bind(5, SqlValue::Real(static_cast<double>(i) * 0.25)).has_value());
      ASSERT_TRUE(st.Bind(6, SqlValue::Integer(i * 3)).has_value());
      EXPECT_EQ(WriteStep::Done, TakeValue(st.Step()));
    }
    ASSERT_TRUE(st.Finalize().has_value());
  }
  ExecuteDone(db, "COMMIT");

  // 2. Single-statement UPDATE in a fresh transaction (exercises OpenWrite fast-root bind,
  //    same-size inline small-copy replace, shrinking/growing replace, and index delete+insert
  //    with SWAR text sample updates + freeblock reuse).
  ExecuteDone(db, "BEGIN");
  ExecuteDone(db, "UPDATE p30_t SET k1 = k1 + 1, v = v + 10 WHERE id <= 600");
  ExecuteDone(db,
              "UPDATE p30_t SET k2 = CASE WHEN id % 3 = 0 THEN 'z' ELSE k2 || '_u' END "
              "WHERE id <= 400");
  ExecuteDone(db, "COMMIT");

  // 3. UPSERT + DELETE exercising inline TryRunFastOps write fast paths and index cleanup.
  ExecuteDone(db, "BEGIN");
  {
    auto prep = TakeValue(db.Prepare(Utf8View{
        "INSERT INTO p30_t VALUES (?, ?, ?, X'010203', 1.5, ?) "
        "ON CONFLICT(id) DO UPDATE SET k1 = excluded.k1, k2 = excluded.k2, v = excluded.v"}));
    ASSERT_TRUE(prep.statement.has_value());
    WriteStatement& st = *prep.statement;
    for (int i = 1; i <= 300; ++i) {
      ASSERT_TRUE(st.Reset().has_value());
      ASSERT_TRUE(st.Bind(1, SqlValue::Integer(i)).has_value());
      ASSERT_TRUE(st.Bind(2, SqlValue::Integer((i * 19) % 500)).has_value());
      ASSERT_TRUE(st.Bind(3, SqlValue::Text("up_" + std::to_string(i % 25))).has_value());
      ASSERT_TRUE(st.Bind(4, SqlValue::Integer(i * 7)).has_value());
      EXPECT_EQ(WriteStep::Done, TakeValue(st.Step()));
    }
    ASSERT_TRUE(st.Finalize().has_value());
  }
  ExecuteDone(db, "DELETE FROM p30_t WHERE id % 2 = 0");
  ExecuteDone(db, "COMMIT");

  const auto cnt = QueryRows(db, "SELECT COUNT(*) FROM p30_t");
  ASSERT_EQ(1U, cnt.size());
  EXPECT_EQ(600, cnt[0][0].integer_value());

  // Verify both secondary indexes match full table scan exactly.
  const auto idx_sum1 = QueryRows(db, "SELECT COUNT(*), SUM(k1) FROM p30_t WHERE k1 >= 0");
  const auto tbl_sum1 = QueryRows(db, "SELECT COUNT(*), SUM(k1) FROM p30_t WHERE +k1 >= 0");
  ASSERT_EQ(1U, idx_sum1.size());
  ASSERT_EQ(1U, tbl_sum1.size());
  EXPECT_EQ(tbl_sum1[0][0].integer_value(), idx_sum1[0][0].integer_value());
  EXPECT_EQ(tbl_sum1[0][1].integer_value(), idx_sum1[0][1].integer_value());

  const auto idx_cnt2 = QueryRows(db, "SELECT COUNT(*) FROM p30_t WHERE k2 >= ''");
  ASSERT_EQ(1U, idx_cnt2.size());
  EXPECT_EQ(600, idx_cnt2[0][0].integer_value());

  const auto ic = QueryRows(db, "PRAGMA integrity_check");
  ASSERT_EQ(1U, ic.size());
  EXPECT_EQ("ok", ic[0][0].text_value()->bytes());
}

TEST(WriteSession, CanonicalStepExecutePathsCoverPeekCoroutineRangeCompareAndSubtype) {
  WriteSession db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db,
              "CREATE TABLE items(id INTEGER PRIMARY KEY, grp INTEGER NOT NULL, "
              "cat TEXT NOT NULL, val INTEGER, note TEXT)");
  ExecuteDone(db, "CREATE INDEX idx_items_grp_asc ON items(grp ASC, id ASC)");
  ExecuteDone(db, "CREATE INDEX idx_items_grp_desc ON items(grp DESC, id DESC)");
  ExecuteDone(db,
              "CREATE VIEW v_ok_items AS SELECT id, grp, cat, val FROM items WHERE note = 'ok'");
  ExecuteDone(db, "CREATE TABLE lookup(id INTEGER PRIMARY KEY, label TEXT NOT NULL)");
  ExecuteDone(db, "INSERT INTO lookup VALUES (7, 'seven'), (8, 'eight')");

  ExecuteDone(db, "BEGIN");
  for (int i = 1; i <= 300; ++i) {
    const std::string cat = "cat_" + std::to_string(i % 5);
    const std::string note = (i % 3 == 0) ? "skip" : "ok";
    const std::string val = (i % 11 == 0) ? "NULL" : std::to_string(i * 2);
    ExecuteDone(db, "INSERT INTO items VALUES (" + std::to_string(i) + ", " +
                        std::to_string(i % 20) + ", '" + cat + "', " + val + ", '" + note + "')");
  }
  ExecuteDone(db, "COMMIT");

  // 1. Coroutine view with TEXT GROUP BY exercises canonical StepHashGroup TryStepFastTextHit,
  //    SeekIndex, CheckIndexRange, Next leaf-boundary advance, SeekTableRowId peek, and
  //    Compare binary-text + NULL semantics (coroutines stay on canonical StepFast).
  const auto view_agg = QueryRows(db,
                                  "SELECT cat, COUNT(*), SUM(val) FROM v_ok_items "
                                  "WHERE grp >= 2 AND grp <= 15 GROUP BY cat ORDER BY cat");
  const auto direct_agg =
      QueryRows(db,
                "SELECT cat, COUNT(*), SUM(val) FROM items "
                "WHERE note = 'ok' AND +grp >= 2 AND +grp <= 15 GROUP BY cat ORDER BY cat");
  ASSERT_EQ(direct_agg.size(), view_agg.size());
  for (std::size_t i = 0U; i < direct_agg.size(); ++i) {
    EXPECT_EQ(direct_agg[i][0].text_value()->bytes(), view_agg[i][0].text_value()->bytes());
    EXPECT_EQ(direct_agg[i][1].integer_value(), view_agg[i][1].integer_value());
    EXPECT_EQ(direct_agg[i][2].integer_value(), view_agg[i][2].integer_value());
  }

  // 2. Descending integer index scan + Previous leaf traversal + concurrent peek-single-row JOIN.
  const auto desc_join = QueryRows(db,
                                   "SELECT i.id, l.label FROM items i JOIN lookup l ON l.id = 7 "
                                   "WHERE i.grp <= 10 ORDER BY i.grp DESC, i.id DESC LIMIT 25");
  ASSERT_EQ(25U, desc_join.size());
  for (std::size_t i = 0U; i < desc_join.size(); ++i) {
    EXPECT_EQ("seven", desc_join[i][1].text_value()->bytes());
    if (i > 0U) {
      EXPECT_NE(desc_join[i - 1U][0].integer_value(), desc_join[i][0].integer_value());
    }
  }

  // 3. Compare NULL IS / IS NOT, BINARY vs NOCASE text, and JSON subtype preservation across Copy.
  const auto cmp_rows =
      QueryRows(db,
                "SELECT (NULL IS NULL), (NULL IS NOT NULL), ('Abc' = 'abc' COLLATE BINARY), "
                "('Abc' = 'abc' COLLATE NOCASE), json_array(json('[1,2]'))");
  ASSERT_EQ(1U, cmp_rows.size());
  EXPECT_EQ(1, cmp_rows[0][0].integer_value());
  EXPECT_EQ(0, cmp_rows[0][1].integer_value());
  EXPECT_EQ(0, cmp_rows[0][2].integer_value());
  EXPECT_EQ(1, cmp_rows[0][3].integer_value());
  EXPECT_EQ("[[1,2]]", cmp_rows[0][4].text_value()->bytes());

  // 4. ALTER TABLE ADD COLUMN DEFAULT exercises ExecuteReadFieldSlow missing-field default path.
  ExecuteDone(db, "ALTER TABLE lookup ADD COLUMN def_num INTEGER DEFAULT '42'");
  const auto def_rows = QueryRows(db, "SELECT id, label, def_num FROM lookup WHERE id = 7");
  ASSERT_EQ(1U, def_rows.size());
  EXPECT_EQ(7, def_rows[0][0].integer_value());
  EXPECT_EQ("seven", def_rows[0][1].text_value()->bytes());
  EXPECT_EQ(42, def_rows[0][2].integer_value());
}

TEST(WriteSession, CanonicalStepFailClosedInvalidationPointerCopyAndWriteSessionReuse) {
  WriteSession db = TakeValue(WriteSession::Open(":memory:"));

  // 1. CopyInstruction fast path in StepFast must preserve SQLite pointer attachments.
  int marker = 12345;
  ASSERT_TRUE(
      db.RegisterScalarFunction(
            "has_stage1_ptr", FunctionArity::Exact(1U), FunctionDeterminism::Deterministic,
            [](const ScalarFunctionContext&, std::span<const SqlValue> args,
               void*) -> Result<SqlValue> {
              return SqlValue::Integer(
                  args[0].has_pointer() && args[0].pointer_value("stage1_ptr") != nullptr ? 1 : 0);
            })
          .has_value());
  {
    auto prep = TakeValue(db.Prepare(Utf8View{"SELECT has_stage1_ptr(CASE WHEN 1 THEN ?1 END)"}));
    ASSERT_TRUE(prep.statement.has_value());
    RequireStatus(prep.statement->Bind(1, SqlValue::Pointer(&marker, "stage1_ptr", nullptr)));
    ASSERT_EQ(WriteStep::Row, TakeValue(prep.statement->Step()));
    EXPECT_EQ(1, prep.statement->row()[0].integer_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(prep.statement->Step()));
    RequireStatus(prep.statement->Finalize());
  }

  // 2. Deleted peek_single_row_active cursor returns NULL for both ReadRowId (non-alias rowid)
  //    and RecordField ReadField.
  ExecuteDone(db, "CREATE TABLE no_ipk(tag TEXT NOT NULL)");
  ExecuteDone(db, "CREATE TABLE probe(id INTEGER PRIMARY KEY)");
  ExecuteDone(db, "INSERT INTO no_ipk(rowid, tag) VALUES (42, 'alive')");
  ExecuteDone(db, "INSERT INTO probe VALUES (1), (2)");
  {
    ExecuteDone(db, "BEGIN");
    auto paused = TakeValue(db.Prepare(Utf8View{
        "SELECT t.rowid, t.tag, p.id FROM no_ipk t CROSS JOIN probe p WHERE t.rowid = 42"}));
    ASSERT_TRUE(paused.statement.has_value());
    ASSERT_EQ(WriteStep::Row, TakeValue(paused.statement->Step()));
    EXPECT_EQ(42, paused.statement->row()[0].integer_value());
    EXPECT_EQ("alive", paused.statement->row()[1].text_value()->bytes());
    ExecuteDone(db, "DELETE FROM no_ipk WHERE rowid = 42");
    ASSERT_EQ(WriteStep::Row, TakeValue(paused.statement->Step()));
    EXPECT_EQ(SqlValueType::Null, paused.statement->row()[0].type());
    EXPECT_EQ(SqlValueType::Null, paused.statement->row()[1].type());
    EXPECT_EQ(2, paused.statement->row()[2].integer_value());
    RequireStatus(paused.statement->Finalize());
    ExecuteDone(db, "ROLLBACK");
  }

  // 3. Tiny cache_size + active peek_single_row_active cursor combined with overflow ReadField,
  //    range SeekRowId, WITHOUT ROWID SeekTableRowId, and a CallColumnScalar UDF that churns
  //    pager frames via re-entrant reads.
  ExecuteDone(db, "PRAGMA cache_size = 4");
  ExecuteDone(db, "CREATE TABLE peek_src(id INTEGER PRIMARY KEY, label TEXT NOT NULL)");
  ExecuteDone(db, "CREATE TABLE big_ovf(id INTEGER PRIMARY KEY, body TEXT NOT NULL)");
  ExecuteDone(db, "CREATE TABLE wr(k TEXT PRIMARY KEY, tag TEXT NOT NULL) WITHOUT ROWID");
  ExecuteDone(db, "CREATE INDEX idx_wr_tag ON wr(tag)");
  ExecuteDone(db, "BEGIN");
  for (int i = 1; i <= 40; ++i) {
    ExecuteDone(db, "INSERT INTO peek_src VALUES (" + std::to_string(i) + ", 'lbl_" +
                        std::to_string(i) + "')");
    const std::string payload(5000U, static_cast<char>('a' + (i % 26)));
    ExecuteDone(db, "INSERT INTO big_ovf VALUES (" + std::to_string(i) + ", '" + payload + "')");
    ExecuteDone(db, "INSERT INTO wr VALUES ('k_" + std::to_string(i) + "', 'tag_" +
                        std::to_string(i % 10) + "')");
  }
  ExecuteDone(db, "COMMIT");

  ASSERT_TRUE(db.RegisterScalarFunction(
                    "churn_and_len", FunctionArity::Exact(1U),
                    FunctionDeterminism::NonDeterministic,
                    [](const ScalarFunctionContext&, std::span<const SqlValue> args,
                       void* user_data) -> Result<SqlValue> {
                      auto* session = static_cast<WriteSession*>(user_data);
                      const auto churn =
                          QueryRows(*session, "SELECT COUNT(*), SUM(LENGTH(body)) FROM big_ovf");
                      (void)churn;
                      if (const auto tv = args[0].text_value(); tv.has_value()) {
                        return SqlValue::Integer(static_cast<std::int64_t>(tv->size_bytes()));
                      }
                      return SqlValue::Integer(0);
                    },
                    std::shared_ptr<void>(&db, [](void*) {}))
                  .has_value());

  const auto ovf_join =
      QueryRows(db,
                "SELECT p.label, LENGTH(b.body), churn_and_len(b.body), p.label "
                "FROM peek_src p JOIN big_ovf b ON b.id >= 35 WHERE p.id = 7 ORDER BY b.id");
  ASSERT_EQ(6U, ovf_join.size());
  for (const auto& row : ovf_join) {
    EXPECT_EQ("lbl_7", row[0].text_value()->bytes());
    EXPECT_EQ(5000, row[1].integer_value());
    EXPECT_EQ(5000, row[2].integer_value());
    EXPECT_EQ("lbl_7", row[3].text_value()->bytes());
  }

  const auto wr_join =
      QueryRows(db,
                "SELECT p.label, w.k, p.label FROM peek_src p JOIN wr w ON w.tag = 'tag_3' "
                "WHERE p.id = 12 ORDER BY w.k");
  ASSERT_EQ(4U, wr_join.size());
  for (const auto& row : wr_join) {
    EXPECT_EQ("lbl_12", row[0].text_value()->bytes());
    EXPECT_EQ("lbl_12", row[2].text_value()->bytes());
  }

  // 4. Write statement reuse across COMMIT / ROLLBACK / autocommit must never read a stale
  //    active_write_session_ pointer.
  ExecuteDone(db, "CREATE TABLE reuse_w(id INTEGER PRIMARY KEY, v INTEGER NOT NULL)");
  {
    auto ins = TakeValue(db.Prepare(Utf8View{"INSERT INTO reuse_w VALUES (?1, ?2)"}));
    ASSERT_TRUE(ins.statement.has_value());
    ExecuteDone(db, "BEGIN");
    RequireStatus(ins.statement->Bind(1, SqlValue::Integer(1)));
    RequireStatus(ins.statement->Bind(2, SqlValue::Integer(10)));
    ASSERT_EQ(WriteStep::Done, TakeValue(ins.statement->Step()));
    ExecuteDone(db, "COMMIT");

    RequireStatus(ins.statement->Reset());
    ExecuteDone(db, "BEGIN");
    RequireStatus(ins.statement->Bind(1, SqlValue::Integer(2)));
    RequireStatus(ins.statement->Bind(2, SqlValue::Integer(20)));
    ASSERT_EQ(WriteStep::Done, TakeValue(ins.statement->Step()));
    ExecuteDone(db, "ROLLBACK");

    RequireStatus(ins.statement->Reset());
    RequireStatus(ins.statement->Bind(1, SqlValue::Integer(3)));
    RequireStatus(ins.statement->Bind(2, SqlValue::Integer(30)));
    ASSERT_EQ(WriteStep::Done, TakeValue(ins.statement->Step()));
    RequireStatus(ins.statement->Finalize());
  }
  const auto wrows = QueryRows(db, "SELECT id, v FROM reuse_w ORDER BY id");
  ASSERT_EQ(2U, wrows.size());
  EXPECT_EQ(1, wrows[0][0].integer_value());
  EXPECT_EQ(3, wrows[1][0].integer_value());
}

TEST(WriteSessionTest, Stage5SelectFastPathCacheAdmissionUnsteppedFinalizeAndVersionedDdl) {
  auto db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, v INT)");
  ExecuteDone(db, "INSERT INTO t VALUES (1, 10), (2, 20), (3, 30)");

  // 1. Prepare-only (unstepped destructor FinalizeNoThrow fast path) across both uncached unique
  // SQL and cached parameterized SQL with Bind() called, followed by recycled statement reuse.
  {
    auto unstepped_uncached = TakeValue(db.Prepare(Utf8View{"SELECT v FROM t WHERE id = 1"}));
    ASSERT_TRUE(unstepped_uncached.statement.has_value());
    // Let unstepped_uncached destruct without Finalize() or Step() -> FinalizeNoThrow fast path.
  }
  for (int rep = 0; rep < 3; ++rep) {
    const auto rows = QueryRows(db, "SELECT v FROM t WHERE id = 2");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(20, rows[0][0].integer_value());
  }
  for (int rep = 0; rep < 3; ++rep) {
    auto cached_param = TakeValue(db.Prepare(Utf8View{"SELECT v FROM t WHERE id = ?1"}));
    ASSERT_TRUE(cached_param.statement.has_value());
    RequireStatus(cached_param.statement->Bind(1, SqlValue::Integer(rep + 1)));
    if (rep == 2) {
      // Unstepped bound statement hitting PreparedReadCache::TryRecycle + ClearBindings().
      break;
    }
    ASSERT_EQ(WriteStep::Row, TakeValue(cached_param.statement->Step()));
    EXPECT_EQ((rep + 1) * 10, cached_param.statement->row()[0].integer_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(cached_param.statement->Step()));
  }
  {
    // Verify ClearBindings() cleared previous binding on the recycled cached VM.
    auto recycled = TakeValue(db.Prepare(Utf8View{"SELECT v FROM t WHERE id = ?1"}));
    ASSERT_TRUE(recycled.statement.has_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(recycled.statement->Step()));
  }

  // 2. Toggle allow_virtual_tables = false on Prepare (CompileVtabScope mutation/restore) and
  // exercise CompileGeneral via EXPLAIN QUERY PLAN and all transaction commands.
  {
    auto restricted = TakeValue(db.Prepare(Utf8View{"SELECT id, v FROM t WHERE id = 3"},
                                           WritePrepareOptions{.allow_virtual_tables = false}));
    ASSERT_TRUE(restricted.statement.has_value());
    ASSERT_EQ(WriteStep::Row, TakeValue(restricted.statement->Step()));
    EXPECT_EQ(30, restricted.statement->row()[1].integer_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(restricted.statement->Step()));
  }
  const auto eqp = QueryRows(db, "EXPLAIN QUERY PLAN SELECT v FROM t WHERE id = 1");
  ASSERT_FALSE(eqp.empty());
  ExecuteDone(db, "BEGIN");
  ExecuteDone(db, "SAVEPOINT sp1");
  ExecuteDone(db, "INSERT INTO t VALUES (4, 40)");
  ExecuteDone(db, "ROLLBACK TO sp1");
  ExecuteDone(db, "RELEASE sp1");
  ExecuteDone(db, "COMMIT");
  ExecuteDone(db, "BEGIN");
  ExecuteDone(db, "INSERT INTO t VALUES (5, 50)");
  ExecuteDone(db, "ROLLBACK");
  EXPECT_EQ(3U, QueryRows(db, "SELECT id FROM t").size());

  // 3. Exercise de-templatized AcquireVersionedDdlTransaction across ALTER, REINDEX, CTAS, DROP.
  ExecuteDone(db, "ALTER TABLE t ADD COLUMN w INT DEFAULT 7");
  ExecuteDone(db, "CREATE INDEX idx_t_v ON t(v)");
  ExecuteDone(db, "REINDEX");
  ExecuteDone(db, "CREATE TABLE t_copy AS SELECT id, v, w FROM t ORDER BY id");
  const auto copied = QueryRows(db, "SELECT id, v, w FROM t_copy ORDER BY id");
  ASSERT_EQ(3U, copied.size());
  EXPECT_EQ(7, copied[0][2].integer_value());
  ExecuteDone(db, "DROP TABLE t_copy");
}

}  // namespace
}  // namespace modern_sqlite
