#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "modern_sqlite/session/write_session.hpp"

namespace {

using modern_sqlite::ErrorCode;
using modern_sqlite::Status;
using modern_sqlite::Utf8View;
using modern_sqlite::WriteSession;
using modern_sqlite::WriteStatement;
using modern_sqlite::WriteStep;

struct WorkerConfig {
  std::string mode;
  std::string db_path;
  int worker_id = 0;
  std::string receipt_path;
  std::string ready_path;
  int iterations = 0;
};

[[nodiscard]] bool ParseIntArg(const char* text, int& out) noexcept {
  if (text == nullptr || text[0] == '\0') {
    return false;
  }
  char* end = nullptr;
  errno = 0;
  const long val = std::strtol(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0' || val < std::numeric_limits<int>::min() ||
      val > std::numeric_limits<int>::max()) {
    return false;
  }
  out = static_cast<int>(val);
  return true;
}

Status ExecStatus(WriteSession& session, std::string_view sql) {
  std::size_t pos = 0U;
  while (pos < sql.size()) {
    auto prepared = session.Prepare(Utf8View{sql.substr(pos)});
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    const std::size_t advance = prepared->next_offset.value();
    if (prepared->statement.has_value()) {
      WriteStatement stmt = std::move(*prepared->statement);
      while (true) {
        auto step = stmt.Step();
        if (!step.has_value()) {
          [[maybe_unused]] const Status fin = stmt.Finalize();
          return std::unexpected(std::move(step.error()));
        }
        if (*step == WriteStep::Done) {
          break;
        }
      }
      auto fin = stmt.Finalize();
      if (!fin.has_value()) {
        return fin;
      }
    }
    if (advance == 0U) {
      break;
    }
    pos += advance;
  }
  return {};
}

void AppendDurableReceipt(const std::string& path, int worker_id, int seq) {
  if (path.empty() || path == "-") {
    return;
  }
  const std::string line = std::to_string(worker_id) + " " + std::to_string(seq) + "\n";
#if defined(_WIN32)
  const HANDLE handle =
      CreateFileA(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return;
  }
  DWORD written = 0U;
  (void)WriteFile(handle, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
  (void)FlushFileBuffers(handle);
  CloseHandle(handle);
#else
  const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (fd < 0) {
    return;
  }
  const char* ptr = line.data();
  std::size_t rem = line.size();
  while (rem > 0U) {
    const ssize_t n = write(fd, ptr, rem);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (n == 0) {
      break;
    }
    ptr += n;
    rem -= static_cast<std::size_t>(n);
  }
  while (fsync(fd) < 0 && errno == EINTR) {
  }
  (void)close(fd);
#endif
}

void TouchReadyFile(const std::string& path) {
  if (path.empty() || path == "-") {
    return;
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << "ready\n";
  out.flush();
}

int RunWalTransferWorker(const WorkerConfig& cfg, bool use_concurrent) {
  auto opened = WriteSession::Open(cfg.db_path);
  if (!opened.has_value()) {
    std::cerr << "worker " << cfg.worker_id << " open failed: " << opened.error().message() << '\n';
    return 2;
  }
  WriteSession& session = *opened;
  session.SetBusyTimeout(std::chrono::milliseconds{5000});
  if (const Status s = ExecStatus(session, "PRAGMA synchronous = FULL;"); !s.has_value()) {
    std::cerr << "worker " << cfg.worker_id << " pragma failed: " << s.error().message() << '\n';
    return 3;
  }
  // Warm catalog before signaling ready.
  [[maybe_unused]] const Status warm = ExecStatus(session, "SELECT count(*) FROM accounts;");
  TouchReadyFile(cfg.ready_path);

  const std::string payload(1200U, static_cast<char>('A' + (cfg.worker_id % 26)));
  const char* const begin_sql = use_concurrent ? "BEGIN CONCURRENT;" : "BEGIN IMMEDIATE;";
  const int from_id = (cfg.worker_id % 4) + 1;
  const int to_id = ((cfg.worker_id + 1) % 4) + 1;

  for (int seq = 1; seq <= cfg.iterations; ++seq) {
    int attempts = 0;
    while (true) {
      ++attempts;
      if (attempts > 2000) {
        return 4;
      }
      Status st = ExecStatus(session, begin_sql);
      if (st.has_value()) {
        if (use_concurrent && (seq % 3) != 0) {
          st = ExecStatus(session, "UPDATE shard_" + std::to_string(cfg.worker_id % 4) +
                                       " SET counter = counter + 1 WHERE id = 1;");
        } else {
          st = ExecStatus(session, "UPDATE accounts SET balance = balance - 1 WHERE id = " +
                                       std::to_string(from_id) +
                                       ";"
                                       "UPDATE accounts SET balance = balance + 1 WHERE id = " +
                                       std::to_string(to_id) + ";");
        }
      }
      if (st.has_value()) {
        st = ExecStatus(session, "INSERT INTO tx_log(worker_id, seq, payload) VALUES (" +
                                     std::to_string(cfg.worker_id) + ", " + std::to_string(seq) +
                                     ", '" + payload + "');");
      }
      if (st.has_value()) {
        st = ExecStatus(session, "COMMIT;");
      }
      if (st.has_value()) {
        AppendDurableReceipt(cfg.receipt_path, cfg.worker_id, seq);
        break;
      }
      if (!session.autocommit()) {
        [[maybe_unused]] const Status rb = ExecStatus(session, "ROLLBACK;");
      }
      if (st.error().code() == ErrorCode::Busy || st.error().code() == ErrorCode::Locked) {
        // Per-worker jitter prevents lockstep starvation on contended multi-process commits.
        const int jitter_us = 200 + (((cfg.worker_id * 37) + (attempts * 13)) % 900);
        std::this_thread::sleep_for(std::chrono::microseconds{jitter_us});
        continue;
      }
      std::cerr << "worker " << cfg.worker_id << " tx " << seq
                << " failed: " << st.error().message() << '\n';
      return 5;
    }
  }
  return 0;
}

int RunWalCheckpointWorker(const WorkerConfig& cfg) {
  auto opened = WriteSession::Open(cfg.db_path);
  if (!opened.has_value()) {
    return 2;
  }
  WriteSession& session = *opened;
  session.SetBusyTimeout(std::chrono::milliseconds{2000});
  TouchReadyFile(cfg.ready_path);
  for (int i = 0; i < cfg.iterations; ++i) {
    [[maybe_unused]] const Status ck = ExecStatus(session, "PRAGMA wal_checkpoint(PASSIVE);");
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }
  return 0;
}

int RunRollbackHotJournalWorker(const WorkerConfig& cfg, std::string_view journal_mode) {
  auto opened = WriteSession::Open(cfg.db_path);
  if (!opened.has_value()) {
    return 2;
  }
  WriteSession& session = *opened;
  session.SetBusyTimeout(std::chrono::milliseconds{5000});
  if (!ExecStatus(session, "PRAGMA journal_mode = " + std::string{journal_mode} + ";")
           .has_value()) {
    return 3;
  }
  if (!ExecStatus(session, "PRAGMA synchronous = FULL;").has_value()) {
    return 4;
  }
  // Constrain cache to 4 pages so multi-page writes inside the uncommitted transaction spill
  // dirty pages to the main DB file after syncing the rollback journal.
  if (!ExecStatus(session, "PRAGMA cache_size = 4;").has_value()) {
    return 5;
  }
  if (!ExecStatus(session, "BEGIN IMMEDIATE;").has_value()) {
    return 6;
  }
  if (!ExecStatus(session, "UPDATE accounts SET balance = balance - 500 WHERE id = 1;")
           .has_value()) {
    return 7;
  }
  const std::string big(1400U, 'X');
  for (int i = 100; i < 125; ++i) {
    if (!ExecStatus(session, "INSERT INTO tx_log(worker_id, seq, payload) VALUES (99, " +
                                 std::to_string(i) + ", '" + big + "');")
             .has_value()) {
      return 8;
    }
  }
  // Signal supervisor that dirty uncommitted pages + hot journal are on disk, then wait to be
  // hard-killed via TerminateProcess / SIGKILL.
  TouchReadyFile(cfg.ready_path);
  std::this_thread::sleep_for(std::chrono::seconds{30});
  return 0;
}

}  // namespace

int main(int argc, const char* const* argv) {
  try {
    if (argc < 7) {
      std::cerr << "usage: modern_sqlite_crash_worker <mode> <db_path> <worker_id> "
                   "<receipt_path> <ready_path> <iterations>\n";
      return 1;
    }
    WorkerConfig cfg{};
    cfg.mode = argv[1];
    cfg.db_path = argv[2];
    if (!ParseIntArg(argv[3], cfg.worker_id)) {
      std::cerr << "invalid worker_id\n";
      return 1;
    }
    cfg.receipt_path = argv[4];
    cfg.ready_path = argv[5];
    if (!ParseIntArg(argv[6], cfg.iterations)) {
      std::cerr << "invalid iterations\n";
      return 1;
    }

    if (cfg.mode == "wal_transfer") {
      return RunWalTransferWorker(cfg, false);
    }
    if (cfg.mode == "wal_concurrent") {
      return RunWalTransferWorker(cfg, true);
    }
    if (cfg.mode == "wal_checkpoint") {
      return RunWalCheckpointWorker(cfg);
    }
    if (cfg.mode == "rollback_delete") {
      return RunRollbackHotJournalWorker(cfg, "DELETE");
    }
    if (cfg.mode == "rollback_truncate") {
      return RunRollbackHotJournalWorker(cfg, "TRUNCATE");
    }
    if (cfg.mode == "rollback_persist") {
      return RunRollbackHotJournalWorker(cfg, "PERSIST");
    }
    std::cerr << "unknown mode: " << cfg.mode << '\n';
    return 1;
  } catch (...) {
    return 99;
  }
}
