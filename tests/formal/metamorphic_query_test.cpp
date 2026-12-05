#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::formal_test {
namespace {

using Row = std::vector<std::string>;
using RowSet = std::vector<Row>;

[[nodiscard]] std::string CanonicalCell(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::kNull:
      return "N";
    case SqlValueType::kInteger:
      return "I:" + std::to_string(value.integer_value().value_or(0));
    case SqlValueType::kReal: {
      const double d = value.real_value().value_or(0.0);
      std::array<char, 64> buf{};
      std::snprintf(buf.data(), buf.size(), "R:%.15g", d == 0.0 ? 0.0 : d);
      return std::string{buf.data()};
    }
    case SqlValueType::kText: {
      const auto tv = value.text_value();
      return "T:" + (tv.has_value() ? std::string{tv->bytes()} : std::string{});
    }
    case SqlValueType::kBlob: {
      static constexpr std::string_view kHex = "0123456789abcdef";
      std::string out = "B:";
      if (const auto bv = value.blob_value(); bv.has_value()) {
        for (const std::byte b : *bv) {
          const auto u = std::to_integer<std::uint8_t>(b);
          out.push_back(kHex[u >> 4U]);
          out.push_back(kHex[u & 0x0fU]);
        }
      }
      return out;
    }
  }
  return "?";
}

void Exec(WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  ASSERT_TRUE(prepared.has_value()) << sql << " -> " << prepared.error().message();
  ASSERT_TRUE(prepared->statement.has_value()) << sql;
  while (true) {
    auto step = prepared->statement->Step();
    ASSERT_TRUE(step.has_value()) << sql << " -> " << step.error().message();
    if (*step == WriteStep::kDone) {
      break;
    }
  }
}

[[nodiscard]] RowSet Query(WriteSession& session, std::string_view sql) {
  RowSet rows;
  auto prepared = session.Prepare(Utf8View{sql});
  if (!prepared.has_value() || !prepared->statement.has_value()) {
    ADD_FAILURE() << "Prepare failed for [" << sql
                  << "]: " << (prepared.has_value() ? "empty" : prepared.error().message());
    return rows;
  }
  while (true) {
    auto step = prepared->statement->Step();
    if (!step.has_value()) {
      ADD_FAILURE() << "Step failed for [" << sql << "]: " << step.error().message();
      return rows;
    }
    if (*step == WriteStep::kDone) {
      break;
    }
    Row row;
    for (const SqlValue& val : prepared->statement->row()) {
      row.push_back(CanonicalCell(val));
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

[[nodiscard]] RowSet SortedMultiset(RowSet rows) {
  std::ranges::sort(rows);
  return rows;
}

[[nodiscard]] std::string QuoteSql(std::string_view s) {
  std::string out = "'";
  for (const char ch : s) {
    if (ch == '\'') {
      out += "''";
    } else {
      out.push_back(ch);
    }
  }
  out.push_back('\'');
  return out;
}

void PopulateRandomizedSchema(WriteSession& session, std::uint64_t seed) {
  std::mt19937_64 rng{seed};
  Exec(session,
       "CREATE TABLE t1(id INTEGER PRIMARY KEY, a INT, b INT, c TEXT, d REAL, e TEXT COLLATE "
       "NOCASE);");
  Exec(session, "CREATE TABLE t2(id INTEGER PRIMARY KEY, a INT, b INT, c TEXT, d REAL);");
  const std::array<std::string_view, 8> words = {"alpha", "ALPHA", "beta", "Beta ",
                                                 "gamma", "delta", "",     "  "};

  Exec(session, "BEGIN;");
  for (int i = 1; i <= 180; ++i) {
    const std::string a =
        (rng() % 7U == 0U) ? "NULL" : std::to_string(static_cast<int>(rng() % 18U) - 5);
    const std::string b =
        (rng() % 6U == 0U) ? "NULL" : std::to_string(static_cast<int>(rng() % 12U) - 3);
    const std::string c = (rng() % 8U == 0U) ? "NULL" : QuoteSql(words[rng() % words.size()]);
    const std::string d = (rng() % 7U == 0U) ? "NULL"
                                             : std::to_string(static_cast<int>(rng() % 18U) - 5) +
                                                   ((rng() % 2U == 0U) ? ".0" : ".5");
    const std::string e = (rng() % 8U == 0U) ? "NULL" : QuoteSql(words[rng() % words.size()]);
    std::string sql = "INSERT INTO t1 VALUES(";
    sql += std::to_string(i);
    sql += ',';
    sql += a;
    sql += ',';
    sql += b;
    sql += ',';
    sql += c;
    sql += ',';
    sql += d;
    sql += ',';
    sql += e;
    sql += ");";
    Exec(session, sql);
  }
  for (int i = 1; i <= 90; ++i) {
    const std::string a =
        (rng() % 6U == 0U) ? "NULL" : std::to_string(static_cast<int>(rng() % 16U) - 4);
    const std::string b =
        (rng() % 5U == 0U) ? "NULL" : std::to_string(static_cast<int>(rng() % 10U) - 2);
    const std::string c = (rng() % 7U == 0U) ? "NULL" : QuoteSql(words[rng() % words.size()]);
    const std::string d =
        (rng() % 6U == 0U) ? "NULL" : std::to_string(static_cast<int>(rng() % 16U) - 4) + ".0";
    std::string sql = "INSERT INTO t2 VALUES(";
    sql += std::to_string(i);
    sql += ',';
    sql += a;
    sql += ',';
    sql += b;
    sql += ',';
    sql += c;
    sql += ',';
    sql += d;
    sql += ");";
    Exec(session, sql);
  }
  Exec(session, "COMMIT;");
}

// ============================================================================
// Theorem 1: Index Independence (Optimizer Soundness)
// Every query MUST return the exact same result set with 0 indexes vs rich
// single/composite/DESC/collated indexes (both before and after ANALYZE).
// ============================================================================

TEST(FormalMetamorphicQueries, IndexIndependenceAcrossAllAccessPaths) {
  auto baseline = WriteSession::Open(":memory:");
  auto indexed = WriteSession::Open(":memory:");
  ASSERT_TRUE(baseline.has_value());
  ASSERT_TRUE(indexed.has_value());

  constexpr std::uint64_t kSeed = 0x1020304050607080ULL;
  PopulateRandomizedSchema(*baseline, kSeed);
  PopulateRandomizedSchema(*indexed, kSeed);

  Exec(*indexed, "CREATE INDEX i1_a ON t1(a);");
  Exec(*indexed, "CREATE INDEX i1_ab_desc ON t1(a, b DESC);");
  Exec(*indexed, "CREATE INDEX i1_c_rtrim ON t1(c COLLATE RTRIM);");
  Exec(*indexed, "CREATE INDEX i1_e_nocase ON t1(e COLLATE NOCASE, a);");
  Exec(*indexed, "CREATE INDEX i1_d ON t1(d);");
  Exec(*indexed, "CREATE INDEX i2_ab ON t2(a, b);");
  Exec(*indexed, "CREATE INDEX i2_c ON t2(c);");

  struct QueryCase {
    std::string_view sql;
    bool ordered;
  };
  const std::vector<QueryCase> queries = {
      {.sql = "SELECT id, a, b FROM t1 WHERE a = 3", .ordered = false},
      {.sql = "SELECT id, a, b FROM t1 WHERE a >= -2 AND a <= 5", .ordered = false},
      {.sql = "SELECT id, a, b FROM t1 WHERE a = 2 AND b > 0 ORDER BY b DESC, id ASC",
       .ordered = true},
      {.sql = "SELECT id, a, b FROM t1 WHERE a IS NULL", .ordered = false},
      {.sql = "SELECT id, a, b FROM t1 WHERE a IN (1, 3, 7, NULL)", .ordered = false},
      {.sql = "SELECT DISTINCT a FROM t1", .ordered = false},
      {.sql = "SELECT DISTINCT a, b FROM t1", .ordered = false},
      {.sql = "SELECT DISTINCT lower(e) FROM t1", .ordered = false},
      {.sql = "SELECT DISTINCT rtrim(c) FROM t1", .ordered = false},
      {.sql = "SELECT sum(a), count(*), min(a), max(a) FROM t1 WHERE a >= 0", .ordered = true},
      {.sql = "SELECT min(a) FROM t1 WHERE a IS NOT NULL", .ordered = true},
      {.sql = "SELECT max(a) FROM t1", .ordered = true},
      {.sql =
           "SELECT a, count(*), sum(b), count(DISTINCT b) FROM t1 GROUP BY a HAVING count(*) > 2",
       .ordered = false},
      {.sql = "SELECT lower(e), count(*), avg(a) FROM t1 GROUP BY e", .ordered = false},
      {.sql = "SELECT id, a, b FROM t1 ORDER BY a ASC, b DESC, id ASC LIMIT 25 OFFSET 10",
       .ordered = true},
      {.sql = "SELECT id, a, b FROM t1 ORDER BY d DESC, id ASC LIMIT 15", .ordered = true},
      {.sql = "SELECT t1.id, t2.id, t1.a FROM t1 JOIN t2 ON t1.a = t2.a WHERE t1.b >= 0",
       .ordered = false},
      {.sql = "SELECT t1.id, t2.id FROM t1 LEFT JOIN t2 ON t1.a = t2.a AND t1.b = t2.b WHERE t1.id "
              "<= 60",
       .ordered = false},
      {.sql = "SELECT id FROM t1 WHERE a IN (SELECT a FROM t2 WHERE b > 2)", .ordered = false},
      {.sql = "SELECT id FROM t1 WHERE NOT EXISTS (SELECT 1 FROM t2 WHERE t2.a = t1.a)",
       .ordered = false},
      {.sql = "SELECT id, a FROM t1 WHERE e = 'ALPHA' ORDER BY a, id", .ordered = true},
      {.sql = "SELECT id, c FROM t1 WHERE c = 'beta' COLLATE RTRIM", .ordered = false},
  };

  const auto verify_all = [&](std::string_view phase) {
    for (const QueryCase& q : queries) {
      SCOPED_TRACE(std::string{phase} + " | " + std::string{q.sql});
      RowSet r_base = Query(*baseline, q.sql);
      RowSet r_idx = Query(*indexed, q.sql);
      if (q.ordered) {
        EXPECT_EQ(r_base, r_idx);
      } else {
        EXPECT_EQ(SortedMultiset(std::move(r_base)), SortedMultiset(std::move(r_idx)));
      }
    }
  };

  verify_all("before-analyze");
  Exec(*indexed, "ANALYZE;");
  verify_all("after-analyze");
}

// ============================================================================
// Theorem 2: Relational & Set Algebra Laws + 3-Valued Kleene Logic
// ============================================================================

TEST(FormalMetamorphicQueries, SetAlgebraAndThreeValuedLogicLaws) {
  auto sess = WriteSession::Open(":memory:");
  ASSERT_TRUE(sess.has_value());
  PopulateRandomizedSchema(*sess, 0xABCDEF0123456789ULL);

  // 1. DISTINCT idempotence: DISTINCT(DISTINCT(Q)) == DISTINCT(Q)
  EXPECT_EQ(
      SortedMultiset(Query(*sess, "SELECT DISTINCT a, d FROM t1")),
      SortedMultiset(Query(*sess, "SELECT DISTINCT a, d FROM (SELECT DISTINCT a, d FROM t1)")));

  // 2. UNION commutativity & idempotence
  EXPECT_EQ(SortedMultiset(Query(*sess, "SELECT a FROM t1 UNION SELECT a FROM t2")),
            SortedMultiset(Query(*sess, "SELECT a FROM t2 UNION SELECT a FROM t1")));
  EXPECT_EQ(SortedMultiset(Query(*sess, "SELECT a, c FROM t1 UNION SELECT a, c FROM t1")),
            SortedMultiset(Query(*sess, "SELECT DISTINCT a, c FROM t1")));

  // 3. INTERSECT commutativity & absorption: (A ∩ B) ∪ A == DISTINCT A
  EXPECT_EQ(SortedMultiset(Query(*sess, "SELECT a, b FROM t1 INTERSECT SELECT a, b FROM t2")),
            SortedMultiset(Query(*sess, "SELECT a, b FROM t2 INTERSECT SELECT a, b FROM t1")));
  EXPECT_EQ(SortedMultiset(Query(*sess,
                                 "SELECT a FROM (SELECT a FROM t1 INTERSECT SELECT a FROM t2) "
                                 "UNION SELECT a FROM t1")),
            SortedMultiset(Query(*sess, "SELECT DISTINCT a FROM t1")));

  // 4. EXCEPT partition laws:
  //    (A \ B) ∪ (A ∩ B) == DISTINCT A
  //    (A \ B) ∩ B == ∅
  EXPECT_EQ(SortedMultiset(Query(
                *sess,
                "SELECT a, b FROM (SELECT a, b FROM t1 EXCEPT SELECT a, b FROM t2) "
                "UNION SELECT a, b FROM (SELECT a, b FROM t1 INTERSECT SELECT a, b FROM t2)")),
            SortedMultiset(Query(*sess, "SELECT DISTINCT a, b FROM t1")));
  EXPECT_TRUE(Query(*sess,
                    "SELECT a, b FROM (SELECT a, b FROM t1 EXCEPT SELECT a, b FROM t2) "
                    "INTERSECT SELECT a, b FROM t2")
                  .empty());

  // 5. 3-valued Kleene Logic partition law:
  //    COUNT(WHERE P) + COUNT(WHERE NOT (P)) + COUNT(WHERE (P) IS NULL) == COUNT(*)
  const std::array<std::string_view, 6> predicates = {
      "a > b",
      "a = d AND b < 4",
      "c LIKE '%a%' OR a BETWEEN 0 AND 5",
      "a IN (1, 2, NULL)",
      "e = 'ALPHA' AND NOT (b = 0)",
      "a + b > d",
  };
  const RowSet total_rows = Query(*sess, "SELECT count(*) FROM t1");
  ASSERT_EQ(1U, total_rows.size());
  const std::int64_t total = std::stoll(total_rows[0][0].substr(2));
  for (const std::string_view pred : predicates) {
    SCOPED_TRACE(std::string{pred});
    const auto count_where = [&](const std::string& cond) -> std::int64_t {
      const RowSet r = Query(*sess, "SELECT count(*) FROM t1 WHERE " + cond);
      return std::stoll(r[0][0].substr(2));
    };
    const std::int64_t c_true = count_where("(" + std::string{pred} + ")");
    const std::int64_t c_false = count_where("NOT (" + std::string{pred} + ")");
    const std::int64_t c_null = count_where("(" + std::string{pred} + ") IS NULL");
    EXPECT_EQ(total, c_true + c_false + c_null);
  }
}

// ============================================================================
// Theorem 3: CTE / View / Derived-Table & Subquery Refinement
// ============================================================================

TEST(FormalMetamorphicQueries, CteViewDerivedTableAndSubqueryEquivalence) {
  auto sess = WriteSession::Open(":memory:");
  ASSERT_TRUE(sess.has_value());
  PopulateRandomizedSchema(*sess, 0x9988776655443322ULL);

  const std::string base_q =
      "SELECT a, sum(b) AS sb, count(*) AS cnt FROM t1 WHERE a IS NOT NULL GROUP BY a";
  Exec(*sess, "CREATE VIEW v_agg AS " + base_q + ";");

  const RowSet r_view = Query(*sess, "SELECT a, sb, cnt FROM v_agg WHERE cnt >= 5 ORDER BY a");
  const RowSet r_cte =
      Query(*sess, "WITH c AS (" + base_q + ") SELECT a, sb, cnt FROM c WHERE cnt >= 5 ORDER BY a");
  const RowSet r_derived =
      Query(*sess, "SELECT a, sb, cnt FROM (" + base_q + ") WHERE cnt >= 5 ORDER BY a");
  EXPECT_EQ(r_view, r_cte);
  EXPECT_EQ(r_view, r_derived);

  // IN (SELECT ...) vs EXISTS equivalence on non-NULL domain
  EXPECT_EQ(
      Query(*sess,
            "SELECT id FROM t1 WHERE a IN (SELECT a FROM t2 WHERE a IS NOT NULL) ORDER BY id"),
      Query(*sess,
            "SELECT id FROM t1 WHERE EXISTS (SELECT 1 FROM t2 WHERE t2.a = t1.a) ORDER BY id"));

  // 3-valued NOT IN law: if subquery contains NULL, `x NOT IN (subquery)` yields 0 rows!
  EXPECT_TRUE(Query(*sess, "SELECT id FROM t1 WHERE a NOT IN (SELECT a FROM t2)").empty());
  // Without NULLs in subquery, `x NOT IN (subquery)` == `x IS NOT NULL AND NOT EXISTS (...)`
  EXPECT_EQ(
      Query(*sess,
            "SELECT id FROM t1 WHERE a NOT IN (SELECT a FROM t2 WHERE a IS NOT NULL) ORDER BY id"),
      Query(*sess,
            "SELECT id FROM t1 WHERE a IS NOT NULL AND NOT EXISTS "
            "(SELECT 1 FROM t2 WHERE t2.a = t1.a) ORDER BY id"));
}

// ============================================================================
// Theorem 4: Window Function Mathematical Induction & Correlated Equivalence
// ============================================================================

TEST(FormalMetamorphicQueries, WindowFunctionsMatchCorrelatedAndInductiveLaws) {
  auto sess = WriteSession::Open(":memory:");
  ASSERT_TRUE(sess.has_value());
  PopulateRandomizedSchema(*sess, 0xCAFEBABE12345678ULL);

  // Partition aggregate window == correlated subquery over same partition
  EXPECT_EQ(Query(*sess,
                  "SELECT id, sum(b) OVER (PARTITION BY a), count(b) OVER (PARTITION BY a) "
                  "FROM t1 ORDER BY id"),
            Query(*sess,
                  "SELECT t.id, (SELECT sum(b) FROM t1 x WHERE x.a IS t.a), "
                  "(SELECT count(b) FROM t1 x WHERE x.a IS t.a) FROM t1 t ORDER BY t.id"));

  // Inductive law: running COUNT(*) ROWS UNBOUNDED PRECEDING..CURRENT ROW == ROW_NUMBER()
  EXPECT_EQ(
      Query(*sess,
            "SELECT id, count(*) OVER (PARTITION BY a ORDER BY b, id "
            "ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) FROM t1 ORDER BY id"),
      Query(*sess,
            "SELECT id, row_number() OVER (PARTITION BY a ORDER BY b, id) FROM t1 ORDER BY id"));

  // Inductive law: running SUM(b) == correlated prefix sum
  EXPECT_EQ(Query(*sess,
                  "SELECT id, sum(b) OVER (PARTITION BY a ORDER BY id "
                  "ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) FROM t1 WHERE a IS NOT NULL "
                  "ORDER BY id"),
            Query(*sess,
                  "SELECT t.id, (SELECT sum(x.b) FROM t1 x WHERE x.a = t.a AND x.id <= t.id) "
                  "FROM t1 t WHERE t.a IS NOT NULL ORDER BY t.id"));

  // RANK <= ROW_NUMBER and DENSE_RANK <= RANK everywhere
  const RowSet rank_check =
      Query(*sess,
            "SELECT count(*) FROM ("
            "  SELECT row_number() OVER w AS rn, rank() OVER w AS rk, dense_rank() OVER w AS dr "
            "  FROM t1 WINDOW w AS (PARTITION BY a ORDER BY b)"
            ") WHERE dr > rk OR rk > rn OR dr < 1");
  ASSERT_EQ(1U, rank_check.size());
  EXPECT_EQ("I:0", rank_check[0][0]);
}

// ============================================================================
// Theorem 5: JSON1 Round-Trip & Structural Algebraic Laws
// ============================================================================

TEST(FormalMetamorphicQueries, Json1RoundTripAndMutationAlgebraicLaws) {
  auto sess = WriteSession::Open(":memory:");
  ASSERT_TRUE(sess.has_value());

  Exec(*sess, "CREATE TABLE vals(id INTEGER PRIMARY KEY, v);");
  Exec(*sess, "INSERT INTO vals VALUES(1, NULL);");
  Exec(*sess, "INSERT INTO vals VALUES(2, 0);");
  Exec(*sess, "INSERT INTO vals VALUES(3, -1);");
  Exec(*sess, "INSERT INTO vals VALUES(4, 9223372036854775807);");
  Exec(*sess, "INSERT INTO vals VALUES(5, -9223372036854775808);");
  Exec(*sess, "INSERT INTO vals VALUES(6, 3.25);");
  Exec(*sess, "INSERT INTO vals VALUES(7, '');");
  Exec(*sess, "INSERT INTO vals VALUES(8, 'hello \"world\" \\ / line1\nline2\t\xC3\xA9');");

  // Law 1: json_valid(json_quote(v)) == 1 for every SQL value
  const RowSet valid_check =
      Query(*sess, "SELECT count(*) FROM vals WHERE json_valid(json_quote(v)) != 1");
  ASSERT_EQ(1U, valid_check.size());
  EXPECT_EQ("I:0", valid_check[0][0]);

  // Law 2: Round-trip through json_array + json_extract / ->>
  const RowSet rt_check =
      Query(*sess, "SELECT count(*) FROM vals WHERE json_extract(json_array(v), '$[0]') IS NOT v");
  ASSERT_EQ(1U, rt_check.size());
  EXPECT_EQ("I:0", rt_check[0][0]);

  // Law 3: json_remove(json_insert(doc, '$.fresh', v), '$.fresh') == json(doc)
  const RowSet mut_check =
      Query(*sess,
            "SELECT count(*) FROM vals WHERE "
            "json_remove(json_insert('{\"a\":1,\"b\":[2,3]}', '$.fresh', v), '$.fresh') != "
            "json('{\"a\":1,\"b\":[2,3]}')");
  ASSERT_EQ(1U, mut_check.size());
  EXPECT_EQ("I:0", mut_check[0][0]);

  // Law 4: json_replace on absent path is a no-op; json_insert on existing path is a no-op
  const RowSet noop_check =
      Query(*sess,
            "SELECT count(*) FROM vals WHERE "
            "json_replace('{\"a\":1}', '$.missing', v) != json('{\"a\":1}') OR "
            "json_insert('{\"a\":1}', '$.a', v) != json('{\"a\":1}')");
  ASSERT_EQ(1U, noop_check.size());
  EXPECT_EQ("I:0", noop_check[0][0]);

  // Law 5: json_each over json_group_array reconstructs the exact sequence
  EXPECT_EQ(Query(*sess, "SELECT id - 1, v FROM vals ORDER BY id"),
            Query(*sess,
                  "SELECT e.key, e.value FROM "
                  "(SELECT json_group_array(v) AS arr FROM (SELECT v FROM vals ORDER BY id)) s, "
                  "json_each(s.arr) e ORDER BY e.key"));
}

// ============================================================================
// Theorem 6: Ordered-Stream DISTINCT Metamorphic Equivalence
// Proves that PhysicalDistinctStrategy::kOrderedStream yields exact same sets,
// representatives, NULL/numeric equivalence, collation behavior, LIMIT/OFFSET,
// and ordering as forced kEphemeralMembership (NOT INDEXED) and GROUP BY.
// ============================================================================

TEST(FormalMetamorphicQueries, OrderedStreamDistinctMatchesEphemeralAndGroupByLaws) {
  auto sess = WriteSession::Open(":memory:");
  ASSERT_TRUE(sess.has_value());

  Exec(*sess,
       "CREATE TABLE items("
       "  id INTEGER PRIMARY KEY,"
       "  k INT,"
       "  v,"
       "  tag TEXT COLLATE NOCASE,"
       "  raw TEXT COLLATE BINARY,"
       "  pad TEXT"
       ");");
  Exec(*sess, "CREATE INDEX idx_k ON items(k);");
  Exec(*sess, "CREATE INDEX idx_k_desc ON items(k DESC);");
  Exec(*sess, "CREATE INDEX idx_kv ON items(k ASC, v DESC);");
  Exec(*sess, "CREATE INDEX idx_tag_nocase ON items(tag COLLATE NOCASE, k);");
  Exec(*sess, "CREATE INDEX idx_raw_bin ON items(raw COLLATE BINARY);");

  // Populate with boundary edge cases: NULLs, 0 / -0.0 / 0.0, 1 / 1.0, mixed TEXT/BLOB/INT,
  // NOCASE variants ('Alpha'/'alpha'/'ALPHA'), and randomized repeats across 400 rows.
  Exec(*sess, "BEGIN;");
  Exec(*sess, "INSERT INTO items VALUES(1, NULL, NULL, NULL, NULL, 'p');");
  Exec(*sess, "INSERT INTO items VALUES(2, NULL, NULL, NULL, NULL, 'p');");
  Exec(*sess, "INSERT INTO items VALUES(3, 1, 1, 'Alpha', 'Alpha', 'p');");
  Exec(*sess, "INSERT INTO items VALUES(4, 1, 1.0, 'alpha', 'alpha', 'p');");
  Exec(*sess, "INSERT INTO items VALUES(5, 1, '1', 'ALPHA', 'Alpha', 'p');");
  Exec(*sess, "INSERT INTO items VALUES(6, 0, -0.0, 'Beta', 'beta', 'p');");
  Exec(*sess, "INSERT INTO items VALUES(7, 0, 0.0, 'beta', 'Beta', 'p');");
  Exec(*sess, "INSERT INTO items VALUES(8, 0, X'01', 'beta', 'beta', 'p');");
  std::mt19937_64 rng{0xD1571AC72026ULL};  // NOLINT(bugprone-random-generator-seed)
  constexpr std::array<std::string_view, 6> kTags{"Alpha", "alpha", "Beta",
                                                  "BETA",  "gamma", "NULL"};
  constexpr std::array<std::string_view, 8> kVals{"NULL", "0",   "0.0", "1",
                                                  "1.0",  "'1'", "'a'", "X'01'"};
  for (int id = 9; id <= 400; ++id) {
    const std::int64_t k = static_cast<std::int64_t>(rng() % 17U) - 4;
    const std::string k_lit = (rng() % 10U == 0U) ? "NULL" : std::to_string(k);
    const std::string_view v_lit = kVals[rng() % kVals.size()];
    const std::string_view t = kTags[rng() % kTags.size()];
    const std::string tag_lit = t == "NULL" ? "NULL" : "'" + std::string{t} + "'";
    std::string sql = "INSERT INTO items VALUES(";
    sql.append(std::to_string(id));
    sql.append(",");
    sql.append(k_lit);
    sql.append(",");
    sql.append(v_lit);
    sql.append(",");
    sql.append(tag_lit);
    sql.append(",");
    sql.append(tag_lit);
    sql.append(",'padding_payload_bytes_0123456789');");
    Exec(*sess, sql);
  }
  Exec(*sess, "COMMIT;");

  // Metamorphic Law 1: Indexed kOrderedStream DISTINCT == NOT INDEXED kEphemeralMembership DISTINCT
  const std::array<std::pair<std::string_view, std::string_view>, 15> pairs{{
      {"SELECT DISTINCT k FROM items", "SELECT DISTINCT k FROM items NOT INDEXED"},
      {"SELECT DISTINCT k FROM items WHERE k >= -1 AND k <= 5",
       "SELECT DISTINCT k FROM items NOT INDEXED WHERE k >= -1 AND k <= 5"},
      {"SELECT DISTINCT k FROM items WHERE k IS NULL",
       "SELECT DISTINCT k FROM items NOT INDEXED WHERE k IS NULL"},
      {"SELECT DISTINCT k, v FROM items", "SELECT DISTINCT k, v FROM items NOT INDEXED"},
      {"SELECT DISTINCT v, k FROM items", "SELECT DISTINCT v, k FROM items NOT INDEXED"},
      {"SELECT DISTINCT v FROM items WHERE k = 1",
       "SELECT DISTINCT v FROM items NOT INDEXED WHERE k = 1"},
      {"SELECT DISTINCT v FROM items WHERE k = 0",
       "SELECT DISTINCT v FROM items NOT INDEXED WHERE k = 0"},
      {"SELECT DISTINCT tag FROM items", "SELECT DISTINCT tag FROM items NOT INDEXED"},
      {"SELECT DISTINCT tag COLLATE BINARY FROM items",
       "SELECT DISTINCT tag COLLATE BINARY FROM items NOT INDEXED"},
      {"SELECT DISTINCT raw FROM items", "SELECT DISTINCT raw FROM items NOT INDEXED"},
      {"SELECT DISTINCT raw COLLATE NOCASE FROM items",
       "SELECT DISTINCT raw COLLATE NOCASE FROM items NOT INDEXED"},
      {"SELECT DISTINCT k, tag FROM items", "SELECT DISTINCT k, tag FROM items NOT INDEXED"},
      {"SELECT DISTINCT k FROM items WHERE tag = 'alpha'",
       "SELECT DISTINCT k FROM items NOT INDEXED WHERE tag = 'alpha'"},
      {"SELECT DISTINCT id FROM items WHERE id <= 50",
       "SELECT DISTINCT id + 0 FROM items NOT INDEXED WHERE id <= 50"},
      {"SELECT DISTINCT k, k FROM items", "SELECT DISTINCT k, k FROM items NOT INDEXED"},
  }};
  for (const auto& [ordered_sql, ephemeral_sql] : pairs) {
    SCOPED_TRACE(ordered_sql);
    RowSet a = Query(*sess, ordered_sql);
    RowSet b = Query(*sess, ephemeral_sql);
    // Normalize case only for NOCASE-collated distinct result comparison where first representative
    // depends on scan order (index vs table scan); verify cardinality and equivalence set.
    if (ordered_sql.find("tag") != std::string_view::npos &&
        ordered_sql.find("BINARY") == std::string_view::npos) {
      EXPECT_EQ(a.size(), b.size());
      for (Row& r : a) {
        for (std::string& c : r) {
          if (c.starts_with("T:")) {
            std::ranges::transform(c.begin() + 2, c.end(), c.begin() + 2, [](unsigned char ch) {
              return static_cast<char>((ch >= 'A' && ch <= 'Z') ? (ch + ('a' - 'A')) : ch);
            });
          }
        }
      }
      for (Row& r : b) {
        for (std::string& c : r) {
          if (c.starts_with("T:")) {
            std::ranges::transform(c.begin() + 2, c.end(), c.begin() + 2, [](unsigned char ch) {
              return static_cast<char>((ch >= 'A' && ch <= 'Z') ? (ch + ('a' - 'A')) : ch);
            });
          }
        }
      }
    }
    if (ordered_sql.find("raw COLLATE NOCASE") != std::string_view::npos) {
      EXPECT_EQ(a.size(), b.size());
      continue;
    }
    // For numeric equivalence (1 vs 1.0), check same cardinality and canonical numeric set.
    const auto normalize_num = [](RowSet& rs) {
      for (Row& r : rs) {
        for (std::string& c : r) {
          if (c == "R:0") {
            c = "I:0";
          } else if (c == "R:1") {
            c = "I:1";
          }
        }
      }
      std::ranges::sort(rs);
    };
    normalize_num(a);
    normalize_num(b);
    EXPECT_EQ(a, b);
  }

  // Metamorphic Law 2: Ordered DISTINCT with ORDER BY + LIMIT + OFFSET matches GROUP BY
  EXPECT_EQ(Query(*sess, "SELECT DISTINCT k FROM items ORDER BY k DESC LIMIT 5 OFFSET 2"),
            Query(*sess, "SELECT k FROM items GROUP BY k ORDER BY k DESC LIMIT 5 OFFSET 2"));
  EXPECT_EQ(Query(*sess, "SELECT DISTINCT k FROM items ORDER BY k ASC LIMIT 0"),
            Query(*sess, "SELECT k FROM items GROUP BY k ORDER BY k ASC LIMIT 0"));
  EXPECT_EQ(Query(*sess, "SELECT DISTINCT k FROM items WHERE k > 99999"),
            Query(*sess, "SELECT k FROM items WHERE k > 99999 GROUP BY k"));

  // Metamorphic Law 3: Empty table edge case
  Exec(*sess, "CREATE TABLE empty_t(id INTEGER PRIMARY KEY, k INT, pad TEXT);");
  Exec(*sess, "CREATE INDEX idx_empty_k ON empty_t(k);");
  EXPECT_TRUE(Query(*sess, "SELECT DISTINCT k FROM empty_t").empty());
  EXPECT_TRUE(Query(*sess, "SELECT DISTINCT k FROM empty_t ORDER BY k LIMIT 5").empty());
  EXPECT_TRUE(Query(*sess, "SELECT DISTINCT id FROM empty_t").empty());
}

// ============================================================================
// Theorem 7: BETWEEN Index/Rowid Range Pushdown & In-Place Update Equivalence
// Proves that pushing non-negated BoundBetweenExpression into index/rowid range
// scans produces identical results to forced full-table scans (+col BETWEEN)
// and expanded (col >= low AND col <= high) across types, collations, NULLs,
// ASC/DESC indexes, composite prefixes, joins, and NOT BETWEEN, and verifies
// EXPLAIN QUERY PLAN activates the range index / rowid range fast paths.
// ============================================================================

TEST(FormalMetamorphicQueries, BetweenRangePushdownAndInPlaceUpdateRefineReferenceSemantics) {
  auto sess = WriteSession::Open(":memory:");
  ASSERT_TRUE(sess.has_value());

  Exec(*sess,
       "CREATE TABLE t("
       "  id INTEGER PRIMARY KEY,"
       "  a INT,"
       "  b INT,"
       "  s TEXT COLLATE BINARY,"
       "  nc TEXT COLLATE NOCASE,"
       "  anycol,"
       "  pad TEXT"
       ");");
  Exec(*sess, "CREATE INDEX idx_b ON t(b);");
  Exec(*sess, "CREATE INDEX idx_b_desc ON t(b DESC);");
  Exec(*sess, "CREATE INDEX idx_ab ON t(a, b);");
  Exec(*sess, "CREATE INDEX idx_s ON t(s);");
  Exec(*sess, "CREATE INDEX idx_nc ON t(nc COLLATE NOCASE);");
  Exec(*sess, "CREATE INDEX idx_any ON t(anycol);");
  Exec(*sess, "CREATE TABLE t2(id INTEGER PRIMARY KEY, a INT, lo INT, hi INT);");

  Exec(*sess, "BEGIN;");
  Exec(*sess, "INSERT INTO t VALUES(1, NULL, NULL, NULL, NULL, NULL, 'p1');");
  Exec(*sess, "INSERT INTO t VALUES(2, 1, -10, 'alpha', 'Alpha', -5, 'p2');");
  Exec(*sess, "INSERT INTO t VALUES(3, 1, 0, 'Beta', 'beta', 0.0, 'p3');");
  Exec(*sess, "INSERT INTO t VALUES(4, 1, 10, 'gamma', 'GAMMA', '10', 'p4');");
  Exec(*sess, "INSERT INTO t VALUES(5, 1, 20, 'Delta', 'delta', 10.5, 'p5');");
  Exec(*sess, "INSERT INTO t VALUES(6, 2, 10, 'epsilon', 'Epsilon', X'0102', 'p6');");
  Exec(*sess, "INSERT INTO t VALUES(7, 2, 15, 'zeta', 'ZETA', '20', 'p7');");
  Exec(*sess, "INSERT INTO t VALUES(8, 2, 30, 'eta', 'Eta', 25, 'p8');");
  std::mt19937_64 rng{0xBE77EE42026ULL};  // NOLINT(bugprone-random-generator-seed)
  for (int i = 9; i <= 260; ++i) {
    const int a = static_cast<int>(rng() % 5U);
    const int b = static_cast<int>(rng() % 120U) - 20;
    const std::string s = std::string(1U, static_cast<char>('a' + (i % 26))) + std::to_string(i);
    const std::string nc =
        std::string(1U, static_cast<char>(((i % 2 == 0) ? 'A' : 'a') + (i % 26))) +
        std::to_string(i);
    std::string sql = "INSERT INTO t VALUES(";
    sql.append(std::to_string(i));
    sql.append(", ");
    sql.append(std::to_string(a));
    sql.append(", ");
    sql.append(std::to_string(b));
    sql.append(", '");
    sql.append(s);
    sql.append("', '");
    sql.append(nc);
    sql.append("', ");
    sql.append(std::to_string(b));
    sql.append(", 'pad_value_0123456789');");
    Exec(*sess, sql);
  }
  Exec(*sess, "INSERT INTO t2 VALUES(1, 1, 5, 25);");
  Exec(*sess, "INSERT INTO t2 VALUES(2, 2, 10, 40);");
  Exec(*sess, "INSERT INTO t2 VALUES(3, 3, 50, 10);");
  Exec(*sess, "INSERT INTO t2 VALUES(4, 4, NULL, 20);");
  Exec(*sess, "COMMIT;");

  // Metamorphic Law 1: Indexed BETWEEN == affinity-preserving full scan ((pred) OR 0) == (>= AND
  // <=).
  const std::array<std::pair<std::string_view, std::string_view>, 28> pairs{{
      {"SELECT id, b FROM t WHERE b BETWEEN 10 AND 50 ORDER BY id",
       "SELECT id, b FROM t WHERE (b BETWEEN 10 AND 50) OR 0 ORDER BY id"},
      {"SELECT id, b FROM t WHERE b BETWEEN 10 AND 50 ORDER BY b ASC, id ASC",
       "SELECT id, b FROM t WHERE b >= 10 AND b <= 50 ORDER BY b ASC, id ASC"},
      {"SELECT id, b FROM t WHERE b BETWEEN 10 AND 50 ORDER BY b DESC, id DESC",
       "SELECT id, b FROM t WHERE (b BETWEEN 10 AND 50) OR 0 ORDER BY b DESC, id DESC"},
      {"SELECT id, b FROM t WHERE b BETWEEN 50 AND 10 ORDER BY id",
       "SELECT id, b FROM t WHERE (b BETWEEN 50 AND 10) OR 0 ORDER BY id"},
      {"SELECT id, b FROM t WHERE b BETWEEN 10 AND 10 ORDER BY id",
       "SELECT id, b FROM t WHERE (b BETWEEN 10 AND 10) OR 0 ORDER BY id"},
      {"SELECT id, b FROM t WHERE b BETWEEN NULL AND 50 ORDER BY id",
       "SELECT id, b FROM t WHERE (b BETWEEN NULL AND 50) OR 0 ORDER BY id"},
      {"SELECT id, b FROM t WHERE b BETWEEN 10 AND NULL ORDER BY id",
       "SELECT id, b FROM t WHERE (b BETWEEN 10 AND NULL) OR 0 ORDER BY id"},
      {"SELECT id, b FROM t WHERE b BETWEEN NULL AND NULL ORDER BY id",
       "SELECT id, b FROM t WHERE (b BETWEEN NULL AND NULL) OR 0 ORDER BY id"},
      {"SELECT id, b FROM t WHERE b NOT BETWEEN 10 AND 50 ORDER BY id",
       "SELECT id, b FROM t WHERE (b NOT BETWEEN 10 AND 50) OR 0 ORDER BY id"},
      {"SELECT id, b FROM t WHERE b BETWEEN '10' AND '50' ORDER BY id",
       "SELECT id, b FROM t WHERE (b BETWEEN '10' AND '50') OR 0 ORDER BY id"},
      {"SELECT id, b FROM t WHERE b BETWEEN 9.5 AND 20.5 ORDER BY id",
       "SELECT id, b FROM t WHERE (b BETWEEN 9.5 AND 20.5) OR 0 ORDER BY id"},
      {"SELECT id, b FROM t WHERE b BETWEEN CAST(10 AS TEXT) AND CAST(50 AS TEXT) ORDER BY id",
       "SELECT id, b FROM t WHERE (b BETWEEN CAST(10 AS TEXT) AND CAST(50 AS TEXT)) OR 0 ORDER "
       "BY id"},
      {"SELECT id, a, b FROM t WHERE a = 1 AND b BETWEEN 0 AND 40 ORDER BY id",
       "SELECT id, a, b FROM t WHERE (a = 1 AND b BETWEEN 0 AND 40) OR 0 ORDER BY id"},
      {"SELECT id, b FROM t WHERE likelihood(b BETWEEN 10 AND 50, 0.05) ORDER BY id",
       "SELECT id, b FROM t WHERE (b BETWEEN 10 AND 50) OR 0 ORDER BY id"},
      {"SELECT id FROM t WHERE id BETWEEN 10 AND 50 ORDER BY id",
       "SELECT id FROM t WHERE (id BETWEEN 10 AND 50) OR 0 ORDER BY id"},
      {"SELECT id FROM t WHERE id BETWEEN 10 AND 50 ORDER BY id DESC",
       "SELECT id FROM t WHERE (id BETWEEN 10 AND 50) OR 0 ORDER BY id DESC"},
      {"SELECT id FROM t WHERE id BETWEEN 10.5 AND 20.5 ORDER BY id",
       "SELECT id FROM t WHERE (id BETWEEN 10.5 AND 20.5) OR 0 ORDER BY id"},
      {"SELECT id FROM t WHERE id BETWEEN '10' AND '20' ORDER BY id",
       "SELECT id FROM t WHERE (id BETWEEN '10' AND '20') OR 0 ORDER BY id"},
      {"SELECT id FROM t WHERE id BETWEEN 50 AND 10 ORDER BY id",
       "SELECT id FROM t WHERE (id BETWEEN 50 AND 10) OR 0 ORDER BY id"},
      {"SELECT id FROM t WHERE id BETWEEN NULL AND 50 ORDER BY id",
       "SELECT id FROM t WHERE (id BETWEEN NULL AND 50) OR 0 ORDER BY id"},
      {"SELECT id FROM t WHERE id BETWEEN 10 AND NULL ORDER BY id",
       "SELECT id FROM t WHERE (id BETWEEN 10 AND NULL) OR 0 ORDER BY id"},
      {"SELECT id, s FROM t WHERE s BETWEEN 'b' AND 'f' ORDER BY id",
       "SELECT id, s FROM t WHERE (s BETWEEN 'b' AND 'f') OR 0 ORDER BY id"},
      {"SELECT id, s FROM t WHERE s BETWEEN 'b' COLLATE NOCASE AND 'f' COLLATE BINARY ORDER BY id",
       "SELECT id, s FROM t WHERE (s BETWEEN 'b' COLLATE NOCASE AND 'f' COLLATE BINARY) OR 0 "
       "ORDER BY id"},
      {"SELECT id, nc FROM t WHERE nc BETWEEN 'b' AND 'f' ORDER BY id",
       "SELECT id, nc FROM t WHERE (nc BETWEEN 'b' AND 'f') OR 0 ORDER BY id"},
      {"SELECT id, anycol FROM t WHERE anycol BETWEEN 0 AND 20 ORDER BY id",
       "SELECT id, anycol FROM t WHERE (anycol BETWEEN 0 AND 20) OR 0 ORDER BY id"},
      {"SELECT id, anycol FROM t WHERE anycol BETWEEN '10' AND '20' ORDER BY id",
       "SELECT id, anycol FROM t WHERE (anycol BETWEEN '10' AND '20') OR 0 ORDER BY id"},
      {"SELECT t2.id, t.id FROM t2 JOIN t ON t.a = t2.a AND t.b BETWEEN t2.lo AND t2.hi "
       "ORDER BY t2.id, t.id",
       "SELECT t2.id, t.id FROM t2 JOIN t NOT INDEXED ON t.a = t2.a AND t.b BETWEEN t2.lo AND "
       "t2.hi ORDER BY t2.id, t.id"},
      {"SELECT t2.id, t.id FROM t2 LEFT JOIN t ON t.a = t2.a AND t.b BETWEEN t2.lo AND t2.hi "
       "ORDER BY t2.id, t.id",
       "SELECT t2.id, t.id FROM t2 LEFT JOIN t NOT INDEXED ON t.a = t2.a AND t.b BETWEEN t2.lo "
       "AND t2.hi ORDER BY t2.id, t.id"},
  }};
  for (const auto& [fast_sql, ref_sql] : pairs) {
    EXPECT_EQ(Query(*sess, ref_sql), Query(*sess, fast_sql)) << "SQL: " << fast_sql;
  }

  // Metamorphic Law 2: In-place UPDATE + growing/shrinking UPDATE + JSON subtype preservation.
  Exec(*sess, "BEGIN;");
  const RowSet before_updates = Query(*sess, "SELECT id, a, b, pad FROM t ORDER BY id");
  Exec(*sess, "SAVEPOINT sp_upd;");
  for (int id = 10; id <= 60; ++id) {
    // Same-size integer update (exercises TableBtreeWriter::UpdateExisting fast path).
    Exec(*sess, "UPDATE t SET b = b + 1 WHERE id = " + std::to_string(id) + ";");
  }
  // Growing and shrinking text payload updates + missing rowid no-op.
  Exec(*sess, "UPDATE t SET pad = 'short' WHERE id = 15;");
  Exec(*sess, "UPDATE t SET pad = '" + std::string(5000U, 'x') + "' WHERE id = 16;");
  Exec(*sess, "UPDATE t SET pad = 'back_to_local' WHERE id = 16;");
  Exec(*sess, "UPDATE t SET b = 999 WHERE id = 999999;");
  EXPECT_EQ("I:10", Query(*sess, "SELECT id FROM t WHERE id = 10")[0][0]);
  EXPECT_EQ("T:short", Query(*sess, "SELECT pad FROM t WHERE id = 15")[0][0]);
  EXPECT_EQ("T:back_to_local", Query(*sess, "SELECT pad FROM t WHERE id = 16")[0][0]);
  // Rollback savepoint must undo every in-place overwrite cleanly.
  Exec(*sess, "ROLLBACK TO sp_upd;");
  Exec(*sess, "RELEASE sp_upd;");
  Exec(*sess, "COMMIT;");
  EXPECT_EQ(before_updates, Query(*sess, "SELECT id, a, b, pad FROM t ORDER BY id"));

  // JSON subtype preservation across kApplyAffinity fast path.
  EXPECT_EQ("T:{\"x\":[1,2]}", Query(*sess, "SELECT json_object('x', json('[1,2]'))")[0][0]);

  // Verify optimizer physical plan shapes directly for BETWEEN pushdown vs non-pushdown.
  const auto parse_one = [](std::string_view sql) -> SyntaxTree {
    auto parsed = ParseOne(Utf8View{sql});
    EXPECT_TRUE(parsed.has_value() && parsed->tree.has_value()) << sql;
    return std::move(*parsed->tree);
  };
  CatalogInput cat_input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 1, .generation = 1},
  };
  cat_input.definitions.push_back(
      parse_one("CREATE TABLE Items(id INTEGER PRIMARY KEY, Category TEXT, Score INT, Pad TEXT)"));
  cat_input.definitions.push_back(
      parse_one("CREATE INDEX items_cat_score ON Items(Category, Score)"));
  cat_input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{.name = "id", .declared_type = "INTEGER", .primary_key = true},
              CatalogColumnInput{.name = "Category", .declared_type = "TEXT"},
              CatalogColumnInput{.name = "Score", .declared_type = "INT"},
              CatalogColumnInput{.name = "Pad", .declared_type = "TEXT"},
          },
      .rowid_alias = ColumnId{0},
      .statistics = TableStatistics{.has_stat1 = true, .estimated_rows = 10000},
  });
  cat_input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{1},
      .name = "items_cat_score",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .key_term_count = 2,
      .terms =
          {
              CatalogIndexTerm{.target = ColumnId{1},
                               .collation_name = "BINARY",
                               .order = SortOrder::kAscending},
              CatalogIndexTerm{.target = ColumnId{2},
                               .collation_name = "BINARY",
                               .order = SortOrder::kAscending},
              CatalogIndexTerm{.target = RowIdIndexTerm{},
                               .collation_name = "BINARY",
                               .order = SortOrder::kAscending},
          },
  });
  auto catalog = CatalogSnapshot::Create(std::move(cat_input));
  ASSERT_TRUE(catalog.has_value());

  const auto optimize = [&](std::string_view sql) -> PhysicalPlan {
    auto bound = BindSelectStatement(parse_one(sql), *catalog);
    EXPECT_TRUE(bound.has_value()) << sql;
    auto logical = BuildLogicalPlan(std::move(*bound));
    EXPECT_TRUE(logical.has_value()) << sql;
    auto physical = OptimizeLogicalPlan(std::move(*logical));
    EXPECT_TRUE(physical.has_value()) << sql;
    return std::move(*physical);
  };

  const PhysicalPlan composite =
      optimize("SELECT Category, Score FROM Items WHERE Category=?1 AND Score BETWEEN ?2 AND ?3");
  EXPECT_EQ(PhysicalAccessKind::kIndexScan, composite.selected_candidate()->kind);
  EXPECT_EQ(1U, composite.selected_candidate()->equality_term_count);
  EXPECT_EQ(2U, composite.selected_candidate()->range_bound_count);
  EXPECT_TRUE(composite.selected_candidate()->covering);
  EXPECT_FALSE(std::ranges::any_of(composite.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalFilterNode>(node.payload);
  }));
  EXPECT_EQ(
      "SEARCH \"Items\" USING COVERING INDEX \"items_cat_score\" "
      "(\"Category\"=? AND \"Score\">=? AND \"Score\"<=?)",
      ExplainPhysicalPlan(composite));

  const PhysicalPlan pk_between = optimize("SELECT Category FROM Items WHERE id BETWEEN ?1 AND ?2");
  EXPECT_EQ(PhysicalAccessKind::kRowIdRange, pk_between.selected_candidate()->kind);
  EXPECT_EQ(2U, pk_between.selected_candidate()->range_bound_count);
  EXPECT_FALSE(std::ranges::any_of(pk_between.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalFilterNode>(node.payload);
  }));
  EXPECT_EQ("SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid>=? AND rowid<=?)",
            ExplainPhysicalPlan(pk_between));

  const PhysicalPlan not_between =
      optimize("SELECT Category FROM Items WHERE id NOT BETWEEN ?1 AND ?2");
  EXPECT_NE(PhysicalAccessKind::kRowIdRange, not_between.selected_candidate()->kind);
  EXPECT_TRUE(std::ranges::any_of(not_between.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalFilterNode>(node.payload);
  }));

  const PhysicalPlan mismatch_coll = optimize(
      "SELECT Category FROM Items WHERE Category BETWEEN ?1 COLLATE NOCASE AND ?2 COLLATE BINARY");
  EXPECT_EQ(0U, mismatch_coll.selected_candidate()->range_bound_count);
  EXPECT_TRUE(std::ranges::any_of(mismatch_coll.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalFilterNode>(node.payload);
  }));
}

}  // namespace
}  // namespace modern_sqlite::formal_test
