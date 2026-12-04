#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/diagnostics/storage_inspector.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/session/read_session.hpp"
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
        ("modern-sqlite-drop-ctas-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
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
    if (step == WriteStep::kDone) {
      break;
    }
  }
  const auto finalized = prepared.statement->Finalize();
  if (!finalized.has_value()) {
    throw std::runtime_error(finalized.error().ToString());
  }
}

Status TryExec(WriteSession& session, std::string_view sql) {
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
  return prepared->statement->Finalize();
}

std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::kNull:
      return "NULL";
    case SqlValueType::kInteger: {
      const auto v = value.integer_value();
      return v.has_value() ? std::to_string(*v) : "?";
    }
    case SqlValueType::kReal: {
      const auto v = value.real_value();
      if (!v.has_value()) {
        return "?";
      }
      std::string s = std::to_string(*v);
      while (s.size() > 2U && s.back() == '0' && s[s.size() - 2U] != '.') {
        s.pop_back();
      }
      return s;
    }
    case SqlValueType::kText: {
      const auto v = value.text_value();
      return v.has_value() ? std::string{v->bytes()} : "?";
    }
    case SqlValueType::kBlob: {
      const auto v = value.blob_value();
      return v.has_value() ? ("BLOB(" + std::to_string(v->size()) + ")") : "?";
    }
  }
  return "?";
}

std::vector<std::string> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  std::vector<std::string> rows;
  while (true) {
    const auto step = Must(prepared.statement->Step());
    if (step == WriteStep::kDone) {
      break;
    }
    std::string line;
    const auto vals = prepared.statement->row();
    for (std::size_t i = 0; i < vals.size(); ++i) {
      if (i > 0U) {
        line.push_back('|');
      }
      line.append(FormatValue(vals[i]));
    }
    rows.push_back(std::move(line));
  }
  const auto finalized = prepared.statement->Finalize();
  if (!finalized.has_value()) {
    throw std::runtime_error(finalized.error().ToString());
  }
  return rows;
}

StorageInspectionReport InspectClean(const std::filesystem::path& path) {
  NativeVfs vfs;
  auto report = InspectDatabase(vfs, path.string());
  if (!report.has_value()) {
    throw std::runtime_error(report.error().ToString());
  }
  EXPECT_TRUE(report->ok()) << "storage issues: " << report->issues.size();
  EXPECT_EQ(report->summary.unreferenced_pages, 0U);
  return std::move(*report);
}

TEST(DropTableAndIndex, FreelistReclamationAndPageReuse) {
  TempDatabase db("freelist");
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "CREATE TABLE big(id INTEGER PRIMARY KEY, payload TEXT, k INT UNIQUE, tag TEXT)");
    Exec(session, "CREATE INDEX idx_big_tag ON big(tag)");
    Exec(session, "BEGIN");
    const std::string blob_str(5000U, 'X');  // forces overflow pages on 4096-byte pages
    for (int i = 1; i <= 40; ++i) {
      Exec(session, "INSERT INTO big VALUES (" + std::to_string(i) + ", '" + blob_str + "', " +
                        std::to_string(i * 10) + ", 'tag_" + std::to_string(i) + "')");
    }
    Exec(session, "COMMIT");
  }

  const StorageInspectionReport before_drop = InspectClean(db.path());
  ASSERT_TRUE(before_drop.header.has_value());
  EXPECT_GT(before_drop.header->snapshot_page_count, 40U);
  EXPECT_EQ(before_drop.header->freelist_page_count, 0U);

  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "DROP INDEX idx_big_tag");
  }
  const StorageInspectionReport after_drop_idx = InspectClean(db.path());
  ASSERT_TRUE(after_drop_idx.header.has_value());
  EXPECT_GT(after_drop_idx.header->freelist_page_count, 0U);

  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "DROP TABLE big");
  }
  const StorageInspectionReport after_drop_tbl = InspectClean(db.path());
  ASSERT_TRUE(after_drop_tbl.header.has_value());
  // Every page except page 1 should now be on the freelist!
  EXPECT_EQ(after_drop_tbl.header->freelist_page_count,
            after_drop_tbl.header->snapshot_page_count - 1U);

  // Reallocate a new table and populate it; freelist pages MUST be reused without growing the file.
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "CREATE TABLE reused(id INTEGER PRIMARY KEY, data TEXT)");
    Exec(session, "BEGIN");
    const std::string data(3000U, 'Y');
    for (int i = 1; i <= 20; ++i) {
      Exec(session, "INSERT INTO reused VALUES (" + std::to_string(i) + ", '" + data + "')");
    }
    Exec(session, "COMMIT");
    EXPECT_EQ(QueryRows(session, "SELECT count(*) FROM reused"), (std::vector<std::string>{"20"}));
  }
  const StorageInspectionReport after_reuse = InspectClean(db.path());
  ASSERT_TRUE(after_reuse.header.has_value());
  EXPECT_EQ(after_reuse.header->snapshot_page_count, after_drop_tbl.header->snapshot_page_count);
  EXPECT_LT(after_reuse.header->freelist_page_count, after_drop_tbl.header->freelist_page_count);
}

TEST(DropTableAndIndex, TriggersStatsAutoincrementRollbackAndErrors) {
  TempDatabase db("lifecycle");
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t1(id INTEGER PRIMARY KEY AUTOINCREMENT, a INT UNIQUE, b TEXT)");
  Exec(session, "CREATE TABLE t2(id INTEGER PRIMARY KEY, x INT)");
  Exec(session, "CREATE INDEX idx_t1_b ON t1(b)");
  Exec(session, "CREATE VIEW v1 AS SELECT id, b FROM t1");
  Exec(session, "CREATE TRIGGER tr_t1 AFTER INSERT ON t1 BEGIN SELECT 1; END");
  Exec(session, "INSERT INTO t1(a, b) VALUES (1, 'one'), (2, 'two')");
  Exec(session, "INSERT INTO t2 VALUES (1, 10)");
  Exec(session, "INSERT INTO sqlite_sequence VALUES ('t2', 77)");
  Exec(session, "ANALYZE");

  // Error boundaries.
  EXPECT_FALSE(TryExec(session, "DROP TABLE missing_tbl").has_value());
  EXPECT_TRUE(TryExec(session, "DROP TABLE IF EXISTS missing_tbl").has_value());
  EXPECT_FALSE(TryExec(session, "DROP INDEX missing_idx").has_value());
  EXPECT_TRUE(TryExec(session, "DROP INDEX IF EXISTS missing_idx").has_value());
  EXPECT_FALSE(TryExec(session, "DROP TABLE v1").has_value());
  EXPECT_FALSE(TryExec(session, "DROP TABLE IF EXISTS v1").has_value());
  EXPECT_FALSE(TryExec(session, "DROP TABLE sqlite_sequence").has_value());
  EXPECT_FALSE(TryExec(session, "DROP TABLE sqlite_schema").has_value());
  EXPECT_FALSE(TryExec(session, "DROP INDEX sqlite_autoindex_t1_1").has_value());
  EXPECT_FALSE(TryExec(session, "DROP INDEX IF EXISTS sqlite_autoindex_t1_1").has_value());

  // Rollback and savepoint rollback restore dropped tables and indexes.
  Exec(session, "BEGIN");
  Exec(session, "SAVEPOINT sp1");
  Exec(session, "DROP INDEX idx_t1_b");
  Exec(session, "DROP TABLE t1");
  EXPECT_FALSE(TryExec(session, "SELECT * FROM t1").has_value());
  Exec(session, "ROLLBACK TO sp1");
  Exec(session, "RELEASE sp1");
  Exec(session, "COMMIT");
  EXPECT_EQ(QueryRows(session, "SELECT id, b FROM t1 ORDER BY id"),
            (std::vector<std::string>{"1|one", "2|two"}));
  EXPECT_EQ(QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='idx_t1_b'"),
            (std::vector<std::string>{"idx_t1_b"}));

  // DROP INDEX removes only that index and its sqlite_stat1 row.
  Exec(session, "DROP INDEX idx_t1_b");
  EXPECT_TRUE(QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='idx_t1_b'").empty());
  EXPECT_TRUE(QueryRows(session, "SELECT idx FROM sqlite_stat1 WHERE idx='idx_t1_b'").empty());

  // DROP TABLE removes table, autoindex, dependent triggers, sqlite_stat1, and sqlite_sequence
  // (only for AUTOINCREMENT tables).
  Exec(session, "DROP TABLE t1");
  EXPECT_TRUE(QueryRows(session, "SELECT name FROM sqlite_schema WHERE tbl_name='t1'").empty());
  EXPECT_TRUE(QueryRows(session, "SELECT tbl FROM sqlite_stat1 WHERE tbl='t1'").empty());
  EXPECT_EQ(QueryRows(session, "SELECT name, seq FROM sqlite_sequence ORDER BY name"),
            (std::vector<std::string>{"t2|77"}));

  // Non-AUTOINCREMENT t2 leaves manual sqlite_sequence entry untouched.
  Exec(session, "DROP TABLE t2");
  EXPECT_EQ(QueryRows(session, "SELECT name, seq FROM sqlite_sequence ORDER BY name"),
            (std::vector<std::string>{"t2|77"}));

  // sqlite_stat1 itself MAY be dropped.
  Exec(session, "DROP TABLE sqlite_stat1");
  EXPECT_TRUE(
      QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='sqlite_stat1'").empty());

  // Open cursor on same connection prevents DROP TABLE with kBusy without corrupting DB.
  Exec(session, "CREATE TABLE locked_t(id INT)");
  Exec(session, "INSERT INTO locked_t VALUES (1), (2)");
  {
    auto open_stmt = Must(session.Prepare(Utf8View{"SELECT id FROM locked_t"}));
    ASSERT_EQ(Must(open_stmt.statement->Step()), WriteStep::kRow);
    const auto drop_res = TryExec(session, "DROP TABLE locked_t");
    ASSERT_FALSE(drop_res.has_value());
    EXPECT_EQ(drop_res.error().code(), ErrorCode::kBusy);
    EXPECT_TRUE(open_stmt.statement->Finalize().has_value());
  }
  Exec(session, "DROP TABLE locked_t");
  static_cast<void>(InspectClean(db.path()));
}

TEST(DropTableAndIndex, ForeignKeysEnforcementAndDeferredCounters) {
  TempDatabase db("fk");
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "CREATE TABLE log(msg TEXT)");
  Exec(session, "CREATE TABLE p_res(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE c_res(id INT, pid INT REFERENCES p_res(id) ON DELETE RESTRICT)");
  Exec(session, "INSERT INTO p_res VALUES (1), (2)");
  Exec(session, "INSERT INTO c_res VALUES (10, 1)");

  // RESTRICT blocks DROP TABLE and leaves table intact.
  const auto res_err = TryExec(session, "DROP TABLE p_res");
  ASSERT_FALSE(res_err.has_value());
  EXPECT_EQ(res_err.error().code(), ErrorCode::kConstraint);
  EXPECT_EQ(QueryRows(session, "SELECT id FROM p_res ORDER BY id"),
            (std::vector<std::string>{"1", "2"}));

  // CASCADE deletes child rows, fires child triggers, suppresses parent triggers, updates
  // changes() to deleted parent row count (3), and preserves last_insert_rowid() (200).
  Exec(session, "CREATE TABLE p_cas(id INTEGER PRIMARY KEY)");
  Exec(
      session,
      "CREATE TABLE c_cas(id INTEGER PRIMARY KEY, pid INT REFERENCES p_cas(id) ON DELETE CASCADE)");
  Exec(session,
       "CREATE TRIGGER tr_p_del BEFORE DELETE ON p_cas BEGIN INSERT INTO log VALUES('p:'||OLD.id); "
       "END");
  Exec(session,
       "CREATE TRIGGER tr_c_del AFTER DELETE ON c_cas BEGIN INSERT INTO log VALUES('c:'||OLD.id); "
       "END");
  Exec(session, "INSERT INTO p_cas VALUES (1), (2), (3)");
  Exec(session, "INSERT INTO c_cas VALUES (100, 1), (200, 2)");
  EXPECT_EQ(session.changes(), 2U);
  EXPECT_EQ(session.last_insert_rowid(), 200);
  Exec(session, "DROP TABLE p_cas");
  EXPECT_EQ(session.changes(), 3U);
  EXPECT_EQ(session.last_insert_rowid(), 200);
  EXPECT_EQ(QueryRows(session, "SELECT msg FROM log ORDER BY rowid"),
            (std::vector<std::string>{"c:100", "c:200"}));
  EXPECT_TRUE(QueryRows(session, "SELECT * FROM c_cas").empty());

  // SET NULL & SET DEFAULT on DROP TABLE.
  Exec(session, "CREATE TABLE p_sn(id INTEGER PRIMARY KEY)");
  Exec(session,
       "CREATE TABLE c_sn(id INT, pid INT DEFAULT 0 REFERENCES p_sn(id) ON DELETE SET NULL)");
  Exec(session, "INSERT INTO p_sn VALUES (5)");
  Exec(session, "INSERT INTO c_sn VALUES (1, 5)");
  Exec(session, "DROP TABLE p_sn");
  EXPECT_EQ(QueryRows(session, "SELECT id, pid FROM c_sn"), (std::vector<std::string>{"1|NULL"}));

  // Deferred FK violation inside transaction vs autocommit.
  Exec(session, "BEGIN");
  Exec(session, "PRAGMA defer_foreign_keys = ON");
  Exec(session, "DROP TABLE p_res");
  EXPECT_FALSE(TryExec(session, "COMMIT").has_value());
  Exec(session, "ROLLBACK");
  EXPECT_EQ(QueryRows(session, "SELECT id FROM p_res ORDER BY id"),
            (std::vector<std::string>{"1", "2"}));

  // Dropping a child table clears its pending deferred FK violations so COMMIT succeeds!
  Exec(session, "CREATE TABLE def_p(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE def_c(pid INT REFERENCES def_p(id) DEFERRABLE INITIALLY DEFERRED)");
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO def_c VALUES (999)");
  Exec(session, "DROP TABLE def_c");
  Exec(session, "COMMIT");

  // Autocommit DROP TABLE with DEFERRABLE INITIALLY DEFERRED child violation fails immediately.
  Exec(session, "CREATE TABLE def_p2(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE def_c2(pid INT REFERENCES def_p2(id) DEFERRABLE INITIALLY DEFERRED)");
  Exec(session, "INSERT INTO def_p2 VALUES (1)");
  Exec(session, "INSERT INTO def_c2 VALUES (1)");
  EXPECT_FALSE(TryExec(session, "DROP TABLE def_p2").has_value());
  EXPECT_EQ(QueryRows(session, "SELECT id FROM def_p2"), (std::vector<std::string>{"1"}));

  // Broken/mismatched child FK is ignored during DROP TABLE (SQLite parity).
  Exec(session, "CREATE TABLE bad_p(id INT)");
  Exec(session, "CREATE TABLE bad_c(pid INT REFERENCES bad_p(id))");
  Exec(session, "INSERT INTO bad_p VALUES (1)");
  Exec(session, "DROP TABLE bad_p");
}

TEST(CreateTableAsSelect, AffinitiesNamingParametersAtomicityAndWal) {
  TempDatabase db("ctas");
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session,
         "CREATE TABLE src(a INT, b VARCHAR(20), c REAL, d NUMERIC, e BLOB, f, "
         "g INTEGER PRIMARY KEY, v INT GENERATED ALWAYS AS (a * 2) VIRTUAL)");
    Exec(session,
         "INSERT INTO src(a, b, c, d, e, f, g) VALUES (1, 'hi', 2.5, '3', X'AA', 'raw', 7)");

    // Basic CTAS, expressions, true/false fallback, duplicates, rowid, COLLATE, CAST, compounds.
    Exec(session, "CREATE TABLE c1 AS SELECT 1, 'abc', 3.5, X'0102', NULL, true, false");
    Exec(session, "CREATE TABLE c2 AS SELECT a, b, c, d, e, f, g, rowid, v FROM src");
    Exec(session, "CREATE TABLE c3 AS SELECT a, a, a FROM src");
    Exec(session,
         "CREATE TABLE c4 AS SELECT CAST('42' AS INT) AS x, CAST(123 AS TEXT) AS y, "
         "CAST('3.5' AS REAL) AS z, CAST('99' AS NUMERIC) AS w");
    Exec(session, "CREATE TABLE c5 AS SELECT a FROM src UNION ALL SELECT b FROM src");
    Exec(session, "CREATE TABLE c6 AS SELECT CAST('42' AS INT) AS x UNION ALL SELECT 50");
    Exec(session, "CREATE TABLE c7 AS VALUES (1, 'x'), (2, 'y')");
    Exec(session, "CREATE TABLE c8 AS WITH cte(k, v) AS (SELECT 10, 'ten') SELECT * FROM cte");
    Exec(session, "CREATE TABLE c9 AS SELECT a COLLATE NOCASE, a + 1 FROM src");

    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='c3'"),
              (std::vector<std::string>{"CREATE TABLE c3(a INT,\"a:1\" INT,\"a:2\" INT)"}));
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='c4'"),
              (std::vector<std::string>{"CREATE TABLE c4(x INT,y TEXT,z REAL,w NUM)"}));
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='c5'"),
              (std::vector<std::string>{"CREATE TABLE c5(a)"}));
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='c6'"),
              (std::vector<std::string>{"CREATE TABLE c6(x NUM)"}));
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='c7'"),
              (std::vector<std::string>{"CREATE TABLE c7(column1,column2)"}));
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='c9'"),
              (std::vector<std::string>{"CREATE TABLE c9(a INT,\"a + 1\")"}));
    EXPECT_EQ(QueryRows(session, "SELECT typeof(x), typeof(y), typeof(z), typeof(w) FROM c4"),
              (std::vector<std::string>{"integer|text|real|integer"}));
    EXPECT_EQ(QueryRows(session, "SELECT a, \"g:1\", v FROM c2"),
              (std::vector<std::string>{"1|7|2"}));
    EXPECT_EQ(QueryRows(session, "SELECT * FROM c8"), (std::vector<std::string>{"10|ten"}));

    // Bound parameters in CTAS + zero result columns + preserved changes()/last_insert_rowid().
    const auto prev_changes = session.changes();
    const auto prev_lid = session.last_insert_rowid();
    {
      auto prep =
          Must(session.Prepare(Utf8View{"CREATE TABLE c_param AS SELECT ?1 AS p1, :v AS p2"}));
      ASSERT_TRUE(prep.statement.has_value());
      EXPECT_TRUE(prep.statement->result_columns().empty());
      EXPECT_EQ(prep.statement->parameter_count(), 2U);
      EXPECT_EQ(prep.statement->parameter_index(":v"), 2U);
      ASSERT_TRUE(prep.statement->Bind(1U, SqlValue::Integer(77)).has_value());
      ASSERT_TRUE(prep.statement->Bind(2U, SqlValue::Text("hello")).has_value());
      EXPECT_EQ(Must(prep.statement->Step()), WriteStep::kDone);
      EXPECT_TRUE(prep.statement->row().empty());
      ASSERT_TRUE(prep.statement->Finalize().has_value());
    }
    EXPECT_EQ(session.changes(), prev_changes);
    EXPECT_EQ(session.last_insert_rowid(), prev_lid);
    EXPECT_EQ(QueryRows(session, "SELECT p1, p2 FROM c_param"),
              (std::vector<std::string>{"77|hello"}));

    // IF NOT EXISTS short-circuit even with nonexistent source table, vs index collision error.
    EXPECT_TRUE(TryExec(session, "CREATE TABLE IF NOT EXISTS c1 AS SELECT * FROM does_not_exist")
                    .has_value());
    Exec(session, "CREATE INDEX idx_c1 ON c1(column6)");
    EXPECT_FALSE(TryExec(session, "CREATE TABLE IF NOT EXISTS idx_c1 AS SELECT 1").has_value());

    // Mid-query runtime error (abs(INT64_MIN) overflow) atomically rolls back CTAS.
    Exec(session, "CREATE TABLE bad_nums(n INT)");
    Exec(session, "INSERT INTO bad_nums VALUES (1), (-9223372036854775808)");
    EXPECT_FALSE(
        TryExec(session, "CREATE TABLE should_rollback AS SELECT abs(n) AS a FROM bad_nums")
            .has_value());
    EXPECT_TRUE(
        QueryRows(session, "SELECT name FROM sqlite_schema WHERE name='should_rollback'").empty());

    // CTAS reading sqlite_schema after DROP TABLE (non-empty freelist!).
    Exec(session, "DROP TABLE c8");
    Exec(session, "CREATE TABLE snap AS SELECT type, name FROM sqlite_schema ORDER BY rowid");
    EXPECT_GT(QueryRows(session, "SELECT * FROM snap").size(), 5U);

    // WAL mode + DROP + CTAS + reopen persistence.
    ASSERT_TRUE(session.SetWalMode(true).has_value());
    Exec(session, "CREATE TABLE wal_ctas AS SELECT a, b FROM src");
    Exec(session, "DROP TABLE c7");
  }
  {
    auto reopened = Must(WriteSession::Open(db.path().string()));
    EXPECT_EQ(QueryRows(reopened, "SELECT a, b FROM wal_ctas"), (std::vector<std::string>{"1|hi"}));
    EXPECT_FALSE(TryExec(reopened, "SELECT * FROM c7").has_value());
  }
  static_cast<void>(InspectClean(db.path()));
}

TEST(DropTableAndIndex, AdversarialReviewRegressions) {
  // C1: Recycled schema_cookie must recompile stale prepared DROP TABLE / DROP INDEX / CTAS
  // instead of corrupting another table's root page or running as a stale no-op.
  {
    TempDatabase db("c1_recycle");
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "CREATE TABLE dummy(x INT)");
    Exec(session, "BEGIN");
    Exec(session, "CREATE TABLE t1(a INT)");
    auto stale_drop = Must(session.Prepare(Utf8View{"DROP TABLE t1"}));
    Exec(session, "ROLLBACK");
    Exec(session, "CREATE TABLE t2(b INT)");
    Exec(session, "INSERT INTO t2 VALUES (42)");
    // Populate catalog so catalog_initialized=true with recycled schema_cookie == 2!
    EXPECT_EQ(QueryRows(session, "SELECT b FROM t2"), (std::vector<std::string>{"42"}));
    const auto step = stale_drop.statement->Step();
    ASSERT_FALSE(step.has_value());
    EXPECT_EQ(step.error().code(), ErrorCode::kGeneric);
    EXPECT_FALSE(stale_drop.statement->Finalize().has_value());
    // t2 MUST remain completely intact!
    EXPECT_EQ(QueryRows(session, "SELECT b FROM t2"), (std::vector<std::string>{"42"}));
    static_cast<void>(InspectClean(db.path()));
  }

  // C1b: Rollback back to 0-page DB (header == nullptr) must recompile stale DROP TABLE cleanly.
  {
    TempDatabase db("c1_zero_page");
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "BEGIN");
    Exec(session, "CREATE TABLE t(a INT)");
    auto stale_drop = Must(session.Prepare(Utf8View{"DROP TABLE t"}));
    Exec(session, "ROLLBACK");
    EXPECT_EQ(QueryRows(session, "SELECT 1"), (std::vector<std::string>{"1"}));
    const auto step = stale_drop.statement->Step();
    ASSERT_FALSE(step.has_value());
    EXPECT_EQ(step.error().code(), ErrorCode::kGeneric);
    EXPECT_FALSE(stale_drop.statement->Finalize().has_value());
  }

  // C3 & H7: DROP TABLE IF EXISTS sqlite_schema/sqlite_master errors; DROP INDEX autoindex
  // returns kGeneric (not kMisuse).
  {
    TempDatabase db("c3_h7");
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "CREATE TABLE u(a INT UNIQUE)");
    EXPECT_FALSE(TryExec(session, "DROP TABLE IF EXISTS sqlite_schema").has_value());
    EXPECT_FALSE(TryExec(session, "DROP TABLE IF EXISTS sqlite_master").has_value());
    EXPECT_FALSE(TryExec(session, "DROP TABLE IF EXISTS SQLITE_SCHEMA").has_value());
    const auto auto_err = TryExec(session, "DROP INDEX sqlite_autoindex_u_1");
    ASSERT_FALSE(auto_err.has_value());
    EXPECT_EQ(auto_err.error().code(), ErrorCode::kGeneric);
  }

  // C4 & H6: Dropping parent then child clears deferred FK violations; second broken FK after
  // cascading first FK does not abort DROP TABLE.
  {
    TempDatabase db("c4_h6");
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "PRAGMA foreign_keys = ON");
    Exec(session, "CREATE TABLE p(id INTEGER PRIMARY KEY)");
    Exec(session, "CREATE TABLE c(pid INT REFERENCES p(id) DEFERRABLE INITIALLY DEFERRED)");
    Exec(session, "INSERT INTO p VALUES (1)");
    Exec(session, "INSERT INTO c VALUES (1)");
    Exec(session, "BEGIN");
    Exec(session, "DROP TABLE p");
    Exec(session, "DROP TABLE c");
    Exec(session, "COMMIT");

    Exec(session, "CREATE TABLE p2(id INTEGER PRIMARY KEY, nonuniq INT)");
    Exec(session, "CREATE TABLE c2_ok(pid INT REFERENCES p2(id) ON DELETE CASCADE)");
    Exec(session, "CREATE TABLE c2_bad(pid INT REFERENCES p2(nonuniq))");
    Exec(session, "INSERT INTO p2 VALUES (1, 10)");
    Exec(session, "INSERT INTO c2_ok VALUES (1)");
    Exec(session, "DROP TABLE p2");
    EXPECT_TRUE(QueryRows(session, "SELECT * FROM c2_ok").empty());
  }

  // H1: Prepared CREATE TABLE IF NOT EXISTS ... AS SELECT ?1 preserves parameters & bindings
  // across no_op <-> non-no_op Recompile transitions!
  {
    TempDatabase db("h1_ctas_params");
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "CREATE TABLE existing(x INT)");
    auto prep =
        Must(session.Prepare(Utf8View{"CREATE TABLE IF NOT EXISTS existing AS SELECT ?1 AS v"}));
    ASSERT_TRUE(prep.statement.has_value());
    EXPECT_EQ(prep.statement->parameter_count(), 1U);
    ASSERT_TRUE(prep.statement->Bind(1U, SqlValue::Integer(99)).has_value());
    EXPECT_EQ(Must(prep.statement->Step()), WriteStep::kDone);
    ASSERT_TRUE(prep.statement->Reset().has_value());

    // Now drop `existing` and re-step: must transition no_op -> non-no_op keeping bound value 99!
    Exec(session, "DROP TABLE existing");
    EXPECT_EQ(Must(prep.statement->Step()), WriteStep::kDone);
    ASSERT_TRUE(prep.statement->Reset().has_value());
    EXPECT_EQ(QueryRows(session, "SELECT v FROM existing"), (std::vector<std::string>{"99"}));

    // Re-step again while `existing` exists: transitions non-no_op -> no_op and Bind() still works!
    ASSERT_TRUE(prep.statement->Bind(1U, SqlValue::Integer(123)).has_value());
    EXPECT_EQ(Must(prep.statement->Step()), WriteStep::kDone);
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }

  // C2, H2, H3, H4, H5: Scalar subquery affinity, EXISTS, multi-row VALUES, FLEXNUM, likely(),
  // AS "", parenthesized expressions, and explicit alias matching span text!
  {
    TempDatabase db("ctas_parity");
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "CREATE TABLE src(a INT, b TEXT, vg INT GENERATED ALWAYS AS (a * 2) VIRTUAL)");
    Exec(session, "INSERT INTO src(a, b) VALUES (1, 'hi')");

    // C2: 1 and 2 scalar subqueries, compound scalar subquery (rightmost), and EXISTS.
    Exec(session, "CREATE TABLE t_sub1 AS SELECT (SELECT a FROM src) AS x");
    Exec(session,
         "CREATE TABLE t_sub2 AS SELECT (SELECT a FROM src) AS x, (SELECT b FROM src) AS y");
    Exec(session, "CREATE TABLE t_exists AS SELECT EXISTS(SELECT a FROM src) AS ex");
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_sub1'"),
              (std::vector<std::string>{"CREATE TABLE t_sub1(x INT)"}));
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_sub2'"),
              (std::vector<std::string>{"CREATE TABLE t_sub2(x INT,y TEXT)"}));
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_exists'"),
              (std::vector<std::string>{"CREATE TABLE t_exists(ex)"}));

    // H2: Multi-row VALUES affinity (matching SQLite coroutine vs UNION ALL fallback).
    Exec(session, "CREATE TABLE t_v1 AS VALUES (CAST('42' AS INT)), ('abc')");
    Exec(session, "CREATE TABLE t_v2 AS VALUES (CAST('42' AS INT)), (50)");
    Exec(session, "CREATE TABLE t_v3 AS VALUES (NULL), (CAST('42' AS INT))");
    Exec(session, "CREATE TABLE t_v4 AS VALUES (NULL), ((SELECT a FROM src))");
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_v1'"),
              (std::vector<std::string>{"CREATE TABLE t_v1(column1)"}));
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_v2'"),
              (std::vector<std::string>{"CREATE TABLE t_v2(column1 NUM)"}));
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_v3'"),
              (std::vector<std::string>{"CREATE TABLE t_v3(column1)"}));
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_v4'"),
              (std::vector<std::string>{"CREATE TABLE t_v4(column1 INT)"}));

    // H3: FLEXNUM preserves 50.0 as REAL while coercing '42' to INT!
    Exec(session, "CREATE TABLE t_flex AS SELECT CAST('42' AS INT) AS x UNION ALL SELECT 50.0");
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_flex'"),
              (std::vector<std::string>{"CREATE TABLE t_flex(x NUM)"}));
    EXPECT_EQ(QueryRows(session, "SELECT typeof(x), x FROM t_flex ORDER BY rowid"),
              (std::vector<std::string>{"integer|42", "real|50.0"}));

    // H4: likely(1) in compound returns 0x07 (BLOB), not 0x01 (INT).
    Exec(session, "CREATE TABLE t_like AS SELECT a FROM src UNION ALL SELECT likely(1)");
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_like'"),
              (std::vector<std::string>{"CREATE TABLE t_like(a)"}));

    // H5: AS "", parenthesized (a COLLATE NOCASE), and explicit alias matching span text!
    Exec(session, "CREATE TABLE t_empty_alias AS SELECT 1 AS \"\"");
    Exec(session,
         "CREATE TABLE t_paren AS SELECT (a COLLATE NOCASE), (src.vg), "
         "a COLLATE NOCASE AS \"a COLLATE NOCASE\" FROM src");
    EXPECT_EQ(QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_empty_alias'"),
              (std::vector<std::string>{"CREATE TABLE t_empty_alias(\"\")"}));
    EXPECT_EQ(
        QueryRows(session, "SELECT sql FROM sqlite_schema WHERE name='t_paren'"),
        (std::vector<std::string>{"CREATE TABLE t_paren(a INT,vg INT,\"a COLLATE NOCASE\" INT)"}));
  }

  // M2 & M3: No-op DROP IF EXISTS does not acquire a write lock against a concurrent SHARED reader!
  {
    TempDatabase db("m3_noop_lock");
    auto s1 = Must(WriteSession::Open(db.path().string()));
    Exec(s1, "CREATE TABLE keep(id INT)");
    Exec(s1, "INSERT INTO keep VALUES (1)");

    auto reader = Must(ReadSession::Open(db.path().string()));
    auto read_stmt = Must(reader.Prepare(Utf8View{"SELECT id FROM keep"}));
    ASSERT_EQ(Must(read_stmt.statement->Step()), ReadStep::kRow);

    // While reader holds SHARED lock, no-op DROP IF EXISTS and CTAS IF NOT EXISTS must succeed!
    EXPECT_TRUE(TryExec(s1, "DROP TABLE IF EXISTS nonexistent_tbl").has_value());
    EXPECT_TRUE(TryExec(s1, "DROP INDEX IF EXISTS nonexistent_idx").has_value());
    EXPECT_TRUE(TryExec(s1, "CREATE TABLE IF NOT EXISTS keep AS SELECT 1").has_value());

    ASSERT_TRUE(read_stmt.statement->Finalize().has_value());
  }
}

}  // namespace
}  // namespace modern_sqlite
