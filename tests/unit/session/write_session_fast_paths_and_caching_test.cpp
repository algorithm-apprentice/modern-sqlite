#include "tests/unit/session/write_session_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace write_session_test_support;

TEST(WriteSession, Phase12PeekSingleRowLeftJoinCacheAdmissionAndRecursiveDirectWorkingRow) {
  auto session = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(session, "CREATE TABLE p(id INTEGER PRIMARY KEY, name TEXT, score REAL)");
  ExecuteDone(session, "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INTEGER, tag TEXT)");
  ExecuteDone(session, "CREATE INDEX idx_c_pid ON c(pid)");
  ExecuteDone(session, "INSERT INTO p VALUES (1,'alpha',10),(2,'beta',20),(3,'gamma',30)");
  ExecuteDone(session, "INSERT INTO c VALUES (1,1,'x'),(2,1,'yy'),(3,99,'orphan')");

  // 1. Multi-cursor read-only peek_single_row with LEFT JOIN VirtualNull and CallColumnScalar.
  {
    const auto rows = QueryRows(session,
                                "SELECT c.id, p.name, LENGTH(p.name), typeof(p.score) "
                                "FROM c LEFT JOIN p ON p.id = c.pid ORDER BY c.id");
    ASSERT_EQ(3U, rows.size());
    EXPECT_EQ("alpha", Text(rows[0][1]));
    EXPECT_EQ(5, rows[0][2].integer_value());
    EXPECT_EQ("real", Text(rows[0][3]));
    EXPECT_EQ(SqlValueType::Null, rows[2][1].type());
    EXPECT_EQ(SqlValueType::Null, rows[2][2].type());
    EXPECT_EQ("null", Text(rows[2][3]));
  }

  // 2. PreparedReadCache 2-hit admission: one-shot unique queries must not break hot reuse.
  {
    const std::string hot_sql = "SELECT name FROM p WHERE id = 2";
    EXPECT_EQ("beta", Text(QueryRows(session, hot_sql)[0][0]));
    EXPECT_EQ("beta", Text(QueryRows(session, hot_sql)[0][0]));
    for (int i = 0; i < 40; ++i) {
      const std::string cold_sql =
          "SELECT name FROM p WHERE id = 1 AND score > " + std::to_string(i - 50);
      EXPECT_EQ("alpha", Text(QueryRows(session, cold_sql)[0][0]));
    }
    EXPECT_EQ("beta", Text(QueryRows(session, hot_sql)[0][0]));
  }

  // 3. Recursive CTE direct working-row binding + hoisted read cursors + UNION / LIMIT / REAL.
  {
    ExecuteDone(session, "CREATE TABLE rtree(id INTEGER PRIMARY KEY, parent_id INTEGER, w REAL)");
    ExecuteDone(session, "CREATE INDEX idx_rtree_parent ON rtree(parent_id)");
    ExecuteDone(session,
                "INSERT INTO rtree VALUES (1,NULL,1),(2,1,2),(3,1,3),(4,2,4),(5,2,5),(6,3,6)");

    const auto full = QueryRows(
        session,
        "WITH RECURSIVE walk(id, depth, w) AS ("
        "  SELECT id, 0, w FROM rtree WHERE id = 1 "
        "  UNION ALL "
        "  SELECT t.id, walk.depth + 1, t.w FROM rtree t JOIN walk ON t.parent_id = walk.id"
        ") SELECT COUNT(*), MAX(depth), SUM(w) FROM walk");
    ASSERT_EQ(1U, full.size());
    EXPECT_EQ(6, full[0][0].integer_value());
    EXPECT_EQ(2, full[0][1].integer_value());
    EXPECT_DOUBLE_EQ(21.0, full[0][2].real_value().value_or(0.0));

    // Early LIMIT termination must cleanly close hoisted read cursors.
    const auto limited =
        QueryRows(session,
                  "WITH RECURSIVE walk(id, depth) AS ("
                  "  SELECT id, 0 FROM rtree WHERE id = 1 "
                  "  UNION ALL "
                  "  SELECT t.id, walk.depth + 1 FROM rtree t JOIN walk ON t.parent_id = walk.id"
                  ") SELECT id FROM walk LIMIT 3");
    EXPECT_EQ(3U, limited.size());

    // UNION deduplication + correlated subquery fallback path.
    const auto dedup =
        QueryRows(session,
                  "WITH RECURSIVE walk(id, d) AS ("
                  "  SELECT id, 0 FROM rtree WHERE id = 1 "
                  "  UNION "
                  "  SELECT t.id, walk.d + 1 FROM rtree t JOIN walk ON t.parent_id = walk.id "
                  "  WHERE walk.d < (SELECT 2)"
                  ") SELECT COUNT(*) FROM walk");
    ASSERT_EQ(1U, dedup.size());
    EXPECT_EQ(6, dedup[0][0].integer_value());

    // Direct working-row binding with CallColumnScalar (LENGTH / typeof / octet_length) + LEFT
    // JOIN.
    const auto rec_scalar =
        QueryRows(session,
                  "WITH RECURSIVE walk(id, path) AS ("
                  "  SELECT id, 'n1' FROM rtree WHERE id = 1 "
                  "  UNION ALL "
                  "  SELECT t.id, walk.path || '/' || CAST(t.id AS TEXT) "
                  "  FROM walk JOIN rtree t ON t.parent_id = walk.id "
                  "  WHERE LENGTH(walk.path) < 10 AND typeof(walk.id) = 'integer' "
                  "    AND octet_length(walk.path) >= 2"
                  ") SELECT COUNT(*), MAX(LENGTH(path)) FROM walk");
    ASSERT_EQ(1U, rec_scalar.size());
    EXPECT_EQ(6, rec_scalar[0][0].integer_value());
    EXPECT_EQ(6, rec_scalar[0][1].integer_value());
  }

  // 4. Multi-cursor peek_single_row under tight cache_size=2 with overflow columns,
  // CallColumnScalar,
  //    and text comparison on both StepFast (<64 rows) and TryRunFastOps (>=100 rows).
  {
    auto tight = TakeValue(WriteSession::Open(":memory:"));
    ExecuteDone(tight, "PRAGMA page_size = 512");
    ExecuteDone(tight, "PRAGMA cache_size = 2");
    ExecuteDone(tight, "CREATE TABLE p(id INTEGER PRIMARY KEY, name TEXT, tag TEXT, pad TEXT)");
    ExecuteDone(tight, "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INTEGER, tag TEXT, big TEXT)");
    ExecuteDone(tight, "BEGIN");
    const std::string big_pad(600U, 'Z');
    for (int i = 1; i <= 120; ++i) {
      std::string p_sql = "INSERT INTO p VALUES(";
      p_sql += std::to_string(i);
      p_sql += ",'name_";
      p_sql += std::to_string(i);
      p_sql += "','t";
      p_sql += std::to_string(i % 7);
      p_sql += "','";
      p_sql += big_pad;
      p_sql += "')";
      ExecuteDone(tight, p_sql);

      std::string c_sql = "INSERT INTO c VALUES(";
      c_sql += std::to_string(i);
      c_sql += ',';
      c_sql += std::to_string(((i * 13) % 120) + 1);
      c_sql += ",'t";
      c_sql += std::to_string((((i * 13) % 120) + 1) % 7);
      c_sql += "','";
      c_sql += big_pad;
      c_sql += "')";
      ExecuteDone(tight, c_sql);
    }
    ExecuteDone(tight, "COMMIT");

    // StepFast (< 64 rows) and TryRunFastOps (>= 100 rows) must both stay valid without UAF.
    const auto fast_small = QueryRows(
        tight,
        "SELECT COUNT(*), SUM(LENGTH(p.name)) FROM c JOIN p ON p.id = c.pid "
        "WHERE c.id <= 30 AND LENGTH(p.name) > 0 AND p.tag = c.tag AND LENGTH(c.big) = 600");
    ASSERT_EQ(1U, fast_small.size());
    EXPECT_EQ(30, fast_small[0][0].integer_value());

    const auto fast_osr =
        QueryRows(tight,
                  "SELECT COUNT(*), SUM(LENGTH(p.name)) FROM c JOIN p ON p.id = c.pid "
                  "WHERE LENGTH(p.name) > 0 AND p.tag = c.tag AND LENGTH(c.big) = 600");
    ASSERT_EQ(1U, fast_osr.size());
    EXPECT_EQ(120, fast_osr[0][0].integer_value());
  }

  // 5. Multi-sibling index leaf splits mixing short keys and >=128-byte/overflow keys (AppendPage
  //    staged-source rollback) + ASC/DESC int64 pivot seeks with heavy duplicates & mixed REALs.
  {
    auto idx_db = TakeValue(WriteSession::Open(":memory:"));
    ExecuteDone(idx_db, "PRAGMA page_size = 512");
    ExecuteDone(idx_db, "CREATE TABLE m(id INTEGER PRIMARY KEY, k INT, s TEXT)");
    ExecuteDone(idx_db, "CREATE INDEX idx_m_s ON m(s)");
    ExecuteDone(idx_db, "CREATE INDEX idx_m_k_asc ON m(k ASC)");
    ExecuteDone(idx_db, "CREATE INDEX idx_m_k_desc ON m(k DESC)");
    ExecuteDone(idx_db, "BEGIN");
    const std::string long_key(220U, 'q');
    for (int i = 1; i <= 240; ++i) {
      std::string sql = "INSERT INTO m VALUES(";
      sql += std::to_string(i);
      sql += ',';
      sql += (i % 25 == 0) ? "10.5" : std::to_string((i % 12) * 10);
      sql += ",'";
      if (i % 3 == 0) {
        sql += long_key;
        sql += std::to_string(i);
      } else {
        sql += "k_";
        sql += std::to_string((i * 37) % 500);
      }
      sql += "')";
      ExecuteDone(idx_db, sql);
    }
    ExecuteDone(idx_db, "COMMIT");
    const auto ic = QueryRows(idx_db, "PRAGMA integrity_check");
    ASSERT_EQ(1U, ic.size());
    EXPECT_EQ("ok", Text(ic[0][0]));

    const auto asc_ge = QueryRows(idx_db, "SELECT COUNT(*) FROM m WHERE k >= 10 AND k <= 30");
    const auto asc_gt = QueryRows(idx_db, "SELECT COUNT(*) FROM m WHERE k > 10 AND k < 30");
    ASSERT_EQ(1U, asc_ge.size());
    ASSERT_EQ(1U, asc_gt.size());
    EXPECT_EQ(QueryRows(idx_db, "SELECT COUNT(*) FROM m WHERE +k >= 10 AND +k <= 30")[0][0]
                  .integer_value(),
              asc_ge[0][0].integer_value());
    EXPECT_EQ(
        QueryRows(idx_db, "SELECT COUNT(*) FROM m WHERE +k > 10 AND +k < 30")[0][0].integer_value(),
        asc_gt[0][0].integer_value());
  }

  // 6. Single-core SELECT must preserve BoundSelectCore::result_columns metadata intact.
  {
    auto ddl = ParseOne(Utf8View{"CREATE TABLE Items(id INTEGER PRIMARY KEY, Name TEXT)"});
    ASSERT_TRUE(ddl.has_value());
    ASSERT_TRUE(ddl->tree.has_value());
    CatalogInput cat_in{
        .schema_name = "main",
        .version = CatalogVersion{.schema_cookie = 1, .generation = 1},
    };
    cat_in.definitions.push_back(std::move(*ddl->tree));
    cat_in.tables.push_back(CatalogTableInput{
        .definition = SchemaDefinitionId{0},
        .name = "Items",
        .root_page = RootPageId{2},
        .columns =
            {
                CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true},
                CatalogColumnInput{.name = "Name", .declared_type = "TEXT"},
            },
        .rowid_alias = ColumnId{0},
    });
    const auto catalog = CatalogSnapshot::Create(std::move(cat_in));
    ASSERT_TRUE(catalog.has_value());
    auto parsed = ParseOne(Utf8View{"SELECT id, Name FROM Items"});
    ASSERT_TRUE(parsed.has_value());
    ASSERT_TRUE(parsed->tree.has_value());
    const auto bound = BindSelectStatement(std::move(*parsed->tree), *catalog);
    ASSERT_TRUE(bound.has_value());
    ASSERT_EQ(1U, bound->query_cores().size());
    const auto& core = std::get<BoundSelectCore>(bound->query_cores().front());
    ASSERT_EQ(2U, core.result_columns.size());
    EXPECT_EQ(std::optional<std::string>{"INTEGER"}, core.result_columns[0].declared_type);
    EXPECT_EQ(std::optional<std::string>{"main"}, core.result_columns[0].database_name);
    EXPECT_EQ(std::optional<std::string>{"Items"}, core.result_columns[0].table_name);
    EXPECT_EQ(std::optional<std::string>{"id"}, core.result_columns[0].origin_name);
    EXPECT_EQ(std::optional<std::string>{"TEXT"}, core.result_columns[1].declared_type);
    EXPECT_EQ(std::optional<std::string>{"Name"}, core.result_columns[1].origin_name);
  }
}

TEST(WriteSessionTest, Phase13WriteFastOpsSorterIndexSearchAndColdCommands) {
  auto db_r = WriteSession::Open(":memory:");
  ASSERT_TRUE(db_r.has_value());
  WriteSession& db = *db_r;

  // 1. ColdCommandState boxing: alternate DDL, PRAGMA, EXPLAIN, SAVEPOINT, and hot SELECT/DML.
  ExecuteDone(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, k1 INT NOT NULL, tag TEXT, v REAL)");
  ExecuteDone(db, "CREATE INDEX idx_t_k1_v ON t(k1, v)");
  ExecuteDone(db, "CREATE INDEX idx_t_tag ON t(tag)");
  EXPECT_FALSE(QueryRows(db, "PRAGMA table_info(t)").empty());
  EXPECT_FALSE(QueryRows(db, "EXPLAIN SELECT * FROM t WHERE id = 1").empty());
  ExecuteDone(db, "SAVEPOINT sp1");
  ExecuteDone(db, "INSERT INTO t VALUES(1, 10, 'prefix_01_alpha', 1.5)");
  ExecuteDone(db, "ROLLBACK TO sp1");
  ExecuteDone(db, "RELEASE sp1");
  EXPECT_EQ(0, QueryRows(db, "SELECT COUNT(*) FROM t")[0][0].integer_value());

  // 2. Write FastOps (> 64 rows): bulk INSERT, auto-rowid fallback, constraints, and update hook.
  int hook_inserts = 0;
  int hook_updates = 0;
  int hook_deletes = 0;
  struct HookState {
    int* ins;
    int* upd;
    int* del;
  } hook_state{&hook_inserts, &hook_updates, &hook_deletes};
  db.SetUpdateHook(
      +[](void* ud, int op, const char*, const char*, std::int64_t) noexcept {
        auto* st = static_cast<HookState*>(ud);
        if (op == 18) {
          ++(*st->ins);
        } else if (op == 23) {
          ++(*st->upd);
        } else if (op == 9) {
          ++(*st->del);
        }
      },
      &hook_state);

  ExecuteDone(db, "BEGIN");
  {
    auto ins = db.Prepare(Utf8View{"INSERT INTO t VALUES(?, ?, ?, ?)"});
    ASSERT_TRUE(ins.has_value());
    ASSERT_TRUE(ins->statement.has_value());
    for (int i = 1; i <= 150; ++i) {
      // Keys of length 9..16 sharing an 8-byte prefix ("prefix00") to exercise target_w1 compare.
      const std::string tag = "prefix00" + std::string(1U + static_cast<std::size_t>(i % 8),
                                                       static_cast<char>('a' + (i % 26)));
      ASSERT_TRUE(ins->statement->BindInt64(1, i).has_value());
      ASSERT_TRUE(ins->statement->BindInt64(2, (i % 15) - 7).has_value());
      ASSERT_TRUE(ins->statement->Bind(3, SqlValue::Text(tag)).has_value());
      ASSERT_TRUE(
          ins->statement->Bind(4, SqlValue::Real(static_cast<double>(i) * 0.25)).has_value());
      const auto st = ins->statement->Step();
      ASSERT_TRUE(st.has_value());
      EXPECT_EQ(WriteStep::Done, *st);
      ASSERT_TRUE(ins->statement->Reset().has_value());
    }
    // Auto-rowid NULL fallback and NOT NULL / UNIQUE constraint failure paths.
    ASSERT_TRUE(ins->statement->Bind(1, SqlValue{}).has_value());
    ASSERT_TRUE(ins->statement->BindInt64(2, 99).has_value());
    ASSERT_TRUE(ins->statement->Bind(3, SqlValue::Text("prefix00_auto")).has_value());
    ASSERT_TRUE(ins->statement->Bind(4, SqlValue::Real(2.0)).has_value());
    ASSERT_TRUE(ins->statement->Step().has_value());
    ASSERT_TRUE(ins->statement->Reset().has_value());

    ASSERT_TRUE(ins->statement->BindInt64(1, 5).has_value());
    ASSERT_TRUE(ins->statement->BindInt64(2, 1).has_value());
    ASSERT_TRUE(ins->statement->Bind(3, SqlValue::Text("dup")).has_value());
    ASSERT_TRUE(ins->statement->Bind(4, SqlValue::Real(0.0)).has_value());
    EXPECT_FALSE(ins->statement->Step().has_value());
    EXPECT_FALSE(ins->statement->Reset().has_value());

    ASSERT_TRUE(ins->statement->BindInt64(1, 500).has_value());
    ASSERT_TRUE(ins->statement->Bind(2, SqlValue{}).has_value());
    ASSERT_TRUE(ins->statement->Bind(3, SqlValue::Text("null_k1")).has_value());
    ASSERT_TRUE(ins->statement->Bind(4, SqlValue::Real(0.0)).has_value());
    EXPECT_FALSE(ins->statement->Step().has_value());
    EXPECT_FALSE(ins->statement->Reset().has_value());
    ASSERT_TRUE(ins->statement->Finalize().has_value());
  }
  ExecuteDone(db, "COMMIT");
  EXPECT_EQ(151, hook_inserts);

  // 3. Peek single-row stale-epoch re-peek after intervening write.
  {
    auto peek = db.Prepare(Utf8View{"SELECT k1, tag FROM t WHERE id = ?"});
    ASSERT_TRUE(peek.has_value());
    ASSERT_TRUE(peek->statement.has_value());
    ASSERT_TRUE(peek->statement->BindInt64(1, 42).has_value());
    ASSERT_EQ(WriteStep::Row, *peek->statement->Step());
    const std::int64_t before = peek->statement->row()[0].integer_value().value_or(-999);
    ASSERT_EQ(WriteStep::Done, *peek->statement->Step());
    ASSERT_TRUE(peek->statement->Reset().has_value());

    ExecuteDone(db, "UPDATE t SET k1 = k1 + 100 WHERE id = 42");
    ASSERT_TRUE(peek->statement->BindInt64(1, 42).has_value());
    ASSERT_EQ(WriteStep::Row, *peek->statement->Step());
    EXPECT_EQ(before + 100, peek->statement->row()[0].integer_value().value_or(-999));
    ASSERT_TRUE(peek->statement->Finalize().has_value());
  }

  // 4. ALTER TABLE ADD COLUMN (missing_value_affinity) + bulk UPDATE via TableBtreeMutationCursor.
  ExecuteDone(db, "ALTER TABLE t ADD COLUMN extra INT DEFAULT 77");
  ExecuteDone(db, "UPDATE t SET k1 = k1 + 1, extra = extra + 3 WHERE id <= 120");
  EXPECT_EQ(121, hook_updates);
  EXPECT_EQ(80, QueryRows(db, "SELECT extra FROM t WHERE id = 10")[0][0].integer_value());
  EXPECT_EQ(77, QueryRows(db, "SELECT extra FROM t WHERE id = 140")[0][0].integer_value());

  // 5. Bulk UPSERT (> 64 rows) mixing conflict updates and fresh inserts.
  db.SetUpdateHook(nullptr, nullptr);
  ExecuteDone(db, "BEGIN");
  {
    auto up = db.Prepare(Utf8View{
        "INSERT INTO t(id, k1, tag, v, extra) VALUES(?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET k1 = excluded.k1, v = excluded.v, extra = excluded.extra"});
    ASSERT_TRUE(up.has_value());
    ASSERT_TRUE(up->statement.has_value());
    for (int i = 100; i <= 200; ++i) {
      ASSERT_TRUE(up->statement->BindInt64(1, i).has_value());
      ASSERT_TRUE(up->statement->BindInt64(2, i % 20).has_value());
      ASSERT_TRUE(up->statement->Bind(3, SqlValue::Text("prefix00_upsert_" + std::to_string(i % 9)))
                      .has_value());
      ASSERT_TRUE(up->statement->Bind(4, SqlValue::Real(static_cast<double>(i) * 0.5)).has_value());
      ASSERT_TRUE(up->statement->BindInt64(5, i).has_value());
      const auto st = up->statement->Step();
      ASSERT_TRUE(st.has_value());
      EXPECT_EQ(WriteStep::Done, *st);
      ASSERT_TRUE(up->statement->Reset().has_value());
    }
    ASSERT_TRUE(up->statement->Finalize().has_value());
  }
  ExecuteDone(db, "COMMIT");
  EXPECT_EQ(200, QueryRows(db, "SELECT COUNT(*) FROM t")[0][0].integer_value());

  // 6. Bulk DELETE via TableBtreeMutationCursor + self-INSERT SELECT (active_batch flush safety).
  ExecuteDone(db, "DELETE FROM t WHERE id > 150");
  EXPECT_EQ(150, QueryRows(db, "SELECT COUNT(*) FROM t")[0][0].integer_value());
  ExecuteDone(db,
              "INSERT INTO t(id, k1, tag, v, extra) "
              "SELECT id + 1000, k1, tag, v, extra FROM t WHERE id <= 100");
  EXPECT_EQ(250, QueryRows(db, "SELECT COUNT(*) FROM t")[0][0].integer_value());

  // 7. RecordSorter FastOps drain (TryNextInMemoryBytes + SorterRowCache) with multi-type columns
  //    and repeated Reset()/re-execute.
  {
    auto srt = db.Prepare(
        Utf8View{"SELECT id, k1, tag, v, extra FROM t ORDER BY k1 DESC, tag ASC, id ASC"});
    ASSERT_TRUE(srt.has_value());
    ASSERT_TRUE(srt->statement.has_value());
    std::int64_t first_pass_count = 0;
    std::int64_t prev_k1 = std::numeric_limits<std::int64_t>::max();
    while (true) {
      const auto st = srt->statement->Step();
      ASSERT_TRUE(st.has_value());
      if (*st != WriteStep::Row) {
        break;
      }
      const std::int64_t cur_k1 = srt->statement->row()[1].integer_value().value_or(0);
      EXPECT_LE(cur_k1, prev_k1);
      prev_k1 = cur_k1;
      ++first_pass_count;
    }
    EXPECT_EQ(250, first_pass_count);
    ASSERT_TRUE(srt->statement->Reset().has_value());
    std::int64_t second_pass_count = 0;
    while (*srt->statement->Step() == WriteStep::Row) {
      ++second_pass_count;
    }
    EXPECT_EQ(250, second_pass_count);
    ASSERT_TRUE(srt->statement->Finalize().has_value());
  }

  // 8. Index fast paths: 9..16-byte shared-prefix text binary search + 2-int64 lazy-v1 index.
  ExecuteDone(db, "CREATE TABLE p2(id INTEGER PRIMARY KEY, a INT, b INT)");
  ExecuteDone(db, "CREATE INDEX idx_p2_ab ON p2(a, b)");
  ExecuteDone(db, "BEGIN");
  for (int i = 1; i <= 200; ++i) {
    ExecuteDone(db, "INSERT INTO p2 VALUES(" + std::to_string(i) + ", " +
                        std::to_string((i % 10) - 5) + ", " + std::to_string((i * 7) % 30 - 15) +
                        ")");
  }
  ExecuteDone(db, "COMMIT");
  EXPECT_EQ(QueryRows(db, "SELECT COUNT(*) FROM p2 WHERE +a = -2 AND +b >= -5 AND +b <= 5")[0][0]
                .integer_value(),
            QueryRows(db, "SELECT COUNT(*) FROM p2 WHERE a = -2 AND b >= -5 AND b <= 5")[0][0]
                .integer_value());
  EXPECT_EQ(
      QueryRows(db, "SELECT COUNT(*) FROM t WHERE +tag = 'prefix00bbbb'")[0][0].integer_value(),
      QueryRows(db, "SELECT COUNT(*) FROM t WHERE tag = 'prefix00bbbb'")[0][0].integer_value());

  // 9. FixedSmallArray heap-spill path (> 32 registers, > 8 parameters, > 4 cursors).
  {
    auto wide = db.Prepare(
        Utf8View{"SELECT a.id + b.id + c.id + d.id + e.id + ? + ? + ? + ? + ? + ? + ? + ? + ? + ? "
                 "FROM p2 a JOIN p2 b ON b.id = a.id JOIN p2 c ON c.id = b.id "
                 "JOIN p2 d ON d.id = c.id JOIN p2 e ON e.id = d.id WHERE a.id = 1"});
    ASSERT_TRUE(wide.has_value());
    ASSERT_TRUE(wide->statement.has_value());
    for (int p = 1; p <= 10; ++p) {
      ASSERT_TRUE(wide->statement->BindInt64(static_cast<std::size_t>(p), p).has_value());
    }
    ASSERT_EQ(WriteStep::Row, *wide->statement->Step());
    EXPECT_EQ(5 + 55, wide->statement->row()[0].integer_value().value_or(0));
    ASSERT_TRUE(wide->statement->Finalize().has_value());
  }

  // 10. Paused multi-row peek_single_row JOIN + same-connection DELETE (both StepFast & FastOps):
  //     both rowid and non-rowid columns of the deleted peek cursor must read as NULL cleanly.
  for (const int delete_after_row : {1, 75}) {
    ExecuteDone(db, "BEGIN");
    ExecuteDone(db,
                "INSERT OR REPLACE INTO t(id, k1, tag, v, extra) VALUES(42, 7, 'alive', 1.0, 9)");
    auto paused = db.Prepare(
        Utf8View{"SELECT t1.id, t1.tag, p2.id FROM t t1 CROSS JOIN p2 WHERE t1.id = 42"});
    ASSERT_TRUE(paused.has_value());
    ASSERT_TRUE(paused->statement.has_value());
    for (int row_num = 1; row_num <= delete_after_row; ++row_num) {
      const auto st = paused->statement->Step();
      ASSERT_TRUE(st.has_value());
      ASSERT_EQ(WriteStep::Row, *st);
      EXPECT_EQ(42, paused->statement->row()[0].integer_value());
      EXPECT_EQ("alive", Text(paused->statement->row()[1]));
    }
    ExecuteDone(db, "DELETE FROM t WHERE id = 42");
    const auto after_del = paused->statement->Step();
    ASSERT_TRUE(after_del.has_value()) << after_del.error().ToString();
    ASSERT_EQ(WriteStep::Row, *after_del);
    EXPECT_EQ(SqlValueType::Null, paused->statement->row()[0].type());
    EXPECT_EQ(SqlValueType::Null, paused->statement->row()[1].type());
    ASSERT_TRUE(paused->statement->Finalize().has_value());
    ExecuteDone(db, "ROLLBACK");
  }

  const auto ic = QueryRows(db, "PRAGMA integrity_check");
  ASSERT_EQ(1U, ic.size());
  EXPECT_EQ("ok", Text(ic[0][0]));
}

TEST(WriteSession, RecycledVmStatementAndIndexCursorsPreserveIsolationAndDiagnostics) {
  auto db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db, "CREATE TABLE a(id INTEGER PRIMARY KEY, k INT, tag TEXT, v INT)");
  ExecuteDone(db, "CREATE INDEX idx_a_k_asc ON a(k ASC, id ASC)");
  ExecuteDone(db, "CREATE INDEX idx_a_k_desc ON a(k DESC, tag COLLATE NOCASE)");
  ExecuteDone(db, "BEGIN");
  for (int i = 1; i <= 40; ++i) {
    ExecuteDone(db, "INSERT INTO a VALUES(" + std::to_string(i) + ", " +
                        std::to_string((i * 7) % 13) + ", 'Tag_" + std::to_string(i % 5) + "', " +
                        std::to_string(i * 10) + ")");
  }
  ExecuteDone(db, "COMMIT");

  // 1. Sequential statements with distinct shapes & index directions reuse Vm + IndexBtreeCursor
  //    storage without leaking comparison info, register values, or aggregate state.
  {
    const auto r_desc = QueryRows(db, "SELECT id, k FROM a WHERE k = 5 ORDER BY id DESC LIMIT 3");
    ASSERT_FALSE(r_desc.empty());
    for (std::size_t i = 1U; i < r_desc.size(); ++i) {
      EXPECT_GT(r_desc[i - 1U][0].integer_value().value(), r_desc[i][0].integer_value().value());
    }
    const auto r_nocase =
        QueryRows(db, "SELECT COUNT(*), SUM(v) FROM a INDEXED BY idx_a_k_desc WHERE k = 5");
    ASSERT_EQ(1U, r_nocase.size());
    EXPECT_GT(r_nocase[0][0].integer_value().value(), 0);
    // Switch to a different aggregate + parameter + wide register count query.
    auto p =
        TakeValue(db.Prepare(Utf8View{"SELECT k, COUNT(*), SUM(v) FROM a WHERE k >= ?1 "
                                      "GROUP BY k HAVING COUNT(*) > 0 ORDER BY k DESC"}));
    ASSERT_TRUE(p.statement.has_value());
    RequireStatus(p.statement->BindInt64(1U, 10));
    std::int64_t prev_k = 999;
    std::size_t groups = 0U;
    while (TakeValue(p.statement->Step()) == WriteStep::Row) {
      const std::int64_t k = p.statement->row()[0].integer_value().value();
      EXPECT_LT(k, prev_k);
      prev_k = k;
      ++groups;
    }
    EXPECT_EQ(3U, groups);
    RequireStatus(p.statement->Finalize());

    // Finalized vs moved-from error diagnostics must remain distinct after Impl recycling.
    const auto step_fin = p.statement->Step();
    ASSERT_FALSE(step_fin.has_value());
    EXPECT_NE(std::string_view::npos, step_fin.error().message().find("finalized"));
    const auto reset_fin = p.statement->Reset();
    ASSERT_FALSE(reset_fin.has_value());
    EXPECT_NE(std::string_view::npos, reset_fin.error().message().find("finalized"));
    EXPECT_TRUE(p.statement->Finalize().has_value());

    WriteStatement moved_target = std::move(*p.statement);
    const auto step_moved = p.statement->Step();
    ASSERT_FALSE(step_moved.has_value());
    EXPECT_NE(std::string_view::npos, step_moved.error().message().find("moved-from"));
    const auto step_target = moved_target.Step();
    ASSERT_FALSE(step_target.has_value());
    EXPECT_NE(std::string_view::npos, step_target.error().message().find("finalized"));
  }

  // 2. Destructor recycling (without explicit Finalize) and lexer numeric/keyword boundaries.
  {
    auto p =
        TakeValue(db.Prepare(Utf8View{"SELECT 0, 12345, 1.5, 1e3, 0x10, id FROM a WHERE id = 7"}));
    ASSERT_TRUE(p.statement.has_value());
    ASSERT_EQ(WriteStep::Row, TakeValue(p.statement->Step()));
    EXPECT_EQ(0, p.statement->row()[0].integer_value());
    EXPECT_EQ(12345, p.statement->row()[1].integer_value());
    EXPECT_DOUBLE_EQ(1.5, p.statement->row()[2].real_value().value());
    EXPECT_DOUBLE_EQ(1000.0, p.statement->row()[3].real_value().value());
    EXPECT_EQ(16, p.statement->row()[4].integer_value());
    EXPECT_EQ(7, p.statement->row()[5].integer_value());
    // Intentionally drop p without calling Finalize() to exercise ~WriteStatement recycling.
  }

  // 3. Surviving reset statement finalized AFTER DeserializeDatabase (replacing
  // Pager/BtreeDatabase)
  //    must never trigger Pager* pointer-ABA on subsequent cursor reopen.
  auto survivor = TakeValue(db.Prepare(Utf8View{"SELECT id FROM a WHERE k = 5 ORDER BY id DESC"}));
  ASSERT_TRUE(survivor.statement.has_value());
  ASSERT_EQ(WriteStep::Row, TakeValue(survivor.statement->Step()));
  RequireStatus(survivor.statement->Reset());

  const auto img = TakeValue(db.SerializeDatabase("main"));
  RequireStatus(db.DeserializeDatabase("main", img.bytes.view(), false));
  // Finalize the surviving pre-deserialize statement into the recycled_vm pool, then run a fresh
  // indexed query on the new Pager.
  RequireStatus(survivor.statement->Finalize());
  const auto after_deser = QueryRows(db, "SELECT COUNT(*) FROM a WHERE k = 5");
  ASSERT_EQ(1U, after_deser.size());
  EXPECT_GT(after_deser[0][0].integer_value().value(), 0);
}

TEST(WriteSession, CompilerPipelineRecyclingPreservesIsolationAcrossUncachedSelectDmlAndDdl) {
  auto db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db, "CREATE TABLE accounts(id INTEGER PRIMARY KEY, name TEXT, bal INT)");
  ExecuteDone(db, "CREATE TABLE merchants(id INTEGER PRIMARY KEY, mname TEXT)");
  ExecuteDone(
      db,
      "CREATE TABLE txns(id INTEGER PRIMARY KEY, acct_id INT, merch_id INT, ts INT, amount INT)");
  ExecuteDone(db, "CREATE INDEX idx_txns_acct_ts ON txns(acct_id, ts)");
  ExecuteDone(db, "INSERT INTO accounts VALUES (1,'a1',100),(2,'a2',200),(3,'a3',300)");
  ExecuteDone(db, "INSERT INTO merchants VALUES (10,'m10'),(20,'m20')");
  ExecuteDone(
      db, "INSERT INTO txns VALUES (1,1,10,50,15),(2,1,20,60,25),(3,2,10,70,35),(4,3,20,80,45)");

  // Interleave unique-SQL uncached SELECT (PK, 3-way JOIN+ORDER+LIMIT, CTE+GROUP BY+HAVING),
  // DML (INSERT/UPDATE/DELETE — exercises statement_kind/rollback_mode reset on program pool),
  // and syntax/bind errors.
  for (int i = 1; i <= 3; ++i) {
    const auto pk = QueryRows(db, "SELECT name, bal FROM accounts WHERE id = " + std::to_string(i));
    ASSERT_EQ(1U, pk.size());
    EXPECT_EQ(i * 100, pk[0][1].integer_value());

    const auto joined =
        QueryRows(db,
                  "SELECT t.id, a.name, m.mname, t.amount FROM txns t "
                  "JOIN accounts a ON a.id = t.acct_id JOIN merchants m ON m.id = t.merch_id "
                  "WHERE t.acct_id = " +
                      std::to_string(i) + " ORDER BY t.ts DESC LIMIT 5");
    EXPECT_FALSE(joined.empty());

    const auto cte = QueryRows(
        db, "WITH sub AS (SELECT acct_id, amount FROM txns WHERE acct_id = " + std::to_string(i) +
                ") SELECT acct_id, SUM(amount), COUNT(*) FROM sub GROUP BY acct_id "
                "HAVING COUNT(*) > 0");
    ASSERT_EQ(1U, cte.size());
    EXPECT_EQ(i, cte[0][0].integer_value());

    ExecuteDone(db, "INSERT INTO txns VALUES (" + std::to_string(100 + i) + ", " +
                        std::to_string(i) + ", 10, " + std::to_string(200 + i) + ", 5)");
    ExecuteDone(db, "UPDATE accounts SET bal = bal + 1 WHERE id = " + std::to_string(i));
    ExecuteDone(db, "DELETE FROM txns WHERE id = " + std::to_string(100 + i));

    EXPECT_FALSE(db.Prepare(Utf8View{"SELECT FROM BAD"}).has_value());
    EXPECT_FALSE(db.Prepare(Utf8View{"SELECT no_such_col FROM accounts"}).has_value());
  }

  // Schema change clears all recycled pools and subsequent queries see the new schema cleanly.
  ExecuteDone(db, "ALTER TABLE accounts ADD COLUMN extra INT DEFAULT 7");
  const auto after_ddl = QueryRows(db, "SELECT bal, extra FROM accounts WHERE id = 2");
  ASSERT_EQ(1U, after_ddl.size());
  EXPECT_EQ(201, after_ddl[0][0].integer_value());
  EXPECT_EQ(7, after_ddl[0][1].integer_value());

  // Finalizing an uncached statement while recycled_vm is already occupied and recycled_program
  // is empty must destroy Vm before recycling BytecodeProgram.
  {
    auto s1 = TakeValue(db.Prepare(Utf8View{"SELECT name FROM accounts WHERE id = 1"}));
    auto s2 = TakeValue(db.Prepare(Utf8View{"SELECT bal FROM accounts WHERE id = 2"}));
    ASSERT_EQ(WriteStep::Row, TakeValue(s1.statement->Step()));
    ASSERT_EQ(WriteStep::Done, TakeValue(s1.statement->Step()));
    ASSERT_EQ(WriteStep::Row, TakeValue(s2.statement->Step()));
    ASSERT_EQ(WriteStep::Done, TakeValue(s2.statement->Step()));
    // Finalizing s1 occupies both recycled_vm and recycled_program.
    RequireStatus(s1.statement->Finalize());
    // Preparing s3 consumes recycled_program (and recycled_vm), then s4/finalize refills
    // recycled_vm while leaving recycled_program empty if s3 stays live.
    auto s3 = TakeValue(db.Prepare(Utf8View{"SELECT name, bal FROM accounts WHERE id = 3"}));
    // Re-occupy recycled_vm with a cached or finalized statement while recycled_program is empty.
    auto s4 = TakeValue(db.Prepare(Utf8View{"SELECT bal FROM accounts WHERE id = 1"}));
    ASSERT_EQ(WriteStep::Row, TakeValue(s4.statement->Step()));
    ASSERT_EQ(WriteStep::Done, TakeValue(s4.statement->Step()));
    RequireStatus(s4.statement->Finalize());
    auto s5 = TakeValue(db.Prepare(Utf8View{"SELECT name FROM accounts WHERE id = 2"}));
    // Finalize s2 (fast-path Done, uncached) while recycled_vm may already be occupied.
    RequireStatus(s2.statement->Finalize());
    RequireStatus(s3.statement->Finalize());
    RequireStatus(s5.statement->Finalize());
  }

  // DML referencing a VIRTUAL generated column must expand the virtual expression cleanly.
  ExecuteDone(db,
              "CREATE TABLE gvirt(id INTEGER PRIMARY KEY, a INT, "
              "v INT GENERATED ALWAYS AS (a * 3) VIRTUAL)");
  ExecuteDone(db, "INSERT INTO gvirt(id, a) VALUES (1, 10), (2, 20)");
  ExecuteDone(db, "UPDATE gvirt SET a = v + 1 WHERE v = 30");
  ExecuteDone(db, "DELETE FROM gvirt WHERE v = 60");
  const auto grows = QueryRows(db, "SELECT id, a, v FROM gvirt ORDER BY id");
  ASSERT_EQ(1U, grows.size());
  EXPECT_EQ(1, grows[0][0].integer_value());
  EXPECT_EQ(31, grows[0][1].integer_value());
  EXPECT_EQ(93, grows[0][2].integer_value());
}

TEST(WriteSession, PreparedResetReusesHoistedConstantsPeekBorrowAndHomogTextIndexLeaf) {
  auto db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db,
              "CREATE TABLE t(id INTEGER PRIMARY KEY, acct INT, ts INT, status TEXT, note TEXT)");
  ExecuteDone(db, "CREATE INDEX idx_acct_ts ON t(acct, ts)");
  ExecuteDone(db, "CREATE INDEX idx_status ON t(status)");
  ExecuteDone(db, "BEGIN");
  {
    auto prep = TakeValue(db.Prepare(Utf8View{"INSERT INTO t VALUES (?, ?, ?, ?, ?)"}));
    ASSERT_TRUE(prep.statement.has_value());
    WriteStatement& st = *prep.statement;
    const std::string long_note(400U, 'L');
    for (int i = 1; i <= 400; ++i) {
      RequireStatus(st.Reset());
      RequireStatus(st.Bind(1, SqlValue::Integer(i)));
      RequireStatus(st.Bind(2, SqlValue::Integer((i % 10) + 1)));
      RequireStatus(st.Bind(3, SqlValue::Integer(1000 + i)));
      // First 300 rows share identical short text 'ok' to exercise homogeneous (TEXT, INT64)
      // index leaf fence bounds; remaining rows mix short & embedded-NUL-length texts.
      const std::string status = i <= 300 ? "ok" : (i % 2 == 0 ? "ok2" : "a");
      RequireStatus(st.Bind(4, SqlValue::Text(status)));
      RequireStatus(st.Bind(
          5, SqlValue::Text(i % 25 == 0 ? long_note : ("inv_" + std::to_string(100000 + i)))));
      ASSERT_EQ(WriteStep::Done, TakeValue(st.Step()));
    }
    RequireStatus(st.Finalize());
  }
  ExecuteDone(db, "COMMIT");

  // Exercise VM pool reuse from a query leaving Retained (48B) buffers in registers into a
  // prepared query with hoisted constants, resetting mid-stream from WriteStep::Row and after Done.
  {
    const std::string med(48U, 'M');
    ExecuteDone(db,
                "CREATE TABLE retain_src(id INTEGER PRIMARY KEY, a TEXT, b TEXT, c TEXT, "
                "d TEXT, e TEXT, f TEXT, g TEXT, h TEXT)");
    ExecuteDone(db, "INSERT INTO retain_src VALUES (1,'" + med + "','" + med + "','" + med + "','" +
                        med + "','" + med + "','" + med + "','" + med + "','" + med + "')");
    auto warm = TakeValue(
        db.Prepare(Utf8View{"SELECT a, b, c, d, e, f, g, h FROM retain_src WHERE id = 1"}));
    ASSERT_TRUE(warm.statement.has_value());
    ASSERT_EQ(WriteStep::Row, TakeValue(warm.statement->Step()));
    ASSERT_EQ(WriteStep::Done, TakeValue(warm.statement->Step()));
    RequireStatus(warm.statement->Finalize());

    auto reused = TakeValue(
        db.Prepare(Utf8View{"SELECT id, SUBSTR(note, 1, 8), 'hoisted_const' FROM t "
                            "WHERE acct = ? AND status = 'ok' ORDER BY ts DESC LIMIT 5"}));
    ASSERT_TRUE(reused.statement.has_value());
    WriteStatement& rst = *reused.statement;
    RequireStatus(rst.Bind(1, SqlValue::Integer(1)));
    // Reset early from WriteStep::Row (forces ClearExecution while attached), then re-run twice.
    ASSERT_EQ(WriteStep::Row, TakeValue(rst.Step()));
    ASSERT_EQ(3U, rst.row().size());
    const auto first_hc = rst.row()[2].text_value();
    ASSERT_TRUE(first_hc.has_value());
    EXPECT_EQ("hoisted_const", first_hc->bytes());
    RequireStatus(rst.Reset());
    for (int pass = 0; pass < 2; ++pass) {
      RequireStatus(rst.Bind(1, SqlValue::Integer(2 + pass)));
      int rows = 0;
      while (TakeValue(rst.Step()) == WriteStep::Row) {
        ASSERT_EQ(3U, rst.row().size());
        const auto hc = rst.row()[2].text_value();
        ASSERT_TRUE(hc.has_value());
        EXPECT_EQ("hoisted_const", hc->bytes());
        ++rows;
      }
      EXPECT_EQ(5, rows);
      RequireStatus(rst.Reset());
    }
    RequireStatus(rst.Finalize());
  }

  // Repeated Reset()+Bind()+Step() on a prepared index range + peek-single-row query with
  // hoisted constants ('ok', 1, 8), ephemeral peek borrow on status & note, and mixed Inline +
  // Retained (>256B) note values.
  auto prep =
      TakeValue(db.Prepare(Utf8View{"SELECT id, SUBSTR(note, 1, 8), LENGTH(note) FROM t "
                                    "WHERE acct = ? AND status = 'ok' ORDER BY ts DESC LIMIT 5"}));
  ASSERT_TRUE(prep.statement.has_value());
  WriteStatement& st = *prep.statement;
  for (int acct = 1; acct <= 10; ++acct) {
    RequireStatus(st.Reset());
    RequireStatus(st.Bind(1, SqlValue::Integer(acct)));
    int count = 0;
    std::int64_t prev_id = 10000;
    while (TakeValue(st.Step()) == WriteStep::Row) {
      ASSERT_EQ(3U, st.row().size());
      const auto id = st.row()[0].integer_value();
      const auto sub = st.row()[1].text_value();
      const auto len = st.row()[2].integer_value();
      ASSERT_TRUE(id.has_value());
      ASSERT_TRUE(sub.has_value());
      ASSERT_TRUE(len.has_value());
      EXPECT_LT(*id, prev_id);
      EXPECT_LE(*id, 300);
      prev_id = *id;
      if (*id % 25 == 0) {
        EXPECT_EQ("LLLLLLLL", sub->bytes());
        EXPECT_EQ(400, *len);
      } else {
        EXPECT_EQ("inv_" + std::to_string(100000 + *id).substr(0, 4), sub->bytes());
        EXPECT_EQ(10, *len);
      }
      ++count;
    }
    EXPECT_EQ(5, count);
  }
  RequireStatus(st.Finalize());

  // Also verify embedded-NUL TEXT binary search ordering ('a' < 'a\0' < 'a\0b') on idx_status.
  ExecuteDone(db,
              "INSERT INTO t VALUES (501, 1, 2001, 'a' || char(0), 'n1'), "
              "(502, 1, 2002, 'a' || char(0) || 'b', 'n2')");
  const auto nul_rows = QueryRows(db, "SELECT id FROM t WHERE status = ('a' || char(0))");
  ASSERT_EQ(1U, nul_rows.size());
  EXPECT_EQ(501, nul_rows[0][0].integer_value());
  const auto nul_rows2 = QueryRows(db, "SELECT id FROM t WHERE status = ('a' || char(0) || 'b')");
  ASSERT_EQ(1U, nul_rows2.size());
  EXPECT_EQ(502, nul_rows2[0][0].integer_value());
  const auto a_rows = QueryRows(db, "SELECT COUNT(*) FROM t WHERE status = 'a'");
  ASSERT_EQ(1U, a_rows.size());
  EXPECT_EQ(50, a_rows[0][0].integer_value());
}

TEST(WriteSession, TextIndexLeafSamplePivotsStayExactAcrossInsertsDeletesAndDescending) {
  WriteSession db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, k TEXT NOT NULL)");
  ExecuteDone(db, "CREATE INDEX idx_asc ON t(k ASC)");
  ExecuteDone(db, "CREATE INDEX idx_desc ON t(k DESC)");

  // Insert 120 initial rows with common prefix 'tag_' so both ASC and DESC leaves populate
  // state==8 7-sample-pivot hints (cell_count >= 24).
  ExecuteDone(db, "BEGIN");
  for (int i = 1; i <= 120; ++i) {
    const std::string tag =
        "tag_" + std::string(i < 10 ? "00" : (i < 100 ? "0" : "")) + std::to_string(i);
    ExecuteDone(db, "INSERT INTO t VALUES (" + std::to_string(i) + ", '" + tag + "')");
  }
  ExecuteDone(db, "COMMIT");

  // Exercise interior inserts (shifting sample indices), boundary inserts (including prefix-break),
  // duplicate ties on sample keys, and embedded-NUL keys.
  ExecuteDone(db, "BEGIN");
  ExecuteDone(db, "INSERT INTO t VALUES (201, 'tag_000')");
  ExecuteDone(db, "INSERT INTO t VALUES (202, 'tag_999')");
  ExecuteDone(db, "INSERT INTO t VALUES (203, 'tag_015')");
  ExecuteDone(db, "INSERT INTO t VALUES (204, 'tag_030')");
  ExecuteDone(db, "INSERT INTO t VALUES (205, 'tag_045')");
  ExecuteDone(db, "INSERT INTO t VALUES (206, 'tag_060')");
  ExecuteDone(db, "INSERT INTO t VALUES (207, 'tag_075')");
  ExecuteDone(db, "INSERT INTO t VALUES (208, 'tag_090')");
  ExecuteDone(db, "INSERT INTO t VALUES (209, 'tag_105')");
  ExecuteDone(db, "INSERT INTO t VALUES (210, 'tag_050' || char(0))");
  ExecuteDone(db, "INSERT INTO t VALUES (211, 'tag_050' || char(0) || 'x')");
  ExecuteDone(db, "INSERT INTO t VALUES (212, 'aaa_prefix_break')");
  ExecuteDone(db, "INSERT INTO t VALUES (213, 'zzz_prefix_break')");
  ExecuteDone(db, "COMMIT");

  // Exercise interior deletes before, between, and directly ON sample pivot cells (triggering
  // both sample-index decrement and sample-invalidation fallback), followed by more inserts.
  ExecuteDone(db, "BEGIN");
  ExecuteDone(db, "DELETE FROM t WHERE id IN (5, 15, 16, 30, 45, 60, 75, 90, 105, 110)");
  ExecuteDone(db, "INSERT INTO t VALUES (214, 'tag_015')");
  ExecuteDone(db, "INSERT INTO t VALUES (215, 'tag_060a')");
  ExecuteDone(db, "UPDATE t SET k = 'tag_060b' WHERE id = 61");
  ExecuteDone(db, "COMMIT");

  const auto asc_rows = QueryRows(db, "SELECT id, k FROM t ORDER BY k ASC, id ASC");
  const auto desc_rows = QueryRows(db, "SELECT id, k FROM t ORDER BY k DESC, id DESC");
  ASSERT_EQ(125U, asc_rows.size());
  ASSERT_EQ(125U, desc_rows.size());
  for (std::size_t i = 0U; i < asc_rows.size(); ++i) {
    EXPECT_EQ(asc_rows[i][0].integer_value(),
              desc_rows[desc_rows.size() - 1U - i][0].integer_value());
    EXPECT_EQ(asc_rows[i][1].text_value()->bytes(),
              desc_rows[desc_rows.size() - 1U - i][1].text_value()->bytes());
    if (i > 0U) {
      EXPECT_LE(asc_rows[i - 1U][1].text_value()->bytes(), asc_rows[i][1].text_value()->bytes());
    }
  }

  const auto dup15 = QueryRows(db, "SELECT id FROM t WHERE k = 'tag_015' ORDER BY id");
  ASSERT_EQ(2U, dup15.size());
  EXPECT_EQ(203, dup15[0][0].integer_value());
  EXPECT_EQ(214, dup15[1][0].integer_value());

  const auto nul0 = QueryRows(db, "SELECT id FROM t WHERE k = ('tag_050' || char(0))");
  ASSERT_EQ(1U, nul0.size());
  EXPECT_EQ(210, nul0[0][0].integer_value());

  const auto nul1 = QueryRows(db, "SELECT id FROM t WHERE k = ('tag_050' || char(0) || 'x')");
  ASSERT_EQ(1U, nul1.size());
  EXPECT_EQ(211, nul1[0][0].integer_value());

  const auto ic = QueryRows(db, "PRAGMA integrity_check");
  ASSERT_EQ(1U, ic.size());
  EXPECT_EQ("ok", ic[0][0].text_value()->bytes());
}

TEST(WriteSession, Phase30FusedIndexAndSingleStatementDmlIntegrity) {
  WriteSession db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db,
              "CREATE TABLE p30_t(id INTEGER PRIMARY KEY, k1 INTEGER NOT NULL, k2 TEXT NOT NULL,"
              " b BLOB, r REAL, v INTEGER)");
  ExecuteDone(db, "CREATE INDEX p30_i1 ON p30_t(k1)");
  ExecuteDone(db, "CREATE INDEX p30_i2 ON p30_t(k2)");

  // 1. Bulk inserts exercising TryBuildSmallTableRecord across text/blob lengths 0..58,
  //    fused PrepareIndexKey + TryEncodePreparedIndexRecord, and multiple leaf splits
  //    (RebuildFromSnapshot HeaderHint refresh).
  ExecuteDone(db, "BEGIN");
  {
    auto prep = TakeValue(db.Prepare(Utf8View{"INSERT INTO p30_t VALUES (?, ?, ?, ?, ?, ?)"}));
    ASSERT_TRUE(prep.statement.has_value());
    WriteStatement& st = *prep.statement;
    for (int i = 1; i <= 1200; ++i) {
      const std::size_t len = static_cast<std::size_t>(i % 60);  // covers 0..59 (boundary 57/58)
      std::string txt(len, static_cast<char>('a' + (i % 26)));
      ByteBuffer blob{ByteCount{len}};
      for (std::size_t j = 0U; j < len; ++j) {
        blob.mutable_view()[j] = static_cast<std::byte>((i + static_cast<int>(j)) & 0x7F);
      }
      ASSERT_TRUE(st.Reset().has_value());
      ASSERT_TRUE(st.Bind(1, SqlValue::Integer(i)).has_value());
      ASSERT_TRUE(st.Bind(2, SqlValue::Integer((i * 37) % 500)).has_value());
      ASSERT_TRUE(st.Bind(3, SqlValue::Text(txt)).has_value());
      ASSERT_TRUE(st.Bind(4, SqlValue::Blob(std::move(blob))).has_value());
      ASSERT_TRUE(st.Bind(5, SqlValue::Real(static_cast<double>(i) * 0.25)).has_value());
      ASSERT_TRUE(st.Bind(6, SqlValue::Integer(i * 3)).has_value());
      EXPECT_EQ(WriteStep::Done, TakeValue(st.Step()));
    }
    ASSERT_TRUE(st.Finalize().has_value());
  }
  ExecuteDone(db, "COMMIT");

  // 2. Single-statement UPDATE in a fresh transaction (exercises OpenWrite fast-root bind,
  //    same-size inline small-copy replace, shrinking/growing replace, and index delete+insert
  //    with SWAR text sample updates + freeblock reuse).
  ExecuteDone(db, "BEGIN");
  ExecuteDone(db, "UPDATE p30_t SET k1 = k1 + 1, v = v + 10 WHERE id <= 600");
  ExecuteDone(db,
              "UPDATE p30_t SET k2 = CASE WHEN id % 3 = 0 THEN 'z' ELSE k2 || '_u' END "
              "WHERE id <= 400");
  ExecuteDone(db, "COMMIT");

  // 3. UPSERT + DELETE exercising inline TryRunFastOps write fast paths and index cleanup.
  ExecuteDone(db, "BEGIN");
  {
    auto prep = TakeValue(db.Prepare(Utf8View{
        "INSERT INTO p30_t VALUES (?, ?, ?, X'010203', 1.5, ?) "
        "ON CONFLICT(id) DO UPDATE SET k1 = excluded.k1, k2 = excluded.k2, v = excluded.v"}));
    ASSERT_TRUE(prep.statement.has_value());
    WriteStatement& st = *prep.statement;
    for (int i = 1; i <= 300; ++i) {
      ASSERT_TRUE(st.Reset().has_value());
      ASSERT_TRUE(st.Bind(1, SqlValue::Integer(i)).has_value());
      ASSERT_TRUE(st.Bind(2, SqlValue::Integer((i * 19) % 500)).has_value());
      ASSERT_TRUE(st.Bind(3, SqlValue::Text("up_" + std::to_string(i % 25))).has_value());
      ASSERT_TRUE(st.Bind(4, SqlValue::Integer(i * 7)).has_value());
      EXPECT_EQ(WriteStep::Done, TakeValue(st.Step()));
    }
    ASSERT_TRUE(st.Finalize().has_value());
  }
  ExecuteDone(db, "DELETE FROM p30_t WHERE id % 2 = 0");
  ExecuteDone(db, "COMMIT");

  const auto cnt = QueryRows(db, "SELECT COUNT(*) FROM p30_t");
  ASSERT_EQ(1U, cnt.size());
  EXPECT_EQ(600, cnt[0][0].integer_value());

  // Verify both secondary indexes match full table scan exactly.
  const auto idx_sum1 = QueryRows(db, "SELECT COUNT(*), SUM(k1) FROM p30_t WHERE k1 >= 0");
  const auto tbl_sum1 = QueryRows(db, "SELECT COUNT(*), SUM(k1) FROM p30_t WHERE +k1 >= 0");
  ASSERT_EQ(1U, idx_sum1.size());
  ASSERT_EQ(1U, tbl_sum1.size());
  EXPECT_EQ(tbl_sum1[0][0].integer_value(), idx_sum1[0][0].integer_value());
  EXPECT_EQ(tbl_sum1[0][1].integer_value(), idx_sum1[0][1].integer_value());

  const auto idx_cnt2 = QueryRows(db, "SELECT COUNT(*) FROM p30_t WHERE k2 >= ''");
  ASSERT_EQ(1U, idx_cnt2.size());
  EXPECT_EQ(600, idx_cnt2[0][0].integer_value());

  const auto ic = QueryRows(db, "PRAGMA integrity_check");
  ASSERT_EQ(1U, ic.size());
  EXPECT_EQ("ok", ic[0][0].text_value()->bytes());
}

TEST(WriteSession, CanonicalStepExecutePathsCoverPeekCoroutineRangeCompareAndSubtype) {
  WriteSession db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db,
              "CREATE TABLE items(id INTEGER PRIMARY KEY, grp INTEGER NOT NULL, "
              "cat TEXT NOT NULL, val INTEGER, note TEXT)");
  ExecuteDone(db, "CREATE INDEX idx_items_grp_asc ON items(grp ASC, id ASC)");
  ExecuteDone(db, "CREATE INDEX idx_items_grp_desc ON items(grp DESC, id DESC)");
  ExecuteDone(db,
              "CREATE VIEW v_ok_items AS SELECT id, grp, cat, val FROM items WHERE note = 'ok'");
  ExecuteDone(db, "CREATE TABLE lookup(id INTEGER PRIMARY KEY, label TEXT NOT NULL)");
  ExecuteDone(db, "INSERT INTO lookup VALUES (7, 'seven'), (8, 'eight')");

  ExecuteDone(db, "BEGIN");
  for (int i = 1; i <= 300; ++i) {
    const std::string cat = "cat_" + std::to_string(i % 5);
    const std::string note = (i % 3 == 0) ? "skip" : "ok";
    const std::string val = (i % 11 == 0) ? "NULL" : std::to_string(i * 2);
    ExecuteDone(db, "INSERT INTO items VALUES (" + std::to_string(i) + ", " +
                        std::to_string(i % 20) + ", '" + cat + "', " + val + ", '" + note + "')");
  }
  ExecuteDone(db, "COMMIT");

  // 1. Coroutine view with TEXT GROUP BY exercises canonical StepHashGroup TryStepFastTextHit,
  //    SeekIndex, CheckIndexRange, Next leaf-boundary advance, SeekTableRowId peek, and
  //    Compare binary-text + NULL semantics (coroutines stay on canonical StepFast).
  const auto view_agg = QueryRows(db,
                                  "SELECT cat, COUNT(*), SUM(val) FROM v_ok_items "
                                  "WHERE grp >= 2 AND grp <= 15 GROUP BY cat ORDER BY cat");
  const auto direct_agg =
      QueryRows(db,
                "SELECT cat, COUNT(*), SUM(val) FROM items "
                "WHERE note = 'ok' AND +grp >= 2 AND +grp <= 15 GROUP BY cat ORDER BY cat");
  ASSERT_EQ(direct_agg.size(), view_agg.size());
  for (std::size_t i = 0U; i < direct_agg.size(); ++i) {
    EXPECT_EQ(direct_agg[i][0].text_value()->bytes(), view_agg[i][0].text_value()->bytes());
    EXPECT_EQ(direct_agg[i][1].integer_value(), view_agg[i][1].integer_value());
    EXPECT_EQ(direct_agg[i][2].integer_value(), view_agg[i][2].integer_value());
  }

  // 2. Descending integer index scan + Previous leaf traversal + concurrent peek-single-row JOIN.
  const auto desc_join = QueryRows(db,
                                   "SELECT i.id, l.label FROM items i JOIN lookup l ON l.id = 7 "
                                   "WHERE i.grp <= 10 ORDER BY i.grp DESC, i.id DESC LIMIT 25");
  ASSERT_EQ(25U, desc_join.size());
  for (std::size_t i = 0U; i < desc_join.size(); ++i) {
    EXPECT_EQ("seven", desc_join[i][1].text_value()->bytes());
    if (i > 0U) {
      EXPECT_NE(desc_join[i - 1U][0].integer_value(), desc_join[i][0].integer_value());
    }
  }

  // 3. Compare NULL IS / IS NOT, BINARY vs NOCASE text, and JSON subtype preservation across Copy.
  const auto cmp_rows =
      QueryRows(db,
                "SELECT (NULL IS NULL), (NULL IS NOT NULL), ('Abc' = 'abc' COLLATE BINARY), "
                "('Abc' = 'abc' COLLATE NOCASE), json_array(json('[1,2]'))");
  ASSERT_EQ(1U, cmp_rows.size());
  EXPECT_EQ(1, cmp_rows[0][0].integer_value());
  EXPECT_EQ(0, cmp_rows[0][1].integer_value());
  EXPECT_EQ(0, cmp_rows[0][2].integer_value());
  EXPECT_EQ(1, cmp_rows[0][3].integer_value());
  EXPECT_EQ("[[1,2]]", cmp_rows[0][4].text_value()->bytes());

  // 4. ALTER TABLE ADD COLUMN DEFAULT exercises ExecuteReadFieldSlow missing-field default path.
  ExecuteDone(db, "ALTER TABLE lookup ADD COLUMN def_num INTEGER DEFAULT '42'");
  const auto def_rows = QueryRows(db, "SELECT id, label, def_num FROM lookup WHERE id = 7");
  ASSERT_EQ(1U, def_rows.size());
  EXPECT_EQ(7, def_rows[0][0].integer_value());
  EXPECT_EQ("seven", def_rows[0][1].text_value()->bytes());
  EXPECT_EQ(42, def_rows[0][2].integer_value());
}

TEST(WriteSession, CanonicalStepFailClosedInvalidationPointerCopyAndWriteSessionReuse) {
  WriteSession db = TakeValue(WriteSession::Open(":memory:"));

  // 1. CopyInstruction fast path in StepFast must preserve SQLite pointer attachments.
  int marker = 12345;
  ASSERT_TRUE(
      db.RegisterScalarFunction(
            "has_stage1_ptr", FunctionArity::Exact(1U), FunctionDeterminism::Deterministic,
            [](const ScalarFunctionContext&, std::span<const SqlValue> args,
               void*) -> Result<SqlValue> {
              return SqlValue::Integer(
                  args[0].has_pointer() && args[0].pointer_value("stage1_ptr") != nullptr ? 1 : 0);
            })
          .has_value());
  {
    auto prep = TakeValue(db.Prepare(Utf8View{"SELECT has_stage1_ptr(CASE WHEN 1 THEN ?1 END)"}));
    ASSERT_TRUE(prep.statement.has_value());
    RequireStatus(prep.statement->Bind(1, SqlValue::Pointer(&marker, "stage1_ptr", nullptr)));
    ASSERT_EQ(WriteStep::Row, TakeValue(prep.statement->Step()));
    EXPECT_EQ(1, prep.statement->row()[0].integer_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(prep.statement->Step()));
    RequireStatus(prep.statement->Finalize());
  }

  // 2. Deleted peek_single_row_active cursor returns NULL for both ReadRowId (non-alias rowid)
  //    and RecordField ReadField.
  ExecuteDone(db, "CREATE TABLE no_ipk(tag TEXT NOT NULL)");
  ExecuteDone(db, "CREATE TABLE probe(id INTEGER PRIMARY KEY)");
  ExecuteDone(db, "INSERT INTO no_ipk(rowid, tag) VALUES (42, 'alive')");
  ExecuteDone(db, "INSERT INTO probe VALUES (1), (2)");
  {
    ExecuteDone(db, "BEGIN");
    auto paused = TakeValue(db.Prepare(Utf8View{
        "SELECT t.rowid, t.tag, p.id FROM no_ipk t CROSS JOIN probe p WHERE t.rowid = 42"}));
    ASSERT_TRUE(paused.statement.has_value());
    ASSERT_EQ(WriteStep::Row, TakeValue(paused.statement->Step()));
    EXPECT_EQ(42, paused.statement->row()[0].integer_value());
    EXPECT_EQ("alive", paused.statement->row()[1].text_value()->bytes());
    ExecuteDone(db, "DELETE FROM no_ipk WHERE rowid = 42");
    ASSERT_EQ(WriteStep::Row, TakeValue(paused.statement->Step()));
    EXPECT_EQ(SqlValueType::Null, paused.statement->row()[0].type());
    EXPECT_EQ(SqlValueType::Null, paused.statement->row()[1].type());
    EXPECT_EQ(2, paused.statement->row()[2].integer_value());
    RequireStatus(paused.statement->Finalize());
    ExecuteDone(db, "ROLLBACK");
  }

  // 3. Tiny cache_size + active peek_single_row_active cursor combined with overflow ReadField,
  //    range SeekRowId, WITHOUT ROWID SeekTableRowId, and a CallColumnScalar UDF that churns
  //    pager frames via re-entrant reads.
  ExecuteDone(db, "PRAGMA cache_size = 4");
  ExecuteDone(db, "CREATE TABLE peek_src(id INTEGER PRIMARY KEY, label TEXT NOT NULL)");
  ExecuteDone(db, "CREATE TABLE big_ovf(id INTEGER PRIMARY KEY, body TEXT NOT NULL)");
  ExecuteDone(db, "CREATE TABLE wr(k TEXT PRIMARY KEY, tag TEXT NOT NULL) WITHOUT ROWID");
  ExecuteDone(db, "CREATE INDEX idx_wr_tag ON wr(tag)");
  ExecuteDone(db, "BEGIN");
  for (int i = 1; i <= 40; ++i) {
    ExecuteDone(db, "INSERT INTO peek_src VALUES (" + std::to_string(i) + ", 'lbl_" +
                        std::to_string(i) + "')");
    const std::string payload(5000U, static_cast<char>('a' + (i % 26)));
    ExecuteDone(db, "INSERT INTO big_ovf VALUES (" + std::to_string(i) + ", '" + payload + "')");
    ExecuteDone(db, "INSERT INTO wr VALUES ('k_" + std::to_string(i) + "', 'tag_" +
                        std::to_string(i % 10) + "')");
  }
  ExecuteDone(db, "COMMIT");

  ASSERT_TRUE(db.RegisterScalarFunction(
                    "churn_and_len", FunctionArity::Exact(1U),
                    FunctionDeterminism::NonDeterministic,
                    [](const ScalarFunctionContext&, std::span<const SqlValue> args,
                       void* user_data) -> Result<SqlValue> {
                      auto* session = static_cast<WriteSession*>(user_data);
                      const auto churn =
                          QueryRows(*session, "SELECT COUNT(*), SUM(LENGTH(body)) FROM big_ovf");
                      (void)churn;
                      if (const auto tv = args[0].text_value(); tv.has_value()) {
                        return SqlValue::Integer(static_cast<std::int64_t>(tv->size_bytes()));
                      }
                      return SqlValue::Integer(0);
                    },
                    std::shared_ptr<void>(&db, [](void*) {}))
                  .has_value());

  const auto ovf_join =
      QueryRows(db,
                "SELECT p.label, LENGTH(b.body), churn_and_len(b.body), p.label "
                "FROM peek_src p JOIN big_ovf b ON b.id >= 35 WHERE p.id = 7 ORDER BY b.id");
  ASSERT_EQ(6U, ovf_join.size());
  for (const auto& row : ovf_join) {
    EXPECT_EQ("lbl_7", row[0].text_value()->bytes());
    EXPECT_EQ(5000, row[1].integer_value());
    EXPECT_EQ(5000, row[2].integer_value());
    EXPECT_EQ("lbl_7", row[3].text_value()->bytes());
  }

  const auto wr_join =
      QueryRows(db,
                "SELECT p.label, w.k, p.label FROM peek_src p JOIN wr w ON w.tag = 'tag_3' "
                "WHERE p.id = 12 ORDER BY w.k");
  ASSERT_EQ(4U, wr_join.size());
  for (const auto& row : wr_join) {
    EXPECT_EQ("lbl_12", row[0].text_value()->bytes());
    EXPECT_EQ("lbl_12", row[2].text_value()->bytes());
  }

  // 4. Write statement reuse across COMMIT / ROLLBACK / autocommit must never read a stale
  //    active_write_session_ pointer.
  ExecuteDone(db, "CREATE TABLE reuse_w(id INTEGER PRIMARY KEY, v INTEGER NOT NULL)");
  {
    auto ins = TakeValue(db.Prepare(Utf8View{"INSERT INTO reuse_w VALUES (?1, ?2)"}));
    ASSERT_TRUE(ins.statement.has_value());
    ExecuteDone(db, "BEGIN");
    RequireStatus(ins.statement->Bind(1, SqlValue::Integer(1)));
    RequireStatus(ins.statement->Bind(2, SqlValue::Integer(10)));
    ASSERT_EQ(WriteStep::Done, TakeValue(ins.statement->Step()));
    ExecuteDone(db, "COMMIT");

    RequireStatus(ins.statement->Reset());
    ExecuteDone(db, "BEGIN");
    RequireStatus(ins.statement->Bind(1, SqlValue::Integer(2)));
    RequireStatus(ins.statement->Bind(2, SqlValue::Integer(20)));
    ASSERT_EQ(WriteStep::Done, TakeValue(ins.statement->Step()));
    ExecuteDone(db, "ROLLBACK");

    RequireStatus(ins.statement->Reset());
    RequireStatus(ins.statement->Bind(1, SqlValue::Integer(3)));
    RequireStatus(ins.statement->Bind(2, SqlValue::Integer(30)));
    ASSERT_EQ(WriteStep::Done, TakeValue(ins.statement->Step()));
    RequireStatus(ins.statement->Finalize());
  }
  const auto wrows = QueryRows(db, "SELECT id, v FROM reuse_w ORDER BY id");
  ASSERT_EQ(2U, wrows.size());
  EXPECT_EQ(1, wrows[0][0].integer_value());
  EXPECT_EQ(3, wrows[1][0].integer_value());
}

TEST(WriteSessionTest, Stage5SelectFastPathCacheAdmissionUnsteppedFinalizeAndVersionedDdl) {
  auto db = TakeValue(WriteSession::Open(":memory:"));
  ExecuteDone(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, v INT)");
  ExecuteDone(db, "INSERT INTO t VALUES (1, 10), (2, 20), (3, 30)");

  // 1. Prepare-only (unstepped destructor FinalizeNoThrow fast path) across both uncached unique
  // SQL and cached parameterized SQL with Bind() called, followed by recycled statement reuse.
  {
    auto unstepped_uncached = TakeValue(db.Prepare(Utf8View{"SELECT v FROM t WHERE id = 1"}));
    ASSERT_TRUE(unstepped_uncached.statement.has_value());
    // Let unstepped_uncached destruct without Finalize() or Step() -> FinalizeNoThrow fast path.
  }
  for (int rep = 0; rep < 3; ++rep) {
    const auto rows = QueryRows(db, "SELECT v FROM t WHERE id = 2");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(20, rows[0][0].integer_value());
  }
  for (int rep = 0; rep < 3; ++rep) {
    auto cached_param = TakeValue(db.Prepare(Utf8View{"SELECT v FROM t WHERE id = ?1"}));
    ASSERT_TRUE(cached_param.statement.has_value());
    RequireStatus(cached_param.statement->Bind(1, SqlValue::Integer(rep + 1)));
    if (rep == 2) {
      // Unstepped bound statement hitting PreparedReadCache::TryRecycle + ClearBindings().
      break;
    }
    ASSERT_EQ(WriteStep::Row, TakeValue(cached_param.statement->Step()));
    EXPECT_EQ((rep + 1) * 10, cached_param.statement->row()[0].integer_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(cached_param.statement->Step()));
  }
  {
    // Verify ClearBindings() cleared previous binding on the recycled cached VM.
    auto recycled = TakeValue(db.Prepare(Utf8View{"SELECT v FROM t WHERE id = ?1"}));
    ASSERT_TRUE(recycled.statement.has_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(recycled.statement->Step()));
  }

  // 2. Toggle allow_virtual_tables = false on Prepare (CompileVtabScope mutation/restore) and
  // exercise CompileGeneral via EXPLAIN QUERY PLAN and all transaction commands.
  {
    auto restricted = TakeValue(db.Prepare(Utf8View{"SELECT id, v FROM t WHERE id = 3"},
                                           WritePrepareOptions{.allow_virtual_tables = false}));
    ASSERT_TRUE(restricted.statement.has_value());
    ASSERT_EQ(WriteStep::Row, TakeValue(restricted.statement->Step()));
    EXPECT_EQ(30, restricted.statement->row()[1].integer_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(restricted.statement->Step()));
  }
  const auto eqp = QueryRows(db, "EXPLAIN QUERY PLAN SELECT v FROM t WHERE id = 1");
  ASSERT_FALSE(eqp.empty());
  ExecuteDone(db, "BEGIN");
  ExecuteDone(db, "SAVEPOINT sp1");
  ExecuteDone(db, "INSERT INTO t VALUES (4, 40)");
  ExecuteDone(db, "ROLLBACK TO sp1");
  ExecuteDone(db, "RELEASE sp1");
  ExecuteDone(db, "COMMIT");
  ExecuteDone(db, "BEGIN");
  ExecuteDone(db, "INSERT INTO t VALUES (5, 50)");
  ExecuteDone(db, "ROLLBACK");
  EXPECT_EQ(3U, QueryRows(db, "SELECT id FROM t").size());

  // 3. Exercise de-templatized AcquireVersionedDdlTransaction across ALTER, REINDEX, CTAS, DROP.
  ExecuteDone(db, "ALTER TABLE t ADD COLUMN w INT DEFAULT 7");
  ExecuteDone(db, "CREATE INDEX idx_t_v ON t(v)");
  ExecuteDone(db, "REINDEX");
  ExecuteDone(db, "CREATE TABLE t_copy AS SELECT id, v, w FROM t ORDER BY id");
  const auto copied = QueryRows(db, "SELECT id, v, w FROM t_copy ORDER BY id");
  ASSERT_EQ(3U, copied.size());
  EXPECT_EQ(7, copied[0][2].integer_value());
  ExecuteDone(db, "DROP TABLE t_copy");
}

TEST(WriteSessionTest, InternalSqlCacheParameterizedTriggerSlotsAndDirectProbes) {
  auto db = TakeValue(WriteSession::Open(":memory:"));

  // 1. Parameterized NEW.* / OLD.* / rowid trigger slots across changing storage classes
  //    (INTEGER, TEXT, REAL, BLOB, NULL) must never cache stale literal values.
  ExecuteDone(db, "CREATE TABLE dyn(id INTEGER PRIMARY KEY, v)");
  ExecuteDone(db, "CREATE TABLE log(kind TEXT, rid INTEGER, old_t TEXT, new_t TEXT, new_v)");
  ExecuteDone(db,
              "CREATE TRIGGER tr_dyn_ai AFTER INSERT ON dyn WHEN NEW.v IS NOT NULL BEGIN "
              "INSERT INTO log VALUES('ins', NEW.rowid, 'none', typeof(NEW.v), NEW.v); "
              "END");
  ExecuteDone(db,
              "CREATE TRIGGER tr_dyn_au AFTER UPDATE ON dyn BEGIN "
              "INSERT INTO log VALUES('upd', NEW.rowid, typeof(OLD.v), typeof(NEW.v), NEW.v); "
              "END");
  {
    auto ins = TakeValue(db.Prepare(Utf8View{"INSERT INTO dyn(id, v) VALUES(?1, ?2)"}));
    ASSERT_TRUE(ins.statement.has_value());
    ByteBuffer raw_blob{ByteCount{2}};
    raw_blob.mutable_view()[0] = std::byte{0xAB};
    raw_blob.mutable_view()[1] = std::byte{0xCD};
    const std::array<SqlValue, 5> vals{
        SqlValue::Integer(42),
        SqlValue::Text("hello"),
        SqlValue::Real(3.5),
        SqlValue::Blob(std::move(raw_blob)),
        SqlValue{},
    };
    ExecuteDone(db, "BEGIN");
    for (std::size_t i = 0U; i < vals.size(); ++i) {
      RequireStatus(ins.statement->Reset());
      RequireStatus(ins.statement->Bind(1, SqlValue::Integer(static_cast<std::int64_t>(i + 1U))));
      RequireStatus(ins.statement->Bind(2, vals[i]));
      ASSERT_EQ(WriteStep::Done, TakeValue(ins.statement->Step()));
    }
    RequireStatus(ins.statement->Finalize());

    auto upd = TakeValue(db.Prepare(Utf8View{"UPDATE dyn SET v = ?1 WHERE id = ?2"}));
    ASSERT_TRUE(upd.statement.has_value());
    for (std::int64_t id = 1; id <= 5; ++id) {
      RequireStatus(upd.statement->Reset());
      if (id % 2 == 0) {
        RequireStatus(upd.statement->Bind(1, SqlValue::Integer(id * 100)));
      } else {
        RequireStatus(upd.statement->Bind(1, SqlValue::Text("s" + std::to_string(id))));
      }
      RequireStatus(upd.statement->Bind(2, SqlValue::Integer(id)));
      ASSERT_EQ(WriteStep::Done, TakeValue(upd.statement->Step()));
    }
    RequireStatus(upd.statement->Finalize());
    ExecuteDone(db, "COMMIT");
  }
  const auto log_rows = QueryRows(db, "SELECT kind, rid, old_t, new_t FROM log ORDER BY rowid");
  ASSERT_EQ(9U, log_rows.size());  // 4 non-NULL inserts + 5 updates
  EXPECT_EQ("integer", Text(log_rows[0][3]));
  EXPECT_EQ("text", Text(log_rows[1][3]));
  EXPECT_EQ("real", Text(log_rows[2][3]));
  EXPECT_EQ("blob", Text(log_rows[3][3]));
  EXPECT_EQ("integer", Text(log_rows[4][2]));
  EXPECT_EQ("text", Text(log_rows[4][3]));
  EXPECT_EQ("null", Text(log_rows[8][2]));
  EXPECT_EQ("text", Text(log_rows[8][3]));

  // 2. Parameterized EXCLUDED.* + RETURNING + tight SQLITE_LIMIT_VARIABLE_NUMBER:
  //    synthetic trigger/rowid slots must never falsely trip the user variable limit.
  ExecuteDone(db, "CREATE TABLE up_lim(k INTEGER PRIMARY KEY, v INTEGER NOT NULL, tag TEXT)");
  const int prev_var_limit = db.Limit(WriteSession::LimitId::VariableNumber, 3);
  {
    auto up = TakeValue(db.Prepare(
        Utf8View{"INSERT INTO up_lim(k, v, tag) VALUES(?1, ?2, ?3) "
                 "ON CONFLICT(k) DO UPDATE SET v = up_lim.v + excluded.v, tag = excluded.tag "
                 "WHERE excluded.v > 0 RETURNING k, v, tag, k + v"}));
    ASSERT_TRUE(up.statement.has_value());
    std::int64_t sum_ret = 0;
    for (int i = 1; i <= 12; ++i) {
      RequireStatus(up.statement->Reset());
      const int key = (i % 4) + 1;
      const int val = (i == 9) ? 0 : i;
      RequireStatus(up.statement->Bind(1, SqlValue::Integer(key)));
      RequireStatus(up.statement->Bind(2, SqlValue::Integer(val)));
      RequireStatus(up.statement->Bind(3, SqlValue::Text("t" + std::to_string(i))));
      int rows_seen = 0;
      while (TakeValue(up.statement->Step()) == WriteStep::Row) {
        ++rows_seen;
        sum_ret += *up.statement->row()[3].integer_value();
      }
      // On i == 9, key 2 already exists and excluded.v == 0 fails DO UPDATE WHERE -> 0 rows.
      EXPECT_EQ(i == 9 ? 0 : 1, rows_seen);
    }
    EXPECT_GT(sum_ret, 0);
    RequireStatus(up.statement->Finalize());

    // 4 user parameters must still fail the limit.
    const auto too_many = db.Prepare(Utf8View{"SELECT ?1, ?2, ?3, ?4"});
    EXPECT_FALSE(too_many.has_value());
  }
  (void)db.Limit(WriteSession::LimitId::VariableNumber, prev_var_limit);

  // 3. Recursive triggers executing the exact same body SQL re-entrantly (exercises borrowed
  //    cache entry with empty idle_vm fallback on shared CompiledInternalProgram).
  ExecuteDone(db, "PRAGMA recursive_triggers = ON");
  ExecuteDone(db, "CREATE TABLE rec_t(id INTEGER PRIMARY KEY, n INTEGER NOT NULL)");
  ExecuteDone(db,
              "CREATE TRIGGER tr_rec AFTER INSERT ON rec_t WHEN NEW.n > 0 BEGIN "
              "INSERT INTO rec_t(n) VALUES(NEW.n - 1); "
              "END");
  ExecuteDone(db, "INSERT INTO rec_t(n) VALUES(8)");
  const auto rec_rows = QueryRows(db, "SELECT COUNT(*), SUM(n) FROM rec_t");
  ASSERT_EQ(1U, rec_rows.size());
  EXPECT_EQ(9, rec_rows[0][0].integer_value());
  EXPECT_EQ(36, rec_rows[0][1].integer_value());

  // 4. Mid-step cache invalidation via UDF calling Limit() while a cached RETURNING VM runs.
  int udf_calls = 0;
  struct ClearCtx {
    WriteSession* session = nullptr;
    int* calls = nullptr;
  } clear_ctx{.session = &db, .calls = &udf_calls};
  ASSERT_TRUE(db.RegisterScalarFunction(
                    "clear_internal_cache_udf", FunctionArity::Exact(1U),
                    FunctionDeterminism::NonDeterministic,
                    [](const ScalarFunctionContext&, std::span<const SqlValue> args,
                       void* user_data) -> Result<SqlValue> {
                      const auto* ctx = static_cast<const ClearCtx*>(user_data);
                      ++(*ctx->calls);
                      (void)ctx->session->Limit(WriteSession::LimitId::FunctionArg, 100);
                      return args[0].Clone();
                    },
                    std::shared_ptr<void>(&clear_ctx, [](void*) {}))
                  .has_value());
  ExecuteDone(db, "CREATE TABLE ret_udf(id INTEGER PRIMARY KEY, v INTEGER NOT NULL)");
  {
    auto st = TakeValue(db.Prepare(
        Utf8View{"INSERT INTO ret_udf(v) VALUES(?1) RETURNING id, clear_internal_cache_udf(v)"}));
    ASSERT_TRUE(st.statement.has_value());
    for (std::int64_t i = 1; i <= 5; ++i) {
      RequireStatus(st.statement->Reset());
      RequireStatus(st.statement->Bind(1, SqlValue::Integer(i * 10)));
      ASSERT_EQ(WriteStep::Row, TakeValue(st.statement->Step()));
      EXPECT_EQ(i, st.statement->row()[0].integer_value());
      EXPECT_EQ(i * 10, st.statement->row()[1].integer_value());
      ASSERT_EQ(WriteStep::Done, TakeValue(st.statement->Step()));
    }
    RequireStatus(st.statement->Finalize());
  }
  EXPECT_EQ(5, udf_calls);

  // 5. Direct ReadTableRowByRowId (REAL affinity missing_record_value + virtual column + temp &
  //    ATTACH DBs) and direct IPK FK probes + self-ref FK UPDATE/DELETE.
  ExecuteDone(db, "PRAGMA foreign_keys = ON");
  ExecuteDone(db, "CREATE TABLE fk_p(id INTEGER PRIMARY KEY, label TEXT)");
  ExecuteDone(db, "INSERT INTO fk_p VALUES(1, 'p1'), (2, 'p2')");
  ExecuteDone(db, "ALTER TABLE fk_p ADD COLUMN rdef REAL DEFAULT 5");
  ExecuteDone(db,
              "CREATE TABLE fk_c(id INTEGER PRIMARY KEY, pid INTEGER REFERENCES fk_p(id), v INT)");
  ExecuteDone(db,
              "CREATE TABLE self_fk(id INTEGER PRIMARY KEY, pid INTEGER REFERENCES self_fk(id))");
  ExecuteDone(db, "CREATE TEMP TABLE temp_p(id INTEGER PRIMARY KEY, name TEXT)");
  ExecuteDone(
      db, "CREATE TEMP TABLE temp_c(id INTEGER PRIMARY KEY, pid INTEGER REFERENCES temp_p(id))");
  ExecuteDone(db, "ATTACH ':memory:' AS aux");
  ExecuteDone(db, "CREATE TABLE aux.aux_p(id INTEGER PRIMARY KEY, name TEXT)");
  ExecuteDone(db,
              "CREATE TABLE aux.aux_c(id INTEGER PRIMARY KEY, pid INTEGER REFERENCES aux_p(id))");

  ExecuteDone(db, "INSERT INTO temp_p VALUES(10, 'tp')");
  ExecuteDone(db, "INSERT INTO aux.aux_p VALUES(20, 'ap')");
  ExecuteDone(db, "INSERT INTO self_fk VALUES(1, 1), (2, 1)");
  ExecuteDone(db, "UPDATE fk_p SET label = 'p1_u' WHERE id = 1");
  const auto rdef_check = QueryRows(db, "SELECT typeof(rdef), rdef FROM fk_p WHERE id = 1");
  ASSERT_EQ(1U, rdef_check.size());
  EXPECT_EQ("real", Text(rdef_check[0][0]));
  EXPECT_DOUBLE_EQ(5.0, *rdef_check[0][1].real_value());

  {
    auto ins_c = TakeValue(db.Prepare(Utf8View{"INSERT INTO fk_c VALUES(?1, ?2, ?3)"}));
    ASSERT_TRUE(ins_c.statement.has_value());
    for (std::int64_t i = 1; i <= 10; ++i) {
      RequireStatus(ins_c.statement->Reset());
      RequireStatus(ins_c.statement->Bind(1, SqlValue::Integer(i)));
      RequireStatus(ins_c.statement->Bind(2, SqlValue::Integer((i % 2) + 1)));
      RequireStatus(ins_c.statement->Bind(3, SqlValue::Integer(i * 3)));
      ASSERT_EQ(WriteStep::Done, TakeValue(ins_c.statement->Step()));
    }
    RequireStatus(ins_c.statement->Reset());
    RequireStatus(ins_c.statement->Bind(1, SqlValue::Integer(99)));
    RequireStatus(ins_c.statement->Bind(2, SqlValue::Integer(999)));
    RequireStatus(ins_c.statement->Bind(3, SqlValue::Integer(0)));
    EXPECT_FALSE(ins_c.statement->Step().has_value());
    const Status fin = ins_c.statement->Finalize();
    EXPECT_FALSE(fin.has_value());
  }
  const auto step_fails = [&](std::string_view sql) -> bool {
    auto p = TakeValue(db.Prepare(Utf8View{sql}));
    if (!p.statement.has_value()) {
      return true;
    }
    const bool failed = !p.statement->Step().has_value();
    [[maybe_unused]] const Status fin = p.statement->Finalize();
    return failed;
  };
  ExecuteDone(db, "INSERT INTO temp_c VALUES(1, 10)");
  ExecuteDone(db, "INSERT INTO aux.aux_c VALUES(1, 20)");
  EXPECT_TRUE(step_fails("INSERT INTO temp_c VALUES(2, 999)"));
  EXPECT_TRUE(step_fails("INSERT INTO aux.aux_c VALUES(2, 999)"));
  // Self-referencing FK: deleting row 1 must fail while row 2 references it, succeed after row 2.
  EXPECT_TRUE(step_fails("DELETE FROM self_fk WHERE id = 1"));
  ExecuteDone(db, "DELETE FROM self_fk WHERE id = 2");
  ExecuteDone(db, "DELETE FROM self_fk WHERE id = 1");

  // 6. Authorizer must bypass InternalSqlCache and fire on every repeated step (including
  //    transitioning from uncached/cached to DENY when an authorizer is installed later).
  ExecuteDone(db, "CREATE TABLE auth_t(id INTEGER PRIMARY KEY, v INTEGER) WITHOUT ROWID");
  {
    auto ins_a = TakeValue(
        db.Prepare(Utf8View{"INSERT INTO auth_t VALUES(?1, abs(?2)) RETURNING id, abs(v)"}));
    ASSERT_TRUE(ins_a.statement.has_value());
    // Warm InternalSqlCache without an authorizer first.
    for (std::int64_t i = 1; i <= 2; ++i) {
      RequireStatus(ins_a.statement->Reset());
      RequireStatus(ins_a.statement->Bind(1, SqlValue::Integer(i)));
      RequireStatus(ins_a.statement->Bind(2, SqlValue::Integer(-i * 5)));
      ASSERT_EQ(WriteStep::Row, TakeValue(ins_a.statement->Step()));
      EXPECT_EQ(i * 5, ins_a.statement->row()[1].integer_value());
      ASSERT_EQ(WriteStep::Done, TakeValue(ins_a.statement->Step()));
    }
    int auth_calls = 0;
    db.SetAuthorizer(
        [](void* ud, int, const char*, const char*, const char*, const char*) noexcept -> int {
          ++(*static_cast<int*>(ud));
          return 0;
        },
        &auth_calls);
    for (std::int64_t i = 3; i <= 6; ++i) {
      const int before = auth_calls;
      RequireStatus(ins_a.statement->Reset());
      RequireStatus(ins_a.statement->Bind(1, SqlValue::Integer(i)));
      RequireStatus(ins_a.statement->Bind(2, SqlValue::Integer(-i * 5)));
      ASSERT_EQ(WriteStep::Row, TakeValue(ins_a.statement->Step()));
      EXPECT_EQ(i * 5, ins_a.statement->row()[1].integer_value());
      ASSERT_EQ(WriteStep::Done, TakeValue(ins_a.statement->Step()));
      EXPECT_GT(auth_calls, before);
    }
    RequireStatus(ins_a.statement->Finalize());
  }
  db.SetAuthorizer(nullptr, nullptr);

  // 7. FTS5 prepared INSERT/UPDATE/DELETE with shadow writer reuse + savepoint rollback.
  ExecuteDone(db, "CREATE VIRTUAL TABLE fts_c USING fts5(title, body)");
  ExecuteDone(db, "BEGIN");
  {
    auto fi = TakeValue(db.Prepare(Utf8View{"INSERT INTO fts_c(title, body) VALUES(?1, ?2)"}));
    ASSERT_TRUE(fi.statement.has_value());
    for (int i = 1; i <= 25; ++i) {
      RequireStatus(fi.statement->Reset());
      RequireStatus(fi.statement->Bind(1, SqlValue::Text("doc " + std::to_string(i))));
      RequireStatus(fi.statement->Bind(2, SqlValue::Text("alpha beta " + std::to_string(i % 5))));
      ASSERT_EQ(WriteStep::Done, TakeValue(fi.statement->Step()));
    }
    RequireStatus(fi.statement->Finalize());
  }
  ExecuteDone(db, "SAVEPOINT sp_fts");
  ExecuteDone(db, "DELETE FROM fts_c WHERE rowid <= 5");
  ExecuteDone(db, "UPDATE fts_c SET body = 'gamma' WHERE rowid = 6");
  ExecuteDone(db, "ROLLBACK TO sp_fts");
  ExecuteDone(db, "RELEASE sp_fts");
  ExecuteDone(db, "COMMIT");
  const auto fts_cnt = QueryRows(db, "SELECT COUNT(*) FROM fts_c WHERE fts_c MATCH 'alpha'");
  ASSERT_EQ(1U, fts_cnt.size());
  EXPECT_EQ(25, fts_cnt[0][0].integer_value());

  const auto ic = QueryRows(db, "PRAGMA integrity_check");
  ASSERT_EQ(1U, ic.size());
  EXPECT_EQ("ok", Text(ic[0][0]));
}
}  // namespace
}  // namespace modern_sqlite
