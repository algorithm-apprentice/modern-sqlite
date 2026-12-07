#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class ScopedWalDb final {
 public:
  explicit ScopedWalDb(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const auto id = counter.fetch_add(1U, std::memory_order_relaxed);
    path_ = std::filesystem::temp_directory_path() /
            ("modern_sqlite_wal_scale_" + std::string{tag} + "_" + std::to_string(id) + ".db");
    Cleanup();
  }
  ~ScopedWalDb() { Cleanup(); }
  ScopedWalDb(const ScopedWalDb&) = delete;
  ScopedWalDb& operator=(const ScopedWalDb&) = delete;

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

void ExecSql(WriteSession& session, std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prep = session.Prepare(Utf8View{sql.substr(offset)});
    ASSERT_TRUE(prep.has_value()) << prep.error().ToString();
    offset += prep->next_offset.value();
    if (!prep->statement.has_value()) {
      continue;
    }
    while (true) {
      auto step = prep->statement->Step();
      ASSERT_TRUE(step.has_value()) << step.error().ToString();
      if (*step == WriteStep::kDone) {
        break;
      }
    }
    ASSERT_TRUE(prep->statement->Finalize().has_value());
  }
}

[[nodiscard]] double MeasureConcurrentWalQps(const std::string& db_path, std::size_t num_threads,
                                             std::size_t ops_per_thread) {
  std::vector<WriteSession> sessions;
  sessions.reserve(num_threads);
  for (std::size_t t = 0U; t < num_threads; ++t) {
    auto opened = WriteSession::Open(db_path);
    EXPECT_TRUE(opened.has_value());
    if (!opened.has_value()) {
      return 0.0;
    }
    opened->SetBusyTimeout(std::chrono::milliseconds{5000});
    sessions.push_back(std::move(*opened));
  }

  std::barrier start_gate{static_cast<std::ptrdiff_t>(num_threads)};
  std::atomic<std::uint64_t> errors{0U};
  std::atomic<std::uint64_t> total_sum{0U};
  std::chrono::steady_clock::time_point t0{};
  std::chrono::steady_clock::time_point t1{};

  std::vector<std::thread> workers;
  workers.reserve(num_threads);
  for (std::size_t tid = 0U; tid < num_threads; ++tid) {
    workers.emplace_back([&, tid]() {
      WriteSession& db = sessions[tid];
      auto prep = db.Prepare(Utf8View{"SELECT val FROM kv WHERE id = ?1;"});
      if (!prep.has_value() || !prep->statement.has_value()) {
        errors.fetch_add(1U, std::memory_order_relaxed);
        start_gate.arrive_and_wait();
        return;
      }
      WriteStatement& stmt = *prep->statement;
      // Warm page cache & WAL snapshot on this connection before timed window.
      (void)stmt.Bind(1U, SqlValue::Integer(1));
      while (true) {
        auto s = stmt.Step();
        if (!s.has_value() || *s == WriteStep::kDone) {
          break;
        }
      }
      (void)stmt.Reset();

      start_gate.arrive_and_wait();
      if (tid == 0U) {
        t0 = std::chrono::steady_clock::now();
      }
      std::uint64_t local_sum = 0U;
      for (std::size_t i = 0U; i < ops_per_thread; ++i) {
        const auto key = static_cast<std::int64_t>(((i + tid * 37U) % 1000U) + 1U);
        auto b = stmt.Bind(1U, SqlValue::Integer(key));
        if (!b.has_value()) {
          errors.fetch_add(1U, std::memory_order_relaxed);
          break;
        }
        auto s = stmt.Step();
        if (!s.has_value() || *s != WriteStep::kRow) {
          errors.fetch_add(1U, std::memory_order_relaxed);
          break;
        }
        const auto v = stmt.row()[0].integer_value();
        if (!v.has_value() || *v != key * 10) {
          errors.fetch_add(1U, std::memory_order_relaxed);
          break;
        }
        local_sum += static_cast<std::uint64_t>(*v);
        auto s2 = stmt.Step();
        if (!s2.has_value() || *s2 != WriteStep::kDone) {
          errors.fetch_add(1U, std::memory_order_relaxed);
          break;
        }
        auto r = stmt.Reset();
        if (!r.has_value()) {
          errors.fetch_add(1U, std::memory_order_relaxed);
          break;
        }
      }
      (void)stmt.Finalize();
      total_sum.fetch_add(local_sum, std::memory_order_relaxed);
    });
  }
  for (std::thread& w : workers) {
    w.join();
  }
  t1 = std::chrono::steady_clock::now();
  EXPECT_EQ(errors.load(std::memory_order_relaxed), 0U);
  EXPECT_GT(total_sum.load(std::memory_order_relaxed), 0U);
  const double elapsed_s = std::chrono::duration<double>(t1 - t0).count();
  return elapsed_s > 0.0 ? static_cast<double>(num_threads * ops_per_thread) / elapsed_s : 0.0;
}

TEST(WalConcurrentScalingTest, MultiCoreReadScalingWithActiveWalFramesAndCheckpointedDb) {
  ScopedWalDb tmp{"multicore"};
  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value());
    WriteSession& db = *opened;
    ExecSql(db,
            "PRAGMA journal_mode=WAL;"
            "PRAGMA wal_autocheckpoint=0;"
            "CREATE TABLE kv(id INTEGER PRIMARY KEY, val INT);"
            "BEGIN;");
    auto prep = db.Prepare(Utf8View{"INSERT INTO kv VALUES (?1, ?2);"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    for (std::int64_t i = 1; i <= 1000; ++i) {
      ASSERT_TRUE(prep->statement->Bind(1U, SqlValue::Integer(i)).has_value());
      ASSERT_TRUE(prep->statement->Bind(2U, SqlValue::Integer(i * 10)).has_value());
      ASSERT_EQ(*prep->statement->Step(), WriteStep::kDone);
      ASSERT_TRUE(prep->statement->Reset().has_value());
    }
    ASSERT_TRUE(prep->statement->Finalize().has_value());
    ExecSql(db, "COMMIT;");
    // Update a handful of rows in separate WAL frames so WAL is actively non-empty.
    for (std::int64_t i = 1; i <= 10; ++i) {
      ExecSql(db, "UPDATE kv SET val = val WHERE id = " + std::to_string(i) + ";");
    }
  }

  constexpr std::size_t kOpsPerThread = 4000U;
  const double qps1 = MeasureConcurrentWalQps(tmp.path_str(), 1U, kOpsPerThread);
  const double qps4 = MeasureConcurrentWalQps(tmp.path_str(), 4U, kOpsPerThread);
  const double qps8 = MeasureConcurrentWalQps(tmp.path_str(), 8U, kOpsPerThread);
  std::fprintf(stderr,
               "[WAL concurrent read QPS (active WAL)] 1T=%.0f  4T=%.0f (%.2fx)  8T=%.0f (%.2fx)\n",
               qps1, qps4, qps1 > 0.0 ? qps4 / qps1 : 0.0, qps8, qps1 > 0.0 ? qps8 / qps1 : 0.0);
  EXPECT_GT(qps1, 0.0);
  EXPECT_GT(qps4, 0.0);
  EXPECT_GT(qps8, 0.0);

  // Also test checkpointed state (READ_LOCK(0) fast path) + verify unblocked TRUNCATE checkpoint.
  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value());
    auto prep = opened->Prepare(Utf8View{"PRAGMA wal_checkpoint(TRUNCATE);"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    ASSERT_EQ(*prep->statement->Step(), WriteStep::kRow);
    // busy == 0 proves all prior reader locks were cleanly released back to the OS!
    EXPECT_EQ(*prep->statement->row()[0].integer_value(), 0);
    ASSERT_EQ(*prep->statement->Step(), WriteStep::kDone);
    ASSERT_TRUE(prep->statement->Finalize().has_value());
  }

  const double ckpt_qps1 = MeasureConcurrentWalQps(tmp.path_str(), 1U, kOpsPerThread);
  const double ckpt_qps4 = MeasureConcurrentWalQps(tmp.path_str(), 4U, kOpsPerThread);
  std::fprintf(stderr, "[WAL concurrent read QPS (checkpointed)] 1T=%.0f  4T=%.0f (%.2fx)\n",
               ckpt_qps1, ckpt_qps4, ckpt_qps1 > 0.0 ? ckpt_qps4 / ckpt_qps1 : 0.0);
  EXPECT_GT(ckpt_qps4, 0.0);
}

TEST(WalConcurrentScalingTest, ConcurrentReadersWithActiveWriterAndCheckpointsPreserveSnapshot) {
  ScopedWalDb tmp{"rw_iso"};
  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value());
    ExecSql(*opened,
            "PRAGMA journal_mode=WAL;"
            "CREATE TABLE ledger(id INTEGER PRIMARY KEY, bal INT);"
            "INSERT INTO ledger VALUES (1, 1000), (2, 1000), (3, 1000), (4, 1000);");
  }

  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> reader_errors{0U};
  std::atomic<std::uint64_t> snapshots_checked{0U};
  std::vector<std::thread> readers;
  constexpr std::size_t kReaderCount = 6U;
  readers.reserve(kReaderCount);

  for (std::size_t r = 0U; r < kReaderCount; ++r) {
    readers.emplace_back([&]() {
      auto opened = WriteSession::Open(tmp.path_str());
      if (!opened.has_value()) {
        reader_errors.fetch_add(1U, std::memory_order_relaxed);
        return;
      }
      WriteSession& db = *opened;
      db.SetBusyTimeout(std::chrono::milliseconds{5000});
      auto prep = db.Prepare(Utf8View{"SELECT SUM(bal) FROM ledger;"});
      if (!prep.has_value() || !prep->statement.has_value()) {
        reader_errors.fetch_add(1U, std::memory_order_relaxed);
        return;
      }
      WriteStatement& stmt = *prep->statement;
      while (!stop.load(std::memory_order_acquire)) {
        auto s = stmt.Step();
        if (!s.has_value() || *s != WriteStep::kRow) {
          reader_errors.fetch_add(1U, std::memory_order_relaxed);
          break;
        }
        const auto sum = stmt.row()[0].integer_value();
        if (!sum.has_value() || *sum != 4000) {
          reader_errors.fetch_add(1U, std::memory_order_relaxed);
          break;
        }
        (void)stmt.Step();
        if (!stmt.Reset().has_value()) {
          reader_errors.fetch_add(1U, std::memory_order_relaxed);
          break;
        }
        snapshots_checked.fetch_add(1U, std::memory_order_relaxed);
      }
      (void)stmt.Finalize();
    });
  }

  // Writer executes 80 atomic transfers + periodic PASSIVE checkpoints while 6 readers hammer DB.
  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value());
    WriteSession& writer = *opened;
    writer.SetBusyTimeout(std::chrono::milliseconds{5000});
    for (int i = 0; i < 80; ++i) {
      const int src = (i % 4) + 1;
      const int dst = ((i + 1) % 4) + 1;
      ExecSql(writer,
              "BEGIN IMMEDIATE;"
              "UPDATE ledger SET bal = bal - 1 WHERE id = " +
                  std::to_string(src) +
                  ";"
                  "UPDATE ledger SET bal = bal + 1 WHERE id = " +
                  std::to_string(dst) +
                  ";"
                  "COMMIT;");
      if (i % 20 == 19) {
        ExecSql(writer, "PRAGMA wal_checkpoint(PASSIVE);");
      }
    }
  }

  stop.store(true, std::memory_order_release);
  for (std::thread& t : readers) {
    t.join();
  }
  EXPECT_EQ(reader_errors.load(std::memory_order_relaxed), 0U);
  EXPECT_GT(snapshots_checked.load(std::memory_order_relaxed), 100U);

  // After all readers finish, TRUNCATE checkpoint must succeed cleanly with busy=0!
  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value());
    auto prep = opened->Prepare(Utf8View{"PRAGMA wal_checkpoint(TRUNCATE);"});
    ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
    ASSERT_EQ(*prep->statement->Step(), WriteStep::kRow);
    EXPECT_EQ(*prep->statement->row()[0].integer_value(), 0);
    ASSERT_EQ(*prep->statement->Step(), WriteStep::kDone);
    ASSERT_TRUE(prep->statement->Finalize().has_value());
  }
}

}  // namespace
}  // namespace modern_sqlite
