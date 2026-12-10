#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"

namespace {

class ScopedTempFile final {
 public:
  explicit ScopedTempFile(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const auto id = counter.fetch_add(1U, std::memory_order_relaxed);
    path_ = std::filesystem::temp_directory_path() /
            ("modern_sqlite_c_api_eco_" + std::string{tag} + "_" + std::to_string(id) + ".db");
    Cleanup();
  }
  ~ScopedTempFile() { Cleanup(); }
  ScopedTempFile(const ScopedTempFile&) = delete;
  ScopedTempFile& operator=(const ScopedTempFile&) = delete;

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

[[nodiscard]] std::int64_t QueryInt64(sqlite3* db, const char* sql) {
  sqlite3_stmt* stmt = nullptr;
  EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr), SQLITE_OK);
  if (stmt == nullptr) {
    return -1;
  }
  const int rc = sqlite3_step(stmt);
  EXPECT_EQ(rc, SQLITE_ROW);
  const std::int64_t val = rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : -1;
  EXPECT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
  return val;
}

[[nodiscard]] std::string QueryText(sqlite3* db, const char* sql) {
  sqlite3_stmt* stmt = nullptr;
  EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr), SQLITE_OK);
  if (stmt == nullptr) {
    return {};
  }
  const int rc = sqlite3_step(stmt);
  EXPECT_EQ(rc, SQLITE_ROW);
  std::string out;
  if (rc == SQLITE_ROW) {
    const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    if (txt != nullptr) {
      out.assign(txt, static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0)));
    }
  }
  EXPECT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
  return out;
}

struct WindowSumState {
  std::int64_t sum = 0;
  std::int64_t count = 0;
};

void WinSumStep(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  auto* st = static_cast<WindowSumState*>(
      sqlite3_aggregate_context(ctx, static_cast<int>(sizeof(WindowSumState))));
  if (st == nullptr || argc != 1) {
    return;
  }
  if (sqlite3_value_type(argv[0]) != SQLITE_NULL) {
    st->sum += sqlite3_value_int64(argv[0]);
    ++st->count;
  }
}

void WinSumInverse(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  auto* st = static_cast<WindowSumState*>(
      sqlite3_aggregate_context(ctx, static_cast<int>(sizeof(WindowSumState))));
  if (st == nullptr || argc != 1) {
    return;
  }
  if (sqlite3_value_type(argv[0]) != SQLITE_NULL) {
    st->sum -= sqlite3_value_int64(argv[0]);
    --st->count;
  }
}

void WinSumValue(sqlite3_context* ctx) {
  const auto* st = static_cast<const WindowSumState*>(sqlite3_aggregate_context(ctx, 0));
  if (st == nullptr || st->count == 0) {
    sqlite3_result_null(ctx);
  } else {
    sqlite3_result_int64(ctx, st->sum);
  }
}

void WinSumFinal(sqlite3_context* ctx) {
  auto* final_calls = static_cast<int*>(sqlite3_user_data(ctx));
  if (final_calls != nullptr) {
    ++(*final_calls);
  }
  WinSumValue(ctx);
}

TEST(Sqlite3CApiEcosystemTest, OnlineBackupIncrementalRestartAndErrorPaths) {
  sqlite3* src = nullptr;
  sqlite3* dst = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &src), SQLITE_OK);
  ASSERT_EQ(sqlite3_open(":memory:", &dst), SQLITE_OK);

  ASSERT_EQ(sqlite3_exec(src,
                         "CREATE TABLE items(id INTEGER PRIMARY KEY, val TEXT);"
                         "INSERT INTO items(val) VALUES ('a'), ('b'), ('c');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  // Self-backup on identical schema is rejected.
  EXPECT_EQ(sqlite3_backup_init(src, "main", src, "main"), nullptr);
  EXPECT_EQ(sqlite3_errcode(src), SQLITE_ERROR);

  // Unknown schema name is rejected with "unknown database".
  EXPECT_EQ(sqlite3_backup_init(dst, "main", src, "missing_db"), nullptr);
  EXPECT_NE(std::string_view{sqlite3_errmsg(dst)}.find("unknown database"), std::string_view::npos);

  // Incremental page-by-page backup with mid-backup source mutation triggering restart.
  sqlite3_backup* bck = sqlite3_backup_init(dst, "main", src, "main");
  ASSERT_NE(bck, nullptr);

  int rc = sqlite3_backup_step(bck, 1);
  ASSERT_EQ(rc, SQLITE_OK);
  EXPECT_GT(sqlite3_backup_pagecount(bck), 1);
  EXPECT_EQ(sqlite3_backup_remaining(bck), sqlite3_backup_pagecount(bck) - 1);

  // Mutate source mid-backup; next step must restart and pick up the new row.
  ASSERT_EQ(sqlite3_exec(src, "INSERT INTO items(val) VALUES ('d');", nullptr, nullptr, nullptr),
            SQLITE_OK);
  int steps = 1;
  while (rc == SQLITE_OK) {
    rc = sqlite3_backup_step(bck, 1);
    ++steps;
  }
  EXPECT_EQ(rc, SQLITE_DONE);
  EXPECT_GE(steps, 3);
  EXPECT_EQ(sqlite3_backup_remaining(bck), 0);
  ASSERT_EQ(sqlite3_backup_finish(bck), SQLITE_OK);

  EXPECT_EQ(QueryInt64(dst, "SELECT count(*) FROM items;"), 4);
  EXPECT_EQ(QueryText(dst, "SELECT val FROM items WHERE id = 4;"), "d");
  EXPECT_EQ(QueryText(dst, "PRAGMA integrity_check;"), "ok");

  // Destination with an open transaction rejects backup step.
  ASSERT_EQ(
      sqlite3_exec(dst, "BEGIN; INSERT INTO items(val) VALUES ('x');", nullptr, nullptr, nullptr),
      SQLITE_OK);
  sqlite3_backup* bck_tx = sqlite3_backup_init(dst, "main", src, "main");
  ASSERT_NE(bck_tx, nullptr);
  EXPECT_EQ(sqlite3_backup_step(bck_tx, -1), SQLITE_ERROR);
  EXPECT_EQ(sqlite3_backup_finish(bck_tx), SQLITE_ERROR);
  ASSERT_EQ(sqlite3_exec(dst, "ROLLBACK;", nullptr, nullptr, nullptr), SQLITE_OK);

  ASSERT_EQ(sqlite3_close(dst), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(src), SQLITE_OK);
}

TEST(Sqlite3CApiEcosystemTest, IncrementalBlobIoReadWriteReopenAndExpiration) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE blobs(id INTEGER PRIMARY KEY, b BLOB, t TEXT, idx_b BLOB);"
                         "CREATE INDEX idx_blobs ON blobs(idx_b);"
                         "INSERT INTO blobs(id, b, t, idx_b) VALUES "
                         "  (1, X'00010203040506070809', 'hello world', X'AABB'),"
                         "  (2, zeroblob(8), 'abcdefgh', X'CCDD');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  // Indexed column cannot be opened for writing, but can be opened read-only.
  sqlite3_blob* idx_blob = nullptr;
  EXPECT_EQ(sqlite3_blob_open(db, "main", "blobs", "idx_b", 1, 1, &idx_blob), SQLITE_ERROR);
  EXPECT_EQ(idx_blob, nullptr);
  ASSERT_EQ(sqlite3_blob_open(db, "main", "blobs", "idx_b", 1, 0, &idx_blob), SQLITE_OK);
  EXPECT_EQ(sqlite3_blob_bytes(idx_blob), 2);
  std::array<unsigned char, 2> idx_bytes{};
  ASSERT_EQ(sqlite3_blob_read(idx_blob, idx_bytes.data(), 2, 0), SQLITE_OK);
  EXPECT_EQ(idx_bytes[0], 0xAAU);
  EXPECT_EQ(idx_bytes[1], 0xBBU);
  EXPECT_EQ(sqlite3_blob_write(idx_blob, idx_bytes.data(), 2, 0), SQLITE_READONLY);
  ASSERT_EQ(sqlite3_blob_close(idx_blob), SQLITE_OK);

  // Writable blob open, slice read/write, bounds checks, and reopen on row 2.
  sqlite3_blob* bh = nullptr;
  ASSERT_EQ(sqlite3_blob_open(db, "main", "blobs", "b", 1, 1, &bh), SQLITE_OK);
  ASSERT_EQ(sqlite3_blob_bytes(bh), 10);
  std::array<unsigned char, 4> patch = {0xDE, 0xAD, 0xBE, 0xEF};
  ASSERT_EQ(sqlite3_blob_write(bh, patch.data(), 4, 3), SQLITE_OK);
  EXPECT_EQ(sqlite3_blob_write(bh, patch.data(), 4, 8), SQLITE_ERROR);
  EXPECT_EQ(sqlite3_blob_read(bh, patch.data(), 4, 8), SQLITE_ERROR);

  std::array<unsigned char, 10> readback{};
  ASSERT_EQ(sqlite3_blob_read(bh, readback.data(), 10, 0), SQLITE_OK);
  EXPECT_EQ(readback[2], 0x02U);
  EXPECT_EQ(readback[3], 0xDEU);
  EXPECT_EQ(readback[6], 0xEFU);
  EXPECT_EQ(readback[7], 0x07U);

  // Verify persistence via SQL query.
  EXPECT_EQ(QueryText(db, "SELECT hex(b) FROM blobs WHERE id = 1;"), "000102DEADBEEF070809");

  // Reopen on row 2 and write into zeroblob.
  ASSERT_EQ(sqlite3_blob_reopen(bh, 2), SQLITE_OK);
  ASSERT_EQ(sqlite3_blob_bytes(bh), 8);
  ASSERT_EQ(sqlite3_blob_write(bh, "1234", 4, 2), SQLITE_OK);
  EXPECT_EQ(QueryText(db, "SELECT hex(b) FROM blobs WHERE id = 2;"), "0000313233340000");

  // Deleting row 2 expires the handle (SQLITE_ABORT).
  ASSERT_EQ(sqlite3_exec(db, "DELETE FROM blobs WHERE id = 2;", nullptr, nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_blob_read(bh, readback.data(), 2, 0), SQLITE_ABORT);
  ASSERT_EQ(sqlite3_blob_close(bh), SQLITE_OK);

  // Incremental write on TEXT column preserves TEXT storage class.
  sqlite3_blob* th = nullptr;
  ASSERT_EQ(sqlite3_blob_open(db, "main", "blobs", "t", 1, 1, &th), SQLITE_OK);
  ASSERT_EQ(sqlite3_blob_write(th, "WORLD", 5, 6), SQLITE_OK);
  ASSERT_EQ(sqlite3_blob_close(th), SQLITE_OK);
  EXPECT_EQ(QueryText(db, "SELECT t FROM blobs WHERE id = 1;"), "hello WORLD");
  EXPECT_EQ(QueryText(db, "SELECT typeof(t) FROM blobs WHERE id = 1;"), "text");

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiEcosystemTest, SerializeAndDeserializeRoundTripAndCorruptDeferredError) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);

  // Empty database serializes to a valid 1-page SQLite image.
  sqlite3_int64 empty_size = 0;
  unsigned char* empty_img = sqlite3_serialize(db, "main", &empty_size, 0);
  ASSERT_NE(empty_img, nullptr);
  EXPECT_EQ(empty_size, 4096);
  EXPECT_EQ(std::memcmp(empty_img, "SQLite format 3\0", 16), 0);
  sqlite3_free(empty_img);

  // NOCOPY returns NULL on non-contiguous backing store.
  sqlite3_int64 nocopy_sz = 99;
  EXPECT_EQ(sqlite3_serialize(db, "main", &nocopy_sz, SQLITE_SERIALIZE_NOCOPY), nullptr);
  EXPECT_EQ(nocopy_sz, 0);

  // Populate, serialize, drop table, deserialize, and verify restoration.
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE notes(id INTEGER PRIMARY KEY, body TEXT);"
                         "INSERT INTO notes(body) VALUES ('alpha'), ('beta');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  sqlite3_int64 sz = 0;
  unsigned char* img = sqlite3_serialize(db, "main", &sz, 0);
  ASSERT_NE(img, nullptr);
  EXPECT_GE(sz, 8192);

  ASSERT_EQ(sqlite3_exec(db, "DROP TABLE notes;", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_NE(sqlite3_exec(db, "SELECT count(*) FROM notes;", nullptr, nullptr, nullptr), SQLITE_OK);

  ASSERT_EQ(sqlite3_deserialize(db, "main", img, sz, sz,
                                SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_RESIZEABLE),
            SQLITE_OK);
  EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM notes;"), 2);
  EXPECT_EQ(QueryText(db, "SELECT body FROM notes WHERE id = 2;"), "beta");

  // Readonly deserialization blocks writes.
  sqlite3_int64 ro_sz = 0;
  unsigned char* ro_img = sqlite3_serialize(db, "main", &ro_sz, 0);
  ASSERT_NE(ro_img, nullptr);
  ASSERT_EQ(sqlite3_deserialize(db, "main", ro_img, ro_sz, ro_sz,
                                SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_READONLY),
            SQLITE_OK);
  EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM notes;"), 2);
  EXPECT_EQ(sqlite3_exec(db, "INSERT INTO notes(body) VALUES ('fail');", nullptr, nullptr, nullptr),
            SQLITE_READONLY);

  // Corrupt image succeeds in deserialize() and reports SQLITE_NOTADB on next query.
  auto* corrupt = static_cast<unsigned char*>(sqlite3_malloc64(4));
  ASSERT_NE(corrupt, nullptr);
  corrupt[0] = 0;
  corrupt[1] = 1;
  corrupt[2] = 2;
  corrupt[3] = 3;
  ASSERT_EQ(sqlite3_deserialize(db, "main", corrupt, 4, 4, SQLITE_DESERIALIZE_FREEONCLOSE),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_exec(db, "CREATE TABLE x(a);", nullptr, nullptr, nullptr), SQLITE_NOTADB);
  EXPECT_NE(std::string_view{sqlite3_errmsg(db)}.find("file is not a database"),
            std::string_view::npos);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiEcosystemTest, TraceV2ProgressAuthorizerAndTransactionHooks) {
  ScopedTempFile tmp{"hooks"};
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(tmp.path_str().c_str(), &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "PRAGMA journal_mode=WAL;"
                         "CREATE TABLE users(id INTEGER PRIMARY KEY, name TEXT, secret TEXT);"
                         "INSERT INTO users(name, secret) VALUES ('alice', 's1'), ('bob', 's2');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  // 1. sqlite3_trace_v2: STMT, ROW, PROFILE, CLOSE.
  struct TraceLog {
    int stmt_count = 0;
    int row_count = 0;
    int profile_count = 0;
    int close_count = 0;
  } trace_log;
  const auto trace_cb = [](unsigned type, void* ctx, void*, void* x) -> int {
    auto* log = static_cast<TraceLog*>(ctx);
    if (type == SQLITE_TRACE_STMT) {
      ++log->stmt_count;
    } else if (type == SQLITE_TRACE_ROW) {
      ++log->row_count;
    } else if (type == SQLITE_TRACE_PROFILE) {
      ++log->profile_count;
      EXPECT_GE(*static_cast<sqlite3_int64*>(x), 0);
    } else if (type == SQLITE_TRACE_CLOSE) {
      ++log->close_count;
    }
    return 0;
  };
  ASSERT_EQ(
      sqlite3_trace_v2(
          db, SQLITE_TRACE_STMT | SQLITE_TRACE_ROW | SQLITE_TRACE_PROFILE | SQLITE_TRACE_CLOSE,
          trace_cb, &trace_log),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "SELECT name FROM users ORDER BY id;", nullptr, nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(trace_log.stmt_count, 1);
  EXPECT_EQ(trace_log.row_count, 2);
  EXPECT_EQ(trace_log.profile_count, 1);

  // 2. sqlite3_progress_handler: fires and can interrupt execution.
  struct ProgressState {
    int calls = 0;
    int cancel_after = 0;
  } prog_state;
  const auto prog_cb = [](void* arg) -> int {
    auto* st = static_cast<ProgressState*>(arg);
    ++st->calls;
    return (st->cancel_after > 0 && st->calls >= st->cancel_after) ? 1 : 0;
  };
  sqlite3_progress_handler(db, 1, prog_cb, &prog_state);
  EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM users;"), 2);
  EXPECT_GT(prog_state.calls, 0);

  prog_state = ProgressState{.calls = 0, .cancel_after = 1};
  EXPECT_EQ(sqlite3_exec(db, "SELECT count(*) FROM users;", nullptr, nullptr, nullptr),
            SQLITE_INTERRUPT);
  sqlite3_progress_handler(db, 0, nullptr, nullptr);

  // 3. sqlite3_set_authorizer: IGNORE masks secret column to NULL, DENY blocks DELETE.
  const auto auth_cb = [](void*, int action, const char* arg1, const char* arg2, const char*,
                          const char*) -> int {
    if (action == SQLITE_DELETE) {
      return SQLITE_DENY;
    }
    if (action == SQLITE_READ && arg1 != nullptr && arg2 != nullptr &&
        std::string_view{arg1} == "users" && std::string_view{arg2} == "secret") {
      return SQLITE_IGNORE;
    }
    return SQLITE_OK;
  };
  ASSERT_EQ(sqlite3_set_authorizer(db, auth_cb, nullptr), SQLITE_OK);
  EXPECT_EQ(QueryText(db, "SELECT coalesce(secret, 'MASKED') FROM users WHERE id = 1;"), "MASKED");
  EXPECT_EQ(sqlite3_exec(db, "DELETE FROM users;", nullptr, nullptr, nullptr), SQLITE_AUTH);
  EXPECT_EQ(sqlite3_exec(db, "DELETE FROM users RETURNING id;", nullptr, nullptr, nullptr),
            SQLITE_AUTH);
  EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM users;"), 2);
  ASSERT_EQ(sqlite3_set_authorizer(db, nullptr, nullptr), SQLITE_OK);

  // 4. Commit hook veto triggers rollback hook; allowed commit triggers WAL hook.
  struct TxHookState {
    bool veto = false;
    int commit_calls = 0;
    int rollback_calls = 0;
    int wal_calls = 0;
  } tx_hooks;
  const auto commit_cb = [](void* arg) -> int {
    auto* st = static_cast<TxHookState*>(arg);
    ++st->commit_calls;
    return st->veto ? 1 : 0;
  };
  const auto rollback_cb = [](void* arg) {
    auto* st = static_cast<TxHookState*>(arg);
    ++st->rollback_calls;
  };
  const auto wal_cb = [](void* arg, sqlite3*, const char*, int) -> int {
    auto* st = static_cast<TxHookState*>(arg);
    ++st->wal_calls;
    return SQLITE_OK;
  };
  EXPECT_EQ(sqlite3_commit_hook(db, commit_cb, &tx_hooks), nullptr);
  EXPECT_EQ(sqlite3_rollback_hook(db, rollback_cb, &tx_hooks), nullptr);
  EXPECT_EQ(sqlite3_wal_hook(db, wal_cb, &tx_hooks), nullptr);

  tx_hooks.veto = true;
  EXPECT_EQ(sqlite3_exec(db, "INSERT INTO users(name, secret) VALUES ('vetoed', 'x');", nullptr,
                         nullptr, nullptr),
            SQLITE_CONSTRAINT);
  EXPECT_EQ(tx_hooks.commit_calls, 1);
  EXPECT_EQ(tx_hooks.rollback_calls, 1);
  EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM users;"), 2);

  tx_hooks.veto = false;
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO users(name, secret) VALUES ('charlie', 's3');", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(tx_hooks.commit_calls, 2);
  EXPECT_GE(tx_hooks.wal_calls, 1);
  EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM users;"), 3);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  EXPECT_EQ(trace_log.close_count, 1);
}

TEST(Sqlite3CApiEcosystemTest, LimitsDbConfigWindowFunctionExtensionsAndSleep) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);

  // Limits query & enforcement.
  EXPECT_EQ(sqlite3_limit(db, -1, -1), -1);
  EXPECT_EQ(sqlite3_limit(db, 999, -1), -1);
  const int prev_sql_lim = sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 12);
  EXPECT_GT(prev_sql_lim, 12);
  EXPECT_EQ(sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, -1), 12);
  EXPECT_EQ(sqlite3_exec(db, "SELECT 123456789012345;", nullptr, nullptr, nullptr), SQLITE_TOOBIG);
  (void)sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, prev_sql_lim);

  const int prev_fn_lim = sqlite3_limit(db, SQLITE_LIMIT_FUNCTION_ARG, 1);
  EXPECT_EQ(sqlite3_exec(db, "SELECT max(1, 2);", nullptr, nullptr, nullptr), SQLITE_ERROR);
  (void)sqlite3_limit(db, SQLITE_LIMIT_FUNCTION_ARG, prev_fn_lim);

  const int prev_var_lim = sqlite3_limit(db, SQLITE_LIMIT_VARIABLE_NUMBER, 1);
  sqlite3_stmt* too_many_vars = nullptr;
  EXPECT_EQ(sqlite3_prepare_v2(db, "SELECT ?1, ?2;", -1, &too_many_vars, nullptr), SQLITE_ERROR);
  EXPECT_EQ(too_many_vars, nullptr);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE tlim(a INT, b INT);", nullptr, nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_prepare_v2(db, "INSERT INTO tlim VALUES (?1, ?2) RETURNING a;", -1,
                               &too_many_vars, nullptr),
            SQLITE_ERROR);
  EXPECT_EQ(too_many_vars, nullptr);
  (void)sqlite3_limit(db, SQLITE_LIMIT_VARIABLE_NUMBER, prev_var_lim);

  // Expanded sqlite3_db_config options.
  int out_val = -1;
  ASSERT_EQ(sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, &out_val), SQLITE_OK);
  EXPECT_EQ(out_val, 1);
  ASSERT_EQ(sqlite3_db_config(db, SQLITE_DBCONFIG_DQS_DDL, 0, &out_val), SQLITE_OK);
  EXPECT_EQ(out_val, 0);
  ASSERT_EQ(sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, &out_val), SQLITE_OK);
  EXPECT_EQ(out_val, 0);

  // Load extension gating.
  char* ext_err = nullptr;
  EXPECT_EQ(sqlite3_load_extension(db, "nonexistent.so", nullptr, &ext_err), SQLITE_ERROR);
  ASSERT_NE(ext_err, nullptr);
  EXPECT_NE(std::string_view{ext_err}.find("not authorized"), std::string_view::npos);
  sqlite3_free(ext_err);
  ext_err = nullptr;

  ASSERT_EQ(sqlite3_enable_load_extension(db, 1), SQLITE_OK);
  EXPECT_EQ(sqlite3_load_extension(db, "nonexistent.so", nullptr, &ext_err), SQLITE_ERROR);
  ASSERT_NE(ext_err, nullptr);
  sqlite3_free(ext_err);

  // Custom sliding-window function with xStep / xValue / xInverse / xFinal.
  int final_calls = 0;
  ASSERT_EQ(sqlite3_create_window_function(db, "win_sum", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC,
                                           &final_calls, WinSumStep, WinSumFinal, WinSumValue,
                                           WinSumInverse, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE t(x TEXT, y INT);"
                         "INSERT INTO t VALUES ('a', 4), ('b', 5), ('c', 3), ('d', 8), ('e', 1);",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  sqlite3_stmt* ws = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(
                db,
                "SELECT x, win_sum(y) OVER (ORDER BY x ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING) "
                "FROM t ORDER BY x;",
                -1, &ws, nullptr),
            SQLITE_OK);
  const std::array<std::int64_t, 5> expected = {9, 12, 16, 12, 9};
  for (std::size_t i = 0U; i < expected.size(); ++i) {
    ASSERT_EQ(sqlite3_step(ws), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int64(ws, 1), expected[i]);
  }
  EXPECT_EQ(sqlite3_step(ws), SQLITE_DONE);
  ASSERT_EQ(sqlite3_finalize(ws), SQLITE_OK);
  EXPECT_EQ(final_calls, 1);

  // sqlite3_sleep handles non-positive and short positive durations cleanly.
  EXPECT_EQ(sqlite3_sleep(0), 0);
  EXPECT_EQ(sqlite3_sleep(-5), 0);
  EXPECT_GE(sqlite3_sleep(1), 1);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiEcosystemTest, UpdateHookBlobBackupDeserializeLifetimesAndAbisafety) {
  // 1. sqlite3_update_hook fires for INSERT, UPDATE (incl. rowid change), DELETE, and triggers.
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
                           "CREATE TABLE items(id INTEGER PRIMARY KEY, val TEXT);"
                           "CREATE TABLE log(msg TEXT);"
                           "CREATE TRIGGER tr_ins AFTER INSERT ON items BEGIN "
                           "  INSERT INTO log VALUES (NEW.val); "
                           "END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    struct HookEvent {
      int op = 0;
      std::string db_name{};
      std::string table_name{};
      sqlite3_int64 rowid = 0;
    };
    std::vector<HookEvent> events;
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    const auto hook_cb = [](void* ud, int op, const char* zDb, const char* zTbl,
                            sqlite3_int64 rid) {
      auto* vec = static_cast<std::vector<HookEvent>*>(ud);
      vec->push_back(HookEvent{
          .op = op,
          .db_name = zDb != nullptr ? zDb : "",
          .table_name = zTbl != nullptr ? zTbl : "",
          .rowid = rid,
      });
    };
    EXPECT_EQ(sqlite3_update_hook(db, hook_cb, &events), nullptr);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO items VALUES (1, 'a');", nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "UPDATE items SET id = 5, val = 'b' WHERE id = 1;", nullptr, nullptr,
                           nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "DELETE FROM items WHERE id = 5;", nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_GE(events.size(), 4U);
    EXPECT_EQ(events[0].op, SQLITE_INSERT);
    EXPECT_EQ(events[0].db_name, "main");
    EXPECT_EQ(events[0].table_name, "items");
    EXPECT_EQ(events[0].rowid, 1);
    EXPECT_EQ(events[1].op, SQLITE_INSERT);
    EXPECT_EQ(events[1].table_name, "log");
    EXPECT_EQ(events[2].op, SQLITE_UPDATE);
    EXPECT_EQ(events[2].table_name, "items");
    EXPECT_EQ(events[2].rowid, 5);
    EXPECT_EQ(events[3].op, SQLITE_DELETE);
    EXPECT_EQ(events[3].table_name, "items");
    EXPECT_EQ(events[3].rowid, 5);
    EXPECT_EQ(sqlite3_update_hook(db, nullptr, nullptr), &events);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // 2. Open sqlite3_blob* and sqlite3_backup* block sqlite3_close() with SQLITE_BUSY and defer
  //    zombie destruction under sqlite3_close_v2() until closed/finished (no UAF).
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
                           "CREATE TABLE b(id INTEGER PRIMARY KEY, d BLOB);"
                           "INSERT INTO b VALUES (1, X'01020304');",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_blob* blob = nullptr;
    ASSERT_EQ(sqlite3_blob_open(db, "main", "b", "d", 1, 1, &blob), SQLITE_OK);
    EXPECT_EQ(sqlite3_close(db), SQLITE_BUSY);
    ASSERT_EQ(sqlite3_close_v2(db), SQLITE_OK);
    ASSERT_EQ(sqlite3_blob_close(blob), SQLITE_OK);

    sqlite3* src = nullptr;
    sqlite3* dst = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &src), SQLITE_OK);
    ASSERT_EQ(sqlite3_open(":memory:", &dst), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(src, "CREATE TABLE s(x INT); INSERT INTO s VALUES (42);", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);
    sqlite3_backup* bk = sqlite3_backup_init(dst, "main", src, "main");
    ASSERT_NE(bk, nullptr);
    // nPage == 0 initializes geometry without copying pages or finishing.
    EXPECT_EQ(sqlite3_backup_step(bk, 0), SQLITE_OK);
    EXPECT_GT(sqlite3_backup_pagecount(bk), 0);
    EXPECT_EQ(sqlite3_backup_remaining(bk), sqlite3_backup_pagecount(bk));
    EXPECT_EQ(sqlite3_close(dst), SQLITE_BUSY);
    EXPECT_EQ(sqlite3_close(src), SQLITE_BUSY);
    ASSERT_EQ(sqlite3_close_v2(dst), SQLITE_OK);
    ASSERT_EQ(sqlite3_close_v2(src), SQLITE_OK);
    ASSERT_EQ(sqlite3_backup_finish(bk), SQLITE_OK);
  }

  // 3. Stale sqlite3_blob* invalidation after DDL / VACUUM / fast-path DELETE + concurrent write.
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
                           "CREATE TABLE b(id INTEGER PRIMARY KEY, d BLOB);"
                           "INSERT INTO b VALUES (1, X'001122334455'), (2, X'AABBCCDD');",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_blob* h1 = nullptr;
    sqlite3_blob* h2 = nullptr;
    ASSERT_EQ(sqlite3_blob_open(db, "main", "b", "d", 1, 1, &h1), SQLITE_OK);
    ASSERT_EQ(sqlite3_blob_open(db, "main", "b", "d", 1, 1, &h2), SQLITE_OK);
    const std::array<unsigned char, 2> w1 = {0xAA, 0xBB};
    const std::array<unsigned char, 2> w2 = {0xCC, 0xDD};
    ASSERT_EQ(sqlite3_blob_write(h1, w1.data(), 2, 0), SQLITE_OK);
    ASSERT_EQ(sqlite3_blob_write(h2, w2.data(), 2, 4), SQLITE_OK);
    std::array<unsigned char, 6> verify{};
    ASSERT_EQ(sqlite3_blob_read(h1, verify.data(), 6, 0), SQLITE_OK);
    EXPECT_EQ(verify, (std::array<unsigned char, 6>{0xAA, 0xBB, 0x22, 0x33, 0xCC, 0xDD}));

    // Fast-path DELETE invalidates read & zero-length write.
    ASSERT_EQ(sqlite3_exec(db, "DELETE FROM b WHERE id = 1;", nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_blob_read(h1, verify.data(), 6, 0), SQLITE_ABORT);
    EXPECT_EQ(sqlite3_blob_write(h2, w2.data(), 0, 0), SQLITE_ABORT);
    ASSERT_EQ(sqlite3_blob_close(h1), SQLITE_OK);
    ASSERT_EQ(sqlite3_blob_close(h2), SQLITE_OK);

    // DROP TABLE immediately invalidates open blob handle (bytes() == 0, reopen/read -> ABORT).
    sqlite3_blob* h3 = nullptr;
    ASSERT_EQ(sqlite3_blob_open(db, "main", "b", "d", 2, 1, &h3), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "DROP TABLE b;", nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_blob_bytes(h3), 0);
    EXPECT_EQ(sqlite3_blob_reopen(h3, 2), SQLITE_ABORT);
    ASSERT_EQ(sqlite3_blob_close(h3), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // 4. Empty source backup clears non-empty on-disk destination; deserialize FREEONCLOSE,
  //    non-RESIZEABLE SQLITE_FULL cap, and corrupt serialize -> SQLITE_NOTADB.
  {
    const ScopedTempFile dst_file{"empty-bk-dst"};
    sqlite3* src = nullptr;
    sqlite3* dst = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &src), SQLITE_OK);
    ASSERT_EQ(sqlite3_open(dst_file.path_str().c_str(), &dst), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(dst, "CREATE TABLE old_t(x INT); INSERT INTO old_t VALUES (1);", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);
    sqlite3_backup* bk = sqlite3_backup_init(dst, "main", src, "main");
    ASSERT_NE(bk, nullptr);
    EXPECT_EQ(sqlite3_backup_step(bk, -1), SQLITE_DONE);
    ASSERT_EQ(sqlite3_backup_finish(bk), SQLITE_OK);
    EXPECT_EQ(QueryInt64(dst, "SELECT count(*) FROM sqlite_master;"), 0);
    ASSERT_EQ(sqlite3_close(dst), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(src), SQLITE_OK);

    // Deserialize FREEONCLOSE retains memory until close; non-RESIZEABLE caps growth at szBuf.
    sqlite3* ddb = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &ddb), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(ddb, "CREATE TABLE t(a TEXT);", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_int64 ser_sz = 0;
    unsigned char* raw = sqlite3_serialize(ddb, "main", &ser_sz, 0);
    ASSERT_NE(raw, nullptr);
    ASSERT_GT(ser_sz, 0);
    const sqlite3_int64 mem_before_deser = sqlite3_memory_used();
    // Passing nullptr db must return SQLITE_MISUSE without freeing raw.
    EXPECT_EQ(
        sqlite3_deserialize(nullptr, "main", raw, ser_sz, ser_sz, SQLITE_DESERIALIZE_FREEONCLOSE),
        SQLITE_MISUSE);
    ASSERT_EQ(sqlite3_deserialize(ddb, "main", raw, ser_sz, ser_sz, SQLITE_DESERIALIZE_FREEONCLOSE),
              SQLITE_OK);
    EXPECT_GE(sqlite3_memory_used(), mem_before_deser);
    // Growing beyond szBuf (without RESIZEABLE) must fail with SQLITE_FULL.
    EXPECT_EQ(sqlite3_exec(ddb, "INSERT INTO t VALUES (hex(zeroblob(32768)));", nullptr, nullptr,
                           nullptr),
              SQLITE_FULL);
    ASSERT_EQ(sqlite3_close(ddb), SQLITE_OK);

    // Corrupt deserialized DB causes sqlite3_serialize to fail with SQLITE_NOTADB.
    sqlite3* cdb = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &cdb), SQLITE_OK);
    auto* bad = static_cast<unsigned char*>(sqlite3_malloc(16));
    ASSERT_NE(bad, nullptr);
    std::memset(bad, 0xFF, 16);
    ASSERT_EQ(sqlite3_deserialize(cdb, "main", bad, 16, 16, SQLITE_DESERIALIZE_FREEONCLOSE),
              SQLITE_OK);
    sqlite3_int64 bad_sz = 99;
    EXPECT_EQ(sqlite3_serialize(cdb, "main", &bad_sz, 0), nullptr);
    EXPECT_EQ(sqlite3_errcode(cdb), SQLITE_NOTADB);
    ASSERT_EQ(sqlite3_close(cdb), SQLITE_OK);
  }

  // 5. Empty BLOB ValueAsText (no UB), stable sqlite3_db_filename across schemas, null pStmt bind.
  {
    const ScopedTempFile aux1{"aux1"};
    const ScopedTempFile aux2{"aux2"};
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    const std::string attach_sql = "ATTACH DATABASE '" + aux1.path_str() +
                                   "' AS aux1; ATTACH DATABASE '" + aux2.path_str() + "' AS aux2;";
    ASSERT_EQ(sqlite3_exec(db, attach_sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    const char* const p1 = sqlite3_db_filename(db, "aux1");
    const char* const p2 = sqlite3_db_filename(db, "aux2");
    ASSERT_NE(p1, nullptr);
    ASSERT_NE(p2, nullptr);
    EXPECT_EQ(std::string_view{p1}, aux1.path_str());
    EXPECT_EQ(std::string_view{p2}, aux2.path_str());

    EXPECT_EQ(sqlite3_db_filename(db, ""), nullptr);
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT X'';", -1, &st, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    const unsigned char* empty_blob_txt = sqlite3_column_text(st, 0);
    ASSERT_NE(empty_blob_txt, nullptr);
    EXPECT_EQ(std::string_view{reinterpret_cast<const char*>(empty_blob_txt)}, "");
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    EXPECT_EQ(sqlite3_bind_text(nullptr, 1, "abc", 3, SQLITE_TRANSIENT), SQLITE_MISUSE);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }
}

TEST(Sqlite3CApiEcosystemTest, UpdateHookExtraDbsReplaceFkBlobRollbackAndExternalBackupRestart) {
  struct HookEvent {
    int op = 0;
    std::string db_name{};
    std::string table_name{};
    sqlite3_int64 rowid = 0;
  };
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  const auto hook_cb = [](void* ud, int op, const char* zDb, const char* zTbl, sqlite3_int64 rid) {
    auto* vec = static_cast<std::vector<HookEvent>*>(ud);
    vec->push_back(HookEvent{
        .op = op,
        .db_name = zDb != nullptr ? zDb : "",
        .table_name = zTbl != nullptr ? zTbl : "",
        .rowid = rid,
    });
  };

  // 1. update_hook fires on TEMP and ATTACHed tables, suppresses conflict DELETE on OR REPLACE,
  //    and fires on FK cascade rows during DROP TABLE.
  {
    const ScopedTempFile aux_file{"hook-aux"};
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    const std::string setup =
        "PRAGMA foreign_keys = ON;"
        "CREATE TEMP TABLE tt(x INT);"
        "ATTACH DATABASE '" +
        aux_file.path_str() +
        "' AS aux;"
        "CREATE TABLE aux.at(y INT);"
        "CREATE TABLE rep(id INTEGER PRIMARY KEY, u INT UNIQUE, v TEXT);"
        "CREATE TABLE parent(id INTEGER PRIMARY KEY);"
        "CREATE TABLE child(id INTEGER PRIMARY KEY, pid INT REFERENCES "
        "parent(id) ON DELETE CASCADE);"
        "INSERT INTO rep VALUES (1, 10, 'old');"
        "INSERT INTO parent VALUES (1);"
        "INSERT INTO child VALUES (100, 1);";
    ASSERT_EQ(sqlite3_exec(db, setup.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);

    std::vector<HookEvent> events;
    EXPECT_EQ(sqlite3_update_hook(db, hook_cb, &events), nullptr);

    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO tt VALUES (7);", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO aux.at VALUES (8);", nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "INSERT OR REPLACE INTO rep VALUES (2, 10, 'new');", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "DROP TABLE parent;", nullptr, nullptr, nullptr), SQLITE_OK);

    ASSERT_GE(events.size(), 5U);
    EXPECT_EQ(events[0].op, SQLITE_INSERT);
    EXPECT_EQ(events[0].db_name, "temp");
    EXPECT_EQ(events[0].table_name, "tt");
    EXPECT_EQ(events[1].op, SQLITE_INSERT);
    EXPECT_EQ(events[1].db_name, "aux");
    EXPECT_EQ(events[1].table_name, "at");
    EXPECT_EQ(events[2].op, SQLITE_INSERT);
    EXPECT_EQ(events[2].db_name, "main");
    EXPECT_EQ(events[2].table_name, "rep");
    EXPECT_EQ(events[2].rowid, 2);
    // Ensure no SQLITE_DELETE fired for the replaced row (rowid 1) in rep.
    bool saw_rep_delete = false;
    bool saw_child_cascade_delete = false;
    for (const HookEvent& ev : events) {
      if (ev.table_name == "rep" && ev.op == SQLITE_DELETE) {
        saw_rep_delete = true;
      }
      if (ev.table_name == "child" && ev.op == SQLITE_DELETE && ev.rowid == 100) {
        saw_child_cascade_delete = true;
      }
    }
    EXPECT_FALSE(saw_rep_delete);
    EXPECT_TRUE(saw_child_cascade_delete);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // 2. Blob ROLLBACK TO expiration and external-connection live read visibility.
  {
    const ScopedTempFile blob_file{"blob-ext"};
    sqlite3* db1 = nullptr;
    sqlite3* db2 = nullptr;
    ASSERT_EQ(sqlite3_open(blob_file.path_str().c_str(), &db1), SQLITE_OK);
    ASSERT_EQ(sqlite3_open(blob_file.path_str().c_str(), &db2), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db1,
                           "CREATE TABLE b(id INTEGER PRIMARY KEY, d BLOB);"
                           "INSERT INTO b VALUES (1, X'01020304'), (2, X'11223344');",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    // External connection write is immediately visible on db1's open blob handle.
    sqlite3_blob* h1 = nullptr;
    ASSERT_EQ(sqlite3_blob_open(db1, "main", "b", "d", 1, 0, &h1), SQLITE_OK);
    sqlite3_blob* h2 = nullptr;
    ASSERT_EQ(sqlite3_blob_open(db2, "main", "b", "d", 1, 1, &h2), SQLITE_OK);
    const std::array<unsigned char, 2> ext_patch = {0xEE, 0xFF};
    ASSERT_EQ(sqlite3_blob_write(h2, ext_patch.data(), 2, 1), SQLITE_OK);
    ASSERT_EQ(sqlite3_blob_close(h2), SQLITE_OK);
    std::array<unsigned char, 4> buf{};
    ASSERT_EQ(sqlite3_blob_read(h1, buf.data(), 4, 0), SQLITE_OK);
    EXPECT_EQ(buf, (std::array<unsigned char, 4>{0x01, 0xEE, 0xFF, 0x04}));

    // External DELETE invalidates db1's open blob handle.
    ASSERT_EQ(sqlite3_exec(db2, "DELETE FROM b WHERE id = 1;", nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_blob_read(h1, buf.data(), 4, 0), SQLITE_ABORT);
    ASSERT_EQ(sqlite3_blob_close(h1), SQLITE_OK);

    // ROLLBACK TO expires open blob handles and never serves rolled-back bytes.
    ASSERT_EQ(sqlite3_exec(db1, "BEGIN; SAVEPOINT sp;", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_blob* hsp = nullptr;
    ASSERT_EQ(sqlite3_blob_open(db1, "main", "b", "d", 2, 1, &hsp), SQLITE_OK);
    ASSERT_EQ(sqlite3_blob_write(hsp, ext_patch.data(), 2, 0), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db1, "ROLLBACK TO sp;", nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_blob_read(hsp, buf.data(), 4, 0), SQLITE_ABORT);
    EXPECT_EQ(sqlite3_blob_reopen(hsp, 2), SQLITE_ABORT);
    ASSERT_EQ(sqlite3_blob_close(hsp), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db1, "ROLLBACK;", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db2), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db1), SQLITE_OK);
  }

  // 3. Incremental backup restarts cleanly when an external connection mutates source mid-backup.
  {
    const ScopedTempFile src_file{"bk-ext-src"};
    const ScopedTempFile dst_file{"bk-ext-dst"};
    sqlite3* src1 = nullptr;
    sqlite3* src2 = nullptr;
    sqlite3* dst = nullptr;
    ASSERT_EQ(sqlite3_open(src_file.path_str().c_str(), &src1), SQLITE_OK);
    ASSERT_EQ(sqlite3_open(src_file.path_str().c_str(), &src2), SQLITE_OK);
    ASSERT_EQ(sqlite3_open(dst_file.path_str().c_str(), &dst), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(src1,
                           "CREATE TABLE big(id INTEGER PRIMARY KEY, pad TEXT);"
                           "INSERT INTO big VALUES (1, hex(zeroblob(3000))), "
                           "(2, hex(zeroblob(3000))), (3, hex(zeroblob(3000)));",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    sqlite3_backup* bk = sqlite3_backup_init(dst, "main", src1, "main");
    ASSERT_NE(bk, nullptr);
    ASSERT_EQ(sqlite3_backup_step(bk, 1), SQLITE_OK);
    ASSERT_GT(sqlite3_backup_remaining(bk), 0);

    // Mutate source via an external connection before the remaining pages are copied.
    ASSERT_EQ(sqlite3_exec(src2,
                           "INSERT INTO big VALUES (4, hex(zeroblob(3000)));"
                           "UPDATE big SET pad = 'updated' WHERE id = 1;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    int rc = SQLITE_OK;
    int steps = 0;
    while ((rc = sqlite3_backup_step(bk, 1)) == SQLITE_OK && steps < 64) {
      ++steps;
    }
    EXPECT_EQ(rc, SQLITE_DONE);
    ASSERT_EQ(sqlite3_backup_finish(bk), SQLITE_OK);
    EXPECT_EQ(QueryText(dst, "PRAGMA integrity_check;"), "ok");
    EXPECT_EQ(QueryInt64(dst, "SELECT count(*) FROM big;"), 4);
    EXPECT_EQ(QueryText(dst, "SELECT pad FROM big WHERE id = 1;"), "updated");
    ASSERT_EQ(sqlite3_close(dst), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(src2), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(src1), SQLITE_OK);
  }

  // 4. Pre-prepared statement fails with SQLITE_NOTADB after corrupt sqlite3_deserialize.
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT 1;", -1, &st, nullptr), SQLITE_OK);
    auto* bad = static_cast<unsigned char*>(sqlite3_malloc(16));
    ASSERT_NE(bad, nullptr);
    std::memset(bad, 0xFF, 16);
    ASSERT_EQ(sqlite3_deserialize(db, "main", bad, 16, 16, SQLITE_DESERIALIZE_FREEONCLOSE),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_step(st), SQLITE_NOTADB);
    EXPECT_EQ(sqlite3_finalize(st), SQLITE_NOTADB);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }
}

TEST(CApiEcosystemTest, SingleConnectionInterleavedStatementsAndReentrantUdfWrites) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE t(id INTEGER PRIMARY KEY, a TEXT, b TEXT);"
                         "INSERT INTO t VALUES (1, 'one', 'tail1'), (2, 'two', 'tail2'),"
                         "(3, 'three', 'tail3');"
                         "CREATE TABLE audit(id INTEGER PRIMARY KEY, v INT UNIQUE);",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  // 1. Re-entrant UDF mutates the SAME table mid-row (before ReadField reads column `b`),
  //    verifying zero UAF on RuntimeCursor::row_bytes when SaveCursors releases PageFrame pins.
  struct UdfCtx {
    sqlite3* db = nullptr;
    int calls = 0;
  } udf_ctx{db, 0};

  auto mutate_on_read = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    auto* state = static_cast<UdfCtx*>(sqlite3_user_data(ctx));
    ++state->calls;
    const sqlite3_int64 id = argc > 0 ? sqlite3_value_int64(argv[0]) : 0;
    const std::string sql =
        "INSERT INTO t VALUES (" + std::to_string(100 + id) + ", 'gen', hex(zeroblob(2000)));";
    const int rc = sqlite3_exec(state->db, sql.c_str(), nullptr, nullptr, nullptr);
    sqlite3_result_int(ctx, rc == SQLITE_OK ? static_cast<int>(id * 10) : -rc);
  };
  ASSERT_EQ(sqlite3_create_function_v2(db, "mutate_on_read", 1, SQLITE_UTF8, &udf_ctx,
                                       mutate_on_read, nullptr, nullptr, nullptr),
            SQLITE_OK);

  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(
                  db, "SELECT id, mutate_on_read(id), a, b FROM t WHERE id <= 3 ORDER BY id;", -1,
                  &st, nullptr),
              SQLITE_OK);
    std::vector<std::string> seen;
    while (true) {
      const int rc = sqlite3_step(st);
      if (rc == SQLITE_DONE) {
        break;
      }
      ASSERT_EQ(rc, SQLITE_ROW);
      const sqlite3_int64 id = sqlite3_column_int64(st, 0);
      const sqlite3_int64 tag = sqlite3_column_int64(st, 1);
      const char* a = reinterpret_cast<const char*>(sqlite3_column_text(st, 2));
      const char* b = reinterpret_cast<const char*>(sqlite3_column_text(st, 3));
      ASSERT_NE(a, nullptr);
      ASSERT_NE(b, nullptr);
      seen.push_back(std::to_string(id) + ":" + std::to_string(tag) + ":" + a + ":" + b);
    }
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
    EXPECT_EQ(udf_ctx.calls, 3);
    EXPECT_EQ(seen,
              (std::vector<std::string>{"1:10:one:tail1", "2:20:two:tail2", "3:30:three:tail3"}));
    EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM t;"), 6);
  }

  // 2. Re-entrant failing multi-row INSERT inside an outer INSERT UDF rolls back only nested work,
  //    while outer failing INSERT rolls back both outer and committed nested writes.
  auto nested_audit_insert = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    auto* conn = static_cast<sqlite3*>(sqlite3_user_data(ctx));
    const sqlite3_int64 v = argc > 0 ? sqlite3_value_int64(argv[0]) : 0;
    const std::string ok_sql = "INSERT INTO audit(v) VALUES (" + std::to_string(v) + ");";
    const int rc1 = sqlite3_exec(conn, ok_sql.c_str(), nullptr, nullptr, nullptr);
    const std::string fail_sql = "INSERT INTO audit(v) VALUES (" + std::to_string(v + 1000) +
                                 "), (" + std::to_string(v) + ");";
    const int rc2 = sqlite3_exec(conn, fail_sql.c_str(), nullptr, nullptr, nullptr);
    sqlite3_result_int(ctx, (rc1 == SQLITE_OK && rc2 == SQLITE_CONSTRAINT) ? 1 : 0);
  };
  ASSERT_EQ(sqlite3_create_function_v2(db, "nested_audit", 1, SQLITE_UTF8, db, nested_audit_insert,
                                       nullptr, nullptr, nullptr),
            SQLITE_OK);

  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE dst(id INTEGER PRIMARY KEY, ok INT, uq INT UNIQUE);",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO dst VALUES (1, nested_audit(7), 1);", nullptr, nullptr,
                         nullptr),
            SQLITE_OK);
  EXPECT_EQ(QueryInt64(db, "SELECT ok FROM dst WHERE id = 1;"), 1);
  EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM audit;"), 1);
  EXPECT_EQ(QueryInt64(db, "SELECT v FROM audit;"), 7);

  // Outer multi-row INSERT fails on row 2 -> rolls back both row 1 and nested audit(9).
  EXPECT_EQ(sqlite3_exec(db, "INSERT INTO dst VALUES (2, nested_audit(9), 2), (3, 1, 1);", nullptr,
                         nullptr, nullptr),
            SQLITE_CONSTRAINT);
  EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM dst;"), 1);
  EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM audit;"), 1);

  // 3. sqlite3_exec callback running interleaved SQL on the same connection.
  auto exec_cb = [](void* data, int argc, char** argv, char**) -> int {
    auto* conn = static_cast<sqlite3*>(data);
    if (argc > 0 && argv[0] != nullptr) {
      const std::string sql = "INSERT INTO audit(v) VALUES (" + std::string{argv[0]} + "00);";
      return sqlite3_exec(conn, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK ? 0 : 1;
    }
    return 0;
  };
  ASSERT_EQ(sqlite3_exec(db, "SELECT id FROM t WHERE id <= 3 ORDER BY id;", exec_cb, db, nullptr),
            SQLITE_OK);
  EXPECT_EQ(QueryInt64(db, "SELECT count(*) FROM audit;"), 4);

  // 4. UPDATE with retained mutation cursor + nested failing multi-row INSERT savepoint rollback.
  ASSERT_EQ(sqlite3_exec(db, "UPDATE dst SET ok = nested_audit(88) WHERE id = 1;", nullptr, nullptr,
                         nullptr),
            SQLITE_OK);
  EXPECT_EQ(QueryInt64(db, "SELECT ok FROM dst WHERE id = 1;"), 1);

  // 5. Covering and non-covering index range scans where upper-bound UDF deletes the first
  //    matched index row (must match live SQLite 3.54.1 without Corruption or skipping rows).
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE rng(id INTEGER PRIMARY KEY, k INT, v TEXT);"
                         "CREATE INDEX idx_rng_k ON rng(k);"
                         "INSERT INTO rng VALUES (1,10,'a'), (2,20,'b'), (3,30,'c'), (4,40,'d');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  struct DelCtx {
    sqlite3* db = nullptr;
    bool fired = false;
  } del_ctx{db, false};
  auto del10 = [](sqlite3_context* ctx, int, sqlite3_value**) {
    auto* s = static_cast<DelCtx*>(sqlite3_user_data(ctx));
    if (!s->fired) {
      s->fired = true;
      (void)sqlite3_exec(s->db, "DELETE FROM rng WHERE k = 10;", nullptr, nullptr, nullptr);
    }
    sqlite3_result_int(ctx, 30);
  };
  ASSERT_EQ(sqlite3_create_function_v2(db, "del10", 0, SQLITE_UTF8, &del_ctx, del10, nullptr,
                                       nullptr, nullptr),
            SQLITE_OK);
  auto run_range = [&](const char* sql) {
    sqlite3_stmt* st = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &st, nullptr), SQLITE_OK);
    std::vector<std::string> out;
    while (st != nullptr) {
      const int rc = sqlite3_step(st);
      if (rc == SQLITE_DONE) {
        break;
      }
      EXPECT_EQ(rc, SQLITE_ROW);
      if (rc != SQLITE_ROW) {
        break;
      }
      const char* c0 = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
      const char* c1 = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
      out.push_back(std::string{c0 ? c0 : "NULL"} + ":" + std::string{c1 ? c1 : "NULL"});
    }
    EXPECT_EQ(sqlite3_finalize(st), SQLITE_OK);
    return out;
  };
  EXPECT_EQ(run_range("SELECT k, id FROM rng WHERE k >= 10 AND k <= del10();"),
            (std::vector<std::string>{"NULL:NULL", "20:2", "30:3"}));
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO rng VALUES (1,10,'a');", nullptr, nullptr, nullptr),
            SQLITE_OK);
  del_ctx.fired = false;
  EXPECT_EQ(run_range("SELECT k, v FROM rng WHERE k >= 10 AND k <= del10();"),
            (std::vector<std::string>{"NULL:NULL", "20:b", "30:c"}));

  EXPECT_EQ(QueryText(db, "PRAGMA integrity_check;"), "ok");

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(CApiEcosystemTest, CantOpenIsDirMissingCollationAndUtf16Adapters) {
  // 1. Opening a directory fails immediately with SQLITE_CANTOPEN / SQLITE_CANTOPEN_ISDIR (526),
  //    without the legacy 1.375s Win32 retry stall.
  {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                      ("modern-sqlite-isdir-test-" + std::to_string(stamp));
    std::filesystem::create_directories(dir);
    struct DirCleanup {
      std::filesystem::path p;
      ~DirCleanup() {
        std::error_code ec;
        std::filesystem::remove_all(p, ec);
      }
    } cleanup{dir};
    const std::string dir_str = dir.string();

    const auto t0 = std::chrono::steady_clock::now();
    {
      sqlite3* db = nullptr;
      const int rc = sqlite3_open_v2(dir_str.c_str(), &db,
                                     SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
      EXPECT_EQ(rc, SQLITE_CANTOPEN);
      ASSERT_NE(db, nullptr);
      EXPECT_EQ(sqlite3_errcode(db), SQLITE_CANTOPEN);
      EXPECT_EQ(sqlite3_extended_errcode(db), SQLITE_CANTOPEN_ISDIR);
      EXPECT_EQ(std::string_view{sqlite3_errmsg(db)}, "unable to open database file");
      EXPECT_EQ(std::string_view{sqlite3_errstr(SQLITE_CANTOPEN_ISDIR)},
                "unable to open database file");
      ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    }
    {
      sqlite3* db = nullptr;
      const int rc = sqlite3_open_v2(dir_str.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
      EXPECT_EQ(rc, SQLITE_CANTOPEN);
      ASSERT_NE(db, nullptr);
      EXPECT_EQ(sqlite3_errcode(db), SQLITE_CANTOPEN);
      EXPECT_EQ(sqlite3_extended_errcode(db), SQLITE_CANTOPEN_ISDIR);
      ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    }
    {
      sqlite3* db = nullptr;
      const int rc = sqlite3_open_v2(
          dir_str.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_EXRESCODE,
          nullptr);
      EXPECT_EQ(rc, SQLITE_CANTOPEN_ISDIR);
      ASSERT_NE(db, nullptr);
      EXPECT_EQ(sqlite3_errcode(db), SQLITE_CANTOPEN_ISDIR);
      EXPECT_EQ(sqlite3_extended_errcode(db), SQLITE_CANTOPEN_ISDIR);
      ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    }
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    EXPECT_LT(elapsed_ms, 1000) << "directory open should fail immediately without retry sleep";

    // Blocker 5: ATTACH DATABASE '<dir>' AS aux reports SQLITE_CANTOPEN / SQLITE_CANTOPEN_ISDIR.
    {
      sqlite3* db = nullptr;
      ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
      const std::string attach_dir = "ATTACH DATABASE '" + dir_str + "' AS aux;";
      EXPECT_EQ(sqlite3_exec(db, attach_dir.c_str(), nullptr, nullptr, nullptr), SQLITE_CANTOPEN);
      EXPECT_EQ(sqlite3_errcode(db), SQLITE_CANTOPEN);
      EXPECT_EQ(sqlite3_extended_errcode(db), SQLITE_CANTOPEN_ISDIR);
      ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    }
  }

  // 2. Missing collation error reports exact SQLite message without bind-layer diagnostic prefix.
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, "SELECT 'a' = 'b' COLLATE missing_coll;", -1, &st, nullptr),
              SQLITE_ERROR);
    EXPECT_EQ(st, nullptr);
    EXPECT_EQ(std::string_view{sqlite3_errmsg(db)}, "no such collation sequence: missing_coll");
    const auto* msg16 = static_cast<const char16_t*>(sqlite3_errmsg16(db));
    ASSERT_NE(msg16, nullptr);
    EXPECT_EQ(std::u16string_view{msg16}, u"no such collation sequence: missing_coll");
    EXPECT_EQ(sqlite3_prepare_v2(db, "SELECT 1 ORDER BY 1 COLLATE missing_coll;", -1, &st, nullptr),
              SQLITE_ERROR);
    EXPECT_EQ(std::string_view{sqlite3_errmsg(db)}, "no such collation sequence: missing_coll");
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // 3. Connection-local UTF-16 C API adapters: open16, prepare16_v2 (+ multi-stmt pzTail),
  //    bind_text16/text64, column_{name,decltype,text,bytes}16, value_text16{,le,be}/bytes16,
  //    result_text16{,le,be}/text64/error16, create_function16/window, create_collation16/v2.
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(u":memory:", &db), SQLITE_OK);
    ASSERT_NE(db, nullptr);

    // Multi-statement prepare16_v2 with emoji advances pzTail accurately.
    const std::u16string multi_sql =
        u"CREATE TABLE u16t(id INTEGER PRIMARY KEY, label TEXT); "
        u"INSERT INTO u16t VALUES (1, 'Hi\u4E2D\U0001F600');";
    const void* cursor = multi_sql.c_str();
    int stmt_count = 0;
    while (cursor != nullptr) {
      const auto* u16_cursor = static_cast<const char16_t*>(cursor);
      if (*u16_cursor == u'\0') {
        break;
      }
      sqlite3_stmt* st = nullptr;
      const void* tail = nullptr;
      ASSERT_EQ(sqlite3_prepare16_v2(db, cursor, -1, &st, &tail), SQLITE_OK);
      if (st != nullptr) {
        ++stmt_count;
        EXPECT_EQ(sqlite3_step(st), SQLITE_DONE);
        ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
      }
      if (tail == cursor) {
        break;
      }
      cursor = tail;
    }
    EXPECT_EQ(stmt_count, 2);

    // bind_text16 + bind_text64 (UTF-16LE / UTF-16BE / BOM / odd length / custom destructor).
    static int destructor_calls = 0;
    destructor_calls = 0;
    const auto custom_dtor = [](void*) { ++destructor_calls; };
    sqlite3_stmt* ins = nullptr;
    ASSERT_EQ(sqlite3_prepare16_v2(db, u"INSERT INTO u16t VALUES (?1, ?2);", -1, &ins, nullptr),
              SQLITE_OK);

    // Bind native UTF-16 with negative nByte.
    const std::u16string val2 = u"Beta\u4E2D\U0001F600";
    ASSERT_EQ(sqlite3_bind_int(ins, 1, 2), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text16(ins, 2, val2.c_str(), -1, custom_dtor), SQLITE_OK);
    EXPECT_EQ(destructor_calls, 1);
    EXPECT_EQ(sqlite3_step(ins), SQLITE_DONE);
    ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);

    // Bind explicit UTF-16BE with BOM + odd trailing byte via bind_text64.
    const std::array<unsigned char, 9> be_bom_odd = {0xFE, 0xFF, 0x00, 'G', 0x00,
                                                     'a',  0x00, 'm',  0x99};
    ASSERT_EQ(sqlite3_bind_int(ins, 1, 3), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text64(ins, 2, reinterpret_cast<const char*>(be_bom_odd.data()),
                                  be_bom_odd.size(), custom_dtor, SQLITE_UTF16BE),
              SQLITE_OK);
    EXPECT_EQ(destructor_calls, 2);
    EXPECT_EQ(sqlite3_step(ins), SQLITE_DONE);
    ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);

    // Invalid encoding returns SQLITE_MISUSE and still invokes destructor.
    EXPECT_EQ(sqlite3_bind_text64(ins, 2, "ab", 2, custom_dtor, 0x7F), SQLITE_MISUSE);
    EXPECT_EQ(destructor_calls, 3);
    ASSERT_EQ(sqlite3_finalize(ins), SQLITE_OK);

    // column_name16 / column_decltype16 / column_text16 / column_bytes16.
    sqlite3_stmt* sel = nullptr;
    ASSERT_EQ(sqlite3_prepare16_v2(db, u"SELECT id, label, NULL FROM u16t ORDER BY id;", -1, &sel,
                                   nullptr),
              SQLITE_OK);
    EXPECT_EQ(std::u16string_view{static_cast<const char16_t*>(sqlite3_column_name16(sel, 0))},
              u"id");
    EXPECT_EQ(std::u16string_view{static_cast<const char16_t*>(sqlite3_column_name16(sel, 1))},
              u"label");
    EXPECT_EQ(std::u16string_view{static_cast<const char16_t*>(sqlite3_column_decltype16(sel, 1))},
              u"TEXT");
    EXPECT_EQ(sqlite3_column_decltype16(sel, 2), nullptr);

    ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
    ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
    const auto* col16 = static_cast<const char16_t*>(sqlite3_column_text16(sel, 1));
    ASSERT_NE(col16, nullptr);
    EXPECT_EQ(sqlite3_column_bytes16(sel, 1), static_cast<int>(val2.size() * 2U));
    EXPECT_EQ((std::u16string_view{col16, val2.size()}), val2);
    EXPECT_EQ(sqlite3_column_text16(sel, 2), nullptr);
    EXPECT_EQ(sqlite3_column_bytes16(sel, 2), 0);

    ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
    const auto* col3 = static_cast<const char16_t*>(sqlite3_column_text16(sel, 1));
    ASSERT_NE(col3, nullptr);
    EXPECT_EQ(sqlite3_column_bytes16(sel, 1), 6);
    EXPECT_EQ((std::u16string_view{col3, 3U}), u"Gam");
    ASSERT_EQ(sqlite3_finalize(sel), SQLITE_OK);

    // UTF-16 scalar function (value_text16le/be + value_bytes16 + result_text16be +
    // result_error16).
    const auto echo_be = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
      if (argc != 1) {
        sqlite3_result_error16(ctx, u"bad arity", -1);
        return;
      }
      const int n16 = sqlite3_value_bytes16(argv[0]);
      const void* be_ptr = sqlite3_value_text16be(argv[0]);
      if (be_ptr == nullptr) {
        sqlite3_result_null(ctx);
        return;
      }
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      sqlite3_result_text16be(ctx, be_ptr, n16, SQLITE_TRANSIENT);
    };
    const auto fail16 = [](sqlite3_context* ctx, int, sqlite3_value**) {
      sqlite3_result_error16(ctx, u"boom16", -1);
    };
    ASSERT_EQ(sqlite3_create_function16(db, u"echo16", 1, SQLITE_UTF16BE | SQLITE_DETERMINISTIC,
                                        nullptr, echo_be, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_create_function16(db, u"fail16", 0, SQLITE_UTF16, nullptr, fail16, nullptr,
                                        nullptr),
              SQLITE_OK);
    EXPECT_EQ(QueryText(db, "SELECT echo16(label) FROM u16t WHERE id = 2;"),
              std::string{"Beta"} + "\xE4\xB8\xAD\xF0\x9F\x98\x80");
    EXPECT_EQ(sqlite3_exec(db, "SELECT fail16();", nullptr, nullptr, nullptr), SQLITE_ERROR);
    EXPECT_EQ(std::string_view{sqlite3_errmsg(db)}, "boom16");

    // UTF-16LE and UTF-16BE custom collations receive exact UTF-16 code units and byte lengths.
    struct CollStats {
      int calls = 0;
      bool saw_expected_be_bytes = false;
    } stats{};
    const auto reverse_u16be = [](void* ud, int n1, const void* p1, int n2, const void* p2) -> int {
      auto* s = static_cast<CollStats*>(ud);
      ++s->calls;
      const auto* b1 = static_cast<const unsigned char*>(p1);
      const auto* b2 = static_cast<const unsigned char*>(p2);
      // In UTF-16BE, ASCII 'a' is {0x00, 0x61} (first byte 0x00).
      if ((n1 == 2 && b1[0] == 0x00 && b1[1] == 'a') ||
          (n2 == 2 && b2[0] == 0x00 && b2[1] == 'a')) {
        s->saw_expected_be_bytes = true;
      }
      const int common = std::min(n1, n2);
      const int cmp = common > 0 ? std::memcmp(b1, b2, static_cast<std::size_t>(common)) : 0;
      if (cmp != 0) {
        return -cmp;  // Reverse order!
      }
      return n2 - n1;
    };
    ASSERT_EQ(sqlite3_create_collation16(db, u"REV16BE", SQLITE_UTF16BE, &stats, reverse_u16be),
              SQLITE_OK);
    ASSERT_EQ(
        sqlite3_exec(db, "CREATE TABLE c16(v TEXT); INSERT INTO c16 VALUES ('a'),('c'),('b');",
                     nullptr, nullptr, nullptr),
        SQLITE_OK);
    EXPECT_EQ(
        QueryText(
            db, "SELECT group_concat(v, ',') FROM (SELECT v FROM c16 ORDER BY v COLLATE REV16BE);"),
        "c,b,a");
    EXPECT_GT(stats.calls, 0);
    EXPECT_TRUE(stats.saw_expected_be_bytes);

    // Blocker 4: create_collation_v2 accepts only exact SQLite 3.54.1 encodings
    // {UTF8, UTF16LE, UTF16BE, UTF16, UTF16_ALIGNED} and rejects SQLITE_ANY & invalid bit combos.
    for (const int bad_enc :
         {0, SQLITE_ANY, SQLITE_UTF8 | SQLITE_UTF16_ALIGNED, SQLITE_UTF16LE | SQLITE_UTF16_ALIGNED,
          SQLITE_UTF16BE | SQLITE_UTF16_ALIGNED, SQLITE_UTF16 | SQLITE_UTF16_ALIGNED,
          SQLITE_UTF8 | 0x10}) {
      EXPECT_EQ(
          sqlite3_create_collation_v2(db, "BAD_COLL", bad_enc, &stats, reverse_u16be, nullptr),
          SQLITE_MISUSE)
          << "bad_enc=" << bad_enc;
    }
    EXPECT_EQ(sqlite3_create_collation_v2(db, "ALIGNED_COLL", SQLITE_UTF16_ALIGNED, &stats,
                                          reverse_u16be, nullptr),
              SQLITE_OK);

    // Blocker 1: ValueBytes16 on BLOB returns UTF-16 byte length after value_text16be/text16le.
    const auto blob_bytes16_after_be = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
      if (argc != 1) {
        sqlite3_result_int(ctx, -1);
        return;
      }
      const int before = sqlite3_value_bytes16(argv[0]);
      const void* be_ptr = sqlite3_value_text16be(argv[0]);
      const int after = sqlite3_value_bytes16(argv[0]);
      sqlite3_result_int(ctx, be_ptr != nullptr ? (before * 100 + after) : -2);
    };
    ASSERT_EQ(sqlite3_create_function_v2(db, "blob_b16", 1, SQLITE_UTF16BE, nullptr,
                                         blob_bytes16_after_be, nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(QueryInt64(db, "SELECT blob_b16(X'414243');"), 306);

    // Blocker 3: prepare16 edge cases (db==nullptr, ppStmt==nullptr, nByte==0/1, BOM multi-stmt)
    // and result_text16* with ctx==nullptr safely invoking custom destructor without dereferencing.
    EXPECT_EQ(sqlite3_prepare16_v2(nullptr, u"SELECT 1;", -1, nullptr, nullptr), SQLITE_MISUSE);
    EXPECT_EQ(sqlite3_prepare16_v2(db, u"SELECT 1;", -1, nullptr, nullptr), SQLITE_MISUSE);
    EXPECT_EQ(sqlite3_create_function16(nullptr, u"f", 0, SQLITE_UTF16, nullptr, nullptr, nullptr,
                                        nullptr),
              SQLITE_MISUSE);
    EXPECT_EQ(sqlite3_create_collation16(nullptr, u"c", SQLITE_UTF16, nullptr, nullptr),
              SQLITE_MISUSE);
    {
      sqlite3_stmt* empty_st = nullptr;
      EXPECT_EQ(sqlite3_prepare16_v2(db, u"SELECT 1;", 0, &empty_st, nullptr), SQLITE_OK);
      EXPECT_EQ(empty_st, nullptr);
      EXPECT_EQ(sqlite3_prepare16_v2(db, u"SELECT 1;", 1, &empty_st, nullptr), SQLITE_OK);
      EXPECT_EQ(empty_st, nullptr);

      // BOM-prefixed multi-statement UTF-16 SQL advances pzTail past BOM + first statement.
      const std::u16string bom_multi = std::u16string{char16_t{0xFEFF}} + u"SELECT 11;SELECT 22;";
      const void* tail1 = nullptr;
      sqlite3_stmt* s1 = nullptr;
      ASSERT_EQ(sqlite3_prepare16_v2(db, bom_multi.c_str(), -1, &s1, &tail1), SQLITE_OK);
      ASSERT_NE(s1, nullptr);
      ASSERT_NE(tail1, nullptr);
      ASSERT_EQ(sqlite3_step(s1), SQLITE_ROW);
      EXPECT_EQ(sqlite3_column_int(s1, 0), 11);
      ASSERT_EQ(sqlite3_finalize(s1), SQLITE_OK);
      sqlite3_stmt* s2 = nullptr;
      ASSERT_EQ(sqlite3_prepare16_v2(db, tail1, -1, &s2, nullptr), SQLITE_OK);
      ASSERT_NE(s2, nullptr);
      ASSERT_EQ(sqlite3_step(s2), SQLITE_ROW);
      EXPECT_EQ(sqlite3_column_int(s2, 0), 22);
      ASSERT_EQ(sqlite3_finalize(s2), SQLITE_OK);
    }
    destructor_calls = 0;
    sqlite3_result_text16(nullptr, reinterpret_cast<const void*>(std::uintptr_t{0x1000}), -1,
                          custom_dtor);
    EXPECT_EQ(destructor_calls, 1);

    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }
}

TEST(CApiEcosystemTest, WalShmRdonlyAndReverseUnorderedSelects) {
  // 1. C API sqlite3_open_v2(SQLITE_OPEN_READONLY) reads WAL database with uncheckpointed -wal
  //    and read-only 0-byte -shm (WAL_SHM_RDONLY heap fallback).
  {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                      ("modern-sqlite-capi-wal-shm-ro-" + std::to_string(stamp));
    ASSERT_TRUE(std::filesystem::create_directories(dir));
    struct Cleanup {
      std::filesystem::path p;
      ~Cleanup() {
        std::error_code ec;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(p, ec)) {
          std::filesystem::permissions(entry.path(), std::filesystem::perms::owner_all,
                                       std::filesystem::perm_options::add, ec);
        }
        std::filesystem::remove_all(p, ec);
      }
    } cleanup{dir};

    const std::filesystem::path src = dir / "src.db";
    const std::filesystem::path ro_db = dir / "ro.db";
    {
      sqlite3* w = nullptr;
      sqlite3* hold = nullptr;
      ASSERT_EQ(sqlite3_open(src.string().c_str(), &w), SQLITE_OK);
      ASSERT_EQ(sqlite3_exec(w,
                             "PRAGMA journal_mode=WAL;"
                             "PRAGMA wal_autocheckpoint=0;"
                             "CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT);"
                             "INSERT INTO items VALUES (1, 'alpha'), (2, 'beta');"
                             "PRAGMA wal_checkpoint(TRUNCATE);",
                             nullptr, nullptr, nullptr),
                SQLITE_OK);
      ASSERT_EQ(sqlite3_open(src.string().c_str(), &hold), SQLITE_OK);
      ASSERT_EQ(sqlite3_exec(hold, "BEGIN;", nullptr, nullptr, nullptr), SQLITE_OK);
      EXPECT_EQ(QueryInt64(hold, "SELECT count(*) FROM items;"), 2);
      ASSERT_EQ(
          sqlite3_exec(w, "INSERT INTO items VALUES (3, 'gamma');", nullptr, nullptr, nullptr),
          SQLITE_OK);
      std::filesystem::copy_file(src, ro_db);
      std::filesystem::copy_file(src.string() + "-wal", ro_db.string() + "-wal");
      {
        std::ofstream empty_shm(ro_db.string() + "-shm", std::ios::binary);
        ASSERT_TRUE(empty_shm.is_open());
      }
      ASSERT_EQ(sqlite3_close(hold), SQLITE_OK);
      ASSERT_EQ(sqlite3_close(w), SQLITE_OK);
    }

    std::filesystem::permissions(ro_db.string() + "-shm",
                                 std::filesystem::perms::owner_write |
                                     std::filesystem::perms::group_write |
                                     std::filesystem::perms::others_write,
                                 std::filesystem::perm_options::remove);

    sqlite3* ro = nullptr;
    ASSERT_EQ(sqlite3_open_v2(ro_db.string().c_str(), &ro, SQLITE_OPEN_READONLY, nullptr),
              SQLITE_OK);
    EXPECT_EQ(QueryText(ro, "PRAGMA journal_mode;"), "wal");
    EXPECT_EQ(QueryInt64(ro, "SELECT count(*) FROM items;"), 3);
    EXPECT_EQ(QueryText(ro, "SELECT name FROM items WHERE id = 3;"), "gamma");
    EXPECT_EQ(sqlite3_exec(ro, "INSERT INTO items VALUES (4, 'delta');", nullptr, nullptr, nullptr),
              SQLITE_READONLY);
    ASSERT_EQ(sqlite3_close(ro), SQLITE_OK);
  }

  // 2. C API PRAGMA reverse_unordered_selects: sqlite3_prepare_v2 auto-recompiles across toggle
  //    and fires SQLITE_PRAGMA authorizer callback with "reverse_unordered_selects".
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
                           "CREATE TABLE t(id INTEGER PRIMARY KEY);"
                           "INSERT INTO t VALUES (1), (2), (3);",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    std::vector<std::string> pragma_auth;
    auto auth_cb = [](void* ud, int code, const char* arg1, const char*, const char*,
                      const char*) -> int {
      if (code == SQLITE_PRAGMA && arg1 != nullptr) {
        static_cast<std::vector<std::string>*>(ud)->emplace_back(arg1);
      }
      return SQLITE_OK;
    };
    ASSERT_EQ(sqlite3_set_authorizer(db, auth_cb, &pragma_auth), SQLITE_OK);

    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT id FROM t;", -1, &stmt, nullptr), SQLITE_OK);
    const auto collect = [](sqlite3_stmt* s) {
      std::vector<std::int64_t> out;
      while (true) {
        const int rc = sqlite3_step(s);
        if (rc == SQLITE_DONE) {
          break;
        }
        EXPECT_EQ(rc, SQLITE_ROW);
        out.push_back(sqlite3_column_int64(s, 0));
      }
      EXPECT_EQ(sqlite3_reset(s), SQLITE_OK);
      return out;
    };

    EXPECT_EQ(collect(stmt), (std::vector<std::int64_t>{1, 2, 3}));
    ASSERT_EQ(sqlite3_exec(db, "PRAGMA reverse_unordered_selects = ON;", nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(collect(stmt), (std::vector<std::int64_t>{3, 2, 1}));
    ASSERT_EQ(sqlite3_exec(db, "PRAGMA reverse_unordered_selects = 0;", nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(collect(stmt), (std::vector<std::int64_t>{1, 2, 3}));
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);

    EXPECT_EQ(pragma_auth,
              (std::vector<std::string>{"reverse_unordered_selects", "reverse_unordered_selects"}));

    // Verify reversed join with automatic covering index (covering column + NULLs).
    ASSERT_EQ(sqlite3_exec(
                  db,
                  "PRAGMA reverse_unordered_selects = ON;"
                  "CREATE TABLE al(id INTEGER PRIMARY KEY, k INT);"
                  "CREATE TABLE ar(id INTEGER PRIMARY KEY, k INT, label TEXT);"
                  "INSERT INTO al VALUES (1, 10), (2, 20);"
                  "INSERT INTO ar VALUES (1, 10, NULL), (2, 10, 'a'), (3, 10, 'b'), (4, 20, 'c');",
                  nullptr, nullptr, nullptr),
              SQLITE_OK);
    {
      sqlite3_stmt* join_stmt = nullptr;
      ASSERT_EQ(sqlite3_prepare_v2(db,
                                   "SELECT al.id, ar.id, COALESCE(ar.label, 'NULL') "
                                   "FROM al JOIN ar ON al.k = ar.k;",
                                   -1, &join_stmt, nullptr),
                SQLITE_OK);
      std::vector<std::string> rows;
      while (true) {
        const int rc = sqlite3_step(join_stmt);
        if (rc == SQLITE_DONE) {
          break;
        }
        ASSERT_EQ(rc, SQLITE_ROW);
        const auto* lbl = reinterpret_cast<const char*>(sqlite3_column_text(join_stmt, 2));
        rows.push_back(std::to_string(sqlite3_column_int64(join_stmt, 0)) + "|" +
                       std::to_string(sqlite3_column_int64(join_stmt, 1)) + "|" +
                       std::string{lbl != nullptr ? lbl : ""});
      }
      ASSERT_EQ(sqlite3_finalize(join_stmt), SQLITE_OK);
      EXPECT_EQ(rows, (std::vector<std::string>{"2|4|c", "1|3|b", "1|2|a", "1|1|NULL"}));
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }
}

TEST(CApiEcosystemTest, LikeEscapeAndCpythonSqlAlchemyParity) {
  // 1. LIKE ... ESCAPE / NOT LIKE ... ESCAPE in queries, CHECK constraints, partial indexes,
  //    expression indexes, generated columns, and triggers (unlocks SQLAlchemy reflection).
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(
        sqlite3_exec(db,
                     "CREATE TABLE items("
                     "  id INTEGER PRIMARY KEY,"
                     "  name TEXT CHECK(name NOT LIKE 'bad~_%' ESCAPE '~'),"
                     "  is_sys INT GENERATED ALWAYS AS (name LIKE 'sqlite~_%' ESCAPE '~') VIRTUAL"
                     ");"
                     "CREATE INDEX idx_user_items ON items(name) "
                     "  WHERE name NOT LIKE 'sqlite~_%' ESCAPE '~';"
                     "CREATE INDEX idx_esc_expr ON items(name LIKE 'app~_%' ESCAPE '~');"
                     "INSERT INTO items(id, name) VALUES "
                     "  (1, 'sqlite_seq'), (2, 'sqliteXseq'), (3, 'app_one'), (4, 'appXtwo');",
                     nullptr, nullptr, nullptr),
        SQLITE_OK);

    EXPECT_EQ(QueryInt64(db, "SELECT 'sqlite_master' LIKE 'sqlite~_%' ESCAPE '~';"), 1);
    EXPECT_EQ(QueryInt64(db, "SELECT 'sqlite_master' NOT LIKE 'sqlite~_%' ESCAPE '~';"), 0);
    EXPECT_EQ(QueryInt64(db, "SELECT 'sqliteXmaster' LIKE 'sqlite~_%' ESCAPE '~';"), 0);
    EXPECT_EQ(QueryInt64(db, "SELECT 'a_b' LIKE 'a' || '~_b' ESCAPE '~';"), 1);
    EXPECT_EQ(QueryText(db,
                        "SELECT group_concat(name, ',') FROM ("
                        "SELECT name FROM items WHERE name NOT LIKE 'sqlite~_%' ESCAPE '~' "
                        "ORDER BY id);"),
              "sqliteXseq,app_one,appXtwo");
    EXPECT_EQ(QueryInt64(db, "SELECT is_sys FROM items WHERE id = 1;"), 1);
    EXPECT_EQ(QueryInt64(db, "SELECT is_sys FROM items WHERE id = 2;"), 0);

    // CHECK constraint with NOT LIKE ... ESCAPE rejects matching rows.
    EXPECT_EQ(sqlite3_exec(db, "INSERT INTO items(id, name) VALUES (5, 'bad_val');", nullptr,
                           nullptr, nullptr),
              SQLITE_CONSTRAINT);

    // Invalid ESCAPE placements and multi-char / empty escape expressions fail cleanly.
    sqlite3_stmt* st = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, "SELECT 'a' GLOB 'a' ESCAPE '~';", -1, &st, nullptr),
              SQLITE_ERROR);
    EXPECT_EQ(
        sqlite3_prepare_v2(db, "SELECT 'a' LIKE 'a' ESCAPE '~' ESCAPE '!';", -1, &st, nullptr),
        SQLITE_ERROR);
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT 'a' LIKE 'a' ESCAPE 'ab';", -1, &st, nullptr),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_step(st), SQLITE_ERROR);
    (void)sqlite3_finalize(st);
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT 'a' LIKE 'a' ESCAPE '';", -1, &st, nullptr),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_step(st), SQLITE_ERROR);
    (void)sqlite3_finalize(st);
    EXPECT_EQ(QueryInt64(db, "SELECT ('a' LIKE 'a' ESCAPE NULL) IS NULL;"), 1);

    // 2. Non-deterministic function in partial index WHERE returns SQLITE_ERROR (not MISUSE).
    const auto nondet_fn = [](sqlite3_context* ctx, int, sqlite3_value**) {
      sqlite3_result_null(ctx);
    };
    ASSERT_EQ(sqlite3_create_function_v2(db, "nondet_udf", 0, SQLITE_UTF8, nullptr, nondet_fn,
                                         nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(
        sqlite3_prepare_v2(db, "CREATE INDEX bad_p ON items(name) WHERE nondet_udf() IS NULL;", -1,
                           &st, nullptr),
        SQLITE_ERROR);
    EXPECT_EQ(st, nullptr);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // 3. Cross-connection SQLITE_BUSY reports standard SQLite "database is locked" message.
  {
    const ScopedTempFile lock_file{"busy_msg"};
    sqlite3* c1 = nullptr;
    sqlite3* c2 = nullptr;
    ASSERT_EQ(sqlite3_open(lock_file.path_str().c_str(), &c1), SQLITE_OK);
    ASSERT_EQ(sqlite3_open(lock_file.path_str().c_str(), &c2), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(c1, "CREATE TABLE lk(x INT); BEGIN; SELECT * FROM lk;", nullptr, nullptr,
                           nullptr),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_exec(c2, "INSERT INTO lk VALUES (1);", nullptr, nullptr, nullptr),
              SQLITE_BUSY);
    EXPECT_EQ(std::string_view{sqlite3_errmsg(c2)}, "database is locked");
    // Non-lock SQLITE_BUSY messages (unfinalized statement on close) remain intact.
    sqlite3_stmt* active = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(c2, "SELECT 1;", -1, &active, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_close(c2), SQLITE_BUSY);
    EXPECT_NE(std::string_view{sqlite3_errmsg(c2)}.find("unfinalized"), std::string_view::npos);
    ASSERT_EQ(sqlite3_finalize(active), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(c1, "ROLLBACK;", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(c2), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(c1), SQLITE_OK);
  }
}

TEST(CApiEcosystemTest, MultiDriverApisTraceProfileCollationNeededAndUriConfig) {
  // 1. Extended result code constants required by rusqlite / better-sqlite3 / C drivers.
  const auto ext_rc = [](int base, unsigned high) -> int {
    return static_cast<int>(static_cast<unsigned>(base) | (high << 8U));
  };
  EXPECT_EQ(SQLITE_ERROR_MISSING_COLLSEQ, ext_rc(SQLITE_ERROR, 1U));
  EXPECT_EQ(SQLITE_BUSY_RECOVERY, ext_rc(SQLITE_BUSY, 1U));
  EXPECT_EQ(SQLITE_BUSY_SNAPSHOT, ext_rc(SQLITE_BUSY, 2U));
  EXPECT_EQ(SQLITE_LOCKED_SHAREDCACHE, ext_rc(SQLITE_LOCKED, 1U));
  EXPECT_EQ(SQLITE_READONLY_RECOVERY, ext_rc(SQLITE_READONLY, 1U));
  EXPECT_EQ(SQLITE_READONLY_DBMOVED, ext_rc(SQLITE_READONLY, 4U));
  EXPECT_EQ(SQLITE_IOERR_READ, ext_rc(SQLITE_IOERR, 1U));
  EXPECT_EQ(SQLITE_CORRUPT_VTAB, ext_rc(SQLITE_CORRUPT, 1U));
  EXPECT_EQ(SQLITE_CANTOPEN_ISDIR, ext_rc(SQLITE_CANTOPEN, 2U));
  EXPECT_EQ(SQLITE_CANTOPEN_FULLPATH, ext_rc(SQLITE_CANTOPEN, 3U));
  EXPECT_EQ(SQLITE_CONSTRAINT_CHECK, ext_rc(SQLITE_CONSTRAINT, 1U));
  EXPECT_EQ(SQLITE_CONSTRAINT_FOREIGNKEY, ext_rc(SQLITE_CONSTRAINT, 3U));
  EXPECT_EQ(SQLITE_CONSTRAINT_NOTNULL, ext_rc(SQLITE_CONSTRAINT, 5U));
  EXPECT_EQ(SQLITE_CONSTRAINT_PRIMARYKEY, ext_rc(SQLITE_CONSTRAINT, 6U));
  EXPECT_EQ(SQLITE_CONSTRAINT_UNIQUE, ext_rc(SQLITE_CONSTRAINT, 8U));
  EXPECT_EQ(SQLITE_CONSTRAINT_DATATYPE, ext_rc(SQLITE_CONSTRAINT, 12U));
  EXPECT_EQ(SQLITE_NOTICE_RECOVER_WAL, ext_rc(SQLITE_NOTICE, 1U));
  EXPECT_EQ(SQLITE_WARNING_AUTOINDEX, ext_rc(SQLITE_WARNING, 1U));
  EXPECT_EQ(SQLITE_OK_LOAD_PERMANENTLY, ext_rc(SQLITE_OK, 1U));

  // 2. Legacy sqlite3_trace and sqlite3_profile parity with SQLite 3.54.0.
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT);", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);

    struct TraceLog {
      std::vector<std::string> traced_sql;
      std::vector<std::string> profiled_sql;
      std::vector<sqlite3_uint64> profiled_ns;
    } log;

    const auto trace_cb = [](void* ud, const char* sql) {
      static_cast<TraceLog*>(ud)->traced_sql.emplace_back(sql != nullptr ? sql : "");
    };
    const auto profile_cb = [](void* ud, const char* sql, sqlite3_uint64 ns) {
      auto* out = static_cast<TraceLog*>(ud);
      out->profiled_sql.emplace_back(sql != nullptr ? sql : "");
      out->profiled_ns.push_back(ns);
    };

    EXPECT_EQ(sqlite3_trace(nullptr, trace_cb, &log), nullptr);
    EXPECT_EQ(sqlite3_profile(nullptr, profile_cb, &log), nullptr);

    // Registering sqlite3_trace fires expanded SQL; sqlite3_profile cancels sqlite3_trace.
    EXPECT_EQ(sqlite3_trace(db, trace_cb, &log), nullptr);
    {
      sqlite3_stmt* st = nullptr;
      ASSERT_EQ(sqlite3_prepare_v2(db, "INSERT INTO t VALUES (?1, ?2);", -1, &st, nullptr),
                SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_int(st, 1, 42), SQLITE_OK);
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      ASSERT_EQ(sqlite3_bind_text(st, 2, "alice", -1, SQLITE_STATIC), SQLITE_OK);
      ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
      ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
    }
    ASSERT_EQ(log.traced_sql.size(), 1U);
    EXPECT_NE(log.traced_sql[0].find("42"), std::string::npos);
    EXPECT_NE(log.traced_sql[0].find("'alice'"), std::string::npos);
    EXPECT_TRUE(log.profiled_sql.empty());

    // Registering sqlite3_profile cancels legacy sqlite3_trace and fires profile on completion.
    EXPECT_EQ(sqlite3_profile(db, profile_cb, &log), nullptr);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO t VALUES (43, 'bob');", nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(log.traced_sql.size(), 1U);
    ASSERT_EQ(log.profiled_sql.size(), 1U);
    EXPECT_NE(log.profiled_sql[0].find("INSERT INTO t"), std::string::npos);
    ASSERT_EQ(log.profiled_ns.size(), 1U);

    // Invoking sqlite3_trace cancels sqlite3_profile (even when xTrace == nullptr), and stores pArg
    // unconditionally for subsequent return values (SQLite 3.54.0 contract).
    int sentinel_a = 1;
    int sentinel_b = 2;
    EXPECT_EQ(sqlite3_trace(db, nullptr, &sentinel_a), &log);
    EXPECT_EQ(sqlite3_trace(db, nullptr, &sentinel_b), &sentinel_a);
    EXPECT_EQ(sqlite3_trace(db, nullptr, nullptr), &sentinel_b);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO t VALUES (44, 'carol');", nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(log.traced_sql.size(), 1U);
    EXPECT_EQ(log.profiled_sql.size(), 1U);

    EXPECT_EQ(sqlite3_profile(db, nullptr, &sentinel_a), &log);
    EXPECT_EQ(sqlite3_profile(db, nullptr, nullptr), &sentinel_a);

    // sqlite3_profile preserves sqlite3_trace_v2 flags (e.g., SQLITE_TRACE_STMT) while canceling
    // legacy trace, and sqlite3_trace_v2 cancels both legacy hooks.
    int v2_hits = 0;
    const auto v2_cb = [](unsigned mask, void* ctx, void*, void*) -> int {
      if ((mask & static_cast<unsigned>(SQLITE_TRACE_STMT)) != 0U) {
        ++(*static_cast<int*>(ctx));
      }
      return 0;
    };
    ASSERT_EQ(sqlite3_trace_v2(db, SQLITE_TRACE_STMT, v2_cb, &v2_hits), SQLITE_OK);
    EXPECT_EQ(sqlite3_profile(db, profile_cb, &log), nullptr);
    ASSERT_EQ(sqlite3_exec(db, "SELECT count(*) FROM t;", nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(v2_hits, 1);
    EXPECT_EQ(log.profiled_sql.size(), 2U);

    // Registering sqlite3_profile mid-step must NOT emit a bogus elapsed duration from start=0,
    // and clearing trace mid-step must not leave stale trace_active across TryStepFast.
    ASSERT_EQ(sqlite3_trace_v2(db, 0U, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_trace(db, trace_cb, &log), nullptr);
    {
      sqlite3_stmt* sel = nullptr;
      ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT id FROM t ORDER BY id;", -1, &sel, nullptr),
                SQLITE_OK);
      ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
      const std::size_t prof_before = log.profiled_sql.size();
      EXPECT_EQ(sqlite3_profile(db, profile_cb, &log), &log);
      ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
      ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
      // Completing while profile_cb is enabled after mid-step registration must not emit a bogus
      // duration because profile timing was inactive at statement start.
      ASSERT_EQ(sqlite3_step(sel), SQLITE_DONE);
      EXPECT_EQ(log.profiled_sql.size(), prof_before);

      // Re-run with trace enabled, clear mid-step (TryStepFast guard), then verify next run traces.
      const std::size_t trace_before = log.traced_sql.size();
      EXPECT_EQ(sqlite3_trace(db, trace_cb, &log), &log);
      ASSERT_EQ(sqlite3_reset(sel), SQLITE_OK);
      ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
      EXPECT_EQ(log.traced_sql.size(), trace_before + 1U);
      EXPECT_EQ(sqlite3_trace(db, nullptr, nullptr), &log);
      ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
      ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
      ASSERT_EQ(sqlite3_step(sel), SQLITE_DONE);
      EXPECT_EQ(sqlite3_trace(db, trace_cb, &log), nullptr);
      ASSERT_EQ(sqlite3_reset(sel), SQLITE_OK);
      ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
      EXPECT_EQ(log.traced_sql.size(), trace_before + 2U);
      ASSERT_EQ(sqlite3_finalize(sel), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // 3. sqlite3_collation_needed (UTF-8) & sqlite3_collation_needed16 (UTF-16) on-demand loading.
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
                           "CREATE TABLE words(w TEXT);"
                           "INSERT INTO words VALUES ('alpha'), ('charlie'), ('bravo');",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    EXPECT_EQ(sqlite3_collation_needed(nullptr, nullptr, nullptr), SQLITE_MISUSE);
    EXPECT_EQ(sqlite3_collation_needed16(nullptr, nullptr, nullptr), SQLITE_MISUSE);

    struct NeededCtx {
      std::vector<std::string> requested;
      std::vector<std::u16string> requested16;
    } needed_ctx;

    const auto rev_cmp = [](void*, int n1, const void* p1, int n2, const void* p2) -> int {
      const std::string_view a{static_cast<const char*>(p1), static_cast<std::size_t>(n1)};
      const std::string_view b{static_cast<const char*>(p2), static_cast<std::size_t>(n2)};
      if (a == b) {
        return 0;
      }
      return a > b ? -1 : 1;
    };
    const auto len_cmp = [](void*, int n1, const void* p1, int n2, const void* p2) -> int {
      if (n1 != n2) {
        return n1 < n2 ? -1 : 1;
      }
      const std::string_view a{static_cast<const char*>(p1), static_cast<std::size_t>(n1)};
      const std::string_view b{static_cast<const char*>(p2), static_cast<std::size_t>(n2)};
      return a == b ? 0 : (a < b ? -1 : 1);
    };

    struct Utf8Loader {
      NeededCtx* ctx;
      int (*rev)(void*, int, const void*, int, const void*);
      int (*len)(void*, int, const void*, int, const void*);
    };
    Utf8Loader utf8_loader{.ctx = &needed_ctx, .rev = rev_cmp, .len = len_cmp};

    const auto on_needed_utf8 = [](void* ud, sqlite3* conn, int eTextRep, const char* name) {
      const auto* loader = static_cast<const Utf8Loader*>(ud);
      EXPECT_EQ(eTextRep, SQLITE_UTF8);
      if (name == nullptr) {
        return;
      }
      const std::string_view sv{name};
      loader->ctx->requested.emplace_back(sv);
      if (sv == "LAZY_REV" || sv == "LAZY_WHILE_BUSY") {
        EXPECT_EQ(sqlite3_create_collation(conn, name, SQLITE_UTF8, nullptr, loader->rev),
                  SQLITE_OK);
      } else if (sv == "LAZY_LEN") {
        EXPECT_EQ(sqlite3_create_collation(conn, name, SQLITE_UTF8, nullptr, loader->len),
                  SQLITE_OK);
      }
    };

    ASSERT_EQ(sqlite3_collation_needed(db, &utf8_loader, on_needed_utf8), SQLITE_OK);

    // Single query referencing TWO previously-unregistered collations triggers both on demand.
    EXPECT_EQ(QueryText(db,
                        "SELECT group_concat(w, ',') FROM ("
                        "SELECT w FROM words WHERE w != 'zzz' COLLATE LAZY_LEN "
                        "ORDER BY w COLLATE LAZY_REV);"),
              "charlie,bravo,alpha");
    EXPECT_EQ(needed_ctx.requested.size(), 2U);

    // Registering a brand-new collation on demand succeeds while another statement is stepped to
    // SQLITE_ROW, whereas replacing an existing collation still returns SQLITE_BUSY.
    {
      sqlite3_stmt* outer = nullptr;
      ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT w FROM words ORDER BY w;", -1, &outer, nullptr),
                SQLITE_OK);
      ASSERT_EQ(sqlite3_step(outer), SQLITE_ROW);
      // Both the 1st and 2nd registered collations must be tracked and return SQLITE_BUSY on
      // replacement while another statement is active.
      EXPECT_EQ(sqlite3_create_collation(db, "LAZY_LEN", SQLITE_UTF8, nullptr, rev_cmp),
                SQLITE_BUSY);
      EXPECT_EQ(sqlite3_create_collation(db, "LAZY_REV", SQLITE_UTF8, nullptr, len_cmp),
                SQLITE_BUSY);
      EXPECT_EQ(QueryText(db,
                          "SELECT group_concat(w, ',') FROM ("
                          "SELECT w FROM words ORDER BY w COLLATE LAZY_WHILE_BUSY);"),
                "charlie,bravo,alpha");
      ASSERT_EQ(sqlite3_finalize(outer), SQLITE_OK);
    }

    // Multi-statement SQL with pzTail advances accurately across collation_needed retry.
    {
      const char* multi = "SELECT count(*) FROM words WHERE w != 'x' COLLATE LAZY_REV; SELECT 99;";
      const char* tail = nullptr;
      sqlite3_stmt* s1 = nullptr;
      ASSERT_EQ(sqlite3_prepare_v2(db, multi, -1, &s1, &tail), SQLITE_OK);
      ASSERT_NE(s1, nullptr);
      ASSERT_NE(tail, nullptr);
      ASSERT_EQ(sqlite3_step(s1), SQLITE_ROW);
      EXPECT_EQ(sqlite3_column_int(s1, 0), 3);
      ASSERT_EQ(sqlite3_finalize(s1), SQLITE_OK);
      sqlite3_stmt* s2 = nullptr;
      ASSERT_EQ(sqlite3_prepare_v2(db, tail, -1, &s2, nullptr), SQLITE_OK);
      ASSERT_NE(s2, nullptr);
      ASSERT_EQ(sqlite3_step(s2), SQLITE_ROW);
      EXPECT_EQ(sqlite3_column_int(s2, 0), 99);
      ASSERT_EQ(sqlite3_finalize(s2), SQLITE_OK);
    }

    // Unsatisfied collation does not infinite-loop and reports the exact SQLite error message.
    sqlite3_stmt* bad_stmt = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, "SELECT w FROM words ORDER BY w COLLATE STILL_MISSING;", -1,
                                 &bad_stmt, nullptr),
              SQLITE_ERROR);
    EXPECT_EQ(bad_stmt, nullptr);
    EXPECT_EQ(std::string_view{sqlite3_errmsg(db)}, "no such collation sequence: STILL_MISSING");

    // UTF-16 collation_needed16 callback receives the database text encoding (SQLITE_UTF8) and
    // registers a collation on demand.
    const auto on_needed_utf16 = [](void* ud, sqlite3* conn, int eTextRep, const void* name16) {
      const auto* loader = static_cast<const Utf8Loader*>(ud);
      EXPECT_EQ(eTextRep, SQLITE_UTF8);
      if (name16 == nullptr) {
        return;
      }
      const std::u16string_view sv{static_cast<const char16_t*>(name16)};
      loader->ctx->requested16.emplace_back(sv);
      if (sv == u"LAZY_U16") {
        EXPECT_EQ(sqlite3_create_collation(conn, "LAZY_U16", SQLITE_UTF8, nullptr, loader->rev),
                  SQLITE_OK);
      }
    };
    ASSERT_EQ(sqlite3_collation_needed16(db, &utf8_loader, on_needed_utf16), SQLITE_OK);
    EXPECT_EQ(QueryText(db,
                        "SELECT group_concat(w, ',') FROM ("
                        "SELECT w FROM words ORDER BY w COLLATE LAZY_U16);"),
              "charlie,bravo,alpha");
    ASSERT_EQ(needed_ctx.requested16.size(), 1U);
    EXPECT_EQ(needed_ctx.requested16[0], u"LAZY_U16");

    // Clearing the callback restores immediate failure without invoking the callback again.
    ASSERT_EQ(sqlite3_collation_needed(db, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_prepare_v2(db, "SELECT w FROM words ORDER BY w COLLATE NEVER_LOADED;", -1,
                                 &bad_stmt, nullptr),
              SQLITE_ERROR);
    EXPECT_EQ(needed_ctx.requested16.size(), 1U);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // 4. SQLITE_CONFIG_URI enables URI filename parsing globally across open / open16 / open_v2
  //    and propagates SQLITE_OPEN_URI into custom VFS xOpen flags.
  {
    EXPECT_EQ(sqlite3_config(SQLITE_CONFIG_URI, 1), SQLITE_MISUSE);
    ASSERT_EQ(sqlite3_shutdown(), SQLITE_OK);
    ASSERT_EQ(sqlite3_config(SQLITE_CONFIG_URI, 1), SQLITE_OK);
    struct RestoreUriConfig {
      ~RestoreUriConfig() {
        (void)sqlite3_shutdown();
        (void)sqlite3_config(SQLITE_CONFIG_URI, 0);
        (void)sqlite3_initialize();
      }
    };
    const RestoreUriConfig restore_uri;

    sqlite3* db = nullptr;
    const int rw_create = static_cast<int>(static_cast<unsigned>(SQLITE_OPEN_READWRITE) |
                                           static_cast<unsigned>(SQLITE_OPEN_CREATE));
    ASSERT_EQ(sqlite3_open_v2("file:eco_cfg_uri?mode=memory&cache=shared", &db, rw_create, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE u(x INT); INSERT INTO u VALUES (7);", nullptr, nullptr,
                           nullptr),
              SQLITE_OK);
    EXPECT_EQ(QueryInt64(db, "SELECT x FROM u;"), 7);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    // sqlite3_open and sqlite3_open16 honor global SQLITE_CONFIG_URI as well.
    sqlite3* db_open = nullptr;
    ASSERT_EQ(sqlite3_open("file:eco_cfg_open?mode=memory", &db_open), SQLITE_OK);
    EXPECT_EQ(QueryInt64(db_open, "SELECT 11;"), 11);
    ASSERT_EQ(sqlite3_close(db_open), SQLITE_OK);

    sqlite3* db_open16 = nullptr;
    ASSERT_EQ(sqlite3_open16(u"file:eco_cfg_open16?mode=memory", &db_open16), SQLITE_OK);
    EXPECT_EQ(QueryInt64(db_open16, "SELECT 12;"), 12);
    ASSERT_EQ(sqlite3_close(db_open16), SQLITE_OK);

    // Custom wrapper VFS sees SQLITE_OPEN_URI in xOpen flags when SQLITE_CONFIG_URI is enabled.
    sqlite3_vfs* const base_vfs = sqlite3_vfs_find(nullptr);
    ASSERT_NE(base_vfs, nullptr);
    struct UriProbeVfsCtx {
      sqlite3_vfs* base = nullptr;
      int observed_flags = 0;
      std::string observed_tag{};
    } probe_ctx{.base = base_vfs, .observed_flags = 0, .observed_tag = {}};
    sqlite3_vfs probe_vfs = *base_vfs;
    probe_vfs.zName = "eco_uri_probe_vfs";
    probe_vfs.pAppData = &probe_ctx;
    probe_vfs.xOpen = [](sqlite3_vfs* vfs, const char* zName, sqlite3_file* file, int flags,
                         int* pOutFlags) -> int {
      auto* ctx = static_cast<UriProbeVfsCtx*>(vfs->pAppData);
      if ((static_cast<unsigned>(flags) & static_cast<unsigned>(SQLITE_OPEN_MAIN_DB)) != 0U) {
        ctx->observed_flags = flags;
        if (const char* tag = sqlite3_uri_parameter(zName, "tag"); tag != nullptr) {
          ctx->observed_tag = tag;
        }
      }
      return ctx->base->xOpen(ctx->base, zName, file, flags, pOutFlags);
    };
    ASSERT_EQ(sqlite3_vfs_register(&probe_vfs, 0), SQLITE_OK);
    struct UnregisterProbeVfs {
      sqlite3_vfs* vfs;
      ~UnregisterProbeVfs() { (void)sqlite3_vfs_unregister(vfs); }
    };
    const UnregisterProbeVfs unregister_vfs{.vfs = &probe_vfs};

    const ScopedTempFile uri_disk{"cfg-uri-vfs"};
    std::string uri_path = uri_disk.path_str();
    std::ranges::replace(uri_path, '\\', '/');
    const std::string disk_uri = "file:" + uri_path + "?vfs=eco_uri_probe_vfs&tag=cfg_uri";
    sqlite3* db_vfs = nullptr;
    ASSERT_EQ(sqlite3_open_v2(disk_uri.c_str(), &db_vfs, rw_create, nullptr), SQLITE_OK);
    EXPECT_NE(
        static_cast<unsigned>(probe_ctx.observed_flags) & static_cast<unsigned>(SQLITE_OPEN_URI),
        0U);
    EXPECT_EQ(probe_ctx.observed_tag, "cfg_uri");
    ASSERT_EQ(sqlite3_close(db_vfs), SQLITE_OK);
  }

  // 5. Multi-driver workflow parity: Django/Alembic batch DDL + FK introspection,
  //    better-sqlite3 persistent prepared stmt + txn_state + changes64.
  {
    const ScopedTempFile db_file{"multi-driver-flow"};
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(db_file.path_str().c_str(), &db), SQLITE_OK);
    EXPECT_EQ(sqlite3_txn_state(db, "main"), SQLITE_TXN_NONE);

    ASSERT_EQ(sqlite3_exec(db,
                           "PRAGMA foreign_keys = ON;"
                           "CREATE TABLE orgs(id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT "
                           "NULL UNIQUE);"
                           "CREATE TABLE users(id INTEGER PRIMARY KEY AUTOINCREMENT, "
                           "org_id INTEGER NOT NULL REFERENCES orgs(id) ON DELETE CASCADE, "
                           "email TEXT NOT NULL UNIQUE);"
                           "CREATE INDEX idx_users_org ON users(org_id);",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    // Persistent prepared statement (better-sqlite3 / rusqlite cache pattern).
    sqlite3_stmt* ins_org = nullptr;
    ASSERT_EQ(sqlite3_prepare_v3(db, "INSERT INTO orgs(name) VALUES (:name) RETURNING id;", -1,
                                 SQLITE_PREPARE_PERSISTENT, &ins_org, nullptr),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_stmt_readonly(ins_org), 0);
    const int name_idx = sqlite3_bind_parameter_index(ins_org, ":name");
    ASSERT_EQ(name_idx, 1);

    ASSERT_EQ(sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_txn_state(db, "main"), SQLITE_TXN_WRITE);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    ASSERT_EQ(sqlite3_bind_text(ins_org, name_idx, "Acme", -1, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(ins_org), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int64(ins_org, 0), 1);
    EXPECT_EQ(sqlite3_step(ins_org), SQLITE_DONE);
    EXPECT_EQ(sqlite3_changes64(db), 1);
    ASSERT_EQ(sqlite3_reset(ins_org), SQLITE_OK);
    ASSERT_EQ(sqlite3_finalize(ins_org), SQLITE_OK);

    // Alembic batch_alter_table pattern: SAVEPOINT + copy + DROP + RENAME with FK checks off/on.
    ASSERT_EQ(sqlite3_exec(db,
                           "INSERT INTO users(org_id, email) VALUES (1, 'a@acme.test');"
                           "COMMIT;"
                           "PRAGMA foreign_keys = OFF;"
                           "BEGIN;"
                           "CREATE TABLE _alembic_tmp_users("
                           "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                           "  org_id INTEGER NOT NULL REFERENCES orgs(id) ON DELETE CASCADE,"
                           "  email TEXT NOT NULL UNIQUE,"
                           "  role TEXT NOT NULL DEFAULT 'member');"
                           "INSERT INTO _alembic_tmp_users(id, org_id, email) "
                           "  SELECT id, org_id, email FROM users;"
                           "DROP TABLE users;"
                           "ALTER TABLE _alembic_tmp_users RENAME TO users;"
                           "CREATE INDEX idx_users_org ON users(org_id);"
                           "COMMIT;"
                           "PRAGMA foreign_keys = ON;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_txn_state(db, "main"), SQLITE_TXN_NONE);
    EXPECT_EQ(QueryText(db, "SELECT role FROM users WHERE email = 'a@acme.test';"), "member");
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check;"), "ok");
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }
}

TEST(CApiEcosystemTest, BeginConcurrentBusySnapshotExtendedCode) {
  const ScopedTempFile db_file{"capi-begin-concurrent"};
  sqlite3* db1 = nullptr;
  sqlite3* db2 = nullptr;
  ASSERT_EQ(sqlite3_open(db_file.path_str().c_str(), &db1), SQLITE_OK);
  ASSERT_EQ(sqlite3_open(db_file.path_str().c_str(), &db2), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db1,
                         "PRAGMA journal_mode=WAL;"
                         "CREATE TABLE a(id INTEGER PRIMARY KEY, v INT);"
                         "CREATE TABLE b(id INTEGER PRIMARY KEY, v INT);"
                         "INSERT INTO a VALUES (1, 10);"
                         "INSERT INTO b VALUES (1, 20);",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(QueryInt64(db2, "SELECT v FROM b WHERE id = 1;"), 20);

  // Disjoint tables commit concurrently via C API.
  ASSERT_EQ(sqlite3_exec(db1, "BEGIN CONCURRENT; UPDATE a SET v = 11 WHERE id = 1;", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db2, "BEGIN CONCURRENT; UPDATE b SET v = 22 WHERE id = 1;", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db1, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db2, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_EQ(QueryInt64(db1, "SELECT v FROM b WHERE id = 1;"), 22);

  // Conflicting page write returns SQLITE_BUSY (primary) and SQLITE_BUSY_SNAPSHOT (517, extended).
  ASSERT_EQ(sqlite3_exec(db1, "BEGIN CONCURRENT; UPDATE a SET v = 100 WHERE id = 1;", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db2, "BEGIN CONCURRENT; UPDATE a SET v = 200 WHERE id = 1;", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db1, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);

  // With extended_result_codes disabled: returns SQLITE_BUSY, extended_errcode ==
  // SQLITE_BUSY_SNAPSHOT.
  EXPECT_EQ(sqlite3_exec(db2, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_BUSY);
  EXPECT_EQ(sqlite3_errcode(db2), SQLITE_BUSY);
  EXPECT_EQ(sqlite3_extended_errcode(db2), SQLITE_BUSY_SNAPSHOT);
  EXPECT_STREQ(sqlite3_errmsg(db2), "database is locked");

  // With extended_result_codes enabled: sqlite3_step / sqlite3_exec returns SQLITE_BUSY_SNAPSHOT.
  ASSERT_EQ(sqlite3_extended_result_codes(db2, 1), SQLITE_OK);
  EXPECT_EQ(sqlite3_exec(db2, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_BUSY_SNAPSHOT);
  EXPECT_EQ(sqlite3_errcode(db2), SQLITE_BUSY_SNAPSHOT);
  ASSERT_EQ(sqlite3_exec(db2, "ROLLBACK;", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_EQ(QueryInt64(db2, "SELECT v FROM a WHERE id = 1;"), 100);
  EXPECT_EQ(QueryText(db1, "PRAGMA integrity_check;"), "ok");

  ASSERT_EQ(sqlite3_close(db2), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db1), SQLITE_OK);
}

}  // namespace
