#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

void ExecSql(WriteSession& session, std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prep = session.Prepare(Utf8View{sql.substr(offset)});
    ASSERT_TRUE(prep.has_value()) << prep.error().ToString() << " in SQL: " << sql;
    offset += prep->next_offset.value();
    if (!prep->statement.has_value()) {
      continue;
    }
    while (true) {
      auto step = prep->statement->Step();
      ASSERT_TRUE(step.has_value()) << step.error().ToString() << " in SQL: " << sql;
      if (*step == WriteStep::Done) {
        break;
      }
    }
    ASSERT_TRUE(prep->statement->Finalize().has_value());
  }
}

[[nodiscard]] std::vector<std::int64_t> QueryIntCol(WriteSession& session, std::string_view sql) {
  auto prep = session.Prepare(Utf8View{sql});
  EXPECT_TRUE(prep.has_value()) << (prep.has_value() ? "" : prep.error().ToString());
  if (!prep.has_value() || !prep->statement.has_value()) {
    return {};
  }
  std::vector<std::int64_t> out;
  while (true) {
    auto step = prep->statement->Step();
    EXPECT_TRUE(step.has_value()) << (step.has_value() ? "" : step.error().ToString());
    if (!step.has_value() || *step == WriteStep::Done) {
      break;
    }
    if (!prep->statement->row().empty() && prep->statement->row()[0].integer_value().has_value()) {
      out.push_back(*prep->statement->row()[0].integer_value());
    }
  }
  EXPECT_TRUE(prep->statement->Finalize().has_value());
  return out;
}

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

}  // namespace
}  // namespace modern_sqlite
