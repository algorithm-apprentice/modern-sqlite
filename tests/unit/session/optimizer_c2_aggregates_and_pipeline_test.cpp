#include "tests/unit/session/optimizer_c2_execution_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace optimizer_c2_test_support;

TEST(OptimizerC2ExecutionTest, VmEphemeralTextAndBlobBorrowSemantics) {
  auto db_res = WriteSession::Open(":memory:");
  ASSERT_TRUE(db_res.has_value());
  WriteSession& db = *db_res;

  ExecSql(db, "CREATE TABLE eb(id INTEGER PRIMARY KEY, a INT, tag TEXT, bin BLOB);");
  ExecSql(db, "BEGIN;");
  const std::string big_text(5000U, 'm');
  std::int64_t expected_len_instr = 0;
  std::int64_t expected_chained = 0;
  {
    auto prep = db.Prepare(Utf8View{"INSERT INTO eb VALUES (?1, ?2, ?3, ?4);"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& ins = *prep->statement;
    for (int i = 1; i <= 500; ++i) {
      const bool overflow = (i % 100) == 0;
      const std::string tag = overflow ? ("ovf_" + big_text) : ("alpha_item_" + std::to_string(i));
      ByteBuffer blob(ByteCount{6U});
      for (std::size_t k = 0U; k < 6U; ++k) {
        blob.mutable_view()[k] = static_cast<std::byte>((i + static_cast<int>(k)) & 0xFF);
      }
      ASSERT_TRUE(ins.BindInt64(1U, i).has_value());
      ASSERT_TRUE(ins.BindInt64(2U, i).has_value());
      ASSERT_TRUE(ins.Bind(3U, SqlValue::Text(tag)).has_value());
      ASSERT_TRUE(ins.Bind(4U, SqlValue::Blob(std::move(blob))).has_value());
      const auto st = ins.Step();
      ASSERT_TRUE(st.has_value() && *st == WriteStep::Done);
      ASSERT_TRUE(ins.Reset().has_value());
      expected_len_instr += 6 + (overflow ? 4 : 6);
      expected_chained += 4;
    }
    ASSERT_TRUE(ins.Finalize().has_value());
  }
  ExecSql(db, "COMMIT;");

  // 1. Zero-copy ReadField + Substr + Length + Instr across normal and 5KB overflow rows.
  EXPECT_EQ(QueryIntCol(db, "SELECT SUM(LENGTH(SUBSTR(tag, 2, 6)) + INSTR(tag, '_')) FROM eb;"),
            (std::vector<std::int64_t>{expected_len_instr}));
  // Chained Substr(Substr(tag, ...)) zero-copy borrow.
  EXPECT_EQ(QueryIntCol(db, "SELECT SUM(LENGTH(SUBSTR(SUBSTR(tag, 2, 10), 2, 4))) FROM eb;"),
            (std::vector<std::int64_t>{expected_chained}));
  // Pure builtin non-inlined scalar functions consuming ephemeral borrowed TEXT + WHERE comparison.
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT COUNT(*) FROM eb "
                        "WHERE LOWER(SUBSTR(tag, 1, 5)) = 'alpha' AND tag > 'a';"),
            (std::vector<std::int64_t>{495}));
  // Ephemeral BLOB ReadField borrow consumed by LENGTH / OCTET_LENGTH / Compare.
  EXPECT_EQ(
      QueryIntCol(db, "SELECT SUM(LENGTH(bin) + OCTET_LENGTH(bin)) FROM eb WHERE bin >= X'00';"),
      (std::vector<std::int64_t>{6000}));

  // 2. Escape safety: CASE WHEN Copy deep-copies kFlagEphemeralBorrow to ResultRow across Next,
  // and CTE/coroutine output registers never hold dangling borrows.
  {
    auto prep = db.Prepare(
        Utf8View{"SELECT id, CASE WHEN a > 0 THEN SUBSTR(tag, 1, 5) ELSE 'none' END, tag "
                 "FROM eb WHERE id IN (1, 100, 500) ORDER BY id;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    ASSERT_EQ(*st.Step(), WriteStep::Row);
    EXPECT_EQ(*st.row()[0].integer_value(), 1);
    EXPECT_EQ(st.row()[1].text_value()->bytes(), "alpha");
    EXPECT_EQ(st.row()[2].text_value()->bytes(), "alpha_item_1");
    ASSERT_EQ(*st.Step(), WriteStep::Row);
    EXPECT_EQ(*st.row()[0].integer_value(), 100);
    EXPECT_EQ(st.row()[1].text_value()->bytes(), "ovf_m");
    EXPECT_EQ(st.row()[2].text_value()->bytes().size(), 5004U);
    ASSERT_EQ(*st.Step(), WriteStep::Row);
    EXPECT_EQ(*st.row()[0].integer_value(), 500);
    EXPECT_EQ(st.row()[1].text_value()->bytes(), "ovf_m");
    ASSERT_EQ(*st.Step(), WriteStep::Done);
    ASSERT_TRUE(st.Finalize().has_value());
  }
  EXPECT_EQ(QueryIntCol(db,
                        "WITH c(s) AS (SELECT SUBSTR(tag, 1, 5) FROM eb) "
                        "SELECT COUNT(*) FROM c WHERE s = 'alpha';"),
            (std::vector<std::int64_t>{495}));

  // 3. Single-pass SliceSqliteSubstrPositive NUL-termination, edge cases & malformed UTF-8 parity.
  auto query_text = [&](std::string_view sql) -> std::string {
    auto prep = db.Prepare(Utf8View{sql});
    EXPECT_TRUE(prep.has_value() && prep->statement.has_value()) << sql;
    if (!prep.has_value() || !prep->statement.has_value()) {
      return {};
    }
    WriteStatement& st = *prep->statement;
    auto step = st.Step();
    EXPECT_TRUE(step.has_value() && *step == WriteStep::Row) << sql;
    std::string out{st.row()[0].text_value()->bytes()};
    EXPECT_EQ(*st.Step(), WriteStep::Done);
    EXPECT_TRUE(st.Finalize().has_value());
    return out;
  };
  ExecSql(db, "CREATE TABLE utf(id INTEGER PRIMARY KEY, s TEXT);");
  {
    auto prep = db.Prepare(Utf8View{"INSERT INTO utf VALUES (?1, ?2);"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& ins = *prep->statement;
    const std::string with_nul("ab\0cde", 6U);
    const std::string leading_nul("\0xyz", 4U);
    const std::string utf8_str = "h\xC3\xA9llo\xF0\x9F\x8C\x8Dworld";
    const std::string malformed_utf8 =
        "a\x80\xC3"
        "z";
    const std::array<std::pair<int, std::string>, 5> rows{{
        {1, with_nul},
        {2, utf8_str},
        {3, ""},
        {4, leading_nul},
        {5, malformed_utf8},
    }};
    for (const auto& [id, val] : rows) {
      ASSERT_TRUE(ins.BindInt64(1U, id).has_value());
      ASSERT_TRUE(ins.Bind(2U, SqlValue::Text(val)).has_value());
      ASSERT_EQ(*ins.Step(), WriteStep::Done);
      ASSERT_TRUE(ins.Reset().has_value());
    }
    ASSERT_TRUE(ins.Finalize().has_value());
  }
  // Exact returned substrings: NUL before/at/inside slice, empty string, start=1, len=0, UTF-8,
  // and malformed UTF-8 (orphan continuation 0x80 & truncated 2-byte lead 0xC3).
  EXPECT_EQ(query_text("SELECT SUBSTR(s, 2, 10) FROM utf WHERE id = 1;"), "b");
  EXPECT_EQ(query_text("SELECT SUBSTR(s, 3, 2) FROM utf WHERE id = 1;"), "");
  EXPECT_EQ(query_text("SELECT SUBSTR(s, 3) FROM utf WHERE id = 1;"), "");
  EXPECT_EQ(query_text("SELECT SUBSTR(s, 2) FROM utf WHERE id = 1;"), "b");
  EXPECT_EQ(query_text("SELECT SUBSTR(s, 1, 0) FROM utf WHERE id = 2;"), "");
  EXPECT_EQ(query_text("SELECT SUBSTR(s, 2, 5) FROM utf WHERE id = 2;"),
            "\xC3\xA9llo\xF0\x9F\x8C\x8D");
  EXPECT_EQ(query_text("SELECT SUBSTR(s, 6) FROM utf WHERE id = 2;"), "\xF0\x9F\x8C\x8Dworld");
  EXPECT_EQ(query_text("SELECT SUBSTR(s, 1, 5) FROM utf WHERE id = 3;"), "");
  EXPECT_EQ(query_text("SELECT SUBSTR(s, 1, 3) FROM utf WHERE id = 4;"), "");
  EXPECT_EQ(query_text("SELECT SUBSTR(s, 2, 2) FROM utf WHERE id = 5;"), "\x80\xC3");

  // 4. Regression for FallbackOrig branch targets (SeekRowId miss in LEFT JOIN, Previous DESC
  // scan, Once-gated subquery, MIN/MAX/GROUP_CONCAT, ORDER BY sorter, || concat) under a tiny
  // page cache so any stale ephemeral borrow after page unpin/eviction is reliably caught.
  ExecSql(db, "PRAGMA cache_size = 4;");
  ExecSql(db,
          "CREATE TABLE lk(id INTEGER PRIMARY KEY, fk INT);"
          "INSERT INTO lk SELECT id, CASE WHEN (id % 3) = 0 THEN 999999 ELSE id END FROM eb;");
  // LEFT JOIN with SeekRowId misses (every 3rd row skips ReadField on right table).
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT SUM(COALESCE(LENGTH(SUBSTR(eb.tag, 2, 6)), 0)) "
                        "FROM lk LEFT JOIN eb ON eb.id = lk.fk;"),
            (std::vector<std::int64_t>{2004}));
  // Reverse scan (PreviousInstruction via FallbackOrig) + SUBSTR/LENGTH/INSTR.
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT SUM(LENGTH(SUBSTR(tag, 2, 6)) + INSTR(tag, '_')) "
                        "FROM eb ORDER BY id DESC;"),
            (std::vector<std::int64_t>{expected_len_instr}));
  // Once-gated scalar subquery + MIN/MAX/concat/sorter escape safety.
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT COUNT(*) FROM eb "
                        "WHERE LENGTH(SUBSTR(tag, 1, 5) || '_x') = 7 "
                        "  AND a > (SELECT 0);"),
            (std::vector<std::int64_t>{500}));
  EXPECT_EQ(query_text("SELECT MIN(SUBSTR(tag, 1, 5)) FROM eb;"), "alpha");
  EXPECT_EQ(query_text("SELECT MAX(SUBSTR(tag, 1, 5)) FROM eb;"), "ovf_m");
  EXPECT_EQ(query_text("SELECT SUBSTR(tag, 1, 5) FROM eb ORDER BY tag DESC LIMIT 1;"), "ovf_m");
}

TEST(OptimizerC2ExecutionTest, SubqueryAutomaticHashJoinDirectBuildAndParity) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  auto query_text_col = [&](std::string_view sql, std::size_t col = 0) -> std::vector<std::string> {
    std::vector<std::string> out;
    auto prep = db.Prepare(Utf8View{sql});
    EXPECT_TRUE(prep.has_value() && prep->statement.has_value()) << sql;
    if (!prep.has_value() || !prep->statement.has_value()) {
      return out;
    }
    WriteStatement& st = *prep->statement;
    while (true) {
      auto step = st.Step();
      EXPECT_TRUE(step.has_value()) << sql << " -> " << step.error().message();
      if (!step.has_value() || *step == WriteStep::Done) {
        break;
      }
      const SqlValue& v = st.row()[col];
      if (v.type() == SqlValueType::Null) {
        out.emplace_back("<NULL>");
      } else if (v.type() == SqlValueType::Integer) {
        out.push_back(std::to_string(*v.integer_value()));
      } else if (v.type() == SqlValueType::Real) {
        out.push_back(std::to_string(*v.real_value()));
      } else if (v.type() == SqlValueType::Text) {
        out.emplace_back(v.text_value()->bytes());
      } else {
        out.emplace_back("<BLOB>");
      }
    }
    EXPECT_TRUE(st.Finalize().has_value());
    return out;
  };

  auto has_automatic_subquery_plan = [&](std::string_view sql) -> bool {
    const std::string eqp = "EXPLAIN QUERY PLAN " + std::string{sql};
    for (const std::string& detail : query_text_col(eqp, 3)) {
      if (detail.find("SUBQUERY") != std::string::npos &&
          detail.find("USING AUTOMATIC") != std::string::npos) {
        return true;
      }
    }
    return false;
  };

  ExecSql(db,
          "CREATE TABLE customers(id INTEGER PRIMARY KEY, name TEXT, grp INT);"
          "CREATE TABLE orders(id INTEGER PRIMARY KEY, cust_id INT, grp INT, amt INT, flag INT);"
          "CREATE TABLE empty_tbl(id INTEGER PRIMARY KEY);"
          "INSERT INTO customers VALUES (1, 'Alice', 1), (2, 'Bob', 1), (3, 'Carol', 2), "
          "  (4, 'Dave', 2), (5, NULL, 3);"
          "INSERT INTO orders VALUES "
          "  (10, 1, 1, 100, 1), (11, 1, 1, 50, 0), (12, 2, 1, 200, 1), "
          "  (13, 3, 2, 300, 1), (14, 3, 2, 40, 1), (15, NULL, 3, 77, 1);");

  // 1. LEFT JOIN to grouped CTE fires AutomaticIndex (HashJoin) on SUBQUERY & handles NULLs.
  constexpr std::string_view kLeftGroupedSql =
      "WITH totals AS (SELECT cust_id, SUM(amt) AS s, COUNT(*) AS n FROM orders GROUP BY cust_id) "
      "SELECT c.id || ':' || COALESCE(t.s, -1) || ':' || COALESCE(t.n, 0) "
      "FROM customers c LEFT JOIN totals t ON c.id = t.cust_id ORDER BY c.id;";
  EXPECT_TRUE(has_automatic_subquery_plan(kLeftGroupedSql));
  EXPECT_EQ(query_text_col(kLeftGroupedSql),
            (std::vector<std::string>{"1:150:2", "2:200:1", "3:340:2", "4:-1:0", "5:-1:0"}));

  // 2. Empty build CTE (LEFT JOIN preserves all left rows; INNER JOIN returns empty) & empty probe.
  EXPECT_EQ(
      query_text_col(
          "WITH empty_cte AS (SELECT cust_id, SUM(amt) AS s FROM orders WHERE amt < 0 GROUP BY "
          "cust_id) "
          "SELECT c.id || ':' || COALESCE(e.s, -1) FROM customers c "
          "LEFT JOIN empty_cte e ON c.id = e.cust_id ORDER BY c.id;"),
      (std::vector<std::string>{"1:-1", "2:-1", "3:-1", "4:-1", "5:-1"}));
  EXPECT_EQ(
      QueryIntCol(db,
                  "WITH totals AS (SELECT cust_id, SUM(amt) AS s FROM orders GROUP BY cust_id) "
                  "SELECT COUNT(*) FROM empty_tbl e JOIN totals t ON e.id = t.cust_id;"),
      (std::vector<std::int64_t>{0}));

  // 3. CTE x CTE equi-join + MATERIALIZED CTE + duplicate build keys + multi-key + IS NULL match.
  constexpr std::string_view kCteJoinCteSql =
      "WITH a AS (SELECT cust_id, SUM(amt) AS s FROM orders GROUP BY cust_id), "
      "     b AS (SELECT cust_id, COUNT(*) AS c FROM orders WHERE flag = 1 GROUP BY cust_id) "
      "SELECT a.cust_id || ':' || a.s || ':' || b.c "
      "FROM a JOIN b ON a.cust_id = b.cust_id ORDER BY a.cust_id;";
  EXPECT_TRUE(has_automatic_subquery_plan(kCteJoinCteSql));
  EXPECT_EQ(query_text_col(kCteJoinCteSql),
            (std::vector<std::string>{"1:150:1", "2:200:1", "3:340:2"}));

  // Duplicate keys in build CTE MUST NOT be deduplicated!
  EXPECT_EQ(
      query_text_col("WITH dup AS MATERIALIZED (SELECT cust_id, amt FROM orders) "
                     "SELECT c.id || ':' || d.amt FROM customers c JOIN dup d ON c.id = d.cust_id "
                     "ORDER BY c.id, d.amt;"),
      (std::vector<std::string>{"1:50", "1:100", "2:200", "3:40", "3:300"}));

  // Multi-column join key + IS NULL matching.
  EXPECT_EQ(query_text_col("WITH sub AS MATERIALIZED (SELECT cust_id, grp, amt FROM orders) "
                           "SELECT c.id || ':' || COALESCE(s.amt, -1) "
                           "FROM customers c JOIN sub s ON c.grp = s.grp AND c.id IS s.cust_id "
                           "ORDER BY c.id, s.amt;"),
            (std::vector<std::string>{"1:50", "1:100", "2:200", "3:40", "3:300"}));
  EXPECT_EQ(QueryIntCol(
                db,
                "WITH lhs AS MATERIALIZED (SELECT cust_id AS k FROM orders WHERE cust_id IS NULL),"
                "     rhs AS MATERIALIZED (SELECT cust_id AS k, amt FROM orders) "
                "SELECT SUM(rhs.amt) FROM lhs JOIN rhs ON lhs.k IS rhs.k;"),
            (std::vector<std::int64_t>{77}));

  // 4. Mixed affinity + typeof() preservation (build_key_affinity != None keeps uncoerced
  // payload!).
  constexpr std::string_view kMixedNumSql =
      "WITH s AS MATERIALIZED ("
      "  SELECT CASE WHEN id = 10 THEN '01' ELSE CAST(cust_id AS TEXT) END AS sid, amt AS v "
      "  FROM orders WHERE id IN (10, 12)"
      ") "
      "SELECT c.id || ':' || COALESCE(s.sid, '<NULL>') || ':' || typeof(s.sid) || ':' || "
      "       COALESCE(s.v, -1) "
      "FROM customers c LEFT JOIN s ON c.id = s.sid WHERE c.id <= 3 ORDER BY c.id;";
  EXPECT_TRUE(has_automatic_subquery_plan(kMixedNumSql));
  EXPECT_EQ(query_text_col(kMixedNumSql),
            (std::vector<std::string>{"1:01:text:100", "2:2:text:200", "3:<NULL>:null:-1"}));

  // TEXT catalog column = untyped subquery expression (preserves typeof = 'integer' in payload!).
  ExecSql(db,
          "CREATE TABLE tcodes(code TEXT, label TEXT);"
          "INSERT INTO tcodes VALUES ('1', 'one'), ('2', 'two');");
  constexpr std::string_view kTextEqNoneSql =
      "WITH nums AS MATERIALIZED (SELECT cust_id + 0 AS k FROM orders WHERE id IN (10, 12)) "
      "SELECT t.code || ':' || n.k || ':' || typeof(n.k) "
      "FROM tcodes t LEFT JOIN nums n ON t.code = n.k ORDER BY t.code;";
  EXPECT_TRUE(has_automatic_subquery_plan(kTextEqNoneSql));
  EXPECT_EQ(query_text_col(kTextEqNoneSql),
            (std::vector<std::string>{"1:1:integer", "2:2:integer"}));

  // Ambiguous TEXT=NONE edge case: UNION ALL mixing TEXT column + abs(1) joined to 1.0 (untyped).
  // SQLite compares 1 == 1.0 as numeric -> TRUE (must NOT falsely coerce to '1' != '1.0'!).
  EXPECT_EQ(
      QueryIntCol(db,
                  "WITH a AS MATERIALIZED (SELECT 1.0 AS v), "
                  "     b AS MATERIALIZED (SELECT code AS x FROM tcodes UNION ALL SELECT abs(1)) "
                  "SELECT COUNT(*) FROM a LEFT JOIN b ON a.v = b.x WHERE b.x IS NOT NULL;"),
      (std::vector<std::int64_t>{1}));

  // 5. Build-side construction_predicates (outer WHERE / LEFT ON + outer GROUP BY).
  EXPECT_EQ(query_text_col("WITH sub AS MATERIALIZED (SELECT cust_id, amt, flag FROM orders) "
                           "SELECT c.grp || ':' || SUM(sub.amt) "
                           "FROM customers c JOIN sub ON c.id = sub.cust_id "
                           "WHERE sub.flag = 1 GROUP BY c.grp ORDER BY c.grp;"),
            (std::vector<std::string>{"1:300", "2:340"}));
  EXPECT_EQ(query_text_col("WITH sub AS MATERIALIZED (SELECT cust_id, amt, flag FROM orders) "
                           "SELECT c.id || ':' || COALESCE(sub.amt, -1) "
                           "FROM customers c LEFT JOIN sub ON c.id = sub.cust_id AND sub.flag = 1 "
                           "WHERE c.id <= 4 ORDER BY c.id, sub.amt;"),
            (std::vector<std::string>{"1:100", "2:200", "3:40", "3:300", "4:-1"}));

  // 6. Compound subquery (UNION / UNION ALL), UNION ALL of two CTE joins, VALUES CTE, LIMIT 0/K.
  EXPECT_EQ(query_text_col(
                "WITH u AS ("
                "  SELECT 1 AS k, 'a' AS tag UNION ALL SELECT 1 AS k, 'b' AS tag "
                "  UNION ALL SELECT 3 AS k, 'c' AS tag"
                ") "
                "SELECT c.id || ':' || COALESCE(u.tag, '-') "
                "FROM customers c LEFT JOIN u ON c.id = u.k WHERE c.id <= 3 ORDER BY c.id, u.tag;"),
            (std::vector<std::string>{"1:a", "1:b", "2:-", "3:c"}));

  EXPECT_EQ(
      query_text_col(
          "WITH c1 AS (SELECT cust_id, SUM(amt) AS s FROM orders WHERE flag = 1 GROUP BY cust_id), "
          "     c2 AS (SELECT cust_id, SUM(amt) AS s FROM orders WHERE flag = 0 GROUP BY cust_id) "
          "SELECT c.id || ':' || c1.s FROM customers c JOIN c1 ON c.id = c1.cust_id "
          "UNION ALL "
          "SELECT c.id || ':' || c2.s FROM customers c JOIN c2 ON c.id = c2.cust_id "
          "ORDER BY 1;"),
      (std::vector<std::string>{"1:100", "1:50", "2:200", "3:340"}));

  EXPECT_EQ(query_text_col(
                "WITH v(k, lbl) AS (VALUES (1, 'x'), (1, 'y'), (4, 'z')) "
                "SELECT c.id || ':' || COALESCE(v.lbl, '-') "
                "FROM customers c LEFT JOIN v ON c.id = v.k WHERE c.id <= 4 ORDER BY c.id, v.lbl;"),
            (std::vector<std::string>{"1:x", "1:y", "2:-", "3:-", "4:z"}));

  // LIMIT 0 and LIMIT 2 inside build subquery (exercises early subquery_completion_ +
  // SealHashJoin).
  EXPECT_EQ(QueryIntCol(db,
                        "WITH lim0 AS (SELECT cust_id, amt FROM orders LIMIT 0) "
                        "SELECT COUNT(*) FROM customers c LEFT JOIN lim0 ON c.id = lim0.cust_id "
                        "WHERE lim0.amt IS NULL;"),
            (std::vector<std::int64_t>{5}));
  EXPECT_EQ(QueryIntCol(db,
                        "WITH lim2 AS (SELECT cust_id, amt FROM orders ORDER BY id LIMIT 2) "
                        "SELECT SUM(lim2.amt) FROM customers c JOIN lim2 ON c.id = lim2.cust_id;"),
            (std::vector<std::int64_t>{150}));

  // 7. Window-function subquery & Recursive CTE as HashJoin build side (EphemeralTable fallback).
  constexpr std::string_view kWindowBuildSql =
      "WITH ranked AS ("
      "  SELECT cust_id, amt, ROW_NUMBER() OVER (PARTITION BY cust_id ORDER BY amt DESC) AS rn "
      "  FROM orders WHERE cust_id IS NOT NULL"
      ") "
      "SELECT c.id || ':' || COALESCE(r.amt, -1) "
      "FROM customers c LEFT JOIN ranked r ON c.id = r.cust_id AND r.rn = 1 "
      "WHERE c.id <= 4 ORDER BY c.id;";
  EXPECT_TRUE(has_automatic_subquery_plan(kWindowBuildSql));
  EXPECT_EQ(query_text_col(kWindowBuildSql),
            (std::vector<std::string>{"1:100", "2:200", "3:300", "4:-1"}));

  constexpr std::string_view kRecursiveBuildSql =
      "WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 3) "
      "SELECT c.id || ':' || COALESCE(s.n, -1) "
      "FROM customers c LEFT JOIN seq s ON c.id = s.n WHERE c.id <= 4 ORDER BY c.id;";
  EXPECT_TRUE(has_automatic_subquery_plan(kRecursiveBuildSql));
  EXPECT_EQ(query_text_col(kRecursiveBuildSql),
            (std::vector<std::string>{"1:1", "2:2", "3:3", "4:-1"}));

  // 8. Correlated subquery inside outer scalar subquery (repeated Open/Build/Probe/Close per row).
  EXPECT_EQ(query_text_col(
                "SELECT g.grp || ':' || ("
                "  SELECT COALESCE(SUM(sub.s), 0) FROM customers c "
                "  LEFT JOIN (SELECT cust_id, SUM(amt) AS s FROM orders WHERE orders.grp = g.grp "
                "             GROUP BY cust_id) sub ON c.id = sub.cust_id "
                "  WHERE c.grp = g.grp"
                ") FROM (SELECT 1 AS grp UNION ALL SELECT 2 UNION ALL SELECT 3) g ORDER BY g.grp;"),
            (std::vector<std::string>{"1:350", "2:340", "3:0"}));

  // 9. NOCASE collation + zero-payload COUNT(*) / EXISTS + custom collation graceful fallback.
  EXPECT_EQ(
      QueryIntCol(db,
                  "WITH names AS MATERIALIZED (SELECT 'alice' AS n UNION ALL SELECT 'BOB' AS n) "
                  "SELECT COUNT(*) FROM customers c LEFT JOIN names "
                  "ON c.name = names.n COLLATE NOCASE WHERE names.n IS NOT NULL;"),
      (std::vector<std::int64_t>{2}));
  EXPECT_EQ(QueryIntCol(db,
                        "WITH s AS (SELECT cust_id FROM orders GROUP BY cust_id) "
                        "SELECT EXISTS(SELECT 1 FROM customers c JOIN s ON c.id = s.cust_id);"),
            (std::vector<std::int64_t>{1}));

  class RevCaseCollation final : public Collation {
   public:
    [[nodiscard]] std::string_view name() const noexcept override { return "REVCASE"; }
    [[nodiscard]] std::weak_ordering Compare(Utf8View lhs, Utf8View rhs) const noexcept override {
      const std::string_view a = lhs.bytes();
      const std::string_view b = rhs.bytes();
      const std::size_t n = std::min(a.size(), b.size());
      for (std::size_t i = 0; i < n; ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        const unsigned char la =
            (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + 32U) : ca;
        const unsigned char lb =
            (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + 32U) : cb;
        if (la != lb) {
          return la < lb ? std::weak_ordering::less : std::weak_ordering::greater;
        }
      }
      if (a.size() != b.size()) {
        return a.size() < b.size() ? std::weak_ordering::less : std::weak_ordering::greater;
      }
      return std::weak_ordering::equivalent;
    }
  };
  ASSERT_TRUE(db.RegisterCollation(std::make_shared<RevCaseCollation>()).has_value());
  EXPECT_EQ(
      QueryIntCol(db,
                  "WITH names AS MATERIALIZED (SELECT 'alice' AS n UNION ALL SELECT 'BOB' AS n) "
                  "SELECT COUNT(*) FROM customers c LEFT JOIN names "
                  "ON c.name = names.n COLLATE REVCASE WHERE names.n IS NOT NULL;"),
      (std::vector<std::int64_t>{2}));

  // 10. UNION (distinct) / INTERSECT / EXCEPT build subqueries (NativeCompound coroutines) + RTRIM.
  EXPECT_EQ(query_text_col("WITH u AS (SELECT cust_id AS k FROM orders WHERE flag = 1 "
                           "           UNION SELECT cust_id AS k FROM orders WHERE flag = 0) "
                           "SELECT c.id FROM customers c JOIN u ON c.id = u.k ORDER BY c.id;"),
            (std::vector<std::string>{"1", "2", "3"}));
  EXPECT_EQ(query_text_col("WITH u AS (SELECT cust_id AS k FROM orders WHERE flag = 1 "
                           "           INTERSECT SELECT cust_id AS k FROM orders WHERE flag = 0) "
                           "SELECT c.id FROM customers c JOIN u ON c.id = u.k ORDER BY c.id;"),
            (std::vector<std::string>{"1"}));
  EXPECT_EQ(query_text_col("WITH u AS (SELECT cust_id AS k FROM orders WHERE flag = 1 "
                           "           EXCEPT SELECT cust_id AS k FROM orders WHERE flag = 0) "
                           "SELECT c.id FROM customers c JOIN u ON c.id = u.k ORDER BY c.id;"),
            (std::vector<std::string>{"2", "3"}));
  EXPECT_EQ(
      QueryIntCol(db,
                  "WITH names AS MATERIALIZED (SELECT 'Alice   ' AS n UNION ALL SELECT 'Bob  ') "
                  "SELECT COUNT(*) FROM customers c JOIN names "
                  "ON c.name = names.n COLLATE RTRIM;"),
      (std::vector<std::int64_t>{2}));
}

TEST(OptimizerC2ExecutionTest, SubqueryFlatteningAndPredicatePushdownParity) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  auto query_text_col = [&](std::string_view sql, std::size_t col = 0) -> std::vector<std::string> {
    std::vector<std::string> out;
    auto prep = db.Prepare(Utf8View{sql});
    EXPECT_TRUE(prep.has_value() && prep->statement.has_value()) << sql;
    if (!prep.has_value() || !prep->statement.has_value()) {
      return out;
    }
    WriteStatement& st = *prep->statement;
    while (true) {
      auto step = st.Step();
      EXPECT_TRUE(step.has_value()) << sql << " -> " << step.error().message();
      if (!step.has_value() || *step == WriteStep::Done) {
        break;
      }
      const SqlValue& v = st.row()[col];
      if (v.type() == SqlValueType::Null) {
        out.emplace_back("<NULL>");
      } else if (v.type() == SqlValueType::Integer) {
        out.push_back(std::to_string(*v.integer_value()));
      } else if (v.type() == SqlValueType::Real) {
        out.push_back(std::to_string(*v.real_value()));
      } else if (v.type() == SqlValueType::Text) {
        out.emplace_back(v.text_value()->bytes());
      } else {
        out.emplace_back("<BLOB>");
      }
    }
    EXPECT_TRUE(st.Finalize().has_value());
    return out;
  };

  auto eqp_details = [&](std::string_view sql) -> std::vector<std::string> {
    return query_text_col("EXPLAIN QUERY PLAN " + std::string{sql}, 3);
  };
  auto plan_contains = [&](std::string_view sql, std::string_view needle) -> bool {
    for (const std::string& d : eqp_details(sql)) {
      if (d.find(needle) != std::string::npos) {
        return true;
      }
    }
    return false;
  };

  ExecSql(db,
          "CREATE TABLE customers(id INTEGER PRIMARY KEY, tier INT, name TEXT);"
          "CREATE TABLE orders(id INTEGER PRIMARY KEY, cust_id INT, region INT, amt INT, ts INT);"
          "CREATE TABLE empty_t(id INTEGER PRIMARY KEY, v INT);"
          "CREATE INDEX idx_orders_reg_ts ON orders(region, ts);"
          "CREATE INDEX idx_cust_tier ON customers(tier);"
          "INSERT INTO customers VALUES (1, 1, 'Alice'), (2, 2, 'Bob'), (3, 1, 'Carol'), "
          "  (4, 2, 'Dave');"
          "INSERT INTO orders VALUES "
          "  (10, 1, 1, 100, 50), (11, 1, 2, 250, 30), (12, 2, 2, 5, 40), "
          "  (13, 3, 2, 300, 90), (14, 3, 1, 40, 10);"
          "CREATE VIEW v_orders AS SELECT id, cust_id, region, amt, ts FROM orders WHERE amt > 10;"
          "CREATE VIEW v_orders_2 AS SELECT id, region, amt, ts FROM v_orders WHERE id >= 11;"
          "CREATE VIEW v_vip AS SELECT id, name FROM customers WHERE tier = 1;"
          "CREATE VIEW v_vip_tag AS SELECT id, COALESCE(name, 'x') AS nm, 99 AS tag "
          "  FROM customers WHERE tier = 1;"
          "CREATE VIEW v_ord_cust AS "
          "  SELECT o.id, o.region, o.amt, c.name FROM orders o JOIN customers c ON o.cust_id = "
          "c.id;");

  // 1. Simple & nested view flattening: zero MATERIALIZE, uses idx_orders_reg_ts + input order.
  constexpr std::string_view kViewTopN =
      "SELECT id FROM v_orders WHERE region = 2 ORDER BY ts DESC LIMIT 2;";
  EXPECT_FALSE(plan_contains(kViewTopN, "MATERIALIZE"));
  EXPECT_TRUE(plan_contains(kViewTopN, "idx_orders_reg_ts"));
  EXPECT_TRUE(plan_contains(kViewTopN, "USING INPUT ORDER"));
  EXPECT_EQ(QueryIntCol(db, kViewTopN), (std::vector<std::int64_t>{13, 11}));

  constexpr std::string_view kNestedView =
      "SELECT id FROM v_orders_2 WHERE region = 2 ORDER BY ts;";
  EXPECT_FALSE(plan_contains(kNestedView, "MATERIALIZE"));
  EXPECT_EQ(QueryIntCol(db, kNestedView), (std::vector<std::int64_t>{11, 13}));

  // 2. Multi-table view flattened into outer query -> PK seek on orders.id, zero MATERIALIZE.
  constexpr std::string_view kMultiView = "SELECT name FROM v_ord_cust WHERE id = 13;";
  EXPECT_FALSE(plan_contains(kMultiView, "MATERIALIZE"));
  EXPECT_TRUE(plan_contains(kMultiView, "INTEGER PRIMARY KEY"));
  EXPECT_EQ(query_text_col(kMultiView), (std::vector<std::string>{"Carol"}));

  // 3. INNER JOIN & LEFT JOIN view flattening + non-NULL-propagating LEFT JOIN barrier.
  constexpr std::string_view kInnerViewJoin =
      "SELECT o.id || ':' || v.name FROM orders o JOIN v_vip v ON o.cust_id = v.id "
      "WHERE o.region = 2 ORDER BY o.id;";
  EXPECT_FALSE(plan_contains(kInnerViewJoin, "MATERIALIZE"));
  EXPECT_EQ(query_text_col(kInnerViewJoin), (std::vector<std::string>{"11:Alice", "13:Carol"}));

  // LEFT JOIN direct-column view flattens (moving inner WHERE tier=1 into ON, preserving order
  // 12!).
  constexpr std::string_view kLeftViewJoin =
      "SELECT o.id || ':' || COALESCE(v.name, '-') FROM orders o LEFT JOIN v_vip v "
      "ON o.cust_id = v.id WHERE o.region = 2 ORDER BY o.id;";
  EXPECT_FALSE(plan_contains(kLeftViewJoin, "MATERIALIZE"));
  EXPECT_EQ(query_text_col(kLeftViewJoin),
            (std::vector<std::string>{"11:Alice", "12:-", "13:Carol"}));

  // LEFT JOIN view projecting literal `99` / COALESCE MUST NOT flatten (unmatched row -> NULL!).
  EXPECT_EQ(
      query_text_col("SELECT o.id || ':' || COALESCE(v.nm, 'NULL') || ':' || COALESCE(v.tag, -1) "
                     "FROM orders o LEFT JOIN v_vip_tag v ON o.cust_id = v.id "
                     "WHERE o.region = 2 ORDER BY o.id;"),
      (std::vector<std::string>{"11:Alice:99", "12:NULL:-1", "13:Carol:99"}));

  // 4. CTE policies: MATERIALIZED barrier, NOT MATERIALIZED multi-ref, single-ref vs multi-ref.
  constexpr std::string_view kMatCte =
      "WITH c AS MATERIALIZED (SELECT id, amt FROM orders WHERE region = 2) "
      "SELECT id FROM c WHERE amt > 100 ORDER BY id;";
  EXPECT_TRUE(plan_contains(kMatCte, "MATERIALIZE"));
  EXPECT_EQ(QueryIntCol(db, kMatCte), (std::vector<std::int64_t>{11, 13}));

  constexpr std::string_view kNotMatMultiRef =
      "WITH c AS NOT MATERIALIZED (SELECT id, amt FROM orders WHERE region = 2) "
      "SELECT a.id FROM c a JOIN c b ON a.id = b.id WHERE a.amt > 100 ORDER BY a.id;";
  EXPECT_FALSE(plan_contains(kNotMatMultiRef, "MATERIALIZE"));
  EXPECT_EQ(QueryIntCol(db, kNotMatMultiRef), (std::vector<std::int64_t>{11, 13}));

  constexpr std::string_view kDefaultSingleRef =
      "WITH c AS (SELECT id, amt FROM orders WHERE region = 2) "
      "SELECT id FROM c WHERE amt > 100 ORDER BY id;";
  EXPECT_FALSE(plan_contains(kDefaultSingleRef, "MATERIALIZE"));
  EXPECT_EQ(QueryIntCol(db, kDefaultSingleRef), (std::vector<std::int64_t>{11, 13}));

  constexpr std::string_view kDefaultMultiRef =
      "WITH c AS (SELECT id, amt FROM orders WHERE region = 2) "
      "SELECT a.id FROM c a JOIN c b ON a.id = b.id WHERE a.amt > 100 ORDER BY a.id;";
  EXPECT_TRUE(plan_contains(kDefaultMultiRef, "MATERIALIZE"));
  EXPECT_EQ(QueryIntCol(db, kDefaultMultiRef), (std::vector<std::int64_t>{11, 13}));

  // Non-deterministic random() in derived table MUST NOT be duplicated across two reads!
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT COUNT(*) FROM (SELECT id, random() AS r FROM customers) s "
                        "WHERE s.r = s.r;"),
            (std::vector<std::int64_t>{4}));

  // 5. Outer WHERE pushdown into GROUP BY CTE: binary key -> inner WHERE (index!), agg -> HAVING.
  constexpr std::string_view kGroupPushdown =
      "WITH g AS (SELECT region, cust_id, SUM(amt) AS total FROM orders GROUP BY region, cust_id) "
      "SELECT cust_id || ':' || total FROM g WHERE region = 2 AND total > 100 ORDER BY cust_id;";
  EXPECT_TRUE(plan_contains(kGroupPushdown, "idx_orders_reg_ts"));
  EXPECT_TRUE(plan_contains(kGroupPushdown, "HAVING"));
  EXPECT_EQ(query_text_col(kGroupPushdown), (std::vector<std::string>{"1:250", "3:300"}));

  // Non-grouped bare column in GROUP BY CTE MUST go to HAVING, not WHERE (must not alter SUM!).
  EXPECT_EQ(query_text_col("WITH g AS ("
                           "  SELECT cust_id, MAX(amt) AS mx, region, SUM(amt) AS s "
                           "  FROM orders GROUP BY cust_id"
                           ") "
                           "SELECT cust_id || ':' || s FROM g WHERE region = 2 ORDER BY cust_id;"),
            (std::vector<std::string>{"1:350", "2:5", "3:340"}));

  // Ungrouped aggregate on empty table: outer WHERE n = 0 MUST NOT push to inner WHERE!
  EXPECT_EQ(QueryIntCol(db, "SELECT n FROM (SELECT COUNT(*) AS n FROM empty_t) s WHERE s.n = 0;"),
            (std::vector<std::int64_t>{0}));

  // NOCASE GROUP BY + outer BINARY filter: MUST NOT drop 'Alice' before COUNT(*)!
  ExecSql(db,
          "CREATE TABLE mix_case(id INTEGER PRIMARY KEY, k TEXT);"
          "INSERT INTO mix_case VALUES (1, 'alice'), (2, 'Alice');");
  EXPECT_EQ(
      QueryIntCol(db,
                  "WITH g AS (SELECT k, COUNT(*) AS c FROM mix_case GROUP BY k COLLATE NOCASE) "
                  "SELECT c FROM g WHERE k = 'alice' COLLATE BINARY;"),
      (std::vector<std::int64_t>{2}));

  // GROUP BY expression (affinity None) holding 1 and 1.0 + outer TEXT comparison affinity or
  // typeof(): MUST NOT split 1 vs 1.0 before grouping!
  ExecSql(db,
          "CREATE TABLE mix_num(id INTEGER PRIMARY KEY, k);"
          "INSERT INTO mix_num VALUES (1, 1), (2, 1.0);");
  EXPECT_EQ(QueryIntCol(db,
                        "WITH g AS (SELECT k + 0 AS k, COUNT(*) AS c FROM mix_num GROUP BY k + 0) "
                        "SELECT c FROM g WHERE k = CAST('1' AS TEXT);"),
            (std::vector<std::int64_t>{2}));
  EXPECT_EQ(QueryIntCol(db,
                        "WITH g AS (SELECT k, COUNT(*) AS c FROM mix_num GROUP BY k) "
                        "SELECT c FROM g WHERE typeof(k) = 'integer';"),
            (std::vector<std::int64_t>{2}));

  // 6. UNION ALL multi-arm pushdown -> PK seek on BOTH arms; LIMIT & EXCEPT barriers respected.
  constexpr std::string_view kUnionAllPushdown =
      "SELECT id FROM ("
      "  SELECT id, amt FROM orders WHERE amt < 50 "
      "  UNION ALL "
      "  SELECT id, amt FROM orders WHERE amt > 200"
      ") u WHERE u.id = 13;";
  int pk_count = 0;
  for (const std::string& d : eqp_details(kUnionAllPushdown)) {
    if (d.find("INTEGER PRIMARY KEY") != std::string::npos) {
      ++pk_count;
    }
  }
  EXPECT_EQ(pk_count, 2);
  EXPECT_EQ(QueryIntCol(db, kUnionAllPushdown), (std::vector<std::int64_t>{13}));

  // LIMIT barrier: MUST NOT push outer WHERE past inner LIMIT!
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT COUNT(*) FROM (SELECT id, region FROM orders ORDER BY id LIMIT 2) "
                        "s WHERE s.region = 2;"),
            (std::vector<std::int64_t>{1}));

  // 7. LEFT JOIN anti-join (WHERE sub.k IS NULL) + LEFT JOIN ON pushdown + RIGHT/FULL join safety.
  EXPECT_EQ(QueryIntCol(db,
                        "WITH g AS (SELECT cust_id, SUM(amt) AS s FROM orders GROUP BY cust_id) "
                        "SELECT c.id FROM customers c LEFT JOIN g ON c.id = g.cust_id "
                        "WHERE g.cust_id IS NULL ORDER BY c.id;"),
            (std::vector<std::int64_t>{4}));
  EXPECT_EQ(query_text_col("WITH g AS (SELECT cust_id, SUM(amt) AS s FROM orders GROUP BY cust_id) "
                           "SELECT c.id || ':' || COALESCE(g.s, -1) FROM customers c "
                           "LEFT JOIN g ON c.id = g.cust_id AND g.s > 200 ORDER BY c.id;"),
            (std::vector<std::string>{"1:350", "2:-1", "3:340", "4:-1"}));
  EXPECT_EQ(query_text_col("WITH g AS (SELECT cust_id, SUM(amt) AS s FROM orders GROUP BY cust_id) "
                           "SELECT COALESCE(c.id, -1) || ':' || g.cust_id FROM customers c "
                           "RIGHT JOIN g ON c.id = g.cust_id AND g.s > 200 ORDER BY g.cust_id;"),
            (std::vector<std::string>{"1:1", "-1:2", "3:3"}));

  // 8. Outer GROUP BY over flattened view with computed expression (source_leaves expansion).
  EXPECT_EQ(query_text_col("WITH v AS (SELECT region + 10 AS r10, amt * 2 AS a2 FROM orders) "
                           "SELECT r10 || ':' || SUM(a2) FROM v GROUP BY r10 ORDER BY r10;"),
            (std::vector<std::string>{"11:280", "12:1110"}));

  // 9. DISTINCT derived table: safe BINARY pushdown + NOCASE DISTINCT safety.
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT cust_id FROM (SELECT DISTINCT cust_id, region FROM orders) d "
                        "WHERE d.region = 1 ORDER BY cust_id;"),
            (std::vector<std::int64_t>{1, 3}));
  EXPECT_EQ(
      QueryIntCol(db,
                  "SELECT COUNT(*) FROM (SELECT DISTINCT k COLLATE NOCASE AS k FROM mix_case) d "
                  "WHERE d.k = 'alice' COLLATE BINARY;"),
      (std::vector<std::int64_t>{1}));

  // 10. Adversarial regressions (P0-1 through P0-7):
  // P0-1: Duplicate BoundSourceLeafIdentity in flattened outer GROUP BY / global aggregate.
  ExecSql(db,
          "CREATE TABLE dup_a(a INT, b INT);"
          "INSERT INTO dup_a VALUES (1, 10), (2, 20);");
  EXPECT_EQ(query_text_col("WITH v AS (SELECT a AS x, a + 1 AS y FROM dup_a) "
                           "SELECT x || ':' || y || ':' || SUM(y) FROM v GROUP BY x ORDER BY x;"),
            (std::vector<std::string>{"1:2:2", "2:3:3"}));
  EXPECT_EQ(query_text_col("SELECT x || ':' || COUNT(*) FROM (SELECT a + a AS x FROM dup_a);"),
            (std::vector<std::string>{"2:2"}));
  EXPECT_EQ(query_text_col("SELECT rid || ':' || id || ':' || COUNT(*) "
                           "FROM (SELECT rowid AS rid, id FROM customers WHERE id = 1);"),
            (std::vector<std::string>{"1:1:1"}));

  // P0-2: Mixed-affinity UNION ALL with indexed arms MUST NOT coerce probe affinity via pushdown!
  ExecSql(db,
          "CREATE TABLE ua_int(k INT); CREATE INDEX idx_ua_int ON ua_int(k);"
          "CREATE TABLE ua_txt(k TEXT); CREATE INDEX idx_ua_txt ON ua_txt(k);"
          "INSERT INTO ua_int VALUES (1); INSERT INTO ua_txt VALUES ('1');");
  EXPECT_EQ(query_text_col("SELECT k || ':' || typeof(k) FROM ("
                           "  SELECT k FROM ua_int UNION ALL SELECT k FROM ua_txt"
                           ") u WHERE u.k = 1;"),
            (std::vector<std::string>{"1:integer"}));
  EXPECT_EQ(query_text_col("SELECT k || ':' || typeof(k) FROM ("
                           "  SELECT k FROM ua_txt UNION ALL SELECT k FROM ua_int"
                           ") u WHERE u.k = '1';"),
            (std::vector<std::string>{"1:text"}));

  // P0-3: Flattened COLLATE NOCASE projection must propagate has_explicit_collation to outer join.
  ExecSql(db,
          "CREATE TABLE c_t1(a TEXT COLLATE BINARY); CREATE INDEX idx_c_t1 ON c_t1(a);"
          "CREATE TABLE c_t2(a TEXT COLLATE BINARY);"
          "INSERT INTO c_t1 VALUES ('a'); INSERT INTO c_t2 VALUES ('A');");
  EXPECT_EQ(query_text_col("SELECT v.x || ':' || c_t2.a "
                           "FROM (SELECT a COLLATE NOCASE AS x FROM c_t1) v "
                           "JOIN c_t2 ON v.x = c_t2.a WHERE c_t2.a = 'A';"),
            (std::vector<std::string>{"a:A"}));

  // P0-4: Flattening into UNION arm must not lose explicit BINARY collation on a || '' projection.
  ExecSql(db,
          "CREATE TABLE u_bin(a TEXT COLLATE BINARY); INSERT INTO u_bin VALUES ('a');"
          "CREATE TABLE u_nc(a TEXT COLLATE NOCASE); INSERT INTO u_nc VALUES ('A');");
  EXPECT_EQ(query_text_col("SELECT x FROM (SELECT a || '' AS x FROM u_bin) v "
                           "UNION SELECT a FROM u_nc ORDER BY 1;"),
            (std::vector<std::string>{"A", "a"}));

  // P0-5: GROUP BY 1 containing correlated subquery or random() must NOT push into inner WHERE.
  EXPECT_EQ(query_text_col("WITH g AS (SELECT (SELECT dup_a.a) AS k, COUNT(*) AS c "
                           "           FROM dup_a GROUP BY 1) "
                           "SELECT k || ':' || c FROM g WHERE k = 1;"),
            (std::vector<std::string>{"1:1"}));
  EXPECT_EQ(QueryIntCol(db,
                        "WITH g AS (SELECT random() AS r, COUNT(*) AS c FROM dup_a GROUP BY 1) "
                        "SELECT COUNT(*) FROM g WHERE r = r;"),
            (std::vector<std::int64_t>{2}));

  // P0-6: Deep valid expression (> 128 depth) over view/CTE declines rewrite cleanly (no error!).
  std::string deep_expr = "id";
  for (int i = 0; i < 150; ++i) {
    deep_expr = "(" + deep_expr + " + 0)";
  }
  EXPECT_EQ(QueryIntCol(db,
                        "WITH v AS (SELECT id FROM customers) "
                        "SELECT id FROM v WHERE " +
                            deep_expr + " = 2;"),
            (std::vector<std::int64_t>{2}));

  // P0-7: Unreferenced projected scalar subquery in derived table must not orphan child query.
  constexpr std::string_view kUnusedSubqSql =
      "SELECT s.id FROM ("
      "  SELECT id, (SELECT COUNT(*) FROM customers) AS unused_cnt FROM orders WHERE id = 10"
      ") s;";
  EXPECT_TRUE(plan_contains(kUnusedSubqSql, "MATERIALIZE"));
  EXPECT_EQ(QueryIntCol(db, kUnusedSubqSql), (std::vector<std::int64_t>{10}));

  // Residual P0-A: Mixed-collation UNION ALL must not push predicate into arm with different
  // collation (would let TermIsEquivalence derive a false BINARY seek on idx_uc_k1).
  ExecSql(db,
          "CREATE TABLE uc1(k1 TEXT COLLATE NOCASE, k2 TEXT COLLATE BINARY);"
          "CREATE TABLE uc2(k1 TEXT COLLATE BINARY, k2 TEXT COLLATE BINARY);"
          "CREATE INDEX idx_uc2_k1 ON uc2(k1);"
          "INSERT INTO uc2 VALUES ('a', 'A');");
  EXPECT_EQ(query_text_col("SELECT k1 || ':' || k2 FROM ("
                           "  SELECT k1, k2 FROM uc1 UNION ALL SELECT k1, k2 FROM uc2"
                           ") u WHERE u.k1 = u.k2 AND u.k2 = 'A';"),
            (std::vector<std::string>{"a:A"}));

  // Residual P0-B: Depth-64 conjunct over depth-64 arm expression in UNION ALL pushdown succeeds.
  std::string d64_inner = "id";
  std::string d64_outer = "u.x";
  for (int i = 0; i < 63; ++i) {
    d64_inner = "(" + d64_inner + " + 0)";
    d64_outer = "(" + d64_outer + " + 0)";
  }
  EXPECT_EQ(
      QueryIntCol(db,
                  "SELECT u.x FROM ("
                  "  SELECT " +
                      d64_inner + " AS x FROM orders WHERE id = 10 UNION ALL SELECT " + d64_inner +
                      " AS x FROM orders WHERE id = 11"
                      ") u WHERE " +
                      d64_outer + " = 10;"),
      (std::vector<std::int64_t>{10}));
}

TEST(OptimizerC2ExecutionTest, CorrelatedSubqueryDecorrelationParity) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  auto query_text_col = [&](std::string_view sql, std::size_t col = 0) -> std::vector<std::string> {
    std::vector<std::string> out;
    auto prep = db.Prepare(Utf8View{sql});
    EXPECT_TRUE(prep.has_value() && prep->statement.has_value()) << sql;
    if (!prep.has_value() || !prep->statement.has_value()) {
      return out;
    }
    WriteStatement& st = *prep->statement;
    while (true) {
      auto step = st.Step();
      EXPECT_TRUE(step.has_value()) << sql << " -> " << step.error().message();
      if (!step.has_value() || *step == WriteStep::Done) {
        break;
      }
      const SqlValue& v = st.row()[col];
      if (v.type() == SqlValueType::Null) {
        out.emplace_back("<NULL>");
      } else if (v.type() == SqlValueType::Integer) {
        out.push_back(std::to_string(*v.integer_value()));
      } else if (v.type() == SqlValueType::Real) {
        out.push_back(std::to_string(*v.real_value()));
      } else if (v.type() == SqlValueType::Text) {
        out.emplace_back(v.text_value()->bytes());
      } else {
        out.emplace_back("<BLOB>");
      }
    }
    EXPECT_TRUE(st.Finalize().has_value());
    return out;
  };
  auto plan_contains = [&](std::string_view sql, std::string_view needle) -> bool {
    for (const std::string& d : query_text_col("EXPLAIN QUERY PLAN " + std::string{sql}, 3)) {
      if (d.find(needle) != std::string::npos) {
        return true;
      }
    }
    return false;
  };

  ExecSql(db,
          "CREATE TABLE cust(id INTEGER, region TEXT, tier INT, code TEXT);"
          "CREATE TABLE ord(id INTEGER PRIMARY KEY, cust_id INT, region TEXT, amt INT, status TEXT,"
          "                 code TEXT);"
          "CREATE TABLE ord_idx(id INTEGER PRIMARY KEY, cust_id INT, amt INT);"
          "CREATE INDEX idx_oi_cust ON ord_idx(cust_id);"
          "CREATE TABLE empty_t(id INTEGER PRIMARY KEY, cust_id INT, amt INT);"
          "INSERT INTO cust VALUES "
          "  (1, 'NA', 1, 'Alice'), (2, 'EU', 2, 'Bob'), (3, 'NA', 2, 'Carol'), "
          "  (4, 'AP', 1, 'Dave'), (NULL, 'NA', 2, 'NullCust');"
          "INSERT INTO ord VALUES "
          "  (10, 1, 'NA', 100, 'paid', 'alice'), (11, 1, 'NA', 50, 'open', 'ALICE'), "
          "  (12, 1, 'EU', 25, 'paid', 'alice'), (13, 2, 'EU', 300, 'paid', 'bob'), "
          "  (14, NULL, 'NA', 77, 'paid', 'nullord');"
          "INSERT INTO ord_idx VALUES (1, 1, 100), (2, 1, 50), (3, 2, 300);"
          "CREATE VIEW v_ord AS SELECT id, cust_id, amt, status FROM ord WHERE status = 'paid';");

  // 1. EXISTS / NOT EXISTS / OR EXISTS / SELECT EXISTS with NULLs (no NOT IN NULL trap!).
  constexpr std::string_view kExistsSql =
      "SELECT c.id FROM cust c "
      "WHERE EXISTS (SELECT 1 FROM ord o WHERE o.cust_id = c.id AND o.status = 'paid') "
      "ORDER BY c.id;";
  EXPECT_TRUE(plan_contains(kExistsSql, "DECORRELATED EXISTS SUBQUERY"));
  EXPECT_EQ(QueryIntCol(db, kExistsSql), (std::vector<std::int64_t>{1, 2}));

  constexpr std::string_view kNotExistsSql =
      "SELECT COALESCE(c.id, -1) FROM cust c "
      "WHERE NOT EXISTS (SELECT 1 FROM ord o WHERE o.cust_id = c.id) ORDER BY 1;";
  EXPECT_TRUE(plan_contains(kNotExistsSql, "DECORRELATED EXISTS SUBQUERY"));
  EXPECT_EQ(QueryIntCol(db, kNotExistsSql), (std::vector<std::int64_t>{-1, 3, 4}));

  EXPECT_EQ(QueryIntCol(db,
                        "SELECT COALESCE(c.id, -1) FROM cust c "
                        "WHERE c.tier = 1 OR EXISTS (SELECT 1 FROM ord o WHERE o.cust_id = c.id) "
                        "ORDER BY 1;"),
            (std::vector<std::int64_t>{1, 2, 4}));

  EXPECT_EQ(query_text_col("SELECT COALESCE(c.id, -1) || ':' || "
                           "  EXISTS(SELECT 1 FROM ord o WHERE o.cust_id = c.id) "
                           "FROM cust c ORDER BY COALESCE(c.id, 99);"),
            (std::vector<std::string>{"1:1", "2:1", "3:0", "4:0", "-1:0"}));

  // 2. IS NULL-safe correlation (NULL IS NULL must match!).
  constexpr std::string_view kIsSumSql =
      "SELECT COALESCE(c.id, -1) || ':' || "
      "  (SELECT COALESCE(SUM(o.amt), -1) FROM ord o WHERE o.cust_id IS c.id) "
      "FROM cust c ORDER BY COALESCE(c.id, 99);";
  EXPECT_TRUE(plan_contains(kIsSumSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kIsSumSql),
            (std::vector<std::string>{"1:175", "2:300", "3:-1", "4:-1", "-1:77"}));
  constexpr std::string_view kIsExistsSql =
      "SELECT COALESCE(c.id, -1) FROM cust c "
      "WHERE EXISTS (SELECT 1 FROM ord o WHERE o.cust_id IS c.id) ORDER BY 1;";
  EXPECT_TRUE(plan_contains(kIsExistsSql, "DECORRELATED EXISTS SUBQUERY"));
  EXPECT_EQ(QueryIntCol(db, kIsExistsSql), (std::vector<std::int64_t>{-1, 1, 2}));

  // 3. Correlated scalar aggregates + exact empty-group defaults (COUNT=0, TOTAL=0.0, SUM=NULL).
  constexpr std::string_view kScalarAggSql =
      "SELECT COALESCE(c.id, -1) || ':' || "
      "  COALESCE((SELECT SUM(o.amt) FROM ord o WHERE o.cust_id = c.id), -1) || ':' || "
      "  (SELECT COUNT(*) FROM ord o WHERE o.cust_id = c.id) || ':' || "
      "  CAST((SELECT TOTAL(o.amt) FROM ord o WHERE o.cust_id = c.id) AS INT) || ':' || "
      "  (SELECT COUNT(*) + 10 FROM ord o WHERE o.cust_id = c.id) "
      "FROM cust c ORDER BY COALESCE(c.id, 99);";
  EXPECT_TRUE(plan_contains(kScalarAggSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kScalarAggSql),
            (std::vector<std::string>{"1:175:3:175:13", "2:300:1:300:11", "3:-1:0:0:10",
                                      "4:-1:0:0:10", "-1:-1:0:0:10"}));

  // Empty inner table & empty outer table.
  EXPECT_EQ(query_text_col("SELECT COALESCE(c.id, -1) || ':' || "
                           "  (SELECT COUNT(*) FROM empty_t e WHERE e.cust_id = c.id) || ':' || "
                           "  COALESCE((SELECT SUM(e.amt) FROM empty_t e WHERE e.cust_id = c.id), "
                           "           -1) "
                           "FROM cust c WHERE c.id IN (1, 3) ORDER BY c.id;"),
            (std::vector<std::string>{"1:0:-1", "3:0:-1"}));
  EXPECT_TRUE(query_text_col("SELECT e.id, (SELECT COUNT(*) FROM ord o WHERE o.cust_id = e.id) "
                             "FROM empty_t e;")
                  .empty());

  // 4. Correlated scalar aggregate with HAVING (both filtering out & keeping empty group!).
  constexpr std::string_view kHavingGt0Sql =
      "SELECT c.id || ':' || "
      "  COALESCE((SELECT COUNT(*) FROM ord o WHERE o.cust_id = c.id HAVING COUNT(*) > 0), -1) "
      "FROM cust c WHERE c.id IS NOT NULL ORDER BY c.id;";
  EXPECT_TRUE(plan_contains(kHavingGt0Sql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kHavingGt0Sql),
            (std::vector<std::string>{"1:3", "2:1", "3:-1", "4:-1"}));
  constexpr std::string_view kHavingEq0Sql =
      "SELECT c.id || ':' || "
      "  COALESCE((SELECT COUNT(*) FROM ord o WHERE o.cust_id = c.id HAVING COUNT(*) = 0), -1) "
      "FROM cust c WHERE c.id IS NOT NULL ORDER BY c.id;";
  EXPECT_TRUE(plan_contains(kHavingEq0Sql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kHavingEq0Sql),
            (std::vector<std::string>{"1:-1", "2:-1", "3:0", "4:0"}));
  EXPECT_EQ(query_text_col("SELECT c.id || ':' || "
                           "  COALESCE((SELECT SUM(o.amt) FROM ord o WHERE o.cust_id = c.id "
                           "            HAVING SUM(o.amt) >= 200), -1) "
                           "FROM cust c WHERE c.id IS NOT NULL ORDER BY c.id;"),
            (std::vector<std::string>{"1:-1", "2:300", "3:-1", "4:-1"}));
  // Constant expression with aggregate + HAVING COUNT(*) = 0 (empty group passes HAVING!).
  constexpr std::string_view kHavingConstSql =
      "SELECT c.id || ':' || "
      "  COALESCE((SELECT 42 + 0 * COUNT(*) FROM ord o WHERE o.cust_id = c.id "
      "            HAVING COUNT(*) = 0), -1) "
      "FROM cust c WHERE c.id IS NOT NULL ORDER BY c.id;";
  EXPECT_TRUE(plan_contains(kHavingConstSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kHavingConstSql),
            (std::vector<std::string>{"1:-1", "2:-1", "3:42", "4:42"}));

  // 5. Multi-column correlation + COUNT(DISTINCT) + FILTER + AVG/MIN/MAX + grouped outer query.
  EXPECT_EQ(query_text_col("SELECT c.id || ':' || "
                           "  COALESCE((SELECT SUM(o.amt) FROM ord o "
                           "            WHERE o.cust_id = c.id AND o.region = c.region), 0) || "
                           "  ':' || "
                           "  (SELECT COUNT(DISTINCT o.region) FROM ord o WHERE o.cust_id = c.id) "
                           "  || ':' || "
                           "  (SELECT COUNT(*) FILTER (WHERE o.status = 'paid') "
                           "   FROM ord o WHERE o.cust_id = c.id) "
                           "FROM cust c WHERE c.id IS NOT NULL ORDER BY c.id;"),
            (std::vector<std::string>{"1:150:2:2", "2:300:1:1", "3:0:0:0", "4:0:0:0"}));
  constexpr std::string_view kAvgMinMaxSql =
      "SELECT c.id || ':' || "
      "  COALESCE(CAST((SELECT AVG(o.amt) FROM ord o WHERE o.cust_id = c.id) AS INT), -1) || ':' "
      "  || COALESCE((SELECT MIN(o.amt) FROM ord o WHERE o.cust_id = c.id), -1) || ':' || "
      "  COALESCE((SELECT MAX(o.amt) FROM ord o WHERE o.cust_id = c.id), -1) "
      "FROM cust c WHERE c.id IS NOT NULL ORDER BY c.id;";
  EXPECT_TRUE(plan_contains(kAvgMinMaxSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kAvgMinMaxSql),
            (std::vector<std::string>{"1:58:25:100", "2:300:300:300", "3:-1:-1:-1", "4:-1:-1:-1"}));
  constexpr std::string_view kGroupedOuterSql =
      "SELECT c.region || ':' || "
      "  (SELECT COUNT(*) FROM ord o WHERE o.region = c.region) "
      "FROM cust c GROUP BY c.region ORDER BY c.region;";
  EXPECT_TRUE(plan_contains(kGroupedOuterSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kGroupedOuterSql), (std::vector<std::string>{"AP:0", "EU:2", "NA:3"}));

  // 6. Correlated ScalarFirstRow: ORDER BY col, ORDER BY 1 (ordinal shift!), LIMIT 0 / OFFSET 1.
  constexpr std::string_view kFirstRowSql =
      "SELECT c.id || ':' || "
      "  COALESCE((SELECT o.status FROM ord o WHERE o.cust_id = c.id ORDER BY o.amt ASC), '-') "
      "FROM cust c WHERE c.id IS NOT NULL ORDER BY c.id;";
  EXPECT_TRUE(plan_contains(kFirstRowSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kFirstRowSql),
            (std::vector<std::string>{"1:paid", "2:paid", "3:-", "4:-"}));
  EXPECT_EQ(query_text_col("SELECT c.id || ':' || "
                           "  COALESCE((SELECT o.amt FROM ord o WHERE o.cust_id = c.id "
                           "            ORDER BY 1 DESC), -1) "
                           "FROM cust c WHERE c.id IS NOT NULL ORDER BY c.id;"),
            (std::vector<std::string>{"1:100", "2:300", "3:-1", "4:-1"}));
  // LIMIT 0 and LIMIT 1 OFFSET 1 MUST NOT decorrelate and must preserve exact SQLite semantics!
  EXPECT_EQ(
      query_text_col("SELECT c.id || ':' || "
                     "  COALESCE((SELECT o.amt FROM ord o WHERE o.cust_id = c.id LIMIT 0), -1) || "
                     "  ':' || "
                     "  COALESCE((SELECT o.amt FROM ord o WHERE o.cust_id = c.id "
                     "            ORDER BY o.amt DESC LIMIT 1 OFFSET 1), -1) "
                     "FROM cust c WHERE c.id IN (1, 2) ORDER BY c.id;"),
      (std::vector<std::string>{"1:-1:50", "2:-1:-1"}));

  // 7. Mixed affinity (TEXT '01' + '1' merged into same GROUP BY bucket when compared to INT 1!)
  //    + REAL/INT numeric equivalence + NOCASE & RTRIM collations.
  ExecSql(db,
          "CREATE TABLE txt_ord(k TEXT, v INT);"
          "INSERT INTO txt_ord VALUES ('01', 10), ('1', 20), ('1.0', 5), ('2', 30), ('abc', 40);"
          "CREATE TABLE real_ord(k REAL, v INT);"
          "INSERT INTO real_ord VALUES (1.0, 11), (2.0, 22);"
          "CREATE TABLE rtrim_ord(k TEXT, v INT);"
          "INSERT INTO rtrim_ord VALUES ('Alice   ', 7), ('Alice', 8), ('Bob ', 9);");
  EXPECT_EQ(query_text_col("SELECT c.id || ':' || "
                           "  COALESCE((SELECT SUM(t.v) FROM txt_ord t WHERE t.k = c.id), 0) "
                           "FROM cust c WHERE c.id IN (1, 2, 3) ORDER BY c.id;"),
            (std::vector<std::string>{"1:35", "2:30", "3:0"}));
  EXPECT_EQ(query_text_col("SELECT c.id || ':' || "
                           "  COALESCE((SELECT SUM(r.v) FROM real_ord r WHERE r.k = c.id), 0) "
                           "FROM cust c WHERE c.id IN (1, 2, 3) ORDER BY c.id;"),
            (std::vector<std::string>{"1:11", "2:22", "3:0"}));
  EXPECT_EQ(query_text_col("SELECT c.id || ':' || "
                           "  (SELECT COUNT(*) FROM ord o WHERE o.code = c.code COLLATE NOCASE) "
                           "FROM cust c WHERE c.id IN (1, 2, 3) ORDER BY c.id;"),
            (std::vector<std::string>{"1:3", "2:1", "3:0"}));
  EXPECT_EQ(query_text_col("SELECT c.id || ':' || "
                           "  COALESCE((SELECT SUM(r.v) FROM rtrim_ord r "
                           "            WHERE r.k COLLATE RTRIM = c.code), 0) "
                           "FROM cust c WHERE c.id IN (1, 2, 3) ORDER BY c.id;"),
            (std::vector<std::string>{"1:15", "2:9", "3:0"}));

  // 8. Safety barriers: ungrouped aggregate EXISTS (ALWAYS TRUE!), grouped scalar, OR correlation,
  //    outer col in inner SELECT, nested view + CTE + alias multi-ref, nested 2-level correlated
  //    subquery, and 1-row point-lookup cost gate!
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT COUNT(*) FROM cust c "
                        "WHERE EXISTS (SELECT SUM(o.amt) FROM ord o WHERE o.cust_id = c.id);"),
            (std::vector<std::int64_t>{5}));
  EXPECT_EQ(query_text_col("SELECT c.id || ':' || "
                           "  COALESCE((SELECT SUM(o.amt) FROM ord o WHERE o.cust_id = c.id "
                           "            GROUP BY o.region ORDER BY o.region), -1) "
                           "FROM cust c WHERE c.id IN (1, 2, 3) ORDER BY c.id;"),
            (std::vector<std::string>{"1:25", "2:300", "3:-1"}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT COUNT(*) FROM cust c "
                        "WHERE EXISTS (SELECT 1 FROM ord o "
                        "              WHERE o.cust_id = c.id OR o.amt = 300);"),
            (std::vector<std::int64_t>{5}));
  EXPECT_EQ(query_text_col("SELECT c.id || ':' || "
                           "  COALESCE((SELECT SUM(o.amt) + c.tier FROM ord o "
                           "            WHERE o.cust_id = c.id), -1) "
                           "FROM cust c WHERE c.id IN (1, 2, 3) ORDER BY c.id;"),
            (std::vector<std::string>{"1:176", "2:302", "3:-1"}));

  // Nested view inside correlated EXISTS gets BOTH flattened (4B) and decorrelated (4C)!
  constexpr std::string_view kViewExistsSql =
      "SELECT c.id FROM cust c WHERE EXISTS (SELECT 1 FROM v_ord v WHERE v.cust_id = c.id) "
      "ORDER BY c.id;";
  EXPECT_TRUE(plan_contains(kViewExistsSql, "DECORRELATED EXISTS SUBQUERY"));
  EXPECT_FALSE(plan_contains(kViewExistsSql, "MATERIALIZE"));
  EXPECT_EQ(QueryIntCol(db, kViewExistsSql), (std::vector<std::int64_t>{1, 2}));

  // Materialized CTE referenced inside correlated subquery AND correlated subquery inside CTE!
  EXPECT_EQ(query_text_col("WITH paid AS MATERIALIZED (SELECT * FROM ord WHERE status = 'paid') "
                           "SELECT c.id || ':' || "
                           "  COALESCE((SELECT SUM(p.amt) FROM paid p WHERE p.cust_id = c.id), 0) "
                           "FROM cust c WHERE c.id IN (1, 2, 3) ORDER BY c.id;"),
            (std::vector<std::string>{"1:125", "2:300", "3:0"}));
  EXPECT_EQ(query_text_col("WITH summary AS MATERIALIZED ("
                           "  SELECT c.id, (SELECT COUNT(*) FROM ord o WHERE o.cust_id = c.id) "
                           "  AS n FROM cust c WHERE c.id IS NOT NULL"
                           ") SELECT id || ':' || n FROM summary WHERE n > 0 ORDER BY id;"),
            (std::vector<std::string>{"1:3", "2:1"}));
  EXPECT_EQ(query_text_col("SELECT c.id || ':' || "
                           "  (SELECT SUM(o.amt) FROM ord o WHERE o.cust_id = c.id) AS s "
                           "FROM cust c WHERE s >= 100 ORDER BY s DESC;"),
            (std::vector<std::string>{"2:300", "1:175"}));

  // Nested 2-level correlated subquery must still produce exact results.
  EXPECT_EQ(
      QueryIntCol(db,
                  "SELECT c.id FROM cust c WHERE c.id IS NOT NULL AND EXISTS ("
                  "  SELECT 1 FROM ord o WHERE o.cust_id = c.id AND EXISTS ("
                  "    SELECT 1 FROM ord_idx oi WHERE oi.cust_id = o.cust_id AND oi.amt >= 100"
                  "  )"
                  ") ORDER BY c.id;"),
      (std::vector<std::int64_t>{1, 2}));

  // Cost-gate regression guard: 1-row PK lookup on outer + indexed inner MUST stay correlated!
  constexpr std::string_view kPointGuardSql =
      "SELECT c.id, (SELECT SUM(o.amt) FROM ord_idx o WHERE o.cust_id = c.id) "
      "FROM ord_idx c WHERE c.id = 1;";
  EXPECT_FALSE(plan_contains(kPointGuardSql, "DECORRELATED"));
  EXPECT_EQ(query_text_col(kPointGuardSql, 1), (std::vector<std::string>{"150"}));

  // 9. P0 Error-parity guards:
  //    (a) Deferred SUM overflow: unmatched overflowing inner group MUST NOT fail!
  //    (b) Matched overflowing inner group (raw SUM, COALESCE, HAVING) MUST fail with overflow!
  //    (c) Fallible scalar functions (json, abs, group_concat) & grouped EXISTS stay exact!
  auto query_expect_error = [&](std::string_view sql, std::string_view expected_substr) {
    auto prep = db.Prepare(Utf8View{sql});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value()) << sql;
    WriteStatement& st = *prep->statement;
    bool saw_error = false;
    while (true) {
      auto step = st.Step();
      if (!step.has_value()) {
        EXPECT_NE(step.error().message().find(expected_substr), std::string::npos)
            << sql << " -> " << step.error().message();
        saw_error = true;
        break;
      }
      if (*step == WriteStep::Done) {
        break;
      }
    }
    EXPECT_TRUE(saw_error) << "Expected error containing '" << expected_substr << "' for: " << sql;
    (void)st.Finalize();
  };

  ExecSql(db,
          "CREATE TABLE ov_cust_ok(id INT);"
          "INSERT INTO ov_cust_ok VALUES (1),(1),(1),(1),(1),(1),(1),(1),(1),(1),(1),(1);"
          "CREATE TABLE ov_cust_hit(id INT);"
          "INSERT INTO ov_cust_hit VALUES (1),(2);"
          "CREATE TABLE ov_ord(cust_id INT, amt INT, seq INT, payload TEXT);"
          "INSERT INTO ov_ord VALUES "
          "  (1, 10, 1, '{\"ok\":1}'), (1, 0, 2, 'NOT_JSON'), "
          "  (2, 9223372036854775807, 1, 'NOT_JSON'), (2, 1, 2, 'NOT_JSON');");
  // Unmatched group 2 overflows SUM, but outer only has id = 1 -> decorrelates AND succeeds!
  constexpr std::string_view kUnmatchedSumOvSql =
      "SELECT DISTINCT c.id || ':' || "
      "  (SELECT SUM(o.amt) FROM ov_ord o WHERE o.cust_id = c.id) FROM ov_cust_ok c;";
  EXPECT_TRUE(plan_contains(kUnmatchedSumOvSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kUnmatchedSumOvSql), (std::vector<std::string>{"1:10"}));
  // Matched group 2 overflows SUM -> MUST fail with "integer overflow" (raw, COALESCE, HAVING)!
  constexpr std::string_view kMatchedSumOvSql =
      "SELECT c.id, (SELECT SUM(o.amt) FROM ov_ord o WHERE o.cust_id = c.id) "
      "FROM ov_cust_hit c ORDER BY c.id;";
  EXPECT_TRUE(plan_contains(kMatchedSumOvSql, "DECORRELATED SCALAR SUBQUERY"));
  query_expect_error(kMatchedSumOvSql, "integer overflow");
  query_expect_error(
      "SELECT c.id, COALESCE((SELECT SUM(o.amt) FROM ov_ord o WHERE o.cust_id = c.id), 0) "
      "FROM ov_cust_hit c ORDER BY c.id;",
      "integer overflow");
  query_expect_error(
      "SELECT c.id, (SELECT SUM(o.amt) FROM ov_ord o WHERE o.cust_id = c.id "
      "              HAVING COUNT(*) > 100) FROM ov_cust_hit c ORDER BY c.id;",
      "integer overflow");

  // Fallible json() on losing/unmatched rows MUST NOT decorrelate and MUST succeed on winning row!
  constexpr std::string_view kJsonFirstRowSql =
      "SELECT DISTINCT (SELECT json(o.payload) FROM ov_ord o "
      "                 WHERE o.cust_id = c.id ORDER BY o.seq ASC) FROM ov_cust_ok c;";
  EXPECT_FALSE(plan_contains(kJsonFirstRowSql, "DECORRELATED"));
  EXPECT_EQ(query_text_col(kJsonFirstRowSql), (std::vector<std::string>{"{\"ok\":1}"}));

  // Fallible GROUP BY json(bad) inside EXISTS on matched row MUST still fail!
  query_expect_error(
      "SELECT c.id FROM ov_cust_hit c "
      "WHERE EXISTS (SELECT 1 FROM ov_ord o WHERE o.cust_id = c.id GROUP BY json(o.payload));",
      "malformed JSON");

  // Fallible abs(INT64_MIN) on unmatched inner row MUST NOT decorrelate and MUST succeed!
  ExecSql(db,
          "CREATE TABLE abs_ord(cust_id INT, v INT);"
          "INSERT INTO abs_ord VALUES (1, -5), (2, -9223372036854775808);");
  constexpr std::string_view kAbsUnmatchedSql =
      "SELECT DISTINCT (SELECT SUM(abs(a.v)) FROM abs_ord a WHERE a.cust_id = c.id) "
      "FROM ov_cust_ok c;";
  EXPECT_FALSE(plan_contains(kAbsUnmatchedSql, "DECORRELATED"));
  EXPECT_EQ(query_text_col(kAbsUnmatchedSql), (std::vector<std::string>{"5"}));

  // Eager-build (GROUP BY outer) + empty inner table + fallible outer_expression MUST skip
  // evaluating json(bad) via CheckHashJoin and succeed!
  ExecSql(db,
          "CREATE TABLE bad_outer(id INT, bad TEXT);"
          "INSERT INTO bad_outer VALUES (1, 'NOT_JSON'), (2, 'NOT_JSON');"
          "CREATE TABLE empty_txt_ord(cust_id TEXT, amt INT);");
  constexpr std::string_view kEagerEmptyInnerSql =
      "SELECT b.id || ':' || "
      "  (SELECT COUNT(*) FROM empty_txt_ord o WHERE o.cust_id = json(b.bad)) "
      "FROM bad_outer b GROUP BY b.id ORDER BY b.id;";
  EXPECT_TRUE(plan_contains(kEagerEmptyInnerSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kEagerEmptyInnerSql), (std::vector<std::string>{"1:0", "2:0"}));

  // STRICT table VIRTUAL generated column (BoundAffinityExpression::check_strict) MUST NOT
  // decorrelate and MUST preserve exact results!
  ExecSql(db,
          "CREATE TABLE strict_ord(cust_id INT, raw_txt TEXT,"
          "  v INT GENERATED ALWAYS AS (raw_txt) VIRTUAL) STRICT;"
          "INSERT INTO strict_ord(cust_id, raw_txt) VALUES (1, '10'), (2, '20');");
  constexpr std::string_view kStrictVirtualSql =
      "SELECT DISTINCT c.id || ':' || "
      "  (SELECT SUM(s.v) FROM strict_ord s WHERE s.cust_id = c.id) FROM ov_cust_ok c;";
  EXPECT_FALSE(plan_contains(kStrictVirtualSql, "DECORRELATED"));
  EXPECT_EQ(query_text_col(kStrictVirtualSql), (std::vector<std::string>{"1:10"}));

  // 10. Multi-ref alias + ORDER BY + LIMIT (eager build once!), LEFT JOIN inside inner query,
  //     TEXT vs untyped NONE affinity, recursive CTE step_query, and subroutine parent!
  constexpr std::string_view kMultiRefLimitSql =
      "SELECT c.id || ':' || (s + s + s + s + s + s) FROM ("
      "  SELECT c.id, COALESCE((SELECT SUM(o.amt) FROM ord o WHERE o.cust_id = c.id), 0) AS s "
      "  FROM cust c WHERE c.id IS NOT NULL ORDER BY c.id DESC LIMIT 2"
      ") c ORDER BY c.id;";
  EXPECT_TRUE(plan_contains(kMultiRefLimitSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kMultiRefLimitSql), (std::vector<std::string>{"3:0", "4:0"}));
  constexpr std::string_view kAliasOrderLimitSql =
      "SELECT c.id || ':' || (s + s + s) FROM ("
      "  SELECT c.id, COALESCE((SELECT SUM(o.amt) FROM ord o WHERE o.cust_id = c.id), 0) AS s "
      "  FROM cust c WHERE c.id IS NOT NULL"
      ") c WHERE s > 0 ORDER BY s DESC LIMIT 1;";
  EXPECT_TRUE(plan_contains(kAliasOrderLimitSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kAliasOrderLimitSql), (std::vector<std::string>{"2:900"}));

  // LEFT JOIN inside correlated subquery (both = and IS NULL-safe).
  ExecSql(db,
          "CREATE TABLE pay(ord_id INT, paid INT); INSERT INTO pay VALUES (10, 100), (13, 300);");
  constexpr std::string_view kInnerLeftJoinSql =
      "SELECT c.id || ':' || COALESCE(("
      "  SELECT SUM(p.paid) FROM ord o LEFT JOIN pay p ON p.ord_id = o.id "
      "  WHERE o.cust_id = c.id), -1) "
      "FROM cust c WHERE c.id IN (1, 2, 3) ORDER BY c.id;";
  EXPECT_TRUE(plan_contains(kInnerLeftJoinSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kInnerLeftJoinSql),
            (std::vector<std::string>{"1:100", "2:300", "3:-1"}));

  // TEXT vs untyped BLOB column (no coercion -> '1' matches only '1') AND TEXT vs NONE-affinity
  // expression COALESCE(a.k, a.k) (TEXT affinity applied -> 1 and '1' both match '1'!).
  ExecSql(db,
          "CREATE TABLE txt_outer(k TEXT); INSERT INTO txt_outer VALUES ('1'), ('2'), ('x');"
          "CREATE TABLE any_inner(k, v INT); INSERT INTO any_inner VALUES (1, 10), ('1', 20), (2, "
          "30);");
  constexpr std::string_view kBlobVsTextSql =
      "SELECT t.k || ':' || COALESCE((SELECT SUM(a.v) FROM any_inner a WHERE a.k = t.k), 0) "
      "FROM txt_outer t ORDER BY t.k;";
  EXPECT_TRUE(plan_contains(kBlobVsTextSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kBlobVsTextSql), (std::vector<std::string>{"1:20", "2:0", "x:0"}));
  constexpr std::string_view kTextAffSql =
      "SELECT t.k || ':' || "
      "  COALESCE((SELECT SUM(a.v) FROM any_inner a WHERE COALESCE(a.k, a.k) = t.k), 0) "
      "FROM txt_outer t ORDER BY t.k;";
  EXPECT_TRUE(plan_contains(kTextAffSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(query_text_col(kTextAffSql), (std::vector<std::string>{"1:30", "2:30", "x:0"}));

  // Correlated subquery inside recursive CTE step_query MUST NOT decorrelate & must be exact.
  constexpr std::string_view kRecStepSql =
      "WITH RECURSIVE r(n) AS ("
      "  SELECT 1 UNION ALL "
      "  SELECT r.n + 1 FROM r WHERE r.n < 3 AND EXISTS (SELECT 1 FROM ord o WHERE o.cust_id = r.n)"
      ") SELECT n FROM r ORDER BY n;";
  EXPECT_FALSE(plan_contains(kRecStepSql, "DECORRELATED"));
  EXPECT_EQ(QueryIntCol(db, kRecStepSql), (std::vector<std::int64_t>{1, 2, 3}));

  // Correlated subquery inside an uncorrelated scalar subquery (EmitReadSubroutine).
  constexpr std::string_view kSubroutineParentSql =
      "SELECT (SELECT SUM((SELECT COUNT(*) FROM ord o WHERE o.cust_id = c.id)) FROM cust c);";
  EXPECT_TRUE(plan_contains(kSubroutineParentSql, "DECORRELATED SCALAR SUBQUERY"));
  EXPECT_EQ(QueryIntCol(db, kSubroutineParentSql), (std::vector<std::int64_t>{4}));

  // 11. Forced disk-spill HashGroup + HashJoin parity: ScalarFirstRow order & deferred SUM
  // overflow!
  const std::filesystem::path spill_db_path =
      std::filesystem::temp_directory_path() / "modern_sqlite_phase4c_spill_test.db";
  struct SpillDbCleanup {
    std::filesystem::path path;
    ~SpillDbCleanup() {
      std::error_code ec;
      std::filesystem::remove(path, ec);
      std::filesystem::remove(path.string() + "-journal", ec);
      std::filesystem::remove(path.string() + "-wal", ec);
    }
  };
  {
    std::error_code ec;
    std::filesystem::remove(spill_db_path, ec);
  }
  const SpillDbCleanup cleanup{.path = spill_db_path};
  auto spill_opened = WriteSession::Open(spill_db_path.string(),
                                         WriteSessionOptions{
                                             .temporary_storage =
                                                 TemporaryStorageOptions{
                                                     .mode = TemporaryStoreMode::File,
                                                     .sorter_memory_threshold = ByteCount{64},
                                                 },
                                         });
  ASSERT_TRUE(spill_opened.has_value());
  WriteSession& sdb = *spill_opened;
  ExecSql(sdb,
          "CREATE TABLE sc_ok(id INT); INSERT INTO sc_ok VALUES (1),(1),(3);"
          "CREATE TABLE sc_hit(id INT); INSERT INTO sc_hit VALUES (1),(2);"
          "CREATE TABLE so(cust_id INT, seq INT, amt INT, tag TEXT);"
          "INSERT INTO so VALUES "
          "  (1, 2, 10, 'second'), (1, 1, 20, 'first'), "
          "  (2, 1, 9223372036854775807, 'big1'), (2, 2, 1, 'big2'), "
          "  (4, 1, 5, 'four');");
  auto spill_query = [&](std::string_view sql) -> Result<std::vector<std::string>> {
    std::vector<std::string> out;
    auto prep = sdb.Prepare(Utf8View{sql});
    if (!prep.has_value() || !prep->statement.has_value()) {
      return std::unexpected(Error::Internal("prepare failed"));
    }
    WriteStatement& st = *prep->statement;
    while (true) {
      auto step = st.Step();
      if (!step.has_value()) {
        (void)st.Finalize();
        return std::unexpected(std::move(step.error()));
      }
      if (*step == WriteStep::Done) {
        break;
      }
      const SqlValue& v = st.row()[0];
      if (v.type() == SqlValueType::Text) {
        out.emplace_back(v.text_value()->bytes());
      }
    }
    (void)st.Finalize();
    return out;
  };
  auto spill_first_row = spill_query(
      "SELECT DISTINCT c.id || ':' || "
      "  COALESCE((SELECT o.tag FROM so o WHERE o.cust_id = c.id ORDER BY o.seq ASC), '-') "
      "FROM sc_ok c ORDER BY 1;");
  ASSERT_TRUE(spill_first_row.has_value()) << spill_first_row.error().message();
  EXPECT_EQ(*spill_first_row, (std::vector<std::string>{"1:first", "3:-"}));

  auto spill_sum_ok = spill_query(
      "SELECT DISTINCT c.id || ':' || "
      "  COALESCE((SELECT SUM(o.amt) FROM so o WHERE o.cust_id = c.id), -1) "
      "FROM sc_ok c ORDER BY 1;");
  ASSERT_TRUE(spill_sum_ok.has_value()) << spill_sum_ok.error().message();
  EXPECT_EQ(*spill_sum_ok, (std::vector<std::string>{"1:30", "3:-1"}));

  auto spill_sum_hit = spill_query(
      "SELECT c.id || ':' || COALESCE((SELECT SUM(o.amt) FROM so o WHERE o.cust_id = c.id), -1) "
      "FROM sc_hit c ORDER BY c.id;");
  ASSERT_FALSE(spill_sum_hit.has_value());
  EXPECT_NE(spill_sum_hit.error().message().find("integer overflow"), std::string::npos);
}

TEST(OptimizerC2ExecutionTest, UniversalFastOpsLikeTopNMembershipAndReusedOltpTierUp) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE u_items("
          "  id INTEGER PRIMARY KEY, grp INT, amt INT, score REAL, "
          "  c4 INT, c5 INT, c6 INT, c7 INT, note TEXT);"
          "CREATE TABLE u_filter(k INT);"
          "CREATE TABLE u_empty(k INT);");
  ExecSql(db, "BEGIN;");
  {
    auto prep =
        db.Prepare(Utf8View{"INSERT INTO u_items VALUES (?1, ?2, ?3, ?4, 0, 0, 0, 0, ?5);"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& ins = *prep->statement;
    for (int i = 1; i <= 200; ++i) {
      ASSERT_TRUE(ins.BindInt64(1U, i).has_value());
      ASSERT_TRUE(ins.BindInt64(2U, i % 10).has_value());
      ASSERT_TRUE(ins.BindInt64(3U, (i * 37) % 97).has_value());
      ASSERT_TRUE(
          ins.Bind(4U, SqlValue::Real(static_cast<double>((i * 23) % 53) * 0.5)).has_value());
      const std::string note = (i % 10 == 0) ? ("INV-00" + std::to_string(i))
                                             : ((i % 7 == 0) ? ("pay_99_" + std::to_string(i))
                                                             : ("item_" + std::to_string(i)));
      ASSERT_TRUE(ins.Bind(5U, SqlValue::Text(note)).has_value());
      ASSERT_EQ(*ins.Step(), WriteStep::Done);
      ASSERT_TRUE(ins.Reset().has_value());
    }
    ASSERT_TRUE(ins.Finalize().has_value());
  }
  ExecSql(db, "INSERT INTO u_filter VALUES (1), (3), (5); COMMIT;");

  // 1. Universal FastOp Like (col 8 inline read + compiled prefix/contains + bound param switch).
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM u_items WHERE note LIKE 'inv_00%';"),
            (std::vector<std::int64_t>{20}));
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM u_items WHERE note LIKE '%99%';"),
            (std::vector<std::int64_t>{28}));
  {
    auto prep = db.Prepare(Utf8View{"SELECT COUNT(*) FROM u_items WHERE note LIKE ?1;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    // Verify both distinct-length and same-length parameter rebinds (inline <=15B and retained
    // >15B) invalidate the compiled LIKE cache accurately.
    const std::string retained_pat1 = "inv_00" + std::string(14U, '%');
    const std::string retained_pat2 = "pay_99" + std::string(14U, '%');
    for (const auto& [pat, expected] :
         std::array<std::pair<std::string_view, std::int64_t>, 6>{{{"inv_00%", 20},
                                                                   {"pay_99%", 26},
                                                                   {"%99%", 28},
                                                                   {"item_1", 1},
                                                                   {retained_pat1, 20},
                                                                   {retained_pat2, 26}}}) {
      ASSERT_TRUE(st.Bind(1U, SqlValue::Text(std::string(pat))).has_value());
      ASSERT_EQ(*st.Step(), WriteStep::Row);
      EXPECT_EQ(expected, *st.row()[0].integer_value());
      ASSERT_EQ(*st.Step(), WriteStep::Done);
      ASSERT_TRUE(st.Reset().has_value());
    }
    ASSERT_TRUE(st.Finalize().has_value());
  }

  // 2. Universal FastOp CheckTopN / InsertTopN (Int64 DESC, Real ASC, multi-key ties).
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM u_items ORDER BY amt DESC, id ASC LIMIT 5;"),
            QueryIntCol(db, "SELECT id FROM u_items ORDER BY +amt DESC, +id ASC LIMIT 5;"));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM u_items ORDER BY score ASC, id DESC LIMIT 5;"),
            QueryIntCol(db, "SELECT id FROM u_items ORDER BY +score ASC, +id DESC LIMIT 5;"));

  // 3. Universal FastOp CheckRelationMembership / ProbeRelationMembership (normal, NULL, empty).
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM u_items WHERE grp IN (SELECT k FROM u_filter);"),
            (std::vector<std::int64_t>{60}));
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM u_items WHERE grp IN (SELECT k FROM u_empty);"),
            (std::vector<std::int64_t>{0}));
  ExecSql(db, "INSERT INTO u_filter VALUES (NULL);");
  EXPECT_EQ(
      QueryIntCol(db,
                  "SELECT SUM(CASE WHEN grp IN (SELECT k FROM u_filter) IS NULL THEN 1 ELSE 0 END) "
                  "FROM u_items;"),
      (std::vector<std::int64_t>{140}));

  // 4. Adaptive tier-up for reused OLTP point lookups (>16 resets -> FastOp OpenRead/Seek/Close).
  {
    auto prep = db.Prepare(Utf8View{"SELECT amt, note FROM u_items WHERE id = ?1;"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    for (int iter = 1; iter <= 40; ++iter) {
      const std::int64_t target = (iter % 20 == 0) ? 9999 : iter;
      ASSERT_TRUE(st.BindInt64(1U, target).has_value());
      const auto step = st.Step();
      ASSERT_TRUE(step.has_value());
      if (target == 9999) {
        EXPECT_EQ(*step, WriteStep::Done);
      } else {
        ASSERT_EQ(*step, WriteStep::Row);
        EXPECT_EQ((target * 37) % 97, *st.row()[0].integer_value());
        ASSERT_EQ(*st.Step(), WriteStep::Done);
      }
      ASSERT_TRUE(st.Reset().has_value());
    }
    ASSERT_TRUE(st.Finalize().has_value());
  }
}

TEST(OptimizerC2ExecutionTest, WideTableSmallBitsetAndInlineStringArenaOverflowCorrectness) {
  auto db_res = WriteSession::Open(":memory:");
  ASSERT_TRUE(db_res.has_value());
  WriteSession& db = *db_res;

  // 70 columns (> 64-bit inline SmallBitset capacity) + covering index on col 68,69.
  std::string create_sql = "CREATE TABLE wide_t(id INTEGER PRIMARY KEY";
  std::string insert_vals = "1";
  std::string cte_cols;
  for (int c = 1; c <= 70; ++c) {
    create_sql += ", col_long_name_" + std::to_string(c) + " INTEGER";
    insert_vals += ", " + std::to_string(c * 10);
    if (c <= 15) {
      if (!cte_cols.empty()) {
        cte_cols += ", ";
      }
      cte_cols += "col_long_name_" + std::to_string(c) + " AS very_long_cte_alias_column_" +
                  std::to_string(c);
    }
  }
  create_sql += "); CREATE INDEX idx_wide_tail ON wide_t(col_long_name_68, col_long_name_69);";
  ExecSql(db, create_sql);
  ExecSql(db, "INSERT INTO wide_t VALUES (" + insert_vals + ");");

  // 1. Wide table covering index (> 64 columns -> SmallBitset overflow path).
  EXPECT_EQ(QueryIntCol(db, "SELECT col_long_name_69 FROM wide_t WHERE col_long_name_68 = 680;"),
            (std::vector<std::int64_t>{690}));

  // 2. Wide WHERE (> 64 conjuncts -> SmallBitset overflow path on selected_terms).
  std::string wide_where = "SELECT id FROM wide_t WHERE ";
  for (int c = 1; c <= 68; ++c) {
    if (c > 1) {
      wide_where += " AND ";
    }
    wide_where += "col_long_name_" + std::to_string(c) + " = " + std::to_string(c * 10);
  }
  EXPECT_EQ(QueryIntCol(db, wide_where + ";"), (std::vector<std::int64_t>{1}));

  // 3. CTE with > 256 bytes of column/alias metadata (-> InlineStringArena overflow path).
  const std::string wide_cte = "WITH wide_sub AS (SELECT " + cte_cols +
                               " FROM wide_t) SELECT very_long_cte_alias_column_1 + "
                               "very_long_cte_alias_column_15 FROM wide_sub;";
  EXPECT_EQ(QueryIntCol(db, wide_cte), (std::vector<std::int64_t>{160}));

  // 4. Custom UDF registration keeps core builtins and custom UDF O(1) and accurate.
  ASSERT_TRUE(db.RegisterScalarFunction(
                    "phase9_triple", FunctionArity::Exact(1U), FunctionDeterminism::Deterministic,
                    [](const ScalarFunctionContext&, std::span<const SqlValue> args,
                       void*) -> Result<SqlValue> {
                      return SqlValue::Integer(*args[0].integer_value() * 3);
                    },
                    nullptr)
                  .has_value());
  EXPECT_EQ(
      QueryIntCol(db, "SELECT phase9_triple(col_long_name_1) + ABS(-5) FROM wide_t WHERE id = 1;"),
      (std::vector<std::int64_t>{35}));
}

TEST(OptimizerC2ExecutionTest, Phase29CompilePipelineAndVmAggregateFastPaths) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE p29_t(id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c TEXT, flag INTEGER);"
          "CREATE INDEX idx_p29_a_b ON p29_t(a, b);"
          "CREATE INDEX idx_p29_c ON p29_t(c);"
          "CREATE INDEX idx_p29_pk_sec ON p29_t(id, a);"
          "CREATE INDEX idx_p29_expr ON p29_t(a + b);"
          "CREATE INDEX idx_p29_part ON p29_t(b) WHERE flag = 1;"
          "INSERT INTO p29_t VALUES"
          "  (1, 10, 5, 'alpha', 1),"
          "  (2, 10, 8, 'Beta',  1),"
          "  (3, 20, 3, 'gamma', 0),"
          "  (4, 20, 9, 'delta', 1);");

  const auto explain_contains = [&](std::string_view sql, std::string_view needle) -> bool {
    auto eqp = db.Prepare(Utf8View{std::string{"EXPLAIN QUERY PLAN "} + std::string{sql}});
    EXPECT_TRUE(eqp.has_value() && eqp->statement.has_value()) << sql;
    if (!eqp.has_value() || !eqp->statement.has_value()) {
      return false;
    }
    bool found = false;
    while (true) {
      auto st = eqp->statement->Step();
      EXPECT_TRUE(st.has_value()) << sql;
      if (!st.has_value() || *st != WriteStep::Row) {
        break;
      }
      if (const auto txt = eqp->statement->row()[3].text_value();
          txt.has_value() && txt->bytes().find(needle) != std::string_view::npos) {
        found = true;
      }
    }
    EXPECT_TRUE(eqp->statement->Finalize().has_value());
    return found;
  };

  // 1. Optimizer bitmask pruning preserves covering scans, rowid_alias secondary indexes,
  //    expression indexes, partial indexes, ORDER BY, GROUP BY, and MIN/MAX.
  EXPECT_TRUE(explain_contains("SELECT c FROM p29_t;", "COVERING INDEX idx_p29_c"));
  EXPECT_TRUE(explain_contains("SELECT id FROM p29_t WHERE a + b = 15;", "idx_p29_expr"));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM p29_t WHERE a + b = 15;"),
            (std::vector<std::int64_t>{1}));
  EXPECT_TRUE(explain_contains("SELECT id FROM p29_t WHERE flag = 1 AND b = 9;", "idx_p29_part"));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM p29_t WHERE flag = 1 AND b = 9;"),
            (std::vector<std::int64_t>{4}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM p29_t INDEXED BY idx_p29_pk_sec WHERE id = 2;"),
            (std::vector<std::int64_t>{2}));
  EXPECT_EQ(QueryIntCol(db, "SELECT MIN(b) FROM p29_t WHERE a = 10;"),
            (std::vector<std::int64_t>{5}));
  EXPECT_EQ(QueryIntCol(db, "SELECT MAX(b) FROM p29_t WHERE a = 20;"),
            (std::vector<std::int64_t>{9}));
  EXPECT_EQ(QueryIntCol(db, "SELECT a FROM p29_t GROUP BY a ORDER BY a DESC;"),
            (std::vector<std::int64_t>{20, 10}));

  // 2. Wide 5-table join (exercises width > 6 solver tier) + JOIN USING + outer ON scope checks.
  ExecSql(db,
          "CREATE TABLE j1(k INTEGER PRIMARY KEY, v1 INTEGER);"
          "CREATE TABLE j2(k INTEGER PRIMARY KEY, v2 INTEGER);"
          "CREATE TABLE j3(k INTEGER PRIMARY KEY, v3 INTEGER);"
          "CREATE TABLE j4(k INTEGER PRIMARY KEY, v4 INTEGER);"
          "CREATE TABLE j5(k INTEGER PRIMARY KEY, v5 INTEGER);"
          "INSERT INTO j1 VALUES(1,10); INSERT INTO j2 VALUES(1,20); INSERT INTO j3 VALUES(1,30);"
          "INSERT INTO j4 VALUES(1,40); INSERT INTO j5 VALUES(1,50);");
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT j1.v1 + j2.v2 + j3.v3 + j4.v4 + j5.v5 "
                        "FROM j1 JOIN j2 ON j2.k = j1.k JOIN j3 ON j3.k = j2.k "
                        "JOIN j4 ON j4.k = j3.k JOIN j5 ON j5.k = j4.k;"),
            (std::vector<std::int64_t>{150}));
  EXPECT_EQ(QueryIntCol(db, "SELECT v1 + v2 FROM j1 JOIN j2 USING(k);"),
            (std::vector<std::int64_t>{30}));
  // Forward reference in LEFT JOIN ON must still be rejected by CheckNativeOnScope.
  {
    auto bad_on = db.Prepare(
        Utf8View{"SELECT j1.k FROM j1 LEFT JOIN j2 ON j2.k = j3.k JOIN j3 ON j3.k = j1.k;"});
    EXPECT_FALSE(bad_on.has_value());
  }

  // 3. Binder narrowed NeedsConstructionNormalization, LIKELY/COLLATE, EXISTS, & CTE rewrite.
  EXPECT_EQ(QueryIntCol(db, "SELECT COALESCE(NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,77);"),
            (std::vector<std::int64_t>{77}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM p29_t WHERE UNLIKELY(c COLLATE NOCASE = 'beta');"),
            (std::vector<std::int64_t>{2}));
  {
    auto bad_exists = db.Prepare(Utf8View{"SELECT EXISTS(SELECT no_such_col FROM p29_t);"});
    EXPECT_FALSE(bad_exists.has_value());
  }
  // CTE flattening substituting UPPER()/COLLATE into comparison & HAVING COUNT(*) > 0.
  EXPECT_EQ(QueryIntCol(db,
                        "WITH sub AS (SELECT a, UPPER(c) AS uc, b FROM p29_t WHERE a = 10) "
                        "SELECT SUM(b) FROM sub WHERE uc = 'BETA' GROUP BY a HAVING COUNT(*) > 0;"),
            (std::vector<std::int64_t>{8}));

  // Lowered FunctionArg limit (< 8) must still reject functions with <= 8 arguments.
  {
    const int prev_limit = db.Limit(WriteSession::LimitId::FunctionArg, 1);
    const auto too_many = db.Prepare(Utf8View{"SELECT COALESCE(1, 2);"});
    EXPECT_FALSE(too_many.has_value());
    const auto agg_too_many = db.Prepare(Utf8View{"SELECT group_concat(c, ',') FROM p29_t;"});
    EXPECT_FALSE(agg_too_many.has_value());
    auto one_ok = db.Prepare(Utf8View{"SELECT ABS(-3);"});
    ASSERT_TRUE(one_ok.has_value() && one_ok->statement.has_value());
    EXPECT_TRUE(one_ok->statement.value().Finalize().has_value());
    auto agg_one_ok = db.Prepare(Utf8View{"SELECT SUM(b) FROM p29_t;"});
    ASSERT_TRUE(agg_one_ok.has_value() && agg_one_ok->statement.has_value());
    EXPECT_TRUE(agg_one_ok->statement.value().Finalize().has_value());
    (void)db.Limit(WriteSession::LimitId::FunctionArg, 0);
    const auto zero_fail = db.Prepare(Utf8View{"SELECT ABS(-3);"});
    EXPECT_FALSE(zero_fail.has_value());
    const auto agg_zero_fail = db.Prepare(Utf8View{"SELECT SUM(b) FROM p29_t;"});
    EXPECT_FALSE(agg_zero_fail.has_value());
    auto agg_zero_ok = db.Prepare(Utf8View{"SELECT COUNT(*) FROM p29_t;"});
    ASSERT_TRUE(agg_zero_ok.has_value() && agg_zero_ok->statement.has_value());
    EXPECT_TRUE(agg_zero_ok->statement.value().Finalize().has_value());
    (void)db.Limit(WriteSession::LimitId::FunctionArg, prev_limit);
  }

  // 4. VM cold-rebind transitions + inline StepFast aggregate lifecycle (Open/Step/Finalize/Reset/
  //    Close) including SUM integer overflow fallback and tiny Length limit fallback.
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM p29_t ORDER BY b DESC;"),
            (std::vector<std::int64_t>{4, 2, 1, 3}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM p29_t ORDER BY b DESC LIMIT 2;"),
            (std::vector<std::int64_t>{4, 2}));
  EXPECT_EQ(QueryIntCol(db, "SELECT ROW_NUMBER() OVER (ORDER BY id) FROM p29_t LIMIT 2;"),
            (std::vector<std::int64_t>{1, 2}));
  EXPECT_EQ(QueryIntCol(db, "SELECT id FROM p29_t WHERE id IN (SELECT k FROM j1);"),
            (std::vector<std::int64_t>{1}));
  // Plain SELECT after cold-descriptor statements (tests has_cold_rebind_state_ clearing).
  EXPECT_EQ(QueryIntCol(db, "SELECT a FROM p29_t WHERE id = 1;"), (std::vector<std::int64_t>{10}));
  // 1-shot grouped & global aggregates (StepFast inline aggregate control).
  EXPECT_EQ(
      QueryIntCol(db, "SELECT SUM(b) FROM p29_t WHERE a = 10 GROUP BY a HAVING COUNT(*) > 0;"),
      (std::vector<std::int64_t>{13}));
  EXPECT_EQ(QueryIntCol(db, "SELECT COUNT(*) FROM p29_t;"), (std::vector<std::int64_t>{4}));
  // SUM integer overflow must still raise an error via FinalizeAggregate fallback.
  ExecSql(db,
          "CREATE TABLE p29_ov(v INTEGER);"
          "INSERT INTO p29_ov VALUES(9223372036854775807), (1);");
  {
    auto ov = db.Prepare(Utf8View{"SELECT SUM(v) FROM p29_ov;"});
    ASSERT_TRUE(ov.has_value() && ov->statement.has_value());
    auto step = ov->statement->Step();
    EXPECT_FALSE(step.has_value());
    (void)ov->statement->Finalize();
  }
  // Tiny Length limit (< 8) must still enforce FinalizeAggregate fallback cleanly.
  {
    const int prev_len = db.Limit(WriteSession::LimitId::Length, 4);
    auto tiny = db.Prepare(Utf8View{"SELECT COUNT(*) FROM p29_t;"});
    ASSERT_TRUE(tiny.has_value() && tiny->statement.has_value());
    auto step = tiny->statement->Step();
    ASSERT_TRUE(step.has_value());
    EXPECT_EQ(*step, WriteStep::Row);
    EXPECT_EQ(tiny->statement->row()[0].integer_value(), 4);
    EXPECT_TRUE(tiny->statement->Finalize().has_value());
    (void)db.Limit(WriteSession::LimitId::Length, prev_len);
  }

  // 5. P0 regression: boundary-depth (999) pure-arithmetic expression (no IN/AND/IS/COLLATE)
  //    inside FILTER, aggregate ORDER BY, and window OVER must keep native SQLite height semantics.
  {
    std::string d999 = "1";
    d999.reserve(4100U);
    for (int i = 0; i < 998; ++i) {
      d999 += "+1";
    }
    EXPECT_EQ(QueryIntCol(db, "SELECT sum(1) FILTER (WHERE " + d999 + ");"),
              (std::vector<std::int64_t>{1}));
    EXPECT_EQ(QueryIntCol(db, "SELECT sum(1 ORDER BY " + d999 + ");"),
              (std::vector<std::int64_t>{1}));
    EXPECT_EQ(QueryIntCol(db, "SELECT sum(1) OVER (ORDER BY " + d999 + ");"),
              (std::vector<std::int64_t>{1}));
  }

  // 6. P0 regression: single-table unique expression index must still hit TryShortcut even on
  //    tiny analyzed tables where neither comparison operand is a direct column.
  ExecSql(db,
          "CREATE TABLE p29_uexpr(a INTEGER, b INTEGER, c INTEGER);"
          "CREATE UNIQUE INDEX idx_p29_uexpr ON p29_uexpr(a + b);"
          "INSERT INTO p29_uexpr VALUES (10, 5, 100), (20, 7, 200);"
          "ANALYZE;");
  EXPECT_TRUE(explain_contains("SELECT c FROM p29_uexpr WHERE a + b = 15;", "idx_p29_uexpr"));
  EXPECT_EQ(QueryIntCol(db, "SELECT c FROM p29_uexpr WHERE a + b = 15;"),
            (std::vector<std::int64_t>{100}));
}
}  // namespace
}  // namespace modern_sqlite
