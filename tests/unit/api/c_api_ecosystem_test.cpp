#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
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

}  // namespace
