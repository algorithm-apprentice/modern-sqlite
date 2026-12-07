#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDir final {
 public:
  explicit TempDir(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("modern-sqlite-vacuum-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
            std::to_string(counter.fetch_add(1)));
    std::filesystem::create_directories(dir_);
  }

  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  [[nodiscard]] std::filesystem::path file(std::string_view name) const { return dir_ / name; }

 private:
  std::filesystem::path dir_;
};

template <typename T>
T Must(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void Exec(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  ASSERT_TRUE(prepared.statement.has_value()) << sql;
  while (true) {
    const auto step = Must(prepared.statement->Step());
    if (step == WriteStep::Done) {
      break;
    }
  }
  const auto finalized = prepared.statement->Finalize();
  if (!finalized.has_value()) {
    throw std::runtime_error(finalized.error().ToString());
  }
}

Status TryExec(WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (!prepared->statement.has_value()) {
    return {};
  }
  while (true) {
    auto step = prepared->statement->Step();
    if (!step.has_value()) {
      [[maybe_unused]] const Status fin = prepared->statement->Finalize();
      return std::unexpected(std::move(step.error()));
    }
    if (*step == WriteStep::Done) {
      break;
    }
  }
  return prepared->statement->Finalize();
}

std::vector<std::vector<SqlValue>> Query(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    return {};
  }
  std::vector<std::vector<SqlValue>> rows;
  while (true) {
    const auto step = Must(prepared.statement->Step());
    if (step == WriteStep::Done) {
      break;
    }
    std::vector<SqlValue> row;
    for (const SqlValue& val : prepared.statement->row()) {
      row.push_back(val.Clone());
    }
    rows.push_back(std::move(row));
  }
  const auto finalized = prepared.statement->Finalize();
  if (!finalized.has_value()) {
    throw std::runtime_error(finalized.error().ToString());
  }
  return rows;
}

std::int64_t QueryInt(WriteSession& session, std::string_view sql) {
  const auto rows = Query(session, sql);
  if (rows.empty() || rows[0].empty() || !rows[0][0].integer_value().has_value()) {
    throw std::runtime_error("expected integer scalar from: " + std::string{sql});
  }
  return *rows[0][0].integer_value();
}

std::string QueryText(WriteSession& session, std::string_view sql) {
  const auto rows = Query(session, sql);
  if (rows.empty() || rows[0].empty() || !rows[0][0].text_value().has_value()) {
    throw std::runtime_error("expected text scalar from: " + std::string{sql});
  }
  return std::string{rows[0][0].text_value()->bytes()};
}

std::string SqlQuotePath(const std::filesystem::path& path) {
  const std::string raw = path.string();
  std::string out;
  out.reserve(raw.size() + 2U);
  out.push_back('\'');
  for (const char ch : raw) {
    if (ch == '\'') {
      out.push_back('\'');
    }
    out.push_back(ch);
  }
  out.push_back('\'');
  return out;
}

TEST(VacuumTest, InPlaceVacuumReclaimsSpaceAndPreservesSchemaObjects) {
  TempDir dir{"in-place"};
  const auto db_path = dir.file("shrink.db");

  {
    WriteSession session = Must(WriteSession::Open(db_path.string()));
    Exec(session, "PRAGMA user_version = 42");
    Exec(session, "PRAGMA application_id = 123456");
    Exec(session,
         "CREATE TABLE docs("
         "id INTEGER PRIMARY KEY AUTOINCREMENT, "
         "tag TEXT NOT NULL, "
         "body TEXT, "
         "body_len INT GENERATED ALWAYS AS (length(body)) STORED, "
         "tag_upper TEXT GENERATED ALWAYS AS (upper(tag)) VIRTUAL)");
    Exec(session, "CREATE INDEX idx_docs_tag ON docs(tag)");
    Exec(session, "CREATE TABLE audit(msg TEXT)");
    Exec(session, "CREATE VIEW v_docs AS SELECT id, tag, body_len, tag_upper FROM docs");
    Exec(session,
         "CREATE TRIGGER tr_docs_ins AFTER INSERT ON docs BEGIN "
         "INSERT INTO audit VALUES ('ins:' || NEW.tag); END");

    Exec(session, "BEGIN");
    const std::string big_payload(2000U, 'x');
    for (int i = 1; i <= 60; ++i) {
      Exec(session, "INSERT INTO docs(tag, body) VALUES ('t" + std::to_string(i) + "', '" +
                        big_payload + "')");
    }
    Exec(session, "COMMIT");
    Exec(session, "ANALYZE");

    // Delete almost all rows so freelist grows significantly.
    Exec(session, "DELETE FROM docs WHERE id > 3");
    Exec(session, "DELETE FROM audit");

    const std::int64_t pages_before = QueryInt(session, "PRAGMA page_count");
    const std::int64_t free_before = QueryInt(session, "PRAGMA freelist_count");
    EXPECT_GT(free_before, 10);

    // Prepare a statement before VACUUM to confirm schema invalidation & recompile work cleanly.
    auto stmt = Must(session.Prepare(Utf8View{"SELECT count(*) FROM docs"}));
    ASSERT_TRUE(stmt.statement.has_value());
    ASSERT_EQ(WriteStep::Row, Must(stmt.statement->Step()));
    EXPECT_EQ(3, *stmt.statement->row()[0].integer_value());
    ASSERT_EQ(WriteStep::Done, Must(stmt.statement->Step()));
    ASSERT_TRUE(stmt.statement->Reset().has_value());

    // Execute in-place VACUUM!
    Exec(session, "VACUUM");

    const std::int64_t pages_after = QueryInt(session, "PRAGMA page_count");
    const std::int64_t free_after = QueryInt(session, "PRAGMA freelist_count");
    EXPECT_LT(pages_after, pages_before);
    EXPECT_EQ(free_after, 0);

    // Verify metadata, data, generated columns, views, triggers, AUTOINCREMENT, and integrity!
    EXPECT_EQ(42, QueryInt(session, "PRAGMA user_version"));
    EXPECT_EQ(123456, QueryInt(session, "PRAGMA application_id"));
    EXPECT_EQ("ok", QueryText(session, "PRAGMA integrity_check"));

    // Previously prepared statement still runs cleanly after VACUUM!
    ASSERT_EQ(WriteStep::Row, Must(stmt.statement->Step()));
    EXPECT_EQ(3, *stmt.statement->row()[0].integer_value());
    ASSERT_EQ(WriteStep::Done, Must(stmt.statement->Step()));
    ASSERT_TRUE(stmt.statement->Finalize().has_value());

    // Verify AUTOINCREMENT sequence preserved (next insert gets id 61, NOT 4!) and trigger fires!
    Exec(session, "INSERT INTO docs(tag, body) VALUES ('after', 'hello')");
    EXPECT_EQ(61, QueryInt(session, "SELECT max(id) FROM docs"));
    EXPECT_EQ("ins:after", QueryText(session, "SELECT msg FROM audit"));
    EXPECT_EQ(5, QueryInt(session, "SELECT body_len FROM v_docs WHERE id = 61"));
    EXPECT_EQ("AFTER", QueryText(session, "SELECT tag_upper FROM v_docs WHERE id = 61"));
  }

  // Reopen from disk and verify file size was actually truncated and DB is intact.
  {
    WriteSession reopened = Must(WriteSession::Open(db_path.string()));
    EXPECT_EQ("ok", QueryText(reopened, "PRAGMA integrity_check"));
    EXPECT_EQ(4, QueryInt(reopened, "SELECT count(*) FROM docs"));
    EXPECT_EQ(0, QueryInt(reopened, "PRAGMA freelist_count"));
  }
}

TEST(VacuumTest, VacuumInWalModeAndOnEmptyTempAndAttachedDatabases) {
  TempDir dir{"wal-attached"};
  const auto main_path = dir.file("wal_main.db");
  const auto aux_path = dir.file("aux.db");

  // 1. Empty DB VACUUM succeeds and initializes page 1.
  {
    WriteSession empty = Must(WriteSession::Open(":memory:"));
    Exec(empty, "VACUUM");
    EXPECT_EQ(1, QueryInt(empty, "PRAGMA page_count"));
    EXPECT_EQ("ok", QueryText(empty, "PRAGMA integrity_check"));
  }

  // 2. WAL mode in-place VACUUM preserves WAL mode, reclaims pages, and passes integrity_check.
  {
    WriteSession wal = Must(WriteSession::Open(main_path.string()));
    EXPECT_EQ("wal", QueryText(wal, "PRAGMA journal_mode = WAL"));
    Exec(wal, "CREATE TABLE t(id INTEGER PRIMARY KEY, payload TEXT)");
    const std::string pad(1500U, 'z');
    Exec(wal, "BEGIN");
    for (int i = 1; i <= 40; ++i) {
      Exec(wal, "INSERT INTO t VALUES (" + std::to_string(i) + ", '" + pad + "')");
    }
    Exec(wal, "COMMIT");
    Exec(wal, "DELETE FROM t WHERE id > 2");
    const std::int64_t before = QueryInt(wal, "PRAGMA page_count");

    Exec(wal, "VACUUM");
    EXPECT_EQ("wal", QueryText(wal, "PRAGMA journal_mode"));
    EXPECT_LT(QueryInt(wal, "PRAGMA page_count"), before);
    EXPECT_EQ(0, QueryInt(wal, "PRAGMA freelist_count"));
    EXPECT_EQ(2, QueryInt(wal, "SELECT count(*) FROM t"));
    EXPECT_EQ("ok", QueryText(wal, "PRAGMA integrity_check"));

    // 3. VACUUM temp and VACUUM aux.
    Exec(wal, "CREATE TEMP TABLE tmp(id INT, s TEXT)");
    Exec(wal, "INSERT INTO tmp VALUES (1, 'a'), (2, 'b')");
    Exec(wal, "VACUUM temp");
    EXPECT_EQ(2, QueryInt(wal, "SELECT count(*) FROM temp.tmp"));

    Exec(wal, "ATTACH DATABASE " + SqlQuotePath(aux_path) + " AS aux");
    Exec(wal, "CREATE TABLE aux.a(id INTEGER PRIMARY KEY, v TEXT)");
    Exec(wal, "BEGIN");
    for (int i = 1; i <= 30; ++i) {
      Exec(wal, "INSERT INTO aux.a VALUES (" + std::to_string(i) + ", '" + pad + "')");
    }
    Exec(wal, "COMMIT");
    Exec(wal, "DELETE FROM aux.a WHERE id > 1");
    Exec(wal, "VACUUM aux");
    EXPECT_EQ(1, QueryInt(wal, "SELECT count(*) FROM aux.a"));
    EXPECT_EQ("ok", QueryText(wal, "PRAGMA aux.integrity_check"));
    Exec(wal, "DETACH aux");
  }
}

TEST(VacuumTest, VacuumIntoCreatesCleanSnapshotSupportsReadOnlyAndRejectsErrors) {
  TempDir dir{"into"};
  const auto src_path = dir.file("src.db");
  const auto snap_path = dir.file("snap.db");
  const auto param_snap_path = dir.file("param_snap.db");
  const auto existing_path = dir.file("existing.db");

  {
    WriteSession src = Must(WriteSession::Open(src_path.string()));
    Exec(src, "PRAGMA user_version = 77");
    Exec(src, "CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT)");
    Exec(src, "CREATE INDEX idx_items_name ON items(name)");
    const std::string big(1500U, 'q');
    Exec(src, "BEGIN");
    for (int i = 1; i <= 30; ++i) {
      Exec(src, "INSERT INTO items VALUES (" + std::to_string(i) + ", '" + big + "')");
    }
    Exec(src, "COMMIT");
    Exec(src, "DELETE FROM items WHERE id > 2");
    EXPECT_GT(QueryInt(src, "PRAGMA freelist_count"), 5);

    // VACUUM INTO literal path creates compacted snapshot without modifying source freelist.
    Exec(src, "VACUUM INTO " + SqlQuotePath(snap_path));
    EXPECT_GT(QueryInt(src, "PRAGMA freelist_count"), 5);

    // Parameterized VACUUM INTO ?
    {
      auto prep = Must(src.Prepare(Utf8View{"VACUUM main INTO ?"}));
      ASSERT_TRUE(prep.statement.has_value());
      ASSERT_TRUE(prep.statement->Bind(1U, SqlValue::Text(param_snap_path.string())).has_value());
      ASSERT_EQ(WriteStep::Done, Must(prep.statement->Step()));
      ASSERT_TRUE(prep.statement->Finalize().has_value());
    }

    // Error paths: transaction active, non-text INTO, existing non-empty file, unknown schema.
    Exec(src, "BEGIN");
    EXPECT_FALSE(TryExec(src, "VACUUM").has_value());
    EXPECT_FALSE(TryExec(src, "VACUUM INTO " + SqlQuotePath(dir.file("tx.db"))).has_value());
    Exec(src, "ROLLBACK");

    EXPECT_FALSE(TryExec(src, "VACUUM INTO NULL").has_value());
    EXPECT_FALSE(TryExec(src, "VACUUM INTO 12345").has_value());
    EXPECT_FALSE(TryExec(src, "VACUUM nonexistent_schema").has_value());

    {
      std::ofstream out(existing_path, std::ios::binary);
      out << "existing content";
    }
    EXPECT_FALSE(TryExec(src, "VACUUM INTO " + SqlQuotePath(existing_path)).has_value());

    // Cannot VACUUM while another statement is actively mid-row.
    {
      auto active = Must(src.Prepare(Utf8View{"SELECT id FROM items ORDER BY id"}));
      ASSERT_TRUE(active.statement.has_value());
      ASSERT_EQ(WriteStep::Row, Must(active.statement->Step()));
      EXPECT_FALSE(TryExec(src, "VACUUM").has_value());
      ASSERT_TRUE(active.statement->Finalize().has_value());
    }
  }

  // Read-only source DB: in-place VACUUM fails with kReadOnly, VACUUM INTO succeeds!
  {
    WriteSession ro = Must(WriteSession::Open(src_path.string(), {.read_only = true}));
    const Status inplace_ro = TryExec(ro, "VACUUM");
    ASSERT_FALSE(inplace_ro.has_value());
    EXPECT_EQ(ErrorCode::ReadOnly, inplace_ro.error().code());

    const auto ro_snap = dir.file("ro_snap.db");
    Exec(ro, "VACUUM INTO " + SqlQuotePath(ro_snap));
    WriteSession check_ro = Must(WriteSession::Open(ro_snap.string()));
    EXPECT_EQ(2, QueryInt(check_ro, "SELECT count(*) FROM items"));
    EXPECT_EQ(0, QueryInt(check_ro, "PRAGMA freelist_count"));
    EXPECT_EQ(77, QueryInt(check_ro, "PRAGMA user_version"));
    EXPECT_EQ("ok", QueryText(check_ro, "PRAGMA integrity_check"));
  }

  // Verify both snapshots are compact and intact.
  for (const auto& p : {snap_path, param_snap_path}) {
    WriteSession s = Must(WriteSession::Open(p.string()));
    EXPECT_EQ(2, QueryInt(s, "SELECT count(*) FROM items"));
    EXPECT_EQ(0, QueryInt(s, "PRAGMA freelist_count"));
    EXPECT_EQ(77, QueryInt(s, "PRAGMA user_version"));
    EXPECT_EQ("ok", QueryText(s, "PRAGMA integrity_check"));
  }
}

TEST(VacuumTest, VacuumPreservesNonDefaultPageSizeOnFreshConnection) {
  const TempDir dir{"page-size-8k"};
  const auto db_path = dir.file("page8k.db");

  {
    WriteSession s = Must(WriteSession::Open(db_path.string(), {.create_if_missing = true}));
    Exec(s, "PRAGMA page_size = 8192");
    Exec(s, "CREATE TABLE t(id INTEGER PRIMARY KEY, body TEXT)");
    Exec(s, "BEGIN");
    for (int i = 1; i <= 40; ++i) {
      Exec(s, "INSERT INTO t VALUES(" + std::to_string(i) + ", '" + std::string(400, 'x') + "')");
    }
    Exec(s, "COMMIT");
    Exec(s, "DELETE FROM t WHERE id > 10");
    EXPECT_EQ(8192, QueryInt(s, "PRAGMA page_size"));
  }

  // Reopen fresh and execute VACUUM as the very first statement (before any read loads header).
  {
    WriteSession fresh = Must(WriteSession::Open(db_path.string()));
    Exec(fresh, "VACUUM");
    EXPECT_EQ(8192, QueryInt(fresh, "PRAGMA page_size"));
    EXPECT_EQ(10, QueryInt(fresh, "SELECT count(*) FROM t"));
    EXPECT_EQ(0, QueryInt(fresh, "PRAGMA freelist_count"));
    EXPECT_EQ("ok", QueryText(fresh, "PRAGMA integrity_check"));
  }
}

TEST(VacuumTest, VacuumAndVacuumIntoSupportFts5AndDroppedAutoincrement) {
  const TempDir dir{"fts5-autoinc"};
  const auto db_path = dir.file("fts.db");
  const auto into_path = dir.file("fts_into.db");

  {
    WriteSession s = Must(WriteSession::Open(db_path.string(), {.create_if_missing = true}));
    Exec(s, "CREATE TABLE old_seq(id INTEGER PRIMARY KEY AUTOINCREMENT, v TEXT)");
    Exec(s, "INSERT INTO old_seq(v) VALUES('a'), ('b')");
    Exec(s, "DROP TABLE old_seq");

    Exec(s, "CREATE VIRTUAL TABLE docs USING fts5(title, body)");
    Exec(s, "INSERT INTO docs(rowid, title, body) VALUES(1, 'alpha', 'modern sqlite engine')");
    Exec(s, "INSERT INTO docs(rowid, title, body) VALUES(2, 'beta', 'temporary row')");
    Exec(s, "INSERT INTO docs(rowid, title, body) VALUES(3, 'gamma', 'modern full text search')");
    Exec(s, "DELETE FROM docs WHERE rowid = 2");

    // In-place VACUUM with both an FTS5 table and an orphaned sqlite_sequence table.
    Exec(s, "VACUUM");
    EXPECT_EQ(2, QueryInt(s, "SELECT count(*) FROM docs WHERE docs MATCH 'modern'"));
    EXPECT_EQ(0, QueryInt(s, "SELECT count(*) FROM docs WHERE docs MATCH 'temporary'"));
    EXPECT_EQ("ok", QueryText(s, "PRAGMA integrity_check"));

    // VACUUM INTO with FTS5 table.
    Exec(s, "VACUUM INTO " + SqlQuotePath(into_path));
  }

  {
    WriteSession copy = Must(WriteSession::Open(into_path.string()));
    EXPECT_EQ(2, QueryInt(copy, "SELECT count(*) FROM docs WHERE docs MATCH 'modern'"));
    EXPECT_EQ("ok", QueryText(copy, "PRAGMA integrity_check"));
  }
}

TEST(VacuumTest, VacuumAdvancesChangeCounterForConcurrentReaderCacheInvalidation) {
  const TempDir dir{"change-counter"};
  const auto db_path = dir.file("cc.db");

  WriteSession writer = Must(WriteSession::Open(db_path.string(), {.create_if_missing = true}));
  Exec(writer, "CREATE TABLE t(id INTEGER PRIMARY KEY, val TEXT)");
  // Commit several transactions so file_change_counter > 1 (staging DB would have counter == 1).
  Exec(writer, "INSERT INTO t VALUES(1, 'v1')");
  Exec(writer, "INSERT INTO t VALUES(2, 'v2')");
  Exec(writer, "DELETE FROM t WHERE id = 1");

  WriteSession reader = Must(WriteSession::Open(db_path.string()));
  EXPECT_EQ(1, QueryInt(reader, "SELECT count(*) FROM t"));
  EXPECT_EQ("v2", QueryText(reader, "SELECT val FROM t WHERE id = 2"));

  // Modify + VACUUM on writer; reader must detect the advanced file_change_counter and invalidate
  // its page cache rather than serving stale pages.
  Exec(writer, "UPDATE t SET val = 'after-vacuum' WHERE id = 2");
  Exec(writer, "VACUUM");

  EXPECT_EQ("after-vacuum", QueryText(reader, "SELECT val FROM t WHERE id = 2"));
  EXPECT_EQ("ok", QueryText(reader, "PRAGMA integrity_check"));
}

TEST(VacuumTest, VacuumInvalidatesOpenBlobHandles) {
  const TempDir dir{"blob-expire"};
  const auto db_path = dir.file("blob.db");

  WriteSession s = Must(WriteSession::Open(db_path.string(), {.create_if_missing = true}));
  Exec(s, "CREATE TABLE b(id INTEGER PRIMARY KEY, data BLOB)");
  Exec(s, "INSERT INTO b VALUES(1, X'01020304')");

  auto blob = Must(s.OpenBlob("main", "b", "data", 1, true));
  Exec(s, "VACUUM");

  const std::array<std::byte, 4> patch{std::byte{0xAA}, std::byte{0xBB}, std::byte{0xCC},
                                       std::byte{0xDD}};
  const Status write_res = s.WriteBlob(blob, 0U, ByteView{patch});
  EXPECT_FALSE(write_res.has_value());
  EXPECT_EQ("ok", QueryText(s, "PRAGMA integrity_check"));
}

TEST(VacuumTest, VacuumIntoRejectsExistingNonAsciiUtf8File) {
  const TempDir dir{"utf8-into"};
  const auto db_path = dir.file("src.db");
  const std::string utf8_name = "caf\xC3\xA9_out.db";
  std::u8string u8_name;
  for (const char ch : utf8_name) {
    u8_name.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
  }
  const std::filesystem::path existing_fs =
      dir.file("x").parent_path() / std::filesystem::path{u8_name};
  {
    std::ofstream out(existing_fs, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    out << "preserve-me";
  }

  // Convert full path to UTF-8 string cleanly.
  const std::u8string full_u8 = existing_fs.u8string();
  std::string full_utf8;
  full_utf8.reserve(full_u8.size());
  for (const char8_t ch : full_u8) {
    full_utf8.push_back(static_cast<char>(ch));
  }
  std::string quoted = "'";
  for (const char ch : full_utf8) {
    if (ch == '\'') {
      quoted.push_back('\'');
    }
    quoted.push_back(ch);
  }
  quoted.push_back('\'');

  WriteSession s = Must(WriteSession::Open(db_path.string(), {.create_if_missing = true}));
  Exec(s, "CREATE TABLE t(x INT)");
  Exec(s, "INSERT INTO t VALUES(1)");
  const Status res = TryExec(s, "VACUUM INTO " + quoted);
  EXPECT_FALSE(res.has_value());

  std::ifstream check(existing_fs, std::ios::binary);
  std::string content((std::istreambuf_iterator<char>(check)), std::istreambuf_iterator<char>());
  EXPECT_EQ("preserve-me", content);
}

}  // namespace
}  // namespace modern_sqlite
