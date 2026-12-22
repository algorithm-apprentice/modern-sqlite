#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    path_ =
        std::filesystem::temp_directory_path() / ("modern-sqlite-urs-" + std::string{label} + "-" +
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
    if (*step == WriteStep::Done) {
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
    if (*step == WriteStep::Done) {
      break;
    }
  }
  return prepared->statement->Finalize();
}

[[nodiscard]] std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return "NULL";
    case SqlValueType::Integer:
      return std::to_string(value.integer_value().value_or(0));
    case SqlValueType::Real: {
      std::string s = std::to_string(value.real_value().value_or(0.0));
      while (s.size() > 3U && s.back() == '0' && s[s.size() - 2U] != '.') {
        s.pop_back();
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

[[nodiscard]] std::vector<std::string> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  std::vector<std::string> rows;
  if (!prepared.statement.has_value()) {
    return rows;
  }
  while (true) {
    auto step = Must(prepared.statement->Step());
    if (step == WriteStep::Done) {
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

TEST(UpsertReturningStrict, StrictTableCreationValidationAndRuntimeEnforcement) {
  TempDatabase db{"strict"};
  {
    auto session = Must(WriteSession::Open(db.path().string()));

    // Missing or invalid datatypes rejected at CREATE TABLE time.
    ASSERT_FALSE(TryExec(session, "CREATE TABLE bad1(a) STRICT").has_value());
    ASSERT_FALSE(TryExec(session, "CREATE TABLE bad2(a VARCHAR(10)) STRICT").has_value());
    ASSERT_FALSE(TryExec(session, "CREATE TABLE bad3(a NUMERIC) STRICT").has_value());

    Exec(session,
         "CREATE TABLE st(id INTEGER PRIMARY KEY, i INT, r REAL, t TEXT, b BLOB, a ANY) STRICT");

    // Coercible and exact types succeed; NULL allowed; ANY stores values without coercion.
    Exec(session, "INSERT INTO st VALUES (1, '42', 3, 99, X'DEADBEEF', '123')");
    Exec(session, "INSERT INTO st VALUES (2, 42.0, '2.5', 1.5, NULL, 456)");
    EXPECT_EQ((std::vector<std::string>{
                  "1|integer|42|real|3.0|text|99|blob|text|123",
                  "2|integer|42|real|2.5|text|1.5|null|integer|456",
              }),
              QueryRows(session,
                        "SELECT id, typeof(i), i, typeof(r), r, typeof(t), t, typeof(b), "
                        "typeof(a), a FROM st ORDER BY id"));

    // Type violations fail with ErrorCode::Constraint even under OR IGNORE!
    auto bad_int = TryExec(session, "INSERT INTO st(id, i) VALUES (3, 'not_an_int')");
    ASSERT_FALSE(bad_int.has_value());
    EXPECT_EQ(ErrorCode::Constraint, bad_int.error().code());

    auto bad_int_ignore = TryExec(session, "INSERT OR IGNORE INTO st(id, i) VALUES (3, 'nope')");
    ASSERT_FALSE(bad_int_ignore.has_value());
    EXPECT_EQ(ErrorCode::Constraint, bad_int_ignore.error().code());

    auto bad_real = TryExec(session, "INSERT INTO st(id, r) VALUES (3, 'abc')");
    ASSERT_FALSE(bad_real.has_value());
    EXPECT_EQ(ErrorCode::Constraint, bad_real.error().code());

    auto bad_text = TryExec(session, "INSERT INTO st(id, t) VALUES (3, X'0102')");
    ASSERT_FALSE(bad_text.has_value());
    EXPECT_EQ(ErrorCode::Constraint, bad_text.error().code());

    auto bad_blob = TryExec(session, "INSERT INTO st(id, b) VALUES (3, 'not_blob')");
    ASSERT_FALSE(bad_blob.has_value());
    EXPECT_EQ(ErrorCode::Constraint, bad_blob.error().code());

    // UPDATE also enforces STRICT types.
    auto bad_upd = TryExec(session, "UPDATE st SET i = 'bad' WHERE id = 1");
    ASSERT_FALSE(bad_upd.has_value());
    EXPECT_EQ(ErrorCode::Constraint, bad_upd.error().code());

    // Non-rowid PRIMARY KEY on STRICT table is implicitly NOT NULL.
    Exec(session, "CREATE TABLE spk(k INT PRIMARY KEY, v TEXT) STRICT");
    auto pk_null = TryExec(session, "INSERT INTO spk VALUES (NULL, 'x')");
    ASSERT_FALSE(pk_null.has_value());
    EXPECT_EQ(ErrorCode::Constraint, pk_null.error().code());
    Exec(session, "INSERT INTO spk VALUES (1, 'ok')");
  }

  // Reopen from disk preserves STRICT enforcement.
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    auto bad = TryExec(session, "INSERT INTO st(id, b) VALUES (10, 123)");
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(ErrorCode::Constraint, bad.error().code());
  }
}

TEST(UpsertReturningStrict, UpsertDoNothingDoUpdateChainedAliasPartialAndTriggers) {
  TempDatabase db{"upsert"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE kv(k TEXT PRIMARY KEY, v INT, hits INT DEFAULT 1)");
  Exec(session, "INSERT INTO kv VALUES ('a', 10, 1), ('b', 20, 1)");

  // Catch-all DO NOTHING skips duplicates, inserts new rows.
  Exec(session, "INSERT INTO kv VALUES ('a', 99, 1), ('c', 30, 1) ON CONFLICT DO NOTHING");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"a|10|1", "b|20|1", "c|30|1"}),
            QueryRows(session, "SELECT k, v, hits FROM kv ORDER BY k"));

  // DO UPDATE with excluded.*, AS alias, and DO UPDATE WHERE predicate.
  Exec(session,
       "INSERT INTO kv AS cur VALUES ('a', 5, 1), ('b', 100, 1), ('d', 40, 1) "
       "ON CONFLICT(k) DO UPDATE SET v = cur.v + excluded.v, hits = cur.hits + 1 "
       "WHERE excluded.v > cur.v");
  // 'a': excluded.v(5) <= cur.v(10) -> skipped!
  // 'b': excluded.v(100) > cur.v(20) -> updated to (120, 2)!
  // 'd': inserted!
  EXPECT_EQ(2U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"a|10|1", "b|120|2", "c|30|1", "d|40|1"}),
            QueryRows(session, "SELECT k, v, hits FROM kv ORDER BY k"));

  // Chained ON CONFLICT clauses: IPK conflict -> DO UPDATE, UNIQUE conflict -> DO NOTHING.
  Exec(session, "CREATE TABLE items(id INTEGER PRIMARY KEY, code TEXT UNIQUE, qty INT)");
  Exec(session, "INSERT INTO items VALUES (1, 'X', 10), (2, 'Y', 20)");
  Exec(session,
       "INSERT INTO items VALUES (1, 'Z', 5), (3, 'Y', 99), (4, 'W', 40) "
       "ON CONFLICT(id) DO UPDATE SET qty = items.qty + excluded.qty "
       "ON CONFLICT(code) DO NOTHING");
  EXPECT_EQ((std::vector<std::string>{"1|X|15", "2|Y|20", "4|W|40"}),
            QueryRows(session, "SELECT id, code, qty FROM items ORDER BY id"));

  // Composite UNIQUE(a, b) with permuted conflict target ON CONFLICT(b, a) and COLLATE NOCASE.
  Exec(session,
       "CREATE TABLE comp(id INTEGER PRIMARY KEY, a INT, b TEXT COLLATE NOCASE, cnt INT, "
       "UNIQUE(a, b))");
  Exec(session, "INSERT INTO comp VALUES (1, 10, 'Hello', 1)");
  Exec(session,
       "INSERT INTO comp VALUES (2, 10, 'HELLO', 5), (3, 20, 'World', 1) "
       "ON CONFLICT(b COLLATE nocase, a) DO UPDATE SET cnt = comp.cnt + excluded.cnt");
  EXPECT_EQ((std::vector<std::string>{"1|10|Hello|6", "3|20|World|1"}),
            QueryRows(session, "SELECT id, a, b, cnt FROM comp ORDER BY id"));

  // Unmatched conflict target fails at Prepare time!
  Exec(session, "CREATE TABLE plain(a INT, b INT)");
  auto bad_target = TryExec(session, "INSERT INTO plain VALUES (1, 2) ON CONFLICT(a) DO NOTHING");
  ASSERT_FALSE(bad_target.has_value());
  EXPECT_NE(std::string_view::npos,
            bad_target.error().message().find("does not match any PRIMARY KEY or UNIQUE"));

  // UPSERT DO UPDATE fires UPDATE triggers & enforces Foreign Keys!
  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "CREATE TABLE parent(id INTEGER PRIMARY KEY)");
  Exec(session, "INSERT INTO parent VALUES (1), (2)");
  Exec(session, "CREATE TABLE log(msg TEXT)");
  Exec(session,
       "CREATE TABLE child(id INTEGER PRIMARY KEY, pid INT REFERENCES parent(id), val INT)");
  Exec(session,
       "CREATE TRIGGER child_au AFTER UPDATE ON child BEGIN INSERT INTO log "
       "VALUES('upd:'||NEW.id||':'||NEW.val); END");
  Exec(session, "INSERT INTO child VALUES (1, 1, 10)");
  Exec(session,
       "INSERT INTO child VALUES (1, 2, 25) ON CONFLICT(id) DO UPDATE SET pid = excluded.pid, val "
       "= excluded.val");
  EXPECT_EQ((std::vector<std::string>{"1|2|25"}),
            QueryRows(session, "SELECT id, pid, val FROM child"));
  EXPECT_EQ((std::vector<std::string>{"upd:1:25"}), QueryRows(session, "SELECT msg FROM log"));

  // DO UPDATE violating FK fails atomically.
  auto bad_fk = TryExec(
      session,
      "INSERT INTO child VALUES (1, 999, 30) ON CONFLICT(id) DO UPDATE SET pid = excluded.pid");
  ASSERT_FALSE(bad_fk.has_value());
  EXPECT_EQ(ErrorCode::Constraint, bad_fk.error().code());
  EXPECT_EQ((std::vector<std::string>{"1|2|25"}),
            QueryRows(session, "SELECT id, pid, val FROM child"));

  // RAISE() outside trigger rejected in DO UPDATE.
  auto bad_raise = TryExec(
      session,
      "INSERT INTO child VALUES (1, 1, 1) ON CONFLICT(id) DO UPDATE SET val = RAISE(ABORT, 'x')");
  ASSERT_FALSE(bad_raise.has_value());
}

TEST(UpsertReturningStrict, ReturningOnInsertUpdateDeleteUpsertViewsAndValidation) {
  TempDatabase db{"returning"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, score INT DEFAULT 10)");

  // Prepare-time result_columns() metadata is available BEFORE Step()!
  {
    auto prep = Must(session.Prepare(Utf8View{
        "INSERT INTO t(name) VALUES ('a'), ('b') RETURNING id, name AS label, score * 2"}));
    ASSERT_TRUE(prep.statement.has_value());
    const auto cols = prep.statement->result_columns();
    ASSERT_EQ(3U, cols.size());
    EXPECT_EQ("id", cols[0].name);
    EXPECT_EQ("label", cols[1].name);
    EXPECT_EQ("score * 2", cols[2].name);

    std::vector<std::string> out;
    while (true) {
      const auto step = Must(prep.statement->Step());
      if (step == WriteStep::Done) {
        break;
      }
      const auto r = prep.statement->row();
      out.push_back(FormatValue(r[0]) + "|" + FormatValue(r[1]) + "|" + FormatValue(r[2]));
    }
    ASSERT_TRUE(prep.statement->Finalize().has_value());
    EXPECT_EQ((std::vector<std::string>{"1|a|20", "2|b|20"}), out);
  }

  // UPDATE ... RETURNING * and expressions.
  EXPECT_EQ((std::vector<std::string>{"1|a|15", "2|b|15"}),
            QueryRows(session, "UPDATE t SET score = score + 5 RETURNING *"));

  // UPSERT ... DO UPDATE ... RETURNING emits inserted AND updated rows, skips DO NOTHING!
  EXPECT_EQ((std::vector<std::string>{"1|a|100", "3|c|30"}),
            QueryRows(session,
                      "INSERT INTO t VALUES (1, 'ignored', 100), (2, 'skip', 5), (3, 'c', 30) "
                      "ON CONFLICT(id) DO UPDATE SET score = excluded.score "
                      "WHERE excluded.score > t.score "
                      "RETURNING id, name, score"));

  // DELETE ... RETURNING (including post-delete scalar subquery!).
  EXPECT_EQ((std::vector<std::string>{"1|a|2", "2|b|1"}),
            QueryRows(session,
                      "DELETE FROM t WHERE id <= 2 RETURNING id, name, (SELECT COUNT(*) FROM t)"));

  // Parameterized RETURNING.
  {
    auto prep = Must(session.Prepare(
        Utf8View{"INSERT INTO t(id, name, score) VALUES (?1, ?2, ?3) RETURNING id, score + ?4"}));
    ASSERT_TRUE(prep.statement.has_value());
    ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(10)).has_value());
    ASSERT_TRUE(prep.statement->Bind(2, SqlValue::Text("ten")).has_value());
    ASSERT_TRUE(prep.statement->Bind(3, SqlValue::Integer(7)).has_value());
    ASSERT_TRUE(prep.statement->Bind(4, SqlValue::Integer(3)).has_value());
    ASSERT_EQ(WriteStep::Row, Must(prep.statement->Step()));
    EXPECT_EQ(10, prep.statement->row()[0].integer_value().value_or(0));
    EXPECT_EQ(10, prep.statement->row()[1].integer_value().value_or(0));
    ASSERT_EQ(WriteStep::Done, Must(prep.statement->Step()));
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }

  // RETURNING on VIEW with INSTEAD OF trigger.
  Exec(session, "CREATE VIEW tv AS SELECT id, name FROM t");
  Exec(session,
       "CREATE TRIGGER tv_ins INSTEAD OF INSERT ON tv BEGIN "
       "INSERT INTO t(id, name, score) VALUES (NEW.id, NEW.name, 99); END");
  EXPECT_EQ((std::vector<std::string>{"20|from_view"}),
            QueryRows(session, "INSERT INTO tv VALUES (20, 'from_view') RETURNING id, name"));

  // Validation errors: TABLE.*, aggregates, window functions, RETURNING in trigger.
  auto bad_star = TryExec(session, "INSERT INTO t VALUES (30, 'x', 1) RETURNING t.*");
  ASSERT_FALSE(bad_star.has_value());
  auto bad_agg = TryExec(session, "INSERT INTO t VALUES (30, 'x', 1) RETURNING COUNT(*)");
  ASSERT_FALSE(bad_agg.has_value());
  auto bad_win = TryExec(session, "INSERT INTO t VALUES (30, 'x', 1) RETURNING sum(score) OVER ()");
  ASSERT_FALSE(bad_win.has_value());
  auto bad_trig = TryExec(session,
                          "CREATE TRIGGER bad_ret AFTER INSERT ON t BEGIN INSERT INTO t VALUES "
                          "(99, 'z', 1) RETURNING id; END");
  ASSERT_FALSE(bad_trig.has_value());
}

TEST(UpsertReturningStrict, AdversarialReviewRegressions) {
  TempDatabase db{"adv_regressions"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  // C1: STRICT multi-row UPDATE inside explicit transaction must preserve statement atomicity.
  Exec(session, "CREATE TABLE c1(id INTEGER PRIMARY KEY, x INT) STRICT");
  Exec(session, "INSERT INTO c1 VALUES (1, 10), (2, 20)");
  Exec(session, "BEGIN");
  auto c1_fail = TryExec(session, "UPDATE c1 SET x = CASE WHEN id = 1 THEN 100 ELSE 'bad' END");
  ASSERT_FALSE(c1_fail.has_value());
  EXPECT_EQ(ErrorCode::Constraint, c1_fail.error().code());
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session, "SELECT id, x FROM c1 ORDER BY id"));
  Exec(session, "COMMIT");

  // STRICT OR IGNORE with NOT NULL violation on triggerless table skips row before OP_TypeCheck
  // (SQLite 3.54.0 parity).
  Exec(session, "CREATE TABLE c1b(a INT NOT NULL, b INT) STRICT");
  Exec(session, "INSERT OR IGNORE INTO c1b VALUES (NULL, 'bad')");
  EXPECT_TRUE(QueryRows(session, "SELECT a, b FROM c1b").empty());

  // C2: UPSERT probes constraints in ON CONFLICT clause order, not fixed IPK-then-catalog order.
  Exec(session, "CREATE TABLE c2(id INTEGER PRIMARY KEY, code TEXT UNIQUE, val INT)");
  Exec(session, "INSERT INTO c2 VALUES (1, 'A', 10), (2, 'B', 20)");
  Exec(session,
       "INSERT INTO c2 VALUES (1, 'B', 99) "
       "ON CONFLICT(code) DO UPDATE SET val = 200 "
       "ON CONFLICT(id) DO UPDATE SET val = 100");
  EXPECT_EQ((std::vector<std::string>{"1|A|10", "2|B|200"}),
            QueryRows(session, "SELECT id, code, val FROM c2 ORDER BY id"));
  Exec(session, "INSERT INTO c2 VALUES (1, 'B', 99) ON CONFLICT(code) DO UPDATE SET val = 300");
  EXPECT_EQ((std::vector<std::string>{"1|A|10", "2|B|300"}),
            QueryRows(session, "SELECT id, code, val FROM c2 ORDER BY id"));

  // C3: excluded.<ipk> coercion, omitted rowid pre-allocation, NOT NULL ON CONFLICT REPLACE,
  // and statement-level OR REPLACE with ON CONFLICT DO NOTHING.
  Exec(session, "CREATE TABLE c3a(id INTEGER PRIMARY KEY, v TEXT)");
  Exec(session, "INSERT INTO c3a VALUES (1, 'old')");
  Exec(session,
       "INSERT INTO c3a VALUES ('1', 'x') ON CONFLICT(id) DO UPDATE SET v = typeof(excluded.id)");
  EXPECT_EQ((std::vector<std::string>{"1|integer"}), QueryRows(session, "SELECT id, v FROM c3a"));

  Exec(session, "CREATE TABLE c3b(id INTEGER PRIMARY KEY, code TEXT UNIQUE, v INT)");
  Exec(session, "INSERT INTO c3b VALUES (1, 'A', 10)");
  Exec(session,
       "INSERT INTO c3b(code, v) VALUES ('A', 20) ON CONFLICT(code) DO UPDATE SET v = excluded.id");
  EXPECT_EQ((std::vector<std::string>{"1|A|2"}), QueryRows(session, "SELECT id, code, v FROM c3b"));

  Exec(session, "CREATE TABLE c3c(a INT UNIQUE, CHECK(rowid > 0))");
  Exec(session, "INSERT INTO c3c VALUES (10)");
  Exec(session, "INSERT INTO c3c VALUES (10) ON CONFLICT(a) DO NOTHING");
  EXPECT_EQ((std::vector<std::string>{"10"}), QueryRows(session, "SELECT a FROM c3c"));

  Exec(session,
       "CREATE TABLE c3d(id INTEGER PRIMARY KEY, x INT NOT NULL ON CONFLICT REPLACE DEFAULT 42)");
  Exec(session, "INSERT INTO c3d VALUES (1, 10)");
  Exec(session, "INSERT INTO c3d VALUES (1, NULL) ON CONFLICT(id) DO UPDATE SET x = excluded.x");
  EXPECT_EQ((std::vector<std::string>{"1|42"}), QueryRows(session, "SELECT id, x FROM c3d"));

  Exec(session, "CREATE TABLE c3e(id INTEGER PRIMARY KEY, x INT NOT NULL DEFAULT 5)");
  Exec(session, "INSERT INTO c3e VALUES (1, 10)");
  Exec(session, "INSERT OR REPLACE INTO c3e VALUES (1, NULL) ON CONFLICT(id) DO NOTHING");
  EXPECT_EQ((std::vector<std::string>{"1|10"}), QueryRows(session, "SELECT id, x FROM c3e"));

  // C4 & C7: DELETE ... RETURNING rowid + affinity/collation preserved with subquery.
  Exec(session, "CREATE TABLE c4(id INTEGER PRIMARY KEY, name TEXT COLLATE NOCASE, n INT)");
  Exec(session, "INSERT INTO c4 VALUES (1, 'Alice', 10)");
  EXPECT_EQ((std::vector<std::string>{"1|1|1|0"}),
            QueryRows(session,
                      "DELETE FROM c4 WHERE id = 1 "
                      "RETURNING rowid, name = 'alice', n = '10', (SELECT COUNT(*) FROM c4)"));

  // C5: Scalar min/max allowed in RETURNING; aggregates/subqueries inside IS [NOT] NULL handled.
  Exec(session, "CREATE TABLE c5(id INTEGER PRIMARY KEY, a INT, b INT)");
  EXPECT_EQ((std::vector<std::string>{"3|7"}),
            QueryRows(session, "INSERT INTO c5 VALUES (1, 3, 7) RETURNING min(a, b), max(a, b)"));
  ASSERT_FALSE(TryExec(session, "INSERT INTO c5 VALUES (2, 1, 2) RETURNING count(*) IS NOT NULL")
                   .has_value());
  ASSERT_FALSE(TryExec(session, "INSERT INTO c5 VALUES (2, 1, 2) RETURNING min(a)").has_value());
  EXPECT_EQ((std::vector<std::string>{"1"}),
            QueryRows(session,
                      "DELETE FROM c5 WHERE id = 1 "
                      "RETURNING (SELECT id FROM c5 WHERE id = 1) IS NULL"));

  // C6: STRICT type check runs BEFORE BEFORE INSERT / BEFORE UPDATE triggers.
  Exec(session, "CREATE TABLE c6(id INTEGER PRIMARY KEY, x INT) STRICT");
  Exec(session, "CREATE TRIGGER c6_bi BEFORE INSERT ON c6 BEGIN SELECT RAISE(IGNORE); END");
  Exec(session, "CREATE TRIGGER c6_bu BEFORE UPDATE ON c6 BEGIN SELECT RAISE(IGNORE); END");
  auto c6_ins = TryExec(session, "INSERT INTO c6 VALUES (1, 'not_int')");
  ASSERT_FALSE(c6_ins.has_value());
  EXPECT_EQ(ErrorCode::Constraint, c6_ins.error().code());
  Exec(session, "DROP TRIGGER c6_bi");
  Exec(session, "INSERT INTO c6 VALUES (1, 5)");
  auto c6_upd = TryExec(session, "UPDATE c6 SET x = 'not_int' WHERE id = 1");
  ASSERT_FALSE(c6_upd.has_value());
  EXPECT_EQ(ErrorCode::Constraint, c6_upd.error().code());

  // H1: INSERT DEFAULT VALUES ON CONFLICT rejected by parser.
  Exec(session, "CREATE TABLE h1(a INT PRIMARY KEY DEFAULT 1)");
  ASSERT_FALSE(
      TryExec(session, "INSERT INTO h1 DEFAULT VALUES ON CONFLICT DO NOTHING").has_value());

  // H2: DO UPDATE SET rejects aggregates and window functions at Prepare.
  Exec(session, "CREATE TABLE h2(id INTEGER PRIMARY KEY, v INT)");
  Exec(session, "INSERT INTO h2 VALUES (1, 10)");
  ASSERT_FALSE(
      TryExec(session, "INSERT INTO h2 VALUES (1, 20) ON CONFLICT(id) DO UPDATE SET v = sum(v)")
          .has_value());
  ASSERT_FALSE(
      TryExec(session,
              "INSERT INTO h2 VALUES (1, 20) ON CONFLICT(id) DO UPDATE SET v = count(*) OVER ()")
          .has_value());

  // H3: target WHERE validated, IPK with explicit COLLATE rejected, quoted identifiers normalized.
  ASSERT_FALSE(
      TryExec(session, "INSERT INTO h2 VALUES (1, 10) ON CONFLICT(id) WHERE nope = 1 DO NOTHING")
          .has_value());
  ASSERT_FALSE(
      TryExec(session,
              "INSERT INTO h2 VALUES (9, 10) ON CONFLICT(id) DO UPDATE SET v = 1 WHERE nope = 1")
          .has_value());
  ASSERT_FALSE(
      TryExec(session, "INSERT INTO h2 VALUES (1, 10) ON CONFLICT(id COLLATE nocase) DO NOTHING")
          .has_value());
  Exec(session, "CREATE TABLE h3(a INT, b INT)");
  Exec(session, "CREATE UNIQUE INDEX h3_u ON h3(\"a\")");
  Exec(session, "INSERT INTO h3 VALUES (1, 2)");
  Exec(session, "INSERT INTO h3 VALUES (1, 3) ON CONFLICT(a) WHERE b > 0 DO NOTHING");
  EXPECT_EQ((std::vector<std::string>{"1|2"}), QueryRows(session, "SELECT a, b FROM h3"));

  // H4: RETURNING runs AFTER Foreign Key CASCADE actions.
  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "CREATE TABLE h4p(id INTEGER PRIMARY KEY)");
  Exec(session,
       "CREATE TABLE h4c(id INTEGER PRIMARY KEY, pid INT REFERENCES h4p(id) ON DELETE CASCADE)");
  Exec(session, "INSERT INTO h4p VALUES (1)");
  Exec(session, "INSERT INTO h4c VALUES (10, 1)");
  EXPECT_EQ(
      (std::vector<std::string>{"1|0"}),
      QueryRows(session, "DELETE FROM h4p WHERE id = 1 RETURNING id, (SELECT COUNT(*) FROM h4c)"));

  // H5: UPSERT on view inside trigger rejected; invalid DO UPDATE inside trigger rejected even
  // without conflict.
  Exec(session, "CREATE TABLE h5src(x INT)");
  Exec(session, "CREATE TABLE h5base(id INTEGER PRIMARY KEY, x INT)");
  Exec(session, "CREATE VIEW h5v AS SELECT id, x FROM h5base");
  Exec(session,
       "CREATE TRIGGER h5vi INSTEAD OF INSERT ON h5v BEGIN INSERT INTO h5base VALUES (NEW.id, "
       "NEW.x); END");
  Exec(session,
       "CREATE TRIGGER h5tr AFTER INSERT ON h5src BEGIN INSERT INTO h5v VALUES (NEW.x, 1) ON "
       "CONFLICT DO NOTHING; END");
  ASSERT_FALSE(TryExec(session, "INSERT INTO h5src VALUES (1)").has_value());
  Exec(session, "DROP TRIGGER h5tr");
  Exec(session,
       "CREATE TRIGGER h5tr2 AFTER INSERT ON h5src BEGIN "
       "INSERT INTO h5base VALUES (NEW.x, 1) ON CONFLICT(id) DO UPDATE SET x = bogus_col; END");
  ASSERT_FALSE(TryExec(session, "INSERT INTO h5src VALUES (99)").has_value());

  // M2: DELETE ... RETURNING reads OLD.* snapshot captured before BEFORE DELETE trigger.
  Exec(session, "CREATE TABLE m2(id INTEGER PRIMARY KEY, x INT)");
  Exec(session, "INSERT INTO m2 VALUES (1, 10)");
  Exec(
      session,
      "CREATE TRIGGER m2_bd BEFORE DELETE ON m2 BEGIN UPDATE m2 SET x = 99 WHERE id = OLD.id; END");
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session, "DELETE FROM m2 WHERE id = 1 RETURNING id, x"));

  // M3: changes() deferred until RETURNING finishes (kDone) or Finalize().
  Exec(session, "CREATE TABLE m3(id INTEGER PRIMARY KEY, v INT)");
  Exec(session, "INSERT INTO m3 VALUES (1, 1)");
  EXPECT_EQ(1U, session.changes());
  {
    auto prep =
        Must(session.Prepare(Utf8View{"INSERT INTO m3 VALUES (2, 2), (3, 3) RETURNING id"}));
    ASSERT_EQ(WriteStep::Row, Must(prep.statement->Step()));
    EXPECT_EQ(1U, session.changes());  // Not yet published while iterating rows.
    ASSERT_EQ(WriteStep::Row, Must(prep.statement->Step()));
    ASSERT_EQ(WriteStep::Done, Must(prep.statement->Step()));
    EXPECT_EQ(2U, session.changes());  // Published on kDone.
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }
}

TEST(UpsertReturningStrict, NativeBytecodeUpsertEdgeCasesAndParity) {
  TempDatabase db{"native_upsert_parity"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  // 1. DO UPDATE enforces ABORT even under statement-level OR IGNORE / OR REPLACE and
  // column-level ON CONFLICT IGNORE / REPLACE.
  Exec(session, "CREATE TABLE t1(id INTEGER PRIMARY KEY, a INT UNIQUE, b INT NOT NULL DEFAULT 7)");
  Exec(session, "INSERT INTO t1 VALUES (1, 10, 5), (2, 20, 5)");
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session,
                    "INSERT OR IGNORE INTO t1 VALUES (1, 99, 5) ON CONFLICT(id) DO UPDATE SET a = "
                    "20")
                .error()
                .code());
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session,
                    "INSERT OR REPLACE INTO t1 VALUES (1, 99, 5) ON CONFLICT(id) DO UPDATE SET a = "
                    "20")
                .error()
                .code());
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session,
                    "INSERT OR IGNORE INTO t1 VALUES (1, 99, 5) ON CONFLICT(id) DO UPDATE SET b = "
                    "NULL")
                .error()
                .code());
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session,
                    "INSERT OR REPLACE INTO t1 VALUES (1, 99, 5) ON CONFLICT(id) DO UPDATE SET b = "
                    "NULL")
                .error()
                .code());
  EXPECT_EQ((std::vector<std::string>{"1|10|5", "2|20|5"}),
            QueryRows(session, "SELECT id, a, b FROM t1 ORDER BY id"));

  Exec(session,
       "CREATE TABLE t2(id INTEGER PRIMARY KEY, a INT UNIQUE ON CONFLICT IGNORE, "
       "b INT UNIQUE ON CONFLICT REPLACE, c INT NOT NULL ON CONFLICT REPLACE DEFAULT 42)");
  Exec(session, "INSERT INTO t2 VALUES (1, 10, 100, 5), (2, 20, 200, 5)");
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session,
                    "INSERT INTO t2 VALUES (1, 99, 999, 5) ON CONFLICT(id) DO UPDATE SET "
                    "a = 20")
                .error()
                .code());
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session,
                    "INSERT INTO t2 VALUES (1, 99, 999, 5) ON CONFLICT(id) DO UPDATE SET "
                    "b = 200")
                .error()
                .code());
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session,
                    "INSERT INTO t2 VALUES (1, 99, 999, 5) ON CONFLICT(id) DO UPDATE SET "
                    "c = NULL")
                .error()
                .code());
  EXPECT_EQ((std::vector<std::string>{"1|10|100|5", "2|20|200|5"}),
            QueryRows(session, "SELECT id, a, b, c FROM t2 ORDER BY id"));

  // 2. Statement-level OR REPLACE + targeted ON CONFLICT(code): targeted conflict runs DO UPDATE
  // before untargeted OR REPLACE; when targeted misses, untargeted OR REPLACE runs normally.
  Exec(session, "CREATE TABLE t_rep(id INTEGER PRIMARY KEY, code TEXT UNIQUE, val INT)");
  Exec(session, "INSERT INTO t_rep VALUES (1, 'A', 10), (2, 'B', 20)");
  Exec(session,
       "INSERT OR REPLACE INTO t_rep VALUES (1, 'B', 99) ON CONFLICT(code) DO UPDATE SET val = "
       "300");
  EXPECT_EQ((std::vector<std::string>{"1|A|10", "2|B|300"}),
            QueryRows(session, "SELECT id, code, val FROM t_rep ORDER BY id"));
  Exec(session,
       "INSERT OR REPLACE INTO t_rep VALUES (1, 'Z', 99) ON CONFLICT(code) DO UPDATE SET val = "
       "300");
  EXPECT_EQ((std::vector<std::string>{"1|Z|99", "2|B|300"}),
            QueryRows(session, "SELECT id, code, val FROM t_rep ORDER BY id"));

  // 3. Chained ON CONFLICT: constraint failure inside DO UPDATE never re-triggers a later clause.
  Exec(session, "CREATE TABLE ch(id INTEGER PRIMARY KEY, a INT UNIQUE, b INT UNIQUE, v INT)");
  Exec(session, "INSERT INTO ch VALUES (1, 10, 100, 1), (2, 20, 200, 2)");
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session,
                    "INSERT INTO ch VALUES (1, 99, 200, 3) "
                    "ON CONFLICT(id) DO UPDATE SET a = 20 ON CONFLICT(a) DO NOTHING")
                .error()
                .code());
  EXPECT_EQ((std::vector<std::string>{"1|10|100|1", "2|20|200|2"}),
            QueryRows(session, "SELECT id, a, b, v FROM ch ORDER BY id"));

  // 4. Target table named "excluded" and alias "AS excluded" shadow the excluded pseudo-table.
  Exec(session, "CREATE TABLE excluded(id INT PRIMARY KEY, v INT)");
  Exec(session, "INSERT INTO excluded VALUES (1, 10)");
  Exec(session, "INSERT INTO excluded VALUES (1, 20) ON CONFLICT(id) DO UPDATE SET v = excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|10"}), QueryRows(session, "SELECT id, v FROM excluded"));
  Exec(session,
       "INSERT INTO excluded VALUES (1, 30) "
       "ON CONFLICT(id) DO UPDATE SET v = main.excluded.v + excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|20"}), QueryRows(session, "SELECT id, v FROM excluded"));
  Exec(session, "CREATE TABLE t3(id INT PRIMARY KEY, v INT)");
  Exec(session, "INSERT INTO t3 VALUES (1, 10)");
  Exec(session,
       "INSERT INTO t3 AS excluded VALUES (1, 20) ON CONFLICT(id) DO UPDATE SET v = excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|10"}), QueryRows(session, "SELECT id, v FROM t3"));

  // 5. Partial unique index target WHERE with table alias + non-conflicting row outside predicate.
  Exec(session, "CREATE TABLE t4(id INT, b INT, v INT)");
  Exec(session, "CREATE UNIQUE INDEX t4u ON t4(id) WHERE b > 0");
  Exec(session, "INSERT INTO t4 VALUES (1, 5, 10)");
  Exec(session,
       "INSERT INTO t4 AS cur VALUES (1, 5, 20) ON CONFLICT(id) WHERE cur.b > 0 DO "
       "UPDATE SET v = cur.v + excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|5|30"}), QueryRows(session, "SELECT id, b, v FROM t4"));
  EXPECT_FALSE(TryExec(session,
                       "INSERT INTO t4 AS cur VALUES (1, 5, 1) ON CONFLICT(id) WHERE t4.b > 0 DO "
                       "NOTHING")
                   .has_value());
  Exec(session, "INSERT INTO t4 VALUES (1, -1, 99) ON CONFLICT(id) WHERE b > 0 DO NOTHING");
  EXPECT_EQ((std::vector<std::string>{"1|-1|99", "1|5|30"}),
            QueryRows(session, "SELECT id, b, v FROM t4 ORDER BY b"));

  // 6. last_insert_rowid() unchanged on DO UPDATE / DO NOTHING / rowid update; changes() accurate.
  Exec(session, "CREATE TABLE t5(id INTEGER PRIMARY KEY, k TEXT UNIQUE, v INT)");
  Exec(session, "INSERT INTO t5 VALUES (1, 'a', 10)");
  Exec(session, "INSERT INTO t5 VALUES (2, 'b', 20)");
  EXPECT_EQ(2, session.last_insert_rowid());
  Exec(session, "INSERT INTO t5 VALUES (1, 'x', 99) ON CONFLICT(id) DO UPDATE SET v = excluded.v");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(2, session.last_insert_rowid());
  Exec(session, "INSERT INTO t5 VALUES (1, 'x', 88) ON CONFLICT(id) DO NOTHING");
  EXPECT_EQ(0U, session.changes());
  EXPECT_EQ(2, session.last_insert_rowid());
  Exec(session, "INSERT INTO t5 VALUES (1, 'x', 77) ON CONFLICT(id) DO UPDATE SET v = 1 WHERE 0");
  EXPECT_EQ(0U, session.changes());
  EXPECT_EQ(2, session.last_insert_rowid());
  Exec(session,
       "INSERT INTO t5 VALUES (1, 'x', 77) ON CONFLICT(id) DO UPDATE SET id = 5, v = "
       "excluded.v");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(2, session.last_insert_rowid());
  EXPECT_EQ((std::vector<std::string>{"2|b|20", "5|a|77"}),
            QueryRows(session, "SELECT id, k, v FROM t5 ORDER BY id"));
  // Verify secondary index stayed consistent after rowid change in DO UPDATE.
  EXPECT_EQ((std::vector<std::string>{"5|a|77"}),
            QueryRows(session, "SELECT id, k, v FROM t5 WHERE k = 'a'"));
  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));

  // 7. AUTOINCREMENT + UPSERT DO NOTHING & DO UPDATE reading excluded.id.
  Exec(session, "CREATE TABLE t7(id INTEGER PRIMARY KEY AUTOINCREMENT, k TEXT UNIQUE, v INT)");
  Exec(session, "INSERT INTO t7(k, v) VALUES ('a', 1)");
  Exec(session, "INSERT INTO t7(k, v) VALUES ('a', 2) ON CONFLICT(k) DO NOTHING");
  EXPECT_EQ((std::vector<std::string>{"2"}),
            QueryRows(session, "SELECT seq FROM sqlite_sequence WHERE name = 't7'"));
  Exec(session,
       "INSERT INTO t7(k, v) VALUES ('a', 3) ON CONFLICT(k) DO UPDATE SET v = excluded.id");
  EXPECT_EQ((std::vector<std::string>{"1|a|3"}), QueryRows(session, "SELECT id, k, v FROM t7"));
  EXPECT_EQ((std::vector<std::string>{"3"}),
            QueryRows(session, "SELECT seq FROM sqlite_sequence WHERE name = 't7'"));

  // 8. Multi-row VALUES self-conflict + statement atomicity on mid-statement DO UPDATE failure.
  Exec(session, "CREATE TABLE mrow(id INTEGER PRIMARY KEY, v INT CHECK(v < 100))");
  Exec(session,
       "INSERT INTO mrow VALUES (1, 10), (1, 20), (1, 30) "
       "ON CONFLICT(id) DO UPDATE SET v = mrow.v + excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|60"}), QueryRows(session, "SELECT id, v FROM mrow"));
  Exec(session, "BEGIN");
  EXPECT_EQ(ErrorCode::Constraint, TryExec(session,
                                           "INSERT INTO mrow VALUES (2, 10), (1, 50) "
                                           "ON CONFLICT(id) DO UPDATE SET v = mrow.v + excluded.v")
                                       .error()
                                       .code());
  EXPECT_EQ((std::vector<std::string>{"1|60"}),
            QueryRows(session, "SELECT id, v FROM mrow ORDER BY id"));
  Exec(session, "COMMIT");

  // 9. Non-IPK excluded.rowid & target.rowid, REAL affinity, tuple SET, expression index, generated
  // columns (STORED + VIRTUAL), and STRICT DO UPDATE enforcement.
  Exec(session, "CREATE TABLE nonipk(k TEXT UNIQUE, v INT)");
  Exec(session, "INSERT INTO nonipk VALUES ('a', 10)");
  Exec(session,
       "INSERT INTO nonipk VALUES ('a', 20) "
       "ON CONFLICT(k) DO UPDATE SET v = excluded.rowid * 100 + nonipk.rowid");
  EXPECT_EQ((std::vector<std::string>{"1|a|201"}),
            QueryRows(session, "SELECT rowid, k, v FROM nonipk"));

  Exec(session, "CREATE TABLE expr_t(id INTEGER PRIMARY KEY, code TEXT, r REAL, a INT, b INT)");
  Exec(session, "CREATE UNIQUE INDEX expr_u ON expr_t(lower(code))");
  Exec(session, "INSERT INTO expr_t VALUES (1, 'AbC', 3, 10, 20)");
  Exec(session,
       "INSERT INTO expr_t VALUES (2, 'abc', 4, 5, 6) "
       "ON CONFLICT(lower(code)) DO UPDATE SET (a, b) = (expr_t.a + excluded.a, excluded.b), "
       "code = typeof(excluded.r) || ':' || typeof(expr_t.r)");
  EXPECT_EQ((std::vector<std::string>{"1|real:real|3.0|15|6"}),
            QueryRows(session, "SELECT id, code, r, a, b FROM expr_t"));

  Exec(session,
       "CREATE TABLE gen_s(id INTEGER PRIMARY KEY, a INT, "
       "v INT GENERATED ALWAYS AS (a * 2) VIRTUAL, "
       "s INT GENERATED ALWAYS AS (a + 10) STORED UNIQUE) STRICT");
  Exec(session, "INSERT INTO gen_s(id, a) VALUES (1, 5)");
  Exec(session,
       "INSERT INTO gen_s(id, a) VALUES (2, 5) ON CONFLICT(s) DO UPDATE SET a = excluded.v + "
       "gen_s.v");
  EXPECT_EQ((std::vector<std::string>{"1|20|40|30"}),
            QueryRows(session, "SELECT id, a, v, s FROM gen_s"));
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session,
                    "INSERT INTO gen_s(id, a) VALUES (1, 9) ON CONFLICT(id) DO UPDATE SET "
                    "a = 'bad'")
                .error()
                .code());
  EXPECT_EQ((std::vector<std::string>{"1|20|40|30"}),
            QueryRows(session, "SELECT id, a, v, s FROM gen_s"));

  // 10. Parameterized prepared UPSERT reused across Reset/Bind/Step + fallback paths (correlated
  // subquery in DO UPDATE, TEMP table with TEMP AFTER UPDATE trigger).
  Exec(session, "CREATE TABLE reuse_t(id INTEGER PRIMARY KEY, k INT, v INT)");
  Exec(session, "CREATE INDEX reuse_k ON reuse_t(k)");
  {
    auto prep = Must(session.Prepare(
        Utf8View{"INSERT INTO reuse_t VALUES (?1, ?2, ?3) "
                 "ON CONFLICT(id) DO UPDATE SET v = reuse_t.v + ?4 WHERE excluded.v > ?5"}));
    ASSERT_TRUE(prep.statement.has_value());
    for (int i = 0; i < 4; ++i) {
      ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(1)).has_value());
      ASSERT_TRUE(prep.statement->Bind(2, SqlValue::Integer(10)).has_value());
      ASSERT_TRUE(prep.statement->Bind(3, SqlValue::Integer(i == 2 ? 0 : 5)).has_value());
      ASSERT_TRUE(prep.statement->Bind(4, SqlValue::Integer(7)).has_value());
      ASSERT_TRUE(prep.statement->Bind(5, SqlValue::Integer(1)).has_value());
      ASSERT_EQ(WriteStep::Done, Must(prep.statement->Step()));
      ASSERT_TRUE(prep.statement->Reset().has_value());
    }
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }
  // Iteration 0: inserts (1, 10, 5); iter 1: +7 -> 12; iter 2: excluded.v=0<=1 skip; iter 3: +7->19
  EXPECT_EQ((std::vector<std::string>{"1|10|19"}),
            QueryRows(session, "SELECT id, k, v FROM reuse_t"));

  // Correlated subquery inside DO UPDATE still works via TriggeredMutation fallback.
  Exec(session, "CREATE TABLE ref_t(id INT, bonus INT)");
  Exec(session, "INSERT INTO ref_t VALUES (1, 100)");
  Exec(session,
       "INSERT INTO reuse_t VALUES (1, 10, 1) ON CONFLICT(id) DO UPDATE SET "
       "v = reuse_t.v + (SELECT bonus FROM ref_t WHERE ref_t.id = excluded.id)");
  EXPECT_EQ((std::vector<std::string>{"1|10|119"}),
            QueryRows(session, "SELECT id, k, v FROM reuse_t"));

  // TEMP table with TEMP UPDATE trigger still fires trigger on UPSERT DO UPDATE.
  Exec(session, "CREATE TEMP TABLE tmp_u(id INTEGER PRIMARY KEY, v INT)");
  Exec(session, "CREATE TEMP TABLE tmp_log(msg TEXT)");
  Exec(session,
       "CREATE TEMP TRIGGER tmp_u_au AFTER UPDATE ON tmp_u BEGIN "
       "INSERT INTO tmp_log VALUES('u:' || OLD.v || '->' || NEW.v); END");
  Exec(session, "INSERT INTO tmp_u VALUES (1, 10)");
  Exec(session, "INSERT INTO tmp_u VALUES (1, 25) ON CONFLICT(id) DO UPDATE SET v = excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|25"}), QueryRows(session, "SELECT id, v FROM tmp_u"));
  EXPECT_EQ((std::vector<std::string>{"u:10->25"}), QueryRows(session, "SELECT msg FROM tmp_log"));

  // Final on-disk B-tree integrity check across all tables & indexes.
  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(UpsertReturningStrict, NativeBytecodeUpsertReviewerParityRegressions) {
  TempDatabase db{"native_upsert_p0_regressions"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  // P0-1: NOT NULL must fire before UPSERT conflict probes even on indexless tables.
  Exec(session, "CREATE TABLE p01(id INTEGER PRIMARY KEY, a INT NOT NULL)");
  Exec(session, "INSERT INTO p01 VALUES (1, 10)");
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session, "INSERT INTO p01 VALUES (1, NULL) ON CONFLICT(id) DO NOTHING")
                .error()
                .code());
  EXPECT_EQ(
      ErrorCode::Constraint,
      TryExec(session, "INSERT INTO p01 VALUES (1, NULL) ON CONFLICT(id) DO UPDATE SET a = 20")
          .error()
          .code());
  EXPECT_EQ((std::vector<std::string>{"1|10"}), QueryRows(session, "SELECT id, a FROM p01"));

  // P0-2: excluded.* preserves raw storage classes on tables without indexes/CHECK/generated/STRICT
  // and applies RealAffinity (int -> real, leaving numeric text as text) upon DO UPDATE entry.
  Exec(session, "CREATE TABLE p02(id INTEGER PRIMARY KEY, i INT, r REAL, s TEXT, out TEXT)");
  Exec(session, "INSERT INTO p02 VALUES (1, 0, 0.0, '', '')");
  Exec(session,
       "INSERT INTO p02 VALUES (1, '42', '4', 42, '') "
       "ON CONFLICT(id) DO UPDATE SET out = "
       "typeof(excluded.i) || ',' || typeof(excluded.r) || ',' || typeof(excluded.s)");
  EXPECT_EQ((std::vector<std::string>{"text,text,integer"}),
            QueryRows(session, "SELECT out FROM p02 WHERE id = 1"));
  Exec(session,
       "INSERT INTO p02 VALUES (1, 1, 4, 'a', '') "
       "ON CONFLICT(id) DO UPDATE SET out = typeof(excluded.r)");
  EXPECT_EQ((std::vector<std::string>{"real"}),
            QueryRows(session, "SELECT out FROM p02 WHERE id = 1"));

  // P0-3: Omitted COLLATE in ON CONFLICT(col) matches indexes with explicit collation.
  Exec(session, "CREATE TABLE p03a(a TEXT, v INT)");
  Exec(session, "CREATE UNIQUE INDEX p03a_u ON p03a(a COLLATE NOCASE)");
  Exec(session, "INSERT INTO p03a VALUES ('a', 1)");
  Exec(session, "INSERT INTO p03a VALUES ('A', 2) ON CONFLICT(a) DO UPDATE SET v = excluded.v");
  EXPECT_EQ((std::vector<std::string>{"a|2"}), QueryRows(session, "SELECT a, v FROM p03a"));

  Exec(session, "CREATE TABLE p03b(a TEXT COLLATE NOCASE, v INT)");
  Exec(session, "CREATE UNIQUE INDEX p03b_u ON p03b(a COLLATE BINARY)");
  Exec(session, "INSERT INTO p03b VALUES ('a', 1)");
  Exec(session, "INSERT INTO p03b VALUES ('a', 2) ON CONFLICT(a) DO UPDATE SET v = excluded.v");
  EXPECT_EQ((std::vector<std::string>{"a|2"}), QueryRows(session, "SELECT a, v FROM p03b"));

  // P0-4: Qualified column targets, qualified expression targets, keyword-named columns in partial
  // WHERE, and schema-qualified alias in partial WHERE.
  Exec(session, "CREATE TABLE p04(id INTEGER PRIMARY KEY, a TEXT, v INT)");
  Exec(session, "CREATE UNIQUE INDEX p04_u ON p04(a)");
  Exec(session, "INSERT INTO p04 VALUES (1, 'x', 10)");
  Exec(session,
       "INSERT INTO p04 VALUES (2, 'x', 20) ON CONFLICT(p04.a) DO UPDATE SET v = "
       "excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|x|20"}), QueryRows(session, "SELECT id, a, v FROM p04"));
  Exec(session,
       "INSERT INTO p04 VALUES (2, 'x', 30) ON CONFLICT(main.p04.a) DO UPDATE SET v = excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|x|30"}), QueryRows(session, "SELECT id, a, v FROM p04"));
  Exec(session,
       "INSERT INTO p04 AS cur VALUES (1, 'y', 40) ON CONFLICT(cur.id) DO UPDATE SET v = "
       "excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|x|40"}), QueryRows(session, "SELECT id, a, v FROM p04"));
  EXPECT_FALSE(
      TryExec(session, "INSERT INTO p04 AS cur VALUES (2, 'x', 50) ON CONFLICT(p04.a) DO NOTHING")
          .has_value());

  Exec(session, "CREATE TABLE p04e(a TEXT, v INT)");
  Exec(session, "CREATE UNIQUE INDEX p04e_u ON p04e(lower(a))");
  Exec(session, "INSERT INTO p04e VALUES ('Ab', 1)");
  Exec(session,
       "INSERT INTO p04e VALUES ('ab', 2) ON CONFLICT(lower(p04e.a)) DO UPDATE SET v = excluded.v");
  EXPECT_EQ((std::vector<std::string>{"Ab|2"}), QueryRows(session, "SELECT a, v FROM p04e"));
  Exec(session,
       "INSERT INTO p04e AS cur VALUES ('AB', 3) "
       "ON CONFLICT(lower(cur.a)) DO UPDATE SET v = excluded.v");
  EXPECT_EQ((std::vector<std::string>{"Ab|3"}), QueryRows(session, "SELECT a, v FROM p04e"));

  Exec(session, "CREATE TABLE p04kw(a INT, key INT, v INT)");
  Exec(session, "CREATE UNIQUE INDEX p04kw_u ON p04kw(a) WHERE key > 0");
  Exec(session, "INSERT INTO p04kw VALUES (1, 5, 10)");
  Exec(session,
       "INSERT INTO p04kw AS cur VALUES (1, 5, 20) ON CONFLICT(a) WHERE cur.key > 0 DO UPDATE SET "
       "v = excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|5|20"}),
            QueryRows(session, "SELECT a, key, v FROM p04kw"));
  Exec(session,
       "INSERT INTO p04kw VALUES (1, 5, 30) ON CONFLICT(a) WHERE \"key\" > 0 DO UPDATE SET v = "
       "excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|5|30"}),
            QueryRows(session, "SELECT a, key, v FROM p04kw"));
  Exec(session,
       "INSERT INTO p04kw AS cur VALUES (1, 5, 40) ON CONFLICT(a) WHERE main.cur.key > 0 DO UPDATE "
       "SET v = excluded.v");
  EXPECT_EQ((std::vector<std::string>{"1|5|40"}),
            QueryRows(session, "SELECT a, key, v FROM p04kw"));

  // P0-5 & P1-1: Authorizer enforces SQLITE_READ on target.rowid (deny & ignore) and conflict
  // target columns.
  Exec(session, "CREATE TABLE p05(k TEXT UNIQUE, v INT)");
  Exec(session, "INSERT INTO p05 VALUES ('a', 10)");
  auto deny_rowid = [](void*, int action, const char* arg1, const char* arg2, const char*,
                       const char*) -> int {
    if (action == 20 && arg1 != nullptr && arg2 != nullptr && std::string_view{arg1} == "p05" &&
        std::string_view{arg2} == "rowid") {
      return 1;
    }
    return 0;
  };
  session.SetAuthorizer(deny_rowid, nullptr);
  EXPECT_FALSE(TryExec(session,
                       "INSERT INTO p05 VALUES ('a', 20) ON CONFLICT(k) DO UPDATE SET v = "
                       "p05.rowid")
                   .has_value());
  auto ignore_rowid = [](void*, int action, const char* arg1, const char* arg2, const char*,
                         const char*) -> int {
    if (action == 20 && arg1 != nullptr && arg2 != nullptr && std::string_view{arg1} == "p05" &&
        std::string_view{arg2} == "rowid") {
      return 2;
    }
    return 0;
  };
  session.SetAuthorizer(ignore_rowid, nullptr);
  Exec(session,
       "INSERT INTO p05 VALUES ('a', 20) ON CONFLICT(k) DO UPDATE SET v = COALESCE(p05.rowid, -1)");
  session.SetAuthorizer(nullptr, nullptr);
  EXPECT_EQ((std::vector<std::string>{"a|-1"}), QueryRows(session, "SELECT k, v FROM p05"));

  auto deny_k = [](void*, int action, const char* arg1, const char* arg2, const char*,
                   const char*) -> int {
    if (action == 20 && arg1 != nullptr && arg2 != nullptr && std::string_view{arg1} == "p05" &&
        std::string_view{arg2} == "k") {
      return 1;
    }
    return 0;
  };
  session.SetAuthorizer(deny_k, nullptr);
  EXPECT_FALSE(
      TryExec(session, "INSERT INTO p05 VALUES ('a', 99) ON CONFLICT(k) DO NOTHING").has_value());
  session.SetAuthorizer(nullptr, nullptr);

  // P0-6: TEMP DELETE triggers on untargeted REPLACE and TEMP FOREIGN KEY enforcement on UPSERT.
  Exec(session, "PRAGMA recursive_triggers = ON");
  Exec(session, "CREATE TEMP TABLE p06_t(id INTEGER PRIMARY KEY, k INT UNIQUE, v INT)");
  Exec(session, "CREATE TEMP TABLE p06_log(id INT)");
  Exec(session,
       "CREATE TEMP TRIGGER p06_ad AFTER DELETE ON p06_t BEGIN INSERT INTO p06_log VALUES(OLD.id); "
       "END");
  Exec(session, "INSERT INTO p06_t VALUES (1, 10, 5)");
  Exec(session,
       "INSERT OR REPLACE INTO p06_t VALUES (1, 99, 6) ON CONFLICT(k) DO UPDATE SET v = 1");
  EXPECT_EQ((std::vector<std::string>{"1"}), QueryRows(session, "SELECT id FROM p06_log"));

  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "CREATE TEMP TABLE p06_p(id INTEGER PRIMARY KEY)");
  Exec(session, "CREATE TEMP TABLE p06_c(id INTEGER PRIMARY KEY, pid INT REFERENCES p06_p(id))");
  Exec(session, "INSERT INTO p06_p VALUES (1)");
  Exec(session, "INSERT INTO p06_c VALUES (1, 1)");
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session,
                    "INSERT INTO p06_c VALUES (1, 999) ON CONFLICT(id) DO UPDATE SET pid = "
                    "excluded.pid")
                .error()
                .code());
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session, "UPDATE p06_c SET pid = 999 WHERE id = 1").error().code());
  EXPECT_EQ(ErrorCode::Constraint,
            TryExec(session, "DELETE FROM p06_p WHERE id = 1").error().code());
  EXPECT_EQ((std::vector<std::string>{"1|1"}), QueryRows(session, "SELECT id, pid FROM p06_c"));

  // P0-A: CTAS with LEFT JOIN over virtual generated column preserves NULL extension.
  Exec(session, "CREATE TABLE ctas_a(id INT)");
  Exec(session, "INSERT INTO ctas_a VALUES (1)");
  Exec(session,
       "CREATE TABLE ctas_b(id INT, x INT, v INT GENERATED ALWAYS AS (COALESCE(x, 99)) VIRTUAL)");
  Exec(session,
       "CREATE TABLE ctas_dst AS SELECT ctas_a.id, ctas_b.v FROM ctas_a LEFT JOIN ctas_b "
       "ON ctas_a.id = ctas_b.id");
  EXPECT_EQ((std::vector<std::string>{"1|NULL"}), QueryRows(session, "SELECT id, v FROM ctas_dst"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(UpsertReturningStrict, PrunedMutationColumnReadsAndMultiAssignInPlaceUpdate) {
  const TempDatabase db{"pruned_mutation_inplace_update"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  // 1. Multi-assignment UPDATE column pruning + in-place update + cross-column dependencies.
  Exec(session,
       "CREATE TABLE u_t(k INTEGER PRIMARY KEY, a INT NOT NULL, b INT NOT NULL, tag TEXT NOT "
       "NULL)");
  Exec(session, "BEGIN");
  for (int i = 1; i <= 40; ++i) {
    Exec(session, "INSERT INTO u_t VALUES(" + std::to_string(i) + ", " + std::to_string(i * 10) +
                      ", " + std::to_string(i * 100) + ", 'init_" + std::to_string(i) + "')");
  }
  Exec(session, "COMMIT");

  // Verify EXPLAIN prunes unused `tag` and IPK `k` reads for exact UPDATE & UPSERT.
  {
    const auto upd_explain =
        QueryRows(session, "EXPLAIN UPDATE u_t SET a = a + 1, tag = 'new' WHERE k = 5");
    int read_field_count = 0;
    for (const std::string& row : upd_explain) {
      if (row.find("|read_field|") != std::string::npos) {
        ++read_field_count;
      }
    }
    EXPECT_EQ(read_field_count, 2);  // Reads `a` (for a+1) and `b` (unmodified), NOT `tag` or `k`.
  }
  {
    const auto ups_explain =
        QueryRows(session,
                  "EXPLAIN INSERT INTO u_t(k, a, b, tag) VALUES(5, 1, 2, 'z') "
                  "ON CONFLICT(k) DO UPDATE SET a = u_t.a + excluded.a, b = excluded.b, "
                  "tag = excluded.tag");
    int read_field_count = 0;
    for (const std::string& row : ups_explain) {
      if (row.find("|read_field|") != std::string::npos) {
        ++read_field_count;
      }
    }
    EXPECT_EQ(read_field_count, 1);  // Reads ONLY `a`, NOT `k`, `b`, or `tag`.
  }
  {
    // Pure overwrite UPSERT needs ZERO target row reads and zero open_read.
    const auto pure_ups_explain = QueryRows(
        session,
        "EXPLAIN INSERT INTO u_t(k, a, b, tag) VALUES(5, 1, 2, 'z') "
        "ON CONFLICT(k) DO UPDATE SET a = excluded.a, b = excluded.b, tag = excluded.tag");
    int read_field_count = 0;
    int open_read_count = 0;
    for (const std::string& row : pure_ups_explain) {
      if (row.find("|read_field|") != std::string::npos) {
        ++read_field_count;
      }
      if (row.find("|open_read|") != std::string::npos) {
        ++open_read_count;
      }
    }
    EXPECT_EQ(read_field_count, 0);
    EXPECT_EQ(open_read_count, 0);
  }

  // Cross-column dependency: b = a + 1 must read OLD `a`, not newly written `a = 999`.
  Exec(session, "UPDATE u_t SET a = 999, b = a + 1, tag = 'dep1' WHERE k = 1");
  EXPECT_EQ((std::vector<std::string>{"1|999|11|dep1"}),
            QueryRows(session, "SELECT k, a, b, tag FROM u_t WHERE k = 1"));

  // Reverse order dependency: a = b + 1, b = 777 (safe in-place because a runs before b).
  Exec(session, "UPDATE u_t SET b = 777, a = b + 1, tag = 'dep2' WHERE k = 2");
  EXPECT_EQ((std::vector<std::string>{"2|201|777|dep2"}),
            QueryRows(session, "SELECT k, a, b, tag FROM u_t WHERE k = 2"));

  // Simultaneous swap: a = b, b = a (must NOT clobber `a` before reading it for `b`).
  Exec(session, "UPDATE u_t SET a = b, b = a WHERE k = 3");
  EXPECT_EQ((std::vector<std::string>{"3|300|30|init_3"}),
            QueryRows(session, "SELECT k, a, b, tag FROM u_t WHERE k = 3"));

  // Reference IPK `k` inside multi-column UPDATE.
  Exec(session, "UPDATE u_t SET a = k + 5, tag = 'ipk' WHERE k = 4");
  EXPECT_EQ((std::vector<std::string>{"4|9|400|ipk"}),
            QueryRows(session, "SELECT k, a, b, tag FROM u_t WHERE k = 4"));

  // One-pass range UPDATE + two-pass rowid-shifting UPDATE.
  Exec(session, "UPDATE u_t SET a = a + 1, tag = 'rng' WHERE k BETWEEN 5 AND 7");
  EXPECT_EQ((std::vector<std::string>{"5|51|500|rng", "6|61|600|rng", "7|71|700|rng"}),
            QueryRows(session, "SELECT k, a, b, tag FROM u_t WHERE k BETWEEN 5 AND 7 ORDER BY k"));
  Exec(session, "UPDATE u_t SET k = k + 100, a = a + 2, tag = 'shift' WHERE k = 8");
  EXPECT_EQ((std::vector<std::string>{"108|82|800|shift"}),
            QueryRows(session, "SELECT k, a, b, tag FROM u_t WHERE k = 108"));

  // 2. UPSERT DO UPDATE: pruned columns, pure overwrite, WHERE target ref, and rowid shift.
  Exec(session,
       "INSERT INTO u_t VALUES(5, 10, 999, 'ups1') "
       "ON CONFLICT(k) DO UPDATE SET a = u_t.a + excluded.a, b = excluded.b, tag = excluded.tag");
  EXPECT_EQ((std::vector<std::string>{"5|61|999|ups1"}),
            QueryRows(session, "SELECT k, a, b, tag FROM u_t WHERE k = 5"));

  Exec(session,
       "INSERT INTO u_t VALUES(6, 111, 222, 'pure') "
       "ON CONFLICT(k) DO UPDATE SET a = excluded.a, b = excluded.b, tag = excluded.tag");
  EXPECT_EQ((std::vector<std::string>{"6|111|222|pure"}),
            QueryRows(session, "SELECT k, a, b, tag FROM u_t WHERE k = 6"));

  // WHERE clause referencing overwritten target column `tag`: must read old `tag`!
  Exec(session,
       "INSERT INTO u_t VALUES(6, 0, 0, 'nope') "
       "ON CONFLICT(k) DO UPDATE SET tag = excluded.tag WHERE u_t.tag = 'mismatch'");
  EXPECT_EQ((std::vector<std::string>{"6|111|222|pure"}),
            QueryRows(session, "SELECT k, a, b, tag FROM u_t WHERE k = 6"));
  Exec(session,
       "INSERT INTO u_t VALUES(6, 0, 0, 'matched') "
       "ON CONFLICT(k) DO UPDATE SET tag = excluded.tag WHERE u_t.tag = 'pure'");
  EXPECT_EQ((std::vector<std::string>{"6|111|222|matched"}),
            QueryRows(session, "SELECT k, a, b, tag FROM u_t WHERE k = 6"));

  // 3. ALTER TABLE ADD COLUMN DEFAULT '42' missing-value affinity inside UPSERT DO UPDATE.
  Exec(session, "CREATE TABLE def_t(k INTEGER PRIMARY KEY, v INT)");
  Exec(session, "INSERT INTO def_t VALUES(1, 10)");
  Exec(session, "ALTER TABLE def_t ADD COLUMN c INTEGER DEFAULT '42'");
  Exec(session,
       "INSERT INTO def_t(k, v, c) VALUES(1, 5, 0) "
       "ON CONFLICT(k) DO UPDATE SET v = def_t.v + def_t.c, c = def_t.c");
  EXPECT_EQ((std::vector<std::string>{"1|52|42|integer"}),
            QueryRows(session, "SELECT k, v, c, typeof(c) FROM def_t WHERE k = 1"));

  // 4. Overflow payload (> 4KB page) UPDATE & UPSERT via unified TryPeekTableRowFast fallback.
  Exec(session, "CREATE TABLE ovf_t(k INTEGER PRIMARY KEY, v INT NOT NULL, big TEXT NOT NULL)");
  const std::string big1(6000, 'A');
  const std::string big2(6500, 'B');
  Exec(session, "INSERT INTO ovf_t VALUES(1, 10, '" + big1 + "')");
  Exec(session, "INSERT INTO ovf_t VALUES(2, 20, 'small')");
  Exec(session, "BEGIN");
  Exec(session, "UPDATE ovf_t SET v = v + 5 WHERE k = 1");
  Exec(session, "UPDATE ovf_t SET v = v + 1, big = '" + big2 + "' WHERE k = 2");
  Exec(session,
       "INSERT INTO ovf_t VALUES(1, 7, 'shrunk') "
       "ON CONFLICT(k) DO UPDATE SET v = ovf_t.v + excluded.v, big = excluded.big");
  Exec(session, "COMMIT");
  EXPECT_EQ((std::vector<std::string>{"1|22|6", "2|21|6500"}),
            QueryRows(session, "SELECT k, v, length(big) FROM ovf_t ORDER BY k"));

  // 5. Secondary, partial, and expression indexes + CHECK referencing IPK under pruned
  // UPDATE/UPSERT.
  Exec(session, "CREATE TABLE idx_t(k INTEGER PRIMARY KEY, a INT CHECK(k > 0), b TEXT, c INT)");
  Exec(session, "CREATE INDEX idx_t_a ON idx_t(a)");
  Exec(session, "CREATE INDEX idx_t_partial ON idx_t(b) WHERE c > 0");
  Exec(session, "CREATE INDEX idx_t_expr ON idx_t(a + c)");
  Exec(session, "INSERT INTO idx_t VALUES(1, 10, 'old', 1)");
  Exec(session, "UPDATE idx_t SET a = a + 5, b = 'mid', c = 2 WHERE k = 1");
  Exec(session,
       "INSERT INTO idx_t VALUES(1, 3, 'new', 0) "
       "ON CONFLICT(k) DO UPDATE SET a = idx_t.a + excluded.a, b = excluded.b, c = excluded.c");
  EXPECT_EQ((std::vector<std::string>{"1|18|new|0"}),
            QueryRows(session, "SELECT k, a, b, c FROM idx_t WHERE k = 1"));
  EXPECT_EQ((std::vector<std::string>{"1"}),
            QueryRows(session, "SELECT k FROM idx_t WHERE a = 18"));
  EXPECT_EQ((std::vector<std::string>{}),
            QueryRows(session, "SELECT k FROM idx_t WHERE b = 'mid' AND c > 0"));
  EXPECT_EQ((std::vector<std::string>{"1"}),
            QueryRows(session, "SELECT k FROM idx_t WHERE a + c = 18"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

}  // namespace
}  // namespace modern_sqlite
