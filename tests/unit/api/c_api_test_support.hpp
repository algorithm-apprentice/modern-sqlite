#ifndef MODERN_SQLITE_TESTS_UNIT_API_C_API_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_API_C_API_TEST_SUPPORT_HPP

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

namespace c_api_test_support {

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

void CustomAggStep(sqlite3_context* ctx, int argc, sqlite3_value** argv);
void CustomAggFinal(sqlite3_context* ctx);
void CustomScalarWithAux(sqlite3_context* ctx, int argc, sqlite3_value** argv);
void CustomErrorFunc(sqlite3_context* ctx, int /*argc*/, sqlite3_value** /*argv*/);
int ReverseCollation(void* arg, int len1, const void* s1, int len2, const void* s2);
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
                    char**);
int TestVtabBestIndex(sqlite3_vtab*, sqlite3_index_info* info);
int TestVtabDisconnect(sqlite3_vtab* pVTab);
int TestVtabDestroy(sqlite3_vtab* pVTab);
int TestVtabOpen(sqlite3_vtab*, sqlite3_vtab_cursor** ppCursor);
int TestVtabClose(sqlite3_vtab_cursor* pCursor);
int TestVtabFilter(sqlite3_vtab_cursor* pCursor, int idxNum, const char* idxStr, int argc,
                   sqlite3_value** argv);
int TestVtabNext(sqlite3_vtab_cursor* pCursor);
int TestVtabEof(sqlite3_vtab_cursor* pCursor);
int TestVtabColumn(sqlite3_vtab_cursor* pCursor,  // NOLINT(misc-const-correctness)
                   sqlite3_context* ctx, int iCol);
int TestVtabRowid(sqlite3_vtab_cursor* pCursor,  // NOLINT(misc-const-correctness)
                  sqlite3_int64* pRowid);
int TestVtabUpdate(sqlite3_vtab* pVTab,  // NOLINT(misc-const-correctness)
                   int argc,
                   sqlite3_value** argv,  // NOLINT(misc-const-correctness)
                   sqlite3_int64* pRowid);
int TestVtabBegin(sqlite3_vtab* pVTab);
int TestVtabRollback(sqlite3_vtab* pVTab);
void TestVtabModuleDestroy(void* pAux);

}  // namespace c_api_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_API_C_API_TEST_SUPPORT_HPP
