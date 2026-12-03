#include <gtest/gtest.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/session/read_session.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    path_ =
        std::filesystem::temp_directory_path() / ("modern-sqlite-cons-" + std::string{label} + "-" +
                                                  std::to_string(counter.fetch_add(1U)) + ".db");
    journal_path_ = std::filesystem::path{path_.string() + "-journal"};
    wal_path_ = std::filesystem::path{path_.string() + "-wal"};
    shm_path_ = std::filesystem::path{path_.string() + "-shm"};
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

  ~TempDatabase() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    std::filesystem::remove(journal_path_, ec);
    std::filesystem::remove(wal_path_, ec);
    std::filesystem::remove(shm_path_, ec);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
  std::filesystem::path journal_path_;
  std::filesystem::path wal_path_;
  std::filesystem::path shm_path_;
};

template <typename T>
[[nodiscard]] T Must(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void Exec(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  ASSERT_TRUE(prepared.statement.has_value()) << sql;
  while (true) {
    auto step = prepared.statement->Step();
    ASSERT_TRUE(step.has_value()) << sql << " -> " << step.error().ToString();
    if (*step == WriteStep::kDone) {
      break;
    }
  }
  ASSERT_TRUE(prepared.statement->Finalize().has_value());
}

[[nodiscard]] Result<void> TryExec(WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (!prepared->statement.has_value()) {
    return {};
  }
  while (true) {
    auto step = prepared->statement->Step();
    if (!step.has_value()) {
      static_cast<void>(prepared->statement->Finalize());
      return std::unexpected(std::move(step.error()));
    }
    if (*step == WriteStep::kDone) {
      break;
    }
  }
  auto fin = prepared->statement->Finalize();
  if (!fin.has_value()) {
    return std::unexpected(std::move(fin.error()));
  }
  return {};
}

[[nodiscard]] std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::kNull:
      return "NULL";
    case SqlValueType::kInteger:
      return std::to_string(*value.integer_value());
    case SqlValueType::kReal:
      return std::to_string(*value.real_value());
    case SqlValueType::kText:
      return "'" + std::string{value.text_value()->bytes()} + "'";
    case SqlValueType::kBlob:
      return "BLOB(" + std::to_string(value.blob_value()->size()) + ")";
  }
  return "?";
}

[[nodiscard]] std::vector<std::string> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    return {};
  }
  std::vector<std::string> rows;
  while (true) {
    auto step = Must(prepared.statement->Step());
    if (step == WriteStep::kDone) {
      break;
    }
    std::string line;
    const auto row = prepared.statement->row();
    for (std::size_t i = 0; i < row.size(); ++i) {
      if (i != 0U) {
        line += "|";
      }
      line += FormatValue(row[i]);
    }
    rows.push_back(std::move(line));
  }
  static_cast<void>(prepared.statement->Finalize());
  return rows;
}

TEST(ConstraintsAndInsertSelect, MultiRowValuesAndInsertSelectWithSelfRead) {
  TempDatabase db{"multirow"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, score INT DEFAULT (10 + 5))");
  Exec(session,
       "INSERT INTO t(id, name, score) VALUES (1, 'a', 100), (2, 'b', 200), (3, 'c', 300)");
  EXPECT_EQ(3U, session.changes());
  EXPECT_EQ(3, session.last_insert_rowid());

  // Parameterized multi-row INSERT VALUES.
  {
    auto prep =
        Must(session.Prepare(Utf8View{"INSERT INTO t(id, name) VALUES (?1, ?2), (?3, ?4)"}));
    ASSERT_TRUE(prep.statement.has_value());
    ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(4)).has_value());
    ASSERT_TRUE(prep.statement->Bind(2, SqlValue::Text("d")).has_value());
    ASSERT_TRUE(prep.statement->Bind(3, SqlValue::Integer(5)).has_value());
    ASSERT_TRUE(prep.statement->Bind(4, SqlValue::Text("e")).has_value());
    EXPECT_EQ(WriteStep::kDone, Must(prep.statement->Step()));
    EXPECT_TRUE(prep.statement->Finalize().has_value());
  }
  EXPECT_EQ(2U, session.changes());

  // Self-referencing INSERT INTO t SELECT ... FROM t must materialize and NOT infinite-loop!
  Exec(session, "INSERT INTO t(name, score) SELECT name || '_copy', score + 1 FROM t ORDER BY id");
  EXPECT_EQ(5U, session.changes());

  // INSERT INTO ... WITH RECURSIVE CTE + window function.
  Exec(session,
       "WITH RECURSIVE cnt(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM cnt WHERE x < 3) "
       "INSERT INTO t(name, score) "
       "SELECT 'w' || x, SUM(x) OVER (ORDER BY x) FROM cnt");
  EXPECT_EQ(3U, session.changes());

  const auto rows = QueryRows(session, "SELECT id, name, score FROM t ORDER BY id");
  ASSERT_EQ(13U, rows.size());
  EXPECT_EQ("1|'a'|100", rows[0]);
  EXPECT_EQ("4|'d'|15", rows[3]);
  EXPECT_EQ("6|'a_copy'|101", rows[5]);
  EXPECT_EQ("11|'w1'|1", rows[10]);
  EXPECT_EQ("12|'w2'|3", rows[11]);
  EXPECT_EQ("13|'w3'|6", rows[12]);

  // Column count mismatch rejected cleanly.
  auto bad = TryExec(session, "INSERT INTO t(id, name) SELECT 1, 'x', 99");
  ASSERT_FALSE(bad.has_value());
}

TEST(ConstraintsAndInsertSelect, NonRowidPrimaryKeyAndUniqueAutoIndexes) {
  TempDatabase db{"autoindex"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Non-rowid TEXT PRIMARY KEY + column UNIQUE + composite UNIQUE + COLLATE NOCASE + named
  // constraint.
  Exec(session,
       "CREATE TABLE users("
       "  code TEXT CONSTRAINT pk_users PRIMARY KEY,"
       "  email TEXT COLLATE NOCASE UNIQUE,"
       "  dept INT,"
       "  badge INT,"
       "  CONSTRAINT uq_dept_badge UNIQUE(dept, badge)"
       ")");

  // Verify sqlite_schema autoindex rows (type='index', sql IS NULL).
  const auto schema = QueryRows(
      session,
      "SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE type='index' ORDER BY name");
  ASSERT_EQ(3U, schema.size());
  EXPECT_EQ("'index'|'sqlite_autoindex_users_1'|'users'|NULL", schema[0]);
  EXPECT_EQ("'index'|'sqlite_autoindex_users_2'|'users'|NULL", schema[1]);
  EXPECT_EQ("'index'|'sqlite_autoindex_users_3'|'users'|NULL", schema[2]);

  Exec(session, "INSERT INTO users VALUES ('u1', 'Alice@Example.com', 1, 10)");
  // Duplicate TEXT PRIMARY KEY rejected.
  auto dup_pk = TryExec(session, "INSERT INTO users VALUES ('u1', 'other@example.com', 1, 20)");
  ASSERT_FALSE(dup_pk.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, dup_pk.error().code());

  // COLLATE NOCASE UNIQUE catches case-variant duplicate.
  auto dup_email = TryExec(session, "INSERT INTO users VALUES ('u2', 'alice@example.com', 1, 20)");
  ASSERT_FALSE(dup_email.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, dup_email.error().code());

  // Composite UNIQUE catches duplicate (dept, badge).
  auto dup_comp = TryExec(session, "INSERT INTO users VALUES ('u2', 'bob@example.com', 1, 10)");
  ASSERT_FALSE(dup_comp.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, dup_comp.error().code());

  // SQLite allows multiple NULLs in non-rowid PRIMARY KEY and UNIQUE columns!
  Exec(session, "INSERT INTO users VALUES (NULL, NULL, 1, NULL), (NULL, NULL, 1, NULL)");
  EXPECT_EQ(2U, session.changes());

  // Deduplication of equivalent constraints: only 1 autoindex created.
  Exec(session, "CREATE TABLE dedup(a TEXT PRIMARY KEY UNIQUE, UNIQUE(a))");
  const auto dedup_schema =
      QueryRows(session, "SELECT name FROM sqlite_schema WHERE tbl_name='dedup' AND type='index'");
  ASSERT_EQ(1U, dedup_schema.size());
  EXPECT_EQ("'sqlite_autoindex_dedup_1'", dedup_schema[0]);

  // Duplicate PRIMARY KEY rejected.
  auto two_pks = TryExec(session, "CREATE TABLE bad_pk(a INT PRIMARY KEY, b INT PRIMARY KEY)");
  ASSERT_FALSE(two_pks.has_value());
}

TEST(ConstraintsAndInsertSelect, CheckConstraintsOnInsertAndUpdate) {
  TempDatabase db{"check"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session,
       "CREATE TABLE items("
       "  id INTEGER PRIMARY KEY,"
       "  lo INT CHECK(lo < hi),"
       "  hi INT,"
       "  tag TEXT CHECK(tag IN ('a', 'b', 'c') AND length(tag) = 1),"
       "  CHECK(rowid > 0)"
       ")");

  Exec(session, "INSERT INTO items VALUES (1, 5, 10, 'a')");
  // NULL in CHECK passes in SQLite (3-valued logic)!
  Exec(session, "INSERT INTO items VALUES (2, NULL, 10, NULL)");
  EXPECT_EQ(1U, session.changes());

  // Failing CHECK (lo >= hi).
  auto fail_lohi = TryExec(session, "INSERT INTO items VALUES (3, 15, 10, 'b')");
  ASSERT_FALSE(fail_lohi.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, fail_lohi.error().code());

  // Failing CHECK (tag not in list).
  auto fail_tag = TryExec(session, "INSERT INTO items VALUES (3, 1, 5, 'z')");
  ASSERT_FALSE(fail_tag.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, fail_tag.error().code());

  // Failing CHECK on rowid <= 0.
  auto fail_rowid = TryExec(session, "INSERT INTO items VALUES (-1, 1, 5, 'a')");
  ASSERT_FALSE(fail_rowid.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, fail_rowid.error().code());

  // UPDATE violating CHECK fails and rolls back statement.
  auto fail_upd = TryExec(session, "UPDATE items SET lo = 20 WHERE id = 1");
  ASSERT_FALSE(fail_upd.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, fail_upd.error().code());

  // UPDATE OR IGNORE skips CHECK-failing rows cleanly.
  Exec(session, "UPDATE OR IGNORE items SET lo = 20, hi = CASE WHEN id = 1 THEN 10 ELSE 30 END");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1|5|10|'a'", "2|20|30|NULL"}),
            QueryRows(session, "SELECT id, lo, hi, tag FROM items ORDER BY id"));

  // CHECK with OR REPLACE degrades to ABORT!
  auto rep_check = TryExec(session, "INSERT OR REPLACE INTO items VALUES (1, 99, 10, 'a')");
  ASSERT_FALSE(rep_check.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, rep_check.error().code());
  // Original row 1 still intact!
  EXPECT_EQ((std::vector<std::string>{"1|5|10|'a'"}),
            QueryRows(session, "SELECT id, lo, hi, tag FROM items WHERE id = 1"));
}

TEST(ConstraintsAndInsertSelect, OnConflictAbortRollbackFailIgnoreReplace) {
  TempDatabase db{"onconflict"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, a TEXT UNIQUE, b INT NOT NULL DEFAULT 7)");
  Exec(session, "INSERT INTO t VALUES (1, 'one', 10), (2, 'two', 20)");

  // 1. ABORT inside explicit transaction rolls back ONLY current statement.
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO t VALUES (3, 'three', 30)");
  auto abort_err = TryExec(session, "INSERT INTO t VALUES (4, 'four', 40), (5, 'one', 50)");
  ASSERT_FALSE(abort_err.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, abort_err.error().code());
  EXPECT_FALSE(session.autocommit());
  EXPECT_EQ(0U, session.changes());
  // Row 3 kept, row 4 rolled back!
  EXPECT_EQ((std::vector<std::string>{"1|'one'|10", "2|'two'|20", "3|'three'|30"}),
            QueryRows(session, "SELECT id, a, b FROM t ORDER BY id"));
  Exec(session, "COMMIT");

  // 2. ROLLBACK inside explicit transaction rolls back ENTIRE transaction and restores autocommit!
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO t VALUES (10, 'ten', 100)");
  auto rb_err = TryExec(session, "INSERT OR ROLLBACK INTO t VALUES (11, 'one', 110)");
  ASSERT_FALSE(rb_err.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, rb_err.error().code());
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(0U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1|'one'|10", "2|'two'|20", "3|'three'|30"}),
            QueryRows(session, "SELECT id, a, b FROM t ORDER BY id"));

  // 3. FAIL in autocommit commits prior rows AND returns kConstraint with partial changes()!
  auto fail_auto = TryExec(
      session, "INSERT OR FAIL INTO t VALUES (4, 'four', 40), (5, 'two', 50), (6, 'six', 60)");
  ASSERT_FALSE(fail_auto.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, fail_auto.error().code());
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1|'one'|10", "2|'two'|20", "3|'three'|30", "4|'four'|40"}),
            QueryRows(session, "SELECT id, a, b FROM t ORDER BY id"));

  // 4. FAIL in explicit transaction keeps prior rows inside txn and stays in txn.
  Exec(session, "BEGIN");
  auto fail_txn = TryExec(session, "INSERT OR FAIL INTO t VALUES (5, 'five', 50), (6, 'four', 60)");
  ASSERT_FALSE(fail_txn.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, fail_txn.error().code());
  EXPECT_FALSE(session.autocommit());
  EXPECT_EQ(1U, session.changes());
  Exec(session, "COMMIT");
  EXPECT_EQ((std::vector<std::string>{"1|'one'|10", "2|'two'|20", "3|'three'|30", "4|'four'|40",
                                      "5|'five'|50"}),
            QueryRows(session, "SELECT id, a, b FROM t ORDER BY id"));

  // 5. IGNORE skips offending rows (NOT NULL & UNIQUE) and counts only inserted rows.
  Exec(session,
       "INSERT OR IGNORE INTO t VALUES (1, 'dup_id', 1), (6, 'six', NULL), (7, 'two', 70), "
       "(8, 'eight', 80)");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(8, session.last_insert_rowid());

  // 6. REPLACE handles NOT NULL default substitution AND multi-index conflict deletion!
  Exec(session, "REPLACE INTO t VALUES (2, 'four', NULL)");
  EXPECT_EQ(1U, session.changes());
  // Both old row 2 ('two') AND old row 4 ('four') were deleted; new row (2, 'four', 7) inserted!
  EXPECT_EQ((std::vector<std::string>{"1|'one'|10", "2|'four'|7", "3|'three'|30", "5|'five'|50",
                                      "8|'eight'|80"}),
            QueryRows(session, "SELECT id, a, b FROM t ORDER BY id"));

  // 7. Phase A (IGNORE) fires BEFORE Phase B (REPLACE) deletes anything!
  Exec(session,
       "CREATE TABLE phased(id INTEGER PRIMARY KEY, "
       "a INT UNIQUE ON CONFLICT REPLACE, "
       "b INT UNIQUE ON CONFLICT IGNORE)");
  Exec(session, "INSERT INTO phased VALUES (1, 10, 100), (2, 20, 200)");
  // Conflicts with row 1 on `a` (REPLACE) AND row 2 on `b` (IGNORE): IGNORE must win, row 1 NOT
  // deleted!
  Exec(session, "INSERT INTO phased VALUES (3, 10, 200)");
  EXPECT_EQ(0U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1|10|100", "2|20|200"}),
            QueryRows(session, "SELECT id, a, b FROM phased ORDER BY id"));

  // 8. NOT NULL ON CONFLICT REPLACE without default degrades to ABORT.
  Exec(session, "CREATE TABLE no_def(x INT NOT NULL ON CONFLICT REPLACE)");
  auto no_def_err = TryExec(session, "INSERT INTO no_def VALUES (NULL)");
  ASSERT_FALSE(no_def_err.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, no_def_err.error().code());

  // 9. UPDATE OR REPLACE cascading across collected rows.
  Exec(session, "CREATE TABLE seq(id INTEGER PRIMARY KEY, x INT UNIQUE)");
  Exec(session, "INSERT INTO seq VALUES (1, 1), (2, 2), (3, 3)");
  Exec(session, "UPDATE OR REPLACE seq SET x = x + 1");
  EXPECT_EQ(2U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1|2", "3|4"}),
            QueryRows(session, "SELECT id, x FROM seq ORDER BY id"));
}

TEST(ConstraintsAndInsertSelect, AutoincrementAndSqliteSequence) {
  TempDatabase db{"autoinc"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT, v TEXT)");
  // sqlite_sequence automatically created!
  EXPECT_EQ((std::vector<std::string>{"'sqlite_sequence'"}),
            QueryRows(session, "SELECT name FROM sqlite_schema WHERE name = 'sqlite_sequence'"));

  Exec(session, "INSERT INTO a(v) VALUES ('one'), ('two')");
  EXPECT_EQ((std::vector<std::string>{"1|'one'", "2|'two'"}),
            QueryRows(session, "SELECT id, v FROM a ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"'a'|2"}),
            QueryRows(session, "SELECT name, seq FROM sqlite_sequence WHERE name='a'"));

  // Delete max row -> next insert MUST NOT reuse 2 (gets 3)!
  Exec(session, "DELETE FROM a WHERE id = 2");
  Exec(session, "INSERT INTO a(v) VALUES ('three')");
  EXPECT_EQ((std::vector<std::string>{"1|'one'", "3|'three'"}),
            QueryRows(session, "SELECT id, v FROM a ORDER BY id"));

  // Explicit higher rowid bumps sqlite_sequence!
  Exec(session, "INSERT INTO a(id, v) VALUES (50, 'fifty')");
  Exec(session, "INSERT INTO a(v) VALUES ('fiftyone')");
  EXPECT_EQ(51, session.last_insert_rowid());
  EXPECT_EQ((std::vector<std::string>{"'a'|51"}),
            QueryRows(session, "SELECT name, seq FROM sqlite_sequence WHERE name='a'"));

  // Rollback reverts sqlite_sequence!
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO a(id, v) VALUES (500, 'temp')");
  EXPECT_EQ((std::vector<std::string>{"'a'|500"}),
            QueryRows(session, "SELECT name, seq FROM sqlite_sequence WHERE name='a'"));
  Exec(session, "ROLLBACK");
  EXPECT_EQ((std::vector<std::string>{"'a'|51"}),
            QueryRows(session, "SELECT name, seq FROM sqlite_sequence WHERE name='a'"));

  // INT64_MAX causes SQLITE_FULL (ErrorCode::kFull) on next auto-generated rowid!
  Exec(session, "INSERT INTO a(id, v) VALUES (9223372036854775807, 'max')");
  auto full = TryExec(session, "INSERT INTO a(v) VALUES ('overflow')");
  ASSERT_FALSE(full.has_value());
  EXPECT_EQ(ErrorCode::kFull, full.error().code());

  // AUTOINCREMENT rejected on non-INTEGER PRIMARY KEY.
  EXPECT_FALSE(
      TryExec(session, "CREATE TABLE bad1(id TEXT PRIMARY KEY AUTOINCREMENT)").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE TABLE bad2(id INT PRIMARY KEY AUTOINCREMENT)").has_value());
  EXPECT_FALSE(
      TryExec(session, "CREATE TABLE bad3(id INTEGER PRIMARY KEY DESC AUTOINCREMENT)").has_value());
}

TEST(ConstraintsAndInsertSelect, NonLiteralDefaultsAndCurrentTime) {
  TempDatabase db{"defaults"};
  auto session = Must(WriteSession::Open(db.path().string()));

  const auto times = QueryRows(session, "SELECT CURRENT_DATE, CURRENT_TIME, CURRENT_TIMESTAMP");
  ASSERT_EQ(1U, times.size());
  // Format checks: 'YYYY-MM-DD'|'HH:MM:SS'|'YYYY-MM-DD HH:MM:SS'
  auto prep =
      Must(session.Prepare(Utf8View{"SELECT CURRENT_DATE, CURRENT_TIME, CURRENT_TIMESTAMP"}));
  ASSERT_EQ(WriteStep::kRow, Must(prep.statement->Step()));
  const auto row = prep.statement->row();
  ASSERT_EQ(3U, row.size());
  const std::string_view d = row[0].text_value()->bytes();
  const std::string_view t = row[1].text_value()->bytes();
  const std::string_view ts = row[2].text_value()->bytes();
  ASSERT_EQ(10U, d.size());
  EXPECT_EQ('-', d[4]);
  EXPECT_EQ('-', d[7]);
  ASSERT_EQ(8U, t.size());
  EXPECT_EQ(':', t[2]);
  EXPECT_EQ(':', t[5]);
  ASSERT_EQ(19U, ts.size());
  EXPECT_EQ('-', ts[4]);
  EXPECT_EQ(' ', ts[10]);
  EXPECT_EQ(':', ts[13]);
  EXPECT_TRUE(prep.statement->Finalize().has_value());

  Exec(session,
       "CREATE TABLE defs("
       "  id INTEGER PRIMARY KEY,"
       "  n INT NOT NULL ON CONFLICT REPLACE DEFAULT (2 + 3 * 4),"
       "  s TEXT DEFAULT ('prefix_' || lower('OK')),"
       "  ts TEXT NOT NULL ON CONFLICT REPLACE DEFAULT CURRENT_TIMESTAMP"
       ")");
  Exec(session, "INSERT INTO defs DEFAULT VALUES");
  Exec(session, "INSERT INTO defs(id, n, ts) VALUES (2, NULL, NULL)");
  Exec(session, "UPDATE defs SET n = NULL WHERE id = 1");

  const auto def_rows = QueryRows(session, "SELECT id, n, s, length(ts) FROM defs ORDER BY id");
  ASSERT_EQ(2U, def_rows.size());
  EXPECT_EQ("1|14|'prefix_ok'|19", def_rows[0]);
  EXPECT_EQ("2|14|'prefix_ok'|19", def_rows[1]);
}

TEST(ConstraintsAndInsertSelect, BytecodeVerifierRejectsMalformedConstraintInstructions) {
  // Invalid HaltConstraint action enum.
  {
    ProgramInput input;
    input.statement_kind = ProgramStatementKind::kInsert;
    input.transaction_access = ProgramTransactionAccess::kWrite;
    input.rollback_mode = ProgramRollbackMode::kStatement;
    input.mutation_result = {.publishes_changes = true, .publishes_last_insert_rowid = true};
    input.constants.push_back(SqlValue::Text("err"));
    input.instructions.push_back(HaltConstraintInstruction{
        .action = static_cast<BytecodeConflictAction>(99),
        .message = ConstantId{0},
    });
    auto built = BytecodeProgram::Create(input);
    ASSERT_FALSE(built.has_value());
    EXPECT_EQ(ProgramErrorCode::kInvalidEnumValue, built.error().code);
  }
  // HaltConstraint in SELECT rejected.
  {
    ProgramInput input;
    input.statement_kind = ProgramStatementKind::kSelect;
    input.transaction_access = ProgramTransactionAccess::kRead;
    input.rollback_mode = ProgramRollbackMode::kTransaction;
    input.constants.push_back(SqlValue::Text("err"));
    input.instructions.push_back(HaltConstraintInstruction{
        .action = BytecodeConflictAction::kAbort,
        .message = ConstantId{0},
    });
    auto built = BytecodeProgram::Create(input);
    ASSERT_FALSE(built.has_value());
    EXPECT_EQ(ProgramErrorCode::kInvalidExecutionMetadata, built.error().code);
  }
  // Invalid CurrentTimeKind enum rejected.
  {
    ProgramInput input;
    input.statement_kind = ProgramStatementKind::kSelect;
    input.transaction_access = ProgramTransactionAccess::kRead;
    input.rollback_mode = ProgramRollbackMode::kTransaction;
    input.register_count = 1;
    input.instructions.push_back(CurrentTimeInstruction{
        .kind = static_cast<CurrentTimeKind>(99),
        .output = RegisterId{0},
    });
    input.instructions.push_back(HaltInstruction{});
    auto built = BytecodeProgram::Create(input);
    ASSERT_FALSE(built.has_value());
    EXPECT_EQ(ProgramErrorCode::kInvalidEnumValue, built.error().code);
  }
  // Invalid ConflictDeleteId rejected.
  {
    ProgramInput input;
    input.statement_kind = ProgramStatementKind::kInsert;
    input.transaction_access = ProgramTransactionAccess::kWrite;
    input.rollback_mode = ProgramRollbackMode::kStatement;
    input.mutation_result = {.publishes_changes = true, .publishes_last_insert_rowid = true};
    input.register_count = 1;
    input.constants.push_back(SqlValue::Integer(1));
    input.instructions.push_back(
        LoadConstantInstruction{.constant = ConstantId{0}, .output = RegisterId{0}});
    input.instructions.push_back(DeleteConflictingRowInstruction{
        .descriptor = ConflictDeleteId{0},
        .rowid = RegisterId{0},
    });
    input.instructions.push_back(HaltInstruction{});
    auto built = BytecodeProgram::Create(input);
    ASSERT_FALSE(built.has_value());
    EXPECT_EQ(ProgramErrorCode::kInvalidCursorDescriptor, built.error().code);
  }
}

TEST(ConstraintsAndInsertSelect, AdversarialReviewRegressions) {
  TempDatabase db{"adversarial"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // C1: UPDATE OR REPLACE must also clean up un-updated secondary unique indexes.
  Exec(session, "CREATE TABLE c1(id INTEGER PRIMARY KEY, a INT UNIQUE, b INT UNIQUE)");
  Exec(session, "INSERT INTO c1 VALUES (1, 10, 100), (2, 20, 200)");
  Exec(session, "UPDATE OR REPLACE c1 SET a = 20 WHERE id = 1");
  // Row 2's entry (200, 2) must be removed from b's autoindex so inserting b=200 succeeds!
  Exec(session, "INSERT INTO c1 VALUES (3, 30, 200)");
  EXPECT_EQ((std::vector<std::string>{"1|20|100", "3|30|200"}),
            QueryRows(session, "SELECT id, a, b FROM c1 ORDER BY id"));

  // C2: Negative numeric literals in CHECK and expression DEFAULT must not slice DML SQL.
  Exec(session, "CREATE TABLE c2(a INT CHECK(a > -10 AND a < 10.5), b INT DEFAULT (1 + -5))");
  Exec(session, "INSERT INTO c2(a) VALUES (1)");
  EXPECT_EQ((std::vector<std::string>{"1|-4"}), QueryRows(session, "SELECT a, b FROM c2"));
  EXPECT_FALSE(TryExec(session, "INSERT INTO c2(a) VALUES (-10)").has_value());

  // C3: CURRENT_DATE/CURRENT_TIME/CURRENT_TIMESTAMP work in INSERT...SELECT, WHERE, subqueries,
  // ORDER BY.
  Exec(session, "CREATE TABLE c3(id INTEGER PRIMARY KEY, ts TEXT)");
  Exec(session, "INSERT INTO c3(ts) SELECT CURRENT_TIMESTAMP");
  EXPECT_EQ(1U, QueryRows(session, "SELECT id FROM c3 WHERE ts <= CURRENT_TIMESTAMP").size());
  EXPECT_EQ(1U, QueryRows(session, "SELECT (SELECT CURRENT_TIMESTAMP)").size());
  EXPECT_EQ(1U, QueryRows(session, "SELECT CURRENT_TIMESTAMP AS ts ORDER BY ts").size());

  // C4: Multi-write OR IGNORE / OR FAIL / REPLACE / UPDATE OR IGNORE roll back prior rows on
  //     non-constraint runtime errors (kTypeMismatch) inside explicit transactions.
  Exec(session, "CREATE TABLE c4(id INTEGER PRIMARY KEY, x INT)");
  Exec(session, "INSERT INTO c4 VALUES (1, 10), (2, 20)");
  Exec(session, "BEGIN");
  EXPECT_FALSE(
      TryExec(session, "INSERT OR IGNORE INTO c4 VALUES (3, 30), ('bad', 40)").has_value());
  EXPECT_FALSE(TryExec(session, "INSERT OR FAIL INTO c4 VALUES (4, 40), ('bad', 50)").has_value());
  EXPECT_FALSE(TryExec(session, "REPLACE INTO c4 VALUES (5, 50), ('bad', 60)").has_value());
  EXPECT_FALSE(
      TryExec(session, "UPDATE OR IGNORE c4 SET id = CASE WHEN id = 1 THEN 10 ELSE 'bad' END")
          .has_value());
  Exec(session, "COMMIT");
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session, "SELECT id, x FROM c4 ORDER BY id"));

  // H1: NOT NULL ABORT fires before UNIQUE ON CONFLICT IGNORE on INSERT.
  Exec(session,
       "CREATE TABLE h1(id INTEGER PRIMARY KEY, a INT NOT NULL, b INT UNIQUE ON CONFLICT IGNORE)");
  Exec(session, "INSERT INTO h1 VALUES (1, 10, 100)");
  auto h1_err = TryExec(session, "INSERT INTO h1 VALUES (2, NULL, 100)");
  ASSERT_FALSE(h1_err.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, h1_err.error().code());

  // H2: AUTOINCREMENT tracks explicit rowid even when row is skipped via OR IGNORE.
  Exec(session, "CREATE TABLE h2(id INTEGER PRIMARY KEY AUTOINCREMENT, x INT NOT NULL)");
  Exec(session, "INSERT OR IGNORE INTO h2(id, x) VALUES (100, NULL), (NULL, 2)");
  EXPECT_EQ((std::vector<std::string>{"101|2"}), QueryRows(session, "SELECT id, x FROM h2"));
  EXPECT_EQ((std::vector<std::string>{"'h2'|101"}),
            QueryRows(session, "SELECT name, seq FROM sqlite_sequence WHERE name='h2'"));

  // H3: REGEXP / MATCH rejected in CHECK and DEFAULT (never compiled as +).
  EXPECT_FALSE(TryExec(session, "CREATE TABLE h3a(a INT CHECK(a REGEXP '1'))").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE TABLE h3b(a INT DEFAULT (2 MATCH 3))").has_value());

  // H4: likelihood() works in CHECK & DEFAULT; invalid arity/probability rejected at CREATE TABLE.
  Exec(session,
       "CREATE TABLE h4(a INT CHECK(likelihood(a > 0, 0.5)), b INT DEFAULT (likelihood(7, 0.25)))");
  Exec(session, "INSERT INTO h4(a) VALUES (5)");
  EXPECT_EQ((std::vector<std::string>{"5|7"}), QueryRows(session, "SELECT a, b FROM h4"));
  EXPECT_FALSE(TryExec(session, "CREATE TABLE h4_bad1(a INT CHECK(coalesce(a)))").has_value());
  EXPECT_FALSE(
      TryExec(session, "CREATE TABLE h4_bad2(a INT CHECK(likelihood(a > 0, 2.0)))").has_value());

  // H5: Supplied column does NOT evaluate expression DEFAULT (even with NOT NULL ON CONFLICT
  // REPLACE).
  Exec(session,
       "CREATE TABLE h5(id INTEGER PRIMARY KEY, "
       "x INT NOT NULL ON CONFLICT REPLACE DEFAULT (abs(-9223372036854775808)))");
  Exec(session, "INSERT INTO h5(id, x) VALUES (1, 42)");
  EXPECT_EQ((std::vector<std::string>{"1|42"}), QueryRows(session, "SELECT id, x FROM h5"));

  // H6: CAST(col AS TEXT) in CHECK preserves implicit column collation (COLLATE NOCASE).
  Exec(session, "CREATE TABLE h6(a TEXT COLLATE NOCASE, CHECK(CAST(a AS TEXT) = 'ABC'))");
  Exec(session, "INSERT INTO h6 VALUES ('abc')");
  EXPECT_EQ((std::vector<std::string>{"'abc'"}), QueryRows(session, "SELECT a FROM h6"));

  // M2: INSERT INTO t WITH c AS (...) SELECT ... AND table-level PRIMARY KEY(id DESC) rowid alias.
  Exec(session, "CREATE TABLE m2_pk(id INTEGER, v TEXT, PRIMARY KEY(id DESC))");
  // Table-level PRIMARY KEY(id DESC) on INTEGER must NOT create an autoindex!
  EXPECT_EQ(0U, QueryRows(session,
                          "SELECT name FROM sqlite_schema WHERE tbl_name='m2_pk' AND type='index'")
                    .size());
  Exec(session,
       "INSERT INTO m2_pk WITH c(n) AS (SELECT 1 UNION ALL SELECT 2) SELECT n, 'ok' FROM c");
  EXPECT_EQ((std::vector<std::string>{"1|'ok'", "2|'ok'"}),
            QueryRows(session, "SELECT id, v FROM m2_pk ORDER BY id"));
  // Double-quoted parenthesized DEFAULT rejected as non-constant.
  EXPECT_FALSE(TryExec(session, "CREATE TABLE m2_bad(a TEXT DEFAULT (\"hello\"))").has_value());
}

}  // namespace
}  // namespace modern_sqlite
