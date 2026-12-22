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

    // Per SQLite 3.54.0, 'delete-all' is restricted to contentless/external-content tables;
    // regular contentful tables use DELETE FROM.
    {
      auto del_all = db.Prepare(Utf8View{"INSERT INTO notes(notes) VALUES('delete-all');"});
      ASSERT_TRUE(del_all.has_value());
      ASSERT_TRUE(del_all->statement.has_value());
      EXPECT_FALSE(del_all->statement->Step().has_value());
      [[maybe_unused]] const Status fin = del_all->statement->Finalize();
    }
    ExecSql(db, "DELETE FROM notes;");
    EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM notes;").empty());
    ExecSql(db, "INSERT INTO notes(notes) VALUES('integrity-check');");

    // DROP TABLE removes the virtual table and ALL 5 shadow tables cleanly.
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

TEST(Fts5Test, BinaryShadowTablesMultiSegmentLsmMergeOptimizeAndIntegrityCheck) {
  ScopedTempDb tmp{"binary-lsm"};
  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value());
    WriteSession& db = *opened;

    ExecSql(db, "CREATE VIRTUAL TABLE docs USING fts5(title, body);");

    // All 5 standard SQLite FTS5 shadow tables must exist.
    const auto tables =
        QueryRows(db, "SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name;");
    ASSERT_EQ(tables.size(), 6U);
    EXPECT_EQ(tables[0][0].text_value()->bytes(), "docs");
    EXPECT_EQ(tables[1][0].text_value()->bytes(), "docs_config");
    EXPECT_EQ(tables[2][0].text_value()->bytes(), "docs_content");
    EXPECT_EQ(tables[3][0].text_value()->bytes(), "docs_data");
    EXPECT_EQ(tables[4][0].text_value()->bytes(), "docs_docsize");
    EXPECT_EQ(tables[5][0].text_value()->bytes(), "docs_idx");

    // Initial config version=4, initial _data rows id=1 & id=10.
    EXPECT_EQ(QueryIntCol(db, "SELECT v FROM docs_config WHERE k = 'version';"),
              (std::vector<std::int64_t>{4}));
    EXPECT_EQ(QueryIntCol(db, "SELECT id FROM docs_data ORDER BY id;"),
              (std::vector<std::int64_t>{1, 10}));

    // Disable automerge and use small pgsz=48 to exercise multi-page segments & DLIDX.
    ExecSql(db,
            "INSERT INTO docs(docs, rank) VALUES ('pgsz', 48);"
            "INSERT INTO docs(docs, rank) VALUES ('automerge', 0);"
            "INSERT INTO docs(docs, rank) VALUES ('usermerge', 4);");

    // Commit 3 separate segments including negative rowids, deletes, and updates.
    ExecSql(db,
            "BEGIN;"
            "INSERT INTO docs(rowid, title, body) VALUES (-10, 'alpha', 'shared common term');"
            "INSERT INTO docs(rowid, title, body) VALUES (1, 'beta', 'shared engine modern');"
            "COMMIT;");
    ExecSql(db,
            "BEGIN;"
            "INSERT INTO docs(rowid, title, body) VALUES (2, 'gamma', 'shared sqlite binary');"
            "DELETE FROM docs WHERE rowid = -10;"
            "UPDATE docs SET body = 'shared engine updated' WHERE rowid = 1;"
            "COMMIT;");
    ExecSql(db,
            "BEGIN;"
            "INSERT INTO docs(rowid, title, body) VALUES (3, 'delta', 'shared extra segment');"
            "COMMIT;");

    // 3 distinct segids exist in docs_idx (below usermerge=4).
    EXPECT_EQ(QueryIntCol(db, "SELECT count(DISTINCT segid) FROM docs_idx;"),
              (std::vector<std::int64_t>{3}));
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'shared' ORDER BY rowid;"),
              (std::vector<std::int64_t>{1, 2, 3}));
    EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'modern';").empty());
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'updated';"),
              (std::vector<std::int64_t>{1}));
    ExecSql(db, "INSERT INTO docs(docs) VALUES ('integrity-check');");
    ExecSql(db, "INSERT INTO docs(docs, rank) VALUES ('integrity-check', 1);");

    // Positive merge(+100) with 3 < usermerge(4) does not merge; negative merge(-100) forces merge.
    ExecSql(db, "INSERT INTO docs(docs, rank) VALUES ('merge', 100);");
    EXPECT_EQ(QueryIntCol(db, "SELECT count(DISTINCT segid) FROM docs_idx;"),
              (std::vector<std::int64_t>{3}));
    ExecSql(db, "INSERT INTO docs(docs, rank) VALUES ('merge', -100);");
    EXPECT_EQ(QueryIntCol(db, "SELECT count(DISTINCT segid) FROM docs_idx;"),
              (std::vector<std::int64_t>{1}));
    ExecSql(db, "INSERT INTO docs(docs) VALUES ('integrity-check');");

    // Re-enable automerge=3 and trigger automatic level-0 -> level-1 merge across 3 commits.
    ExecSql(db, "INSERT INTO docs(docs, rank) VALUES ('automerge', 3);");
    for (int i = 10; i < 65; ++i) {
      ExecSql(db, "INSERT INTO docs(rowid, title, body) VALUES (" + std::to_string(i) +
                      ", 'common common common', 'payload" + std::to_string(i) + "');");
    }
    ExecSql(db, "INSERT INTO docs(docs) VALUES ('optimize');");
    EXPECT_EQ(QueryIntCol(db, "SELECT count(DISTINCT segid) FROM docs_idx;"),
              (std::vector<std::int64_t>{1}));
    // DLIDX pages (bit 36 set) must be present for the multi-page 'common' doclist at pgsz=48.
    EXPECT_GT(QueryIntCol(
                  db, "SELECT count(*) FROM docs_data WHERE id > 10 AND ((id >> 36) & 1) = 1;")[0],
              0);
    ExecSql(db, "INSERT INTO docs(docs, rank) VALUES ('integrity-check', 1);");
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  }

  // Reopen from disk and verify binary decoding, corruption detection, and rebuild recovery!
  {
    auto reopened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(reopened.has_value());
    WriteSession& db = *reopened;

    EXPECT_EQ(QueryIntCol(db, "SELECT count(*) FROM docs WHERE docs MATCH 'common';"),
              (std::vector<std::int64_t>{55}));
    ExecSql(db, "INSERT INTO docs(docs, rank) VALUES ('integrity-check', 1);");

    // Tampering with docs_docsize must be detected by integrity-check.
    ExecSql(db, "UPDATE docs_docsize SET sz = X'0909' WHERE id = 1;");
    {
      auto bad_ic = db.Prepare(Utf8View{"INSERT INTO docs(docs) VALUES ('integrity-check');"});
      ASSERT_TRUE(bad_ic.has_value());
      ASSERT_TRUE(bad_ic->statement.has_value());
      auto st = bad_ic->statement->Step();
      ASSERT_FALSE(st.has_value());
      EXPECT_EQ(st.error().code(), ErrorCode::Corruption);
      [[maybe_unused]] const Status fin = bad_ic->statement->Finalize();
    }

    // Tampering with docs_data structure record (id=10) must fail MATCH and integrity-check,
    // yet 'rebuild' recovers the entire index cleanly!
    ExecSql(db, "UPDATE docs_data SET block = X'dead' WHERE id = 10;");
    {
      auto bad_q = db.Prepare(Utf8View{"SELECT rowid FROM docs WHERE docs MATCH 'common';"});
      ASSERT_TRUE(bad_q.has_value());
      ASSERT_TRUE(bad_q->statement.has_value());
      auto st = bad_q->statement->Step();
      ASSERT_FALSE(st.has_value());
      EXPECT_EQ(st.error().code(), ErrorCode::Corruption);
      [[maybe_unused]] const Status fin = bad_q->statement->Finalize();
    }
    ExecSql(db, "INSERT INTO docs(docs) VALUES ('rebuild');");
    ExecSql(db, "INSERT INTO docs(docs, rank) VALUES ('integrity-check', 1);");
    EXPECT_EQ(QueryIntCol(db, "SELECT count(*) FROM docs WHERE docs MATCH 'common';"),
              (std::vector<std::int64_t>{55}));
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  }
}

TEST(Fts5Test, ContentlessExternalContentDetailModesColumnsizeAndPrefix) {
  ScopedTempDb tmp{"modes"};
  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value());
    WriteSession& db = *opened;

    // 1. Contentless table (content=''): NO _content shadow table; search works purely from _data!
    ExecSql(db,
            "CREATE VIRTUAL TABLE cl USING fts5(title, body, content='');"
            "INSERT INTO cl(rowid, title, body) VALUES"
            "  (1, 'hello world', 'binary segment test'),"
            "  (2, 'hello engine', 'contentless bm25');");
    EXPECT_TRUE(QueryRows(db, "SELECT name FROM sqlite_master WHERE name = 'cl_content';").empty());
    const auto cl_match = QueryRows(
        db, "SELECT rowid, title, bm25(cl) FROM cl WHERE cl MATCH 'hello' ORDER BY rowid;");
    ASSERT_EQ(cl_match.size(), 2U);
    EXPECT_EQ(*cl_match[0][0].integer_value(), 1);
    EXPECT_EQ(cl_match[0][1].type(), SqlValueType::Null);
    EXPECT_LT(*cl_match[0][2].real_value(), 0.0);

    // Regular DELETE / UPDATE / rebuild rejected on contentless; 'delete' & 'delete-all' succeed.
    for (const std::string_view bad_sql : {
             std::string_view{"DELETE FROM cl WHERE rowid = 1;"},
             std::string_view{"UPDATE cl SET title = 'x' WHERE rowid = 1;"},
             std::string_view{"INSERT INTO cl(cl) VALUES ('rebuild');"},
         }) {
      auto p = db.Prepare(Utf8View{bad_sql});
      if (p.has_value() && p->statement.has_value()) {
        EXPECT_FALSE(p->statement->Step().has_value()) << bad_sql;
        [[maybe_unused]] const Status fin = p->statement->Finalize();
      }
    }
    ExecSql(db,
            "INSERT INTO cl(cl, rowid, title, body) VALUES('delete', 1, 'hello world', 'binary "
            "segment test');"
            "INSERT INTO cl(cl) VALUES('integrity-check');");
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM cl WHERE cl MATCH 'hello';"),
              (std::vector<std::int64_t>{2}));

    // 2. External content table (content='base', content_rowid='doc_id').
    ExecSql(db,
            "CREATE TABLE base(doc_id INTEGER PRIMARY KEY, title TEXT, body TEXT);"
            "INSERT INTO base VALUES (10, 'Ext Title', 'external content search');"
            "INSERT INTO base VALUES (20, 'Second', 'external rebuild test');"
            "CREATE VIRTUAL TABLE ext USING fts5(title, body, content='base', "
            "content_rowid='doc_id');"
            "INSERT INTO ext(ext) VALUES ('rebuild');"
            "INSERT INTO ext(ext) VALUES ('integrity-check');");
    EXPECT_TRUE(
        QueryRows(db, "SELECT name FROM sqlite_master WHERE name = 'ext_content';").empty());
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM ext WHERE ext MATCH 'external' ORDER BY rowid;"),
              (std::vector<std::int64_t>{10, 20}));
    const auto ext_hl =
        QueryRows(db, "SELECT highlight(ext, 1, '[', ']') FROM ext WHERE ext MATCH 'search';");
    ASSERT_EQ(ext_hl.size(), 1U);
    EXPECT_EQ(ext_hl[0][0].text_value()->bytes(), "external content [search]");

    // 3. detail=column, detail=none, columnsize=0, prefix='2 3'.
    ExecSql(db,
            "CREATE VIRTUAL TABLE dcol USING fts5(a, b, detail=column);"
            "INSERT INTO dcol(rowid, a, b) VALUES (1, 'hello world', 'foo'), (2, 'foo', 'hello');"
            "CREATE VIRTUAL TABLE dnone USING fts5(a, b, detail=none, columnsize=0);"
            "INSERT INTO dnone(rowid, a, b) VALUES (1, 'hello world', 'foo');"
            "CREATE VIRTUAL TABLE pref USING fts5(a, prefix='2 3');"
            "INSERT INTO pref(rowid, a) VALUES (1, 'caf\xC3\xA9 "
            "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9Etest');");
    EXPECT_TRUE(
        QueryRows(db, "SELECT name FROM sqlite_master WHERE name = 'dnone_docsize';").empty());
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM dcol WHERE dcol MATCH 'a:hello';"),
              (std::vector<std::int64_t>{1}));
    // Phrase queries rejected on detail=column; column filters rejected on detail=none.
    for (const std::string_view bad_q : {
             std::string_view{"SELECT rowid FROM dcol WHERE dcol MATCH '\"hello world\"';"},
             std::string_view{"SELECT rowid FROM dnone WHERE dnone MATCH 'a:hello';"},
         }) {
      auto p = db.Prepare(Utf8View{bad_q});
      ASSERT_TRUE(p.has_value());
      ASSERT_TRUE(p->statement.has_value());
      EXPECT_FALSE(p->statement->Step().has_value()) << bad_q;
      [[maybe_unused]] const Status fin = p->statement->Finalize();
    }
    ExecSql(db,
            "INSERT INTO dcol(dcol) VALUES('integrity-check');"
            "INSERT INTO dnone(dnone) VALUES('integrity-check');"
            "INSERT INTO pref(pref) VALUES('integrity-check');");

    // contentless_delete=1 is cleanly rejected rather than writing incompatible bytes.
    {
      auto p = db.Prepare(
          Utf8View{"CREATE VIRTUAL TABLE cd USING fts5(a, content='', contentless_delete=1);"});
      if (p.has_value() && p->statement.has_value()) {
        EXPECT_FALSE(p->statement->Step().has_value());
        [[maybe_unused]] const Status fin = p->statement->Finalize();
      }
    }
  }

  // Reopen from disk and verify contentless, external, detail=column, detail=none, prefix!
  {
    auto reopened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(reopened.has_value());
    WriteSession& db = *reopened;

    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM cl WHERE cl MATCH 'contentless';"),
              (std::vector<std::int64_t>{2}));
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM cl;"), (std::vector<std::int64_t>{2}));
    ExecSql(db, "INSERT INTO cl(cl) VALUES('delete-all');");
    EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM cl WHERE cl MATCH 'contentless';").empty());
    ExecSql(db, "INSERT INTO cl(cl) VALUES('integrity-check');");

    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM ext WHERE ext MATCH 'rebuild';"),
              (std::vector<std::int64_t>{20}));
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM dcol WHERE dcol MATCH 'b:hello';"),
              (std::vector<std::int64_t>{2}));
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM dnone WHERE dnone MATCH 'hello';"),
              (std::vector<std::int64_t>{1}));
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM pref WHERE pref MATCH 'caf*';"),
              (std::vector<std::int64_t>{1}));
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  }
}

TEST(Fts5Test, WalModeVacuumAndSavepointsPreserveBinaryFts5Segments) {
  ScopedTempDb tmp{"wal-vac"};
  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value());
    WriteSession& db = *opened;

    ExecSql(db,
            "PRAGMA journal_mode = WAL;"
            "CREATE VIRTUAL TABLE docs USING fts5(title, body, prefix='2');"
            "BEGIN;"
            "INSERT INTO docs(rowid, title, body) VALUES (1, 'keep', 'alpha beta');"
            "SAVEPOINT sp1;"
            "INSERT INTO docs(rowid, title, body) VALUES (2, 'discard', 'gamma delta');"
            "ROLLBACK TO sp1;"
            "RELEASE sp1;"
            "INSERT INTO docs(rowid, title, body) VALUES (3, 'also_keep', 'alpha omega');"
            "COMMIT;");
    // Single explicit transaction must have flushed exactly ONE Level-0 segment.
    EXPECT_EQ(QueryIntCol(db, "SELECT count(DISTINCT segid) FROM docs_idx;"),
              (std::vector<std::int64_t>{1}));
    ExecSql(db,
            "INSERT INTO docs(rowid, title, body) VALUES (4, 'seg2', 'beta second');"
            "VACUUM;"
            "INSERT INTO docs(docs, rank) VALUES ('integrity-check', 1);");
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  }

  {
    auto reopened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(reopened.has_value());
    WriteSession& db = *reopened;
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'alpha' ORDER BY rowid;"),
              (std::vector<std::int64_t>{1, 3}));
    EXPECT_TRUE(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'gamma';").empty());
    EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM docs WHERE docs MATCH 'beta' ORDER BY rowid;"),
              (std::vector<std::int64_t>{1, 4}));
    ExecSql(db, "INSERT INTO docs(docs, rank) VALUES ('integrity-check', 1);");
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");

    // Collision with ANY of the 5 FTS5 shadow table suffixes fails cleanly.
    for (const std::string_view suffix : {"_data", "_idx", "_docsize", "_config"}) {
      const std::string tbl = "col" + std::string{suffix};
      ExecSql(db, "CREATE TABLE " + tbl + "(x INT);");
      auto p = db.Prepare(Utf8View{"CREATE VIRTUAL TABLE col USING fts5(a);"});
      ASSERT_TRUE(p.has_value());
      ASSERT_TRUE(p->statement.has_value());
      EXPECT_FALSE(p->statement->Step().has_value()) << suffix;
      [[maybe_unused]] const Status fin = p->statement->Finalize();
      ExecSql(db, "DROP TABLE " + tbl + ";");
    }

    // Empty-token document updates averages without emitting an empty segment or %_idx row.
    ExecSql(db,
            "CREATE VIRTUAL TABLE emp USING fts5(a, b);"
            "INSERT INTO emp(rowid, a, b) VALUES (1, '', '');"
            "INSERT INTO emp(emp, rank) VALUES ('integrity-check', 1);");
    EXPECT_TRUE(QueryIntCol(db, "SELECT segid FROM emp_idx;").empty());

    // Interleaved FTS5 + regular external-table write inside BEGIN...COMMIT stays synced after
    // COMMIT.
    ExecSql(db,
            "CREATE TABLE ext_base(id INTEGER PRIMARY KEY, body TEXT);"
            "CREATE VIRTUAL TABLE ext_fts USING fts5(body, content='ext_base', content_rowid='id');"
            "BEGIN;"
            "INSERT INTO ext_fts(rowid, body) VALUES (5, 'interleaved token');"
            "INSERT INTO ext_base(id, body) VALUES (5, 'interleaved token');"
            "COMMIT;");
    const auto ext_rows =
        QueryRows(db, "SELECT rowid, body FROM ext_fts WHERE ext_fts MATCH 'interleaved';");
    ASSERT_EQ(ext_rows.size(), 1U);
    EXPECT_EQ(*ext_rows[0][0].integer_value(), 5);
    EXPECT_EQ(ext_rows[0][1].text_value()->bytes(), "interleaved token");
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  }
}

TEST(Fts5Test, ReviewerP0RegressionsPrefixHighlightNullScanAndExternalContent) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  // P0-3: Multiple prefix= directives append rather than overwrite.
  ExecSql(db,
          "CREATE VIRTUAL TABLE mp USING fts5(a, prefix=2, prefix=3);"
          "INSERT INTO mp(rowid, a) VALUES (1, 'hello world');"
          "INSERT INTO mp(mp, rank) VALUES ('integrity-check', 1);");
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM mp WHERE mp MATCH 'he*';"),
            (std::vector<std::int64_t>{1}));
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM mp WHERE mp MATCH 'hel*';"),
            (std::vector<std::int64_t>{1}));

  // P0-6: highlight() / snippet() return NULL on content='' & NULL columns, and highlight properly
  // on detail=column and detail=none!
  ExecSql(db,
          "CREATE VIRTUAL TABLE cl USING fts5(a, b, content='');"
          "INSERT INTO cl(rowid, a, b) VALUES (1, 'hello', 'world');"
          "CREATE VIRTUAL TABLE nt USING fts5(a, b);"
          "INSERT INTO nt(rowid, a, b) VALUES (1, NULL, 'hello world');"
          "CREATE VIRTUAL TABLE dc USING fts5(a, b, detail=column);"
          "INSERT INTO dc(rowid, a, b) VALUES (1, 'hello world', 'foo');"
          "CREATE VIRTUAL TABLE dn USING fts5(a, b, detail=none);"
          "INSERT INTO dn(rowid, a, b) VALUES (1, 'hello world', 'foo');");
  const auto cl_hl =
      QueryRows(db,
                "SELECT highlight(cl, 0, '[', ']'), snippet(cl, 0, '[', ']', '...', 5), "
                "snippet(cl, -1, '[', ']', '...', 5) FROM cl WHERE cl MATCH 'hello';");
  ASSERT_EQ(cl_hl.size(), 1U);
  EXPECT_EQ(cl_hl[0][0].type(), SqlValueType::Null);
  EXPECT_EQ(cl_hl[0][1].type(), SqlValueType::Null);
  EXPECT_EQ(cl_hl[0][2].type(), SqlValueType::Null);

  const auto nt_hl =
      QueryRows(db,
                "SELECT highlight(nt, 0, '[', ']'), highlight(nt, 1, '[', ']'), "
                "snippet(nt, 0, '[', ']', '...', 5), snippet(nt, -1, '[', ']', '...', 5) "
                "FROM nt WHERE nt MATCH 'hello';");
  ASSERT_EQ(nt_hl.size(), 1U);
  EXPECT_EQ(nt_hl[0][0].type(), SqlValueType::Null);
  EXPECT_EQ(nt_hl[0][1].text_value()->bytes(), "[hello] world");
  EXPECT_EQ(nt_hl[0][2].type(), SqlValueType::Null);
  EXPECT_EQ(nt_hl[0][3].text_value()->bytes(), "[hello] world");

  EXPECT_EQ(QueryRows(db, "SELECT highlight(dc, 0, '[', ']') FROM dc WHERE dc MATCH 'hello';")[0][0]
                .text_value()
                ->bytes(),
            "[hello] world");
  EXPECT_EQ(QueryRows(db, "SELECT highlight(dn, 0, '[', ']') FROM dn WHERE dn MATCH 'hello';")[0][0]
                .text_value()
                ->bytes(),
            "[hello] world");

  // P0-7: Non-MATCH scan on content='', columnsize=0 returns error; MATCH succeeds.
  ExecSql(db,
          "CREATE VIRTUAL TABLE cl0 USING fts5(a, content='', columnsize=0);"
          "INSERT INTO cl0(rowid, a) VALUES (1, 'hello');");
  for (const std::string_view bad_scan : {
           std::string_view{"SELECT rowid FROM cl0;"},
           std::string_view{"SELECT rowid FROM cl0 WHERE rowid = 1;"},
       }) {
    auto p = db.Prepare(Utf8View{bad_scan});
    ASSERT_TRUE(p.has_value());
    ASSERT_TRUE(p->statement.has_value());
    EXPECT_FALSE(p->statement->Step().has_value()) << bad_scan;
    [[maybe_unused]] const Status fin = p->statement->Finalize();
  }
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM cl0 WHERE cl0 MATCH 'hello';"),
            (std::vector<std::int64_t>{1}));

  // P0-8: Both touched external-content refresh AND untouched FTS5 reload work inside BEGIN!
  ExecSql(db,
          "CREATE TABLE base_tx(id INTEGER PRIMARY KEY, body TEXT);"
          "CREATE VIRTUAL TABLE ext_tx USING fts5(body, content='base_tx', content_rowid='id');"
          "BEGIN;"
          "INSERT INTO ext_tx(rowid, body) VALUES (1, 'hello');"
          "INSERT INTO base_tx VALUES (1, 'hello');");
  const auto in_tx = QueryRows(db, "SELECT rowid, body FROM ext_tx WHERE ext_tx MATCH 'hello';");
  ASSERT_EQ(in_tx.size(), 1U);
  EXPECT_EQ(*in_tx[0][0].integer_value(), 1);
  EXPECT_EQ(in_tx[0][1].text_value()->bytes(), "hello");
  ExecSql(db,
          "INSERT INTO ext_tx(ext_tx) VALUES ('rebuild');"
          "COMMIT;"
          "INSERT INTO ext_tx(ext_tx) VALUES ('integrity-check');");
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM ext_tx WHERE ext_tx MATCH 'hello';"),
            (std::vector<std::int64_t>{1}));

  ExecSql(db,
          "CREATE VIRTUAL TABLE t1 USING fts5(a);"
          "CREATE VIRTUAL TABLE t2 USING fts5(a);"
          "INSERT INTO t2(rowid, a) VALUES (1, 'two');"
          "BEGIN;"
          "INSERT INTO t1 VALUES ('touch_t1');"
          "UPDATE t2_data SET block = X'dead' WHERE id = 10;");
  {
    auto bad_t2 = db.Prepare(Utf8View{"SELECT rowid FROM t2 WHERE t2 MATCH 'two';"});
    ASSERT_TRUE(bad_t2.has_value());
    ASSERT_TRUE(bad_t2->statement.has_value());
    auto st = bad_t2->statement->Step();
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code(), ErrorCode::Corruption);
    [[maybe_unused]] const Status fin = bad_t2->statement->Finalize();
  }
  ExecSql(db, "ROLLBACK;");

  // P0-9: External content supports ALTER TABLE ADD COLUMN DEFAULT, WITHOUT ROWID, and VIEWs!
  ExecSql(db,
          "CREATE TABLE ext_def(id INTEGER PRIMARY KEY, a TEXT);"
          "INSERT INTO ext_def VALUES (1, 'hello');"
          "ALTER TABLE ext_def ADD COLUMN b TEXT DEFAULT 'defaultword';"
          "CREATE VIRTUAL TABLE f_def USING fts5(a, b, content='ext_def', content_rowid='id');"
          "INSERT INTO f_def(f_def) VALUES ('rebuild');"
          "INSERT INTO f_def(f_def) VALUES ('integrity-check');");
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM f_def WHERE f_def MATCH 'defaultword';"),
            (std::vector<std::int64_t>{1}));

  ExecSql(db,
          "CREATE TABLE ext_wr(id INTEGER PRIMARY KEY, a TEXT) WITHOUT ROWID;"
          "INSERT INTO ext_wr VALUES (7, 'withoutrowidword');"
          "CREATE VIRTUAL TABLE f_wr USING fts5(a, content='ext_wr', content_rowid='id');"
          "INSERT INTO f_wr(f_wr) VALUES ('rebuild');"
          "INSERT INTO f_wr(f_wr) VALUES ('integrity-check');");
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM f_wr WHERE f_wr MATCH 'withoutrowidword';"),
            (std::vector<std::int64_t>{7}));

  ExecSql(db,
          "CREATE VIEW ext_v AS SELECT id, a FROM ext_def;"
          "CREATE VIRTUAL TABLE f_view USING fts5(a, content='ext_v', content_rowid='id');"
          "INSERT INTO f_view(f_view) VALUES ('rebuild');"
          "INSERT INTO f_view(f_view) VALUES ('integrity-check');");
  EXPECT_EQ(QueryIntCol(db, "SELECT rowid FROM f_view WHERE f_view MATCH 'hello';"),
            (std::vector<std::int64_t>{1}));

  // View without content_rowid errors cleanly on rebuild yet DROP TABLE succeeds.
  ExecSql(db, "CREATE VIRTUAL TABLE f_view_bad USING fts5(a, content='ext_v');");
  {
    auto p = db.Prepare(Utf8View{"INSERT INTO f_view_bad(f_view_bad) VALUES ('rebuild');"});
    ASSERT_TRUE(p.has_value());
    ASSERT_TRUE(p->statement.has_value());
    EXPECT_FALSE(p->statement->Step().has_value());
    [[maybe_unused]] const Status fin = p->statement->Finalize();
  }
  ExecSql(db, "DROP TABLE f_view_bad;");

  // P0-R2-1: Unrelated autocommit FTS5 write while another FTS5 table has an open cursor must NOT
  // falsely stamp the open-cursor table as synced, so it reloads cleanly once its cursor closes.
  {
    ExecSql(db,
            "CREATE TABLE base_oc(id INTEGER PRIMARY KEY, body TEXT);"
            "INSERT INTO base_oc VALUES (1, 'one'), (2, 'two');"
            "CREATE VIRTUAL TABLE t1_oc USING fts5(a);"
            "CREATE VIRTUAL TABLE ext_oc USING fts5(body, content='base_oc', content_rowid='id');"
            "INSERT INTO ext_oc(ext_oc) VALUES ('rebuild');");
    auto scan = db.Prepare(Utf8View{"SELECT rowid, body FROM ext_oc ORDER BY rowid;"});
    ASSERT_TRUE(scan.has_value());
    ASSERT_TRUE(scan->statement.has_value());
    auto first = scan->statement->Step();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(*first, WriteStep::Row);
    // While ext_oc's cursor is open, mutate base_oc AND do an unrelated autocommit write on t1_oc.
    ExecSql(db,
            "UPDATE base_oc SET body = 'UPDATED' WHERE id = 2;"
            "INSERT INTO t1_oc VALUES ('unrelated');");
    // Finish & finalize ext_oc's open cursor.
    while (true) {
      auto st = scan->statement->Step();
      ASSERT_TRUE(st.has_value());
      if (*st == WriteStep::Done) {
        break;
      }
    }
    EXPECT_TRUE(scan->statement->Finalize().has_value());
    // Now ext_oc must reload and reflect the UPDATED row from base_oc!
    const auto after = QueryRows(db, "SELECT rowid, body FROM ext_oc WHERE rowid = 2;");
    ASSERT_EQ(after.size(), 1U);
    EXPECT_EQ(*after[0][0].integer_value(), 2);
    EXPECT_EQ(after[0][1].text_value()->bytes(), "UPDATED");
  }

  EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
}

TEST(Fts5Test, FlatArenaEvaluatorGallopingBm25AndOrdinaryTableFastStepReset) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  ExecSql(db,
          "CREATE TABLE kv(id INTEGER PRIMARY KEY, val TEXT NOT NULL);"
          "CREATE VIRTUAL TABLE docs USING fts5(title, body);");
  ExecSql(db, "BEGIN;");
  for (int i = 1; i <= 120; ++i) {
    ExecSql(db, "INSERT INTO kv VALUES (" + std::to_string(i) + ", 'v" + std::to_string(i) + "');");
    std::string title = (i % 15 == 0) ? "raretitle" : "common";
    std::string body = "alpha ";
    if (i % 2 == 0) {
      body += "beta ";
    }
    if (i % 3 == 0) {
      body += "gamma ";
    }
    if (i % 5 == 0) {
      body += "delta ";
    }
    ExecSql(db, "INSERT INTO docs(rowid, title, body) VALUES (" + std::to_string(i) + ", '" +
                    title + "', '" + body + "');");
  }
  ExecSql(db, "COMMIT;");

  // Asymmetric AND (galloping intersection >= 8x ratio), OR, NOT, NEAR, bm25() with default &
  // custom weights, plus lazy rank vs ORDER BY rank.
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT rowid FROM docs WHERE docs MATCH 'raretitle AND alpha' "
                        "ORDER BY rowid;"),
            (std::vector<std::int64_t>{15, 30, 45, 60, 75, 90, 105, 120}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT rowid FROM docs WHERE docs MATCH 'raretitle AND (beta OR delta) "
                        "NOT gamma' ORDER BY rowid;"),
            (std::vector<std::int64_t>{}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT rowid FROM docs WHERE docs MATCH 'raretitle AND (beta OR gamma)' "
                        "ORDER BY rowid;"),
            (std::vector<std::int64_t>{15, 30, 45, 60, 75, 90, 105, 120}));
  EXPECT_EQ(QueryIntCol(db,
                        "SELECT rowid FROM docs WHERE docs MATCH 'NEAR(alpha delta, 3)' "
                        "AND rowid <= 15 ORDER BY rowid;"),
            (std::vector<std::int64_t>{5, 10, 15}));

  const auto bm25_rows =
      QueryRows(db,
                "SELECT rowid, bm25(docs), rank, bm25(docs, 2.0, 0.5) FROM docs "
                "WHERE docs MATCH 'raretitle AND alpha' ORDER BY bm25(docs), rowid LIMIT 3;");
  ASSERT_EQ(bm25_rows.size(), 3U);
  for (const auto& row : bm25_rows) {
    ASSERT_TRUE(row[1].real_value().has_value());
    ASSERT_TRUE(row[2].real_value().has_value());
    ASSERT_TRUE(row[3].real_value().has_value());
    EXPECT_NEAR(*row[1].real_value(), *row[2].real_value(), 1e-12);
    EXPECT_LT(*row[3].real_value(), 0.0);
  }

  // Ordinary table statements MUST still execute via TryStepFast and TryResetFast(from Row)
  // even while an FTS5 shadow-backed virtual table exists in the same database.
  auto prep = db.Prepare(Utf8View{"SELECT val FROM kv WHERE id = ?1;"});
  ASSERT_TRUE(prep.has_value());
  ASSERT_TRUE(prep->statement.has_value());
  WriteStatement& stmt = *prep->statement;
  for (int i = 1; i <= 20; ++i) {
    ASSERT_TRUE(stmt.TryBindInt64Fast(1U, i));
    WriteStep fast_out = WriteStep::Done;
    std::span<const SqlValue> fast_row{};
    ASSERT_TRUE(stmt.TryStepFast(fast_out, &fast_row));
    ASSERT_EQ(fast_out, WriteStep::Row);
    ASSERT_EQ(fast_row.size(), 1U);
    EXPECT_EQ(fast_row[0].text_value()->bytes(), "v" + std::to_string(i));
    // Reset directly from StatementState::Row without stepping to Done!
    ASSERT_TRUE(stmt.TryResetFast());
    // Resetting an already-Ready statement also stays on TryResetFast.
    ASSERT_TRUE(stmt.TryResetFast());
  }
  EXPECT_TRUE(stmt.Finalize().has_value());

  // Direct SQL write to an FTS5 shadow table via fast path still bumps mutation_generation so the
  // next FTS5 query reloads and detects corruption.
  ExecSql(db, "BEGIN;");
  ExecSql(db, "UPDATE docs_data SET block = X'dead' WHERE id = 10;");
  {
    auto bad = db.Prepare(Utf8View{"SELECT rowid FROM docs WHERE docs MATCH 'alpha';"});
    ASSERT_TRUE(bad.has_value());
    ASSERT_TRUE(bad->statement.has_value());
    auto st = bad->statement->Step();
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code(), ErrorCode::Corruption);
    [[maybe_unused]] const Status fin = bad->statement->Finalize();
  }
  ExecSql(db, "ROLLBACK;");

  // Regression: multi-column FTS5 doc with >=2 non-TEXT values (Integer/Real) must not dangle
  // string_view references during EncodeFts5MatchDescriptor (bm25 / highlight / snippet).
  ExecSql(db,
          "CREATE VIRTUAL TABLE num_fts USING fts5(a, b, c);"
          "INSERT INTO num_fts(rowid, a, b, c) VALUES (1, 100, 200.5, 300);");
  const auto num_rows =
      QueryRows(db,
                "SELECT rowid, bm25(num_fts), highlight(num_fts, 0, '[', ']'), "
                "highlight(num_fts, 1, '[', ']'), highlight(num_fts, 2, '[', ']') "
                "FROM num_fts WHERE num_fts MATCH '100 AND 200 AND 300';");
  ASSERT_EQ(num_rows.size(), 1U);
  EXPECT_EQ(*num_rows[0][0].integer_value(), 1);
  EXPECT_TRUE(num_rows[0][1].real_value().has_value());
  EXPECT_EQ(num_rows[0][2].text_value()->bytes(), "[100]");
  EXPECT_EQ(num_rows[0][3].text_value()->bytes(), "[200].5");
  EXPECT_EQ(num_rows[0][4].text_value()->bytes(), "[300]");

  // Regression: snapshot-free statement failing during TryStepFast must NOT be skipped by
  // WriteStatement::TryResetFast() when lifecycle is still Ready; Reset() must restore VM cleanly.
  {
    auto p = db.Prepare(Utf8View{"SELECT json_extract(?1, '$.a');"});
    ASSERT_TRUE(p.has_value());
    ASSERT_TRUE(p->statement.has_value());
    WriteStatement& s = *p->statement;
    ASSERT_TRUE(s.TryBindTextFast(1U, "{bad json"));
    WriteStep out = WriteStep::Done;
    EXPECT_FALSE(s.TryStepFast(out));
    // Reset() must detect dirty VM (pending_fast_error_ / attached context) and fully reset it.
    ASSERT_TRUE(s.Reset().has_value());
    ASSERT_TRUE(s.TryBindTextFast(1U, "{\"a\":42}"));
    auto st = s.Step();
    ASSERT_TRUE(st.has_value());
    ASSERT_EQ(*st, WriteStep::Row);
    EXPECT_EQ(*s.row()[0].integer_value(), 42);
    ASSERT_TRUE(s.Reset().has_value());
    EXPECT_TRUE(s.Finalize().has_value());
  }

  EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
}

TEST(Fts5Test, UnrelatedTableWritesSkipShadowReloadsWhileShadowAndExternalContentWritesReload) {
  struct CountingShadowCursor final : VirtualTableCursor {
    bool done = false;
    std::int64_t val = 0;
    explicit CountingShadowCursor(std::int64_t v) : val(v) {}
    Status Filter(int, std::string_view, std::span<const SqlValue>) override {
      done = false;
      return {};
    }
    Status Next() override {
      done = true;
      return {};
    }
    bool Eof() const noexcept override { return done; }
    Result<SqlValue> Column(std::size_t) override { return SqlValue::Integer(val); }
    Result<std::int64_t> Rowid() override { return 1; }
  };

  struct CountingShadowTable final : VirtualTable {
    std::string shadow_name;
    VirtualTableSchema vschema;
    std::shared_ptr<int> load_count;
    std::int64_t last_loaded = 0;

    CountingShadowTable(std::string_view table_name, std::shared_ptr<int> counter)
        : shadow_name(std::string{table_name} + "_data"), load_count(std::move(counter)) {
      vschema = *ParseVirtualTableSchemaSql("CREATE TABLE x(v INTEGER)");
    }
    const VirtualTableSchema& schema() const noexcept override { return vschema; }
    Status BestIndex(VirtualTableIndexInfo&) override { return {}; }
    Result<std::unique_ptr<VirtualTableCursor>> OpenCursor() override {
      return std::make_unique<CountingShadowCursor>(last_loaded);
    }
    bool uses_shadow_tables() const noexcept override { return true; }
    VirtualTableShadowPersistence shadow_persistence() const override {
      VirtualTableShadowPersistence p{};
      p.uses_shadow_tables = true;
      p.primary_shadow_table = shadow_name;
      VirtualTableShadowTableSpec spec{};
      spec.name = shadow_name;
      spec.create_sql = "CREATE TABLE \"" + shadow_name + "\"(id INTEGER PRIMARY KEY, v INTEGER)";
      spec.column_count = 1U;
      p.tables.push_back(std::move(spec));
      return p;
    }
    Status LoadPersistedShadowState(const VirtualTableShadowSnapshot& snap) override {
      ++(*load_count);
      last_loaded = 0;
      if (!snap.tables.empty() && !snap.tables[0].rows.empty() &&
          !snap.tables[0].rows.back().columns.empty()) {
        last_loaded = snap.tables[0].rows.back().columns[0].integer_value().value_or(0);
      }
      return {};
    }
  };

  struct CountingShadowModule final : VirtualTableModule {
    std::shared_ptr<int> load_count;
    explicit CountingShadowModule(std::shared_ptr<int> counter) : load_count(std::move(counter)) {}
    std::string_view name() const noexcept override { return "counting_shadow"; }
    Result<std::shared_ptr<VirtualTable>> Create(std::string_view, std::string_view table_name,
                                                 std::span<const std::string_view>) override {
      return std::make_shared<CountingShadowTable>(table_name, load_count);
    }
    Result<std::shared_ptr<VirtualTable>> Connect(std::string_view, std::string_view table_name,
                                                  std::span<const std::string_view>) override {
      return std::make_shared<CountingShadowTable>(table_name, load_count);
    }
  };

  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  auto load_count = std::make_shared<int>(0);
  ASSERT_TRUE(db.RegisterVirtualTableModule(std::make_shared<CountingShadowModule>(load_count))
                  .has_value());

  ExecSql(db,
          "CREATE TABLE oltp(id INTEGER PRIMARY KEY, v TEXT);"
          "CREATE VIRTUAL TABLE cs USING counting_shadow;");
  // Prime initial sync.
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 0);
  const int baseline_loads = *load_count;

  // Unrelated OLTP writes (autocommit + explicit transaction + UPSERT + TableScan DELETE) must NOT
  // reload cs.
  ExecSql(db,
          "INSERT INTO oltp VALUES (1, 'a'), (2, 'b'), (4, 'd');"
          "UPDATE oltp SET v = 'a2' WHERE id = 1;"
          "INSERT INTO oltp VALUES (1, 'a3') ON CONFLICT(id) DO UPDATE SET v = excluded.v;"
          "DELETE FROM oltp WHERE id = 2;"
          "DELETE FROM oltp WHERE v = 'd';");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 0);
  EXPECT_EQ(*load_count, baseline_loads);

  ExecSql(db,
          "BEGIN;"
          "INSERT INTO oltp VALUES (3, 'c');"
          "UPDATE oltp SET v = 'c2' WHERE id = 3;"
          "DELETE FROM oltp;"
          "COMMIT;");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 0);
  EXPECT_EQ(*load_count, baseline_loads);

  // Direct write to cs_data (the shadow table) MUST reload cs immediately.
  ExecSql(db, "INSERT INTO cs_data VALUES (1, 42);");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 42);
  EXPECT_EQ(*load_count, baseline_loads + 1);

  // Unrelated OLTP write after shadow write still causes zero reloads.
  ExecSql(db, "INSERT INTO oltp VALUES (10, 'z'); UPDATE oltp SET v = 'z2' WHERE id = 10;");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 42);
  EXPECT_EQ(*load_count, baseline_loads + 1);

  // Unrelated StepTriggered writes (WITHOUT ROWID, UPSERT, RETURNING, UPDATE ... FROM, TEMP table)
  // must ALSO skip shadow reloads while direct triggered/UPSERT/RETURNING/INSTEAD OF writes reload.
  ExecSql(db,
          "CREATE TABLE wr_oltp(k TEXT PRIMARY KEY, v INT) WITHOUT ROWID;"
          "CREATE TABLE expr_oltp(id INTEGER PRIMARY KEY, name TEXT, bal INT);"
          "CREATE INDEX idx_expr_oltp_low ON expr_oltp(lower(name));"
          "CREATE INDEX idx_expr_oltp_hi ON expr_oltp(bal) WHERE bal >= 50;"
          "CREATE TEMP TABLE cs_data(id INTEGER PRIMARY KEY, v INT);");
  // Prime after DDL (DDL bumps shadow_vtab_mutation_generation once).
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 42);
  const int after_ddl_loads = *load_count;
  ExecSql(db,
          "INSERT INTO wr_oltp VALUES ('k1', 1);"
          "INSERT INTO wr_oltp VALUES ('k1', 2) ON CONFLICT(k) DO UPDATE SET v = excluded.v + 1;"
          "DELETE FROM wr_oltp WHERE k = 'k1';"
          "INSERT INTO expr_oltp VALUES (1, 'Alice', 100);"
          "UPDATE expr_oltp SET bal = src.delta FROM (SELECT 1 AS id, 250 AS delta) src "
          "  WHERE expr_oltp.id = src.id;"
          "INSERT INTO expr_oltp VALUES (1, 'Carol', 300) "
          "  ON CONFLICT(id) DO UPDATE SET bal = excluded.bal;"
          "INSERT INTO temp.cs_data VALUES (1, 999);"
          "DELETE FROM expr_oltp WHERE id = 1;");
  EXPECT_EQ(*QueryRows(db, "INSERT INTO expr_oltp VALUES (2, 'Dan', 80) RETURNING id;")[0][0]
                 .integer_value(),
            2);
  EXPECT_EQ(*QueryRows(db, "INSERT INTO temp.cs_data VALUES (2, 888) RETURNING id;")[0][0]
                 .integer_value(),
            2);
  // Early Reset() and early Finalize() on paused RETURNING over unrelated table still skip reload.
  {
    auto p = db.Prepare(Utf8View{"INSERT INTO wr_oltp VALUES ('r1', 1), ('r2', 2) RETURNING k;"});
    ASSERT_TRUE(p.has_value());
    ASSERT_TRUE(p->statement.has_value());
    ASSERT_EQ(*p->statement->Step(), WriteStep::Row);
    ASSERT_TRUE(p->statement->Reset().has_value());
    ASSERT_TRUE(p->statement->Finalize().has_value());
  }
  {
    auto p = db.Prepare(Utf8View{"INSERT INTO wr_oltp VALUES ('r3', 3), ('r4', 4) RETURNING k;"});
    ASSERT_TRUE(p.has_value());
    ASSERT_TRUE(p->statement.has_value());
    ASSERT_EQ(*p->statement->Step(), WriteStep::Row);
    ASSERT_TRUE(p->statement->Finalize().has_value());
  }
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 42);
  EXPECT_EQ(*load_count, after_ddl_loads);
  ExecSql(db, "DROP TABLE temp.cs_data;");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 42);
  const int after_drop_temp = *load_count;

  // Direct UPSERT / RETURNING write to cs_data MUST reload cs.
  EXPECT_EQ(*QueryRows(db,
                       "INSERT INTO cs_data VALUES (1, 55) "
                       "ON CONFLICT(id) DO UPDATE SET v = excluded.v RETURNING v;")[0][0]
                 .integer_value(),
            55);
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 55);
  EXPECT_EQ(*load_count, after_drop_temp + 1);

  // AFTER INSERT trigger touching cs_data MUST reload cs (prime after CREATE TRIGGER DDL first).
  ExecSql(db,
          "CREATE TRIGGER tr_oltp_touch_cs AFTER INSERT ON oltp BEGIN "
          "  UPDATE cs_data SET v = 66 WHERE id = 1; "
          "END;");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 55);
  const int after_trig_ddl = *load_count;
  ExecSql(db, "INSERT INTO oltp VALUES (11, 'trig');");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 66);
  EXPECT_EQ(*load_count, after_trig_ddl + 1);

  // INSTEAD OF view trigger touching cs_data MUST reload cs.
  ExecSql(db,
          "CREATE VIEW v_cs AS SELECT id, v FROM oltp;"
          "CREATE TRIGGER tr_view_cs INSTEAD OF INSERT ON v_cs BEGIN "
          "  UPDATE cs_data SET v = NEW.v WHERE id = 1; "
          "END;");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 66);
  const int after_view_ddl = *load_count;
  ExecSql(db, "INSERT INTO v_cs VALUES (1, 68);");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 68);
  EXPECT_EQ(*load_count, after_view_ddl + 1);

  ExecSql(db,
          "DROP TRIGGER tr_view_cs;"
          "DROP VIEW v_cs;"
          "DROP TRIGGER tr_oltp_touch_cs;"
          "UPDATE cs_data SET v = 42 WHERE id = 1;");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 42);
  const int before_rb_loads = *load_count;

  // ROLLBACK after modifying shadow table MUST reload cs back to 42.
  ExecSql(db,
          "BEGIN;"
          "UPDATE cs_data SET v = 99 WHERE id = 1;");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 99);
  EXPECT_EQ(*load_count, before_rb_loads + 1);
  ExecSql(db, "ROLLBACK;");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 42);
  EXPECT_EQ(*load_count, before_rb_loads + 2);

  // P0 #3 regression: INSERT OR ROLLBACK transaction-scope rollback MUST invalidate cs so it
  // reloads 42 instead of retaining uncommitted 77.
  ExecSql(db,
          "CREATE TABLE uniq_tbl(id INTEGER PRIMARY KEY);"
          "INSERT INTO uniq_tbl VALUES (1);"
          "BEGIN;"
          "UPDATE cs_data SET v = 77 WHERE id = 1;");
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 77);
  {
    auto p = db.Prepare(Utf8View{"INSERT OR ROLLBACK INTO uniq_tbl VALUES (1);"});
    ASSERT_TRUE(p.has_value());
    ASSERT_TRUE(p->statement.has_value());
    EXPECT_FALSE(p->statement->Step().has_value());
    [[maybe_unused]] const Status fin = p->statement->Finalize();
  }
  EXPECT_EQ(*QueryRows(db, "SELECT v FROM cs;")[0][0].integer_value(), 42);

  // P0 #1 regression: k unrelated writes + autocommit FTS5 insert + k direct shadow writes must
  // NOT collide mutation_generation vs shadow_vtab_mutation_generation and miss reload.
  ExecSql(db,
          "CREATE VIRTUAL TABLE fts_p0 USING fts5(body);"
          "INSERT INTO oltp VALUES (20, 'x');"
          "INSERT INTO oltp VALUES (21, 'y');"
          "INSERT INTO fts_p0(rowid, body) VALUES (1, 'original');"
          "UPDATE fts_p0_content SET c0 = 'v1' WHERE id = 1;"
          "UPDATE fts_p0_content SET c0 = 'v2' WHERE id = 1;");
  EXPECT_EQ(QueryRows(db, "SELECT body FROM fts_p0 WHERE fts_p0 MATCH 'original';")[0][0]
                .text_value()
                ->bytes(),
            "v2");

  // P0 #2 regression (a): vtab mutation + direct shadow write in same transaction + COMMIT.
  ExecSql(db,
          "BEGIN;"
          "INSERT INTO fts_p0(rowid, body) VALUES (2, 'second');"
          "UPDATE fts_p0_content SET c0 = 'mutated_in_tx' WHERE id = 1;"
          "COMMIT;");
  EXPECT_EQ(QueryRows(db, "SELECT body FROM fts_p0 WHERE fts_p0 MATCH 'original';")[0][0]
                .text_value()
                ->bytes(),
            "mutated_in_tx");

  // P0 #2 regression (b): vtab mutation + CREATE INDEX on shadow table in tx + COMMIT + DELETE.
  ExecSql(db,
          "BEGIN;"
          "INSERT INTO fts_p0(rowid, body) VALUES (3, 'third');"
          "CREATE INDEX idx_fts_p0_c0 ON fts_p0_content(c0);"
          "COMMIT;"
          "DELETE FROM fts_p0_content WHERE c0 = 'third';");
  EXPECT_EQ(QueryRows(db, "SELECT body FROM fts_p0 WHERE fts_p0 MATCH 'third';")[0][0].type(),
            SqlValueType::Null);

  // Direct StepTriggered write to WITHOUT ROWID shadow table (fts_p0_config) while no
  // external-content vtab exists MUST reload fts_p0 and detect corruption.
  ExecSql(db, "UPDATE fts_p0_config SET v = 999 WHERE k = 'version';");
  {
    auto bad = db.Prepare(Utf8View{"SELECT body FROM fts_p0 WHERE fts_p0 MATCH 'original';"});
    ASSERT_TRUE(bad.has_value());
    ASSERT_TRUE(bad->statement.has_value());
    auto st = bad->statement->Step();
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code(), ErrorCode::Corruption);
    [[maybe_unused]] const Status fin = bad->statement->Finalize();
  }
  ExecSql(db, "UPDATE fts_p0_config SET v = 4 WHERE k = 'version';");
  EXPECT_EQ(QueryRows(db, "SELECT body FROM fts_p0 WHERE fts_p0 MATCH 'original';")[0][0]
                .text_value()
                ->bytes(),
            "mutated_in_tx");

  // External-content FTS5 table MUST still refresh when its external content table is updated,
  // AND reload direct shadow-table writes after mid-tx SELECT + COMMIT (P0 #2c).
  ExecSql(db,
          "CREATE TABLE ext_src(id INTEGER PRIMARY KEY, body TEXT);"
          "INSERT INTO ext_src VALUES (1, 'hello world');"
          "CREATE VIRTUAL TABLE ext_fts USING fts5(body, content='ext_src', content_rowid='id');"
          "INSERT INTO ext_fts(ext_fts) VALUES('rebuild');");
  EXPECT_EQ(QueryRows(db, "SELECT body FROM ext_fts WHERE ext_fts MATCH 'hello';")[0][0]
                .text_value()
                ->bytes(),
            "hello world");
  ExecSql(db, "UPDATE ext_src SET body = 'updated content' WHERE id = 1;");
  EXPECT_EQ(QueryRows(db, "SELECT body FROM ext_fts WHERE ext_fts MATCH 'hello';")[0][0]
                .text_value()
                ->bytes(),
            "updated content");
  ExecSql(db,
          "BEGIN;"
          "INSERT INTO ext_src VALUES (2, 'second ext');"
          "INSERT INTO ext_fts(rowid, body) VALUES (2, 'second ext');"
          "UPDATE ext_fts_config SET v = 999 WHERE k = 'version';");
  EXPECT_EQ(QueryRows(db, "SELECT body FROM ext_fts WHERE ext_fts MATCH 'hello';")[0][0]
                .text_value()
                ->bytes(),
            "updated content");
  ExecSql(db, "COMMIT;");
  {
    auto bad = db.Prepare(Utf8View{"SELECT body FROM ext_fts WHERE ext_fts MATCH 'hello';"});
    ASSERT_TRUE(bad.has_value());
    ASSERT_TRUE(bad->statement.has_value());
    auto st = bad->statement->Step();
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code(), ErrorCode::Corruption);
    [[maybe_unused]] const Status fin = bad->statement->Finalize();
  }
  ExecSql(db, "UPDATE ext_fts_config SET v = 4 WHERE k = 'version';");
  EXPECT_EQ(QueryRows(db, "SELECT body FROM ext_fts WHERE ext_fts MATCH 'hello';")[0][0]
                .text_value()
                ->bytes(),
            "updated content");

  // Regression: paused RETURNING statement with returning_may_touch_shadow=false (no external
  // content vtab exists yet when paused) that drains and flushes an interleaved enlisted shadow
  // vtab via sync_commit_vtab MUST bump shadow_vtab_mutation_generation so direct shadow-table
  // corruption is detected post-commit.
  {
    auto fresh_opened = WriteSession::Open(":memory:");
    ASSERT_TRUE(fresh_opened.has_value());
    WriteSession& fresh = *fresh_opened;
    ExecSql(fresh,
            "CREATE TABLE wr_oltp(k TEXT PRIMARY KEY, v INT) WITHOUT ROWID;"
            "CREATE TABLE ext_src(id INTEGER PRIMARY KEY, body TEXT);"
            "CREATE TABLE trig_src(id INTEGER PRIMARY KEY, body TEXT);");
    auto p = fresh.Prepare(Utf8View{"INSERT INTO wr_oltp VALUES ('p0_ret', 1) RETURNING k;"});
    ASSERT_TRUE(p.has_value());
    ASSERT_TRUE(p->statement.has_value());
    ASSERT_EQ(*p->statement->Step(), WriteStep::Row);
    ExecSql(fresh,
            "CREATE VIRTUAL TABLE ext_fts USING fts5(body, content='ext_src', content_rowid='id');"
            "CREATE TRIGGER tr_ext_ins AFTER INSERT ON trig_src BEGIN "
            "  INSERT INTO ext_fts(rowid, body) VALUES (NEW.id, NEW.body); "
            "END;"
            "INSERT INTO ext_src VALUES (3, 'third ext');"
            "INSERT INTO trig_src VALUES (3, 'third ext');"
            "UPDATE ext_fts_config SET v = 999 WHERE k = 'version';");
    EXPECT_EQ(QueryRows(fresh, "SELECT body FROM ext_fts WHERE ext_fts MATCH 'third';")[0][0]
                  .text_value()
                  ->bytes(),
              "third ext");
    ASSERT_EQ(*p->statement->Step(), WriteStep::Done);
    ASSERT_TRUE(p->statement->Finalize().has_value());
    {
      auto bad = fresh.Prepare(Utf8View{"SELECT body FROM ext_fts WHERE ext_fts MATCH 'third';"});
      ASSERT_TRUE(bad.has_value());
      ASSERT_TRUE(bad->statement.has_value());
      auto st = bad->statement->Step();
      ASSERT_FALSE(st.has_value());
      EXPECT_EQ(st.error().code(), ErrorCode::Corruption);
      [[maybe_unused]] const Status fin = bad->statement->Finalize();
    }
    ExecSql(fresh, "UPDATE ext_fts_config SET v = 4 WHERE k = 'version';");
    EXPECT_EQ(QueryRows(fresh, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  }
  EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
}

TEST(Fts5Test, UndoLogSavepointsRollbackAndSpecialCommands) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& db = *opened;

  // 1. Nested savepoints, repeated ROLLBACK TO same savepoint, duplicate tokens, prefix indexes,
  //    UNINDEXED columns, UPDATE OR REPLACE rowid collision, INSERT OR REPLACE/IGNORE, and
  //    mid-statement constraint failure inside BEGIN.
  ExecSql(db,
          "CREATE VIRTUAL TABLE docs USING fts5(title, body, meta UNINDEXED, prefix='2 3');"
          "INSERT INTO docs(rowid, title, body, meta) VALUES "
          "(1, 'alpha alpha', 'alpha beta gamma', 'm1'),"
          "(2, 'beta delta', 'delta epsilon alpha', 'm2'),"
          "(3, 'gamma zeta', 'zeta alpha beta', 'm3');");

  const auto expect_match_rowids = [&](std::string_view q,
                                       const std::vector<std::int64_t>& expected) {
    const auto rows = QueryRows(
        db, "SELECT rowid FROM docs WHERE docs MATCH '" + std::string{q} + "' ORDER BY rowid;");
    ASSERT_EQ(rows.size(), expected.size()) << "query=" << q;
    for (std::size_t i = 0U; i < expected.size(); ++i) {
      EXPECT_EQ(*rows[i][0].integer_value(), expected[i]) << "query=" << q << " idx=" << i;
    }
  };
  const auto expect_integrity = [&]() {
    ExecSql(db, "INSERT INTO docs(docs, rank) VALUES('integrity-check', 1);");
    EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
  };

  ExecSql(db, "BEGIN;");
  ExecSql(db, "SAVEPOINT sp1;");
  // Insert, update-in-place, UPDATE OR REPLACE overwriting another rowid, and delete.
  ExecSql(db,
          "INSERT INTO docs(rowid, title, body, meta) VALUES (4, 'omega', 'omega omega', 'm4');"
          "INSERT OR IGNORE INTO docs(rowid, title, body, meta) VALUES (1, 'ign', 'ign', 'x');"
          "INSERT OR REPLACE INTO docs(rowid, title, body, meta) VALUES "
          "  (2, 'replaced', 'sigma tau', 'm2r');"
          "UPDATE OR REPLACE docs SET rowid = 3, title = 'moved', body = 'kappa alpha' "
          "  WHERE rowid = 1;"
          "DELETE FROM docs WHERE rowid = 4;");
  expect_match_rowids("alpha", {3});
  expect_match_rowids("sig*", {2});
  expect_match_rowids("kap*", {3});
  expect_match_rowids("omega", {});
  EXPECT_EQ(*QueryRows(db, "SELECT count(*) FROM docs;")[0][0].integer_value(), 2);

  // Nested savepoint sp2 + mid-statement UNIQUE conflict aborting a multi-row INSERT.
  ExecSql(db, "SAVEPOINT sp2;");
  ExecSql(db,
          "INSERT INTO docs(rowid, title, body, meta) VALUES (10, 'nested', 'phi psi', 'm10');");
  {
    auto bad =
        db.Prepare(Utf8View{"INSERT INTO docs(rowid, title, body, meta) VALUES "
                            "(11, 'okrow', 'chi chi', 'm11'), (2, 'dup', 'dup', 'mdup');"});
    ASSERT_TRUE(bad.has_value());
    ASSERT_TRUE(bad->statement.has_value());
    const auto st = bad->statement->Step();
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code(), ErrorCode::Constraint);
    [[maybe_unused]] const Status fin = bad->statement->Finalize();
  }
  // Row 11 must have been atomically rolled back by the statement savepoint (-1).
  expect_match_rowids("chi", {});
  expect_match_rowids("phi", {10});

  // Special commands inside sp2 rolled back to sp2 (config + optimize + merge + rebuild).
  ExecSql(db,
          "INSERT INTO docs(docs, rank) VALUES('pgsz', 256);"
          "INSERT INTO docs(docs, rank) VALUES('automerge', 2);"
          "INSERT INTO docs(docs) VALUES('optimize');"
          "INSERT INTO docs(docs) VALUES('rebuild');");
  ExecSql(db, "ROLLBACK TO sp2;");
  expect_match_rowids("phi", {});
  expect_match_rowids("kap*", {3});
  // Verify rolled-back config did not persist in %_config.
  EXPECT_TRUE(QueryRows(db, "SELECT v FROM docs_config WHERE k = 'pgsz';").empty());

  // First ROLLBACK TO sp1: must revert all mutations back to original 3 rows AND keep sp1 alive.
  ExecSql(db, "ROLLBACK TO sp1;");
  expect_match_rowids("alpha", {1, 2, 3});
  expect_match_rowids("beta", {1, 2, 3});
  expect_match_rowids("delta", {2});
  expect_match_rowids("sig*", {});
  expect_match_rowids("kap*", {});
  EXPECT_EQ(*QueryRows(db, "SELECT count(*) FROM docs;")[0][0].integer_value(), 3);
  EXPECT_EQ(QueryRows(db, "SELECT meta FROM docs WHERE rowid = 1;")[0][0].text_value()->bytes(),
            "m1");
  // Verify next_rowid was also rolled back (auto rowid should be 4, not 11 or 12).
  ExecSql(db, "INSERT INTO docs(title, body, meta) VALUES ('auto', 'theta', 'm4a');");
  EXPECT_EQ(
      *QueryRows(db, "SELECT rowid FROM docs WHERE docs MATCH 'theta';")[0][0].integer_value(), 4);

  // Second ROLLBACK TO the SAME sp1 (verifies savepoint remains reusable without cloning).
  ExecSql(db, "ROLLBACK TO sp1;");
  expect_match_rowids("theta", {});
  expect_match_rowids("alpha", {1, 2, 3});
  EXPECT_EQ(*QueryRows(db, "SELECT count(*) FROM docs;")[0][0].integer_value(), 3);
  ExecSql(db, "RELEASE sp1;");
  ExecSql(db, "COMMIT;");
  expect_integrity();

  // 2. Contentless (columnsize=0 and columnsize=1) savepoint rollback for duplicate inserts,
  //    'delete', and 'delete-all'.
  ExecSql(db,
          "CREATE VIRTUAL TABLE cl USING fts5(body, content='', columnsize=0);"
          "INSERT INTO cl(rowid, body) VALUES (1, 'one two'), (2, 'two three');"
          "CREATE VIRTUAL TABLE cl_sz USING fts5(body, content='', columnsize=1);"
          "INSERT INTO cl_sz(rowid, body) VALUES (1, 'red green'), (2, 'green blue');");
  ExecSql(db, "BEGIN; SAVEPOINT sp_cl;");
  ExecSql(db,
          "INSERT INTO cl(rowid, body) VALUES (1, 'extra one');"
          "INSERT INTO cl(cl, rowid, body) VALUES('delete', 2, 'two three');"
          "INSERT INTO cl(cl) VALUES('delete-all');"
          "INSERT INTO cl_sz(cl_sz, rowid, body) VALUES('delete', 1, 'red green');"
          "INSERT INTO cl_sz(rowid, body) VALUES (3, 'cyan yellow');"
          "INSERT INTO cl_sz(cl_sz) VALUES('delete-all');");
  EXPECT_TRUE(QueryRows(db, "SELECT rowid FROM cl WHERE cl MATCH 'one';").empty());
  EXPECT_TRUE(QueryRows(db, "SELECT rowid FROM cl_sz WHERE cl_sz MATCH 'blue';").empty());
  ExecSql(db, "ROLLBACK TO sp_cl;");
  EXPECT_EQ(QueryRows(db, "SELECT rowid FROM cl WHERE cl MATCH 'one' ORDER BY rowid;").size(), 1U);
  EXPECT_TRUE(QueryRows(db, "SELECT rowid FROM cl WHERE cl MATCH 'extra';").empty());
  EXPECT_EQ(QueryRows(db, "SELECT rowid FROM cl WHERE cl MATCH 'three' ORDER BY rowid;").size(),
            1U);
  EXPECT_EQ(QueryRows(db, "SELECT rowid FROM cl_sz WHERE cl_sz MATCH 'red';").size(), 1U);
  EXPECT_EQ(QueryRows(db, "SELECT rowid FROM cl_sz WHERE cl_sz MATCH 'blue';").size(), 1U);
  EXPECT_TRUE(QueryRows(db, "SELECT rowid FROM cl_sz WHERE cl_sz MATCH 'cyan';").empty());
  ExecSql(db, "ROLLBACK;");
  ExecSql(db,
          "INSERT INTO cl(cl, rank) VALUES('integrity-check', 1);"
          "INSERT INTO cl_sz(cl_sz, rank) VALUES('integrity-check', 1);");

  // 2b. detail=column, detail=none, INSERT OR FAIL partial commit + outer ROLLBACK, and optimize
  //     with non-empty pending_delta (both rolled back and committed).
  ExecSql(db,
          "CREATE VIRTUAL TABLE det_col USING fts5(a, b, detail='column');"
          "CREATE VIRTUAL TABLE det_none USING fts5(a, b, detail='none');"
          "INSERT INTO det_col(rowid, a, b) VALUES (1, 'foo foo', 'bar'), (2, 'foo', 'baz');"
          "INSERT INTO det_none(rowid, a, b) VALUES (1, 'foo foo', 'bar'), (2, 'foo', 'baz');");
  ExecSql(db, "BEGIN; SAVEPOINT sp_det;");
  ExecSql(db,
          "DELETE FROM det_col WHERE rowid = 1;"
          "INSERT INTO det_col(rowid, a, b) VALUES (3, 'qux', 'foo');"
          "INSERT INTO det_col(det_col) VALUES('optimize');"
          "DELETE FROM det_none WHERE rowid = 1;"
          "INSERT INTO det_none(rowid, a, b) VALUES (3, 'qux', 'foo');"
          "INSERT INTO det_none(det_none) VALUES('optimize');");
  ExecSql(db, "ROLLBACK TO sp_det;");
  EXPECT_EQ(
      QueryRows(db, "SELECT rowid FROM det_col WHERE det_col MATCH 'a:foo' ORDER BY rowid;").size(),
      2U);
  EXPECT_TRUE(QueryRows(db, "SELECT rowid FROM det_col WHERE det_col MATCH 'qux';").empty());
  EXPECT_EQ(
      QueryRows(db, "SELECT rowid FROM det_none WHERE det_none MATCH 'foo' ORDER BY rowid;").size(),
      2U);
  EXPECT_TRUE(QueryRows(db, "SELECT rowid FROM det_none WHERE det_none MATCH 'qux';").empty());
  // INSERT OR FAIL commits row 4 before failing on duplicate row 1; outer ROLLBACK reverts row 4.
  {
    auto bad =
        db.Prepare(Utf8View{"INSERT OR FAIL INTO det_col(rowid, a, b) VALUES (4, 'partial_tok', "
                            "'x'), (1, 'dup', 'y');"});
    ASSERT_TRUE(bad.has_value());
    ASSERT_TRUE(bad->statement.has_value());
    const auto st = bad->statement->Step();
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code(), ErrorCode::Constraint);
    [[maybe_unused]] const Status fin = bad->statement->Finalize();
  }
  EXPECT_EQ(QueryRows(db, "SELECT rowid FROM det_col WHERE det_col MATCH 'partial_tok';").size(),
            1U);
  ExecSql(db, "ROLLBACK;");
  EXPECT_TRUE(
      QueryRows(db, "SELECT rowid FROM det_col WHERE det_col MATCH 'partial_tok';").empty());
  // Committed optimize with non-empty pending_delta.
  ExecSql(db,
          "BEGIN;"
          "INSERT INTO det_col(rowid, a, b) VALUES (5, 'opt_pend', 'foo');"
          "INSERT INTO det_col(det_col) VALUES('optimize');"
          "COMMIT;"
          "INSERT INTO det_col(det_col, rank) VALUES('integrity-check', 1);"
          "INSERT INTO det_none(det_none, rank) VALUES('integrity-check', 1);");
  EXPECT_EQ(QueryRows(db, "SELECT rowid FROM det_col WHERE det_col MATCH 'opt_pend';").size(), 1U);

  // 3. External-content FTS5 mid-transaction RefreshExternalContent + ROLLBACK TO / ROLLBACK.
  ExecSql(db,
          "CREATE TABLE ext_src(id INTEGER PRIMARY KEY, body TEXT);"
          "INSERT INTO ext_src VALUES (1, 'first external doc'), (2, 'second external doc');"
          "CREATE VIRTUAL TABLE ext_ft USING fts5(body, content='ext_src', content_rowid='id');"
          "INSERT INTO ext_ft(ext_ft) VALUES('rebuild');");
  ExecSql(db, "BEGIN; SAVEPOINT sp_ext;");
  ExecSql(db,
          "INSERT INTO ext_src VALUES (3, 'third transient doc');"
          "INSERT INTO ext_ft(rowid, body) VALUES (3, 'third transient doc');"
          "UPDATE ext_src SET body = 'modified first doc' WHERE id = 1;"
          "INSERT INTO ext_ft(ext_ft, rowid, body) VALUES('delete', 1, 'first external doc');"
          "INSERT INTO ext_ft(rowid, body) VALUES (1, 'modified first doc');");
  EXPECT_EQ(QueryRows(db, "SELECT body FROM ext_ft WHERE ext_ft MATCH 'third';")[0][0]
                .text_value()
                ->bytes(),
            "third transient doc");
  ExecSql(db, "ROLLBACK TO sp_ext;");
  EXPECT_TRUE(QueryRows(db, "SELECT body FROM ext_ft WHERE ext_ft MATCH 'third';").empty());
  EXPECT_EQ(QueryRows(db, "SELECT body FROM ext_ft WHERE ext_ft MATCH 'first';")[0][0]
                .text_value()
                ->bytes(),
            "first external doc");
  ExecSql(db, "COMMIT;");
  ExecSql(db, "INSERT INTO ext_ft(ext_ft, rank) VALUES('integrity-check', 1);");

  // 4. LSM multi-segment automerge + rollback inside transaction, plus O(N) individual-statement
  //    scaling test (2,000 per-statement inserts in one txn + 200 autocommit inserts with Sync).
  ExecSql(db,
          "CREATE VIRTUAL TABLE scale_fts USING fts5(title, body, prefix='2');"
          "INSERT INTO scale_fts(scale_fts, rank) VALUES('automerge', 4);");
  ExecSql(db, "BEGIN;");
  {
    auto prep = db.Prepare(Utf8View{"INSERT INTO scale_fts(title, body) VALUES (?1, ?2);"});
    ASSERT_TRUE(prep.has_value());
    ASSERT_TRUE(prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    for (int i = 1; i <= 1500; ++i) {
      ASSERT_TRUE(st.Bind(1U, SqlValue::Text("doc_" + std::to_string(i))).has_value());
      ASSERT_TRUE(
          st.Bind(2U, SqlValue::Text("engine storage token_" + std::to_string(i % 50) + " common"))
              .has_value());
      ASSERT_EQ(*st.Step(), WriteStep::Done);
      ASSERT_TRUE(st.Reset().has_value());
    }
    ASSERT_TRUE(st.Finalize().has_value());
  }
  ExecSql(db, "COMMIT;");
  // Follow with 60 individual autocommit inserts triggering FlushPendingToLevel0 + automerge.
  {
    auto prep = db.Prepare(Utf8View{"INSERT INTO scale_fts(title, body) VALUES (?1, ?2);"});
    ASSERT_TRUE(prep.has_value());
    ASSERT_TRUE(prep->statement.has_value());
    WriteStatement& st = *prep->statement;
    for (int i = 1501; i <= 1560; ++i) {
      ASSERT_TRUE(st.Bind(1U, SqlValue::Text("auto_" + std::to_string(i))).has_value());
      ASSERT_TRUE(
          st.Bind(2U, SqlValue::Text("autocommit merge_" + std::to_string(i % 10))).has_value());
      ASSERT_EQ(*st.Step(), WriteStep::Done);
      ASSERT_TRUE(st.Reset().has_value());
    }
    ASSERT_TRUE(st.Finalize().has_value());
  }
  EXPECT_EQ(*QueryRows(db, "SELECT count(*) FROM scale_fts;")[0][0].integer_value(), 1560);
  EXPECT_EQ(
      *QueryRows(db, "SELECT count(*) FROM scale_fts WHERE scale_fts MATCH 'autocommit';")[0][0]
           .integer_value(),
      60);
  // Trigger a merge inside a transaction and roll it back.
  ExecSql(db, "BEGIN; SAVEPOINT sp_merge;");
  ExecSql(db,
          "INSERT INTO scale_fts(title, body) VALUES ('tmp', 'temporary_merge_token');"
          "INSERT INTO scale_fts(scale_fts, rank) VALUES('merge', 100);");
  ExecSql(db, "ROLLBACK TO sp_merge;");
  EXPECT_TRUE(
      QueryRows(db, "SELECT rowid FROM scale_fts WHERE scale_fts MATCH 'temporary_merge_token';")
          .empty());
  ExecSql(db, "COMMIT;");
  ExecSql(db, "INSERT INTO scale_fts(scale_fts, rank) VALUES('integrity-check', 1);");
  EXPECT_EQ(QueryRows(db, "PRAGMA integrity_check;")[0][0].text_value()->bytes(), "ok");
}

}  // namespace
}  // namespace modern_sqlite
