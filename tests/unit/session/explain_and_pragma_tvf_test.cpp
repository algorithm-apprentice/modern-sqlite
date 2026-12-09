#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/session/read_session.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDir final {
 public:
  explicit TempDir(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0U};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("modern-sqlite-explain-ptvf-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
            std::to_string(counter.fetch_add(1U)));
    std::filesystem::create_directories(dir_);
  }

  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] std::string FilePath(std::string_view name) const {
    return (dir_ / name).generic_string();
  }

 private:
  std::filesystem::path dir_{};
};

template <typename T>
T Must(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void ExecAll(WriteSession& session, std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prepared = Must(session.Prepare(Utf8View{sql.substr(offset)}));
    offset += prepared.next_offset.value();
    if (!prepared.statement.has_value()) {
      break;
    }
    while (Must(prepared.statement->Step()) == WriteStep::Row) {
    }
  }
}

struct QueryResult {
  std::vector<std::string> columns{};
  std::vector<std::vector<SqlValue>> rows{};
};

QueryResult Query(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    throw std::runtime_error("expected prepared statement for query");
  }
  auto& stmt = *prepared.statement;
  QueryResult out;
  for (const ResultColumnMetadata& col : stmt.result_columns()) {
    out.columns.push_back(col.name);
  }
  while (Must(stmt.Step()) == WriteStep::Row) {
    std::vector<SqlValue> copy;
    for (const SqlValue& val : stmt.row()) {
      copy.push_back(val.Clone());
    }
    out.rows.push_back(std::move(copy));
  }
  return out;
}

std::string ValueStr(const SqlValue& v) {
  switch (v.type()) {
    case SqlValueType::Null:
      return "<NULL>";
    case SqlValueType::Integer:
      if (const auto iv = v.integer_value(); iv.has_value()) {
        return std::to_string(*iv);
      }
      return "<INT?>";
    case SqlValueType::Real:
      if (const auto rv = v.real_value(); rv.has_value()) {
        return std::to_string(*rv);
      }
      return "<REAL?>";
    case SqlValueType::Text:
      if (const auto tv = v.text_value(); tv.has_value()) {
        return std::string{tv->bytes()};
      }
      return "<TEXT?>";
    case SqlValueType::Blob:
      return "<BLOB>";
  }
  return "<UNKNOWN>";
}

TEST(ExplainTest, ExplainBytecodeDisassemblesAndHasZeroSideEffects) {
  auto session = Must(WriteSession::Open(":memory:"));
  ExecAll(session,
          "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b TEXT);"
          "CREATE TABLE s(id INTEGER PRIMARY KEY, b TEXT);"
          "CREATE INDEX idx_a ON t(a);"
          "INSERT INTO t VALUES (1, 10, 'one'), (2, 20, 'two');"
          "INSERT INTO s VALUES (1, 'updated');");

  // 1. EXPLAIN SELECT returns 8 columns (addr, opcode, p1, p2, p3, p4, p5, comment).
  {
    auto prepared = Must(session.Prepare(Utf8View{"EXPLAIN SELECT * FROM t WHERE a = ?1"}));
    ASSERT_TRUE(prepared.statement.has_value());
    auto& stmt = *prepared.statement;
    EXPECT_EQ(stmt.explain_mode(), 1);
    EXPECT_TRUE(stmt.read_only());
    EXPECT_EQ(stmt.parameter_count(), 1U);
    ASSERT_TRUE(stmt.BindInt64(1U, 10).has_value());
    EXPECT_EQ(Must(stmt.ExpandedSql()), "EXPLAIN SELECT * FROM t WHERE a = 10");
    ASSERT_TRUE(stmt.ClearBindings().has_value());
    EXPECT_EQ(Must(stmt.ExpandedSql()), "EXPLAIN SELECT * FROM t WHERE a = NULL");
    ASSERT_TRUE(stmt.BindInt64(1U, 10).has_value());

    const std::vector<std::string> expected_cols = {"addr", "opcode", "p1", "p2",
                                                    "p3",   "p4",     "p5", "comment"};
    std::vector<std::string> actual_cols;
    for (const auto& c : stmt.result_columns()) {
      actual_cols.push_back(c.name);
    }
    EXPECT_EQ(actual_cols, expected_cols);

    std::vector<std::string> opcodes;
    std::int64_t expected_addr = 0;
    while (Must(stmt.Step()) == WriteStep::Row) {
      ASSERT_EQ(stmt.row().size(), 8U);
      EXPECT_EQ(stmt.row()[0].integer_value(), expected_addr++);
      const auto op_text = stmt.row()[1].text_value();
      ASSERT_TRUE(op_text.has_value());
      opcodes.emplace_back(op_text->bytes());
    }
    EXPECT_FALSE(opcodes.empty());
    EXPECT_TRUE(std::ranges::any_of(opcodes, [](std::string_view op) { return op == "halt"; }));

    // Reset and re-step produces the identical bytecode listing.
    ASSERT_TRUE(stmt.Reset().has_value());
    std::size_t recount = 0U;
    while (Must(stmt.Step()) == WriteStep::Row) {
      ++recount;
    }
    EXPECT_EQ(recount, opcodes.size());
  }

  // 2. EXPLAIN on DML, DDL, PRAGMA, TCL, UPDATE FROM, RETURNING must NEVER mutate state.
  for (const std::string_view stmt_sql : {
           std::string_view{"EXPLAIN INSERT INTO t VALUES (99, 99, 'nope')"},
           std::string_view{"EXPLAIN INSERT INTO t VALUES (98, 98, 'r') RETURNING id, b"},
           std::string_view{"EXPLAIN UPDATE t SET b = 'mutated'"},
           std::string_view{"EXPLAIN UPDATE t SET b = s.b FROM s WHERE t.id = s.id"},
           std::string_view{"EXPLAIN DELETE FROM t"},
           std::string_view{"EXPLAIN CREATE TABLE should_not_exist(x INT)"},
           std::string_view{"EXPLAIN DROP TABLE t"},
           std::string_view{"EXPLAIN ALTER TABLE t ADD COLUMN z INT"},
           std::string_view{"EXPLAIN PRAGMA foreign_keys = ON"},
           std::string_view{"EXPLAIN BEGIN"},
           std::string_view{"EXPLAIN VACUUM"},
       }) {
    auto prep = Must(session.Prepare(Utf8View{stmt_sql}));
    ASSERT_TRUE(prep.statement.has_value()) << stmt_sql;
    EXPECT_EQ(prep.statement->explain_mode(), 1) << stmt_sql;
    std::size_t rows = 0U;
    while (Must(prep.statement->Step()) == WriteStep::Row) {
      EXPECT_EQ(prep.statement->row().size(), 8U);
      ++rows;
    }
    EXPECT_GT(rows, 0U) << stmt_sql;
  }

  // Verify zero database mutations or connection state changes occurred.
  EXPECT_TRUE(session.autocommit());
  EXPECT_FALSE(session.foreign_keys());
  const auto check = Query(session, "SELECT id, a, b FROM t ORDER BY id");
  ASSERT_EQ(check.rows.size(), 2U);
  EXPECT_EQ(ValueStr(check.rows[0][2]), "one");
  EXPECT_EQ(ValueStr(check.rows[1][2]), "two");
  const auto no_tbl =
      Query(session, "SELECT COUNT(*) FROM sqlite_master WHERE name = 'should_not_exist'");
  EXPECT_EQ(no_tbl.rows[0][0].integer_value(), 0);

  // 3. Multi-statement tail splitting with EXPLAIN.
  {
    const std::string_view multi = "EXPLAIN SELECT 1; SELECT 42;";
    auto p1 = Must(session.Prepare(Utf8View{multi}));
    ASSERT_TRUE(p1.statement.has_value());
    EXPECT_EQ(p1.statement->explain_mode(), 1);
    auto p2 = Must(session.Prepare(Utf8View{multi.substr(p1.next_offset.value())}));
    ASSERT_TRUE(p2.statement.has_value());
    EXPECT_EQ(p2.statement->explain_mode(), 0);
    ASSERT_EQ(Must(p2.statement->Step()), WriteStep::Row);
    EXPECT_EQ(p2.statement->row()[0].integer_value(), 42);
  }

  // 4. Malformed / nested / invalid EXPLAIN statements are rejected cleanly with exact offsets.
  EXPECT_FALSE(session.Prepare(Utf8View{"EXPLAIN"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"EXPLAIN;"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"EXPLAIN EXPLAIN SELECT 1"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"EXPLAIN QUERY SELECT 1"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"CREATE VIEW bad_v AS EXPLAIN SELECT 1"}).has_value());
  {
    const auto err1 = session.Prepare(Utf8View{"EXPLAIN SELECT * FROM no_such_table"});
    ASSERT_FALSE(err1.has_value());
    EXPECT_EQ(err1.error().error_offset(), 22);
    const auto err2 = session.Prepare(Utf8View{"EXPLAIN QUERY PLAN SELECT no_such_col FROM t"});
    ASSERT_FALSE(err2.has_value());
    EXPECT_EQ(err2.error().error_offset(), 26);
  }
  // Comments between EXPLAIN, QUERY, and PLAN are accepted.
  {
    const auto commented = Query(session, "EXPLAIN /* c1 */ QUERY /* c2 */ PLAN SELECT * FROM t");
    ASSERT_FALSE(commented.rows.empty());
    EXPECT_NE(ValueStr(commented.rows[0][3]).find("SCAN t"), std::string::npos);
  }
  // Zero side effects on CTAS, ATTACH/DETACH, triggers, and FTS5 virtual table mutations.
  {
    ExecAll(session,
            "CREATE TABLE log_t(msg TEXT);"
            "CREATE TRIGGER tr_ins AFTER INSERT ON t BEGIN INSERT INTO log_t VALUES ('fired'); END;"
            "CREATE VIRTUAL TABLE docs USING fts5(body);"
            "INSERT INTO docs VALUES ('hello world');");
    for (const std::string_view sql : {
             std::string_view{"EXPLAIN CREATE TABLE ctas_nope AS SELECT * FROM t"},
             std::string_view{"EXPLAIN ATTACH DATABASE ':memory:' AS nope_db"},
             std::string_view{"EXPLAIN INSERT INTO t VALUES (55, 55, 'trig')"},
             std::string_view{"EXPLAIN INSERT INTO docs VALUES ('should not index')"},
         }) {
      auto prep = Must(session.Prepare(Utf8View{sql}));
      ASSERT_TRUE(prep.statement.has_value()) << sql;
      while (Must(prep.statement->Step()) == WriteStep::Row) {
      }
    }
    EXPECT_EQ(Query(session, "SELECT COUNT(*) FROM log_t").rows[0][0].integer_value(), 0);
    EXPECT_EQ(Query(session, "SELECT COUNT(*) FROM docs").rows[0][0].integer_value(), 1);
    EXPECT_EQ(Query(session, "SELECT COUNT(*) FROM sqlite_master WHERE name = 'ctas_nope'")
                  .rows[0][0]
                  .integer_value(),
              0);
    EXPECT_EQ(Query(session, "SELECT COUNT(*) FROM pragma_database_list WHERE name = 'nope_db'")
                  .rows[0][0]
                  .integer_value(),
              0);
  }
}

TEST(ExplainTest, ExplainQueryPlanFormatsAccessPathsAndRepreparesOnIndexCreation) {
  auto session = Must(WriteSession::Open(":memory:"));
  ExecAll(session,
          "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b TEXT);"
          "INSERT INTO t VALUES (1, 10, 'one'), (2, 20, 'two');");

  // 1. Columns are (id, parent, notused, detail); initially SCAN t.
  auto eqp = Must(session.Prepare(Utf8View{"EXPLAIN QUERY PLAN SELECT * FROM t WHERE a = 10"}));
  ASSERT_TRUE(eqp.statement.has_value());
  EXPECT_EQ(eqp.statement->explain_mode(), 2);
  EXPECT_TRUE(eqp.statement->read_only());
  const std::vector<std::string> expected_cols = {"id", "parent", "notused", "detail"};
  std::vector<std::string> actual_cols;
  for (const auto& c : eqp.statement->result_columns()) {
    actual_cols.push_back(c.name);
  }
  EXPECT_EQ(actual_cols, expected_cols);

  ASSERT_EQ(Must(eqp.statement->Step()), WriteStep::Row);
  const std::string detail_before = ValueStr(eqp.statement->row()[3]);
  EXPECT_NE(detail_before.find("SCAN t"), std::string::npos) << detail_before;
  EXPECT_EQ(Must(eqp.statement->Step()), WriteStep::Done);

  // 2. After CREATE INDEX, resetting and re-stepping reprepares to SEARCH t USING INDEX idx_a.
  ASSERT_TRUE(eqp.statement->Reset().has_value());
  ExecAll(session, "CREATE INDEX idx_a ON t(a);");
  ASSERT_EQ(Must(eqp.statement->Step()), WriteStep::Row);
  const std::string detail_after = ValueStr(eqp.statement->row()[3]);
  EXPECT_NE(detail_after.find("idx_a"), std::string::npos) << detail_after;
  EXPECT_EQ(Must(eqp.statement->Step()), WriteStep::Done);

  // 3. PK lookup, subquery hierarchy, ORDER BY temp B-tree, UPDATE/DELETE/INSERT/CREATE.
  const auto pk_plan = Query(session, "EXPLAIN QUERY PLAN SELECT * FROM t WHERE id = 1");
  ASSERT_FALSE(pk_plan.rows.empty());
  EXPECT_NE(ValueStr(pk_plan.rows[0][3]).find("INTEGER PRIMARY KEY"), std::string::npos);

  const auto sub_plan =
      Query(session, "EXPLAIN QUERY PLAN SELECT * FROM t WHERE a IN (SELECT a FROM t)");
  EXPECT_GE(sub_plan.rows.size(), 2U);

  const auto upd_plan = Query(session, "EXPLAIN QUERY PLAN UPDATE t SET b = 'x' WHERE id = 1");
  ASSERT_FALSE(upd_plan.rows.empty());
  EXPECT_NE(ValueStr(upd_plan.rows[0][3]).find("INTEGER PRIMARY KEY"), std::string::npos);
  // Confirm UPDATE did not run.
  EXPECT_EQ(ValueStr(Query(session, "SELECT b FROM t WHERE id = 1").rows[0][0]), "one");

  auto ddl_eqp = Must(session.Prepare(Utf8View{"EXPLAIN QUERY PLAN CREATE TABLE u(x INT)"}));
  ASSERT_TRUE(ddl_eqp.statement.has_value());
  EXPECT_EQ(ddl_eqp.statement->explain_mode(), 2);
  EXPECT_FALSE(ddl_eqp.statement->read_only());
  EXPECT_EQ(Must(ddl_eqp.statement->Step()), WriteStep::Done);
  EXPECT_EQ(Query(session, "SELECT COUNT(*) FROM sqlite_master WHERE name = 'u'")
                .rows[0][0]
                .integer_value(),
            0);

  // 4. INSERT INTO ... SELECT ... and mutation subqueries emit query plan rows (P0-3).
  ExecAll(session, "CREATE TABLE src(x INT, y TEXT); INSERT INTO src VALUES (1, 'a');");
  const auto ins_sel_plan =
      Query(session, "EXPLAIN QUERY PLAN INSERT INTO t(a, b) SELECT x, y FROM src");
  ASSERT_FALSE(ins_sel_plan.rows.empty());
  EXPECT_NE(ValueStr(ins_sel_plan.rows[0][3]).find("SCAN src"), std::string::npos);
  EXPECT_EQ(Query(session, "SELECT COUNT(*) FROM t").rows[0][0].integer_value(), 2);

  const auto del_sub_plan =
      Query(session, "EXPLAIN QUERY PLAN DELETE FROM t WHERE a IN (SELECT x FROM src)");
  ASSERT_GE(del_sub_plan.rows.size(), 2U);
  EXPECT_TRUE(std::ranges::any_of(del_sub_plan.rows, [](const auto& r) {
    return ValueStr(r[3]).find("SCAN src") != std::string::npos;
  }));

  // 5. EXPLAIN reprepares on PRAGMA reverse_unordered_selects change (P0-2).
  auto rev_explain = Must(session.Prepare(Utf8View{"EXPLAIN SELECT * FROM t"}));
  ASSERT_TRUE(rev_explain.statement.has_value());
  std::vector<std::string> ops_before;
  while (Must(rev_explain.statement->Step()) == WriteStep::Row) {
    ops_before.push_back(ValueStr(rev_explain.statement->row()[1]));
  }
  ASSERT_TRUE(rev_explain.statement->Reset().has_value());
  ExecAll(session, "PRAGMA reverse_unordered_selects = ON;");
  std::vector<std::string> ops_after;
  while (Must(rev_explain.statement->Step()) == WriteStep::Row) {
    ops_after.push_back(ValueStr(rev_explain.statement->row()[1]));
  }
  EXPECT_NE(ops_before, ops_after);

  // 6. EXPLAIN QUERY PLAN reprepares when another connection creates an index (P0-2).
  const TempDir tmp{"ext_reprepare"};
  const std::string ext_path = tmp.FilePath("ext.db");
  auto conn1 = Must(WriteSession::Open(ext_path));
  ExecAll(conn1,
          "CREATE TABLE ext_t(id INTEGER PRIMARY KEY, k INT); INSERT INTO ext_t VALUES(1,9);");
  auto ext_eqp =
      Must(conn1.Prepare(Utf8View{"EXPLAIN QUERY PLAN SELECT * FROM ext_t WHERE k = 9"}));
  ASSERT_TRUE(ext_eqp.statement.has_value());
  ASSERT_EQ(Must(ext_eqp.statement->Step()), WriteStep::Row);
  EXPECT_NE(ValueStr(ext_eqp.statement->row()[3]).find("SCAN ext_t"), std::string::npos);
  ASSERT_EQ(Must(ext_eqp.statement->Step()), WriteStep::Done);
  ASSERT_TRUE(ext_eqp.statement->Reset().has_value());
  {
    auto conn2 = Must(WriteSession::Open(ext_path));
    ExecAll(conn2, "CREATE INDEX idx_ext_k ON ext_t(k);");
  }
  ASSERT_EQ(Must(ext_eqp.statement->Step()), WriteStep::Row);
  EXPECT_NE(ValueStr(ext_eqp.statement->row()[3]).find("idx_ext_k"), std::string::npos);
  ASSERT_EQ(Must(ext_eqp.statement->Step()), WriteStep::Done);

  // 7. EXPLAIN recompilation on an attached DB releases prepare-read locks immediately (R2-P0-3).
  const std::string ext_aux_path = tmp.FilePath("ext_aux.db");
  {
    auto aux_init = Must(WriteSession::Open(ext_aux_path));
    ExecAll(aux_init,
            "CREATE TABLE aux_t(id INTEGER PRIMARY KEY, v INT); INSERT INTO aux_t VALUES(1, 5);");
  }
  ExecAll(conn1, "ATTACH DATABASE '" + ext_aux_path + "' AS ext_aux;");
  auto aux_eqp =
      Must(conn1.Prepare(Utf8View{"EXPLAIN QUERY PLAN SELECT * FROM ext_aux.aux_t WHERE v = 5"}));
  ASSERT_TRUE(aux_eqp.statement.has_value());
  ASSERT_EQ(Must(aux_eqp.statement->Step()), WriteStep::Row);
  EXPECT_NE(ValueStr(aux_eqp.statement->row()[3]).find("SCAN aux_t"), std::string::npos);
  ASSERT_EQ(Must(aux_eqp.statement->Step()), WriteStep::Done);
  ASSERT_TRUE(aux_eqp.statement->Reset().has_value());
  {
    auto conn_aux = Must(WriteSession::Open(ext_aux_path));
    ExecAll(conn_aux, "CREATE INDEX idx_aux_v ON aux_t(v);");
  }
  ASSERT_EQ(Must(aux_eqp.statement->Step()), WriteStep::Row);
  EXPECT_NE(ValueStr(aux_eqp.statement->row()[3]).find("idx_aux_v"), std::string::npos);
  ASSERT_EQ(Must(aux_eqp.statement->Step()), WriteStep::Done);
  // Another connection must be able to write to ext_aux_path immediately (no leaked shared lock!).
  {
    auto conn_aux2 = Must(WriteSession::Open(ext_aux_path));
    ExecAll(conn_aux2, "INSERT INTO aux_t VALUES (2, 10);");
  }
}

TEST(ExplainTest, ReadSessionRejectsExplainCleanly) {
  const TempDir tmp{"read_sess"};
  const std::string db_path = tmp.FilePath("r.db");
  {
    auto w = Must(WriteSession::Open(db_path));
    ExecAll(w, "CREATE TABLE t(a INT); INSERT INTO t VALUES (1);");
  }
  auto r = Must(ReadSession::Open(db_path));
  EXPECT_FALSE(r.Prepare(Utf8View{"EXPLAIN SELECT * FROM t"}).has_value());
  EXPECT_FALSE(r.Prepare(Utf8View{"EXPLAIN QUERY PLAN SELECT * FROM t"}).has_value());
}

TEST(PragmaTvfTest, IntrospectionPragmasAndPragmaTableValuedFunctions) {
  const TempDir tmp{"ptvf"};
  const std::string aux_path = tmp.FilePath("aux.db");
  auto session = Must(WriteSession::Open(":memory:"));

  ExecAll(session,
          "PRAGMA foreign_keys = ON;"
          "CREATE TABLE parent(pid INTEGER PRIMARY KEY, pname TEXT NOT NULL);"
          "CREATE TABLE child(cid INTEGER PRIMARY KEY, pid INT REFERENCES parent(pid), "
          "val INT, doubled INT GENERATED ALWAYS AS (val * 2) VIRTUAL);"
          "CREATE INDEX idx_child_val ON child(val);"
          "CREATE TEMP TABLE tt(k INT, v TEXT);"
          "INSERT INTO parent VALUES (1, 'p1');"
          "INSERT INTO child(cid, pid, val) VALUES (10, 1, 5);");
  ExecAll(session, "ATTACH DATABASE '" + aux_path +
                       "' AS aux;"
                       "CREATE TABLE aux.atbl(aid INTEGER PRIMARY KEY, aname TEXT);");

  // 1. New introspection PRAGMAs (direct PRAGMA syntax).
  const auto co = Query(session, "PRAGMA compile_options");
  ASSERT_EQ(co.columns, (std::vector<std::string>{"compile_options"}));
  EXPECT_TRUE(std::ranges::any_of(
      co.rows, [](const auto& r) { return ValueStr(r[0]) == "ENABLE_COLUMN_METADATA"; }));

  const auto cl = Query(session, "PRAGMA collation_list");
  ASSERT_EQ(cl.columns, (std::vector<std::string>{"seq", "name"}));
  EXPECT_TRUE(
      std::ranges::any_of(cl.rows, [](const auto& r) { return ValueStr(r[1]) == "NOCASE"; }));

  const auto fl = Query(session, "PRAGMA function_list");
  ASSERT_EQ(fl.columns,
            (std::vector<std::string>{"name", "builtin", "type", "enc", "narg", "flags"}));
  EXPECT_TRUE(std::ranges::any_of(
      fl.rows, [](const auto& r) { return ValueStr(r[0]) == "abs" && ValueStr(r[2]) == "s"; }));
  EXPECT_TRUE(std::ranges::any_of(
      fl.rows, [](const auto& r) { return ValueStr(r[0]) == "count" && ValueStr(r[2]) == "w"; }));

  const auto ml = Query(session, "PRAGMA module_list");
  ASSERT_EQ(ml.columns, (std::vector<std::string>{"name"}));
  EXPECT_TRUE(std::ranges::any_of(ml.rows, [](const auto& r) { return ValueStr(r[0]) == "fts5"; }));
  EXPECT_TRUE(std::ranges::any_of(
      ml.rows, [](const auto& r) { return ValueStr(r[0]) == "pragma_table_info"; }));

  const auto pl = Query(session, "PRAGMA pragma_list");
  ASSERT_EQ(pl.columns, (std::vector<std::string>{"name"}));
  EXPECT_TRUE(
      std::ranges::any_of(pl.rows, [](const auto& r) { return ValueStr(r[0]) == "table_info"; }));

  // 2. pragma_table_info & pragma_table_xinfo (hidden arg/schema, NULL, temp, attached, errors).
  const auto ti = Query(
      session, "SELECT name, type, pk, arg, schema FROM pragma_table_info('parent') ORDER BY cid");
  ASSERT_EQ(ti.rows.size(), 2U);
  EXPECT_EQ(ValueStr(ti.rows[0][0]), "pid");
  EXPECT_EQ(ti.rows[0][2].integer_value(), 1);
  EXPECT_EQ(ValueStr(ti.rows[0][3]), "parent");
  EXPECT_EQ(ti.rows[0][4].type(), SqlValueType::Null);

  const auto ti_main =
      Query(session, "SELECT name, schema FROM pragma_table_info('parent', 'main') WHERE pk = 1");
  ASSERT_EQ(ti_main.rows.size(), 1U);
  EXPECT_EQ(ValueStr(ti_main.rows[0][0]), "pid");
  EXPECT_EQ(ValueStr(ti_main.rows[0][1]), "main");

  const auto ti_temp =
      Query(session, "SELECT name FROM pragma_table_info('tt', 'temp') ORDER BY cid");
  ASSERT_EQ(ti_temp.rows.size(), 2U);
  EXPECT_EQ(ValueStr(ti_temp.rows[0][0]), "k");

  const auto ti_aux =
      Query(session, "SELECT name FROM pragma_table_info('atbl', 'aux') ORDER BY cid");
  ASSERT_EQ(ti_aux.rows.size(), 2U);
  EXPECT_EQ(ValueStr(ti_aux.rows[1][0]), "aname");

  EXPECT_TRUE(Query(session, "SELECT * FROM pragma_table_info(NULL)").rows.empty());
  EXPECT_EQ(Query(session, "SELECT * FROM pragma_table_info('parent', NULL)").rows.size(), 2U);
  {
    auto bad_stmt =
        Must(session.Prepare(Utf8View{"SELECT * FROM pragma_table_info('parent', 'no_such_db')"}));
    ASSERT_TRUE(bad_stmt.statement.has_value());
    EXPECT_FALSE(bad_stmt.statement->Step().has_value());
  }

  // table_xinfo includes VIRTUAL generated column with hidden = 2.
  const auto txi =
      Query(session, "SELECT name, hidden FROM pragma_table_xinfo('child') ORDER BY cid");
  ASSERT_EQ(txi.rows.size(), 4U);
  EXPECT_EQ(ValueStr(txi.rows[3][0]), "doubled");
  EXPECT_EQ(txi.rows[3][1].integer_value(), 2);

  // table_xinfo works on pragma_* TVFs themselves!
  const auto meta_txi =
      Query(session, "SELECT name, hidden FROM pragma_table_xinfo('pragma_table_info')");
  EXPECT_GE(meta_txi.rows.size(), 8U);

  // 3. Index, foreign key, table_list, database_list, integrity_check, and scalar pragma TVFs.
  const auto il = Query(session, "SELECT name, partial FROM pragma_index_list('child')");
  ASSERT_EQ(il.rows.size(), 1U);
  EXPECT_EQ(ValueStr(il.rows[0][0]), "idx_child_val");

  const auto ii = Query(session, "SELECT name FROM pragma_index_info('idx_child_val')");
  ASSERT_EQ(ii.rows.size(), 1U);
  EXPECT_EQ(ValueStr(ii.rows[0][0]), "val");

  const auto ixi = Query(session, "SELECT name, key FROM pragma_index_xinfo('idx_child_val')");
  ASSERT_GE(ixi.rows.size(), 2U);
  EXPECT_EQ(ValueStr(ixi.rows[0][0]), "val");

  const auto fkl =
      Query(session, R"(SELECT "table", "from", "to" FROM pragma_foreign_key_list('child'))");
  ASSERT_EQ(fkl.rows.size(), 1U);
  EXPECT_EQ(ValueStr(fkl.rows[0][0]), "parent");
  EXPECT_EQ(ValueStr(fkl.rows[0][1]), "pid");
  EXPECT_EQ(ValueStr(fkl.rows[0][2]), "pid");

  EXPECT_TRUE(Query(session, "SELECT * FROM pragma_foreign_key_check").rows.empty());
  EXPECT_EQ(ValueStr(Query(session, "SELECT * FROM pragma_integrity_check").rows[0][0]), "ok");
  EXPECT_EQ(ValueStr(Query(session, "SELECT * FROM pragma_quick_check").rows[0][0]), "ok");

  const auto dbl = Query(session, "SELECT name FROM pragma_database_list ORDER BY seq");
  ASSERT_EQ(dbl.rows.size(), 3U);
  EXPECT_EQ(ValueStr(dbl.rows[0][0]), "main");
  EXPECT_EQ(ValueStr(dbl.rows[1][0]), "temp");
  EXPECT_EQ(ValueStr(dbl.rows[2][0]), "aux");

  EXPECT_EQ(
      Query(session, "SELECT foreign_keys FROM pragma_foreign_keys").rows[0][0].integer_value(), 1);
  EXPECT_EQ(ValueStr(Query(session, "SELECT journal_mode FROM pragma_journal_mode").rows[0][0]),
            "memory");
  EXPECT_EQ(
      ValueStr(Query(session, "SELECT journal_mode FROM pragma_journal_mode('main')").rows[0][0]),
      "memory");
  EXPECT_GT(Query(session, "SELECT page_size FROM pragma_page_size").rows[0][0].integer_value(), 0);
  EXPECT_EQ(ValueStr(Query(session, "SELECT encoding FROM pragma_encoding").rows[0][0]), "UTF-8");
  EXPECT_EQ(
      Query(session, "SELECT user_version FROM pragma_user_version").rows[0][0].integer_value(), 0);
  EXPECT_EQ(Query(session, "SELECT timeout FROM pragma_busy_timeout").rows[0][0].integer_value(),
            0);
  EXPECT_FALSE(Query(session, "SELECT * FROM pragma_compile_options").rows.empty());
  EXPECT_FALSE(Query(session, "SELECT * FROM pragma_collation_list").rows.empty());
  EXPECT_FALSE(
      Query(session, "SELECT * FROM pragma_function_list WHERE name = 'abs'").rows.empty());
  EXPECT_FALSE(Query(session, "SELECT * FROM pragma_module_list WHERE name = 'fts5'").rows.empty());
  EXPECT_FALSE(
      Query(session, "SELECT * FROM pragma_pragma_list WHERE name = 'table_info'").rows.empty());

  // 4. Correlated JOINs across pragma_* TVFs and regular tables (tests active snapshot reuse!).
  const auto corr = Query(session,
                          "SELECT t.name, c.name FROM pragma_table_list AS t "
                          "JOIN pragma_table_info(t.name) AS c "
                          "WHERE t.schema = 'main' AND t.name IN ('parent', 'child') "
                          "ORDER BY t.name, c.cid");
  ASSERT_EQ(corr.rows.size(), 5U);
  EXPECT_EQ(ValueStr(corr.rows[0][0]), "child");
  EXPECT_EQ(ValueStr(corr.rows[0][1]), "cid");
  EXPECT_EQ(ValueStr(corr.rows[3][0]), "parent");
  EXPECT_EQ(ValueStr(corr.rows[3][1]), "pid");

  const auto idx_corr = Query(session,
                              "SELECT il.name, ii.name FROM pragma_index_list('child') AS il "
                              "JOIN pragma_index_info(il.name) AS ii");
  ASSERT_EQ(idx_corr.rows.size(), 1U);
  EXPECT_EQ(ValueStr(idx_corr.rows[0][0]), "idx_child_val");
  EXPECT_EQ(ValueStr(idx_corr.rows[0][1]), "val");

  const auto tbl_join = Query(session,
                              "SELECT p.pname, c.name FROM parent AS p "
                              "JOIN pragma_table_info('parent') AS c WHERE c.pk = 1");
  ASSERT_EQ(tbl_join.rows.size(), 1U);
  EXPECT_EQ(ValueStr(tbl_join.rows[0][0]), "p1");
  EXPECT_EQ(ValueStr(tbl_join.rows[0][1]), "pid");

  // 5. pragma_* TVFs survive DropVirtualTableModules({}).
  ASSERT_TRUE(session.DropVirtualTableModules({}).has_value());
  EXPECT_EQ(Query(session, "SELECT name FROM pragma_table_info('parent')").rows.size(), 2U);

  // 6. Edge-case parity regressions (P0-4 through P0-10).
  // P0-5: NULL arg with invalid schema must still report unknown database.
  {
    auto bad_null =
        Must(session.Prepare(Utf8View{"SELECT * FROM pragma_table_info(NULL, 'no_such_db')"}));
    ASSERT_TRUE(bad_null.statement.has_value());
    EXPECT_FALSE(bad_null.statement->Step().has_value());
  }

  // P0-8: Schema-qualified pragma_page_size, page_count, journal_mode, synchronous, cache_size,
  // and foreign_key_check target the requested schema instead of always reading main.
  {
    const std::string aux2_path = tmp.FilePath("aux2.db");
    ExecAll(session,
            "PRAGMA foreign_keys = OFF;"
            "INSERT INTO child(cid, pid, val) VALUES (99, 999, 1);"
            "ATTACH DATABASE '" +
                aux2_path +
                "' AS aux2;"
                "PRAGMA aux2.page_size = 1024;"
                "CREATE TABLE aux2.ap(id INTEGER PRIMARY KEY);"
                "CREATE TABLE aux2.ac(pid INT REFERENCES ap(id));"
                "INSERT INTO aux2.ac VALUES (777);");
    EXPECT_EQ(
        Query(session, "SELECT page_size FROM pragma_page_size('aux2')").rows[0][0].integer_value(),
        1024);
    EXPECT_GT(Query(session, "SELECT page_count FROM pragma_page_count('aux2')")
                  .rows[0][0]
                  .integer_value(),
              0);
    EXPECT_EQ(
        ValueStr(Query(session, "SELECT journal_mode FROM pragma_journal_mode('aux2')").rows[0][0]),
        "delete");
    EXPECT_EQ(Query(session, "SELECT synchronous FROM pragma_synchronous('temp')")
                  .rows[0][0]
                  .integer_value(),
              0);
    EXPECT_EQ(Query(session, "SELECT cache_size FROM pragma_cache_size('temp')")
                  .rows[0][0]
                  .integer_value(),
              0);
    const auto fk_main =
        Query(session, R"(SELECT "table" FROM pragma_foreign_key_check(NULL, 'main'))");
    ASSERT_EQ(fk_main.rows.size(), 1U);
    EXPECT_EQ(ValueStr(fk_main.rows[0][0]), "child");
    const auto fk_aux2 =
        Query(session, R"(SELECT "table" FROM pragma_foreign_key_check(NULL, 'aux2'))");
    ASSERT_EQ(fk_aux2.rows.size(), 1U);
    EXPECT_EQ(ValueStr(fk_aux2.rows[0][0]), "ac");
    EXPECT_TRUE(
        Query(session, "SELECT * FROM pragma_foreign_key_check(NULL, 'temp')").rows.empty());
    // Active query on aux2 joined with pragma_table_info('parent') (P0-6).
    const auto aux_join = Query(session,
                                "SELECT ac.pid, c.name FROM aux2.ac AS ac "
                                "JOIN pragma_table_info('parent') AS c WHERE c.pk = 1");
    ASSERT_EQ(aux_join.rows.size(), 1U);
    EXPECT_EQ(aux_join.rows[0][0].integer_value(), 777);
    EXPECT_EQ(ValueStr(aux_join.rows[0][1]), "pid");
    // R2-P0-1: Direct schema-qualified PRAGMA foreign_key_check/integrity_check checks target
    // schema at prepare time.
    EXPECT_FALSE(session.Prepare(Utf8View{"PRAGMA aux2.foreign_key_check(parent)"}).has_value());
    EXPECT_FALSE(
        session.Prepare(Utf8View{"EXPLAIN PRAGMA aux2.foreign_key_check(parent)"}).has_value());
    EXPECT_FALSE(session.Prepare(Utf8View{"PRAGMA aux2.integrity_check(parent)"}).has_value());
    EXPECT_TRUE(session.Prepare(Utf8View{"PRAGMA aux2.foreign_key_check(ac)"}).has_value());
    // P0-4: DETACH invalidates schema immediately for pragma_* TVFs (no stale catalog match).
    ExecAll(session, "DETACH DATABASE aux2;");
    auto detached_q =
        Must(session.Prepare(Utf8View{"SELECT * FROM pragma_table_info('ac', 'aux2')"}));
    ASSERT_TRUE(detached_q.statement.has_value());
    EXPECT_FALSE(detached_q.statement->Step().has_value());
  }

  // P0-9: Self-join on pragma_table_info with ON a.arg = b.arg succeeds and returns 4 rows.
  const auto self_join = Query(session,
                               "SELECT a.name, b.name FROM pragma_table_info('parent') AS a "
                               "JOIN pragma_table_info('parent') AS b ON a.arg = b.arg");
  EXPECT_EQ(self_join.rows.size(), 4U);

  // P0-10: Hidden arg column is coerced to TEXT; custom non-window aggregate reports 'a';
  // built-in window functions appear in PRAGMA function_list with type 'w'.
  ExecAll(session, R"(CREATE TABLE "123"(x INT);)");
  const auto arg_typeof = Query(session, "SELECT typeof(arg), arg FROM pragma_table_info(123)");
  ASSERT_EQ(arg_typeof.rows.size(), 1U);
  EXPECT_EQ(ValueStr(arg_typeof.rows[0][0]), "text");
  EXPECT_EQ(ValueStr(arg_typeof.rows[0][1]), "123");

  CustomAggregateHooks non_window_agg{};
  non_window_agg.step = [](std::optional<ByteBuffer>&, const AggregateFunctionContext&,
                           std::span<const SqlValue>, void*) -> Status { return {}; };
  non_window_agg.finalize = [](std::optional<ByteBuffer>&, void*) -> Result<SqlValue> {
    return SqlValue::Integer(42);
  };
  ASSERT_TRUE(session
                  .RegisterAggregateFunction("my_non_win_agg", FunctionArity::Exact(1U),
                                             FunctionDeterminism::Deterministic, non_window_agg)
                  .has_value());
  const auto fn_agg = Query(
      session, "SELECT type, builtin FROM pragma_function_list WHERE name = 'my_non_win_agg'");
  ASSERT_EQ(fn_agg.rows.size(), 1U);
  EXPECT_EQ(ValueStr(fn_agg.rows[0][0]), "a");
  EXPECT_EQ(fn_agg.rows[0][1].integer_value(), 0);
  const auto fn_win =
      Query(session, "SELECT type, narg FROM pragma_function_list WHERE name = 'row_number'");
  ASSERT_EQ(fn_win.rows.size(), 1U);
  EXPECT_EQ(ValueStr(fn_win.rows[0][0]), "w");
  EXPECT_EQ(fn_win.rows[0][1].integer_value(), 0);

  // P0-7: Re-entrant pragma_* query inside a custom scalar function never deadlocks.
  const std::shared_ptr<void> session_ptr{&session, [](void*) noexcept {}};
  ASSERT_TRUE(
      session
          .RegisterScalarFunction(
              "reentrant_col_count", FunctionArity::Exact(1U),
              FunctionDeterminism::NonDeterministic,
              [](const ScalarFunctionContext&, std::span<const SqlValue> args,
                 void* user_data) -> Result<SqlValue> {
                auto* const sess = static_cast<WriteSession*>(user_data);
                const auto tbl = args[0].text_value();
                if (sess == nullptr || !tbl.has_value()) {
                  return SqlValue::Integer(0);
                }
                const auto nested = Query(*sess, "SELECT COUNT(*) FROM pragma_table_info('" +
                                                     std::string{tbl->bytes()} + "')");
                return nested.rows.empty() ? SqlValue::Integer(0) : nested.rows[0][0].Clone();
              },
              session_ptr)
          .has_value());
  const auto reent = Query(session,
                           "SELECT name, reentrant_col_count(name) FROM pragma_table_list "
                           "WHERE name = 'parent'");
  ASSERT_EQ(reent.rows.size(), 1U);
  EXPECT_EQ(reent.rows[0][1].integer_value(), 2);
}

}  // namespace
}  // namespace modern_sqlite
