#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

#include "modern_sqlite/database.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"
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

struct FileSweepCase {
  std::string_view label{};
  std::string_view sql{};
  std::size_t max_points = 0U;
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

[[nodiscard]] std::string SqlQuoteLiteral(std::string_view text) {
  std::string quoted;
  quoted.reserve(text.size() + 2U);
  quoted.push_back('\'');
  for (const char ch : text) {
    if (ch == '\'') {
      quoted.push_back('\'');
    }
    quoted.push_back(ch);
  }
  quoted.push_back('\'');
  return quoted;
}

class TempDir final {
 public:
  explicit TempDir(std::string_view tag) {
    g_counting = false;
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto now =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::temp_directory_path(ec);
    if (ec) {
      return;
    }
    path_ = root / ("modern_sqlite_wal_oom_" + std::string{tag} + "_" +
                    std::to_string(CurrentProcessId()) + "_" + std::to_string(now) + "_" +
                    std::to_string(id));
    std::filesystem::remove_all(path_, ec);
    ec.clear();
    created_ = std::filesystem::create_directories(path_, ec) && !ec;
  }
  ~TempDir() {
    g_counting = false;
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] bool valid() const noexcept { return created_; }
  [[nodiscard]] std::string db_path() const { return PathToUtf8(path_ / "oom.db"); }

 private:
  std::filesystem::path path_{};
  bool created_ = false;
};

[[nodiscard]] modern_sqlite::Status ExecuteScript(modern_sqlite::WriteSession& session,
                                                  std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prep = session.Prepare(modern_sqlite::Utf8View{sql.substr(offset)});
    if (!prep.has_value()) {
      return std::unexpected(std::move(prep.error()));
    }
    if (auto& maybe_stmt = prep->statement; maybe_stmt.has_value()) {
      modern_sqlite::WriteStatement& stmt = *maybe_stmt;
      for (std::size_t i = 0U; i < 256U; ++i) {
        auto step = stmt.Step();
        if (!step.has_value()) {
          [[maybe_unused]] const auto fin = stmt.Finalize();
          return std::unexpected(std::move(step.error()));
        }
        if (*step == modern_sqlite::WriteStep::Done) {
          break;
        }
      }
      if (auto fin = stmt.Finalize(); !fin.has_value()) {
        return std::unexpected(std::move(fin.error()));
      }
    }
    if (prep->next_offset.value() == 0U) {
      break;
    }
    offset += prep->next_offset.value();
  }
  return {};
}

[[nodiscard]] bool ExecNoOom(modern_sqlite::WriteSession& session, std::string_view sql) {
  g_counting = false;
  const auto st = ExecuteScript(session, sql);
  if (!st.has_value()) {
    std::fprintf(stderr, "setup SQL failed: %s\n", st.error().ToString().c_str());
    return false;
  }
  return true;
}

[[nodiscard]] bool CheckFileIntegrity(const std::string& path, std::string_view label) {
  g_counting = false;
  auto opened = modern_sqlite::WriteSession::Open(path);
  if (!opened.has_value()) {
    std::fprintf(stderr, "[%s] reopen after OOM failed: %s\n", std::string{label}.c_str(),
                 opened.error().ToString().c_str());
    return false;
  }
  auto prep = opened->Prepare(modern_sqlite::Utf8View{"PRAGMA integrity_check;"});
  if (!prep.has_value() || !prep->statement.has_value()) {
    std::fprintf(stderr, "[%s] integrity_check prepare failed\n", std::string{label}.c_str());
    return false;
  }
  modern_sqlite::WriteStatement& stmt = *prep->statement;
  const auto step = stmt.Step();
  bool ok = false;
  if (step.has_value() && *step == modern_sqlite::WriteStep::Row) {
    if (const auto text = stmt.row()[0].text_value(); text.has_value()) {
      ok = text->bytes() == "ok";
    }
  }
  [[maybe_unused]] const auto fin = stmt.Finalize();
  if (!ok) {
    std::fprintf(stderr, "[%s] integrity_check failed\n", std::string{label}.c_str());
  }
  return ok;
}

// Sweeps OOM directly during Step() of a pre-prepared file-backed statement.
template <typename SetupFn>
[[nodiscard]] bool SweepFileStepOom(const FileSweepCase& spec, SetupFn&& setup) {
  std::size_t injected = 0U;
  for (std::size_t fail_at = 0U; fail_at < spec.max_points; ++fail_at) {
    const TempDir dir{spec.label};
    if (!dir.valid()) {
      std::fprintf(stderr, "[%s] failed to create temp directory\n",
                   std::string{spec.label}.c_str());
      return false;
    }
    {
      auto opened = modern_sqlite::WriteSession::Open(dir.db_path());
      if (!opened.has_value() || !setup(*opened, dir.db_path())) {
        return false;
      }
      auto prep = opened->Prepare(modern_sqlite::Utf8View{spec.sql});
      if (!prep.has_value() || !prep->statement.has_value()) {
        std::fprintf(stderr, "[%s] prepare failed\n", std::string{spec.label}.c_str());
        return false;
      }
      modern_sqlite::WriteStatement& stmt = *prep->statement;
      try {
        const ScopedOomBudget budget{fail_at};
        for (std::size_t i = 0U; i < 64U; ++i) {
          const auto step = stmt.Step();
          if (!step.has_value() || *step == modern_sqlite::WriteStep::Done) {
            break;
          }
        }
        [[maybe_unused]] const auto fin = stmt.Finalize();
      } catch (const std::bad_alloc&) {
        g_counting = false;
        std::fprintf(stderr, "[%s] UNCAUGHT std::bad_alloc during Step at #%zu!\n",
                     std::string{spec.label}.c_str(), fail_at);
        return false;
      } catch (...) {
        g_counting = false;
        std::fprintf(stderr, "[%s] UNCAUGHT unknown exception during Step at #%zu!\n",
                     std::string{spec.label}.c_str(), fail_at);
        return false;
      }
      g_counting = false;
      if (!opened->autocommit()) {
        [[maybe_unused]] const auto rb = ExecuteScript(*opened, "ROLLBACK;");
      }
    }
    if (!CheckFileIntegrity(dir.db_path(), spec.label)) {
      return false;
    }
    if (!g_oom_triggered) {
      break;
    }
    ++injected;
  }
  if (injected == 0U) {
    std::fprintf(stderr, "[%s] Step OOM sweep never triggered an allocation failure\n",
                 std::string{spec.label}.c_str());
    return false;
  }
  return true;
}

[[nodiscard]] bool TestWalBeginConcurrentAndSavepointOom() {
  // 1. OOM during BEGIN CONCURRENT + write + COW savepoint.
  if (!SweepFileStepOom(
          FileSweepCase{.label = "wal_concurrent_savepoint",
                        .sql = "UPDATE t SET v = printf('upd_%0200d', id) WHERE id <= 2;",
                        .max_points = 50U},
          [](modern_sqlite::WriteSession& db, const std::string&) {
            return ExecNoOom(db,
                             "PRAGMA synchronous=OFF;"
                             "PRAGMA page_size=1024;"
                             "PRAGMA journal_mode=WAL;"
                             "CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);"
                             "INSERT INTO t VALUES (1, 'seed1'), (2, 'seed2');"
                             "BEGIN CONCURRENT;"
                             "INSERT INTO t VALUES (3, 'c3'), (4, 'c4');"
                             "SAVEPOINT sp1;");
          })) {
    return false;
  }
  // 2. OOM directly during COMMIT of a BEGIN CONCURRENT transaction when another writer
  //    concurrently committed a disjoint table (exercises SSI page-list validation + cache evict).
  return SweepFileStepOom(
      FileSweepCase{.label = "wal_concurrent_commit", .sql = "COMMIT;", .max_points = 50U},
      [](modern_sqlite::WriteSession& db, const std::string& path) {
        if (!ExecNoOom(db,
                       "PRAGMA synchronous=OFF;"
                       "PRAGMA page_size=1024;"
                       "PRAGMA journal_mode=WAL;"
                       "CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);"
                       "CREATE TABLE u(id INTEGER PRIMARY KEY, v TEXT);"
                       "INSERT INTO t VALUES (1, 'seed1'), (2, 'seed2');"
                       "INSERT INTO u VALUES (1, 'u1');"
                       "BEGIN CONCURRENT;"
                       "INSERT INTO t VALUES (3, 'c3'), (4, 'c4');"
                       "SAVEPOINT sp1;"
                       "UPDATE t SET v = 'updated' WHERE id = 1;"
                       "RELEASE sp1;")) {
          return false;
        }
        auto other = modern_sqlite::WriteSession::Open(path);
        if (!other.has_value()) {
          return false;
        }
        return ExecNoOom(*other,
                         "PRAGMA synchronous=OFF;"
                         "INSERT INTO u VALUES (2, 'u2'), (3, 'u3');");
      });
}

[[nodiscard]] bool TestAutoVacuumAndVacuumOom() {
  const auto setup = [](modern_sqlite::WriteSession& db, const std::string&) {
    return ExecNoOom(db,
                     "PRAGMA synchronous=OFF;"
                     "PRAGMA page_size=1024;"
                     "PRAGMA auto_vacuum=INCREMENTAL;"
                     "CREATE TABLE kv(id INTEGER PRIMARY KEY, pad TEXT);"
                     "CREATE INDEX kv_pad ON kv(pad);"
                     "WITH RECURSIVE c(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM c WHERE n<60) "
                     "INSERT INTO kv SELECT n, printf('val_%04d_%060d', n, n) FROM c;"
                     "DELETE FROM kv WHERE id > 15;");
  };
  if (!SweepFileStepOom(FileSweepCase{.label = "incremental_vacuum_step",
                                      .sql = "PRAGMA incremental_vacuum(4);",
                                      .max_points = 50U},
                        setup)) {
    return false;
  }
  if (!SweepFileStepOom(
          FileSweepCase{.label = "full_vacuum_step", .sql = "VACUUM;", .max_points = 60U}, setup)) {
    return false;
  }
  // Also sweep VACUUM INTO under OOM!
  std::size_t into_injected = 0U;
  for (std::size_t fail_at = 0U; fail_at < 50U; ++fail_at) {
    const TempDir dir{"vacuum_into"};
    if (!dir.valid()) {
      return false;
    }
    const std::string out_path = dir.db_path() + ".copy";
    {
      auto opened = modern_sqlite::WriteSession::Open(dir.db_path());
      if (!opened.has_value() || !setup(*opened, dir.db_path())) {
        return false;
      }
      auto prep = opened->Prepare(
          modern_sqlite::Utf8View{"VACUUM INTO " + SqlQuoteLiteral(out_path) + ";"});
      if (!prep.has_value() || !prep->statement.has_value()) {
        return false;
      }
      modern_sqlite::WriteStatement& stmt = *prep->statement;
      try {
        const ScopedOomBudget budget{fail_at};
        [[maybe_unused]] const auto st = stmt.Step();
        [[maybe_unused]] const auto fin = stmt.Finalize();
      } catch (const std::bad_alloc&) {
        g_counting = false;
        std::fprintf(stderr, "[vacuum_into_step] UNCAUGHT std::bad_alloc at #%zu!\n", fail_at);
        return false;
      } catch (...) {
        g_counting = false;
        std::fprintf(stderr, "[vacuum_into_step] UNCAUGHT unknown exception at #%zu!\n", fail_at);
        return false;
      }
      g_counting = false;
    }
    if (!CheckFileIntegrity(dir.db_path(), "vacuum_into_src")) {
      return false;
    }
    if (!g_oom_triggered) {
      break;
    }
    ++into_injected;
  }
  return into_injected > 0U;
}

[[nodiscard]] bool TestUpdateFromParenUsingOom() {
  std::size_t injected = 0U;
  for (std::size_t fail_at = 0U; fail_at < 80U; ++fail_at) {
    g_counting = false;
    auto opened = modern_sqlite::WriteSession::Open(":memory:");
    if (!opened.has_value()) {
      return false;
    }
    if (!ExecNoOom(*opened,
                   "CREATE TABLE dst(id INTEGER PRIMARY KEY, a INT, b INT);"
                   "INSERT INTO dst VALUES (1, 0, 0), (2, 0, 0), (3, 0, 0);"
                   "CREATE TABLE s0(m INT); INSERT INTO s0 VALUES (1), (2), (3);"
                   "CREATE TABLE s1(k INT, v INT); INSERT INTO s1 VALUES (1, 10), (2, 20);"
                   "CREATE TABLE s2(k INT, w INT); INSERT INTO s2 VALUES (2, 200), (3, 300);")) {
      return false;
    }
    auto prep = opened->Prepare(modern_sqlite::Utf8View{
        "UPDATE dst SET (a, b) = (SELECT coalesce(s1.k, -1), coalesce(s2.k, -1)) "
        "FROM s0 JOIN (s1 FULL JOIN s2 USING(k)) ON s0.m = k WHERE dst.id = s0.m;"});
    if (!prep.has_value() || !prep->statement.has_value()) {
      return false;
    }
    modern_sqlite::WriteStatement& stmt = *prep->statement;
    try {
      const ScopedOomBudget budget{fail_at};
      [[maybe_unused]] const auto st = stmt.Step();
      [[maybe_unused]] const auto fin = stmt.Finalize();
    } catch (const std::bad_alloc&) {
      g_counting = false;
      std::fprintf(stderr, "[update_from_paren_step] UNCAUGHT std::bad_alloc at #%zu!\n", fail_at);
      return false;
    } catch (...) {
      g_counting = false;
      std::fprintf(stderr, "[update_from_paren_step] UNCAUGHT unknown exception at #%zu!\n",
                   fail_at);
      return false;
    }
    g_counting = false;
    if (!opened->autocommit()) {
      [[maybe_unused]] const auto rb = ExecuteScript(*opened, "ROLLBACK;");
    }
    auto ic = opened->Prepare(modern_sqlite::Utf8View{"PRAGMA integrity_check;"});
    if (!ic.has_value() || !ic->statement.has_value()) {
      return false;
    }
    modern_sqlite::WriteStatement& ic_stmt = *ic->statement;
    const auto step = ic_stmt.Step();
    bool ok = false;
    if (step.has_value() && *step == modern_sqlite::WriteStep::Row) {
      if (const auto text = ic_stmt.row()[0].text_value(); text.has_value()) {
        ok = text->bytes() == "ok";
      }
    }
    [[maybe_unused]] const auto fin = ic_stmt.Finalize();
    if (!ok) {
      std::fprintf(stderr, "[update_from_paren_step] integrity_check failed\n");
      return false;
    }
    if (!g_oom_triggered) {
      break;
    }
    ++injected;
  }
  return injected > 0U;
}

[[nodiscard]] bool TestCpp23DatabaseAndPoolOom() {
  std::size_t injected = 0U;
  for (std::size_t fail_at = 0U; fail_at < 80U; ++fail_at) {
    g_counting = false;
    auto db_res = modern_sqlite::Database::OpenInMemory();
    if (!db_res.has_value()) {
      return false;
    }
    modern_sqlite::Database& db = *db_res;
    if (!db.Execute("CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT);"
                    "INSERT INTO items VALUES (1, 'alpha'), (2, 'beta'), (3, 'gamma');")
             .has_value()) {
      return false;
    }
    if (!db.CreateFunction("decorate", [](std::string_view s) {
             return std::string{"["} + std::string{s} + "]";
           }).has_value()) {
      return false;
    }
    try {
      const ScopedOomBudget budget{fail_at};
      auto sp = db.BeginSavepoint("oom_sp");
      if (sp.has_value()) {
        [[maybe_unused]] const auto ins =
            db.Execute("INSERT INTO items VALUES (?1, ?2);", 4, "delta");
        [[maybe_unused]] const auto rows =
            db.QueryAll<std::int64_t, std::string>("SELECT id, decorate(name) FROM items;");
        [[maybe_unused]] const auto scalar =
            db.QueryScalar<std::string>("SELECT decorate(name) FROM items WHERE id = ?1;", 1);
        [[maybe_unused]] const auto rel = sp->Release();
      }
    } catch (const std::bad_alloc&) {
      g_counting = false;
      std::fprintf(stderr, "[cpp23_database] UNCAUGHT std::bad_alloc at #%zu!\n", fail_at);
      return false;
    } catch (...) {
      g_counting = false;
      std::fprintf(stderr, "[cpp23_database] UNCAUGHT unknown exception at #%zu!\n", fail_at);
      return false;
    }
    g_counting = false;
    if (!g_oom_triggered) {
      break;
    }
    ++injected;
  }
  if (injected == 0U) {
    return false;
  }

  std::size_t pool_injected = 0U;
  for (std::size_t fail_at = 0U; fail_at < 45U; ++fail_at) {
    const TempDir dir{"pool"};
    if (!dir.valid()) {
      return false;
    }
    {
      auto init = modern_sqlite::Database::Open(dir.db_path());
      if (!init.has_value() ||
          !init->Execute("PRAGMA synchronous=OFF; CREATE TABLE p(id INTEGER PRIMARY KEY);")
               .has_value()) {
        return false;
      }
    }
    auto pool = modern_sqlite::ConnectionPool::Create(
        dir.db_path(), modern_sqlite::ConnectionPoolOptions{
                           .min_connections = 0U,
                           .max_connections = 2U,
                           .acquire_timeout = std::chrono::milliseconds{200},
                       });
    if (!pool.has_value()) {
      return false;
    }
    try {
      const ScopedOomBudget budget{fail_at};
      auto conn = pool->Acquire();
      if (conn.has_value()) {
        [[maybe_unused]] const auto cnt =
            (*conn)->QueryScalar<std::int64_t>("SELECT count(*) FROM p;");
      }
    } catch (const std::bad_alloc&) {
      g_counting = false;
      std::fprintf(stderr, "[connection_pool] UNCAUGHT std::bad_alloc at #%zu!\n", fail_at);
      return false;
    } catch (...) {
      g_counting = false;
      std::fprintf(stderr, "[connection_pool] UNCAUGHT unknown exception at #%zu!\n", fail_at);
      return false;
    }
    g_counting = false;
    auto verify = pool->Acquire();
    if (!verify.has_value()) {
      std::fprintf(stderr, "[connection_pool] pool slot leaked or corrupted after OOM #%zu: %s\n",
                   fail_at, verify.error().ToString().c_str());
      return false;
    }
    if (!g_oom_triggered) {
      break;
    }
    ++pool_injected;
  }
  return pool_injected > 0U;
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
    if (!TestWalBeginConcurrentAndSavepointOom()) {
      return 1;
    }
    if (!TestAutoVacuumAndVacuumOom()) {
      return 1;
    }
    if (!TestUpdateFromParenUsingOom()) {
      return 1;
    }
    if (!TestCpp23DatabaseAndPoolOom()) {
      return 1;
    }
    return 0;
  } catch (...) {
    return 1;
  }
}
