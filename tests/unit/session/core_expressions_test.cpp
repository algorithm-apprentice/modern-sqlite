#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite {
namespace {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    path_ = std::filesystem::temp_directory_path() /
            ("modern-sqlite-core-expr-" + std::string{label} + "-" +
             std::to_string(counter.fetch_add(1U)) + ".db");
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

  ~TempDatabase() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    std::filesystem::remove(path_.string() + "-journal", ec);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

template <typename T>
[[nodiscard]] T Must(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void Exec(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  ASSERT_TRUE(prepared.statement.has_value());
  while (Must(prepared.statement->Step()) == WriteStep::kRow) {
  }
  ASSERT_TRUE(prepared.statement->Finalize().has_value());
}

[[nodiscard]] std::vector<std::vector<SqlValue>> Query(WriteSession& session,
                                                       std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    throw std::runtime_error("expected statement");
  }
  std::vector<std::vector<SqlValue>> rows;
  while (Must(prepared.statement->Step()) == WriteStep::kRow) {
    std::vector<SqlValue> row;
    row.reserve(prepared.statement->row().size());
    for (const SqlValue& cell : prepared.statement->row()) {
      row.push_back(cell.Clone());
    }
    rows.push_back(std::move(row));
  }
  if (!prepared.statement->Finalize().has_value()) {
    throw std::runtime_error("finalize failed");
  }
  return rows;
}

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
  EXPECT_EQ(SqlValueType::kNull, between_nulls[0][1].type());
  EXPECT_EQ(SqlValueType::kNull, between_nulls[0][2].type());
  EXPECT_EQ(0, *between_nulls[0][3].integer_value());
  EXPECT_EQ(1, *between_nulls[0][4].integer_value());
  EXPECT_EQ(SqlValueType::kNull, between_nulls[0][5].type());
  EXPECT_EQ(SqlValueType::kNull, between_nulls[0][6].type());
  EXPECT_EQ(1, *between_nulls[0][7].integer_value());
  EXPECT_EQ(SqlValueType::kNull, between_nulls[0][8].type());
  EXPECT_EQ(SqlValueType::kNull, between_nulls[0][9].type());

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
  EXPECT_EQ(SqlValueType::kNull, searched[0][2].type());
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
  EXPECT_EQ(SqlValueType::kNull, simple[0][2].type());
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
  EXPECT_EQ(SqlValueType::kNull, basic[0][11].type());
  EXPECT_EQ(SqlValueType::kNull, basic[0][12].type());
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
  EXPECT_EQ(SqlValueType::kNull, correlated[3][1].type());
  EXPECT_EQ(SqlValueType::kNull, correlated[3][2].type());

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
  EXPECT_EQ(SqlValueType::kNull, compound_rules[0][4].type());
  EXPECT_EQ(1, *compound_rules[0][5].integer_value());
  EXPECT_EQ(SqlValueType::kNull, compound_rules[0][6].type());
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
  EXPECT_EQ(WriteStep::kRow, Must(prepared.statement->Step()));
  EXPECT_EQ(1, *prepared.statement->row()[0].integer_value());
  EXPECT_EQ(WriteStep::kDone, Must(prepared.statement->Step()));
  ASSERT_TRUE(prepared.statement->Reset().has_value());
  ASSERT_TRUE(prepared.statement->Bind(1, SqlValue::Integer(2)).has_value());
  EXPECT_EQ(WriteStep::kRow, Must(prepared.statement->Step()));
  EXPECT_EQ(2, *prepared.statement->row()[0].integer_value());
  EXPECT_EQ(WriteStep::kDone, Must(prepared.statement->Step()));
  ASSERT_TRUE(prepared.statement->Finalize().has_value());
}

}  // namespace
}  // namespace modern_sqlite
