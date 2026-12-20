#include "tests/unit/session/core_expressions_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace core_expressions_test_support;

TEST(CoreExpressionsTest, RecursiveCommonTableExpressionsEndToEnd) {
  TempDatabase db{"cte-recursive"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  // 1. Basic counter (with and without RECURSIVE keyword, explicit and implicit column names).
  {
    const auto cnt = Query(session,
                           "WITH RECURSIVE cnt(x) AS ("
                           "  SELECT 1 UNION ALL SELECT x + 1 FROM cnt WHERE x < 5"
                           ") SELECT x FROM cnt");
    ASSERT_EQ(5U, cnt.size());
    for (std::size_t i = 0; i < 5; ++i) {
      EXPECT_EQ(static_cast<std::int64_t>(i + 1), *cnt[i][0].integer_value());
    }

    const auto no_kw =
        Query(session,
              "WITH cnt(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM cnt WHERE x < 4) "
              "SELECT x FROM cnt");
    ASSERT_EQ(4U, no_kw.size());
    EXPECT_EQ(4, *no_kw[3][0].integer_value());

    const auto implicit_cols =
        Query(session,
              "WITH RECURSIVE cnt AS ("
              "  SELECT 10 AS n UNION ALL SELECT n + 10 FROM cnt WHERE n < 30"
              ") SELECT cnt.n FROM cnt");
    ASSERT_EQ(3U, implicit_cols.size());
    EXPECT_EQ(10, *implicit_cols[0][0].integer_value());
    EXPECT_EQ(20, *implicit_cols[1][0].integer_value());
    EXPECT_EQ(30, *implicit_cols[2][0].integer_value());
  }

  // 2. Multi-column Fibonacci sequence.
  {
    const auto fib = Query(session,
                           "WITH RECURSIVE fib(n, a, b) AS ("
                           "  SELECT 1, 0, 1 "
                           "  UNION ALL "
                           "  SELECT n + 1, b, a + b FROM fib WHERE n < 8"
                           ") SELECT n, a FROM fib");
    ASSERT_EQ(8U, fib.size());
    const std::array<std::int64_t, 8> expected{0, 1, 1, 2, 3, 5, 8, 13};
    for (std::size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(static_cast<std::int64_t>(i + 1), *fib[i][0].integer_value());
      EXPECT_EQ(expected[i], *fib[i][1].integer_value());
    }
  }

  // 3. Tree traversal joined against a catalog table + graph reachability with cycle via UNION.
  {
    Exec(session, "CREATE TABLE org(id INTEGER PRIMARY KEY, name TEXT, parent_id INT)");
    Exec(session, "INSERT INTO org VALUES (1, 'CEO', NULL)");
    Exec(session, "INSERT INTO org VALUES (2, 'VP_Eng', 1)");
    Exec(session, "INSERT INTO org VALUES (3, 'VP_Ops', 1)");
    Exec(session, "INSERT INTO org VALUES (4, 'Eng1', 2)");
    Exec(session, "INSERT INTO org VALUES (5, 'Eng2', 2)");
    Exec(session, "INSERT INTO org VALUES (6, 'Ops1', 3)");

    const auto tree = Query(session,
                            "WITH RECURSIVE under(id, name, depth) AS ("
                            "  SELECT id, name, 0 FROM org WHERE parent_id IS NULL "
                            "  UNION ALL "
                            "  SELECT o.id, o.name, u.depth + 1 "
                            "  FROM org AS o JOIN under AS u ON o.parent_id = u.id"
                            ") SELECT name, depth FROM under ORDER BY depth, id");
    ASSERT_EQ(6U, tree.size());
    EXPECT_EQ("CEO", tree[0][0].text_value()->bytes());
    EXPECT_EQ(0, *tree[0][1].integer_value());
    EXPECT_EQ("VP_Eng", tree[1][0].text_value()->bytes());
    EXPECT_EQ(1, *tree[1][1].integer_value());
    EXPECT_EQ("VP_Ops", tree[2][0].text_value()->bytes());
    EXPECT_EQ(1, *tree[2][1].integer_value());
    EXPECT_EQ("Eng1", tree[3][0].text_value()->bytes());
    EXPECT_EQ(2, *tree[3][1].integer_value());
    EXPECT_EQ("Eng2", tree[4][0].text_value()->bytes());
    EXPECT_EQ(2, *tree[4][1].integer_value());
    EXPECT_EQ("Ops1", tree[5][0].text_value()->bytes());
    EXPECT_EQ(2, *tree[5][1].integer_value());

    // Graph with a cycle (1 -> 2 -> 3 -> 1, 2 -> 4): UNION terminates cleanly!
    Exec(session, "CREATE TABLE edge(src INT, dst INT)");
    Exec(session, "INSERT INTO edge VALUES (1, 2)");
    Exec(session, "INSERT INTO edge VALUES (2, 3)");
    Exec(session, "INSERT INTO edge VALUES (3, 1)");
    Exec(session, "INSERT INTO edge VALUES (2, 4)");
    Exec(session, "INSERT INTO edge VALUES (4, 2)");

    const auto reach = Query(session,
                             "WITH RECURSIVE reach(node) AS ("
                             "  SELECT 1 "
                             "  UNION "
                             "  SELECT e.dst FROM edge AS e JOIN reach AS r ON e.src = r.node"
                             ") SELECT node FROM reach ORDER BY node");
    ASSERT_EQ(4U, reach.size());
    EXPECT_EQ(1, *reach[0][0].integer_value());
    EXPECT_EQ(2, *reach[1][0].integer_value());
    EXPECT_EQ(3, *reach[2][0].integer_value());
    EXPECT_EQ(4, *reach[3][0].integer_value());

    // Case-insensitive UNION deduplication via COLLATE NOCASE on base column.
    const auto nocase_union =
        Query(session,
              "WITH RECURSIVE w(s) AS ("
              "  SELECT 'a' COLLATE NOCASE "
              "  UNION "
              "  SELECT CASE WHEN s = 'a' THEN 'A' ELSE 'b' END FROM w WHERE length(s) = 1"
              ") SELECT s FROM w");
    ASSERT_EQ(1U, nocase_union.size());
    EXPECT_EQ("a", nocase_union[0][0].text_value()->bytes());
  }

  // 4. ORDER BY depth-first vs breadth-first priority queue + multi-term base.
  {
    const auto dfs = Query(session,
                           "WITH RECURSIVE c(x, d) AS ("
                           "  VALUES (1, 0), (2, 0) "
                           "  UNION ALL "
                           "  SELECT x * 10 + 1, d + 1 FROM c WHERE d < 2 "
                           "  ORDER BY 2 DESC, 1 ASC"
                           ") SELECT x, d FROM c");
    ASSERT_EQ(6U, dfs.size());
    const std::array<std::int64_t, 6> expected_dfs{1, 11, 111, 2, 21, 211};
    for (std::size_t i = 0; i < expected_dfs.size(); ++i) {
      EXPECT_EQ(expected_dfs[i], *dfs[i][0].integer_value());
    }

    const auto bfs = Query(session,
                           "WITH RECURSIVE c(x, d) AS ("
                           "  VALUES (1, 0), (2, 0) "
                           "  UNION ALL "
                           "  SELECT x * 10 + 1, d + 1 FROM c WHERE d < 2 "
                           "  ORDER BY 2 ASC, 1 DESC"
                           ") SELECT x, d FROM c");
    ASSERT_EQ(6U, bfs.size());
    const std::array<std::int64_t, 6> expected_bfs{2, 1, 21, 11, 211, 111};
    for (std::size_t i = 0; i < expected_bfs.size(); ++i) {
      EXPECT_EQ(expected_bfs[i], *bfs[i][0].integer_value());
    }

    // ORDER BY referencing leftmost SELECT column name.
    const auto by_name = Query(session,
                               "WITH RECURSIVE c(x) AS ("
                               "  SELECT 1 AS a UNION ALL SELECT x + 1 FROM c WHERE x < 3 "
                               "  ORDER BY a DESC"
                               ") SELECT x FROM c");
    ASSERT_EQ(3U, by_name.size());
    EXPECT_EQ(1, *by_name[0][0].integer_value());
    EXPECT_EQ(2, *by_name[1][0].integer_value());
    EXPECT_EQ(3, *by_name[2][0].integer_value());

    // Multi-term compound base (UNION then UNION ALL, and UNION ALL then UNION).
    const auto multi1 = Query(session,
                              "WITH RECURSIVE c(x) AS ("
                              "  SELECT 1 UNION SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 3"
                              ") SELECT x FROM c");
    ASSERT_EQ(3U, multi1.size());
    EXPECT_EQ(1, *multi1[0][0].integer_value());
    EXPECT_EQ(2, *multi1[1][0].integer_value());
    EXPECT_EQ(3, *multi1[2][0].integer_value());

    const auto multi2 = Query(session,
                              "WITH RECURSIVE c(x) AS ("
                              "  SELECT 1 UNION ALL SELECT 1 UNION SELECT x + 1 FROM c WHERE x < 3"
                              ") SELECT x FROM c");
    ASSERT_EQ(3U, multi2.size());
    EXPECT_EQ(1, *multi2[0][0].integer_value());
    EXPECT_EQ(2, *multi2[1][0].integer_value());
    EXPECT_EQ(3, *multi2[2][0].integer_value());
  }

  // 5. Infinite recursive CTE terminated by LIMIT / OFFSET (including LIMIT 0, LIMIT -1).
  {
    const auto inf_limit = Query(session,
                                 "WITH RECURSIVE cnt(x) AS ("
                                 "  SELECT 1 UNION ALL SELECT x + 1 FROM cnt LIMIT 5"
                                 ") SELECT x FROM cnt");
    ASSERT_EQ(5U, inf_limit.size());
    for (std::size_t i = 0; i < 5; ++i) {
      EXPECT_EQ(static_cast<std::int64_t>(i + 1), *inf_limit[i][0].integer_value());
    }

    const auto lim_off = Query(session,
                               "WITH RECURSIVE cnt(x) AS ("
                               "  SELECT 1 UNION ALL SELECT x + 1 FROM cnt LIMIT 3 OFFSET 2"
                               ") SELECT x FROM cnt");
    ASSERT_EQ(3U, lim_off.size());
    EXPECT_EQ(3, *lim_off[0][0].integer_value());
    EXPECT_EQ(4, *lim_off[1][0].integer_value());
    EXPECT_EQ(5, *lim_off[2][0].integer_value());

    const auto lim_zero = Query(session,
                                "WITH RECURSIVE cnt(x) AS ("
                                "  SELECT 1 UNION ALL SELECT x + 1 FROM cnt LIMIT 0"
                                ") SELECT x FROM cnt");
    EXPECT_TRUE(lim_zero.empty());

    const auto lim_neg = Query(session,
                               "WITH RECURSIVE cnt(x) AS ("
                               "  SELECT 1 UNION ALL SELECT x + 1 FROM cnt WHERE x < 4 LIMIT -1"
                               ") SELECT x FROM cnt");
    ASSERT_EQ(4U, lim_neg.size());
  }

  // 6. Multi-reference recursive CTE self-join, DISTINCT in step, correlated recursive CTE, and
  // recursive CTE in DELETE.
  {
    const auto self_join = Query(session,
                                 "WITH RECURSIVE c(x) AS ("
                                 "  SELECT 1 UNION ALL SELECT DISTINCT x + 1 FROM c WHERE x < 3"
                                 ") SELECT a.x, b.x FROM c AS a JOIN c AS b ON a.x = b.x "
                                 "ORDER BY a.x");
    ASSERT_EQ(3U, self_join.size());
    EXPECT_EQ(1, *self_join[0][0].integer_value());
    EXPECT_EQ(1, *self_join[0][1].integer_value());
    EXPECT_EQ(3, *self_join[2][0].integer_value());
    EXPECT_EQ(3, *self_join[2][1].integer_value());

    Exec(session, "CREATE TABLE nums(a INT)");
    Exec(session, "INSERT INTO nums VALUES (1)");
    Exec(session, "INSERT INTO nums VALUES (10)");
    const auto corr_rec =
        Query(session,
              "SELECT nums.a, ("
              "  WITH RECURSIVE c(x) AS ("
              "    SELECT nums.a UNION ALL SELECT x + 1 FROM c WHERE x < nums.a + 2"
              "  ) SELECT sum(x) FROM c"
              ") FROM nums ORDER BY nums.a");
    ASSERT_EQ(2U, corr_rec.size());
    EXPECT_EQ(1, *corr_rec[0][0].integer_value());
    EXPECT_EQ(6, *corr_rec[0][1].integer_value());  // 1 + 2 + 3
    EXPECT_EQ(10, *corr_rec[1][0].integer_value());
    EXPECT_EQ(33, *corr_rec[1][1].integer_value());  // 10 + 11 + 12

    Exec(session,
         "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 5) "
         "DELETE FROM nums WHERE a IN (SELECT x FROM c)");
    const auto remaining = Query(session, "SELECT a FROM nums");
    ASSERT_EQ(1U, remaining.size());
    EXPECT_EQ(10, *remaining[0][0].integer_value());
  }

  // 7. Recursive CTE error rejection parity.
  for (const std::string_view invalid : {
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c AS a JOIN c AS b) "
           "SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (WITH c(x) AS (SELECT 99) SELECT x FROM c UNION ALL SELECT "
           "a.x + b.x FROM c a, c b WHERE a.x < 200) SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE EXISTS (SELECT 1 "
           "FROM c)) SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM (SELECT * FROM c)) "
           "SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c GROUP BY x) "
           "SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT count(*) FROM c) SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c HAVING 1) "
           "SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c UNION ALL SELECT 9) "
           "SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 INTERSECT SELECT x + 1 FROM c) SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 EXCEPT SELECT x + 1 FROM c) SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1, 2 UNION ALL SELECT x + 1 FROM c) SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1, 2 FROM c) SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c ORDER BY x DESC) "
           "SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (VALUES (1) UNION ALL SELECT x + 1 FROM c WHERE x < 3 ORDER BY "
           "column1 DESC) SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (VALUES (1), (2) UNION ALL SELECT x + 1 FROM c WHERE x < 3 "
           "ORDER BY column1 DESC) SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c ORDER BY 1 + 1) "
           "SELECT * FROM c",
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c ORDER BY 9) "
           "SELECT * FROM c",
       }) {
    SCOPED_TRACE(invalid);
    EXPECT_FALSE(session.Prepare(Utf8View{invalid}).has_value()) << "Expected error: " << invalid;
  }

  // 8. Independent review regression coverage:
  //    multi-site correlated recursive CTE, step/middle ORDER BY aliases & expressions,
  //    inner WITH shadowing recursive CTE name, working-table affinity narrowing,
  //    LIMIT/OFFSET edge cases (NULL, ?1, subquery, 0 OFFSET 'abc', -1 OFFSET 2),
  //    ORDER BY NULLS FIRST/LAST + COLLATE NOCASE, and LEFT/RIGHT/FULL JOINs.
  {
    // P0 #1: Multi-site correlated recursive CTE (sort key + payload, and GROUP BY HAVING).
    Exec(session, "CREATE TABLE ms(a INT)");
    Exec(session, "INSERT INTO ms VALUES (1)");
    Exec(session, "INSERT INTO ms VALUES (2)");
    Exec(session, "INSERT INTO ms VALUES (3)");
    const auto multi_site = Query(session,
                                  "SELECT ms.a, ("
                                  "  WITH RECURSIVE c(x) AS ("
                                  "    SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < ms.a"
                                  "  ) SELECT sum(x) FROM c"
                                  ") AS s FROM ms ORDER BY s + 1 DESC");
    ASSERT_EQ(3U, multi_site.size());
    EXPECT_EQ(3, *multi_site[0][0].integer_value());
    EXPECT_EQ(6, *multi_site[0][1].integer_value());
    EXPECT_EQ(2, *multi_site[1][0].integer_value());
    EXPECT_EQ(3, *multi_site[1][1].integer_value());
    EXPECT_EQ(1, *multi_site[2][0].integer_value());
    EXPECT_EQ(1, *multi_site[2][1].integer_value());

    const auto having_site = Query(session,
                                   "SELECT ms.a, ("
                                   "  WITH RECURSIVE c(x) AS ("
                                   "    SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < ms.a"
                                   "  ) SELECT sum(x) FROM c"
                                   ") AS s FROM ms GROUP BY ms.a HAVING s > 1 ORDER BY ms.a");
    ASSERT_EQ(2U, having_site.size());
    EXPECT_EQ(2, *having_site[0][0].integer_value());
    EXPECT_EQ(3, *having_site[0][1].integer_value());
    EXPECT_EQ(3, *having_site[1][0].integer_value());
    EXPECT_EQ(6, *having_site[1][1].integer_value());

    // P0 #2: Recursive ORDER BY matching step aliases, middle base aliases, expressions,
    // NULLS FIRST/LAST, and COLLATE NOCASE.
    const auto step_alias = Query(session,
                                  "WITH RECURSIVE c(mycol) AS ("
                                  "  SELECT 1 UNION ALL SELECT mycol + 1 AS stepcol FROM c "
                                  "  WHERE mycol < 3 ORDER BY stepcol DESC"
                                  ") SELECT * FROM c");
    ASSERT_EQ(3U, step_alias.size());
    EXPECT_EQ(3, *step_alias[2][0].integer_value());

    const auto mid_alias = Query(session,
                                 "WITH RECURSIVE c(x) AS ("
                                 "  SELECT 1 UNION ALL SELECT 2 AS mid UNION ALL "
                                 "  SELECT x + 1 FROM c WHERE x < 4 ORDER BY mid DESC"
                                 ") SELECT * FROM c");
    ASSERT_EQ(7U, mid_alias.size());
    EXPECT_EQ(2, *mid_alias[0][0].integer_value());
    EXPECT_EQ(3, *mid_alias[1][0].integer_value());
    EXPECT_EQ(4, *mid_alias[2][0].integer_value());
    EXPECT_EQ(1, *mid_alias[3][0].integer_value());

    const auto expr_order = Query(session,
                                  "WITH RECURSIVE c(x) AS ("
                                  "  SELECT 1 + 1 UNION ALL SELECT x + 1 FROM c WHERE x < 5 "
                                  "  ORDER BY 1 + 1 DESC"
                                  ") SELECT * FROM c");
    ASSERT_EQ(4U, expr_order.size());
    EXPECT_EQ(2, *expr_order[0][0].integer_value());
    EXPECT_EQ(5, *expr_order[3][0].integer_value());

    const auto step_expr_order = Query(session,
                                       "WITH RECURSIVE c(x) AS ("
                                       "  SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 4 "
                                       "  ORDER BY x + 1 DESC"
                                       ") SELECT * FROM c");
    ASSERT_EQ(4U, step_expr_order.size());

    const auto nulls_order = Query(session,
                                   "WITH RECURSIVE c(k, v) AS ("
                                   "  VALUES (NULL, 1), ('b', 2), ('A', 3) "
                                   "  UNION ALL "
                                   "  SELECT k, v + 10 FROM c WHERE v < 0 "
                                   "  ORDER BY 1 COLLATE NOCASE ASC NULLS LAST"
                                   ") SELECT v FROM c");
    ASSERT_EQ(3U, nulls_order.size());
    EXPECT_EQ(3, *nulls_order[0][0].integer_value());  // 'A'
    EXPECT_EQ(2, *nulls_order[1][0].integer_value());  // 'b'
    EXPECT_EQ(1, *nulls_order[2][0].integer_value());  // NULL last

    // P0 #3: Inner WITH shadowing recursive CTE name.
    const auto inner_shadow_1 = Query(session,
                                      "WITH RECURSIVE c(x) AS ("
                                      "  WITH c(x) AS (SELECT 10) "
                                      "  SELECT x FROM c UNION ALL SELECT x + 1 FROM c WHERE x < 14"
                                      ") SELECT * FROM c");
    ASSERT_EQ(5U, inner_shadow_1.size());
    EXPECT_EQ(10, *inner_shadow_1[0][0].integer_value());
    EXPECT_EQ(14, *inner_shadow_1[4][0].integer_value());

    const auto inner_shadow_2 = Query(session,
                                      "WITH RECURSIVE c(x) AS ("
                                      "  WITH c(x) AS (SELECT 100) "
                                      "  SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 3"
                                      ") SELECT * FROM c");
    ASSERT_EQ(3U, inner_shadow_2.size());
    EXPECT_EQ(1, *inner_shadow_2[0][0].integer_value());
    EXPECT_EQ(2, *inner_shadow_2[1][0].integer_value());
    EXPECT_EQ(3, *inner_shadow_2[2][0].integer_value());

    // P0 #5: Recursive working-table affinity narrowing (INT UNION ALL TEXT -> NONE).
    Exec(session, "CREATE TABLE aff_rec(a INT, b TEXT)");
    Exec(session, "INSERT INTO aff_rec VALUES (1, '10')");
    const auto narrowed = Query(session,
                                "WITH RECURSIVE c(x) AS ("
                                "  SELECT a FROM aff_rec UNION ALL SELECT '2' FROM c WHERE x = '1'"
                                ") SELECT x FROM c");
    ASSERT_EQ(1U, narrowed.size());
    EXPECT_EQ(1, *narrowed[0][0].integer_value());

    const auto narrowed_col = Query(session,
                                    "WITH RECURSIVE c(x) AS ("
                                    "  SELECT a FROM aff_rec UNION ALL "
                                    "  SELECT b FROM c JOIN aff_rec ON 1 WHERE c.x = '1'"
                                    ") SELECT x FROM c");
    ASSERT_EQ(1U, narrowed_col.size());
    EXPECT_EQ(1, *narrowed_col[0][0].integer_value());

    const auto kept_int =
        Query(session,
              "WITH RECURSIVE c(x) AS ("
              "  SELECT a FROM aff_rec UNION ALL SELECT x + 1 FROM c WHERE x = '1'"
              ") SELECT x FROM c");
    ASSERT_EQ(2U, kept_int.size());
    EXPECT_EQ(1, *kept_int[0][0].integer_value());
    EXPECT_EQ(2, *kept_int[1][0].integer_value());

    // P1 #5: LIMIT/OFFSET edge cases (NULL runtime error, 0 OFFSET 'abc', -1 OFFSET 2, ?1,
    // subquery).
    {
      const auto lim_zero_bad_off = Query(
          session,
          "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 3 LIMIT 0 "
          "OFFSET 'abc') SELECT * FROM c");
      EXPECT_TRUE(lim_zero_bad_off.empty());

      const auto lim_neg_off = Query(
          session,
          "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 4 LIMIT -1 "
          "OFFSET 2) SELECT * FROM c");
      ASSERT_EQ(2U, lim_neg_off.size());
      EXPECT_EQ(3, *lim_neg_off[0][0].integer_value());
      EXPECT_EQ(4, *lim_neg_off[1][0].integer_value());

      const auto lim_sub = Query(
          session,
          "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c LIMIT (SELECT max(a) "
          "FROM ms)) SELECT * FROM c");
      ASSERT_EQ(3U, lim_sub.size());

      auto lim_param = Must(session.Prepare(
          Utf8View{"WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c LIMIT ?1) "
                   "SELECT * FROM c"}));
      ASSERT_TRUE(lim_param.statement.has_value());
      ASSERT_TRUE(lim_param.statement->Bind(1, SqlValue::Integer(2)).has_value());
      int count = 0;
      while (Must(lim_param.statement->Step()) == WriteStep::Row) {
        ++count;
      }
      EXPECT_EQ(2, count);
      ASSERT_TRUE(lim_param.statement->Reset().has_value());
      ASSERT_TRUE(lim_param.statement->Bind(1, SqlValue::Integer(4)).has_value());
      count = 0;
      while (Must(lim_param.statement->Step()) == WriteStep::Row) {
        ++count;
      }
      EXPECT_EQ(4, count);
      ASSERT_TRUE(lim_param.statement->Finalize().has_value());

      for (const std::string_view bad_lim : {
               "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c LIMIT NULL) "
               "SELECT * FROM c",
               "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c LIMIT 2 OFFSET "
               "NULL) "
               "SELECT * FROM c",
           }) {
        SCOPED_TRACE(bad_lim);
        auto prep = Must(session.Prepare(Utf8View{bad_lim}));
        ASSERT_TRUE(prep.statement.has_value());
        const auto stepped = prep.statement->Step();
        ASSERT_FALSE(stepped.has_value());
        EXPECT_EQ(ErrorCode::TypeMismatch, stepped.error().code());
        const auto finalized = prep.statement->Finalize();
        ASSERT_FALSE(finalized.has_value());
        EXPECT_EQ(ErrorCode::TypeMismatch, finalized.error().code());
      }
    }

    // P1 #5: LEFT / RIGHT / FULL JOIN with recursive working table on both sides.
    {
      const auto r_left = Query(session,
                                "WITH RECURSIVE c(x) AS ("
                                "  SELECT 1 UNION ALL "
                                "  SELECT c.x + 1 FROM aff_rec LEFT JOIN c ON c.x = aff_rec.a "
                                "  WHERE c.x < 3"
                                ") SELECT * FROM c");
      ASSERT_EQ(2U, r_left.size());
      EXPECT_EQ(1, *r_left[0][0].integer_value());
      EXPECT_EQ(2, *r_left[1][0].integer_value());

      const auto l_left = Query(session,
                                "WITH RECURSIVE c(x) AS ("
                                "  SELECT 1 UNION ALL "
                                "  SELECT c.x + 1 FROM c LEFT JOIN aff_rec ON c.x = aff_rec.a "
                                "  WHERE c.x < 3"
                                ") SELECT * FROM c");
      ASSERT_EQ(3U, l_left.size());

      const auto r_right = Query(session,
                                 "WITH RECURSIVE c(x) AS ("
                                 "  SELECT 1 UNION ALL "
                                 "  SELECT c.x + 1 FROM aff_rec RIGHT JOIN c ON c.x = aff_rec.a "
                                 "  WHERE c.x < 3"
                                 ") SELECT * FROM c");
      ASSERT_EQ(3U, r_right.size());

      const auto l_full = Query(session,
                                "WITH RECURSIVE c(x) AS ("
                                "  SELECT 1 UNION ALL "
                                "  SELECT c.x + 1 FROM c FULL JOIN aff_rec ON c.x = aff_rec.a "
                                "  WHERE c.x < 3"
                                ") SELECT * FROM c");
      ASSERT_EQ(3U, l_full.size());
    }
  }
}

TEST(CoreExpressionsTest, MultiArmWithRecursiveCtesMatchSqlite) {
  auto session = Must(WriteSession::Open(":memory:"));

  const auto query_ints = [&](std::string_view sql) {
    const auto rows = Query(session, sql);
    std::vector<std::int64_t> out;
    out.reserve(rows.size());
    for (const auto& row : rows) {
      EXPECT_EQ(1U, row.size());
      EXPECT_TRUE(row[0].integer_value().has_value());
      out.push_back(row[0].integer_value().value_or(0));
    }
    return out;
  };
  const auto expect_error = [&](std::string_view sql) {
    auto prepared = session.Prepare(Utf8View{sql});
    if (!prepared.has_value()) {
      return;
    }
    auto step = prepared->statement->Step();
    EXPECT_FALSE(step.has_value()) << "Expected error for: " << sql;
  };

  // 1. Two recursive UNION ALL arms: exact BFS order [1, 2, 3, 4, 5, 6, 7].
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3, 4, 5, 6, 7}),
            query_ints("WITH RECURSIVE t(x) AS ("
                       "  VALUES(1)"
                       "  UNION ALL SELECT x * 2 FROM t WHERE x < 4"
                       "  UNION ALL SELECT x * 2 + 1 FROM t WHERE x < 4"
                       ") SELECT x FROM t"));

  // 2. Three recursive UNION ALL arms + WITHOUT RECURSIVE keyword.
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 11, 101}),
            query_ints("WITH t(x) AS ("
                       "  VALUES(1)"
                       "  UNION ALL SELECT x + 1 FROM t WHERE x < 2"
                       "  UNION ALL SELECT x + 10 FROM t WHERE x < 2"
                       "  UNION ALL SELECT x + 100 FROM t WHERE x < 2"
                       ") SELECT x FROM t ORDER BY x"));

  // 3. Two recursive UNION arms (deduplication across arms, including base duplicates & NOCASE).
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3, 4, 5}),
            query_ints("WITH RECURSIVE t(x) AS ("
                       "  VALUES(1), (1)"
                       "  UNION SELECT x + 1 FROM t WHERE x < 4"
                       "  UNION SELECT x + 2 FROM t WHERE x < 4"
                       ") SELECT x FROM t ORDER BY x"));
  const auto nocase_rows = Query(session,
                                 "WITH RECURSIVE t(s) AS ("
                                 "  SELECT 'a' COLLATE NOCASE"
                                 "  UNION SELECT 'A' FROM t WHERE length(s) < 2"
                                 "  UNION SELECT s || 'b' FROM t WHERE length(s) < 2"
                                 ") SELECT s FROM t ORDER BY s");
  ASSERT_EQ(2U, nocase_rows.size());
  EXPECT_EQ("a", nocase_rows[0][0].text_value()->bytes());
  EXPECT_EQ("ab", nocase_rows[1][0].text_value()->bytes());

  // 4. Multi-arm base (UNION / EXCEPT) + 2 recursive UNION ALL / UNION arms with exact order.
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 11, 21, 12, 22}),
            query_ints("WITH RECURSIVE t(x) AS ("
                       "  VALUES(1), (1) UNION VALUES(2), (2)"
                       "  UNION ALL SELECT x + 10 FROM t WHERE x < 10"
                       "  UNION ALL SELECT x + 20 FROM t WHERE x < 10"
                       ") SELECT x FROM t"));
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3, 10, 20}),
            query_ints("WITH RECURSIVE t(x) AS ("
                       "  VALUES(1), (2) EXCEPT VALUES(2)"
                       "  UNION SELECT x + 1 FROM t WHERE x < 3"
                       "  UNION SELECT x * 10 FROM t WHERE x < 3"
                       ") SELECT x FROM t ORDER BY x"));

  // 5. Priority-queue ORDER BY, DESC, LIMIT, OFFSET across multiple recursive arms.
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3, 4, 5, 6}),
            query_ints("WITH RECURSIVE t(x) AS ("
                       "  VALUES(1)"
                       "  UNION ALL SELECT x + 1 FROM t WHERE x < 10"
                       "  UNION ALL SELECT x + 10 FROM t WHERE x < 10"
                       "  ORDER BY 1 LIMIT 6"
                       ") SELECT x FROM t"));
  EXPECT_EQ((std::vector<std::int64_t>{11, 2, 12, 3}),
            query_ints("WITH RECURSIVE t(x) AS ("
                       "  VALUES(1)"
                       "  UNION ALL SELECT x + 1 FROM t WHERE x < 5"
                       "  UNION ALL SELECT x + 10 FROM t WHERE x < 5"
                       "  ORDER BY 1 DESC LIMIT 4 OFFSET 1"
                       ") SELECT x FROM t"));

  // 6. Multi-site reference & two-table graph reachability with UNION dedup.
  Exec(session, "CREATE TABLE e1(src INT, dst INT)");
  Exec(session, "CREATE TABLE e2(src INT, dst INT)");
  Exec(session, "INSERT INTO e1 VALUES (1, 2), (2, 4)");
  Exec(session, "INSERT INTO e2 VALUES (1, 3), (3, 4), (4, 1)");
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3, 4}),
            query_ints("WITH RECURSIVE r(n) AS ("
                       "  VALUES(1)"
                       "  UNION SELECT e1.dst FROM r JOIN e1 ON e1.src = r.n"
                       "  UNION SELECT e2.dst FROM r JOIN e2 ON e2.src = r.n"
                       ") SELECT a.n FROM r a JOIN r b ON a.n = b.n ORDER BY a.n"));

  // 7. Correlated multi-arm recursive CTE inside scalar subquery.
  Exec(session, "CREATE TABLE seeds(k INT)");
  Exec(session, "INSERT INTO seeds VALUES (1), (2)");
  const auto corr = Query(session,
                          "SELECT k, ("
                          "  WITH RECURSIVE t(x) AS ("
                          "    SELECT k"
                          "    UNION ALL SELECT x + 1 FROM t WHERE x < k + 1"
                          "    UNION ALL SELECT x + 10 FROM t WHERE x < k + 1"
                          "  ) SELECT count(*) FROM t"
                          ") FROM seeds ORDER BY k");
  ASSERT_EQ(2U, corr.size());
  EXPECT_EQ(3, *corr[0][1].integer_value());
  EXPECT_EQ(3, *corr[1][1].integer_value());

  // 8. Affinity narrowing across arms (arm 2 introduces TEXT -> working column affinity becomes
  // NONE).
  const auto aff_rows =
      Query(session,
            "WITH RECURSIVE t(v) AS ("
            "  SELECT CAST(1 AS INT)"
            "  UNION ALL SELECT v + 1 FROM t WHERE typeof(v) = 'integer' AND v < 2"
            "  UNION ALL SELECT 'str' FROM t WHERE typeof(v) = 'integer' AND v = 1"
            ") SELECT typeof(v), v FROM t ORDER BY typeof(v), v");
  ASSERT_EQ(3U, aff_rows.size());
  EXPECT_EQ("integer", aff_rows[0][0].text_value()->bytes());
  EXPECT_EQ("integer", aff_rows[1][0].text_value()->bytes());
  EXPECT_EQ("text", aff_rows[2][0].text_value()->bytes());

  const auto corr_aff =
      Query(session,
            "SELECT k, ("
            "  WITH RECURSIVE t(v) AS ("
            "    SELECT seeds.k"
            "    UNION ALL SELECT v + 1 FROM t WHERE typeof(v) = 'integer' AND v < seeds.k + 1"
            "    UNION ALL SELECT 'str' FROM t WHERE typeof(v) = 'integer' AND v = seeds.k"
            "  ) SELECT count(*) FROM t"
            ") FROM seeds ORDER BY k");
  ASSERT_EQ(2U, corr_aff.size());
  EXPECT_EQ(3, *corr_aff[0][1].integer_value());
  EXPECT_EQ(3, *corr_aff[1][1].integer_value());

  // 8b. Multi-arm recursive CTE inside outer window query, ORDER BY arm-2 alias, LIMIT 0,
  //     and CTE shadowing inside arms.
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            query_ints("WITH RECURSIVE t(x) AS ("
                       "  VALUES(1)"
                       "  UNION ALL SELECT x + 1 FROM t WHERE x < 2"
                       "  UNION ALL SELECT x + 10 FROM t WHERE x < 2"
                       ") SELECT row_number() OVER (ORDER BY x) FROM t ORDER BY x"));
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3, 11, 12}),
            query_ints("WITH RECURSIVE t(x, y) AS ("
                       "  SELECT 1 AS a, 2 AS b"
                       "  UNION ALL SELECT x + 1 AS c, y + 1 AS d FROM t WHERE x < 3"
                       "  UNION ALL SELECT x + 10 AS e, y + 10 AS f FROM t WHERE x < 3"
                       "  ORDER BY e"
                       ") SELECT x FROM t"));
  EXPECT_EQ((std::vector<std::int64_t>{}), query_ints("WITH RECURSIVE t(x) AS ("
                                                      "  VALUES(1)"
                                                      "  UNION ALL SELECT x + 1 FROM t WHERE x < 5"
                                                      "  UNION ALL SELECT x + 10 FROM t WHERE x < 5"
                                                      "  LIMIT 0"
                                                      ") SELECT x FROM t"));
  EXPECT_EQ((std::vector<std::int64_t>{10, 11, 20, 12, 21}),
            query_ints("WITH RECURSIVE t(x) AS ("
                       "  WITH t(x) AS (VALUES(10)) SELECT x FROM t"
                       "  UNION ALL SELECT x + 1 FROM t WHERE x < 12"
                       "  UNION ALL SELECT x + 10 FROM t WHERE x < 12"
                       ") SELECT x FROM t"));

  // 9. Error boundaries matching SQLite 3.54.1.
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT max(x) FROM t"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT row_number() OVER () FROM t WHERE x < 3"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3 GROUP BY x"
      "  UNION ALL SELECT x + 10 FROM t WHERE x < 3"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3"
      "  EXCEPT SELECT x FROM t"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3"
      "  UNION SELECT x + 2 FROM t WHERE x < 3"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION SELECT x + 1 FROM t WHERE x < 3"
      "  UNION ALL SELECT x + 2 FROM t WHERE x < 3"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3"
      "  UNION ALL VALUES(100)"
      "  UNION ALL SELECT x + 1 FROM t WHERE x >= 100 AND x < 102"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3"
      "  UNION ALL VALUES(50)"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT a.x + b.x FROM t a, t b WHERE a.x < 3"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < (SELECT max(x) FROM t)"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3"
      "  UNION ALL SELECT max(x) FROM t"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x) AS ("
      "  VALUES(1)"
      "  UNION ALL SELECT x + 1 FROM t WHERE x < 3"
      "  UNION ALL SELECT row_number() OVER () FROM t WHERE x < 3"
      ") SELECT x FROM t");
  expect_error(
      "WITH RECURSIVE t(x, y) AS ("
      "  VALUES(1, 2)"
      "  UNION ALL SELECT x + 1, y FROM t WHERE x < 3"
      "  UNION ALL SELECT x FROM t WHERE x < 3"
      ") SELECT * FROM t");
}

TEST(CoreExpressionsTest, HashGroupAggregateSemanticsAndHybridSpillMerge) {
  const TempDatabase db("hash_group_spill");
  // Force a tight 4 KiB temporary spill budget in File mode to exercise hybrid in-memory + disk
  // RecordSorter 2-way ordered merge.
  WriteSessionOptions opts;
  opts.temporary_storage = TemporaryStorageOptions{
      .mode = TemporaryStoreMode::File,
      .sorter_memory_threshold = ByteCount{4096},
  };
  auto session = Must(WriteSession::Open(db.path().string(), opts));
  const auto text_bytes = [](const SqlValue& value) -> std::string_view {
    const auto text = value.text_value();
    return text.has_value() ? text->bytes() : std::string_view{};
  };

  // 1. Empty table produces zero groups.
  Exec(session, "CREATE TABLE empty_t(k INT, v INT);");
  EXPECT_TRUE(Query(session, "SELECT k, count(*), sum(v) FROM empty_t GROUP BY k;").empty());

  // 2. Numeric equivalence (1 == 1.0, 0 == -0.0, INT64_MIN == -9223372036854775808.0,
  //    INT64_MAX != 9223372036854775808.0) and NULL grouping.
  Exec(session, "CREATE TABLE num_g(k, v INT);");
  Exec(session,
       "INSERT INTO num_g VALUES "
       "(NULL, 1), (NULL, 2), "
       "(-9223372036854775808, 10), (-9223372036854775808.0, 20), "
       "(0, 3), (-0.0, 4), "
       "(1, 5), (1.0, 6), "
       "(9223372036854774784, 7), (9223372036854774784.0, 8), "
       "(9223372036854775807, 9), (9223372036854775808.0, 11);");
  const auto num_rows =
      Query(session, "SELECT k, count(*), sum(v) FROM num_g GROUP BY k ORDER BY k;");
  ASSERT_EQ(7U, num_rows.size());
  EXPECT_EQ(SqlValueType::Null, num_rows[0][0].type());
  EXPECT_EQ(2, num_rows[0][1].integer_value());
  EXPECT_EQ(3, num_rows[0][2].integer_value());
  EXPECT_EQ(2, num_rows[1][1].integer_value());
  EXPECT_EQ(30, num_rows[1][2].integer_value());
  EXPECT_EQ(2, num_rows[2][1].integer_value());
  EXPECT_EQ(7, num_rows[2][2].integer_value());
  EXPECT_EQ(2, num_rows[3][1].integer_value());
  EXPECT_EQ(11, num_rows[3][2].integer_value());
  EXPECT_EQ(2, num_rows[4][1].integer_value());
  EXPECT_EQ(15, num_rows[4][2].integer_value());
  // INT64_MAX and 9223372036854775808.0 MUST remain two distinct groups!
  EXPECT_EQ(std::numeric_limits<std::int64_t>::max(), num_rows[5][0].integer_value());
  EXPECT_EQ(1, num_rows[5][1].integer_value());
  EXPECT_EQ(9, num_rows[5][2].integer_value());
  EXPECT_EQ(SqlValueType::Real, num_rows[6][0].type());
  EXPECT_EQ(1, num_rows[6][1].integer_value());
  EXPECT_EQ(11, num_rows[6][2].integer_value());

  // 3. NOCASE, RTRIM, FILTER, HAVING, DESC, NULLS LAST, bare-column representative, EXPLAIN.
  Exec(session, "CREATE TABLE txt_g(k TEXT, r TEXT, v INT);");
  Exec(session,
       "INSERT INTO txt_g VALUES "
       "('Alpha', 'first_a', 10), ('alpha', 'second_a', 20), "
       "('beta  ', 'first_b', 30), ('beta', 'second_b', 40), "
       "(NULL, 'null_rep', 5);");
  const auto nocase_rows =
      Query(session,
            "SELECT lower(k), r, count(*), sum(v) FILTER (WHERE v >= 20) "
            "FROM txt_g GROUP BY k COLLATE NOCASE ORDER BY k COLLATE NOCASE DESC NULLS LAST;");
  ASSERT_EQ(4U, nocase_rows.size());
  EXPECT_EQ("beta  ", text_bytes(nocase_rows[0][0]));
  EXPECT_EQ(30, nocase_rows[0][3].integer_value());
  EXPECT_EQ("beta", text_bytes(nocase_rows[1][0]));
  EXPECT_EQ(40, nocase_rows[1][3].integer_value());
  EXPECT_EQ("alpha", text_bytes(nocase_rows[2][0]));
  EXPECT_EQ("first_a", text_bytes(nocase_rows[2][1]));
  EXPECT_EQ(2, nocase_rows[2][2].integer_value());
  EXPECT_EQ(20, nocase_rows[2][3].integer_value());
  EXPECT_EQ(SqlValueType::Null, nocase_rows[3][0].type());
  EXPECT_EQ("null_rep", text_bytes(nocase_rows[3][1]));
  EXPECT_EQ(SqlValueType::Null, nocase_rows[3][3].type());

  const auto rtrim_rows =
      Query(session,
            "SELECT count(*), sum(v) FROM txt_g WHERE k IS NOT NULL GROUP BY k COLLATE RTRIM "
            "HAVING sum(v) > 25 ORDER BY k COLLATE RTRIM ASC;");
  ASSERT_EQ(1U, rtrim_rows.size());
  EXPECT_EQ(2, rtrim_rows[0][0].integer_value());
  EXPECT_EQ(70, rtrim_rows[0][1].integer_value());

  const auto explain_rows =
      Query(session, "EXPLAIN SELECT k, count(*), sum(v) FROM txt_g GROUP BY k;");
  bool saw_open_hash_group = false;
  for (const auto& r : explain_rows) {
    if (r.size() >= 2U && r[1].type() == SqlValueType::Text &&
        text_bytes(r[1]) == "open_hash_group") {
      saw_open_hash_group = true;
    }
  }
  EXPECT_TRUE(saw_open_hash_group);

  // 4. SUM integer overflow error propagation inside HashGroup.
  Exec(session, "CREATE TABLE ovf_g(k INT, v INT);");
  Exec(session, "INSERT INTO ovf_g VALUES (1, 9223372036854775807), (1, 1);");
  auto ovf_prep = Must(session.Prepare(Utf8View{"SELECT k, sum(v) FROM ovf_g GROUP BY k;"}));
  ASSERT_TRUE(ovf_prep.statement.has_value());
  const auto ovf_step = ovf_prep.statement->Step();
  EXPECT_FALSE(ovf_step.has_value());
  (void)ovf_prep.statement->Finalize();

  // 5. Hybrid spill + 2-way ordered merge test:
  //    Insert 400 distinct groups (with padded text keys exceeding 4 KiB budget so later groups
  //    spill to disk RecordSorter) and then insert a SECOND pass of all 400 groups (so post-spill
  //    hits still update in-memory groups AND post-spill misses accumulate in the spill sorter!).
  Exec(session, "CREATE TABLE spill_g(k1 TEXT, k2 INT, rep TEXT, v INT);");
  Exec(session, "BEGIN;");
  {
    auto ins = Must(session.Prepare(Utf8View{"INSERT INTO spill_g VALUES(?1, ?2, ?3, ?4);"}));
    ASSERT_TRUE(ins.statement.has_value());
    for (int pass = 0; pass < 2; ++pass) {
      for (int i = 0; i < 400; ++i) {
        // Interleave reversed evens and forward odds so in-memory & spilled keys interleave in
        // sorted order across all 400 distinct groups {0..399}!
        const int g = (i % 2 == 0) ? (398 - i) : i;
        const std::string key = "grp_" + std::to_string(1000 + g) + "_" + std::string(32, 'x');
        const std::string rep = "rep_" + std::to_string(g) + "_p" + std::to_string(pass);
        ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Text(key)).has_value());
        ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Integer(g % 7)).has_value());
        ASSERT_TRUE(ins.statement->Bind(3, SqlValue::Text(rep)).has_value());
        ASSERT_TRUE(
            ins.statement->Bind(4, SqlValue::Integer(pass == 0 ? g : (g * 2 + 1))).has_value());
        ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
        ASSERT_TRUE(ins.statement->Reset().has_value());
      }
    }
    ASSERT_TRUE(ins.statement->Finalize().has_value());
  }
  Exec(session, "COMMIT;");

  const auto spill_rows = Query(session,
                                "SELECT k1, k2, rep, count(*), sum(v), min(v), max(v) "
                                "FROM spill_g GROUP BY k1, k2 ORDER BY k1 ASC, k2 ASC;");
  ASSERT_EQ(400U, spill_rows.size());
  for (int g = 0; g < 400; ++g) {
    const std::string expected_key = "grp_" + std::to_string(1000 + g) + "_" + std::string(32, 'x');
    EXPECT_EQ(expected_key, text_bytes(spill_rows[static_cast<std::size_t>(g)][0]));
    EXPECT_EQ(g % 7, spill_rows[static_cast<std::size_t>(g)][1].integer_value());
    const std::string_view rep = text_bytes(spill_rows[static_cast<std::size_t>(g)][2]);
    EXPECT_TRUE(rep == ("rep_" + std::to_string(g) + "_p0") ||
                rep == ("rep_" + std::to_string(g) + "_p1"));
    EXPECT_EQ(2, spill_rows[static_cast<std::size_t>(g)][3].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(g) * 3 + 1,
              spill_rows[static_cast<std::size_t>(g)][4].integer_value());
    EXPECT_EQ(g, spill_rows[static_cast<std::size_t>(g)][5].integer_value());
    EXPECT_EQ(g * 2 + 1, spill_rows[static_cast<std::size_t>(g)][6].integer_value());
  }

  // 6. Reverse numeric key insertion order (Real 1.0 inserted before Integer 1) merges cleanly.
  Exec(session, "CREATE TABLE rev_num(k, v INT);");
  Exec(session, "INSERT INTO rev_num VALUES (1.0, 10), (1, 20), (-0.0, 3), (0, 7);");
  const auto rev_rows =
      Query(session, "SELECT count(*), sum(v) FROM rev_num GROUP BY k ORDER BY k;");
  ASSERT_EQ(2U, rev_rows.size());
  EXPECT_EQ(2, rev_rows[0][0].integer_value());
  EXPECT_EQ(10, rev_rows[0][1].integer_value());
  EXPECT_EQ(2, rev_rows[1][0].integer_value());
  EXPECT_EQ(30, rev_rows[1][1].integer_value());

  // 7. NOCASE with embedded NUL bytes matches SQLite sqlite3StrNICmp (in-memory AND spilled).
  Exec(session, "CREATE TABLE nul_nc(k TEXT, v INT);");
  Exec(session,
       "INSERT INTO nul_nc VALUES "
       "(char(97, 0, 120), 10), (char(65, 0, 121), 20), (char(97, 0), 5);");
  const auto nul_mem =
      Query(session,
            "SELECT octet_length(k), count(*), sum(v) FROM nul_nc GROUP BY k COLLATE NOCASE "
            "ORDER BY k COLLATE NOCASE;");
  ASSERT_EQ(2U, nul_mem.size());
  EXPECT_EQ(2, nul_mem[0][0].integer_value());
  EXPECT_EQ(1, nul_mem[0][1].integer_value());
  EXPECT_EQ(5, nul_mem[0][2].integer_value());
  EXPECT_EQ(3, nul_mem[1][0].integer_value());
  EXPECT_EQ(2, nul_mem[1][1].integer_value());
  EXPECT_EQ(30, nul_mem[1][2].integer_value());

  // Force spill past 4 KiB then insert embedded-NUL NOCASE equivalents across the spill boundary!
  Exec(session, "CREATE TABLE nul_spill(k TEXT, v INT);");
  Exec(session, "BEGIN;");
  {
    auto ins = Must(session.Prepare(Utf8View{"INSERT INTO nul_spill VALUES(?1, ?2);"}));
    ASSERT_TRUE(ins.statement.has_value());
    const std::string k_mem_x = std::string("a") + '\0' + std::string(40, 'x');
    const std::string k_mem_y = std::string("A") + '\0' + std::string(40, 'y');
    ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Text(k_mem_x)).has_value());
    ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Integer(100)).has_value());
    ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
    ASSERT_TRUE(ins.statement->Reset().has_value());
    for (int i = 0; i < 120; ++i) {
      const std::string pad = "z_" + std::to_string(1000 + i) + "_" + std::string(40, 'p');
      ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Text(pad)).has_value());
      ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Integer(1)).has_value());
      ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
      ASSERT_TRUE(ins.statement->Reset().has_value());
    }
    // Insert equivalent NOCASE embedded-NUL key AFTER spill triggered: must hit in-memory group!
    ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Text(k_mem_y)).has_value());
    ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Integer(200)).has_value());
    ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
    ASSERT_TRUE(ins.statement->Reset().has_value());
    // Also insert a spilled pair of embedded-NUL NOCASE equivalents!
    const std::string k_sp_x = std::string("b") + '\0' + std::string(40, 'x');
    const std::string k_sp_y = std::string("B") + '\0' + std::string(40, 'y');
    ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Text(k_sp_x)).has_value());
    ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Integer(7)).has_value());
    ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
    ASSERT_TRUE(ins.statement->Reset().has_value());
    ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Text(k_sp_y)).has_value());
    ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Integer(8)).has_value());
    ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
    ASSERT_TRUE(ins.statement->Finalize().has_value());
  }
  Exec(session, "COMMIT;");
  const auto nul_sp = Query(session,
                            "SELECT count(*), sum(v) FROM nul_spill GROUP BY k COLLATE NOCASE "
                            "ORDER BY k COLLATE NOCASE;");
  ASSERT_EQ(122U, nul_sp.size());
  EXPECT_EQ(2, nul_sp[0][0].integer_value());
  EXPECT_EQ(300, nul_sp[0][1].integer_value());
  EXPECT_EQ(2, nul_sp[1][0].integer_value());
  EXPECT_EQ(15, nul_sp[1][1].integer_value());

  // 8. Subtype preservation under hybrid spill for JSON / JSONB aggregates & JSON group keys.
  Exec(session, "CREATE TABLE json_spill(k TEXT, v TEXT);");
  Exec(session, "BEGIN;");
  {
    auto ins = Must(session.Prepare(Utf8View{"INSERT INTO json_spill VALUES(?1, ?2);"}));
    ASSERT_TRUE(ins.statement.has_value());
    for (int i = 0; i < 150; ++i) {
      const std::string key = "jk_" + std::to_string(1000 + i) + "_" + std::string(36, 'j');
      ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Text(key)).has_value());
      ASSERT_TRUE(
          ins.statement->Bind(2, SqlValue::Text("[" + std::to_string(i) + "]")).has_value());
      ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
      ASSERT_TRUE(ins.statement->Reset().has_value());
    }
    ASSERT_TRUE(ins.statement->Finalize().has_value());
  }
  Exec(session, "COMMIT;");
  const auto json_sp =
      Query(session,
            "SELECT k, json_group_array(json(v)), json_group_object('a', json(v)), "
            "json(jsonb_group_array(jsonb(v))) FROM json_spill GROUP BY k ORDER BY k;");
  ASSERT_EQ(150U, json_sp.size());
  // Check both early (in-memory) and late (spilled to RecordSorter) groups preserve JSON subtype!
  EXPECT_EQ("[[0]]", text_bytes(json_sp[0][1]));
  EXPECT_EQ("{\"a\":[0]}", text_bytes(json_sp[0][2]));
  EXPECT_EQ("[[0]]", text_bytes(json_sp[0][3]));
  EXPECT_EQ("[[149]]", text_bytes(json_sp[149][1]));
  EXPECT_EQ("{\"a\":[149]}", text_bytes(json_sp[149][2]));
  EXPECT_EQ("[[149]]", text_bytes(json_sp[149][3]));

  // 9. LIMIT 1 early-stop error deferral matches SQLite 3.54.0 (SUM overflow & JSON BLOB on grp 2).
  Exec(session, "CREATE TABLE lim_err(k INT, v);");
  Exec(session, "INSERT INTO lim_err VALUES (1, 10), (2, 9223372036854775807), (2, 1);");
  const auto lim_sum = Query(session, "SELECT k, sum(v) FROM lim_err GROUP BY k LIMIT 1;");
  ASSERT_EQ(1U, lim_sum.size());
  EXPECT_EQ(1, lim_sum[0][0].integer_value());
  EXPECT_EQ(10, lim_sum[0][1].integer_value());

  Exec(session, "CREATE TABLE lim_blob(k INT, v);");
  Exec(session, "INSERT INTO lim_blob VALUES (1, 10), (2, X'01');");
  const auto lim_json =
      Query(session, "SELECT k, json_group_array(v) FROM lim_blob GROUP BY k LIMIT 1;");
  ASSERT_EQ(1U, lim_json.size());
  EXPECT_EQ(1, lim_json[0][0].integer_value());
  EXPECT_EQ("[10]", text_bytes(lim_json[0][1]));

  // 10. Streaming compound (mixing HashGroup + SortedGroup), joined GROUP BY, and ORDER BY LIMIT
  // ?1.
  const auto comp_rows = Query(session,
                               "SELECT k, sum(v) FROM rev_num GROUP BY k "
                               "UNION ALL "
                               "SELECT k, count(DISTINCT v) FROM rev_num GROUP BY k;");
  ASSERT_EQ(4U, comp_rows.size());
  EXPECT_EQ(10, comp_rows[0][1].integer_value());
  EXPECT_EQ(30, comp_rows[1][1].integer_value());
  EXPECT_EQ(2, comp_rows[2][1].integer_value());
  EXPECT_EQ(2, comp_rows[3][1].integer_value());

  Exec(session, "CREATE TABLE j_left(id INT, grp INT);");
  Exec(session, "CREATE TABLE j_right(id INT, val INT);");
  Exec(session, "INSERT INTO j_left VALUES (1, 10), (2, 10), (3, 20);");
  Exec(session, "INSERT INTO j_right VALUES (1, 5), (2, 7), (3, 9);");
  const auto join_grp = Query(session,
                              "SELECT l.grp, sum(r.val) FROM j_left l JOIN j_right r "
                              "ON l.id = r.id GROUP BY l.grp ORDER BY sum(r.val) DESC;");
  ASSERT_EQ(2U, join_grp.size());
  EXPECT_EQ(10, join_grp[0][0].integer_value());
  EXPECT_EQ(12, join_grp[0][1].integer_value());
  EXPECT_EQ(20, join_grp[1][0].integer_value());
  EXPECT_EQ(9, join_grp[1][1].integer_value());

  // Runtime LIMIT ?1 with outer ORDER BY sum(val) DESC: ?1 = 0 emits 0 rows, ?1 = 1 emits top row.
  auto dyn_lim = Must(session.Prepare(
      Utf8View{"SELECT l.grp, sum(r.val) FROM j_left l JOIN j_right r ON l.id = r.id "
               "GROUP BY l.grp ORDER BY sum(r.val) DESC LIMIT ?1;"}));
  ASSERT_TRUE(dyn_lim.statement.has_value());
  ASSERT_TRUE(dyn_lim.statement->Bind(1, SqlValue::Integer(0)).has_value());
  EXPECT_EQ(WriteStep::Done, Must(dyn_lim.statement->Step()));
  ASSERT_TRUE(dyn_lim.statement->Reset().has_value());
  ASSERT_TRUE(dyn_lim.statement->Bind(1, SqlValue::Integer(1)).has_value());
  EXPECT_EQ(WriteStep::Row, Must(dyn_lim.statement->Step()));
  EXPECT_EQ(10, dyn_lim.statement->row()[0].integer_value());
  EXPECT_EQ(12, dyn_lim.statement->row()[1].integer_value());
  EXPECT_EQ(WriteStep::Done, Must(dyn_lim.statement->Step()));
  ASSERT_TRUE(dyn_lim.statement->Finalize().has_value());

  // 11. Short-circuit FILTER predicates (OR/AND) and skipped FILTER-guarded arguments in HashGroup.
  const auto filter_sc =
      Query(session,
            "SELECT grp, "
            "count(*) FILTER (WHERE id > 0 OR abs(id - id - 9223372036854775807 - 1)), "
            "sum(abs(id - id - 9223372036854775807 - 1)) FILTER (WHERE id < 0) "
            "FROM j_left GROUP BY grp ORDER BY grp;");
  ASSERT_EQ(2U, filter_sc.size());
  EXPECT_EQ(10, filter_sc[0][0].integer_value());
  EXPECT_EQ(2, filter_sc[0][1].integer_value());
  EXPECT_EQ(SqlValueType::Null, filter_sc[0][2].type());
  EXPECT_EQ(20, filter_sc[1][0].integer_value());
  EXPECT_EQ(1, filter_sc[1][1].integer_value());
  EXPECT_EQ(SqlValueType::Null, filter_sc[1][2].type());
}

TEST(CoreExpressionsTest, HashJoinSemanticsDuplicatesLeftJoinSubtypesAndSpill) {
  const auto text_bytes = [](const SqlValue& value) -> std::string_view {
    const auto text = value.text_value();
    return text.has_value() ? text->bytes() : std::string_view{};
  };

  // Run the exact same suite in BOTH in-memory mode (:memory:) AND forced 4 KiB File spill!
  for (const bool force_spill : {false, true}) {
    SCOPED_TRACE(force_spill ? "spilled" : "in_memory");
    const TempDatabase run_db("hj_spilled");
    WriteSessionOptions opts;
    opts.temporary_storage = TemporaryStorageOptions{
        .mode = force_spill ? TemporaryStoreMode::File : TemporaryStoreMode::Memory,
        .sorter_memory_threshold = force_spill ? ByteCount{4096} : ByteCount{16U << 20U},
    };
    auto session = Must(
        WriteSession::Open(force_spill ? run_db.path().string() : std::string{":memory:"}, opts));

    // 1. Empty build / empty outer + INNER vs LEFT JOIN.
    Exec(session, "CREATE TABLE l_e(id INT, k INT);");
    Exec(session, "CREATE TABLE r_e(id INT, k INT, v INT);");
    Exec(session, "INSERT INTO l_e VALUES (1, 10), (2, 20);");
    EXPECT_TRUE(Query(session, "SELECT l.id, r.v FROM l_e l JOIN r_e r ON l.k = r.k;").empty());
    const auto left_empty =
        Query(session, "SELECT l.id, r.v FROM l_e l LEFT JOIN r_e r ON l.k = r.k ORDER BY l.id;");
    ASSERT_EQ(2U, left_empty.size());
    EXPECT_EQ(SqlValueType::Null, left_empty[0][1].type());
    EXPECT_EQ(SqlValueType::Null, left_empty[1][1].type());
    EXPECT_TRUE(Query(session, "SELECT r.id, l.id FROM r_e r JOIN l_e l ON r.k = l.k;").empty());

    // 2. Numeric equivalence (1 = 1.0, 0 = -0.0, INT64_MIN, INT64_MAX != 9223372036854775808.0)
    //    on BOTH int-only build table (FastIntSlot) AND mixed int/real build table!
    Exec(session, "CREATE TABLE n_int(id INT, k);");
    Exec(session, "CREATE TABLE n_probe(id INT, k);");
    Exec(session,
         "INSERT INTO n_int VALUES "
         "(1, -9223372036854775808), (2, 0), (3, 1), (4, 9223372036854775807);");
    Exec(session,
         "INSERT INTO n_probe VALUES "
         "(10, -9223372036854775808.0), (20, -0.0), (30, 1.0), "
         "(40, 9223372036854775808.0), (50, NULL);");
    // Pin n_int as the inner build table via LEFT JOIN so FastIntSlot int-only probing is
    // strictly exercised for 1.0/-0.0/INT64_MIN/INT64_MAX/NULL!
    const auto num_int_join = Query(
        session, "SELECT p.id, b.id FROM n_probe p LEFT JOIN n_int b ON b.k = p.k ORDER BY p.id;");
    ASSERT_EQ(5U, num_int_join.size());
    EXPECT_EQ(10, num_int_join[0][0].integer_value());
    EXPECT_EQ(1, num_int_join[0][1].integer_value());
    EXPECT_EQ(20, num_int_join[1][0].integer_value());
    EXPECT_EQ(2, num_int_join[1][1].integer_value());
    EXPECT_EQ(30, num_int_join[2][0].integer_value());
    EXPECT_EQ(3, num_int_join[2][1].integer_value());
    EXPECT_EQ(40, num_int_join[3][0].integer_value());
    EXPECT_EQ(SqlValueType::Null, num_int_join[3][1].type());
    EXPECT_EQ(50, num_int_join[4][0].integer_value());
    EXPECT_EQ(SqlValueType::Null, num_int_join[4][1].type());

    // Mixed int/real/NULL build table: '=' rejects NULL, 'IS' matches NULL IS NULL!
    Exec(session, "CREATE TABLE n_mix(id INT, k);");
    Exec(session, "INSERT INTO n_mix VALUES (1, 1.0), (2, -0.0), (3, NULL);");
    const auto mix_eq =
        Query(session, "SELECT p.id, b.id FROM n_probe p JOIN n_mix b ON p.k = b.k ORDER BY p.id;");
    ASSERT_EQ(2U, mix_eq.size());
    EXPECT_EQ(20, mix_eq[0][0].integer_value());
    EXPECT_EQ(30, mix_eq[1][0].integer_value());
    const auto mix_is = Query(
        session, "SELECT p.id, b.id FROM n_probe p JOIN n_mix b ON p.k IS b.k ORDER BY p.id;");
    ASSERT_EQ(3U, mix_is.size());
    EXPECT_EQ(50, mix_is[2][0].integer_value());
    EXPECT_EQ(3, mix_is[2][1].integer_value());

    // 3. NOCASE with embedded NULs + RTRIM + duplicates in build scan order + JSON subtype across
    //    150 padded rows (exceeds 4 KiB budget when force_spill == true!).
    Exec(session, "CREATE TABLE j_build(seq INT, k TEXT, v TEXT);");
    Exec(session, "CREATE TABLE j_outer(id INT, k TEXT);");
    Exec(session, "BEGIN;");
    {
      auto ins = Must(session.Prepare(Utf8View{"INSERT INTO j_build VALUES(?1, ?2, ?3);"}));
      ASSERT_TRUE(ins.statement.has_value());
      const std::string nul_a = std::string("a") + '\0' + std::string(40, 'x');
      const std::string nul_short = std::string("a") + '\0';
      // Two duplicate build rows for embedded-NUL key to test exact build-order duplicate chain!
      ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Integer(1)).has_value());
      ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Text(nul_a)).has_value());
      ASSERT_TRUE(ins.statement->Bind(3, SqlValue::Text("[1]")).has_value());
      ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
      ASSERT_TRUE(ins.statement->Reset().has_value());
      ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Integer(2)).has_value());
      ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Text(nul_a)).has_value());
      ASSERT_TRUE(ins.statement->Bind(3, SqlValue::Text("[2]")).has_value());
      ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
      ASSERT_TRUE(ins.statement->Reset().has_value());
      ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Integer(3)).has_value());
      ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Text(nul_short)).has_value());
      ASSERT_TRUE(ins.statement->Bind(3, SqlValue::Text("[3]")).has_value());
      ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
      ASSERT_TRUE(ins.statement->Reset().has_value());
      for (int i = 0; i < 150; ++i) {
        const std::string k = "key_" + std::to_string(1000 + i) + "_" + std::string(36, 'p');
        ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Integer(100 + i)).has_value());
        ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Text(k)).has_value());
        ASSERT_TRUE(
            ins.statement->Bind(3, SqlValue::Text("[" + std::to_string(i) + "]")).has_value());
        ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
        ASSERT_TRUE(ins.statement->Reset().has_value());
      }
      ASSERT_TRUE(ins.statement->Finalize().has_value());
    }
    {
      auto ins = Must(session.Prepare(Utf8View{"INSERT INTO j_outer VALUES(?1, ?2);"}));
      ASSERT_TRUE(ins.statement.has_value());
      const std::string nul_probe = std::string("A") + '\0' + std::string(40, 'y');
      ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Integer(1)).has_value());
      ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Text(nul_probe)).has_value());
      ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
      ASSERT_TRUE(ins.statement->Reset().has_value());
      const std::string last_k = "KEY_1149_" + std::string(36, 'P');
      ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Integer(2)).has_value());
      ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Text(last_k)).has_value());
      ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
      ASSERT_TRUE(ins.statement->Reset().has_value());
      ASSERT_TRUE(ins.statement->Bind(1, SqlValue::Integer(3)).has_value());
      ASSERT_TRUE(ins.statement->Bind(2, SqlValue::Text("no_match")).has_value());
      ASSERT_EQ(WriteStep::Done, Must(ins.statement->Step()));
      ASSERT_TRUE(ins.statement->Finalize().has_value());
    }
    Exec(session, "COMMIT;");

    const auto nc_join = Query(session,
                               "SELECT o.id, b.seq, json_array(json(b.v)) "
                               "FROM j_outer o LEFT JOIN j_build b ON b.k = o.k COLLATE NOCASE;");
    ASSERT_EQ(4U, nc_join.size());
    EXPECT_EQ(1, nc_join[0][0].integer_value());
    EXPECT_EQ(1, nc_join[0][1].integer_value());
    EXPECT_EQ("[[1]]", text_bytes(nc_join[0][2]));
    EXPECT_EQ(1, nc_join[1][0].integer_value());
    EXPECT_EQ(2, nc_join[1][1].integer_value());
    EXPECT_EQ("[[2]]", text_bytes(nc_join[1][2]));
    EXPECT_EQ(2, nc_join[2][0].integer_value());
    EXPECT_EQ(249, nc_join[2][1].integer_value());
    EXPECT_EQ("[[149]]", text_bytes(nc_join[2][2]));
    EXPECT_EQ(3, nc_join[3][0].integer_value());
    EXPECT_EQ(SqlValueType::Null, nc_join[3][1].type());
    EXPECT_EQ("[null]", text_bytes(nc_join[3][2]));

    // 4. RTRIM + multi-key + 3-way JOIN + HashGroup + EXPLAIN verification.
    Exec(session, "CREATE TABLE rt_a(k1 TEXT, k2 INT, v INT);");
    Exec(session, "CREATE TABLE rt_b(k1 TEXT, k2 INT, grp INT, w INT);");
    Exec(session, "CREATE TABLE rt_c(grp INT, z INT);");
    Exec(session, "INSERT INTO rt_a VALUES ('ab  ', 1, 10), ('ab', 1, 20), ('cd', 2, 30);");
    Exec(session, "INSERT INTO rt_b VALUES ('ab', 1, 7, 5), ('cd   ', 2, 8, 9);");
    Exec(session, "INSERT INTO rt_c VALUES (7, 100), (8, 200);");
    const auto three_way =
        Query(session,
              "SELECT b.grp, count(*), sum(a.v + b.w + c.z) "
              "FROM rt_a a JOIN rt_b b ON b.k1 = a.k1 COLLATE RTRIM AND b.k2 = a.k2 "
              "JOIN rt_c c ON c.grp = b.grp GROUP BY b.grp ORDER BY b.grp;");
    ASSERT_EQ(2U, three_way.size());
    EXPECT_EQ(7, three_way[0][0].integer_value());
    EXPECT_EQ(2, three_way[0][1].integer_value());
    EXPECT_EQ(240, three_way[0][2].integer_value());
    EXPECT_EQ(8, three_way[1][0].integer_value());
    EXPECT_EQ(1, three_way[1][1].integer_value());
    EXPECT_EQ(239, three_way[1][2].integer_value());

    const auto explain = Query(
        session, "EXPLAIN SELECT a.v, b.w FROM rt_a a JOIN rt_b b ON b.k1 = a.k1 AND b.k2 = a.k2;");
    bool saw_open_hj = false;
    bool saw_probe_hj = false;
    for (const auto& r : explain) {
      if (r.size() >= 2U && r[1].type() == SqlValueType::Text) {
        if (text_bytes(r[1]) == "open_hash_join") {
          saw_open_hj = true;
        } else if (text_bytes(r[1]) == "probe_hash_join") {
          saw_probe_hj = true;
        }
      }
    }
    EXPECT_TRUE(saw_open_hj);
    EXPECT_TRUE(saw_probe_hj);

    // 5. Correlated native UNION scalar & EXISTS subqueries referencing outer HashJoin column
    //    and rowid (cross-coroutine ReadHashJoinField capture).
    const auto corr_union =
        Query(session,
              "SELECT a.v, b.grp, "
              "(SELECT c.z FROM rt_c c WHERE c.grp = b.grp "
              " UNION "
              " SELECT b.rowid FROM rt_c c WHERE c.grp = b.grp "
              " ORDER BY 1 LIMIT 1), "
              "EXISTS(SELECT 1 FROM rt_c c WHERE c.grp = b.grp "
              "       UNION "
              "       SELECT 1 FROM rt_c d WHERE d.grp = b.grp) "
              "FROM rt_a a CROSS JOIN rt_b b ON b.k1 = a.k1 COLLATE RTRIM AND b.k2 = a.k2 "
              "ORDER BY a.v;");
    ASSERT_EQ(3U, corr_union.size());
    EXPECT_EQ(10, corr_union[0][0].integer_value());
    EXPECT_EQ(7, corr_union[0][1].integer_value());
    EXPECT_EQ(1, corr_union[0][2].integer_value());  // min(100, b.rowid=1)
    EXPECT_EQ(1, corr_union[0][3].integer_value());
    EXPECT_EQ(20, corr_union[1][0].integer_value());
    EXPECT_EQ(7, corr_union[1][1].integer_value());
    EXPECT_EQ(1, corr_union[1][2].integer_value());
    EXPECT_EQ(1, corr_union[1][3].integer_value());
    EXPECT_EQ(30, corr_union[2][0].integer_value());
    EXPECT_EQ(8, corr_union[2][1].integer_value());
    EXPECT_EQ(2, corr_union[2][2].integer_value());  // min(200, b.rowid=2)
    EXPECT_EQ(1, corr_union[2][3].integer_value());
  }
}

TEST(CoreExpressionsTest, SingleGroupOrderedAggregateAndOrderedJoinFastPaths) {
  TempDatabase db{"single-group-ordered-agg"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  Exec(session,
       "CREATE TABLE items(id INTEGER PRIMARY KEY, grp INTEGER, tag TEXT COLLATE NOCASE, "
       "val INTEGER, label TEXT);");
  Exec(session, "CREATE INDEX idx_items_grp_val ON items(grp, val);");
  Exec(session, "CREATE INDEX idx_items_tag ON items(tag COLLATE NOCASE);");
  Exec(session, "CREATE TABLE groups(id INTEGER PRIMARY KEY, gname TEXT);");
  Exec(session, "CREATE TABLE owners(id INTEGER PRIMARY KEY, oname TEXT);");
  Exec(session, "INSERT INTO groups VALUES (1, 'g1'), (2, 'g2');");
  Exec(session, "INSERT INTO owners VALUES (10, 'o10'), (20, 'o20'), (30, 'o30');");
  Exec(session,
       "INSERT INTO items VALUES "
       "(1, 1, 'Alpha', 10, 'first'), "
       "(2, 1, 'alpha', 30, 'max_row'), "
       "(3, 1, 'ALPHA', 20, 'mid'), "
       "(4, 2, 'Beta',  50, 'solo'), "
       "(5, NULL, 'NullA', 7, 'n1'), "
       "(6, NULL, 'NullB', 9, 'n2');");

  // 0 matching rows -> GROUP BY returns 0 rows (not 1 global row).
  const auto empty_grp =
      Query(session, "SELECT grp, COUNT(*), SUM(val) FROM items WHERE grp = 999 GROUP BY grp;");
  EXPECT_TRUE(empty_grp.empty());

  // Multi-row single-group with HAVING true and HAVING false, plus CTE flattening reuse.
  for (int rep = 0; rep < 3; ++rep) {
    const auto hit =
        Query(session,
              "WITH sub AS (SELECT grp, val FROM items WHERE grp = 1) "
              "SELECT grp, SUM(val), COUNT(*) FROM sub GROUP BY grp HAVING COUNT(*) > 2;");
    ASSERT_EQ(1U, hit.size());
    EXPECT_EQ(1, hit[0][0].integer_value());
    EXPECT_EQ(60, hit[0][1].integer_value());
    EXPECT_EQ(3, hit[0][2].integer_value());

    const auto filtered =
        Query(session,
              "WITH sub AS (SELECT grp, val FROM items WHERE grp = 1) "
              "SELECT grp, SUM(val), COUNT(*) FROM sub GROUP BY grp HAVING COUNT(*) > 5;");
    EXPECT_TRUE(filtered.empty());
  }

  // Bare-column representative controller (MAX(val) picks label from matching row).
  const auto rep_max =
      Query(session, "SELECT grp, MAX(val), label FROM items WHERE grp = 1 GROUP BY grp;");
  ASSERT_EQ(1U, rep_max.size());
  EXPECT_EQ(1, rep_max[0][0].integer_value());
  EXPECT_EQ(30, rep_max[0][1].integer_value());
  ASSERT_EQ(SqlValueType::Text, rep_max[0][2].type());
  EXPECT_EQ("max_row", rep_max[0][2].text_value()->bytes());

  // NULL equality group (WHERE grp IS NULL GROUP BY grp).
  const auto null_grp =
      Query(session, "SELECT grp, COUNT(*), SUM(val) FROM items WHERE grp IS NULL GROUP BY grp;");
  ASSERT_EQ(1U, null_grp.size());
  EXPECT_EQ(SqlValueType::Null, null_grp[0][0].type());
  EXPECT_EQ(2, null_grp[0][1].integer_value());
  EXPECT_EQ(16, null_grp[0][2].integer_value());

  // NOCASE indexed equality + NOCASE GROUP BY collapses 'Alpha'/'alpha'/'ALPHA' into one group.
  const auto nocase_grp = Query(
      session,
      "SELECT COUNT(*), SUM(val) FROM items WHERE tag = 'alpha' GROUP BY tag COLLATE NOCASE;");
  ASSERT_EQ(1U, nocase_grp.size());
  EXPECT_EQ(3, nocase_grp[0][0].integer_value());
  EXPECT_EQ(60, nocase_grp[0][1].integer_value());

  // NOCASE equality + BINARY GROUP BY must NOT collapse distinct-case tags into one group.
  const auto binary_grp = Query(session,
                                "SELECT tag, COUNT(*) FROM items WHERE tag = 'alpha' "
                                "GROUP BY tag COLLATE BINARY ORDER BY tag COLLATE BINARY;");
  ASSERT_EQ(3U, binary_grp.size());
  EXPECT_EQ("ALPHA", binary_grp[0][0].text_value()->bytes());
  EXPECT_EQ("Alpha", binary_grp[1][0].text_value()->bytes());
  EXPECT_EQ("alpha", binary_grp[2][0].text_value()->bytes());

  // Single-group FILTER on MAX representative and COUNT(DISTINCT val).
  const auto filter_distinct =
      Query(session,
            "SELECT grp, MAX(val) FILTER (WHERE val < 30), label, COUNT(DISTINCT val) "
            "FROM items WHERE grp = 1 GROUP BY grp;");
  ASSERT_EQ(1U, filter_distinct.size());
  EXPECT_EQ(1, filter_distinct[0][0].integer_value());
  EXPECT_EQ(20, filter_distinct[0][1].integer_value());
  ASSERT_EQ(SqlValueType::Text, filter_distinct[0][2].type());
  EXPECT_EQ("mid", filter_distinct[0][2].text_value()->bytes());
  EXPECT_EQ(3, filter_distinct[0][3].integer_value());

  // 3-way join where Pass-1 winner already satisfies ORDER BY (idx_items_grp_val reversed).
  const auto joined = Query(session,
                            "SELECT i.id, g.gname, o.oname, i.val FROM items i "
                            "JOIN groups g ON g.id = i.grp JOIN owners o ON o.id = i.val "
                            "WHERE i.grp = 1 ORDER BY i.val DESC LIMIT 2;");
  ASSERT_EQ(2U, joined.size());
  EXPECT_EQ(2, joined[0][0].integer_value());
  EXPECT_EQ(30, joined[0][3].integer_value());
  EXPECT_EQ(3, joined[1][0].integer_value());
  EXPECT_EQ(20, joined[1][3].integer_value());

  // Multi-table join with both a covering unordered index and a selective ordered index
  // (verifies Pass-2 ordered DP is not skipped on non-Pareto intermediate dominance).
  Exec(session,
       "CREATE TABLE t_dom_a(id INTEGER PRIMARY KEY, ord_col INTEGER, cov_col INTEGER, "
       "join_k INTEGER);");
  Exec(session, "CREATE TABLE t_dom_b(id INTEGER PRIMARY KEY, val TEXT);");
  Exec(session, "CREATE INDEX idx_dom_a_cov ON t_dom_a(cov_col, join_k, ord_col);");
  Exec(session, "CREATE INDEX idx_dom_a_ord ON t_dom_a(ord_col, join_k);");
  Exec(session, "INSERT INTO t_dom_b VALUES (1, 'x'), (2, 'y'), (3, 'z');");
  Exec(session, "INSERT INTO t_dom_a VALUES (1, 30, 1, 1), (2, 10, 1, 2), (3, 20, 1, 3);");
  const auto dom_rows = Query(session,
                              "SELECT a.ord_col, b.val FROM t_dom_a a "
                              "JOIN t_dom_b b ON b.id = a.join_k "
                              "WHERE a.cov_col = 1 ORDER BY a.ord_col ASC;");
  ASSERT_EQ(3U, dom_rows.size());
  EXPECT_EQ(10, dom_rows[0][0].integer_value());
  EXPECT_EQ("y", dom_rows[0][1].text_value()->bytes());
  EXPECT_EQ(20, dom_rows[1][0].integer_value());
  EXPECT_EQ("z", dom_rows[1][1].text_value()->bytes());
  EXPECT_EQ(30, dom_rows[2][0].integer_value());
  EXPECT_EQ("x", dom_rows[2][1].text_value()->bytes());

  // RecycledProgramStorage DML move-reuse with non-SSO table name (> 32 bytes).
  Exec(
      session,
      "CREATE TABLE very_long_table_name_exceeding_sso_buffer_capacity_xyz(id INTEGER PRIMARY KEY, "
      "v INTEGER);");
  for (int i = 1; i <= 3; ++i) {
    Exec(session, "INSERT INTO very_long_table_name_exceeding_sso_buffer_capacity_xyz VALUES (" +
                      std::to_string(i) + ", " + std::to_string(i * 10) + ");");
  }
  const auto long_dml =
      Query(session,
            "SELECT COUNT(*), SUM(v) FROM very_long_table_name_exceeding_sso_buffer_capacity_xyz;");
  ASSERT_EQ(1U, long_dml.size());
  EXPECT_EQ(3, long_dml[0][0].integer_value());
  EXPECT_EQ(60, long_dml[0][1].integer_value());
}
}  // namespace
}  // namespace modern_sqlite
