#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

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
      if (*step == WriteStep::kDone) {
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
    if (!step.has_value() || *step == WriteStep::kDone) {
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
}

}  // namespace
}  // namespace modern_sqlite
