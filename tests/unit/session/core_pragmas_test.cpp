#include <gtest/gtest.h>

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
    if (step == WriteStep::kDone) {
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
    if (*step == WriteStep::kDone) {
      break;
    }
  }
  return prepared->statement->Finalize();
}

std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::kNull:
      return "NULL";
    case SqlValueType::kInteger: {
      const auto v = value.integer_value();
      return v.has_value() ? std::to_string(*v) : "?";
    }
    case SqlValueType::kReal: {
      const auto v = value.real_value();
      return v.has_value() ? std::to_string(*v) : "?";
    }
    case SqlValueType::kText: {
      const auto v = value.text_value();
      return v.has_value() ? std::string{v->bytes()} : "?";
    }
    case SqlValueType::kBlob: {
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
    if (step == WriteStep::kDone) {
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
    EXPECT_EQ(locked.error().code(), ErrorCode::kLocked);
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

}  // namespace
}  // namespace modern_sqlite
