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

#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDir final {
 public:
  explicit TempDir(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("modern-sqlite-temp-attach-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
            std::to_string(counter.fetch_add(1)));
    std::filesystem::create_directories(dir_);
  }

  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  [[nodiscard]] std::filesystem::path file(std::string_view name) const { return dir_ / name; }

 private:
  std::filesystem::path dir_;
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
      [[maybe_unused]] const Status fin = prepared->statement->Finalize();
      return std::unexpected(std::move(step.error()));
    }
    if (*step == WriteStep::kDone) {
      break;
    }
  }
  return prepared->statement->Finalize();
}

std::vector<std::vector<SqlValue>> Query(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    return {};
  }
  std::vector<std::vector<SqlValue>> rows;
  while (true) {
    const auto step = Must(prepared.statement->Step());
    if (step == WriteStep::kDone) {
      break;
    }
    std::vector<SqlValue> row;
    for (const SqlValue& val : prepared.statement->row()) {
      row.push_back(val.Clone());
    }
    rows.push_back(std::move(row));
  }
  const auto finalized = prepared.statement->Finalize();
  if (!finalized.has_value()) {
    throw std::runtime_error(finalized.error().ToString());
  }
  return rows;
}

std::string FormatSqlPath(const std::filesystem::path& path) {
  std::string raw = path.string();
  std::string out;
  out.reserve(raw.size() + 2U);
  out.push_back('\'');
  for (const char ch : raw) {
    if (ch == '\'') {
      out.push_back('\'');
    }
    out.push_back(ch);
  }
  out.push_back('\'');
  return out;
}

void ExpectInt(const SqlValue& actual, std::int64_t expected) {
  ASSERT_EQ(SqlValueType::kInteger, actual.type());
  EXPECT_EQ(expected, actual.integer_value().value_or(-999999));
}

void ExpectText(const SqlValue& actual, std::string_view expected) {
  ASSERT_EQ(SqlValueType::kText, actual.type());
  ASSERT_TRUE(actual.text_value().has_value());
  EXPECT_EQ(expected, actual.text_value()->bytes());
}

TEST(TempTableAndAttach, TempTableCrudIndexesConstraintsAndSessionIsolation) {
  TempDir dir{"temp-crud"};
  const auto main_path = dir.file("main.db");

  {
    WriteSession session = Must(WriteSession::Open(main_path.string()));
    Exec(session, "CREATE TABLE persistent_t(id INTEGER PRIMARY KEY, label TEXT)");
    Exec(session, "INSERT INTO persistent_t VALUES (1, 'disk')");

    Exec(session,
         "CREATE TEMP TABLE scratch("
         "id INTEGER PRIMARY KEY AUTOINCREMENT, "
         "name TEXT NOT NULL UNIQUE, "
         "score INTEGER DEFAULT 10 CHECK(score >= 0))");
    Exec(session, "CREATE TEMPORARY TABLE IF NOT EXISTS scratch(id INTEGER)");
    Exec(session, "CREATE TABLE temp.scratch2(k TEXT PRIMARY KEY, v INT)");
    Exec(session, "CREATE TEMP TABLE strict_tmp(id INT PRIMARY KEY, s TEXT) STRICT");

    EXPECT_FALSE(TryExec(session, "CREATE TEMP TABLE scratch(x INT)").has_value());

    Exec(session, "INSERT INTO scratch(name, score) VALUES ('alpha', 42), ('beta', 17)");
    Exec(session, "INSERT INTO temp.scratch(name) VALUES ('gamma')");
    Exec(session, "INSERT INTO scratch2 VALUES ('k1', 100), ('k2', 200)");
    Exec(session, "INSERT INTO strict_tmp VALUES (1, 'ok')");
    EXPECT_FALSE(
        TryExec(session, "INSERT INTO strict_tmp VALUES ('not_an_int', 'ok')").has_value());
    EXPECT_FALSE(
        TryExec(session, "INSERT INTO scratch(name, score) VALUES ('bad', -1)").has_value());
    EXPECT_FALSE(
        TryExec(session, "INSERT INTO scratch(name, score) VALUES ('alpha', 99)").has_value());

    Exec(session, "CREATE INDEX idx_scratch_score ON scratch(score)");
    Exec(session, "UPDATE scratch SET score = score + 5 WHERE name = 'beta'");
    Exec(session, "DELETE FROM scratch WHERE name = 'gamma'");

    const auto rows = Query(session, "SELECT id, name, score FROM scratch ORDER BY score DESC");
    ASSERT_EQ(2U, rows.size());
    ExpectInt(rows[0][0], 1);
    ExpectText(rows[0][1], "alpha");
    ExpectInt(rows[0][2], 42);
    ExpectInt(rows[1][0], 2);
    ExpectText(rows[1][1], "beta");
    ExpectInt(rows[1][2], 22);

    const auto wr = Query(session, "SELECT k, v FROM temp.scratch2 ORDER BY k");
    ASSERT_EQ(2U, wr.size());
    ExpectText(wr[0][0], "k1");
    ExpectInt(wr[0][1], 100);

    // sqlite_temp_schema and PRAGMAs reflect temp tables and indexes.
    const auto temp_schema = Query(
        session,
        "SELECT type, name FROM sqlite_temp_schema WHERE type IN ('table','index') ORDER BY type, "
        "name");
    bool saw_scratch = false;
    bool saw_index = false;
    for (const auto& r : temp_schema) {
      if (r[0].text_value().has_value() && r[1].text_value().has_value()) {
        if (r[0].text_value()->bytes() == "table" && r[1].text_value()->bytes() == "scratch") {
          saw_scratch = true;
        }
        if (r[0].text_value()->bytes() == "index" &&
            r[1].text_value()->bytes() == "idx_scratch_score") {
          saw_index = true;
        }
      }
    }
    EXPECT_TRUE(saw_scratch);
    EXPECT_TRUE(saw_index);

    const auto db_list = Query(session, "PRAGMA database_list");
    ASSERT_EQ(2U, db_list.size());
    ExpectText(db_list[0][1], "main");
    ExpectText(db_list[1][1], "temp");

    const auto ti = Query(session, "PRAGMA temp.table_info(scratch)");
    ASSERT_EQ(3U, ti.size());
    ExpectText(ti[0][1], "id");
    ExpectText(ti[1][1], "name");
    ExpectText(ti[2][1], "score");

    const auto il = Query(session, "PRAGMA temp.index_list(scratch)");
    EXPECT_GE(il.size(), 1U);

    const auto ic_temp = Query(session, "PRAGMA temp.integrity_check");
    ASSERT_EQ(1U, ic_temp.size());
    ExpectText(ic_temp[0][0], "ok");

    const auto ic_main = Query(session, "PRAGMA integrity_check");
    ASSERT_EQ(1U, ic_main.size());
    ExpectText(ic_main[0][0], "ok");

    Exec(session, "DROP INDEX temp.idx_scratch_score");
    Exec(session, "DROP TABLE scratch2");
    EXPECT_FALSE(TryExec(session, "SELECT * FROM scratch2").has_value());
  }

  // Reopen main database: temp tables must be gone and main DB intact.
  {
    WriteSession session = Must(WriteSession::Open(main_path.string()));
    EXPECT_FALSE(TryExec(session, "SELECT * FROM scratch").has_value());
    const auto rows = Query(session, "SELECT id, label FROM persistent_t");
    ASSERT_EQ(1U, rows.size());
    ExpectText(rows[0][1], "disk");
    const auto ic = Query(session, "PRAGMA integrity_check");
    ASSERT_EQ(1U, ic.size());
    ExpectText(ic[0][0], "ok");
  }
}

TEST(TempTableAndAttach, TempTableShadowsMainAndRecompilesPreparedStatement) {
  WriteSession session = Must(WriteSession::Open(":memory:"));
  Exec(session, "CREATE TABLE items(id INTEGER PRIMARY KEY, src TEXT)");
  Exec(session, "INSERT INTO items VALUES (1, 'main_row')");

  auto prepared = Must(session.Prepare(Utf8View{"SELECT src FROM items ORDER BY id"}));
  ASSERT_TRUE(prepared.statement.has_value());
  {
    ASSERT_EQ(WriteStep::kRow, Must(prepared.statement->Step()));
    ExpectText(prepared.statement->row()[0], "main_row");
    ASSERT_EQ(WriteStep::kDone, Must(prepared.statement->Step()));
    ASSERT_TRUE(prepared.statement->Reset().has_value());
  }

  // Shadow main.items with temp.items.
  Exec(session, "CREATE TEMP TABLE items(id INTEGER PRIMARY KEY, src TEXT)");
  Exec(session, "INSERT INTO items VALUES (1, 'temp_row')");

  // Re-executing the previously prepared statement must pick up the temp shadow!
  {
    ASSERT_EQ(WriteStep::kRow, Must(prepared.statement->Step()));
    ExpectText(prepared.statement->row()[0], "temp_row");
    ASSERT_EQ(WriteStep::kDone, Must(prepared.statement->Step()));
    ASSERT_TRUE(prepared.statement->Finalize().has_value());
  }

  // Explicit schema qualification accesses both independently.
  const auto joined =
      Query(session, "SELECT m.src, t.src FROM main.items m JOIN temp.items t ON m.id = t.id");
  ASSERT_EQ(1U, joined.size());
  ExpectText(joined[0][0], "main_row");
  ExpectText(joined[0][1], "temp_row");

  // Dropping unqualified drops temp shadow first; main.items remains intact.
  Exec(session, "DROP TABLE items");
  const auto after_drop = Query(session, "SELECT src FROM items");
  ASSERT_EQ(1U, after_drop.size());
  ExpectText(after_drop[0][0], "main_row");
}

TEST(TempTableAndAttach, TempTableCtasAlterAndTransactions) {
  WriteSession session = Must(WriteSession::Open(":memory:"));
  Exec(session, "CREATE TABLE base(a INT, b TEXT)");
  Exec(session, "INSERT INTO base VALUES (1, 'x'), (2, 'y'), (3, 'z')");

  // CREATE TEMP TABLE AS SELECT with bound parameter.
  {
    auto prep = Must(session.Prepare(
        Utf8View{"CREATE TEMP TABLE filtered AS SELECT a, b FROM base WHERE a >= ?"}));
    ASSERT_TRUE(prep.statement.has_value());
    ASSERT_TRUE(prep.statement->BindInt64(1U, 2).has_value());
    ASSERT_EQ(WriteStep::kDone, Must(prep.statement->Step()));
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }
  const auto ctas_rows = Query(session, "SELECT a, b FROM filtered ORDER BY a");
  ASSERT_EQ(2U, ctas_rows.size());
  ExpectInt(ctas_rows[0][0], 2);
  ExpectInt(ctas_rows[1][0], 3);

  // ALTER TABLE on temp table.
  Exec(session, "ALTER TABLE filtered ADD COLUMN c TEXT DEFAULT 'def'");
  Exec(session, "ALTER TABLE temp.filtered RENAME COLUMN b TO label");
  Exec(session, "ALTER TABLE filtered RENAME TO filtered_v2");
  const auto altered = Query(session, "SELECT a, label, c FROM filtered_v2 ORDER BY a");
  ASSERT_EQ(2U, altered.size());
  ExpectText(altered[0][1], "y");
  ExpectText(altered[0][2], "def");

  // Transaction rollback removes temp table created inside transaction.
  Exec(session, "BEGIN");
  Exec(session, "CREATE TEMP TABLE ephemeral(x INT)");
  Exec(session, "INSERT INTO ephemeral VALUES (99)");
  const auto in_tx = Query(session, "SELECT x FROM ephemeral");
  ASSERT_EQ(1U, in_tx.size());
  Exec(session, "ROLLBACK");
  EXPECT_FALSE(TryExec(session, "SELECT * FROM ephemeral").has_value());

  // Savepoint rollback undoes temp DDL and DML while keeping outer work.
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO filtered_v2(a, label, c) VALUES (4, 'w', 'kept')");
  Exec(session, "SAVEPOINT sp1");
  Exec(session, "CREATE TEMP TABLE sp_tmp(v INT)");
  Exec(session, "INSERT INTO filtered_v2(a, label, c) VALUES (5, 'drop', 'gone')");
  Exec(session, "ROLLBACK TO sp1");
  Exec(session, "RELEASE sp1");
  Exec(session, "COMMIT");

  EXPECT_FALSE(TryExec(session, "SELECT * FROM sp_tmp").has_value());
  const auto after_tx = Query(session, "SELECT a FROM filtered_v2 ORDER BY a");
  ASSERT_EQ(3U, after_tx.size());
  ExpectInt(after_tx[2][0], 4);
}

TEST(TempTableAndAttach, AttachDetachFileAndMemoryCrossDbOperations) {
  TempDir dir{"attach-file"};
  const auto main_path = dir.file("main.db");
  const auto aux_path = dir.file("aux.db");

  // Pre-populate aux.db in a separate session.
  {
    WriteSession aux = Must(WriteSession::Open(aux_path.string()));
    Exec(aux, "CREATE TABLE catalog_items(id INTEGER PRIMARY KEY, price INT)");
    Exec(aux, "INSERT INTO catalog_items VALUES (1, 100), (2, 250)");
  }

  {
    WriteSession session = Must(WriteSession::Open(main_path.string()));
    Exec(session, "CREATE TABLE orders(id INTEGER PRIMARY KEY, item_id INT, qty INT)");
    Exec(session, "INSERT INTO orders VALUES (10, 1, 3), (11, 2, 2)");

    Exec(session, "ATTACH DATABASE " + FormatSqlPath(aux_path) + " AS aux");
    Exec(session, "ATTACH ':memory:' AS memdb");
    Exec(session, "ATTACH NULL AS memnull");

    // PRAGMA database_list shows main + all attached DBs.
    const auto dbs = Query(session, "PRAGMA database_list");
    ASSERT_EQ(4U, dbs.size());
    ExpectText(dbs[0][1], "main");
    ExpectText(dbs[1][1], "aux");
    ExpectText(dbs[2][1], "memdb");
    ExpectText(dbs[3][1], "memnull");

    // Cross-DB JOIN across main, aux, and temp.
    Exec(session, "CREATE TEMP TABLE discounts(item_id INT, pct INT)");
    Exec(session, "INSERT INTO discounts VALUES (1, 10), (2, 20)");

    const auto joined = Query(session,
                              "SELECT o.id, c.price * o.qty - d.pct "
                              "FROM main.orders o "
                              "JOIN aux.catalog_items c ON o.item_id = c.id "
                              "JOIN temp.discounts d ON d.item_id = c.id "
                              "ORDER BY o.id");
    ASSERT_EQ(2U, joined.size());
    ExpectInt(joined[0][0], 10);
    ExpectInt(joined[0][1], 290);
    ExpectInt(joined[1][0], 11);
    ExpectInt(joined[1][1], 480);

    // Write into attached DBs: CREATE TABLE, CREATE INDEX, INSERT SELECT, CTAS, ALTER, DROP.
    Exec(session, "CREATE TABLE memdb.summary(order_id INT, total INT)");
    Exec(session,
         "INSERT INTO memdb.summary "
         "SELECT o.id, c.price * o.qty FROM orders o JOIN aux.catalog_items c ON o.item_id = c.id");
    const auto sum_rows =
        Query(session, "SELECT order_id, total FROM memdb.summary ORDER BY order_id");
    ASSERT_EQ(2U, sum_rows.size());
    ExpectInt(sum_rows[0][1], 300);
    ExpectInt(sum_rows[1][1], 500);

    Exec(session,
         "CREATE TABLE aux.audit AS SELECT id, price FROM aux.catalog_items WHERE price > 150");
    Exec(session, "CREATE INDEX aux.idx_audit_price ON audit(price)");
    Exec(session, "ALTER TABLE aux.audit ADD COLUMN note TEXT DEFAULT 'ok'");
    Exec(session, "INSERT INTO aux.catalog_items VALUES (3, 999)");

    // Schema inspection on attached DB.
    const auto aux_schema =
        Query(session, "SELECT type, name FROM aux.sqlite_schema ORDER BY type, name");
    EXPECT_GE(aux_schema.size(), 3U);

    const auto aux_ti = Query(session, "PRAGMA aux.table_info(audit)");
    ASSERT_EQ(3U, aux_ti.size());
    ExpectText(aux_ti[2][1], "note");

    const auto aux_tl = Query(session, "PRAGMA aux.table_list");
    EXPECT_GE(aux_tl.size(), 2U);

    const auto aux_ic = Query(session, "PRAGMA aux.integrity_check");
    ASSERT_EQ(1U, aux_ic.size());
    ExpectText(aux_ic[0][0], "ok");

    // Multi-DB transaction commit and rollback.
    Exec(session, "BEGIN");
    Exec(session, "INSERT INTO main.orders VALUES (99, 1, 1)");
    Exec(session, "INSERT INTO aux.catalog_items VALUES (99, 1)");
    Exec(session, "ROLLBACK");

    EXPECT_EQ(2U, Query(session, "SELECT * FROM main.orders").size());
    EXPECT_EQ(3U, Query(session, "SELECT * FROM aux.catalog_items").size());

    Exec(session, "BEGIN");
    Exec(session, "INSERT INTO main.orders VALUES (12, 3, 1)");
    Exec(session, "UPDATE aux.catalog_items SET price = 555 WHERE id = 3");
    Exec(session, "COMMIT");

    Exec(session, "DETACH DATABASE memnull");
    Exec(session, "DETACH memdb");
    Exec(session, "DETACH DATABASE aux");
    EXPECT_FALSE(TryExec(session, "SELECT * FROM aux.catalog_items").has_value());
  }

  // Reopen aux.db standalone and verify persistence and integrity.
  {
    WriteSession aux = Must(WriteSession::Open(aux_path.string()));
    const auto items = Query(aux, "SELECT id, price FROM catalog_items ORDER BY id");
    ASSERT_EQ(3U, items.size());
    ExpectInt(items[2][1], 555);

    const auto audit = Query(aux, "SELECT id, price, note FROM audit");
    ASSERT_EQ(1U, audit.size());
    ExpectInt(audit[0][0], 2);
    ExpectText(audit[0][2], "ok");

    const auto ic = Query(aux, "PRAGMA integrity_check");
    ASSERT_EQ(1U, ic.size());
    ExpectText(ic[0][0], "ok");
  }
}

TEST(TempTableAndAttach, AttachParameterExpressionAndErrorPaths) {
  TempDir dir{"attach-errors"};
  const auto main_path = dir.file("main.db");
  const auto dyn_path = dir.file("dyn.db");
  const auto corrupt_path = dir.file("corrupt.db");

  {
    std::ofstream out(corrupt_path, std::ios::binary);
    out << "this is definitely not a valid sqlite database file at all!!";
  }

  WriteSession session = Must(WriteSession::Open(main_path.string()));
  Exec(session, "CREATE TABLE t(x INT)");
  Exec(session, "INSERT INTO t VALUES (1), (2)");

  // Bound parameter ATTACH.
  {
    auto prep = Must(session.Prepare(Utf8View{"ATTACH DATABASE ? AS bound_db"}));
    ASSERT_TRUE(prep.statement.has_value());
    ASSERT_TRUE(prep.statement->Bind(1U, SqlValue::Text(dyn_path.string())).has_value());
    ASSERT_EQ(WriteStep::kDone, Must(prep.statement->Step()));
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }
  Exec(session, "CREATE TABLE bound_db.k(v INT)");
  Exec(session, "INSERT INTO bound_db.k VALUES (42)");
  const auto r = Query(session, "SELECT v FROM bound_db.k");
  ASSERT_EQ(1U, r.size());
  ExpectInt(r[0][0], 42);

  // Expression ATTACH.
  Exec(session, "ATTACH ':mem' || 'ory:' AS expr_db");
  Exec(session, "CREATE TABLE expr_db.e(v TEXT)");
  Exec(session, "INSERT INTO expr_db.e VALUES ('hi')");
  ExpectText(Query(session, "SELECT v FROM expr_db.e")[0][0], "hi");

  // Duplicate / reserved aliases fail cleanly.
  EXPECT_FALSE(TryExec(session, "ATTACH ':memory:' AS main").has_value());
  EXPECT_FALSE(TryExec(session, "ATTACH ':memory:' AS MAIN").has_value());
  EXPECT_FALSE(TryExec(session, "ATTACH ':memory:' AS temp").has_value());
  EXPECT_FALSE(TryExec(session, "ATTACH ':memory:' AS TEMP").has_value());
  EXPECT_FALSE(TryExec(session, "ATTACH ':memory:' AS bound_db").has_value());
  EXPECT_FALSE(TryExec(session, "ATTACH ':memory:' AS BOUND_DB").has_value());

  // Cannot detach main, temp, or unknown.
  EXPECT_FALSE(TryExec(session, "DETACH main").has_value());
  EXPECT_FALSE(TryExec(session, "DETACH temp").has_value());
  EXPECT_FALSE(TryExec(session, "DETACH unknown_db").has_value());

  // Cannot ATTACH or DETACH inside a transaction.
  Exec(session, "BEGIN");
  EXPECT_FALSE(TryExec(session, "ATTACH ':memory:' AS in_tx").has_value());
  EXPECT_FALSE(TryExec(session, "DETACH bound_db").has_value());
  Exec(session, "COMMIT");

  // Attaching a non-database file fails and does NOT leave a dangling alias.
  EXPECT_FALSE(
      TryExec(session, "ATTACH " + FormatSqlPath(corrupt_path) + " AS bad_db").has_value());
  EXPECT_FALSE(TryExec(session, "DETACH bad_db").has_value());

  // Cannot DETACH while a query statement is actively mid-row.
  {
    auto active = Must(session.Prepare(Utf8View{"SELECT x FROM t ORDER BY x"}));
    ASSERT_TRUE(active.statement.has_value());
    ASSERT_EQ(WriteStep::kRow, Must(active.statement->Step()));
    const Status detach_locked = TryExec(session, "DETACH bound_db");
    ASSERT_FALSE(detach_locked.has_value());
    EXPECT_EQ(ErrorCode::kLocked, detach_locked.error().code());
    ASSERT_TRUE(active.statement->Finalize().has_value());
  }

  // After active statement finishes, DETACH succeeds.
  Exec(session, "DETACH bound_db");
  Exec(session, "DETACH expr_db");
}

TEST(TempTableAndAttach, FreshTxRollbackReadOnlyMainAndQualifiedWildcards) {
  TempDir dir{"edge-cases"};
  const auto main_path = dir.file("main.db");

  // 1. Fresh session: CREATE TEMP TABLE inside BEGIN ... ROLLBACK before temp was ever opened.
  {
    WriteSession session = Must(WriteSession::Open(":memory:"));
    Exec(session, "BEGIN");
    Exec(session, "CREATE TEMP TABLE first_tmp(x INT)");
    Exec(session, "INSERT INTO first_tmp VALUES (7)");
    ExpectInt(Query(session, "SELECT x FROM first_tmp")[0][0], 7);
    Exec(session, "ROLLBACK");
    EXPECT_FALSE(TryExec(session, "SELECT * FROM first_tmp").has_value());
  }

  // 2. Temp tables on an untouched main DB leave main page_count == 0.
  {
    WriteSession session = Must(WriteSession::Open(main_path.string()));
    Exec(session, "CREATE TEMP TABLE only_tmp(k INT)");
    Exec(session, "INSERT INTO only_tmp VALUES (10), (20)");
    EXPECT_EQ(2U, Query(session, "SELECT k FROM only_tmp").size());
    ExpectInt(Query(session, "PRAGMA page_count")[0][0], 0);

    // Temp view + temp table coexist in PRAGMA temp.table_list and sqlite_temp_schema.
    Exec(session, "CREATE TEMP VIEW v_only AS SELECT k * 2 AS k2 FROM only_tmp");
    const auto vrows = Query(session, "SELECT k2 FROM v_only ORDER BY k2");
    ASSERT_EQ(2U, vrows.size());
    ExpectInt(vrows[0][0], 20);
    ExpectInt(vrows[1][0], 40);
    const auto tl = Query(session, "PRAGMA temp.table_list");
    EXPECT_GE(tl.size(), 3U);  // only_tmp, v_only, sqlite_temp_schema
  }

  // 3. Populate main.db, then open it READ-ONLY and use TEMP + ATTACH ':memory:'.
  {
    WriteSession rw = Must(WriteSession::Open(main_path.string()));
    Exec(rw, "CREATE TABLE items(id INT, label TEXT)");
    Exec(rw, "INSERT INTO items VALUES (1, 'ro_main')");
  }
  {
    WriteSession ro = Must(WriteSession::Open(main_path.string(), {.read_only = true}));
    EXPECT_FALSE(TryExec(ro, "INSERT INTO items VALUES (2, 'fail')").has_value());

    Exec(ro, "CREATE TEMP TABLE items(id INT, label TEXT)");
    Exec(ro, "INSERT INTO items VALUES (1, 'rw_temp')");

    // Three-part schema.table.column references and aliased wildcards on shadowed tables.
    const auto qcols =
        Query(ro,
              "SELECT main.items.id, main.items.label, temp.items.id, temp.items.label "
              "FROM main.items, temp.items");
    ASSERT_EQ(1U, qcols.size());
    ASSERT_EQ(4U, qcols[0].size());
    ExpectInt(qcols[0][0], 1);
    ExpectText(qcols[0][1], "ro_main");
    ExpectInt(qcols[0][2], 1);
    ExpectText(qcols[0][3], "rw_temp");

    const auto qstar = Query(ro, "SELECT m.*, t.* FROM main.items m, temp.items t");
    ASSERT_EQ(1U, qstar.size());
    ASSERT_EQ(4U, qstar[0].size());
    ExpectInt(qstar[0][0], 1);
    ExpectText(qstar[0][1], "ro_main");
    ExpectInt(qstar[0][2], 1);
    ExpectText(qstar[0][3], "rw_temp");

    // ATTACH writable in-memory DB on a read-only main session.
    Exec(ro, "ATTACH ':memory:' AS scratch_mem");
    Exec(ro, "CREATE TABLE scratch_mem.out_tbl(v TEXT)");
    Exec(ro, "INSERT INTO scratch_mem.out_tbl SELECT label FROM main.items");
    ExpectText(Query(ro, "SELECT v FROM scratch_mem.out_tbl")[0][0], "ro_main");
    Exec(ro, "CREATE INDEX scratch_mem.idx_out ON out_tbl(v)");
    Exec(ro, "DROP INDEX idx_out");
    Exec(ro, "DETACH scratch_mem");
  }
}

}  // namespace
}  // namespace modern_sqlite
