#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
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
        ("modern-sqlite-upd-from-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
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
  [[nodiscard]] const std::filesystem::path& dir() const noexcept { return dir_; }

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
    if (*step == WriteStep::Done) {
      break;
    }
  }
  ASSERT_TRUE(prepared.statement->Finalize().has_value());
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
      if (const Status fin = prepared->statement->Finalize(); !fin.has_value()) {
        return std::unexpected(std::move(step.error()));
      }
      return std::unexpected(std::move(step.error()));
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
      return std::to_string(value.integer_value().value_or(0));
    case SqlValueType::Real: {
      std::array<char, 64> buf{};
      static_cast<void>(
          std::snprintf(buf.data(), buf.size(), "%.15g", value.real_value().value_or(0.0)));
      return std::string{buf.data()};
    }
    case SqlValueType::Text: {
      const auto text = value.text_value();
      return text.has_value() ? std::string{text->bytes()} : std::string{};
    }
    case SqlValueType::Blob: {
      const auto blob = value.blob_value();
      return "<blob:" + std::to_string(blob.has_value() ? blob->size_bytes() : 0U) + ">";
    }
  }
  return "?";
}

std::vector<std::string> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    return {};
  }
  std::vector<std::string> rows;
  while (true) {
    const WriteStep step = Must(prepared.statement->Step());
    if (step == WriteStep::Done) {
      break;
    }
    const auto row = prepared.statement->row();
    std::string line;
    for (std::size_t i = 0U; i < row.size(); ++i) {
      if (i > 0U) {
        line.push_back('|');
      }
      line.append(FormatValue(row[i]));
    }
    rows.push_back(std::move(line));
  }
  const Status fin = prepared.statement->Finalize();
  if (!fin.has_value()) {
    throw std::runtime_error(fin.error().ToString());
  }
  return rows;
}

TEST(UpdateFromAndAliases, TargetAliasOnUpdateAndDelete) {
  const TempDatabase db{"target_alias"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b TEXT)");
  Exec(session, "CREATE INDEX t_a ON t(a)");
  Exec(session, "INSERT INTO t VALUES (1, 10, 'x'), (2, 20, 'y'), (3, 30, 'z')");

  // Fast-path UPDATE AS alias (including INDEXED BY after AS alias).
  Exec(session, "UPDATE t AS dst INDEXED BY t_a SET a = dst.a + 5 WHERE dst.a = 10");
  EXPECT_EQ(1U, session.changes());

  // Once aliased, original table name is hidden (matching SQLite 3.54).
  EXPECT_FALSE(TryExec(session, "UPDATE t AS dst SET a = t.a + 1 WHERE dst.id = 1").has_value());
  EXPECT_FALSE(TryExec(session, "DELETE FROM t AS d WHERE t.id = 1").has_value());
  // Bare alias without AS keyword is rejected.
  EXPECT_FALSE(TryExec(session, "UPDATE t dst SET a = 1").has_value());
  EXPECT_FALSE(TryExec(session, "DELETE FROM t d WHERE d.id = 1").has_value());

  // Fast-path DELETE AS alias + RETURNING uses real table name (not alias).
  Exec(session, "DELETE FROM t AS d WHERE d.id = 3");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1|15|x", "2|20|y"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  EXPECT_EQ(
      (std::vector<std::string>{"2|25"}),
      QueryRows(session, "UPDATE t AS dst SET a = dst.a + 5 WHERE dst.id = 2 RETURNING t.id, a"));
  EXPECT_FALSE(
      TryExec(session, "UPDATE t AS dst SET a = 99 WHERE dst.id = 2 RETURNING dst.id").has_value());
  EXPECT_EQ((std::vector<std::string>{"2|25|y"}),
            QueryRows(session, "DELETE FROM t AS d WHERE d.id = 2 RETURNING t.id, a, b"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(UpdateFromAndAliases, MultiColumnSetTupleAndSubqueryAssignments) {
  const TempDatabase db{"multicol_set"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b TEXT, c INT)");
  Exec(session, "CREATE UNIQUE INDEX t_lb ON t(lower(b))");
  Exec(session, "INSERT INTO t VALUES (1, 10, 'x', 100), (2, 20, 'y', 200)");
  Exec(session, "CREATE TABLE src(k INT, na INT, nb TEXT)");
  Exec(session, "INSERT INTO src VALUES (1, 111, 'A1'), (2, 222, 'B2')");

  // Tuple assignment + column swap (snapshot semantics) + 1-col paren arithmetic + duplicate col.
  Exec(session, "UPDATE t SET (a, b) = (a + 5, upper(b)) WHERE id = 1");
  Exec(session, "UPDATE t SET (a, c) = (c, a) WHERE id = 1");
  Exec(session, "UPDATE t SET (a) = (1 + 2) * 3 WHERE id = 2");
  Exec(session, "UPDATE t SET (a, a) = (77, 88) WHERE id = 2");
  EXPECT_EQ((std::vector<std::string>{"1|100|X|15", "2|88|y|200"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));

  // Correlated multi-column subquery SET (a, b) = (SELECT ...), 0-row NULLs, UNION, double-paren.
  Exec(session,
       "UPDATE t AS dst SET (a, b) = (SELECT src.na, src.nb FROM src WHERE src.k = dst.id) "
       "WHERE dst.id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|111|A1|15"}),
            QueryRows(session, "SELECT * FROM t WHERE id = 1"));
  Exec(session,
       "UPDATE t AS dst SET (a, b) = (SELECT src.na, src.nb FROM src WHERE src.k = 999) "
       "WHERE dst.id = 2");
  EXPECT_EQ((std::vector<std::string>{"2|NULL|NULL|200"}),
            QueryRows(session, "SELECT * FROM t WHERE id = 2"));
  Exec(session, "UPDATE t SET (a, b) = (SELECT 55, 'u1' UNION ALL SELECT 66, 'u2') WHERE id = 2");
  EXPECT_EQ((std::vector<std::string>{"2|55|u1|200"}),
            QueryRows(session, "SELECT * FROM t WHERE id = 2"));
  Exec(session, "UPDATE t SET (a, b) = ((SELECT 77, 'u3')) WHERE id = 2");
  EXPECT_EQ((std::vector<std::string>{"2|77|u3|200"}),
            QueryRows(session, "SELECT * FROM t WHERE id = 2"));

  // Arity mismatch and row-value errors rejected cleanly (even when WHERE matches 0 rows!).
  EXPECT_FALSE(TryExec(session, "UPDATE t SET (a, b) = (1, 2, 3)").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE t SET (a, b) = 1").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE t SET a = (1, 2)").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE t SET (a, b) = (SELECT 1) WHERE id = 999").has_value());
  EXPECT_FALSE(
      TryExec(session, "UPDATE t SET (a, b) = (SELECT 1, 2, 3) WHERE id = 999").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE t SET (a, b) = (sum(a), 'x')").has_value());

  // UPSERT DO UPDATE SET (a, b) = (...) and (SELECT ...).
  Exec(session, "CREATE TABLE up(id INTEGER PRIMARY KEY, a INT, b TEXT)");
  Exec(session, "INSERT INTO up VALUES (1, 10, 'old')");
  Exec(session,
       "INSERT INTO up VALUES (1, 20, 'new') "
       "ON CONFLICT(id) DO UPDATE SET (a, b) = (excluded.a + 1, upper(excluded.b))");
  EXPECT_EQ((std::vector<std::string>{"1|21|NEW"}), QueryRows(session, "SELECT * FROM up"));
  Exec(session,
       "INSERT INTO up VALUES (1, 30, 'Sub') "
       "ON CONFLICT(id) DO UPDATE SET (a, b) = (SELECT excluded.a + 100, lower(excluded.b))");
  EXPECT_EQ((std::vector<std::string>{"1|130|sub"}), QueryRows(session, "SELECT * FROM up"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(UpdateFromAndAliases, UpdateFromJoinsDedupTriggersSubqueriesAndParameters) {
  const TempDatabase db{"update_from_core"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b TEXT, c INT)");
  Exec(session, "CREATE UNIQUE INDEX t_lb ON t(lower(b))");
  Exec(session, "INSERT INTO t VALUES (1, 10, 'x', 0), (2, 20, 'y', 0), (3, 30, 'z', 0)");
  Exec(session, "CREATE TABLE s(k INT, na INT, nb TEXT)");
  Exec(session, "INSERT INTO s VALUES (1, 100, 'X1'), (1, 101, 'X2'), (2, 200, 'Y1')");
  Exec(session, "CREATE TABLE s2(k INT, extra TEXT)");
  Exec(session, "INSERT INTO s2 VALUES (1, 'E1')");
  Exec(session, "CREATE TABLE log(msg TEXT)");
  Exec(session,
       "CREATE TRIGGER tr_upd AFTER UPDATE OF b ON t "
       "BEGIN INSERT INTO log VALUES (OLD.id || ':' || OLD.b || '->' || NEW.b); END");

  // Multi-match deduplication: row 1 matches twice in `s`; updated ONCE (last match wins),
  // changes() == 2, trigger fires ONCE per distinct row!
  Exec(session,
       "UPDATE t AS dst SET a = src.na, b = src.nb, c = dst.c + 1 "
       "FROM s AS src WHERE dst.id = src.k");
  EXPECT_EQ(2U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"1|101|X2|1", "2|200|Y1|1", "3|30|z|0"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1:x->X2", "2:y->Y1"}),
            QueryRows(session, "SELECT msg FROM log ORDER BY rowid"));

  // LEFT JOIN & RIGHT JOIN inside FROM, and ON inside FROM cannot reference target table `t`.
  Exec(session,
       "UPDATE t SET b = coalesce(s2.extra, 'NONE') || t.id "
       "FROM s LEFT JOIN s2 ON s.k = s2.k WHERE t.id = s.k");
  EXPECT_EQ((std::vector<std::string>{"1|101|E11|1", "2|200|NONE2|1", "3|30|z|0"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  EXPECT_FALSE(
      TryExec(session, "UPDATE t SET a = 1 FROM s LEFT JOIN s2 ON t.id = s.k WHERE t.id = s.k")
          .has_value());

  // Aggregated & windowed FROM subqueries + WITH CTE + RETURNING.
  EXPECT_EQ((std::vector<std::string>{"1|201", "2|200"}),
            QueryRows(session,
                      "UPDATE t SET a = g.tot "
                      "FROM (SELECT k, sum(na) AS tot FROM s GROUP BY k) AS g "
                      "WHERE t.id = g.k RETURNING t.id, a"));
  Exec(session,
       "UPDATE t SET c = w.rn "
       "FROM (SELECT k, row_number() OVER (ORDER BY k, na) AS rn FROM s) AS w "
       "WHERE t.id = w.k");
  EXPECT_EQ((std::vector<std::string>{"1|201|E11|2", "2|200|NONE2|3", "3|30|z|0"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|500", "2|600"}),
            QueryRows(session,
                      "WITH cte(id, v) AS (VALUES (1, 500), (2, 600)) "
                      "UPDATE t SET a = cte.v FROM cte WHERE t.id = cte.id RETURNING t.id, a"));

  // Combined UPDATE ... FROM + correlated multi-column subquery referencing BOTH target & FROM!
  Exec(session,
       "UPDATE t AS dst SET (a, b) = "
       "(SELECT s2.k + 900, coalesce(s2.extra, 'Z') || dst.id FROM s2 WHERE s2.k = src.k) "
       "FROM s AS src WHERE dst.id = src.k");
  EXPECT_EQ((std::vector<std::string>{"1|901|E11|2", "2|NULL|NULL|3", "3|30|z|0"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));

  // Positional & named parameter binding across SET, FROM, WHERE, and subquery.
  {
    auto prep =
        Must(session.Prepare(Utf8View{"UPDATE t AS dst SET (a, b) = (?1, :tag || src.k) "
                                      "FROM s AS src WHERE dst.id = src.k AND src.na >= ?"}));
    ASSERT_TRUE(prep.statement.has_value());
    ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(42)).has_value());
    ASSERT_TRUE(prep.statement->Bind(2, SqlValue::Text("p-")).has_value());
    ASSERT_TRUE(prep.statement->Bind(3, SqlValue::Integer(200)).has_value());
    ASSERT_EQ(WriteStep::Done, Must(prep.statement->Step()));
    ASSERT_TRUE(prep.statement->Finalize().has_value());
    EXPECT_EQ(1U, session.changes());
    EXPECT_EQ((std::vector<std::string>{"2|42|p-2|3"}),
              QueryRows(session, "SELECT * FROM t WHERE id = 2"));
  }

  // Table-valued function (json_each) in UPDATE ... FROM.
  Exec(session, "CREATE TABLE j(id INTEGER PRIMARY KEY, doc TEXT, val TEXT)");
  Exec(session, R"(INSERT INTO j VALUES (1, '{"k":"hello"}', ''))");
  Exec(session, "UPDATE j SET val = je.value FROM json_each(j.doc) AS je WHERE je.key = 'k'");
  EXPECT_EQ((std::vector<std::string>{R"(1|{"k":"hello"}|hello)"}),
            QueryRows(session, "SELECT * FROM j"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(UpdateFromAndAliases, WithoutRowIdViewsTempAttachFkAlterAndTriggers) {
  const TempDatabase db{"ecosystem"};
  const TempDatabase aux_db{"ecosystem_aux"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // 1. WITHOUT ROWID UPDATE ... FROM + multi-column tuple SET + dedup.
  Exec(session, "CREATE TABLE wr(k TEXT PRIMARY KEY, v INT, tag TEXT) WITHOUT ROWID");
  Exec(session, "INSERT INTO wr VALUES ('a', 1, 't1'), ('b', 2, 't2')");
  Exec(session, "CREATE TABLE ws(k TEXT, dv INT, nt TEXT)");
  Exec(session, "INSERT INTO ws VALUES ('a', 10, 'new1'), ('a', 20, 'new2')");
  Exec(session, "UPDATE wr AS w SET (v, tag) = (w.v + ws.dv, ws.nt) FROM ws WHERE w.k = ws.k");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"a|21|new2", "b|2|t2"}),
            QueryRows(session, "SELECT * FROM wr ORDER BY k"));

  // 2. VIEW INSTEAD OF UPDATE with AS alias + FROM + tuple SET + multi-column subquery.
  Exec(session, "CREATE VIEW vw AS SELECT k, v, tag FROM wr");
  Exec(session, "CREATE TABLE vlog(msg TEXT)");
  Exec(session,
       "CREATE TRIGGER tv_upd INSTEAD OF UPDATE ON vw "
       "BEGIN INSERT INTO vlog VALUES (OLD.k || ':' || NEW.v || ':' || NEW.tag); END");
  Exec(session, "UPDATE vw AS d SET (v, tag) = (ws.dv, ws.nt) FROM ws WHERE d.k = ws.k");
  EXPECT_EQ((std::vector<std::string>{"a:10:new1", "a:20:new2"}),
            QueryRows(session, "SELECT msg FROM vlog ORDER BY rowid"));

  // 3. TEMP & ATTACH database UPDATE ... FROM + OR REPLACE.
  Exec(session, "CREATE TEMP TABLE tt(id INTEGER PRIMARY KEY, k TEXT UNIQUE, v INT)");
  Exec(session, "CREATE TEMP TABLE ts(id INT, nk TEXT, nv INT)");
  Exec(session, "INSERT INTO tt VALUES (1, 'a', 10), (2, 'b', 20)");
  Exec(session, "INSERT INTO ts VALUES (1, 'b', 99)");
  Exec(session, "UPDATE OR REPLACE tt SET (k, v) = (ts.nk, ts.nv) FROM ts WHERE tt.id = ts.id");
  EXPECT_EQ((std::vector<std::string>{"1|b|99"}), QueryRows(session, "SELECT * FROM temp.tt"));
  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA temp.integrity_check"));

  Exec(session, "ATTACH '" + aux_db.path().string() + "' AS aux");
  Exec(session, "CREATE TABLE aux.atbl(id INTEGER PRIMARY KEY, v INT)");
  Exec(session, "INSERT INTO aux.atbl VALUES (1, 10), (2, 20)");
  Exec(session, "UPDATE aux.atbl AS a SET v = a.v + ws.dv FROM main.ws WHERE a.id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|30", "2|20"}),
            QueryRows(session, "SELECT * FROM aux.atbl ORDER BY id"));

  // 4. FOREIGN KEY ON UPDATE CASCADE during UPDATE ... FROM.
  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "CREATE TABLE fkp(id INTEGER PRIMARY KEY, code TEXT UNIQUE)");
  Exec(session,
       "CREATE TABLE fkc(id INTEGER PRIMARY KEY, ref_code TEXT REFERENCES fkp(code) "
       "ON UPDATE CASCADE)");
  Exec(session, "CREATE TABLE fmap(old_c TEXT, new_c TEXT)");
  Exec(session, "INSERT INTO fkp VALUES (1, 'C1')");
  Exec(session, "INSERT INTO fkc VALUES (1, 'C1')");
  Exec(session, "INSERT INTO fmap VALUES ('C1', 'C2')");
  Exec(session, "UPDATE fkp SET code = fmap.new_c FROM fmap WHERE fkp.code = fmap.old_c");
  EXPECT_EQ((std::vector<std::string>{"1|C2"}), QueryRows(session, "SELECT * FROM fkc"));

  // 5. UPDATE ... FROM inside a trigger body + ALTER TABLE RENAME COLUMN / RENAME TABLE rewrite!
  Exec(session, "CREATE TABLE dst_t(id INTEGER PRIMARY KEY, x INT, y INT)");
  Exec(session, "CREATE TABLE src_t(id INTEGER PRIMARY KEY, dx INT, dy INT)");
  Exec(session, "CREATE TABLE trig_in(id INT)");
  Exec(session, "INSERT INTO dst_t VALUES (1, 1, 2)");
  Exec(session, "INSERT INTO src_t VALUES (1, 10, 20)");
  Exec(session,
       "CREATE TRIGGER tr_from AFTER INSERT ON trig_in BEGIN "
       "UPDATE dst_t AS d SET (x, y) = (d.x + s.dx, d.y + s.dy) FROM src_t AS s "
       "WHERE d.id = s.id AND d.id = NEW.id; END");
  Exec(session, "INSERT INTO trig_in VALUES (1)");
  EXPECT_EQ((std::vector<std::string>{"1|11|22"}), QueryRows(session, "SELECT * FROM dst_t"));

  Exec(session, "ALTER TABLE dst_t RENAME COLUMN x TO x2");
  Exec(session, "ALTER TABLE src_t RENAME TO src_t2");
  Exec(session, "INSERT INTO trig_in VALUES (1)");
  EXPECT_EQ((std::vector<std::string>{"1|21|42"}), QueryRows(session, "SELECT * FROM dst_t"));

  // ALTER TABLE RENAME on trigger containing double-parenthesized multi-column subquery.
  Exec(session,
       "CREATE TRIGGER tr_dbl AFTER INSERT ON trig_in BEGIN "
       "UPDATE dst_t SET (x2, y) = ((SELECT dx, dy FROM src_t2 WHERE id = NEW.id)) "
       "WHERE id = NEW.id; END");
  Exec(session, "ALTER TABLE src_t2 RENAME COLUMN dx TO dx2");
  Exec(session, "INSERT INTO trig_in VALUES (1)");
  EXPECT_EQ((std::vector<std::string>{"1|20|40"}), QueryRows(session, "SELECT * FROM dst_t"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(UpdateFromAndAliases, ShadowedCrossDatabaseAndTempReturning) {
  const TempDatabase db{"shadowed_db"};
  const TempDatabase aux_db{"shadowed_aux"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Shadowed table name `t` across main, temp, and aux databases!
  Exec(session, "CREATE TABLE main.t(id INTEGER PRIMARY KEY, k TEXT UNIQUE, v INT)");
  Exec(session, "INSERT INTO main.t VALUES (1, 'a', 10), (2, 'b', 20)");
  Exec(session, "CREATE TEMP TABLE t(id INTEGER PRIMARY KEY, k TEXT UNIQUE, v INT)");
  Exec(session, "INSERT INTO temp.t VALUES (1, 'a', 100), (2, 'b', 200)");
  Exec(session, "ATTACH '" + aux_db.path().string() + "' AS aux");
  Exec(session, "CREATE TABLE aux.t(id INTEGER PRIMARY KEY, k TEXT UNIQUE, v INT)");
  Exec(session, "INSERT INTO aux.t VALUES (1, 'a', 1000), (2, 'b', 2000)");
  Exec(session, "CREATE TABLE s(id INT, nk TEXT, nv INT)");
  Exec(session, "INSERT INTO s VALUES (1, 'b', 999)");

  // UPDATE OR REPLACE main.t ... FROM must modify ONLY main.t (never shadowed temp.t)!
  Exec(session, "UPDATE OR REPLACE main.t SET (k, v) = (s.nk, s.nv) FROM s WHERE main.t.id = s.id");
  EXPECT_EQ((std::vector<std::string>{"1|b|999"}),
            QueryRows(session, "SELECT * FROM main.t ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|a|100", "2|b|200"}),
            QueryRows(session, "SELECT * FROM temp.t ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|a|1000", "2|b|2000"}),
            QueryRows(session, "SELECT * FROM aux.t ORDER BY id"));

  // UPDATE OR REPLACE aux.t ... FROM must modify ONLY aux.t!
  Exec(session, "UPDATE OR REPLACE aux.t SET (k, v) = (s.nk, s.nv) FROM s WHERE aux.t.id = s.id");
  EXPECT_EQ((std::vector<std::string>{"1|b|999"}),
            QueryRows(session, "SELECT * FROM aux.t ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|a|100", "2|b|200"}),
            QueryRows(session, "SELECT * FROM temp.t ORDER BY id"));

  // TEMP UPDATE/DELETE AS alias with RETURNING.
  EXPECT_EQ(
      (std::vector<std::string>{"1|105"}),
      QueryRows(session, "UPDATE temp.t AS d SET v = d.v + 5 WHERE d.id = 1 RETURNING t.id, t.v"));
  EXPECT_EQ((std::vector<std::string>{"2|200"}),
            QueryRows(session, "DELETE FROM temp.t AS d WHERE d.id = 2 RETURNING t.id, t.v"));
  EXPECT_EQ((std::vector<std::string>{"1|a|105"}),
            QueryRows(session, "SELECT * FROM temp.t ORDER BY id"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA temp.integrity_check"));
}

TEST(UpdateFromAndAliases, AuthorizerEnforcementAndVirtualTables) {
  const TempDatabase db{"auth_and_vtab"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b INT, secret_t INT)");
  Exec(session, "INSERT INTO t VALUES (1, 10, 20, 777)");
  Exec(session, "CREATE TABLE s(k INT, x INT, secret_s INT)");
  Exec(session, "INSERT INTO s VALUES (1, 42, 888)");
  Exec(session, "CREATE TABLE secret(x INT, y INT)");
  Exec(session, "INSERT INTO secret VALUES (9, 8)");

  // Deny reads on `secret` table and `secret_t`/`secret_s` columns.
  const auto deny_secrets = [](void*, int action, const char* a1, const char* a2, const char*,
                               const char*) -> int {
    constexpr int kRead = 20;
    constexpr int kDeny = 1;
    if (action == kRead) {
      if (a1 != nullptr && std::string_view{a1} == "secret") {
        return kDeny;
      }
      if (a2 != nullptr &&
          (std::string_view{a2} == "secret_t" || std::string_view{a2} == "secret_s")) {
        return kDeny;
      }
    }
    return 0;
  };
  session.SetAuthorizer(deny_secrets, nullptr);
  // Double-parenthesized multi-column subquery cannot bypass authorizer (even on 0 matching rows).
  EXPECT_FALSE(TryExec(session, "UPDATE t SET (a, b) = ((SELECT x, y FROM secret)) WHERE id = 999")
                   .has_value());
  // Table-only read check fires on FROM table `secret`.
  EXPECT_FALSE(TryExec(session, "UPDATE t SET a = 1 FROM secret").has_value());
  // Unreferenced secret columns in target / FROM must NOT cause false denial.
  Exec(session, "UPDATE t SET (a, b) = (SELECT s.x, 2) FROM s WHERE t.id = s.k");
  session.SetAuthorizer(nullptr, nullptr);
  EXPECT_EQ((std::vector<std::string>{"1|42|2"}),
            QueryRows(session, "SELECT id, a, b FROM t ORDER BY id"));

  // SQLITE_IGNORE on a column referenced inside multi-column subquery masks it to NULL.
  const auto ignore_sx = [](void*, int action, const char* a1, const char* a2, const char*,
                            const char*) -> int {
    if (action == 20 && a1 != nullptr && std::string_view{a1} == "s" && a2 != nullptr &&
        std::string_view{a2} == "x") {
      return 2;  // SQLITE_IGNORE
    }
    return 0;
  };
  session.SetAuthorizer(ignore_sx, nullptr);
  Exec(session, "UPDATE t SET (a, b) = (SELECT s.x, 99) FROM s WHERE t.id = s.k");
  session.SetAuthorizer(nullptr, nullptr);
  EXPECT_EQ((std::vector<std::string>{"1|NULL|99"}),
            QueryRows(session, "SELECT id, a, b FROM t ORDER BY id"));

  // FTS5 virtual table: multi-column subquery SET (with FROM) and kAuthIgnore without param shift!
  Exec(session, "CREATE VIRTUAL TABLE ft USING fts5(a, b)");
  Exec(session,
       "INSERT INTO ft(rowid, a, b) VALUES (1, 'old_a', 'old_b'), (2, 'keep_a', 'keep_b')");
  Exec(session, "CREATE TABLE fs(k INT, na TEXT, nb TEXT)");
  Exec(session, "INSERT INTO fs VALUES (1, 'sub_a', 'sub_b')");
  Exec(session, "UPDATE ft SET (a, b) = (SELECT fs.na, fs.nb) FROM fs WHERE ft.rowid = fs.k");
  EXPECT_EQ((std::vector<std::string>{"1|sub_a|sub_b", "2|keep_a|keep_b"}),
            QueryRows(session, "SELECT rowid, a, b FROM ft ORDER BY rowid"));

  const auto ignore_ft_a = [](void*, int action, const char* a1, const char* a2, const char*,
                              const char*) -> int {
    if (action == 23 && a1 != nullptr && std::string_view{a1} == "ft" && a2 != nullptr &&
        std::string_view{a2} == "a") {
      return 2;  // SQLITE_IGNORE
    }
    return 0;
  };
  session.SetAuthorizer(ignore_ft_a, nullptr);
  {
    auto prep = Must(session.Prepare(Utf8View{"UPDATE ft SET (a, b) = (?, ?) WHERE rowid = ?"}));
    ASSERT_TRUE(prep.statement.has_value());
    ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Text("IGNORED")).has_value());
    ASSERT_TRUE(prep.statement->Bind(2, SqlValue::Text("NEW_B")).has_value());
    ASSERT_TRUE(prep.statement->Bind(3, SqlValue::Integer(2)).has_value());
    ASSERT_EQ(WriteStep::Done, Must(prep.statement->Step()));
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }
  session.SetAuthorizer(nullptr, nullptr);
  EXPECT_EQ((std::vector<std::string>{"1|sub_a|sub_b", "2|keep_a|NEW_B"}),
            QueryRows(session, "SELECT rowid, a, b FROM ft ORDER BY rowid"));
}

TEST(UpdateFromAndAliases, SnapshotSemanticsViewsAndAggregateValidation) {
  const TempDatabase db{"snapshots_views_aggs"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "INSERT INTO t VALUES (1, 10, 100), (2, 20, 200)");
  Exec(session, "CREATE TABLE s(k INT, x INT)");
  Exec(session, "INSERT INTO s VALUES (1, 5), (2, 6)");

  // Snapshot semantics: UPDATE ... FROM multi-column subquery evaluates Pass 1 before any writes.
  Exec(session,
       "UPDATE t AS dst SET (a, b) = (SELECT sum(t.a) + 100, count(*) FROM t WHERE t.id <= dst.id) "
       "FROM s WHERE dst.id = s.k");
  EXPECT_EQ((std::vector<std::string>{"1|110|1", "2|130|2"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));

  // Uncorrelated non-FROM multi-column subquery evaluates once (pre-mutation snapshot).
  Exec(session, "DELETE FROM t");
  Exec(session, "INSERT INTO t VALUES (1, 10, 100), (2, 20, 200)");
  Exec(session, "UPDATE t AS dst SET (a, b) = (SELECT sum(t.a) + 100, count(*) FROM t)");
  EXPECT_EQ((std::vector<std::string>{"1|130|2", "2|130|2"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));

  // BEFORE UPDATE trigger mutating row 2 does NOT pollute Pass 1 snapshot of UPDATE ... FROM.
  Exec(session, "DELETE FROM t");
  Exec(session, "INSERT INTO t VALUES (1, 10, 100), (2, 20, 200)");
  Exec(session,
       "CREATE TRIGGER tr_mut BEFORE UPDATE ON t WHEN OLD.id = 1 BEGIN "
       "UPDATE t SET b = 999 WHERE id = 2; END");
  Exec(session,
       "UPDATE t AS dst SET (a, b) = (SELECT dst.b + 2, dst.id) FROM s WHERE dst.id = s.k");
  EXPECT_EQ((std::vector<std::string>{"1|102|1", "2|202|2"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  Exec(session, "DROP TRIGGER tr_mut");

  // View INSTEAD OF UPDATE ... FROM + multi-col subquery referencing FROM + agg & in-trigger arity.
  Exec(session, "CREATE VIEW v AS SELECT id, a, b FROM t");
  Exec(session, "CREATE TABLE vlog(msg TEXT)");
  Exec(session,
       "CREATE TRIGGER tv INSTEAD OF UPDATE ON v BEGIN "
       "INSERT INTO vlog VALUES (OLD.id || ':' || NEW.a || ':' || NEW.b); END");
  Exec(session, "UPDATE v AS d SET (a, b) = (SELECT s.x + d.a, s.k * 10) FROM s WHERE d.id = s.k");
  EXPECT_EQ((std::vector<std::string>{"1:107:10", "2:208:20"}),
            QueryRows(session, "SELECT msg FROM vlog ORDER BY rowid"));
  EXPECT_FALSE(TryExec(session, "UPDATE v SET a = sum(a)").has_value());
  Exec(session, "CREATE TABLE kick(x INT)");
  Exec(session,
       "CREATE TRIGGER tr_bad_v AFTER INSERT ON kick BEGIN UPDATE v SET (a, b) = (SELECT 1); END");
  EXPECT_FALSE(TryExec(session, "INSERT INTO kick VALUES (1)").has_value());

  // Aggregate misuse inside multi-column subquery referencing outer UPDATE columns.
  EXPECT_FALSE(TryExec(session, "UPDATE t SET (a, b) = (SELECT sum(a), count(*))").has_value());
  EXPECT_FALSE(
      TryExec(session, "UPDATE t SET (a, b) = (SELECT sum(a), count(*) FROM s)").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE t AS d SET (a, b) = (SELECT sum(d.a + 1), count(*) FROM s)")
                   .has_value());
  // Valid aggregates (no outer ref, or anchored to inner `s`).
  Exec(session, "UPDATE t SET (a, b) = (SELECT count(*), 2)");
  EXPECT_EQ((std::vector<std::string>{"1|1|2", "2|1|2"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  Exec(session, "UPDATE t SET (a, b) = (SELECT sum(a + s.x), count(*) FROM s)");
  EXPECT_EQ((std::vector<std::string>{"1|13|2", "2|13|2"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
}

TEST(UpdateFromAndAliases, ComplexFromTopologiesNestedParensAndNestedWith) {
  const TempDatabase db{"complex_topologies"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "INSERT INTO t VALUES (1, 10, 100), (2, 20, 200)");
  Exec(session, "CREATE TABLE s1(k INT, v INT)");
  Exec(session, "INSERT INTO s1 VALUES (1, 10)");
  Exec(session, "CREATE TABLE s2(k INT, w INT)");
  Exec(session, "INSERT INTO s2 VALUES (1, 200), (2, 300)");
  Exec(session, "CREATE TABLE s3(k INT, z INT)");
  Exec(session, "INSERT INTO s3 VALUES (1, 77)");
  Exec(session, "CREATE TABLE s_dup(k INT, a INT, v INT)");
  Exec(session, "INSERT INTO s_dup VALUES (1, 55, 66)");

  // RIGHT JOIN USING(k): s1.k is NULL, s2.k is 2, unqualified k is coalesced 2!
  Exec(session,
       "UPDATE t SET (a, b) = (SELECT coalesce(s1.k, -1), s2.k) "
       "FROM s1 RIGHT JOIN s2 USING(k) WHERE t.id = s2.k");
  EXPECT_EQ((std::vector<std::string>{"1|1|1", "2|-1|2"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  Exec(session,
       "UPDATE t SET (a, b) = (SELECT k, s2.w) FROM s1 RIGHT JOIN s2 USING(k) WHERE t.id = s2.k");
  EXPECT_EQ((std::vector<std::string>{"1|1|200", "2|2|300"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));

  // Aliased parenthesized join, nested parenthesized join, FROM rowid, duplicate col/qual, 3-part.
  Exec(session,
       "UPDATE t SET (a, b) = (SELECT j.v, j.w) FROM (s1 JOIN s2 ON s1.k = s2.k) AS j "
       "WHERE t.id = j.k");
  EXPECT_EQ((std::vector<std::string>{"1|10|200", "2|2|300"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  Exec(session,
       "UPDATE t SET (a, b) = (SELECT s2.w, s3.z) "
       "FROM s1 JOIN (s2 JOIN s3 ON s2.k = s3.k) ON s1.k = s2.k WHERE t.id = s1.k");
  EXPECT_EQ((std::vector<std::string>{"1|200|77", "2|2|300"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  Exec(session, "UPDATE t SET (a, b) = (SELECT s1.rowid, s1.v) FROM s1 WHERE t.id = s1.k");
  EXPECT_EQ((std::vector<std::string>{"1|1|10", "2|2|300"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  EXPECT_FALSE(
      TryExec(session, "UPDATE t SET (a, b) = (SELECT rowid, s1.v) FROM s1 WHERE t.id = s1.k")
          .has_value());
  Exec(session,
       "UPDATE t SET (a, b) = (SELECT x, 1) FROM (SELECT 100 AS x, 200 AS x) AS q WHERE t.id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|100|1", "2|2|300"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  Exec(session,
       "UPDATE main.t SET (a, b) = (SELECT main.t.a + 1, main.s1.v) FROM main.s1 "
       "WHERE main.t.id = main.s1.k");
  EXPECT_EQ((std::vector<std::string>{"1|101|10", "2|2|300"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  Exec(session, "UPDATE main.t AS dst SET (a, b) = (SELECT main.dst.a + 1, 2) WHERE dst.id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|102|2", "2|2|300"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  EXPECT_FALSE(
      TryExec(session, "UPDATE t SET (a, b) = (SELECT t.a, t.v) FROM s_dup AS t WHERE t.id = t.k")
          .has_value());
  Exec(session, "UPDATE t SET (a, b) = (SELECT t.v, 99) FROM s_dup AS t WHERE t.id = t.k");
  EXPECT_EQ((std::vector<std::string>{"1|66|99", "2|2|300"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));

  // Outer WITH + Inner WITH / WITH RECURSIVE.
  Exec(session,
       "WITH c(k, x, y) AS (VALUES (1, 100, 200)) "
       "UPDATE t SET (a, b) = (WITH d(p, q) AS (SELECT c.x + 1, c.y + 1) SELECT p, q FROM d) "
       "FROM c WHERE t.id = c.k");
  EXPECT_EQ((std::vector<std::string>{"1|101|201", "2|2|300"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  Exec(session,
       "WITH c(k, x) AS (VALUES (1, 5)) "
       "UPDATE t SET (a, b) = "
       "(WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < c.x) "
       "SELECT count(*), max(n) FROM r) FROM c WHERE t.id = c.k");
  EXPECT_EQ((std::vector<std::string>{"1|5|5", "2|2|300"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));

  // Arbitrarily nested parenthesized tuple RHS ((1, 2)), (((3, 4))), and invalid ((1, 2) + 3).
  Exec(session, "UPDATE t SET (a, b) = ((1, 2)) WHERE id = 1");
  Exec(session, "UPDATE t SET (a, b) = (((3, 4))) WHERE id = 2");
  Exec(session, "UPDATE t SET (a) = (((1 + 2)) * 3) WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|9|2", "2|3|4"}),
            QueryRows(session, "SELECT * FROM t ORDER BY id"));
  EXPECT_FALSE(TryExec(session, "UPDATE t SET (a, b) = ((1, 2) + 3)").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE t SET (a, b) = ((1, 2)) + 3").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE t SET (a, b) = ((1 + 2, 3), 4)").has_value());

  // Tuple RHS whose first element starts with '(' (parenthesized arithmetic & subqueries).
  Exec(session, "UPDATE t SET (a, b) = ((1 + 2) * 3, 4) WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|9|4"}), QueryRows(session, "SELECT * FROM t WHERE id=1"));
  Exec(session, "UPDATE t SET (a, b) = ((1), 2) WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|1|2"}), QueryRows(session, "SELECT * FROM t WHERE id=1"));
  Exec(session, "UPDATE t SET (a, b) = ((1) + 2, 3) WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|3|3"}), QueryRows(session, "SELECT * FROM t WHERE id=1"));
  Exec(session, "UPDATE t SET (a, b) = (((SELECT 10)), (SELECT 20)) WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|10|20"}),
            QueryRows(session, "SELECT * FROM t WHERE id=1"));
  Exec(session, "UPDATE t SET (a, b) = (((1 + 2), 3)) WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|3|3"}), QueryRows(session, "SELECT * FROM t WHERE id=1"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(UpdateFromAndAliases, Round2EdgeCasesDqsIgnoreNestedAggAndDupQualTopologies) {
  const TempDatabase db{"r2_edges"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // 1. Double-quoted outer column identifiers in non-FROM multi-column subqueries (no DQS trap).
  Exec(session, "CREATE TABLE dq(id INTEGER PRIMARY KEY, a INT, b TEXT)");
  Exec(session, "INSERT INTO dq VALUES (1, 10, 'hello'), (2, 20, 'world')");
  Exec(session, R"(UPDATE dq SET (a, b) = (SELECT "a" + 1, "b" || '!'))");
  EXPECT_EQ((std::vector<std::string>{"1|11|hello!", "2|21|world!"}),
            QueryRows(session, "SELECT * FROM dq ORDER BY id"));

  // 2. Nested subqueries inside aggregates in multi-column subquery SET must reject misuse.
  Exec(session, "CREATE TABLE ta(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "INSERT INTO ta VALUES (1, 10, 100), (2, 20, 200)");
  Exec(session, "CREATE TABLE sa(k INT, x INT)");
  Exec(session, "INSERT INTO sa VALUES (1, 5), (2, 6)");
  EXPECT_FALSE(TryExec(session, "UPDATE ta SET (a, b) = (SELECT sum((SELECT a)), 1)").has_value());
  EXPECT_FALSE(
      TryExec(session, "UPDATE ta SET (a, b) = (SELECT sum((SELECT a)), 1 FROM sa)").has_value());
  EXPECT_FALSE(
      TryExec(session,
              "UPDATE ta SET (a, b) = (SELECT sum(1) FILTER (WHERE (SELECT a) > 0), 1 FROM sa)")
          .has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE ta SET (a, b) = (SELECT sum(1 IN (SELECT a)), 1 FROM sa)")
                   .has_value());
  EXPECT_FALSE(
      TryExec(session,
              "UPDATE ta SET (a, b) = (SELECT sum(EXISTS (SELECT 1 WHERE a > 0)), 1 FROM sa)")
          .has_value());
  EXPECT_FALSE(
      TryExec(
          session,
          "UPDATE ta SET (a, b) = (SELECT sum(1 + (SELECT sa.x FROM sa WHERE sa.k = ta.id)), 1)")
          .has_value());
  // Valid when anchored to inner `sa.x`.
  Exec(session, "UPDATE ta SET (a, b) = (SELECT sum(sa.x + (SELECT a)), 1 FROM sa)");
  EXPECT_EQ((std::vector<std::string>{"1|31|1", "2|51|1"}),
            QueryRows(session, "SELECT * FROM ta ORDER BY id"));

  // 3. In-trigger UPDATE <view> SET a = sum(a) rejected cleanly.
  Exec(session, "CREATE VIEW va AS SELECT id, a FROM ta");
  Exec(session, "CREATE TABLE valog(a INT)");
  Exec(session,
       "CREATE TRIGGER tva INSTEAD OF UPDATE ON va BEGIN INSERT INTO valog VALUES (NEW.a); END");
  Exec(session, "CREATE TABLE kick(x INT)");
  Exec(session,
       "CREATE TRIGGER tr_va_agg AFTER INSERT ON kick BEGIN UPDATE va SET a = sum(a); END");
  EXPECT_FALSE(TryExec(session, "INSERT INTO kick VALUES (1)").has_value());

  // 4. Duplicate qualifier + unaliased subquery / RIGHT JOIN USING / nested paren join + SELECT *.
  Exec(session, "CREATE TABLE s0(m INT)");
  Exec(session, "INSERT INTO s0 VALUES (1), (2)");
  Exec(session, "CREATE TABLE s1(k INT, v INT)");
  Exec(session, "INSERT INTO s1 VALUES (1, 55)");
  Exec(session, "CREATE TABLE s2(k INT, w INT)");
  Exec(session, "INSERT INTO s2 VALUES (1, 77), (2, 300)");
  Exec(session, "CREATE TABLE s_dup(d INT, a INT, v INT)");
  Exec(session, "INSERT INTO s_dup VALUES (1, 11, 66)");
  Exec(session,
       "UPDATE ta SET (a, b) = (SELECT z, ta.v) FROM (SELECT 999 AS z), s_dup AS ta "
       "WHERE ta.id = ta.d");
  EXPECT_EQ((std::vector<std::string>{"1|999|66", "2|51|1"}),
            QueryRows(session, "SELECT * FROM ta ORDER BY id"));
  Exec(session,
       "UPDATE ta SET (a, b) = (SELECT k, s2.w) FROM s1 RIGHT JOIN s2 USING(k), s_dup AS ta "
       "WHERE ta.id = s2.k");
  EXPECT_EQ((std::vector<std::string>{"1|1|77", "2|2|300"}),
            QueryRows(session, "SELECT * FROM ta ORDER BY id"));
  Exec(session,
       "UPDATE ta SET (a, b) = (SELECT s1.v, s2.w) "
       "FROM s0 JOIN (s1 JOIN s2 ON s1.k = s2.k) ON s0.m = s1.k, s_dup AS ta WHERE ta.id = s0.m");
  EXPECT_EQ((std::vector<std::string>{"1|55|77", "2|2|300"}),
            QueryRows(session, "SELECT * FROM ta ORDER BY id"));
  {
    const Status ambig_star = TryExec(session, "SELECT * FROM (s1 JOIN s2 ON s1.k = s2.k) AS j");
    ASSERT_FALSE(ambig_star.has_value());
    EXPECT_EQ(ErrorCode::Generic, ambig_star.error().code());
    const Status ambig_qual = TryExec(session, "SELECT j.* FROM (s1 JOIN s2 ON s1.k = s2.k) AS j");
    ASSERT_FALSE(ambig_qual.has_value());
    EXPECT_EQ(ErrorCode::Generic, ambig_qual.error().code());
  }
  EXPECT_FALSE(TryExec(session,
                       "UPDATE ta SET (a, b) = (SELECT k, j.w) "
                       "FROM (s1 JOIN s2 ON s1.k = s2.k) AS j WHERE ta.id = j.k")
                   .has_value());

  // 5. SQLITE_IGNORE masking on non-FROM, UPSERT, view, FTS5, and shadowed main.s vs temp.s!
  Exec(session, "CREATE TABLE sec(id INTEGER PRIMARY KEY, a INT, b INT, secret INT)");
  Exec(session, "INSERT INTO sec VALUES (1, 10, 20, 777)");
  Exec(session, "CREATE TABLE ms(k INT, x INT, secret INT)");
  Exec(session, "INSERT INTO ms VALUES (1, 111, 888)");
  Exec(session, "CREATE TEMP TABLE ms(k INT, x INT)");
  Exec(session, "INSERT INTO temp.ms VALUES (1, 222)");
  Exec(session, "CREATE VIEW vsec AS SELECT id, a, b FROM sec");
  Exec(session, "CREATE TABLE vseclog(a INT, b INT)");
  Exec(session,
       "CREATE TRIGGER tvsec INSTEAD OF UPDATE ON vsec "
       "BEGIN INSERT INTO vseclog VALUES (NEW.a, NEW.b); END");
  Exec(session, "CREATE VIRTUAL TABLE ft2 USING fts5(a, b)");
  Exec(session, "INSERT INTO ft2(rowid, a, b) VALUES (1, 'secret_a', 'old_b')");

  const auto ignore_sec = [](void*, int action, const char* a1, const char* a2, const char* a3,
                             const char*) -> int {
    if (action == 20 && a1 != nullptr && a2 != nullptr) {
      if (std::string_view{a1} == "sec" && std::string_view{a2} == "secret") {
        return 2;
      }
      if (std::string_view{a1} == "ms" && std::string_view{a2} == "secret") {
        return 2;
      }
      if (std::string_view{a1} == "ms" && std::string_view{a2} == "x" && a3 != nullptr &&
          std::string_view{a3} == "temp") {
        return 2;
      }
      if (std::string_view{a1} == "ft2" && std::string_view{a2} == "a") {
        return 2;
      }
    }
    return 0;
  };
  session.SetAuthorizer(ignore_sec, nullptr);
  Exec(session, "UPDATE sec SET (a, b) = (SELECT sec.secret, 99) WHERE id = 1");
  session.SetAuthorizer(nullptr, nullptr);
  EXPECT_EQ((std::vector<std::string>{"1|NULL|99"}),
            QueryRows(session, "SELECT id, a, b FROM sec"));

  session.SetAuthorizer(ignore_sec, nullptr);
  Exec(session,
       "INSERT INTO sec VALUES (1, 1, 2, 3) "
       "ON CONFLICT(id) DO UPDATE SET (a, b) = (SELECT sec.secret, excluded.b)");
  session.SetAuthorizer(nullptr, nullptr);
  EXPECT_EQ((std::vector<std::string>{"1|NULL|2"}), QueryRows(session, "SELECT id, a, b FROM sec"));

  session.SetAuthorizer(ignore_sec, nullptr);
  Exec(session,
       "UPDATE vsec SET (a, b) = (SELECT ms.secret, 99) FROM main.ms WHERE vsec.id = main.ms.k");
  session.SetAuthorizer(nullptr, nullptr);
  EXPECT_EQ((std::vector<std::string>{"NULL|99"}), QueryRows(session, "SELECT * FROM vseclog"));

  session.SetAuthorizer(ignore_sec, nullptr);
  Exec(session, "UPDATE ft2 SET (a, b) = (SELECT ft2.a, 'new_b') WHERE rowid = 1");
  session.SetAuthorizer(nullptr, nullptr);
  EXPECT_EQ((std::vector<std::string>{"1|NULL|new_b"}),
            QueryRows(session, "SELECT rowid, a, b FROM ft2"));

  session.SetAuthorizer(ignore_sec, nullptr);
  Exec(session,
       "UPDATE sec SET (a, b) = (SELECT main.ms.x, temp.ms.x) "
       "FROM main.ms, temp.ms WHERE sec.id = main.ms.k AND sec.id = temp.ms.k");
  session.SetAuthorizer(nullptr, nullptr);
  EXPECT_EQ((std::vector<std::string>{"1|111|NULL"}),
            QueryRows(session, "SELECT id, a, b FROM sec"));

  // 6. Virtual table snapshot semantics, rowid in FROM, and aggregate/window rejection.
  Exec(session, "CREATE VIRTUAL TABLE ftsnap USING fts5(a, b)");
  Exec(session, "INSERT INTO ftsnap(rowid, a, b) VALUES (1, 'a1', 'b1'), (2, 'a2', 'b2')");
  Exec(session, "CREATE TABLE ftsrc(k INT, x INT)");
  Exec(session, "INSERT INTO ftsrc VALUES (1, 5), (1, 99), (2, 6)");
  EXPECT_FALSE(TryExec(session, "UPDATE ftsnap SET (a, b) = (sum(a), 'x')").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE ftsnap SET a = sum(a)").has_value());
  EXPECT_FALSE(TryExec(session, "UPDATE ftsnap SET a = row_number() OVER ()").has_value());
  Exec(session, "UPDATE ftsnap SET (a, b) = (SELECT group_concat(a), 'z' FROM ftsnap)");
  EXPECT_EQ((std::vector<std::string>{"1|a1,a2|z", "2|a1,a2|z"}),
            QueryRows(session, "SELECT rowid, a, b FROM ftsnap ORDER BY rowid"));
  Exec(session, "DELETE FROM ftsnap");
  Exec(session, "INSERT INTO ftsnap(rowid, a, b) VALUES (1, 'a1', 'b1'), (2, 'a2', 'b2')");
  Exec(session,
       "UPDATE ftsnap AS d SET (a, b) = "
       "(SELECT 'X:' || group_concat(ftsnap.a), 'z' FROM ftsnap WHERE ftsnap.rowid <= d.rowid) "
       "FROM ftsrc WHERE d.rowid = ftsrc.k");
  EXPECT_EQ((std::vector<std::string>{"1|X:a1|z", "2|X:a1,a2|z"}),
            QueryRows(session, "SELECT rowid, a, b FROM ftsnap ORDER BY rowid"));
  Exec(session,
       "UPDATE ta SET (a, b) = (SELECT ftsnap.rowid, 9) FROM ftsnap WHERE ta.id = ftsnap.rowid");
  EXPECT_EQ((std::vector<std::string>{"1|1|9", "2|2|9"}),
            QueryRows(session, "SELECT * FROM ta ORDER BY id"));

  // 7. Shadowed views (main.mv vs temp.mv) & cross-schema same-named target/FROM + SELECT *.
  Exec(session, "CREATE VIEW mv AS SELECT 1 AS k, 111 AS x");
  Exec(session, "CREATE TEMP VIEW mv AS SELECT 1 AS k, 222 AS x");
  EXPECT_EQ((std::vector<std::string>{"1|111|1|222"}),
            QueryRows(session, "SELECT * FROM main.mv, temp.mv"));
  EXPECT_EQ((std::vector<std::string>{"3|1|111|1|222"}),
            QueryRows(session, "WITH mv AS (SELECT 3 AS a) SELECT * FROM mv, main.mv, temp.mv"));
  EXPECT_EQ((std::vector<std::string>{"3|1|111"}),
            QueryRows(session, "SELECT * FROM (SELECT 3 AS a) AS mv, main.mv"));
  EXPECT_EQ((std::vector<std::string>{"3|1|222"}),
            QueryRows(session, "SELECT * FROM (SELECT 3 AS a) AS mv, temp.mv"));
  Exec(session,
       "UPDATE ta SET (a, b) = (SELECT main.mv.x, temp.mv.x) FROM main.mv, temp.mv WHERE ta.id=1");
  EXPECT_EQ((std::vector<std::string>{"1|111|222", "2|2|9"}),
            QueryRows(session, "SELECT * FROM ta ORDER BY id"));
  Exec(session, "CREATE VIEW v1 AS SELECT 111 AS x");
  Exec(session, "CREATE TEMP VIEW v1 AS SELECT 222 AS x");
  Exec(session, "UPDATE ta SET (a, b) = (SELECT * FROM main.v1, temp.v1) WHERE id = 2");
  EXPECT_EQ((std::vector<std::string>{"1|111|222", "2|111|222"}),
            QueryRows(session, "SELECT * FROM ta ORDER BY id"));

  // Cross-schema UPDATE ... FROM with same-named target & FROM (table, view, and vtab).
  Exec(session, "CREATE TABLE main.xt(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "INSERT INTO main.xt VALUES (1, 10, 100)");
  Exec(session, "CREATE TEMP TABLE xt(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "INSERT INTO temp.xt VALUES (1, 20, 200)");
  Exec(session,
       "UPDATE main.xt SET a = main.xt.a + temp.xt.a FROM temp.xt WHERE main.xt.id = temp.xt.id");
  EXPECT_EQ((std::vector<std::string>{"1|30|100"}), QueryRows(session, "SELECT * FROM main.xt"));
  Exec(session,
       "UPDATE temp.xt SET (a, b) = (SELECT temp.xt.a + 1, main.xt.a + 2) FROM main.xt "
       "WHERE temp.xt.id = main.xt.id");
  EXPECT_EQ((std::vector<std::string>{"1|21|32"}), QueryRows(session, "SELECT * FROM temp.xt"));
  Exec(session,
       "UPDATE main.xt AS x SET a = main.x.a + temp.x.a FROM temp.xt AS x "
       "WHERE main.x.id = temp.x.id");
  EXPECT_EQ((std::vector<std::string>{"1|51|100"}), QueryRows(session, "SELECT * FROM main.xt"));
  Exec(session, "CREATE TABLE mvlog(src TEXT, a INT, b INT)");
  Exec(session,
       "CREATE TEMP TRIGGER tv_mv_temp INSTEAD OF UPDATE ON mv "
       "BEGIN INSERT INTO mvlog VALUES ('temp', NEW.k, NEW.x); END");
  Exec(session, "UPDATE temp.mv SET (k, x) = (SELECT temp.mv.k + 20, main.mv.x + 2) FROM main.mv");
  EXPECT_EQ((std::vector<std::string>{"temp|21|113"}), QueryRows(session, "SELECT * FROM mvlog"));
  Exec(session, "CREATE VIRTUAL TABLE ftsh USING fts5(a, b)");
  Exec(session, "INSERT INTO ftsh(rowid, a, b) VALUES (1, 'old', 'b'), (2, 'keep', 'b2')");
  Exec(session, "CREATE TEMP TABLE ftsh(id INT, a TEXT)");
  Exec(session, "INSERT INTO temp.ftsh VALUES (1, 'from_temp')");
  Exec(session,
       "UPDATE main.ftsh SET a = temp.ftsh.a FROM temp.ftsh WHERE main.ftsh.rowid = temp.ftsh.id");
  EXPECT_EQ((std::vector<std::string>{"1|from_temp|b", "2|keep|b2"}),
            QueryRows(session, "SELECT rowid, a, b FROM main.ftsh ORDER BY rowid"));
  // Unqualified UPDATE/DELETE on shadowed temp.ftsh targets temp.ftsh, not main.ftsh!
  Exec(session, "UPDATE ftsh SET a = 'temp_updated'");
  EXPECT_EQ((std::vector<std::string>{"1|temp_updated"}),
            QueryRows(session, "SELECT id, a FROM temp.ftsh"));
  EXPECT_EQ((std::vector<std::string>{"1|from_temp|b", "2|keep|b2"}),
            QueryRows(session, "SELECT rowid, a, b FROM main.ftsh ORDER BY rowid"));
  // Qualified DELETE FROM main.ftsh reads main.ftsh (never shadowed temp.ftsh)!
  Exec(session, "DELETE FROM main.ftsh WHERE a = 'temp_updated'");
  EXPECT_EQ((std::vector<std::string>{"1|from_temp|b", "2|keep|b2"}),
            QueryRows(session, "SELECT rowid, a, b FROM main.ftsh ORDER BY rowid"));
  Exec(session, "DELETE FROM main.ftsh WHERE rowid = 2");
  EXPECT_EQ((std::vector<std::string>{"1|from_temp|b"}),
            QueryRows(session, "SELECT rowid, a, b FROM main.ftsh ORDER BY rowid"));

  // 8. In-trigger FROM table aliased `AS old` resolves both `old.x` and trigger `OLD.v`.
  Exec(session, "CREATE TABLE tr_s(k INT, x INT)");
  Exec(session, "INSERT INTO tr_s VALUES (1, 100)");
  Exec(session, "CREATE TABLE tr_in(id INT, v INT)");
  Exec(session, "INSERT INTO tr_in VALUES (1, 50)");
  Exec(session,
       "CREATE TRIGGER tr_old_alias AFTER UPDATE ON tr_in BEGIN "
       "UPDATE ta SET (a, b) = (SELECT old.x, OLD.v) FROM tr_s AS old "
       "WHERE ta.id = NEW.id AND old.k = NEW.id; END");
  Exec(session, "UPDATE tr_in SET v = 60 WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|100|50", "2|111|222"}),
            QueryRows(session, "SELECT * FROM ta ORDER BY id"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(UpdateFromAndAliases, StandardSqlParenthesizedUsingAndNaturalJoins) {
  const TempDatabase db{"paren_using_std_sql"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE s0(m INT, v0 TEXT)");
  Exec(session, "CREATE TABLE s0k(m INT, k INT)");
  Exec(session, "CREATE TABLE s1(k INT, a TEXT)");
  Exec(session, "CREATE TABLE s2(k INT, b TEXT)");
  Exec(session, "CREATE TABLE s3(k INT, c TEXT)");
  Exec(session, "CREATE TABLE s4(k INT, d TEXT)");
  Exec(session, "CREATE TEMP TABLE t2(k INT, tb TEXT)");
  Exec(session, "INSERT INTO s0 VALUES (1, 'm1'), (2, 'm2'), (3, 'm3'), (4, 'm4')");
  Exec(session, "INSERT INTO s0k VALUES (1, 1), (2, 2), (3, 3), (4, 4)");
  Exec(session, "INSERT INTO s1 VALUES (1, 'a1'), (2, 'a2')");
  Exec(session, "INSERT INTO s2 VALUES (2, 'b2'), (3, 'b3')");
  Exec(session, "INSERT INTO s3 VALUES (1, 'c1'), (3, 'c3')");
  Exec(session, "INSERT INTO s4 VALUES (2, 'd2'), (3, 'd3')");
  Exec(session, "INSERT INTO temp.t2 VALUES (2, 'tb2'), (3, 'tb3')");
  Exec(session, "CREATE VIEW v1 AS SELECT k, a FROM s1");

  // 1. Parenthesized RIGHT / FULL / LEFT / INNER / NATURAL USING joins:
  //    merged unqualified `k`, physical `s1.k`, physical `s2.k`, `*`, `s1.*`, `s2.*`.
  EXPECT_EQ((std::vector<std::string>{"2|2|2|a2|b2", "3|NULL|3|NULL|b3"}),
            QueryRows(session,
                      "SELECT k, s1.k, s2.k, a, b FROM s0 "
                      "JOIN (s1 RIGHT JOIN s2 USING(k)) ON s0.m = s2.k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"2|m2|2|a2|b2", "3|m3|3|NULL|b3"}),
            QueryRows(session,
                      "SELECT * FROM s0 "
                      "JOIN (s1 RIGHT JOIN s2 USING(k)) ON s0.m = s2.k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"2|a2|2|b2", "NULL|NULL|3|b3"}),
            QueryRows(session,
                      "SELECT s1.*, s2.* FROM s0 "
                      "JOIN (s1 RIGHT JOIN s2 USING(k)) ON s0.m = s2.k ORDER BY s0.m"));

  EXPECT_EQ((std::vector<std::string>{"1|1|NULL|a1|NULL", "2|2|2|a2|b2", "3|NULL|3|NULL|b3"}),
            QueryRows(session,
                      "SELECT k, s1.k, s2.k, a, b FROM s0 "
                      "JOIN (s1 FULL JOIN s2 USING(k)) ON s0.m = k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"1|1|NULL|a1|NULL", "2|2|2|a2|b2"}),
            QueryRows(session,
                      "SELECT k, s1.k, s2.k, a, b FROM s0 "
                      "JOIN (s1 LEFT JOIN s2 USING(k)) ON s0.m = s1.k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"2|2|2|a2|b2"}),
            QueryRows(session,
                      "SELECT k, s1.k, s2.k, a, b FROM s0 "
                      "JOIN (s1 LEFT JOIN s2 USING(k)) ON s0.m = s2.k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"2|2|2|a2|b2", "3|NULL|3|NULL|b3"}),
            QueryRows(session,
                      "SELECT k, s1.k, s2.k, a, b FROM s0 "
                      "JOIN (s1 NATURAL RIGHT JOIN s2) ON s0.m = s2.k ORDER BY s0.m"));

  // 2. Outer LEFT / FULL / USING / NATURAL referencing inner parenthesized USING join.
  EXPECT_EQ((std::vector<std::string>{
                "1|NULL|NULL|NULL|NULL|NULL",
                "2|2|2|2|a2|b2",
                "3|3|NULL|3|NULL|b3",
                "4|NULL|NULL|NULL|NULL|NULL",
            }),
            QueryRows(session,
                      "SELECT s0.m, k, s1.k, s2.k, a, b FROM s0 "
                      "LEFT JOIN (s1 RIGHT JOIN s2 USING(k)) ON s0.m = s2.k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{
                "1|1|NULL|1|a1|NULL|c1",
                "2|2|2|NULL|a2|b2|NULL",
                "3|NULL|3|3|NULL|b3|c3",
            }),
            QueryRows(session,
                      "SELECT k, s1.k, s2.k, s3.k, a, b, c FROM s3 "
                      "RIGHT JOIN (s1 FULL JOIN s2 USING(k)) USING(k) ORDER BY k"));
  EXPECT_EQ((std::vector<std::string>{"1|1|NULL|1", "2|2|2|NULL", "3|NULL|3|3"}),
            QueryRows(session,
                      "SELECT k, s1.k, s2.k, s3.k FROM s3 "
                      "NATURAL FULL JOIN (s1 NATURAL FULL JOIN s2) ORDER BY k"));

  // 3. Multi-level nested parenthesized USING joins, views, CTEs, derived subqueries.
  EXPECT_EQ((std::vector<std::string>{"1|NULL|NULL|1|NULL", "2|2|2|NULL|2", "3|NULL|3|3|3"}),
            QueryRows(session,
                      "SELECT k, s1.k, s2.k, s3.k, s4.k FROM s0 "
                      "JOIN (((s1 RIGHT JOIN s2 USING(k)) FULL JOIN s3 USING(k)) "
                      "LEFT JOIN s4 USING(k)) ON s0.m = k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"2|2|2|c2|b2", "3|NULL|3|NULL|b3"}),
            QueryRows(session,
                      "WITH c(k, cv) AS (VALUES (1, 'c1'), (2, 'c2')) "
                      "SELECT k, c.k, s2.k, cv, b FROM s0 "
                      "JOIN (c RIGHT JOIN s2 USING(k)) ON s0.m = s2.k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"2|2|2|a2|b2", "3|NULL|3|NULL|b3"}),
            QueryRows(session,
                      "SELECT k, v1.k, s2.k, a, b FROM s0 "
                      "JOIN (v1 RIGHT JOIN s2 USING(k)) ON s0.m = s2.k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"2|2", "NULL|3"}),
            QueryRows(session,
                      "SELECT q.k, s2.k FROM s0 "
                      "JOIN ((SELECT k, a FROM s1) q RIGHT JOIN s2 USING(k)) "
                      "ON s0.m = s2.k ORDER BY s0.m"));

  // 4. Schema-qualified inner tables (main vs temp) and aliased parenthesized joins
  //    (including outer alias colliding with an inner table name).
  EXPECT_EQ((std::vector<std::string>{"2|2", "NULL|3"}),
            QueryRows(session,
                      "SELECT main.s1.k, temp.t2.k FROM s0 "
                      "JOIN (main.s1 RIGHT JOIN temp.t2 USING(k)) "
                      "ON s0.m = temp.t2.k ORDER BY s0.m"));
  EXPECT_FALSE(TryExec(session,
                       "SELECT temp.s2.k FROM s0 "
                       "JOIN (main.s1 RIGHT JOIN main.s2 USING(k)) ON s0.m = main.s2.k")
                   .has_value());
  EXPECT_EQ((std::vector<std::string>{"2|2|2", "NULL|3|3"}),
            QueryRows(session,
                      "SELECT s1.k, s2.k, p.k FROM s0 "
                      "JOIN (s1 RIGHT JOIN s2 USING(k)) AS p ON s0.m = p.k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"2|2|b2", "NULL|3|b3"}),
            QueryRows(session,
                      "SELECT s1.k, s2.k, s1.b FROM (s1 RIGHT JOIN s2 USING(k)) AS s1 ORDER BY k"));
  EXPECT_FALSE(TryExec(session, "SELECT s1.k FROM s0 JOIN (s1 RIGHT JOIN s1 USING(k)) ON s0.m = k")
                   .has_value());

  // 5. Correlated subquery, GROUP BY, and window functions referencing physical inner USING cols.
  EXPECT_EQ((std::vector<std::string>{"1|1:-1", "2|2:2", "3|-1:3"}),
            QueryRows(session,
                      "SELECT s0.m, (SELECT coalesce(s1.k, -1) || ':' || coalesce(s2.k, -1)) "
                      "FROM s0 JOIN (s1 FULL JOIN s2 USING(k)) ON s0.m = k ORDER BY s0.m"));

  // 6. UPDATE ... FROM with parenthesized RIGHT / FULL / nested / outer-USING / duplicate-qual.
  Exec(session, "CREATE TABLE dst(id INTEGER PRIMARY KEY, a INT, b INT, c INT)");
  Exec(session, "INSERT INTO dst VALUES (1, 0, 0, 0), (2, 0, 0, 0), (3, 0, 0, 0), (4, 0, 0, 0)");
  Exec(session,
       "UPDATE dst SET a = coalesce(s1.k, -1), b = coalesce(s2.k, -1), c = coalesce(k, -1) "
       "FROM s0 JOIN (s1 RIGHT JOIN s2 USING(k)) ON s0.m = s2.k WHERE dst.id = s0.m");
  EXPECT_EQ((std::vector<std::string>{"1|0|0|0", "2|2|2|2", "3|-1|3|3", "4|0|0|0"}),
            QueryRows(session, "SELECT id, a, b, c FROM dst ORDER BY id"));

  Exec(session, "UPDATE dst SET a = 0, b = 0, c = 0");
  Exec(session,
       "UPDATE dst SET (a, b, c) = "
       "(SELECT coalesce(s1.k, -1), coalesce(s2.k, -1), coalesce(k, -1)) "
       "FROM s0k FULL JOIN (s1 FULL JOIN s2 USING(k)) USING(k) WHERE dst.id = k");
  EXPECT_EQ((std::vector<std::string>{"1|1|-1|1", "2|2|2|2", "3|-1|3|3", "4|-1|-1|4"}),
            QueryRows(session, "SELECT id, a, b, c FROM dst ORDER BY id"));

  Exec(session, "UPDATE dst SET a = 0, b = 0, c = 0");
  Exec(session,
       "UPDATE dst SET (a, b, c) = "
       "(SELECT coalesce(s1.k, -1), coalesce(s2.k, -1), coalesce(s3.k, -1)) "
       "FROM s0 JOIN ((s1 RIGHT JOIN s2 USING(k)) FULL JOIN s3 USING(k)) ON s0.m = k "
       "WHERE dst.id = s0.m");
  EXPECT_EQ((std::vector<std::string>{"1|-1|-1|1", "2|2|2|-1", "3|-1|3|3", "4|0|0|0"}),
            QueryRows(session, "SELECT id, a, b, c FROM dst ORDER BY id"));

  Exec(session, "CREATE TABLE s_dup_u(d INT, x INT)");
  Exec(session, "INSERT INTO s_dup_u VALUES (1, 99), (2, 88), (3, 77)");
  Exec(session, "UPDATE dst SET a = 0, b = 0, c = 0");
  Exec(session,
       "UPDATE dst SET (a, b, c) = (SELECT coalesce(s1.k, -1), coalesce(s2.k, -1), dst.x) "
       "FROM s0 JOIN (s1 RIGHT JOIN s2 USING(k)) ON s0.m = s2.k, s_dup_u AS dst "
       "WHERE dst.id = s0.m AND dst.d = s0.m");
  EXPECT_EQ((std::vector<std::string>{"1|0|0|0", "2|2|2|88", "3|-1|3|77", "4|0|0|0"}),
            QueryRows(session, "SELECT id, a, b, c FROM dst ORDER BY id"));

  // 7. Regression tests for outer-alias collision wildcards (`s1.*` on `AS s1`),
  //    same-named outer+inner USING equivalence, multi-column USING, derived/view wrappers,
  //    and UPDATE ... FROM outer FULL JOIN propagation (`outer_joined_cols`).
  EXPECT_EQ((std::vector<std::string>{"2|a2", "NULL|NULL"}),
            QueryRows(session,
                      "SELECT s1.* FROM s0 JOIN (s1 RIGHT JOIN s2 USING(k)) AS s1 "
                      "ON s0.m = s2.k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"1|a1", "2|a2"}),
            QueryRows(session,
                      "SELECT s1.* FROM s0 JOIN (s1 LEFT JOIN s2 USING(k)) AS s1 "
                      "ON s0.m = s1.k ORDER BY s0.m"));
  EXPECT_EQ((std::vector<std::string>{"2"}),
            QueryRows(session, "SELECT s1.k FROM s1 JOIN (s1 RIGHT JOIN s2 USING(k)) USING(k)"));
  EXPECT_EQ((std::vector<std::string>{"2", "3"}),
            QueryRows(session,
                      "SELECT s2.k FROM s2 JOIN (s1 RIGHT JOIN s2 USING(k)) USING(k) ORDER BY 1"));
  EXPECT_EQ((std::vector<std::string>{"2"}),
            QueryRows(session, "SELECT s2.k FROM s2 JOIN (s1 LEFT JOIN s2 USING(k)) USING(k)"));
  EXPECT_EQ((std::vector<std::string>{"2", "NULL"}),
            QueryRows(session,
                      "SELECT s1.k FROM s1 RIGHT JOIN (s1 RIGHT JOIN s2 USING(k)) USING(k) "
                      "ORDER BY k"));
  EXPECT_EQ((std::vector<std::string>{"1", "2", "NULL"}),
            QueryRows(session,
                      "SELECT s1.k FROM s1 FULL JOIN (s1 RIGHT JOIN s2 USING(k)) USING(k) "
                      "ORDER BY k"));
  EXPECT_EQ((std::vector<std::string>{"NULL", "2", "3"}),
            QueryRows(session,
                      "SELECT s2.k FROM s2 FULL JOIN (s1 LEFT JOIN s2 USING(k)) USING(k) "
                      "ORDER BY k"));
  EXPECT_EQ((std::vector<std::string>{"2"}),
            QueryRows(session,
                      "SELECT s1.k FROM s0 JOIN (s1 RIGHT JOIN s2 USING(k)) ON s0.m = k "
                      "JOIN s1 USING(k)"));
  EXPECT_EQ((std::vector<std::string>{"2", "3"}),
            QueryRows(session,
                      "SELECT s2.k FROM s0 JOIN (s1 RIGHT JOIN s2 USING(k)) ON s0.m = k "
                      "JOIN s2 USING(k) ORDER BY 1"));

  // Multi-column USING(k1, k2) and derived table / view wrapping parenthesized USING join.
  Exec(session, "CREATE TABLE m1(x INT, k1 INT, a TEXT, k2 INT)");
  Exec(session, "CREATE TABLE m2(k2 INT, b TEXT, k1 INT, y INT)");
  Exec(session, "INSERT INTO m1 VALUES (10, 1, 'a1', 100), (20, 2, 'a2', 200)");
  Exec(session, "INSERT INTO m2 VALUES (200, 'b2', 2, 2000), (300, 'b3', 3, 3000)");
  EXPECT_EQ((std::vector<std::string>{
                "1|100|1|NULL|100|NULL",
                "2|200|2|2|200|200",
                "3|300|NULL|3|NULL|300",
            }),
            QueryRows(session,
                      "SELECT k1, k2, m1.k1, m2.k1, m1.k2, m2.k2 FROM s0 "
                      "JOIN (m1 FULL JOIN m2 USING(k1, k2)) ON s0.m = k1 ORDER BY s0.m"));
  EXPECT_EQ(
      (std::vector<std::string>{"20|2|a2|200|200|b2|2|2000", "NULL|NULL|NULL|NULL|300|b3|3|3000"}),
      QueryRows(session,
                "SELECT * FROM (SELECT m1.*, m2.* FROM s0 "
                "JOIN (m1 RIGHT JOIN m2 USING(k1, k2)) ON s0.m = m2.k1) sub ORDER BY 7"));
  Exec(session,
       "CREATE VIEW vp_using AS SELECT k, s1.k AS s1k, s2.k AS s2k FROM s0 "
       "JOIN (s1 FULL JOIN s2 USING(k)) ON s0.m = k");
  EXPECT_EQ((std::vector<std::string>{"1|1|NULL", "2|2|2", "3|NULL|3"}),
            QueryRows(session, "SELECT * FROM vp_using ORDER BY k"));

  // UPDATE ... FROM propagating outer FULL JOIN `joined_value` into left parenthesized LEFT JOIN
  // (both wildcard path and duplicate-qualifier non-wildcard path, plus nested parens).
  Exec(session, "UPDATE dst SET a = 0, b = 0, c = 0");
  Exec(session,
       "UPDATE dst SET (a, b, c) = "
       "(SELECT coalesce(s1.k, -1), coalesce(s3.k, -1), coalesce(k, -1)) "
       "FROM s0 JOIN (s1 LEFT JOIN s2 USING(k)) ON s0.m = s1.k FULL JOIN s3 USING(k) "
       "WHERE dst.id = k");
  EXPECT_EQ((std::vector<std::string>{"1|1|1|1", "2|2|-1|2", "3|-1|3|3", "4|0|0|0"}),
            QueryRows(session, "SELECT id, a, b, c FROM dst ORDER BY id"));

  Exec(session, "UPDATE dst SET a = 0, b = 0, c = 0");
  Exec(session,
       "UPDATE dst SET (a, b, c) = "
       "(SELECT coalesce(s1.k, -1), coalesce(s3.k, -1), coalesce(k, -1)) "
       "FROM s0 JOIN (s1 LEFT JOIN s2 USING(k)) ON s0.m = s1.k FULL JOIN s3 USING(k), "
       "s_dup_u AS dst WHERE dst.id = k AND dst.d = k");
  EXPECT_EQ((std::vector<std::string>{"1|1|1|1", "2|2|-1|2", "3|-1|3|3", "4|0|0|0"}),
            QueryRows(session, "SELECT id, a, b, c FROM dst ORDER BY id"));

  Exec(session, "UPDATE dst SET a = 0, b = 0, c = 0");
  Exec(session,
       "UPDATE dst SET (a, b, c) = "
       "(SELECT coalesce(s1.k, -1), coalesce(s3.k, -1), coalesce(k, -1)) "
       "FROM s0 JOIN ((s1 LEFT JOIN s2 USING(k)) FULL JOIN s3 USING(k)) ON s0.m = k "
       "WHERE dst.id = s0.m");
  EXPECT_EQ((std::vector<std::string>{"1|1|1|1", "2|2|-1|2", "3|-1|3|3", "4|0|0|0"}),
            QueryRows(session, "SELECT id, a, b, c FROM dst ORDER BY id"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

}  // namespace
}  // namespace modern_sqlite
