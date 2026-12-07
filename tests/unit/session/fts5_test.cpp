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
      if (*step == WriteStep::kDone) {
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
    if (!step.has_value() || *step == WriteStep::kDone) {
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

}  // namespace
}  // namespace modern_sqlite
