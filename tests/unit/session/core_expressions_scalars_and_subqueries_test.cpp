#include "tests/unit/session/core_expressions_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace core_expressions_test_support;

TEST(CoreExpressionsTest, CastConvertsAllStorageClassesAndTypeNamesEndToEnd) {
  TempDatabase db{"cast-types"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  const auto rows = Query(session,
                          "SELECT "
                          "CAST('123abc' AS INTEGER), "
                          "CAST('12.75xyz' AS REAL), "
                          "CAST(42 AS TEXT), "
                          "typeof(CAST(42 AS TEXT)), "
                          "hex(CAST('AB' AS BLOB)), "
                          "typeof(CAST('AB' AS BLOB)), "
                          "CAST(X'616263' AS TEXT), "
                          "CAST('42' AS UNSIGNED BIG INT), "
                          "typeof(CAST('42' AS VARCHAR(20))), "
                          "CAST('12.5' AS DECIMAL(10, 2)), "
                          "typeof(CAST(NULL AS INTEGER))");
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(11U, rows[0].size());
  EXPECT_EQ(123, *rows[0][0].integer_value());
  EXPECT_DOUBLE_EQ(12.75, *rows[0][1].real_value());
  EXPECT_EQ("42", rows[0][2].text_value()->bytes());
  EXPECT_EQ("text", rows[0][3].text_value()->bytes());
  EXPECT_EQ("4142", rows[0][4].text_value()->bytes());
  EXPECT_EQ("blob", rows[0][5].text_value()->bytes());
  EXPECT_EQ("abc", rows[0][6].text_value()->bytes());
  EXPECT_EQ(42, *rows[0][7].integer_value());
  EXPECT_EQ("text", rows[0][8].text_value()->bytes());
  EXPECT_DOUBLE_EQ(12.5, *rows[0][9].real_value());
  EXPECT_EQ("null", rows[0][10].text_value()->bytes());
}

TEST(CoreExpressionsTest, CastWorksWithTablesCollationClearingAndAggregates) {
  TempDatabase db{"cast-table"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, raw TEXT)");
  Exec(session, "INSERT INTO t VALUES (1, '10')");
  Exec(session, "INSERT INTO t VALUES (2, '2')");
  Exec(session, "INSERT INTO t VALUES (3, 'AbC')");

  const auto sorted =
      Query(session,
            "SELECT id, CAST(raw AS INTEGER) FROM t WHERE id <= 2 ORDER BY CAST(raw AS INTEGER)");
  ASSERT_EQ(2U, sorted.size());
  EXPECT_EQ(2, *sorted[0][0].integer_value());
  EXPECT_EQ(2, *sorted[0][1].integer_value());
  EXPECT_EQ(1, *sorted[1][0].integer_value());
  EXPECT_EQ(10, *sorted[1][1].integer_value());

  // CAST preserves operand collation in SQLite (sqlite3ExprCollSeq).
  const auto cmp =
      Query(session,
            "SELECT (raw COLLATE NOCASE) = 'abc', CAST(raw COLLATE NOCASE AS TEXT) = 'abc', "
            "CAST(raw COLLATE NOCASE AS BLOB) = CAST('abc' AS BLOB) FROM t WHERE id = 3");
  ASSERT_EQ(1U, cmp.size());
  EXPECT_EQ(1, *cmp[0][0].integer_value());
  EXPECT_EQ(1, *cmp[0][1].integer_value());
  EXPECT_EQ(0, *cmp[0][2].integer_value());

  const auto agg =
      Query(session, "SELECT CAST(SUM(CAST(raw AS INTEGER)) AS TEXT) FROM t WHERE id <= 2");
  ASSERT_EQ(1U, agg.size());
  EXPECT_EQ("12", agg[0][0].text_value()->bytes());
}

TEST(CoreExpressionsTest, CastRejectsMalformedSyntax) {
  EXPECT_FALSE(ParseOne(Utf8View{"SELECT CAST(1 AS )"}).has_value());
  EXPECT_FALSE(ParseOne(Utf8View{"SELECT CAST(1 TEXT)"}).has_value());
  EXPECT_FALSE(ParseOne(Utf8View{"SELECT CAST(AS TEXT)"}).has_value());
  EXPECT_FALSE(ParseOne(Utf8View{"SELECT CAST"}).has_value());
}

TEST(CoreExpressionsTest, NewScalarFunctionsWorkEndToEndInSqlQueries) {
  TempDatabase db{"scalar-funcs"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE docs(id INTEGER PRIMARY KEY, body TEXT, score REAL)");
  Exec(session, "INSERT INTO docs VALUES (1, '  hello world  ', 3.14159)");

  const auto rows = Query(session,
                          "SELECT "
                          "trim(body), "
                          "substr(trim(body), 7, 5), "
                          "replace(trim(body), 'world', 'sqlite'), "
                          "instr(trim(body), 'world'), "
                          "round(score, 2), "
                          "quote(trim(body)), "
                          "hex(zeroblob(2)), "
                          "unicode('A'), "
                          "char(79, 75), "
                          "octet_length(trim(body)) "
                          "FROM docs");
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(10U, rows[0].size());
  EXPECT_EQ("hello world", rows[0][0].text_value()->bytes());
  EXPECT_EQ("world", rows[0][1].text_value()->bytes());
  EXPECT_EQ("hello sqlite", rows[0][2].text_value()->bytes());
  EXPECT_EQ(7, *rows[0][3].integer_value());
  EXPECT_DOUBLE_EQ(3.14, *rows[0][4].real_value());
  EXPECT_EQ("'hello world'", rows[0][5].text_value()->bytes());
  EXPECT_EQ("0000", rows[0][6].text_value()->bytes());
  EXPECT_EQ(65, *rows[0][7].integer_value());
  EXPECT_EQ("OK", rows[0][8].text_value()->bytes());
  EXPECT_EQ(11, *rows[0][9].integer_value());
}

TEST(CoreExpressionsTest, IsNullNotNullAndBetweenMatchSQLiteSemantics) {
  TempDatabase db{"between-nulltest"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  const auto null_tests =
      Query(session,
            "SELECT 1 ISNULL, NULL ISNULL, 1 NOTNULL, NULL NOTNULL, 1 NOT NULL, NULL NOT NULL, "
            "1 ISNULL ISNULL");
  ASSERT_EQ(1U, null_tests.size());
  EXPECT_EQ(0, *null_tests[0][0].integer_value());
  EXPECT_EQ(1, *null_tests[0][1].integer_value());
  EXPECT_EQ(1, *null_tests[0][2].integer_value());
  EXPECT_EQ(0, *null_tests[0][3].integer_value());
  EXPECT_EQ(1, *null_tests[0][4].integer_value());
  EXPECT_EQ(0, *null_tests[0][5].integer_value());
  EXPECT_EQ(0, *null_tests[0][6].integer_value());

  const auto between_basic = Query(session,
                                   "SELECT "
                                   "5 BETWEEN 1 AND 10, "
                                   "5 BETWEEN 5 AND 5, "
                                   "5 BETWEEN 6 AND 10, "
                                   "5 BETWEEN 10 AND 1, "
                                   "5 NOT BETWEEN 1 AND 10, "
                                   "5 NOT BETWEEN 6 AND 10, "
                                   "1 BETWEEN 0 AND 2 AND 1, "
                                   "1 BETWEEN 2 AND 3 = 0");
  ASSERT_EQ(1U, between_basic.size());
  EXPECT_EQ(1, *between_basic[0][0].integer_value());
  EXPECT_EQ(1, *between_basic[0][1].integer_value());
  EXPECT_EQ(0, *between_basic[0][2].integer_value());
  EXPECT_EQ(0, *between_basic[0][3].integer_value());
  EXPECT_EQ(0, *between_basic[0][4].integer_value());
  EXPECT_EQ(1, *between_basic[0][5].integer_value());
  EXPECT_EQ(1, *between_basic[0][6].integer_value());
  EXPECT_EQ(1, *between_basic[0][7].integer_value());

  // 3-valued NULL semantics for BETWEEN and NOT BETWEEN.
  const auto between_nulls = Query(session,
                                   "SELECT "
                                   "5 BETWEEN NULL AND 3, "
                                   "5 BETWEEN NULL AND 10, "
                                   "5 BETWEEN 1 AND NULL, "
                                   "5 BETWEEN 10 AND NULL, "
                                   "5 NOT BETWEEN NULL AND 3, "
                                   "5 NOT BETWEEN NULL AND 10, "
                                   "5 NOT BETWEEN 1 AND NULL, "
                                   "5 NOT BETWEEN 10 AND NULL, "
                                   "NULL BETWEEN 1 AND 10, "
                                   "NULL NOT BETWEEN 1 AND 10");
  ASSERT_EQ(1U, between_nulls.size());
  EXPECT_EQ(0, *between_nulls[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Null, between_nulls[0][1].type());
  EXPECT_EQ(SqlValueType::Null, between_nulls[0][2].type());
  EXPECT_EQ(0, *between_nulls[0][3].integer_value());
  EXPECT_EQ(1, *between_nulls[0][4].integer_value());
  EXPECT_EQ(SqlValueType::Null, between_nulls[0][5].type());
  EXPECT_EQ(SqlValueType::Null, between_nulls[0][6].type());
  EXPECT_EQ(1, *between_nulls[0][7].integer_value());
  EXPECT_EQ(SqlValueType::Null, between_nulls[0][8].type());
  EXPECT_EQ(SqlValueType::Null, between_nulls[0][9].type());

  // Collation propagation and WHERE filtering on real table rows.
  const auto collations = Query(
      session,
      "SELECT 'b' COLLATE NOCASE BETWEEN 'A' AND 'C', 'b' BETWEEN 'A' COLLATE NOCASE AND 'C'");
  ASSERT_EQ(1U, collations.size());
  EXPECT_EQ(1, *collations[0][0].integer_value());
  EXPECT_EQ(0, *collations[0][1].integer_value());

  Exec(session, "CREATE TABLE nums(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(session, "INSERT INTO nums VALUES (1, NULL)");
  Exec(session, "INSERT INTO nums VALUES (2, 5)");
  Exec(session, "INSERT INTO nums VALUES (3, 15)");
  Exec(session, "INSERT INTO nums VALUES (4, 25)");

  const auto filtered = Query(session, "SELECT id FROM nums WHERE v BETWEEN 5 AND 20 ORDER BY id");
  ASSERT_EQ(2U, filtered.size());
  EXPECT_EQ(2, *filtered[0][0].integer_value());
  EXPECT_EQ(3, *filtered[1][0].integer_value());

  const auto nulls_only = Query(session, "SELECT id FROM nums WHERE v ISNULL");
  ASSERT_EQ(1U, nulls_only.size());
  EXPECT_EQ(1, *nulls_only[0][0].integer_value());

  const auto non_nulls = Query(session, "SELECT COUNT(*) FROM nums WHERE v NOTNULL");
  ASSERT_EQ(1U, non_nulls.size());
  EXPECT_EQ(3, *non_nulls[0][0].integer_value());
}

TEST(CoreExpressionsTest, SearchedAndSimpleCaseMatchSQLiteSemanticsAndShortCircuit) {
  TempDatabase db{"case-expr"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  const auto searched = Query(session,
                              "SELECT "
                              "CASE WHEN 1 THEN 10 ELSE 20 END, "
                              "CASE WHEN 0 THEN 10 WHEN NULL THEN 20 ELSE 30 END, "
                              "CASE WHEN 0 THEN 10 END, "
                              "CASE WHEN 1 THEN 42 ELSE abs(-9223372036854775808) END, "
                              "CASE WHEN 0 THEN abs(-9223372036854775808) WHEN 1 THEN 99 END");
  ASSERT_EQ(1U, searched.size());
  EXPECT_EQ(10, *searched[0][0].integer_value());
  EXPECT_EQ(30, *searched[0][1].integer_value());
  EXPECT_EQ(SqlValueType::Null, searched[0][2].type());
  EXPECT_EQ(42, *searched[0][3].integer_value());
  EXPECT_EQ(99, *searched[0][4].integer_value());

  const auto simple = Query(session,
                            "SELECT "
                            "CASE 2 WHEN 1 THEN 'a' WHEN 2 THEN 'b' ELSE 'c' END, "
                            "CASE NULL WHEN NULL THEN 'matched' ELSE 'else' END, "
                            "CASE NULL WHEN 1 THEN 'one' END, "
                            "CASE 'a' COLLATE NOCASE WHEN 'A' THEN 1 ELSE 0 END, "
                            "CASE 'a' WHEN 'A' COLLATE NOCASE THEN 1 ELSE 0 END, "
                            "CASE 1 WHEN 1 THEN 42 ELSE abs(-9223372036854775808) END, "
                            "CASE 1 WHEN 1 THEN 10 WHEN abs(-9223372036854775808) THEN 20 END");
  ASSERT_EQ(1U, simple.size());
  EXPECT_EQ("b", simple[0][0].text_value()->bytes());
  EXPECT_EQ("else", simple[0][1].text_value()->bytes());
  EXPECT_EQ(SqlValueType::Null, simple[0][2].type());
  EXPECT_EQ(1, *simple[0][3].integer_value());
  EXPECT_EQ(1, *simple[0][4].integer_value());
  EXPECT_EQ(42, *simple[0][5].integer_value());
  EXPECT_EQ(10, *simple[0][6].integer_value());

  // Nested CASE + table rows + GROUP BY.
  Exec(session, "CREATE TABLE scores(id INTEGER PRIMARY KEY, pts INTEGER)");
  Exec(session, "INSERT INTO scores VALUES (1, 95)");
  Exec(session, "INSERT INTO scores VALUES (2, 75)");
  Exec(session, "INSERT INTO scores VALUES (3, 45)");
  Exec(session, "INSERT INTO scores VALUES (4, NULL)");

  const auto grades = Query(session,
                            "SELECT id, "
                            "CASE WHEN pts ISNULL THEN 'N/A' "
                            "     WHEN pts >= 90 THEN 'A' "
                            "     WHEN pts BETWEEN 60 AND 89 THEN 'B' "
                            "     ELSE CASE pts WHEN 45 THEN 'F+' ELSE 'F' END "
                            "END AS grade "
                            "FROM scores ORDER BY id");
  ASSERT_EQ(4U, grades.size());
  EXPECT_EQ("A", grades[0][1].text_value()->bytes());
  EXPECT_EQ("B", grades[1][1].text_value()->bytes());
  EXPECT_EQ("F+", grades[2][1].text_value()->bytes());
  EXPECT_EQ("N/A", grades[3][1].text_value()->bytes());

  EXPECT_FALSE(ParseOne(Utf8View{"SELECT CASE END"}).has_value());
  EXPECT_FALSE(ParseOne(Utf8View{"SELECT CASE 1 END"}).has_value());
  EXPECT_FALSE(ParseOne(Utf8View{"SELECT CASE WHEN 1 THEN 2"}).has_value());
  EXPECT_FALSE(ParseOne(Utf8View{"SELECT CASE WHEN 1 2 END"}).has_value());
}

TEST(CoreExpressionsTest, LikeAndGlobOperatorsAndFunctionsMatchSQLite) {
  TempDatabase db{"like-glob"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  const auto rows = Query(session,
                          "SELECT "
                          "'Hello' LIKE 'h%o', "
                          "'Hello' LIKE 'h_llo', "
                          "'Hello' NOT LIKE 'x%', "
                          "'\xE2\x82\xAC' LIKE '_', "
                          "like('a!%b', 'a%b', '!'), "
                          "like('a!%b', 'axxxb', '!'), "
                          "like('a!_b', 'a_b', '!'), "
                          "like('a!_b', 'axb', '!'), "
                          "'Hello' GLOB 'H*o', "
                          "'Hello' GLOB 'h*o', "
                          "'cat' GLOB '[a-c]?t', "
                          "'dog' GLOB '[^a-c]*', "
                          "'Hello' NOT GLOB 'h*', "
                          "typeof(NULL LIKE 'a%'), "
                          "typeof('a' LIKE NULL), "
                          "typeof(NULL NOT LIKE 'a%')");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, *rows[0][0].integer_value());
  EXPECT_EQ(1, *rows[0][1].integer_value());
  EXPECT_EQ(1, *rows[0][2].integer_value());
  EXPECT_EQ(1, *rows[0][3].integer_value());
  EXPECT_EQ(1, *rows[0][4].integer_value());
  EXPECT_EQ(0, *rows[0][5].integer_value());
  EXPECT_EQ(1, *rows[0][6].integer_value());
  EXPECT_EQ(0, *rows[0][7].integer_value());
  EXPECT_EQ(1, *rows[0][8].integer_value());
  EXPECT_EQ(0, *rows[0][9].integer_value());
  EXPECT_EQ(1, *rows[0][10].integer_value());
  EXPECT_EQ(1, *rows[0][11].integer_value());
  EXPECT_EQ(1, *rows[0][12].integer_value());
  EXPECT_EQ("null", rows[0][13].text_value()->bytes());
  EXPECT_EQ("null", rows[0][14].text_value()->bytes());
  EXPECT_EQ("null", rows[0][15].text_value()->bytes());

  Exec(session, "CREATE TABLE words(id INTEGER PRIMARY KEY, w TEXT)");
  Exec(session, "INSERT INTO words VALUES (1, 'Apple')");
  Exec(session, "INSERT INTO words VALUES (2, 'apricot')");
  Exec(session, "INSERT INTO words VALUES (3, 'Banana')");

  const auto liked = Query(session, "SELECT id FROM words WHERE w LIKE 'ap%' ORDER BY id");
  ASSERT_EQ(2U, liked.size());
  EXPECT_EQ(1, *liked[0][0].integer_value());
  EXPECT_EQ(2, *liked[1][0].integer_value());

  const auto globbed = Query(session, "SELECT id FROM words WHERE w GLOB 'A*' ORDER BY id");
  ASSERT_EQ(1U, globbed.size());
  EXPECT_EQ(1, *globbed[0][0].integer_value());
}

TEST(CoreExpressionsTest, GroupByHavingOrderByAndDmlWithCaseLikeGlobBetweenCastNullTest) {
  TempDatabase db{"groupby-dml"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE scores(id INTEGER PRIMARY KEY, label TEXT, pts INTEGER)");
  Exec(session, "INSERT INTO scores VALUES (1, 'Apple', 95)");
  Exec(session, "INSERT INTO scores VALUES (2, 'apricot', 75)");
  Exec(session, "INSERT INTO scores VALUES (3, 'Banana', 45)");
  Exec(session, "INSERT INTO scores VALUES (4, 'Berry', NULL)");

  // Searched CASE in GROUP BY + HAVING + ORDER BY.
  const auto grouped_case =
      Query(session,
            "SELECT CASE WHEN pts > 50 THEN 'pass' ELSE 'fail' END, COUNT(*) "
            "FROM scores "
            "GROUP BY CASE WHEN pts > 50 THEN 'pass' ELSE 'fail' END "
            "HAVING CASE WHEN pts > 50 THEN 'pass' ELSE 'fail' END IS NOT NULL "
            "ORDER BY CASE WHEN pts > 50 THEN 'pass' ELSE 'fail' END");
  ASSERT_EQ(2U, grouped_case.size());
  EXPECT_EQ("fail", grouped_case[0][0].text_value()->bytes());
  EXPECT_EQ(2, *grouped_case[0][1].integer_value());
  EXPECT_EQ("pass", grouped_case[1][0].text_value()->bytes());
  EXPECT_EQ(2, *grouped_case[1][1].integer_value());

  // LIKE, NOT LIKE, GLOB, NOT GLOB in GROUP BY.
  const auto grouped_like = Query(session,
                                  "SELECT label LIKE 'a%', COUNT(*) FROM scores GROUP BY label "
                                  "LIKE 'a%' ORDER BY label LIKE 'a%'");
  ASSERT_EQ(2U, grouped_like.size());
  EXPECT_EQ(0, *grouped_like[0][0].integer_value());
  EXPECT_EQ(2, *grouped_like[0][1].integer_value());
  EXPECT_EQ(1, *grouped_like[1][0].integer_value());
  EXPECT_EQ(2, *grouped_like[1][1].integer_value());

  const auto grouped_not_like = Query(
      session,
      "SELECT label NOT LIKE 'a%', COUNT(*) FROM scores GROUP BY label NOT LIKE 'a%' ORDER BY 1");
  ASSERT_EQ(2U, grouped_not_like.size());
  EXPECT_EQ(0, *grouped_not_like[0][0].integer_value());
  EXPECT_EQ(2, *grouped_not_like[0][1].integer_value());
  EXPECT_EQ(1, *grouped_not_like[1][0].integer_value());
  EXPECT_EQ(2, *grouped_not_like[1][1].integer_value());

  const auto grouped_glob = Query(
      session, "SELECT label GLOB 'A*', COUNT(*) FROM scores GROUP BY label GLOB 'A%' ORDER BY 1");
  ASSERT_EQ(1U, grouped_glob.size());

  const auto grouped_glob_exact = Query(
      session, "SELECT label GLOB 'A*', COUNT(*) FROM scores GROUP BY label GLOB 'A*' ORDER BY 1");
  ASSERT_EQ(2U, grouped_glob_exact.size());
  EXPECT_EQ(0, *grouped_glob_exact[0][0].integer_value());
  EXPECT_EQ(3, *grouped_glob_exact[0][1].integer_value());
  EXPECT_EQ(1, *grouped_glob_exact[1][0].integer_value());
  EXPECT_EQ(1, *grouped_glob_exact[1][1].integer_value());

  // BETWEEN precedence with comparison-level operators in <low>, ISNULL with unknown collation,
  // 0-arg char(), and aggregates inside CASE.
  const auto edge_exprs = Query(session,
                                "SELECT "
                                "1 BETWEEN 0 = 0 AND 2, "
                                "1 BETWEEN 0 IS 0 AND 2, "
                                "1 BETWEEN 0 IN (0, 1) AND 2, "
                                "1 BETWEEN NULL ISNULL AND 2, "
                                "1 BETWEEN 'a' LIKE 'a' AND 2, "
                                "1 BETWEEN 0 BETWEEN 0 AND 1 AND 2, "
                                "'a' COLLATE unknown_coll ISNULL, "
                                "char(), "
                                "CASE WHEN COUNT(*) > 0 THEN SUM(pts) ELSE -1 END "
                                "FROM scores");
  ASSERT_EQ(1U, edge_exprs.size());
  EXPECT_EQ(1, *edge_exprs[0][0].integer_value());
  EXPECT_EQ(1, *edge_exprs[0][1].integer_value());
  EXPECT_EQ(1, *edge_exprs[0][2].integer_value());
  EXPECT_EQ(1, *edge_exprs[0][3].integer_value());
  EXPECT_EQ(1, *edge_exprs[0][4].integer_value());
  EXPECT_EQ(1, *edge_exprs[0][5].integer_value());
  EXPECT_EQ(0, *edge_exprs[0][6].integer_value());
  EXPECT_EQ("", edge_exprs[0][7].text_value()->bytes());
  EXPECT_EQ(215, *edge_exprs[0][8].integer_value());

  // Subquery inside CASE + LEFT JOIN with NOT BETWEEN and CAST.
  Exec(session, "CREATE TABLE other(id INTEGER PRIMARY KEY, y INTEGER)");
  Exec(session, "INSERT INTO other VALUES (1, 10)");
  const auto joined = Query(session,
                            "SELECT s.id, CASE (SELECT o.y FROM other o WHERE o.id = s.id) "
                            "  WHEN 10 THEN 'ten' ELSE 'none' END "
                            "FROM scores s LEFT JOIN other o ON o.id = s.id "
                            "WHERE o.y NOT BETWEEN 1 AND 5 OR o.y ISNULL "
                            "ORDER BY s.id");
  ASSERT_EQ(4U, joined.size());
  EXPECT_EQ("ten", joined[0][1].text_value()->bytes());
  EXPECT_EQ("none", joined[1][1].text_value()->bytes());

  // DML (UPDATE / DELETE) using CASE, CAST, BETWEEN, LIKE, and ISNULL.
  Exec(session,
       "UPDATE scores SET pts = CASE WHEN pts ISNULL THEN 0 ELSE CAST(pts AS INTEGER) + 1 END "
       "WHERE label LIKE 'b%' OR pts BETWEEN 70 AND 80");
  Exec(session, "DELETE FROM scores WHERE label GLOB 'Berry'");
  const auto after_dml = Query(session, "SELECT id, pts FROM scores ORDER BY id");
  ASSERT_EQ(3U, after_dml.size());
  EXPECT_EQ(95, *after_dml[0][1].integer_value());
  EXPECT_EQ(76, *after_dml[1][1].integer_value());
  EXPECT_EQ(46, *after_dml[2][1].integer_value());
}

TEST(CoreExpressionsTest, InSubqueryMatchesSQLiteEndToEnd) {
  TempDatabase db{"in-subquery"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t(a INTEGER, b TEXT)");
  Exec(session, "INSERT INTO t VALUES (1, '1')");
  Exec(session, "INSERT INTO t VALUES (2, '2')");
  Exec(session, "INSERT INTO t VALUES (3, 'abc')");

  Exec(session, "CREATE TABLE empty_t(x INTEGER)");

  // Basic uncorrelated IN / NOT IN with SELECT, VALUES, compound, parenthesized, empty, NULLs.
  const auto basic = Query(session,
                           "SELECT "
                           "1 IN (SELECT '1'), "
                           "'1' IN (SELECT 1), "
                           "'1' IN (SELECT a FROM t), "
                           "1 IN (SELECT b FROM t), "
                           "'ABC' COLLATE NOCASE IN (SELECT 'abc'), "
                           "'ABC' IN (SELECT 'abc' COLLATE NOCASE), "
                           "1 IN (VALUES (1), (2)), "
                           "3 IN (VALUES (1), (2)), "
                           "NULL IN (SELECT x FROM empty_t), "
                           "NULL NOT IN (SELECT x FROM empty_t), "
                           "1 IN (SELECT 1 UNION ALL SELECT NULL), "
                           "2 IN (SELECT 1 UNION ALL SELECT NULL), "
                           "2 NOT IN (SELECT 1 UNION ALL SELECT NULL), "
                           "2 IN ((SELECT 1 UNION ALL SELECT 2)), "
                           "(SELECT 1 IN (SELECT a FROM t))");
  ASSERT_EQ(1U, basic.size());
  EXPECT_EQ(0, *basic[0][0].integer_value());
  EXPECT_EQ(0, *basic[0][1].integer_value());
  EXPECT_EQ(1, *basic[0][2].integer_value());
  EXPECT_EQ(1, *basic[0][3].integer_value());
  EXPECT_EQ(1, *basic[0][4].integer_value());
  EXPECT_EQ(1, *basic[0][5].integer_value());
  EXPECT_EQ(1, *basic[0][6].integer_value());
  EXPECT_EQ(0, *basic[0][7].integer_value());
  EXPECT_EQ(0, *basic[0][8].integer_value());
  EXPECT_EQ(1, *basic[0][9].integer_value());
  EXPECT_EQ(1, *basic[0][10].integer_value());
  EXPECT_EQ(SqlValueType::Null, basic[0][11].type());
  EXPECT_EQ(SqlValueType::Null, basic[0][12].type());
  EXPECT_EQ(1, *basic[0][13].integer_value());
  EXPECT_EQ(1, *basic[0][14].integer_value());

  // Uncorrelated IN / NOT IN inside WHERE with ORDER BY / LIMIT / GROUP BY inside subquery.
  Exec(session, "CREATE TABLE groups(id INTEGER PRIMARY KEY, grp INTEGER, val INTEGER)");
  Exec(session, "INSERT INTO groups VALUES (1, 10, 100)");
  Exec(session, "INSERT INTO groups VALUES (2, 10, 200)");
  Exec(session, "INSERT INTO groups VALUES (3, 20, 300)");
  Exec(session, "INSERT INTO groups VALUES (4, 30, NULL)");

  const auto where_in = Query(session,
                              "SELECT id FROM groups "
                              "WHERE grp IN (SELECT grp FROM groups GROUP BY grp HAVING COUNT(*) "
                              ">= 1 ORDER BY grp LIMIT 2) "
                              "ORDER BY id");
  ASSERT_EQ(3U, where_in.size());
  EXPECT_EQ(1, *where_in[0][0].integer_value());
  EXPECT_EQ(2, *where_in[1][0].integer_value());
  EXPECT_EQ(3, *where_in[2][0].integer_value());

  // Correlated IN and NOT IN subqueries in SELECT and WHERE.
  Exec(session, "CREATE TABLE allowed(grp INTEGER, val INTEGER)");
  Exec(session, "INSERT INTO allowed VALUES (10, 100)");
  Exec(session, "INSERT INTO allowed VALUES (20, 999)");
  Exec(session, "INSERT INTO allowed VALUES (30, NULL)");

  const auto correlated = Query(session,
                                "SELECT g.id, "
                                "g.val IN (SELECT a.val FROM allowed a WHERE a.grp = g.grp), "
                                "g.val NOT IN (SELECT a.val FROM allowed a WHERE a.grp = g.grp) "
                                "FROM groups g ORDER BY g.id");
  ASSERT_EQ(4U, correlated.size());
  // id=1: 100 IN (100) -> 1, 0
  EXPECT_EQ(1, *correlated[0][1].integer_value());
  EXPECT_EQ(0, *correlated[0][2].integer_value());
  // id=2: 200 IN (100) -> 0, 1
  EXPECT_EQ(0, *correlated[1][1].integer_value());
  EXPECT_EQ(1, *correlated[1][2].integer_value());
  // id=3: 300 IN (999) -> 0, 1
  EXPECT_EQ(0, *correlated[2][1].integer_value());
  EXPECT_EQ(1, *correlated[2][2].integer_value());
  // id=4: NULL IN (NULL) -> NULL, NULL
  EXPECT_EQ(SqlValueType::Null, correlated[3][1].type());
  EXPECT_EQ(SqlValueType::Null, correlated[3][2].type());

  const auto corr_where = Query(session,
                                "SELECT g.id FROM groups g "
                                "WHERE g.val IN (SELECT a.val FROM allowed a WHERE a.grp = g.grp)");
  ASSERT_EQ(1U, corr_where.size());
  EXPECT_EQ(1, *corr_where[0][0].integer_value());

  // Nested IN inside IN.
  const auto nested =
      Query(session,
            "SELECT id FROM groups "
            "WHERE grp IN (SELECT grp FROM allowed WHERE val IN (SELECT 100 UNION ALL SELECT 999)) "
            "ORDER BY id");
  ASSERT_EQ(3U, nested.size());
  EXPECT_EQ(1, *nested[0][0].integer_value());
  EXPECT_EQ(2, *nested[1][0].integer_value());
  EXPECT_EQ(3, *nested[2][0].integer_value());

  // Multi-column IN subquery fails cleanly.
  const auto bad_width = session.Prepare(Utf8View{"SELECT 1 IN (SELECT 1, 2)"});
  ASSERT_FALSE(bad_width.has_value());
  EXPECT_NE(std::string_view::npos,
            bad_width.error().message().find("sub-select returns 2 columns - expected 1"));

  // Self-referencing UPDATE and DELETE using IN (SELECT ...).
  Exec(session, "UPDATE groups SET val = 777 WHERE id IN (SELECT id FROM groups WHERE grp = 10)");
  Exec(session, "DELETE FROM groups WHERE id IN (SELECT id FROM groups WHERE grp = 30)");
  const auto after_mut = Query(session, "SELECT id, val FROM groups ORDER BY id");
  ASSERT_EQ(3U, after_mut.size());
  EXPECT_EQ(777, *after_mut[0][1].integer_value());
  EXPECT_EQ(777, *after_mut[1][1].integer_value());
  EXPECT_EQ(300, *after_mut[2][1].integer_value());
}

TEST(CoreExpressionsTest, InSubqueryReviewRegressionsPrivateRegionsCompoundsRealCollationAndReset) {
  TempDatabase db{"in-subquery-review"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));

  Exec(session, "CREATE TABLE t1(id INTEGER PRIMARY KEY, i INTEGER, t TEXT)");
  Exec(session, "INSERT INTO t1 VALUES (1, 1, '1')");
  Exec(session, "INSERT INTO t1 VALUES (2, 2, '2')");
  Exec(session, "INSERT INTO t1 VALUES (3, NULL, NULL)");

  Exec(session, "CREATE TABLE t2(id INTEGER PRIMARY KEY, grp INTEGER)");
  Exec(session, "INSERT INTO t2 VALUES (1, 1)");
  Exec(session, "INSERT INTO t2 VALUES (2, 9)");

  Exec(session, "CREATE TABLE tr(r REAL)");
  Exec(session, "INSERT INTO tr VALUES (9007199254740992.0)");

  Exec(session, "CREATE TABLE empty_t(x INTEGER)");

  // 1. Correlated IN inside scalar/EXISTS subroutines and compound coroutines (ScopedMembership).
  const auto private_regions =
      Query(session,
            "SELECT "
            "(SELECT t1.i IN (SELECT t2.grp FROM t2 WHERE t2.id = t1.id) FROM t1 ORDER BY t1.id "
            "LIMIT 1), "
            "EXISTS (SELECT 1 FROM t1 WHERE t1.i IN (SELECT t2.grp FROM t2 WHERE t2.id = t1.id)), "
            "(SELECT SUM(t1.i IN (SELECT t2.grp FROM t2 WHERE t2.id = t1.id)) FROM t1), "
            "1 IN (SELECT id FROM t1 WHERE i IN (SELECT grp FROM t2 WHERE t2.id = t1.id) "
            "      UNION SELECT id FROM t2 ORDER BY 1)");
  ASSERT_EQ(1U, private_regions.size());
  EXPECT_EQ(1, *private_regions[0][0].integer_value());
  EXPECT_EQ(1, *private_regions[0][1].integer_value());
  EXPECT_EQ(1, *private_regions[0][2].integer_value());
  EXPECT_EQ(1, *private_regions[0][3].integer_value());

  const auto compound_corr =
      Query(session,
            "SELECT id FROM t1 WHERE i IN (SELECT grp FROM t2 WHERE t2.id = t1.id) "
            "UNION SELECT id FROM t1 WHERE id = 2 ORDER BY 1");
  ASSERT_EQ(2U, compound_corr.size());
  EXPECT_EQ(1, *compound_corr[0][0].integer_value());
  EXPECT_EQ(2, *compound_corr[1][0].integer_value());

  const auto compound_except =
      Query(session,
            "SELECT id FROM t1 WHERE i IN (SELECT grp FROM t2 WHERE t2.id = t1.id) "
            "INTERSECT SELECT id FROM t1 EXCEPT SELECT 99");
  ASSERT_EQ(1U, compound_except.size());
  EXPECT_EQ(1, *compound_except[0][0].integer_value());

  // 2. Compound & VALUES affinity/collation rules (rightmost core + VALUES chunk schedule).
  const auto compound_rules = Query(session,
                                    "SELECT "
                                    "'A' IN (SELECT 'a' COLLATE NOCASE UNION SELECT 'b'), "
                                    "'A' IN (SELECT 'b' UNION SELECT 'a' COLLATE NOCASE), "
                                    "'A' IN (SELECT 'a' COLLATE NOCASE UNION ALL SELECT 'b'), "
                                    "'A' IN (SELECT 'b' UNION ALL SELECT 'a' COLLATE NOCASE), "
                                    "'1' IN (SELECT i FROM t1 UNION ALL SELECT '9'), "
                                    "'1' IN (SELECT '9' UNION ALL SELECT i FROM t1), "
                                    "1 IN (SELECT t FROM t1 UNION ALL SELECT 9), "
                                    "1 IN (SELECT 9 UNION ALL SELECT t FROM t1), "
                                    "'1' IN (VALUES (CAST(1 AS INTEGER)), ('9')), "
                                    "'1' IN (VALUES ((SELECT i FROM t1 LIMIT 1)), ('9')), "
                                    "'1' IN (VALUES ('9'), ((SELECT i FROM t1 LIMIT 1))), "
                                    "'A' IN (VALUES ('a' COLLATE NOCASE), ('b'), ((SELECT 'c'))), "
                                    "'A' IN (VALUES ((SELECT 'c')), ('a' COLLATE NOCASE), ('b'))");
  ASSERT_EQ(1U, compound_rules.size());
  EXPECT_EQ(0, *compound_rules[0][0].integer_value());
  EXPECT_EQ(1, *compound_rules[0][1].integer_value());
  EXPECT_EQ(0, *compound_rules[0][2].integer_value());
  EXPECT_EQ(1, *compound_rules[0][3].integer_value());
  EXPECT_EQ(SqlValueType::Null, compound_rules[0][4].type());
  EXPECT_EQ(1, *compound_rules[0][5].integer_value());
  EXPECT_EQ(SqlValueType::Null, compound_rules[0][6].type());
  EXPECT_EQ(1, *compound_rules[0][7].integer_value());
  EXPECT_EQ(0, *compound_rules[0][8].integer_value());
  EXPECT_EQ(0, *compound_rules[0][9].integer_value());
  EXPECT_EQ(1, *compound_rules[0][10].integer_value());
  EXPECT_EQ(0, *compound_rules[0][11].integer_value());
  EXPECT_EQ(1, *compound_rules[0][12].integer_value());

  const auto corr_values =
      Query(session,
            "SELECT '1' IN (VALUES (t1.i), ('9')), '1' IN (VALUES ('9'), (t1.i)) "
            "FROM t1 WHERE id = 1");
  ASSERT_EQ(1U, corr_values.size());
  EXPECT_EQ(0, *corr_values[0][0].integer_value());
  EXPECT_EQ(1, *corr_values[0][1].integer_value());

  // 3. REAL affinity precision rounding (>53-bit int & text).
  const auto real_aff = Query(session,
                              "SELECT "
                              "9007199254740993 IN (SELECT r FROM tr), "
                              "'9007199254740993' IN (SELECT r FROM tr), "
                              "(SELECT r IN (SELECT 9007199254740993) FROM tr)");
  ASSERT_EQ(1U, real_aff.size());
  EXPECT_EQ(1, *real_aff[0][0].integer_value());
  EXPECT_EQ(1, *real_aff[0][1].integer_value());
  EXPECT_EQ(1, *real_aff[0][2].integer_value());

  // 4. Explicit COLLATE inside IN subquery does not leak out onto enclosing expression.
  const auto no_leak =
      Query(session,
            "SELECT "
            "(('a' IN (SELECT 'a' COLLATE NOCASE)) || 'x') = '1X', "
            "COALESCE(NULLIF('a' IN (SELECT 'a' COLLATE NOCASE), 1), 'a') = 'A', "
            "CASE WHEN 'a' IN (SELECT 'a' COLLATE NOCASE) THEN 'a' END = 'A', "
            "'A' IN (SELECT COALESCE(NULLIF('a' IN (SELECT 'a' COLLATE NOCASE), 1), 'a'))");
  ASSERT_EQ(1U, no_leak.size());
  EXPECT_EQ(0, *no_leak[0][0].integer_value());
  EXPECT_EQ(0, *no_leak[0][1].integer_value());
  EXPECT_EQ(0, *no_leak[0][2].integer_value());
  EXPECT_EQ(0, *no_leak[0][3].integer_value());

  // 5. LEFT JOIN null-preservation with NOT IN (empty), parenthesization, and laziness.
  const auto outer_join = Query(session,
                                "SELECT t1.id FROM t1 LEFT JOIN t2 ON t2.id = t1.id "
                                "WHERE t2.grp NOT IN (SELECT x FROM empty_t) ORDER BY t1.id");
  ASSERT_EQ(3U, outer_join.size());

  const auto parens_and_lazy = Query(session,
                                     "SELECT "
                                     "2 IN (((SELECT 1 UNION ALL SELECT 2))), "
                                     "2 IN (+(SELECT 1 UNION ALL SELECT 2)), "
                                     "NULL IN (SELECT abs(-9223372036854775808) WHERE 0), "
                                     "EXISTS (SELECT 1 IN (SELECT 1, 2))");
  ASSERT_EQ(1U, parens_and_lazy.size());
  EXPECT_EQ(1, *parens_and_lazy[0][0].integer_value());
  EXPECT_EQ(0, *parens_and_lazy[0][1].integer_value());
  EXPECT_EQ(0, *parens_and_lazy[0][2].integer_value());
  EXPECT_EQ(1, *parens_and_lazy[0][3].integer_value());

  // 6. Prepared-statement Reset() + parameter rebind clears cached ReusableMembership relation.
  auto prepared = Must(session.Prepare(Utf8View{"SELECT id FROM t1 WHERE i IN (SELECT ?1)"}));
  ASSERT_TRUE(prepared.statement.has_value());
  ASSERT_TRUE(prepared.statement->Bind(1, SqlValue::Integer(1)).has_value());
  EXPECT_EQ(WriteStep::Row, Must(prepared.statement->Step()));
  EXPECT_EQ(1, *prepared.statement->row()[0].integer_value());
  EXPECT_EQ(WriteStep::Done, Must(prepared.statement->Step()));
  ASSERT_TRUE(prepared.statement->Reset().has_value());
  ASSERT_TRUE(prepared.statement->Bind(1, SqlValue::Integer(2)).has_value());
  EXPECT_EQ(WriteStep::Row, Must(prepared.statement->Step()));
  EXPECT_EQ(2, *prepared.statement->row()[0].integer_value());
  EXPECT_EQ(WriteStep::Done, Must(prepared.statement->Step()));
  ASSERT_TRUE(prepared.statement->Finalize().has_value());
}

TEST(CoreExpressionsTest, DerivedTablesBasicCompoundsJoinsAggregatesAndNesting) {
  TempDatabase db{"derived-tables"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, x TEXT, y INT, z REAL)");
  Exec(session, "INSERT INTO t VALUES (1, 'a', 10, 1)");
  Exec(session, "INSERT INTO t VALUES (2, 'b', 20, 2.5)");
  Exec(session, "INSERT INTO t VALUES (3, 'A', 30, 3)");
  Exec(session, "CREATE TABLE u(k INT, v TEXT)");
  Exec(session, "INSERT INTO u VALUES (1, 'u1')");
  Exec(session, "INSERT INTO u VALUES (2, 'u2')");

  // 1. Basic unaliased & aliased derived tables, wildcard expansion, expressions.
  {
    const auto rows = Query(session, "SELECT a, b FROM (SELECT 1 AS a, 2 AS b)");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, *rows[0][0].integer_value());
    EXPECT_EQ(2, *rows[0][1].integer_value());

    const auto aliased =
        Query(session, "SELECT sub.a, sub.b FROM (SELECT 10 AS a, 20 AS b) AS sub");
    ASSERT_EQ(1U, aliased.size());
    EXPECT_EQ(10, *aliased[0][0].integer_value());
    EXPECT_EQ(20, *aliased[0][1].integer_value());

    const auto star =
        Query(session, "SELECT sub.* FROM (SELECT id, x FROM t ORDER BY id DESC) sub");
    ASSERT_EQ(3U, star.size());
    EXPECT_EQ(3, *star[0][0].integer_value());
    EXPECT_EQ("A", star[0][1].text_value()->bytes());
    EXPECT_EQ(2, *star[1][0].integer_value());
    EXPECT_EQ("b", star[1][1].text_value()->bytes());
    EXPECT_EQ(1, *star[2][0].integer_value());
    EXPECT_EQ("a", star[2][1].text_value()->bytes());
  }

  // 2. VALUES derived tables preserve order and duplicates.
  {
    const auto rows = Query(session, "SELECT * FROM (VALUES (2, 'z'), (1, 'a'), (2, 'z'))");
    ASSERT_EQ(3U, rows.size());
    EXPECT_EQ(2, *rows[0][0].integer_value());
    EXPECT_EQ("z", rows[0][1].text_value()->bytes());
    EXPECT_EQ(1, *rows[1][0].integer_value());
    EXPECT_EQ("a", rows[1][1].text_value()->bytes());
    EXPECT_EQ(2, *rows[2][0].integer_value());
    EXPECT_EQ("z", rows[2][1].text_value()->bytes());
  }

  // 3. Compound derived tables (UNION, UNION ALL, INTERSECT, EXCEPT) + ORDER BY / LIMIT / OFFSET.
  {
    const auto union_all = Query(
        session, "SELECT id FROM (SELECT id FROM t UNION ALL SELECT k FROM u) sub ORDER BY id");
    ASSERT_EQ(5U, union_all.size());
    EXPECT_EQ(1, *union_all[0][0].integer_value());
    EXPECT_EQ(1, *union_all[1][0].integer_value());
    EXPECT_EQ(2, *union_all[2][0].integer_value());
    EXPECT_EQ(2, *union_all[3][0].integer_value());
    EXPECT_EQ(3, *union_all[4][0].integer_value());

    const auto union_distinct =
        Query(session, "SELECT id FROM (SELECT id FROM t UNION SELECT k FROM u) sub ORDER BY id");
    ASSERT_EQ(3U, union_distinct.size());

    const auto limited =
        Query(session, "SELECT id FROM (SELECT id FROM t ORDER BY id DESC LIMIT 2 OFFSET 1) sub");
    ASSERT_EQ(2U, limited.size());
    EXPECT_EQ(2, *limited[0][0].integer_value());
    EXPECT_EQ(1, *limited[1][0].integer_value());

    // Runtime parameterized LIMIT (exercises both TopN and ExternalSorter branches).
    auto prep = Must(session.Prepare(Utf8View{
        "SELECT id FROM (SELECT id FROM t UNION ALL SELECT k FROM u) d ORDER BY id LIMIT ?1"}));
    ASSERT_TRUE(prep.statement.has_value());
    ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(2)).has_value());
    EXPECT_EQ(WriteStep::Row, Must(prep.statement->Step()));
    EXPECT_EQ(1, *prep.statement->row()[0].integer_value());
    EXPECT_EQ(WriteStep::Row, Must(prep.statement->Step()));
    EXPECT_EQ(1, *prep.statement->row()[0].integer_value());
    EXPECT_EQ(WriteStep::Done, Must(prep.statement->Step()));
    ASSERT_TRUE(prep.statement->Reset().has_value());
    ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(-1)).has_value());
    int count = 0;
    while (Must(prep.statement->Step()) == WriteStep::Row) {
      ++count;
    }
    EXPECT_EQ(5, count);
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }

  // 4. Full JOIN family with derived tables (including RIGHT/FULL JOIN with duplicate derived
  // rows!).
  {
    const auto inner = Query(
        session,
        "SELECT a.id, b.v FROM (SELECT id FROM t) a JOIN (SELECT k, v FROM u) b ON a.id = b.k "
        "ORDER BY a.id");
    ASSERT_EQ(2U, inner.size());
    EXPECT_EQ(1, *inner[0][0].integer_value());
    EXPECT_EQ("u1", inner[0][1].text_value()->bytes());
    EXPECT_EQ(2, *inner[1][0].integer_value());
    EXPECT_EQ("u2", inner[1][1].text_value()->bytes());

    const auto left = Query(
        session,
        "SELECT a.id, b.v FROM (SELECT id FROM t) a LEFT JOIN (SELECT k, v FROM u) b ON a.id = b.k "
        "ORDER BY a.id");
    ASSERT_EQ(3U, left.size());
    EXPECT_EQ(SqlValueType::Null, left[2][1].type());

    const auto right_dups =
        Query(session,
              "SELECT t.id, d.column1, d.column2 FROM t RIGHT JOIN "
              "(VALUES (1, 'r1'), (1, 'r2'), (9, 'miss'), (9, 'miss')) d ON t.id = d.column1 "
              "ORDER BY d.column1, d.column2");
    ASSERT_EQ(4U, right_dups.size());
    EXPECT_EQ(1, *right_dups[0][0].integer_value());
    EXPECT_EQ("r1", right_dups[0][2].text_value()->bytes());
    EXPECT_EQ(1, *right_dups[1][0].integer_value());
    EXPECT_EQ("r2", right_dups[1][2].text_value()->bytes());
    EXPECT_EQ(SqlValueType::Null, right_dups[2][0].type());
    EXPECT_EQ(9, *right_dups[2][1].integer_value());
    EXPECT_EQ(SqlValueType::Null, right_dups[3][0].type());
    EXPECT_EQ(9, *right_dups[3][1].integer_value());

    const auto full_join =
        Query(session,
              "SELECT t.id, d.v FROM t FULL JOIN "
              "(SELECT 1 AS k, 'hit' AS v UNION ALL SELECT 9, 'miss') d ON t.id = d.k "
              "ORDER BY t.id, d.k");
    ASSERT_EQ(4U, full_join.size());
    EXPECT_EQ(SqlValueType::Null, full_join[0][0].type());
    EXPECT_EQ("miss", full_join[0][1].text_value()->bytes());
    EXPECT_EQ(1, *full_join[1][0].integer_value());
    EXPECT_EQ("hit", full_join[1][1].text_value()->bytes());
    EXPECT_EQ(2, *full_join[2][0].integer_value());
    EXPECT_EQ(SqlValueType::Null, full_join[2][1].type());
    EXPECT_EQ(3, *full_join[3][0].integer_value());
    EXPECT_EQ(SqlValueType::Null, full_join[3][1].type());

    const auto natural_join = Query(session,
                                    "SELECT * FROM (SELECT id AS k, x FROM t) a NATURAL JOIN "
                                    "(SELECT k, v FROM u) b ORDER BY k");
    ASSERT_EQ(2U, natural_join.size());
    ASSERT_EQ(3U, natural_join[0].size());
    EXPECT_EQ(1, *natural_join[0][0].integer_value());
    EXPECT_EQ("a", natural_join[0][1].text_value()->bytes());
    EXPECT_EQ("u1", natural_join[0][2].text_value()->bytes());

    const auto using_join = Query(session,
                                  "SELECT * FROM (SELECT id AS k, x FROM t) a JOIN (SELECT k, v "
                                  "FROM u) b USING (k) ORDER BY k");
    ASSERT_EQ(2U, using_join.size());
    ASSERT_EQ(3U, using_join[0].size());
    EXPECT_EQ(2, *using_join[1][0].integer_value());
    EXPECT_EQ("b", using_join[1][1].text_value()->bytes());
    EXPECT_EQ("u2", using_join[1][2].text_value()->bytes());
  }

  // 5. Aggregates, GROUP BY, HAVING, DISTINCT, empty derived tables, multi-level nesting.
  {
    const auto agg_over =
        Query(session, "SELECT count(*), sum(s) FROM (SELECT y AS s FROM t WHERE id <= 2)");
    ASSERT_EQ(1U, agg_over.size());
    EXPECT_EQ(2, *agg_over[0][0].integer_value());
    EXPECT_EQ(30, *agg_over[0][1].integer_value());

    const auto empty_agg = Query(session, "SELECT count(*), sum(a) FROM (SELECT 1 AS a WHERE 0)");
    ASSERT_EQ(1U, empty_agg.size());
    EXPECT_EQ(0, *empty_agg[0][0].integer_value());
    EXPECT_EQ(SqlValueType::Null, empty_agg[0][1].type());

    const auto grouped_inner =
        Query(session,
              "SELECT g, cnt FROM (SELECT lower(x) AS g, count(*) AS cnt FROM t GROUP BY lower(x)) "
              "ORDER BY g");
    ASSERT_EQ(2U, grouped_inner.size());
    EXPECT_EQ("a", grouped_inner[0][0].text_value()->bytes());
    EXPECT_EQ(2, *grouped_inner[0][1].integer_value());
    EXPECT_EQ("b", grouped_inner[1][0].text_value()->bytes());
    EXPECT_EQ(1, *grouped_inner[1][1].integer_value());

    const auto distinct_over =
        Query(session, "SELECT DISTINCT g FROM (SELECT lower(x) AS g FROM t) ORDER BY g");
    ASSERT_EQ(2U, distinct_over.size());
    EXPECT_EQ("a", distinct_over[0][0].text_value()->bytes());
    EXPECT_EQ("b", distinct_over[1][0].text_value()->bytes());

    const auto nested = Query(
        session, "SELECT z FROM (SELECT y AS z FROM (SELECT id + 10 AS y FROM t)) ORDER BY z");
    ASSERT_EQ(3U, nested.size());
    EXPECT_EQ(11, *nested[0][0].integer_value());
    EXPECT_EQ(12, *nested[1][0].integer_value());
    EXPECT_EQ(13, *nested[2][0].integer_value());
  }

  // 6. Duplicate column disambiguation, affinity & collation propagation, REAL affinity.
  {
    const auto dup_cols =
        Query(session, "SELECT a, \"a:1\", \"a:2\" FROM (SELECT 1 AS a, 2 AS \"a:1\", 3 AS a)");
    ASSERT_EQ(1U, dup_cols.size());
    EXPECT_EQ(1, *dup_cols[0][0].integer_value());
    EXPECT_EQ(2, *dup_cols[0][1].integer_value());
    EXPECT_EQ(3, *dup_cols[0][2].integer_value());

    const auto ci_dup = Query(session, "SELECT a, \"a:1\" FROM (SELECT 1 AS A, 2 AS a)");
    ASSERT_EQ(1U, ci_dup.size());
    EXPECT_EQ(1, *ci_dup[0][0].integer_value());
    EXPECT_EQ(2, *ci_dup[0][1].integer_value());

    const auto aff_and_coll = Query(
        session,
        "SELECT "
        "(SELECT a = '1' FROM (SELECT id AS a FROM t LIMIT 1)), "
        "(SELECT a = '1' FROM (SELECT CAST(1 AS INTEGER) AS a)), "
        "(SELECT x = 'A' FROM (SELECT x COLLATE NOCASE FROM t WHERE id = 1)), "
        "(SELECT x = 'A' FROM (SELECT 'a' COLLATE NOCASE AS x)), "
        "(SELECT x = 'A' FROM (SELECT x COLLATE BINARY FROM t WHERE id = 1)), "
        "(SELECT a = '10' FROM (SELECT y AS a FROM t WHERE id = 1 UNION ALL SELECT 20) LIMIT 1), "
        "(SELECT a = '10' FROM (SELECT y AS a FROM t WHERE id = 1 UNION ALL SELECT '20') LIMIT 1), "
        "(SELECT typeof(z) FROM (SELECT z FROM t WHERE id = 1 UNION ALL SELECT 2) LIMIT 1 OFFSET "
        "1)");
    ASSERT_EQ(1U, aff_and_coll.size());
    EXPECT_EQ(1, *aff_and_coll[0][0].integer_value());
    EXPECT_EQ(1, *aff_and_coll[0][1].integer_value());
    EXPECT_EQ(1, *aff_and_coll[0][2].integer_value());
    EXPECT_EQ(1, *aff_and_coll[0][3].integer_value());
    EXPECT_EQ(0, *aff_and_coll[0][4].integer_value());
    EXPECT_EQ(1, *aff_and_coll[0][5].integer_value());
    EXPECT_EQ(0, *aff_and_coll[0][6].integer_value());
    EXPECT_EQ("real", aff_and_coll[0][7].text_value()->bytes());
  }

  // 7. Correlated derived tables, derived tables in IN/EXISTS/scalar subqueries & DML.
  {
    const auto correlated = Query(session,
                                  "SELECT id, (SELECT d.v FROM (SELECT t.x || '!' AS v) d), "
                                  "(SELECT count(*) FROM (SELECT k FROM u WHERE k = t.id)) "
                                  "FROM t ORDER BY id");
    ASSERT_EQ(3U, correlated.size());
    EXPECT_EQ("a!", correlated[0][1].text_value()->bytes());
    EXPECT_EQ(1, *correlated[0][2].integer_value());
    EXPECT_EQ("b!", correlated[1][1].text_value()->bytes());
    EXPECT_EQ(1, *correlated[1][2].integer_value());
    EXPECT_EQ("A!", correlated[2][1].text_value()->bytes());
    EXPECT_EQ(0, *correlated[2][2].integer_value());

    const auto corr_compound =
        Query(session,
              "SELECT id, (SELECT count(*) FROM (SELECT t.id UNION SELECT t.id + 10) d) "
              "FROM t ORDER BY id");
    ASSERT_EQ(3U, corr_compound.size());
    EXPECT_EQ(2, *corr_compound[0][1].integer_value());
    EXPECT_EQ(2, *corr_compound[1][1].integer_value());
    EXPECT_EQ(2, *corr_compound[2][1].integer_value());

    const auto in_derived = Query(
        session, "SELECT id FROM t WHERE id IN (SELECT k FROM (SELECT k FROM u) d) ORDER BY id");
    ASSERT_EQ(2U, in_derived.size());
    EXPECT_EQ(1, *in_derived[0][0].integer_value());
    EXPECT_EQ(2, *in_derived[1][0].integer_value());

    const auto exists_derived = Query(session,
                                      "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM (SELECT k FROM "
                                      "u WHERE k = t.id) d) ORDER BY id");
    ASSERT_EQ(2U, exists_derived.size());
    EXPECT_EQ(1, *exists_derived[0][0].integer_value());
    EXPECT_EQ(2, *exists_derived[1][0].integer_value());

    // Large overflow payload through derived table.
    const auto big = Query(session, "SELECT length(b) FROM (SELECT hex(zeroblob(4096)) AS b) d");
    ASSERT_EQ(1U, big.size());
    EXPECT_EQ(8192, *big[0][0].integer_value());

    // Derived table inside DELETE WHERE IN.
    Exec(session, "DELETE FROM u WHERE k IN (SELECT id FROM (SELECT id FROM t WHERE id = 2) d)");
    const auto after_del = Query(session, "SELECT k FROM u");
    ASSERT_EQ(1U, after_del.size());
    EXPECT_EQ(1, *after_del[0][0].integer_value());
  }

  // 8. Error and rejection cases.
  const std::array<std::string_view, 9> invalid_queries{
      "SELECT rowid FROM (SELECT 1 AS a)",
      "SELECT _rowid_ FROM (SELECT * FROM t) sub",
      "SELECT oid FROM (SELECT * FROM t) sub",
      "SELECT t.x FROM (SELECT x FROM t)",
      "SELECT t.x FROM (SELECT x FROM t) sub",
      "SELECT main.sub.a FROM (SELECT 1 AS a) sub",
      "SELECT a.x, b.y FROM t a, (SELECT a.x AS y) b",
      "SELECT sub.a FROM (SELECT 1 AS a) sub JOIN (SELECT 2 AS a) sub",
      "SELECT * FROM (SELECT 1 UNION SELECT 1, 2)",
  };
  for (const std::string_view sql : invalid_queries) {
    SCOPED_TRACE(sql);
    auto prep = session.Prepare(Utf8View{sql});
    EXPECT_FALSE(prep.has_value()) << "Expected error for: " << sql;
  }
}

TEST(CoreExpressionsTest, DerivedTablesTortureCoroutinesJoinsParamsAndEdgeCases) {
  TempDatabase db{"derived-tables-torture"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, x TEXT, y INT)");
  Exec(session, "INSERT INTO t VALUES (1, 'a', 10)");
  Exec(session, "INSERT INTO t VALUES (2, 'b', 20)");
  Exec(session, "INSERT INTO t VALUES (3, 'A', 30)");
  Exec(session, "CREATE TABLE u(k INT, v TEXT)");
  Exec(session, "INSERT INTO u VALUES (1, 'u1')");
  Exec(session, "INSERT INTO u VALUES (2, 'u2')");

  // 1. Derived tables inside outer compound queries (UNION / INTERSECT / EXCEPT coroutines).
  {
    const auto u_rows =
        Query(session,
              "SELECT a FROM (SELECT 1 AS a UNION ALL SELECT 2) d1 "
              "UNION SELECT b FROM (SELECT 2 AS b UNION ALL SELECT 3) d2 ORDER BY a");
    ASSERT_EQ(3U, u_rows.size());
    EXPECT_EQ(1, *u_rows[0][0].integer_value());
    EXPECT_EQ(2, *u_rows[1][0].integer_value());
    EXPECT_EQ(3, *u_rows[2][0].integer_value());

    const auto e_rows = Query(session,
                              "SELECT a FROM (SELECT 1 AS a UNION ALL SELECT 2) d1 "
                              "EXCEPT SELECT b FROM (SELECT 2 AS b) d2");
    ASSERT_EQ(1U, e_rows.size());
    EXPECT_EQ(1, *e_rows[0][0].integer_value());

    const auto i_rows = Query(session,
                              "SELECT a FROM (SELECT 1 AS a UNION ALL SELECT 2) d1 "
                              "INTERSECT SELECT b FROM (SELECT 2 AS b UNION ALL SELECT 3) d2");
    ASSERT_EQ(1U, i_rows.size());
    EXPECT_EQ(2, *i_rows[0][0].integer_value());
  }

  // 2. Derived tables containing scalar/IN subqueries & outer GROUP BY / HAVING / ORDER / LIMIT.
  {
    const auto inner_sub =
        Query(session,
              "SELECT id, uv FROM (SELECT id, (SELECT v FROM u WHERE k = t.id) AS uv FROM t) d "
              "ORDER BY id");
    ASSERT_EQ(3U, inner_sub.size());
    EXPECT_EQ("u1", inner_sub[0][1].text_value()->bytes());
    EXPECT_EQ("u2", inner_sub[1][1].text_value()->bytes());
    EXPECT_EQ(SqlValueType::Null, inner_sub[2][1].type());

    const auto inner_in = Query(
        session, "SELECT id FROM (SELECT id FROM t WHERE id IN (SELECT k FROM u)) d ORDER BY id");
    ASSERT_EQ(2U, inner_in.size());
    EXPECT_EQ(1, *inner_in[0][0].integer_value());
    EXPECT_EQ(2, *inner_in[1][0].integer_value());

    const auto grouped_outer =
        Query(session,
              "SELECT g, sum(v) AS total FROM (SELECT lower(x) AS g, y AS v FROM t) d "
              "GROUP BY g HAVING sum(v) >= 20 ORDER BY total DESC LIMIT 1 OFFSET 0");
    ASSERT_EQ(1U, grouped_outer.size());
    EXPECT_EQ("a", grouped_outer[0][0].text_value()->bytes());
    EXPECT_EQ(40, *grouped_outer[0][1].integer_value());
  }

  // 3. Multi-way joins, sqlite_schema derived table, empty sides in outer joins, qualified
  // wildcards.
  {
    const auto three_using = Query(session,
                                   "SELECT a.k, a.v1, b.v2, c.v3 FROM (SELECT 1 AS k, 'a' AS v1) a "
                                   "JOIN (SELECT 1 AS k, 'b' AS v2) b USING (k) "
                                   "JOIN (SELECT 1 AS k, 'c' AS v3) c USING (k)");
    ASSERT_EQ(1U, three_using.size());
    EXPECT_EQ(1, *three_using[0][0].integer_value());
    EXPECT_EQ("a", three_using[0][1].text_value()->bytes());
    EXPECT_EQ("b", three_using[0][2].text_value()->bytes());
    EXPECT_EQ("c", three_using[0][3].text_value()->bytes());

    const auto schema_derived = Query(
        session,
        "SELECT name FROM (SELECT name FROM sqlite_schema WHERE type = 'table') d ORDER BY name");
    ASSERT_EQ(2U, schema_derived.size());
    EXPECT_EQ("t", schema_derived[0][0].text_value()->bytes());
    EXPECT_EQ("u", schema_derived[1][0].text_value()->bytes());

    const auto empty_left =
        Query(session, "SELECT d.a, t.id FROM (SELECT 1 AS a WHERE 0) d LEFT JOIN t ON d.a = t.id");
    EXPECT_TRUE(empty_left.empty());

    const auto empty_right_join = Query(
        session,
        "SELECT d.a, t.id FROM (SELECT 1 AS a WHERE 0) d RIGHT JOIN t ON d.a = t.id ORDER BY t.id");
    ASSERT_EQ(3U, empty_right_join.size());
    EXPECT_EQ(SqlValueType::Null, empty_right_join[0][0].type());
    EXPECT_EQ(1, *empty_right_join[0][1].integer_value());

    const auto empty_full_join = Query(
        session,
        "SELECT t.id, d.a FROM t FULL JOIN (SELECT 1 AS a WHERE 0) d ON t.id = d.a ORDER BY t.id");
    ASSERT_EQ(3U, empty_full_join.size());
    EXPECT_EQ(SqlValueType::Null, empty_full_join[2][1].type());

    const auto qual_stars =
        Query(session, "SELECT d1.*, d2.* FROM (SELECT 1 AS a) d1 JOIN (SELECT 2 AS a) d2");
    ASSERT_EQ(1U, qual_stars.size());
    EXPECT_EQ(1, *qual_stars[0][0].integer_value());
    EXPECT_EQ(2, *qual_stars[0][1].integer_value());

    const auto qual_using_star = Query(
        session, "SELECT d1.* FROM (SELECT 1 AS a, 10 AS b) d1 JOIN (SELECT 1 AS a) d2 USING (a)");
    ASSERT_EQ(1U, qual_using_star.size());
    EXPECT_EQ(1, *qual_using_star[0][0].integer_value());
    EXPECT_EQ(10, *qual_using_star[0][1].integer_value());
  }

  // 4. Prepared statement Reset() + parameter rebind inside derived tables.
  {
    auto prep = Must(session.Prepare(
        Utf8View{"SELECT a FROM (SELECT ?1 AS a UNION ALL SELECT ?2) d ORDER BY a"}));
    ASSERT_TRUE(prep.statement.has_value());
    ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(20)).has_value());
    ASSERT_TRUE(prep.statement->Bind(2, SqlValue::Integer(10)).has_value());
    EXPECT_EQ(WriteStep::Row, Must(prep.statement->Step()));
    EXPECT_EQ(10, *prep.statement->row()[0].integer_value());
    EXPECT_EQ(WriteStep::Row, Must(prep.statement->Step()));
    EXPECT_EQ(20, *prep.statement->row()[0].integer_value());
    EXPECT_EQ(WriteStep::Done, Must(prep.statement->Step()));

    ASSERT_TRUE(prep.statement->Reset().has_value());
    ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(5)).has_value());
    ASSERT_TRUE(prep.statement->Bind(2, SqlValue::Integer(3)).has_value());
    EXPECT_EQ(WriteStep::Row, Must(prep.statement->Step()));
    EXPECT_EQ(3, *prep.statement->row()[0].integer_value());
    EXPECT_EQ(WriteStep::Row, Must(prep.statement->Step()));
    EXPECT_EQ(5, *prep.statement->row()[0].integer_value());
    EXPECT_EQ(WriteStep::Done, Must(prep.statement->Step()));
    ASSERT_TRUE(prep.statement->Finalize().has_value());
  }

  // 5. Double-nested correlated derived tables, DISTINCT+ORDER+LIMIT correlated, EXISTS/scalar
  // early stop.
  {
    const auto double_corr = Query(
        session,
        "SELECT id, (SELECT d1.v FROM (SELECT d2.w AS v FROM (SELECT t.x || '?' AS w) d2) d1) "
        "FROM t ORDER BY id");
    ASSERT_EQ(3U, double_corr.size());
    EXPECT_EQ("a?", double_corr[0][1].text_value()->bytes());
    EXPECT_EQ("b?", double_corr[1][1].text_value()->bytes());
    EXPECT_EQ("A?", double_corr[2][1].text_value()->bytes());

    const auto corr_distinct = Query(
        session,
        "SELECT outer_t.id, "
        "(SELECT d.v FROM (SELECT DISTINCT y + outer_t.id AS v FROM t ORDER BY v DESC LIMIT 1) d), "
        "(SELECT d.v FROM (SELECT DISTINCT y + t.id AS v FROM t ORDER BY v DESC LIMIT 1) d) "
        "FROM t AS outer_t ORDER BY outer_t.id");
    ASSERT_EQ(3U, corr_distinct.size());
    EXPECT_EQ(31, *corr_distinct[0][1].integer_value());
    EXPECT_EQ(32, *corr_distinct[1][1].integer_value());
    EXPECT_EQ(33, *corr_distinct[2][1].integer_value());
    EXPECT_EQ(33, *corr_distinct[0][2].integer_value());
    EXPECT_EQ(33, *corr_distinct[1][2].integer_value());
    EXPECT_EQ(33, *corr_distinct[2][2].integer_value());

    const auto early =
        Query(session,
              "SELECT EXISTS(SELECT * FROM (SELECT 1 AS a UNION ALL SELECT 2) d), "
              "(SELECT a FROM (SELECT 10 AS a UNION ALL SELECT 20) d ORDER BY a DESC LIMIT 1), "
              "(SELECT a FROM (SELECT 10 AS a WHERE 0) d)");
    ASSERT_EQ(1U, early.size());
    EXPECT_EQ(1, *early[0][0].integer_value());
    EXPECT_EQ(20, *early[0][1].integer_value());
    EXPECT_EQ(SqlValueType::Null, early[0][2].type());

    const auto nulls = Query(session,
                             "SELECT column1, count(*) FROM (VALUES (NULL), (NULL), (1)) d GROUP "
                             "BY column1 ORDER BY column1");
    ASSERT_EQ(2U, nulls.size());
    EXPECT_EQ(SqlValueType::Null, nulls[0][0].type());
    EXPECT_EQ(2, *nulls[0][1].integer_value());
    EXPECT_EQ(1, *nulls[1][0].integer_value());
    EXPECT_EQ(1, *nulls[1][1].integer_value());
  }

  // 6. UPDATE with derived tables in SET and WHERE IN.
  {
    Exec(session,
         "UPDATE t SET y = (SELECT v FROM (SELECT 999 AS v) d) "
         "WHERE id IN (SELECT k FROM (SELECT 1 AS k) d2)");
    const auto updated = Query(session, "SELECT id, y FROM t ORDER BY id");
    ASSERT_EQ(3U, updated.size());
    EXPECT_EQ(999, *updated[0][1].integer_value());
    EXPECT_EQ(20, *updated[1][1].integer_value());
  }

  // 7. Invalid nested derived table errors.
  for (const std::string_view sql : {
           "SELECT * FROM (SELECT *)",
           "SELECT * FROM (SELECT * FROM missing_tbl)",
           "SELECT * FROM (SELECT missing_col FROM t)",
           "SELECT a.* FROM (SELECT 1 AS k) a JOIN (SELECT 2 AS k) a ON 1",
           "SELECT * FROM (SELECT 1 AS k) a JOIN (SELECT 2 AS k) a ON 1",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_FALSE(session.Prepare(Utf8View{sql}).has_value());
  }

  // 8. Review regression matrix: single-producer NativeCompound under outer ORDER BY LIMIT ?,
  // duplicate-alias wildcard disambiguation, :N suffix stripping, compound affinity, outer GROUP
  // BY.
  {
    // P0 #2: JOIN ... ORDER BY and compound ... ORDER BY under outer ORDER BY ... LIMIT ?
    for (const std::string_view sql : {
             "SELECT v FROM (SELECT 2 AS v UNION ALL SELECT 1 ORDER BY 1) d ORDER BY v LIMIT ?1",
             "SELECT id FROM (SELECT t.id FROM t JOIN u ON t.id = u.k ORDER BY t.id DESC) d "
             "ORDER BY id LIMIT ?1",
         }) {
      SCOPED_TRACE(sql);
      auto prep = Must(session.Prepare(Utf8View{sql}));
      ASSERT_TRUE(prep.statement.has_value());
      ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(1)).has_value());
      EXPECT_EQ(WriteStep::Row, Must(prep.statement->Step()));
      EXPECT_EQ(1, *prep.statement->row()[0].integer_value());
      EXPECT_EQ(WriteStep::Done, Must(prep.statement->Step()));
      ASSERT_TRUE(prep.statement->Reset().has_value());
      ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(-1)).has_value());
      int rows = 0;
      while (Must(prep.statement->Step()) == WriteStep::Row) {
        ++rows;
      }
      EXPECT_GE(rows, 2);
      ASSERT_TRUE(prep.statement->Finalize().has_value());
    }

    // P0 #3: allowed wildcard cases (catalog table + derived table same alias; unaliased pair).
    const auto table_and_derived =
        Query(session, "SELECT * FROM t a JOIN (SELECT 1 AS id) a ON 1 LIMIT 1");
    ASSERT_EQ(1U, table_and_derived.size());
    EXPECT_EQ(4U, table_and_derived[0].size());

    const auto unaliased_pair =
        Query(session, "SELECT * FROM (SELECT 1 AS k) JOIN (SELECT 2 AS k)");
    ASSERT_EQ(1U, unaliased_pair.size());
    EXPECT_EQ(1, *unaliased_pair[0][0].integer_value());
    EXPECT_EQ(2, *unaliased_pair[0][1].integer_value());

    // P0 #4: SQLite trailing :N suffix stripping on duplicate derived column names.
    const auto suffix_strip_1 =
        Query(session, "SELECT a, \"a:1\", \"a:2\" FROM (SELECT 1 AS a, 2 AS a, 3 AS \"a:1\")");
    ASSERT_EQ(1U, suffix_strip_1.size());
    EXPECT_EQ(1, *suffix_strip_1[0][0].integer_value());
    EXPECT_EQ(2, *suffix_strip_1[0][1].integer_value());
    EXPECT_EQ(3, *suffix_strip_1[0][2].integer_value());

    const auto suffix_strip_2 =
        Query(session, "SELECT \"a:1\", \"a:2\" FROM (SELECT 1 AS \"a:1\", 2 AS \"a:1\")");
    ASSERT_EQ(1U, suffix_strip_2.size());
    EXPECT_EQ(1, *suffix_strip_2[0][0].integer_value());
    EXPECT_EQ(2, *suffix_strip_2[0][1].integer_value());

    const auto suffix_strip_colon =
        Query(session, "SELECT \"a:\", \"a:1\" FROM (SELECT 1 AS \"a:\", 2 AS \"a:\")");
    ASSERT_EQ(1U, suffix_strip_colon.size());
    EXPECT_EQ(1, *suffix_strip_colon[0][0].integer_value());
    EXPECT_EQ(2, *suffix_strip_colon[0][1].integer_value());

    // P0 #5: Compound derived table affinities vs SQLite 3.54.0.
    Exec(session, "CREATE TABLE aff(y INT, z REAL)");
    Exec(session, "INSERT INTO aff VALUES (10, 1)");
    const auto real_union_int = Query(
        session, "SELECT typeof(z), z = '10' FROM (SELECT z FROM aff UNION ALL SELECT y FROM aff)");
    ASSERT_EQ(2U, real_union_int.size());
    EXPECT_EQ("real", real_union_int[0][0].text_value()->bytes());
    EXPECT_EQ(0, *real_union_int[0][1].integer_value());
    EXPECT_EQ("real", real_union_int[1][0].text_value()->bytes());
    EXPECT_EQ(1, *real_union_int[1][1].integer_value());

    const auto int_union_arith =
        Query(session, "SELECT a = '10' FROM (SELECT y AS a FROM aff UNION ALL SELECT 10 + 0)");
    ASSERT_EQ(2U, int_union_arith.size());
    EXPECT_EQ(1, *int_union_arith[0][0].integer_value());
    EXPECT_EQ(1, *int_union_arith[1][0].integer_value());

    const auto int_union_blob =
        Query(session, "SELECT a = '10' FROM (SELECT y AS a FROM aff UNION ALL SELECT X'31')");
    ASSERT_EQ(2U, int_union_blob.size());
    EXPECT_EQ(1, *int_union_blob[0][0].integer_value());
    EXPECT_EQ(0, *int_union_blob[1][0].integer_value());

    const auto cast_real_union_int = Query(
        session, "SELECT typeof(a), a = '1' FROM (SELECT CAST(1 AS REAL) AS a UNION ALL SELECT 2)");
    ASSERT_EQ(2U, cast_real_union_int.size());
    EXPECT_EQ("real", cast_real_union_int[0][0].text_value()->bytes());
    EXPECT_EQ(1, *cast_real_union_int[0][1].integer_value());
    EXPECT_EQ("integer", cast_real_union_int[1][0].text_value()->bytes());
    EXPECT_EQ(0, *cast_real_union_int[1][1].integer_value());

    // P1 #4: Explicit identifier spelling vs wildcard casing.
    Exec(session, "CREATE TABLE uc(X TEXT)");
    Exec(session, "INSERT INTO uc VALUES ('hi')");
    {
      auto p1 = Must(session.Prepare(Utf8View{"SELECT * FROM (SELECT x FROM uc)"}));
      ASSERT_TRUE(p1.statement.has_value());
      ASSERT_EQ(1U, p1.statement->result_columns().size());
      EXPECT_EQ("x", p1.statement->result_columns()[0].name);
      ASSERT_TRUE(p1.statement->Finalize().has_value());

      auto p2 = Must(session.Prepare(Utf8View{"SELECT * FROM (SELECT * FROM uc)"}));
      ASSERT_TRUE(p2.statement.has_value());
      ASSERT_EQ(1U, p2.statement->result_columns().size());
      EXPECT_EQ("X", p2.statement->result_columns()[0].name);
      ASSERT_TRUE(p2.statement->Finalize().has_value());
    }

    // Correlated derived table referencing outer GROUP BY aggregate.
    const auto corr_group_agg =
        Query(session,
              "SELECT lower(t.x), (SELECT d.v FROM (SELECT sum(t.y) AS v) d) "
              "FROM t GROUP BY lower(t.x) ORDER BY lower(t.x)");
    ASSERT_EQ(2U, corr_group_agg.size());
    EXPECT_EQ("a", corr_group_agg[0][0].text_value()->bytes());
    EXPECT_EQ(1029, *corr_group_agg[0][1].integer_value());  // 999 + 30 after UPDATE above
    EXPECT_EQ("b", corr_group_agg[1][0].text_value()->bytes());
    EXPECT_EQ(20, *corr_group_agg[1][1].integer_value());
  }
}

TEST(CoreExpressionsTest, CommonTableExpressionsNonRecursiveAndScoping) {
  TempDatabase db{"cte-nonrecursive"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, val INT)");
  Exec(session, "INSERT INTO t VALUES (1, 'alpha', 10)");
  Exec(session, "INSERT INTO t VALUES (2, 'beta', 20)");
  Exec(session, "INSERT INTO t VALUES (3, 'gamma', 30)");

  // 1. Basic CTE, explicit column list, duplicate explicit column names (:1 suffix), MATERIALIZED
  // / NOT MATERIALIZED hints.
  {
    const auto basic = Query(session,
                             "WITH c AS (SELECT id, val FROM t WHERE val >= 20) "
                             "SELECT id, val FROM c ORDER BY id");
    ASSERT_EQ(2U, basic.size());
    EXPECT_EQ(2, *basic[0][0].integer_value());
    EXPECT_EQ(20, *basic[0][1].integer_value());
    EXPECT_EQ(3, *basic[1][0].integer_value());
    EXPECT_EQ(30, *basic[1][1].integer_value());

    const auto cols = Query(session,
                            "WITH c(a, b) AS MATERIALIZED (SELECT 10, 20), "
                            "d(p, q) AS NOT MATERIALIZED (SELECT a + 1, b + 2 FROM c) "
                            "SELECT p, q FROM d");
    ASSERT_EQ(1U, cols.size());
    EXPECT_EQ(11, *cols[0][0].integer_value());
    EXPECT_EQ(22, *cols[0][1].integer_value());

    auto dup_prep =
        Must(session.Prepare(Utf8View{"WITH a(x, x) AS (SELECT 1, 2) SELECT * FROM a"}));
    ASSERT_TRUE(dup_prep.statement.has_value());
    ASSERT_EQ(2U, dup_prep.statement->result_columns().size());
    EXPECT_EQ("x", dup_prep.statement->result_columns()[0].name);
    EXPECT_EQ("x:1", dup_prep.statement->result_columns()[1].name);
    ASSERT_TRUE(dup_prep.statement->Finalize().has_value());
  }

  // 2. Forward references, chained CTEs, multi-reference self-join, NATURAL / USING join.
  {
    const auto forward = Query(session,
                               "WITH a AS (SELECT * FROM b), b AS (SELECT 42 AS k) "
                               "SELECT k FROM a");
    ASSERT_EQ(1U, forward.size());
    EXPECT_EQ(42, *forward[0][0].integer_value());

    const auto self_join =
        Query(session,
              "WITH c(k) AS (VALUES (1), (2), (3)) "
              "SELECT a.k, b.k FROM c AS a JOIN c AS b ON a.k < b.k ORDER BY a.k, b.k");
    ASSERT_EQ(3U, self_join.size());
    EXPECT_EQ(1, *self_join[0][0].integer_value());
    EXPECT_EQ(2, *self_join[0][1].integer_value());
    EXPECT_EQ(1, *self_join[1][0].integer_value());
    EXPECT_EQ(3, *self_join[1][1].integer_value());
    EXPECT_EQ(2, *self_join[2][0].integer_value());
    EXPECT_EQ(3, *self_join[2][1].integer_value());

    const auto using_join = Query(session,
                                  "WITH c AS (SELECT id, val FROM t) "
                                  "SELECT id, c1.val, c2.val FROM c AS c1 JOIN c AS c2 USING (id) "
                                  "ORDER BY id");
    ASSERT_EQ(3U, using_join.size());
    EXPECT_EQ(10, *using_join[0][1].integer_value());
    EXPECT_EQ(10, *using_join[0][2].integer_value());
  }

  // 3. Shadowing catalog tables, main.t bypass, lexical scoping across nested WITH clauses.
  {
    const auto shadow = Query(session,
                              "WITH t AS (SELECT 99 AS val) "
                              "SELECT t.val, main_t.val FROM t, main.t AS main_t "
                              "WHERE main_t.id = 1");
    ASSERT_EQ(1U, shadow.size());
    EXPECT_EQ(99, *shadow[0][0].integer_value());
    EXPECT_EQ(10, *shadow[0][1].integer_value());

    const auto nested_shadow =
        Query(session,
              "WITH a AS (SELECT 1 AS x), b AS (WITH a AS (SELECT 2 AS x) SELECT * FROM a) "
              "SELECT a.x, b.x FROM a, b");
    ASSERT_EQ(1U, nested_shadow.size());
    EXPECT_EQ(1, *nested_shadow[0][0].integer_value());
    EXPECT_EQ(2, *nested_shadow[0][1].integer_value());

    const auto sub_with = Query(session,
                                "WITH a AS (SELECT 1 AS x) "
                                "SELECT * FROM (WITH a AS (SELECT 2 AS x) SELECT * FROM a)");
    ASSERT_EQ(1U, sub_with.size());
    EXPECT_EQ(2, *sub_with[0][0].integer_value());

    const auto qualified_star =
        Query(session, "WITH a AS (SELECT 1 AS x, 2 AS y) SELECT a.* FROM a");
    ASSERT_EQ(1U, qualified_star.size());
    EXPECT_EQ(1, *qualified_star[0][0].integer_value());
    EXPECT_EQ(2, *qualified_star[0][1].integer_value());

    // Unused CTE with broken reference or ragged VALUES is not evaluated, matching SQLite.
    const auto unused = Query(session, "WITH unused AS (SELECT * FROM nonexistent) SELECT 7");
    ASSERT_EQ(1U, unused.size());
    EXPECT_EQ(7, *unused[0][0].integer_value());

    const auto unused_values = Query(session, "WITH unused AS (VALUES (1, 2), (3)) SELECT 9");
    ASSERT_EQ(1U, unused_values.size());
    EXPECT_EQ(9, *unused_values[0][0].integer_value());

    // Positional parameters in unused and multi-referenced CTEs.
    {
      auto prep =
          Must(session.Prepare(Utf8View{"WITH unused AS (SELECT ?), c(x) AS (SELECT ?) "
                                        "SELECT a.x + b.x FROM c AS a JOIN c AS b"}));
      ASSERT_TRUE(prep.statement.has_value());
      ASSERT_TRUE(prep.statement->Bind(1, SqlValue::Integer(999)).has_value());
      ASSERT_TRUE(prep.statement->Bind(2, SqlValue::Integer(21)).has_value());
      EXPECT_EQ(WriteStep::Row, Must(prep.statement->Step()));
      EXPECT_EQ(42, *prep.statement->row()[0].integer_value());
      EXPECT_EQ(WriteStep::Done, Must(prep.statement->Step()));
      ASSERT_TRUE(prep.statement->Finalize().has_value());
    }
  }

  // 4. Correlated CTEs, WITH inside scalar/IN/EXISTS subqueries, and WITH on INSERT/UPDATE/DELETE.
  {
    const auto corr = Query(session,
                            "SELECT t.id, (WITH c AS (SELECT t.val + 5 AS v) SELECT v FROM c) "
                            "FROM t ORDER BY t.id");
    ASSERT_EQ(3U, corr.size());
    EXPECT_EQ(15, *corr[0][1].integer_value());
    EXPECT_EQ(25, *corr[1][1].integer_value());
    EXPECT_EQ(35, *corr[2][1].integer_value());

    const auto outer_cte_in_sub =
        Query(session,
              "WITH base AS (SELECT 100 AS bonus) "
              "SELECT t.id, (SELECT t.val + bonus FROM base) FROM t "
              "WHERE t.id IN (WITH ids AS (SELECT 1 UNION ALL SELECT 3) SELECT * FROM ids) "
              "AND EXISTS (WITH ok AS (SELECT 1) SELECT * FROM ok) ORDER BY t.id");
    ASSERT_EQ(2U, outer_cte_in_sub.size());
    EXPECT_EQ(1, *outer_cte_in_sub[0][0].integer_value());
    EXPECT_EQ(110, *outer_cte_in_sub[0][1].integer_value());
    EXPECT_EQ(3, *outer_cte_in_sub[1][0].integer_value());
    EXPECT_EQ(130, *outer_cte_in_sub[1][1].integer_value());

    Exec(session,
         "WITH seed(id, name, val) AS (SELECT 4, 'delta', 40) "
         "INSERT INTO t VALUES ((SELECT id FROM seed), (SELECT name FROM seed), "
         "(SELECT val FROM seed))");
    Exec(session,
         "WITH bump(delta) AS (SELECT 5) "
         "UPDATE t SET val = val + (SELECT delta FROM bump) "
         "WHERE id IN (WITH pick(k) AS (SELECT 2 UNION ALL SELECT 4) SELECT k FROM pick)");
    Exec(session,
         "WITH drop_ids(k) AS (SELECT 1) DELETE FROM t WHERE id IN (SELECT k FROM drop_ids)");

    const auto after_dml = Query(session, "SELECT id, val FROM t ORDER BY id");
    ASSERT_EQ(3U, after_dml.size());
    EXPECT_EQ(2, *after_dml[0][0].integer_value());
    EXPECT_EQ(25, *after_dml[0][1].integer_value());
    EXPECT_EQ(3, *after_dml[1][0].integer_value());
    EXPECT_EQ(30, *after_dml[1][1].integer_value());
    EXPECT_EQ(4, *after_dml[2][0].integer_value());
    EXPECT_EQ(45, *after_dml[2][1].integer_value());
  }

  // 5. Error rejection parity.
  for (const std::string_view invalid : {
           "WITH a AS (SELECT 1), a AS (SELECT 2) SELECT 1",
           "WITH a AS (SELECT 1), a AS (SELECT 2) DELETE FROM t",
           "WITH unused AS (WITH d AS (SELECT 1), d AS (SELECT 2) SELECT * FROM d) SELECT 1",
           "WITH unused AS (SELECT * FROM (WITH d AS (SELECT 1), d AS (SELECT 2) SELECT * FROM d)) "
           "SELECT 1",
           "WITH a(x) AS (SELECT 1, 2) SELECT * FROM a",
           "WITH a AS (SELECT * FROM a) SELECT * FROM a",
           "WITH a AS (SELECT * FROM b), b AS (SELECT * FROM a) SELECT * FROM a",
           "WITH a AS (SELECT * FROM x) SELECT * FROM (WITH x AS (SELECT 1) SELECT * FROM a)",
           "WITH a AS (SELECT 1 AS x) SELECT * FROM main.a",
           "WITH a AS (SELECT 1 AS x) SELECT main.a.x FROM a",
           "WITH a AS (SELECT 1 AS x) SELECT a.x FROM a AS b",
           "WITH a AS (SELECT 1 AS x) SELECT * FROM a, a",
       }) {
    SCOPED_TRACE(invalid);
    EXPECT_FALSE(session.Prepare(Utf8View{invalid}).has_value()) << "Expected error: " << invalid;
  }

  // Deep CTE chains reject cleanly without stack overflow; moderate chains succeed.
  {
    auto make_chain = [](int depth) {
      std::string sql = "WITH c0 AS (SELECT 1 AS x)";
      for (int i = 1; i <= depth; ++i) {
        sql += ", c" + std::to_string(i) + " AS (SELECT x + 1 AS x FROM c" + std::to_string(i - 1) +
               ")";
      }
      sql += " SELECT x FROM c" + std::to_string(depth);
      return sql;
    };
    const auto ok_chain = Query(session, make_chain(10));
    ASSERT_EQ(1U, ok_chain.size());
    EXPECT_EQ(11, *ok_chain[0][0].integer_value());

    EXPECT_FALSE(session.Prepare(Utf8View{make_chain(60)}).has_value());
  }
}
}  // namespace
}  // namespace modern_sqlite
