#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

std::filesystem::path g_worker_executable;

[[nodiscard]] bool FileExistsNonEmpty(const std::filesystem::path& path) noexcept {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec) || ec) {
    return false;
  }
  const std::uintmax_t sz = std::filesystem::file_size(path, ec);
  return !ec && sz > 0U;
}

std::filesystem::path ResolveWorkerPath() {
  if (!g_worker_executable.empty() && std::filesystem::exists(g_worker_executable)) {
    return g_worker_executable;
  }
#if defined(_WIN32)
  std::array<char, 4096> env_buf{};
  const DWORD env_len = GetEnvironmentVariableA("MODERN_SQLITE_CRASH_WORKER_PATH", env_buf.data(),
                                                static_cast<DWORD>(env_buf.size()));
  if (env_len > 0U && env_len < env_buf.size()) {
    const std::filesystem::path p{std::string_view{env_buf.data(), env_len}};
    if (std::filesystem::exists(p)) {
      return p;
    }
  }
  std::array<char, 4096> buf{};
  const DWORD len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
  if (len > 0U && len < buf.size()) {
    const std::filesystem::path exe_dir =
        std::filesystem::path{std::string_view{buf.data(), len}}.parent_path();
    const std::filesystem::path candidate = exe_dir / "modern_sqlite_crash_worker.exe";
    if (std::filesystem::exists(candidate)) {
      return candidate;
    }
  }
#else
  if (const char* env = std::getenv("MODERN_SQLITE_CRASH_WORKER_PATH"); env != nullptr) {
    const std::filesystem::path p{env};
    if (std::filesystem::exists(p)) {
      return p;
    }
  }
#endif
  return g_worker_executable;
}

class CrashTempDir final {
 public:
  explicit CrashTempDir(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("modern_sqlite_mp_crash_" + std::string{tag} + "_" + std::to_string(now) + "_" +
            std::to_string(id));
    std::filesystem::create_directories(dir_);
  }

  ~CrashTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  CrashTempDir(const CrashTempDir&) = delete;
  CrashTempDir& operator=(const CrashTempDir&) = delete;

  [[nodiscard]] std::filesystem::path file(std::string_view name) const {
    return dir_ / std::string{name};
  }

 private:
  std::filesystem::path dir_;
};

struct ChildProcess final {
#if defined(_WIN32)
  HANDLE process = nullptr;
#else
  pid_t pid = -1;
#endif
  bool active = false;

  ChildProcess() = default;
  ChildProcess(const ChildProcess&) = delete;
  ChildProcess& operator=(const ChildProcess&) = delete;
  ChildProcess(ChildProcess&& other) noexcept
#if defined(_WIN32)
      : process(other.process),
#else
      : pid(other.pid),
#endif
        active(other.active) {
#if defined(_WIN32)
    other.process = nullptr;
#else
    other.pid = -1;
#endif
    other.active = false;
  }
  ChildProcess& operator=(ChildProcess&& other) noexcept {
    if (this != &other) {
      HardKillAndWait();
#if defined(_WIN32)
      process = other.process;
      other.process = nullptr;
#else
      pid = other.pid;
      other.pid = -1;
#endif
      active = other.active;
      other.active = false;
    }
    return *this;
  }

  ~ChildProcess() { HardKillAndWait(); }

  void HardKillAndWait() {
    if (!active) {
      return;
    }
#if defined(_WIN32)
    if (process != nullptr) {
      TerminateProcess(process, 137U);
      WaitForSingleObject(process, 10000U);
      CloseHandle(process);
      process = nullptr;
    }
#else
    if (pid > 0) {
      (void)kill(pid, SIGKILL);
      int status = 0;
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      pid = -1;
    }
#endif
    active = false;
  }

  int WaitForCleanExit(std::chrono::milliseconds timeout) {
    if (!active) {
      return 0;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
#if defined(_WIN32)
    while (std::chrono::steady_clock::now() < deadline) {
      const DWORD res = WaitForSingleObject(process, 20U);
      if (res == WAIT_OBJECT_0) {
        DWORD code = 1U;
        GetExitCodeProcess(process, &code);
        CloseHandle(process);
        process = nullptr;
        active = false;
        return static_cast<int>(code);
      }
    }
    HardKillAndWait();
    return -1;
#else
    while (std::chrono::steady_clock::now() < deadline) {
      int status = 0;
      const pid_t r = waitpid(pid, &status, WNOHANG);
      if (r == pid) {
        pid = -1;
        active = false;
        if (WIFEXITED(status)) {
          return WEXITSTATUS(status);
        }
        return -2;
      }
      if (r < 0 && errno != EINTR) {
        pid = -1;
        active = false;
        return -3;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    HardKillAndWait();
    return -1;
#endif
  }
};

struct WorkerLaunchArgs {
  std::filesystem::path worker_exe;
  std::string mode;
  std::string db_path;
  int worker_id = 0;
  std::string receipt_path;
  std::string ready_path;
  int iterations = 0;
};

ChildProcess SpawnWorker(const WorkerLaunchArgs& args) {
  ChildProcess child;
#if defined(_WIN32)
  const auto quote = [](const std::string& s) { return "\"" + s + "\""; };
  const std::string cmd = quote(args.worker_exe.string()) + " " + quote(args.mode) + " " +
                          quote(args.db_path) + " " + std::to_string(args.worker_id) + " " +
                          quote(args.receipt_path) + " " + quote(args.ready_path) + " " +
                          std::to_string(args.iterations);
  std::vector<char> mutable_cmd(cmd.begin(), cmd.end());
  mutable_cmd.push_back('\0');
  STARTUPINFOA si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessA(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
  if (ok != 0) {
    CloseHandle(pi.hThread);
    child.process = pi.hProcess;
    child.active = true;
  }
#else
  std::string exe_str = args.worker_exe.string();
  std::string mode_str = args.mode;
  std::string db_str = args.db_path;
  std::string id_str = std::to_string(args.worker_id);
  std::string receipt_str = args.receipt_path;
  std::string ready_str = args.ready_path;
  std::string iter_str = std::to_string(args.iterations);
  const pid_t pid = fork();
  if (pid == 0) {
    std::array<char*, 8> argv = {
        exe_str.data(),     mode_str.data(),  db_str.data(),   id_str.data(),
        receipt_str.data(), ready_str.data(), iter_str.data(), nullptr,
    };
    execv(exe_str.c_str(), argv.data());
    _exit(127);
  }
  if (pid > 0) {
    child.pid = pid;
    child.active = true;
  }
#endif
  return child;
}

bool WaitForFile(const std::filesystem::path& path, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (FileExistsNonEmpty(path)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }
  return false;
}

bool WaitForAnyFile(const std::vector<std::filesystem::path>& paths,
                    std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    for (const auto& p : paths) {
      if (FileExistsNonEmpty(p)) {
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }
  return false;
}

void Exec(WriteSession& session, std::string_view sql) {
  std::size_t pos = 0U;
  while (pos < sql.size()) {
    auto prep = session.Prepare(Utf8View{sql.substr(pos)});
    ASSERT_TRUE(prep.has_value()) << sql << " -> " << prep.error().message();
    const std::size_t adv = prep->next_offset.value();
    if (prep->statement.has_value()) {
      WriteStatement stmt = std::move(*prep->statement);
      while (true) {
        const auto step = stmt.Step();
        ASSERT_TRUE(step.has_value()) << sql << " -> " << step.error().message();
        if (*step == WriteStep::Done) {
          break;
        }
      }
      ASSERT_TRUE(stmt.Finalize().has_value());
    }
    if (adv == 0U) {
      break;
    }
    pos += adv;
  }
}

std::int64_t QueryInt(WriteSession& session, std::string_view sql) {
  auto prep = session.Prepare(Utf8View{sql});
  EXPECT_TRUE(prep.has_value()) << sql;
  if (!prep.has_value() || !prep->statement.has_value()) {
    return -1;
  }
  WriteStatement stmt = std::move(*prep->statement);
  const auto step = stmt.Step();
  EXPECT_TRUE(step.has_value() && *step == WriteStep::Row) << sql;
  std::int64_t out = -1;
  if (step.has_value() && *step == WriteStep::Row && !stmt.row().empty()) {
    if (const auto v = stmt.row()[0].integer_value(); v.has_value()) {
      out = *v;
    }
  }
  [[maybe_unused]] const Status fin = stmt.Finalize();
  return out;
}

std::string QueryText(WriteSession& session, std::string_view sql) {
  auto prep = session.Prepare(Utf8View{sql});
  EXPECT_TRUE(prep.has_value()) << sql;
  if (!prep.has_value() || !prep->statement.has_value()) {
    return {};
  }
  WriteStatement stmt = std::move(*prep->statement);
  const auto step = stmt.Step();
  EXPECT_TRUE(step.has_value() && *step == WriteStep::Row) << sql;
  std::string out;
  if (step.has_value() && *step == WriteStep::Row && !stmt.row().empty()) {
    if (const auto t = stmt.row()[0].text_value(); t.has_value()) {
      out = std::string{t->bytes()};
    }
  }
  [[maybe_unused]] const Status fin = stmt.Finalize();
  return out;
}

void InitializeSchema(const std::string& db_path, std::string_view journal_mode) {
  auto opened = WriteSession::Open(db_path);
  ASSERT_TRUE(opened.has_value()) << opened.error().message();
  WriteSession& s = *opened;
  Exec(s, "PRAGMA journal_mode = " + std::string{journal_mode} + ";");
  Exec(s, "PRAGMA synchronous = FULL;");
  Exec(s,
       "CREATE TABLE accounts(id INTEGER PRIMARY KEY, balance INTEGER NOT NULL);"
       "INSERT INTO accounts VALUES (1, 10000), (2, 10000), (3, 10000), (4, 10000);"
       "CREATE TABLE tx_log(id INTEGER PRIMARY KEY AUTOINCREMENT, worker_id INTEGER NOT NULL, "
       "seq INTEGER NOT NULL, payload TEXT NOT NULL);"
       "CREATE INDEX idx_tx_worker_seq ON tx_log(worker_id, seq);");
  for (int i = 0; i < 4; ++i) {
    Exec(s, "CREATE TABLE shard_" + std::to_string(i) +
                "(id INTEGER PRIMARY KEY, counter INTEGER NOT NULL);"
                "INSERT INTO shard_" +
                std::to_string(i) + " VALUES (1, 0);");
  }
}

std::set<std::pair<int, int>> ReadReceiptFile(const std::filesystem::path& path) {
  std::set<std::pair<int, int>> receipts;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    int wid = 0;
    int seq = 0;
    if (iss >> wid >> seq) {
      receipts.emplace(wid, seq);
    }
  }
  return receipts;
}

void VerifyReceiptsAndInvariants(const std::string& db_path,
                                 const std::vector<std::filesystem::path>& receipt_files,
                                 std::int64_t expected_total_balance) {
  auto opened = WriteSession::Open(db_path);
  ASSERT_TRUE(opened.has_value()) << opened.error().message();
  WriteSession& s = *opened;
  s.SetBusyTimeout(std::chrono::milliseconds{5000});

  EXPECT_EQ(QueryText(s, "PRAGMA integrity_check;"), "ok");
  EXPECT_EQ(QueryInt(s, "SELECT sum(balance) FROM accounts;"), expected_total_balance);

  std::set<std::pair<int, int>> db_entries;
  auto prep = s.Prepare(Utf8View{"SELECT worker_id, seq FROM tx_log;"});
  ASSERT_TRUE(prep.has_value());
  ASSERT_TRUE(prep->statement.has_value());
  if (!prep->statement.has_value()) {
    return;
  }
  WriteStatement stmt = std::move(*prep->statement);
  while (true) {
    const auto step = stmt.Step();
    ASSERT_TRUE(step.has_value());
    if (*step == WriteStep::Done) {
      break;
    }
    ASSERT_EQ(stmt.row().size(), 2U);
    const auto wid = stmt.row()[0].integer_value();
    const auto seq = stmt.row()[1].integer_value();
    ASSERT_TRUE(wid.has_value());
    ASSERT_TRUE(seq.has_value());
    if (wid.has_value() && seq.has_value()) {
      db_entries.emplace(static_cast<int>(*wid), static_cast<int>(*seq));
    }
  }
  ASSERT_TRUE(stmt.Finalize().has_value());

  std::size_t verified_receipts = 0U;
  for (const auto& rf : receipt_files) {
    for (const auto& pair : ReadReceiptFile(rf)) {
      EXPECT_TRUE(db_entries.contains(pair))
          << "Durable committed transaction lost after hard kill: worker=" << pair.first
          << " seq=" << pair.second;
      ++verified_receipts;
    }
  }
  EXPECT_GT(verified_receipts, 0U);

  // Confirm no OS locks remain stuck by executing a fresh write transaction immediately.
  Exec(s,
       "BEGIN IMMEDIATE; INSERT INTO tx_log(worker_id, seq, payload) VALUES (999, 1, 'post'); "
       "COMMIT;");
  EXPECT_EQ(QueryText(s, "PRAGMA integrity_check;"), "ok");
}

TEST(MultiProcessCrashRecoveryTest, WalRandomHardKillPreservesCommittedTransactionsAndIntegrity) {
  const auto worker_exe = ResolveWorkerPath();
  ASSERT_TRUE(std::filesystem::exists(worker_exe))
      << "crash worker binary not found: " << worker_exe;

  const CrashTempDir dir{"wal-kill"};
  const std::string db_path = dir.file("wal.db").string();
  InitializeSchema(db_path, "WAL");

  std::vector<std::filesystem::path> all_receipt_files;
  for (int wave = 0; wave < 2; ++wave) {
    std::vector<ChildProcess> procs;
    std::vector<std::filesystem::path> ready_files;
    std::vector<std::filesystem::path> wave_receipts;
    for (int w = 0; w < 3; ++w) {
      const int wid = wave * 10 + w;
      const auto receipt = dir.file("receipt_" + std::to_string(wid) + ".txt");
      const auto ready = dir.file("ready_" + std::to_string(wid) + ".flag");
      all_receipt_files.push_back(receipt);
      wave_receipts.push_back(receipt);
      ready_files.push_back(ready);
      ChildProcess p = SpawnWorker(WorkerLaunchArgs{
          .worker_exe = worker_exe,
          .mode = "wal_transfer",
          .db_path = db_path,
          .worker_id = wid,
          .receipt_path = receipt.string(),
          .ready_path = ready.string(),
          .iterations = 2000,
      });
      ASSERT_TRUE(p.active);
      procs.push_back(std::move(p));
    }
    const auto ckpt_ready = dir.file("ready_ckpt_" + std::to_string(wave) + ".flag");
    ChildProcess ckpt = SpawnWorker(WorkerLaunchArgs{
        .worker_exe = worker_exe,
        .mode = "wal_checkpoint",
        .db_path = db_path,
        .worker_id = 90 + wave,
        .receipt_path = "-",
        .ready_path = ckpt_ready.string(),
        .iterations = 400,
    });
    ASSERT_TRUE(ckpt.active);

    for (const auto& rf : ready_files) {
      ASSERT_TRUE(WaitForFile(rf, std::chrono::seconds{15}));
    }
    ASSERT_TRUE(WaitForFile(ckpt_ready, std::chrono::seconds{15}));
    // Wait until at least one durable commit receipt is flushed before hard-killing, eliminating
    // slow-runner (macOS F_FULLFSYNC / ASan) zero-commit flakes.
    ASSERT_TRUE(WaitForAnyFile(wave_receipts, std::chrono::seconds{15}));
    std::this_thread::sleep_for(std::chrono::milliseconds{40});
    procs[0].HardKillAndWait();
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    ckpt.HardKillAndWait();
    procs[1].HardKillAndWait();
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    procs[2].HardKillAndWait();
  }

  VerifyReceiptsAndInvariants(db_path, all_receipt_files, 40000);
}

TEST(MultiProcessCrashRecoveryTest, WalBeginConcurrentMultiProcessHardKillRecovery) {
  const auto worker_exe = ResolveWorkerPath();
  ASSERT_TRUE(std::filesystem::exists(worker_exe))
      << "crash worker binary not found: " << worker_exe;

  const CrashTempDir dir{"wal-concurrent-kill"};
  const std::string db_path = dir.file("wal_conc.db").string();
  InitializeSchema(db_path, "WAL");

  std::vector<std::filesystem::path> all_receipt_files;
  for (int wave = 0; wave < 2; ++wave) {
    std::vector<ChildProcess> procs;
    std::vector<std::filesystem::path> ready_files;
    std::vector<std::filesystem::path> wave_receipts;
    for (int w = 0; w < 3; ++w) {
      const int wid = wave * 10 + w;
      const auto receipt = dir.file("receipt_c_" + std::to_string(wid) + ".txt");
      const auto ready = dir.file("ready_c_" + std::to_string(wid) + ".flag");
      all_receipt_files.push_back(receipt);
      wave_receipts.push_back(receipt);
      ready_files.push_back(ready);
      ChildProcess p = SpawnWorker(WorkerLaunchArgs{
          .worker_exe = worker_exe,
          .mode = "wal_concurrent",
          .db_path = db_path,
          .worker_id = wid,
          .receipt_path = receipt.string(),
          .ready_path = ready.string(),
          .iterations = 2000,
      });
      ASSERT_TRUE(p.active);
      procs.push_back(std::move(p));
    }
    for (const auto& rf : ready_files) {
      ASSERT_TRUE(WaitForFile(rf, std::chrono::seconds{15}));
    }
    ASSERT_TRUE(WaitForAnyFile(wave_receipts, std::chrono::seconds{15}));
    std::this_thread::sleep_for(std::chrono::milliseconds{40});
    procs[0].HardKillAndWait();
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    procs[1].HardKillAndWait();
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    procs[2].HardKillAndWait();
  }

  VerifyReceiptsAndInvariants(db_path, all_receipt_files, 40000);

  // Confirm BEGIN CONCURRENT works cleanly immediately after multi-process crash recovery.
  auto opened = WriteSession::Open(db_path);
  ASSERT_TRUE(opened.has_value());
  Exec(*opened, "BEGIN CONCURRENT; UPDATE shard_0 SET counter = counter + 1 WHERE id = 1; COMMIT;");
  EXPECT_EQ(QueryText(*opened, "PRAGMA integrity_check;"), "ok");
}

TEST(MultiProcessCrashRecoveryTest, RollbackHotJournalDeleteTruncatePersistRealOsKillRecovery) {
  const auto worker_exe = ResolveWorkerPath();
  ASSERT_TRUE(std::filesystem::exists(worker_exe))
      << "crash worker binary not found: " << worker_exe;

  struct ModeCase {
    std::string mode_sql;
    std::string worker_mode;
  };
  const std::vector<ModeCase> cases = {
      {.mode_sql = "DELETE", .worker_mode = "rollback_delete"},
      {.mode_sql = "TRUNCATE", .worker_mode = "rollback_truncate"},
      {.mode_sql = "PERSIST", .worker_mode = "rollback_persist"},
  };

  for (const ModeCase& tc : cases) {
    SCOPED_TRACE(tc.mode_sql);
    const CrashTempDir dir{"rb-" + tc.mode_sql};
    const std::string db_path = dir.file("rb.db").string();
    InitializeSchema(db_path, tc.mode_sql);

    const auto ready = dir.file("ready.flag");
    ChildProcess worker = SpawnWorker(WorkerLaunchArgs{
        .worker_exe = worker_exe,
        .mode = tc.worker_mode,
        .db_path = db_path,
        .worker_id = 1,
        .receipt_path = "-",
        .ready_path = ready.string(),
        .iterations = 1,
    });
    ASSERT_TRUE(worker.active);
    ASSERT_TRUE(WaitForFile(ready, std::chrono::seconds{15}));

    // Verify a real non-empty hot journal file exists on disk right before hard-killing.
    const std::filesystem::path j_path{db_path + "-journal"};
    EXPECT_TRUE(FileExistsNonEmpty(j_path));

    // Hard-kill the writer OS process mid-transaction!
    worker.HardKillAndWait();

    // Fresh connection must automatically roll back the spilled dirty pages & unbalanced debit.
    auto opened = WriteSession::Open(db_path);
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
    WriteSession& s = *opened;
    EXPECT_EQ(QueryText(s, "PRAGMA integrity_check;"), "ok");
    EXPECT_EQ(QueryInt(s, "SELECT sum(balance) FROM accounts;"), 40000);
    EXPECT_EQ(QueryInt(s, "SELECT balance FROM accounts WHERE id = 1;"), 10000);
    EXPECT_EQ(QueryInt(s, "SELECT count(*) FROM tx_log;"), 0);

    // Subsequent transaction commits cleanly.
    Exec(s, "BEGIN; INSERT INTO tx_log(worker_id, seq, payload) VALUES (1, 1, 'ok'); COMMIT;");
    EXPECT_EQ(QueryInt(s, "SELECT count(*) FROM tx_log;"), 1);
    EXPECT_EQ(QueryText(s, "PRAGMA integrity_check;"), "ok");
  }
}

TEST(MultiProcessCrashRecoveryTest, MultiProcessBeginConcurrentCleanCompletionNoDeadlock) {
  const auto worker_exe = ResolveWorkerPath();
  ASSERT_TRUE(std::filesystem::exists(worker_exe))
      << "crash worker binary not found: " << worker_exe;

  const CrashTempDir dir{"wal-mp-clean"};
  const std::string db_path = dir.file("clean.db").string();
  InitializeSchema(db_path, "WAL");

  constexpr int kWorkers = 4;
  constexpr int kTxPerWorker = 20;
  std::vector<ChildProcess> procs;
  std::vector<std::filesystem::path> receipt_files;
  for (int w = 0; w < kWorkers; ++w) {
    const auto receipt = dir.file("r_" + std::to_string(w) + ".txt");
    const auto ready = dir.file("ready_" + std::to_string(w) + ".flag");
    receipt_files.push_back(receipt);
    ChildProcess p = SpawnWorker(WorkerLaunchArgs{
        .worker_exe = worker_exe,
        .mode = "wal_concurrent",
        .db_path = db_path,
        .worker_id = w,
        .receipt_path = receipt.string(),
        .ready_path = ready.string(),
        .iterations = kTxPerWorker,
    });
    ASSERT_TRUE(p.active);
    procs.push_back(std::move(p));
  }
  const auto ckpt_ready = dir.file("ready_ckpt.flag");
  ChildProcess ckpt = SpawnWorker(WorkerLaunchArgs{
      .worker_exe = worker_exe,
      .mode = "wal_checkpoint",
      .db_path = db_path,
      .worker_id = 99,
      .receipt_path = "-",
      .ready_path = ckpt_ready.string(),
      .iterations = 25,
  });
  ASSERT_TRUE(ckpt.active);

  for (auto& p : procs) {
    EXPECT_EQ(p.WaitForCleanExit(std::chrono::seconds{45}), 0);
  }
  EXPECT_EQ(ckpt.WaitForCleanExit(std::chrono::seconds{45}), 0);

  VerifyReceiptsAndInvariants(db_path, receipt_files, 40000);
  auto opened = WriteSession::Open(db_path);
  ASSERT_TRUE(opened.has_value());
  // kWorkers * kTxPerWorker + 1 post-check row inserted by VerifyReceiptsAndInvariants.
  EXPECT_EQ(QueryInt(*opened, "SELECT count(*) FROM tx_log;"), kWorkers * kTxPerWorker + 1);
}

}  // namespace
}  // namespace modern_sqlite

int main(int argc, char** argv) {
  try {
    for (int i = 1; i < argc; ++i) {
      const std::string_view arg = argv[i];
      constexpr std::string_view kPrefix = "--worker=";
      if (arg.starts_with(kPrefix)) {
        modern_sqlite::g_worker_executable = std::filesystem::path{arg.substr(kPrefix.size())};
      }
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
  } catch (...) {
    return 1;
  }
}
