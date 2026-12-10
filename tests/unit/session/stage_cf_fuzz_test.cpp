#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {
namespace {

// Deterministic SplitMix64 PRNG for reproducible fuzz workloads without constant-seed warnings.
struct DeterministicRng final {
  std::uint64_t state = 0U;

  [[nodiscard]] std::uint64_t Next() noexcept {
    state += 0x9e3779b97f4a7c15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31U);
  }
};

class ScopedTempDir final {
 public:
  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto now_ns =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    path_ = std::filesystem::temp_directory_path() /
            ("modern_sqlite_stage_cf_" + std::string{tag} + "_" + std::to_string(now_ns) + "_" +
             std::to_string(id));
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
    std::filesystem::create_directories(path_, ec);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  [[nodiscard]] std::string FilePath(std::string_view name) const {
    return (path_ / name).string();
  }

 private:
  std::filesystem::path path_;
};

[[nodiscard]] std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return "NULL";
    case SqlValueType::Integer:
      if (const auto v = value.integer_value(); v.has_value()) {
        return std::to_string(*v);
      }
      return "?";
    case SqlValueType::Real:
      if (const auto v = value.real_value(); v.has_value()) {
        return std::to_string(*v);
      }
      return "?";
    case SqlValueType::Text:
      if (const auto v = value.text_value(); v.has_value()) {
        return std::string{v->bytes()};
      }
      return "?";
    case SqlValueType::Blob:
      if (const auto v = value.blob_value(); v.has_value()) {
        return "<blob:" + std::to_string(v->size()) + ">";
      }
      return "?";
  }
  return "<unknown>";
}

[[nodiscard]] Result<std::vector<std::vector<std::string>>> TryQueryRows(WriteSession& session,
                                                                         std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  std::vector<std::vector<std::string>> rows;
  if (!prepared->statement.has_value()) {
    return rows;
  }
  auto& stmt = *prepared->statement;
  while (true) {
    auto step = stmt.Step();
    if (!step.has_value()) {
      [[maybe_unused]] const Status ignored = stmt.Finalize();
      return std::unexpected(std::move(step.error()));
    }
    if (*step == WriteStep::Done) {
      break;
    }
    std::vector<std::string> formatted;
    for (const SqlValue& val : stmt.row()) {
      formatted.push_back(FormatValue(val));
    }
    rows.push_back(std::move(formatted));
  }
  auto finalized = stmt.Finalize();
  if (!finalized.has_value()) {
    return std::unexpected(std::move(finalized.error()));
  }
  return rows;
}

[[nodiscard]] Status TryExec(WriteSession& session, std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prepared = session.Prepare(Utf8View{sql.substr(offset)});
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (prepared->statement.has_value()) {
      auto& stmt = *prepared->statement;
      while (true) {
        auto step = stmt.Step();
        if (!step.has_value()) {
          [[maybe_unused]] const Status ignored = stmt.Finalize();
          return std::unexpected(std::move(step.error()));
        }
        if (*step == WriteStep::Done) {
          break;
        }
      }
      auto finalized = stmt.Finalize();
      if (!finalized.has_value()) {
        return std::unexpected(std::move(finalized.error()));
      }
    }
    if (prepared->next_offset.value() == 0U) {
      break;
    }
    offset += prepared->next_offset.value();
  }
  return {};
}

void Exec(WriteSession& session, std::string_view sql) {
  const Status st = TryExec(session, sql);
  ASSERT_TRUE(st.has_value()) << "SQL failed: " << sql << "\n  error: " << st.error().message();
}

[[nodiscard]] std::vector<std::vector<std::string>> QueryRows(WriteSession& session,
                                                              std::string_view sql) {
  auto res = TryQueryRows(session, sql);
  EXPECT_TRUE(res.has_value()) << "Query failed: " << sql
                               << "\n  error: " << (res.has_value() ? "" : res.error().message());
  return res.has_value() ? std::move(*res) : std::vector<std::vector<std::string>>{};
}

[[nodiscard]] std::vector<std::string> QueryFirstColumn(WriteSession& session,
                                                        std::string_view sql) {
  auto rows = QueryRows(session, sql);
  std::vector<std::string> out;
  out.reserve(rows.size());
  for (auto& r : rows) {
    out.push_back(r.empty() ? std::string{} : std::move(r[0U]));
  }
  return out;
}

[[nodiscard]] std::string BytesToHex(std::span<const std::uint8_t> bytes) {
  static constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  std::string out;
  out.reserve(bytes.size() * 2U);
  for (const std::uint8_t b : bytes) {
    const unsigned ub = b;
    out.push_back(kHex[(ub >> 4U) & 0x0fU]);
    out.push_back(kHex[ub & 0x0fU]);
  }
  return out;
}

[[nodiscard]] std::string ToLowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (const char ch : sv) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

[[nodiscard]] std::vector<std::uint8_t> ReadFileBytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    return {};
  }
  const std::streamoff sz = in.tellg();
  if (sz <= 0) {
    return {};
  }
  std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
  in.seekg(0);
  in.read(reinterpret_cast<char*>(buf.data()), sz);
  return buf;
}

void WriteFileBytes(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!bytes.empty()) {
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  }
}

void AppendLe32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  const std::size_t off = out.size();
  out.resize(off + sizeof(value));
  std::memcpy(out.data() + off, &value, sizeof(value));
}

void AppendLe64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  const std::size_t off = out.size();
  out.resize(off + sizeof(value));
  std::memcpy(out.data() + off, &value, sizeof(value));
}

TEST(StageCfFuzzTest, Fts5ExternalContentTriggersAndRollbackAtomicity) {
  const ScopedTempDir tmp{"fts5_ext_triggers"};
  const std::string db_path = tmp.FilePath("ext_trig.db");
  const std::string aux_path = tmp.FilePath("aux_shadow.db");

  {
    auto opened = WriteSession::Open(db_path);
    ASSERT_TRUE(opened.has_value());
    WriteSession& session = *opened;

    // Create TEMP table + ATTACHed DB (with a colliding table name!) to verify:
    //  - P0-1: Autocommit FTS5 trigger writes still sync & commit cleanly with TEMP/ATTACH present.
    //  - P0-6: ATTACHed table `aux.docs_fts` does NOT shadow `main.docs_fts` virtual table.
    Exec(session,
         "PRAGMA foreign_keys = ON;"
         "CREATE TEMP TABLE temp_scratch(k INT);"
         "ATTACH '" +
             aux_path +
             "' AS aux;"
             "CREATE TABLE aux.docs_fts(title TEXT, body TEXT);"
             "CREATE TABLE categories(cid INTEGER PRIMARY KEY, name TEXT);"
             "CREATE TABLE docs(id INTEGER PRIMARY KEY, cid INTEGER REFERENCES categories(cid) ON "
             "DELETE CASCADE, title TEXT NOT NULL, body TEXT NOT NULL);"
             "CREATE VIRTUAL TABLE docs_fts USING fts5(title, body, content='docs', "
             "content_rowid='id');"
             "CREATE TRIGGER docs_ai AFTER INSERT ON docs BEGIN "
             "  INSERT INTO docs_fts(rowid, title, body) VALUES (NEW.id, NEW.title, NEW.body); "
             "END;"
             "CREATE TRIGGER docs_ad AFTER DELETE ON docs BEGIN "
             "  INSERT INTO docs_fts(docs_fts, rowid, title, body) "
             "  VALUES ('delete', OLD.id, OLD.title, OLD.body); "
             "END;"
             "CREATE TRIGGER docs_au AFTER UPDATE ON docs BEGIN "
             "  INSERT INTO docs_fts(docs_fts, rowid, title, body) "
             "  VALUES ('delete', OLD.id, OLD.title, OLD.body); "
             "  INSERT INTO docs_fts(rowid, title, body) VALUES (NEW.id, NEW.title, NEW.body); "
             "END;"
             "INSERT INTO categories VALUES (10, 'core'), (20, 'extra');");

    // 1. Autocommit INSERT with RETURNING must populate both content & FTS5 index, and aux.docs_fts
    // must remain untouched (main virtual table takes precedence over ATTACHed table).
    const auto ret_rows =
        QueryRows(session,
                  "INSERT INTO docs VALUES (1, 10, 'SQLite Engine', "
                  "'Modern C++23 embedded SQLite search engine') RETURNING id, title");
    EXPECT_EQ(ret_rows, (std::vector<std::vector<std::string>>{{"1", "SQLite Engine"}}));
    EXPECT_TRUE(QueryFirstColumn(session, "SELECT title FROM aux.docs_fts").empty());
    EXPECT_EQ(QueryRows(session,
                        "SELECT rowid, title, snippet(docs_fts, 1, '<', '>', '...', 4) "
                        "FROM docs_fts WHERE docs_fts MATCH 'search' ORDER BY rowid"),
              (std::vector<std::vector<std::string>>{
                  {"1", "SQLite Engine", "...embedded SQLite <search> engine"}}));

    // 2. Autocommit multi-row failure must atomically roll back row 1's trigger FTS5 write!
    EXPECT_FALSE(TryExec(session,
                         "INSERT INTO docs VALUES (2, 10, 'WillRollback', 'ephemeral_tok'), "
                         "(1, 10, 'DupPk', 'ephemeral_tok')")
                     .has_value());
    EXPECT_TRUE(
        QueryFirstColumn(session, "SELECT rowid FROM docs_fts WHERE docs_fts MATCH 'ephemeral_tok'")
            .empty());
    Exec(session, "INSERT INTO docs_fts(docs_fts) VALUES ('integrity-check')");

    // 3. P0-2 & P1-3: Autocommit paused RETURNING writer + concurrent statement failure must roll
    // back only the failing statement's FTS5 mutations while preserving RETURNING's row & content!
    {
      auto prep_ret = session.Prepare(Utf8View{
          "INSERT INTO docs VALUES (5, 10, 'PausedRow', 'paused_visible_tok') RETURNING id"});
      ASSERT_TRUE(prep_ret.has_value());
      ASSERT_TRUE(prep_ret->statement.has_value());
      if (!prep_ret->statement.has_value()) {
        return;
      }
      auto& ret_stmt = *prep_ret->statement;
      const auto first_step = ret_stmt.Step();
      ASSERT_TRUE(first_step.has_value() && *first_step == WriteStep::Row);

      // External content must be visible immediately while RETURNING is paused.
      EXPECT_EQ(QueryRows(session,
                          "SELECT rowid, title FROM docs_fts WHERE docs_fts MATCH "
                          "'paused_visible_tok' ORDER BY rowid"),
                (std::vector<std::vector<std::string>>{{"5", "PausedRow"}}));

      // Failing second triggered statement while ret_stmt is active must revert doc 6 from FTS5!
      EXPECT_FALSE(TryExec(session,
                           "INSERT INTO docs VALUES (6, 10, 'AbortRow', 'concurrent_abort_tok'), "
                           "(5, 10, 'DupPaused', 'concurrent_abort_tok')")
                       .has_value());
      EXPECT_TRUE(
          QueryFirstColumn(session,
                           "SELECT rowid FROM docs_fts WHERE docs_fts MATCH 'concurrent_abort_tok'")
              .empty());

      const auto done_step = ret_stmt.Step();
      ASSERT_TRUE(done_step.has_value() && *done_step == WriteStep::Done);
      ASSERT_TRUE(ret_stmt.Finalize().has_value());
    }
    Exec(session, "DELETE FROM docs WHERE id = 5");
    Exec(session, "INSERT INTO docs_fts(docs_fts) VALUES ('integrity-check')");

    // 4. Explicit BEGIN transaction: query inside tx + multi-row statement rollback + SAVEPOINT!
    Exec(session, "BEGIN");
    Exec(session, "INSERT INTO docs VALUES (2, 20, 'Search Guide', 'Full text search ranking')");
    EXPECT_EQ(QueryRows(session,
                        "SELECT rowid, title FROM docs_fts WHERE docs_fts MATCH 'ranking' "
                        "ORDER BY rowid"),
              (std::vector<std::vector<std::string>>{{"2", "Search Guide"}}));

    // Statement-scope rollback inside explicit tx must revert doc 3 from docs_fts while keeping 2!
    EXPECT_FALSE(TryExec(session,
                         "INSERT INTO docs VALUES (3, 10, 'Tmp', 'stmt_abort_tok'), "
                         "(2, 10, 'Dup', 'stmt_abort_tok')")
                     .has_value());
    EXPECT_TRUE(QueryFirstColumn(session,
                                 "SELECT rowid FROM docs_fts WHERE docs_fts MATCH 'stmt_abort_tok'")
                    .empty());
    EXPECT_EQ(
        QueryFirstColumn(session, "SELECT rowid FROM docs_fts WHERE docs_fts MATCH 'ranking'"),
        (std::vector<std::string>{"2"}));

    // SAVEPOINT + UPDATE trigger + ROLLBACK TO must revert FTS5 index cleanly.
    Exec(session, "SAVEPOINT sp1");
    Exec(session, "UPDATE docs SET body = 'omega_rewritten_body' WHERE id = 2");
    EXPECT_EQ(
        QueryFirstColumn(session,
                         "SELECT rowid FROM docs_fts WHERE docs_fts MATCH 'omega_rewritten_body'"),
        (std::vector<std::string>{"2"}));
    Exec(session, "ROLLBACK TO sp1");
    Exec(session, "RELEASE sp1");
    EXPECT_TRUE(
        QueryFirstColumn(session,
                         "SELECT rowid FROM docs_fts WHERE docs_fts MATCH 'omega_rewritten_body'")
            .empty());
    EXPECT_EQ(
        QueryFirstColumn(session, "SELECT rowid FROM docs_fts WHERE docs_fts MATCH 'ranking'"),
        (std::vector<std::string>{"2"}));
    Exec(session, "COMMIT");

    // 5. FK ON DELETE CASCADE fires AFTER DELETE trigger targeting docs_fts!
    Exec(session, "DELETE FROM categories WHERE cid = 20");
    EXPECT_TRUE(
        QueryFirstColumn(session, "SELECT rowid FROM docs_fts WHERE docs_fts MATCH 'ranking'")
            .empty());
    EXPECT_EQ(QueryFirstColumn(session, "SELECT rowid FROM docs_fts WHERE docs_fts MATCH 'search'"),
              (std::vector<std::string>{"1"}));
    Exec(session, "INSERT INTO docs_fts(docs_fts) VALUES ('integrity-check')");
    EXPECT_EQ(QueryFirstColumn(session, "PRAGMA integrity_check"),
              (std::vector<std::string>{"ok"}));
  }

  // Reopen from disk (after TEMP & ATTACH were active!) to verify P0-1 durability & integrity!
  {
    auto reopened = WriteSession::Open(db_path);
    ASSERT_TRUE(reopened.has_value());
    EXPECT_EQ(QueryRows(*reopened,
                        "SELECT rowid, title, body FROM docs_fts WHERE docs_fts MATCH 'search' "
                        "ORDER BY rowid"),
              (std::vector<std::vector<std::string>>{
                  {"1", "SQLite Engine", "Modern C++23 embedded SQLite search engine"}}));
    Exec(*reopened, "INSERT INTO docs_fts(docs_fts) VALUES ('integrity-check')");
    EXPECT_EQ(QueryFirstColumn(*reopened, "PRAGMA integrity_check"),
              (std::vector<std::string>{"ok"}));
  }
}

TEST(StageCfFuzzTest, TriggerVirtualTableUpdateAndRaiseSemantics) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& session = *opened;

  // P0-5: UPDATE <vtab> inside trigger referencing NEW.* and OLD.*.
  // P0-7: RAISE(IGNORE) and RAISE(ROLLBACK, ...) inside virtual-table DML in triggers.
  Exec(session,
       "CREATE TABLE items(id INTEGER PRIMARY KEY, label TEXT);"
       "CREATE VIRTUAL TABLE items_fts USING fts5(label);"
       "CREATE TRIGGER items_ai AFTER INSERT ON items BEGIN "
       "  INSERT INTO items_fts(rowid, label) VALUES (NEW.id, "
       "    CASE WHEN NEW.label = 'skip' THEN RAISE(IGNORE) "
       "         WHEN NEW.label = 'boom' THEN RAISE(ROLLBACK, 'boom_tx') "
       "         ELSE NEW.label END); "
       "END;"
       "CREATE TRIGGER items_au AFTER UPDATE ON items BEGIN "
       "  UPDATE items_fts SET label = NEW.label WHERE rowid = OLD.id; "
       "END;"
       "CREATE TRIGGER items_ad AFTER DELETE ON items BEGIN "
       "  DELETE FROM items_fts WHERE rowid = OLD.id; "
       "END;");

  // Normal insert + RAISE(IGNORE) inside virtual-table trigger DML.
  Exec(session, "INSERT INTO items VALUES (1, 'alpha'), (2, 'skip'), (3, 'beta')");
  EXPECT_EQ(QueryRows(session, "SELECT rowid, label FROM items_fts ORDER BY rowid"),
            (std::vector<std::vector<std::string>>{{"1", "alpha"}, {"3", "beta"}}));

  // UPDATE trigger executing `UPDATE items_fts SET label = NEW.label WHERE rowid = OLD.id`.
  Exec(session, "UPDATE items SET label = 'alpha_updated' WHERE id = 1");
  EXPECT_EQ(QueryRows(session,
                      "SELECT rowid, label FROM items_fts WHERE items_fts MATCH 'alpha_updated'"),
            (std::vector<std::vector<std::string>>{{"1", "alpha_updated"}}));
  EXPECT_TRUE(QueryFirstColumn(session, "SELECT rowid FROM items_fts WHERE items_fts MATCH 'alpha'")
                  .empty());

  // DELETE trigger executing `DELETE FROM items_fts WHERE rowid = OLD.id`.
  Exec(session, "DELETE FROM items WHERE id = 3");
  EXPECT_EQ(QueryFirstColumn(session, "SELECT rowid FROM items_fts ORDER BY rowid"),
            (std::vector<std::string>{"1"}));

  // RAISE(ROLLBACK, 'boom_tx') inside explicit BEGIN must roll back the entire transaction!
  Exec(session, "BEGIN");
  Exec(session, "INSERT INTO items VALUES (4, 'gamma')");
  EXPECT_EQ(QueryFirstColumn(session, "SELECT rowid FROM items_fts WHERE items_fts MATCH 'gamma'"),
            (std::vector<std::string>{"4"}));
  const Status boom = TryExec(session, "INSERT INTO items VALUES (5, 'boom')");
  ASSERT_FALSE(boom.has_value());
  EXPECT_TRUE(session.autocommit());
  EXPECT_TRUE(QueryFirstColumn(session, "SELECT rowid FROM items_fts WHERE items_fts MATCH 'gamma'")
                  .empty());
  EXPECT_EQ(QueryFirstColumn(session, "SELECT id FROM items ORDER BY id"),
            (std::vector<std::string>{"1", "2"}));
  Exec(session, "INSERT INTO items_fts(items_fts) VALUES ('integrity-check')");
}

TEST(StageCfFuzzTest, Fts5SnippetWindowSelectionAndCorruptDescriptorSafety) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& session = *opened;

  Exec(session,
       "CREATE VIRTUAL TABLE f USING fts5(c0, c1);"
       "INSERT INTO f(rowid, c0, c1) VALUES "
       "(1, 't0 t1 t2 t3 t4 t5 t6 t7 t8 t9', 'a b c d e f g h i j'), "
       "(2, 'a x b x c x d x e x f', 'x a b x x x x x c d x'), "
       "(3, 'Modern C++23 embedded SQLite search engine', 'Full text search and ranking'), "
       "(4, 'x0 x1 x2 x3 x4 a x6 b x8 x9 x10 x11', 'y0 y1 y2 y3 y4 y5'), "
       "(5, 'a z a b b z a x b b b d y', 'filler');");

  EXPECT_EQ(QueryFirstColumn(
                session,
                "SELECT snippet(f, 0, '[', ']', '...', 4) FROM f WHERE rowid=1 AND f MATCH 't4'"),
            (std::vector<std::string>{"...t3 [t4] t5 t6..."}));
  EXPECT_EQ(QueryFirstColumn(
                session,
                "SELECT snippet(f, 0, '[', ']', '...', 4) FROM f WHERE rowid=1 AND f MATCH 't8'"),
            (std::vector<std::string>{"...t6 t7 [t8] t9"}));
  EXPECT_EQ(
      QueryFirstColumn(
          session,
          "SELECT snippet(f, 0, '[', ']', '...', 4) FROM f WHERE rowid=1 AND f MATCH 't1 OR t6'"),
      (std::vector<std::string>{"t0 [t1] t2 t3..."}));
  EXPECT_EQ(
      QueryFirstColumn(
          session,
          "SELECT snippet(f, 0, '[', ']', '...', 4) FROM f WHERE rowid=1 AND f MATCH 't4 OR t7'"),
      (std::vector<std::string>{"...[t4] t5 t6 [t7]..."}));
  EXPECT_EQ(QueryFirstColumn(session,
                             "SELECT snippet(f, 1, '[', ']', '...', 4) FROM f WHERE rowid=2 AND f "
                             "MATCH 'a OR b OR c OR d'"),
            (std::vector<std::string>{"x [a] [b] x..."}));
  EXPECT_EQ(
      QueryFirstColumn(
          session,
          "SELECT snippet(f, 0, '<', '>', '...', 4) FROM f WHERE rowid=3 AND f MATCH 'search'"),
      (std::vector<std::string>{"...embedded SQLite <search> engine"}));
  EXPECT_EQ(
      QueryFirstColumn(
          session,
          "SELECT snippet(f, 0, '[', ']', '...', 5) FROM f WHERE rowid=4 AND f MATCH 'a OR b'"),
      (std::vector<std::string>{"...x4 [a] x6 [b] x8..."}));
  EXPECT_EQ(
      QueryFirstColumn(
          session,
          "SELECT snippet(f, 0, '[', ']', '...', 4) FROM f WHERE rowid=4 AND f MATCH 'a OR b'"),
      (std::vector<std::string>{"...[a] x6 [b] x8..."}));
  EXPECT_EQ(QueryFirstColumn(
                session,
                "SELECT snippet(f, -1, '[', ']', '...', 4) FROM f WHERE rowid=1 AND f MATCH 'e'"),
            (std::vector<std::string>{"...d [e] f g..."}));
  // P0-9: Start-of-column bonus (+120) keeps token-0 window when single-phrase repeat delta <= 120.
  EXPECT_EQ(
      QueryFirstColumn(
          session, "SELECT snippet(f, 0, '[', ']', '...', 4) FROM f WHERE rowid=5 AND f MATCH 'b'"),
      (std::vector<std::string>{"a z a [b]..."}));

  // NEAR() must highlight every occurrence participating in a valid NEAR window, while leaving
  // out-of-range occurrences unhighlighted.
  Exec(session,
       "INSERT INTO f(rowid, c0, c1) VALUES "
       "(6, 'sqlite engine gamma gamma', 'x'), "
       "(7, 'sqlite engine gamma x1 x2 x3 x4 x5 gamma', 'x');");
  EXPECT_EQ(QueryFirstColumn(
                session,
                "SELECT highlight(f, 0, '<', '>') FROM f WHERE f MATCH 'NEAR(gamma engine, 3)' "
                "ORDER BY rowid"),
            (std::vector<std::string>{"sqlite <engine> <gamma> <gamma>",
                                      "sqlite <engine> <gamma> x1 x2 x3 x4 x5 gamma"}));

  // P0-8: Crafted match descriptor with out-of-range phrase_id = 0xFFFFFFFFU must be rejected
  // cleanly (no OOB heap write on 32-bit, no 16 GiB allocation DoS on 64-bit).
  std::vector<std::uint8_t> crafted = {'M', 'S', 'F', 'T', 'S', '5', 0x01U, 0x00U};
  AppendLe32(crafted, 1U);    // num_cols = 1
  AppendLe32(crafted, 5U);    // doc_token_len
  AppendLe64(crafted, 0ULL);  // avg_doc_len bits
  AppendLe64(crafted, 1ULL);  // total_docs
  AppendLe32(crafted, 1U);    // num_phrases = 1
  AppendLe64(crafted, 1ULL);  // phrase_dfs[0]
  AppendLe32(crafted, 9U);    // col_texts[0] len = 9 ("a b c d e")
  for (const char ch : std::string_view{"a b c d e"}) {
    crafted.push_back(static_cast<std::uint8_t>(ch));
  }
  AppendLe32(crafted, 5U);  // 5 tokens
  for (std::uint32_t t = 0U; t < 5U; ++t) {
    AppendLe32(crafted, t * 2U);
    AppendLe32(crafted, t * 2U + 1U);
  }
  AppendLe32(crafted, 1U);           // hit_count = 1
  AppendLe32(crafted, 0U);           // col_index = 0
  AppendLe32(crafted, 2U);           // pos_start = 2
  AppendLe32(crafted, 3U);           // pos_end = 3
  AppendLe32(crafted, 0xFFFFFFFFU);  // invalid phrase_id!
  const auto crafted_res = TryQueryRows(
      session, "SELECT snippet(X'" + BytesToHex(crafted) + "', 0, '[', ']', '...', 2)");
  EXPECT_FALSE(crafted_res.has_value());
}

TEST(StageCfFuzzTest, PragmaTableListNoDuplicateTempEntries) {
  const ScopedTempDir tmp{"table_list_temp"};
  const std::string main_db = tmp.FilePath("main.db");
  const std::string aux_db = tmp.FilePath("aux.db");

  auto opened = WriteSession::Open(main_db);
  ASSERT_TRUE(opened.has_value());
  WriteSession& session = *opened;

  Exec(session,
       "CREATE TABLE m1(id INT PRIMARY KEY) STRICT;"
       "CREATE TEMP TABLE t1(k INT PRIMARY KEY, v TEXT);"
       "ATTACH '" +
           aux_db +
           "' AS aux;"
           "CREATE TABLE aux.a1(x TEXT);");

  const auto tvf_rows =
      QueryRows(session,
                "SELECT schema, name, type, ncol, wr, strict FROM pragma_table_list "
                "WHERE name IN ('m1', 't1', 'a1', 'sqlite_temp_schema') "
                "ORDER BY schema, name");
  EXPECT_EQ(tvf_rows, (std::vector<std::vector<std::string>>{
                          {"aux", "a1", "table", "1", "0", "0"},
                          {"main", "m1", "table", "1", "0", "1"},
                          {"temp", "sqlite_temp_schema", "table", "5", "0", "0"},
                          {"temp", "t1", "table", "2", "0", "0"},
                      }));

  const auto pragma_rows = QueryRows(session, "PRAGMA table_list");
  std::size_t temp_t1_count = 0U;
  std::size_t temp_schema_count = 0U;
  for (const auto& row : pragma_rows) {
    ASSERT_GE(row.size(), 2U);
    if (row[0U] == "temp" && row[1U] == "t1") {
      ++temp_t1_count;
    }
    if (row[0U] == "temp" && (row[1U] == "sqlite_temp_schema" || row[1U] == "sqlite_schema")) {
      ++temp_schema_count;
    }
  }
  EXPECT_EQ(temp_t1_count, 1U);
  EXPECT_EQ(temp_schema_count, 1U);
}

TEST(StageCfFuzzTest, StageCfDeterministicWorkloadFuzz) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& session = *opened;

  Exec(session,
       "CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT, val INT, tag TEXT);"
       "CREATE INDEX idx_lower_name ON items(lower(name));"
       "CREATE INDEX idx_val_expr ON items(abs(val) + 1) WHERE val IS NOT NULL AND val > -50;"
       "CREATE TABLE deltas(target_id INT, delta INT, new_name TEXT);"
       "CREATE TABLE wr(k1 TEXT, k2 INT, score INT, label TEXT, PRIMARY KEY(k1, k2)) WITHOUT ROWID;"
       "CREATE INDEX idx_wr_expr ON wr(lower(label), score * 2) WHERE score >= 0;");

  struct ItemRow {
    std::optional<std::string> name;
    std::optional<std::int64_t> val;
    std::optional<std::string> tag;
  };
  std::map<std::int64_t, ItemRow> oracle;

  const std::array<std::optional<std::string>, 6> kNames = {
      std::string{"Alice"},     std::string{"alice"}, std::string{"Bob_%"},
      std::string{"charlie!%"}, std::string{""},      std::nullopt,
  };
  const std::array<std::optional<std::int64_t>, 6> kVals = {std::nullopt, -60, -10, 0, 15, 42};
  const std::array<std::optional<std::string>, 4> kTags = {std::string{"t1"}, std::string{"T2"},
                                                           std::string{"t3"}, std::nullopt};
  const auto sql_opt_str = [](const std::optional<std::string>& s) -> std::string {
    return s.has_value() ? ("'" + *s + "'") : "NULL";
  };
  const auto sql_opt_int = [](const std::optional<std::int64_t>& v) -> std::string {
    return v.has_value() ? std::to_string(*v) : "NULL";
  };

  DeterministicRng rng{.state = 0x574147454346ULL};
  for (int step = 0; step < 250; ++step) {
    const std::uint64_t op = rng.Next() % 7U;
    if (op <= 1U) {
      const auto id = static_cast<std::int64_t>(1U + (rng.Next() % 20U));
      const auto& name = kNames[rng.Next() % kNames.size()];
      const auto& val = kVals[rng.Next() % kVals.size()];
      const auto& tag = kTags[rng.Next() % kTags.size()];
      Exec(session, "INSERT OR REPLACE INTO items VALUES (" + std::to_string(id) + ", " +
                        sql_opt_str(name) + ", " + sql_opt_int(val) + ", " + sql_opt_str(tag) +
                        ")");
      oracle[id] = ItemRow{.name = name, .val = val, .tag = tag};
    } else if (op == 2U) {
      Exec(session, "DELETE FROM deltas");
      std::map<std::int64_t, std::pair<std::int64_t, std::optional<std::string>>> agg;
      const int n = static_cast<int>(1U + (rng.Next() % 4U));
      for (int j = 0; j < n; ++j) {
        const auto tid = static_cast<std::int64_t>(1U + (rng.Next() % 20U));
        const auto dl = static_cast<std::int64_t>(rng.Next() % 11U) - 5;
        const auto& nn = kNames[rng.Next() % kNames.size()];
        Exec(session, "INSERT INTO deltas VALUES (" + std::to_string(tid) + ", " +
                          std::to_string(dl) + ", " + sql_opt_str(nn) + ")");
        if (!agg.contains(tid)) {
          agg[tid] = {dl, nn};
        } else {
          auto& entry = agg[tid];
          entry.first += dl;
          if (nn.has_value()) {
            if (!entry.second.has_value() || *nn < *entry.second) {
              entry.second = nn;
            }
          }
        }
      }
      Exec(session,
           "UPDATE items AS dst "
           "SET (val, name) = (coalesce(dst.val, 0) + src.s, coalesce(src.mn, dst.name)) "
           "FROM (SELECT target_id, sum(delta) AS s, min(new_name) AS mn "
           "      FROM deltas GROUP BY target_id) AS src "
           "WHERE dst.id = src.target_id");
      for (const auto& [tid, upd] : agg) {
        if (const auto it = oracle.find(tid); it != oracle.end()) {
          it->second.val = it->second.val.value_or(0) + upd.first;
          if (upd.second.has_value()) {
            it->second.name = upd.second;
          }
        }
      }
    } else if (op == 3U) {
      const auto id = static_cast<std::int64_t>(1U + (rng.Next() % 20U));
      Exec(session, "DELETE FROM items WHERE id = " + std::to_string(id));
      oracle.erase(id);
    } else if (op == 4U) {
      Exec(session,
           "SAVEPOINT fuzz_sp;"
           "INSERT OR REPLACE INTO items VALUES (999, 'Temp', 123, 'tmp');"
           "UPDATE items SET val = -999 WHERE id <= 5;"
           "ROLLBACK TO fuzz_sp;"
           "RELEASE fuzz_sp;");
    } else if (op == 5U) {
      const auto k1_idx = rng.Next() % 4U;
      const std::string k1(1U, static_cast<char>('a' + k1_idx));
      const auto k2 = static_cast<std::int64_t>(1U + (rng.Next() % 5U));
      const auto& sc = kVals[rng.Next() % kVals.size()];
      const auto& lb = kTags[rng.Next() % kTags.size()];
      Exec(session, "INSERT INTO wr VALUES ('" + k1 + "', " + std::to_string(k2) + ", " +
                        sql_opt_int(sc) + ", " + sql_opt_str(lb) +
                        ") ON CONFLICT(k1, k2) DO UPDATE SET score = coalesce(excluded.score, "
                        "wr.score), label = coalesce(excluded.label, wr.label)");
    } else {
      std::vector<std::string> expected_alice;
      std::vector<std::string> expected_pct;
      for (const auto& [id, row] : oracle) {
        if (row.name.has_value() && ToLowerAscii(*row.name) == "alice") {
          expected_alice.push_back(std::to_string(id));
        }
        if (row.name.has_value() && row.name->find('%') != std::string::npos) {
          expected_pct.push_back(std::to_string(id));
        }
      }
      EXPECT_EQ(
          QueryFirstColumn(session, "SELECT id FROM items WHERE lower(name) = 'alice' ORDER BY id"),
          expected_alice);
      EXPECT_EQ(QueryFirstColumn(
                    session, "SELECT id FROM items WHERE name LIKE '%!%%' ESCAPE '!' ORDER BY id"),
                expected_pct);
      if (step % 50 == 0) {
        Exec(session, "REINDEX");
      }
    }
  }
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA integrity_check"), (std::vector<std::string>{"ok"}));
}

TEST(StageCfFuzzTest, Fts5BinaryLsmCorruptionAndQueryFuzz) {
  const ScopedTempDir tmp{"fts5_corrupt_fuzz"};
  const std::string base_db = tmp.FilePath("base_fts.db");

  {
    auto opened = WriteSession::Open(base_db);
    ASSERT_TRUE(opened.has_value());
    Exec(*opened, "CREATE VIRTUAL TABLE ft USING fts5(title, body, prefix='2')");
    for (int i = 1; i <= 25; ++i) {
      Exec(*opened, "INSERT INTO ft(rowid, title, body) VALUES (" + std::to_string(i) +
                        ", 'Title " + std::to_string(i) + " alpha', 'beta gamma delta word" +
                        std::to_string(i) + "')");
    }
    Exec(*opened, "INSERT INTO ft(ft) VALUES ('optimize')");
    Exec(*opened, "INSERT INTO ft(rowid, title, body) VALUES (40, 'Delta', 'alpha epsilon')");
    Exec(*opened, "DELETE FROM ft WHERE rowid IN (3, 7, 11)");
    Exec(*opened, "INSERT INTO ft(ft) VALUES ('integrity-check')");
  }

  const std::vector<std::uint8_t> base_bytes = ReadFileBytes(base_db);
  ASSERT_FALSE(base_bytes.empty());

  DeterministicRng rng{.state = 0xF755C077ULL};
  std::size_t clean_errors = 0U;
  for (int iter = 0; iter < 60; ++iter) {
    const std::string mut_db = tmp.FilePath("mut_" + std::to_string(iter) + ".db");
    WriteFileBytes(mut_db, base_bytes);

    {
      auto sess = WriteSession::Open(mut_db);
      ASSERT_TRUE(sess.has_value());
      const int mode = iter % 5;
      if (mode == 0) {
        const auto rows = QueryRows(*sess, "SELECT id FROM ft_data ORDER BY id");
        if (!rows.empty()) {
          const std::string& rid = rows[rng.Next() % rows.size()][0U];
          std::vector<std::uint8_t> garbage(static_cast<std::size_t>(1U + (rng.Next() % 24U)));
          for (std::uint8_t& b : garbage) {
            b = static_cast<std::uint8_t>(rng.Next() & 0xffU);
          }
          [[maybe_unused]] const Status st = TryExec(
              *sess, "UPDATE ft_data SET block = X'" + BytesToHex(garbage) + "' WHERE id = " + rid);
        }
      } else if (mode == 1) {
        static constexpr std::array<std::string_view, 4> kShadowTables = {
            "ft_data", "ft_idx", "ft_docsize", "ft_config"};
        const std::string_view tbl = kShadowTables[rng.Next() % kShadowTables.size()];
        [[maybe_unused]] const Status st =
            TryExec(*sess, "DELETE FROM " + std::string{tbl} +
                               " WHERE rowid = (SELECT min(rowid) FROM " + std::string{tbl} + ")");
      } else if (mode == 2) {
        std::vector<std::uint8_t> garbage(static_cast<std::size_t>(rng.Next() % 12U));
        for (std::uint8_t& b : garbage) {
          b = static_cast<std::uint8_t>(rng.Next() & 0xffU);
        }
        [[maybe_unused]] const Status st =
            TryExec(*sess, "UPDATE ft_idx SET pgno = X'" + BytesToHex(garbage) +
                               "' WHERE rowid = (SELECT min(rowid) FROM ft_idx)");
      } else if (mode == 3) {
        [[maybe_unused]] const Status st =
            TryExec(*sess, "UPDATE ft_config SET v = 999999 WHERE k = 'version'");
      } else {
        std::vector<std::uint8_t> garbage(static_cast<std::size_t>(rng.Next() % 10U));
        for (std::uint8_t& b : garbage) {
          b = static_cast<std::uint8_t>(rng.Next() & 0xffU);
        }
        [[maybe_unused]] const Status st = TryExec(
            *sess, "UPDATE ft_docsize SET sz = X'" + BytesToHex(garbage) + "' WHERE id = 1");
      }
    }

    {
      auto reopened = WriteSession::Open(mut_db);
      if (reopened.has_value()) {
        static constexpr std::array<std::string_view, 4> kOps = {
            "SELECT rowid FROM ft WHERE ft MATCH 'alpha' ORDER BY rowid",
            "SELECT rowid, bm25(ft), highlight(ft, 1, '[', ']'), snippet(ft, 1, '<', '>', '...', "
            "4) "
            "FROM ft WHERE ft MATCH 'beta' ORDER BY rowid",
            "SELECT rowid FROM ft WHERE ft MATCH 'al*' ORDER BY rowid",
            "INSERT INTO ft(ft) VALUES ('integrity-check')",
        };
        for (const std::string_view op : kOps) {
          const auto res = TryQueryRows(*reopened, op);
          if (!res.has_value()) {
            ++clean_errors;
          }
        }
      }
    }
    std::error_code ec;
    std::filesystem::remove(mut_db, ec);
  }
  EXPECT_GT(clean_errors, 0U);
}

TEST(StageCfFuzzTest, JsonbAndJson5MalformedByteFuzz) {
  auto opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(opened.has_value());
  WriteSession& session = *opened;

  const auto base_hex_rows = QueryFirstColumn(
      session, R"(SELECT hex(jsonb('{"a":1,"b":[true,false,null,"hi",-3.5,1e10]}')))");
  ASSERT_EQ(base_hex_rows.size(), 1U);
  std::vector<std::uint8_t> base_blob;
  const std::string& hex_str = base_hex_rows[0U];
  ASSERT_EQ(hex_str.size() % 2U, 0U);
  base_blob.reserve(hex_str.size() / 2U);
  for (std::size_t i = 0U; i < hex_str.size(); i += 2U) {
    const auto hex_nib = [](char c) -> unsigned {
      if (c >= '0' && c <= '9') {
        return static_cast<unsigned>(c - '0');
      }
      if (c >= 'a' && c <= 'f') {
        return static_cast<unsigned>(10 + (c - 'a'));
      }
      if (c >= 'A' && c <= 'F') {
        return static_cast<unsigned>(10 + (c - 'A'));
      }
      return 0U;
    };
    const unsigned hi = hex_nib(hex_str[i]);
    const unsigned lo = hex_nib(hex_str[i + 1U]);
    base_blob.push_back(static_cast<std::uint8_t>((hi << 4U) | lo));
  }

  DeterministicRng rng{.state = 0x4A534F4E42ULL};
  for (int i = 0; i < 400; ++i) {
    std::vector<std::uint8_t> blob;
    if (i < 200) {
      blob = base_blob;
      const int flips = static_cast<int>(1U + (rng.Next() % 3U));
      for (int f = 0; f < flips && !blob.empty(); ++f) {
        blob[rng.Next() % blob.size()] = static_cast<std::uint8_t>(rng.Next() & 0xffU);
      }
      if ((rng.Next() % 4U) == 0U && !blob.empty()) {
        blob.resize(rng.Next() % blob.size());
      }
    } else {
      blob.resize(rng.Next() % 32U);
      for (std::uint8_t& b : blob) {
        b = static_cast<std::uint8_t>(rng.Next() & 0xffU);
      }
    }
    const std::string hx = BytesToHex(blob);
    std::string valid_sql = "SELECT json_valid(X'";
    valid_sql.append(hx);
    valid_sql.append("', 4), json_valid(X'");
    valid_sql.append(hx);
    valid_sql.append("', 8), json_valid(X'");
    valid_sql.append(hx);
    valid_sql.append("', 12)");
    const auto validity = QueryRows(session, valid_sql);
    ASSERT_EQ(validity.size(), 1U);
    ASSERT_EQ(validity[0U].size(), 3U);
    const bool valid4 = validity[0U][0U] == "1";
    const bool valid8 = validity[0U][1U] == "1";
    const bool valid12 = validity[0U][2U] == "1";
    if (valid8) {
      EXPECT_TRUE(valid4) << "blob=" << hx;
    }
    EXPECT_EQ(valid12, valid4 || valid8) << "blob=" << hx;

    const auto j_res = TryQueryRows(session, "SELECT json(X'" + hx + "')");
    if (valid8) {
      EXPECT_TRUE(j_res.has_value()) << "strict valid JSONB rejected by json(): " << hx;
    }
    [[maybe_unused]] const auto t_res = TryQueryRows(session, "SELECT json_type(X'" + hx + "')");
    [[maybe_unused]] const auto e_res =
        TryQueryRows(session, "SELECT key, type FROM json_each(X'" + hx + "')");
  }
}

}  // namespace
}  // namespace modern_sqlite
