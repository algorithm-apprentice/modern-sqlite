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

  const auto rows = Query(
      session,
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
      Query(session, "SELECT id, CAST(raw AS INTEGER) FROM t WHERE id <= 2 ORDER BY CAST(raw AS INTEGER)");
  ASSERT_EQ(2U, sorted.size());
  EXPECT_EQ(2, *sorted[0][0].integer_value());
  EXPECT_EQ(2, *sorted[0][1].integer_value());
  EXPECT_EQ(1, *sorted[1][0].integer_value());
  EXPECT_EQ(10, *sorted[1][1].integer_value());

  // CAST clears explicit NOCASE collation back to BINARY.
  const auto cmp = Query(
      session,
      "SELECT (raw COLLATE NOCASE) = 'abc', CAST(raw COLLATE NOCASE AS TEXT) = 'abc' FROM t WHERE id = 3");
  ASSERT_EQ(1U, cmp.size());
  EXPECT_EQ(1, *cmp[0][0].integer_value());
  EXPECT_EQ(0, *cmp[0][1].integer_value());

  const auto agg = Query(session, "SELECT CAST(SUM(CAST(raw AS INTEGER)) AS TEXT) FROM t WHERE id <= 2");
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

  const auto rows = Query(
      session,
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

}  // namespace
}  // namespace modern_sqlite
