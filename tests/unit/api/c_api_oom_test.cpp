#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <new>
#include <optional>
#include <string>
#include <string_view>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "modern_sqlite/api/sqlite3.h"
#include "tests/support/aligned_allocation.hpp"

// NOLINTBEGIN(modernize-use-std-print)
namespace {

bool g_counting = false;
std::size_t g_alloc_index = 0U;
std::optional<std::size_t> g_fail_at;
bool g_oom_triggered = false;

void BeforeAllocation() {
  if (!g_counting) {
    return;
  }
  const std::size_t current = g_alloc_index++;
  if (g_fail_at.has_value() && current == *g_fail_at) {
    g_oom_triggered = true;
    throw std::bad_alloc{};
  }
}

[[nodiscard]] void* Allocate(std::size_t size) {
  BeforeAllocation();
  if (void* ptr = std::malloc(size == 0U ? 1U : size); ptr != nullptr) {
    return ptr;
  }
  throw std::bad_alloc{};
}

[[nodiscard]] void* AllocateAligned(std::size_t size, std::size_t alignment) {
  BeforeAllocation();
  void* ptr = nullptr;
  if (modern_sqlite::test_support::AllocateAligned(&ptr, alignment,
                                                   size == 0U ? alignment : size) == 0) {
    return ptr;
  }
  throw std::bad_alloc{};
}

struct ScopedOomBudget final {
  explicit ScopedOomBudget(std::size_t fail_index) noexcept {
    g_alloc_index = 0U;
    g_fail_at = fail_index;
    g_oom_triggered = false;
    g_counting = true;
  }
  ~ScopedOomBudget() noexcept {
    g_counting = false;
    g_fail_at.reset();
  }
  ScopedOomBudget(const ScopedOomBudget&) = delete;
  ScopedOomBudget& operator=(const ScopedOomBudget&) = delete;
};

struct ScopedOomPause final {
  bool prev = false;
  ScopedOomPause() noexcept : prev(g_counting) { g_counting = false; }
  ~ScopedOomPause() noexcept { g_counting = prev; }
  ScopedOomPause(const ScopedOomPause&) = delete;
  ScopedOomPause& operator=(const ScopedOomPause&) = delete;
};

[[nodiscard]] std::uint64_t CurrentProcessId() noexcept {
#if defined(_WIN32)
  return static_cast<std::uint64_t>(::_getpid());
#else
  return static_cast<std::uint64_t>(::getpid());
#endif
}

[[nodiscard]] std::string PathToUtf8(const std::filesystem::path& path) {
  const std::u8string u8 = path.u8string();
  return std::string{reinterpret_cast<const char*>(u8.data()), u8.size()};
}

class TempDir final {
 public:
  explicit TempDir(std::string_view tag) {
    const ScopedOomPause pause;
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto now =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::temp_directory_path(ec);
    if (ec) {
      return;
    }
    path_ = root / ("modern_sqlite_capi_oom_" + std::string{tag} + "_" +
                    std::to_string(CurrentProcessId()) + "_" + std::to_string(now) + "_" +
                    std::to_string(id));
    std::filesystem::remove_all(path_, ec);
    ec.clear();
    created_ = std::filesystem::create_directories(path_, ec) && !ec;
  }
  ~TempDir() {
    const ScopedOomPause pause;
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] bool valid() const noexcept { return created_; }
  [[nodiscard]] std::string db_path(std::string_view name = "oom.db") const {
    return PathToUtf8(path_ / name);
  }

 private:
  std::filesystem::path path_{};
  bool created_ = false;
};

// ============================================================================
// Custom wrapping sqlite3_vfs for P0-1, P0-2, P0-4, P0-5, P1-5 testing
// ============================================================================

struct WrapFile final {
  sqlite3_file base{};
  sqlite3_file* inner = nullptr;
  sqlite3* reentrant_db = nullptr;
  int reentrant_fcntl_calls = 0;
};

struct WrapVfsState final {
  sqlite3_vfs* inner = nullptr;
  sqlite3* reentrant_db = nullptr;
  bool fail_xopen_with_ioerr = false;
};

int WrapClose(sqlite3_file* f) {
  auto* const wf = reinterpret_cast<WrapFile*>(f);
  int rc = SQLITE_OK;
  if (wf->inner != nullptr && wf->inner->pMethods != nullptr &&
      wf->inner->pMethods->xClose != nullptr) {
    rc = wf->inner->pMethods->xClose(wf->inner);
  }
  std::free(wf->inner);
  wf->inner = nullptr;
  return rc;
}
// NOLINTBEGIN(misc-const-correctness)
int WrapRead(sqlite3_file* f, void* buf, int iAmt, sqlite3_int64 iOfst) {
  const auto* const wf = reinterpret_cast<const WrapFile*>(f);
  return wf->inner->pMethods->xRead(wf->inner, buf, iAmt, iOfst);
}
int WrapWrite(sqlite3_file* f, const void* buf, int iAmt, sqlite3_int64 iOfst) {
  const auto* const wf = reinterpret_cast<const WrapFile*>(f);
  return wf->inner->pMethods->xWrite(wf->inner, buf, iAmt, iOfst);
}
int WrapTruncate(sqlite3_file* f, sqlite3_int64 size) {
  const auto* const wf = reinterpret_cast<const WrapFile*>(f);
  return wf->inner->pMethods->xTruncate(wf->inner, size);
}
int WrapSync(sqlite3_file* f, int flags) {
  const auto* const wf = reinterpret_cast<const WrapFile*>(f);
  return wf->inner->pMethods->xSync(wf->inner, flags);
}
int WrapFileSize(sqlite3_file* f, sqlite3_int64* pSize) {
  const auto* const wf = reinterpret_cast<const WrapFile*>(f);
  return wf->inner->pMethods->xFileSize(wf->inner, pSize);
}
int WrapLock(sqlite3_file* f, int lock) {
  const auto* const wf = reinterpret_cast<const WrapFile*>(f);
  return wf->inner->pMethods->xLock(wf->inner, lock);
}
int WrapUnlock(sqlite3_file* f, int lock) {
  const auto* const wf = reinterpret_cast<const WrapFile*>(f);
  return wf->inner->pMethods->xUnlock(wf->inner, lock);
}
int WrapCheckReservedLock(sqlite3_file* f, int* pResOut) {
  const auto* const wf = reinterpret_cast<const WrapFile*>(f);
  return wf->inner->pMethods->xCheckReservedLock(wf->inner, pResOut);
}
int WrapFileControl(sqlite3_file* f, int op, void* pArg) {
  auto* const wf = reinterpret_cast<WrapFile*>(f);
  if (op == 9001 && wf->reentrant_db != nullptr) {
    // Re-enter sqlite3_file_control while custom xFileControl is executing (P0-5 regression).
    sqlite3_file* queried = nullptr;
    const int inner_rc = sqlite3_file_control(wf->reentrant_db, "main", SQLITE_FCNTL_FILE_POINTER,
                                              static_cast<void*>(&queried));
    ++wf->reentrant_fcntl_calls;
    if (pArg != nullptr) {
      *static_cast<int*>(pArg) = (inner_rc == SQLITE_OK && queried == f) ? 42 : -1;
    }
    return SQLITE_OK;
  }
  return wf->inner->pMethods->xFileControl(wf->inner, op, pArg);
}
int WrapSectorSize(sqlite3_file* f) {
  const auto* const wf = reinterpret_cast<const WrapFile*>(f);
  return wf->inner->pMethods->xSectorSize(wf->inner);
}
int WrapDeviceCharacteristics(sqlite3_file* f) {
  const auto* const wf = reinterpret_cast<const WrapFile*>(f);
  return wf->inner->pMethods->xDeviceCharacteristics(wf->inner);
}
// NOLINTEND(misc-const-correctness)

const sqlite3_io_methods kWrapIoMethods{
    .iVersion = 1,
    .xClose = WrapClose,
    .xRead = WrapRead,
    .xWrite = WrapWrite,
    .xTruncate = WrapTruncate,
    .xSync = WrapSync,
    .xFileSize = WrapFileSize,
    .xLock = WrapLock,
    .xUnlock = WrapUnlock,
    .xCheckReservedLock = WrapCheckReservedLock,
    .xFileControl = WrapFileControl,
    .xSectorSize = WrapSectorSize,
    .xDeviceCharacteristics = WrapDeviceCharacteristics,
    .xShmMap = nullptr,
    .xShmLock = nullptr,
    .xShmBarrier = nullptr,
    .xShmUnmap = nullptr,
    .xFetch = nullptr,
    .xUnfetch = nullptr,
};

int WrapOpen(sqlite3_vfs* vfs,  // NOLINT(misc-const-correctness)
             const char* zName, sqlite3_file* pFile, int flags, int* pOutFlags) {
  const auto* const st = static_cast<const WrapVfsState*>(vfs->pAppData);
  if (st->fail_xopen_with_ioerr) {
    return SQLITE_IOERR;
  }
  auto* const wf = reinterpret_cast<WrapFile*>(pFile);
  wf->inner =
      static_cast<sqlite3_file*>(std::calloc(1U, static_cast<std::size_t>(st->inner->szOsFile)));
  if (wf->inner == nullptr) {
    return SQLITE_NOMEM;
  }
  const int rc = st->inner->xOpen(st->inner, zName, wf->inner, flags, pOutFlags);
  if (rc != SQLITE_OK) {
    std::free(wf->inner);
    wf->inner = nullptr;
    return rc;
  }
  wf->base.pMethods = &kWrapIoMethods;
  wf->reentrant_db = st->reentrant_db;
  return SQLITE_OK;
}
int WrapDelete(sqlite3_vfs* vfs,  // NOLINT(misc-const-correctness)
               const char* zName, int syncDir) {
  const auto* const st = static_cast<const WrapVfsState*>(vfs->pAppData);
  return st->inner->xDelete(st->inner, zName, syncDir);
}
int WrapAccess(sqlite3_vfs* vfs,  // NOLINT(misc-const-correctness)
               const char* zName, int flags, int* pResOut) {
  const auto* const st = static_cast<const WrapVfsState*>(vfs->pAppData);
  return st->inner->xAccess(st->inner, zName, flags, pResOut);
}
int WrapFullPathname(sqlite3_vfs* vfs,  // NOLINT(misc-const-correctness)
                     const char* zName, int nOut, char* zOut) {
  const auto* const st = static_cast<const WrapVfsState*>(vfs->pAppData);
  return st->inner->xFullPathname(st->inner, zName, nOut, zOut);
}

[[nodiscard]] bool TestOpenCustomVfsAndRandomnessOom() {
  const TempDir dir{"vfs"};
  if (!dir.valid()) {
    return false;
  }
  const std::string db_file = dir.db_path("wrap.db");

  sqlite3_vfs* const base_vfs = sqlite3_vfs_find(nullptr);
  if (base_vfs == nullptr) {
    return false;
  }
  WrapVfsState state{.inner = base_vfs};
  sqlite3_vfs wrap_vfs{};
  wrap_vfs.iVersion = 1;
  wrap_vfs.szOsFile = static_cast<int>(sizeof(WrapFile));
  // Exercise INT_MAX mxPathname clamping (P1-5) and null xRandomness fallback (P0-2).
  wrap_vfs.mxPathname = INT_MAX;
  wrap_vfs.zName = "c_api_oom_wrap_vfs";
  wrap_vfs.pAppData = &state;
  wrap_vfs.xOpen = WrapOpen;
  wrap_vfs.xDelete = WrapDelete;
  wrap_vfs.xAccess = WrapAccess;
  wrap_vfs.xFullPathname = WrapFullPathname;
  wrap_vfs.xRandomness = nullptr;

  if (sqlite3_vfs_register(&wrap_vfs, 0) != SQLITE_OK) {
    return false;
  }

  constexpr int kOpenRwCreate = static_cast<int>(static_cast<unsigned>(SQLITE_OPEN_READWRITE) |
                                                 static_cast<unsigned>(SQLITE_OPEN_CREATE));
  constexpr int kOpenRwCreateUri = static_cast<int>(static_cast<unsigned>(SQLITE_OPEN_READWRITE) |
                                                    static_cast<unsigned>(SQLITE_OPEN_CREATE) |
                                                    static_cast<unsigned>(SQLITE_OPEN_URI));

  // 1. OOM sweep on sqlite3_open_v2 with custom VFS (exercises P0-1 CreateCAbiVfsAdapter OOM
  //    and P0-4 CAbiVfsAdapter / CAbiFileAdapter OOM).
  std::size_t injected = 0U;
  bool open_completed = false;
  for (std::size_t fail_at = 0U; fail_at < 512U; ++fail_at) {
    sqlite3* db = nullptr;
    int rc = SQLITE_OK;
    {
      const ScopedOomBudget budget{fail_at};
      rc = sqlite3_open_v2(db_file.c_str(), &db, kOpenRwCreateUri, "c_api_oom_wrap_vfs");
    }
    if (db != nullptr) {
      if (sqlite3_close(db) != SQLITE_OK) {
        std::fprintf(stderr, "[open_custom_vfs] close failed at #%zu\n", fail_at);
        sqlite3_vfs_unregister(&wrap_vfs);
        return false;
      }
    }
    if (!g_oom_triggered) {
      if (rc != SQLITE_OK) {
        std::fprintf(stderr, "[open_custom_vfs] unexpected rc=%d without OOM\n", rc);
        sqlite3_vfs_unregister(&wrap_vfs);
        return false;
      }
      open_completed = true;
      break;
    }
    ++injected;
  }
  if (!open_completed) {
    std::fprintf(stderr, "[open_custom_vfs] sweep did not reach completion\n");
    sqlite3_vfs_unregister(&wrap_vfs);
    return false;
  }

  // 2. Failing xOpen under simultaneous OOM (exercises ErrorFromVfsRc noexcept P0-4).
  state.fail_xopen_with_ioerr = true;
  for (std::size_t fail_at = 0U; fail_at < 20U; ++fail_at) {
    sqlite3* db = nullptr;
    {
      const ScopedOomBudget budget{fail_at};
      [[maybe_unused]] const int rc =
          sqlite3_open_v2(db_file.c_str(), &db, kOpenRwCreate, "c_api_oom_wrap_vfs");
    }
    if (db != nullptr) {
      sqlite3_close(db);
    }
    if (!g_oom_triggered) {
      break;
    }
  }
  state.fail_xopen_with_ioerr = false;

  // 3. Re-entrant sqlite3_file_control from inside custom xFileControl (P0-5 deadlock regression).
  {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(db_file.c_str(), &db, kOpenRwCreate, "c_api_oom_wrap_vfs") != SQLITE_OK ||
        db == nullptr) {
      sqlite3_vfs_unregister(&wrap_vfs);
      return false;
    }
    sqlite3_file* main_f = nullptr;
    if (sqlite3_file_control(db, "main", SQLITE_FCNTL_FILE_POINTER, static_cast<void*>(&main_f)) !=
            SQLITE_OK ||
        main_f == nullptr) {
      sqlite3_close(db);
      sqlite3_vfs_unregister(&wrap_vfs);
      return false;
    }
    reinterpret_cast<WrapFile*>(main_f)->reentrant_db = db;
    int out_marker = 0;
    const int fc_rc = sqlite3_file_control(db, "main", 9001, &out_marker);
    if (fc_rc != SQLITE_OK || out_marker != 42) {
      std::fprintf(stderr, "[reentrant_fcntl] failed rc=%d marker=%d\n", fc_rc, out_marker);
      sqlite3_close(db);
      sqlite3_vfs_unregister(&wrap_vfs);
      return false;
    }
    sqlite3_close(db);
  }

  // 4. sqlite3_randomness with custom default VFS having xRandomness == nullptr under OOM (P0-2).
  sqlite3_vfs_register(&wrap_vfs, 1);
  for (std::size_t fail_at = 0U; fail_at < 8U; ++fail_at) {
    std::array<unsigned char, 16> buf{};
    const ScopedOomBudget budget{fail_at};
    sqlite3_randomness(static_cast<int>(buf.size()), buf.data());
  }
  sqlite3_vfs_unregister(&wrap_vfs);

  // 5. URI open OOM sweep (P1-2).
  for (std::size_t fail_at = 0U; fail_at < 40U; ++fail_at) {
    sqlite3* db = nullptr;
    {
      const ScopedOomBudget budget{fail_at};
      [[maybe_unused]] const int rc = sqlite3_open_v2("file::memory:?cache=shared&custom=value",
                                                      &db, kOpenRwCreateUri, nullptr);
    }
    if (db != nullptr) {
      sqlite3_close(db);
    }
    if (!g_oom_triggered) {
      break;
    }
  }
  return injected > 0U;
}

[[nodiscard]] bool TestPrepareBindStepColumnExecGetTableOom() {
  // 1. P0-9: OOM inside RefreshColumnMetadata during sqlite3_step after ALTER TABLE.
  std::size_t step_meta_injected = 0U;
  bool step_meta_completed = false;
  for (std::size_t fail_at = 0U; fail_at < 512U; ++fail_at) {
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK || db == nullptr) {
      return false;
    }
    if (sqlite3_exec(db, "CREATE TABLE t(a INT); INSERT INTO t VALUES (10), (20);", nullptr,
                     nullptr, nullptr) != SQLITE_OK) {
      sqlite3_close(db);
      return false;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT * FROM t ORDER BY a;", -1, &stmt, nullptr) != SQLITE_OK ||
        stmt == nullptr) {
      sqlite3_close(db);
      return false;
    }
    // Populate column_metadata_populated = true before schema change.
    if (sqlite3_column_name(stmt, 0) == nullptr) {
      sqlite3_finalize(stmt);
      sqlite3_close(db);
      return false;
    }
    if (sqlite3_exec(db, "ALTER TABLE t ADD COLUMN b TEXT DEFAULT 'x';", nullptr, nullptr,
                     nullptr) != SQLITE_OK) {
      sqlite3_finalize(stmt);
      sqlite3_close(db);
      return false;
    }
    int step_rc = SQLITE_OK;
    {
      const ScopedOomBudget budget{fail_at};
      step_rc = sqlite3_step(stmt);
    }
    if (step_rc == SQLITE_NOMEM) {
      // After OOM inside RefreshColumnMetadata, stmt MUST already be reset (not busy) so a direct
      // re-step WITHOUT calling sqlite3_reset() yields row 10 first (not row 20)!
      if (sqlite3_stmt_busy(stmt) != 0) {
        std::fprintf(stderr, "[step_refresh_meta_oom] stmt still busy after OOM #%zu\n", fail_at);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return false;
      }
      const int retry_rc = sqlite3_step(stmt);
      if (retry_rc != SQLITE_ROW || sqlite3_column_int(stmt, 0) != 10) {
        std::fprintf(stderr, "[step_refresh_meta_oom] desync after OOM #%zu: retry_rc=%d val=%d\n",
                     fail_at, retry_rc, sqlite3_column_int(stmt, 0));
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return false;
      }
      ++step_meta_injected;
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    if (!g_oom_triggered) {
      step_meta_completed = true;
      break;
    }
  }
  if (step_meta_injected == 0U || !step_meta_completed) {
    std::fprintf(stderr, "[step_refresh_meta_oom] injected=%zu completed=%d\n", step_meta_injected,
                 static_cast<int>(step_meta_completed));
    return false;
  }

  // 2. Bind custom destructor exact-once parity under OOM.
  {
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
      return false;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT ?1, ?2, ?3;", -1, &stmt, nullptr) != SQLITE_OK) {
      sqlite3_close(db);
      return false;
    }
    for (std::size_t fail_at = 0U; fail_at < 24U; ++fail_at) {
      int destroyed = 0;
      const auto dtor = [](void* p) { ++(*static_cast<int*>(p)); };
      int rc = SQLITE_OK;
      {
        const ScopedOomBudget budget{fail_at};
        rc = sqlite3_bind_pointer(stmt, 1, &destroyed, "oom_ptr", dtor);
      }
      if (rc == SQLITE_OK) {
        sqlite3_clear_bindings(stmt);
      }
      if (destroyed != 1) {
        std::fprintf(stderr, "[bind_pointer_oom] destructor count=%d at #%zu\n", destroyed,
                     fail_at);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return false;
      }
      if (!g_oom_triggered) {
        break;
      }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
  }

  // 3. P0-10: sqlite3_exec & sqlite3_get_table must never swallow column_name OOM into "".
  {
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
      return false;
    }
    if (sqlite3_exec(db, "CREATE TABLE e(alpha INT, beta TEXT); INSERT INTO e VALUES (1, 'one');",
                     nullptr, nullptr, nullptr) != SQLITE_OK) {
      sqlite3_close(db);
      return false;
    }
    bool exec_oom_completed = false;
    for (std::size_t fail_at = 0U; fail_at < 512U; ++fail_at) {
      bool saw_empty_col_name = false;
      const auto cb = [](void* ud, int ncols, char**, char** cols) -> int {
        for (int i = 0; i < ncols; ++i) {
          if (cols == nullptr || cols[i] == nullptr || cols[i][0] == '\0') {
            *static_cast<bool*>(ud) = true;
          }
        }
        return 0;
      };
      char* errmsg = nullptr;
      int rc = SQLITE_OK;
      {
        const ScopedOomBudget budget{fail_at};
        rc = sqlite3_exec(db, "SELECT alpha, beta FROM e;", cb, &saw_empty_col_name, &errmsg);
      }
      sqlite3_free(errmsg);
      if (saw_empty_col_name) {
        std::fprintf(stderr, "[exec_oom] swallowed column_name OOM into empty string at #%zu!\n",
                     fail_at);
        sqlite3_close(db);
        return false;
      }
      if (!g_oom_triggered && rc != SQLITE_OK) {
        std::fprintf(stderr, "[exec_oom] unexpected rc=%d without OOM\n", rc);
        sqlite3_close(db);
        return false;
      }
      if (!g_oom_triggered) {
        exec_oom_completed = true;
        break;
      }
    }
    if (!exec_oom_completed) {
      std::fprintf(stderr, "[exec_oom] sweep did not reach completion\n");
      sqlite3_close(db);
      return false;
    }

    // Verify callback-abort preserves sqlite3_errcode(db) == SQLITE_ABORT after stmt finalization.
    {
      char* abort_err = nullptr;
      const auto abort_cb = [](void*, int, char**, char**) -> int { return 1; };
      const int abort_rc =
          sqlite3_exec(db, "SELECT alpha, beta FROM e;", abort_cb, nullptr, &abort_err);
      sqlite3_free(abort_err);
      if (abort_rc != SQLITE_ABORT || sqlite3_errcode(db) != SQLITE_ABORT) {
        std::fprintf(stderr, "[exec_abort] rc=%d errcode=%d\n", abort_rc, sqlite3_errcode(db));
        sqlite3_close(db);
        return false;
      }
    }

    // Also sweep sqlite3_get_table under sqlite3_hard_heap_limit64!
    const sqlite3_int64 mem_before = sqlite3_memory_used();
    for (sqlite3_int64 budget = 0; budget <= 256; budget += 16) {
      sqlite3_hard_heap_limit64(mem_before + budget);
      char** table = nullptr;
      int nrows = 0;
      int ncols = 0;
      char* errmsg = nullptr;
      const int rc =
          sqlite3_get_table(db, "SELECT alpha, beta FROM e;", &table, &nrows, &ncols, &errmsg);
      sqlite3_hard_heap_limit64(0);
      if (rc == SQLITE_OK && table != nullptr) {
        if (table[0] == nullptr || table[0][0] == '\0') {
          std::fprintf(stderr, "[get_table_heap_oom] empty column header!\n");
          sqlite3_free_table(table);
          sqlite3_free(errmsg);
          sqlite3_close(db);
          return false;
        }
        sqlite3_free_table(table);
      }
      sqlite3_free(errmsg);
    }
    if (sqlite3_memory_used() != mem_before) {
      std::fprintf(stderr, "[get_table_heap_oom] leaked sqlite3_malloc bytes (%lld -> %lld)\n",
                   static_cast<long long>(mem_before),
                   static_cast<long long>(sqlite3_memory_used()));
      sqlite3_close(db);
      return false;
    }
    sqlite3_close(db);
  }
  return true;
}

[[nodiscard]] bool TestFunctionsCollationsClientDataOom() {
  sqlite3* db = nullptr;
  if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
    return false;
  }
  const auto dummy_fn = [](sqlite3_context* ctx, int, sqlite3_value**) {
    sqlite3_result_int(ctx, 1);
  };
  const auto dummy_coll = [](void*, int, const void*, int, const void*) -> int { return 0; };

  for (std::size_t fail_at = 0U; fail_at < 32U; ++fail_at) {
    int destroyed = 0;
    const auto dtor = [](void* p) { ++(*static_cast<int*>(p)); };
    int rc = SQLITE_OK;
    {
      const ScopedOomBudget budget{fail_at};
      rc = sqlite3_create_function_v2(db, "oom_scalar_fn", 0, SQLITE_UTF8, &destroyed, dummy_fn,
                                      nullptr, nullptr, dtor);
    }
    if (rc == SQLITE_OK) {
      // Remove so destructor fires exactly once.
      sqlite3_create_function_v2(db, "oom_scalar_fn", 0, SQLITE_UTF8, nullptr, nullptr, nullptr,
                                 nullptr, nullptr);
    }
    if (destroyed != 1) {
      std::fprintf(stderr, "[create_function_oom] destructor count=%d at #%zu\n", destroyed,
                   fail_at);
      sqlite3_close(db);
      return false;
    }
    if (!g_oom_triggered) {
      break;
    }
  }

  for (std::size_t fail_at = 0U; fail_at < 32U; ++fail_at) {
    int destroyed = 0;
    const auto dtor = [](void* p) { ++(*static_cast<int*>(p)); };
    int rc = SQLITE_OK;
    {
      const ScopedOomBudget budget{fail_at};
      rc = sqlite3_create_collation_v2(db, "oom_coll", SQLITE_UTF8, &destroyed, dummy_coll, dtor);
    }
    if (rc == SQLITE_OK) {
      sqlite3_create_collation_v2(db, "oom_coll", SQLITE_UTF8, nullptr, nullptr, nullptr);
    }
    if (destroyed != 1) {
      std::fprintf(stderr, "[create_collation_oom] destructor count=%d at #%zu\n", destroyed,
                   fail_at);
      sqlite3_close(db);
      return false;
    }
    if (!g_oom_triggered) {
      break;
    }
  }

  for (std::size_t fail_at = 0U; fail_at < 16U; ++fail_at) {
    int destroyed = 0;
    const auto dtor = [](void* p) { ++(*static_cast<int*>(p)); };
    int rc = SQLITE_OK;
    {
      const ScopedOomBudget budget{fail_at};
      rc = sqlite3_set_clientdata(db, "oom_cd_key_long_name_for_heap_alloc", &destroyed, dtor);
    }
    if (rc == SQLITE_OK) {
      sqlite3_set_clientdata(db, "oom_cd_key_long_name_for_heap_alloc", nullptr, nullptr);
    }
    if (destroyed != 1) {
      std::fprintf(stderr, "[set_clientdata_oom] destructor count=%d at #%zu\n", destroyed,
                   fail_at);
      sqlite3_close(db);
      return false;
    }
    if (!g_oom_triggered) {
      break;
    }
  }

  sqlite3_close(db);
  return true;
}

[[nodiscard]] bool TestSerializeDeserializeBackupBlobOom() {
  const TempDir dir{"deser"};
  if (!dir.valid()) {
    return false;
  }
  const std::string file_path = dir.db_path("orig.db");

  // Build a serialized image cleanly first.
  sqlite3* seed_db = nullptr;
  if (sqlite3_open(":memory:", &seed_db) != SQLITE_OK) {
    return false;
  }
  if (sqlite3_exec(seed_db,
                   "CREATE TABLE b(id INTEGER PRIMARY KEY, data BLOB);"
                   "INSERT INTO b VALUES (1, zeroblob(128));",
                   nullptr, nullptr, nullptr) != SQLITE_OK) {
    sqlite3_close(seed_db);
    return false;
  }
  sqlite3_int64 img_sz = 0;
  unsigned char* const seed_img = sqlite3_serialize(seed_db, "main", &img_sz, 0U);
  sqlite3_close(seed_db);
  if (seed_img == nullptr || img_sz <= 0) {
    sqlite3_free(seed_img);
    return false;
  }

  // 1. P0-6: OOM sweep on sqlite3_deserialize WITH a busy handler installed.
  bool deser_completed = false;
  for (std::size_t fail_at = 0U; fail_at < 512U; ++fail_at) {
    sqlite3* db = nullptr;
    if (sqlite3_open(file_path.c_str(), &db) != SQLITE_OK) {
      sqlite3_free(seed_img);
      return false;
    }
    sqlite3_exec(db, "PRAGMA synchronous=OFF;", nullptr, nullptr, nullptr);
    sqlite3_busy_timeout(db, 100);
    auto* const copy =
        static_cast<unsigned char*>(sqlite3_malloc64(static_cast<sqlite3_uint64>(img_sz)));
    if (copy == nullptr) {
      sqlite3_close(db);
      sqlite3_free(seed_img);
      return false;
    }
    std::memcpy(copy, seed_img, static_cast<std::size_t>(img_sz));
    const unsigned flags = static_cast<unsigned>(SQLITE_DESERIALIZE_FREEONCLOSE) |
                           static_cast<unsigned>(SQLITE_DESERIALIZE_RESIZEABLE);
    int rc = SQLITE_OK;
    {
      const ScopedOomBudget budget{fail_at};
      rc = sqlite3_deserialize(db, "main", copy, img_sz, img_sz, flags);
    }
    if (rc == SQLITE_OK) {
      // P0-6 #4: sqlite3_db_filename must NOT return the stale on-disk path!
      const char* const fname = sqlite3_db_filename(db, "main");
      if (fname != nullptr && fname[0] != '\0') {
        std::fprintf(stderr, "[deserialize] stale db_filename returned: '%s'\n", fname);
        sqlite3_close(db);
        sqlite3_free(seed_img);
        return false;
      }
    }
    sqlite3_close(db);
    if (!g_oom_triggered) {
      deser_completed = true;
      break;
    }
  }
  if (!deser_completed) {
    std::fprintf(stderr, "[deserialize] sweep did not reach completion\n");
    sqlite3_free(seed_img);
    return false;
  }

  // 2. P0-6 #1: Re-deserializing with the SAME previously attached FREEONCLOSE buffer when the
  //    second call fails must NOT double-free!
  {
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
      sqlite3_free(seed_img);
      return false;
    }
    auto* const owned =
        static_cast<unsigned char*>(sqlite3_malloc64(static_cast<sqlite3_uint64>(img_sz)));
    std::memcpy(owned, seed_img, static_cast<std::size_t>(img_sz));
    const unsigned flags = static_cast<unsigned>(SQLITE_DESERIALIZE_FREEONCLOSE) |
                           static_cast<unsigned>(SQLITE_DESERIALIZE_RESIZEABLE);
    if (sqlite3_deserialize(db, "main", owned, img_sz, img_sz, flags) != SQLITE_OK) {
      sqlite3_close(db);
      sqlite3_free(seed_img);
      return false;
    }
    // Second deserialize passes the same `owned` pointer with invalid szDb > szBuf -> fails &
    // frees.
    const int bad_rc = sqlite3_deserialize(db, "main", owned, img_sz + 1, img_sz, flags);
    if (bad_rc == SQLITE_OK) {
      sqlite3_close(db);
      sqlite3_free(seed_img);
      return false;
    }
    // Closing db must NOT double-free `owned`!
    sqlite3_close(db);
  }

  // 3. P0-6 #2: Calling sqlite3_deserialize(..., FREEONCLOSE) on a zombie db must NOT leak pData!
  {
    const sqlite3_int64 mem_before = sqlite3_memory_used();
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
      sqlite3_free(seed_img);
      return false;
    }
    sqlite3_stmt* hold = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1;", -1, &hold, nullptr) != SQLITE_OK) {
      sqlite3_close(db);
      sqlite3_free(seed_img);
      return false;
    }
    // Turn `db` into a zombie handle via sqlite3_close_v2 while `hold` is open.
    sqlite3_close_v2(db);
    auto* const copy =
        static_cast<unsigned char*>(sqlite3_malloc64(static_cast<sqlite3_uint64>(img_sz)));
    std::memcpy(copy, seed_img, static_cast<std::size_t>(img_sz));
    const int rc = sqlite3_deserialize(db, "main", copy, img_sz, img_sz,
                                       static_cast<unsigned>(SQLITE_DESERIALIZE_FREEONCLOSE));
    sqlite3_finalize(hold);
    if (rc != SQLITE_MISUSE || sqlite3_memory_used() != mem_before) {
      std::fprintf(stderr, "[deserialize_zombie] rc=%d mem %lld -> %lld\n", rc,
                   static_cast<long long>(mem_before),
                   static_cast<long long>(sqlite3_memory_used()));
      sqlite3_free(seed_img);
      return false;
    }
  }

  // 4. Backup & incremental BLOB OOM sweeps.
  {
    sqlite3* src = nullptr;
    sqlite3* dst = nullptr;
    if (sqlite3_open(":memory:", &src) != SQLITE_OK ||
        sqlite3_open(":memory:", &dst) != SQLITE_OK) {
      sqlite3_close(src);
      sqlite3_close(dst);
      sqlite3_free(seed_img);
      return false;
    }
    sqlite3_exec(src,
                 "CREATE TABLE b(id INTEGER PRIMARY KEY, data BLOB);"
                 "INSERT INTO b VALUES (1, zeroblob(128));",
                 nullptr, nullptr, nullptr);
    bool backup_completed = false;
    for (std::size_t fail_at = 0U; fail_at < 512U; ++fail_at) {
      sqlite3_backup* bk = nullptr;
      {
        const ScopedOomBudget budget{fail_at};
        bk = sqlite3_backup_init(dst, "main", src, "main");
        if (bk != nullptr) {
          [[maybe_unused]] const int step_rc = sqlite3_backup_step(bk, -1);
          [[maybe_unused]] const int fin_rc = sqlite3_backup_finish(bk);
        }
      }
      if (!g_oom_triggered) {
        backup_completed = true;
        break;
      }
    }
    bool blob_completed = false;
    for (std::size_t fail_at = 0U; fail_at < 512U; ++fail_at) {
      sqlite3_blob* blob = nullptr;
      std::array<unsigned char, 16> buf{};
      {
        const ScopedOomBudget budget{fail_at};
        if (sqlite3_blob_open(src, "main", "b", "data", 1, 1, &blob) == SQLITE_OK &&
            blob != nullptr) {
          [[maybe_unused]] const int r_rc = sqlite3_blob_read(blob, buf.data(), 16, 0);
          [[maybe_unused]] const int w_rc = sqlite3_blob_write(blob, buf.data(), 16, 0);
          sqlite3_blob_close(blob);
        }
      }
      if (!g_oom_triggered) {
        blob_completed = true;
        break;
      }
    }
    sqlite3_close(dst);
    sqlite3_close(src);
    if (!backup_completed || !blob_completed) {
      std::fprintf(stderr, "[backup_blob_oom] completed backup=%d blob=%d\n",
                   static_cast<int>(backup_completed), static_cast<int>(blob_completed));
      sqlite3_free(seed_img);
      return false;
    }
  }

  sqlite3_free(seed_img);
  return true;
}

[[nodiscard]] bool TestAllocatorStrAndMprintfZFormatOom() {
  const sqlite3_int64 base_mem = sqlite3_memory_used();

  // 1. sqlite3_realloc64 failure must preserve original buffer and contents intact.
  auto* const orig = static_cast<char*>(sqlite3_malloc64(32U));
  if (orig == nullptr) {
    return false;
  }
  std::memcpy(orig, "keep-me-intact", 15U);
  sqlite3_hard_heap_limit64(sqlite3_memory_used() + 8);
  void* const grown = sqlite3_realloc64(orig, 4096U);
  sqlite3_hard_heap_limit64(0);
  if (grown != nullptr || std::strcmp(orig, "keep-me-intact") != 0) {
    sqlite3_free(grown != nullptr ? grown : orig);
    return false;
  }
  sqlite3_free(orig);

  // 2. sqlite3_mprintf with multiple %z arguments under hard_heap_limit64 OOM must free ALL %z!
  for (sqlite3_int64 budget = 0; budget <= 128; budget += 16) {
    auto* const s1 = static_cast<char*>(sqlite3_malloc64(16U));
    auto* const s2 = static_cast<char*>(sqlite3_malloc64(16U));
    std::memcpy(s1, "part1", 6U);
    std::memcpy(s2, "part2", 6U);
    sqlite3_hard_heap_limit64(sqlite3_memory_used() + budget);
    char* const out = sqlite3_mprintf("%z-%z", s1, s2);
    sqlite3_hard_heap_limit64(0);
    sqlite3_free(out);
  }
  if (sqlite3_memory_used() != base_mem) {
    std::fprintf(stderr, "[mprintf_z_oom] leaked %lld bytes\n",
                 static_cast<long long>(sqlite3_memory_used() - base_mem));
    return false;
  }

  // 3. sqlite3_str_* OOM sweeps (including sentinel path).
  for (std::size_t fail_at = 0U; fail_at < 16U; ++fail_at) {
    sqlite3_str* s = nullptr;
    char* finished = nullptr;
    {
      const ScopedOomBudget budget{fail_at};
      s = sqlite3_str_new(nullptr);
      sqlite3_str_appendall(s, "hello-world-oom-test");
      sqlite3_str_appendchar(s, 32, 'x');
      sqlite3_str_appendf(s, ":%d", 42);
      finished = sqlite3_str_finish(s);
    }
    sqlite3_free(finished);
    if (!g_oom_triggered) {
      break;
    }
  }
  return sqlite3_memory_used() == base_mem;
}

// ============================================================================
// Custom C sqlite3_module for P0-7 failing xCreate + OOM sweep
// ============================================================================

struct TestVtabState final {
  bool fail_create_after_writing_out = false;
};

int TestVtabCreate(sqlite3* db, void* pAux,  // NOLINT(misc-const-correctness)
                   int, const char* const*, sqlite3_vtab** ppVTab, char**) {
  const auto* const st = static_cast<const TestVtabState*>(pAux);
  auto* const vt = static_cast<sqlite3_vtab*>(sqlite3_malloc64(sizeof(sqlite3_vtab)));
  if (vt == nullptr) {
    return SQLITE_NOMEM;
  }
  std::memset(vt, 0, sizeof(sqlite3_vtab));
  *ppVTab = vt;
  if (st->fail_create_after_writing_out) {
    // Per SQLite contract: failing xCreate frees its own allocation and returns error WITHOUT
    // nulling *ppVTab. Modern SQLite must NOT call xDestroy/xDisconnect (P0-7 double-free fix!).
    sqlite3_free(vt);
    return SQLITE_ERROR;
  }
  if (const int rc = sqlite3_declare_vtab(db, "CREATE TABLE x(a INT);"); rc != SQLITE_OK) {
    sqlite3_free(vt);
    *ppVTab = nullptr;
    return rc;
  }
  return SQLITE_OK;
}

int TestVtabDestroy(sqlite3_vtab* pVTab) {
  auto* const vt = pVTab;
  sqlite3_free(vt);
  return SQLITE_OK;
}

int TestVtabBestIndex(sqlite3_vtab*, sqlite3_index_info*) { return SQLITE_OK; }

[[nodiscard]] bool TestVtabAdapterOomAndFailingCreate() {
  sqlite3* db = nullptr;
  if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
    return false;
  }
  TestVtabState state{};
  static int g_vtab_destroy_calls = 0;
  g_vtab_destroy_calls = 0;

  sqlite3_module mod{};
  mod.iVersion = 1;
  mod.xCreate = TestVtabCreate;
  mod.xConnect = TestVtabCreate;
  mod.xBestIndex = TestVtabBestIndex;
  mod.xDisconnect = [](sqlite3_vtab* vt) -> int {
    ++g_vtab_destroy_calls;
    return TestVtabDestroy(vt);
  };
  mod.xDestroy = [](sqlite3_vtab* vt) -> int {
    ++g_vtab_destroy_calls;
    return TestVtabDestroy(vt);
  };

  if (sqlite3_create_module_v2(db, "oom_vtab", &mod, &state, nullptr) != SQLITE_OK) {
    sqlite3_close(db);
    return false;
  }

  // 1. P0-7: Failing xCreate after writing *ppVTab must NOT invoke xDestroy/xDisconnect!
  state.fail_create_after_writing_out = true;
  const int fail_rc =
      sqlite3_exec(db, "CREATE VIRTUAL TABLE vt_bad USING oom_vtab;", nullptr, nullptr, nullptr);
  if (fail_rc == SQLITE_OK || g_vtab_destroy_calls != 0) {
    std::fprintf(stderr, "[vtab_fail_create] rc=%d destroy_calls=%d (expected !=OK, 0)\n", fail_rc,
                 g_vtab_destroy_calls);
    sqlite3_close(db);
    return false;
  }
  state.fail_create_after_writing_out = false;

  // 2. OOM sweep during CREATE VIRTUAL TABLE (verifying zero leaked sqlite3_vtab*).
  const sqlite3_int64 mem_before = sqlite3_memory_used();
  bool vtab_oom_completed = false;
  for (std::size_t fail_at = 0U; fail_at < 512U; ++fail_at) {
    int rc = SQLITE_OK;
    {
      const ScopedOomBudget budget{fail_at};
      rc =
          sqlite3_exec(db, "CREATE VIRTUAL TABLE vt_ok USING oom_vtab;", nullptr, nullptr, nullptr);
    }
    if (rc == SQLITE_OK) {
      sqlite3_exec(db, "DROP TABLE vt_ok;", nullptr, nullptr, nullptr);
    }
    if (!g_oom_triggered) {
      vtab_oom_completed = true;
      break;
    }
  }
  sqlite3_close(db);
  if (!vtab_oom_completed) {
    std::fprintf(stderr, "[vtab_oom] sweep did not reach completion\n");
    return false;
  }
  if (sqlite3_memory_used() != mem_before) {
    std::fprintf(stderr, "[vtab_oom] leaked %lld bytes\n",
                 static_cast<long long>(sqlite3_memory_used() - mem_before));
    return false;
  }
  return true;
}

[[nodiscard]] bool TestReentrancyAndDeadlockSafety() {
  // 1. P0-8: Re-entrant sqlite3_close / sqlite3_close_v2 from SQLITE_TRACE_CLOSE during close.
  {
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
      return false;
    }
    int trace_close_calls = 0;
    const auto trace_cb = [](unsigned mask,
                             void* ctx,  // NOLINT(bugprone-easily-swappable-parameters)
                             void* p, void*) -> int {
      if ((mask & static_cast<unsigned>(SQLITE_TRACE_CLOSE)) != 0U) {
        ++(*static_cast<int*>(ctx));
        auto* const closing_db = static_cast<sqlite3*>(p);
        // Must NOT double-delete `closing_db`!
        [[maybe_unused]] const int r1 = sqlite3_close(closing_db);
        [[maybe_unused]] const int r2 = sqlite3_close_v2(closing_db);
      }
      return 0;
    };
    sqlite3_trace_v2(db, SQLITE_TRACE_CLOSE, trace_cb, &trace_close_calls);
    if (sqlite3_close(db) != SQLITE_OK || trace_close_calls != 1) {
      std::fprintf(stderr, "[reentrant_trace_close] calls=%d\n", trace_close_calls);
      return false;
    }
  }

  // 2. P0-8: Re-entrant sqlite3_close_v2 from xAuth during sqlite3_prepare_v2 (deferred delete
  //    must wait until sqlite3_prepare_v2 exits, never UAF db->mutex!).
  {
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
      return false;
    }
    struct AuthCtx {
      sqlite3* db = nullptr;
      int calls = 0;
      bool saw_busy = false;
    } auth_ctx{.db = db};
    const auto auth_cb = [](void* ud, int, const char*, const char*, const char*,
                            const char*) -> int {
      auto* const c = static_cast<AuthCtx*>(ud);
      if (++c->calls == 1) {
        // sqlite3_close must refuse with SQLITE_BUSY while prepare is pinned;
        // sqlite3_close_v2 must defer deletion until prepare returns.
        c->saw_busy = (sqlite3_close(c->db) == SQLITE_BUSY);
        sqlite3_close_v2(c->db);
      }
      return SQLITE_DENY;
    };
    sqlite3_set_authorizer(db, auth_cb, &auth_ctx);
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db, "SELECT 1;", -1, &stmt, nullptr);
    // `db` was cleanly deleted by ~PinnedDbLockGuard() after sqlite3_prepare_v2 returned!
    if (stmt != nullptr || rc == SQLITE_OK || auth_ctx.calls < 1 || !auth_ctx.saw_busy) {
      std::fprintf(stderr, "[reentrant_auth_close] rc=%d calls=%d saw_busy=%d\n", rc,
                   auth_ctx.calls, static_cast<int>(auth_ctx.saw_busy));
      return false;
    }
  }

  // 3. P0-8: Re-entrant sqlite3_finalize(stmt) + sqlite3_close_v2(db) together inside
  //    SQLITE_TRACE_STMT during sqlite3_step must NOT UAF `stmt` or `db`!
  {
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
      return false;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1;", -1, &stmt, nullptr) != SQLITE_OK) {
      sqlite3_close(db);
      return false;
    }
    struct StepCloseCtx {
      sqlite3* db = nullptr;
      int hits = 0;
      int nested_step_rc = SQLITE_OK;
      int nested_reset_rc = SQLITE_OK;
    } ctx{.db = db};
    const auto trace_cb = [](unsigned mask,
                             void* ud,  // NOLINT(bugprone-easily-swappable-parameters)
                             void* p, void*) -> int {
      if ((mask & static_cast<unsigned>(SQLITE_TRACE_STMT)) != 0U) {
        auto* const c = static_cast<StepCloseCtx*>(ud);
        ++c->hits;
        auto* const s = static_cast<sqlite3_stmt*>(p);
        c->nested_step_rc = sqlite3_step(s);
        c->nested_reset_rc = sqlite3_reset(s);
        sqlite3_finalize(s);
        sqlite3_close_v2(c->db);
      }
      return 0;
    };
    sqlite3_trace_v2(db, SQLITE_TRACE_STMT, trace_cb, &ctx);
    const int step_rc = sqlite3_step(stmt);
    // Both `stmt` and zombie `db` were cleanly finalized/deleted on exit from sqlite3_step!
    if (ctx.hits != 1 || ctx.nested_step_rc != SQLITE_MISUSE ||
        ctx.nested_reset_rc != SQLITE_MISUSE || step_rc != SQLITE_MISUSE) {
      std::fprintf(stderr,
                   "[reentrant_trace_stmt_close] hits=%d nested_step=%d nested_reset=%d "
                   "step_rc=%d\n",
                   ctx.hits, ctx.nested_step_rc, ctx.nested_reset_rc, step_rc);
      return false;
    }
  }

  // 4. Re-entrant sqlite3_finalize(stmt) inside SQLITE_TRACE_ROW must return SQLITE_MISUSE
  //    (NOT SQLITE_ROW for a freed statement!).
  {
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
      return false;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1;", -1, &stmt, nullptr) != SQLITE_OK) {
      sqlite3_close(db);
      return false;
    }
    int row_hits = 0;
    const auto trace_cb = [](unsigned mask,
                             void* ud,  // NOLINT(bugprone-easily-swappable-parameters)
                             void* p, void*) -> int {
      if ((mask & static_cast<unsigned>(SQLITE_TRACE_ROW)) != 0U) {
        ++(*static_cast<int*>(ud));
        sqlite3_finalize(static_cast<sqlite3_stmt*>(p));
      }
      return 0;
    };
    sqlite3_trace_v2(db, SQLITE_TRACE_ROW, trace_cb, &row_hits);
    const int step_rc = sqlite3_step(stmt);
    const int close_rc = sqlite3_close(db);
    if (row_hits != 1 || step_rc != SQLITE_MISUSE || close_rc != SQLITE_OK) {
      std::fprintf(stderr, "[reentrant_trace_row_finalize] hits=%d step_rc=%d close_rc=%d\n",
                   row_hits, step_rc, close_rc);
      return false;
    }
  }

  // 5. Re-entrant sqlite3_finalize(stmt) inside SQLITE_TRACE_PROFILE during sqlite3_finalize AND
  //    during sqlite3_reset must NOT double-free or UAF `stmt`!
  {
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
      return false;
    }
    sqlite3_stmt* s1 = nullptr;
    sqlite3_stmt* s2 = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1;", -1, &s1, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "SELECT 2;", -1, &s2, nullptr) != SQLITE_OK) {
      sqlite3_finalize(s1);
      sqlite3_finalize(s2);
      sqlite3_close(db);
      return false;
    }
    int profile_hits = 0;
    const auto trace_cb = [](unsigned mask,
                             void* ud,  // NOLINT(bugprone-easily-swappable-parameters)
                             void* p, void*) -> int {
      if ((mask & static_cast<unsigned>(SQLITE_TRACE_PROFILE)) != 0U) {
        ++(*static_cast<int*>(ud));
        // Re-enter sqlite3_finalize from SQLITE_TRACE_PROFILE (both during finalize and reset).
        sqlite3_finalize(static_cast<sqlite3_stmt*>(p));
      }
      return 0;
    };
    sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, trace_cb, &profile_hits);
    if (sqlite3_step(s1) != SQLITE_ROW || sqlite3_step(s2) != SQLITE_ROW) {
      sqlite3_finalize(s1);
      sqlite3_finalize(s2);
      sqlite3_close(db);
      return false;
    }
    // s1 triggers SQLITE_TRACE_PROFILE inside sqlite3_finalize (must NOT double-free s1!).
    const int fin_rc = sqlite3_finalize(s1);
    // s2 triggers SQLITE_TRACE_PROFILE inside sqlite3_reset (deferred finalize on exit!).
    const int reset_rc = sqlite3_reset(s2);
    const int close_rc = sqlite3_close(db);
    if (profile_hits != 2 || fin_rc != SQLITE_OK || reset_rc != SQLITE_OK ||
        close_rc != SQLITE_OK) {
      std::fprintf(stderr, "[reentrant_profile] hits=%d fin=%d reset=%d close=%d\n", profile_hits,
                   fin_rc, reset_rc, close_rc);
      return false;
    }
  }

  // 6. Re-entrant sqlite3_close_v2(db) inside sqlite3_busy_handler during sqlite3_serialize
  //    must keep `db` pinned until sqlite3_serialize returns (no UAF on db/session/mutex!).
  {
    const TempDir dir{"ser_busy"};
    if (!dir.valid()) {
      return false;
    }
    const std::string path = dir.db_path("busy.db");
    sqlite3* writer = nullptr;
    sqlite3* reader = nullptr;
    if (sqlite3_open(path.c_str(), &writer) != SQLITE_OK ||
        sqlite3_exec(writer, "CREATE TABLE b(x INT); INSERT INTO b VALUES (1);", nullptr, nullptr,
                     nullptr) != SQLITE_OK ||
        sqlite3_exec(writer, "BEGIN EXCLUSIVE; INSERT INTO b VALUES (2);", nullptr, nullptr,
                     nullptr) != SQLITE_OK ||
        sqlite3_open(path.c_str(), &reader) != SQLITE_OK) {
      sqlite3_close(reader);
      sqlite3_close(writer);
      return false;
    }
    struct BusyCtx {
      sqlite3* db = nullptr;
      int calls = 0;
    } busy_ctx{.db = reader};
    const auto busy_cb = [](void* ud, int) -> int {
      auto* const c = static_cast<BusyCtx*>(ud);
      if (++c->calls == 1) {
        sqlite3_close_v2(c->db);
      }
      return 0;
    };
    sqlite3_busy_handler(reader, busy_cb, &busy_ctx);
    sqlite3_int64 sz = 0;
    unsigned char* const img = sqlite3_serialize(reader, "main", &sz, 0U);
    sqlite3_free(img);
    if (busy_ctx.calls == 0) {
      // If writer lock wasn't observed as busy, still close reader cleanly.
      sqlite3_close(reader);
    }
    sqlite3_exec(writer, "ROLLBACK;", nullptr, nullptr, nullptr);
    sqlite3_close(writer);
    if (busy_ctx.calls < 1 || img != nullptr) {
      std::fprintf(stderr, "[reentrant_serialize_busy] calls=%d img_null=%d\n", busy_ctx.calls,
                   static_cast<int>(img == nullptr));
      return false;
    }
  }

  return true;
}

}  // namespace
// NOLINTEND(modernize-use-std-print)

void* operator new(std::size_t size) { return Allocate(size); }
void* operator new[](std::size_t size) { return Allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return Allocate(size);
  } catch (...) {
    return nullptr;
  }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return Allocate(size);
  } catch (...) {
    return nullptr;
  }
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  try {
    return AllocateAligned(size, static_cast<std::size_t>(alignment));
  } catch (...) {
    return nullptr;
  }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  try {
    return AllocateAligned(size, static_cast<std::size_t>(alignment));
  } catch (...) {
    return nullptr;
  }
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete[](void* memory, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}

int main() {
  try {
    if (!TestOpenCustomVfsAndRandomnessOom()) {
      return 1;
    }
    if (!TestPrepareBindStepColumnExecGetTableOom()) {
      return 1;
    }
    if (!TestFunctionsCollationsClientDataOom()) {
      return 1;
    }
    if (!TestSerializeDeserializeBackupBlobOom()) {
      return 1;
    }
    if (!TestAllocatorStrAndMprintfZFormatOom()) {
      return 1;
    }
    if (!TestVtabAdapterOomAndFailingCreate()) {
      return 1;
    }
    if (!TestReentrancyAndDeadlockSafety()) {
      return 1;
    }
    return 0;
  } catch (...) {
    return 1;
  }
}
