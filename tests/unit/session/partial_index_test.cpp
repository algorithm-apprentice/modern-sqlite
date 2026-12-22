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
        ("modern-sqlite-partial-idx-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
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
      std::array<char, 64> buf{};
      static_cast<void>(
          std::snprintf(buf.data(), buf.size(), "%.6g", value.real_value().value_or(0.0)));
      return std::string{buf.data()};
    }
    case SqlValueType::Text: {
      const auto text = value.text_value();
      return text.has_value() ? std::string{text->bytes()} : std::string{};
    }
    case SqlValueType::Blob: {
      const auto blob = value.blob_value();
      return "BLOB(" + std::to_string(blob.has_value() ? blob->size_bytes() : 0U) + ")";
    }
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

[[nodiscard]] std::string ExplainPlanText(const std::filesystem::path& db_path,
                                          std::string_view sql) {
  NativeVfs vfs;
  auto btree = Must(BtreeDatabase::Open(vfs, db_path.string()));
  const Status began = btree->pager().BeginRead();
  if (!began.has_value()) {
    throw std::runtime_error(began.error().ToString());
  }
  auto catalog = Must(LoadCatalog(*btree));
  const Status ended = btree->pager().EndRead();
  if (!ended.has_value()) {
    throw std::runtime_error(ended.error().ToString());
  }
  auto parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    throw std::runtime_error("parse failed in ExplainPlanText: " + std::string{sql});
  }
  auto bound = BindSelectStatement(std::move(*parsed->tree), catalog);
  if (!bound.has_value()) {
    throw std::runtime_error("bind failed in ExplainPlanText: " + bound.error().detail);
  }
  auto logical = BuildLogicalPlan(std::move(*bound));
  if (!logical.has_value()) {
    throw std::runtime_error("logical plan failed in ExplainPlanText: " + logical.error().detail);
  }
  auto physical = OptimizeLogicalPlan(std::move(*logical));
  if (!physical.has_value()) {
    throw std::runtime_error("physical plan failed in ExplainPlanText: " + physical.error().detail);
  }
  return ExplainPhysicalPlan(*physical);
}

void AssertIntegrityOk(WriteSession& session) {
  const auto res = QueryRows(session, "PRAGMA integrity_check");
  ASSERT_EQ(1U, res.size());
  EXPECT_EQ("ok", res[0]);
}

TEST(PartialIndexTest, CreateBackfillUniqueAndDmlTransitions) {
  TempDatabase db{"dml"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, code TEXT, active INT, val INT)");
  Exec(session,
       "INSERT INTO t VALUES "
       "(1, 'dup', 0, 10), "
       "(2, 'dup', 0, 20), "
       "(3, 'dup', NULL, 30), "
       "(4, 'dup', 1, 40), "
       "(5, 'ok', 1, 50)");

  // UNIQUE partial index allows duplicates where active != 1 or active IS NULL,
  // while enforcing uniqueness where active = 1.
  Exec(session, "CREATE UNIQUE INDEX idx_active_code ON t(code) WHERE active = 1");
  Exec(session, "CREATE INDEX idx_val_pos ON t(val) WHERE val > 25");
  AssertIntegrityOk(session);

  // Duplicate active code must fail.
  EXPECT_FALSE(TryExec(session, "INSERT INTO t VALUES (6, 'dup', 1, 60)").has_value());
  // Inactive or NULL duplicate code must succeed.
  Exec(session, "INSERT INTO t VALUES (6, 'dup', 0, 60)");
  Exec(session, "INSERT INTO t VALUES (7, 'dup', NULL, 70)");
  AssertIntegrityOk(session);

  // UPDATE transitions:
  // 1) false -> true with conflicting key must fail cleanly without corrupting index.
  EXPECT_FALSE(TryExec(session, "UPDATE t SET active = 1 WHERE id = 1").has_value());
  AssertIntegrityOk(session);
  // 2) true -> false removes from partial index, allowing another row to take the key.
  Exec(session, "UPDATE t SET active = 0 WHERE id = 4");
  Exec(session, "UPDATE t SET active = 1 WHERE id = 1");
  AssertIntegrityOk(session);
  // 3) UPDATE of unrelated column when predicate is true/false keeps index consistent.
  Exec(session, "UPDATE t SET val = 99 WHERE id = 1");
  Exec(session, "UPDATE t SET val = 5 WHERE id = 5");
  AssertIntegrityOk(session);
  // 4) UPDATE changing rowid updates partial index rowid suffix.
  Exec(session, "UPDATE t SET id = 40 WHERE id = 1");
  AssertIntegrityOk(session);
  // 5) INSERT OR IGNORE / INSERT OR REPLACE with partial unique index.
  Exec(session, "INSERT OR IGNORE INTO t VALUES (8, 'dup', 1, 80)");
  EXPECT_EQ(
      (std::vector<std::string>{"40|dup|1|99"}),
      QueryRows(session, "SELECT id, code, active, val FROM t WHERE code = 'dup' AND active = 1"));
  Exec(session, "INSERT OR REPLACE INTO t VALUES (9, 'dup', 1, 90)");
  EXPECT_EQ(
      (std::vector<std::string>{"9|dup|1|90"}),
      QueryRows(session, "SELECT id, code, active, val FROM t WHERE code = 'dup' AND active = 1"));
  AssertIntegrityOk(session);
  // 6) UPDATE OR REPLACE onto conflicting active key.
  Exec(session, "INSERT INTO t VALUES (10, 'other', 1, 100)");
  Exec(session, "UPDATE OR REPLACE t SET code = 'dup' WHERE id = 10");
  EXPECT_EQ(
      (std::vector<std::string>{"10|dup|1|100"}),
      QueryRows(session, "SELECT id, code, active, val FROM t WHERE code = 'dup' AND active = 1"));
  AssertIntegrityOk(session);
  // 7) DELETE rows both matching and not matching partial predicates (exact + scan).
  Exec(session, "DELETE FROM t WHERE id = 2");
  Exec(session, "DELETE FROM t WHERE id = 10");
  Exec(session, "DELETE FROM t WHERE val > 40");
  AssertIntegrityOk(session);

  // Verify PRAGMA index_list reports partial = 1.
  const auto idx_list = QueryRows(session, "PRAGMA index_list(t)");
  ASSERT_EQ(2U, idx_list.size());
  for (const std::string& row : idx_list) {
    EXPECT_TRUE(row.ends_with("|1")) << row;
  }
}

TEST(PartialIndexTest, OptimizerImplicationAndNonImplicationParity) {
  TempDatabase db{"opt"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session,
       "CREATE TABLE items("
       "id INTEGER PRIMARY KEY, "
       "a INT, "
       "b INT, "
       "s TEXT, "
       "nc TEXT COLLATE NOCASE)");
  Exec(session,
       "INSERT INTO items VALUES "
       "(1, NULL, 10, 'alpha', 'Foo'), "
       "(2, 0,    20, 'beta',  'foo'), "
       "(3, 1,    30, 'gamma', 'FOO'), "
       "(4, 5,    40, 'delta', 'bar'), "
       "(5, 10,   50, 'eps',   'BAR'), "
       "(6, 20,   60, NULL,    NULL), "
       "(7, -5,   70, 'zeta',  'baz'), "
       "(8, 2,    80, 'eta',   'qux')");

  Exec(session, "CREATE INDEX idx_a_nn ON items(a) WHERE a IS NOT NULL");
  Exec(session, "CREATE INDEX idx_a_gt3 ON items(b) WHERE a > 3");
  Exec(session, "CREATE INDEX idx_b_range ON items(id) WHERE b BETWEEN 20 AND 60");
  Exec(session, "CREATE INDEX idx_s_null ON items(id) WHERE s IS NULL");
  Exec(session, "CREATE INDEX idx_a_in ON items(b) WHERE a IN (1, 5, 10)");
  Exec(session, "CREATE INDEX idx_len ON items(id) WHERE length(s) > 4");
  Exec(session, "CREATE INDEX idx_a_not_true ON items(b) WHERE a IS NOT TRUE");
  Exec(session, "CREATE INDEX idx_nc_bin ON items(id) WHERE s = 'alpha'");
  AssertIntegrityOk(session);

  // Reject non-deterministic functions like random() in partial index WHERE at session level.
  EXPECT_FALSE(
      TryExec(session, "CREATE INDEX idx_bad_rnd ON items(a) WHERE a > random()").has_value());
  EXPECT_FALSE(TryExec(session, "CREATE INDEX idx_bad_param ON items(a) WHERE a = ?1").has_value());

  const auto check_parity = [&](std::string_view indexed_sql, std::string_view unindexed_sql,
                                std::string_view expected_plan_substr, bool must_contain) {
    const auto plan = ExplainPlanText(db.path(), indexed_sql);
    if (must_contain) {
      EXPECT_NE(std::string::npos, plan.find(expected_plan_substr))
          << "SQL: " << indexed_sql << "\nPlan:\n"
          << plan;
    } else {
      EXPECT_EQ(std::string::npos, plan.find(expected_plan_substr))
          << "SQL: " << indexed_sql << "\nPlan:\n"
          << plan;
    }
    EXPECT_EQ(QueryRows(session, unindexed_sql), QueryRows(session, indexed_sql))
        << "Mismatch for SQL: " << indexed_sql;
  };

  // Implied cases:
  check_parity("SELECT id FROM items WHERE a = 5 ORDER BY id",
               "SELECT id FROM items NOT INDEXED WHERE a = 5 ORDER BY id", "idx_a_nn", true);
  check_parity("SELECT b FROM items WHERE a > 5 ORDER BY b",
               "SELECT b FROM items NOT INDEXED WHERE a > 5 ORDER BY b", "idx_a_gt3", true);
  check_parity("SELECT b FROM items WHERE a >= 10 ORDER BY b",
               "SELECT b FROM items NOT INDEXED WHERE a >= 10 ORDER BY b", "idx_a_gt3", true);
  check_parity("SELECT id FROM items WHERE b BETWEEN 30 AND 50 ORDER BY id",
               "SELECT id FROM items NOT INDEXED WHERE b BETWEEN 30 AND 50 ORDER BY id",
               "idx_b_range", true);
  check_parity("SELECT id FROM items WHERE s IS NULL ORDER BY id",
               "SELECT id FROM items NOT INDEXED WHERE s IS NULL ORDER BY id", "idx_s_null", true);
  // Both idx_a_nn (via IN/OR-to-IN seek) and idx_a_in are implied; verify parity and explicit hint.
  check_parity("SELECT b FROM items WHERE a IN (5, 10) ORDER BY b",
               "SELECT b FROM items NOT INDEXED WHERE a IN (5, 10) ORDER BY b", "idx_a_", true);
  check_parity("SELECT b FROM items WHERE a = 1 OR a = 5 ORDER BY b",
               "SELECT b FROM items NOT INDEXED WHERE a = 1 OR a = 5 ORDER BY b", "idx_a_", true);
  check_parity("SELECT b FROM items INDEXED BY idx_a_in WHERE a IN (5, 10) ORDER BY b",
               "SELECT b FROM items NOT INDEXED WHERE a IN (5, 10) ORDER BY b", "idx_a_in", true);
  check_parity("SELECT b FROM items INDEXED BY idx_a_in WHERE a = 1 OR a = 5 ORDER BY b",
               "SELECT b FROM items NOT INDEXED WHERE a = 1 OR a = 5 ORDER BY b", "idx_a_in", true);
  EXPECT_FALSE(
      TryExec(session, "SELECT b FROM items INDEXED BY idx_a_in WHERE a IN (5, 99)").has_value());
  check_parity("SELECT id FROM items WHERE length(s) > 4 ORDER BY id",
               "SELECT id FROM items NOT INDEXED WHERE length(s) > 4 ORDER BY id", "idx_len", true);

  // Non-implied / soundness guard cases (MUST NOT falsely pick partial index):
  // 1) a > 1 does NOT imply a > 3.
  check_parity("SELECT b FROM items WHERE a > 1 ORDER BY b",
               "SELECT b FROM items NOT INDEXED WHERE a > 1 ORDER BY b", "idx_a_gt3", false);
  // 2) a = 2 does NOT imply `a IS NOT TRUE` (2 IS TRUE -> 2 IS NOT TRUE is FALSE!).
  check_parity("SELECT b FROM items WHERE a = 2 ORDER BY b",
               "SELECT b FROM items NOT INDEXED WHERE a = 2 ORDER BY b", "idx_a_not_true", false);
  // 3) s = 'ALPHA' COLLATE NOCASE does NOT imply BINARY `s = 'alpha'`.
  check_parity("SELECT id FROM items WHERE s = 'ALPHA' COLLATE NOCASE ORDER BY id",
               "SELECT id FROM items NOT INDEXED WHERE s = 'ALPHA' COLLATE NOCASE ORDER BY id",
               "idx_nc_bin", false);
  // 4) Unfiltered SELECT min(a) / count(*) MUST NOT use partial index idx_a_nn / idx_a_gt3.
  check_parity("SELECT count(*) FROM items", "SELECT count(*) FROM items NOT INDEXED", "idx_",
               false);
  // Note: min(a) ignores NULLs in SQL, wait — SQLite still checks table unless WHERE a IS NOT NULL.
  check_parity("SELECT min(b) FROM items", "SELECT min(b) FROM items NOT INDEXED", "idx_a_gt3",
               false);

  // Explicit INDEXED BY on SELECT / UPDATE / DELETE:
  EXPECT_TRUE(TryExec(session, "SELECT b FROM items INDEXED BY idx_a_gt3 WHERE a > 4").has_value());
  EXPECT_FALSE(
      TryExec(session, "SELECT b FROM items INDEXED BY idx_a_gt3 WHERE a > 1").has_value());
  EXPECT_TRUE(TryExec(session, "UPDATE items INDEXED BY idx_a_gt3 SET b = b + 1 WHERE a >= 10")
                  .has_value());
  EXPECT_FALSE(
      TryExec(session, "UPDATE items INDEXED BY idx_a_gt3 SET b = b + 1 WHERE a >= 1").has_value());
  EXPECT_TRUE(
      TryExec(session, "DELETE FROM items INDEXED BY idx_s_null WHERE s IS NULL").has_value());
  EXPECT_FALSE(
      TryExec(session, "DELETE FROM items INDEXED BY idx_s_null WHERE s IS NOT NULL").has_value());
  AssertIntegrityOk(session);
}

TEST(PartialIndexTest, OuterJoinSafetyOnVsWhere) {
  TempDatabase db{"outerjoin"};
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE lhs(id INTEGER PRIMARY KEY, k INT)");
  Exec(session, "CREATE TABLE rhs(id INTEGER PRIMARY KEY, k INT, flag INT)");
  Exec(session, "INSERT INTO lhs VALUES (1, 10), (2, 20), (3, 30)");
  Exec(session, "INSERT INTO rhs VALUES (1, 10, 1), (2, 20, 0), (3, 30, NULL)");
  Exec(session, "CREATE INDEX idx_rhs_null ON rhs(k) WHERE flag IS NULL");
  Exec(session, "CREATE INDEX idx_rhs_one ON rhs(k) WHERE flag = 1");
  Exec(session, "CREATE INDEX idx_lhs_k10 ON lhs(id) WHERE k = 10");
  AssertIntegrityOk(session);

  // LEFT JOIN with WHERE rhs.flag IS NULL MUST NOT use idx_rhs_null (row (2, 20, 0) must still
  // match lhs row 2 so that WHERE rhs.flag IS NULL filters out lhs row 2!).
  const std::string lj_where =
      "SELECT lhs.id, rhs.id FROM lhs LEFT JOIN rhs ON lhs.k = rhs.k "
      "WHERE rhs.flag IS NULL ORDER BY lhs.id";
  const std::string lj_where_not_indexed =
      "SELECT lhs.id, rhs.id FROM lhs NOT INDEXED LEFT JOIN rhs NOT INDEXED ON lhs.k = rhs.k "
      "WHERE rhs.flag IS NULL ORDER BY lhs.id";
  EXPECT_EQ(std::string::npos, ExplainPlanText(db.path(), lj_where).find("idx_rhs_null"));
  EXPECT_EQ(QueryRows(session, lj_where_not_indexed), QueryRows(session, lj_where));
  EXPECT_EQ((std::vector<std::string>{"3|3"}), QueryRows(session, lj_where));

  // LEFT JOIN with ON rhs.flag = 1 CAN safely use idx_rhs_one!
  const std::string lj_on =
      "SELECT lhs.id, rhs.id FROM lhs LEFT JOIN rhs ON lhs.k = rhs.k AND rhs.flag = 1 "
      "ORDER BY lhs.id";
  const std::string lj_on_not_indexed =
      "SELECT lhs.id, rhs.id FROM lhs NOT INDEXED LEFT JOIN rhs NOT INDEXED "
      "ON lhs.k = rhs.k AND rhs.flag = 1 ORDER BY lhs.id";
  EXPECT_NE(std::string::npos, ExplainPlanText(db.path(), lj_on).find("idx_rhs_one"));
  EXPECT_EQ(QueryRows(session, lj_on_not_indexed), QueryRows(session, lj_on));
  EXPECT_EQ((std::vector<std::string>{"1|1", "2|NULL", "3|NULL"}), QueryRows(session, lj_on));

  // LEFT JOIN with lhs.k = 10 inside rhs's ON clause MUST NOT filter lhs using idx_lhs_k10!
  const std::string lj_lhs_on =
      "SELECT lhs.id, rhs.id FROM lhs LEFT JOIN rhs ON lhs.k = rhs.k AND lhs.k = 10 "
      "ORDER BY lhs.id";
  const std::string lj_lhs_on_ni =
      "SELECT lhs.id, rhs.id FROM lhs NOT INDEXED LEFT JOIN rhs NOT INDEXED "
      "ON lhs.k = rhs.k AND lhs.k = 10 ORDER BY lhs.id";
  EXPECT_EQ(std::string::npos, ExplainPlanText(db.path(), lj_lhs_on).find("idx_lhs_k10"));
  EXPECT_EQ(QueryRows(session, lj_lhs_on_ni), QueryRows(session, lj_lhs_on));
  EXPECT_EQ((std::vector<std::string>{"1|1", "2|NULL", "3|NULL"}), QueryRows(session, lj_lhs_on));
}

TEST(PartialIndexTest, UpsertTriggersGeneratedColumnsAnalyzeReindexVacuumAlterAndSavepoint) {
  TempDatabase db{"ecosystem"};
  {
    auto session = Must(WriteSession::Open(db.path().string()));

    // 1) Generated columns + partial index + UPSERT + Triggers.
    Exec(session,
         "CREATE TABLE items("
         "id INTEGER PRIMARY KEY, "
         "k TEXT, "
         "v INT, "
         "active INT, "
         "v_dbl INT GENERATED ALWAYS AS (v * 2) VIRTUAL, "
         "s_tri INT GENERATED ALWAYS AS (v * 3) STORED)");
    Exec(session, "CREATE TABLE log(msg TEXT)");
    Exec(session, "CREATE UNIQUE INDEX idx_k_active ON items(k) WHERE active = 1");
    Exec(session, "CREATE INDEX idx_vdbl ON items(v_dbl) WHERE v_dbl > 10");
    Exec(session, "CREATE INDEX idx_stri ON items(id) WHERE s_tri >= 15");
    Exec(session,
         "CREATE TRIGGER tr_ins AFTER INSERT ON items BEGIN "
         "INSERT INTO log VALUES ('ins:' || NEW.k); END");

    Exec(session, "INSERT INTO items(id, k, v, active) VALUES (1, 'a', 10, 1)");
    Exec(session, "INSERT INTO items(id, k, v, active) VALUES (2, 'a', 2, 0)");
    // UPSERT targeting the partial unique index!
    Exec(session,
         "INSERT INTO items(id, k, v, active) VALUES (3, 'a', 99, 1) "
         "ON CONFLICT(k) WHERE active = 1 DO UPDATE SET v = excluded.v");
    EXPECT_EQ((std::vector<std::string>{"1|a|99|1|198|297", "2|a|2|0|4|6"}),
              QueryRows(session, "SELECT id, k, v, active, v_dbl, s_tri FROM items ORDER BY id"));
    // Stored generated column predicate is usable by optimizer.
    EXPECT_NE(
        std::string::npos,
        ExplainPlanText(db.path(), "SELECT id FROM items WHERE s_tri >= 15").find("idx_stri"));
    AssertIntegrityOk(session);

    // 2) Savepoint rollback restores partial index consistency.
    Exec(session, "BEGIN");
    Exec(session, "SAVEPOINT sp1");
    Exec(session, "INSERT INTO items(id, k, v, active) VALUES (4, 'b', 7, 1)");
    Exec(session, "UPDATE items SET active = 0 WHERE id = 1");
    Exec(session, "ROLLBACK TO sp1");
    Exec(session, "RELEASE sp1");
    Exec(session, "COMMIT");
    AssertIntegrityOk(session);
    EXPECT_EQ(
        (std::vector<std::string>{"1|a|99|1"}),
        QueryRows(session, "SELECT id, k, v, active FROM items WHERE active = 1 ORDER BY id"));

    // 3) ANALYZE populates stat1 for partial indexes (including empty partial index).
    Exec(session, "CREATE INDEX idx_empty_part ON items(v) WHERE active = 999");
    Exec(session, "ANALYZE");
    const auto stat_rows =
        QueryRows(session, "SELECT idx, stat FROM sqlite_stat1 WHERE tbl = 'items' ORDER BY idx");
    ASSERT_FALSE(stat_rows.empty());
    bool saw_active_stat = false;
    for (const std::string& row : stat_rows) {
      if (row.starts_with("idx_k_active|")) {
        saw_active_stat = true;
        EXPECT_EQ("idx_k_active|1 1", row);
      }
    }
    EXPECT_TRUE(saw_active_stat);

    // 4) REINDEX + VACUUM preserve partial indexes and pass integrity_check.
    Exec(session, "REINDEX");
    AssertIntegrityOk(session);
    Exec(session, "VACUUM");
    AssertIntegrityOk(session);

    // 5) ALTER TABLE: RENAME COLUMN rewrites partial WHERE; DROP COLUMN rejects referenced col;
    //    RENAME TO rewrites table-qualified partial WHERE.
    Exec(session, "CREATE TABLE t2(id INTEGER PRIMARY KEY, a INT, b INT, c INT)");
    Exec(session, "INSERT INTO t2 VALUES (1, 1, 10, 100), (2, 0, 20, 200)");
    Exec(session, "CREATE INDEX idx_t2_part ON t2(b) WHERE t2.a = 1");
    EXPECT_FALSE(TryExec(session, "ALTER TABLE t2 DROP COLUMN a").has_value());
    Exec(session, "ALTER TABLE t2 RENAME COLUMN a TO flag");
    Exec(session, "ALTER TABLE t2 RENAME TO t2_renamed");
    Exec(session, "INSERT INTO t2_renamed VALUES (3, 1, 30, 300)");
    AssertIntegrityOk(session);
    EXPECT_EQ((std::vector<std::string>{"1|10", "3|30"}),
              QueryRows(session, "SELECT id, b FROM t2_renamed WHERE flag = 1 ORDER BY id"));
  }

  // 6) Reload from disk preserves partial indexes cleanly.
  auto reopened = Must(WriteSession::Open(db.path().string()));
  AssertIntegrityOk(reopened);
  EXPECT_EQ((std::vector<std::string>{"1|10", "3|30"}),
            QueryRows(reopened, "SELECT id, b FROM t2_renamed WHERE flag = 1 ORDER BY id"));
  EXPECT_NE(std::string::npos,
            ExplainPlanText(db.path(), "SELECT id, b FROM t2_renamed WHERE flag = 1")
                .find("idx_t2_part"));
}

TEST(PartialIndexTest, AttachedAndTempDatabases) {
  TempDatabase main_db{"main"};
  TempDatabase aux_db{"aux"};
  auto session = Must(WriteSession::Open(main_db.path().string()));

  Exec(session, "CREATE TEMP TABLE tmp(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "INSERT INTO tmp VALUES (1, 1, 10), (2, 0, 20), (3, 1, 30)");
  Exec(session, "CREATE INDEX temp.idx_tmp_part ON tmp(b) WHERE a = 1");
  EXPECT_EQ(
      (std::vector<std::string>{"1|10", "3|30"}),
      QueryRows(session,
                "SELECT id, b FROM temp.tmp INDEXED BY idx_tmp_part WHERE a = 1 ORDER BY id"));
  EXPECT_FALSE(TryExec(session, "SELECT id, b FROM temp.tmp INDEXED BY idx_tmp_part WHERE a = 0")
                   .has_value());
  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA temp.integrity_check"));
  AssertIntegrityOk(session);

  Exec(session, "ATTACH DATABASE '" + aux_db.path().string() + "' AS aux");
  Exec(session, "CREATE TABLE aux.atbl(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "INSERT INTO aux.atbl VALUES (1, 1, 100), (2, 0, 200), (3, 1, 300)");
  Exec(session, "CREATE UNIQUE INDEX aux.idx_aux_part ON atbl(b) WHERE a = 1");
  EXPECT_FALSE(TryExec(session, "INSERT INTO aux.atbl VALUES (4, 1, 100)").has_value());
  Exec(session, "INSERT INTO aux.atbl VALUES (4, 0, 100)");
  EXPECT_EQ((std::vector<std::string>{"1|100", "3|300"}),
            QueryRows(session, "SELECT id, b FROM aux.atbl WHERE a = 1 ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA aux.integrity_check"));
}

TEST(PartialIndexTest, EdgeCasesRollbackDefaultsAddedColumnRowidReplaceAndAnalyze) {
  TempDatabase db{"edge"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // 1) CREATE UNIQUE INDEX ... WHERE failing on existing duplicate rows rolls back cleanly.
  Exec(session, "CREATE TABLE dup_t(id INTEGER PRIMARY KEY, k TEXT, active INT)");
  Exec(session, "INSERT INTO dup_t VALUES (1, 'x', 1), (2, 'x', 1), (3, 'y', 0)");
  EXPECT_FALSE(TryExec(session, "CREATE UNIQUE INDEX idx_dup_fail ON dup_t(k) WHERE active = 1")
                   .has_value());
  AssertIntegrityOk(session);
  EXPECT_TRUE(QueryRows(session, "PRAGMA index_list(dup_t)").empty());

  // 2) INSERT ... DEFAULT VALUES with DEFAULT-valued column in partial index WHERE.
  Exec(session,
       "CREATE TABLE def_t(id INTEGER PRIMARY KEY, flag INT DEFAULT 1, val INT DEFAULT 7)");
  Exec(session, "CREATE INDEX idx_def_flag ON def_t(val) WHERE flag = 1");
  Exec(session, "INSERT INTO def_t DEFAULT VALUES");
  Exec(session, "INSERT INTO def_t(flag, val) VALUES (0, 8)");
  AssertIntegrityOk(session);
  EXPECT_EQ((std::vector<std::string>{"1|7"}),
            QueryRows(session, "SELECT id, val FROM def_t WHERE flag = 1"));

  // 3) ALTER TABLE ADD COLUMN with DEFAULT + partial index over rows missing physical field.
  Exec(session, "CREATE TABLE addc(id INTEGER PRIMARY KEY, v INT)");
  Exec(session, "INSERT INTO addc VALUES (1, 10), (2, 20)");
  Exec(session, "ALTER TABLE addc ADD COLUMN tag INT DEFAULT 5");
  Exec(session, "CREATE INDEX idx_addc_tag ON addc(v) WHERE tag = 5");
  AssertIntegrityOk(session);
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session, "SELECT id, v FROM addc WHERE tag = 5 ORDER BY id"));
  // Single-column UPDATE modifying ONLY the partial-predicate column (exercises can_update_in_place
  // disabling!) and DELETE of an old row missing the physical field.
  Exec(session, "UPDATE addc SET tag = 0 WHERE id = 1");
  Exec(session, "DELETE FROM addc WHERE id = 2");
  AssertIntegrityOk(session);
  EXPECT_TRUE(QueryRows(session, "SELECT id, v FROM addc WHERE tag = 5").empty());

  // 4) UPDATE modifying rowid when partial index WHERE references rowid.
  Exec(session, "CREATE TABLE rid_t(v INT)");
  Exec(session, "INSERT INTO rid_t(rowid, v) VALUES (5, 50), (15, 150)");
  Exec(session, "CREATE INDEX idx_rid_gt10 ON rid_t(v) WHERE rowid > 10");
  AssertIntegrityOk(session);
  Exec(session, "UPDATE rid_t SET rowid = 20 WHERE rowid = 5");
  Exec(session, "UPDATE rid_t SET rowid = 3 WHERE rowid = 15");
  AssertIntegrityOk(session);
  EXPECT_EQ((std::vector<std::string>{"20|50"}),
            QueryRows(session, "SELECT rowid, v FROM rid_t WHERE rowid > 10"));

  // 5) INSERT OR REPLACE where replaced row is NOT in a partial index vs IS in a partial index
  //    (verifies ConflictDeleteIndexEntry::partial tolerates absent key without corruption).
  Exec(session, "CREATE TABLE rep_t(id INTEGER PRIMARY KEY, u TEXT UNIQUE, active INT, v INT)");
  Exec(session, "CREATE INDEX idx_rep_part ON rep_t(v) WHERE active = 1");
  Exec(session, "INSERT INTO rep_t VALUES (1, 'k1', 0, 100), (2, 'k2', 1, 200)");
  // Replace row 1 (not in idx_rep_part) via UNIQUE u='k1' conflict.
  Exec(session, "INSERT OR REPLACE INTO rep_t VALUES (10, 'k1', 1, 111)");
  // Replace row 2 (present in idx_rep_part) via UNIQUE u='k2' conflict.
  Exec(session, "INSERT OR REPLACE INTO rep_t VALUES (20, 'k2', 0, 222)");
  AssertIntegrityOk(session);
  EXPECT_EQ((std::vector<std::string>{"10|111"}),
            QueryRows(session, "SELECT id, v FROM rep_t WHERE active = 1 ORDER BY id"));

  // 6) ANALYZE cardinality awareness: sparse partial index (~5% rows) is chosen while dense
  //    non-covering partial index (~95% rows) yields to table scan.
  Exec(session, "CREATE TABLE stat_t(id INTEGER PRIMARY KEY, flag INT, payload TEXT)");
  Exec(session, "BEGIN");
  for (int i = 1; i <= 100; ++i) {
    const int flag = (i <= 5) ? 1 : 0;
    Exec(session, "INSERT INTO stat_t VALUES (" + std::to_string(i) + ", " + std::to_string(flag) +
                      ", 'payload-" + std::to_string(i) + "')");
  }
  Exec(session, "COMMIT");
  Exec(session, "CREATE INDEX idx_sparse ON stat_t(id) WHERE flag = 1");
  Exec(session, "CREATE INDEX idx_dense ON stat_t(id) WHERE flag = 0");
  Exec(session, "ANALYZE");
  AssertIntegrityOk(session);
  const std::string sparse_plan =
      ExplainPlanText(db.path(), "SELECT payload FROM stat_t WHERE flag = 1");
  const std::string dense_plan =
      ExplainPlanText(db.path(), "SELECT payload FROM stat_t WHERE flag = 0");
  EXPECT_NE(std::string::npos, sparse_plan.find("idx_sparse")) << sparse_plan;
  EXPECT_EQ(std::string::npos, dense_plan.find("idx_dense")) << dense_plan;
}

TEST(PartialIndexTest, AdversarialSoundnessAndSchemaIsolationRegressions) {
  TempDatabase main_db{"adv_main"};
  TempDatabase aux_db{"adv_aux"};
  auto session = Must(WriteSession::Open(main_db.path().string()));

  // Blocker 1: Lossy REAL affinity above 2^53 must NOT cause false implication.
  Exec(session, "CREATE TABLE b1(id INTEGER PRIMARY KEY, x REAL, v INT)");
  Exec(session, "INSERT INTO b1 VALUES (1, 9007199254740992.0, 10)");
  Exec(session, "CREATE INDEX idx_b1_eq ON b1(v) WHERE x = 9007199254740993");
  Exec(session, "CREATE INDEX idx_b1_ge ON b1(v) WHERE x >= 9007199254740993");
  Exec(session, "CREATE INDEX idx_b1_isn ON b1(v) WHERE x IS NOT 9007199254740992");
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session, "SELECT id, v FROM b1 WHERE x = 9007199254740992"));
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session, "SELECT id, v FROM b1 WHERE x >= 9007199254740992"));
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session, "SELECT id, v FROM b1 WHERE x IS NOT 9007199254740993"));

  // Blocker 2: Constant TEXT/BLOB prefix truthiness (`NOT '1abc'` and `NOT X'31'` are FALSE!).
  Exec(session, "CREATE TABLE b2(id INTEGER PRIMARY KEY, a INT)");
  Exec(session, "INSERT INTO b2 VALUES (1, 10), (2, 20)");
  Exec(session, "CREATE INDEX idx_b2_txt ON b2(a) WHERE NOT '1abc'");
  Exec(session, "CREATE INDEX idx_b2_blob ON b2(a) WHERE NOT X'31'");
  EXPECT_EQ((std::vector<std::string>{"10"}), QueryRows(session, "SELECT a FROM b2 WHERE a = 10"));
  EXPECT_EQ((std::vector<std::string>{"20"}), QueryRows(session, "SELECT a FROM b2 WHERE a = 20"));

  // Blocker 3: Index-side BETWEEN and IN explicit COLLATE BINARY on NOCASE column.
  Exec(session, "CREATE TABLE b3(id INTEGER PRIMARY KEY, s TEXT COLLATE NOCASE, v INT)");
  Exec(session, "INSERT INTO b3 VALUES (1, 'B', 10), (2, 'b', 20)");
  Exec(session, "CREATE INDEX idx_b3_bet ON b3(v) WHERE s COLLATE BINARY BETWEEN 'a' AND 'z'");
  Exec(session, "CREATE INDEX idx_b3_in ON b3(v) WHERE s COLLATE BINARY IN ('b', 'c')");
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session, "SELECT id, v FROM b3 WHERE s = 'B' ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session, "SELECT id, v FROM b3 WHERE s IN ('B', 'C') ORDER BY id"));

  // Blocker 4: `IS NOT TRUE COLLATE BINARY` is still a truth test, not `IS NOT 1`.
  Exec(session, "CREATE TABLE b4(id INTEGER PRIMARY KEY, a INT, v INT)");
  Exec(session, "INSERT INTO b4 VALUES (1, 2, 10)");
  Exec(session, "CREATE INDEX idx_b4 ON b4(v) WHERE a IS NOT TRUE COLLATE BINARY");
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session, "SELECT id, v FROM b4 WHERE a = 2"));

  // Blocker 5: Commuted comparisons with unary `+` and `CAST` preserve collation precedence.
  Exec(session,
       "CREATE TABLE b5(id INTEGER PRIMARY KEY, a TEXT COLLATE NOCASE, b TEXT COLLATE BINARY, v "
       "INT)");
  Exec(session, "INSERT INTO b5 VALUES (1, 'abc', 'ABC', 10), (2, 'xyz', 'abc', 20)");
  Exec(session, "CREATE INDEX idx_b5_plus ON b5(v) WHERE +b = a");
  Exec(session, "CREATE INDEX idx_b5_cast ON b5(v) WHERE CAST(b AS TEXT) = a");
  Exec(session,
       "CREATE INDEX idx_b5_cc ON b5(v) WHERE CAST(b COLLATE BINARY AS TEXT) = 'ABC' COLLATE "
       "NOCASE");
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session, "SELECT id, v FROM b5 WHERE a = +b ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session, "SELECT id, v FROM b5 WHERE a = CAST(b AS TEXT) ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session,
                      "SELECT id, v FROM b5 "
                      "WHERE 'ABC' COLLATE NOCASE = CAST(b COLLATE BINARY AS TEXT) ORDER BY id"));

  // Blocker 6: VIRTUAL generated column named "true" must not be mistaken for boolean literal 1.
  Exec(session,
       "CREATE TABLE b6(id INTEGER PRIMARY KEY, a INT, "
       "\"true\" INT GENERATED ALWAYS AS (a * 0) VIRTUAL)");
  Exec(session, "INSERT INTO b6(id, a) VALUES (1, 10)");
  Exec(session, "CREATE INDEX idx_b6 ON b6(a) WHERE true");
  EXPECT_EQ((std::vector<std::string>{"10"}), QueryRows(session, "SELECT a FROM b6 WHERE a = 10"));

  // Blocker 7: CREATE INDEX ... WHERE with constant deterministic functions + VACUUM.
  Exec(session, "CREATE TABLE b7(id INTEGER PRIMARY KEY, s TEXT, a INT)");
  Exec(session, "INSERT INTO b7 VALUES (1, 'abc', 10), (2, 'xyz', -5)");
  Exec(session, "CREATE INDEX idx_b7_fn ON b7(a) WHERE s = lower('ABC') AND a > abs(-5)");
  Exec(session, "CREATE INDEX idx_b7_sp ON b7(a) WHERE a = coalesce(NULL, 10) AND iif(1, 1, 0)");
  AssertIntegrityOk(session);
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session,
                      "SELECT id, a FROM b7 INDEXED BY idx_b7_fn "
                      "WHERE s = lower('ABC') AND a > abs(-5)"));
  Exec(session, "VACUUM");
  AssertIntegrityOk(session);

  // Blocker 8: Cross-schema name shadowing (main vs aux vs temp) in CREATE INDEX ... WHERE.
  Exec(session, "CREATE TABLE main.sh_t(id INTEGER PRIMARY KEY, x INT)");
  Exec(session, "CREATE TABLE main.sh_s(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "CREATE TABLE main.sh_u(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "INSERT INTO main.sh_u VALUES (1, 1, 10), (2, 0, 20)");
  Exec(session, "CREATE TEMP TABLE sh_u(id INTEGER PRIMARY KEY, z INT)");
  Exec(session, "ATTACH DATABASE '" + aux_db.path().string() + "' AS aux");
  Exec(session, "CREATE TABLE aux.sh_t(id INTEGER PRIMARY KEY, a INT, b INT)");
  Exec(session, "INSERT INTO aux.sh_t VALUES (1, 1, 100), (2, 0, 200)");
  Exec(session, "CREATE TABLE aux.sh_s(id INTEGER PRIMARY KEY, b INT, a INT)");
  Exec(session, "INSERT INTO aux.sh_s VALUES (1, 100, 1), (2, 1, 0)");
  Exec(session, "CREATE INDEX aux.idx_aux_t ON sh_t(b) WHERE a = 1");
  Exec(session, "CREATE INDEX aux.idx_aux_s ON sh_s(b) WHERE a = 1");
  Exec(session, "CREATE INDEX main.idx_main_u ON sh_u(b) WHERE a = 1");
  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA aux.integrity_check"));
  AssertIntegrityOk(session);
  EXPECT_EQ((std::vector<std::string>{"1|100"}),
            QueryRows(session, "SELECT id, b FROM aux.sh_s INDEXED BY idx_aux_s WHERE a = 1"));
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session, "SELECT id, b FROM main.sh_u INDEXED BY idx_main_u WHERE a = 1"));

  // Blocker 9: TEMP table REPLACE with virtual-column partial index replaces cleanly and maintains
  // the partial virtual-column index without corruption.
  Exec(session,
       "CREATE TEMP TABLE tv(id INTEGER PRIMARY KEY, u TEXT UNIQUE, v INT, "
       "g INT GENERATED ALWAYS AS (v * 2) VIRTUAL)");
  Exec(session, "CREATE INDEX temp.idx_tv_g ON tv(g) WHERE g > 10");
  Exec(session, "INSERT INTO temp.tv(id, u, v) VALUES (1, 'k1', 10)");
  Exec(session, "INSERT OR REPLACE INTO temp.tv(id, u, v) VALUES (2, 'k1', 3)");
  EXPECT_EQ((std::vector<std::string>{"2|k1|3|6"}),
            QueryRows(session, "SELECT id, u, v, g FROM temp.tv ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{}),
            QueryRows(session, "SELECT id FROM temp.tv WHERE g > 10"));
  EXPECT_EQ((std::vector<std::string>{"ok"}), QueryRows(session, "PRAGMA temp.integrity_check"));

  // Blocker 10: Custom like() override returning 1 on NULL must not be skipped by IS NOT NULL idx.
  Exec(session, "CREATE TABLE b10(id INTEGER PRIMARY KEY, s TEXT)");
  Exec(session, "INSERT INTO b10 VALUES (1, NULL), (2, 'abc')");
  Exec(session, "CREATE INDEX idx_b10 ON b10(id) WHERE s IS NOT NULL");
  ASSERT_TRUE(session
                  .RegisterScalarFunction(
                      "like", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                      [](const ScalarFunctionContext&, std::span<const SqlValue>,
                         void*) -> Result<SqlValue> { return SqlValue::Integer(1); })
                  .has_value());
  EXPECT_EQ((std::vector<std::string>{"1", "2"}),
            QueryRows(session, "SELECT id FROM b10 WHERE s LIKE '%' ORDER BY id"));

  // Secondary A2: REINDEX with shadowed `_rowid_` column name.
  Exec(session, "CREATE TABLE rwid(_rowid_ TEXT, a INT)");
  Exec(session, "INSERT INTO rwid VALUES ('user_text', 10), ('other', -5)");
  Exec(session, "CREATE INDEX idx_rwid ON rwid(a) WHERE a > 0");
  Exec(session, "REINDEX idx_rwid");
  AssertIntegrityOk(session);
  EXPECT_EQ((std::vector<std::string>{"user_text|10"}),
            QueryRows(session, "SELECT _rowid_, a FROM rwid INDEXED BY idx_rwid WHERE a > 0"));

  // Secondary D: RIGHT JOIN, FULL JOIN, 3-table chained joins, and IndexedMinMax parity.
  Exec(session, "CREATE TABLE j1(id INTEGER PRIMARY KEY, k INT, f INT)");
  Exec(session, "CREATE TABLE j2(id INTEGER PRIMARY KEY, k INT, f INT)");
  Exec(session, "CREATE TABLE j3(id INTEGER PRIMARY KEY, k INT, f INT)");
  Exec(session, "INSERT INTO j1 VALUES (1, 10, 1), (2, 20, 0)");
  Exec(session, "INSERT INTO j2 VALUES (1, 10, 1), (2, 20, 0), (3, 30, NULL)");
  Exec(session, "INSERT INTO j3 VALUES (1, 10, 1), (3, 30, 1)");
  Exec(session, "CREATE INDEX idx_j1 ON j1(k) WHERE f = 1");
  Exec(session, "CREATE INDEX idx_j2 ON j2(k) WHERE f = 1");
  Exec(session, "CREATE INDEX idx_j2_null ON j2(k) WHERE f IS NULL");
  Exec(session, "CREATE INDEX idx_j3 ON j3(k) WHERE f = 1");
  const auto check_join_eq = [&](std::string_view sql, std::string_view unindexed_sql) {
    EXPECT_EQ(QueryRows(session, unindexed_sql), QueryRows(session, sql)) << sql;
  };
  check_join_eq(
      "SELECT j1.id, j2.id FROM j1 RIGHT JOIN j2 ON j1.k = j2.k WHERE j2.f = 1 ORDER BY j2.id",
      "SELECT j1.id, j2.id FROM j1 NOT INDEXED RIGHT JOIN j2 NOT INDEXED "
      "ON j1.k = j2.k WHERE j2.f = 1 ORDER BY j2.id");
  check_join_eq(
      "SELECT j1.id, j2.id FROM j1 FULL JOIN j2 ON j1.k = j2.k AND j2.f = 1 "
      "ORDER BY coalesce(j1.id, 99), coalesce(j2.id, 99)",
      "SELECT j1.id, j2.id FROM j1 NOT INDEXED FULL JOIN j2 NOT INDEXED "
      "ON j1.k = j2.k AND j2.f = 1 ORDER BY coalesce(j1.id, 99), coalesce(j2.id, 99)");
  check_join_eq(
      "SELECT j1.id, j2.id, j3.id FROM j1 LEFT JOIN j2 ON j1.k = j2.k AND j2.f = 1 "
      "LEFT JOIN j3 ON j2.k = j3.k AND j3.f = 1 ORDER BY j1.id",
      "SELECT j1.id, j2.id, j3.id FROM j1 NOT INDEXED LEFT JOIN j2 NOT INDEXED "
      "ON j1.k = j2.k AND j2.f = 1 LEFT JOIN j3 NOT INDEXED ON j2.k = j3.k AND j3.f = 1 "
      "ORDER BY j1.id");
  check_join_eq("SELECT min(k), max(k) FROM j2 WHERE f = 1",
                "SELECT min(k), max(k) FROM j2 NOT INDEXED WHERE f = 1");
  check_join_eq("SELECT min(k) FROM j2 WHERE f = 1",
                "SELECT min(k) FROM j2 NOT INDEXED WHERE f = 1");
  check_join_eq("SELECT max(k) FROM j2 WHERE f = 1",
                "SELECT max(k) FROM j2 NOT INDEXED WHERE f = 1");
  check_join_eq("SELECT count(*) FROM j2 WHERE f = 1",
                "SELECT count(*) FROM j2 NOT INDEXED WHERE f = 1");
  check_join_eq("SELECT k, count(*) FROM j2 WHERE f = 1 GROUP BY k ORDER BY k",
                "SELECT k, count(*) FROM j2 NOT INDEXED WHERE f = 1 GROUP BY k ORDER BY k");
  check_join_eq("SELECT min(k), max(k) FROM j2", "SELECT min(k), max(k) FROM j2 NOT INDEXED");

  // Round 2 Blocker: nested likely()/unlikely()/likelihood() strips affinity and collation from
  // its operand, so AstEqualsBound must never match likely(x) with bare x.
  Exec(session, "CREATE TABLE l1(id INTEGER PRIMARY KEY, a INT, v INT)");
  Exec(session, "INSERT INTO l1 VALUES (1, 5, 10)");
  Exec(session, "CREATE INDEX idx_l1 ON l1(v) WHERE a != '5'");
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session, "SELECT id, v FROM l1 WHERE likely(a) != '5'"));

  Exec(session, "CREATE TABLE l2(id INTEGER PRIMARY KEY, a TEXT, s TEXT COLLATE NOCASE, v INT)");
  Exec(session, "INSERT INTO l2 VALUES (1, 'abc', 'b', 10), (2, 'abc', 'ABC', 20)");
  Exec(session, "CREATE INDEX idx_l2_bet ON l2(v) WHERE s NOT BETWEEN 'A' AND 'Z'");
  Exec(session, "CREATE INDEX idx_l2_in ON l2(v) WHERE s NOT IN ('B')");
  Exec(session, "CREATE INDEX idx_l2_cmp ON l2(v) WHERE (a || '') != s");
  Exec(session, "CREATE INDEX idx_l2_fn ON l2(v) WHERE nullif(s, 'abc') IS NOT NULL");
  EXPECT_EQ((std::vector<std::string>{"1|10"}),
            QueryRows(session,
                      "SELECT id, v FROM l2 WHERE likely(s) NOT BETWEEN 'A' AND 'Z' ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session, "SELECT id, v FROM l2 WHERE likely(s) NOT IN ('B') ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session, "SELECT id, v FROM l2 WHERE (a || '') != likely(s) ORDER BY id"));
  EXPECT_EQ((std::vector<std::string>{"1|10", "2|20"}),
            QueryRows(session,
                      "SELECT id, v FROM l2 WHERE nullif(likely(s), 'abc') IS NOT NULL "
                      "ORDER BY id"));
  AssertIntegrityOk(session);
}

TEST(PartialIndexTest, ElidesImpliedTermsToEnableCoveringScansAndPreservesNonImpliedTerms) {
  TempDatabase db{"elide_covering"};
  auto session = Must(WriteSession::Open(db.path().string()));

  // 1) Exact match (P <=> T) restores COVERING scan for global aggregate and ordered SELECT.
  Exec(session,
       "CREATE TABLE orders(id INTEGER PRIMARY KEY, status INT, amount INT, payload TEXT)");
  Exec(session, "CREATE INDEX idx_active_amt ON orders(amount) WHERE status = 1");
  Exec(session,
       "INSERT INTO orders VALUES "
       "(1, 0, 10, 'off'), (2, 1, 25, 'a'), (3, 1, 40, 'b'), (4, 2, 99, 'c'), "
       "(5, NULL, 50, NULL), (6, 1, 15, NULL)");

  const std::string agg_plan =
      ExplainPlanText(db.path(), "SELECT count(*), sum(amount) FROM orders WHERE status = 1");
  EXPECT_NE(std::string::npos, agg_plan.find("COVERING INDEX \"idx_active_amt\"")) << agg_plan;
  EXPECT_EQ(
      QueryRows(session, "SELECT count(*), sum(amount) FROM orders NOT INDEXED WHERE status = 1"),
      QueryRows(session, "SELECT count(*), sum(amount) FROM orders WHERE status = 1"));

  const std::string sel_plan =
      ExplainPlanText(db.path(), "SELECT amount FROM orders WHERE status = 1 ORDER BY amount");
  EXPECT_NE(std::string::npos, sel_plan.find("COVERING INDEX \"idx_active_amt\"")) << sel_plan;
  EXPECT_EQ(
      QueryRows(session, "SELECT amount FROM orders NOT INDEXED WHERE status = 1 ORDER BY amount"),
      QueryRows(session, "SELECT amount FROM orders WHERE status = 1 ORDER BY amount"));

  // 2) Stronger partial predicate implies weaker query terms (P => T): elided into COVERING scan.
  Exec(session, "CREATE INDEX idx_gt10 ON orders(amount) WHERE status > 10");
  Exec(session, "INSERT INTO orders VALUES (7, 15, 70, 'hi'), (8, 5, 30, 'mid')");
  const std::string weaker_plan = ExplainPlanText(
      db.path(),
      "SELECT amount FROM orders INDEXED BY idx_gt10 "
      "WHERE status > 10 AND status >= 5 AND status IS NOT NULL AND NOT (status IS NULL)");
  EXPECT_NE(std::string::npos, weaker_plan.find("COVERING INDEX \"idx_gt10\"")) << weaker_plan;
  EXPECT_EQ((std::vector<std::string>{"70"}),
            QueryRows(session,
                      "SELECT amount FROM orders INDEXED BY idx_gt10 "
                      "WHERE status > 10 AND status >= 5 AND status IS NOT NULL "
                      "AND NOT (status IS NULL)"));

  // 3) Negative soundness: T => P WITHOUT P => T MUST NOT elide T and MUST NOT be COVERING.
  Exec(session, "CREATE INDEX idx_pos ON orders(amount) WHERE status > 0");
  const std::string tighter_plan =
      ExplainPlanText(db.path(), "SELECT amount FROM orders INDEXED BY idx_pos WHERE status > 10");
  EXPECT_EQ(std::string::npos, tighter_plan.find("COVERING")) << tighter_plan;
  EXPECT_EQ(
      QueryRows(session, "SELECT amount FROM orders NOT INDEXED WHERE status > 10 ORDER BY amount"),
      QueryRows(session,
                "SELECT amount FROM orders INDEXED BY idx_pos WHERE status > 10 ORDER BY amount"));

  Exec(session, "CREATE INDEX idx_nn ON orders(amount) WHERE status IS NOT NULL");
  const std::string eq_on_nn_plan =
      ExplainPlanText(db.path(), "SELECT amount FROM orders INDEXED BY idx_nn WHERE status = 2");
  EXPECT_EQ(std::string::npos, eq_on_nn_plan.find("COVERING")) << eq_on_nn_plan;
  EXPECT_EQ((std::vector<std::string>{"99"}),
            QueryRows(session, "SELECT amount FROM orders INDEXED BY idx_nn WHERE status = 2"));

  // 4) Multi-conjunct AND partial predicate: full match is COVERING, partial match keeps residual.
  Exec(session, "CREATE INDEX idx_and ON orders(amount) WHERE status = 1 AND payload IS NOT NULL");
  const std::string and_full_plan = ExplainPlanText(
      db.path(),
      "SELECT amount FROM orders INDEXED BY idx_and WHERE status = 1 AND payload IS NOT NULL");
  EXPECT_NE(std::string::npos, and_full_plan.find("COVERING INDEX \"idx_and\"")) << and_full_plan;
  EXPECT_EQ(
      QueryRows(session,
                "SELECT amount FROM orders NOT INDEXED WHERE status = 1 AND payload IS NOT NULL "
                "ORDER BY amount"),
      QueryRows(session,
                "SELECT amount FROM orders INDEXED BY idx_and "
                "WHERE status = 1 AND payload IS NOT NULL ORDER BY amount"));

  const std::string and_part_plan = ExplainPlanText(
      db.path(), "SELECT amount FROM orders INDEXED BY idx_and WHERE status = 1 AND payload = 'b'");
  EXPECT_EQ(std::string::npos, and_part_plan.find("COVERING")) << and_part_plan;
  EXPECT_EQ((std::vector<std::string>{"40"}),
            QueryRows(session,
                      "SELECT amount FROM orders INDEXED BY idx_and "
                      "WHERE status = 1 AND payload = 'b'"));

  // 5) Partial predicate column is ALSO the leading index key: equality + range seek still works.
  Exec(session, "CREATE INDEX idx_st_amt ON orders(status, amount) WHERE status = 1");
  const std::string lead_plan = ExplainPlanText(
      db.path(),
      "SELECT amount FROM orders INDEXED BY idx_st_amt WHERE status = 1 AND amount > 20");
  EXPECT_NE(std::string::npos, lead_plan.find("COVERING INDEX \"idx_st_amt\"")) << lead_plan;
  EXPECT_NE(std::string::npos, lead_plan.find("\"amount\">?")) << lead_plan;
  EXPECT_EQ((std::vector<std::string>{"25", "40"}),
            QueryRows(session,
                      "SELECT amount FROM orders INDEXED BY idx_st_amt "
                      "WHERE status = 1 AND amount > 20 ORDER BY amount"));

  // 6) Outer join soundness (LEFT ON vs LEFT WHERE, RIGHT JOIN replay, FULL JOIN).
  Exec(session, "CREATE TABLE p_j(id INTEGER PRIMARY KEY, k INT)");
  Exec(session, "CREATE TABLE c_j(id INTEGER PRIMARY KEY, k INT, active INT, v INT, pad TEXT)");
  Exec(session, "CREATE INDEX idx_cj_act ON c_j(k, v) WHERE active = 1");
  Exec(session, "INSERT INTO p_j VALUES (1, 10), (2, 20), (3, 30)");
  Exec(session,
       "INSERT INTO c_j VALUES "
       "(1, 10, 1, 100, 'p1'), (2, 20, 0, 200, 'p2'), (3, 40, 0, 400, 'p3'), "
       "(4, 50, 1, 500, 'p4')");
  const auto check_eq = [&](std::string_view sql, std::string_view ref_sql) {
    EXPECT_EQ(QueryRows(session, ref_sql), QueryRows(session, sql)) << sql;
  };
  const std::string left_on_plan =
      ExplainPlanText(db.path(),
                      "SELECT p_j.id, c_j.v FROM p_j LEFT JOIN c_j INDEXED BY idx_cj_act "
                      "ON p_j.k = c_j.k AND c_j.active = 1 ORDER BY p_j.id");
  EXPECT_NE(std::string::npos, left_on_plan.find("\"idx_cj_act\"")) << left_on_plan;
  check_eq(
      "SELECT p_j.id, c_j.v FROM p_j LEFT JOIN c_j INDEXED BY idx_cj_act "
      "ON p_j.k = c_j.k AND c_j.active = 1 ORDER BY p_j.id",
      "SELECT p_j.id, c_j.v FROM p_j NOT INDEXED LEFT JOIN c_j NOT INDEXED "
      "ON p_j.k = c_j.k AND c_j.active = 1 ORDER BY p_j.id");
  check_eq(
      "SELECT p_j.id, c_j.v FROM p_j LEFT JOIN c_j ON p_j.k = c_j.k "
      "WHERE c_j.active = 1 ORDER BY p_j.id",
      "SELECT p_j.id, c_j.v FROM p_j NOT INDEXED LEFT JOIN c_j NOT INDEXED "
      "ON p_j.k = c_j.k WHERE c_j.active = 1 ORDER BY p_j.id");
  // RIGHT JOIN replay scans the full table cursor when non-covering: active=0 MUST NOT leak!
  check_eq(
      "SELECT p_j.id, c_j.id, c_j.pad FROM p_j RIGHT JOIN c_j INDEXED BY idx_cj_act "
      "ON p_j.k = c_j.k WHERE c_j.active = 1 ORDER BY c_j.id",
      "SELECT p_j.id, c_j.id, c_j.pad FROM p_j NOT INDEXED RIGHT JOIN c_j NOT INDEXED "
      "ON p_j.k = c_j.k WHERE c_j.active = 1 ORDER BY c_j.id");
  check_eq(
      "SELECT p_j.id, c_j.id, c_j.v FROM p_j RIGHT JOIN c_j INDEXED BY idx_cj_act "
      "ON p_j.k = c_j.k WHERE c_j.active = 1 ORDER BY c_j.id",
      "SELECT p_j.id, c_j.id, c_j.v FROM p_j NOT INDEXED RIGHT JOIN c_j NOT INDEXED "
      "ON p_j.k = c_j.k WHERE c_j.active = 1 ORDER BY c_j.id");
  check_eq(
      "SELECT p_j.id, c_j.id, c_j.pad FROM p_j FULL JOIN c_j "
      "ON p_j.k = c_j.k WHERE c_j.active = 1 ORDER BY coalesce(p_j.id, 99), c_j.id",
      "SELECT p_j.id, c_j.id, c_j.pad FROM p_j NOT INDEXED FULL JOIN c_j NOT INDEXED "
      "ON p_j.k = c_j.k WHERE c_j.active = 1 ORDER BY coalesce(p_j.id, 99), c_j.id");

  // 7) Collation soundness: BINARY query term on NOCASE partial index must NOT be elided.
  Exec(session, "CREATE TABLE coll_p(id INTEGER PRIMARY KEY, tag TEXT COLLATE NOCASE, v INT)");
  Exec(session, "INSERT INTO coll_p VALUES (1, 'abc', 10), (2, 'ABC', 20), (3, 'xyz', 30)");
  Exec(session, "CREATE INDEX idx_cp_nc ON coll_p(v) WHERE tag = 'abc'");
  Exec(session, "CREATE INDEX idx_cp_bin ON coll_p(v) WHERE tag COLLATE BINARY = 'abc'");
  const std::string cp_bin_plan = ExplainPlanText(
      db.path(), "SELECT v FROM coll_p INDEXED BY idx_cp_bin WHERE tag COLLATE BINARY = 'abc'");
  EXPECT_NE(std::string::npos, cp_bin_plan.find("COVERING INDEX \"idx_cp_bin\"")) << cp_bin_plan;
  EXPECT_EQ(
      (std::vector<std::string>{"10"}),
      QueryRows(session,
                "SELECT v FROM coll_p INDEXED BY idx_cp_bin WHERE tag COLLATE BINARY = 'abc'"));
  // NOCASE `tag = 'abc'` does NOT imply `tag COLLATE BINARY = 'abc'`: BINARY term must NOT elide!
  const std::string cp_nc_plan =
      ExplainPlanText(db.path(),
                      "SELECT v FROM coll_p INDEXED BY idx_cp_nc "
                      "WHERE tag = 'abc' AND tag COLLATE BINARY = 'abc'");
  EXPECT_EQ(std::string::npos, cp_nc_plan.find("COVERING")) << cp_nc_plan;
  EXPECT_EQ((std::vector<std::string>{"10"}),
            QueryRows(session,
                      "SELECT v FROM coll_p INDEXED BY idx_cp_nc "
                      "WHERE tag = 'abc' AND tag COLLATE BINARY = 'abc'"));
  EXPECT_EQ((std::vector<std::string>{"10", "20"}),
            QueryRows(session, "SELECT v FROM coll_p WHERE tag = 'abc' ORDER BY v"));

  // 8) Single-table column-equivalence partial predicate (`a = b`) remains sound with transitive
  // eq.
  Exec(session, "CREATE TABLE eq_p(id INTEGER PRIMARY KEY, a INT, b INT, c INT)");
  Exec(session, "INSERT INTO eq_p VALUES (1, 5, 5, 100), (2, 4, 5, 200), (3, 6, 6, 300)");
  Exec(session, "CREATE INDEX idx_eq_p ON eq_p(c) WHERE a = b");
  EXPECT_EQ((std::vector<std::string>{"100"}),
            QueryRows(session, "SELECT c FROM eq_p INDEXED BY idx_eq_p WHERE a = b AND b = 5"));
  AssertIntegrityOk(session);
}

}  // namespace
}  // namespace modern_sqlite
