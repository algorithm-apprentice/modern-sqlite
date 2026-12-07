#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class ScopedTempDb final {
 public:
  explicit ScopedTempDb(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const auto id = counter.fetch_add(1U, std::memory_order_relaxed);
    path_ = std::filesystem::temp_directory_path() /
            ("modern_sqlite_fts5_" + std::string{tag} + "_" + std::to_string(id) + ".db");
    Cleanup();
  }
  ~ScopedTempDb() { Cleanup(); }
  ScopedTempDb(const ScopedTempDb&) = delete;
  ScopedTempDb& operator=(const ScopedTempDb&) = delete;

  [[nodiscard]] std::string path_str() const { return path_.string(); }

 private:
  void Cleanup() noexcept {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    std::filesystem::remove(path_.string() + "-wal", ec);
    std::filesystem::remove(path_.string() + "-shm", ec);
    std::filesystem::remove(path_.string() + "-journal", ec);
  }

  std::filesystem::path path_{};
};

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

[[nodiscard]] std::vector<std::vector<SqlValue>> QueryRows(WriteSession& session,
                                                           std::string_view sql) {
  auto prep = session.Prepare(Utf8View{sql});
  EXPECT_TRUE(prep.has_value()) << (prep.has_value() ? "" : prep.error().ToString());
  if (!prep.has_value() || !prep->statement.has_value()) {
    return {};
  }
  std::vector<std::vector<SqlValue>> out;
  while (true) {
    auto step = prep->statement->Step();
    EXPECT_TRUE(step.has_value()) << (step.has_value() ? "" : step.error().ToString());
    if (!step.has_value() || *step == WriteStep::Done) {
      break;
    }
    std::vector<SqlValue> row;
    for (const SqlValue& v : prep->statement->row()) {
      row.push_back(v.Clone());
    }
    out.push_back(std::move(row));
  }
  EXPECT_TRUE(prep->statement->Finalize().has_value());
  return out;
}

[[nodiscard]] std::vector<std::int64_t> QueryIntCol(WriteSession& session, std::string_view sql) {
  const auto rows = QueryRows(session, sql);
  std::vector<std::int64_t> out;
  out.reserve(rows.size());
  for (const auto& r : rows) {
    if (!r.empty() && r[0].integer_value().has_value()) {
      out.push_back(*r[0].integer_value());
    }
  }
  return out;
}

TEST(Fts5Test, BasicCrudMatchRankingHighlightAndSnippet) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(
      db,
      "CREATE VIRTUAL TABLE docs USING fts5("
      "  title, body, tag UNINDEXED, tokenize='porter unicode61'"
      ");"
      "INSERT INTO docs(rowid, title, body, tag) VALUES"
      "  (1, 'Modern SQLite Engine', 'A clean room C++23 database engine with fast B-tree and "
      "WAL', 'db'),"
      "  (2, 'Full Text Search', 'FTS5 supports BM25 ranking, phrases, and Porter stemming for "
      "databases', 'fts'),"
      "  (3, 'SQLite Internals', 'Deep dive into SQLite virtual tables and query optimization "
      "engines', 'db'),"
      "  (4, 'Cooking Notes', 'Fresh pasta and basil pesto recipe for dinner tonight', 'food'),"
      "  (5, 'Travel Diary', 'Hiking across alpine trails under clear mountain skies', 'trip');");

  // SELECT * excludes hidden columns (docs, rank).
  const auto all_star = QueryRows(db, "SELECT * FROM docs WHERE rowid = 1;");
  ASSERT_EQ(all_star.size(), 1U);
  EXPECT_EQ(all_star[0].size(), 3U);
  EXPECT_EQ(all_star[0][2].text_value()->bytes(), "db");

  // Porter stemmer matches both "database" and "databases".
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'database' ORDER BY rowid;"),
            (std::vector<std::int64_t>{1, 2}));

  // UNINDEXED column does not match full-text queries.
  EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'fts';").empty());

  // BM25 ranking is negative; more relevant/rarer match has smaller (more negative) rank.
  const auto ranked = QueryRows(
      db, "SELECT rowid, bm25(docs), rank FROM docs WHERE docs MATCH 'sqlite' ORDER BY rank;");
  ASSERT_EQ(ranked.size(), 2U);
  EXPECT_LT(*ranked[0][1].real_value(), 0.0);
  EXPECT_DOUBLE_EQ(*ranked[0][1].real_value(), *ranked[0][2].real_value());
  // Doc 3 mentions "SQLite" twice (title + body) -> better (more negative) BM25 than Doc 1.
  EXPECT_EQ(*ranked[0][0].integer_value(), 3);
  EXPECT_EQ(*ranked[1][0].integer_value(), 1);
  EXPECT_LT(*ranked[0][2].real_value(), *ranked[1][2].real_value());

  // Weighted bm25(docs, w0, w1) works cleanly.
  const auto weighted = QueryRows(db,
                                  "SELECT rowid, bm25(docs, 10.0, 1.0) FROM docs WHERE docs MATCH "
                                  "'modern' ORDER BY bm25(docs, 10.0, 1.0);");
  ASSERT_EQ(weighted.size(), 1U);
  EXPECT_EQ(*weighted[0][0].integer_value(), 1);
  EXPECT_LT(*weighted[0][1].real_value(), -1.0);

  // highlight() wraps Porter-stemmed hits ("engine" and "engines").
  const auto hl = QueryRows(db,
                            "SELECT rowid, highlight(docs, 1, '[', ']') FROM docs WHERE docs MATCH "
                            "'engine' ORDER BY rowid;");
  ASSERT_EQ(hl.size(), 2U);
  EXPECT_EQ(hl[0][1].text_value()->bytes(),
            "A clean room C++23 database [engine] with fast B-tree and WAL");
  EXPECT_EQ(hl[1][1].text_value()->bytes(),
            "Deep dive into SQLite virtual tables and query optimization [engines]");

  // snippet() extracts compact highlighted window with ellipsis.
  const auto snip = QueryRows(
      db, "SELECT snippet(docs, 1, '<b>', '</b>', '...', 5) FROM docs WHERE docs MATCH 'BM25';");
  ASSERT_EQ(snip.size(), 1U);
  EXPECT_NE(snip[0][0].text_value()->bytes().find("<b>BM25</b>"), std::string_view::npos);
  EXPECT_NE(snip[0][0].text_value()->bytes().find("..."), std::string_view::npos);

  // snippet() with col_idx = -1 auto-selects matching column.
  const auto auto_snip = QueryRows(
      db, "SELECT snippet(docs, -1, '<', '>', '..', 4) FROM docs WHERE docs MATCH 'alpine';");
  ASSERT_EQ(auto_snip.size(), 1U);
  EXPECT_NE(auto_snip[0][0].text_value()->bytes().find("<alpine>"), std::string_view::npos);

  // UPDATE and DELETE update inverted index accurately.
  ExecSql(db, "UPDATE docs SET title = 'Pasta Masterclass' WHERE rowid = 4;");
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'masterclass';"),
            (std::vector<std::int64_t>{4}));
  EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'cooking';").empty());

  ExecSql(db, "DELETE FROM docs WHERE rowid = 5;");
  EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'alpine';").empty());

  // fts5_source_id() returns version string.
  const auto sid = QueryRows(db, "SELECT fts5_source_id();");
  ASSERT_EQ(sid.size(), 1U);
  EXPECT_NE(sid[0][0].text_value()->bytes().find("fts5"), std::string_view::npos);
}

TEST(Fts5Test, QueryGrammarPhrasesPrefixNearColumnFiltersAndBooleanOps) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE VIRTUAL TABLE articles USING fts5(title, body);"
          "INSERT INTO articles(rowid, title, body) VALUES"
          "  (1, 'alpha beta', 'the quick brown fox jumps over the lazy dog'),"
          "  (2, 'gamma delta', 'the quick red fox leaps across the stream'),"
          "  (3, 'alpha omega', 'database indexing speeds up full text search queries'),"
          "  (4, 'beta zeta', 'café résumé naïve façade');");

  // Exact phrase & + concatenation.
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM articles WHERE articles MATCH '\"brown fox\"';"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM articles WHERE articles MATCH 'quick + red';"),
            (std::vector<std::int64_t>{2}));

  // Prefix matching.
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM articles WHERE articles MATCH 'index*';"),
            (std::vector<std::int64_t>{3}));

  // Initial-token anchor (^).
  EXPECT_EQ(
      QueryIntCol(db,
                  "SELECT rowid FROM articles WHERE articles MATCH 'title:^alpha' ORDER BY rowid;"),
      (std::vector<std::int64_t>{1, 3}));
  EXPECT_TRUE(
      QueryIntCol(db,
                  "SELECT rowid FROM articles WHERE articles MATCH 'title:^beta' AND rowid = 1;")
          .empty());
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM articles WHERE articles MATCH 'title:^beta';"),
            (std::vector<std::int64_t>{4}));

  // NEAR(a b, N) proximity distance.
  EXPECT_EQ(
      QueryIntCol(
          db,
          "SELECT rowid FROM articles WHERE articles MATCH 'NEAR(quick fox, 1)' ORDER BY rowid;"),
      (std::vector<std::int64_t>{1, 2}));
  EXPECT_EQ(
      QueryIntCol(db, "SELECT rowid FROM articles WHERE articles MATCH 'NEAR(quick dog, 6)';"),
      (std::vector<std::int64_t>{1}));
  EXPECT_TRUE(
      QueryIntCol(db, "SELECT rowid FROM articles WHERE articles MATCH 'NEAR(quick dog, 3)';")
          .empty());

  // Column filters: col:, {c1 c2}:, -col:, and SQL column MATCH.
  EXPECT_EQ(QueryIntCol(
                db, "SELECT rowid FROM articles WHERE articles MATCH 'title:beta' ORDER BY rowid;"),
            (std::vector<std::int64_t>{1, 4}));
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM articles WHERE title MATCH 'gamma';"),
            (std::vector<std::int64_t>{2}));
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM articles WHERE articles MATCH '-title:search';"),
            (std::vector<std::int64_t>{3}));

  // Boolean precedence (NOT > AND > OR) and parentheses.
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT rowid FROM articles WHERE articles MATCH '(alpha OR gamma) NOT "
                        "omega' ORDER BY rowid;"),
            (std::vector<std::int64_t>{1, 2}));

  // Unicode61 diacritic removal (default remove_diacritics=1).
  EXPECT_EQ(QueryIntCol(
                db, "SELECT rowid FROM articles WHERE articles MATCH 'cafe resume naive facade';"),
            (std::vector<std::int64_t>{4}));

  // Table-valued function syntax articles('query').
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM articles('delta');"),
            (std::vector<std::int64_t>{2}));

  // Malformed query syntax fails with typed error.
  auto bad =
      db.Prepare(Utf8View{"SELECT rowid FROM articles WHERE articles MATCH '\"unterminated';"});
  ASSERT_TRUE(bad.has_value());
  ASSERT_TRUE(bad->statement.has_value());
  auto bad_step = bad->statement->Step();
  EXPECT_FALSE(bad_step.has_value());
  EXPECT_FALSE(bad->statement->Finalize().has_value());
}

TEST(Fts5Test, TokenizerOptionsAsciiDiacriticsTransactionsPersistenceAndDrop) {
  ScopedTempDb tmp{"persist"};
  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value());
    WriteSession& db = *opened;

    ExecSql(db,
            "CREATE VIRTUAL TABLE t_ascii USING fts5(body, tokenize=\"ascii tokenchars '-'\");"
            "INSERT INTO t_ascii(rowid, body) VALUES (1, 'c-plus-plus modern-sqlite');");
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM t_ascii WHERE t_ascii MATCH '\"modern-sqlite\"';"),
              (std::vector<std::int64_t>{1}));

    // Transactions: ROLLBACK reverts both index and shadow table.
    ExecSql(db,
            "CREATE VIRTUAL TABLE notes USING fts5(title, body);"
            "INSERT INTO notes(rowid, title, body) VALUES (1, 'keep', 'persisted entry');");
    ExecSql(db,
            "BEGIN;"
            "INSERT INTO notes(rowid, title, body) VALUES (2, 'temp', 'rolled back entry');"
            "DELETE FROM notes WHERE rowid = 1;"
            "ROLLBACK;");
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM notes WHERE notes MATCH 'persisted';"),
              (std::vector<std::int64_t>{1}));
    EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM notes WHERE notes MATCH 'rolled';").empty());

    // Special FTS5 commands: rebuild & integrity-check.
    ExecSql(db,
            "INSERT INTO notes(rowid, title, body) VALUES (2, 'second', 'disk persistence works');"
            "INSERT INTO notes(notes) VALUES('rebuild');"
            "INSERT INTO notes(notes) VALUES('integrity-check');");
  }

  // Reopen database from disk and verify FTS5 shadow-table persistence & search!
  {
    auto reopened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(reopened.has_value());
    WriteSession& db = *reopened;

    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM notes WHERE notes MATCH 'persistence';"),
              (std::vector<std::int64_t>{2}));
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM notes WHERE notes MATCH 'persisted';"),
              (std::vector<std::int64_t>{1}));
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");

    // Special delete-all command clears both index and shadow table.
    ExecSql(db, "INSERT INTO notes(notes) VALUES('delete-all');");
    EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM notes;").empty());

    // DROP TABLE removes both virtual table and its shadow table cleanly.
    ExecSql(db, "DROP TABLE notes; DROP TABLE t_ascii;");
    const auto remaining =
        QueryRows(db, "SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name;");
    EXPECT_TRUE(remaining.empty());
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  }
}

TEST(Fts5Test, RejectsForgedMatchDescriptorsAndDeepQueryOrPorterDoS) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  const auto expect_query_fails = [&](std::string_view sql) {
    auto prep = db.Prepare(Utf8View{sql});
    if (!prep.has_value()) {
      return;
    }
    ASSERT_TRUE(prep->statement.has_value());
    auto step = prep->statement->Step();
    EXPECT_FALSE(step.has_value()) << sql;
    [[maybe_unused]] const Status fin = prep->statement->Finalize();
  };

  // P0-1a: Forged BLOB with num_cols = 0 (previously heap OOB read).
  expect_query_fails(
      "SELECT snippet("
      "X'4D534654533501000000000000000000000000000000000000000000000000000000000000000000',"
      "-1, '[', ']', '...', 5);");

  // P0-1b: Forged BLOB with byte_start > byte_end > text.size() (previously std::terminate).
  expect_query_fails(
      "SELECT snippet("
      "X'4D534654533501000100000002000000000000000000F03F0100000000000000000000000100000061020000"
      "00000000000100000064000000320000000100000000000000010000000200000000000000',"
      "0, '[', ']', '...', 1);");

  // P0-1c: Forged 36-byte BLOB with num_phrases = 0xFFFFFFFF (previously 32 GiB OOM DoS).
  expect_query_fails(
      "SELECT bm25("
      "X'4D53465453350100000000000000000000000000000000000000000000000000FFFFFFFF');");

  // P0-2a: Deeply nested parens rejected without stack overflow.
  ExecSql(db, "CREATE VIRTUAL TABLE qdos USING fts5(body); INSERT INTO qdos VALUES ('a');");
  std::string deep_parens(300U, '(');
  deep_parens.push_back('a');
  deep_parens.append(300U, ')');
  expect_query_fails("SELECT rowid FROM qdos WHERE qdos MATCH '" + deep_parens + "';");

  // P0-2b: Long implicit-AND chain evaluates and destroys iteratively without stack overflow.
  std::string long_chain;
  for (int i = 0; i < 2000; ++i) {
    if (i > 0) {
      long_chain.push_back(' ');
    }
    long_chain.push_back('a');
  }
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM qdos WHERE qdos MATCH '" + long_chain + "';"),
            (std::vector<std::int64_t>{1}));

  // P0-2c: Porter stemmer handles 50,000 'y' chars in O(N) time and O(1) stack.
  ExecSql(db, "CREATE VIRTUAL TABLE pdos USING fts5(body, tokenize='porter');");
  ExecSql(db, "INSERT INTO pdos VALUES ('" + std::string(50000U, 'y') + "');");
  EXPECT_EQ(QueryIntCol(db, "SELECT count(*) FROM pdos;"), (std::vector<std::int64_t>{1}));
}

TEST(Fts5Test, OperatorPrecedenceJoinMatchRowidTypesAndShadowedRowIdColumn) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  // P0-10: Implicit AND binds tighter than NOT ('apple NOT banana cherry' == apple NOT (banana AND
  // cherry)).
  ExecSql(db,
          "CREATE VIRTUAL TABLE t USING fts5(body);"
          "INSERT INTO t(rowid, body) VALUES (1, 'apple'), (2, 'apple banana'),"
          "  (3, 'apple banana cherry');");
  EXPECT_EQ(QueryIntCol(
                db, "SELECT rowid FROM t WHERE t MATCH 'apple NOT banana cherry' ORDER BY rowid;"),
            (std::vector<std::int64_t>{1, 2}));

  // P0-9: JOIN with FTS5 MATCH + MATCH with rowid equality + P1-3 lossless Real/Text rowid.
  ExecSql(db,
          "CREATE VIRTUAL TABLE docs USING fts5(title, body);"
          "INSERT INTO docs(rowid, title, body) VALUES (1, 'hello', 'world');"
          "CREATE TABLE q(term TEXT);"
          "INSERT INTO q VALUES ('hello');");
  EXPECT_EQ(QueryIntCol(db, "SELECT docs.rowid FROM q JOIN docs ON docs MATCH q.term;"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'hello' AND rowid = 1;"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE rowid = 1.0;"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE rowid = '1';"),
            (std::vector<std::int64_t>{1}));

  // P1-1: User column named _rowid_ does not corrupt DELETE/UPDATE rowid targeting.
  ExecSql(db,
          "CREATE VIRTUAL TABLE sr USING fts5(_rowid_, body);"
          "INSERT INTO sr(rowid, _rowid_, body) VALUES (1, '2', 'first'), (2, '1', 'second');"
          "DELETE FROM sr WHERE body = 'first';");
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM sr;"), (std::vector<std::int64_t>{2}));

  // P0-11: INT64_MAX auto-rowid overflow fails cleanly with Full instead of signed UB.
  ExecSql(db,
          "CREATE VIRTUAL TABLE mx USING fts5(body);"
          "INSERT INTO mx(rowid, body) VALUES (9223372036854775807, 'a');"
          "INSERT INTO mx(rowid, body) VALUES (9223372036854775806, 'b');");
  auto overflow_prep = db.Prepare(Utf8View{"INSERT INTO mx(body) VALUES ('c');"});
  ASSERT_TRUE(overflow_prep.has_value());
  ASSERT_TRUE(overflow_prep->statement.has_value());
  auto overflow_step = overflow_prep->statement->Step();
  ASSERT_FALSE(overflow_step.has_value());
  EXPECT_EQ(ErrorCode::Full, overflow_step.error().code());
  [[maybe_unused]] const Status ov_fin = overflow_prep->statement->Finalize();

  // P0-12: Exact 3-term NEAR windowing (verified against live SQLite 3.54.1) & ascii UTF-8 bytes.
  ExecSql(db,
          "CREATE VIRTUAL TABLE nr USING fts5(body);"
          "INSERT INTO nr(rowid, body) VALUES"
          "  (1, 'a x b c'),"
          "  (2, 'a x b y c'),"
          "  (3, 'b a x b c'),"
          "  (4, 'a b x x c'),"
          "  (5, 'a b c');");
  EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM nr WHERE nr MATCH 'NEAR(a b c, 0)';").empty());
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM nr WHERE nr MATCH 'NEAR(a b c, 1)' ORDER BY rowid;"),
            (std::vector<std::int64_t>{5}));
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM nr WHERE nr MATCH 'NEAR(a b c, 2)' ORDER BY rowid;"),
            (std::vector<std::int64_t>{1, 3, 5}));
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM nr WHERE nr MATCH 'NEAR(a b c, 3)' ORDER BY rowid;"),
            (std::vector<std::int64_t>{1, 2, 3, 4, 5}));
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM nr WHERE nr MATCH 'NEAR(\"a b\" \"b c\", 0)';"),
            (std::vector<std::int64_t>{5}));

  ExecSql(db,
          "CREATE VIRTUAL TABLE ut USING fts5(body, tokenize='ascii');"
          "INSERT INTO ut(rowid, body) VALUES (1, 'caf\xC3\xA9'), (2, 'cafe');");
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM ut WHERE ut MATCH 'caf\xC3\xA9';"),
            (std::vector<std::int64_t>{1}));
}

TEST(Fts5Test, SavepointStatementAbortDropRecreateShadowCollisionAndMultiConnection) {
  ScopedTempDb tmp{"tx-multi"};

  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value());
    WriteSession& db = *opened;

    // P0-3a: Statement abort inside explicit BEGIN leaves zero phantom rows.
    ExecSql(db,
            "CREATE VIRTUAL TABLE docs USING fts5(title);"
            "INSERT INTO docs(rowid, title) VALUES (1, 'one');");
    ExecSql(db, "BEGIN;");
    {
      auto dup_prep =
          db.Prepare(Utf8View{"INSERT INTO docs(rowid, title) VALUES (2, 'ghost'), (1, 'dup');"});
      ASSERT_TRUE(dup_prep.has_value());
      ASSERT_TRUE(dup_prep->statement.has_value());
      EXPECT_FALSE(dup_prep->statement->Step().has_value());
      [[maybe_unused]] const Status fin = dup_prep->statement->Finalize();
    }
    ExecSql(db, "COMMIT;");
    EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'ghost';").empty());
    EXPECT_EQ(QueryIntCol(db, "SELECT id FROM docs_content;"), (std::vector<std::int64_t>{1}));

    // P0-3b: SAVEPOINT / ROLLBACK TO keeps FTS5 index and shadow table synchronized.
    ExecSql(db,
            "BEGIN;"
            "SAVEPOINT sp1;"
            "INSERT INTO docs(rowid, title) VALUES (2, 'vanish');"
            "DELETE FROM docs WHERE rowid = 1;"
            "ROLLBACK TO sp1;"
            "RELEASE sp1;"
            "COMMIT;");
    EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'vanish';").empty());
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'one';"),
              (std::vector<std::int64_t>{1}));

    // P0-4: DROP + re-CREATE in same transaction does not evict the new instance.
    ExecSql(db,
            "BEGIN;"
            "DROP TABLE docs;"
            "CREATE VIRTUAL TABLE docs USING fts5(title);"
            "INSERT INTO docs(title) VALUES ('important');"
            "COMMIT;");
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'important';"),
              (std::vector<std::int64_t>{1}));
    ExecSql(db, "INSERT INTO docs(title) VALUES ('second');");
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs ORDER BY rowid;"),
              (std::vector<std::int64_t>{1, 2}));

    // P0-6: Shadow table name collision fails cleanly without corrupting sqlite_schema.
    ExecSql(db, "CREATE TABLE foo_content(x INT);");
    {
      auto col_prep = db.Prepare(Utf8View{"CREATE VIRTUAL TABLE foo USING fts5(a, b);"});
      ASSERT_TRUE(col_prep.has_value());
      ASSERT_TRUE(col_prep->statement.has_value());
      EXPECT_FALSE(col_prep->statement->Step().has_value());
      [[maybe_unused]] const Status fin = col_prep->statement->Finalize();
    }
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");

    // P0-13: DROP TABLE on FTS5 reclaims secondary index pages created on <name>_content.
    ExecSql(db,
            "CREATE VIRTUAL TABLE idx_fts USING fts5(a);"
            "INSERT INTO idx_fts VALUES ('hello');"
            "CREATE INDEX idx_shadow_c0 ON idx_fts_content(c0);"
            "DROP TABLE idx_fts;");
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");

    // P0-3c: INSERT OR ROLLBACK on FTS5 rolls back the enclosing explicit transaction.
    ExecSql(db,
            "BEGIN;"
            "INSERT INTO docs(rowid, title) VALUES (99, 'rolled_back');");
    {
      auto rb_prep =
          db.Prepare(Utf8View{"INSERT OR ROLLBACK INTO docs(rowid, title) VALUES (1, 'dup');"});
      ASSERT_TRUE(rb_prep.has_value());
      ASSERT_TRUE(rb_prep->statement.has_value());
      EXPECT_FALSE(rb_prep->statement->Step().has_value());
      [[maybe_unused]] const Status fin = rb_prep->statement->Finalize();
    }
    EXPECT_TRUE(db.autocommit());
    EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'rolled_back';").empty());
    EXPECT_EQ(QueryIntCol(db, "SELECT id FROM docs_content ORDER BY id;"),
              (std::vector<std::int64_t>{1, 2}));

    // P0-8: DROP TABLE fails cleanly with Locked while an FTS5 scan cursor is open.
    {
      auto open_scan = db.Prepare(Utf8View{"SELECT rowid FROM docs ORDER BY rowid;"});
      ASSERT_TRUE(open_scan.has_value());
      ASSERT_TRUE(open_scan->statement.has_value());
      auto first_row = open_scan->statement->Step();
      ASSERT_TRUE(first_row.has_value());
      EXPECT_EQ(*first_row, WriteStep::Row);
      auto drop_prep = db.Prepare(Utf8View{"DROP TABLE docs;"});
      if (drop_prep.has_value() && drop_prep->statement.has_value()) {
        auto drop_step = drop_prep->statement->Step();
        EXPECT_FALSE(drop_step.has_value());
        [[maybe_unused]] const Status df = drop_prep->statement->Finalize();
      }
      EXPECT_TRUE(open_scan->statement->Finalize().has_value());
    }
  }

  // P0-5: Multi-connection FTS5 staleness sync & no silent rowid overwrite.
  {
    auto c1 = WriteSession::Open(tmp.path_str());
    auto c2 = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(c1.has_value());
    ASSERT_TRUE(c2.has_value());
    EXPECT_EQ(QueryIntCol(*c2, "SELECT rowid FROM docs ORDER BY rowid;"),
              (std::vector<std::int64_t>{1, 2}));
    ExecSql(*c1, "INSERT INTO docs(title) VALUES ('from_conn1');");
    EXPECT_EQ(QueryIntCol(*c2, "SELECT rowid FROM docs WHERE docs MATCH 'from_conn1';"),
              (std::vector<std::int64_t>{3}));
    ExecSql(*c2, "INSERT INTO docs(title) VALUES ('from_conn2');");
    EXPECT_EQ(QueryIntCol(*c1, "SELECT rowid FROM docs ORDER BY rowid;"),
              (std::vector<std::int64_t>{1, 2, 3, 4}));
    EXPECT_EQ(QueryRows(*c1, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  }
}

TEST(Fts5Test, AuthorizerCannotBeBypassedByReturningUpsertVtabOrCountStar) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE users(id INTEGER PRIMARY KEY, name TEXT);"
          "INSERT INTO users VALUES (1, 'alice');"
          "CREATE TABLE secrets(s TEXT);"
          "INSERT INTO secrets VALUES ('topsecret');"
          "CREATE VIRTUAL TABLE docs USING fts5(title, body);");

  // Deny DELETE (9), INSERT (18) on docs, and READ (20) on secrets.
  auto deny_auth = [](void*, int action, const char* arg1, const char*, const char*,
                      const char*) -> int {
    constexpr int kDeny = 1;
    constexpr int kOk = 0;
    if (action == 9) {  // SQLITE_DELETE
      return kDeny;
    }
    if (action == 20 && arg1 != nullptr && std::string_view{arg1} == "secrets") {  // SQLITE_READ
      return kDeny;
    }
    return kOk;
  };
  db.SetAuthorizer(deny_auth, nullptr);

  // Bypass 1: DELETE ... RETURNING 1 must be denied.
  EXPECT_FALSE(db.Prepare(Utf8View{"DELETE FROM users RETURNING 1;"}).has_value());
  EXPECT_EQ(QueryIntCol(db, "SELECT count(*) FROM users;"), (std::vector<std::int64_t>{1}));

  // Bypass 2: DELETE on FTS5 virtual table must be denied.
  EXPECT_FALSE(db.Prepare(Utf8View{"DELETE FROM docs;"}).has_value());

  // Bypass 3: INSERT INTO docs SELECT ... FROM secrets must fail authorizer on secrets.
  {
    auto p = db.Prepare(Utf8View{"INSERT INTO docs(title, body) SELECT 'x', s FROM secrets;"});
    if (p.has_value() && p->statement.has_value()) {
      auto st = p->statement->Step();
      EXPECT_FALSE(st.has_value());
      [[maybe_unused]] const Status fin = p->statement->Finalize();
    }
  }
  EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM docs;").empty());

  // Bypass 4: Table-only SELECT count(*) FROM secrets must invoke SQLITE_READ and be denied.
  EXPECT_FALSE(db.Prepare(Utf8View{"SELECT count(*) FROM secrets;"}).has_value());

  // Bypass 5: UPSERT DO UPDATE must authorize SQLITE_UPDATE (23).
  auto deny_update = [](void*, int action, const char*, const char*, const char*,
                        const char*) -> int { return action == 23 ? 1 : 0; };
  db.SetAuthorizer(deny_update, nullptr);
  EXPECT_FALSE(db.Prepare(Utf8View{"INSERT INTO users(id, name) VALUES (1, 'bob') "
                                   "ON CONFLICT(id) DO UPDATE SET name = excluded.name;"})
                   .has_value());
  EXPECT_EQ(QueryRows(db, "SELECT name FROM users WHERE id = 1;")[0][0].text_value()->bytes(),
            "alice");

  // Bypass 6: Trigger body DELETE must be denied when SQLITE_DELETE is prohibited.
  db.SetAuthorizer(nullptr, nullptr);
  ExecSql(db,
          "CREATE TABLE trig_src(id INT);"
          "CREATE TRIGGER tr_del AFTER INSERT ON trig_src BEGIN DELETE FROM users; END;");
  db.SetAuthorizer(deny_auth, nullptr);
  {
    auto p = db.Prepare(Utf8View{"INSERT INTO trig_src VALUES (1);"});
    ASSERT_TRUE(p.has_value());
    ASSERT_TRUE(p->statement.has_value());
    auto st = p->statement->Step();
    EXPECT_FALSE(st.has_value());
    [[maybe_unused]] const Status fin = p->statement->Finalize();
  }
  EXPECT_EQ(QueryIntCol(db, "SELECT count(*) FROM users;"), (std::vector<std::int64_t>{1}));

  // Bypass 7: SQLITE_IGNORE on SQLITE_SELECT (21) suppresses INSERT ... SELECT.
  auto ignore_select = [](void*, int action, const char*, const char*, const char*,
                          const char*) -> int { return action == 21 ? 2 : 0; };
  db.SetAuthorizer(ignore_select, nullptr);
  ExecSql(db, "INSERT INTO users(id, name) SELECT 2, 'ghost';");
  db.SetAuthorizer(nullptr, nullptr);
  EXPECT_EQ(QueryIntCol(db, "SELECT count(*) FROM users;"), (std::vector<std::int64_t>{1}));
}

TEST(Fts5Test, ReviewerHardeningNearSavepointsMultiConnAndAuthorizerEdgeCases) {
  // 1. P0-1 & P0-2: Overlapping/multi-token NEAR phrases & NEAR node-cap DoS protection.
  {
    auto opened = WriteSession::Open(":memory:");
    ASSERT_TRUE(opened.has_value());
    WriteSession& db = *opened;
    ExecSql(db,
            "CREATE VIRTUAL TABLE nr USING fts5(body);"
            "INSERT INTO nr(rowid, body) VALUES (1, 'a x x x b'), (2, 'a x x b c');");
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM nr WHERE nr MATCH 'NEAR(\"a x x x b\" x b, 0)';"),
              (std::vector<std::int64_t>{1}));
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM nr WHERE nr MATCH 'NEAR(\"a x x b\" x c, 1)';"),
              (std::vector<std::int64_t>{2}));

    std::string huge_near = "NEAR(";
    for (int i = 0; i < 17000; ++i) {
      if (i > 0) {
        huge_near.push_back(' ');
      }
      huge_near.push_back('a');
    }
    huge_near.append(", 10)");
    auto p = db.Prepare(Utf8View{"SELECT rowid FROM nr WHERE nr MATCH '" + huge_near + "';"});
    if (p.has_value() && p->statement.has_value()) {
      EXPECT_FALSE(p->statement->Step().has_value());
      [[maybe_unused]] const Status fin = p->statement->Finalize();
    }

    // P0-8 & P1-6: OR ROLLBACK does not abort BEGIN on TypeMismatch; OR FAIL keeps partial rows.
    ExecSql(db,
            "CREATE VIRTUAL TABLE docs USING fts5(title);"
            "INSERT INTO docs(rowid, title) VALUES (1, 'one');");
    ExecSql(db,
            "BEGIN;"
            "INSERT INTO docs(rowid, title) VALUES (2, 'keep');");
    {
      auto bad = db.Prepare(
          Utf8View{"INSERT OR ROLLBACK INTO docs(rowid, title) VALUES ('not_int', 'bad');"});
      ASSERT_TRUE(bad.has_value());
      ASSERT_TRUE(bad->statement.has_value());
      EXPECT_FALSE(bad->statement->Step().has_value());
      [[maybe_unused]] const Status fin = bad->statement->Finalize();
    }
    EXPECT_FALSE(db.autocommit());
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs ORDER BY rowid;"),
              (std::vector<std::int64_t>{1, 2}));
    ExecSql(db, "COMMIT;");

    {
      auto fail_ins = db.Prepare(
          Utf8View{"INSERT OR FAIL INTO docs(rowid, title) VALUES (3, 'partial'), (1, 'dup');"});
      ASSERT_TRUE(fail_ins.has_value());
      ASSERT_TRUE(fail_ins->statement.has_value());
      EXPECT_FALSE(fail_ins->statement->Step().has_value());
      [[maybe_unused]] const Status fin = fail_ins->statement->Finalize();
    }
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs ORDER BY rowid;"),
              (std::vector<std::int64_t>{1, 2, 3}));
    EXPECT_EQ(QueryIntCol(db, "SELECT id FROM docs_content ORDER BY id;"),
              (std::vector<std::int64_t>{1, 2, 3}));

    // P0-5: SAVEPOINT + DROP + SELECT + ROLLBACK TO + ROLLBACK leaves zero ghost rows,
    // and SAVEPOINT + CREATE + INSERT + ROLLBACK TO + COMMIT stays clean.
    ExecSql(db,
            "BEGIN;"
            "INSERT INTO docs(rowid, title) VALUES (4, 'ghost');"
            "SAVEPOINT sp1;"
            "DROP TABLE docs;"
            "SELECT 1;"
            "ROLLBACK TO sp1;"
            "SELECT rowid FROM docs;"
            "ROLLBACK;");
    EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'ghost';").empty());
    EXPECT_EQ(QueryIntCol(db, "SELECT id FROM docs_content ORDER BY id;"),
              (std::vector<std::int64_t>{1, 2, 3}));

    ExecSql(db,
            "BEGIN;"
            "SAVEPOINT sp_create;"
            "CREATE VIRTUAL TABLE t_temp USING fts5(a);"
            "INSERT INTO t_temp VALUES ('ephemeral');"
            "ROLLBACK TO sp_create;"
            "RELEASE sp_create;"
            "COMMIT;");
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  }

  // 2. P0-6 & P0-7: Per-table multi-connection sync + external drop/recreate root reuse + CTAS.
  {
    ScopedTempDb tmp{"multi-edge"};
    auto c1 = WriteSession::Open(tmp.path_str());
    auto c2 = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(c1.has_value());
    ASSERT_TRUE(c2.has_value());
    ExecSql(*c1,
            "CREATE VIRTUAL TABLE docs USING fts5(title);"
            "INSERT INTO docs(rowid, title) VALUES (1, 'init');");
    EXPECT_EQ(QueryIntCol(*c1, "SELECT rowid FROM docs;"), (std::vector<std::int64_t>{1}));
    EXPECT_EQ(QueryIntCol(*c2, "SELECT rowid FROM docs;"), (std::vector<std::int64_t>{1}));

    // c2 inserts row 2; c1 creates an unrelated FTS5 table — must NOT silence sync for docs.
    ExecSql(*c2, "INSERT INTO docs(title) VALUES ('from_c2');");
    ExecSql(*c1, "CREATE VIRTUAL TABLE other_fts USING fts5(x);");
    EXPECT_EQ(QueryIntCol(*c1, "SELECT rowid FROM docs WHERE docs MATCH 'from_c2';"),
              (std::vector<std::int64_t>{2}));
    ExecSql(*c1, "CREATE TABLE ctas_copy AS SELECT rowid AS id, title FROM docs;");
    EXPECT_EQ(QueryIntCol(*c1, "SELECT id FROM ctas_copy ORDER BY id;"),
              (std::vector<std::int64_t>{1, 2}));

    // P0-7: c2 drops docs, reuses its page for an unrelated table, and recreates docs.
    ExecSql(*c2,
            "DROP TABLE docs;"
            "CREATE TABLE other_tbl(x INT);"
            "INSERT INTO other_tbl VALUES (999);"
            "CREATE VIRTUAL TABLE docs USING fts5(title);"
            "INSERT INTO docs(title) VALUES ('fresh_real');");
    EXPECT_EQ(QueryIntCol(*c1, "SELECT rowid FROM docs WHERE docs MATCH 'fresh_real';"),
              (std::vector<std::int64_t>{1}));
    EXPECT_EQ(QueryRows(*c1, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  }

  // 3. P0-9, P0-10, P0-11, P0-12, P1-1: Case-normalized authorizer, write-only authorizer,
  //    SQLITE_IGNORE non-corruption, multi-core/subquery count(*), prepare-time 0-row checks,
  //    VACUUM/ATTACH query auth, partial UPDATE SQLITE_IGNORE, FK cascade auth, FunctionArg limit.
  {
    auto opened = WriteSession::Open(":memory:");
    ASSERT_TRUE(opened.has_value());
    WriteSession& db = *opened;
    ExecSql(db,
            "PRAGMA foreign_keys = ON;"
            "CREATE TABLE users(id INTEGER PRIMARY KEY, name TEXT, secret TEXT);"
            "INSERT INTO users VALUES (1, 'alice', 's1');"
            "CREATE TABLE child(uid INT REFERENCES users(id) ON DELETE CASCADE);"
            "INSERT INTO child VALUES (1);"
            "CREATE TABLE secrets(s TEXT);"
            "INSERT INTO secrets VALUES ('topsecret');"
            "CREATE VIRTUAL TABLE docs USING fts5(title, body);"
            "INSERT INTO docs(rowid, title, body) VALUES (1, 'old_t', 'keep_body');");

    // P0-9 + P0-11 + P0-12: Uppercase target bypass, subquery/EXISTS/UNION/CTE/multi-FROM
    // count(*), prepare-time 0-row/no-conflict bypass, VACUUM/ATTACH query bypass, FK cascade.
    auto strict_auth = [](void*, int action, const char* arg1, const char*, const char*,
                          const char*) -> int {
      constexpr int kDeny = 1;
      constexpr int kOk = 0;
      if (action == 9 && arg1 != nullptr &&
          (std::string_view{arg1} == "users" || std::string_view{arg1} == "docs" ||
           std::string_view{arg1} == "child")) {
        return kDeny;
      }
      if (action == 20 && arg1 != nullptr && std::string_view{arg1} == "secrets") {
        return kDeny;
      }
      return kOk;
    };
    db.SetAuthorizer(strict_auth, nullptr);
    EXPECT_FALSE(db.Prepare(Utf8View{"DELETE FROM USERS RETURNING 1;"}).has_value());
    EXPECT_FALSE(db.Prepare(Utf8View{"DELETE FROM MAIN.users RETURNING 1;"}).has_value());
    EXPECT_FALSE(db.Prepare(Utf8View{"DELETE FROM DOCS;"}).has_value());
    EXPECT_FALSE(db.Prepare(Utf8View{"SELECT (SELECT count(*) FROM secrets);"}).has_value());
    EXPECT_FALSE(
        db.Prepare(Utf8View{"SELECT 1 WHERE EXISTS (SELECT 1 FROM secrets);"}).has_value());
    EXPECT_FALSE(
        db.Prepare(Utf8View{"SELECT 1 UNION ALL SELECT count(*) FROM secrets;"}).has_value());
    EXPECT_FALSE(
        db.Prepare(Utf8View{"WITH c AS (SELECT count(*) AS n FROM secrets) SELECT n FROM c;"})
            .has_value());
    EXPECT_FALSE(
        db.Prepare(Utf8View{"SELECT count(*) FROM (SELECT 1 FROM users), secrets;"}).has_value());
    EXPECT_FALSE(db.Prepare(Utf8View{"INSERT INTO docs(title, body) SELECT 'x', s FROM secrets;"})
                     .has_value());
    EXPECT_FALSE(
        db.Prepare(
              Utf8View{"UPDATE users SET name = (SELECT s FROM secrets) WHERE 0 RETURNING id;"})
            .has_value());
    EXPECT_FALSE(
        db.Prepare(Utf8View{"DELETE FROM users WHERE 0 RETURNING (SELECT s FROM secrets);"})
            .has_value());
    EXPECT_FALSE(
        db.Prepare(Utf8View{"INSERT INTO users(id, name, secret) VALUES (99, 'x', 'y') "
                            "ON CONFLICT(id) DO UPDATE SET name = (SELECT s FROM secrets);"})
            .has_value());
    EXPECT_FALSE(db.Prepare(Utf8View{"VACUUM INTO (SELECT s FROM secrets);"}).has_value());
    EXPECT_FALSE(db.Prepare(Utf8View{"ATTACH DATABASE (SELECT s FROM secrets) AS a;"}).has_value());

    // FK ON DELETE CASCADE denied when child DELETE is denied (even if users DELETE is allowed).
    auto deny_child_del = [](void*, int action, const char* arg1, const char*, const char*,
                             const char*) -> int {
      return (action == 9 && arg1 != nullptr && std::string_view{arg1} == "child") ? 1 : 0;
    };
    db.SetAuthorizer(deny_child_del, nullptr);
    {
      auto p = db.Prepare(Utf8View{"DELETE FROM users WHERE id = 1;"});
      ASSERT_TRUE(p.has_value());
      ASSERT_TRUE(p->statement.has_value());
      EXPECT_FALSE(p->statement->Step().has_value());
      [[maybe_unused]] const Status fin = p->statement->Finalize();
    }
    EXPECT_EQ(QueryIntCol(db, "SELECT count(*) FROM child;"), (std::vector<std::int64_t>{1}));

    // P0-10: Write-only authorizer (denies SQLITE_SELECT and rowid reads) allows DML & RETURNING.
    auto write_only_auth = [](void*, int action, const char*, const char* arg2, const char*,
                              const char*) -> int {
      if (action == 21) {  // SQLITE_SELECT
        return 1;
      }
      if (action == 20 && arg2 != nullptr && std::string_view{arg2} == "rowid") {
        return 1;
      }
      return 0;
    };
    db.SetAuthorizer(write_only_auth, nullptr);
    ExecSql(db, "INSERT INTO docs(title, body) VALUES ('w1', 'b1');");
    ExecSql(db, "UPDATE docs SET title = 'w2' WHERE title = 'w1';");
    ExecSql(db, "DELETE FROM docs WHERE title = 'w2';");
    ExecSql(db, "INSERT INTO users(id, name, secret) VALUES (2, 'bob', 's2') RETURNING id;");

    // P0-10 + P0-12: SQLITE_IGNORE on READ(docs, body) must NOT overwrite untouched body on UPDATE;
    // partial SQLITE_IGNORE on UPDATE(users, secret) skips secret while updating name.
    auto ignore_body_and_secret = [](void*, int action, const char* arg1, const char* arg2,
                                     const char*, const char*) -> int {
      if (action == 20 && arg1 != nullptr && arg2 != nullptr && std::string_view{arg1} == "docs" &&
          std::string_view{arg2} == "body") {
        return 2;  // SQLITE_IGNORE
      }
      if (action == 23 && arg1 != nullptr && arg2 != nullptr && std::string_view{arg1} == "users" &&
          std::string_view{arg2} == "secret") {
        return 2;  // SQLITE_IGNORE
      }
      return 0;
    };
    db.SetAuthorizer(ignore_body_and_secret, nullptr);
    ExecSql(db, "UPDATE docs SET title = 'new_t' WHERE title = 'old_t';");
    ExecSql(db, "UPDATE users SET secret = 'pwn', name = 'alice2' WHERE id = 1;");
    db.SetAuthorizer(nullptr, nullptr);
    const auto doc_row = QueryRows(db, "SELECT title, body FROM docs WHERE rowid = 1;");
    ASSERT_EQ(doc_row.size(), 1U);
    EXPECT_EQ(doc_row[0][0].text_value()->bytes(), "new_t");
    EXPECT_EQ(doc_row[0][1].text_value()->bytes(), "keep_body");
    const auto user_row = QueryRows(db, "SELECT name, secret FROM users WHERE id = 1;");
    ASSERT_EQ(user_row.size(), 1U);
    EXPECT_EQ(user_row[0][0].text_value()->bytes(), "alice2");
    EXPECT_EQ(user_row[0][1].text_value()->bytes(), "s1");

    // P0-A: Fast-path BoundDelete/BoundUpdate subqueries (no triggers/FKs) must check SQLITE_READ.
    ExecSql(db, "CREATE TABLE plain_t(id INT, name TEXT); INSERT INTO plain_t VALUES (1, 'a');");
    db.SetAuthorizer(strict_auth, nullptr);
    EXPECT_FALSE(db.Prepare(Utf8View{"DELETE FROM plain_t WHERE EXISTS (SELECT 1 FROM secrets);"})
                     .has_value());
    EXPECT_FALSE(db.Prepare(Utf8View{"UPDATE plain_t SET name = (SELECT count(*) FROM secrets);"})
                     .has_value());

    // P0-B: Synthesized WHERE <rowid_ref> = <rid> in StepTableUpdate must not fail when rowid or
    // IPK reads are prohibited.
    db.SetAuthorizer(nullptr, nullptr);
    ExecSql(db, "CREATE TABLE items(id INT, val TEXT); INSERT INTO items VALUES (1, 'a');");
    db.SetAuthorizer(write_only_auth, nullptr);
    ExecSql(db, "UPDATE items SET val = 'b' WHERE id = 1 RETURNING val;");
    db.SetAuthorizer(nullptr, nullptr);
    EXPECT_EQ(QueryRows(db, "SELECT val FROM items WHERE id = 1;")[0][0].text_value()->bytes(),
              "b");

    auto deny_id_read = [](void*, int action, const char* arg1, const char* arg2, const char*,
                           const char*) -> int {
      if (action == 20 && arg1 != nullptr && arg2 != nullptr && std::string_view{arg1} == "users" &&
          std::string_view{arg2} == "id") {
        return 1;
      }
      return 0;
    };
    db.SetAuthorizer(deny_id_read, nullptr);
    ExecSql(db, "UPDATE users SET name = 'bob_ipk' RETURNING name;");
    db.SetAuthorizer(nullptr, nullptr);
    EXPECT_EQ(QueryRows(db, "SELECT name FROM users WHERE id = 1;")[0][0].text_value()->bytes(),
              "bob_ipk");

    // P1-A: Trigger-scoped UPDATE privilege escalation passes trigger_or_view into StepTableUpdate.
    ExecSql(db,
            "CREATE TABLE audit_src(id INT);"
            "CREATE TABLE audit_dst(id INT, cnt INT);"
            "INSERT INTO audit_dst VALUES (1, 0);"
            "CREATE TRIGGER tr_audit_log AFTER UPDATE ON audit_dst BEGIN SELECT 1; END;"
            "CREATE TRIGGER tr_audit AFTER INSERT ON audit_src BEGIN "
            "  UPDATE audit_dst SET cnt = cnt + 1 WHERE id = 1; END;");
    auto trigger_scoped_auth = [](void*, int action, const char* arg1, const char*, const char*,
                                  const char* trig) -> int {
      if (action == 23 && arg1 != nullptr && std::string_view{arg1} == "audit_dst") {
        return (trig != nullptr && std::string_view{trig} == "tr_audit") ? 0 : 1;
      }
      return 0;
    };
    db.SetAuthorizer(trigger_scoped_auth, nullptr);
    EXPECT_FALSE(db.Prepare(Utf8View{"UPDATE audit_dst SET cnt = 99 WHERE id = 1;"}).has_value());
    ExecSql(db, "INSERT INTO audit_src VALUES (1);");
    db.SetAuthorizer(nullptr, nullptr);
    EXPECT_EQ(QueryIntCol(db, "SELECT cnt FROM audit_dst WHERE id = 1;"),
              (std::vector<std::int64_t>{1}));

    // P1-1: SQLITE_LIMIT_FUNCTION_ARG enforced on FTS5 DML and RETURNING DML.
    const int prev_fn_arg = db.Limit(WriteSession::LimitId::FunctionArg, 2);
    EXPECT_FALSE(
        db.Prepare(Utf8View{"INSERT INTO docs(title, body) VALUES (coalesce('a','b','c'), 'x');"})
            .has_value());
    EXPECT_FALSE(
        db.Prepare(
              Utf8View{"INSERT INTO users(id, name, secret) VALUES (9, coalesce('a','b','c'), 'z') "
                       "RETURNING id;"})
            .has_value());
    (void)db.Limit(WriteSession::LimitId::FunctionArg, prev_fn_arg);
  }
}

TEST(Fts5Test, TriggerSubqueryCanQueryConnectedFts5VirtualTable) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE VIRTUAL TABLE docs USING fts5(title);"
          "INSERT INTO docs(rowid, title) VALUES (1, 'needle'), (2, 'haystack');"
          "CREATE TABLE events(q TEXT);"
          "CREATE TABLE hits(cnt INT);"
          "CREATE TRIGGER tr_fts AFTER INSERT ON events BEGIN "
          "  INSERT INTO hits SELECT count(*) FROM docs WHERE docs MATCH NEW.q; "
          "END;"
          "INSERT INTO events VALUES ('needle');");
  EXPECT_EQ(QueryIntCol(db, "SELECT cnt FROM hits;"), (std::vector<std::int64_t>{1}));
}

}  // namespace
}  // namespace modern_sqlite
