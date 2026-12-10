#define SQLITE_CORE 1

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"
#include "modern_sqlite/api/sqlite3ext.h"

namespace {

class ScopedTempDir final {
 public:
  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto now_ns =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    path_ = std::filesystem::temp_directory_path() /
            ("modern_sqlite_loadext_" + std::string{tag} + "_" + std::to_string(now_ns) + "_" +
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

  [[nodiscard]] std::filesystem::path Path(std::string_view name) const { return path_ / name; }

 private:
  std::filesystem::path path_;
};

void ExecSql(sqlite3* db, const char* sql) {
  char* errmsg = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &errmsg);
  const std::string msg = errmsg != nullptr ? errmsg : "";
  sqlite3_free(errmsg);
  ASSERT_EQ(rc, SQLITE_OK) << "SQL failed: " << sql << "\n  errmsg: " << msg;
}

[[nodiscard]] std::string QueryScalarText(sqlite3* db, const char* sql) {
  sqlite3_stmt* stmt = nullptr;
  const int prc = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
  EXPECT_EQ(prc, SQLITE_OK) << sql << ": " << sqlite3_errmsg(db);
  if (prc != SQLITE_OK || stmt == nullptr) {
    return "<prepare-err>";
  }
  const int src = sqlite3_step(stmt);
  std::string out = "<done>";
  if (src == SQLITE_ROW) {
    if (sqlite3_column_type(stmt, 0) == SQLITE_NULL) {
      out = "NULL";
    } else {
      const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
      out = txt != nullptr
                ? std::string{txt, static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0))}
                : std::string{};
    }
  }
  EXPECT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
  return out;
}

std::atomic<int> g_pointer_destroy_count{0};
void CountPointerDestroy(void* p) {
  g_pointer_destroy_count.fetch_add(1, std::memory_order_relaxed);
  delete static_cast<int*>(p);
}

// NOLINTNEXTLINE(misc-const-correctness)
void ReadCppPtrFunc(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  if (argc != 1) {
    sqlite3_result_error(ctx, "need 1 arg", -1);
    return;
  }
  const auto* p = static_cast<const int*>(sqlite3_value_pointer(argv[0], "cpp_int_ptr"));
  if (p == nullptr) {
    sqlite3_result_null(ctx);
    return;
  }
  sqlite3_result_int(ctx, *p);
}

// Verifies sqlite3_value_dup() strips pointer payloads (preventing UAF across xDlClose).
// NOLINTNEXTLINE(misc-const-correctness)
void DupStripsPtrFunc(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  if (argc != 1) {
    sqlite3_result_error(ctx, "need 1 arg", -1);
    return;
  }
  sqlite3_value* const dup = sqlite3_value_dup(argv[0]);
  const bool stripped = (dup != nullptr && sqlite3_value_pointer(dup, "cpp_int_ptr") == nullptr);
  sqlite3_value_free(dup);
  sqlite3_result_int(ctx, stripped ? 1 : 0);
}

// Verifies sqlite3_result_str SQLITE_COPY / SQLITE_XFER / SQLITE_FINISH ownership flags.
// NOLINTNEXTLINE(misc-const-correctness)
void ResultStrModesFunc(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  if (argc != 1) {
    sqlite3_result_error(ctx, "need 1 arg", -1);
    return;
  }
  const int mode = sqlite3_value_int(argv[0]);
  sqlite3_str* const s = sqlite3_str_new(sqlite3_context_db_handle(ctx));
  sqlite3_str_appendall(s, "abcdef");
  if (mode == SQLITE_COPY) {
    sqlite3_result_str(ctx, s, SQLITE_COPY);
    // SQLITE_COPY leaves `s` intact; caller still owns and frees it.
    EXPECT_EQ(sqlite3_str_length(s), 6);
    sqlite3_str_free(s);
  } else if (mode == SQLITE_XFER) {
    sqlite3_result_str(ctx, s, SQLITE_XFER);
    // SQLITE_XFER empties `s` without freeing it.
    EXPECT_EQ(sqlite3_str_length(s), 0);
    sqlite3_str_free(s);
  } else {
    sqlite3_result_str(ctx, s, SQLITE_FINISH);
  }
}

std::atomic<int> g_clientdata_destroy_count{0};
void CountClientDataDestroy(void* p) {
  g_clientdata_destroy_count.fetch_add(1, std::memory_order_relaxed);
  delete static_cast<std::string*>(p);
}

void AutoExtFunc(sqlite3_context* ctx, int, sqlite3_value**) { sqlite3_result_int(ctx, 4242); }

int AutoExtInit(sqlite3* db, char**, const sqlite3_api_routines*) {
  return sqlite3_create_function_v2(db, "auto_ext_magic", 0, SQLITE_UTF8, nullptr, AutoExtFunc,
                                    nullptr, nullptr, nullptr);
}

int AutoExtFailInit(sqlite3*, char** pzErrMsg, const sqlite3_api_routines*) {
  if (pzErrMsg != nullptr) {
    *pzErrMsg = sqlite3_mprintf("auto ext refused");
  }
  return SQLITE_ERROR;
}

TEST(CApiLoadExtensionTest, LoadableC11ExtensionFunctionsVtabAndCloseLifecycle) {
  const std::filesystem::path ext_full{MODERN_SQLITE_SAMPLE_EXT_PATH};
  ASSERT_TRUE(std::filesystem::exists(ext_full)) << ext_full;
  std::filesystem::path ext_no_suffix = ext_full;
  ext_no_suffix.replace_extension();

  const ScopedTempDir tmp{"ext_lifecycle"};
  const std::string db_path = tmp.Path("ext.db").string();

  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(db_path.c_str(), &db), SQLITE_OK);

  // 1. Disabled by default.
  char* errmsg = nullptr;
  EXPECT_EQ(sqlite3_load_extension(db, ext_full.string().c_str(), nullptr, &errmsg), SQLITE_ERROR);
  ASSERT_NE(errmsg, nullptr);
  EXPECT_NE(std::string_view{errmsg}.find("not authorized"), std::string_view::npos);
  sqlite3_free(errmsg);
  errmsg = nullptr;

  // 2. Enable via sqlite3_db_config(SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION).
  int enabled_out = 0;
  ASSERT_EQ(sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, &enabled_out),
            SQLITE_OK);
  EXPECT_EQ(enabled_out, 1);

  // 3. Failing entry point cleans up and propagates custom error message.
  EXPECT_EQ(sqlite3_load_extension(db, ext_full.string().c_str(), "sample_fail_init", &errmsg),
            SQLITE_ERROR);
  ASSERT_NE(errmsg, nullptr);
  EXPECT_NE(std::string_view{errmsg}.find("intentional extension init failure"),
            std::string_view::npos);
  sqlite3_free(errmsg);
  errmsg = nullptr;

  // 4. Missing symbol and missing library return clean errors.
  EXPECT_EQ(sqlite3_load_extension(db, ext_full.string().c_str(), "no_such_entry", &errmsg),
            SQLITE_ERROR);
  EXPECT_NE(errmsg, nullptr);
  sqlite3_free(errmsg);
  errmsg = nullptr;

  EXPECT_EQ(
      sqlite3_load_extension(db, tmp.Path("does_not_exist").string().c_str(), nullptr, &errmsg),
      SQLITE_ERROR);
  EXPECT_NE(errmsg, nullptr);
  sqlite3_free(errmsg);
  errmsg = nullptr;

  // 5. Copy to `libsample_loadable_ext0.<ext>` to verify SQLite's exact lib-stripping +
  // ASCII-alpha default entry-point derivation (`sqlite3_sampleloadableext_init`) AND
  // automatic platform suffix appending!
  const std::filesystem::path aliased_ext =
      tmp.Path("libsample_loadable_ext0" + ext_full.extension().string());
  std::error_code copy_ec;
  std::filesystem::copy_file(ext_full, aliased_ext, copy_ec);
  ASSERT_FALSE(copy_ec) << copy_ec.message();
  std::filesystem::path aliased_no_suffix = aliased_ext;
  aliased_no_suffix.replace_extension();

  ASSERT_EQ(sqlite3_load_extension(db, aliased_no_suffix.string().c_str(), nullptr, &errmsg),
            SQLITE_OK)
      << (errmsg != nullptr ? errmsg : "");
  EXPECT_EQ(errmsg, nullptr);

  // Exercise scalar function, sqlite3_str_* builder + sqlite3_result_str(SQLITE_FINISH), and
  // pointer passing across scalar function calls.
  EXPECT_EQ(QueryScalarText(db, "SELECT ext_add(19, 23)"), "42");
  EXPECT_EQ(QueryScalarText(db, "SELECT ext_add(19, NULL)"), "NULL");
  EXPECT_EQ(QueryScalarText(db, "SELECT ext_concat_str('hi', 'world', '-')"), "hi--world[4]");
  EXPECT_EQ(QueryScalarText(db, "SELECT ext_read_box(ext_make_box(777))"), "777");
  EXPECT_EQ(QueryScalarText(db, "SELECT ext_read_wrong_box(ext_make_box(777))"), "NULL");
  EXPECT_EQ(QueryScalarText(db, "SELECT typeof(ext_make_box(777))"), "null");

  // Exercise sqlite3_set_clientdata / sqlite3_get_clientdata from inside the C extension!
  g_clientdata_destroy_count.store(0, std::memory_order_relaxed);
  auto* tag = new std::string{"modern-sqlite-v16"};
  ASSERT_EQ(sqlite3_set_clientdata(db, "sample_ext_tag", const_cast<char*>(tag->c_str()), nullptr),
            SQLITE_OK);
  EXPECT_EQ(QueryScalarText(db, "SELECT ext_clientdata_echo()"), "modern-sqlite-v16");
  ASSERT_EQ(sqlite3_set_clientdata(db, "sample_ext_tag", tag, CountClientDataDestroy), SQLITE_OK);

  // Exercise shadow-table virtual table with cached prepared statements, LIMIT & LIMIT+OFFSET,
  // and clean close/reopen lifecycle.
  ExecSql(db, "CREATE VIRTUAL TABLE kv USING ext_kv");
  ExecSql(db,
          "INSERT INTO kv(rowid, k, v) VALUES (1, 'one', 10), (2, 'two', 20), (3, 'three', 30)");
  EXPECT_EQ(QueryScalarText(db, "SELECT group_concat(k, ',') FROM (SELECT k FROM kv LIMIT 2)"),
            "one,two");
  EXPECT_EQ(
      QueryScalarText(db, "SELECT group_concat(k, ',') FROM (SELECT k FROM kv LIMIT 2 OFFSET 1)"),
      "two,three");
  ExecSql(db, "DELETE FROM kv WHERE rowid = 2");
  EXPECT_EQ(QueryScalarText(db, "SELECT group_concat(k, ',') FROM kv"), "one,three");

  // User statement open -> sqlite3_close MUST return SQLITE_BUSY; once finalized, sqlite3_close
  // MUST succeed (SQLITE_OK) even though `ext_kv` holds cached internal prepared statements!
  sqlite3_stmt* user_stmt = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT 1", -1, &user_stmt, nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_close(db), SQLITE_BUSY);
  ASSERT_EQ(sqlite3_finalize(user_stmt), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  EXPECT_EQ(g_clientdata_destroy_count.load(std::memory_order_relaxed), 1);

  // Reopen, load extension, verify persisted shadow-table data (re-entrant xConnect!) + DROP TABLE.
  ASSERT_EQ(sqlite3_open(db_path.c_str(), &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_enable_load_extension(db, 1), SQLITE_OK);
  ASSERT_EQ(sqlite3_load_extension(db, ext_no_suffix.string().c_str(), nullptr, &errmsg), SQLITE_OK)
      << (errmsg != nullptr ? errmsg : "");
  EXPECT_EQ(QueryScalarText(db, "SELECT group_concat(k || '=' || v, ';') FROM kv"),
            "one=10;three=30");
  ExecSql(db, "DROP TABLE kv");
  EXPECT_EQ(QueryScalarText(db, "PRAGMA integrity_check"), "ok");

  // Permanent load (`SQLITE_OK_LOAD_PERMANENTLY`) returns SQLITE_OK and survives cleanly.
  ASSERT_EQ(sqlite3_load_extension(db, ext_full.string().c_str(), "sample_perm_init", &errmsg),
            SQLITE_OK)
      << (errmsg != nullptr ? errmsg : "");
  EXPECT_EQ(QueryScalarText(db, "SELECT ext_perm_tag()"), "loaded-permanently");

  // Verify sqlite3_close_v2 zombie cleanup with user statement + active vtab cached statements.
  ExecSql(db, "CREATE VIRTUAL TABLE kv2 USING ext_kv");
  ExecSql(db, "INSERT INTO kv2(rowid, k, v) VALUES (1, 'z', 99)");
  ExecSql(db, "DELETE FROM kv2 WHERE rowid = 1");
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT ext_perm_tag()", -1, &user_stmt, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close_v2(db), SQLITE_OK);
  ASSERT_EQ(sqlite3_finalize(user_stmt), SQLITE_OK);
}

TEST(CApiLoadExtensionTest, AutoExtensionPointerStrBuilderAndUtilities) {
  // 1. sqlite3_auto_extension / cancel / reset
  sqlite3_reset_auto_extension();
  const auto auto_fn = reinterpret_cast<void (*)()>(&AutoExtInit);

  ASSERT_EQ(sqlite3_auto_extension(auto_fn), SQLITE_OK);
  ASSERT_EQ(sqlite3_auto_extension(auto_fn), SQLITE_OK);  // idempotent

  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  EXPECT_EQ(QueryScalarText(db, "SELECT auto_ext_magic()"), "4242");

  // 2. sqlite3_bind_pointer + sqlite3_value_dup pointer stripping + destructor on error/finalize
  ASSERT_EQ(sqlite3_create_function_v2(db, "read_cpp_ptr", 1, SQLITE_UTF8, nullptr, ReadCppPtrFunc,
                                       nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "dup_strips_ptr", 1, SQLITE_UTF8, nullptr,
                                       DupStripsPtrFunc, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "result_str_mode", 1, SQLITE_UTF8, nullptr,
                                       ResultStrModesFunc, nullptr, nullptr, nullptr),
            SQLITE_OK);

  g_pointer_destroy_count.store(0, std::memory_order_relaxed);
  sqlite3_stmt* stmt = nullptr;
  ASSERT_EQ(
      sqlite3_prepare_v2(db, "SELECT read_cpp_ptr(?1), dup_strips_ptr(?1)", -1, &stmt, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_pointer(stmt, 1, new int{99}, "cpp_int_ptr", CountPointerDestroy),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int(stmt, 0), 99);
  EXPECT_EQ(sqlite3_column_int(stmt, 1), 1);
  ASSERT_EQ(sqlite3_reset(stmt), SQLITE_OK);
  // Out-of-range bind on reset stmt must return SQLITE_RANGE AND still invoke xDestroy!
  EXPECT_EQ(sqlite3_bind_pointer(stmt, 99, new int{11}, "cpp_int_ptr", CountPointerDestroy),
            SQLITE_RANGE);
  EXPECT_EQ(g_pointer_destroy_count.load(std::memory_order_relaxed), 1);
  ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
  EXPECT_EQ(g_pointer_destroy_count.load(std::memory_order_relaxed), 2);

  // 3. sqlite3_str_* + sqlite3_result_str(SQLITE_COPY / SQLITE_XFER / SQLITE_FINISH)
  EXPECT_EQ(QueryScalarText(db, "SELECT result_str_mode(0)"), "abcdef");
  EXPECT_EQ(QueryScalarText(db, "SELECT result_str_mode(1)"), "abcdef");
  EXPECT_EQ(QueryScalarText(db, "SELECT result_str_mode(2)"), "abcdef");

  sqlite3_str* const s = sqlite3_str_new(db);
  ASSERT_NE(s, nullptr);
  sqlite3_str_append(s, "hello!", 5);
  sqlite3_str_appendchar(s, 1, ' ');
  sqlite3_str_appendf(s, "%s=%d", "x", 7);
  EXPECT_EQ(sqlite3_str_errcode(s), SQLITE_OK);
  EXPECT_EQ(sqlite3_str_length(s), 9);
  EXPECT_STREQ(sqlite3_str_value(s), "hello x=7");
  // Negative N on sqlite3_str_truncate must be a no-op (per SQLite 3.54.0).
  sqlite3_str_truncate(s, -5);
  EXPECT_EQ(sqlite3_str_length(s), 9);
  sqlite3_str_truncate(s, 5);
  char* const finished = sqlite3_str_finish(s);
  ASSERT_NE(finished, nullptr);
  EXPECT_STREQ(finished, "hello");
  sqlite3_free(finished);

  // 4. UTF-8 sqlite3_strglob / sqlite3_strlike, sqlite3_set_errmsg, and non-clobbering
  // sqlite3_overload_function!
  EXPECT_EQ(sqlite3_strglob("a*c?", "abbbcd"), 0);
  EXPECT_NE(sqlite3_strglob("a*c?", "Abcd"), 0);
  EXPECT_EQ(sqlite3_strglob("?", "\xC3\xA9"), 0);     // UTF-8 2-byte 'é' matches single '?'
  EXPECT_EQ(sqlite3_strglob("[^a]", "\xC3\xA9"), 0);  // UTF-8 'é' matches '[^a]'
  EXPECT_EQ(sqlite3_strlike("a!%b_c", "A%BxC", '!'), 0);
  EXPECT_EQ(sqlite3_strlike("_", "\xC3\xA9", 0U), 0);  // UTF-8 'é' matches single '_'
  EXPECT_NE(sqlite3_strlike("%", "", '%'), 0);         // escaped '%' does not match empty string
  EXPECT_NE(sqlite3_strlike("a!%b_c", "AxxBxC", '!'), 0);

  EXPECT_EQ(sqlite3_set_errmsg(db, SQLITE_ERROR, "custom msg"), SQLITE_OK);
  EXPECT_EQ(sqlite3_errcode(db), SQLITE_ERROR);
  EXPECT_STREQ(sqlite3_errmsg(db), "custom msg");

  // sqlite3_overload_function must NOT overwrite existing built-in (exact or variadic) functions!
  EXPECT_EQ(sqlite3_overload_function(db, "length", 1), SQLITE_OK);
  EXPECT_EQ(QueryScalarText(db, "SELECT length('abc')"), "3");
  EXPECT_EQ(sqlite3_overload_function(db, "coalesce", -1), SQLITE_OK);
  EXPECT_EQ(QueryScalarText(db, "SELECT coalesce(NULL, 5)"), "5");
  EXPECT_EQ(sqlite3_overload_function(db, "min", 2), SQLITE_OK);
  EXPECT_EQ(QueryScalarText(db, "SELECT min(9, 4)"), "4");
  EXPECT_EQ(sqlite3_overload_function(db, "custom_overloaded_op", 2), SQLITE_OK);
  EXPECT_NE(sqlite3_exec(db, "SELECT custom_overloaded_op(1, 2)", nullptr, nullptr, nullptr),
            SQLITE_OK);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

  // 5. Cancel + failing auto extension on sqlite3_open
  EXPECT_EQ(sqlite3_cancel_auto_extension(auto_fn), 1);
  EXPECT_EQ(sqlite3_cancel_auto_extension(auto_fn), 0);

  const auto fail_fn = reinterpret_cast<void (*)()>(&AutoExtFailInit);
  ASSERT_EQ(sqlite3_auto_extension(fail_fn), SQLITE_OK);
  db = nullptr;
  EXPECT_EQ(sqlite3_open(":memory:", &db), SQLITE_ERROR);
  ASSERT_NE(db, nullptr);
  EXPECT_STREQ(sqlite3_errmsg(db), "auto ext refused");
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  sqlite3_reset_auto_extension();
}

}  // namespace
