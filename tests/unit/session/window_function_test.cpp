#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/session/read_session.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    path_ =
        std::filesystem::temp_directory_path() / ("modern-sqlite-win-" + std::string{label} + "-" +
                                                  std::to_string(counter.fetch_add(1U)) + ".db");
    journal_path_ = std::filesystem::path{path_.string() + "-journal"};
    wal_path_ = std::filesystem::path{path_.string() + "-wal"};
    shm_path_ = std::filesystem::path{path_.string() + "-shm"};
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

  ~TempDatabase() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    std::filesystem::remove(journal_path_, ec);
    std::filesystem::remove(wal_path_, ec);
    std::filesystem::remove(shm_path_, ec);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
  std::filesystem::path journal_path_;
  std::filesystem::path wal_path_;
  std::filesystem::path shm_path_;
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
  while (Must(prepared.statement->Step()) == WriteStep::Row) {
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
  while (Must(prepared.statement->Step()) == WriteStep::Row) {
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

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> TryQuery(WriteSession& session,
                                                                  std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (!prepared->statement.has_value()) {
    return std::unexpected(Error::Create(ErrorCode::Internal, "expected statement"));
  }
  std::vector<std::vector<SqlValue>> rows;
  while (true) {
    auto step = prepared->statement->Step();
    if (!step.has_value()) {
      const auto ignored_fin = prepared->statement->Finalize();
      static_cast<void>(ignored_fin);
      return std::unexpected(std::move(step.error()));
    }
    if (*step != WriteStep::Row) {
      break;
    }
    std::vector<SqlValue> row;
    row.reserve(prepared->statement->row().size());
    for (const SqlValue& cell : prepared->statement->row()) {
      row.push_back(cell.Clone());
    }
    rows.push_back(std::move(row));
  }
  auto fin = prepared->statement->Finalize();
  if (!fin.has_value()) {
    return std::unexpected(std::move(fin.error()));
  }
  return rows;
}

[[nodiscard]] std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return "NULL";
    case SqlValueType::Integer:
      return "I:" + std::to_string(value.integer_value().value_or(0));
    case SqlValueType::Real: {
      std::array<char, 64> buf{};
      static_cast<void>(
          std::snprintf(buf.data(), buf.size(), "R:%.6g", value.real_value().value_or(0.0)));
      return std::string{buf.data()};
    }
    case SqlValueType::Text: {
      const auto text = value.text_value();
      return "T:" + std::string{text.has_value() ? text->bytes() : std::string_view{}};
    }
    case SqlValueType::Blob: {
      const auto blob = value.blob_value();
      return "B:" + std::to_string(blob.has_value() ? blob->size_bytes() : std::size_t{0});
    }
  }
  return "?";
}

[[nodiscard]] std::vector<std::string> FormatRows(const std::vector<std::vector<SqlValue>>& rows) {
  std::vector<std::string> out;
  out.reserve(rows.size());
  for (const auto& row : rows) {
    std::string line;
    for (std::size_t i = 0; i < row.size(); ++i) {
      if (i > 0U) {
        line.append("|");
      }
      line.append(FormatValue(row[i]));
    }
    out.push_back(std::move(line));
  }
  return out;
}

TEST(WindowFunctionTest, RankingFunctionsWithPartitionsAndTies) {
  const TempDatabase db{"ranking"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE scores(dept TEXT, val INT)");
  Exec(session, "INSERT INTO scores VALUES('A', 10)");
  Exec(session, "INSERT INTO scores VALUES('A', 20)");
  Exec(session, "INSERT INTO scores VALUES('A', 20)");
  Exec(session, "INSERT INTO scores VALUES('A', 30)");
  Exec(session, "INSERT INTO scores VALUES('B', 5)");

  const auto rows = Query(session,
                          "SELECT dept, val, "
                          "ROW_NUMBER() OVER w, RANK() OVER w, DENSE_RANK() OVER w, "
                          "ROUND(PERCENT_RANK() OVER w, 4), ROUND(CUME_DIST() OVER w, 4), "
                          "NTILE(3) OVER w "
                          "FROM scores "
                          "WINDOW w AS (PARTITION BY dept ORDER BY val) "
                          "ORDER BY dept, val, ROW_NUMBER() OVER w");

  EXPECT_EQ((std::vector<std::string>{
                "T:A|I:10|I:1|I:1|I:1|R:0|R:0.25|I:1",
                "T:A|I:20|I:2|I:2|I:2|R:0.3333|R:0.75|I:1",
                "T:A|I:20|I:3|I:2|I:2|R:0.3333|R:0.75|I:2",
                "T:A|I:30|I:4|I:4|I:3|R:1|R:1|I:3",
                "T:B|I:5|I:1|I:1|I:1|R:0|R:1|I:1",
            }),
            FormatRows(rows));
}

TEST(WindowFunctionTest, ValueNavigationFunctionsLagLeadFirstLastNth) {
  const TempDatabase db{"nav"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(grp TEXT, k INT, v TEXT)");
  Exec(session, "INSERT INTO t VALUES('A', 1, 'a1')");
  Exec(session, "INSERT INTO t VALUES('A', 2, 'a2')");
  Exec(session, "INSERT INTO t VALUES('A', 3, 'a3')");
  Exec(session, "INSERT INTO t VALUES('B', 1, 'b1')");
  Exec(session, "INSERT INTO t VALUES('B', 2, 'b2')");

  const auto nav =
      Query(session,
            "SELECT grp, k, "
            "LAG(v) OVER w, LAG(v, 2, 'none') OVER w, LAG(v, -1, 'end') OVER w, "
            "LEAD(v) OVER w, LEAD(v, 2, 'none') OVER w, LEAD(v, 0) OVER w, "
            "FIRST_VALUE(v) OVER (w ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING), "
            "LAST_VALUE(v) OVER (w ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW), "
            "NTH_VALUE(v, 2) OVER (w ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) "
            "FROM t WINDOW w AS (PARTITION BY grp ORDER BY k) ORDER BY grp, k");

  EXPECT_EQ((std::vector<std::string>{
                "T:A|I:1|NULL|T:none|T:a2|T:a2|T:a3|T:a1|T:a1|T:a1|T:a2",
                "T:A|I:2|T:a1|T:none|T:a3|T:a3|T:none|T:a2|T:a1|T:a2|T:a2",
                "T:A|I:3|T:a2|T:a1|T:end|NULL|T:none|T:a3|T:a1|T:a3|T:a2",
                "T:B|I:1|NULL|T:none|T:b2|T:b2|T:none|T:b1|T:b1|T:b1|T:b2",
                "T:B|I:2|T:b1|T:none|T:end|NULL|T:none|T:b2|T:b1|T:b2|T:b2",
            }),
            FormatRows(nav));

  // SQLite-exact LAG/LEAD non-integer float, string, and NULL offsets.
  const auto edge = Query(session,
                          "SELECT k, LAG(v, 1.5, 'd') OVER w, LAG(v, 1.0, 'd') OVER w, "
                          "LAG(v, 'abc', 'd') OVER w, LAG(v, NULL, 'd') OVER w "
                          "FROM t WHERE grp = 'A' WINDOW w AS (ORDER BY k) ORDER BY k");
  EXPECT_EQ((std::vector<std::string>{
                "I:1|T:d|T:d|T:a1|T:d",
                "I:2|T:d|T:a1|T:a2|T:d",
                "I:3|T:d|T:a2|T:a3|T:d",
            }),
            FormatRows(edge));
}

TEST(WindowFunctionTest, AggregateWindowFunctionsAndFilterClause) {
  const TempDatabase db{"agg-filter"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(id INT, v INT, tag TEXT)");
  Exec(session, "INSERT INTO t VALUES(1, 10, 'x')");
  Exec(session, "INSERT INTO t VALUES(2, NULL, 'y')");
  Exec(session, "INSERT INTO t VALUES(3, 20, 'x')");
  Exec(session, "INSERT INTO t VALUES(4, 30, 'y')");

  const auto rows =
      Query(session,
            "SELECT id, "
            "COUNT(*) OVER w, COUNT(v) OVER w, SUM(v) OVER w, TOTAL(v) OVER w, "
            "AVG(v) OVER w, MIN(v) OVER w, MAX(v) OVER w, "
            "GROUP_CONCAT(tag, '-') OVER w, "
            "SUM(v) FILTER (WHERE tag = 'x') OVER w, "
            "COUNT(*) FILTER (WHERE v IS NOT NULL) OVER w "
            "FROM t WINDOW w AS (ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) "
            "ORDER BY id");

  EXPECT_EQ((std::vector<std::string>{
                "I:1|I:1|I:1|I:10|R:10|R:10|I:10|I:10|T:x|I:10|I:1",
                "I:2|I:2|I:1|I:10|R:10|R:10|I:10|I:10|T:x-y|I:10|I:1",
                "I:3|I:3|I:2|I:30|R:30|R:15|I:10|I:20|T:x-y-x|I:30|I:2",
                "I:4|I:4|I:3|I:60|R:60|R:20|I:10|I:30|T:x-y-x-y|I:30|I:3",
            }),
            FormatRows(rows));
}

TEST(WindowFunctionTest, RowsRangeGroupsFramesAndAllExcludeModes) {
  const TempDatabase db{"frames-exclude"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(id INT, k INT, v INT)");
  Exec(session, "INSERT INTO t VALUES(1, 1, 10)");
  Exec(session, "INSERT INTO t VALUES(2, 2, 20)");
  Exec(session, "INSERT INTO t VALUES(3, 2, 30)");
  Exec(session, "INSERT INTO t VALUES(4, 5, 40)");
  Exec(session, "INSERT INTO t VALUES(5, 6, 50)");

  const auto frames = Query(session,
                            "SELECT id, "
                            "SUM(v) OVER (ORDER BY k ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING), "
                            "SUM(v) OVER (ORDER BY k GROUPS BETWEEN 1 PRECEDING AND 1 FOLLOWING), "
                            "SUM(v) OVER (ORDER BY k RANGE BETWEEN 1 PRECEDING AND 1 FOLLOWING), "
                            "SUM(v) OVER (ORDER BY k ROWS BETWEEN 2 PRECEDING AND 1 PRECEDING), "
                            "SUM(v) OVER (ORDER BY k ROWS BETWEEN 1 FOLLOWING AND 2 FOLLOWING) "
                            "FROM t ORDER BY id");

  EXPECT_EQ((std::vector<std::string>{
                "I:1|I:30|I:60|I:60|NULL|I:50",
                "I:2|I:60|I:100|I:60|I:10|I:70",
                "I:3|I:90|I:100|I:60|I:30|I:90",
                "I:4|I:120|I:140|I:90|I:50|I:50",
                "I:5|I:90|I:90|I:90|I:70|NULL",
            }),
            FormatRows(frames));

  const auto excludes = Query(session,
                              "SELECT id, "
                              "SUM(v) OVER (ORDER BY k ROWS BETWEEN UNBOUNDED PRECEDING AND "
                              "UNBOUNDED FOLLOWING EXCLUDE NO OTHERS), "
                              "SUM(v) OVER (ORDER BY k ROWS BETWEEN UNBOUNDED PRECEDING AND "
                              "UNBOUNDED FOLLOWING EXCLUDE CURRENT ROW), "
                              "SUM(v) OVER (ORDER BY k ROWS BETWEEN UNBOUNDED PRECEDING AND "
                              "UNBOUNDED FOLLOWING EXCLUDE GROUP), "
                              "SUM(v) OVER (ORDER BY k ROWS BETWEEN UNBOUNDED PRECEDING AND "
                              "UNBOUNDED FOLLOWING EXCLUDE TIES) "
                              "FROM t ORDER BY id");

  EXPECT_EQ((std::vector<std::string>{
                "I:1|I:150|I:140|I:140|I:150",
                "I:2|I:150|I:130|I:100|I:120",
                "I:3|I:150|I:120|I:100|I:130",
                "I:4|I:150|I:110|I:110|I:150",
                "I:5|I:150|I:100|I:100|I:150",
            }),
            FormatRows(excludes));
}

TEST(WindowFunctionTest, RangeWithDescNullsOrderingMixedTypesAndParameters) {
  const TempDatabase db{"range-edge"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(id INT, k, v INT)");
  Exec(session, "INSERT INTO t VALUES(1, NULL, 1)");
  Exec(session, "INSERT INTO t VALUES(2, NULL, 2)");
  Exec(session, "INSERT INTO t VALUES(3, 10, 10)");
  Exec(session, "INSERT INTO t VALUES(4, 12, 20)");
  Exec(session, "INSERT INTO t VALUES(5, 15, 30)");
  Exec(session, "INSERT INTO t VALUES(6, 'abc', 100)");
  Exec(session, "INSERT INTO t VALUES(7, 'abc', 200)");

  const auto asc =
      Query(session,
            "SELECT id, "
            "SUM(v) OVER (ORDER BY k ASC NULLS FIRST RANGE BETWEEN 2 PRECEDING AND 2 FOLLOWING), "
            "SUM(v) OVER (ORDER BY k DESC NULLS LAST RANGE BETWEEN 2 PRECEDING AND 2 FOLLOWING), "
            "SUM(v) OVER (ORDER BY k ASC NULLS LAST RANGE BETWEEN 2 PRECEDING AND 2 FOLLOWING), "
            "SUM(v) OVER (ORDER BY k DESC NULLS FIRST RANGE BETWEEN 2 PRECEDING AND 2 FOLLOWING) "
            "FROM t ORDER BY id");

  EXPECT_EQ((std::vector<std::string>{
                "I:1|I:3|I:3|I:3|I:3",
                "I:2|I:3|I:3|I:3|I:3",
                "I:3|I:30|I:30|I:30|I:30",
                "I:4|I:30|I:30|I:30|I:30",
                "I:5|I:30|I:30|I:30|I:30",
                "I:6|I:300|I:300|I:300|I:300",
                "I:7|I:300|I:300|I:300|I:300",
            }),
            FormatRows(asc));

  // Bound parameters inside ROWS BETWEEN ?1 PRECEDING AND ?2 FOLLOWING.
  auto prepared = Must(session.Prepare(
      Utf8View{"SELECT id, SUM(v) OVER (ORDER BY id ROWS BETWEEN ?1 PRECEDING AND ?2 FOLLOWING) "
               "FROM t WHERE id BETWEEN 3 AND 5 ORDER BY id"}));
  ASSERT_TRUE(prepared.statement.has_value());
  ASSERT_TRUE(prepared.statement->Bind(1U, SqlValue::Integer(1)).has_value());
  ASSERT_TRUE(prepared.statement->Bind(2U, SqlValue::Integer(0)).has_value());
  std::vector<std::vector<SqlValue>> param_rows;
  while (Must(prepared.statement->Step()) == WriteStep::Row) {
    std::vector<SqlValue> row;
    for (const SqlValue& c : prepared.statement->row()) {
      row.push_back(c.Clone());
    }
    param_rows.push_back(std::move(row));
  }
  ASSERT_TRUE(prepared.statement->Finalize().has_value());
  EXPECT_EQ((std::vector<std::string>{"I:3|I:10", "I:4|I:30", "I:5|I:50"}), FormatRows(param_rows));
}

TEST(WindowFunctionTest, MultipleDistinctWindowsGroupByHavingDistinctCompoundsCtesAndSubqueries) {
  const TempDatabase db{"compose"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE emp(id INT, dept TEXT, sal INT)");
  Exec(session, "INSERT INTO emp VALUES(1, 'eng', 100)");
  Exec(session, "INSERT INTO emp VALUES(2, 'eng', 200)");
  Exec(session, "INSERT INTO emp VALUES(3, 'hr', 80)");
  Exec(session, "INSERT INTO emp VALUES(4, 'hr', 120)");
  Exec(session, "INSERT INTO emp VALUES(5, 'ops', 50)");

  // Multiple distinct OVER specs combined in one expression.
  const auto multi = Query(
      session,
      "SELECT id, "
      "ROW_NUMBER() OVER (ORDER BY id ASC) * 10 + ROW_NUMBER() OVER (ORDER BY sal DESC, id ASC), "
      "SUM(sal) OVER (PARTITION BY dept) - sal "
      "FROM emp ORDER BY id");
  EXPECT_EQ((std::vector<std::string>{
                "I:1|I:13|I:200",
                "I:2|I:21|I:100",
                "I:3|I:34|I:120",
                "I:4|I:42|I:80",
                "I:5|I:55|I:0",
            }),
            FormatRows(multi));

  // GROUP BY + HAVING + aggregate inside window function + ORDER BY aliased window.
  const auto grouped = Query(session,
                             "SELECT dept, SUM(sal) AS total_sal, "
                             "SUM(SUM(sal)) OVER (ORDER BY dept) AS running_total, "
                             "RANK() OVER (ORDER BY SUM(sal) DESC) AS rnk "
                             "FROM emp "
                             "GROUP BY dept "
                             "HAVING COUNT(*) >= 2 "
                             "ORDER BY rnk, dept");
  EXPECT_EQ((std::vector<std::string>{
                "T:eng|I:300|I:300|I:1",
                "T:hr|I:200|I:500|I:2",
            }),
            FormatRows(grouped));

  // DISTINCT applied AFTER window evaluation.
  const auto distinct_win = Query(
      session, "SELECT DISTINCT SUM(sal) OVER (PARTITION BY dept) AS ds FROM emp ORDER BY ds");
  EXPECT_EQ((std::vector<std::string>{"I:50", "I:200", "I:300"}), FormatRows(distinct_win));

  // Window in ORDER BY only + LIMIT / OFFSET.
  const auto order_only = Query(
      session,
      "SELECT id FROM emp ORDER BY ROW_NUMBER() OVER (PARTITION BY dept ORDER BY sal DESC), id "
      "LIMIT 3 OFFSET 1");
  EXPECT_EQ((std::vector<std::string>{"I:4", "I:5", "I:1"}), FormatRows(order_only));

  // CTE + derived table Top-N per group.
  const auto top_n =
      Query(session,
            "WITH ranked AS ("
            "  SELECT id, dept, sal, ROW_NUMBER() OVER (PARTITION BY dept ORDER BY sal DESC) AS rn "
            "  FROM emp"
            ") "
            "SELECT dept, id, sal FROM ranked WHERE rn = 1 ORDER BY dept");
  EXPECT_EQ((std::vector<std::string>{"T:eng|I:2|I:200", "T:hr|I:4|I:120", "T:ops|I:5|I:50"}),
            FormatRows(top_n));

  // Compound UNION ALL where each branch has its own window function.
  const auto compound = Query(
      session,
      "SELECT 'A' AS tag, id, ROW_NUMBER() OVER (ORDER BY id) AS rn FROM emp WHERE dept = 'eng' "
      "UNION ALL "
      "SELECT 'B' AS tag, id, ROW_NUMBER() OVER (ORDER BY id DESC) AS rn FROM emp WHERE dept = "
      "'hr' "
      "ORDER BY tag, rn");
  EXPECT_EQ((std::vector<std::string>{
                "T:A|I:1|I:1",
                "T:A|I:2|I:2",
                "T:B|I:4|I:1",
                "T:B|I:3|I:2",
            }),
            FormatRows(compound));

  // Correlated subquery inside outer SELECT list alongside a window function.
  const auto corr_outer = Query(session,
                                "SELECT e.id, "
                                "(SELECT COUNT(*) FROM emp e2 WHERE e2.dept = e.dept), "
                                "ROW_NUMBER() OVER (ORDER BY e.id) "
                                "FROM emp e WHERE e.id <= 3 ORDER BY e.id");
  EXPECT_EQ((std::vector<std::string>{"I:1|I:2|I:1", "I:2|I:2|I:2", "I:3|I:2|I:3"}),
            FormatRows(corr_outer));

  // Window query inside a correlated scalar subquery.
  const auto corr_inner = Query(session,
                                "SELECT e.id, "
                                "(SELECT SUM(e2.sal + e.id) OVER (ORDER BY e2.id) FROM emp e2 "
                                " WHERE e2.dept = e.dept ORDER BY e2.id DESC LIMIT 1) "
                                "FROM emp e WHERE e.id IN (1, 5) ORDER BY e.id");
  EXPECT_EQ((std::vector<std::string>{"I:1|I:302", "I:5|I:55"}), FormatRows(corr_inner));

  // No FROM clause, empty table with & without aggregate, and named window chaining.
  EXPECT_EQ((std::vector<std::string>{"I:1|I:42"}),
            FormatRows(Query(session, "SELECT ROW_NUMBER() OVER (), SUM(42) OVER ()")));
  EXPECT_TRUE(Query(session, "SELECT id, ROW_NUMBER() OVER () FROM emp WHERE id < 0").empty());
  EXPECT_EQ(
      (std::vector<std::string>{"I:0|I:1"}),
      FormatRows(Query(session, "SELECT COUNT(*), ROW_NUMBER() OVER () FROM emp WHERE id < 0")));

  // Named window chaining: w1 -> w2 -> OVER (w2 ROWS ...).
  const auto chained =
      Query(session,
            "SELECT id, SUM(sal) OVER (w2 ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) "
            "FROM emp WHERE dept = 'eng' "
            "WINDOW w1 AS (PARTITION BY dept), w2 AS (w1 ORDER BY id) "
            "ORDER BY id");
  EXPECT_EQ((std::vector<std::string>{"I:1|I:100", "I:2|I:300"}), FormatRows(chained));
}

TEST(WindowFunctionTest, CollationsInPartitionOrderAndMinMax) {
  const TempDatabase db{"collations"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE words(id INT, grp TEXT, w TEXT)");
  Exec(session, "INSERT INTO words VALUES(1, 'a', 'B')");
  Exec(session, "INSERT INTO words VALUES(2, 'A', 'a')");
  Exec(session, "INSERT INTO words VALUES(3, 'b', 'c')");

  const auto rows = Query(session,
                          "SELECT id, COUNT(*) OVER (PARTITION BY grp COLLATE NOCASE), "
                          "MIN(w COLLATE NOCASE) OVER (PARTITION BY grp COLLATE NOCASE) "
                          "FROM words ORDER BY id");
  EXPECT_EQ((std::vector<std::string>{"I:1|I:2|T:a", "I:2|I:2|T:a", "I:3|I:1|T:c"}),
            FormatRows(rows));
}

TEST(WindowFunctionTest, RejectsInvalidWindowQueriesAndRuntimeOffsetErrors) {
  const TempDatabase db{"errors"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE t(a INT, b INT)");
  Exec(session, "INSERT INTO t VALUES(1, 10)");
  Exec(session, "INSERT INTO t VALUES(2, 20)");

  const std::vector<std::string_view> must_fail{
      // Scalar function with OVER
      "SELECT ABS(a) OVER () FROM t",
      "SELECT MIN(a, b) OVER () FROM t",
      // Built-in window function without OVER
      "SELECT ROW_NUMBER() FROM t",
      "SELECT RANK() FROM t",
      "SELECT LAG(a) FROM t",
      // Wrong arity
      "SELECT ROW_NUMBER(a) OVER () FROM t",
      "SELECT NTILE() OVER () FROM t",
      "SELECT LAG() OVER () FROM t",
      "SELECT LEAD(a, 1, 0, 99) OVER () FROM t",
      "SELECT NTH_VALUE(a) OVER () FROM t",
      // Disallowed clauses & nesting
      "SELECT a FROM t WHERE ROW_NUMBER() OVER () = 1",
      "SELECT a FROM t GROUP BY ROW_NUMBER() OVER ()",
      "SELECT ROW_NUMBER() OVER () AS rn FROM t GROUP BY 1",
      "SELECT ROW_NUMBER() OVER () AS rn FROM t GROUP BY rn",
      "SELECT a, ROW_NUMBER() OVER () AS rn FROM t GROUP BY a HAVING rn = 1",
      "SELECT a FROM t GROUP BY a HAVING ROW_NUMBER() OVER () = 1",
      "SELECT SUM(ROW_NUMBER() OVER ()) FROM t",
      "SELECT SUM(ROW_NUMBER() OVER ()) OVER () FROM t",
      "SELECT ROW_NUMBER() OVER (ORDER BY ROW_NUMBER() OVER ()) FROM t",
      std::string_view{"WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT ROW_NUMBER() OVER () "
                       "FROM r WHERE n < 2) "
                       "SELECT * FROM r"},
      // DISTINCT, argument ORDER BY, FILTER on non-aggregate window
      "SELECT COUNT(DISTINCT a) OVER () FROM t",
      "SELECT GROUP_CONCAT(a ORDER BY a) OVER () FROM t",
      "SELECT ROW_NUMBER() FILTER (WHERE a > 0) OVER () FROM t",
      "SELECT FIRST_VALUE(a) FILTER (WHERE a > 0) OVER () FROM t",
      // Frame & named window errors
      "SELECT SUM(a) OVER (RANGE BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM t",
      "SELECT SUM(a) OVER (ORDER BY a, b RANGE BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM t",
      "SELECT SUM(a) OVER (ORDER BY a ROWS BETWEEN CURRENT ROW AND 1 PRECEDING) FROM t",
      "SELECT SUM(a) OVER (ORDER BY a ROWS BETWEEN 1 FOLLOWING AND CURRENT ROW) FROM t",
      "SELECT SUM(a) OVER (ORDER BY a ROWS 1 FOLLOWING) FROM t",
      "SELECT SUM(a) OVER missing_win FROM t",
      "SELECT SUM(a) OVER (w PARTITION BY b) FROM t WINDOW w AS (PARTITION BY a)",
      "SELECT SUM(a) OVER (w ORDER BY b) FROM t WINDOW w AS (ORDER BY a)",
      std::string_view{"SELECT SUM(a) OVER (w ROWS UNBOUNDED PRECEDING) FROM t "
                       "WINDOW w AS (ORDER BY a ROWS CURRENT ROW)"},
      // Runtime offset & function argument errors (non-empty table)
      "SELECT SUM(a) OVER (ORDER BY a ROWS BETWEEN -1 PRECEDING AND CURRENT ROW) FROM t",
      "SELECT SUM(a) OVER (ORDER BY a ROWS BETWEEN 1.5 PRECEDING AND CURRENT ROW) FROM t",
      "SELECT SUM(a) OVER (ORDER BY a ROWS BETWEEN NULL PRECEDING AND CURRENT ROW) FROM t",
      "SELECT SUM(a) OVER (ORDER BY a ROWS BETWEEN 'abc' PRECEDING AND CURRENT ROW) FROM t",
      "SELECT SUM(a) OVER (ORDER BY a RANGE BETWEEN -0.5 PRECEDING AND CURRENT ROW) FROM t",
      "SELECT SUM(a) OVER (ORDER BY a RANGE BETWEEN NULL PRECEDING AND CURRENT ROW) FROM t",
      "SELECT NTILE(0) OVER (ORDER BY a) FROM t",
      "SELECT NTILE(-2) OVER (ORDER BY a) FROM t",
      "SELECT NTILE(NULL) OVER (ORDER BY a) FROM t",
      "SELECT NTH_VALUE(a, 0) OVER (ORDER BY a) FROM t",
      "SELECT NTH_VALUE(a, 1.5) OVER (ORDER BY a) FROM t",
      "SELECT NTH_VALUE(a, NULL) OVER (ORDER BY a) FROM t",
  };
  for (const std::string_view sql : must_fail) {
    SCOPED_TRACE(sql);
    const auto result = TryQuery(session, sql);
    EXPECT_FALSE(result.has_value());
  }

  // Empty input skips runtime frame offset validation (SQLite parity).
  EXPECT_TRUE(Query(session,
                    "SELECT SUM(a) OVER (ORDER BY a ROWS BETWEEN -1 PRECEDING AND CURRENT ROW) "
                    "FROM t WHERE a < 0")
                  .empty());
}

TEST(WindowFunctionTest, BytecodeVerifierRejectsInvalidWindowDescriptorAndInstruction) {
  const auto make_input = [](bool sealed) {
    ProgramInput input;
    input.schema_version = SchemaVersionRequirement{.schema_cookie = 1, .generation = 1};
    input.statement_kind = ProgramStatementKind::Select;
    input.transaction_access = ProgramTransactionAccess::Read;
    input.register_count = 1;
    input.symbols = {"BINARY"};
    input.relations = {
        OrderingRecordDescriptor{
            .field_count = 1,
            .key_field_count = 1,
            .key_columns = {OrderingColumnMetadata{.collation = SymbolId{0}}},
            .relation_purpose = RelationPurpose::Materialized,
        },
        OrderingRecordDescriptor{
            .field_count = 1,
            .key_field_count = 1,
            .key_columns = {OrderingColumnMetadata{.collation = SymbolId{0}}},
            .relation_purpose = RelationPurpose::Materialized,
        },
    };
    input.windows = {
        WindowDescriptor{
            .input_field_count = 1,
            .passthrough_count = 0,
            .bound_count = 0,
            .invocations =
                {
                    WindowInvocationDescriptor{
                        .kind = BytecodeWindowFunctionKind::RowNumber,
                        .aggregate_collation = SymbolId{0},
                    },
                },
        },
    };
    input.instructions.emplace_back(OpenRelationInstruction{.relation = RelationId{0}});
    if (sealed) {
      input.instructions.emplace_back(SealRelationInstruction{.relation = RelationId{0}});
    }
    input.instructions.emplace_back(OpenRelationInstruction{.relation = RelationId{1}});
    input.instructions.emplace_back(EvaluateWindowInstruction{
        .window = WindowId{0},
        .input_relation = RelationId{0},
        .output_relation = RelationId{1},
        .first_bound = RegisterId{0},
        .bound_count = 0,
    });
    input.instructions.emplace_back(CloseRelationInstruction{.relation = RelationId{1}});
    input.instructions.emplace_back(CloseRelationInstruction{.relation = RelationId{0}});
    input.instructions.emplace_back(HaltInstruction{});
    return input;
  };

  // Missing SealRelation on input_relation before EvaluateWindow must be rejected by dataflow.
  EXPECT_FALSE(VerifyProgram(make_input(false)).has_value());
  // Sealing input_relation makes the program valid.
  EXPECT_TRUE(VerifyProgram(make_input(true)).has_value());

  // Verifier rejects mismatched arity, missing bound slot, RANGE offset without 1 ORDER BY,
  // and non-aggregate invocations with aggregate_function/filter_field.
  {
    ProgramInput bad_arity = make_input(true);
    bad_arity.windows[0].invocations[0].kind = BytecodeWindowFunctionKind::NthValue;
    bad_arity.windows[0].invocations[0].argument_fields = {};
    EXPECT_FALSE(VerifyProgram(bad_arity).has_value());
  }
  {
    ProgramInput bad_slot = make_input(true);
    bad_slot.windows[0].invocations[0].kind = BytecodeWindowFunctionKind::FirstValue;
    bad_slot.windows[0].invocations[0].argument_fields = {0};
    bad_slot.windows[0].invocations[0].start_kind = BytecodeWindowFrameBoundKind::Preceding;
    bad_slot.windows[0].invocations[0].start_bound_slot = std::nullopt;
    EXPECT_FALSE(VerifyProgram(bad_slot).has_value());
  }
  {
    ProgramInput bad_range = make_input(true);
    bad_range.windows[0].bound_count = 1;
    bad_range.windows[0].invocations[0].kind = BytecodeWindowFunctionKind::FirstValue;
    bad_range.windows[0].invocations[0].argument_fields = {0};
    bad_range.windows[0].invocations[0].frame_units = BytecodeWindowFrameUnits::Range;
    bad_range.windows[0].invocations[0].start_kind = BytecodeWindowFrameBoundKind::Preceding;
    bad_range.windows[0].invocations[0].start_bound_slot = 0;
    bad_range.windows[0].invocations[0].order_by = {};
    EXPECT_FALSE(VerifyProgram(bad_range).has_value());
  }
  {
    ProgramInput bad_filter = make_input(true);
    bad_filter.windows[0].invocations[0].filter_field = 0;
    EXPECT_FALSE(VerifyProgram(bad_filter).has_value());
  }
}

TEST(WindowFunctionTest, ReadSessionResetRebindNestedWindowsJoinsAndDmlSubqueries) {
  const TempDatabase db{"advanced-interop"};
  {
    WriteSession session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "CREATE TABLE a(id INTEGER PRIMARY KEY, grp TEXT, v INT)");
    Exec(session, "CREATE TABLE b(id INTEGER PRIMARY KEY, a_id INT, score INT)");
    Exec(session, "INSERT INTO a VALUES(1, 'g1', 10)");
    Exec(session, "INSERT INTO a VALUES(2, 'g1', 30)");
    Exec(session, "INSERT INTO a VALUES(3, 'g2', 20)");
    Exec(session, "INSERT INTO a VALUES(4, 'g2', 40)");
    Exec(session, "INSERT INTO b VALUES(10, 1, 5)");
    Exec(session, "INSERT INTO b VALUES(11, 1, 15)");
    Exec(session, "INSERT INTO b VALUES(12, 3, 25)");

    // 2-level nested windows (derived table with window inside outer window).
    const auto nested =
        Query(session,
              "SELECT id, rn, SUM(rn) OVER (ORDER BY id) "
              "FROM (SELECT id, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY v DESC) AS rn FROM a) "
              "ORDER BY id");
    EXPECT_EQ(
        (std::vector<std::string>{"I:1|I:2|I:2", "I:2|I:1|I:3", "I:3|I:2|I:5", "I:4|I:1|I:6"}),
        FormatRows(nested));

    // LEFT JOIN + rowid + window function.
    const auto left_joined = Query(
        session,
        "SELECT a.rowid, a.id, b.score, SUM(b.score) OVER (PARTITION BY a.grp ORDER BY a.id, b.id) "
        "FROM a LEFT JOIN b ON a.id = b.a_id ORDER BY a.id, b.id");
    EXPECT_EQ((std::vector<std::string>{
                  "I:1|I:1|I:5|I:5",
                  "I:1|I:1|I:15|I:20",
                  "I:2|I:2|NULL|I:20",
                  "I:3|I:3|I:25|I:25",
                  "I:4|I:4|NULL|I:25",
              }),
              FormatRows(left_joined));

    // GROUP BY + multiple aggregates + correlated subquery + window function.
    const auto multi_agg_corr = Query(session,
                                      "SELECT a1.grp, MIN(a1.v), MAX(a1.v), "
                                      "(SELECT COUNT(*) FROM a a2 WHERE a2.grp = a1.grp), "
                                      "ROW_NUMBER() OVER (ORDER BY a1.grp) "
                                      "FROM a a1 GROUP BY a1.grp ORDER BY a1.grp");
    EXPECT_EQ((std::vector<std::string>{"T:g1|I:10|I:30|I:2|I:1", "T:g2|I:20|I:40|I:2|I:2"}),
              FormatRows(multi_agg_corr));

    // Reset + rebind bound parameters in frame offsets across multiple executions.
    auto stmt = Must(session.Prepare(
        Utf8View{"SELECT id, SUM(v) OVER (ORDER BY id ROWS BETWEEN ?1 PRECEDING AND ?2 FOLLOWING) "
                 "FROM a ORDER BY id"}));
    ASSERT_TRUE(stmt.statement.has_value());
    const auto run_with_bounds = [&](std::int64_t lo, std::int64_t hi) {
      EXPECT_TRUE(stmt.statement->Bind(1U, SqlValue::Integer(lo)).has_value());
      EXPECT_TRUE(stmt.statement->Bind(2U, SqlValue::Integer(hi)).has_value());
      std::vector<std::vector<SqlValue>> out;
      while (Must(stmt.statement->Step()) == WriteStep::Row) {
        std::vector<SqlValue> row;
        for (const SqlValue& c : stmt.statement->row()) {
          row.push_back(c.Clone());
        }
        out.push_back(std::move(row));
      }
      EXPECT_TRUE(stmt.statement->Reset().has_value());
      return FormatRows(out);
    };
    EXPECT_EQ((std::vector<std::string>{"I:1|I:10", "I:2|I:40", "I:3|I:50", "I:4|I:60"}),
              run_with_bounds(1, 0));
    EXPECT_EQ((std::vector<std::string>{"I:1|I:40", "I:2|I:50", "I:3|I:60", "I:4|I:40"}),
              run_with_bounds(0, 1));
    EXPECT_TRUE(stmt.statement->Finalize().has_value());

    // DELETE using a window subquery (remove non-top rows per group).
    Exec(session,
         "DELETE FROM a WHERE id IN ("
         "  SELECT id FROM (SELECT id, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY v DESC) AS rn "
         "  FROM a) WHERE rn > 1)");
    EXPECT_EQ((std::vector<std::string>{"I:2|T:g1|I:30", "I:4|T:g2|I:40"}),
              FormatRows(Query(session, "SELECT id, grp, v FROM a ORDER BY id")));
  }

  // ReadSession (read-only) executes window queries cleanly.
  ReadSession reader = Must(ReadSession::Open(db.path().string()));
  auto prepared =
      Must(reader.Prepare(Utf8View{"SELECT id, SUM(v) OVER (ORDER BY id) FROM a ORDER BY id"}));
  ASSERT_TRUE(prepared.statement.has_value());
  std::vector<std::vector<SqlValue>> read_rows;
  while (Must(prepared.statement->Step()) == ReadStep::Row) {
    std::vector<SqlValue> row;
    for (const SqlValue& c : prepared.statement->row()) {
      row.push_back(c.Clone());
    }
    read_rows.push_back(std::move(row));
  }
  ASSERT_TRUE(prepared.statement->Finalize().has_value());
  EXPECT_EQ((std::vector<std::string>{"I:2|I:30", "I:4|I:70"}), FormatRows(read_rows));
}

TEST(WindowFunction, SlidingBuiltinAccumulatorsPreservePrecisionOverflowAndFilterParity) {
  TempDatabase db{"sliding-window-builtin"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE w(id INTEGER PRIMARY KEY, p INT, v BLOB)");
  // Partition 1: integers with NULLs + empty leading window + FILTER
  Exec(session,
       "INSERT INTO w VALUES "
       "(1, 1, 10), (2, 1, NULL), (3, 1, 20), (4, 1, -5), (5, 1, 15), (6, 1, 30)");
  EXPECT_EQ(
      (std::vector<std::string>{
          "I:1|NULL|R:0|NULL|I:0|I:0",
          "I:2|I:10|R:10|R:10|I:1|I:1",
          "I:3|I:10|R:10|R:10|I:2|I:1",
          "I:4|I:20|R:20|R:20|I:2|I:1",
          "I:5|I:15|R:15|R:7.5|I:2|I:2",
          "I:6|I:10|R:10|R:5|I:2|I:2",
      }),
      FormatRows(Query(session,
                       "SELECT id, "
                       "  SUM(v) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND 1 PRECEDING), "
                       "  TOTAL(v) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND 1 PRECEDING), "
                       "  AVG(v) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND 1 PRECEDING), "
                       "  COUNT(*) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND 1 PRECEDING), "
                       "  COUNT(v) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND 1 PRECEDING) "
                       "FROM w WHERE p = 1 ORDER BY id")));
  EXPECT_EQ((std::vector<std::string>{"I:1|I:10", "I:2|I:10", "I:3|I:30", "I:4|I:20", "I:5|I:35",
                                      "I:6|I:45"}),
            FormatRows(Query(session,
                             "SELECT id, SUM(v) FILTER (WHERE v > 0) OVER "
                             "(ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) "
                             "FROM w WHERE p = 1 ORDER BY id")));

  // Partition 2: catastrophic floating-point cancellation must NOT occur when 1e16 leaves window.
  Exec(session, "INSERT INTO w VALUES (10, 2, 1e16), (11, 2, 1.0), (12, 2, 2.0), (13, 2, 3.0)");
  EXPECT_EQ((std::vector<std::string>{"I:10|R:1e+16", "I:11|R:1e+16", "I:12|R:3", "I:13|R:5"}),
            FormatRows(Query(session,
                             "SELECT id, SUM(v) OVER "
                             "(ORDER BY id ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) "
                             "FROM w WHERE p = 2 ORDER BY id")));

  // Partition 3: REAL mixes with INTEGER then slides out -> must recover exact INTEGER storage
  // class; and INT64_MAX + 1 overflows SUM while TOTAL succeeds.
  Exec(session,
       "INSERT INTO w VALUES (20, 3, 9223372036854775807), (21, 3, 1.0), (22, 3, 5), (23, 3, 7)");
  EXPECT_EQ((std::vector<std::string>{"I:20|I:9223372036854775807", "I:21|R:9.22337e+18",
                                      "I:22|R:6", "I:23|I:12"}),
            FormatRows(Query(session,
                             "SELECT id, SUM(v) OVER "
                             "(ORDER BY id ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) "
                             "FROM w WHERE p = 3 ORDER BY id")));

  Exec(session, "INSERT INTO w VALUES (30, 4, 9223372036854775807), (31, 4, 1), (32, 4, 5)");
  auto ov_stmt = Must(session.Prepare(
      Utf8View{"SELECT SUM(v) OVER (ORDER BY id ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) "
               "FROM w WHERE p = 4 ORDER BY id"}));
  const auto ov_res = ov_stmt.statement->Step();
  EXPECT_FALSE(ov_res.has_value());
  EXPECT_FALSE(ov_stmt.statement->Finalize().has_value());
  EXPECT_EQ((std::vector<std::string>{"I:30|R:9.22337e+18", "I:31|R:9.22337e+18", "I:32|R:6"}),
            FormatRows(Query(session,
                             "SELECT id, TOTAL(v) OVER "
                             "(ORDER BY id ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) "
                             "FROM w WHERE p = 4 ORDER BY id")));

  // Partition 5: Running AVG must preserve exact int64 cancellation and Kahan-Babuska-Neumaier
  // float compensation parity with SQLite 3.54.0.
  Exec(session,
       "INSERT INTO w VALUES (40, 5, 9223372036854775807), (41, 5, -9223372036854775800), "
       "(42, 5, 3)");
  EXPECT_EQ((std::vector<std::string>{"I:40|R:9.22337e+18", "I:41|R:3.5", "I:42|R:3.33333"}),
            FormatRows(Query(session,
                             "SELECT id, AVG(v) OVER "
                             "(ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) "
                             "FROM w WHERE p = 5 ORDER BY id")));

  Exec(session, "INSERT INTO w VALUES (50, 6, 1e16), (51, 6, 1.0), (52, 6, 1.0), (53, 6, -1e16)");
  EXPECT_EQ((std::vector<std::string>{"I:50|R:1e+16", "I:51|R:5e+15", "I:52|R:3.33333e+15",
                                      "I:53|R:0.5"}),
            FormatRows(Query(session,
                             "SELECT id, AVG(v) OVER "
                             "(ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) "
                             "FROM w WHERE p = 6 ORDER BY id")));

  // Partition 7: Intermediate int64 prefix overflow inside a sliding SUM frame whose net sum fits
  // in int64 MUST still fail with integer overflow (SQLite 3.54.0 parity).
  Exec(session, "INSERT INTO w VALUES (60, 7, 9223372036854775807), (61, 7, 1), (62, 7, -5)");
  auto mid_ov_stmt = Must(session.Prepare(
      Utf8View{"SELECT SUM(v) OVER (ORDER BY id ROWS BETWEEN CURRENT ROW AND 2 FOLLOWING) "
               "FROM w WHERE p = 7 ORDER BY id"}));
  EXPECT_FALSE(mid_ov_stmt.statement->Step().has_value());
  EXPECT_FALSE(mid_ov_stmt.statement->Finalize().has_value());
}

TEST(WindowFunctionTest, RadixSortLargePartitionsSignedExtremesSubtypesAndSpill) {
  const TempDatabase db{"radix-flat-spill"};
  WriteSession session = Must(WriteSession::Open(db.path().string()));
  Exec(session, "CREATE TABLE wt(id INTEGER PRIMARY KEY, p INT, o INT, t TEXT, v INT)");

  // Insert >= 300 rows covering INT64_MIN, -1, 0, 1, INT64_MAX, ties, and multi-byte text keys.
  Exec(session, "BEGIN");
  const std::array<std::int64_t, 6> kSpecial{
      std::numeric_limits<std::int64_t>::min(), -1000000000000LL, -1LL, 0LL, 1LL,
      std::numeric_limits<std::int64_t>::max(),
  };
  for (int i = 1; i <= 300; ++i) {
    const std::int64_t p = (i <= 24) ? kSpecial[static_cast<std::size_t>(i % 6)]
                                     : static_cast<std::int64_t>((i * 7) % 13 - 6);
    const std::int64_t o = (i <= 24) ? kSpecial[static_cast<std::size_t>((i * 5) % 6)]
                                     : static_cast<std::int64_t>(((i * 37) % 41) - 20);
    const std::string t = "grp_" + std::to_string(i % 7);
    Exec(session, "INSERT INTO wt VALUES (" + std::to_string(i) + ", " + std::to_string(p) + ", " +
                      std::to_string(o) + ", '" + t + "', " + std::to_string(i * 3) + ")");
  }
  Exec(session, "COMMIT");

  // 1. WindowIntIntKey (>= 256 rows) with signed extremes & tie stability.
  const std::string q_int_int =
      "SELECT id, p, o, ROW_NUMBER() OVER (PARTITION BY p ORDER BY o ASC, id ASC), "
      "SUM(v) OVER (PARTITION BY p ORDER BY o DESC ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) "
      "FROM wt ORDER BY id";
  const auto res_int_int = FormatRows(Query(session, q_int_int));
  ASSERT_EQ(300U, res_int_int.size());

  // 2. WindowIntKey (>= 256 rows, no PARTITION BY) with signed extremes.
  const std::string q_int =
      "SELECT id, RANK() OVER (ORDER BY o ASC), "
      "ROW_NUMBER() OVER (ORDER BY o DESC) FROM wt ORDER BY id";
  const auto res_int = FormatRows(Query(session, q_int));
  ASSERT_EQ(300U, res_int.size());

  // 3. WindowTextIntKey (>= 256 rows) with TEXT partition and INT order.
  const std::string q_text_int =
      "SELECT id, ROW_NUMBER() OVER (PARTITION BY t ORDER BY o DESC) FROM wt ORDER BY id";
  const auto res_text_int = FormatRows(Query(session, q_text_int));
  ASSERT_EQ(300U, res_text_int.size());

  // 4. Tight memory threshold forcing B-tree spill on window input & output must match bit-for-bit.
  WriteSessionOptions spill_opts;
  spill_opts.temporary_storage.mode = TemporaryStoreMode::File;
  spill_opts.temporary_storage.sorter_memory_threshold = ByteCount{4096U};
  WriteSession spill_session = Must(WriteSession::Open(db.path().string(), spill_opts));
  EXPECT_EQ(res_int_int, FormatRows(Query(spill_session, q_int_int)));
  EXPECT_EQ(res_int, FormatRows(Query(spill_session, q_int)));
  EXPECT_EQ(res_text_int, FormatRows(Query(spill_session, q_text_int)));

  // 5. JSON subtype ('J') preserved across flat-row window input & output (both in-memory & spill).
  const std::string q_subtype =
      "SELECT json_array(json_object('k', id), "
      "json_group_array(json_object('k', id)) OVER (ORDER BY id)) "
      "FROM wt WHERE id <= 3 ORDER BY id";
  const std::vector<std::string> expected_subtype{
      "T:[{\"k\":1},[{\"k\":1}]]",
      "T:[{\"k\":2},[{\"k\":1},{\"k\":2}]]",
      "T:[{\"k\":3},[{\"k\":1},{\"k\":2},{\"k\":3}]]",
  };
  EXPECT_EQ(expected_subtype, FormatRows(Query(session, q_subtype)));
  EXPECT_EQ(expected_subtype, FormatRows(Query(spill_session, q_subtype)));

  // 6. Correlated window subquery resetting & reassigning output flat rows across outer iterations.
  EXPECT_EQ((std::vector<std::string>{"I:1|I:1", "I:2|I:2", "I:3|I:3", "I:4|I:4"}),
            FormatRows(Query(
                session,
                "SELECT a.id, (SELECT MAX(rn) FROM "
                "(SELECT ROW_NUMBER() OVER (ORDER BY b.id) AS rn FROM wt b WHERE b.id <= a.id)) "
                "FROM wt a WHERE a.id <= 4 ORDER BY a.id")));
}

}  // namespace
}  // namespace modern_sqlite
