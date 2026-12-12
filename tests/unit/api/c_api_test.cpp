#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"

namespace {

class TempDbPath final {
 public:
  explicit TempDbPath(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("modern_sqlite_c_api_" + std::string{tag} + "_" + std::to_string(now) + "_" +
            std::to_string(counter.fetch_add(1U)));
    std::filesystem::create_directories(dir_);
    path_ = dir_ / "test.db";
  }

  ~TempDbPath() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  [[nodiscard]] std::string path_str() const { return path_.string(); }

 private:
  std::filesystem::path dir_;
  std::filesystem::path path_;
};

struct AggSumState {
  sqlite3_int64 sum;
  sqlite3_int64 count;
};

void CustomAggStep(sqlite3_context* ctx, int argc,
                   sqlite3_value** argv) {  // NOLINT(misc-const-correctness)
  auto* state = static_cast<AggSumState*>(
      sqlite3_aggregate_context(ctx, static_cast<int>(sizeof(AggSumState))));
  if (state == nullptr || argc != 1) {
    return;
  }
  if (sqlite3_value_type(argv[0]) != SQLITE_NULL) {
    state->sum += sqlite3_value_int64(argv[0]);
    state->count += 1;
  }
}

void CustomAggFinal(sqlite3_context* ctx) {
  const auto* state = static_cast<const AggSumState*>(sqlite3_aggregate_context(ctx, 0));
  if (state == nullptr || state->count == 0) {
    // Distinguish 0-row finalization cleanly to prove xFinal is always invoked on 0 rows.
    sqlite3_result_text(ctx, "EMPTY", -1, SQLITE_STATIC);
    return;
  }
  sqlite3_result_int64(ctx, state->sum * 10 + state->count);
}

void CustomScalarWithAux(sqlite3_context* ctx, int argc,
                         sqlite3_value** argv) {  // NOLINT(misc-const-correctness)
  if (argc != 1) {
    sqlite3_result_error(ctx, "expected 1 argument", -1);
    return;
  }
  const auto* bias = static_cast<const int*>(sqlite3_user_data(ctx));
  const auto* deleted_count = static_cast<const int*>(sqlite3_get_auxdata(ctx, 0));
  if (deleted_count == nullptr) {
    auto* marker = new int(7);
    sqlite3_set_auxdata(ctx, 0, marker, [](void* p) { delete static_cast<int*>(p); });
    deleted_count = static_cast<const int*>(sqlite3_get_auxdata(ctx, 0));
  }
  const int aux_val = deleted_count != nullptr ? *deleted_count : 0;
  if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
    sqlite3_result_null(ctx);
    return;
  }
  sqlite3_result_int64(ctx, sqlite3_value_int64(argv[0]) + (bias != nullptr ? *bias : 0) + aux_val);
}

void CustomErrorFunc(sqlite3_context* ctx, int /*argc*/, sqlite3_value** /*argv*/) {
  sqlite3_result_error(ctx, "custom boom", -1);
  sqlite3_result_error_code(ctx, SQLITE_CONSTRAINT);
}

int ReverseCollation(void* arg, int len1, const void* s1, int len2, const void* s2) {
  auto* calls = static_cast<int*>(arg);
  if (calls != nullptr) {
    ++(*calls);
  }
  const int min_len = len1 < len2 ? len1 : len2;
  int cmp = min_len > 0 ? std::memcmp(s1, s2, static_cast<std::size_t>(min_len)) : 0;
  if (cmp == 0) {
    cmp = len1 - len2;
  }
  return -cmp;
}

TEST(CApi, OpenFlagsMemoryReadOnlyAndZombieClose) {
  // Missing file with READONLY or READWRITE without CREATE fails with SQLITE_CANTOPEN and still
  // returns a valid error handle.
  const TempDbPath missing("missing");
  sqlite3* db = nullptr;
  EXPECT_EQ(sqlite3_open_v2(missing.path_str().c_str(), &db, SQLITE_OPEN_READONLY, nullptr),
            SQLITE_CANTOPEN);
  ASSERT_NE(db, nullptr);
  EXPECT_EQ(sqlite3_errcode(db), SQLITE_CANTOPEN);
  EXPECT_NE(sqlite3_errmsg(db), nullptr);
  EXPECT_EQ(sqlite3_close(db), SQLITE_OK);

  db = nullptr;
  EXPECT_EQ(sqlite3_open_v2(missing.path_str().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr),
            SQLITE_CANTOPEN);
  ASSERT_NE(db, nullptr);
  EXPECT_EQ(sqlite3_close(db), SQLITE_OK);

  // Invalid open flag combinations return SQLITE_MISUSE.
  db = nullptr;
  EXPECT_EQ(sqlite3_open_v2(":memory:", &db,
                            static_cast<int>(static_cast<unsigned>(SQLITE_OPEN_READONLY) |
                                             static_cast<unsigned>(SQLITE_OPEN_CREATE)),
                            nullptr),
            SQLITE_MISUSE);
  ASSERT_NE(db, nullptr);
  EXPECT_EQ(sqlite3_close(db), SQLITE_OK);

  // Create real file, populate, then reopen READONLY and verify writes fail with SQLITE_READONLY.
  const TempDbPath ro_db("readonly");
  ASSERT_EQ(sqlite3_open(ro_db.path_str().c_str(), &db), SQLITE_OK);
  EXPECT_EQ(sqlite3_db_readonly(db, "main"), 0);
  EXPECT_EQ(sqlite3_db_readonly(db, "unknown"), -1);
  EXPECT_NE(std::string{sqlite3_db_filename(db, "main")}.find("test.db"), std::string::npos);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(a INT); INSERT INTO t VALUES (42);", nullptr, nullptr,
                         nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

  ASSERT_EQ(sqlite3_open_v2(ro_db.path_str().c_str(), &db, SQLITE_OPEN_READONLY, nullptr),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_db_readonly(db, "main"), 1);
  sqlite3_stmt* stmt = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT a FROM t", -1, &stmt, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int(stmt, 0), 42);
  EXPECT_EQ(sqlite3_stmt_busy(stmt), 1);
  EXPECT_EQ(sqlite3_stmt_readonly(stmt), 1);
  EXPECT_EQ(sqlite3_db_handle(stmt), db);
  EXPECT_EQ(sqlite3_next_stmt(db, nullptr), stmt);
  EXPECT_EQ(sqlite3_next_stmt(db, stmt), nullptr);

  // sqlite3_close refuses while unfinalized statement exists; sqlite3_close_v2 defers destruction.
  EXPECT_EQ(sqlite3_close(db), SQLITE_BUSY);
  EXPECT_EQ(sqlite3_exec(db, "INSERT INTO t VALUES (99)", nullptr, nullptr, nullptr),
            SQLITE_READONLY);
  EXPECT_EQ(sqlite3_close_v2(db), SQLITE_OK);
  // Finalizing the last statement destroys the zombie db cleanly (verified by ASan/LSan).
  EXPECT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
}

TEST(CApi, InMemoryTransactionsSavepointsAndPragmas) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  EXPECT_STREQ(sqlite3_db_filename(db, "main"), "");
  EXPECT_EQ(sqlite3_get_autocommit(db), 1);

  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE kv(k INTEGER PRIMARY KEY, v TEXT NOT NULL);"
                         "INSERT INTO kv VALUES (1, 'one');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  ASSERT_EQ(sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_get_autocommit(db), 0);
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO kv VALUES (2, 'two'); SAVEPOINT sp1;", nullptr, nullptr,
                         nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO kv VALUES (3, 'three');", nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "ROLLBACK TO sp1; RELEASE sp1; COMMIT;", nullptr, nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_get_autocommit(db), 1);

  char** table = nullptr;
  int nrows = 0;
  int ncols = 0;
  ASSERT_EQ(
      sqlite3_get_table(db, "SELECT k, v FROM kv ORDER BY k;", &table, &nrows, &ncols, nullptr),
      SQLITE_OK);
  ASSERT_EQ(nrows, 2);
  ASSERT_EQ(ncols, 2);
  EXPECT_STREQ(table[0], "k");
  EXPECT_STREQ(table[1], "v");
  EXPECT_STREQ(table[2], "1");
  EXPECT_STREQ(table[3], "one");
  EXPECT_STREQ(table[4], "2");
  EXPECT_STREQ(table[5], "two");
  sqlite3_free_table(table);

  // PRAGMA journal_mode on :memory: reports "memory" and PRAGMA database_list reports empty path.
  ASSERT_EQ(sqlite3_get_table(db, "PRAGMA journal_mode;", &table, &nrows, &ncols, nullptr),
            SQLITE_OK);
  ASSERT_EQ(nrows, 1);
  EXPECT_STREQ(table[1], "memory");
  sqlite3_free_table(table);

  ASSERT_EQ(sqlite3_get_table(db, "PRAGMA database_list;", &table, &nrows, &ncols, nullptr),
            SQLITE_OK);
  ASSERT_EQ(nrows, 1);
  EXPECT_STREQ(table[5], "");
  sqlite3_free_table(table);

  ASSERT_EQ(sqlite3_get_table(db, "PRAGMA integrity_check;", &table, &nrows, &ncols, nullptr),
            SQLITE_OK);
  ASSERT_EQ(nrows, 1);
  EXPECT_STREQ(table[1], "ok");
  sqlite3_free_table(table);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(CApi, BindingsColumnCoercionsDestructorsAndErrors) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE vals(i INTEGER, r REAL, t TEXT, b BLOB, n TEXT);",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  sqlite3_stmt* ins = nullptr;
  ASSERT_EQ(
      sqlite3_prepare_v2(db, "INSERT INTO vals VALUES (:i, ?2, $t, @b, ?5)", -1, &ins, nullptr),
      SQLITE_OK);
  EXPECT_EQ(sqlite3_stmt_readonly(ins), 0);
  EXPECT_EQ(sqlite3_bind_parameter_count(ins), 5);
  EXPECT_STREQ(sqlite3_bind_parameter_name(ins, 1), ":i");
  EXPECT_EQ(sqlite3_bind_parameter_index(ins, "$t"), 3);
  EXPECT_EQ(sqlite3_bind_parameter_index(ins, "@b"), 4);
  EXPECT_EQ(sqlite3_bind_parameter_index(ins, ":missing"), 0);

  // Verify custom destructor is invoked on bind.
  static int destructor_calls = 0;
  destructor_calls = 0;
  char* owned_str = static_cast<char*>(sqlite3_malloc(8));
  ASSERT_NE(owned_str, nullptr);
  std::memcpy(owned_str, "123.5", 6U);

  constexpr std::array<unsigned char, 3> raw_blob = {0xDE, 0xAD, 0xBE};
  EXPECT_EQ(sqlite3_bind_int64(ins, 1, 9007199254740993LL), SQLITE_OK);
  EXPECT_EQ(sqlite3_bind_double(ins, 2, 3.25), SQLITE_OK);
  EXPECT_EQ(sqlite3_bind_text(ins, 3, owned_str, -1,
                              [](void* p) {
                                ++destructor_calls;
                                sqlite3_free(p);
                              }),
            SQLITE_OK);
  EXPECT_EQ(destructor_calls, 1);
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  EXPECT_EQ(sqlite3_bind_blob(ins, 4, raw_blob.data(), 3, SQLITE_TRANSIENT), SQLITE_OK);
  EXPECT_EQ(sqlite3_bind_null(ins, 5), SQLITE_OK);
  EXPECT_EQ(sqlite3_bind_int(ins, 99, 1), SQLITE_RANGE);
  EXPECT_EQ(sqlite3_step(ins), SQLITE_DONE);

  // Reset + clear_bindings + zeroblob.
  EXPECT_EQ(sqlite3_reset(ins), SQLITE_OK);
  EXPECT_EQ(sqlite3_clear_bindings(ins), SQLITE_OK);
  EXPECT_EQ(sqlite3_bind_zeroblob(ins, 4, 4), SQLITE_OK);
  EXPECT_EQ(sqlite3_step(ins), SQLITE_DONE);
  EXPECT_EQ(sqlite3_finalize(ins), SQLITE_OK);

  // Inspect column coercions, column_decltype, column_value, and value_dup/free.
  sqlite3_stmt* sel = nullptr;
  ASSERT_EQ(
      sqlite3_prepare_v2(db, "SELECT i, r, t, b, n FROM vals ORDER BY rowid;", -1, &sel, nullptr),
      SQLITE_OK);
  EXPECT_EQ(sqlite3_column_count(sel), 5);
  EXPECT_STREQ(sqlite3_column_name(sel, 0), "i");
  EXPECT_STREQ(sqlite3_column_decltype(sel, 0), "INTEGER");
  EXPECT_STREQ(sqlite3_column_decltype(sel, 2), "TEXT");
  EXPECT_EQ(sqlite3_data_count(sel), 0);

  ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
  EXPECT_EQ(sqlite3_data_count(sel), 5);
  EXPECT_EQ(sqlite3_column_type(sel, 0), SQLITE_INTEGER);
  EXPECT_EQ(sqlite3_column_int64(sel, 0), 9007199254740993LL);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(sel, 0)), "9007199254740993");
  EXPECT_EQ(sqlite3_column_bytes(sel, 0), 16);

  EXPECT_EQ(sqlite3_column_type(sel, 1), SQLITE_FLOAT);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(sel, 1), 3.25);
  EXPECT_EQ(sqlite3_column_int(sel, 1), 3);

  EXPECT_EQ(sqlite3_column_type(sel, 2), SQLITE_TEXT);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(sel, 2), 123.5);
  EXPECT_EQ(sqlite3_column_int(sel, 2), 123);
  sqlite3_value* col2_val = sqlite3_column_value(sel, 2);
  ASSERT_NE(col2_val, nullptr);
  EXPECT_EQ(sqlite3_value_numeric_type(col2_val), SQLITE_FLOAT);
  sqlite3_value* dup = sqlite3_value_dup(col2_val);
  ASSERT_NE(dup, nullptr);
  EXPECT_DOUBLE_EQ(sqlite3_value_double(dup), 123.5);
  sqlite3_value_free(dup);

  EXPECT_EQ(sqlite3_column_type(sel, 3), SQLITE_BLOB);
  EXPECT_EQ(sqlite3_column_bytes(sel, 3), 3);
  const auto* blob_ptr = static_cast<const unsigned char*>(sqlite3_column_blob(sel, 3));
  ASSERT_NE(blob_ptr, nullptr);
  EXPECT_EQ(blob_ptr[0], 0xDE);
  EXPECT_EQ(blob_ptr[1], 0xAD);
  EXPECT_EQ(blob_ptr[2], 0xBE);

  EXPECT_EQ(sqlite3_column_type(sel, 4), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_text(sel, 4), nullptr);
  EXPECT_EQ(sqlite3_column_blob(sel, 4), nullptr);
  EXPECT_EQ(sqlite3_column_bytes(sel, 4), 0);

  // Second row has NULLs and 4-byte zeroblob.
  ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_type(sel, 0), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_type(sel, 3), SQLITE_BLOB);
  EXPECT_EQ(sqlite3_column_bytes(sel, 3), 4);
  const auto* zb = static_cast<const unsigned char*>(sqlite3_column_blob(sel, 3));
  ASSERT_NE(zb, nullptr);
  EXPECT_EQ(static_cast<unsigned>(zb[0]) | static_cast<unsigned>(zb[1]) |
                static_cast<unsigned>(zb[2]) | static_cast<unsigned>(zb[3]),
            0U);
  EXPECT_EQ(sqlite3_step(sel), SQLITE_DONE);
  EXPECT_EQ(sqlite3_finalize(sel), SQLITE_OK);

  // Constraint error persists across reset() once, then clears.
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE u(x INT UNIQUE); INSERT INTO u VALUES (1);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  sqlite3_stmt* dup_ins = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "INSERT INTO u VALUES (1)", -1, &dup_ins, nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_step(dup_ins), SQLITE_CONSTRAINT);
  EXPECT_EQ(sqlite3_reset(dup_ins), SQLITE_CONSTRAINT);
  EXPECT_EQ(sqlite3_reset(dup_ins), SQLITE_OK);
  EXPECT_EQ(sqlite3_finalize(dup_ins), SQLITE_OK);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(CApi, CustomFunctionsAggregatesCollationsAndLifecycle) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);

  static int scalar_destroyed = 0;
  static int agg_destroyed = 0;
  static int coll_destroyed = 0;
  scalar_destroyed = 0;
  agg_destroyed = 0;
  coll_destroyed = 0;

  int bias = 100;
  constexpr int kUtf8Det = static_cast<int>(static_cast<unsigned>(SQLITE_UTF8) |
                                            static_cast<unsigned>(SQLITE_DETERMINISTIC));
  ASSERT_EQ(sqlite3_create_function_v2(db, "add_bias", 1, kUtf8Det, &bias, CustomScalarWithAux,
                                       nullptr, nullptr, [](void*) { ++scalar_destroyed; }),
            SQLITE_OK);
  ASSERT_EQ(
      sqlite3_create_function_v2(db, "my_agg", 1, SQLITE_UTF8, nullptr, nullptr, CustomAggStep,
                                 CustomAggFinal, [](void*) { ++agg_destroyed; }),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "boom", 0, SQLITE_UTF8, nullptr, CustomErrorFunc,
                                       nullptr, nullptr, nullptr),
            SQLITE_OK);

  int coll_calls = 0;
  ASSERT_EQ(sqlite3_create_collation_v2(db, "REV", SQLITE_UTF8, &coll_calls, ReverseCollation,
                                        [](void*) { ++coll_destroyed; }),
            SQLITE_OK);

  // Invalid callback combination still invokes xDestroy and returns SQLITE_MISUSE.
  static int bad_destroyed = 0;
  bad_destroyed = 0;
  EXPECT_EQ(
      sqlite3_create_function_v2(db, "bad_fn", 1, SQLITE_UTF8, nullptr, CustomScalarWithAux,
                                 CustomAggStep, CustomAggFinal, [](void*) { ++bad_destroyed; }),
      SQLITE_MISUSE);
  EXPECT_EQ(bad_destroyed, 1);

  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE nums(grp TEXT, x INT);"
                         "CREATE TABLE empty_t(x INT);"
                         "CREATE TABLE words(w TEXT COLLATE REV);"
                         "CREATE INDEX idx_words ON words(w COLLATE REV);"
                         "INSERT INTO nums VALUES ('a', 1), ('a', 2), ('a', NULL), ('b', 5);"
                         "INSERT INTO words VALUES ('apple'), ('cherry'), ('banana');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  // Scalar with user_data + auxdata + NULL.
  char** tbl = nullptr;
  int nrows = 0;
  int ncols = 0;
  ASSERT_EQ(
      sqlite3_get_table(db, "SELECT add_bias(5), add_bias(NULL);", &tbl, &nrows, &ncols, nullptr),
      SQLITE_OK);
  ASSERT_EQ(nrows, 1);
  EXPECT_STREQ(tbl[2], "112");  // 5 + bias(100) + aux(7)
  EXPECT_EQ(tbl[3], nullptr);
  sqlite3_free_table(tbl);

  // Custom aggregate across GROUP BY and 0-row table!
  ASSERT_EQ(sqlite3_get_table(db, "SELECT grp, my_agg(x) FROM nums GROUP BY grp ORDER BY grp;",
                              &tbl, &nrows, &ncols, nullptr),
            SQLITE_OK);
  ASSERT_EQ(nrows, 2);
  EXPECT_STREQ(tbl[2], "a");
  EXPECT_STREQ(tbl[3], "32");  // (1+2)*10 + 2
  EXPECT_STREQ(tbl[4], "b");
  EXPECT_STREQ(tbl[5], "51");  // 5*10 + 1
  sqlite3_free_table(tbl);

  ASSERT_EQ(sqlite3_get_table(db, "SELECT my_agg(x) FROM empty_t;", &tbl, &nrows, &ncols, nullptr),
            SQLITE_OK);
  ASSERT_EQ(nrows, 1);
  EXPECT_STREQ(tbl[1], "EMPTY");
  sqlite3_free_table(tbl);

  // Custom error propagation.
  char* errmsg = nullptr;
  EXPECT_EQ(sqlite3_exec(db, "SELECT boom();", nullptr, nullptr, &errmsg), SQLITE_CONSTRAINT);
  ASSERT_NE(errmsg, nullptr);
  EXPECT_NE(std::string{errmsg}.find("custom boom"), std::string::npos);
  sqlite3_free(errmsg);

  // Custom collation on ORDER BY and indexed lookup.
  ASSERT_EQ(sqlite3_get_table(db, "SELECT w FROM words ORDER BY w;", &tbl, &nrows, &ncols, nullptr),
            SQLITE_OK);
  ASSERT_EQ(nrows, 3);
  EXPECT_STREQ(tbl[1], "cherry");
  EXPECT_STREQ(tbl[2], "banana");
  EXPECT_STREQ(tbl[3], "apple");
  EXPECT_GT(coll_calls, 0);
  sqlite3_free_table(tbl);

  // Overriding custom scalar triggers old xDestroy and transparently recompiles prepared stmt!
  sqlite3_stmt* prepared = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT add_bias(10);", -1, &prepared, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(prepared), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int(prepared, 0), 117);
  ASSERT_EQ(sqlite3_reset(prepared), SQLITE_OK);

  int new_bias = 500;
  ASSERT_EQ(sqlite3_create_function_v2(db, "add_bias", 1, kUtf8Det, &new_bias, CustomScalarWithAux,
                                       nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_step(prepared), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int(prepared, 0), 517);
  EXPECT_EQ(scalar_destroyed, 1);
  ASSERT_EQ(sqlite3_finalize(prepared), SQLITE_OK);

  // Removing a built-in function disables it.
  ASSERT_EQ(sqlite3_create_function_v2(db, "abs", 1, SQLITE_UTF8, nullptr, nullptr, nullptr,
                                       nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_exec(db, "SELECT abs(-1);", nullptr, nullptr, nullptr), SQLITE_ERROR);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  EXPECT_EQ(agg_destroyed, 1);
  EXPECT_EQ(coll_destroyed, 1);
}

TEST(CApi, UtilitiesMemoryWalCheckpointAndExecAbort) {
  // Memory allocator + highwater tracking.
  const sqlite3_int64 before = sqlite3_memory_used();
  void* p = sqlite3_malloc(128);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(sqlite3_msize(p), 128U);
  EXPECT_GE(sqlite3_memory_used(), before + 128);
  EXPECT_GE(sqlite3_memory_highwater(0), before + 128);
  p = sqlite3_realloc(p, 256);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(sqlite3_msize(p), 256U);
  sqlite3_free(p);
  EXPECT_EQ(sqlite3_memory_used(), before);

  // String & SQL completeness utilities.
  EXPECT_EQ(sqlite3_stricmp("AbC", "abc"), 0);
  EXPECT_NE(sqlite3_stricmp("AbC", "abd"), 0);
  EXPECT_EQ(sqlite3_strnicmp("HelloWorld", "hELLOx", 5), 0);
  EXPECT_EQ(sqlite3_complete("SELECT 'a;b';"), 1);
  EXPECT_EQ(sqlite3_complete("SELECT 'a;b'"), 0);
  EXPECT_EQ(sqlite3_complete("CREATE TRIGGER tr AFTER INSERT ON t BEGIN INSERT INTO a VALUES(1);"),
            0);
  EXPECT_EQ(
      sqlite3_complete("CREATE TRIGGER tr AFTER INSERT ON t BEGIN INSERT INTO a VALUES(1); END;"),
      1);

  char* formatted = sqlite3_mprintf("SELECT %Q, %d, %q;", "it's", 42, "a'b");
  ASSERT_NE(formatted, nullptr);
  EXPECT_STREQ(formatted, "SELECT 'it''s', 42, a''b;");
  sqlite3_free(formatted);

  std::array<char, 32> buf{};
  EXPECT_STREQ(sqlite3_snprintf(static_cast<int>(buf.size()), buf.data(), "%s=%lld", "k", 99LL),
               "k=99");

  // WAL checkpoint via C API on a file database + exec callback abort + interrupt.
  const TempDbPath wal_db("wal_ckpt");
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(wal_db.path_str().c_str(), &db), SQLITE_OK);
  EXPECT_EQ(sqlite3_busy_timeout(db, 100), SQLITE_OK);
  EXPECT_EQ(sqlite3_wal_autocheckpoint(db, 1000), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "PRAGMA journal_mode = WAL;"
                         "CREATE TABLE t(x INT);"
                         "INSERT INTO t VALUES (1), (2), (3);",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  int log_frames = -1;
  int ckpt_frames = -1;
  EXPECT_EQ(
      sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_TRUNCATE, &log_frames, &ckpt_frames),
      SQLITE_OK);
  EXPECT_GE(log_frames, 0);
  EXPECT_EQ(ckpt_frames, log_frames);

  int callback_rows = 0;
  char* errmsg = nullptr;
  EXPECT_EQ(sqlite3_exec(
                db, "SELECT x FROM t;",
                [](void* arg, int, char**, char**) -> int {
                  ++(*static_cast<int*>(arg));
                  return 1;  // abort on first row
                },
                &callback_rows, &errmsg),
            SQLITE_ABORT);
  EXPECT_EQ(callback_rows, 1);
  ASSERT_NE(errmsg, nullptr);
  sqlite3_free(errmsg);

  sqlite3_interrupt(db);
  EXPECT_EQ(sqlite3_is_interrupted(db), 1);
  EXPECT_EQ(sqlite3_exec(db, "SELECT x FROM t;", nullptr, nullptr, nullptr), SQLITE_INTERRUPT);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(CApi, AdversarialReviewRegressions) {
  // C1: Dynamic `*` width/precision, `%s` NULL -> "", >128-byte doubles without truncation.
  {
    char* s1 = sqlite3_mprintf("%.*s|%s|%*d", 3, "hello", static_cast<const char*>(nullptr), 5, 42);
    ASSERT_NE(s1, nullptr);
    EXPECT_STREQ(s1, "hel||   42");
    sqlite3_free(s1);

    char* big = sqlite3_mprintf("%.0f", 1e150);
    ASSERT_NE(big, nullptr);
    EXPECT_GT(std::strlen(big), 140U);
    sqlite3_free(big);

    // Unified printf_core SQLite 3.54.1 parity: sign before zero-pad, commas, #0 hex,
    // %p/%#p, Inf/NaN, UTF-8 '!', negative dynamic precision, and bounded truncation freeing %z.
    char* sign_pad = sqlite3_mprintf("%08.2f", -3.5);
    ASSERT_NE(sign_pad, nullptr);
    EXPECT_STREQ(sign_pad, "-0003.50");
    sqlite3_free(sign_pad);

    char* parity = sqlite3_mprintf(
        "%,d|%,.2f|%#08x|%#p|%p|%f|%f|%f|%F", 1234567, 1234567.5, 255U,
        reinterpret_cast<void*>(std::uintptr_t{0x1234}), static_cast<void*>(nullptr),
        std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::quiet_NaN(), 1.5);
    ASSERT_NE(parity, nullptr);
    EXPECT_STREQ(parity, "1,234,567|1,234,567.50|0x000000ff|0x1234|0|Inf|-Inf|NaN|");
    sqlite3_free(parity);

    char* zero_prec = sqlite3_mprintf("%.0d|%.0x|%.*s|%.*d", 0, 0U, -3, "abcdef", -3, 5);
    ASSERT_NE(zero_prec, nullptr);
    EXPECT_STREQ(zero_prec, "0|0|abc|005");
    sqlite3_free(zero_prec);

    char* utf8_bang =
        sqlite3_mprintf("%!5s|%!5.2s", "\xC3\xA9\xC3\xA9", "\xC3\xA9\xC3\xA9\xC3\xA9");
    ASSERT_NE(utf8_bang, nullptr);
    EXPECT_STREQ(utf8_bang, "   \xC3\xA9\xC3\xA9|   \xC3\xA9\xC3\xA9");
    sqlite3_free(utf8_bang);

    const sqlite3_int64 mem_before = sqlite3_memory_used();
    char* owned_direct = sqlite3_mprintf("owned_value");
    ASSERT_NE(owned_direct, nullptr);
    char* from_z = sqlite3_mprintf("[%z]", owned_direct);
    ASSERT_NE(from_z, nullptr);
    EXPECT_STREQ(from_z, "[owned_value]");
    sqlite3_free(from_z);
    EXPECT_EQ(sqlite3_memory_used(), mem_before);

    std::array<char, 16> small_buf{};
    char* owned_z = sqlite3_mprintf("freed_even_after_truncation");
    ASSERT_NE(owned_z, nullptr);
    EXPECT_STREQ(sqlite3_snprintf(static_cast<int>(small_buf.size()), small_buf.data(),
                                  "%99999999d%z", 42, owned_z),
                 "               ");
    EXPECT_EQ(sqlite3_memory_used(), mem_before);

    EXPECT_STREQ(
        sqlite3_snprintf(static_cast<int>(small_buf.size()), small_buf.data(), "%.99999999c", 'x'),
        "xxxxxxxxxxxxxxx");
    EXPECT_STREQ(
        sqlite3_snprintf(static_cast<int>(small_buf.size()), small_buf.data(), "%,.99999999d", 5),
        "0,000,000,000,0");
    EXPECT_STREQ(
        sqlite3_snprintf(static_cast<int>(small_buf.size()), small_buf.data(), "%,100.1000d", 5),
        "0,000,000,000,0");
    EXPECT_STREQ(sqlite3_snprintf(static_cast<int>(small_buf.size()), small_buf.data(),
                                  "%,100.99999999d", 5),
                 "0,000,000,000,0");
    std::array<char, 8> tiny_q{};
    EXPECT_STREQ(sqlite3_snprintf(static_cast<int>(tiny_q.size()), tiny_q.data(), "%Q", "a'b'c'd"),
                 "'a''b''");
    EXPECT_STREQ(
        sqlite3_snprintf(static_cast<int>(tiny_q.size()), tiny_q.data(), "%20Q", "a'b'c'd'e'f'g"),
        "'a''b''");
    EXPECT_STREQ(
        sqlite3_snprintf(static_cast<int>(tiny_q.size()), tiny_q.data(), "%14Q", "a'b'c'd"),
        "  'a''b");

    char* intmax_res =
        sqlite3_mprintf("%jd|%td", std::intmax_t{1234567890123LL}, std::ptrdiff_t{-42});
    ASSERT_NE(intmax_res, nullptr);
    EXPECT_STREQ(intmax_res, "1234567890123|-42");
    sqlite3_free(intmax_res);
  }

  // C2: sqlite3_close_v2(db) inside sqlite3_exec callback must not UAF when exec exits.
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    EXPECT_EQ(sqlite3_exec(
                  db, "SELECT 1; SELECT 2;",
                  [](void* arg, int, char**, char**) -> int {
                    auto* target = static_cast<sqlite3*>(arg);
                    EXPECT_EQ(sqlite3_close_v2(target), SQLITE_OK);
                    return 0;
                  },
                  db, nullptr),
              SQLITE_OK);
    // db was destroyed cleanly when sqlite3_exec returned (ASan/LSan verifies 0 UAF & 0 leaks).
  }

  // C5: Custom functions and collations propagate to views (PRAGMA table_info), ALTER TABLE,
  // triggers, UPSERT/RETURNING, and foreign keys!
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    int bias = 10;
    constexpr int kUtf8Det = static_cast<int>(static_cast<unsigned>(SQLITE_UTF8) |
                                              static_cast<unsigned>(SQLITE_DETERMINISTIC));
    ASSERT_EQ(sqlite3_create_function_v2(db, "plus_ten", 1, kUtf8Det, &bias, CustomScalarWithAux,
                                         nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(
        sqlite3_create_collation_v2(db, "REV", SQLITE_UTF8, nullptr, ReverseCollation, nullptr),
        SQLITE_OK);

    ASSERT_EQ(sqlite3_exec(db,
                           "PRAGMA foreign_keys = ON;"
                           "CREATE TABLE p(k TEXT PRIMARY KEY COLLATE REV);"
                           "CREATE TABLE c(id INTEGER PRIMARY KEY, pk TEXT REFERENCES p(k), v INT);"
                           "CREATE VIEW v AS SELECT plus_ten(v) AS pv FROM c;"
                           "CREATE TABLE log(msg TEXT);"
                           "CREATE TRIGGER tr AFTER INSERT ON c BEGIN "
                           "  INSERT INTO log VALUES (CAST(plus_ten(NEW.v) AS TEXT)); "
                           "END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    // PRAGMA table_info(v) binds view using custom function plus_ten().
    char** tbl = nullptr;
    int nrows = 0;
    int ncols = 0;
    ASSERT_EQ(sqlite3_get_table(db, "PRAGMA table_info(v);", &tbl, &nrows, &ncols, nullptr),
              SQLITE_OK);
    EXPECT_EQ(nrows, 1);
    EXPECT_STREQ(tbl[ncols + 1], "pv");
    sqlite3_free_table(tbl);

    // ALTER TABLE revalidates views & triggers with custom function & collation.
    ASSERT_EQ(sqlite3_exec(db, "ALTER TABLE c ADD COLUMN extra INT DEFAULT 0;", nullptr, nullptr,
                           nullptr),
              SQLITE_OK);

    // Trigger + FK + RETURNING with custom function!
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO p VALUES ('abc');", nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_get_table(
                  db, "INSERT INTO c(id, pk, v) VALUES (1, 'abc', 3) RETURNING plus_ten(v);", &tbl,
                  &nrows, &ncols, nullptr),
              SQLITE_OK);
    ASSERT_EQ(nrows, 1);
    EXPECT_STREQ(tbl[1], "20");  // 3 + bias(10) + aux(7)
    sqlite3_free_table(tbl);

    ASSERT_EQ(sqlite3_get_table(db, "SELECT msg FROM log;", &tbl, &nrows, &ncols, nullptr),
              SQLITE_OK);
    ASSERT_EQ(nrows, 1);
    EXPECT_STREQ(tbl[1], "20");
    sqlite3_free_table(tbl);

    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // C6: Non-window custom aggregate is rejected in OVER (...).
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_create_function_v2(db, "my_agg", 1, SQLITE_UTF8, nullptr, nullptr,
                                         CustomAggStep, CustomAggFinal, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(x INT); INSERT INTO t VALUES (1), (2);", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);
    char* errmsg = nullptr;
    EXPECT_EQ(
        sqlite3_exec(db, "SELECT my_agg(x) OVER (ORDER BY x) FROM t;", nullptr, nullptr, &errmsg),
        SQLITE_ERROR);
    ASSERT_NE(errmsg, nullptr);
    EXPECT_NE(std::string{errmsg}.find("window function"), std::string::npos);
    sqlite3_free(errmsg);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // H3: sqlite3_clear_bindings() after constraint error + reset does NOT wipe newly bound value;
  // and clear_bindings() while busy (SQLITE_ROW) takes effect on next execution after reset.
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE u(x INT UNIQUE); INSERT INTO u VALUES (1);", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);
    sqlite3_stmt* ins = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "INSERT INTO u VALUES (?1);", -1, &ins, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_bind_int(ins, 1, 1), SQLITE_OK);
    EXPECT_EQ(sqlite3_step(ins), SQLITE_CONSTRAINT);
    EXPECT_EQ(sqlite3_clear_bindings(ins), SQLITE_OK);
    EXPECT_EQ(sqlite3_reset(ins), SQLITE_CONSTRAINT);
    EXPECT_EQ(sqlite3_bind_int(ins, 1, 2), SQLITE_OK);
    EXPECT_EQ(sqlite3_step(ins), SQLITE_DONE);
    EXPECT_EQ(sqlite3_finalize(ins), SQLITE_OK);

    sqlite3_stmt* sel = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT ?1 UNION ALL SELECT ?1;", -1, &sel, nullptr),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_bind_int(sel, 1, 42), SQLITE_OK);
    EXPECT_EQ(sqlite3_step(sel), SQLITE_ROW);
    EXPECT_EQ(sqlite3_clear_bindings(sel), SQLITE_OK);
    EXPECT_EQ(sqlite3_step(sel), SQLITE_ROW);
    EXPECT_EQ(sqlite3_reset(sel), SQLITE_OK);
    EXPECT_EQ(sqlite3_step(sel), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_type(sel, 0), SQLITE_NULL);
    EXPECT_EQ(sqlite3_finalize(sel), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // H4: Transparent schema recompilation updates sqlite3_column_count / sqlite3_column_name!
  {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(a INT);", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT * FROM t;", -1, &stmt, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_column_count(stmt), 1);
    EXPECT_STREQ(sqlite3_column_name(stmt, 0), "a");
    ASSERT_EQ(sqlite3_exec(db, "ALTER TABLE t ADD COLUMN b TEXT; INSERT INTO t VALUES (7, 'ok');",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_count(stmt), 2);
    EXPECT_STREQ(sqlite3_column_name(stmt, 1), "b");
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1)), "ok");
    EXPECT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }

  // H5: Overriding varargs built-in min(-1) works, and H7: sqlite3_complete DFA edge cases!
  {
    EXPECT_EQ(sqlite3_complete("CREATE TABLE trigger(begin INT);"), 1);
    EXPECT_EQ(sqlite3_complete("CREATE TRIGGER tr AFTER INSERT ON t BEGIN SELECT CASE WHEN 1 THEN "
                               "2 END;"),
              0);
    EXPECT_EQ(sqlite3_complete("CREATE TRIGGER tr AFTER INSERT ON t BEGIN SELECT CASE WHEN 1 THEN "
                               "2 END; END;"),
              1);

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_create_function_v2(
                  db, "min", -1, SQLITE_UTF8, nullptr,
                  [](sqlite3_context* ctx, int argc, sqlite3_value**) {
                    sqlite3_result_int(ctx, 777 + argc);
                  },
                  nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_stmt* s = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT min(1, 2, 3);", -1, &s, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(s), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(s, 0), 780);
    EXPECT_EQ(sqlite3_finalize(s), SQLITE_OK);

    // M1 & M2 & M3 & M4: URI open, unknown zVfs, bind_blob NULL/-1, stmt_readonly wal_checkpoint,
    // parameterless bind -> SQLITE_RANGE, create_function UTF-16 accepted & invalid encoding ->
    // MISUSE.
    constexpr int kOpenRwCreate = static_cast<int>(static_cast<unsigned>(SQLITE_OPEN_READWRITE) |
                                                   static_cast<unsigned>(SQLITE_OPEN_CREATE));
    constexpr int kOpenRwCreateUri = static_cast<int>(static_cast<unsigned>(kOpenRwCreate) |
                                                      static_cast<unsigned>(SQLITE_OPEN_URI));
    sqlite3* uri_db = nullptr;
    EXPECT_EQ(sqlite3_open_v2("file::memory:?mode=memory", &uri_db, kOpenRwCreateUri, nullptr),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_close(uri_db), SQLITE_OK);

    sqlite3* bad_vfs = nullptr;
    EXPECT_EQ(sqlite3_open_v2(":memory:", &bad_vfs, kOpenRwCreate, "no_such_vfs"), SQLITE_ERROR);
    EXPECT_EQ(sqlite3_close(bad_vfs), SQLITE_OK);

    // UTF-16 function registration succeeds; invalid encoding bits (0x06) return SQLITE_MISUSE.
    EXPECT_EQ(sqlite3_create_function_v2(db, "u16", 1, SQLITE_UTF16LE, nullptr, CustomErrorFunc,
                                         nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(sqlite3_create_function_v2(db, "bad_enc", 1, 0x06, nullptr, CustomErrorFunc, nullptr,
                                         nullptr, nullptr),
              SQLITE_MISUSE);

    sqlite3_stmt* pr = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "PRAGMA wal_checkpoint;", -1, &pr, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_stmt_readonly(pr), 0);
    EXPECT_EQ(sqlite3_bind_int(pr, 1, 5), SQLITE_RANGE);
    EXPECT_EQ(sqlite3_finalize(pr), SQLITE_OK);

    sqlite3_stmt* b = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT ?1;", -1, &b, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_bind_blob(b, 1, nullptr, -1, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_bind_blob(b, 1, "x", -1, nullptr), SQLITE_TOOBIG);
    EXPECT_EQ(sqlite3_finalize(b), SQLITE_OK);

    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  }
}

struct CVtabTestStore {
  std::vector<std::pair<sqlite3_int64, std::string>> rows{};
  std::vector<std::pair<sqlite3_int64, std::string>> backup{};
  sqlite3_int64 next_rowid = 1;
  int module_destroyed = 0;
  int vtab_destroyed = 0;
  int last_conflict_mode = 0;
  int filter_eq_hits = 0;
};

struct CVtabHandle {
  sqlite3_vtab base{};
  CVtabTestStore* store = nullptr;
  sqlite3* db = nullptr;
};

struct CVtabCursorHandle {
  sqlite3_vtab_cursor base{};
  std::vector<std::pair<sqlite3_int64, std::string>> snapshot{};
  std::size_t pos = 0U;
};

int TestVtabConnect(sqlite3* db, void* pAux, int, const char* const*, sqlite3_vtab** ppVTab,
                    char**) {
  if (const int rc = sqlite3_declare_vtab(db, "CREATE TABLE x(label TEXT)"); rc != SQLITE_OK) {
    return rc;
  }
  auto* v = new CVtabHandle();
  v->store = static_cast<CVtabTestStore*>(pAux);
  v->db = db;
  *ppVTab = &v->base;
  return SQLITE_OK;
}

int TestVtabBestIndex(sqlite3_vtab*, sqlite3_index_info* info) {
  for (int i = 0; i < info->nConstraint; ++i) {
    if (info->aConstraint[i].usable && info->aConstraint[i].iColumn == 0 &&
        info->aConstraint[i].op == SQLITE_INDEX_CONSTRAINT_EQ) {
      info->idxNum = 1;
      info->idxStr = sqlite3_mprintf("eq_label");
      info->needToFreeIdxStr = 1;
      info->aConstraintUsage[i].argvIndex = 1;
      info->estimatedCost = 5.0;
      info->estimatedRows = 1;
      return SQLITE_OK;
    }
  }
  info->idxNum = 0;
  return SQLITE_OK;
}

int TestVtabDisconnect(sqlite3_vtab* pVTab) {
  delete reinterpret_cast<CVtabHandle*>(pVTab);
  return SQLITE_OK;
}

int TestVtabDestroy(sqlite3_vtab* pVTab) {  // NOLINT(misc-const-correctness)
  const auto* v = reinterpret_cast<const CVtabHandle*>(pVTab);
  if (v->store != nullptr) {
    ++v->store->vtab_destroyed;
    v->store->rows.clear();
  }
  delete v;
  return SQLITE_OK;
}

int TestVtabOpen(sqlite3_vtab*, sqlite3_vtab_cursor** ppCursor) {
  auto* c = new CVtabCursorHandle();
  *ppCursor = &c->base;
  return SQLITE_OK;
}

int TestVtabClose(sqlite3_vtab_cursor* pCursor) {
  delete reinterpret_cast<CVtabCursorHandle*>(pCursor);
  return SQLITE_OK;
}

int TestVtabFilter(sqlite3_vtab_cursor* pCursor, int idxNum, const char* idxStr, int argc,
                   sqlite3_value** argv) {  // NOLINT(misc-const-correctness)
  auto* c = reinterpret_cast<CVtabCursorHandle*>(pCursor);
  const auto* v = reinterpret_cast<const CVtabHandle*>(pCursor->pVtab);
  c->snapshot.clear();
  c->pos = 0U;
  std::string wanted;
  bool filter_eq = false;
  if (idxNum == 1 && idxStr != nullptr && std::strcmp(idxStr, "eq_label") == 0 && argc == 1) {
    filter_eq = true;
    ++v->store->filter_eq_hits;
    const unsigned char* txt = sqlite3_value_text(argv[0]);
    if (txt != nullptr) {
      wanted.assign(reinterpret_cast<const char*>(txt));
    }
  }
  for (const auto& entry : v->store->rows) {
    if (filter_eq && entry.second != wanted) {
      continue;
    }
    c->snapshot.push_back(entry);
  }
  return SQLITE_OK;
}

int TestVtabNext(sqlite3_vtab_cursor* pCursor) {
  auto* c = reinterpret_cast<CVtabCursorHandle*>(pCursor);
  ++c->pos;
  return SQLITE_OK;
}

int TestVtabEof(sqlite3_vtab_cursor* pCursor) {  // NOLINT(misc-const-correctness)
  const auto* c = reinterpret_cast<const CVtabCursorHandle*>(pCursor);
  return c->pos >= c->snapshot.size() ? 1 : 0;
}

int TestVtabColumn(sqlite3_vtab_cursor* pCursor,  // NOLINT(misc-const-correctness)
                   sqlite3_context* ctx, int iCol) {
  const auto* c = reinterpret_cast<const CVtabCursorHandle*>(pCursor);
  if (iCol == 0) {
    const std::string& label = c->snapshot[c->pos].second;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    sqlite3_result_text(ctx, label.c_str(), static_cast<int>(label.size()), SQLITE_TRANSIENT);
  } else {
    sqlite3_result_null(ctx);
  }
  return SQLITE_OK;
}

int TestVtabRowid(sqlite3_vtab_cursor* pCursor,  // NOLINT(misc-const-correctness)
                  sqlite3_int64* pRowid) {
  const auto* c = reinterpret_cast<const CVtabCursorHandle*>(pCursor);
  *pRowid = c->snapshot[c->pos].first;
  return SQLITE_OK;
}

int TestVtabUpdate(sqlite3_vtab* pVTab,  // NOLINT(misc-const-correctness)
                   int argc,
                   sqlite3_value** argv,  // NOLINT(misc-const-correctness)
                   sqlite3_int64* pRowid) {
  const auto* v = reinterpret_cast<const CVtabHandle*>(pVTab);
  v->store->last_conflict_mode = sqlite3_vtab_on_conflict(v->db);
  if (argc == 1) {
    const sqlite3_int64 rid = sqlite3_value_int64(argv[0]);
    std::erase_if(v->store->rows, [rid](const auto& p) { return p.first == rid; });
    return SQLITE_OK;
  }
  const unsigned char* txt = sqlite3_value_text(argv[2]);
  const std::string label = txt != nullptr ? std::string{reinterpret_cast<const char*>(txt)} : "";
  if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
    const sqlite3_int64 rid = sqlite3_value_type(argv[1]) == SQLITE_NULL
                                  ? v->store->next_rowid++
                                  : sqlite3_value_int64(argv[1]);
    v->store->rows.emplace_back(rid, label);
    *pRowid = rid;
    return SQLITE_OK;
  }
  const sqlite3_int64 old_rid = sqlite3_value_int64(argv[0]);
  for (auto& entry : v->store->rows) {
    if (entry.first == old_rid) {
      entry.second = label;
      break;
    }
  }
  return SQLITE_OK;
}

int TestVtabBegin(sqlite3_vtab* pVTab) {  // NOLINT(misc-const-correctness)
  const auto* v = reinterpret_cast<const CVtabHandle*>(pVTab);
  v->store->backup = v->store->rows;
  return SQLITE_OK;
}

int TestVtabRollback(sqlite3_vtab* pVTab) {  // NOLINT(misc-const-correctness)
  const auto* v = reinterpret_cast<const CVtabHandle*>(pVTab);
  v->store->rows = v->store->backup;
  return SQLITE_OK;
}

void TestVtabModuleDestroy(void* pAux) {
  auto* store = static_cast<CVtabTestStore*>(pAux);
  ++store->module_destroyed;
}

TEST(CApi, VirtualTableModuleCreateBestIndexUpdateTransactionsAndDrop) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);

  // Built-in generate_series works out of the box via C API.
  {
    char** tbl = nullptr;
    int nrows = 0;
    int ncols = 0;
    ASSERT_EQ(sqlite3_get_table(db, "SELECT value FROM generate_series(2, 8, 3);", &tbl, &nrows,
                                &ncols, nullptr),
              SQLITE_OK);
    ASSERT_EQ(nrows, 3);
    EXPECT_STREQ(tbl[1], "2");
    EXPECT_STREQ(tbl[2], "5");
    EXPECT_STREQ(tbl[3], "8");
    sqlite3_free_table(tbl);
  }

  CVtabTestStore store;
  sqlite3_module mod{};
  mod.iVersion = 1;
  mod.xCreate = TestVtabConnect;
  mod.xConnect = TestVtabConnect;
  mod.xBestIndex = TestVtabBestIndex;
  mod.xDisconnect = TestVtabDisconnect;
  mod.xDestroy = TestVtabDestroy;
  mod.xOpen = TestVtabOpen;
  mod.xClose = TestVtabClose;
  mod.xFilter = TestVtabFilter;
  mod.xNext = TestVtabNext;
  mod.xEof = TestVtabEof;
  mod.xColumn = TestVtabColumn;
  mod.xRowid = TestVtabRowid;
  mod.xUpdate = TestVtabUpdate;
  mod.xBegin = TestVtabBegin;
  mod.xRollback = TestVtabRollback;

  ASSERT_EQ(sqlite3_create_module_v2(db, "c_items", &mod, &store, TestVtabModuleDestroy),
            SQLITE_OK);
  ASSERT_EQ(
      sqlite3_exec(db, "CREATE VIRTUAL TABLE items USING c_items;", nullptr, nullptr, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "INSERT OR REPLACE INTO items VALUES ('one'), ('two');", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(store.last_conflict_mode, SQLITE_REPLACE);

  {
    char** tbl = nullptr;
    int nrows = 0;
    int ncols = 0;
    ASSERT_EQ(sqlite3_get_table(db, "SELECT rowid, label FROM items WHERE label = 'two';", &tbl,
                                &nrows, &ncols, nullptr),
              SQLITE_OK);
    ASSERT_EQ(nrows, 1);
    EXPECT_STREQ(tbl[2], "2");
    EXPECT_STREQ(tbl[3], "two");
    EXPECT_GT(store.filter_eq_hits, 0);
    sqlite3_free_table(tbl);
  }

  ASSERT_EQ(sqlite3_exec(db, "UPDATE items SET label = 'TWO' WHERE label = 'two';", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "BEGIN; DELETE FROM items; ROLLBACK;", nullptr, nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(store.rows.size(), 2U);

  // C2: DROP TABLE while a cursor is open on items must fail with SQLITE_LOCKED (no UAF!).
  {
    sqlite3_stmt* open_stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT label FROM items;", -1, &open_stmt, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(open_stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_exec(db, "DROP TABLE items;", nullptr, nullptr, nullptr), SQLITE_LOCKED);
    EXPECT_EQ(store.vtab_destroyed, 0);
    EXPECT_EQ(sqlite3_step(open_stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_finalize(open_stmt), SQLITE_OK);
  }

  // C6: Module with xCreate == xConnect requiring arguments must register cleanly without
  // failing on 0-arg eager xConnect!
  {
    sqlite3_module req_arg_mod = mod;
    req_arg_mod.xCreate = [](sqlite3* d, void* aux, int argc, const char* const*, sqlite3_vtab** pp,
                             char**) -> int {
      if (argc < 4) {
        return SQLITE_ERROR;
      }
      if (const int rc = sqlite3_declare_vtab(d, "CREATE TABLE x(label TEXT)"); rc != SQLITE_OK) {
        return rc;
      }
      // C1: Allocate with garbage bytes to verify engine zeroes zErrMsg & nRef.
      auto* raw = static_cast<CVtabHandle*>(sqlite3_malloc(static_cast<int>(sizeof(CVtabHandle))));
      std::memset(static_cast<void*>(raw), 0xAB, sizeof(CVtabHandle));
      raw->store = static_cast<CVtabTestStore*>(aux);
      raw->db = d;
      *pp = &raw->base;
      return SQLITE_OK;
    };
    req_arg_mod.xConnect = req_arg_mod.xCreate;
    req_arg_mod.xDisconnect = [](sqlite3_vtab* v) -> int {
      sqlite3_free(v);
      return SQLITE_OK;
    };
    req_arg_mod.xDestroy = req_arg_mod.xDisconnect;
    ASSERT_EQ(sqlite3_create_module_v2(db, "req_arg", &req_arg_mod, &store, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE VIRTUAL TABLE ra USING req_arg(my_arg);", nullptr, nullptr,
                           nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "DROP TABLE ra;", nullptr, nullptr, nullptr), SQLITE_OK);
  }

  // M2: SQLITE_PREPARE_NO_VTAB must reject virtual table / TVF references cleanly.
  {
    sqlite3_stmt* blocked = nullptr;
    EXPECT_NE(sqlite3_prepare_v3(db, "SELECT value FROM generate_series(1, 3);", -1,
                                 SQLITE_PREPARE_NO_VTAB, &blocked, nullptr),
              SQLITE_OK);
    EXPECT_EQ(blocked, nullptr);
    EXPECT_NE(sqlite3_prepare_v3(db, "SELECT * FROM items;", -1, SQLITE_PREPARE_NO_VTAB, &blocked,
                                 nullptr),
              SQLITE_OK);
    EXPECT_EQ(blocked, nullptr);
    EXPECT_NE(sqlite3_prepare_v3(db, "INSERT INTO items VALUES ('x');", -1, SQLITE_PREPARE_NO_VTAB,
                                 &blocked, nullptr),
              SQLITE_OK);
    EXPECT_EQ(blocked, nullptr);
  }

  ASSERT_EQ(sqlite3_exec(db, "DROP TABLE items;", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_EQ(store.vtab_destroyed, 1);

  // Verify built-in JSON1 functions, -> / ->> operators, and json_each / json_tree via C API.
  {
    std::vector<std::string> out;
    const auto cb = [](void* arg, int argc, char** argv, char**) -> int {
      auto* vec = static_cast<std::vector<std::string>*>(arg);
      std::string row;
      for (int i = 0; i < argc; ++i) {
        if (i > 0) {
          row.push_back('|');
        }
        row.append(argv[i] != nullptr ? argv[i] : "NULL");
      }
      vec->push_back(std::move(row));
      return 0;
    };
    ASSERT_EQ(sqlite3_exec(db,
                           R"(SELECT '{"a":{"b":[10,20]}}' -> 'a' -> 'b' ->> 1,
                            json_group_array(value) FROM json_each('[1,2,3]');)",
                           cb, &out, nullptr),
              SQLITE_OK);
    ASSERT_EQ(out.size(), 1U);
    EXPECT_EQ(out[0], "20|[1,2,3]");
  }

  // Drop all modules except generate_series -> invokes TestVtabModuleDestroy.
  std::array<const char*, 2> keep = {"generate_series", nullptr};
  ASSERT_EQ(sqlite3_drop_modules(db, keep.data()), SQLITE_OK);
  EXPECT_EQ(store.module_destroyed, 1);
  EXPECT_EQ(sqlite3_exec(db, "SELECT value FROM generate_series(1, 2);", nullptr, nullptr, nullptr),
            SQLITE_OK);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, TxnStateExpandedSqlExplainKeywordsCompileOptionsAndDbConfig) {
  // Compile options & keywords (stateless APIs).
  EXPECT_EQ(sqlite3_compileoption_used("ENABLE_FTS5"), 1);
  EXPECT_EQ(sqlite3_compileoption_used("SQLITE_ENABLE_JSON1"), 1);
  EXPECT_EQ(sqlite3_compileoption_used("sqlite_enable_rtree"), 1);
  EXPECT_EQ(sqlite3_compileoption_used("THREADSAFE"), 1);
  EXPECT_EQ(sqlite3_compileoption_used("THREADSAFE=1"), 1);
  EXPECT_EQ(sqlite3_compileoption_used("NO_SUCH_OPT"), 0);
  EXPECT_EQ(sqlite3_compileoption_used(nullptr), 0);
  EXPECT_NE(sqlite3_compileoption_get(0), nullptr);
  EXPECT_EQ(sqlite3_compileoption_get(-1), nullptr);
  EXPECT_EQ(sqlite3_compileoption_get(999), nullptr);

  const int kw_count = sqlite3_keyword_count();
  EXPECT_GT(kw_count, 100);
  const char* kw_name = nullptr;
  int kw_len = 0;
  ASSERT_EQ(sqlite3_keyword_name(0, &kw_name, &kw_len), SQLITE_OK);
  EXPECT_NE(kw_name, nullptr);
  EXPECT_GT(kw_len, 0);
  EXPECT_EQ(sqlite3_keyword_check(kw_name, kw_len), 1);
  EXPECT_EQ(sqlite3_keyword_check("select", 6), 1);
  EXPECT_EQ(sqlite3_keyword_check("not_a_kw", 8), 0);
  EXPECT_EQ(sqlite3_keyword_check(nullptr, 5), 0);
  EXPECT_EQ(sqlite3_keyword_check("SELECT", 0), 0);
  EXPECT_EQ(sqlite3_keyword_name(-1, &kw_name, &kw_len), SQLITE_ERROR);
  EXPECT_EQ(sqlite3_keyword_name(kw_count, &kw_name, &kw_len), SQLITE_ERROR);

  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT);", nullptr, nullptr,
                         nullptr),
            SQLITE_OK);

  // temp schema metadata in sqlite3_db_readonly / sqlite3_db_filename.
  EXPECT_EQ(sqlite3_db_readonly(db, "main"), 0);
  EXPECT_EQ(sqlite3_db_readonly(db, "temp"), 0);
  EXPECT_EQ(sqlite3_db_readonly(db, "unknown"), -1);
  EXPECT_STREQ(sqlite3_db_filename(db, "temp"), "");
  EXPECT_EQ(sqlite3_db_filename(db, "unknown"), nullptr);

  // sqlite3_set_last_insert_rowid.
  sqlite3_set_last_insert_rowid(db, 123456789LL);
  EXPECT_EQ(sqlite3_last_insert_rowid(db), 123456789LL);
  sqlite3_set_last_insert_rowid(nullptr, 99);

  // sqlite3_txn_state transitions: NONE -> READ -> WRITE -> NONE.
  EXPECT_EQ(sqlite3_txn_state(nullptr, "main"), -1);
  EXPECT_EQ(sqlite3_txn_state(db, "unknown"), -1);
  EXPECT_EQ(sqlite3_txn_state(db, "main"), SQLITE_TXN_NONE);
  EXPECT_EQ(sqlite3_txn_state(db, nullptr), SQLITE_TXN_NONE);

  ASSERT_EQ(sqlite3_exec(db, "BEGIN DEFERRED;", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_txn_state(db, "main"), SQLITE_TXN_NONE);
  ASSERT_EQ(sqlite3_exec(db, "SELECT count(*) FROM t;", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_txn_state(db, "main"), SQLITE_TXN_READ);
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO t VALUES (1, 'a');", nullptr, nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_txn_state(db, "main"), SQLITE_TXN_WRITE);
  EXPECT_EQ(sqlite3_txn_state(db, nullptr), SQLITE_TXN_WRITE);
  ASSERT_EQ(sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_txn_state(db, "main"), SQLITE_TXN_NONE);

  // sqlite3_db_config(SQLITE_DBCONFIG_ENABLE_FKEY).
  int fk_state = -1;
  EXPECT_EQ(sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_FKEY, -1, &fk_state), SQLITE_OK);
  EXPECT_EQ(fk_state, 0);
  EXPECT_EQ(sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_FKEY, 1, &fk_state), SQLITE_OK);
  EXPECT_EQ(fk_state, 1);
  EXPECT_EQ(sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_FKEY, 0, &fk_state), SQLITE_OK);
  EXPECT_EQ(fk_state, 0);
  EXPECT_EQ(sqlite3_db_config(db, 999999, 0, &fk_state), SQLITE_ERROR);

  // sqlite3_expanded_sql with ?, ?N, :name, quotes, blobs, reals, NULL, string/comment
  // preservation.
  {
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT 'literal ?1', /* comment ? */ ?, ?2, :tag, ?4, ?5 FROM t WHERE id = ?1;";
    ASSERT_EQ(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_stmt_isexplain(stmt), 0);
    EXPECT_EQ(sqlite3_stmt_isexplain(nullptr), 0);

    ASSERT_EQ(sqlite3_bind_int64(stmt, 1, 42), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(stmt, 2, "O'Reilly", -1, SQLITE_STATIC), SQLITE_OK);
    const int tag_idx = sqlite3_bind_parameter_index(stmt, ":tag");
    ASSERT_GT(tag_idx, 0);
    ASSERT_EQ(sqlite3_bind_double(stmt, tag_idx, 3.5), SQLITE_OK);
    constexpr std::array<unsigned char, 3> blob_bytes = {0xDE, 0xAD, 0x0F};
    ASSERT_EQ(sqlite3_bind_blob(stmt, 4, blob_bytes.data(), 3, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_null(stmt, 5), SQLITE_OK);

    char* expanded = sqlite3_expanded_sql(stmt);
    ASSERT_NE(expanded, nullptr);
    EXPECT_STREQ(expanded,
                 "SELECT 'literal ?1', /* comment ? */ 42, 'O''Reilly', 3.5, X'DEAD0F', NULL FROM "
                 "t WHERE id = 42;");
    sqlite3_free(expanded);

    ASSERT_EQ(sqlite3_clear_bindings(stmt), SQLITE_OK);
    char* cleared = sqlite3_expanded_sql(stmt);
    ASSERT_NE(cleared, nullptr);
    EXPECT_STREQ(cleared,
                 "SELECT 'literal ?1', /* comment ? */ NULL, NULL, NULL, NULL, NULL FROM t WHERE "
                 "id = NULL;");
    sqlite3_free(cleared);
    EXPECT_EQ(sqlite3_expanded_sql(nullptr), nullptr);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
  }

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, LazyStatementMetadataAndPooledStatementReuse) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, val INT);", nullptr, nullptr,
                         nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO t VALUES(1, 10), (2, 20);", nullptr, nullptr, nullptr),
            SQLITE_OK);

  // Repeated prepare/step/finalize without touching metadata exercises lazy population + pool.
  for (int i = 1; i <= 10; ++i) {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT val FROM t WHERE id = :id;", -1, &st, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int(st, 1, (i % 2) + 1), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(st, 0), ((i % 2) + 1) * 10);
    ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }

  // Pooled statement must return fresh lazy sql/column/param metadata and refresh after ALTER.
  sqlite3_stmt* st = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT * FROM t WHERE id = :id;", -1, &st, nullptr), SQLITE_OK);
  EXPECT_STREQ(sqlite3_sql(st), "SELECT * FROM t WHERE id = :id;");
  EXPECT_EQ(sqlite3_column_count(st), 2);
  EXPECT_STREQ(sqlite3_column_name(st, 0), "id");
  EXPECT_STREQ(sqlite3_column_name(st, 1), "val");
  EXPECT_STREQ(sqlite3_column_decltype(st, 1), "INT");
  EXPECT_EQ(sqlite3_bind_parameter_count(st), 1);
  EXPECT_STREQ(sqlite3_bind_parameter_name(st, 1), ":id");
  EXPECT_EQ(sqlite3_bind_parameter_index(st, ":id"), 1);

  ASSERT_EQ(sqlite3_exec(db, "ALTER TABLE t ADD COLUMN tag TEXT DEFAULT 'ok';", nullptr, nullptr,
                         nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_int(st, 1, 1), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_count(st), 3);
  EXPECT_STREQ(sqlite3_column_name(st, 2), "tag");
  EXPECT_STREQ(sqlite3_column_decltype(st, 2), "TEXT");
  ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, TextBindAndColumnZeroAllocFastPath) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, s TEXT, b BLOB);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);

  static int g_dtor_count = 0;
  g_dtor_count = 0;
  auto counting_dtor = [](void*) { ++g_dtor_count; };

  sqlite3_stmt* ins = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "INSERT INTO t VALUES(?1, ?2, ?3);", -1, &ins, nullptr),
            SQLITE_OK);
  // Row 1: long text (48 bytes)
  const std::string long_txt(48, 'X');
  ASSERT_EQ(sqlite3_bind_int64(ins, 1, 1), SQLITE_OK);
  ASSERT_EQ(
      sqlite3_bind_text(ins, 2, long_txt.data(), static_cast<int>(long_txt.size()), counting_dtor),
      SQLITE_OK);
  EXPECT_EQ(g_dtor_count, 1);
  constexpr std::array<unsigned char, 4> blob1 = {0x01, 0x00, 0xFE, 0xFF};
  ASSERT_EQ(sqlite3_bind_blob(ins, 3, blob1.data(), 4, SQLITE_STATIC), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
  ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);

  // Row 2: shorter text after long text (exercises NUL refresh on retained buffer reuse)
  ASSERT_EQ(sqlite3_bind_int64(ins, 1, 2), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_text(ins, 2, "hi", -1, SQLITE_TRANSIENT), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_null(ins, 3), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
  ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);

  // Row 3: empty string and embedded NUL
  const char emb[4] = {'a', '\0', 'b', 'c'};
  ASSERT_EQ(sqlite3_bind_int64(ins, 1, 3), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_text(ins, 2, emb, 4, SQLITE_STATIC), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_text(ins, 3, "", 0, SQLITE_STATIC), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
  ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);

  // Row 4: NULL text via nullptr bind
  ASSERT_EQ(sqlite3_bind_int64(ins, 1, 4), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_text(ins, 2, nullptr, 0, SQLITE_STATIC), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_null(ins, 3), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
  ASSERT_EQ(sqlite3_finalize(ins), SQLITE_OK);

  ASSERT_EQ(sqlite3_exec(db, "ALTER TABLE t ADD COLUMN def TEXT DEFAULT 'fallback';", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);

  sqlite3_stmt* sel = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT s, b, def FROM t WHERE id = ?1;", -1, &sel, nullptr),
            SQLITE_OK);

  // Query row 1 (long) then row 2 (short) on the same statement to verify retained NUL terminator.
  ASSERT_EQ(sqlite3_bind_int64(sel, 1, 1), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_bytes(sel, 0), 48);
  ASSERT_NE(sqlite3_column_text(sel, 0), nullptr);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(sel, 0)), long_txt.c_str());
  EXPECT_EQ(sqlite3_column_bytes(sel, 1), 4);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(sel, 2)), "fallback");
  ASSERT_EQ(sqlite3_step(sel), SQLITE_DONE);
  ASSERT_EQ(sqlite3_reset(sel), SQLITE_OK);

  ASSERT_EQ(sqlite3_bind_int64(sel, 1, 2), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_bytes(sel, 0), 2);
  ASSERT_NE(sqlite3_column_text(sel, 0), nullptr);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(sel, 0)), "hi");
  EXPECT_EQ(sqlite3_column_type(sel, 1), SQLITE_NULL);
  ASSERT_EQ(sqlite3_step(sel), SQLITE_DONE);
  ASSERT_EQ(sqlite3_reset(sel), SQLITE_OK);

  ASSERT_EQ(sqlite3_bind_int64(sel, 1, 3), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_bytes(sel, 0), 4);
  const auto* emb_ptr = reinterpret_cast<const char*>(sqlite3_column_text(sel, 0));
  ASSERT_NE(emb_ptr, nullptr);
  EXPECT_EQ(std::string_view(emb_ptr, 4), std::string_view(emb, 4));
  EXPECT_EQ(emb_ptr[4], '\0');
  EXPECT_EQ(sqlite3_column_bytes(sel, 1), 0);
  ASSERT_EQ(sqlite3_step(sel), SQLITE_DONE);
  ASSERT_EQ(sqlite3_reset(sel), SQLITE_OK);

  ASSERT_EQ(sqlite3_bind_int64(sel, 1, 4), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_text(sel, 0), nullptr);
  EXPECT_EQ(sqlite3_column_bytes(sel, 0), 0);
  ASSERT_EQ(sqlite3_step(sel), SQLITE_DONE);
  ASSERT_EQ(sqlite3_finalize(sel), SQLITE_OK);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, TextIndexPointLookupAndPivotHintEdgeCases) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE u(id INTEGER PRIMARY KEY, email TEXT, v INT);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr), SQLITE_OK);
  {
    sqlite3_stmt* ins = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "INSERT INTO u VALUES(?1, ?2, ?3);", -1, &ins, nullptr),
              SQLITE_OK);
    char buf[64];
    for (int i = 1; i <= 500; ++i) {
      const int n = std::snprintf(buf, sizeof(buf), "user_%06d@example.com", i);
      ASSERT_EQ(sqlite3_bind_int64(ins, 1, i), SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_text(ins, 2, buf, n, SQLITE_STATIC), SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_int64(ins, 3, i * 10), SQLITE_OK);
      ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);
    }
    // Duplicate email key, empty string, short string, and embedded NUL.
    ASSERT_EQ(sqlite3_bind_int64(ins, 1, 501), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(ins, 2, "user_000250@example.com", -1, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(ins, 3, 9999), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
    ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);

    ASSERT_EQ(sqlite3_bind_int64(ins, 1, 502), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(ins, 2, "", 0, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(ins, 3, 42), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
    ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);

    const char nul_key[10] = {'u', 's', 'e', 'r', '_', '\0', '1', '2', '3', '4'};
    ASSERT_EQ(sqlite3_bind_int64(ins, 1, 503), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(ins, 2, nul_key, 10, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(ins, 3, 777), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(ins), SQLITE_OK);
  }
  ASSERT_EQ(sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);

  // Test ASC index (multi-leaf, warms and uses Eytzinger TEXT pivot hint).
  ASSERT_EQ(
      sqlite3_exec(db, "CREATE INDEX idx_u_email_asc ON u(email);", nullptr, nullptr, nullptr),
      SQLITE_OK);
  auto verify_queries = [&](const char* sql) {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, sql, -1, &st, nullptr), SQLITE_OK);
    char buf[64];
    // Run 3 passes so pivot hint transitions 0 -> 1 -> 4 and hits Eytzinger on every page.
    for (int pass = 0; pass < 3; ++pass) {
      for (int id : {1, 2, 17, 128, 249, 251, 399, 500}) {
        const int n = std::snprintf(buf, sizeof(buf), "user_%06d@example.com", id);
        ASSERT_EQ(sqlite3_bind_text(st, 1, buf, n, SQLITE_STATIC), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
        EXPECT_EQ(sqlite3_column_int64(st, 0), id * 10);
        ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
        ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
      }
      // Duplicate key returns both rows.
      ASSERT_EQ(sqlite3_bind_text(st, 1, "user_000250@example.com", -1, SQLITE_STATIC), SQLITE_OK);
      std::int64_t dup_sum = 0;
      int dup_cnt = 0;
      while (sqlite3_step(st) == SQLITE_ROW) {
        dup_sum += sqlite3_column_int64(st, 0);
        ++dup_cnt;
      }
      EXPECT_EQ(dup_cnt, 2);
      EXPECT_EQ(dup_sum, 2500 + 9999);
      ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);

      // Missing keys: before min, short prefix, between, after max, NULL.
      for (const char* miss : {"a", "user", "user_000250@example.org", "zzzz"}) {
        ASSERT_EQ(sqlite3_bind_text(st, 1, miss, -1, SQLITE_STATIC), SQLITE_OK);
        EXPECT_EQ(sqlite3_step(st), SQLITE_DONE);
        ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
      }
      ASSERT_EQ(sqlite3_bind_null(st, 1), SQLITE_OK);
      EXPECT_EQ(sqlite3_step(st), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);

      // Empty string and embedded NUL key.
      ASSERT_EQ(sqlite3_bind_text(st, 1, "", 0, SQLITE_STATIC), SQLITE_OK);
      ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
      EXPECT_EQ(sqlite3_column_int64(st, 0), 42);
      ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);

      const char nul_key[10] = {'u', 's', 'e', 'r', '_', '\0', '1', '2', '3', '4'};
      ASSERT_EQ(sqlite3_bind_text(st, 1, nul_key, 10, SQLITE_STATIC), SQLITE_OK);
      ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
      EXPECT_EQ(sqlite3_column_int64(st, 0), 777);
      ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  };
  verify_queries("SELECT v FROM u WHERE email = ?1;");

  // Mutate page to confirm pivot hint invalidation works cleanly.
  ASSERT_EQ(sqlite3_exec(db, "UPDATE u SET v = 12345 WHERE email = 'user_000128@example.com';",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT v FROM u WHERE email = ?1;", -1, &st, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(st, 1, "user_000128@example.com", -1, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int64(st, 0), 12345);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }
  ASSERT_EQ(sqlite3_exec(db, "UPDATE u SET v = 1280 WHERE email = 'user_000128@example.com';",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  // Switch to DESC index and re-verify every case.
  ASSERT_EQ(sqlite3_exec(db, "DROP INDEX idx_u_email_asc;", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE INDEX idx_u_email_desc ON u(email DESC);", nullptr, nullptr,
                         nullptr),
            SQLITE_OK);
  verify_queries("SELECT v FROM u WHERE email = ?1;");

  // Non-BINARY collation (NOCASE) must not use binary fast path.
  ASSERT_EQ(
      sqlite3_exec(db, "CREATE TABLE nc(id INTEGER PRIMARY KEY, k TEXT COLLATE NOCASE, v INT);",
                   nullptr, nullptr, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE INDEX idx_nc_k ON nc(k);", nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO nc VALUES(1, 'Alpha', 100), (2, 'Beta', 200);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT v FROM nc WHERE k = ?1;", -1, &st, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(st, 1, "alpha", -1, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int64(st, 0), 100);
    ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, TextBinaryHashGroupByEdgeCases) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE g(id INTEGER PRIMARY KEY, tag TEXT, v INT);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr), SQLITE_OK);
  {
    sqlite3_stmt* ins = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "INSERT INTO g VALUES(?1, ?2, ?3);", -1, &ins, nullptr),
              SQLITE_OK);
    char tag[32];
    for (int i = 1; i <= 400; ++i) {
      const int bucket = i % 20;
      const int n = bucket == 0 ? 0 : std::snprintf(tag, sizeof(tag), "tag_%02d", bucket);
      ASSERT_EQ(sqlite3_bind_int64(ins, 1, i), SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_text(ins, 2, tag, n, SQLITE_STATIC), SQLITE_OK);
      if (i % 40 == 0) {
        ASSERT_EQ(sqlite3_bind_null(ins, 3), SQLITE_OK);
      } else {
        ASSERT_EQ(sqlite3_bind_int64(ins, 3, i), SQLITE_OK);
      }
      ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_finalize(ins), SQLITE_OK);
  }
  ASSERT_EQ(sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);

  // Verify sorted TEXT BINARY group order (empty string "" first, then tag_01..tag_19) +
  // aggregates.
  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(
                  db, "SELECT tag, count(*), count(v), sum(v), min(v), max(v) FROM g GROUP BY tag;",
                  -1, &st, nullptr),
              SQLITE_OK);
    int rows = 0;
    std::string prev;
    while (sqlite3_step(st) == SQLITE_ROW) {
      const auto* t = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
      ASSERT_NE(t, nullptr);
      const std::string cur(t, static_cast<std::size_t>(sqlite3_column_bytes(st, 0)));
      if (rows > 0) {
        EXPECT_LT(prev, cur);
      }
      if (rows == 0) {
        EXPECT_EQ(cur, "");
        EXPECT_EQ(sqlite3_column_int64(st, 1), 20);
        EXPECT_EQ(sqlite3_column_int64(st, 2), 10);  // half of bucket 0 had NULL v
      } else {
        EXPECT_EQ(sqlite3_column_int64(st, 1), 20);
        EXPECT_EQ(sqlite3_column_int64(st, 2), 20);
      }
      prev = cur;
      ++rows;
    }
    EXPECT_EQ(rows, 20);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }

  // GROUP BY COLLATE NOCASE must merge 'Abc' and 'abc' via fallback (not binary hash).
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE gnc(tag TEXT, v INT);", nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO gnc VALUES('Abc', 1), ('abc', 2), ('XYZ', 3);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(
        sqlite3_prepare_v2(db, "SELECT count(*), sum(v) FROM gnc GROUP BY tag COLLATE NOCASE;", -1,
                           &st, nullptr),
        SQLITE_OK);
    int groups = 0;
    std::int64_t total_sum = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
      ++groups;
      total_sum += sqlite3_column_int64(st, 1);
    }
    EXPECT_EQ(groups, 2);
    EXPECT_EQ(total_sum, 6);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }

  // Mixed NULL + INTEGER + TEXT keys must fall back cleanly to exact SQLite grouping.
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO g VALUES(401, NULL, 5), (402, NULL, 7);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT tag, sum(v) FROM g GROUP BY tag;", -1, &st, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_type(st, 0), SQLITE_NULL);
    EXPECT_EQ(sqlite3_column_int64(st, 1), 12);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, CompositeIndexRangeTableAggregateEdgeCases) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(
      sqlite3_exec(db, "CREATE TABLE orders(id INTEGER PRIMARY KEY, cust_id INT, ts INT, v INT);",
                   nullptr, nullptr, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr), SQLITE_OK);
  {
    sqlite3_stmt* ins = nullptr;
    ASSERT_EQ(
        sqlite3_prepare_v2(db, "INSERT INTO orders VALUES(?1, ?2, ?3, ?4);", -1, &ins, nullptr),
        SQLITE_OK);
    // Insert 1,200 rows with duplicate (cust_id, ts) pairs spanning multiple leaves.
    for (int i = 1; i <= 1200; ++i) {
      const int cust = (i % 10) + 1;
      const int ts = ((i / 10) % 20) * 50;  // 0, 50, 100, ..., 950 (6 duplicates per (cust, ts))
      ASSERT_EQ(sqlite3_bind_int64(ins, 1, i), SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_int64(ins, 2, cust), SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_int64(ins, 3, ts), SQLITE_OK);
      if (i % 30 == 0) {
        ASSERT_EQ(sqlite3_bind_null(ins, 4), SQLITE_OK);
      } else {
        ASSERT_EQ(sqlite3_bind_int64(ins, 4, i * 3), SQLITE_OK);
      }
      ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_finalize(ins), SQLITE_OK);
  }
  ASSERT_EQ(sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);

  auto verify_against_full_scan = [&](const char* index_ddl) {
    ASSERT_EQ(sqlite3_exec(db, index_ddl, nullptr, nullptr, nullptr), SQLITE_OK);
    const std::array<const char*, 6> queries = {
        "SELECT sum(v) FROM orders WHERE cust_id = ?1 AND ts BETWEEN 200 AND 700;",
        "SELECT sum(v) FROM orders WHERE cust_id = ?1 AND ts > 200 AND ts < 700;",
        "SELECT count(v) FROM orders WHERE cust_id = ?1 AND ts BETWEEN 200 AND 700;",
        "SELECT min(v) FROM orders WHERE cust_id = ?1 AND ts BETWEEN 200 AND 700;",
        "SELECT max(v) FROM orders WHERE cust_id = ?1 AND ts BETWEEN 200 AND 700;",
        "SELECT total(v) FROM orders WHERE cust_id = ?1 AND ts BETWEEN 9999 AND 10000;",
    };
    const std::array<const char*, 6> ref_queries = {
        "SELECT sum(v) FROM orders WHERE +cust_id = ?1 AND +ts BETWEEN 200 AND 700;",
        "SELECT sum(v) FROM orders WHERE +cust_id = ?1 AND +ts > 200 AND +ts < 700;",
        "SELECT count(v) FROM orders WHERE +cust_id = ?1 AND +ts BETWEEN 200 AND 700;",
        "SELECT min(v) FROM orders WHERE +cust_id = ?1 AND +ts BETWEEN 200 AND 700;",
        "SELECT max(v) FROM orders WHERE +cust_id = ?1 AND +ts BETWEEN 200 AND 700;",
        "SELECT total(v) FROM orders WHERE +cust_id = ?1 AND +ts BETWEEN 9999 AND 10000;",
    };
    for (std::size_t q = 0; q < queries.size(); ++q) {
      sqlite3_stmt* st = nullptr;
      sqlite3_stmt* ref = nullptr;
      ASSERT_EQ(sqlite3_prepare_v2(db, queries[q], -1, &st, nullptr), SQLITE_OK);
      ASSERT_EQ(sqlite3_prepare_v2(db, ref_queries[q], -1, &ref, nullptr), SQLITE_OK);
      for (int c = 1; c <= 11; ++c) {
        if (c == 11) {
          ASSERT_EQ(sqlite3_bind_null(st, 1), SQLITE_OK);
          ASSERT_EQ(sqlite3_bind_null(ref, 1), SQLITE_OK);
        } else {
          ASSERT_EQ(sqlite3_bind_int64(st, 1, c), SQLITE_OK);
          ASSERT_EQ(sqlite3_bind_int64(ref, 1, c), SQLITE_OK);
        }
        ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
        const int st_type = sqlite3_column_type(st, 0);
        const std::int64_t st_int = st_type == SQLITE_INTEGER ? sqlite3_column_int64(st, 0) : 0;
        const double st_dbl = st_type == SQLITE_FLOAT ? sqlite3_column_double(st, 0) : 0.0;
        ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
        ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);

        ASSERT_EQ(sqlite3_step(ref), SQLITE_ROW);
        EXPECT_EQ(st_type, sqlite3_column_type(ref, 0));
        if (st_type == SQLITE_INTEGER) {
          EXPECT_EQ(st_int, sqlite3_column_int64(ref, 0));
        } else if (st_type == SQLITE_FLOAT) {
          EXPECT_DOUBLE_EQ(st_dbl, sqlite3_column_double(ref, 0));
        }
        ASSERT_EQ(sqlite3_step(ref), SQLITE_DONE);
        ASSERT_EQ(sqlite3_reset(ref), SQLITE_OK);
      }
      ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
      ASSERT_EQ(sqlite3_finalize(ref), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_exec(db, "DROP INDEX idx_ord;", nullptr, nullptr, nullptr), SQLITE_OK);
  };

  verify_against_full_scan("CREATE INDEX idx_ord ON orders(cust_id ASC, ts ASC);");
  verify_against_full_scan("CREATE INDEX idx_ord ON orders(cust_id ASC, ts DESC);");
  verify_against_full_scan("CREATE INDEX idx_ord ON orders(cust_id DESC, ts ASC);");
  verify_against_full_scan("CREATE INDEX idx_ord ON orders(cust_id DESC, ts DESC);");

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, DateTimeAndPrintfEndToEndSqlAndIndexes) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE events("
                         "  id INTEGER PRIMARY KEY,"
                         "  ts TEXT,"
                         "  day TEXT GENERATED ALWAYS AS (date(ts)) STORED,"
                         "  label TEXT GENERATED ALWAYS AS (format('%s [%s]', date(ts), "
                         "strftime('%H:%M', ts))) VIRTUAL"
                         ");",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE INDEX idx_ev_day ON events(day);", nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "INSERT INTO events(id, ts) VALUES"
                         "(1, '2024-01-31 09:15:00'),"
                         "(2, '2024-02-29 23:45:30.500');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  sqlite3_stmt* st = nullptr;
  ASSERT_EQ(
      sqlite3_prepare_v2(db,
                         "SELECT label, printf('%04d:%s', id, date(ts, '+1 month', 'floor')), "
                         "unixepoch(ts, 'subsec'), timediff('2024-03-01 00:00:00', ts) "
                         "FROM events WHERE date(ts) = '2024-01-31';",
                         -1, &st, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "2024-01-31 [09:15]");
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 1)), "0001:2024-02-29");
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 2), 1706692500.0);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 3)),
               "+0000-00-29 14:45:00.000");
  ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
  ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, TempTableAndAttachDetachDatabase) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE main_t(id INT PRIMARY KEY, v TEXT);"
                         "INSERT INTO main_t VALUES (1, 'm1'), (2, 'm2');"
                         "CREATE TEMP TABLE temp_t(id INT PRIMARY KEY, w INT);"
                         "INSERT INTO temp_t VALUES (1, 100), (2, 200);"
                         "ATTACH ':memory:' AS aux;"
                         "CREATE TABLE aux.aux_t(id INT PRIMARY KEY, tag TEXT);"
                         "INSERT INTO aux.aux_t VALUES (1, 'a1'), (2, 'a2');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  sqlite3_stmt* st = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db,
                               "SELECT m.v || ':' || a.tag, t.w FROM main_t m "
                               "JOIN temp_t t ON m.id = t.id "
                               "JOIN aux.aux_t a ON a.id = m.id ORDER BY m.id;",
                               -1, &st, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "m1:a1");
  EXPECT_EQ(sqlite3_column_int64(st, 1), 100);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "m2:a2");
  EXPECT_EQ(sqlite3_column_int64(st, 1), 200);
  ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
  ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);

  ASSERT_EQ(sqlite3_exec(db, "DETACH DATABASE aux;", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_NE(sqlite3_exec(db, "SELECT * FROM aux.aux_t;", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, MutexPrimitivesConfigAndOpenFlags) {
  struct RestoreSerializedGuard {
    ~RestoreSerializedGuard() {
      (void)sqlite3_shutdown();
      (void)sqlite3_config(SQLITE_CONFIG_SERIALIZED);
      (void)sqlite3_initialize();
    }
  } restore_guard;

  EXPECT_EQ(sqlite3_threadsafe(), 1);

  // Null mutex handles follow SQLite no-op rules.
  sqlite3_mutex_enter(nullptr);
  EXPECT_EQ(sqlite3_mutex_try(nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_mutex_held(nullptr), 1);
  EXPECT_EQ(sqlite3_mutex_notheld(nullptr), 1);
  sqlite3_mutex_leave(nullptr);
  sqlite3_mutex_free(nullptr);

  // Recursive mutex supports nested enter/leave and reports held/notheld accurately.
  sqlite3_mutex* rec = sqlite3_mutex_alloc(SQLITE_MUTEX_RECURSIVE);
  ASSERT_NE(rec, nullptr);
  EXPECT_EQ(sqlite3_mutex_held(rec), 0);
  EXPECT_EQ(sqlite3_mutex_notheld(rec), 1);
  sqlite3_mutex_enter(rec);
  EXPECT_EQ(sqlite3_mutex_held(rec), 1);
  EXPECT_EQ(sqlite3_mutex_notheld(rec), 0);
  EXPECT_EQ(sqlite3_mutex_try(rec), SQLITE_OK);
  sqlite3_mutex_leave(rec);
  EXPECT_EQ(sqlite3_mutex_held(rec), 1);
  sqlite3_mutex_leave(rec);
  EXPECT_EQ(sqlite3_mutex_held(rec), 0);
  sqlite3_mutex_free(rec);

  // Fast (non-recursive) mutex returns SQLITE_BUSY on same-thread try_lock.
  sqlite3_mutex* fast = sqlite3_mutex_alloc(SQLITE_MUTEX_FAST);
  ASSERT_NE(fast, nullptr);
  sqlite3_mutex_enter(fast);
  EXPECT_EQ(sqlite3_mutex_try(fast), SQLITE_BUSY);
  sqlite3_mutex_leave(fast);
  sqlite3_mutex_free(fast);

  // Static mutexes return stable singleton pointers and survive free().
  sqlite3_mutex* st1 = sqlite3_mutex_alloc(SQLITE_MUTEX_STATIC_MAIN);
  sqlite3_mutex* st2 = sqlite3_mutex_alloc(SQLITE_MUTEX_STATIC_MAIN);
  ASSERT_NE(st1, nullptr);
  EXPECT_EQ(st1, st2);
  sqlite3_mutex_free(st1);

  // Default serialized mode equips connections with a mutex unless NOMUTEX is requested.
  sqlite3* db_default = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db_default), SQLITE_OK);
  EXPECT_NE(sqlite3_db_mutex(db_default), nullptr);
  ASSERT_EQ(sqlite3_close(db_default), SQLITE_OK);

  sqlite3* db_nomutex = nullptr;
  ASSERT_EQ(
      sqlite3_open_v2(":memory:", &db_nomutex,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr),
      SQLITE_OK);
  EXPECT_EQ(sqlite3_db_mutex(db_nomutex), nullptr);
  ASSERT_EQ(sqlite3_close(db_nomutex), SQLITE_OK);

  // sqlite3_config fails with SQLITE_MISUSE while initialized, succeeds after shutdown.
  EXPECT_EQ(sqlite3_config(SQLITE_CONFIG_MULTITHREAD), SQLITE_MISUSE);
  ASSERT_EQ(sqlite3_shutdown(), SQLITE_OK);
  ASSERT_EQ(sqlite3_config(SQLITE_CONFIG_MULTITHREAD), SQLITE_OK);

  sqlite3* db_mt_default = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db_mt_default), SQLITE_OK);
  EXPECT_EQ(sqlite3_db_mutex(db_mt_default), nullptr);
  ASSERT_EQ(sqlite3_close(db_mt_default), SQLITE_OK);

  sqlite3* db_mt_full = nullptr;
  ASSERT_EQ(
      sqlite3_open_v2(":memory:", &db_mt_full,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr),
      SQLITE_OK);
  EXPECT_NE(sqlite3_db_mutex(db_mt_full), nullptr);
  ASSERT_EQ(sqlite3_close(db_mt_full), SQLITE_OK);

  ASSERT_EQ(sqlite3_shutdown(), SQLITE_OK);
  ASSERT_EQ(sqlite3_config(SQLITE_CONFIG_SINGLETHREAD), SQLITE_OK);
  EXPECT_EQ(sqlite3_mutex_alloc(SQLITE_MUTEX_RECURSIVE), nullptr);
  sqlite3* db_st = nullptr;
  ASSERT_EQ(
      sqlite3_open_v2(":memory:", &db_st,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr),
      SQLITE_OK);
  EXPECT_EQ(sqlite3_db_mutex(db_st), nullptr);
  ASSERT_EQ(sqlite3_close(db_st), SQLITE_OK);
}

TEST(Sqlite3CApiTest, SerializedSingleConnectionConcurrentThreads) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_NE(sqlite3_db_mutex(db), nullptr);
  ASSERT_EQ(
      sqlite3_exec(db, "CREATE TABLE log(id INTEGER PRIMARY KEY AUTOINCREMENT, tid INT, v INT);",
                   nullptr, nullptr, nullptr),
      SQLITE_OK);

  constexpr int kThreads = 8;
  constexpr int kItersPerThread = 40;
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  workers.reserve(static_cast<std::size_t>(kThreads));
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([db, t, &failures]() {
      for (int i = 0; i < kItersPerThread; ++i) {
        // Atomic single-step INSERT statement + sqlite3_exec SELECT on the shared connection.
        sqlite3_stmt* ins = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT INTO log(tid, v) VALUES(?, ?);", -1, &ins, nullptr) !=
            SQLITE_OK) {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        if (sqlite3_bind_int(ins, 1, t) != SQLITE_OK || sqlite3_bind_int(ins, 2, i) != SQLITE_OK ||
            sqlite3_step(ins) != SQLITE_DONE || sqlite3_finalize(ins) != SQLITE_OK) {
          (void)sqlite3_finalize(ins);
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        if ((i % 5) == 0) {
          // Hold db_mutex across multi-step prepare -> step(ROW) -> column -> finalize so
          // another thread cannot interleave an INSERT while our SELECT holds an active snapshot.
          sqlite3_mutex* const mtx = sqlite3_db_mutex(db);
          sqlite3_mutex_enter(mtx);
          sqlite3_stmt* q = nullptr;
          bool ok = sqlite3_prepare_v2(db, "SELECT count(*) FROM log WHERE tid = ?;", -1, &q,
                                       nullptr) == SQLITE_OK;
          if (ok) {
            ok = sqlite3_bind_int(q, 1, t) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW &&
                 sqlite3_column_int64(q, 0) >= 1 && sqlite3_finalize(q) == SQLITE_OK;
          }
          sqlite3_mutex_leave(mtx);
          if (!ok) {
            failures.fetch_add(1, std::memory_order_relaxed);
            return;
          }
        }
        if ((i % 7) == 0) {
          // Concurrent sqlite3_exec holds db_mutex internally for its entire lifecycle.
          const std::string sql = "SELECT count(*) FROM log WHERE tid = " + std::to_string(t) + ";";
          if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
            failures.fetch_add(1, std::memory_order_relaxed);
            return;
          }
        }
      }
    });
  }
  for (std::thread& w : workers) {
    w.join();
  }
  EXPECT_EQ(failures.load(), 0);

  sqlite3_stmt* verify = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT count(*), sum(v) FROM log;", -1, &verify, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_step(verify), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int64(verify, 0), kThreads * kItersPerThread);
  const std::int64_t expected_sum =
      static_cast<std::int64_t>(kThreads) * (kItersPerThread * (kItersPerThread - 1) / 2);
  EXPECT_EQ(sqlite3_column_int64(verify, 1), expected_sum);
  ASSERT_EQ(sqlite3_finalize(verify), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, ConcurrentInterruptFromAnotherThread) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_NE(sqlite3_db_mutex(db), nullptr);

  std::atomic<bool> query_started{false};
  std::atomic<int> step_rc{SQLITE_OK};
  std::thread runner([db, &query_started, &step_rc]() {
    sqlite3_stmt* st = nullptr;
    const int prep = sqlite3_prepare_v2(
        db,
        "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 5000000) "
        "SELECT sum(x) FROM c;",
        -1, &st, nullptr);
    if (prep != SQLITE_OK) {
      step_rc.store(prep, std::memory_order_release);
      query_started.store(true, std::memory_order_release);
      return;
    }
    query_started.store(true, std::memory_order_release);
    step_rc.store(sqlite3_step(st), std::memory_order_release);
    (void)sqlite3_finalize(st);
  });

  while (!query_started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  // Must NOT deadlock waiting on db->mutex held by runner!
  sqlite3_interrupt(db);
  runner.join();

  EXPECT_EQ(step_rc.load(std::memory_order_acquire), SQLITE_INTERRUPT);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, MultiConnectionWalConcurrentReadersWritersAndCheckpoint) {
  TempDbPath temp{"wal_mt"};
  const std::string db_path = temp.path_str();

  {
    sqlite3* setup = nullptr;
    ASSERT_EQ(sqlite3_open(db_path.c_str(), &setup), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(setup,
                           "PRAGMA journal_mode=WAL;"
                           "CREATE TABLE kv(id INTEGER PRIMARY KEY, val INT);",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_close(setup), SQLITE_OK);
  }

  constexpr int kWrites = 80;
  constexpr int kReaders = 4;
  std::atomic<bool> writer_done{false};
  std::atomic<int> errors{0};

  std::thread writer([&]() {
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
      errors.fetch_add(1, std::memory_order_relaxed);
      writer_done.store(true, std::memory_order_release);
      return;
    }
    (void)sqlite3_busy_timeout(db, 5000);
    for (int i = 1; i <= kWrites; ++i) {
      const std::string sql = "INSERT INTO kv(id, val) VALUES(" + std::to_string(i) + ", " +
                              std::to_string(i * 10) + ");";
      if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
        errors.fetch_add(1, std::memory_order_relaxed);
        break;
      }
    }
    (void)sqlite3_close(db);
    writer_done.store(true, std::memory_order_release);
  });

  std::vector<std::thread> readers;
  readers.reserve(static_cast<std::size_t>(kReaders));
  for (int r = 0; r < kReaders; ++r) {
    readers.emplace_back([&]() {
      sqlite3* db = nullptr;
      if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
        errors.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      (void)sqlite3_busy_timeout(db, 5000);
      std::int64_t prev_cnt = 0;
      while (!writer_done.load(std::memory_order_acquire)) {
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT count(*), coalesce(sum(val), 0) FROM kv;", -1, &q,
                               nullptr) != SQLITE_OK) {
          errors.fetch_add(1, std::memory_order_relaxed);
          break;
        }
        const int rc = sqlite3_step(q);
        if (rc == SQLITE_ROW) {
          const std::int64_t cnt = sqlite3_column_int64(q, 0);
          const std::int64_t sum = sqlite3_column_int64(q, 1);
          if (cnt < prev_cnt || sum != cnt * (cnt + 1) * 5) {
            errors.fetch_add(1, std::memory_order_relaxed);
          }
          prev_cnt = cnt;
        } else {
          errors.fetch_add(1, std::memory_order_relaxed);
        }
        (void)sqlite3_finalize(q);
      }
      (void)sqlite3_close(db);
    });
  }

  std::thread checkpointer([&]() {
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
      errors.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    (void)sqlite3_busy_timeout(db, 5000);
    while (!writer_done.load(std::memory_order_acquire)) {
      int log_frames = 0;
      int ckpt_frames = 0;
      const int rc = sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_PASSIVE, &log_frames,
                                               &ckpt_frames);
      if (rc != SQLITE_OK && rc != SQLITE_BUSY) {
        errors.fetch_add(1, std::memory_order_relaxed);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    (void)sqlite3_close(db);
  });

  writer.join();
  for (std::thread& r : readers) {
    r.join();
  }
  checkpointer.join();

  EXPECT_EQ(errors.load(), 0);

  sqlite3* verify = nullptr;
  ASSERT_EQ(sqlite3_open(db_path.c_str(), &verify), SQLITE_OK);
  sqlite3_stmt* st = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(verify, "SELECT count(*), sum(val) FROM kv;", -1, &st, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int64(st, 0), kWrites);
  EXPECT_EQ(sqlite3_column_int64(st, 1), kWrites * (kWrites + 1) * 5);
  ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);

  ASSERT_EQ(sqlite3_prepare_v2(verify, "PRAGMA integrity_check;", -1, &st, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "ok");
  ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(verify), SQLITE_OK);
}

TEST(CApiTest, ValueSubtypePropagationAndCapiContracts) {
  EXPECT_EQ(sqlite3_value_subtype(nullptr), 0U);
  sqlite3_result_subtype(nullptr, 42U);

  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);

  auto fn_get_sub = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_int(ctx, static_cast<int>(sqlite3_value_subtype(argv[0])));
  };
  auto fn_set_int = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_int(ctx, 42);
    sqlite3_result_subtype(ctx, static_cast<unsigned int>(sqlite3_value_int(argv[0])));
  };
  auto fn_set_real = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_double(ctx, 3.5);
    sqlite3_result_subtype(ctx, static_cast<unsigned int>(sqlite3_value_int(argv[0])));
  };
  auto fn_set_null = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_null(ctx);
    sqlite3_result_subtype(ctx, static_cast<unsigned int>(sqlite3_value_int(argv[0])));
  };
  auto fn_set_text = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_text(ctx, "hello", 5, SQLITE_TRANSIENT);
    sqlite3_result_subtype(ctx, static_cast<unsigned int>(sqlite3_value_int(argv[0])));
  };
  auto fn_set_blob = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    static constexpr char kBlob[2] = {'\x01', '\x02'};
    sqlite3_result_blob(ctx, kBlob, 2, SQLITE_STATIC);
    sqlite3_result_subtype(ctx, static_cast<unsigned int>(sqlite3_value_int(argv[0])));
  };
  auto fn_sub_then_text = [](sqlite3_context* ctx, int, sqlite3_value**) {
    sqlite3_result_subtype(ctx, 99U);
    sqlite3_result_text(ctx, "overwritten", -1, SQLITE_STATIC);
  };
  auto fn_echo_val = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_value(ctx, argv[0]);
  };
  auto agg_step = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    auto* acc = static_cast<unsigned int*>(sqlite3_aggregate_context(ctx, sizeof(unsigned int)));
    if (acc != nullptr && argc == 1) {
      *acc += sqlite3_value_subtype(argv[0]);
    }
  };
  auto agg_final = [](sqlite3_context* ctx) {
    const auto* acc = static_cast<const unsigned int*>(sqlite3_aggregate_context(ctx, 0));
    sqlite3_result_int(ctx, acc != nullptr ? static_cast<int>(*acc) : 0);
    sqlite3_result_subtype(ctx, 200U);
  };
  auto win_inverse = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    auto* acc = static_cast<unsigned int*>(sqlite3_aggregate_context(ctx, sizeof(unsigned int)));
    if (acc != nullptr && argc == 1) {
      *acc -= sqlite3_value_subtype(argv[0]);
    }
  };
  auto win_value = [](sqlite3_context* ctx) {
    const auto* acc = static_cast<const unsigned int*>(sqlite3_aggregate_context(ctx, 0));
    sqlite3_result_int(ctx, acc != nullptr ? static_cast<int>(*acc) : 0);
    sqlite3_result_subtype(ctx, 201U);
  };

  ASSERT_EQ(sqlite3_create_function_v2(db, "get_sub", 1, SQLITE_UTF8 | SQLITE_SUBTYPE, nullptr,
                                       fn_get_sub, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "set_int", 1, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_set_int, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "set_real", 1, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_set_real, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "set_null", 1, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_set_null, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "set_text", 1, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_set_text, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "set_blob", 1, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_set_blob, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "sub_then_text", 0, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_sub_then_text, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "echo_val", 1,
                                       SQLITE_UTF8 | SQLITE_SUBTYPE | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_echo_val, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "sum_subs", 1,
                                       SQLITE_UTF8 | SQLITE_SUBTYPE | SQLITE_RESULT_SUBTYPE,
                                       nullptr, nullptr, agg_step, agg_final, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_window_function(
                db, "win_subs", 1, SQLITE_UTF8 | SQLITE_SUBTYPE | SQLITE_RESULT_SUBTYPE, nullptr,
                agg_step, agg_final, win_value, win_inverse, nullptr),
            SQLITE_OK);

  const auto query_int_and_col_sub = [&](const char* sql) -> std::pair<int, unsigned int> {
    sqlite3_stmt* st = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &st, nullptr), SQLITE_OK) << sql;
    EXPECT_EQ(sqlite3_step(st), SQLITE_ROW) << sql;
    const int iv = sqlite3_column_int(st, 0);
    const unsigned int sub = sqlite3_value_subtype(sqlite3_column_value(st, 0));
    EXPECT_EQ(sqlite3_finalize(st), SQLITE_OK);
    return {iv, sub};
  };

  // All 5 SQL types + 8-bit truncation (300 & 0xFF == 44) + result overwrite clearing subtype.
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_int(77))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_real(88))").first, 88);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_null(99))").first, 99);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_text(123))").first, 123);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_blob(255))").first, 255);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_text(300))").first, 44);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(sub_then_text())").first, 0);

  // Built-in JSON vs JSONB subtypes.
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(json('[1,2]'))").first, 74);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(jsonb('[1,2]'))").first, 0);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(json_extract('{\"a\":[1]}', '$.a'))").first, 74);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(jsonb_extract('{\"a\":[1]}', '$.a'))").first, 0);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub('{\"a\":1}' -> '$.a')").first, 74);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub('{\"a\":1}' ->> '$.a')").first, 0);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(json_quote('hi'))").first, 74);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(json_pretty('{}'))").first, 0);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(json_group_array(1))").first, 74);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(jsonb_group_array(1))").first, 0);

  // Column value subtype & sqlite3_result_value & SQL expression propagation.
  EXPECT_EQ(query_int_and_col_sub("SELECT set_text(77)").second, 77U);
  EXPECT_EQ(query_int_and_col_sub("SELECT json('[1,2]')").second, 74U);
  EXPECT_EQ(query_int_and_col_sub("SELECT jsonb('[1,2]')").second, 0U);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(echo_val(set_text(77)))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(COALESCE(NULL, set_text(77)))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(CASE WHEN 1 THEN set_text(77) END)").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(IFNULL(NULL, set_text(77)))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(IIF(1, set_text(77), 'x'))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(NULLIF(set_text(77), 'zzz'))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(CAST(set_text(77) AS TEXT))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(CAST(set_text(77) AS INTEGER))").first, 0);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_text(77) || '')").first, 0);

  // Custom aggregate & window functions with subtypes.
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE nums(n INT); INSERT INTO nums VALUES (10), (20), (30);",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(query_int_and_col_sub("SELECT sum_subs(set_int(n)) FROM nums"),
            (std::pair<int, unsigned int>{60, 200U}));
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(sum_subs(set_int(n))) FROM nums").first, 200);
  EXPECT_EQ(
      query_int_and_col_sub("SELECT win_subs(set_int(n)) OVER (ORDER BY n) FROM nums LIMIT 1"),
      (std::pair<int, unsigned int>{10, 201U}));

  // sqlite3_value_dup preserves subtype; sqlite3_bind_value strips subtype; table storage strips.
  sqlite3_stmt* s1 = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT set_text(77)", -1, &s1, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(s1), SQLITE_ROW);
  sqlite3_value* dup = sqlite3_value_dup(sqlite3_column_value(s1, 0));
  ASSERT_NE(dup, nullptr);
  EXPECT_EQ(sqlite3_value_subtype(dup), 77U);
  ASSERT_EQ(sqlite3_finalize(s1), SQLITE_OK);

  sqlite3_stmt* s2 = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT get_sub(?1), ?1", -1, &s2, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_value(s2, 1, dup), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(s2), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int(s2, 0), 0);
  EXPECT_EQ(sqlite3_value_subtype(sqlite3_column_value(s2, 1)), 0U);
  ASSERT_EQ(sqlite3_finalize(s2), SQLITE_OK);
  sqlite3_value_free(dup);

  ASSERT_EQ(
      sqlite3_exec(db, "CREATE TABLE stored(v TEXT); INSERT INTO stored VALUES (set_text(77));",
                   nullptr, nullptr, nullptr),
      SQLITE_OK);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(v) FROM stored").first, 0);

  // P0-7: sqlite3_reset() clears NULL-with-subtype registers cleanly across re-executions.
  sqlite3_stmt* reset_st = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT CASE WHEN ?1 THEN set_null(99) ELSE NULL END", -1,
                               &reset_st, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_int(reset_st, 1, 1), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(reset_st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_value_subtype(sqlite3_column_value(reset_st, 0)), 99U);
  ASSERT_EQ(sqlite3_reset(reset_st), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_int(reset_st, 1, 0), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(reset_st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_value_subtype(sqlite3_column_value(reset_st, 0)), 0U);
  ASSERT_EQ(sqlite3_finalize(reset_st), SQLITE_OK);

  // P1-1: Tight SQLITE_LIMIT_LENGTH uses exact JSONB header size, not worst-case 9 bytes.
  const int prev_limit = sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 10);
  sqlite3_stmt* lim_st = nullptr;
  ASSERT_EQ(
      sqlite3_prepare_v2(db, "SELECT hex(jsonb_group_array(1)), hex(jsonb_group_object('a', 1))",
                         -1, &lim_st, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_step(lim_st), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(lim_st, 0)), "2B1331");
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(lim_st, 1)), "4C17611331");
  ASSERT_EQ(sqlite3_finalize(lim_st), SQLITE_OK);
  sqlite3_limit(db, SQLITE_LIMIT_LENGTH, prev_limit);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, CachedRowPointerAndContendedMutexSemantics) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE r(id INTEGER PRIMARY KEY, i INT, f REAL, t TEXT, n INT, "
                         "               b BLOB);"
                         "INSERT INTO r VALUES (1, 12345, 2.5, '42', NULL, X'616263'), "
                         "                     (2, -7, 3.75, '3.5', 99, X'');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  // 1. Cached row fast path, slow coercion paths, out-of-bounds, DONE & Reset invalidation.
  sqlite3_stmt* st = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT i, f, t, n, b FROM r ORDER BY id;", -1, &st, nullptr),
            SQLITE_OK);
  // Before first step: no active row.
  EXPECT_EQ(sqlite3_data_count(st), 0);
  EXPECT_EQ(sqlite3_column_type(st, 0), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_int64(st, 0), 0);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 1), 0.0);
  EXPECT_EQ(sqlite3_column_bytes(st, 2), 0);
  EXPECT_EQ(sqlite3_column_text(st, 2), nullptr);

  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_data_count(st), 5);
  // Fast paths on native types (including BLOB bytes fast path + BLOB->text slow path).
  EXPECT_EQ(sqlite3_column_type(st, 0), SQLITE_INTEGER);
  EXPECT_EQ(sqlite3_column_int64(st, 0), 12345);
  EXPECT_EQ(sqlite3_column_type(st, 1), SQLITE_FLOAT);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 1), 2.5);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 0), 12345.0);
  EXPECT_EQ(sqlite3_column_type(st, 2), SQLITE_TEXT);
  EXPECT_EQ(sqlite3_column_bytes(st, 2), 2);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 2)), "42");
  EXPECT_EQ(sqlite3_column_type(st, 3), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_int64(st, 3), 0);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 3), 0.0);
  EXPECT_EQ(sqlite3_column_bytes(st, 3), 0);
  EXPECT_EQ(sqlite3_column_text(st, 3), nullptr);
  EXPECT_EQ(sqlite3_column_type(st, 4), SQLITE_BLOB);
  EXPECT_EQ(sqlite3_column_bytes(st, 4), 3);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 4)), "abc");
  // Slow coercion paths (ColumnInt64Slow / ColumnDoubleSlow / ColumnBytesSlow / ColumnTextSlow).
  EXPECT_EQ(sqlite3_column_int64(st, 2), 42);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 2), 42.0);
  EXPECT_EQ(sqlite3_column_bytes(st, 0), 5);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "12345");
  // Out-of-bounds indices.
  EXPECT_EQ(sqlite3_column_type(st, -1), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_type(st, 5), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_int64(st, 5), 0);
  EXPECT_EQ(sqlite3_column_text(st, 5), nullptr);

  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int64(st, 0), -7);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 2), 3.5);
  EXPECT_EQ(sqlite3_column_int64(st, 3), 99);

  ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
  // After DONE, cached row must be cleared.
  EXPECT_EQ(sqlite3_data_count(st), 0);
  EXPECT_EQ(sqlite3_column_type(st, 0), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_int64(st, 0), 0);
  EXPECT_EQ(sqlite3_column_text(st, 2), nullptr);

  // Re-step after Reset and verify mid-row Reset clears cached row.
  ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_data_count(st), 5);
  EXPECT_EQ(sqlite3_column_int64(st, 0), 12345);
  ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
  EXPECT_EQ(sqlite3_data_count(st), 0);
  EXPECT_EQ(sqlite3_column_type(st, 0), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_int64(st, 0), 0);

  // 2. Non-VM rows (PRAGMA / EXPLAIN) via cached row pointer.
  {
    sqlite3_stmt* ps = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "PRAGMA table_info(r);", -1, &ps, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(ps), SQLITE_ROW);
    EXPECT_EQ(sqlite3_data_count(ps), 6);
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(ps, 1)), "id");
    ASSERT_EQ(sqlite3_finalize(ps), SQLITE_OK);
  }

  // 3. Trace callback reading columns via cached row pointer during StepSlow, plus deferred
  // finalize during SQLITE_TRACE_ROW clearing cached row cleanly.
  std::vector<std::int64_t> traced_ids;
  ASSERT_EQ(sqlite3_trace_v2(
                db, SQLITE_TRACE_ROW,
                [](unsigned mask, void* ctx, void* p, void*) -> int {
                  if ((mask & SQLITE_TRACE_ROW) != 0U) {
                    auto* ids = static_cast<std::vector<std::int64_t>*>(ctx);
                    auto* s = static_cast<sqlite3_stmt*>(p);
                    ids->push_back(sqlite3_column_int64(s, 0));
                  }
                  return 0;
                },
                &traced_ids),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
  EXPECT_EQ(traced_ids, (std::vector<std::int64_t>{12345, -7}));
  ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
  ASSERT_EQ(sqlite3_trace_v2(
                db, SQLITE_TRACE_ROW,
                [](unsigned mask, void*, void* p, void*) -> int {
                  if ((mask & SQLITE_TRACE_ROW) != 0U) {
                    (void)sqlite3_finalize(static_cast<sqlite3_stmt*>(p));
                  }
                  return 0;
                },
                nullptr),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_step(st), SQLITE_MISUSE);
  ASSERT_EQ(sqlite3_trace_v2(db, 0U, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

  // 4. Contended sqlite3_mutex::EnterContended() + cross-thread held/notheld + unbalanced leave.
  sqlite3_mutex* mtx = sqlite3_mutex_alloc(SQLITE_MUTEX_RECURSIVE);
  ASSERT_NE(mtx, nullptr);
  sqlite3_mutex_leave(mtx);  // Unbalanced leave on unheld mutex must be a safe no-op.
  sqlite3_mutex_enter(mtx);
  EXPECT_EQ(sqlite3_mutex_held(mtx), 1);
  std::atomic<bool> worker_waiting{false};
  std::atomic<bool> worker_acquired{false};
  std::atomic<int> worker_saw_held_before{1};
  std::atomic<int> worker_saw_held_after{0};
  std::thread waiter([&]() {
    worker_saw_held_before.store(sqlite3_mutex_held(mtx), std::memory_order_release);
    worker_waiting.store(true, std::memory_order_release);
    sqlite3_mutex_enter(mtx);  // Blocks in EnterContended() until main thread releases.
    worker_saw_held_after.store(sqlite3_mutex_held(mtx), std::memory_order_release);
    worker_acquired.store(true, std::memory_order_release);
    sqlite3_mutex_leave(mtx);
  });
  while (!worker_waiting.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  EXPECT_FALSE(worker_acquired.load(std::memory_order_acquire));
  sqlite3_mutex_leave(mtx);
  waiter.join();
  EXPECT_EQ(worker_saw_held_before.load(std::memory_order_acquire), 0);
  EXPECT_EQ(worker_saw_held_after.load(std::memory_order_acquire), 1);
  EXPECT_TRUE(worker_acquired.load(std::memory_order_acquire));
  EXPECT_EQ(sqlite3_mutex_held(mtx), 0);
  sqlite3_mutex_free(mtx);
}

}  // namespace
