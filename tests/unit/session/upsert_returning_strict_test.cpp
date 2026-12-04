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
      std::string s = std::to_string(value.real_value().value_or(0.0));
      while (s.size() > 3U && s.back() == '0' && s[s.size() - 2U] != '.') {
        s.pop_back();
      }
      return s;
    }
    case SqlValueType::kText:
      return std::string{value.text_value()->bytes()};
    case SqlValueType::kBlob:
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

    // Type violations fail with ErrorCode::kConstraint even under OR IGNORE!
    auto bad_int = TryExec(session, "INSERT INTO st(id, i) VALUES (3, 'not_an_int')");
    ASSERT_FALSE(bad_int.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, bad_int.error().code());

    auto bad_int_ignore = TryExec(session, "INSERT OR IGNORE INTO st(id, i) VALUES (3, 'nope')");
    ASSERT_FALSE(bad_int_ignore.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, bad_int_ignore.error().code());

    auto bad_real = TryExec(session, "INSERT INTO st(id, r) VALUES (3, 'abc')");
    ASSERT_FALSE(bad_real.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, bad_real.error().code());

    auto bad_text = TryExec(session, "INSERT INTO st(id, t) VALUES (3, X'0102')");
    ASSERT_FALSE(bad_text.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, bad_text.error().code());

    auto bad_blob = TryExec(session, "INSERT INTO st(id, b) VALUES (3, 'not_blob')");
    ASSERT_FALSE(bad_blob.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, bad_blob.error().code());

    // UPDATE also enforces STRICT types.
    auto bad_upd = TryExec(session, "UPDATE st SET i = 'bad' WHERE id = 1");
    ASSERT_FALSE(bad_upd.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, bad_upd.error().code());

    // Non-rowid PRIMARY KEY on STRICT table is implicitly NOT NULL.
    Exec(session, "CREATE TABLE spk(k INT PRIMARY KEY, v TEXT) STRICT");
    auto pk_null = TryExec(session, "INSERT INTO spk VALUES (NULL, 'x')");
    ASSERT_FALSE(pk_null.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, pk_null.error().code());
    Exec(session, "INSERT INTO spk VALUES (1, 'ok')");
  }

  // Reopen from disk preserves STRICT enforcement.
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    auto bad = TryExec(session, "INSERT INTO st(id, b) VALUES (10, 123)");
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, bad.error().code());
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
  EXPECT_EQ(ErrorCode::kConstraint, bad_fk.error().code());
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
      if (step == WriteStep::kDone) {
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
    ASSERT_EQ(WriteStep::kRow, Must(prep.statement->Step()));
    EXPECT_EQ(10, prep.statement->row()[0].integer_value().value_or(0));
    EXPECT_EQ(10, prep.statement->row()[1].integer_value().value_or(0));
    ASSERT_EQ(WriteStep::kDone, Must(prep.statement->Step()));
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
  EXPECT_EQ(ErrorCode::kConstraint, c1_fail.error().code());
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
  EXPECT_EQ(ErrorCode::kConstraint, c6_ins.error().code());
  Exec(session, "DROP TRIGGER c6_bi");
  Exec(session, "INSERT INTO c6 VALUES (1, 5)");
  auto c6_upd = TryExec(session, "UPDATE c6 SET x = 'not_int' WHERE id = 1");
  ASSERT_FALSE(c6_upd.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, c6_upd.error().code());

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
    ASSERT_EQ(WriteStep::kRow, Must(prep.statement->Step()));
    EXPECT_EQ(1U, session.changes());  // Not yet published while iterating rows.
    ASSERT_EQ(WriteStep::kRow, Must(prep.statement->Step()));
    ASSERT_EQ(WriteStep::kDone, Must(prep.statement->Step()));
    EXPECT_EQ(2U, session.changes());  // Published on kDone.
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }
}

}  // namespace
}  // namespace modern_sqlite
