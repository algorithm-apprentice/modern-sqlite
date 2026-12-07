#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("modern-sqlite-alter-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
         std::to_string(counter.fetch_add(1)));
    std::filesystem::create_directories(dir);
    dir_ = dir;
    path_ = dir / "test.db";
  }

  ~TempDatabase() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path dir_;
  std::filesystem::path path_;
};

template <typename T>
T Must(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void Exec(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  ASSERT_TRUE(prepared.statement.has_value());
  while (true) {
    const auto step = Must(prepared.statement->Step());
    if (step == WriteStep::Done) {
      break;
    }
  }
  const auto finalized = prepared.statement->Finalize();
  if (!finalized.has_value()) {
    throw std::runtime_error(finalized.error().ToString());
  }
}

Result<void> TryExec(WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    return std::unexpected(prepared.error());
  }
  if (!prepared->statement.has_value()) {
    return {};
  }
  while (true) {
    auto step = prepared->statement->Step();
    if (!step.has_value()) {
      static_cast<void>(prepared->statement->Finalize());
      return std::unexpected(step.error());
    }
    if (*step == WriteStep::Done) {
      break;
    }
  }
  return prepared->statement->Finalize();
}

std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return "NULL";
    case SqlValueType::Integer:
      return std::to_string(*value.integer_value());
    case SqlValueType::Real: {
      std::string s = std::to_string(*value.real_value());
      while (s.size() > 2U && s.back() == '0' && s[s.size() - 2U] != '.') {
        s.pop_back();
      }
      if (s.ends_with(".0")) {
        s.resize(s.size() - 2U);
      }
      return s;
    }
    case SqlValueType::Text:
      return std::string{value.text_value()->bytes()};
    case SqlValueType::Blob:
      return "<blob:" + std::to_string(value.blob_value()->size()) + ">";
  }
  return "?";
}

std::vector<std::string> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  std::vector<std::string> rows;
  while (true) {
    const auto step = Must(prepared.statement->Step());
    if (step == WriteStep::Done) {
      break;
    }
    std::string line;
    const auto row = prepared.statement->row();
    for (std::size_t i = 0; i < row.size(); ++i) {
      if (i > 0U) {
        line.push_back('|');
      }
      line += FormatValue(row[i]);
    }
    rows.push_back(std::move(line));
  }
  const auto finalized = prepared.statement->Finalize();
  if (!finalized.has_value()) {
    throw std::runtime_error(finalized.error().ToString());
  }
  return rows;
}

TEST(AlterTable, RenameTableAndSchemaReferences) {
  TempDatabase db{"rename_table"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session,
       "CREATE TABLE parent(id INTEGER PRIMARY KEY AUTOINCREMENT, code TEXT UNIQUE, val INT)");
  Exec(session, "CREATE INDEX idx_parent_val ON parent(val)");
  Exec(session,
       "CREATE TABLE child(id INTEGER PRIMARY KEY, pid INT REFERENCES parent(id) ON UPDATE "
       "CASCADE)");
  Exec(session, "CREATE TABLE audit(msg TEXT)");
  Exec(session,
       "CREATE VIEW v_parent AS SELECT parent.id, parent.code, val FROM parent WHERE parent.val > "
       "0");
  Exec(session, "CREATE VIEW v_cte AS WITH parent AS (SELECT 99 AS id) SELECT id FROM parent");
  Exec(session,
       "CREATE TRIGGER tr_parent_ai AFTER INSERT ON parent BEGIN "
       "INSERT INTO audit VALUES ('ins:' || NEW.code); END");
  Exec(session,
       "CREATE TRIGGER tr_child_ai AFTER INSERT ON child BEGIN "
       "UPDATE parent SET val = val + 1 WHERE parent.id = NEW.pid; END");

  Exec(session, "INSERT INTO parent(code, val) VALUES ('a', 10), ('b', 20)");
  Exec(session, "INSERT INTO child VALUES (1, 1)");
  Exec(session, "ANALYZE");

  // Rename parent -> items.
  Exec(session, "ALTER TABLE parent RENAME TO items");

  // Old name no longer exists; new name works with data, indexes, AUTOINCREMENT, FKs, views,
  // triggers.
  ASSERT_FALSE(TryExec(session, "SELECT * FROM parent").has_value());
  EXPECT_EQ((std::vector<std::string>{"1|a|11", "2|b|20"}),
            QueryRows(session, "SELECT id, code, val FROM items ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|a|11", "2|b|20"}),
            QueryRows(session, "SELECT id, code, val FROM v_parent ORDER BY id"));
  // CTE named `parent` must NOT have been renamed.
  EXPECT_EQ((std::vector<std::string>{"99"}), QueryRows(session, "SELECT id FROM v_cte"));

  // AUTOINCREMENT sequence moved to items.
  Exec(session, "INSERT INTO items(code, val) VALUES ('c', 30)");
  EXPECT_EQ((std::vector<std::string>{"3|c|30"}),
            QueryRows(session, "SELECT id, code, val FROM items WHERE code = 'c'"));
  EXPECT_EQ((std::vector<std::string>{"ins:a", "ins:b", "ins:c"}),
            QueryRows(session, "SELECT msg FROM audit"));

  // Foreign key from child now targets items and trigger on child updates items.
  Exec(session, "INSERT INTO child VALUES (2, 3)");
  EXPECT_EQ((std::vector<std::string>{"31"}),
            QueryRows(session, "SELECT val FROM items WHERE id = 3"));
  ASSERT_FALSE(TryExec(session, "INSERT INTO child VALUES (3, 999)").has_value());
  Exec(session, "UPDATE items SET id = 10 WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|3"}),
            QueryRows(session, "SELECT id, pid FROM child ORDER BY id"));

  // Quoted / keyword target name.
  Exec(session, "ALTER TABLE items RENAME TO \"select\"");
  EXPECT_EQ((std::vector<std::string>{"2|b|20", "3|c|31", "10|a|11"}),
            QueryRows(session, "SELECT id, code, val FROM \"select\" ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"2|b|20", "3|c|31", "10|a|11"}),
            QueryRows(session, "SELECT id, code, val FROM v_parent ORDER BY id"));

  // Rejections.
  ASSERT_FALSE(TryExec(session, "ALTER TABLE nonexistent RENAME TO x").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE v_parent RENAME TO v2").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE sqlite_sequence RENAME TO seq2").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE \"select\" RENAME TO sqlite_custom").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE \"select\" RENAME TO child").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE \"select\" RENAME TO idx_parent_val").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE \"select\" RENAME TO \"SELECT\"").has_value());
}

TEST(AlterTable, AddColumnSemanticsConstraintsAndValidation) {
  TempDatabase db{"add_column"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Table with table constraints (PRIMARY KEY + CHECK): new column must splice BEFORE constraints.
  Exec(session, "CREATE TABLE t(a INT, b TEXT, PRIMARY KEY(a), CHECK(a > 0))");
  Exec(session, "INSERT INTO t VALUES (1, 'one'), (2, 'two')");

  Exec(session, "ALTER TABLE t ADD COLUMN c INT DEFAULT 42");
  Exec(session, "ALTER TABLE t ADD d TEXT DEFAULT 'hi'");
  Exec(session, "ALTER TABLE t ADD COLUMN v INT AS (a * 10 + c) VIRTUAL");
  EXPECT_EQ((std::vector<std::string>{"1|one|42|hi|52", "2|two|42|hi|62"}),
            QueryRows(session, "SELECT a, b, c, d, v FROM t ORDER BY a"));

  Exec(session, "INSERT INTO t(a, b, c, d) VALUES (3, 'three', 7, 'yo')");
  EXPECT_EQ((std::vector<std::string>{"3|three|7|yo|37"}),
            QueryRows(session, "SELECT a, b, c, d, v FROM t WHERE a = 3"));

  // Non-empty table rejections (SQLite 3.54.0 sqlite3ErrorIfNotEmpty rules).
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t ADD COLUMN nn INT NOT NULL").has_value());
  ASSERT_FALSE(
      TryExec(session, "ALTER TABLE t ADD COLUMN nn2 INT NOT NULL DEFAULT NULL").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t ADD COLUMN st INT AS (a + 1) STORED").has_value());
  ASSERT_FALSE(
      TryExec(session, "ALTER TABLE t ADD COLUMN ts TEXT DEFAULT CURRENT_TIMESTAMP").has_value());

  // Existing-row CHECK failure rolls back cleanly.
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t ADD COLUMN bad_ck INT DEFAULT -1 CHECK(bad_ck > 0)")
                   .has_value());
  // Existing-row VIRTUAL NOT NULL failure rolls back cleanly.
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t ADD COLUMN bad_v INT AS (NULL) VIRTUAL NOT NULL")
                   .has_value());

  // Empty table ALLOWS NOT NULL w/ NULL default, STORED generated, non-constant DEFAULT.
  Exec(session, "CREATE TABLE empty_t(a INT)");
  Exec(session, "ALTER TABLE empty_t ADD COLUMN nn INT NOT NULL");
  Exec(session, "ALTER TABLE empty_t ADD COLUMN st INT AS (a + nn) STORED");
  Exec(session, "ALTER TABLE empty_t ADD COLUMN ts TEXT DEFAULT CURRENT_TIMESTAMP");
  Exec(session, "INSERT INTO empty_t(a, nn) VALUES (5, 7)");
  EXPECT_EQ((std::vector<std::string>{"5|7|12"}),
            QueryRows(session, "SELECT a, nn, st FROM empty_t"));

  // Always rejected even on empty table: PRIMARY KEY, UNIQUE, duplicate, rowid alias, self-loop.
  Exec(session, "CREATE TABLE e2(x INT)");
  ASSERT_FALSE(TryExec(session, "ALTER TABLE e2 ADD COLUMN p INT PRIMARY KEY").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE e2 ADD COLUMN u INT UNIQUE").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE e2 ADD COLUMN x INT").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE e2 ADD COLUMN rowid INT").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE e2 ADD COLUMN _rowid_ INT").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE e2 ADD COLUMN g INT AS (g + 1) VIRTUAL").has_value());

  // STRICT table ADD COLUMN validation.
  Exec(session, "CREATE TABLE st(id INT PRIMARY KEY) STRICT");
  ASSERT_FALSE(TryExec(session, "ALTER TABLE st ADD COLUMN untyped").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE st ADD COLUMN bad VARCHAR").has_value());
  // Empty STRICT table allows mismatched default (verified only against existing rows).
  Exec(session, "ALTER TABLE st ADD COLUMN ok_col INT DEFAULT 10");
  Exec(session, "INSERT INTO st(id) VALUES (1)");
  ASSERT_FALSE(
      TryExec(session, "ALTER TABLE st ADD COLUMN bad_def INT DEFAULT 'not_an_int'").has_value());
  ASSERT_FALSE(
      TryExec(session, "ALTER TABLE st ADD COLUMN bad_v INT AS ('abc') VIRTUAL").has_value());
  Exec(session, "ALTER TABLE st ADD COLUMN good_v INT AS (id + ok_col) VIRTUAL");
  EXPECT_EQ((std::vector<std::string>{"1|10|11"}),
            QueryRows(session, "SELECT id, ok_col, good_v FROM st"));

  // FOREIGN KEY REFERENCES with non-NULL default: rejected when foreign_keys=ON on non-empty table.
  Exec(session, "CREATE TABLE fkp(id INTEGER PRIMARY KEY)");
  Exec(session, "INSERT INTO fkp VALUES (1)");
  Exec(session, "CREATE TABLE fkc(id INTEGER PRIMARY KEY)");
  Exec(session, "INSERT INTO fkc VALUES (10)");
  Exec(session, "PRAGMA foreign_keys = ON");
  ASSERT_FALSE(TryExec(session, "ALTER TABLE fkc ADD COLUMN pid INT DEFAULT 1 REFERENCES fkp(id)")
                   .has_value());
  Exec(session, "ALTER TABLE fkc ADD COLUMN pid2 INT DEFAULT NULL REFERENCES fkp(id)");
  Exec(session, "PRAGMA foreign_keys = OFF");
  Exec(session, "ALTER TABLE fkc ADD COLUMN pid3 INT DEFAULT 1 REFERENCES fkp(id)");
  EXPECT_EQ((std::vector<std::string>{"10|NULL|1"}),
            QueryRows(session, "SELECT id, pid2, pid3 FROM fkc"));
}

TEST(AlterTable, RenameColumnAndSchemaPropagation) {
  TempDatabase db{"rename_column"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session,
       "CREATE TABLE t("
       "  id INTEGER PRIMARY KEY,"
       "  old_a INT CHECK(old_a >= 0),"
       "  v INT AS (old_a * 2) VIRTUAL,"
       "  s INT AS (old_a + 1) STORED,"
       "  UNIQUE(old_a)"
       ")");
  Exec(session, "CREATE INDEX idx_t_old_a ON t(old_a)");
  Exec(session, "CREATE TABLE child(id INTEGER PRIMARY KEY, ref_a INT REFERENCES t(old_a))");
  Exec(session, "CREATE TABLE log(msg TEXT)");
  Exec(session, "CREATE VIEW vt AS SELECT id, old_a, t.old_a + 1 AS plus1, v, s FROM t");
  Exec(session,
       "CREATE TRIGGER tr_u AFTER UPDATE OF old_a ON t WHEN NEW.old_a > OLD.old_a BEGIN "
       "INSERT INTO log VALUES (OLD.old_a || '->' || NEW.old_a); END");

  Exec(session, "INSERT INTO t(id, old_a) VALUES (1, 5)");
  Exec(session, "INSERT INTO child VALUES (1, 5)");

  // Rename old_a -> new_a.
  Exec(session, "ALTER TABLE t RENAME COLUMN old_a TO new_a");

  EXPECT_EQ((std::vector<std::string>{"1|5|6|10|6"}),
            QueryRows(session, "SELECT id, new_a, plus1, v, s FROM vt"));
  EXPECT_EQ((std::vector<std::string>{"1|5|10|6"}),
            QueryRows(session, "SELECT id, new_a, v, s FROM t"));

  // FK check fails because child still references 5!
  ASSERT_FALSE(TryExec(session, "UPDATE t SET new_a = 8 WHERE id = 1").has_value());
  Exec(session, "DELETE FROM child");
  Exec(session, "UPDATE t SET new_a = 9 WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"5->9"}), QueryRows(session, "SELECT msg FROM log"));

  // Rename without COLUMN keyword + case-only rename.
  Exec(session, "ALTER TABLE t RENAME new_a TO NEW_A");
  EXPECT_EQ((std::vector<std::string>{"9"}), QueryRows(session, "SELECT NEW_A FROM t"));

  // Broken USING view rejects rename atomically.
  Exec(session, "CREATE TABLE u1(k INT, x INT)");
  Exec(session, "CREATE TABLE u2(k INT, y INT)");
  Exec(session, "CREATE VIEW vu AS SELECT * FROM u1 JOIN u2 USING (k)");
  ASSERT_FALSE(TryExec(session, "ALTER TABLE u1 RENAME COLUMN k TO k2").has_value());
  EXPECT_EQ((std::vector<std::string>{}), QueryRows(session, "SELECT k, x, y FROM vu"));

  // Rejections.
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t RENAME COLUMN missing TO z").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t RENAME COLUMN NEW_A TO v").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t RENAME COLUMN NEW_A TO rowid").has_value());
}

TEST(AlterTable, DropColumnRewriteAndValidation) {
  TempDatabase db{"drop_column"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Rowid table: drop middle ordinary, virtual, stored, and last column before table constraint.
  Exec(session,
       "CREATE TABLE t("
       "  id INTEGER PRIMARY KEY,"
       "  a INT,"
       "  v INT AS (a * 2) VIRTUAL,"
       "  b TEXT CHECK(length(b) > 0),"
       "  s INT AS (a + 5) STORED,"
       "  c INT,"
       "  CHECK(a >= 0)"
       ")");
  Exec(session, "INSERT INTO t(id, a, b, c) VALUES (1, 10, 'x', 100), (2, 20, 'yy', 200)");
  // Add trailing column (creating shorter physical records for rows 1 & 2) then drop middle column!
  Exec(session, "ALTER TABLE t ADD COLUMN d TEXT DEFAULT 'def'");
  Exec(session, "INSERT INTO t(id, a, b, c, d) VALUES (3, 30, 'zzz', 300, 'custom')");

  // Drop VIRTUAL column v (no physical record shift).
  Exec(session, "ALTER TABLE t DROP COLUMN v");
  EXPECT_EQ((std::vector<std::string>{"1|10|x|15|100|def", "2|20|yy|25|200|def",
                                      "3|30|zzz|35|300|custom"}),
            QueryRows(session, "SELECT id, a, b, s, c, d FROM t ORDER BY id"));

  // Drop ordinary middle column b (physically rewrites records; inline CHECK(length(b)>0) dropped).
  Exec(session, "ALTER TABLE t DROP b");
  EXPECT_EQ((std::vector<std::string>{"1|10|15|100|def", "2|20|25|200|def", "3|30|35|300|custom"}),
            QueryRows(session, "SELECT id, a, s, c, d FROM t ORDER BY id"));

  // Drop STORED column s.
  Exec(session, "ALTER TABLE t DROP COLUMN s");
  EXPECT_EQ((std::vector<std::string>{"1|10|100|def", "2|20|200|def", "3|30|300|custom"}),
            QueryRows(session, "SELECT id, a, c, d FROM t ORDER BY id"));

  // Drop last column d (preserving table-level CHECK(a >= 0)).
  Exec(session, "ALTER TABLE t DROP COLUMN d");
  EXPECT_EQ((std::vector<std::string>{"1|10|100", "2|20|200", "3|30|300"}),
            QueryRows(session, "SELECT id, a, c FROM t ORDER BY id"));
  ASSERT_FALSE(TryExec(session, "INSERT INTO t(id, a, c) VALUES (4, -5, 0)").has_value());

  // Rejections: PK, UNIQUE, indexed, referenced by CHECK/generated/view/trigger/table-FK, last col.
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t DROP COLUMN id").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t DROP COLUMN a").has_value());  // table CHECK(a >= 0)

  Exec(session, "CREATE TABLE t2(x INT UNIQUE, y INT, z INT)");
  Exec(session, "CREATE INDEX idx_t2_y ON t2(y)");
  Exec(session, "CREATE VIEW v_t2 AS SELECT z FROM t2");
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t2 DROP COLUMN x").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t2 DROP COLUMN y").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE t2 DROP COLUMN z").has_value());
  Exec(session, "DROP VIEW v_t2");
  Exec(session, "ALTER TABLE t2 DROP COLUMN z");

  Exec(session, "CREATE TABLE one_col(only_c INT)");
  ASSERT_FALSE(TryExec(session, "ALTER TABLE one_col DROP COLUMN only_c").has_value());

  // Table-level FK rejects dropping child column; column-level REFERENCES allows dropping column.
  Exec(session, "CREATE TABLE p(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE c_tbl(id INT, pid INT, FOREIGN KEY(pid) REFERENCES p(id))");
  ASSERT_FALSE(TryExec(session, "ALTER TABLE c_tbl DROP COLUMN pid").has_value());
  Exec(session, "CREATE TABLE c_col(id INT, pid INT REFERENCES p(id))");
  Exec(session, "ALTER TABLE c_col DROP COLUMN pid");
  Exec(session, "INSERT INTO c_col VALUES (1)");
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "SELECT id FROM c_col"));
}

TEST(AlterTable, TransactionsSavepointsWalAndPreparedStatements) {
  TempDatabase db{"tx_wal"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(a INT, b TEXT)");
  Exec(session, "INSERT INTO t VALUES (1, 'one')");

  // Rollback restores original schema.
  Exec(session, "BEGIN");
  Exec(session, "ALTER TABLE t ADD COLUMN c INT DEFAULT 9");
  Exec(session, "ALTER TABLE t RENAME TO t_tmp");
  EXPECT_EQ((std::vector<std::string>{"1|one|9"}), QueryRows(session, "SELECT a, b, c FROM t_tmp"));
  Exec(session, "ROLLBACK");
  EXPECT_EQ((std::vector<std::string>{"1|one"}), QueryRows(session, "SELECT a, b FROM t"));
  ASSERT_FALSE(TryExec(session, "SELECT * FROM t_tmp").has_value());

  // Savepoint rollback restores schema.
  Exec(session, "BEGIN");
  Exec(session, "SAVEPOINT sp");
  Exec(session, "ALTER TABLE t RENAME COLUMN b TO label");
  EXPECT_EQ((std::vector<std::string>{"1|one"}), QueryRows(session, "SELECT a, label FROM t"));
  Exec(session, "ROLLBACK TO sp");
  Exec(session, "RELEASE sp");
  Exec(session, "COMMIT");
  EXPECT_EQ((std::vector<std::string>{"1|one"}), QueryRows(session, "SELECT a, b FROM t"));

  // WAL mode persistence across reopen.
  {
    auto wal_session = Must(WriteSession::Open(db.path().string()));
    ASSERT_TRUE(wal_session.SetWalMode(true).has_value());
    Exec(wal_session, "ALTER TABLE t ADD COLUMN c INT DEFAULT 77");
    Exec(wal_session, "ALTER TABLE t RENAME COLUMN b TO name");
    Exec(wal_session, "ALTER TABLE t RENAME TO items");
    Exec(wal_session, "INSERT INTO items VALUES (2, 'two', 88)");
  }

  auto reopened = Must(WriteSession::Open(db.path().string()));
  EXPECT_EQ((std::vector<std::string>{"1|one|77", "2|two|88"}),
            QueryRows(reopened, "SELECT a, name, c FROM items ORDER BY a"));
}

TEST(AlterTable, AdversarialReviewRegressions) {
  TempDatabase db{"adv_alter"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // #1: DROP COLUMN on short record created by ADD COLUMN (dropping the only stored field).
  Exec(session, "CREATE TABLE s1(a INT)");
  Exec(session, "INSERT INTO s1 VALUES (1), (2)");
  Exec(session, "ALTER TABLE s1 ADD COLUMN b INT DEFAULT 42");
  Exec(session, "ALTER TABLE s1 DROP COLUMN a");
  EXPECT_EQ((std::vector<std::string>{"42", "42"}), QueryRows(session, "SELECT b FROM s1"));

  // #2: Trigger with UPSERT and view INSTEAD OF target does not block ALTER TABLE.
  Exec(session, "CREATE TABLE up_a(k INT PRIMARY KEY, v INT)");
  Exec(session, "CREATE TABLE up_b(x INT)");
  Exec(session, "CREATE VIEW up_v AS SELECT x FROM up_b");
  Exec(session,
       "CREATE TRIGGER tr_up_v INSTEAD OF INSERT ON up_v BEGIN INSERT INTO up_b VALUES (NEW.x); "
       "END");
  Exec(session,
       "CREATE TRIGGER tr_up_b AFTER INSERT ON up_b BEGIN "
       "INSERT INTO up_a VALUES (NEW.x, 1) ON CONFLICT(k) DO UPDATE SET v = excluded.v + 1; END");
  Exec(
      session,
      "CREATE TRIGGER tr_ins_view AFTER INSERT ON up_a BEGIN INSERT INTO up_v VALUES (NEW.k); END");
  Exec(session, "ALTER TABLE up_b RENAME TO up_b2");
  Exec(session, "INSERT INTO up_b2 VALUES (10)");
  EXPECT_EQ((std::vector<std::string>{"10|1"}), QueryRows(session, "SELECT k, v FROM up_a"));

  // #3: Token-boundary quoting in RENAME TO & RENAME COLUMN.
  Exec(session, "CREATE TABLE\"qt\"(\"a\"INT)");
  Exec(session, "INSERT INTO qt VALUES (7)");
  Exec(session, "CREATE VIEW qv AS SELECT\"a\"FROM\"qt\"WHERE\"a\"=7");
  Exec(session, "CREATE VIEW qv2 AS SELECT a\"al\" FROM qt\"tal\"");
  Exec(session, "ALTER TABLE qt RENAME COLUMN a TO \"b\"");
  Exec(session, "ALTER TABLE qt RENAME TO \"qt2\"");
  EXPECT_EQ((std::vector<std::string>{"7"}), QueryRows(session, "SELECT b FROM qt2"));
  EXPECT_EQ((std::vector<std::string>{"7"}), QueryRows(session, "SELECT b FROM qv"));
  EXPECT_EQ((std::vector<std::string>{"7"}), QueryRows(session, "SELECT al FROM qv2"));

  // #4: DQS view works on RENAME TO, RENAME COLUMN, DROP COLUMN; STORED generated rejects DROP.
  Exec(session, "CREATE TABLE dqs_t(a INT, b INT)");
  Exec(session, "INSERT INTO dqs_t VALUES (1, 2)");
  Exec(session, "CREATE VIEW dqs_v AS SELECT a, \"hello\" AS msg FROM dqs_t");
  Exec(session, "ALTER TABLE dqs_t RENAME TO dqs_t2");
  Exec(session, "ALTER TABLE dqs_t2 RENAME COLUMN a TO a2");
  Exec(session, "ALTER TABLE dqs_t2 DROP COLUMN b");
  EXPECT_EQ((std::vector<std::string>{"1|hello"}), QueryRows(session, "SELECT a2, msg FROM dqs_v"));

  Exec(session, "CREATE TABLE st_dqs(id INT, a INT, s INT AS (\"a\" + 1) STORED)");
  ASSERT_FALSE(TryExec(session, "ALTER TABLE st_dqs DROP COLUMN a").has_value());

  // #5: RenameColumnRewriter edge cases.
  // 5.1 ORDER BY alias precedence.
  Exec(session, "CREATE TABLE ob_t(a INT, x INT)");
  Exec(session, "INSERT INTO ob_t VALUES (1, 20), (2, 10)");
  Exec(session, "CREATE VIEW ob_v AS SELECT x AS a FROM ob_t ORDER BY a");
  Exec(session, "ALTER TABLE ob_t RENAME COLUMN a TO b");
  EXPECT_EQ((std::vector<std::string>{"10", "20"}), QueryRows(session, "SELECT a FROM ob_v"));

  // 5.2 Compound ORDER BY rewrite.
  Exec(session, "CREATE TABLE cmp_o(y INT)");
  Exec(session, "INSERT INTO cmp_o VALUES (5)");
  Exec(session, "CREATE VIEW cmp_v AS SELECT b FROM ob_t UNION SELECT y FROM cmp_o ORDER BY b");
  Exec(session, "ALTER TABLE ob_t RENAME COLUMN b TO c");
  EXPECT_EQ((std::vector<std::string>{"1", "2", "5"}), QueryRows(session, "SELECT c FROM cmp_v"));

  // 5.3 Derived table / CTE with column `a` inside correlated subquery NOT hijacked.
  Exec(session, "CREATE TABLE cor_t(a INT, x INT)");
  Exec(session, "CREATE TABLE cor_o(y INT)");
  Exec(session, "INSERT INTO cor_t VALUES (99, 1)");
  Exec(session, "INSERT INTO cor_o VALUES (7)");
  Exec(session,
       "CREATE VIEW cor_v AS SELECT cor_t.x, (SELECT a FROM (SELECT y AS a FROM cor_o)) AS sub "
       "FROM cor_t");
  Exec(session, "ALTER TABLE cor_t RENAME COLUMN a TO a_new");
  EXPECT_EQ((std::vector<std::string>{"1|7"}), QueryRows(session, "SELECT x, sub FROM cor_v"));

  // 5.4 Non-RECURSIVE WITH CTE shadowing real table.
  Exec(session, "CREATE TABLE cte_t(a INT)");
  Exec(session, "INSERT INTO cte_t VALUES (1)");
  Exec(session,
       "CREATE VIEW cte_v AS WITH cte_t(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM cte_t WHERE n<3) "
       "SELECT n FROM cte_t");
  Exec(session, "ALTER TABLE cte_t RENAME TO cte_t2");
  EXPECT_EQ((std::vector<std::string>{"1", "2", "3"}),
            QueryRows(session, "SELECT n FROM cte_v ORDER BY n"));

  // 5.5 Self-join USING rejected; NATURAL JOIN left-most rewritten.
  Exec(session, "CREATE TABLE sj_t(a INT, v INT)");
  Exec(session, "CREATE VIEW sj_v AS SELECT * FROM sj_t t1 JOIN sj_t t2 USING (a)");
  ASSERT_FALSE(TryExec(session, "ALTER TABLE sj_t RENAME COLUMN a TO a2").has_value());
  Exec(session, "DROP VIEW sj_v");

  Exec(session, "CREATE TABLE nj_l(a INT, lv INT)");
  Exec(session, "CREATE TABLE nj_r(a INT, rv INT)");
  Exec(session, "INSERT INTO nj_l VALUES (1, 10)");
  Exec(session, "INSERT INTO nj_r VALUES (2, 20)");
  Exec(session, "CREATE VIEW nj_v AS SELECT a FROM nj_l NATURAL JOIN nj_r");
  Exec(session, "ALTER TABLE nj_l RENAME COLUMN a TO a_l");
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "SELECT a_l FROM nj_v"));

  // 5.6 Trigger NEW/OLD alias shadowing & UPSERT excluded subquery propagation.
  Exec(session, "CREATE TABLE tr_t(k INT PRIMARY KEY, a INT)");
  Exec(session, "CREATE TABLE tr_o(a INT)");
  Exec(session, "INSERT INTO tr_o VALUES (55)");
  Exec(session, "CREATE TABLE tr_log(v INT)");
  Exec(session,
       "CREATE TRIGGER tr_shadow AFTER INSERT ON tr_t BEGIN "
       "INSERT INTO tr_log SELECT new.a FROM tr_o AS new; END");
  Exec(session, "ALTER TABLE tr_t RENAME COLUMN a TO a2");
  Exec(session, "INSERT INTO tr_t VALUES (1, 99)");
  EXPECT_EQ((std::vector<std::string>{"55"}), QueryRows(session, "SELECT v FROM tr_log"));

  // #6: RenameTableRewriter: self-alias shadowing, table named `new`, mixed join.
  Exec(session, "CREATE TABLE sa_t(a INT)");
  Exec(session, "INSERT INTO sa_t VALUES (1), (2)");
  Exec(session,
       "CREATE VIEW sa_v AS SELECT sa_t.a, (SELECT MAX(sa_t.a) FROM sa_t AS sa_t) AS m FROM sa_t");
  Exec(session, "ALTER TABLE sa_t RENAME TO sa_t2");
  EXPECT_EQ((std::vector<std::string>{"1|2", "2|2"}),
            QueryRows(session, "SELECT a, m FROM sa_v ORDER BY a"));

  Exec(session, "CREATE TABLE new(id INTEGER PRIMARY KEY, a INT)");
  Exec(session, "CREATE TABLE new_log(x INT)");
  Exec(session,
       "CREATE TRIGGER tr_new AFTER INSERT ON new BEGIN "
       "INSERT INTO new_log VALUES (NEW.a); END");
  Exec(session, "ALTER TABLE new RENAME TO new2");
  Exec(session, "INSERT INTO new2 VALUES (1, 77)");
  EXPECT_EQ((std::vector<std::string>{"77"}), QueryRows(session, "SELECT x FROM new_log"));

  Exec(session, "CREATE TABLE mx_t(a INT)");
  Exec(session, "CREATE TABLE mx_o(b INT)");
  Exec(session, "INSERT INTO mx_t VALUES (3)");
  Exec(session, "INSERT INTO mx_o VALUES (4)");
  Exec(session, "CREATE VIEW mx_v AS SELECT mx_t.a, mx_t.b FROM mx_t JOIN mx_o AS mx_t");
  // SQLite 3.54.0 rejects renaming when another source in the same view aliases the same name.
  ASSERT_FALSE(TryExec(session, "ALTER TABLE mx_t RENAME TO mx_t2").has_value());
  EXPECT_EQ((std::vector<std::string>{"3|4"}), QueryRows(session, "SELECT a, b FROM mx_v"));

  // #10: View INSTEAD OF trigger validation (NEW.a reference rejects rename/drop; bare UPDATE OF
  // without NEW.a follows SQLite 3.54.0).
  Exec(session, "CREATE TABLE iv_t(a INT, b INT)");
  Exec(session, "CREATE VIEW iv_v AS SELECT a, b FROM iv_t");
  Exec(session, "CREATE TRIGGER tr_iv INSTEAD OF UPDATE OF a ON iv_v BEGIN SELECT NEW.a; END");
  ASSERT_FALSE(TryExec(session, "ALTER TABLE iv_t DROP COLUMN a").has_value());
  ASSERT_FALSE(TryExec(session, "ALTER TABLE iv_t RENAME COLUMN a TO a2").has_value());

  // #11: sqlite_stat1 untouched on RENAME TO.
  Exec(session, "CREATE TABLE st1_t(x INT)");
  Exec(session, "INSERT INTO st1_t VALUES (1), (2)");
  Exec(session, "ANALYZE st1_t");
  Exec(session, "ALTER TABLE st1_t RENAME TO st1_t2");
  EXPECT_EQ((std::vector<std::string>{"st1_t"}),
            QueryRows(session, "SELECT tbl FROM sqlite_stat1 WHERE tbl LIKE 'st1_t%'"));

  // #12: Cross-connection Prepare() refreshes stale catalog for ALTER TABLE.
  {
    auto conn_a = Must(WriteSession::Open(db.path().string()));
    auto conn_b = Must(WriteSession::Open(db.path().string()));
    Exec(conn_a, "CREATE TABLE cc_t(a INT)");
    // Prime conn_b's catalog snapshot.
    EXPECT_TRUE(QueryRows(conn_b, "SELECT a FROM cc_t").empty());
    // conn_a adds column b; conn_b (stale catalog) must refresh and succeed on RENAME COLUMN b!
    Exec(conn_a, "ALTER TABLE cc_t ADD COLUMN b INT");
    Exec(conn_b, "ALTER TABLE cc_t RENAME COLUMN b TO b2");
    Exec(conn_b, "INSERT INTO cc_t VALUES (1, 2)");
    EXPECT_EQ((std::vector<std::string>{"1|2"}), QueryRows(conn_a, "SELECT a, b2 FROM cc_t"));
  }

  // #14: ADD COLUMN with DEFAULT (CAST(<literal> AS <type>)) on non-empty table.
  Exec(session, "CREATE TABLE cast_t(a INT)");
  Exec(session, "INSERT INTO cast_t VALUES (1)");
  Exec(session, "ALTER TABLE cast_t ADD COLUMN b TEXT DEFAULT (CAST(5 AS TEXT))");
  EXPECT_EQ((std::vector<std::string>{"1|5|text"}),
            QueryRows(session, "SELECT a, b, typeof(b) FROM cast_t"));

  // #15: Legacy single-quoted column terms in UNIQUE('a').
  Exec(session, "CREATE TABLE sq_t(a INT, b INT, UNIQUE('a'))");
  Exec(session, "INSERT INTO sq_t VALUES (1, 2)");
  Exec(session, "ALTER TABLE sq_t RENAME COLUMN a TO a2");
  EXPECT_EQ((std::vector<std::string>{"1|2"}), QueryRows(session, "SELECT a2, b FROM sq_t"));
}

TEST(AlterTable, CommitHookFiresAndCustomFunctionWorksInAddColumnCheck) {
  TempDatabase db{"alter-commit-hook"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Verify ALTER TABLE invokes autocommit commit hooks (via CompletePendingSuccess).
  Exec(session, "CREATE TABLE hook_t(a INT)");
  int commit_calls = 0;
  auto hook = [](void* ud) -> int {
    ++(*static_cast<int*>(ud));
    return 0;
  };
  session.SetCommitHook(hook, &commit_calls);
  Exec(session, "ALTER TABLE hook_t ADD COLUMN b INT DEFAULT 7");
  EXPECT_EQ(commit_calls, 1);
  session.SetCommitHook(nullptr, nullptr);

  // Verify ALTER TABLE ADD COLUMN CHECK validation propagates custom scalar functions.
  auto is_pos = [](const ScalarFunctionContext&, std::span<const SqlValue> args,
                   void*) -> Result<SqlValue> {
    if (args.empty() || !args[0].integer_value().has_value()) {
      return SqlValue::Integer(0);
    }
    return SqlValue::Integer(*args[0].integer_value() > 0 ? 1 : 0);
  };
  ASSERT_TRUE(session
                  .RegisterScalarFunction("my_is_pos", FunctionArity::Exact(1),
                                          FunctionDeterminism::Deterministic, is_pos, nullptr)
                  .has_value());
  Exec(session, "CREATE TABLE cf_t(a INT)");
  Exec(session, "INSERT INTO cf_t VALUES (5)");
  Exec(session, "ALTER TABLE cf_t ADD COLUMN c INT DEFAULT 3 CHECK (my_is_pos(c) = 1)");
  EXPECT_EQ((std::vector<std::string>{"5|3"}), QueryRows(session, "SELECT a, c FROM cf_t"));
  EXPECT_FALSE(
      TryExec(session, "ALTER TABLE cf_t ADD COLUMN d INT DEFAULT -1 CHECK (my_is_pos(d) = 1)")
          .has_value());
}

TEST(AlterTable, FastVmKernelsPreserveAddedColumnDefaultsAndRealAndReverseRanges) {
  TempDatabase db{"alter-fast-kernels"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Fast scan aggregate and point lookup kernels must honor ADD COLUMN ... DEFAULT values.
  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, k INT, r REAL)");
  Exec(session, "INSERT INTO t VALUES (1, 10, 1.5), (2, 20, 2.5), (3, 30, 9e999 - 9e999)");
  Exec(session, "CREATE INDEX idx_k ON t(k)");
  Exec(session, "ALTER TABLE t ADD COLUMN d INT DEFAULT 42");

  EXPECT_EQ((std::vector<std::string>{"126|3|42|42"}),
            QueryRows(session, "SELECT SUM(d), COUNT(d), MIN(d), MAX(d) FROM t"));
  EXPECT_EQ((std::vector<std::string>{"42"}), QueryRows(session, "SELECT d FROM t WHERE id = 1"));
  EXPECT_EQ((std::vector<std::string>{"84"}),
            QueryRows(session, "SELECT SUM(d) FROM t WHERE k BETWEEN 10 AND 20"));

  // Bulk index build over an added column with a non-NULL default must index the default value.
  Exec(session, "CREATE INDEX idx_d ON t(d)");
  EXPECT_EQ((std::vector<std::string>{"3"}),
            QueryRows(session, "SELECT COUNT(*) FROM t WHERE d = 42"));

  // Reverse index range aggregates (ASC & DESC indexes + 2-column composite bounds).
  Exec(session, "CREATE TABLE rev(id INTEGER PRIMARY KEY, k INT, k2 INT, v INT)");
  Exec(session,
       "INSERT INTO rev VALUES (1, 10, 1, 1), (2, 20, 2, 2), (3, 20, 5, 4), "
       "(4, 30, 3, 8), (5, 40, 4, 16)");
  Exec(session, "CREATE INDEX idx_rev_k_desc ON rev(k DESC)");
  Exec(session, "CREATE INDEX idx_rev_comp ON rev(k, k2 DESC)");
  EXPECT_EQ((std::vector<std::string>{"30"}),
            QueryRows(session, "SELECT SUM(v) FROM rev WHERE k >= 20 ORDER BY k DESC"));
  EXPECT_EQ((std::vector<std::string>{"24"}),
            QueryRows(session, "SELECT SUM(v) FROM rev WHERE k > 20 ORDER BY k DESC"));
  EXPECT_EQ((std::vector<std::string>{"15"}),
            QueryRows(session, "SELECT SUM(v) FROM rev WHERE k <= 30 ORDER BY k DESC"));
  EXPECT_EQ((std::vector<std::string>{"7"}),
            QueryRows(session, "SELECT SUM(v) FROM rev WHERE k < 30 ORDER BY k DESC"));
  EXPECT_EQ((std::vector<std::string>{"6"}),
            QueryRows(session, "SELECT SUM(v) FROM rev WHERE k = 20 AND k2 >= 2 AND k2 <= 5"));
  EXPECT_EQ((std::vector<std::string>{"2"}),
            QueryRows(session, "SELECT SUM(v) FROM rev WHERE k = 20 AND k2 >= 1 AND k2 < 5"));

  // Join aggregate COUNT(added_col) on NULL-default added column + wide (>60B) fallback row.
  Exec(session, "CREATE TABLE j_outer(id INTEGER PRIMARY KEY, k INT, v INT)");
  Exec(session, "CREATE TABLE j_inner(id INTEGER PRIMARY KEY, k INT, pad TEXT)");
  Exec(session, "CREATE INDEX idx_j_inner_k ON j_inner(k)");
  Exec(session, "INSERT INTO j_outer VALUES (1, 10, 5), (2, 20, 7)");
  Exec(session,
       "INSERT INTO j_inner VALUES (1, 10, 'short'), "
       "(2, 20, '0123456789012345678901234567890123456789012345678901234567890123456789')");
  Exec(session, "ALTER TABLE j_inner ADD COLUMN extra INT");
  EXPECT_EQ((std::vector<std::string>{"2|0|NULL"}),
            QueryRows(session,
                      "SELECT COUNT(*), COUNT(b.extra), SUM(b.extra + a.v) "
                      "FROM j_outer a JOIN j_inner b ON a.k = b.k"));
  Exec(session, "INSERT INTO j_inner VALUES (3, 10, 'x', 9)");
  EXPECT_EQ((std::vector<std::string>{"3|1|14"}),
            QueryRows(session,
                      "SELECT COUNT(*), COUNT(b.extra), SUM(b.extra + a.v) "
                      "FROM j_outer a JOIN j_inner b ON a.k = b.k"));

  // Filtered scan kernel over REAL column including IEEE NaN (canonicalized to SQL NULL).
  EXPECT_EQ((std::vector<std::string>{"2|4"}),
            QueryRows(session, "SELECT COUNT(r), SUM(r) FROM t WHERE k >= 10"));
  EXPECT_EQ((std::vector<std::string>{"real|1.5", "real|2.5", "null|NULL"}),
            QueryRows(session, "SELECT typeof(r), r FROM t ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1"}),
            QueryRows(session, "SELECT COUNT(*) FROM t WHERE r IS NULL AND k >= 10"));
  EXPECT_EQ((std::vector<std::string>{"1"}),
            QueryRows(session, "SELECT COUNT(*) FROM t WHERE r > 2.0 AND k >= 10"));
}

}  // namespace
}  // namespace modern_sqlite
