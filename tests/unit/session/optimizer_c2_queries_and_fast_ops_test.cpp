#include "tests/unit/session/optimizer_c2_execution_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace optimizer_c2_test_support;

TEST(OptimizerC2ExecutionTest, InListOrToInSemiJoinAndAggregatesExecuteAccurately) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE items(id INTEGER PRIMARY KEY, grp INT, tag TEXT, val INT);"
          "CREATE INDEX idx_grp_tag ON items(grp, tag);"
          "CREATE INDEX idx_tag ON items(tag);"
          "INSERT INTO items VALUES"
          "  (1, 10, 'alpha', 100),"
          "  (2, 10, 'beta',  200),"
          "  (3, 10, 'gamma', 300),"
          "  (4, 20, 'alpha', 400),"
          "  (5, 20, 'delta', 500),"
          "  (6, 30, NULL,    600);"
          "CREATE TABLE picks(k INT, t TEXT);"
          "INSERT INTO picks VALUES (2, 'beta'), (4, 'alpha'), (2, NULL), (99, 'missing');"
          "ANALYZE;");

  // Rowid IN deduplicates 1, 1.0, '1', skips NULL, 2.5, 'bad', and honors ORDER BY DESC.
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT id FROM items WHERE id IN (3, 1, 1.0, '1', NULL, 2.5, 'x', 5) "
                        "ORDER BY id DESC;"),
            (std::vector<std::int64_t>{5, 3, 1}));

  // Rowid OR-to-IN with LIMIT.
  EXPECT_EQ(
      QueryIntCol(db, "SELECT id FROM items WHERE id = 5 OR id = 2 OR id = 2 ORDER BY id LIMIT 1;"),
      (std::vector<std::int64_t>{2}));

  // Secondary index IN, OR-to-IN, composite equality + IN, IN + range, and semi-join subquery.
  EXPECT_EQ(
      QueryIntCol(db, "SELECT id FROM items WHERE tag IN ('delta', 'alpha', NULL) ORDER BY id;"),
      (std::vector<std::int64_t>{1, 4, 5}));
  EXPECT_EQ(
      QueryIntCol(db, "SELECT id FROM items WHERE tag = 'beta' OR tag = 'gamma' ORDER BY id;"),
      (std::vector<std::int64_t>{2, 3}));
  EXPECT_EQ(
      QueryIntCol(
          db, "SELECT id FROM items WHERE grp = 10 AND tag IN ('gamma', 'alpha') ORDER BY tag;"),
      (std::vector<std::int64_t>{1, 3}));
  EXPECT_EQ(
      QueryIntCol(db, "SELECT id FROM items WHERE grp IN (10, 20) AND tag > 'beta' ORDER BY id;"),
      (std::vector<std::int64_t>{3, 5}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM items WHERE id IN (SELECT k FROM picks) ORDER BY id;"),
            (std::vector<std::int64_t>{2, 4}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM items WHERE tag IN (SELECT t FROM picks) ORDER BY id;"),
            (std::vector<std::int64_t>{1, 2, 4}));

  // Global aggregate, GROUP BY, DISTINCT, UNION, and multi-table JOIN with IN / OR-to-IN.
  EXPECT_EQ(QueryIntCol(db, "SELECT SUM(val) FROM items WHERE id IN (1, 3, 5);"),
            (std::vector<std::int64_t>{900}));
  EXPECT_EQ(QueryIntCol(db, "SELECT SUM(val) FROM items WHERE tag IN ('alpha', 'beta');"),
            (std::vector<std::int64_t>{700}));
  EXPECT_EQ(QueryIntCol(
                db, "SELECT DISTINCT grp FROM items WHERE tag IN ('alpha', 'beta') ORDER BY grp;"),
            (std::vector<std::int64_t>{10, 20}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT i.id FROM items i JOIN picks p ON i.id = p.k "
                        "WHERE i.tag IN ('alpha', 'beta') ORDER BY i.id;"),
            (std::vector<std::int64_t>{2, 2, 4}));
  EXPECT_EQ(QueryIntCol(db,
                        "WITH tiny(id) AS (VALUES (1), (4)) "
                        "SELECT i.val FROM items i JOIN tiny t ON i.id = t.id ORDER BY i.id;"),
            (std::vector<std::int64_t>{100, 400}));
}

TEST(OptimizerC2ExecutionTest, LikeAndGlobPrefixIndexScansMatchSqliteBlobSemantics) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE t(id INTEGER PRIMARY KEY, grp INT, a TEXT COLLATE NOCASE, p TEXT);"
          "CREATE INDEX idx_a ON t(a COLLATE NOCASE);"
          "CREATE INDEX idx_grp_a ON t(grp, a COLLATE NOCASE);"
          "CREATE INDEX idx_p ON t(p);"
          "INSERT INTO t VALUES"
          "  (1, 7, 'abc',      'src/main.cpp'),"
          "  (2, 7, 'ABC_tail', 'src/util.hpp'),"
          "  (3, 7, 'abd',      'tests/t.cpp'),"
          "  (4, 7, X'616263',  X'7372632f62696e'),"
          "  (5, 8, 'ab_other', 'src/other.cpp'),"
          "  (6, 8, X'616264',  'doc/readme.md'),"
          "  (7, 7, 'zzz',      NULL);"
          "CREATE TABLE ts(id INTEGER PRIMARY KEY, a TEXT COLLATE NOCASE) STRICT;"
          "CREATE INDEX idx_ts_a ON ts(a COLLATE NOCASE);"
          "INSERT INTO ts VALUES (1, 'abc'), (2, 'ABD'), (3, 'ac'), (4, 'Ab123');"
          "ANALYZE;");

  // Non-STRICT LIKE 'ab%' MUST include matching BLOB row (id=4) just like SQLite 3.54.1!
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM t WHERE a LIKE 'ab%' ORDER BY id;"),
            (std::vector<std::int64_t>{1, 2, 3, 4, 5, 6}));

  // Composite (grp=7 AND a LIKE 'ab%') must include grp=7 BLOB (id=4) and exclude grp=8 BLOB
  // (id=6)!
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM t WHERE grp = 7 AND a LIKE 'ab%' ORDER BY id;"),
            (std::vector<std::int64_t>{1, 2, 3, 4}));

  // LIKE with trailing '_' wildcard enforces residual LIKE accurately.
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM t WHERE a LIKE 'ab_' ORDER BY id;"),
            (std::vector<std::int64_t>{1, 3, 4, 6}));

  // GLOB 'src/*' includes matching BLOB (id=4 = 'src/bin') and excludes non-matches.
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM t WHERE p GLOB 'src/*' ORDER BY id;"),
            (std::vector<std::int64_t>{1, 2, 4, 5}));

  // STRICT table LIKE with ORDER BY ASC and DESC.
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM ts WHERE a LIKE 'ab%' ORDER BY a DESC;"),
            (std::vector<std::int64_t>{2, 1, 4}));

  // Global aggregate over LIKE prefix index scan.
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM t WHERE grp = 7 AND a LIKE 'ab%';"),
            (std::vector<std::int64_t>{4}));

  // Global aggregates over STRICT table LIKE & GLOB prefix scans (covering & non-covering).
  ExecSql(db,
          "CREATE TABLE ts2(id INTEGER PRIMARY KEY, name TEXT COLLATE NOCASE, p TEXT, v INT) "
          "STRICT;"
          "CREATE INDEX idx_ts2_name ON ts2(name COLLATE NOCASE);"
          "CREATE INDEX idx_ts2_p ON ts2(p);"
          "INSERT INTO ts2 VALUES (1, 'abc', 'src/a', 10), (2, 'ABD', 'src/b', 20), "
          "(3, 'xyz', 'doc/c', 30);"
          "ANALYZE;");
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM ts2 WHERE name LIKE 'ab%';"),
            (std::vector<std::int64_t>{2}));
  EXPECT_EQ(QueryIntCol(db, "SELECT SUM(v) FROM ts2 WHERE name LIKE 'ab%';"),
            (std::vector<std::int64_t>{30}));
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM ts2 WHERE p GLOB 'src/*';"),
            (std::vector<std::int64_t>{2}));
  EXPECT_EQ(QueryIntCol(db, "SELECT SUM(v) FROM ts2 WHERE p GLOB 'src/*';"),
            (std::vector<std::int64_t>{30}));
  EXPECT_EQ(QueryIntCol(db, "SELECT MIN(name) = 'abc' FROM ts2 WHERE name LIKE 'ab%';"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db, "SELECT MAX(p) = 'src/b' FROM ts2 WHERE p GLOB 'src/*';"),
            (std::vector<std::int64_t>{1}));

  // Embedded NUL byte in LIKE & GLOB patterns matches SQLite 3.54.1 (truncates at NUL).
  ExecSql(db,
          "CREATE TABLE tn(id INTEGER PRIMARY KEY, s TEXT COLLATE NOCASE, g TEXT);"
          "CREATE INDEX idx_tn_s ON tn(s COLLATE NOCASE);"
          "CREATE INDEX idx_tn_g ON tn(g);"
          "INSERT INTO tn VALUES "
          "  (1, 'a' || char(0) || 'b', 'a' || char(0) || 'b'),"
          "  (2, 'a' || char(0) || 'c', 'a' || char(0) || 'c'),"
          "  (3, 'ax', 'ax'),"
          "  (4, 'a', 'a');"
          "ANALYZE;");
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM tn WHERE s LIKE ('a' || char(0) || 'b%') ORDER BY id;"),
            (std::vector<std::int64_t>{1, 2, 4}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM tn WHERE s LIKE char(97, 0, 98, 37) ORDER BY id;"),
            (std::vector<std::int64_t>{1, 2, 4}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM tn WHERE g GLOB ('a' || char(0) || 'b*') ORDER BY id;"),
            (std::vector<std::int64_t>{1, 2, 4}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM tn WHERE g GLOB char(97, 0, 98, 42) ORDER BY id;"),
            (std::vector<std::int64_t>{1, 2, 4}));

  // Deterministic custom like() override must NOT be bypassed by built-in LIKE prefix indexing.
  const auto custom_like = [](const ScalarFunctionContext&, std::span<const SqlValue> args,
                              void*) -> Result<SqlValue> {
    if (args.size() != 2U || args[1].type() != SqlValueType::Text) {
      return SqlValue::Integer(0);
    }
    const auto tv = args[1].text_value();
    return SqlValue::Integer(tv.has_value() && tv->bytes() == "zzz" ? 1 : 0);
  };
  ASSERT_TRUE(db.RegisterScalarFunction("like", FunctionArity::Exact(2),
                                        FunctionDeterminism::Deterministic, custom_like)
                  .has_value());
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM t WHERE a LIKE 'ab%' ORDER BY id;"),
            (std::vector<std::int64_t>{7}));
}

TEST(OptimizerC2ExecutionTest, VerifierEdgeCasesForRowidInOrderBlockGroupedEarlyStopAndVtab) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT NOT NULL, b INT NOT NULL, c INT);"
          "CREATE INDEX idx_ab ON t(a, b);"
          "WITH RECURSIVE cnt(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM cnt WHERE x < 200) "
          "INSERT INTO t SELECT x, x % 25, x % 5, 200 - x FROM cnt;"
          "CREATE TABLE t1(id INTEGER PRIMARY KEY, x INT);"
          "CREATE TABLE t2(id INTEGER PRIMARY KEY, y INT);"
          "INSERT INTO t1 VALUES (1, 10), (2, 20);"
          "INSERT INTO t2 VALUES (1, 100), (2, 200), (3, 300);"
          "CREATE VIRTUAL TABLE ft USING fts5(body);"
          "INSERT INTO ft VALUES ('hello world'), ('goodbye');"
          "ANALYZE;");

  // Rowid IN + LIMIT without ORDER BY, LIMIT 0, OFFSET/LIMIT, EXISTS, scalar & correlated subquery.
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM t WHERE id IN (3, 1, 2) LIMIT 2;"),
            (std::vector<std::int64_t>{1, 2}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM t WHERE id IN (1, 2) LIMIT 0;"),
            (std::vector<std::int64_t>{}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM t WHERE id IN (1, 2, 3) LIMIT 1 OFFSET 1;"),
            (std::vector<std::int64_t>{2}));
  EXPECT_EQ(QueryIntCol(db, "SELECT EXISTS(SELECT 1 FROM t WHERE id IN (1, 2));"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db, "SELECT EXISTS(SELECT 1 FROM t WHERE id IN (1, 2) AND id = 2);"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db, "SELECT (SELECT id FROM t WHERE id IN (1, 2));"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT (SELECT t2.y FROM t2 WHERE t2.id IN (t1.id, t1.id + 1) "
                        "LIMIT 1) FROM t1 ORDER BY t1.id;"),
            (std::vector<std::int64_t>{100, 200}));

  // UNION ALL, UNION ALL ORDER BY, and DISTINCT with rowid IN & index IN.
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT id FROM t WHERE id IN (1, 2) "
                        "UNION ALL SELECT id FROM t WHERE id IN (2);"),
            (std::vector<std::int64_t>{1, 2, 2}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT id FROM t WHERE id IN (1, 2) "
                        "UNION ALL SELECT id FROM t WHERE id IN (2) ORDER BY id DESC;"),
            (std::vector<std::int64_t>{2, 2, 1}));
  EXPECT_EQ(QueryIntCol(db, "SELECT DISTINCT a FROM t WHERE id IN (1, 2, 26) ORDER BY a;"),
            (std::vector<std::int64_t>{1, 2}));

  // CloseOrderBlockSources & EmitGroupedEarlyStopCompletion with open in_relation.
  EXPECT_EQ(QueryIntCol(db, "SELECT (SELECT c FROM t WHERE a IN (1, 2) ORDER BY a, c LIMIT 1);"),
            (std::vector<std::int64_t>{24}));
  EXPECT_EQ(QueryIntCol(db, "SELECT (SELECT c FROM t WHERE a IN (1, 2) ORDER BY a, b, c LIMIT 1);"),
            (std::vector<std::int64_t>{24}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT (SELECT COUNT(c) FROM t WHERE a = 1 AND b IN (1, 2) "
                        "GROUP BY a LIMIT 1);"),
            (std::vector<std::int64_t>{8}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT a FROM t WHERE a = 1 AND b IN (1, 2) GROUP BY a "
                        "UNION ALL SELECT 9 LIMIT 1;"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT EXISTS(SELECT 1 FROM t WHERE a = 1 AND b IN (1, 2) "
                        "GROUP BY a);"),
            (std::vector<std::int64_t>{1}));

  // Top-N joined rowid IN with ordered_inner_loop (ordered_rejected + lookup != nullptr).
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT t1.x FROM t1 JOIN t2 ON t2.id IN (t1.id, t1.id + 1) "
                        "ORDER BY t2.id LIMIT 1;"),
            (std::vector<std::int64_t>{10}));

  // Window subquery inside IN with LIMIT & inside scalar subquery.
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT id FROM t2 WHERE id IN "
                        "(SELECT row_number() OVER () FROM t1) LIMIT 1;"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT (SELECT y FROM t2 WHERE id IN "
                        "(SELECT row_number() OVER () FROM t1));"),
            (std::vector<std::int64_t>{100}));

  // Virtual table inside scalar subquery (FilterVirtualCursor in read subroutine).
  EXPECT_EQ(QueryIntCol(db, "SELECT (SELECT COUNT(*) FROM ft WHERE ft MATCH 'hello');"),
            (std::vector<std::int64_t>{1}));
}

TEST(OptimizerC2ExecutionTest, V170FastKernelsComprehensiveCorrectnessAndEdgeCases) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
  WriteSession& db = *opened;

  const auto query_text = [&](std::string_view sql) -> std::vector<std::string> {
    auto prep = db.Prepare(Utf8View{sql});
    EXPECT_TRUE(prep.has_value()) << (prep.has_value() ? "" : prep.error().ToString());
    if (!prep.has_value() || !prep->statement.has_value()) {
      return {};
    }
    std::vector<std::string> out;
    while (true) {
      auto step = prep->statement->Step();
      EXPECT_TRUE(step.has_value()) << (step.has_value() ? "" : step.error().ToString());
      if (!step.has_value() || *step == WriteStep::Done) {
        break;
      }
      std::string line;
      const auto row = prep->statement->row();
      for (std::size_t c = 0U; c < row.size(); ++c) {
        if (c > 0U) {
          line.push_back('|');
        }
        const SqlValue& v = row[c];
        switch (v.type()) {
          case SqlValueType::Null:
            line.append("NULL");
            break;
          case SqlValueType::Integer:
            line.append(std::to_string(*v.integer_value()));
            break;
          case SqlValueType::Real: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.6g", *v.real_value());
            line.append(buf);
            break;
          }
          case SqlValueType::Text:
            line.append(v.text_value()->bytes());
            break;
          case SqlValueType::Blob:
            line.append("<blob>");
            break;
        }
      }
      out.push_back(std::move(line));
    }
    EXPECT_TRUE(prep->statement->Finalize().has_value());
    return out;
  };

  // 1. Setup multi-page schema with mixed integer/real values, NULLs, and non-unique text keys.
  ExecSql(db,
          "CREATE TABLE cats(cid INTEGER PRIMARY KEY, cname TEXT);"
          "CREATE TABLE items("
          "  id INTEGER PRIMARY KEY,"
          "  cid INTEGER,"
          "  k INTEGER,"
          "  tag TEXT,"
          "  val REAL"
          ");"
          "CREATE INDEX idx_items_tag ON items(tag);"
          "CREATE INDEX idx_items_cid_k ON items(cid, k);"
          "BEGIN;");
  for (int c = 1; c <= 12; ++c) {
    if (c == 11) {
      ExecSql(db, "INSERT INTO cats VALUES (11, NULL);");
    } else {
      ExecSql(db, "INSERT INTO cats VALUES (" + std::to_string(c) + ", 'cat_" + std::to_string(c) +
                      "');");
    }
  }
  // Insert 1,200 rows: cid in 1..10 (11 & 12 intentionally unmatched in items for INNER vs LEFT),
  // val = i * 0.25 (mixes exact integers 1.0, 2.0 stored as int serial types with 0.25, 0.5, 0.75).
  for (int i = 1; i <= 1200; ++i) {
    const int cid = ((i - 1) % 10) + 1;
    const int k = (i * 37) % 1000;
    const std::string tag = "tag_" + std::to_string(i % 200);
    const std::string val_str =
        (i % 4 == 0) ? std::to_string(i / 4) + ".0" : std::to_string(static_cast<double>(i) * 0.25);
    ExecSql(db, "INSERT INTO items VALUES (" + std::to_string(i) + ", " + std::to_string(cid) +
                    ", " + std::to_string(k) + ", '" + tag + "', " + val_str + ");");
  }
  ExecSql(db, "COMMIT;");

  // 2. PeekTablePointLookup & PeekIndexPointLookup with REAL column affinity + multi-row + early
  // reset.
  {
    auto prep = db.Prepare(Utf8View{"SELECT id, val FROM items WHERE id = ?1;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    // Row 4 has val = 1.0 (stored as int serial type 9; real_affinity MUST return
    // SqlValueType::Real).
    ASSERT_TRUE(st.Bind(1U, SqlValue::Integer(4)).has_value());
    ASSERT_EQ(*st.Step(), WriteStep::Row);
    EXPECT_EQ(st.row()[0].type(), SqlValueType::Integer);
    EXPECT_EQ(*st.row()[0].integer_value(), 4);
    EXPECT_EQ(st.row()[1].type(), SqlValueType::Real);
    EXPECT_DOUBLE_EQ(*st.row()[1].real_value(), 1.0);
    ASSERT_EQ(*st.Step(), WriteStep::Done);
    ASSERT_TRUE(st.Reset().has_value());
    // Missing rowid & NULL parameter.
    ASSERT_TRUE(st.Bind(1U, SqlValue::Integer(999999)).has_value());
    ASSERT_EQ(*st.Step(), WriteStep::Done);
    ASSERT_TRUE(st.Reset().has_value());
    ASSERT_TRUE(st.Bind(1U, SqlValue{}).has_value());
    ASSERT_EQ(*st.Step(), WriteStep::Done);
    ASSERT_TRUE(st.Finalize().has_value());
  }
  {
    auto prep = db.Prepare(Utf8View{"SELECT id, val FROM items WHERE tag = ?1;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    // Each tag appears 6 times (FoundMulti path); verify all 6 rows and real_affinity on val.
    ASSERT_TRUE(st.Bind(1U, SqlValue::Text("tag_4")).has_value());
    int rows = 0;
    while (*st.Step() == WriteStep::Row) {
      EXPECT_EQ(st.row()[1].type(), SqlValueType::Real);
      ++rows;
    }
    EXPECT_EQ(rows, 6);
    ASSERT_TRUE(st.Reset().has_value());
    // Early reset after reading only 1 of 6 rows, then re-query another key cleanly.
    ASSERT_TRUE(st.Bind(1U, SqlValue::Text("tag_1")).has_value());
    ASSERT_EQ(*st.Step(), WriteStep::Row);
    ASSERT_TRUE(st.Reset().has_value());
    ASSERT_TRUE(st.Bind(1U, SqlValue::Text("tag_missing")).has_value());
    ASSERT_EQ(*st.Step(), WriteStep::Done);
    ASSERT_TRUE(st.Finalize().has_value());
  }

  // 3. PeekCompositeIndexRangeAgg: covering multi-agg (const & param k0) + non-covering + empty.
  EXPECT_EQ(query_text("SELECT count(*), sum(k), min(k), max(k) FROM items "
                       "WHERE cid = 3 AND k BETWEEN 100 AND 700;"),
            query_text("SELECT count(*), sum(k), min(k), max(k) FROM items "
                       "WHERE +cid = 3 AND +k BETWEEN 100 AND 700;"));
  EXPECT_EQ(query_text("SELECT count(*), sum(val) FROM items "
                       "WHERE cid = 3 AND k BETWEEN 100 AND 700;"),
            query_text("SELECT count(*), sum(val) FROM items "
                       "WHERE +cid = 3 AND +k BETWEEN 100 AND 700;"));
  EXPECT_EQ(
      query_text("SELECT count(*), sum(k) FROM items WHERE cid = 999 AND k BETWEEN 1 AND 50;"),
      (std::vector<std::string>{"0|NULL"}));
  EXPECT_EQ(
      query_text("SELECT count(*), sum(k) FROM items WHERE cid = 3 AND k BETWEEN 700 AND 100;"),
      (std::vector<std::string>{"0|NULL"}));

  // 4. PeekOrderedIndexGroupBy (covering TEXT + non-covering INT + NULL group + HAVING exclusion).
  EXPECT_EQ(query_text("SELECT tag, count(*) FROM items GROUP BY tag;"),
            query_text("SELECT tag, count(*) FROM items GROUP BY +tag ORDER BY tag;"));
  EXPECT_EQ(query_text("SELECT cid, count(*), sum(val), min(val), max(val) "
                       "FROM items GROUP BY cid ORDER BY cid;"),
            query_text("SELECT cid, count(*), sum(val), min(val), max(val) "
                       "FROM items GROUP BY +cid ORDER BY cid;"));
  EXPECT_EQ(query_text("SELECT tag, count(*) FROM items GROUP BY tag HAVING count(*) > 6;"),
            (std::vector<std::string>{}));

  // 5. PeekIndexNestedLoopJoinGroupBy: INNER JOIN (excludes unmatched cats 11,12), DESC, LEFT JOIN.
  const auto join_fast = query_text(
      "SELECT c.cname, count(*), sum(i.val) FROM items i JOIN cats c ON i.cid = c.cid "
      "GROUP BY c.cid;");
  const auto join_ref = query_text(
      "SELECT c.cname, count(*), sum(i.val) FROM items i JOIN cats c ON +i.cid = c.cid "
      "GROUP BY c.cid ORDER BY c.cid;");
  EXPECT_EQ(join_fast, join_ref);
  EXPECT_EQ(join_fast.size(), 10U);
  EXPECT_EQ(
      query_text("SELECT c.cname, count(*), sum(i.val) FROM items i JOIN cats c ON i.cid = c.cid "
                 "GROUP BY c.cid ORDER BY c.cid DESC;"),
      query_text("SELECT c.cname, count(*), sum(i.val) FROM items i JOIN cats c ON +i.cid = c.cid "
                 "GROUP BY c.cid ORDER BY c.cid DESC;"));
  // LEFT JOIN must NOT be captured by the INNER JOIN kernel: cats 11 & 12 must appear!
  const auto left_join = query_text(
      "SELECT c.cid, c.cname, count(i.id), sum(i.val) FROM cats c LEFT JOIN items i "
      "ON i.cid = c.cid GROUP BY c.cid ORDER BY c.cid;");
  ASSERT_EQ(left_join.size(), 12U);
  EXPECT_EQ(left_join[10], "11|NULL|0|NULL");
  EXPECT_EQ(left_join[11], "12|cat_12|0|NULL");

  // 6. ScanTopNReject with multi-key REAL ties & monotonic adaptive streak.
  ExecSql(db,
          "CREATE TABLE tied_real(id INTEGER PRIMARY KEY, val REAL);"
          "BEGIN;");
  for (int i = 1; i <= 200; ++i) {
    // Deliberate exact ties: groups of 4 rows share the same val.
    const double v = static_cast<double>((i - 1) / 4) * 0.5;
    ExecSql(db,
            "INSERT INTO tied_real VALUES (" + std::to_string(i) + ", " + std::to_string(v) + ");");
  }
  ExecSql(db, "COMMIT;");
  EXPECT_EQ(query_text("SELECT id, val FROM tied_real ORDER BY val DESC, id ASC LIMIT 6;"),
            (std::vector<std::string>{
                "197|24.5",
                "198|24.5",
                "199|24.5",
                "200|24.5",
                "193|24",
                "194|24",
            }));
  EXPECT_EQ(query_text("SELECT id, val FROM tied_real ORDER BY val ASC, id DESC LIMIT 6;"),
            (std::vector<std::string>{
                "4|0",
                "3|0",
                "2|0",
                "1|0",
                "8|0.5",
                "7|0.5",
            }));

  // 7. Bulk mixed INT+REAL CREATE INDEX (ASC, DESC, UNIQUE, freelist reuse after DROP INDEX).
  ExecSql(db, "CREATE INDEX idx_val_asc ON items(val);");
  EXPECT_EQ(query_text("PRAGMA integrity_check;"), (std::vector<std::string>{"ok"}));
  ExecSql(db, "DROP INDEX idx_val_asc;");
  const std::int64_t free_after_drop = QueryIntCol(db, "PRAGMA freelist_count;").front();
  EXPECT_GT(free_after_drop, 0);
  // Re-creating a DESC index reuses freelist pages via BulkPageAllocator!
  ExecSql(db, "CREATE INDEX idx_val_desc ON items(val DESC);");
  EXPECT_EQ(query_text("PRAGMA integrity_check;"), (std::vector<std::string>{"ok"}));
  EXPECT_LT(QueryIntCol(db, "PRAGMA freelist_count;").front(), free_after_drop);
  EXPECT_EQ(query_text("SELECT id, val FROM items WHERE val = 1.0;"),
            (std::vector<std::string>{"4|1"}));
  EXPECT_EQ(query_text("SELECT id, val FROM items WHERE val = 1.25;"),
            (std::vector<std::string>{"5|1.25"}));
  // UNIQUE constraint across integer 1 and real 1.0 must reject cleanly.
  ExecSql(db,
          "CREATE TABLE u_mix(id INTEGER PRIMARY KEY, v ANY);"
          "INSERT INTO u_mix VALUES (1, 1), (2, 1.0), (3, 2.5);");
  {
    auto prep = db.Prepare(Utf8View{"CREATE UNIQUE INDEX idx_u_mix ON u_mix(v);"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    auto step = prep->statement->Step();
    EXPECT_FALSE(step.has_value());
    EXPECT_EQ(step.error().code(), ErrorCode::Constraint);
    [[maybe_unused]] const Status fin = prep->statement->Finalize();
  }
  EXPECT_EQ(query_text("PRAGMA integrity_check;"), (std::vector<std::string>{"ok"}));

  // 8. FastTablePointUpdate with ?param, constant, width-change fallback, NULL, and rollback.
  ExecSql(db,
          "CREATE TABLE upd_t(id INTEGER PRIMARY KEY, a INT, b TEXT);"
          "INSERT INTO upd_t VALUES (1, 10, 'x'), (2, 20, 'y'), (3, 30, 'z');");
  {
    ExecSql(db, "BEGIN;");
    auto prep = db.Prepare(Utf8View{"UPDATE upd_t SET a = ?1 WHERE id = ?2;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    // Same-width in-place update (10 -> 42).
    ASSERT_TRUE(st.Bind(1U, SqlValue::Integer(42)).has_value());
    ASSERT_TRUE(st.Bind(2U, SqlValue::Integer(1)).has_value());
    ASSERT_EQ(*st.Step(), WriteStep::Done);
    EXPECT_EQ(db.changes(), 1U);
    ASSERT_TRUE(st.Reset().has_value());
    // Width-changing integer (20 -> 1000000) falls back cleanly.
    ASSERT_TRUE(st.Bind(1U, SqlValue::Integer(1000000)).has_value());
    ASSERT_TRUE(st.Bind(2U, SqlValue::Integer(2)).has_value());
    ASSERT_EQ(*st.Step(), WriteStep::Done);
    EXPECT_EQ(db.changes(), 1U);
    ASSERT_TRUE(st.Reset().has_value());
    // NULL value falls back cleanly.
    ASSERT_TRUE(st.Bind(1U, SqlValue{}).has_value());
    ASSERT_TRUE(st.Bind(2U, SqlValue::Integer(3)).has_value());
    ASSERT_EQ(*st.Step(), WriteStep::Done);
    EXPECT_EQ(db.changes(), 1U);
    ASSERT_TRUE(st.Reset().has_value());
    // Missing rowid -> 0 changes.
    ASSERT_TRUE(st.Bind(1U, SqlValue::Integer(99)).has_value());
    ASSERT_TRUE(st.Bind(2U, SqlValue::Integer(999)).has_value());
    ASSERT_EQ(*st.Step(), WriteStep::Done);
    EXPECT_EQ(db.changes(), 0U);
    ASSERT_TRUE(st.Finalize().has_value());
    ExecSql(db, "COMMIT;");
  }
  EXPECT_EQ(query_text("SELECT id, a, b FROM upd_t ORDER BY id;"),
            (std::vector<std::string>{"1|42|x", "2|1000000|y", "3|NULL|z"}));
  // Constant assignment `SET a = 77 WHERE id = ?1` + transaction rollback.
  ExecSql(db, "BEGIN;");
  {
    auto prep = db.Prepare(Utf8View{"UPDATE upd_t SET a = 77 WHERE id = ?1;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    ASSERT_TRUE(prep->statement->Bind(1U, SqlValue::Integer(1)).has_value());
    ASSERT_EQ(*prep->statement->Step(), WriteStep::Done);
    ASSERT_TRUE(prep->statement->Finalize().has_value());
  }
  EXPECT_EQ(query_text("SELECT a FROM upd_t WHERE id = 1;"), (std::vector<std::string>{"77"}));
  ExecSql(db, "ROLLBACK;");
  EXPECT_EQ(query_text("SELECT a FROM upd_t WHERE id = 1;"), (std::vector<std::string>{"42"}));
  EXPECT_EQ(query_text("PRAGMA integrity_check;"), (std::vector<std::string>{"ok"}));

  // 9. Kahan-Babushka-Neumaier compensated summation & >2^53 int64 precision across composite,
  // ordered group-by, and join group-by kernels.
  ExecSql(db,
          "CREATE TABLE kbn_c(cid INTEGER PRIMARY KEY, cname TEXT);"
          "INSERT INTO kbn_c VALUES (1, 'cancel'), (2, 'big_int');"
          "CREATE TABLE kbn_i(id INTEGER PRIMARY KEY, cid INT, k INT, v REAL, bi INT);"
          "CREATE INDEX idx_kbn_cid_k ON kbn_i(cid, k);"
          "INSERT INTO kbn_i VALUES "
          "  (1, 1, 10, 1.0, 9007199254740993),"
          "  (2, 1, 20, 1e100, 1),"
          "  (3, 1, 30, 1.0, 1),"
          "  (4, 1, 40, -1e100, 1),"
          "  (5, 2, 10, 1.0, 9007199254740993),"
          "  (6, 2, 20, 1e100, 1),"
          "  (7, 2, 30, 1.0, 1),"
          "  (8, 2, 40, -1e100, 1);");
  EXPECT_EQ(query_text("SELECT sum(v), total(v), avg(v), total(bi), avg(bi) "
                       "FROM kbn_i WHERE cid = 1 AND k BETWEEN 10 AND 40;"),
            query_text("SELECT sum(v), total(v), avg(v), total(bi), avg(bi) "
                       "FROM kbn_i WHERE +cid = 1 AND +k BETWEEN 10 AND 40;"));
  EXPECT_EQ(query_text("SELECT cid, sum(v), total(v), avg(v), total(bi), avg(bi) "
                       "FROM kbn_i GROUP BY cid ORDER BY cid;"),
            query_text("SELECT cid, sum(v), total(v), avg(v), total(bi), avg(bi) "
                       "FROM kbn_i GROUP BY +cid ORDER BY cid;"));
  EXPECT_EQ(
      query_text("SELECT c.cname, sum(i.v), total(i.v), avg(i.v) "
                 "FROM kbn_i i JOIN kbn_c c ON i.cid = c.cid GROUP BY c.cid;"),
      query_text("SELECT c.cname, sum(i.v), total(i.v), avg(i.v) "
                 "FROM kbn_i i JOIN kbn_c c ON +i.cid = c.cid GROUP BY c.cid ORDER BY c.cid;"));

  // 10. Multi-row index lookup under tiny cache_size (regression: no PageCache eviction UAF).
  ExecSql(db, "PRAGMA cache_size = 2;");
  {
    auto prep = db.Prepare(Utf8View{"SELECT id, val FROM items WHERE tag = ?1;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    for (int t = 0; t < 20; ++t) {
      ASSERT_TRUE(st.Bind(1U, SqlValue::Text("tag_" + std::to_string(t))).has_value());
      int count = 0;
      while (*st.Step() == WriteStep::Row) {
        EXPECT_EQ(st.row()[1].type(), SqlValueType::Real);
        ++count;
      }
      EXPECT_EQ(count, 6);
      ASSERT_TRUE(st.Reset().has_value());
    }
    ASSERT_TRUE(st.Finalize().has_value());
  }
}

TEST(OptimizerC2ExecutionTest, StreamingIndexInScanWithRangeBoundsInCompoundAndDistinct) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE tab2("
          "  pk INTEGER PRIMARY KEY, col0 INTEGER, col1 FLOAT, col2 TEXT, "
          "  col3 INTEGER, col4 FLOAT, col5 TEXT);"
          "CREATE UNIQUE INDEX idx_tab2_desc ON tab2 (col3 DESC, col4 DESC);"
          "INSERT INTO tab2 VALUES "
          "  (1, 10, 1.0, 'a', 0, 10.0, 'x'),"
          "  (2, 20, 2.0, 'b', 47, 50.0, 'y'),"
          "  (3, 30, 3.0, 'c', 74, 60.0, 'z'),"
          "  (4, 40, 5.0, 'd', 0, 20.0, 'w'),"
          "  (5, 50, 1.5, 'e', 99, NULL, 'v'),"
          "  (6, 60, 2.5, 'f', NULL, 15.0, 'u');");

  // Regression for official sqllogictest index/view/10/slt_good_1.test:23531 & 23541:
  // streaming index IN-scan with NULL-rejecting range start keys must reset in_relation
  // to Writing state before jumping to unpositioned_completion.
  const auto check_matches_scan = [&](std::string_view indexed_sql, std::string_view scan_sql) {
    EXPECT_EQ(QueryIntCol(db, indexed_sql), QueryIntCol(db, scan_sql)) << indexed_sql;
  };

  check_matches_scan(
      "SELECT pk FROM tab2 "
      "WHERE col3 IN (99,74,47,0,63) AND col3 < 45 AND (col4 <= 51.87) AND col1 < 4.42 "
      "UNION ALL "
      "SELECT pk FROM tab2 "
      "WHERE NOT (col3 IN (99,74,47,0,63) AND col3 < 45 AND (col4 <= 51.87) AND col1 < 4.42) "
      "ORDER BY pk;",
      "SELECT pk FROM tab2 "
      "WHERE +col3 IN (99,74,47,0,63) AND +col3 < 45 AND (+col4 <= 51.87) AND +col1 < 4.42 "
      "UNION ALL "
      "SELECT pk FROM tab2 "
      "WHERE NOT (+col3 IN (99,74,47,0,63) AND +col3 < 45 AND (+col4 <= 51.87) AND +col1 < 4.42) "
      "ORDER BY pk;");

  check_matches_scan(
      "SELECT pk FROM tab2 "
      "WHERE col3 IN (99,74,47,0,63) AND col3 < 45 AND (col4 <= 51.87) AND col1 < 4.42 "
      "UNION "
      "SELECT pk FROM tab2 "
      "WHERE NOT (col3 IN (99,74,47,0,63) AND col3 < 45 AND (col4 <= 51.87) AND col1 < 4.42) "
      "ORDER BY pk;",
      "SELECT pk FROM tab2 "
      "WHERE +col3 IN (99,74,47,0,63) AND +col3 < 45 AND (+col4 <= 51.87) AND +col1 < 4.42 "
      "UNION "
      "SELECT pk FROM tab2 "
      "WHERE NOT (+col3 IN (99,74,47,0,63) AND +col3 < 45 AND (+col4 <= 51.87) AND +col1 < 4.42) "
      "ORDER BY pk;");

  // Verify the optimizer actually selects idx_tab2_desc (preventing silent full-scan fallback).
  {
    auto eqp = db.Prepare(
        Utf8View{"EXPLAIN QUERY PLAN "
                 "SELECT pk FROM tab2 "
                 "WHERE col3 IN (99,74,47,0,63) AND col3 < 45 AND (col4 <= 51.87) AND col1 < 4.42 "
                 "UNION ALL "
                 "SELECT pk FROM tab2 "
                 "WHERE NOT (col3 IN (99,74,47,0,63) AND col3 < 45 AND (col4 <= 51.87) AND "
                 "col1 < 4.42);"});
    if (!eqp.has_value() || !eqp->statement.has_value()) {
      FAIL() << "failed to prepare EXPLAIN QUERY PLAN";
      return;
    }
    WriteStatement& eqp_stmt = *eqp->statement;
    bool saw_idx_tab2_desc = false;
    while (true) {
      const auto step = eqp_stmt.Step();
      ASSERT_TRUE(step.has_value());
      if (*step != WriteStep::Row) {
        break;
      }
      const auto detail = eqp_stmt.row()[3].text_value();
      if (detail.has_value() && detail->bytes().find("idx_tab2_desc") != std::string_view::npos) {
        saw_idx_tab2_desc = true;
      }
    }
    ASSERT_TRUE(eqp_stmt.Finalize().has_value());
    EXPECT_TRUE(saw_idx_tab2_desc);
  }

  // NULL start key, genuinely empty 2-element IN relation (single-element IN(NULL) folds to =NULL),
  // DISTINCT, global aggregate, and LIMIT early-exit (positioned_completion / limit_completion).
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT pk FROM tab2 WHERE col3 IN (0,47) AND col4 <= NULL "
                        "UNION ALL SELECT 99;"),
            (std::vector<std::int64_t>{99}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT pk FROM tab2 WHERE col3 IN (NULL, NULL) AND col4 <= 51.87 "
                        "UNION ALL SELECT 99;"),
            (std::vector<std::int64_t>{99}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT DISTINCT pk FROM tab2 "
                        "WHERE col3 IN (99,74,47,0,63) AND col4 <= 51.87 LIMIT 1;")
                .size(),
            1U);
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT pk FROM tab2 "
                        "WHERE col3 IN (99,74,47,0,63) AND col4 <= 51.87 "
                        "UNION ALL SELECT 99 LIMIT 1;")
                .size(),
            1U);
  check_matches_scan(
      "SELECT DISTINCT pk FROM tab2 WHERE col3 IN (99,74,47,0,63) AND col4 <= 51.87 "
      "ORDER BY pk;",
      "SELECT DISTINCT pk FROM tab2 WHERE +col3 IN (99,74,47,0,63) AND +col4 <= "
      "51.87 ORDER BY pk;");
  check_matches_scan("SELECT COUNT(*) FROM tab2 WHERE col3 IN (99,74,47,0,63) AND col4 <= 51.87;",
                     "SELECT COUNT(*) FROM tab2 WHERE +col3 IN (99,74,47,0,63) AND +col4 <= "
                     "51.87;");

  // Also cover ASC composite index with both start & end range bounds (including NULL end bound).
  ExecSql(db,
          "DROP INDEX idx_tab2_desc;"
          "CREATE INDEX idx_tab2_asc ON tab2 (col3 ASC, col4 ASC);");
  check_matches_scan(
      "SELECT pk FROM tab2 WHERE col3 IN (0,47,74) AND col4 >= 10.0 AND col4 <= 50.0 "
      "UNION ALL SELECT 99 ORDER BY 1;",
      "SELECT pk FROM tab2 WHERE +col3 IN (0,47,74) AND +col4 >= 10.0 AND +col4 <= 50.0 "
      "UNION ALL SELECT 99 ORDER BY 1;");
  EXPECT_EQ(
      QueryIntCol(db,
                  "SELECT pk FROM tab2 WHERE col3 IN (0,47,74) AND col4 >= 10.0 AND col4 <= NULL "
                  "UNION ALL SELECT 99;"),
      (std::vector<std::int64_t>{99}));
}

TEST(OptimizerC2ExecutionTest, VmHotExpressionDispatchSemantics) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE expr_t("
          "  id INTEGER PRIMARY KEY, i1 INTEGER, i2 INTEGER, r1 REAL, r2 REAL, "
          "  t1 TEXT, t2 TEXT, num_col NUMERIC);"
          "INSERT INTO expr_t VALUES "
          "  (1, 9223372036854775807, 1, 1.5, 2.5, 'abc', 'abd', '010'),"
          "  (2, -9223372036854775808, -1, 1e308, 0.0, 'ABC', 'abc', '10'),"
          "  (3, 9007199254740993, 0, 9007199254740992.0, -0.0, 'same', 'same', '20'),"
          "  (4, NULL, 7, NULL, 3.0, NULL, 'z', NULL);");

  const auto query_text = [&](std::string_view sql) -> std::vector<std::string> {
    std::vector<std::string> rows;
    auto prep = db.Prepare(Utf8View{sql});
    EXPECT_TRUE(prep.has_value() && prep->statement.has_value()) << sql;
    if (!prep.has_value() || !prep->statement.has_value()) {
      return rows;
    }
    WriteStatement& st = *prep->statement;
    while (true) {
      auto step = st.Step();
      EXPECT_TRUE(step.has_value()) << sql;
      if (!step.has_value() || *step != WriteStep::Row) {
        break;
      }
      std::string line;
      for (std::size_t c = 0; c < st.row().size(); ++c) {
        if (c > 0) {
          line += "|";
        }
        const SqlValue& v = st.row()[c];
        switch (v.type()) {
          case SqlValueType::Null:
            line += "NULL";
            break;
          case SqlValueType::Integer:
            line += "I:" + std::to_string(*v.integer_value());
            break;
          case SqlValueType::Real: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "R:%.12g", *v.real_value());
            line += buf;
            break;
          }
          case SqlValueType::Text:
            line += "T:" + std::string(v.text_value()->bytes());
            break;
          case SqlValueType::Blob:
            line += "B";
            break;
        }
      }
      rows.push_back(std::move(line));
    }
    EXPECT_TRUE(st.Finalize().has_value());
    return rows;
  };

  // Integer overflow (+, -, *, /, %), div-by-zero, and unary negation of INT64_MIN.
  EXPECT_EQ(query_text("SELECT id, typeof(i1 + i2), typeof(i1 - (-i2)), typeof(i1 * 2), "
                       "typeof(i1 * i2), typeof(i1 / i2), i1 % i2, typeof(-i1) "
                       "FROM expr_t ORDER BY id;"),
            (std::vector<std::string>{
                "I:1|T:real|T:real|T:real|T:integer|T:integer|I:0|T:integer",
                "I:2|T:real|T:real|T:real|T:real|T:real|I:0|T:real",
                "I:3|T:integer|T:integer|T:integer|T:integer|T:null|NULL|T:integer",
                "I:4|T:null|T:null|T:null|T:null|T:null|NULL|T:null",
            }));

  // Real arithmetic, +0.0/-0.0 division -> NULL, Inf - Inf (NaN) -> NULL, mixed Int/Real,
  // and repeated ReadField + RealAffinity within the same row (verifying fast_row_epoch_).
  EXPECT_EQ(query_text("SELECT id, (r1 + r2) * (r1 - r2), r1 / r2, (r1 * r1) - (r1 * r1), "
                       "typeof(r1 + i2) FROM expr_t ORDER BY id;"),
            (std::vector<std::string>{
                "I:1|R:-4|R:0.6|R:0|T:real",
                "I:2|R:inf|NULL|NULL|T:real",
                "I:3|R:8.11296384146e+31|NULL|R:0|T:real",
                "I:4|NULL|NULL|NULL|T:null",
            }));

  // 64-bit integer vs 53-bit double exact comparison, NULL IS/IS NOT/=, and Text BINARY (incl.
  // unsigned bytes >= 0x80 and embedded NUL) vs NOCASE vs TEXT/NUMERIC affinity comparisons.
  EXPECT_EQ(query_text("SELECT id, i1 > r1, r1 < i1, i1 IS NULL, i1 IS NOT NULL, i1 = NULL, "
                       "t1 < t2, t1 = t2 COLLATE NOCASE, num_col = '10' FROM expr_t ORDER BY id;"),
            (std::vector<std::string>{
                "I:1|I:1|I:1|I:0|I:1|NULL|I:1|I:0|I:1",
                "I:2|I:0|I:0|I:0|I:1|NULL|I:1|I:1|I:1",
                "I:3|I:1|I:1|I:0|I:1|NULL|I:0|I:1|I:0",
                "I:4|NULL|NULL|I:1|I:0|NULL|NULL|NULL|NULL",
            }));
  ExecSql(db,
          "CREATE TABLE txt_cmp(id INTEGER PRIMARY KEY, t TEXT, a BLOB);"
          "INSERT INTO txt_cmp VALUES "
          "  (1, '10', '010'),"
          "  (2, char(127), char(128)),"
          "  (3, 'a' || char(0) || 'b', 'a' || char(0) || 'c');");
  EXPECT_EQ(query_text("SELECT id, t = 10, t < a, t = a COLLATE BINARY FROM txt_cmp ORDER BY id;"),
            (std::vector<std::string>{
                "I:1|I:1|I:0|I:0",
                "I:2|I:0|I:1|I:0",
                "I:3|I:0|I:1|I:0",
            }));

  // Unary BitwiseNot / LogicalNot and LogicalAnd / LogicalOr 3-valued truth semantics.
  EXPECT_EQ(query_text("SELECT id, ~i2, NOT i2, NOT r2, (i2 AND NULL), (i2 OR NULL), "
                       "(r2 AND i2), (r2 OR i2) FROM expr_t ORDER BY id;"),
            (std::vector<std::string>{
                "I:1|I:-2|I:0|I:0|NULL|I:1|I:1|I:1",
                "I:2|I:0|I:0|I:1|NULL|I:1|I:0|I:1",
                "I:3|I:-1|I:1|I:1|I:0|NULL|I:0|I:0",
                "I:4|I:-8|I:0|I:0|NULL|I:1|I:1|I:1",
            }));
}

TEST(OptimizerC2ExecutionTest, VmScalarFastDispatchSemantics) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE sc_t("
          "  id INTEGER PRIMARY KEY, s TEXT, b BLOB, r REAL, i INTEGER);"
          "INSERT INTO sc_t VALUES "
          "  (1, 'cat_005', X'010203', 4.0, -42),"
          "  (2, 'αβγ_5', X'', 9.0, 0),"
          "  (3, 'ab' || char(0) || 'cd', X'0000', -1.0, 7),"
          "  (4, NULL, NULL, NULL, NULL);");

  const auto query_text = [&](std::string_view sql) -> std::vector<std::string> {
    std::vector<std::string> rows;
    auto prep = db.Prepare(Utf8View{sql});
    EXPECT_TRUE(prep.has_value() && prep->statement.has_value()) << sql;
    if (!prep.has_value() || !prep->statement.has_value()) {
      return rows;
    }
    WriteStatement& st = *prep->statement;
    while (true) {
      auto step = st.Step();
      EXPECT_TRUE(step.has_value()) << sql;
      if (!step.has_value() || *step != WriteStep::Row) {
        break;
      }
      std::string line;
      for (std::size_t c = 0; c < st.row().size(); ++c) {
        if (c > 0) {
          line += "|";
        }
        const SqlValue& v = st.row()[c];
        switch (v.type()) {
          case SqlValueType::Null:
            line += "NULL";
            break;
          case SqlValueType::Integer:
            line += "I:" + std::to_string(*v.integer_value());
            break;
          case SqlValueType::Real: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "R:%.12g", *v.real_value());
            line += buf;
            break;
          }
          case SqlValueType::Text:
            line += "T:" + std::string(v.text_value()->bytes());
            break;
          case SqlValueType::Blob:
            line += "B";
            break;
        }
      }
      rows.push_back(std::move(line));
    }
    EXPECT_TRUE(st.Finalize().has_value());
    return rows;
  };

  // CallColumnScalar (length, octet_length, typeof) with UTF-8, embedded NUL, BLOB, NULL, REAL.
  EXPECT_EQ(query_text("SELECT id, length(s), octet_length(s), length(b), typeof(r), typeof(s) "
                       "FROM sc_t ORDER BY id;"),
            (std::vector<std::string>{
                "I:1|I:7|I:7|I:3|T:real|T:text",
                "I:2|I:5|I:8|I:0|T:real|T:text",
                "I:3|I:2|I:5|I:2|T:real|T:text",
                "I:4|NULL|NULL|NULL|T:null|T:null",
            }));

  // CallScalar (substr 2-arg/3-arg, positive & negative, UTF-8, NUL, instr, abs, sqrt, round,
  // trim, hex) across multi-row scan.
  EXPECT_EQ(query_text("SELECT id, substr(s, 1, 3), substr(s, 2), substr(s, -2, 2), "
                       "instr(s, '5'), instr(s, ''), abs(i), sqrt(r), round(r / 3.0, 2) "
                       "FROM sc_t ORDER BY id;"),
            (std::vector<std::string>{
                "I:1|T:cat|T:at_005|T:05|I:7|I:1|I:42|R:2|R:1.33",
                "I:2|T:αβγ|T:βγ_5|T:_5|I:5|I:1|I:0|R:3|R:3",
                "I:3|T:ab|T:b|T:ab|I:0|I:1|I:7|NULL|R:-0.33",
                "I:4|NULL|NULL|NULL|NULL|NULL|NULL|NULL|NULL",
            }));

  // abs(INT64_MIN) must still raise integer overflow error.
  {
    auto prep = db.Prepare(Utf8View{"SELECT abs(-9223372036854775808);"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    auto step = prep->statement->Step();
    EXPECT_FALSE(step.has_value());
    [[maybe_unused]] const Status fin = prep->statement->Finalize();
  }

  // Zero-copy trim & hex on Text/Blob/Integer.
  EXPECT_EQ(query_text("SELECT trim('  αβ  '), trim('xxcatxx', 'x'), hex('AB'), hex(b) "
                       "FROM sc_t WHERE id = 1;"),
            (std::vector<std::string>{"T:αβ|T:cat|T:4142|T:010203"}));

  // Sign-bit preservation for abs(-0.0) and sqrt(-0.0) (verified via atan2; use -1.0 * 0.0 since
  // SQLite record storage normalizes stored 0.0 to integer serial type 8), integer sqrt, +Inf,
  // ALTER TABLE ADD COLUMN DEFAULT (FastRecordScalarKind::Missing), LEFT JOIN NULL row, and
  // substr/instr embedded NUL & INT64_MAX bounds.
  ExecSql(db,
          "ALTER TABLE sc_t ADD COLUMN extra TEXT DEFAULT 'defval';"
          "CREATE TABLE neg_zero(id INTEGER PRIMARY KEY, r REAL, i INTEGER);"
          "INSERT INTO neg_zero VALUES (1, 0.0, 9), (2, 1e308 * 1e308, -4);");
  EXPECT_EQ(query_text("SELECT id, atan2(abs(-1.0 * r), -1.0) < 0, "
                       "atan2(sqrt(-1.0 * r), -1.0) < 0, sqrt(i), sqrt(r) "
                       "FROM neg_zero ORDER BY id;"),
            (std::vector<std::string>{
                "I:1|I:1|I:1|R:3|R:0",
                "I:2|I:0|NULL|NULL|R:inf",
            }));
  EXPECT_EQ(query_text("SELECT id, length(extra), octet_length(extra), typeof(extra) "
                       "FROM sc_t WHERE id = 1;"),
            (std::vector<std::string>{"I:1|I:6|I:6|T:text"}));
  EXPECT_EQ(query_text("SELECT a.id, length(b.s), typeof(b.s) "
                       "FROM neg_zero a LEFT JOIN sc_t b ON b.id = a.id + 99 ORDER BY a.id;"),
            (std::vector<std::string>{"I:1|NULL|T:null", "I:2|NULL|T:null"}));
  EXPECT_EQ(query_text("SELECT substr(s, 9223372036854775807, 5), substr(s, 1, 0), "
                       "substr(s, 1, 9223372036854775807), instr(s, 'cd'), instr(s, char(0)) "
                       "FROM sc_t WHERE id = 3;"),
            (std::vector<std::string>{"T:|T:|T:ab|I:4|I:3"}));
}

TEST(OptimizerC2ExecutionTest, VmFastOpLicmCseAndFallbackSemantics) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE fo_t(id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, r REAL, t TEXT);"
          "INSERT INTO fo_t VALUES "
          "  (1, 10, 3, 2.5, 'Alpha'),"
          "  (2, 20, 4, 5, '42'),"
          "  (3, 30, 0, '7.5', 'alpha'),"
          "  (4, NULL, 5, NULL, NULL);");

  const auto query_text = [&](std::string_view sql) -> std::vector<std::string> {
    std::vector<std::string> rows;
    auto prep = db.Prepare(Utf8View{sql});
    EXPECT_TRUE(prep.has_value() && prep->statement.has_value()) << sql;
    if (!prep.has_value() || !prep->statement.has_value()) {
      return rows;
    }
    WriteStatement& st = *prep->statement;
    // Execute twice across Reset() to verify hoisted constants survive statement reuse.
    for (int run = 0; run < 2; ++run) {
      std::vector<std::string> cur;
      while (true) {
        auto step = st.Step();
        EXPECT_TRUE(step.has_value()) << sql;
        if (!step.has_value() || *step != WriteStep::Row) {
          break;
        }
        std::string line;
        for (std::size_t c = 0; c < st.row().size(); ++c) {
          if (c > 0) {
            line += "|";
          }
          const SqlValue& v = st.row()[c];
          switch (v.type()) {
            case SqlValueType::Null:
              line += "NULL";
              break;
            case SqlValueType::Integer:
              line += "I:" + std::to_string(*v.integer_value());
              break;
            case SqlValueType::Real: {
              char buf[64];
              std::snprintf(buf, sizeof(buf), "R:%.12g", *v.real_value());
              line += buf;
              break;
            }
            case SqlValueType::Text:
              line += "T:" + std::string(v.text_value()->bytes());
              break;
            case SqlValueType::Blob:
              line += "B";
              break;
          }
        }
        cur.push_back(std::move(line));
      }
      if (run == 0) {
        rows = std::move(cur);
      } else {
        EXPECT_EQ(cur, rows) << sql;
      }
      EXPECT_TRUE(st.Reset().has_value());
    }
    EXPECT_TRUE(st.Finalize().has_value());
    return rows;
  };

  // Repeated column reads (CSE) + fused ReadField+RealAffinity + hoisted constants + cold fallback
  // on aliased Text/NOCASE/arithmetic operands (e.g., r = '7.5' stored as TEXT in a REAL column,
  // t = '42' added arithmetically, t = 'ALPHA' COLLATE NOCASE).
  EXPECT_EQ(query_text("SELECT id, (a * 3 + a * 5 - a / 2) + (b * 2 + b), "
                       "(r + r) * (r - 1.0), (t + t), (t = 'ALPHA' COLLATE NOCASE), "
                       "(a + t) FROM fo_t ORDER BY id;"),
            (std::vector<std::string>{
                "I:1|I:84|R:7.5|I:0|I:1|I:10",
                "I:2|I:162|R:40|I:84|I:0|I:62",
                "I:3|I:225|R:97.5|I:0|I:1|I:30",
                "I:4|NULL|NULL|NULL|NULL|NULL",
            }));

  // Repeated REAL column read + RealAffinity + aggregate across scan loop.
  EXPECT_EQ(query_text("SELECT SUM((r * 2.0 + r) - (r / 2.0)) FROM fo_t WHERE r IS NOT NULL;"),
            (std::vector<std::string>{"R:37.5"}));

  // Verify ALTER TABLE ADD COLUMN DEFAULT (both REAL and INTEGER default on a REAL column)
  // works cleanly with CSE + fused ReadField+RealAffinity fallback.
  ExecSql(db,
          "ALTER TABLE fo_t ADD COLUMN d REAL DEFAULT 1.5;"
          "ALTER TABLE fo_t ADD COLUMN d2 REAL DEFAULT 2;");
  EXPECT_EQ(query_text("SELECT id, (d + d) * (d + 0.5), typeof(d2), d2 + d2 FROM fo_t WHERE id <= "
                       "2 ORDER BY id;"),
            (std::vector<std::string>{"I:1|R:6|T:real|R:4", "I:2|R:6|T:real|R:4"}));

  // Regression for switching from StepFast (with progress handler) to TryRunFastOps (handler
  // cleared mid-statement) with a branch-conditional hoisted constant.
  {
    auto noop_progress = [](void*) noexcept -> int { return 0; };
    db.SetProgressHandler(1U, noop_progress, nullptr);
    auto prep = db.Prepare(
        Utf8View{"SELECT id, CASE WHEN id = 2 THEN 999 ELSE a + a END FROM fo_t ORDER BY id;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    ASSERT_EQ(*st.Step(), WriteStep::Row);
    EXPECT_EQ(*st.row()[0].integer_value(), 1);
    EXPECT_EQ(*st.row()[1].integer_value(), 20);
    // Disable progress handler mid-stream so Step 2 transitions into TryRunFastOps.
    db.SetProgressHandler(0U, nullptr, nullptr);
    ASSERT_EQ(*st.Step(), WriteStep::Row);
    EXPECT_EQ(*st.row()[0].integer_value(), 2);
    ASSERT_TRUE(st.row()[1].integer_value().has_value());
    EXPECT_EQ(*st.row()[1].integer_value(), 999);
    ASSERT_TRUE(st.Finalize().has_value());
  }

  // Regression for interrupt_flag_ responsiveness on FallbackOrig backward edges (Previous).
  {
    auto prep = db.Prepare(Utf8View{"SELECT id, a + a FROM fo_t ORDER BY id DESC;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    ASSERT_EQ(*st.Step(), WriteStep::Row);
    EXPECT_EQ(*st.row()[0].integer_value(), 4);
    db.Interrupt();
    const auto interrupted = st.Step();
    ASSERT_FALSE(interrupted.has_value());
    EXPECT_EQ(interrupted.error().code(), ErrorCode::Interrupted);
    [[maybe_unused]] const Status fin = st.Finalize();
  }
}

TEST(OptimizerC2ExecutionTest, VmCompareJumpRealAggAndColumnCacheSemantics) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  // 1. Real KBN SUM/TOTAL/AVG fast path: int->real, real->int, real->text materialization, >2^53
  // KBN cancellation compensation, +Inf/-Inf/NaN, NULL, empty table, and integer overflow.
  // Use BLOB (NONE) affinity so '1.5' is stored verbatim as TEXT and forces fast_.approximate
  // materialization into NumericAggregateState.
  ExecSql(db,
          "CREATE TABLE agg_mix(id INTEGER PRIMARY KEY, v BLOB);"
          "INSERT INTO agg_mix VALUES "
          "  (1, 9007199254740992), (2, 1), (3, 0.5), (4, -9007199254740992), "
          "  (5, NULL), (6, '1.5');");
  auto query_one_row = [&](std::string_view sql) -> std::string {
    auto prep = db.Prepare(Utf8View{sql});
    EXPECT_TRUE(prep.has_value() && prep->statement.has_value()) << sql;
    if (!prep.has_value() || !prep->statement.has_value()) {
      return {};
    }
    WriteStatement& st = *prep->statement;
    auto step = st.Step();
    EXPECT_TRUE(step.has_value() && *step == WriteStep::Row) << sql;
    std::string line;
    for (std::size_t c = 0; c < st.row().size(); ++c) {
      if (c > 0) line += "|";
      const SqlValue& v = st.row()[c];
      switch (v.type()) {
        case SqlValueType::Null:
          line += "NULL";
          break;
        case SqlValueType::Integer:
          line += "I:" + std::to_string(*v.integer_value());
          break;
        case SqlValueType::Real: {
          char buf[64];
          std::snprintf(buf, sizeof(buf), "R:%.17g", *v.real_value());
          line += buf;
          break;
        }
        case SqlValueType::Text:
          line += "T:" + std::string(v.text_value()->bytes());
          break;
        case SqlValueType::Blob:
          line += "B";
          break;
      }
    }
    EXPECT_EQ(*st.Step(), WriteStep::Done);
    EXPECT_TRUE(st.Finalize().has_value());
    return line;
  };
  // Pure real + int->real + real->int without text fallback (ids 1..5): KBN preserves exact 1.5!
  EXPECT_EQ(query_one_row("SELECT SUM(v), TOTAL(v), AVG(v) FROM agg_mix WHERE id <= 5;"),
            "R:1.5|R:1.5|R:0.375");
  // Confirm id=6 is genuinely stored as TEXT, then verify materialization from fast_.approximate.
  EXPECT_EQ(query_one_row("SELECT typeof(v) FROM agg_mix WHERE id = 6;"), "T:text");
  EXPECT_EQ(query_one_row("SELECT SUM(v), TOTAL(v) FROM agg_mix;"), "R:3|R:3");
  // Empty set semantics.
  EXPECT_EQ(query_one_row("SELECT SUM(v), TOTAL(v), AVG(v) FROM agg_mix WHERE id < 0;"),
            "NULL|R:0|NULL");
  // +Inf / -Inf / (+Inf + -Inf -> NULL) on fast_.approximate path.
  ExecSql(db,
          "CREATE TABLE inf_t(id INTEGER PRIMARY KEY, v REAL);"
          "INSERT INTO inf_t VALUES (1, 1e308 * 1e308), (2, -1e308 * 1e308);");
  EXPECT_EQ(query_one_row("SELECT SUM(v) FROM inf_t WHERE id = 1;"), "R:inf");
  EXPECT_EQ(query_one_row("SELECT SUM(v), TOTAL(v) FROM inf_t;"), "NULL|NULL");
  // Integer SUM overflow must fail with integer overflow, while TOTAL/AVG succeed as REAL.
  ExecSql(db, "CREATE TABLE ovf(v INTEGER); INSERT INTO ovf VALUES (9223372036854775807), (1);");
  EXPECT_EQ(query_one_row("SELECT TOTAL(v + 0) > 9e18, AVG(v + 0) > 4e18 FROM ovf;"), "I:1|I:1");
  {
    auto prep = db.Prepare(Utf8View{"SELECT SUM(v + 0) FROM ovf;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    auto step = prep->statement->Step();
    EXPECT_FALSE(step.has_value());
    [[maybe_unused]] const Status fin = prep->statement->Finalize();
  }

  // 2. RecordColumnLayout > 16 columns (overflow_fields_ path) + <= 16 columns (inline_fields_).
  ExecSql(db,
          "CREATE TABLE wide20(id INTEGER PRIMARY KEY, "
          "  c1 INT, c2 INT, c3 INT, c4 INT, c5 INT, c6 INT, c7 INT, c8 INT, "
          "  c9 INT, c10 INT, c11 INT, c12 INT, c13 INT, c14 INT, c15 INT, "
          "  c16 INT, c17 INT, c18 INT, c19 INT, c20 INT);"
          "INSERT INTO wide20 VALUES "
          "  (1, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20),"
          "  (2, 2,4,6,8,10,12,14,16,18,20,22,24,26,28,30,32,34,36,38,40);");
  EXPECT_EQ(query_one_row("SELECT SUM(c1 + c10 + c17 + c20) FROM wide20;"), "I:144");

  // 3. Fused Compare+JumpIf (WHERE/AND/OR/CASE WHEN, IS/IS NOT NULL, NOCASE cold fallback,
  // 64-bit integer vs 53-bit double precision boundary).
  ExecSql(db,
          "CREATE TABLE cj(id INTEGER PRIMARY KEY, a INT, r REAL, t TEXT);"
          "INSERT INTO cj VALUES "
          "  (1, 9007199254740993, 9007199254740992.0, 'Alpha'),"
          "  (2, 10, 20.5, 'beta'),"
          "  (3, NULL, NULL, 'ALPHA');");
  EXPECT_EQ(
      QueryIntCol(db, "SELECT id FROM cj WHERE a > r OR t = 'alpha' COLLATE NOCASE ORDER BY id;"),
      (std::vector<std::int64_t>{1, 3}));
  EXPECT_EQ(
      QueryIntCol(db, "SELECT id FROM cj WHERE a IS NULL OR (a = 10 AND r > 20.0) ORDER BY id;"),
      (std::vector<std::int64_t>{2, 3}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT CASE WHEN a IS NULL THEN 100 WHEN a > r THEN 200 ELSE 300 END "
                        "FROM cj ORDER BY id;"),
            (std::vector<std::int64_t>{200, 300, 100}));
}

TEST(OptimizerC2ExecutionTest, VmLeafBatchMultiPageOverflowInterleavedAndIndex) {
  auto db_res = WriteSession::Open(":memory:");
  ASSERT_TRUE(db_res.has_value());
  WriteSession& db = *db_res;

  // 1. Multi-page table (>600 rows spanning multiple 4KB leaf pages) + interleaved 5KB overflow
  // cells to stress BtreeLeafBatch page crossing, overflow fallback, and CommitLeafIndex.
  ExecSql(db,
          "CREATE TABLE lb(id INTEGER PRIMARY KEY, a INT, b INT, pad TEXT);"
          "CREATE INDEX idx_lb_ab ON lb(a, b);");
  ExecSql(db, "BEGIN;");
  const std::string big_pad(5000U, 'Z');
  std::int64_t expected_expr_sum = 0;
  std::int64_t expected_idx_sum = 0;
  std::int64_t expected_len_sum = 0;
  {
    auto prep = db.Prepare(Utf8View{"INSERT INTO lb VALUES (?1, ?2, ?3, ?4);"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& ins = *prep->statement;
    for (int i = 1; i <= 700; ++i) {
      const std::int64_t a = i;
      const std::int64_t b = (i * 7) % 101;
      const bool overflow = (i % 97) == 0;
      const std::string pad = overflow ? big_pad : ("s" + std::to_string(i));
      ASSERT_TRUE(ins.BindInt64(1U, i).has_value());
      ASSERT_TRUE(ins.BindInt64(2U, a).has_value());
      ASSERT_TRUE(ins.BindInt64(3U, b).has_value());
      ASSERT_TRUE(ins.Bind(4U, SqlValue::Text(pad)).has_value());
      const auto st = ins.Step();
      ASSERT_TRUE(st.has_value() && *st == WriteStep::Done);
      ASSERT_TRUE(ins.Reset().has_value());
      expected_expr_sum += (a + b) * 3 - (a % 7);
      expected_idx_sum += (a * 2 + b) - (b % 5);
      expected_len_sum += static_cast<std::int64_t>(pad.size());
    }
    ASSERT_TRUE(ins.Finalize().has_value());
  }
  ExecSql(db, "COMMIT;");

  // Multi-page table leaf-batch expression scan crossing normal & overflow cells.
  EXPECT_EQ(QueryIntCol(db, "SELECT SUM((a + b) * 3 - (a % 7)) FROM lb;"),
            (std::vector<std::int64_t>{expected_expr_sum}));
  EXPECT_EQ(QueryIntCol(db, "SELECT SUM(LENGTH(pad)) FROM lb;"),
            (std::vector<std::int64_t>{expected_len_sum}));
  // Multi-page index leaf-batch scan with expression.
  EXPECT_EQ(QueryIntCol(db, "SELECT SUM((a * 2 + b) - (b % 5)) FROM lb WHERE a >= 1;"),
            (std::vector<std::int64_t>{expected_idx_sum}));

  // 2. Interleaved active statement mutation while outer scan is suspended on ResultRow:
  // Filter to (id % 5) = 0 so every Step() executes Next 5 times, activating BtreeLeafBatch with
  // active_batch.dirty == true at ResultRow; ActiveLeafBatchGuard must commit the exact
  // current_index before returning Row so ParkPosition() resumes without skipping/duplicating rows.
  {
    auto prep = db.Prepare(
        Utf8View{"SELECT id, a + b FROM lb WHERE id <= 300 AND (id % 5) = 0 ORDER BY id;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& scan = *prep->statement;
    std::int64_t seen = 0;
    std::int64_t last_id = 0;
    while (true) {
      const auto step = scan.Step();
      ASSERT_TRUE(step.has_value());
      if (*step == WriteStep::Done) {
        break;
      }
      const std::int64_t cur_id = *scan.row()[0].integer_value();
      ++seen;
      EXPECT_EQ(cur_id, seen * 5);
      last_id = cur_id;
      if (seen == 30) {
        // Mutate lb while outer scan is suspended at id=150 (triggering ParkPosition()).
        ExecSql(db, "DELETE FROM lb WHERE id = 650;");
        ExecSql(db, "INSERT INTO lb VALUES (701, 701, 1, 'new');");
      }
    }
    EXPECT_EQ(seen, 60);
    EXPECT_EQ(last_id, 300);
    ASSERT_TRUE(scan.Finalize().has_value());
  }

  // 3. Built-in NOCASE fallback, index overflow cells, and 2-cursor scan exercising cross-cursor
  // active_batch switching & flushing.
  ExecSql(db, "CREATE INDEX idx_lb_pad ON lb(pad);");
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM lb WHERE pad >= 'Z';"),
            (std::vector<std::int64_t>{700}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT COUNT(*) FROM lb "
                        "WHERE (pad = 'S10' COLLATE NOCASE) OR (a % 50 = 0 AND b >= 0);"),
            (std::vector<std::int64_t>{14}));
  std::int64_t expected_cross_cnt = 0;
  for (int xi = 1; xi <= 40; ++xi) {
    for (int yi = 1; yi <= 40; ++yi) {
      if (((xi + ((yi * 7) % 101)) % 3) == 0) {
        ++expected_cross_cnt;
      }
    }
  }
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT COUNT(*) FROM lb x, lb y "
                        "WHERE x.id <= 40 AND y.id <= 40 AND ((x.a + y.b) % 3) = 0;"),
            (std::vector<std::int64_t>{expected_cross_cnt}));
}

TEST(OptimizerC2ExecutionTest, TextAndCompositeIndexFastSeeksWithoutRowidAnd2ByteVarintCells) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE items(id INTEGER PRIMARY KEY, email TEXT NOT NULL, "
          "a INTEGER NOT NULL, b INTEGER NOT NULL, payload BLOB NOT NULL);"
          "CREATE INDEX idx_lower_email ON items(lower(email));"
          "CREATE INDEX idx_email_nocase ON items(email COLLATE NOCASE);"
          "CREATE INDEX idx_ab_asc_desc ON items(a ASC, b DESC);"
          "CREATE INDEX idx_ab_desc_asc ON items(a DESC, b ASC);"
          "CREATE TABLE wor(ns TEXT NOT NULL, k INTEGER NOT NULL, v TEXT NOT NULL, "
          "PRIMARY KEY(ns, k)) WITHOUT ROWID;"
          "CREATE TABLE wor_desc(ns TEXT NOT NULL, k INTEGER NOT NULL, v INTEGER NOT NULL, "
          "PRIMARY KEY(ns DESC, k ASC)) WITHOUT ROWID;");
  ExecSql(db, "BEGIN;");
  const std::string blob_hex(256U, 'a');  // 128-byte BLOB -> 2-byte varint cell & serial type!
  for (int i = 1; i <= 400; ++i) {
    const int a = (i - 1) / 20;
    const int b = (i - 1) % 20;
    ExecSql(db, "INSERT INTO items VALUES (" + std::to_string(i) + ", 'User" + std::to_string(i) +
                    "@Example.COM', " + std::to_string(a) + ", " + std::to_string(b) + ", X'" +
                    blob_hex + "');");
    const std::string ns = "ns" + std::to_string(i % 5);
    ExecSql(db, "INSERT INTO wor VALUES ('" + ns + "', " + std::to_string(i) + ", 'val_" +
                    std::to_string(i) + "');");
    ExecSql(db, "INSERT INTO wor_desc VALUES ('" + ns + "', " + std::to_string(i) + ", " +
                    std::to_string(i * 10) + ");");
  }
  ExecSql(db, "COMMIT;");
  ExecSql(db, "ANALYZE;");

  // 1. 1-col TEXT BINARY expression index seek (hit & miss) + NOCASE collation fallback.
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM items WHERE lower(email) = 'user250@example.com';"),
            (std::vector<std::int64_t>{250}));
  EXPECT_TRUE(
      QueryIntCol(db, "SELECT id FROM items WHERE lower(email) = 'user9999@example.com';").empty());
  EXPECT_EQ(
      QueryIntCol(db, "SELECT id FROM items WHERE email = 'USER123@example.com' COLLATE NOCASE;"),
      (std::vector<std::int64_t>{123}));

  // 2. 2-col (INT64, INT64) composite range seeks with mixed ASC/DESC directions.
  EXPECT_EQ(QueryIntCol(db, "SELECT b FROM items WHERE a = 5 AND b BETWEEN 4 AND 7 ORDER BY b;"),
            (std::vector<std::int64_t>{4, 5, 6, 7}));
  EXPECT_EQ(
      QueryIntCol(db, "SELECT b FROM items WHERE a = 5 AND b >= 15 AND b <= 18 ORDER BY b DESC;"),
      (std::vector<std::int64_t>{18, 17, 16, 15}));
  EXPECT_TRUE(QueryIntCol(db, "SELECT id FROM items WHERE a = 5 AND b BETWEEN 50 AND 60;").empty());

  // 3. 2-col (TEXT BINARY, INT64) WITHOUT ROWID point seeks, range scans, misses, and DESC/ASC.
  EXPECT_EQ(QueryIntCol(db, "SELECT k FROM wor WHERE ns = 'ns2' AND k = 252;"),
            (std::vector<std::int64_t>{252}));
  EXPECT_TRUE(QueryIntCol(db, "SELECT k FROM wor WHERE ns = 'ns2' AND k = 253;").empty());
  EXPECT_EQ(
      QueryIntCol(db, "SELECT k FROM wor WHERE ns = 'ns0' AND k BETWEEN 10 AND 25 ORDER BY k;"),
      (std::vector<std::int64_t>{10, 15, 20, 25}));
  EXPECT_EQ(QueryIntCol(db, "SELECT v FROM wor_desc WHERE ns = 'ns3' AND k = 103;"),
            (std::vector<std::int64_t>{1030}));
  EXPECT_EQ(
      QueryIntCol(db, "SELECT k FROM wor_desc WHERE ns = 'ns3' AND k BETWEEN 8 AND 23 ORDER BY k;"),
      (std::vector<std::int64_t>{8, 13, 18, 23}));

  // 4. 2-byte varint table leaf cell & 128B BLOB column scan (fast decode & ReadField).
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM items WHERE length(payload) = 128 AND b = 3;"),
            (std::vector<std::int64_t>{20}));
}

TEST(OptimizerC2ExecutionTest, HashGroupTextArenaRadixMixedTypesAndSpilledDistinct) {
  auto db_res = WriteSession::Open(":memory:");
  ASSERT_TRUE(db_res.has_value());
  WriteSession& db = *db_res;

  ExecSql(db,
          "CREATE TABLE hg(id INTEGER PRIMARY KEY, cat TEXT, mix, score INT);"
          "BEGIN;");
  {
    auto prep = db.Prepare(Utf8View{"INSERT INTO hg VALUES (?1, ?2, ?3, ?4);"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& ins = *prep->statement;
    for (int i = 1; i <= 400; ++i) {
      char buf[32]{};
      const unsigned bucket = static_cast<unsigned>((i * 73) % 320);
      std::snprintf(buf, sizeof(buf), "category-%08x", bucket);
      ASSERT_TRUE(ins.BindInt64(1U, i).has_value());
      ASSERT_TRUE(ins.Bind(2U, SqlValue::Text(buf)).has_value());
      if (i % 40 == 0) {
        ASSERT_TRUE(ins.Bind(3U, SqlValue{}).has_value());
      } else if (i % 40 == 1) {
        ASSERT_TRUE(ins.BindInt64(3U, i % 10).has_value());
      } else if (i % 40 == 2) {
        ASSERT_TRUE(ins.Bind(3U, SqlValue::Blob(ByteBuffer::CopyOf(AsBytes("bx")))).has_value());
      } else {
        ASSERT_TRUE(ins.Bind(3U, SqlValue::Text(buf)).has_value());
      }
      ASSERT_TRUE(ins.BindInt64(4U, i % 50).has_value());
      ASSERT_EQ(*ins.Step(), WriteStep::Done);
      ASSERT_TRUE(ins.Reset().has_value());
    }
  }
  ExecSql(db, "COMMIT;");

  const auto query_text = [&](std::string_view sql) {
    auto prep = db.Prepare(Utf8View{sql});
    EXPECT_TRUE(prep.has_value() && prep->statement.has_value()) << sql;
    std::vector<std::string> out;
    if (!prep.has_value() || !prep->statement.has_value()) {
      return out;
    }
    WriteStatement& st = *prep->statement;
    while (true) {
      const auto step = st.Step();
      EXPECT_TRUE(step.has_value());
      if (!step.has_value() || *step != WriteStep::Row) {
        break;
      }
      out.emplace_back(st.row()[0].text_value()->bytes());
    }
    EXPECT_TRUE(st.Finalize().has_value());
    return out;
  };

  // 1. High-cardinality common-prefix TEXT BINARY GROUP BY ASC & DESC (>256 groups -> radix sort).
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT COUNT(*) FROM (SELECT cat, COUNT(id) FROM hg GROUP BY cat ORDER BY "
                        "cat);"),
            (std::vector<std::int64_t>{320}));
  EXPECT_EQ(query_text("SELECT cat FROM hg GROUP BY cat ORDER BY cat ASC LIMIT 2;"),
            (std::vector<std::string>{"category-00000000", "category-00000001"}));
  EXPECT_EQ(query_text("SELECT cat FROM hg GROUP BY cat ORDER BY cat DESC LIMIT 2;"),
            (std::vector<std::string>{"category-0000013f", "category-0000013e"}));

  // 2. Mixed TEXT + INT + NULL + BLOB triggers MaterializeTextArenaToGroupKeys cleanly.
  EXPECT_EQ(query_text("SELECT typeof(mix) FROM hg GROUP BY mix ORDER BY mix ASC LIMIT 1;"),
            (std::vector<std::string>{"null"}));
  EXPECT_EQ(query_text("SELECT typeof(mix) FROM hg GROUP BY mix ORDER BY mix DESC LIMIT 1;"),
            (std::vector<std::string>{"blob"}));
  // Total non-null distinct mix values equals COUNT(DISTINCT mix), and NULL adds 1 extra group.
  const std::int64_t distinct_mix = QueryIntCol(db, "SELECT COUNT(DISTINCT mix) FROM hg;").front();
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM (SELECT mix FROM hg GROUP BY mix);"),
            (std::vector<std::int64_t>{distinct_mix + 1}));

  // 3. DISTINCT aggregates including NULLs (exercises EphemeralRelation fast/slow paths).
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(DISTINCT cat) FROM hg;"),
            (std::vector<std::int64_t>{320}));
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(DISTINCT score) FROM hg;"),
            (std::vector<std::int64_t>{50}));

  // 4. Large-bound ORDER BY ... LIMIT ... OFFSET ... (>4096) via sequential Sorter.
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM hg ORDER BY cat, id LIMIT 2 OFFSET 4096;"),
            (std::vector<std::int64_t>{}));
  EXPECT_EQ(query_text("SELECT cat FROM hg ORDER BY cat, id LIMIT 5000 OFFSET 398;"),
            (std::vector<std::string>{"category-0000013e", "category-0000013f"}));

  // 5. Cold SELECT prepares alongside live FTS5 vtab (SyncConnectedVirtualTables zero-copy path)
  //    plus dynamic vtab creation/drop invalidation.
  ExecSql(db,
          "CREATE VIRTUAL TABLE ft_sync USING fts5(body);"
          "INSERT INTO ft_sync VALUES ('hello world');");
  for (int i = 1; i <= 5; ++i) {
    EXPECT_EQ(QueryIntCol(db, "SELECT score FROM hg WHERE id = " + std::to_string(i) + ";"),
              (std::vector<std::int64_t>{i % 50}));
  }
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM ft_sync WHERE ft_sync MATCH 'hello';"),
            (std::vector<std::int64_t>{1}));
  ExecSql(db,
          "CREATE VIRTUAL TABLE ft_sync2 USING fts5(body);"
          "INSERT INTO ft_sync2 VALUES ('alpha beta');");
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM ft_sync2 WHERE ft_sync2 MATCH 'alpha';"),
            (std::vector<std::int64_t>{1}));
  ExecSql(db, "DROP TABLE ft_sync2;");
  EXPECT_FALSE(db.Prepare(Utf8View{"SELECT * FROM ft_sync2;"}).has_value());

  // 6. Single-core JOIN + GROUP BY + ORDER BY exercises SingleJoinedAggregateSlot,
  //    hash_groups trusted finalize, and AND without/with false constants end-to-end.
  ExecSql(db,
          "CREATE TABLE hj_left(id INTEGER PRIMARY KEY, region TEXT, tier INT);"
          "CREATE TABLE hj_right(id INTEGER PRIMARY KEY, lid INT, amount INT, day INT);"
          "CREATE INDEX idx_hj_r ON hj_right(lid, day);"
          "INSERT INTO hj_left VALUES (1,'east',2),(2,'west',1),(3,'east',3);"
          "INSERT INTO hj_right VALUES (1,1,10,15),(2,1,20,5),(3,2,99,20),(4,3,30,12);");
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT SUM(r.amount) FROM hj_left l JOIN hj_right r ON r.lid = l.id "
                        "WHERE l.tier >= 2 AND r.day > 10 GROUP BY l.region ORDER BY l.region;"),
            (std::vector<std::int64_t>{40}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT SUM(r.amount) FROM hj_left l JOIN hj_right r ON r.lid = l.id "
                        "WHERE l.tier >= 2 AND 0 GROUP BY l.region ORDER BY l.region;"),
            (std::vector<std::int64_t>{}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT SUM(r.amount) FROM hj_left l JOIN hj_right r ON r.lid = l.id "
                        "WHERE l.tier >= 2 AND FALSE GROUP BY l.region ORDER BY l.region;"),
            (std::vector<std::int64_t>{}));

  // 7. Parenthesized deterministic 0-arg scalar function preserves has_function_flag / OP_Once
  //    constant-function factoring through iterative ParenthesizedExpression unwrapping.
  auto det0_calls = std::make_shared<int>(0);
  const auto det0_fn = [](const ScalarFunctionContext&, std::span<const SqlValue>,
                          void* user_data) -> Result<SqlValue> {
    ++(*static_cast<int*>(user_data));
    return SqlValue::Integer(77);
  };
  ASSERT_TRUE(db.RegisterScalarFunction("det0_once_probe", FunctionArity::Exact(0U),
                                        FunctionDeterminism::Deterministic, det0_fn, det0_calls)
                  .has_value());
  for (const std::string_view sql : {
           "SELECT (det0_once_probe()) FROM hg LIMIT 20;",
           "SELECT (((det0_once_probe()))) FROM hg LIMIT 20;",
       }) {
    *det0_calls = 0;
    const auto rows = QueryIntCol(db, sql);
    ASSERT_EQ(20U, rows.size()) << sql;
    EXPECT_EQ(77, rows.front()) << sql;
    EXPECT_EQ(1, *det0_calls) << sql;
  }
}
}  // namespace
}  // namespace modern_sqlite
