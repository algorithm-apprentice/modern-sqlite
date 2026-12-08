#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("modern-sqlite-pragma-" + std::string{label} + "-" + std::to_string(stamp) + "-" +
         std::to_string(counter.fetch_add(1)));
    std::filesystem::create_directories(dir);
    dir_ = dir;
    path_ = dir / "test.db";
  }

  ~TempDatabase() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path dir_;
  std::filesystem::path path_;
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
  ASSERT_TRUE(prepared.statement.has_value());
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
      static_cast<void>(prepared->statement->Finalize());
      return std::unexpected(std::move(step.error()));
    }
    if (*step == WriteStep::Done) {
      break;
    }
  }
  return prepared->statement->Finalize();
}

std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return "NULL";
    case SqlValueType::Integer: {
      const auto v = value.integer_value();
      return v.has_value() ? std::to_string(*v) : "?";
    }
    case SqlValueType::Real: {
      const auto v = value.real_value();
      return v.has_value() ? std::to_string(*v) : "?";
    }
    case SqlValueType::Text: {
      const auto v = value.text_value();
      return v.has_value() ? std::string{v->bytes()} : "?";
    }
    case SqlValueType::Blob: {
      const auto v = value.blob_value();
      return v.has_value() ? ("BLOB(" + std::to_string(v->size()) + ")") : "?";
    }
  }
  return "?";
}

std::vector<std::string> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  std::vector<std::string> rows;
  while (true) {
    const auto step = Must(prepared.statement->Step());
    if (step == WriteStep::Done) {
      break;
    }
    std::string line;
    const auto vals = prepared.statement->row();
    for (std::size_t i = 0; i < vals.size(); ++i) {
      if (i > 0U) {
        line.push_back('|');
      }
      line.append(FormatValue(vals[i]));
    }
    rows.push_back(std::move(line));
  }
  const auto finalized = prepared.statement->Finalize();
  if (!finalized.has_value()) {
    throw std::runtime_error(finalized.error().ToString());
  }
  return rows;
}

std::vector<std::string> QueryColumnNames(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  std::vector<std::string> cols;
  for (const auto& meta : prepared.statement->result_columns()) {
    cols.push_back(meta.name);
  }
  static_cast<void>(prepared.statement->Finalize());
  return cols;
}

TEST(CorePragmas, SchemaIntrospection) {
  TempDatabase db("introspect");
  auto session = Must(WriteSession::Open(db.path().string()));

  Exec(session,
       "CREATE TABLE t(a INT DEFAULT 5, b TEXT NOT NULL DEFAULT 'hi', c INT DEFAULT (1+2), "
       "v INT GENERATED ALWAYS AS (a * 2) VIRTUAL, s INT GENERATED ALWAYS AS (a + 1) STORED, "
       "d INT DEFAULT NULL, e, PRIMARY KEY(b, a))");
  Exec(session, "CREATE INDEX i1 ON t(a)");
  Exec(session, "CREATE UNIQUE INDEX i2 ON t(b COLLATE NOCASE DESC, a)");
  Exec(session, "CREATE VIEW v1 AS SELECT a, b FROM t");
  Exec(session, "CREATE TABLE p(id INTEGER PRIMARY KEY, u INT UNIQUE)");
  Exec(session,
       "CREATE TABLE ch(x INT, y INT, "
       "FOREIGN KEY(x) REFERENCES p ON DELETE CASCADE, "
       "FOREIGN KEY(y) REFERENCES p(u) ON UPDATE RESTRICT)");

  EXPECT_EQ(QueryColumnNames(session, "PRAGMA table_info(t)"),
            (std::vector<std::string>{"cid", "name", "type", "notnull", "dflt_value", "pk"}));
  EXPECT_EQ(QueryRows(session, "PRAGMA table_info(t)"), (std::vector<std::string>{
                                                            "0|a|INT|0|5|2",
                                                            "1|b|TEXT|1|'hi'|1",
                                                            "2|c|INT|0|1+2|0",
                                                            "3|d|INT|0|NULL|0",
                                                            "4|e||0|NULL|0",
                                                        }));
  EXPECT_EQ(
      QueryColumnNames(session, "PRAGMA table_xinfo(t)"),
      (std::vector<std::string>{"cid", "name", "type", "notnull", "dflt_value", "pk", "hidden"}));
  EXPECT_EQ(QueryRows(session, "PRAGMA table_xinfo(t)"), (std::vector<std::string>{
                                                             "0|a|INT|0|5|2|0",
                                                             "1|b|TEXT|1|'hi'|1|0",
                                                             "2|c|INT|0|1+2|0|0",
                                                             "3|v|INT|0|NULL|0|2",
                                                             "4|s|INT|0|NULL|0|3",
                                                             "5|d|INT|0|NULL|0|0",
                                                             "6|e||0|NULL|0|0",
                                                         }));
  EXPECT_EQ(QueryRows(session, "PRAGMA table_info(v1)"),
            (std::vector<std::string>{"0|a|INT|0|NULL|0", "1|b|TEXT|0|NULL|0"}));
  EXPECT_EQ(QueryRows(session, "PRAGMA table_info(sqlite_schema)"), (std::vector<std::string>{
                                                                        "0|type|TEXT|0|NULL|0",
                                                                        "1|name|TEXT|0|NULL|0",
                                                                        "2|tbl_name|TEXT|0|NULL|0",
                                                                        "3|rootpage|INT|0|NULL|0",
                                                                        "4|sql|TEXT|0|NULL|0",
                                                                    }));
  EXPECT_TRUE(QueryRows(session, "PRAGMA table_info(no_such_tbl)").empty());

  // index_list (LIFO), index_info, index_xinfo.
  EXPECT_EQ(QueryRows(session, "PRAGMA index_list(t)"), (std::vector<std::string>{
                                                            "0|i2|1|c|0",
                                                            "1|i1|0|c|0",
                                                            "2|sqlite_autoindex_t_1|1|pk|0",
                                                        }));
  EXPECT_EQ(QueryRows(session, "PRAGMA index_info(i2)"),
            (std::vector<std::string>{"0|1|b", "1|0|a"}));
  EXPECT_EQ(QueryRows(session, "PRAGMA index_xinfo(i2)"), (std::vector<std::string>{
                                                              "0|1|b|1|NOCASE|1",
                                                              "1|0|a|0|BINARY|1",
                                                              "2|-1|NULL|0|BINARY|0",
                                                          }));
  EXPECT_TRUE(QueryRows(session, "PRAGMA index_info(no_such_idx)").empty());

  // foreign_key_list (LIFO).
  EXPECT_EQ(QueryRows(session, "PRAGMA foreign_key_list(ch)"),
            (std::vector<std::string>{
                "0|0|p|y|u|RESTRICT|NO ACTION|NONE",
                "1|0|p|x|NULL|NO ACTION|CASCADE|NONE",
            }));
  EXPECT_TRUE(QueryRows(session, "PRAGMA foreign_key_list(t)").empty());

  // table_list and database_list.
  EXPECT_EQ(QueryRows(session, "PRAGMA table_list(t)"),
            (std::vector<std::string>{"main|t|table|7|0|0"}));
  EXPECT_EQ(QueryRows(session, "PRAGMA table_list(v1)"),
            (std::vector<std::string>{"main|v1|view|2|0|0"}));
  const auto db_list = QueryRows(session, "PRAGMA database_list");
  ASSERT_EQ(db_list.size(), 1U);
  EXPECT_EQ(db_list[0].substr(0U, 7U), "0|main|");
}

TEST(CorePragmas, StorageHeaderJournalAndConfig) {
  TempDatabase db("storage");
  {
    auto session = Must(WriteSession::Open(db.path().string()));

    // Default values on empty DB.
    EXPECT_EQ(QueryRows(session, "PRAGMA page_size"), (std::vector<std::string>{"4096"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA cache_size"), (std::vector<std::string>{"-2000"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA synchronous"), (std::vector<std::string>{"2"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA journal_mode"), (std::vector<std::string>{"delete"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA encoding"), (std::vector<std::string>{"UTF-8"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA user_version"), (std::vector<std::string>{"0"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA schema_version"), (std::vector<std::string>{"0"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA application_id"), (std::vector<std::string>{"0"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA page_count"), (std::vector<std::string>{"0"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA freelist_count"), (std::vector<std::string>{"0"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA busy_timeout"), (std::vector<std::string>{"0"}));
    EXPECT_TRUE(QueryRows(session, "PRAGMA nonexistent_xyz").empty());
    EXPECT_TRUE(QueryRows(session, "PRAGMA nonexistent_xyz = 1").empty());

    // page_size before DB init.
    Exec(session, "PRAGMA page_size = 1024");
    EXPECT_EQ(QueryRows(session, "PRAGMA page_size"), (std::vector<std::string>{"1024"}));
    Exec(session, "PRAGMA page_size = 1000");  // invalid: ignored
    EXPECT_EQ(QueryRows(session, "PRAGMA page_size"), (std::vector<std::string>{"1024"}));

    // Header writes initialize DB with 1024-byte pages and participate in ROLLBACK!
    Exec(session, "PRAGMA user_version = -5");
    Exec(session, "PRAGMA application_id = 123456");
    EXPECT_EQ(QueryRows(session, "PRAGMA user_version"), (std::vector<std::string>{"-5"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA application_id"), (std::vector<std::string>{"123456"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA page_count"), (std::vector<std::string>{"1"}));
    Exec(session, "PRAGMA page_size = 8192");  // after DB init: no-op
    EXPECT_EQ(QueryRows(session, "PRAGMA page_size"), (std::vector<std::string>{"1024"}));

    Exec(session, "BEGIN");
    EXPECT_FALSE(TryExec(session, "PRAGMA journal_mode = WAL").has_value());
    Exec(session, "PRAGMA user_version = 99");
    EXPECT_EQ(QueryRows(session, "PRAGMA user_version"), (std::vector<std::string>{"99"}));
    EXPECT_FALSE(TryExec(session, "PRAGMA synchronous = NORMAL").has_value());
    // Inside a write transaction, SQLite returns the current journal_mode unchanged.
    EXPECT_EQ(QueryRows(session, "PRAGMA journal_mode = WAL"),
              (std::vector<std::string>{"delete"}));
    Exec(session, "ROLLBACK");
    EXPECT_EQ(QueryRows(session, "PRAGMA user_version"), (std::vector<std::string>{"-5"}));

    // synchronous, cache_size, busy_timeout, journal_mode, wal_checkpoint, wal_autocheckpoint.
    Exec(session, "PRAGMA synchronous = NORMAL");
    EXPECT_EQ(QueryRows(session, "PRAGMA synchronous"), (std::vector<std::string>{"1"}));
    Exec(session, "PRAGMA synchronous = 3");
    EXPECT_EQ(QueryRows(session, "PRAGMA synchronous"), (std::vector<std::string>{"3"}));
    Exec(session, "PRAGMA cache_size = 64");
    EXPECT_EQ(QueryRows(session, "PRAGMA cache_size"), (std::vector<std::string>{"64"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA busy_timeout = 250"), (std::vector<std::string>{"250"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA busy_timeout = -10"), (std::vector<std::string>{"0"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA wal_checkpoint(PASSIVE)"),
              (std::vector<std::string>{"0|-1|-1"}));

    EXPECT_EQ(QueryRows(session, "PRAGMA journal_mode = WAL"), (std::vector<std::string>{"wal"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA wal_autocheckpoint = 500"),
              (std::vector<std::string>{"500"}));
    Exec(session, "CREATE TABLE data(id INTEGER PRIMARY KEY, body TEXT)");
    Exec(session, "INSERT INTO data VALUES (1, 'hello'), (2, 'world')");
    const auto ckpt = QueryRows(session, "PRAGMA wal_checkpoint(TRUNCATE)");
    ASSERT_EQ(ckpt.size(), 1U);
    EXPECT_EQ(ckpt[0].substr(0U, 2U), "0|");
    EXPECT_EQ(QueryRows(session, "PRAGMA journal_mode = DELETE"),
              (std::vector<std::string>{"delete"}));

    // freelist_count grows on DROP TABLE!
    Exec(session, "CREATE TABLE dropme(id INTEGER PRIMARY KEY, s TEXT)");
    const std::string big(2500U, 'A');
    for (int i = 1; i <= 5; ++i) {
      Exec(session, "INSERT INTO dropme VALUES (" + std::to_string(i) + ", '" + big + "')");
    }
    EXPECT_EQ(QueryRows(session, "PRAGMA freelist_count"), (std::vector<std::string>{"0"}));
    Exec(session, "DROP TABLE dropme");
    EXPECT_GT(std::stoll(QueryRows(session, "PRAGMA freelist_count")[0]), 5);

    // schema_version update persists.
    Exec(session, "PRAGMA schema_version = 42");
    EXPECT_EQ(QueryRows(session, "PRAGMA schema_version"), (std::vector<std::string>{"42"}));
  }

  // Reopen persistence check.
  {
    auto reopened = Must(WriteSession::Open(db.path().string()));
    EXPECT_EQ(QueryRows(reopened, "PRAGMA page_size"), (std::vector<std::string>{"1024"}));
    EXPECT_EQ(QueryRows(reopened, "PRAGMA user_version"), (std::vector<std::string>{"-5"}));
    EXPECT_EQ(QueryRows(reopened, "PRAGMA application_id"), (std::vector<std::string>{"123456"}));
    EXPECT_EQ(QueryRows(reopened, "PRAGMA schema_version"), (std::vector<std::string>{"42"}));
  }
}

TEST(CorePragmas, IntegrityAndQuickCheckDetectCorruption) {
  TempDatabase db("integrity");
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    EXPECT_EQ(QueryRows(session, "PRAGMA integrity_check"), (std::vector<std::string>{"ok"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA quick_check"), (std::vector<std::string>{"ok"}));

    Exec(session,
         "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT NOT NULL CHECK(a > 0), b TEXT UNIQUE)");
    Exec(session, "CREATE INDEX idx_t_a ON t(a DESC)");
    const std::string big(5000U, 'M');
    Exec(session, "INSERT INTO t VALUES (1, 10, '" + big + "'), (2, 20, 'second')");
    EXPECT_EQ(QueryRows(session, "PRAGMA integrity_check"), (std::vector<std::string>{"ok"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA quick_check"), (std::vector<std::string>{"ok"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA integrity_check(t)"), (std::vector<std::string>{"ok"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA quick_check(t)"), (std::vector<std::string>{"ok"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA integrity_check(5)"), (std::vector<std::string>{"ok"}));
    EXPECT_FALSE(TryExec(session, "PRAGMA integrity_check(no_such_tbl)").has_value());

    // Works inside an uncommitted write transaction too!
    Exec(session, "BEGIN");
    Exec(session, "INSERT INTO t VALUES (3, 30, 'third')");
    EXPECT_EQ(QueryRows(session, "PRAGMA integrity_check"), (std::vector<std::string>{"ok"}));
    Exec(session, "COMMIT");
  }

  // Corrupt page 1 freelist_page_count (offset 36..39) to 1 while first_trunk == 0.
  {
    std::fstream f(db.path(), std::ios::in | std::ios::out | std::ios::binary);
    ASSERT_TRUE(f.is_open());
    f.seekp(39);
    const char bad = 1;
    f.write(&bad, 1);
    f.flush();
  }
  {
    auto session = Must(WriteSession::Open(db.path().string()));
    const auto ic = QueryRows(session, "PRAGMA integrity_check");
    ASSERT_FALSE(ic.empty());
    EXPECT_NE(ic[0], "ok");
    const auto qc = QueryRows(session, "PRAGMA quick_check");
    ASSERT_FALSE(qc.empty());
    EXPECT_NE(qc[0], "ok");
    // PRAGMA integrity_check(sqlite_schema) also checks freelist!
    const auto sc = QueryRows(session, "PRAGMA integrity_check(sqlite_schema)");
    ASSERT_FALSE(sc.empty());
    EXPECT_NE(sc[0], "ok");
  }
}

TEST(CorePragmas, AdversarialReviewRegressions) {
  // #2: Autocommit header write PRAGMA resets PRAGMA defer_foreign_keys to 0.
  {
    TempDatabase db("adv_defer_fk");
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "PRAGMA defer_foreign_keys = ON");
    EXPECT_EQ(QueryRows(session, "PRAGMA defer_foreign_keys"), (std::vector<std::string>{"1"}));
    Exec(session, "PRAGMA user_version = 1");
    EXPECT_EQ(QueryRows(session, "PRAGMA defer_foreign_keys"), (std::vector<std::string>{"0"}));
  }

  // #3: Deferred BEGIN before any read/write allows PRAGMA page_size = 1024.
  {
    TempDatabase db("adv_deferred_ps");
    auto session = Must(WriteSession::Open(db.path().string()));
    Exec(session, "BEGIN");
    Exec(session, "PRAGMA page_size = 1024");
    Exec(session, "CREATE TABLE t(x INT)");
    Exec(session, "COMMIT");
    EXPECT_EQ(QueryRows(session, "PRAGMA page_size"), (std::vector<std::string>{"1024"}));
  }

  // #4: BEGIN IMMEDIATE rejects PRAGMA journal_mode = WAL; multi-connection WAL -> DELETE switch
  // and cross-connection PRAGMA wal_checkpoint work even after conn_b previously saw DELETE mode.
  {
    TempDatabase db("adv_multi_wal");
    auto conn_b = Must(WriteSession::Open(db.path().string()));
    {
      auto conn_a = Must(WriteSession::Open(db.path().string()));
      Exec(conn_a, "CREATE TABLE t(x INT)");
      Exec(conn_a, "INSERT INTO t VALUES (1)");
      EXPECT_EQ(QueryRows(conn_b, "SELECT x FROM t"), (std::vector<std::string>{"1"}));

      // BEGIN IMMEDIATE enters kWriterLocked (no dirty pages yet) -> journal_mode=WAL must error.
      Exec(conn_a, "BEGIN IMMEDIATE");
      EXPECT_FALSE(TryExec(conn_a, "PRAGMA journal_mode = WAL").has_value());
      Exec(conn_a, "ROLLBACK");

      // conn_a enables WAL and writes a row; conn_b tests NOOP (does not checkpoint) then TRUNCATE!
      EXPECT_EQ(QueryRows(conn_a, "PRAGMA journal_mode = WAL"), (std::vector<std::string>{"wal"}));
      Exec(conn_a, "INSERT INTO t VALUES (2)");
      const auto noop = QueryRows(conn_b, "PRAGMA wal_checkpoint(NOOP)");
      ASSERT_EQ(noop.size(), 1U);
      EXPECT_EQ(noop[0].substr(0U, 2U), "0|");
      EXPECT_NE(noop[0], "0|-1|-1");
      EXPECT_TRUE(noop[0].ends_with("|0"));
      const auto ckpt = QueryRows(conn_b, "PRAGMA wal_checkpoint(TRUNCATE)");
      ASSERT_EQ(ckpt.size(), 1U);
      EXPECT_EQ(ckpt[0].substr(0U, 2U), "0|");
      EXPECT_NE(ckpt[0], "0|-1|-1");
    }
    // With conn_a closed, conn_b (which originally saw DELETE mode) switches back to DELETE!
    EXPECT_EQ(QueryRows(conn_b, "PRAGMA journal_mode = DELETE"),
              (std::vector<std::string>{"delete"}));
    auto conn_c = Must(WriteSession::Open(db.path().string()));
    EXPECT_EQ(QueryRows(conn_c, "SELECT count(*) FROM t"), (std::vector<std::string>{"2"}));
  }

  // #6 & #7 & #9: Unknown schema, hex & 32-bit overflow, synchronous edge values, invalid encoding,
  // duplicate PK column, view BLOB affinity, integrity_check(view), SetBusyHandler resets timeout.
  {
    TempDatabase db("adv_parsing");
    auto session = Must(WriteSession::Open(db.path().string()));
    EXPECT_FALSE(TryExec(session, "PRAGMA bogus.page_size").has_value());
    EXPECT_FALSE(TryExec(session, "PRAGMA encoding = 'garbage'").has_value());
    EXPECT_FALSE(TryExec(session, "PRAGMA encoding = 'UTF-16'").has_value());
    EXPECT_TRUE(TryExec(session, "PRAGMA encoding = 'UTF-8'").has_value());

    Exec(session, "PRAGMA foreign_keys = +1");
    EXPECT_EQ(QueryRows(session, "PRAGMA foreign_keys"), (std::vector<std::string>{"1"}));
    Exec(session, "PRAGMA foreign_keys = -1");
    EXPECT_EQ(QueryRows(session, "PRAGMA foreign_keys"), (std::vector<std::string>{"0"}));
    Exec(session, "PRAGMA foreign_keys = 0x1");
    EXPECT_EQ(QueryRows(session, "PRAGMA foreign_keys"), (std::vector<std::string>{"1"}));

    Exec(session, "PRAGMA application_id = 0x47504b47");
    EXPECT_EQ(QueryRows(session, "PRAGMA application_id"),
              (std::vector<std::string>{"1196444487"}));
    Exec(session, "PRAGMA user_version = 3000000000");
    EXPECT_EQ(QueryRows(session, "PRAGMA user_version"), (std::vector<std::string>{"0"}));

    Exec(session, "PRAGMA synchronous = ON");
    EXPECT_EQ(QueryRows(session, "PRAGMA synchronous"), (std::vector<std::string>{"1"}));
    Exec(session, "PRAGMA synchronous = FALSE");
    EXPECT_EQ(QueryRows(session, "PRAGMA synchronous"), (std::vector<std::string>{"0"}));
    Exec(session, "PRAGMA synchronous = garbage");
    EXPECT_EQ(QueryRows(session, "PRAGMA synchronous"), (std::vector<std::string>{"1"}));
    Exec(session, "PRAGMA synchronous = 4");
    EXPECT_EQ(QueryRows(session, "PRAGMA synchronous"), (std::vector<std::string>{"4"}));

    Exec(session, "CREATE TABLE t(a INT, e)");
    Exec(session, "CREATE VIEW v AS SELECT a, e, 1+1 AS s, CAST(1 AS BLOB) AS b FROM t");
    EXPECT_EQ(QueryRows(session, "PRAGMA table_info(v)"), (std::vector<std::string>{
                                                              "0|a|INT|0|NULL|0",
                                                              "1|e|BLOB|0|NULL|0",
                                                              "2|s||0|NULL|0",
                                                              "3|b|BLOB|0|NULL|0",
                                                          }));
    EXPECT_EQ(QueryRows(session, "PRAGMA integrity_check(v)"), (std::vector<std::string>{"ok"}));
    EXPECT_EQ(QueryRows(session, "PRAGMA integrity_check(0)"), (std::vector<std::string>{"ok"}));

    Exec(session, "CREATE TABLE dup(a INT, b INT, PRIMARY KEY(a, b, a))");
    EXPECT_EQ(QueryRows(session, "PRAGMA table_info(dup)"),
              (std::vector<std::string>{"0|a|INT|0|NULL|1", "1|b|INT|0|NULL|2"}));

    // wal_checkpoint in deferred BEGIN succeeds; inside active write transaction returns kLocked.
    Exec(session, "BEGIN");
    EXPECT_EQ(QueryRows(session, "PRAGMA wal_checkpoint"), (std::vector<std::string>{"0|-1|-1"}));
    Exec(session, "INSERT INTO t VALUES (1, 2)");
    const auto locked = TryExec(session, "PRAGMA wal_checkpoint");
    ASSERT_FALSE(locked.has_value());
    EXPECT_EQ(locked.error().code(), ErrorCode::Locked);
    Exec(session, "ROLLBACK");

    // SetBusyHandler resets busy_timeout to 0.
    EXPECT_EQ(QueryRows(session, "PRAGMA busy_timeout = 300"), (std::vector<std::string>{"300"}));
    session.SetBusyHandler([](std::uint32_t) { return false; });
    EXPECT_EQ(QueryRows(session, "PRAGMA busy_timeout"), (std::vector<std::string>{"0"}));
  }

  // #5: Full PRAGMA integrity_check detects index key mismatch with matching row count & order,
  // while PRAGMA quick_check skips index cross-checking.
  {
    TempDatabase db("adv_index_mismatch");
    std::int64_t idx_root = 0;
    {
      auto session = Must(WriteSession::Open(db.path().string()));
      Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, tag TEXT)");
      Exec(session, "CREATE INDEX idx_tag ON t(tag)");
      Exec(session, "INSERT INTO t VALUES (1, 'ALPHA'), (2, 'OMEGA')");
      const auto roots =
          QueryRows(session, "SELECT rootpage FROM sqlite_schema WHERE name = 'idx_tag'");
      ASSERT_EQ(roots.size(), 1U);
      idx_root = std::stoll(roots[0]);
      ASSERT_GE(idx_root, 2);
      EXPECT_EQ(QueryRows(session, "PRAGMA integrity_check"), (std::vector<std::string>{"ok"}));
    }
    // Mutate 'ALPHA' -> 'ALPHB' inside the index root page only (count & sort order stay valid).
    {
      std::fstream f(db.path(), std::ios::in | std::ios::out | std::ios::binary);
      ASSERT_TRUE(f.is_open());
      const std::streamoff page_offset = static_cast<std::streamoff>(idx_root - 1) * 4096;
      std::string page(4096U, '\0');
      f.seekg(page_offset);
      f.read(page.data(), static_cast<std::streamsize>(page.size()));
      const std::size_t pos = page.find("ALPHA");
      ASSERT_NE(pos, std::string::npos);
      page[pos + 4U] = 'B';
      f.seekp(page_offset);
      f.write(page.data(), static_cast<std::streamsize>(page.size()));
      f.flush();
    }
    {
      auto session = Must(WriteSession::Open(db.path().string()));
      EXPECT_EQ(QueryRows(session, "PRAGMA quick_check"), (std::vector<std::string>{"ok"}));
      const auto ic = QueryRows(session, "PRAGMA integrity_check");
      ASSERT_FALSE(ic.empty());
      EXPECT_NE(ic[0], "ok");
      EXPECT_NE(ic[0].find("idx_tag"), std::string::npos);
    }
  }
}

TEST(CorePragmasTest, ReverseUnorderedSelectsMatchesSqlite) {
  auto session = Must(WriteSession::Open(":memory:"));

  // 1. Default state, column metadata, boolean parsing, and transaction-persistence semantics.
  EXPECT_FALSE(session.reverse_unordered_selects());
  {
    auto prepared = Must(session.Prepare(Utf8View{"PRAGMA reverse_unordered_selects"}));
    ASSERT_TRUE(prepared.statement.has_value());
    ASSERT_EQ(prepared.statement->result_columns().size(), 1U);
    EXPECT_EQ(prepared.statement->result_columns()[0].name, "reverse_unordered_selects");
    EXPECT_EQ(Must(prepared.statement->Step()), WriteStep::Row);
    EXPECT_EQ(prepared.statement->row()[0].integer_value(), 0);
    EXPECT_EQ(Must(prepared.statement->Step()), WriteStep::Done);
    ASSERT_TRUE(prepared.statement->Finalize().has_value());
  }
  for (const auto& [arg, expected] : std::vector<std::pair<std::string_view, std::string>>{
           {"ON", "1"},
           {"OFF", "0"},
           {"true", "1"},
           {"false", "0"},
           {"yes", "1"},
           {"no", "0"},
           {"1", "1"},
           {"0", "0"},
           {"2", "1"},
           {"garbage", "0"},
       }) {
    const std::string sql = "PRAGMA reverse_unordered_selects = " + std::string{arg};
    EXPECT_TRUE(QueryRows(session, sql).empty()) << sql;
    EXPECT_EQ(QueryRows(session, "PRAGMA reverse_unordered_selects"),
              (std::vector<std::string>{expected}))
        << sql;
    EXPECT_EQ(session.reverse_unordered_selects(), expected == "1");
  }

  // 2. Schema setup covering rowid tables, secondary indexes, WITHOUT ROWID, LIKE blobs, joins.
  Exec(session, "CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b TEXT)");
  Exec(session, "CREATE INDEX idx_a ON t(a)");
  Exec(session, "CREATE INDEX idx_b ON t(b)");
  Exec(session,
       "INSERT INTO t VALUES (1, 10, 'abc'), (2, 10, 'abd'), (3, 20, 'abe'), (4, 30, 'xyz')");
  Exec(session, "CREATE TABLE t2(id INTEGER PRIMARY KEY, x INT)");
  Exec(session, "INSERT INTO t2 VALUES (1, 10), (2, 10), (3, 20)");
  Exec(session, "CREATE TABLE wr(k1 INT, k2 INT, v TEXT, PRIMARY KEY(k1, k2)) WITHOUT ROWID");
  Exec(session, "CREATE INDEX idx_wr_v ON wr(v)");
  Exec(session, "INSERT INTO wr VALUES (1, 1, 'a'), (1, 2, 'b'), (2, 1, 'c'), (2, 2, 'd')");
  Exec(session, "CREATE TABLE ties(id INTEGER PRIMARY KEY, g TEXT)");
  Exec(session, "INSERT INTO ties VALUES (1, 'same'), (2, 'same'), (3, 'same')");
  Exec(session, "CREATE TABLE lb(id INTEGER PRIMARY KEY, b TEXT)");
  Exec(session, "CREATE INDEX idx_lb ON lb(b COLLATE NOCASE)");
  Exec(session, "INSERT INTO lb VALUES (1, 'ab1'), (2, 'ab2'), (3, X'616233')");

  // Baseline with PRAGMA OFF.
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t"), (std::vector<std::string>{"1", "2", "3", "4"}));
  EXPECT_EQ(QueryRows(session, "SELECT k1, k2 FROM wr"),
            (std::vector<std::string>{"1|1", "1|2", "2|1", "2|2"}));

  // Toggling inside an explicit transaction takes effect immediately and survives ROLLBACK.
  Exec(session, "BEGIN");
  Exec(session, "PRAGMA reverse_unordered_selects = ON");
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t"), (std::vector<std::string>{"4", "3", "2", "1"}));
  Exec(session, "ROLLBACK");
  EXPECT_TRUE(session.reverse_unordered_selects());
  EXPECT_EQ(QueryRows(session, "PRAGMA reverse_unordered_selects"),
            (std::vector<std::string>{"1"}));

  // 3. Unordered scans reverse across table, rowid range/IN, index eq/range/IN, WITHOUT ROWID,
  //    and sqlite_master.
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t"), (std::vector<std::string>{"4", "3", "2", "1"}));
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t LIMIT 2"), (std::vector<std::string>{"4", "3"}));
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t WHERE id >= 2"),
            (std::vector<std::string>{"4", "3", "2"}));
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t WHERE id IN (1, 3, 4)"),
            (std::vector<std::string>{"4", "3", "1"}));
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t INDEXED BY idx_a WHERE a = 10"),
            (std::vector<std::string>{"2", "1"}));
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t INDEXED BY idx_a WHERE a >= 10 AND a <= 20"),
            (std::vector<std::string>{"3", "2", "1"}));
  EXPECT_EQ(QueryRows(session, "SELECT id, b FROM t INDEXED BY idx_a WHERE a >= 10 AND a <= 20"),
            (std::vector<std::string>{"3|abe", "2|abd", "1|abc"}));
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t INDEXED BY idx_a WHERE a IN (10, 20)"),
            (std::vector<std::string>{"3", "2", "1"}));
  EXPECT_EQ(QueryRows(session, "SELECT k1, k2 FROM wr"),
            (std::vector<std::string>{"2|2", "2|1", "1|2", "1|1"}));
  EXPECT_EQ(QueryRows(session, "SELECT k1, k2 FROM wr WHERE k1 = 1"),
            (std::vector<std::string>{"1|2", "1|1"}));
  EXPECT_EQ(QueryRows(session, "SELECT k1, k2 FROM wr WHERE k1 >= 1"),
            (std::vector<std::string>{"2|2", "2|1", "1|2", "1|1"}));
  EXPECT_EQ(QueryRows(session, "SELECT v FROM wr INDEXED BY idx_wr_v"),
            (std::vector<std::string>{"d", "c", "b", "a"}));
  EXPECT_EQ(QueryRows(session, "SELECT name FROM sqlite_master WHERE type = 'table'"),
            (std::vector<std::string>{"lb", "ties", "wr", "t2", "t"}));

  // LIKE with blob fallback must remain semantically exact (no missing or spurious rows).
  {
    auto like_rows = QueryRows(session, "SELECT id FROM lb WHERE b LIKE 'ab%'");
    std::ranges::sort(like_rows);
    EXPECT_EQ(like_rows, (std::vector<std::string>{"1", "2", "3"}));
  }

  // 4. Explicit ORDER BY, MIN/MAX index shortcuts, GROUP BY, and DISTINCT are NOT flipped.
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t ORDER BY id"),
            (std::vector<std::string>{"1", "2", "3", "4"}));
  EXPECT_EQ(QueryRows(session, "SELECT id FROM t ORDER BY id DESC"),
            (std::vector<std::string>{"4", "3", "2", "1"}));
  EXPECT_EQ(QueryRows(session, "SELECT id, g FROM ties ORDER BY g"),
            (std::vector<std::string>{"1|same", "2|same", "3|same"}));
  EXPECT_EQ(QueryRows(session, "SELECT min(id), max(id) FROM t"),
            (std::vector<std::string>{"1|4"}));
  EXPECT_EQ(QueryRows(session, "SELECT min(a) FROM t"), (std::vector<std::string>{"10"}));
  EXPECT_EQ(QueryRows(session, "SELECT max(a) FROM t"), (std::vector<std::string>{"30"}));
  EXPECT_EQ(QueryRows(session, "SELECT a, group_concat(id, ',') FROM t GROUP BY a"),
            (std::vector<std::string>{"10|1,2", "20|3", "30|4"}));
  EXPECT_EQ(QueryRows(session, "SELECT g, group_concat(id, ',') FROM ties GROUP BY g"),
            (std::vector<std::string>{"same|1,2,3"}));
  EXPECT_EQ(QueryRows(session, "SELECT DISTINCT a FROM t"),
            (std::vector<std::string>{"10", "20", "30"}));

  // 5. Global aggregates (no GROUP BY) scan in reverse across table, rowid range, covering index,
  //    and non-covering index.
  EXPECT_EQ(QueryRows(session, "SELECT group_concat(id, ',') FROM t"),
            (std::vector<std::string>{"4,3,2,1"}));
  EXPECT_EQ(QueryRows(session, "SELECT group_concat(id, ',') FROM t WHERE id >= 2"),
            (std::vector<std::string>{"4,3,2"}));
  EXPECT_EQ(
      QueryRows(session, "SELECT group_concat(id, ',') FROM t INDEXED BY idx_a WHERE a >= 10"),
      (std::vector<std::string>{"4,3,2,1"}));
  EXPECT_EQ(QueryRows(session, "SELECT group_concat(b, ',') FROM t INDEXED BY idx_a WHERE a >= 10"),
            (std::vector<std::string>{"xyz,abe,abd,abc"}));

  // 6. Joins, subqueries, UNION ALL, WITH RECURSIVE, windows, virtual tables, and DML.
  EXPECT_EQ(QueryRows(session, "SELECT t.id, t2.id FROM t LEFT JOIN t2 ON t.a = t2.x"),
            (std::vector<std::string>{"4|NULL", "3|3", "2|2", "2|1", "1|2", "1|1"}));
  EXPECT_EQ(QueryRows(session, "SELECT t.id, t2.id FROM t JOIN t2 ON t.a = t2.x ORDER BY t.id"),
            (std::vector<std::string>{"1|1", "1|2", "2|1", "2|2", "3|3"}));
  EXPECT_EQ(QueryRows(session, "SELECT id FROM (SELECT id FROM t)"),
            (std::vector<std::string>{"4", "3", "2", "1"}));
  EXPECT_EQ(QueryRows(session, "SELECT id FROM (SELECT id FROM t ORDER BY id)"),
            (std::vector<std::string>{"1", "2", "3", "4"}));
  EXPECT_EQ(QueryRows(session, "SELECT id FROM (SELECT id FROM t LIMIT 10)"),
            (std::vector<std::string>{"4", "3", "2", "1"}));
  EXPECT_EQ(
      QueryRows(session, "SELECT id FROM t WHERE id <= 2 UNION ALL SELECT id FROM t WHERE id >= 3"),
      (std::vector<std::string>{"2", "1", "4", "3"}));
  EXPECT_EQ(QueryRows(session,
                      "WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM r WHERE x < 4) "
                      "SELECT x FROM r"),
            (std::vector<std::string>{"1", "2", "3", "4"}));
  EXPECT_EQ(QueryRows(session, "SELECT id, row_number() OVER () FROM t"),
            (std::vector<std::string>{"4|1", "3|2", "2|3", "1|4"}));
  EXPECT_EQ(QueryRows(session, "SELECT id, row_number() OVER (ORDER BY id) FROM t"),
            (std::vector<std::string>{"1|1", "2|2", "3|3", "4|4"}));
  EXPECT_EQ(QueryRows(session, "SELECT value FROM json_each('[10,20,30]')"),
            (std::vector<std::string>{"10", "20", "30"}));

  // INSERT ... SELECT reverses unordered SELECT, while UPDATE/DELETE target scans stay forward.
  Exec(session, "CREATE TABLE dst(seq INTEGER PRIMARY KEY AUTOINCREMENT, v INT)");
  Exec(session, "INSERT INTO dst(v) SELECT id FROM t");
  EXPECT_EQ(QueryRows(session, "SELECT seq, v FROM dst ORDER BY seq"),
            (std::vector<std::string>{"1|4", "2|3", "3|2", "4|1"}));
  EXPECT_EQ(QueryRows(session, "UPDATE t SET a = a + 1 RETURNING id"),
            (std::vector<std::string>{"1", "2", "3", "4"}));
  EXPECT_EQ(QueryRows(session, "DELETE FROM t WHERE id <= 2 RETURNING id"),
            (std::vector<std::string>{"1", "2"}));

  // 7. Re-executing an existing prepared statement & PreparedReadCache both respect toggles.
  Exec(session, "PRAGMA reverse_unordered_selects = OFF");
  auto prepared = Must(session.Prepare(Utf8View{"SELECT k1, k2 FROM wr"}));
  ASSERT_TRUE(prepared.statement.has_value());
  const auto run_prepared = [](WriteStatement& stmt) {
    std::vector<std::string> out;
    while (Must(stmt.Step()) == WriteStep::Row) {
      out.push_back(std::to_string(*stmt.row()[0].integer_value()) + "|" +
                    std::to_string(*stmt.row()[1].integer_value()));
    }
    EXPECT_TRUE(stmt.Reset().has_value());
    return out;
  };
  EXPECT_EQ(run_prepared(*prepared.statement),
            (std::vector<std::string>{"1|1", "1|2", "2|1", "2|2"}));
  Exec(session, "PRAGMA reverse_unordered_selects = ON");
  EXPECT_EQ(run_prepared(*prepared.statement),
            (std::vector<std::string>{"2|2", "2|1", "1|2", "1|1"}));
  session.SetReverseUnorderedSelects(false);
  EXPECT_EQ(run_prepared(*prepared.statement),
            (std::vector<std::string>{"1|1", "1|2", "2|1", "2|2"}));
  ASSERT_TRUE(prepared.statement->Finalize().has_value());

  // Freshly prepared query after toggling hits the right PreparedReadCache key.
  EXPECT_EQ(QueryRows(session, "SELECT k1, k2 FROM wr"),
            (std::vector<std::string>{"1|1", "1|2", "2|1", "2|2"}));
  session.SetReverseUnorderedSelects(true);
  EXPECT_EQ(QueryRows(session, "SELECT k1, k2 FROM wr"),
            (std::vector<std::string>{"2|2", "2|1", "1|2", "1|1"}));

  // 8. P0-2 regressions: triggered INSERT...SELECT, trigger-body INSERT...SELECT, RETURNING,
  //    WITHOUT ROWID INSERT...SELECT, and triggered UPDATE/DELETE target scan order.
  Exec(session, "CREATE TABLE src_t(id INTEGER PRIMARY KEY)");
  Exec(session, "INSERT INTO src_t VALUES (1), (2), (3), (4)");
  Exec(session, "CREATE TABLE dst_trig(seq INTEGER PRIMARY KEY AUTOINCREMENT, v INT)");
  Exec(session, "CREATE TABLE trig_log(seq INTEGER PRIMARY KEY AUTOINCREMENT, v INT)");
  Exec(session,
       "CREATE TRIGGER tr_dst AFTER INSERT ON dst_trig WHEN NEW.seq = 1 BEGIN "
       "  INSERT INTO trig_log(v) SELECT id FROM src_t; "
       "END");
  Exec(session, "INSERT INTO dst_trig(v) SELECT id FROM src_t");
  EXPECT_EQ(QueryRows(session, "SELECT seq, v FROM dst_trig ORDER BY seq"),
            (std::vector<std::string>{"1|4", "2|3", "3|2", "4|1"}));
  EXPECT_EQ(QueryRows(session, "SELECT seq, v FROM trig_log ORDER BY seq"),
            (std::vector<std::string>{"1|4", "2|3", "3|2", "4|1"}));

  Exec(session, "CREATE TABLE dst_ret(seq INTEGER PRIMARY KEY AUTOINCREMENT, v INT)");
  EXPECT_EQ(QueryRows(session, "INSERT INTO dst_ret(v) SELECT id FROM src_t RETURNING v"),
            (std::vector<std::string>{"4", "3", "2", "1"}));

  Exec(session, "CREATE TABLE dst_wr(seq INT PRIMARY KEY, v INT) WITHOUT ROWID");
  Exec(session, "INSERT INTO dst_wr(seq, v) SELECT row_number() OVER (), id FROM src_t");
  EXPECT_EQ(QueryRows(session, "SELECT seq, v FROM dst_wr ORDER BY seq"),
            (std::vector<std::string>{"1|4", "2|3", "3|2", "4|1"}));

  // Triggered UPDATE/DELETE target row scan stays forward even with reverse_unordered_selects=ON.
  EXPECT_EQ(QueryRows(session, "UPDATE dst_trig SET v = v + 10 RETURNING seq, v"),
            (std::vector<std::string>{"1|14", "2|13", "3|12", "4|11"}));
  EXPECT_EQ(QueryRows(session, "DELETE FROM dst_trig WHERE seq <= 2 RETURNING seq"),
            (std::vector<std::string>{"1", "2"}));

  // 9. P0-3 regression: prepared CREATE TABLE ... AS SELECT recompiles after PRAGMA toggle.
  Exec(session, "PRAGMA reverse_unordered_selects = OFF");
  auto ctas_prep = Must(session.Prepare(Utf8View{"CREATE TABLE ctas_t AS SELECT id FROM src_t"}));
  ASSERT_TRUE(ctas_prep.statement.has_value());
  Exec(session, "PRAGMA reverse_unordered_selects = ON");
  EXPECT_EQ(Must(ctas_prep.statement->Step()), WriteStep::Done);
  ASSERT_TRUE(ctas_prep.statement->Finalize().has_value());
  EXPECT_EQ(QueryRows(session, "SELECT rowid, id FROM ctas_t ORDER BY rowid"),
            (std::vector<std::string>{"1|4", "2|3", "3|2", "4|1"}));

  // 10. P1-6 regressions: global aggregates over IN(...) and reversed AUTOMATIC COVERING INDEX
  //     with covering columns and NULLs.
  EXPECT_EQ(QueryRows(session, "SELECT group_concat(id, ',') FROM src_t WHERE id IN (1, 3, 4)"),
            (std::vector<std::string>{"4,3,1"}));
  Exec(session, "CREATE TABLE idx_in(id INTEGER PRIMARY KEY, a INT)");
  Exec(session, "CREATE INDEX idx_in_a ON idx_in(a)");
  Exec(session, "INSERT INTO idx_in VALUES (1, 10), (2, 10), (3, 20), (4, 30)");
  EXPECT_EQ(QueryRows(session,
                      "SELECT group_concat(id, ',') FROM idx_in INDEXED BY idx_in_a "
                      "WHERE a IN (10, 20)"),
            (std::vector<std::string>{"3,2,1"}));

  Exec(session, "CREATE TABLE auto_l(id INTEGER PRIMARY KEY, k INT)");
  Exec(session, "CREATE TABLE auto_r(id INTEGER PRIMARY KEY, k INT, label TEXT)");
  Exec(session, "INSERT INTO auto_l VALUES (1, 10), (2, 20)");
  Exec(session,
       "INSERT INTO auto_r VALUES (1, 10, NULL), (2, 10, 'a'), (3, 10, 'b'), (4, 20, 'c')");
  EXPECT_EQ(QueryRows(session,
                      "SELECT auto_l.id, auto_r.id, auto_r.label "
                      "FROM auto_l JOIN auto_r ON auto_l.k = auto_r.k"),
            (std::vector<std::string>{"2|4|c", "1|3|b", "1|2|a", "1|1|NULL"}));
}

}  // namespace
}  // namespace modern_sqlite
