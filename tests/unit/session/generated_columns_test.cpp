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
        ("modern-sqlite-gencol-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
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
  return prepared->statement->Finalize();
}

[[nodiscard]] std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::kNull:
      return "NULL";
    case SqlValueType::kInteger:
      return std::to_string(value.integer_value().value_or(0));
    case SqlValueType::kReal: {
      std::array<char, 64> buf{};
      static_cast<void>(
          std::snprintf(buf.data(), buf.size(), "%.6g", value.real_value().value_or(0.0)));
      return std::string{buf.data()};
    }
    case SqlValueType::kText: {
      const auto text = value.text_value();
      return text.has_value() ? std::string{text->bytes()} : std::string{};
    }
    case SqlValueType::kBlob: {
      const auto blob = value.blob_value();
      return "BLOB(" + std::to_string(blob.has_value() ? blob->size_bytes() : 0U) + ")";
    }
  }
  return "?";
}

[[nodiscard]] std::vector<std::string> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  std::vector<std::string> rows;
  if (!prepared.statement.has_value()) {
    return rows;
  }
  while (true) {
    auto step = Must(prepared.statement->Step());
    if (step == WriteStep::kDone) {
      break;
    }
    std::string line;
    const auto row = prepared.statement->row();
    for (std::size_t i = 0; i < row.size(); ++i) {
      if (i > 0U) {
        line.push_back('|');
      }
      line.append(FormatValue(row[i]));
    }
    rows.push_back(std::move(line));
  }
  const auto fin = prepared.statement->Finalize();
  if (!fin.has_value()) {
    throw std::runtime_error(fin.error().ToString());
  }
  return rows;
}

TEST(GeneratedColumns, VirtualAndStoredCrudDependenciesAndValidation) {
  TempDatabase db{"crud"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Validation errors at CREATE TABLE time.
  ASSERT_FALSE(TryExec(session, "CREATE TABLE bad1(g INT GENERATED ALWAYS AS (1))").has_value());
  ASSERT_FALSE(
      TryExec(session, "CREATE TABLE bad2(a INT, g INT AS (a+1) PRIMARY KEY)").has_value());
  ASSERT_FALSE(
      TryExec(session, "CREATE TABLE bad3(a INT, g INT AS (a+1), PRIMARY KEY(a, g))").has_value());
  ASSERT_FALSE(TryExec(session, "CREATE TABLE bad4(a INT, g INT DEFAULT 5 AS (a+1))").has_value());
  ASSERT_FALSE(TryExec(session, "CREATE TABLE bad5(a INT, g INT AS (a+1) DEFAULT 5)").has_value());
  ASSERT_FALSE(TryExec(session, "CREATE TABLE bad6(a INT, g INT AS (random()))").has_value());
  ASSERT_FALSE(
      TryExec(session, "CREATE TABLE bad7(a INT, g TEXT AS (CURRENT_TIMESTAMP))").has_value());
  ASSERT_FALSE(TryExec(session, "CREATE TABLE bad8(a INT, g INT AS (rowid + 1))").has_value());
  ASSERT_FALSE(TryExec(session, "CREATE TABLE bad9(a INT, g INT AS (bad9.a + 1))").has_value());
  ASSERT_FALSE(TryExec(session, "CREATE TABLE bad10(a INT, g INT AS ((SELECT 1)))").has_value());
  ASSERT_FALSE(TryExec(session, "CREATE TABLE bad11(a INT, g INT AS (a + 1) BOGUS)").has_value());

  // Interleaved ordinary, VIRTUAL (default & explicit), and STORED columns + forward dependency.
  Exec(session,
       "CREATE TABLE t("
       "  id INTEGER PRIMARY KEY,"
       "  v_fwd INT GENERATED ALWAYS AS (s_sum + 10),"
       "  a INT DEFAULT 2,"
       "  v_dbl INT AS (a * 2) VIRTUAL,"
       "  b TEXT,"
       "  s_sum INT GENERATED ALWAYS AS (a + v_dbl) STORED,"
       "  v_lbl TEXT AS (b || ':' || s_sum) VIRTUAL"
       ")");

  // Implicit INSERT column list omits generated columns; explicit INSERT/UPDATE rejected.
  Exec(session, "INSERT INTO t VALUES (1, 5, 'hi'), (2, 10, 'ok')");
  Exec(session, "INSERT INTO t(a, b) VALUES (3, 'auto')");
  Exec(session, "INSERT INTO t DEFAULT VALUES");
  ASSERT_FALSE(TryExec(session, "INSERT INTO t(id, a, v_dbl) VALUES (9, 1, 2)").has_value());
  ASSERT_FALSE(TryExec(session, "INSERT INTO t(id, a, s_sum) VALUES (9, 1, 2)").has_value());
  ASSERT_FALSE(TryExec(session, "UPDATE t SET v_dbl = 99 WHERE id = 1").has_value());
  ASSERT_FALSE(TryExec(session, "UPDATE t SET s_sum = 99 WHERE id = 1").has_value());

  EXPECT_EQ((std::vector<std::string>{
                "1|25|5|10|hi|15|hi:15",
                "2|40|10|20|ok|30|ok:30",
                "3|19|3|6|auto|9|auto:9",
                "4|16|2|4|NULL|6|NULL",
            }),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));

  // UPDATE reading generated columns on RHS and WHERE, recomputing STORED + VIRTUAL.
  Exec(session, "UPDATE t SET a = v_dbl + 1, b = 'upd' WHERE v_fwd = 25");
  EXPECT_EQ((std::vector<std::string>{"1|43|11|22|upd|33|upd:33"}),
            QueryRows(session, "SELECT * FROM t WHERE id = 1"));

  // Cycle detection at CREATE TABLE time (direct self-loop and mutual cycle).
  ASSERT_FALSE(TryExec(session, "CREATE TABLE cyc1(a INT, b INT AS (b + 1))").has_value());
  ASSERT_FALSE(
      TryExec(session, "CREATE TABLE cyc2(a INT, b INT AS (c + 1), c INT AS (b + 1))").has_value());
}

TEST(GeneratedColumns, OuterJoinNullRowSemantics) {
  TempDatabase db{"outer_join"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // LEFT JOIN null-row semantics: virtual column using COALESCE must yield NULL on non-match!
  Exec(session, "CREATE TABLE lhs(id INTEGER PRIMARY KEY)");
  Exec(session,
       "CREATE TABLE rhs(id INTEGER PRIMARY KEY, x INT, "
       "  v INT AS (COALESCE(x, 42)) VIRTUAL, s INT AS (COALESCE(x, 77)) STORED)");
  Exec(session, "INSERT INTO lhs VALUES (1), (2)");
  Exec(session, "INSERT INTO rhs(id, x) VALUES (1, NULL)");
  EXPECT_EQ((std::vector<std::string>{"1|42|77", "2|NULL|NULL"}),
            QueryRows(session,
                      "SELECT lhs.id, rhs.v, rhs.s FROM lhs LEFT JOIN rhs ON lhs.id = rhs.id "
                      "ORDER BY lhs.id"));
}

TEST(GeneratedColumns, IndexesAndConstraints) {
  TempDatabase db{"idx_constraints"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Constraints (NOT NULL + ON CONFLICT REPLACE two-pass, CHECK, UNIQUE) + CREATE INDEX on
  // both STORED and VIRTUAL columns (including backfill on existing rows + UPDATE/DELETE).
  Exec(session,
       "CREATE TABLE ci("
       "  id INTEGER PRIMARY KEY,"
       "  a INT NOT NULL ON CONFLICT REPLACE DEFAULT 5,"
       "  g_virt INT AS (a * 10) VIRTUAL NOT NULL CHECK (g_virt >= 0),"
       "  g_stor TEXT AS ('k' || a) STORED UNIQUE"
       ")");
  Exec(session, "INSERT INTO ci(id, a) VALUES (1, NULL), (2, 7)");
  EXPECT_EQ((std::vector<std::string>{"1|5|50|k5", "2|7|70|k7"}),
            QueryRows(session, "SELECT * FROM ci ORDER BY id"));
  ASSERT_FALSE(TryExec(session, "INSERT INTO ci(id, a) VALUES (3, -1)").has_value());
  ASSERT_FALSE(TryExec(session, "INSERT INTO ci(id, a) VALUES (3, 5)").has_value());
  Exec(session, "CREATE UNIQUE INDEX idx_ci_virt ON ci(g_virt)");
  Exec(session, "CREATE INDEX idx_ci_stor ON ci(g_stor)");
  EXPECT_EQ((std::vector<std::string>{"2|70"}),
            QueryRows(session, "SELECT id, g_virt FROM ci WHERE g_virt = 70"));
  EXPECT_EQ((std::vector<std::string>{"1|k5"}),
            QueryRows(session, "SELECT id, g_stor FROM ci WHERE g_stor = 'k5'"));
  Exec(session, "UPDATE ci SET a = 8 WHERE id = 2");
  EXPECT_EQ((std::vector<std::string>{"2|8|80|k8"}),
            QueryRows(session, "SELECT * FROM ci WHERE g_virt = 80"));
  Exec(session, "DELETE FROM ci WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"2|8|80|k8"}),
            QueryRows(session, "SELECT * FROM ci ORDER BY id"));
}

TEST(GeneratedColumns, StrictGeneratedColumns) {
  TempDatabase db{"strict_gencol"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // STRICT table with VIRTUAL & STORED generated columns.
  Exec(session,
       "CREATE TABLE st("
       "  id INTEGER PRIMARY KEY,"
       "  a TEXT,"
       "  v_int INT AS (a) VIRTUAL,"
       "  s_real REAL AS (length(a)) STORED"
       ") STRICT");
  Exec(session, "INSERT INTO st(id, a) VALUES (1, '123')");
  EXPECT_EQ(
      (std::vector<std::string>{"1|123|123|integer|3|real"}),
      QueryRows(session, "SELECT id, a, v_int, typeof(v_int), s_real, typeof(s_real) FROM st"));
  auto strict_err = TryExec(session, "INSERT INTO st(id, a) VALUES (2, 'not_an_int')");
  ASSERT_FALSE(strict_err.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, strict_err.error().code());
}

TEST(GeneratedColumns, TriggersForeignKeysUpsertAndReturning) {
  TempDatabase db{"trig_fk_upsert_ret"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "CREATE TABLE log(msg TEXT)");
  Exec(session,
       "CREATE TABLE t("
       "  id INTEGER PRIMARY KEY,"
       "  a INT,"
       "  v INT AS (a * 2) VIRTUAL,"
       "  s INT AS (a + 1) STORED UNIQUE"
       ")");
  Exec(session,
       "CREATE TRIGGER tr_ins AFTER INSERT ON t BEGIN "
       "INSERT INTO log VALUES ('ins:' || NEW.id || ':' || NEW.v || ':' || NEW.s); END");
  Exec(session,
       "CREATE TRIGGER tr_upd_gen AFTER UPDATE OF v ON t BEGIN "
       "INSERT INTO log VALUES ('should_not_fire'); END");
  Exec(session,
       "CREATE TRIGGER tr_upd_base AFTER UPDATE OF a ON t BEGIN "
       "INSERT INTO log VALUES ('upd:' || OLD.v || '->' || NEW.v || ',' || NEW.s); END");

  // INSERT ... RETURNING and UPSERT (including ON CONFLICT on generated UNIQUE column &
  // excluded.*).
  EXPECT_EQ((std::vector<std::string>{"1|5|10|6", "2|10|20|11"}),
            QueryRows(session, "INSERT INTO t(id, a) VALUES (1, 5), (2, 10) RETURNING *"));
  EXPECT_EQ((std::vector<std::string>{"1|20|40|21"}),
            QueryRows(session,
                      "INSERT INTO t(id, a) VALUES (99, 5) "
                      "ON CONFLICT(s) DO UPDATE SET a = excluded.v + t.v RETURNING id, a, v, s"));
  ASSERT_FALSE(
      TryExec(session, "INSERT INTO t(id, a) VALUES (1, 9) ON CONFLICT(id) DO UPDATE SET v = 5")
          .has_value());

  EXPECT_EQ((std::vector<std::string>{"ins:1:10:6", "ins:2:20:11", "upd:10->40,21"}),
            QueryRows(session, "SELECT msg FROM log"));

  // Foreign key referencing a UNIQUE STORED generated column (including ON UPDATE CASCADE).
  Exec(session,
       "CREATE TABLE child(id INTEGER PRIMARY KEY, ref_s INT REFERENCES t(s) ON UPDATE CASCADE)");
  Exec(session, "INSERT INTO child VALUES (1, 21)");
  ASSERT_FALSE(TryExec(session, "INSERT INTO child VALUES (2, 999)").has_value());
  Exec(session, "UPDATE t SET a = 30 WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|31"}), QueryRows(session, "SELECT id, ref_s FROM child"));
}

TEST(GeneratedColumns, AdversarialReviewRegressions) {
  TempDatabase db{"adv_regressions"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // #1: INSERT OR REPLACE / UPDATE OR REPLACE with VIRTUAL columns (both ordinary UNIQUE after
  // VIRTUAL and UNIQUE directly on VIRTUAL).
  Exec(session, "CREATE TABLE r1(id INTEGER PRIMARY KEY, v INT AS (a * 2) VIRTUAL, a INT UNIQUE)");
  Exec(session, "INSERT INTO r1(id, a) VALUES (1, 10)");
  Exec(session, "INSERT OR REPLACE INTO r1(id, a) VALUES (2, 10)");
  EXPECT_EQ((std::vector<std::string>{"2|20|10"}), QueryRows(session, "SELECT * FROM r1"));

  Exec(session, "CREATE TABLE r2(id INTEGER PRIMARY KEY, a INT, v INT AS (a * 2) VIRTUAL UNIQUE)");
  Exec(session, "INSERT INTO r2(id, a) VALUES (1, 5), (2, 7)");
  Exec(session, "INSERT OR REPLACE INTO r2(id, a) VALUES (3, 5)");
  EXPECT_EQ((std::vector<std::string>{"2|7|14", "3|5|10"}),
            QueryRows(session, "SELECT * FROM r2 ORDER BY id"));
  Exec(session, "UPDATE OR REPLACE r2 SET a = 7 WHERE id = 3");
  EXPECT_EQ((std::vector<std::string>{"3|7|14"}),
            QueryRows(session, "SELECT * FROM r2 ORDER BY id"));

  // #2: REAL column + indexed VIRTUAL column (SnapshotMutationRow & CREATE INDEX backfill).
  Exec(session, "CREATE TABLE rv(a REAL, v TEXT AS (a || '') VIRTUAL)");
  Exec(session, "INSERT INTO rv(a) VALUES (5), (6)");
  Exec(session, "CREATE INDEX idx_rv ON rv(v)");
  EXPECT_EQ((std::vector<std::string>{"5|5.0", "6|6.0"}),
            QueryRows(session, "SELECT a, v FROM rv ORDER BY a"));
  Exec(session, "UPDATE rv SET a = 8 WHERE a = 5");
  Exec(session, "DELETE FROM rv WHERE a = 6");
  EXPECT_EQ((std::vector<std::string>{"8|8.0"}), QueryRows(session, "SELECT a, v FROM rv"));

  // #3: PRAGMA foreign_key_check with VIRTUAL column before FK column AND VIRTUAL FK column.
  Exec(session, "PRAGMA foreign_keys = OFF");
  Exec(session, "CREATE TABLE fkp(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TABLE fkc(v INT AS (a * 2) VIRTUAL, a INT, pid INT REFERENCES fkp(id))");
  Exec(session, "INSERT INTO fkc(a, pid) VALUES (5, 999)");
  EXPECT_EQ((std::vector<std::string>{"fkc|1|fkp|0"}),
            QueryRows(session, "PRAGMA foreign_key_check(fkc)"));

  // #4: FULL OUTER JOIN & RIGHT JOIN USING (v) with SELECT * on VIRTUAL columns.
  Exec(session, "CREATE TABLE j1(a INT, v INT AS (a * 2) VIRTUAL)");
  Exec(session, "CREATE TABLE j2(b INT, v INT AS (b * 2) VIRTUAL)");
  Exec(session, "INSERT INTO j1 VALUES (1), (2)");
  Exec(session, "INSERT INTO j2 VALUES (2), (3)");
  EXPECT_EQ((std::vector<std::string>{"1|2|NULL", "2|4|2", "NULL|6|3"}),
            QueryRows(session, "SELECT * FROM j1 FULL OUTER JOIN j2 USING (v) ORDER BY v"));
  EXPECT_EQ((std::vector<std::string>{"2|4|2", "NULL|6|3"}),
            QueryRows(session, "SELECT * FROM j1 RIGHT JOIN j2 USING (v) ORDER BY v"));

  // #5: Empty-table global aggregate OP_IfNullRow & empty STRICT table no constant hoisting.
  Exec(session,
       "CREATE TABLE emp(a INT, v1 INT AS (42) VIRTUAL, v2 INT AS (COALESCE(a, 99)) VIRTUAL)");
  EXPECT_EQ((std::vector<std::string>{"NULL|NULL|0"}),
            QueryRows(session, "SELECT v1, v2, COUNT(*) FROM emp"));
  Exec(session, "CREATE TABLE est(a INT, v INT AS ('not_an_int') VIRTUAL) STRICT");
  EXPECT_TRUE(QueryRows(session, "SELECT * FROM est WHERE v = 1").empty());

  // #6: true / false / IS TRUE boolean literals in generated columns.
  Exec(session,
       "CREATE TABLE bl(a INT, g1 INT AS (true) VIRTUAL, g2 INT AS (a IS TRUE) STORED, "
       "g3 INT AS (a = false) VIRTUAL)");
  Exec(session, "INSERT INTO bl(a) VALUES (0), (1)");
  EXPECT_EQ((std::vector<std::string>{"0|1|0|1", "1|1|1|0"}),
            QueryRows(session, "SELECT a, g1, g2, g3 FROM bl ORDER BY a"));

  // #7: BEFORE INSERT sees NEW.id = -1 -> NEW.g = -10; STRICT + RETURNING with omitted IPK and
  // NOT NULL ON CONFLICT REPLACE succeed cleanly.
  Exec(session, "CREATE TABLE bi_t(id INTEGER PRIMARY KEY, g INT AS (id * 10) STORED)");
  Exec(session, "CREATE TABLE bi_log(x INT, y INT)");
  Exec(session,
       "CREATE TRIGGER bi_tr BEFORE INSERT ON bi_t BEGIN "
       "INSERT INTO bi_log VALUES (NEW.id, NEW.g); END");
  Exec(session, "INSERT INTO bi_t DEFAULT VALUES");
  EXPECT_EQ((std::vector<std::string>{"-1|-10"}), QueryRows(session, "SELECT x, y FROM bi_log"));
  EXPECT_EQ((std::vector<std::string>{"1|10"}), QueryRows(session, "SELECT id, g FROM bi_t"));

  Exec(session,
       "CREATE TABLE st1(id INTEGER PRIMARY KEY, "
       "  g TEXT AS (CASE WHEN id IS NULL THEN 123 ELSE 'id=' || id END) STORED) STRICT");
  EXPECT_EQ((std::vector<std::string>{"1|id=1"}),
            QueryRows(session, "INSERT INTO st1 DEFAULT VALUES RETURNING id, g"));

  Exec(session,
       "CREATE TABLE st2(a TEXT NOT NULL ON CONFLICT REPLACE DEFAULT '123', "
       "  v INT AS (COALESCE(a, 'bad')) VIRTUAL) STRICT");
  ASSERT_FALSE(TryExec(session, "INSERT INTO st2(a) VALUES (NULL) RETURNING a, v").has_value());

  Exec(session,
       "CREATE TABLE st3(a TEXT NOT NULL ON CONFLICT REPLACE DEFAULT '123', "
       "  v INT AS (a) VIRTUAL) STRICT");
  EXPECT_EQ((std::vector<std::string>{"123|123"}),
            QueryRows(session, "INSERT INTO st3(a) VALUES (NULL) RETURNING a, v"));

  // #8: DQS=3 parity in generated column expressions.
  Exec(session, "CREATE TABLE dqs(a INT, g TEXT AS (a || \"suffix\"))");
  Exec(session, "INSERT INTO dqs(a) VALUES (7)");
  EXPECT_EQ((std::vector<std::string>{"7|7suffix"}), QueryRows(session, "SELECT a, g FROM dqs"));

  // #9: Diamond DAG virtual column expansion bounded cleanly without OOM/hang.
  std::string dag_sql = "CREATE TABLE dag(v0 INT";
  for (int i = 1; i <= 20; ++i) {
    dag_sql += ", v" + std::to_string(i) + " INT AS (v" + std::to_string(i - 1) + " + v" +
               std::to_string(i - 1) + ") VIRTUAL";
  }
  dag_sql += ")";
  Exec(session, dag_sql);
  ASSERT_FALSE(TryExec(session, "SELECT v20 FROM dag").has_value());

  // Correlated subquery & window function on VIRTUAL columns.
  Exec(session, "CREATE TABLE wv(id INTEGER PRIMARY KEY, a INT, v INT AS (a * 3) VIRTUAL)");
  Exec(session, "INSERT INTO wv(id, a) VALUES (1, 2), (2, 5), (3, 4)");
  EXPECT_EQ((std::vector<std::string>{"1|6|6", "2|15|21", "3|12|33"}),
            QueryRows(session, "SELECT id, v, SUM(v) OVER (ORDER BY id) FROM wv ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|6|6", "2|15|15", "3|12|12"}),
            QueryRows(session, "SELECT id, v, (SELECT wv.v) FROM wv ORDER BY id"));
}

}  // namespace
}  // namespace modern_sqlite
