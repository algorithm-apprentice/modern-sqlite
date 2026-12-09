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

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite {
namespace {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("modern-sqlite-expr-idx-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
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

std::string ExplainPlan(const std::filesystem::path& db_path, std::string_view sql) {
  NativeVfs vfs;
  auto btree = Must(BtreeDatabase::Open(vfs, db_path.string()));
  const Status began = btree->pager().BeginRead();
  if (!began.has_value()) {
    throw std::runtime_error(began.error().ToString());
  }
  const auto catalog = Must(LoadCatalog(*btree));
  const Status ended = btree->pager().EndRead();
  if (!ended.has_value()) {
    throw std::runtime_error(ended.error().ToString());
  }
  auto parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    throw std::runtime_error("parse failed");
  }
  auto bound = BindSelectStatement(std::move(*parsed->tree), catalog);
  if (!bound.has_value()) {
    throw std::runtime_error("bind failed: " + bound.error().detail);
  }
  auto logical = BuildLogicalPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error("logical plan failed");
  }
  auto physical = OptimizeLogicalPlan(std::move(*logical));
  if (!physical.has_value()) {
    throw std::runtime_error("optimize failed");
  }
  return ExplainPhysicalPlan(*physical);
}

TEST(ExpressionIndex, DdlValidationPragmaMetadataAndBackfill) {
  const TempDatabase db{"ddl_meta"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, a TEXT COLLATE NOCASE, b INT, doc TEXT)");
  Exec(session,
       "INSERT INTO t VALUES (1, 'Alice', 10, '{\"k\":\"x\"}'), (2, 'bob', 20, '{\"k\":\"y\"}'), "
       "(3, NULL, 30, NULL)");

  // Valid expression index shapes & backfill.
  Exec(session, "CREATE INDEX idx_lower ON t(lower(a))");
  Exec(session, "CREATE INDEX idx_expr_math ON t(b * 2 + 1 DESC)");
  Exec(session, "CREATE INDEX idx_json ON t(doc ->> '$.k')");
  Exec(session, "CREATE INDEX idx_cast ON t(CAST(b AS TEXT))");
  Exec(session, "CREATE INDEX idx_coll ON t((a || '!') COLLATE NOCASE)");
  Exec(session, "CREATE INDEX idx_const ON t(1 + 2)");
  Exec(session, "CREATE INDEX idx_bool ON t(TRUE)");
  Exec(session, "CREATE INDEX idx_null ON t(NULL)");
  Exec(session, "CREATE INDEX idx_ipk_expr ON t(id + 100)");
  Exec(session, "CREATE INDEX idx_paren_col ON t((a))");
  Exec(session, "CREATE INDEX idx_legacy_sq ON t('a')");

  // PRAGMA index_info / index_xinfo: cid = -2, name = NULL for expressions.
  EXPECT_EQ((std::vector<std::string>{"0|-2|NULL"}),
            QueryRows(session, "PRAGMA index_info('idx_lower')"));
  EXPECT_EQ((std::vector<std::string>{"0|-2|NULL|0|BINARY|1", "1|-1|NULL|0|BINARY|0"}),
            QueryRows(session, "PRAGMA index_xinfo('idx_lower')"));
  EXPECT_EQ((std::vector<std::string>{"0|-2|NULL|1|BINARY|1", "1|-1|NULL|0|BINARY|0"}),
            QueryRows(session, "PRAGMA index_xinfo('idx_expr_math')"));
  EXPECT_EQ((std::vector<std::string>{"0|-2|NULL|0|NOCASE|1", "1|-1|NULL|0|BINARY|0"}),
            QueryRows(session, "PRAGMA index_xinfo('idx_coll')"));
  EXPECT_EQ((std::vector<std::string>{"0|1|a|0|NOCASE|1", "1|-1|NULL|0|BINARY|0"}),
            QueryRows(session, "PRAGMA index_xinfo('idx_paren_col')"));
  EXPECT_EQ((std::vector<std::string>{"0|1|a|0|NOCASE|1", "1|-1|NULL|0|BINARY|0"}),
            QueryRows(session, "PRAGMA index_xinfo('idx_legacy_sq')"));

  // Invalid expression index shapes rejected cleanly without schema corruption.
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_param ON t(b + ?1)").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_subq ON t((SELECT 1))").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_agg ON t(count(b))").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_win ON t(sum(b) OVER ())").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_nondet ON t(random())").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_time ON t(CURRENT_TIMESTAMP)").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_qual ON t(t.a || 'x')").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_rowid ON t(rowid + 1)").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_oid ON t(oid + 1)").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_col ON t(missing + 1)").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_sq ON t('missing')").has_value());
  EXPECT_FALSE(
      TryExec(session, "CREATE INDEX bad_coll ON t(lower(a) COLLATE no_such_coll)").has_value());

  // UNIQUE expression index backfill fails on duplicate values and rolls back cleanly.
  Exec(session, "INSERT INTO t VALUES (4, 'ALICE', 40, NULL)");
  EXPECT_FALSE(TryExec(session, "CREATE UNIQUE INDEX uq_fail ON t(lower(a))").has_value());
  EXPECT_EQ((std::vector<std::string>{}), QueryRows(session, "PRAGMA index_info('uq_fail')"));

  // Delete duplicate, then UNIQUE expression index succeeds with multiple NULLs allowed.
  Exec(session, "DELETE FROM t WHERE id = 4");
  Exec(session, "INSERT INTO t VALUES (5, NULL, 50, NULL)");
  Exec(session, "CREATE UNIQUE INDEX uq_lower ON t(lower(a))");

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(ExpressionIndex, DmlMaintenanceUpdatesAndConflictResolution) {
  const TempDatabase db{"dml_conflicts"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE users(id INTEGER PRIMARY KEY, email TEXT, tag TEXT, score INT)");
  Exec(session, "CREATE UNIQUE INDEX idx_email ON users(lower(email))");
  Exec(session, "CREATE UNIQUE INDEX idx_tag ON users(upper(tag))");
  Exec(session, "CREATE INDEX idx_id_plus ON users(id + 10)");

  Exec(session, "INSERT INTO users VALUES (1, 'Alice@Ex.com', 'vip', 100)");
  Exec(session, "INSERT INTO users VALUES (2, 'Bob@Ex.com', 'std', 200)");
  Exec(session, "INSERT INTO users VALUES (3, NULL, NULL, 300)");
  Exec(session, "INSERT INTO users VALUES (4, NULL, NULL, 400)");

  // ABORT on duplicate expression value.
  EXPECT_FALSE(
      TryExec(session, "INSERT INTO users VALUES (5, 'alice@ex.com', 'new', 500)").has_value());

  // IGNORE skips conflicting row.
  Exec(session, "INSERT OR IGNORE INTO users VALUES (5, 'ALICE@EX.COM', 'new', 500)");
  EXPECT_EQ((std::vector<std::string>{"4"}), QueryRows(session, "SELECT count(*) FROM users"));

  // INSERT OR REPLACE hitting ONE unique expression index.
  Exec(session, "INSERT OR REPLACE INTO users VALUES (5, 'alice@ex.com', 'pro', 500)");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ((std::vector<std::string>{"2|Bob@Ex.com|std|200", "3|NULL|NULL|300", "4|NULL|NULL|400",
                                      "5|alice@ex.com|pro|500"}),
            QueryRows(session, "SELECT * FROM users ORDER BY id"));

  // INSERT OR REPLACE hitting TWO different rows across TWO unique expression indexes!
  Exec(session, "INSERT OR REPLACE INTO users VALUES (6, 'BOB@EX.COM', 'PRO', 600)");
  EXPECT_EQ(1U, session.changes());
  EXPECT_EQ(
      (std::vector<std::string>{"3|NULL|NULL|300", "4|NULL|NULL|400", "6|BOB@EX.COM|PRO|600"}),
      QueryRows(session, "SELECT * FROM users ORDER BY id"));

  // UPDATE modifying referenced column, unrelated column, NULL <-> non-NULL, and rowid!
  Exec(session, "UPDATE users SET score = 650 WHERE id = 6");
  Exec(session, "UPDATE users SET email = 'Carol@Ex.com' WHERE id = 3");
  Exec(session, "UPDATE users SET email = NULL WHERE id = 6");
  Exec(session, "UPDATE users SET rowid = 60 WHERE id = 6");

  // UPDATE OR REPLACE conflicting on expression index.
  Exec(session, "INSERT INTO users VALUES (7, 'dave@ex.com', 'beta', 700)");
  Exec(session, "UPDATE OR REPLACE users SET email = 'CAROL@EX.COM' WHERE id = 7");
  EXPECT_EQ(
      (std::vector<std::string>{"4|NULL|NULL|400", "7|CAROL@EX.COM|beta|700", "60|NULL|PRO|650"}),
      QueryRows(session, "SELECT * FROM users ORDER BY id"));

  // Verify index lookup after rowid & expression updates.
  EXPECT_EQ((std::vector<std::string>{"60"}),
            QueryRows(session, "SELECT id FROM users WHERE id + 10 = 70"));
  EXPECT_EQ((std::vector<std::string>{"7"}),
            QueryRows(session, "SELECT id FROM users WHERE lower(email) = 'carol@ex.com'"));

  // DELETE maintains all expression indexes cleanly.
  Exec(session, "DELETE FROM users WHERE id = 7");
  EXPECT_EQ((std::vector<std::string>{}),
            QueryRows(session, "SELECT id FROM users WHERE lower(email) = 'carol@ex.com'"));
  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(ExpressionIndex, OptimizerPlansCoveringSubstitutionOrderingAndAggregates) {
  const TempDatabase db{"opt_exec"};
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "CREATE TABLE items(id INTEGER PRIMARY KEY, a TEXT, b INT, doc TEXT)");
    Exec(session, "CREATE INDEX idx_ab ON items(lower(a), b * 2 DESC)");
    Exec(session, "CREATE INDEX idx_json ON items(doc ->> '$.kind')");
    Exec(session, "CREATE INDEX idx_bool ON items(b > 15)");
    Exec(session, "CREATE INDEX idx_case ON items(CASE WHEN b >= 20 THEN 'hi' ELSE 'lo' END)");
    Exec(session, "CREATE INDEX idx_coll ON items((a || '') COLLATE NOCASE)");

    Exec(session,
         "INSERT INTO items VALUES "
         "(1, 'Alpha', 10, '{\"kind\":\"book\"}'), "
         "(2, 'alpha', 30, '{\"kind\":\"pen\"}'), "
         "(3, 'Beta', 20, '{\"kind\":\"book\"}'), "
         "(4, 'Gamma', 5, '{\"kind\":\"toy\"}'), "
         "(5, NULL, NULL, NULL)");

    // Equality + covering expression substitution.
    EXPECT_EQ((std::vector<std::string>{"2|alpha|60", "1|alpha|20"}),
              QueryRows(session,
                        "SELECT id, lower(a), b * 2 FROM items WHERE lower(a) = 'alpha' "
                        "ORDER BY b * 2 DESC"));
    // Subexpression substitution inside larger expression.
    EXPECT_EQ((std::vector<std::string>{"alpha!|120", "alpha!|40"}),
              QueryRows(session,
                        "SELECT lower(a) || '!', (b * 2) + (b * 2) FROM items "
                        "WHERE lower(a) = 'alpha' ORDER BY b * 2 DESC"));
    // Non-covering (needs unindexed raw `a`).
    EXPECT_EQ((std::vector<std::string>{"Alpha", "alpha"}),
              QueryRows(session, "SELECT a FROM items WHERE lower(a) = 'alpha' ORDER BY id"));
    // Range (< excludes NULLs via implicit_null!), BETWEEN, IN, IS NULL.
    EXPECT_EQ((std::vector<std::string>{"alpha", "alpha", "beta"}),
              QueryRows(session,
                        "SELECT lower(a) FROM items WHERE lower(a) < 'gamma' "
                        "ORDER BY lower(a), id"));
    EXPECT_EQ((std::vector<std::string>{"beta", "gamma"}),
              QueryRows(session,
                        "SELECT lower(a) FROM items WHERE lower(a) BETWEEN 'b' AND 'h' "
                        "ORDER BY lower(a)"));
    EXPECT_EQ((std::vector<std::string>{"1|alpha", "2|alpha", "4|gamma"}),
              QueryRows(session,
                        "SELECT id, lower(a) FROM items WHERE lower(a) IN ('alpha', 'gamma') "
                        "ORDER BY id"));
    EXPECT_EQ((std::vector<std::string>{"5"}),
              QueryRows(session, "SELECT id FROM items WHERE lower(a) IS NULL"));
    // JSON arrow operator, boolean expression in WHERE/CASE, searched CASE.
    EXPECT_EQ((std::vector<std::string>{"1|book", "3|book"}),
              QueryRows(session,
                        "SELECT id, doc ->> '$.kind' FROM items WHERE doc ->> '$.kind' = 'book' "
                        "ORDER BY id"));
    EXPECT_EQ((std::vector<std::string>{"2", "3"}),
              QueryRows(session, "SELECT id FROM items WHERE b > 15 ORDER BY id"));
    EXPECT_EQ((std::vector<std::string>{"1|lo", "2|hi", "3|hi", "4|lo", "5|lo"}),
              QueryRows(session,
                        "SELECT id, CASE WHEN b >= 20 THEN 'hi' ELSE 'lo' END FROM items "
                        "ORDER BY id"));
    // Explicit COLLATE on expression index.
    EXPECT_EQ((std::vector<std::string>{"1|Alpha", "2|alpha"}),
              QueryRows(session,
                        "SELECT id, a FROM items WHERE (a || '') COLLATE NOCASE = 'ALPHA' "
                        "ORDER BY id"));
    EXPECT_EQ((std::vector<std::string>{"1|Alpha"}),
              QueryRows(session, "SELECT id, a FROM items WHERE a || '' = 'Alpha' ORDER BY id"));

    // ORDER BY with NULLS LAST / NULLS FIRST, MIN / MAX, GROUP BY, DISTINCT, WINDOW.
    EXPECT_EQ(
        (std::vector<std::string>{"alpha", "alpha", "beta", "gamma", "NULL"}),
        QueryRows(session, "SELECT lower(a) FROM items ORDER BY lower(a) ASC NULLS LAST, id"));
    EXPECT_EQ((std::vector<std::string>{"alpha"}),
              QueryRows(session, "SELECT min(lower(a)) FROM items"));
    EXPECT_EQ((std::vector<std::string>{"gamma"}),
              QueryRows(session, "SELECT max(lower(a)) FROM items"));
    EXPECT_EQ((std::vector<std::string>{"alpha"}),
              QueryRows(session, "SELECT min(lower(a)) FROM items WHERE lower(a) = 'alpha'"));
    EXPECT_EQ((std::vector<std::string>{"NULL|1", "alpha|2", "beta|1", "gamma|1"}),
              QueryRows(session,
                        "SELECT lower(a), count(*) FROM items GROUP BY lower(a) "
                        "ORDER BY lower(a)"));
    EXPECT_EQ((std::vector<std::string>{"NULL", "alpha", "beta", "gamma"}),
              QueryRows(session, "SELECT DISTINCT lower(a) FROM items ORDER BY lower(a)"));
    EXPECT_EQ((std::vector<std::string>{"NULL|1", "alpha|2", "alpha|3", "beta|4", "gamma|5"}),
              QueryRows(session,
                        "SELECT lower(a), row_number() OVER (ORDER BY lower(a), id) FROM items"));

    // Correlated subquery referencing non-covered column must stay non-covering & accurate.
    EXPECT_EQ((std::vector<std::string>{"1|ALPHA", "2|ALPHA"}),
              QueryRows(session,
                        "SELECT id, (SELECT upper(items.a)) FROM items "
                        "WHERE lower(a) = 'alpha' ORDER BY id"));

    EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
  }

  // Verify optimizer actually selected expression index plans!
  const std::string p1 =
      ExplainPlan(db.path(), "SELECT lower(a), b * 2 FROM items WHERE lower(a) = 'alpha'");
  EXPECT_NE(std::string::npos, p1.find("USING COVERING INDEX \"idx_ab\" (<expr>=?)")) << p1;

  const std::string p2 =
      ExplainPlan(db.path(), "SELECT doc ->> '$.kind' FROM items WHERE doc ->> '$.kind' = 'book'");
  EXPECT_NE(std::string::npos, p2.find("USING COVERING INDEX \"idx_json\" (<expr>=?)")) << p2;

  const std::string p3 = ExplainPlan(db.path(), "SELECT min(lower(a)) FROM items");
  EXPECT_NE(std::string::npos, p3.find("USING COVERING INDEX \"idx_ab\"")) << p3;

  const std::string p4 =
      ExplainPlan(db.path(), "SELECT id FROM items WHERE (a || '') COLLATE NOCASE = 'ALPHA'");
  EXPECT_NE(std::string::npos, p4.find("USING COVERING INDEX \"idx_coll\" (<expr>=?)")) << p4;
}

TEST(ExpressionIndex, AffinityAndJoinNullRowSemantics) {
  const TempDatabase db{"aff_join"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Affinity parity: CAST(a AS INT) has INTEGER affinity; a + 0 and +a have NONE affinity;
  // CAST(a AS REAL) preserves REAL storage type without integer compression mismatch.
  Exec(session, "CREATE TABLE u(id INTEGER PRIMARY KEY, a TEXT, n INT)");
  Exec(session, "INSERT INTO u VALUES (1, '010', 5), (2, '10', 5), (3, 'abc', 10)");
  Exec(session, "CREATE INDEX u_cast_i ON u(CAST(a AS INT))");
  Exec(session, "CREATE INDEX u_cast_r ON u(CAST(n AS REAL))");
  Exec(session, "CREATE INDEX u_add0 ON u(a + 0)");
  Exec(session, "CREATE INDEX u_uplus ON u(+a)");

  EXPECT_EQ((std::vector<std::string>{"1|integer", "2|integer"}),
            QueryRows(session,
                      "SELECT id, typeof(CAST(a AS INT)) FROM u WHERE CAST(a AS INT) = '10' "
                      "ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|integer", "2|integer"}),
            QueryRows(session,
                      "SELECT id, typeof(CAST(a AS INT)) FROM u WHERE CAST(a AS INT) = 10 "
                      "ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|real|5", "2|real|5"}),
            QueryRows(session,
                      "SELECT id, typeof(CAST(n AS REAL)), CAST(n AS REAL) FROM u "
                      "WHERE CAST(n AS REAL) = 5.0 ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{}),
            QueryRows(session, "SELECT id FROM u WHERE a + 0 = '10'"));
  EXPECT_EQ((std::vector<std::string>{"1", "2"}),
            QueryRows(session, "SELECT id FROM u WHERE a + 0 = 10 ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{}), QueryRows(session, "SELECT id FROM u WHERE +a = 10"));
  EXPECT_EQ((std::vector<std::string>{"2"}),
            QueryRows(session, "SELECT id FROM u WHERE +a = '10'"));

  // LEFT JOIN NULL-extended row safety: coalesce(t2.a, 'MISSING') MUST return 'MISSING', NOT NULL!
  Exec(session, "CREATE TABLE t1(id INTEGER PRIMARY KEY, k TEXT)");
  Exec(session, "CREATE TABLE t2(id INTEGER PRIMARY KEY, a TEXT)");
  Exec(session, "CREATE INDEX t2_coal ON t2(id, coalesce(a, 'MISSING'))");
  Exec(session, "CREATE INDEX t2_low ON t2(lower(a))");
  Exec(session, "INSERT INTO t1 VALUES (1, 'hello'), (2, 'none')");
  Exec(session, "INSERT INTO t2 VALUES (1, 'Hello')");

  EXPECT_EQ((std::vector<std::string>{"1|Hello", "2|MISSING"}),
            QueryRows(session,
                      "SELECT t1.id, coalesce(t2.a, 'MISSING') FROM t1 LEFT JOIN t2 "
                      "ON t1.id = t2.id ORDER BY t1.id"));
  EXPECT_EQ((std::vector<std::string>{"1|hello", "2|NULL"}),
            QueryRows(session,
                      "SELECT t1.id, lower(t2.a) FROM t1 LEFT JOIN t2 "
                      "ON lower(t2.a) = t1.k ORDER BY t1.id"));

  // Self-join on expression index.
  Exec(session, "INSERT INTO t2 VALUES (2, 'HELLO')");
  EXPECT_EQ((std::vector<std::string>{"1|2"}),
            QueryRows(session,
                      "SELECT a.id, b.id FROM t2 a JOIN t2 b "
                      "ON lower(a.a) = lower(b.a) AND a.id < b.id"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(ExpressionIndex, UpsertWithoutRowIdPartialGeneratedTriggersTempAlterAndMaintenance) {
  const TempDatabase db{"ecosystem"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // 1. UPSERT ON CONFLICT(lower(a)) & ON CONFLICT((a || '') COLLATE NOCASE) & RETURNING.
  Exec(session, "CREATE TABLE k(id INTEGER PRIMARY KEY, a TEXT, hits INT)");
  Exec(session, "CREATE UNIQUE INDEX k_la ON k(lower(a))");
  Exec(session, "CREATE UNIQUE INDEX k_ci ON k((a || '') COLLATE NOCASE)");
  Exec(session, "INSERT INTO k VALUES (1, 'Hello', 1)");
  EXPECT_EQ((std::vector<std::string>{"1|Hello|2"}),
            QueryRows(session,
                      "INSERT INTO k VALUES (2, 'HELLO', 1) ON CONFLICT(lower(a)) "
                      "DO UPDATE SET hits = k.hits + excluded.hits RETURNING *"));
  Exec(session,
       "INSERT INTO k VALUES (3, 'hello', 5) ON CONFLICT((a || '') COLLATE NOCASE) DO NOTHING");
  EXPECT_EQ((std::vector<std::string>{"1|Hello|2"}), QueryRows(session, "SELECT * FROM k"));

  // 2. Partial + expression UNIQUE index.
  Exec(session, "CREATE TABLE p(id INTEGER PRIMARY KEY, a TEXT, active INT)");
  Exec(session, "CREATE UNIQUE INDEX p_act ON p(lower(a)) WHERE active = 1");
  Exec(session, "INSERT INTO p VALUES (1, 'Foo', 1), (2, 'foo', 0), (3, 'FOO', 0)");
  EXPECT_FALSE(TryExec(session, "INSERT INTO p VALUES (4, 'fOo', 1)").has_value());
  Exec(session, "UPDATE p SET active = 0 WHERE id = 1");
  Exec(session, "UPDATE p SET active = 1 WHERE id = 2");
  EXPECT_EQ((std::vector<std::string>{"2|foo"}),
            QueryRows(session, "SELECT id, lower(a) FROM p WHERE active = 1 AND lower(a) = 'foo'"));

  // 3. WITHOUT ROWID table with expression index.
  Exec(session, "CREATE TABLE wr(k TEXT PRIMARY KEY, v INT) WITHOUT ROWID");
  Exec(session, "INSERT INTO wr VALUES ('Hello', 10), ('World', 20)");
  Exec(session, "CREATE INDEX wr_idx ON wr(lower(k), v + 1)");
  Exec(session, "INSERT INTO wr VALUES ('Alpha', 5)");
  Exec(session, "UPDATE wr SET v = 15 WHERE k = 'Hello'");
  Exec(session, "DELETE FROM wr WHERE k = 'World'");
  EXPECT_EQ((std::vector<std::string>{"Hello|hello|16"}),
            QueryRows(session, "SELECT k, lower(k), v + 1 FROM wr WHERE lower(k) = 'hello'"));
  EXPECT_EQ((std::vector<std::string>{"0|-2|NULL|0|BINARY|1", "1|-2|NULL|0|BINARY|1",
                                      "2|0|k|0|BINARY|0"}),
            QueryRows(session, "PRAGMA index_xinfo('wr_idx')"));

  // 4. Generated VIRTUAL + STORED columns inside expression index.
  Exec(session,
       "CREATE TABLE g(id INTEGER PRIMARY KEY, x INT, "
       "yv INT GENERATED ALWAYS AS (x * 2) VIRTUAL, "
       "ys INT GENERATED ALWAYS AS (x * 3) STORED)");
  Exec(session, "INSERT INTO g(id, x) VALUES (1, 5), (2, 10)");
  Exec(session, "CREATE INDEX g_vexpr ON g(yv + 1)");
  Exec(session, "CREATE UNIQUE INDEX g_sexpr ON g(ys + 1)");
  Exec(session, "INSERT INTO g(id, x) VALUES (3, 15)");
  Exec(session, "UPDATE g SET x = 20 WHERE id = 1");
  EXPECT_EQ((std::vector<std::string>{"1|41|61", "2|21|31", "3|31|46"}),
            QueryRows(session, "SELECT id, yv + 1, ys + 1 FROM g ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1"}),
            QueryRows(session, "SELECT id FROM g WHERE ys + 1 = 61"));

  // 5. Triggers + Foreign Keys + expression index.
  Exec(session, "PRAGMA foreign_keys = ON");
  Exec(session, "CREATE TABLE log(msg TEXT)");
  Exec(session, "CREATE TABLE parent(id INTEGER PRIMARY KEY, name TEXT)");
  Exec(session, "CREATE UNIQUE INDEX parent_low ON parent(lower(name))");
  Exec(session,
       "CREATE TRIGGER tr_ins AFTER INSERT ON parent "
       "BEGIN INSERT INTO log VALUES ('ins:' || lower(NEW.name)); END");
  Exec(session, "INSERT INTO parent VALUES (1, 'Root')");
  Exec(session, "INSERT OR REPLACE INTO parent VALUES (2, 'ROOT')");
  EXPECT_EQ((std::vector<std::string>{"2|ROOT"}), QueryRows(session, "SELECT * FROM parent"));
  EXPECT_EQ((std::vector<std::string>{"ins:root", "ins:root"}),
            QueryRows(session, "SELECT msg FROM log"));

  // 6. TEMP table with UNIQUE expression index + INSERT OR REPLACE.
  Exec(session, "CREATE TEMP TABLE tt(id INTEGER PRIMARY KEY, s TEXT)");
  Exec(session, "CREATE UNIQUE INDEX temp.tt_ls ON tt(lower(s))");
  Exec(session, "INSERT INTO tt VALUES (1, 'Abc')");
  Exec(session, "INSERT OR REPLACE INTO tt VALUES (2, 'ABC')");
  EXPECT_EQ((std::vector<std::string>{"2|ABC"}), QueryRows(session, "SELECT * FROM tt"));

  // 7. ALTER TABLE RENAME COLUMN rewrites expression index; DROP COLUMN rejects referenced col.
  Exec(session, "CREATE TABLE al(a INT, b INT, c INT)");
  Exec(session, "INSERT INTO al VALUES (1, 2, 3)");
  Exec(session, "CREATE INDEX al_sum ON al(a + b)");
  Exec(session, "ALTER TABLE al RENAME COLUMN a TO a2");
  EXPECT_EQ((std::vector<std::string>{"1|2|3"}),
            QueryRows(session, "SELECT * FROM al WHERE a2 + b = 3"));
  EXPECT_FALSE(TryExec(session, "ALTER TABLE al DROP COLUMN b").has_value());
  Exec(session, "ALTER TABLE al DROP COLUMN c");

  // 8. REINDEX, ANALYZE, VACUUM, PRAGMA integrity_check.
  Exec(session, "REINDEX");
  Exec(session, "ANALYZE");
  Exec(session, "VACUUM");
  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

TEST(ExpressionIndex, AdversarialReviewerRegressions) {
  const TempDatabase db{"reviewer_reg"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // Blocker 1: Covering expression index substitution MUST NOT drop SQLite subtypes ('J' = 74)
  // on subtype-producing builtins (->, json, json_extract, ...) or forwarding wrappers (coalesce,
  // ifnull, iif, CASE, nullif, min, max, likely).
  Exec(session, "CREATE TABLE sub(id INTEGER PRIMARY KEY, doc TEXT)");
  Exec(session, "INSERT INTO sub VALUES (1, '{\"a\":[1,2]}')");
  Exec(session, "CREATE INDEX sub_arrow ON sub(doc -> '$.a')");
  Exec(session, "CREATE INDEX sub_coal ON sub(coalesce(doc -> '$.a', '0'))");
  Exec(session, "CREATE INDEX sub_nullif ON sub(nullif(doc -> '$.a', 'zzz'))");
  Exec(session, "CREATE INDEX sub_plus ON sub(+(doc -> '$.a'))");
  Exec(session, "CREATE INDEX sub_cast ON sub(CAST(doc -> '$.a' AS TEXT))");

  ASSERT_TRUE(session
                  .RegisterScalarFunction(
                      "get_subtype", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                      [](const ScalarFunctionContext&, std::span<const SqlValue> args,
                         void*) -> Result<SqlValue> {
                        return SqlValue::Integer(args.empty() ? 0 : args[0].subtype());
                      })
                  .has_value());

  EXPECT_EQ((std::vector<std::string>{"74|[[1,2]]"}),
            QueryRows(session,
                      "SELECT get_subtype(doc -> '$.a'), json_array(doc -> '$.a') "
                      "FROM sub WHERE doc -> '$.a' = '[1,2]'"));
  EXPECT_EQ((std::vector<std::string>{"[[1,2]]"}),
            QueryRows(session, "SELECT json_group_array(doc -> '$.a') FROM sub"));
  EXPECT_EQ((std::vector<std::string>{"74|[[1,2]]"}),
            QueryRows(session,
                      "SELECT get_subtype(coalesce(doc -> '$.a', '0')), "
                      "json_array(coalesce(doc -> '$.a', '0')) FROM sub"));
  EXPECT_EQ((std::vector<std::string>{"74|[[1,2]]"}),
            QueryRows(session,
                      "SELECT get_subtype(nullif(doc -> '$.a', 'zzz')), "
                      "json_array(nullif(doc -> '$.a', 'zzz')) FROM sub"));
  EXPECT_EQ((std::vector<std::string>{"74|[[1,2]]"}),
            QueryRows(session,
                      "SELECT get_subtype(+(doc -> '$.a')), "
                      "json_array(+(doc -> '$.a')) FROM sub"));
  EXPECT_EQ((std::vector<std::string>{"74|[[1,2]]"}),
            QueryRows(session,
                      "SELECT get_subtype(CAST(doc -> '$.a' AS TEXT)), "
                      "json_array(CAST(doc -> '$.a' AS TEXT)) FROM sub"));

  // Blocker 2: Non-deterministic override of like()/glob() MUST be rejected in index expressions.
  Exec(session, "CREATE TABLE lkt(id INTEGER PRIMARY KEY, a TEXT)");
  ASSERT_TRUE(session
                  .RegisterScalarFunction(
                      "like", FunctionArity::Exact(2), FunctionDeterminism::NonDeterministic,
                      [](const ScalarFunctionContext&, std::span<const SqlValue>,
                         void*) -> Result<SqlValue> { return SqlValue::Integer(1); })
                  .has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_nondet_like ON lkt(a LIKE 'foo%')").has_value());
  // Restore deterministic like() for subsequent statements.
  ASSERT_TRUE(session
                  .RegisterScalarFunction(
                      "like", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                      [](const ScalarFunctionContext&, std::span<const SqlValue>,
                         void*) -> Result<SqlValue> { return SqlValue::Integer(1); })
                  .has_value());

  // Blocker 3: likelihood() second argument MUST be a floating-point literal in [0.0, 1.0].
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_lh0 ON lkt(likelihood(a, 0))").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_lh1 ON lkt(likelihood(a, 1))").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX bad_lhx ON lkt(likelihood(a, 0x5))").has_value());
  Exec(session, "CREATE INDEX ok_lh ON lkt(likelihood(a, 0.5))");

  // Blocker 4: if(...) alias and 4-arg even-arity iif(...) MUST be accepted and matched.
  Exec(session, "CREATE TABLE ti(id INTEGER PRIMARY KEY, a INT)");
  Exec(session, "INSERT INTO ti VALUES (1, 1), (2, 2), (3, 3)");
  Exec(session, "CREATE INDEX ti_if ON ti(if(a > 1, 1, 0))");
  Exec(session, "CREATE INDEX ti_iif4 ON ti(iif(a = 1, 'one', a = 2, 'two'))");
  EXPECT_EQ((std::vector<std::string>{"2|1", "3|1"}),
            QueryRows(session,
                      "SELECT id, if(a > 1, 1, 0) FROM ti WHERE if(a > 1, 1, 0) = 1 "
                      "ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"2|two"}),
            QueryRows(session,
                      "SELECT id, iif(a = 1, 'one', a = 2, 'two') FROM ti "
                      "WHERE iif(a = 1, 'one', a = 2, 'two') = 'two'"));

  // Blocker 5: UPSERT ON CONFLICT(expr) without explicit COLLATE matches non-BINARY expr index,
  // while explicit COLLATE BINARY does NOT match NOCASE expr index.
  Exec(session, "CREATE TABLE u2(id INTEGER PRIMARY KEY, a TEXT)");
  Exec(session, "CREATE UNIQUE INDEX u2_expr ON u2((a || '') COLLATE NOCASE)");
  Exec(session, "INSERT INTO u2 VALUES (1, 'Hello')");
  Exec(session,
       "INSERT INTO u2 VALUES (2, 'HELLO') ON CONFLICT(a || '') DO UPDATE SET a = 'MATCHED'");
  EXPECT_EQ((std::vector<std::string>{"1|MATCHED"}), QueryRows(session, "SELECT * FROM u2"));
  EXPECT_FALSE(TryExec(session,
                       "INSERT INTO u2 VALUES (3, 'matched') "
                       "ON CONFLICT((a || '') COLLATE BINARY) DO NOTHING")
                   .has_value());

  // Minor #1: Triggered INSERT OR REPLACE with omitted IPK and UNIQUE expression index on IPK.
  Exec(session, "CREATE TABLE tr_ipk(id INTEGER PRIMARY KEY, v TEXT)");
  Exec(session, "CREATE UNIQUE INDEX tr_ipk_mod ON tr_ipk(id % 2)");
  Exec(session, "CREATE TABLE tr_log(x INT)");
  Exec(session,
       "CREATE TRIGGER tr_ipk_ins AFTER INSERT ON tr_ipk "
       "BEGIN INSERT INTO tr_log VALUES (NEW.id); END");
  Exec(session, "INSERT INTO tr_ipk(id, v) VALUES (1, 'a'), (2, 'b')");
  Exec(session, "INSERT OR REPLACE INTO tr_ipk(v) VALUES ('c')");
  EXPECT_EQ((std::vector<std::string>{"2|b", "3|c"}),
            QueryRows(session, "SELECT * FROM tr_ipk ORDER BY id"));

  // Multi-row INSERT OR REPLACE with conflicts across rows + UPDATE OR REPLACE with ADD COLUMN
  // DEFAULT + REAL column + unaffected ordinary index + IN expression index + DESC MIN/MAX.
  Exec(session, "CREATE TABLE mr(id INTEGER PRIMARY KEY, k TEXT, r REAL, u INT)");
  Exec(session, "CREATE UNIQUE INDEX mr_lk ON mr(lower(k))");
  Exec(session, "CREATE INDEX mr_u ON mr(u)");
  Exec(session, "CREATE INDEX mr_in ON mr(u IN (1, 2, 3))");
  Exec(session, "CREATE INDEX mr_desc ON mr(lower(k) DESC)");
  Exec(session, "INSERT INTO mr VALUES (1, 'One', 1.5, 1), (2, 'Two', 2.0, 2)");
  Exec(session, "ALTER TABLE mr ADD COLUMN extra TEXT DEFAULT 'def'");
  Exec(session,
       "INSERT OR REPLACE INTO mr(id, k, r, u) VALUES (3, 'ONE', 3.0, 3), (4, 'TWO', 4.0, 4), "
       "(5, 'one', 5.0, 1)");
  EXPECT_EQ((std::vector<std::string>{"4|TWO|4|4|def", "5|one|5|1|def"}),
            QueryRows(session, "SELECT * FROM mr ORDER BY id"));
  Exec(session, "UPDATE OR REPLACE mr SET k = 'two' WHERE id = 5");
  EXPECT_EQ((std::vector<std::string>{"5|two|5|1|def"}),
            QueryRows(session, "SELECT * FROM mr ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"5"}),
            QueryRows(session, "SELECT id FROM mr WHERE u IN (1, 2, 3)"));
  EXPECT_EQ((std::vector<std::string>{"two|two"}),
            QueryRows(session, "SELECT min(lower(k)), max(lower(k)) FROM mr"));
  Exec(session, "INSERT INTO mr(id, k, r, u) VALUES (6, NULL, 6.0, 9)");
  EXPECT_EQ((std::vector<std::string>{"NULL"}),
            QueryRows(session, "SELECT min(lower(k)) FROM mr WHERE lower(k) IS NULL"));

  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA integrity_check"));
}

}  // namespace
}  // namespace modern_sqlite
