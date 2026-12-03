#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/session/read_session.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDatabase final {
 public:
  explicit TempDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    static const auto kRunNonce =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    path_ = std::filesystem::temp_directory_path() /
            ("modern-sqlite-concurrency-" + std::string{label} + "-" + std::to_string(kRunNonce) +
             "-" + std::to_string(counter.fetch_add(1U)) + ".db");
    RemoveFiles();
  }

  ~TempDatabase() { RemoveFiles(); }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
  [[nodiscard]] std::string path_string() const { return path_.string(); }

 private:
  void RemoveFiles() const noexcept {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    std::filesystem::remove(path_.string() + "-journal", ec);
    std::filesystem::remove(path_.string() + "-wal", ec);
  }

  std::filesystem::path path_;
};

template <typename T>
[[nodiscard]] T Must(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void Exec(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  ASSERT_TRUE(prepared.statement.has_value());
  while (Must(prepared.statement->Step()) == WriteStep::kRow) {
  }
  ASSERT_TRUE(prepared.statement->Finalize().has_value());
}

[[nodiscard]] Result<WriteStep> TryExec(WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (!prepared->statement.has_value()) {
    return WriteStep::kDone;
  }
  Result<WriteStep> step = WriteStep::kDone;
  while (true) {
    step = prepared->statement->Step();
    if (!step.has_value() || *step == WriteStep::kDone) {
      break;
    }
  }
  static_cast<void>(prepared->statement->Finalize());
  return step;
}

[[nodiscard]] std::vector<std::vector<SqlValue>> Query(WriteSession& session,
                                                       std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    throw std::runtime_error("expected statement");
  }
  std::vector<std::vector<SqlValue>> rows;
  while (Must(prepared.statement->Step()) == WriteStep::kRow) {
    std::vector<SqlValue> row;
    row.reserve(prepared.statement->row().size());
    for (const SqlValue& cell : prepared.statement->row()) {
      row.push_back(cell.Clone());
    }
    rows.push_back(std::move(row));
  }
  if (!prepared.statement->Finalize().has_value()) {
    throw std::runtime_error("finalize failed");
  }
  return rows;
}

[[nodiscard]] std::vector<std::vector<SqlValue>> QueryRead(ReadSession& session,
                                                           std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}));
  if (!prepared.statement.has_value()) {
    throw std::runtime_error("expected statement");
  }
  std::vector<std::vector<SqlValue>> rows;
  while (Must(prepared.statement->Step()) == ReadStep::kRow) {
    std::vector<SqlValue> row;
    row.reserve(prepared.statement->row().size());
    for (const SqlValue& cell : prepared.statement->row()) {
      row.push_back(cell.Clone());
    }
    rows.push_back(std::move(row));
  }
  if (!prepared.statement->Finalize().has_value()) {
    throw std::runtime_error("finalize failed");
  }
  return rows;
}

TEST(ConcurrencyLockingTest, FiveStateLockLifecycleAndBeginExclusive) {
  TempDatabase db{"five-state-exclusive"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));
  ReadSession reader = Must(ReadSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 10)");
  EXPECT_EQ(DatabaseLock::kNone, conn_a.database_lock());

  // BEGIN EXCLUSIVE acquires SHARED -> RESERVED -> PENDING -> EXCLUSIVE.
  Exec(conn_a, "BEGIN EXCLUSIVE TRANSACTION");
  EXPECT_EQ(DatabaseLock::kExclusive, conn_a.database_lock());
  EXPECT_FALSE(conn_a.autocommit());

  // While conn_a holds EXCLUSIVE, both readers and writers fail immediately with kBusy.
  auto blocked_read = reader.Prepare(Utf8View{"SELECT id FROM Items"});
  ASSERT_FALSE(blocked_read.has_value());
  EXPECT_EQ(ErrorCode::kBusy, blocked_read.error().code());
  EXPECT_EQ(DatabaseLock::kNone, reader.database_lock());

  auto blocked_write = TryExec(conn_b, "BEGIN IMMEDIATE");
  ASSERT_FALSE(blocked_write.has_value());
  EXPECT_EQ(ErrorCode::kBusy, blocked_write.error().code());
  EXPECT_EQ(DatabaseLock::kNone, conn_b.database_lock());

  Exec(conn_a, "INSERT INTO Items VALUES(2, 20)");
  Exec(conn_a, "COMMIT");
  EXPECT_EQ(DatabaseLock::kNone, conn_a.database_lock());
  EXPECT_TRUE(conn_a.autocommit());

  const auto rows = QueryRead(reader, "SELECT id, v FROM Items ORDER BY id");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(20, rows[1][1].integer_value());
  EXPECT_EQ(DatabaseLock::kNone, reader.database_lock());
}

TEST(ConcurrencyLockingTest, PendingLockPreventsWriterStarvationAndAllowsCommitRetry) {
  TempDatabase db{"pending-starvation"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_c = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 10)");
  Exec(conn_a, "INSERT INTO Items VALUES(2, 20)");

  // Warm catalogs on conn_a and conn_c before contention begins.
  ASSERT_EQ(2U, Query(conn_a, "SELECT id FROM Items").size());
  ASSERT_EQ(2U, Query(conn_c, "SELECT id FROM Items").size());

  // conn_a holds SHARED via an active row-suspended SELECT.
  auto select_a = Must(conn_a.Prepare(Utf8View{"SELECT id, v FROM Items ORDER BY id"}));
  ASSERT_TRUE(select_a.statement.has_value());
  ASSERT_EQ(WriteStep::kRow, Must(select_a.statement->Step()));
  EXPECT_EQ(DatabaseLock::kShared, conn_a.database_lock());

  // conn_b starts an IMMEDIATE transaction (acquires RESERVED) and mutates.
  Exec(conn_b, "BEGIN IMMEDIATE");
  EXPECT_EQ(DatabaseLock::kReserved, conn_b.database_lock());
  Exec(conn_b, "INSERT INTO Items VALUES(3, 30)");

  // conn_b attempts COMMIT while conn_a holds SHARED -> transitions to PENDING and returns kBusy.
  auto busy_commit = TryExec(conn_b, "COMMIT");
  ASSERT_FALSE(busy_commit.has_value());
  EXPECT_EQ(ErrorCode::kBusy, busy_commit.error().code());
  EXPECT_EQ(DatabaseLock::kPending, conn_b.database_lock());
  EXPECT_FALSE(conn_b.autocommit());

  // Because conn_b holds PENDING, new reader conn_c is blocked (preventing writer starvation).
  auto blocked_c = TryExec(conn_c, "SELECT id FROM Items");
  ASSERT_FALSE(blocked_c.has_value());
  EXPECT_EQ(ErrorCode::kBusy, blocked_c.error().code());
  EXPECT_EQ(DatabaseLock::kNone, conn_c.database_lock());

  // Once conn_a drains and releases SHARED, conn_b retries COMMIT and succeeds.
  ASSERT_EQ(WriteStep::kRow, Must(select_a.statement->Step()));
  ASSERT_EQ(WriteStep::kDone, Must(select_a.statement->Step()));
  ASSERT_TRUE(select_a.statement->Finalize().has_value());
  EXPECT_EQ(DatabaseLock::kNone, conn_a.database_lock());

  Exec(conn_b, "COMMIT");
  EXPECT_EQ(DatabaseLock::kNone, conn_b.database_lock());
  EXPECT_TRUE(conn_b.autocommit());

  const auto rows = Query(conn_c, "SELECT id, v FROM Items ORDER BY id");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(30, rows[2][1].integer_value());
}

TEST(ConcurrencyLockingTest, ExplicitCommitBusyCanBeRolledBackCleanly) {
  TempDatabase db{"commit-busy-rollback"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 10)");

  auto select_a = Must(conn_a.Prepare(Utf8View{"SELECT id FROM Items"}));
  ASSERT_TRUE(select_a.statement.has_value());
  ASSERT_EQ(WriteStep::kRow, Must(select_a.statement->Step()));
  EXPECT_EQ(DatabaseLock::kShared, conn_a.database_lock());

  Exec(conn_b, "BEGIN IMMEDIATE");
  Exec(conn_b, "INSERT INTO Items VALUES(2, 20)");
  auto busy_commit = TryExec(conn_b, "COMMIT");
  ASSERT_FALSE(busy_commit.has_value());
  EXPECT_EQ(ErrorCode::kBusy, busy_commit.error().code());
  EXPECT_EQ(DatabaseLock::kPending, conn_b.database_lock());

  // Caller chooses ROLLBACK instead of retrying COMMIT: must succeed cleanly and release locks.
  Exec(conn_b, "ROLLBACK");
  EXPECT_EQ(DatabaseLock::kNone, conn_b.database_lock());
  EXPECT_TRUE(conn_b.autocommit());

  ASSERT_EQ(WriteStep::kDone, Must(select_a.statement->Step()));
  ASSERT_TRUE(select_a.statement->Finalize().has_value());

  const auto rows = Query(conn_a, "SELECT id, v FROM Items ORDER BY id");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(10, rows[0][1].integer_value());
}

TEST(ConcurrencyLockingTest, DeferredUpgradeReturnsBusyImmediatelyWithoutCallingBusyHandler) {
  TempDatabase db{"deferred-deadlock-avoidance"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 10)");

  std::uint32_t busy_calls = 0;
  conn_a.SetBusyHandler([&busy_calls](std::uint32_t) {
    ++busy_calls;
    return true;
  });

  // conn_a starts DEFERRED and reads -> holds SHARED snapshot.
  Exec(conn_a, "BEGIN DEFERRED");
  ASSERT_EQ(1U, Query(conn_a, "SELECT id FROM Items").size());
  EXPECT_EQ(DatabaseLock::kShared, conn_a.database_lock());

  // conn_b starts IMMEDIATE -> acquires RESERVED while conn_a holds SHARED.
  Exec(conn_b, "BEGIN IMMEDIATE");
  Exec(conn_b, "INSERT INTO Items VALUES(2, 20)");
  EXPECT_EQ(DatabaseLock::kReserved, conn_b.database_lock());

  // conn_a tries to upgrade SHARED -> RESERVED: must NOT invoke busy handler (deadlock prevention).
  auto upgrade = TryExec(conn_a, "INSERT INTO Items VALUES(3, 30)");
  ASSERT_FALSE(upgrade.has_value());
  EXPECT_EQ(ErrorCode::kBusy, upgrade.error().code());
  EXPECT_EQ(0U, busy_calls);
  EXPECT_EQ(DatabaseLock::kShared, conn_a.database_lock());
  EXPECT_FALSE(conn_a.autocommit());

  // conn_a rolls back cleanly, allowing conn_b to COMMIT.
  Exec(conn_a, "ROLLBACK");
  EXPECT_EQ(DatabaseLock::kNone, conn_a.database_lock());

  Exec(conn_b, "COMMIT");
  const auto rows = Query(conn_a, "SELECT id, v FROM Items ORDER BY id");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(20, rows[1][1].integer_value());
}

TEST(ConcurrencyLockingTest, CustomBusyHandlerTracksInvocationsAndFreshWriteRetriesSafely) {
  TempDatabase db{"busy-handler-fresh-write"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 10)");
  ASSERT_EQ(1U, Query(conn_b, "SELECT id FROM Items").size());

  Exec(conn_a, "BEGIN IMMEDIATE");
  Exec(conn_a, "INSERT INTO Items VALUES(2, 20)");

  // On the 3rd busy callback (prior_invocations == 2), conn_a commits. Because conn_b drops
  // SHARED before invoking the busy handler, conn_a can upgrade to EXCLUSIVE without deadlock!
  std::vector<std::uint32_t> observed_counts;
  conn_b.SetBusyHandler([&](std::uint32_t prior_invocations) {
    observed_counts.push_back(prior_invocations);
    if (prior_invocations == 2U) {
      Exec(conn_a, "COMMIT");
    }
    return prior_invocations < 5U;
  });

  Exec(conn_b, "INSERT INTO Items VALUES(3, (SELECT sum(v) FROM Items))");
  EXPECT_EQ((std::vector<std::uint32_t>{0U, 1U, 2U}), observed_counts);

  // conn_b saw conn_a's fresh committed snapshot (10 + 20 = 30) after retrying!
  const auto rows = Query(conn_b, "SELECT id, v FROM Items ORDER BY id");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(30, rows[2][1].integer_value());
}

TEST(ConcurrencyLockingTest, BusyTimeoutExpiresWhenExclusiveLockIsHeld) {
  TempDatabase db{"busy-timeout-expires"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  Exec(conn_a, "BEGIN EXCLUSIVE");

  conn_b.SetBusyTimeout(std::chrono::milliseconds{40});
  const auto start = std::chrono::steady_clock::now();
  auto blocked = TryExec(conn_b, "BEGIN IMMEDIATE");
  const auto elapsed = std::chrono::steady_clock::now() - start;

  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::kBusy, blocked.error().code());
  EXPECT_GE(elapsed, std::chrono::milliseconds{20});
  EXPECT_EQ(DatabaseLock::kNone, conn_b.database_lock());

  Exec(conn_a, "COMMIT");
}

TEST(ConcurrencyLockingTest, CrossConnectionSchemaRefreshUpdatesPreparedAndNewStatements) {
  TempDatabase db{"cross-conn-schema-refresh"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));
  ReadSession reader = Must(ReadSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, name TEXT)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 'alpha')");

  // Prepare statements on conn_b and reader before conn_a alters the schema.
  auto select_b = Must(conn_b.Prepare(Utf8View{"SELECT id, name FROM Items ORDER BY id"}));
  auto insert_b = Must(conn_b.Prepare(Utf8View{"INSERT INTO Items VALUES(?1, ?2)"}));
  auto select_r = Must(reader.Prepare(Utf8View{"SELECT count(*) FROM Items"}));
  ASSERT_TRUE(select_b.statement.has_value());
  ASSERT_TRUE(insert_b.statement.has_value());
  ASSERT_TRUE(select_r.statement.has_value());

  // Execute once at schema_cookie == 1.
  ASSERT_EQ(WriteStep::kRow, Must(select_b.statement->Step()));
  ASSERT_EQ(WriteStep::kDone, Must(select_b.statement->Step()));
  ASSERT_EQ(ReadStep::kRow, Must(select_r.statement->Step()));
  EXPECT_EQ(1, select_r.statement->row()[0].integer_value());
  ASSERT_EQ(ReadStep::kDone, Must(select_r.statement->Step()));

  // conn_a creates an index on Items and a brand-new table Extra.
  Exec(conn_a, "CREATE UNIQUE INDEX idx_items_name ON Items(name)");
  Exec(conn_a, "CREATE TABLE Extra(k INTEGER PRIMARY KEY, label TEXT)");
  Exec(conn_a, "INSERT INTO Extra VALUES(100, 'new-table')");

  // conn_b re-executes its pre-prepared INSERT: must detect schema change, recompile WITH
  // idx_items_name, and maintain the index (rejecting duplicates and inserting valid rows)!
  ASSERT_TRUE(insert_b.statement->Bind(1, SqlValue::Integer(2)).has_value());
  ASSERT_TRUE(insert_b.statement->Bind(2, SqlValue::Text("alpha")).has_value());
  auto dup = insert_b.statement->Step();
  ASSERT_FALSE(dup.has_value());
  EXPECT_EQ(ErrorCode::kConstraint, dup.error().code());
  static_cast<void>(insert_b.statement->Reset());

  ASSERT_TRUE(insert_b.statement->Bind(1, SqlValue::Integer(2)).has_value());
  ASSERT_TRUE(insert_b.statement->Bind(2, SqlValue::Text("beta")).has_value());
  ASSERT_EQ(WriteStep::kDone, Must(insert_b.statement->Step()));

  // conn_b re-executes pre-prepared SELECT and prepares a query against the new table Extra.
  ASSERT_EQ(WriteStep::kRow, Must(select_b.statement->Step()));
  ASSERT_EQ(WriteStep::kRow, Must(select_b.statement->Step()));
  EXPECT_EQ("beta", select_b.statement->row()[1].text_value()->bytes());
  ASSERT_EQ(WriteStep::kDone, Must(select_b.statement->Step()));

  const auto extra_rows = Query(conn_b, "SELECT k, label FROM Extra");
  ASSERT_EQ(1U, extra_rows.size());
  EXPECT_EQ("new-table", extra_rows[0][1].text_value()->bytes());

  // ReadSession re-executes pre-prepared SELECT and prepares against Extra.
  ASSERT_EQ(ReadStep::kRow, Must(select_r.statement->Step()));
  EXPECT_EQ(2, select_r.statement->row()[0].integer_value());
  ASSERT_EQ(ReadStep::kDone, Must(select_r.statement->Step()));

  const auto reader_extra = QueryRead(reader, "SELECT label FROM Extra WHERE k = 100");
  ASSERT_EQ(1U, reader_extra.size());
  EXPECT_EQ("new-table", reader_extra[0][0].text_value()->bytes());

  // Verify index lookup and uniqueness via conn_a.
  const auto indexed = Query(conn_a, "SELECT id FROM Items WHERE name = 'beta'");
  ASSERT_EQ(1U, indexed.size());
  EXPECT_EQ(2, indexed[0][0].integer_value());
}

TEST(ConcurrencyLockingTest, MultiThreadedReadersAndWritersCoordinateWithBusyTimeout) {
  TempDatabase db{"multithreaded-rw"};
  {
    WriteSession setup = Must(WriteSession::Open(db.path_string()));
    Exec(setup, "CREATE TABLE Log(id INTEGER PRIMARY KEY, worker INTEGER, seq INTEGER)");
  }

  constexpr int kWriters = 2;
  constexpr int kRowsPerWriter = 25;
  std::atomic<bool> writers_done{false};
  std::mutex error_mutex;
  std::vector<std::string> thread_errors;
  auto record_error = [&](std::string message) {
    const std::scoped_lock lock{error_mutex};
    thread_errors.push_back(std::move(message));
  };
  std::vector<std::thread> threads;

  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&, w]() {
      try {
        WriteSession writer = Must(WriteSession::Open(db.path_string()));
        writer.SetBusyTimeout(std::chrono::milliseconds{5000});
        auto insert = Must(writer.Prepare(Utf8View{"INSERT INTO Log(worker, seq) VALUES(?1, ?2)"}));
        if (!insert.statement.has_value()) {
          record_error("writer prepare produced empty statement");
          return;
        }
        for (int seq = 0; seq < kRowsPerWriter; ++seq) {
          if (!insert.statement->Bind(1, SqlValue::Integer(w)).has_value() ||
              !insert.statement->Bind(2, SqlValue::Integer(seq)).has_value()) {
            record_error("writer bind failed");
            return;
          }
          if (Must(insert.statement->Step()) != WriteStep::kDone) {
            record_error("writer step did not finish");
            return;
          }
          if (!insert.statement->Reset().has_value()) {
            record_error("writer reset failed");
            return;
          }
        }
        if (!insert.statement->Finalize().has_value()) {
          record_error("writer finalize failed");
        }
      } catch (const std::exception& ex) {
        record_error(std::string{"writer exception: "} + ex.what());
      }
    });
  }

  std::atomic<int> reader_checks{0};
  std::thread reader_thread([&]() {
    try {
      ReadSession reader = Must(ReadSession::Open(db.path_string()));
      reader.SetBusyTimeout(std::chrono::milliseconds{5000});
      auto count_stmt = Must(reader.Prepare(Utf8View{"SELECT count(*) FROM Log"}));
      if (!count_stmt.statement.has_value()) {
        record_error("reader prepare produced empty statement");
        return;
      }
      std::int64_t previous = 0;
      while (!writers_done.load(std::memory_order_acquire) || reader_checks.load() == 0) {
        if (Must(count_stmt.statement->Step()) != ReadStep::kRow) {
          record_error("reader expected row");
          return;
        }
        const std::int64_t current = count_stmt.statement->row()[0].integer_value().value_or(-1);
        if (current < previous) {
          record_error("reader observed non-monotonic count");
          return;
        }
        previous = current;
        if (Must(count_stmt.statement->Step()) != ReadStep::kDone) {
          record_error("reader expected done");
          return;
        }
        if (!count_stmt.statement->Reset().has_value()) {
          record_error("reader reset failed");
          return;
        }
        reader_checks.fetch_add(1, std::memory_order_relaxed);
      }
      if (!count_stmt.statement->Finalize().has_value()) {
        record_error("reader finalize failed");
      }
    } catch (const std::exception& ex) {
      record_error(std::string{"reader exception: "} + ex.what());
    }
  });

  for (auto& t : threads) {
    t.join();
  }
  writers_done.store(true, std::memory_order_release);
  reader_thread.join();
  ASSERT_TRUE(thread_errors.empty()) << thread_errors.front();

  WriteSession verify = Must(WriteSession::Open(db.path_string()));
  const auto total = Query(verify, "SELECT count(*), sum(seq) FROM Log");
  ASSERT_EQ(1U, total.size());
  EXPECT_EQ(kWriters * kRowsPerWriter, total[0][0].integer_value());
  EXPECT_EQ(kWriters * (kRowsPerWriter * (kRowsPerWriter - 1) / 2), total[0][1].integer_value());
  EXPECT_GT(reader_checks.load(), 0);
}

TEST(ConcurrencyLockingTest, InterruptAbortsLongRunningQueryAndKeepsSessionHealthy) {
  TempDatabase db{"interrupt-query"};
  WriteSession writer = Must(WriteSession::Open(db.path_string()));
  Exec(writer, "CREATE TABLE T(x INTEGER)");
  Exec(writer, "INSERT INTO T VALUES(42)");
  ReadSession reader = Must(ReadSession::Open(db.path_string()));

  constexpr std::string_view kHeavyQuery =
      "WITH RECURSIVE cnt(n) AS ("
      "  SELECT 1 UNION ALL SELECT n + 1 FROM cnt WHERE n < 50000000"
      ") SELECT count(*) FROM cnt";

  // 1. Interrupt on ReadSession from another thread.
  {
    auto prepared = Must(reader.Prepare(Utf8View{kHeavyQuery}));
    ASSERT_TRUE(prepared.statement.has_value());
    std::thread interrupter([&reader]() {
      std::this_thread::sleep_for(std::chrono::milliseconds{25});
      reader.Interrupt();
    });
    const auto stepped = prepared.statement->Step();
    interrupter.join();
    ASSERT_FALSE(stepped.has_value());
    EXPECT_EQ(ErrorCode::kInterrupted, stepped.error().code());
    EXPECT_FALSE(reader.is_interrupted());
    EXPECT_EQ(DatabaseLock::kNone, reader.database_lock());
    static_cast<void>(prepared.statement->Finalize());

    // Subsequent queries on the same ReadSession succeed normally.
    const auto rows = QueryRead(reader, "SELECT x FROM T");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(42, rows[0][0].integer_value());
  }

  // 2. Interrupt on WriteSession from another thread.
  {
    auto prepared = Must(writer.Prepare(Utf8View{kHeavyQuery}));
    ASSERT_TRUE(prepared.statement.has_value());
    std::thread interrupter([&writer]() {
      std::this_thread::sleep_for(std::chrono::milliseconds{25});
      writer.Interrupt();
    });
    const auto stepped = prepared.statement->Step();
    interrupter.join();
    ASSERT_FALSE(stepped.has_value());
    EXPECT_EQ(ErrorCode::kInterrupted, stepped.error().code());
    EXPECT_FALSE(writer.is_interrupted());
    EXPECT_EQ(DatabaseLock::kNone, writer.database_lock());
    static_cast<void>(prepared.statement->Finalize());

    // Subsequent writes and reads on the same WriteSession succeed normally.
    Exec(writer, "INSERT INTO T VALUES(99)");
    const auto rows = Query(writer, "SELECT count(*) FROM T");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(2, rows[0][0].integer_value());
  }
}

TEST(ConcurrencyLockingTest, InterruptWakesBlockedBusyTimeoutImmediately) {
  TempDatabase db{"interrupt-busy-wait"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  Exec(conn_a, "BEGIN EXCLUSIVE");

  conn_b.SetBusyTimeout(std::chrono::milliseconds{5000});

  // 1. Interrupt during Prepare() blocked on busy timeout.
  {
    std::thread interrupter([&conn_b]() {
      std::this_thread::sleep_for(std::chrono::milliseconds{30});
      conn_b.Interrupt();
    });
    const auto start = std::chrono::steady_clock::now();
    const auto result = TryExec(conn_b, "BEGIN IMMEDIATE");
    const auto elapsed = std::chrono::steady_clock::now() - start;
    interrupter.join();

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ErrorCode::kInterrupted, result.error().code());
    EXPECT_LT(elapsed, std::chrono::milliseconds{1000});
    EXPECT_FALSE(conn_b.is_interrupted());
    EXPECT_EQ(DatabaseLock::kNone, conn_b.database_lock());
  }

  Exec(conn_a, "COMMIT");

  // 2. Warm conn_b's catalog and pre-prepare BEGIN IMMEDIATE, then interrupt during Step()!
  auto begin_b = Must(conn_b.Prepare(Utf8View{"BEGIN IMMEDIATE"}));
  ASSERT_TRUE(begin_b.statement.has_value());

  Exec(conn_a, "BEGIN EXCLUSIVE");
  {
    std::thread interrupter([&conn_b]() {
      std::this_thread::sleep_for(std::chrono::milliseconds{30});
      conn_b.Interrupt();
    });
    const auto start = std::chrono::steady_clock::now();
    const auto result = begin_b.statement->Step();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    interrupter.join();

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ErrorCode::kInterrupted, result.error().code());
    EXPECT_LT(elapsed, std::chrono::milliseconds{1000});
    EXPECT_FALSE(conn_b.is_interrupted());
    EXPECT_EQ(DatabaseLock::kNone, conn_b.database_lock());
  }
  static_cast<void>(begin_b.statement->Finalize());

  Exec(conn_a, "COMMIT");

  // After conn_a releases EXCLUSIVE, conn_b works normally again.
  Exec(conn_b, "INSERT INTO Items VALUES(7)");
  const auto rows = Query(conn_b, "SELECT id FROM Items");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(7, rows[0][0].integer_value());
}

TEST(ConcurrencyLockingTest, InterruptedWriteTransactionRollsBackAtomically) {
  TempDatabase db{"interrupt-write-rollback"};
  WriteSession session = Must(WriteSession::Open(db.path_string()));
  Exec(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  Exec(session, "INSERT INTO Items VALUES(1)");

  Exec(session, "BEGIN IMMEDIATE");
  Exec(session, "INSERT INTO Items VALUES(2)");

  // Trigger interrupt during an expensive write statement inside an explicit transaction.
  auto heavy_write =
      Must(session.Prepare(Utf8View{"INSERT INTO Items VALUES("
                                    "(WITH RECURSIVE cnt(n) AS ("
                                    "  SELECT 1 UNION ALL SELECT n + 1 FROM cnt WHERE n < 50000000"
                                    ") SELECT count(*) FROM cnt))"}));
  ASSERT_TRUE(heavy_write.statement.has_value());

  std::thread interrupter([&session]() {
    std::this_thread::sleep_for(std::chrono::milliseconds{25});
    session.Interrupt();
  });
  const auto stepped = heavy_write.statement->Step();
  interrupter.join();

  ASSERT_FALSE(stepped.has_value());
  EXPECT_EQ(ErrorCode::kInterrupted, stepped.error().code());
  EXPECT_FALSE(session.is_interrupted());
  static_cast<void>(heavy_write.statement->Finalize());

  // Interrupted write transaction rolls back to clean autocommit state.
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(DatabaseLock::kNone, session.database_lock());
  const auto rows = Query(session, "SELECT id FROM Items ORDER BY id");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
}

TEST(ConcurrencyLockingTest, SharedToExclusiveHotJournalRecoveryContentionRestoresPageBytes) {
  TempDatabase db{"hot-journal-concurrent"};
  {
    WriteSession setup = Must(WriteSession::Open(db.path_string()));
    Exec(setup, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
    Exec(setup, "INSERT INTO Items VALUES(1, 100)");
  }

  // Create a genuine hot journal via RollbackJournal capturing original page 1 and overwriting
  // user_version bytes (60..61) on disk to 0xdead without committing or rolling back.
  const std::filesystem::path journal_path = db.path_string() + "-journal";
  {
    NativeVfs vfs;
    auto db_file = Must(vfs.Open(db.path_string(), FileOpenOptions{
                                                       .kind = FileKind::kMainDatabase,
                                                       .access = FileAccessMode::kReadWrite,
                                                   }));
    const FileProperties props = Must(db_file.file->Properties());
    const ByteCount sector_size = Must(ResolveRollbackJournalSectorSize(props));
    ByteBuffer page1{ByteCount{4096}};
    const auto read = Must(db_file.file->ReadAt(page1.mutable_view(), FileOffset{0}));
    ASSERT_EQ(4096U, read.bytes_read().value());

    auto journal = Must(RollbackJournal::Create(vfs, db.path_string(), props));
    auto tx = Must(JournalTransaction::Begin(*journal, JournalTransactionInfo{
                                                           .page_size = ByteCount{4096},
                                                           .sector_size = sector_size,
                                                           .original_page_count = 2U,
                                                       }));
    ASSERT_TRUE(
        tx->CapturePage(JournalPageImage{.page_number = PageNumber{1}, .bytes = page1.view()})
            .has_value());
    ASSERT_TRUE(tx->SyncJournal().has_value());
    ByteBuffer corrupted_page1 = ByteBuffer::CopyOf(page1.view());
    corrupted_page1.mutable_view()[60] = std::byte{0xde};
    corrupted_page1.mutable_view()[61] = std::byte{0xad};
    ASSERT_TRUE(db_file.file->WriteAt(corrupted_page1.view(), FileOffset{0}).has_value());
    ASSERT_TRUE(db_file.file->Sync(SyncOptions{}).has_value());
  }
  ASSERT_TRUE(std::filesystem::exists(journal_path));

  // Deterministically hold SHARED on another file handle so hot-journal recovery hits kBusy on
  // SHARED -> PENDING -> EXCLUSIVE, drops SHARED, invokes BusyHandler, and recovers once SHARED
  // releases!
  NativeVfs blocker_vfs;
  auto blocker = Must(blocker_vfs.Open(db.path_string(), FileOpenOptions{
                                                             .kind = FileKind::kMainDatabase,
                                                             .access = FileAccessMode::kReadOnly,
                                                         }));
  ASSERT_TRUE(blocker.file->Lock(DatabaseLock::kShared).has_value());

  WriteSession recoverer = Must(WriteSession::Open(db.path_string()));
  std::uint32_t busy_calls = 0;
  recoverer.SetBusyHandler([&](std::uint32_t prior_invocations) {
    ++busy_calls;
    if (prior_invocations == 1U) {
      // Release the blocking SHARED lock so the next retry acquires EXCLUSIVE and recovers.
      EXPECT_TRUE(blocker.file->Unlock(DatabaseLock::kNone).has_value());
    }
    return prior_invocations < 5U;
  });

  const auto rows = Query(recoverer, "SELECT v FROM Items WHERE id = 1");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(100, rows[0][0].integer_value());
  EXPECT_EQ(2U, busy_calls);
  EXPECT_FALSE(std::filesystem::exists(journal_path));

  // Verify the torn 0xdead bytes in page 1 were actually restored to 0x0000 on disk.
  {
    NativeVfs verify_vfs;
    auto db_file = Must(verify_vfs.Open(db.path_string(), FileOpenOptions{
                                                              .kind = FileKind::kMainDatabase,
                                                              .access = FileAccessMode::kReadOnly,
                                                          }));
    ByteBuffer header{ByteCount{100}};
    const auto read = Must(db_file.file->ReadAt(header.mutable_view(), FileOffset{0}));
    ASSERT_EQ(100U, read.bytes_read().value());
    EXPECT_EQ(std::byte{0x00}, header.view()[60]);
    EXPECT_EQ(std::byte{0x00}, header.view()[61]);
  }
}

TEST(ConcurrencyLockingTest, SetBusyTimeoutNonPositiveClearsPriorBusyHandler) {
  TempDatabase db{"busy-timeout-clear"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  ASSERT_EQ(0U, Query(conn_b, "SELECT id FROM Items").size());
  Exec(conn_a, "BEGIN EXCLUSIVE");

  std::uint32_t calls = 0;
  conn_b.SetBusyHandler([&calls](std::uint32_t) {
    ++calls;
    return false;
  });
  conn_b.SetBusyTimeout(std::chrono::milliseconds{0});
  auto blocked = TryExec(conn_b, "BEGIN IMMEDIATE");
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::kBusy, blocked.error().code());
  EXPECT_EQ(0U, calls);

  conn_b.SetBusyHandler([&calls](std::uint32_t) {
    ++calls;
    return false;
  });
  conn_b.SetBusyTimeout(std::chrono::milliseconds{-50});
  blocked = TryExec(conn_b, "BEGIN IMMEDIATE");
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::kBusy, blocked.error().code());
  EXPECT_EQ(0U, calls);

  Exec(conn_a, "COMMIT");
}

TEST(ConcurrencyLockingTest, BeginExclusiveWaitsOnActiveReaderWithBusyHandler) {
  TempDatabase db{"begin-exclusive-busy"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 10)");
  ASSERT_EQ(1U, Query(conn_b, "SELECT id FROM Items").size());

  auto select_a = Must(conn_a.Prepare(Utf8View{"SELECT id FROM Items"}));
  ASSERT_TRUE(select_a.statement.has_value());
  ASSERT_EQ(WriteStep::kRow, Must(select_a.statement->Step()));
  EXPECT_EQ(DatabaseLock::kShared, conn_a.database_lock());

  std::vector<std::uint32_t> counts;
  conn_b.SetBusyHandler([&](std::uint32_t prior_invocations) {
    counts.push_back(prior_invocations);
    if (prior_invocations == 1U) {
      EXPECT_EQ(WriteStep::kDone, Must(select_a.statement->Step()));
      EXPECT_TRUE(select_a.statement->Finalize().has_value());
    }
    return prior_invocations < 5U;
  });

  Exec(conn_b, "BEGIN EXCLUSIVE");
  EXPECT_EQ((std::vector<std::uint32_t>{0U, 1U}), counts);
  EXPECT_EQ(DatabaseLock::kExclusive, conn_b.database_lock());
  Exec(conn_b, "INSERT INTO Items VALUES(2, 20)");
  Exec(conn_b, "COMMIT");
  EXPECT_EQ(DatabaseLock::kNone, conn_b.database_lock());
  EXPECT_EQ(2U, Query(conn_a, "SELECT id FROM Items").size());
}

TEST(ConcurrencyLockingTest, ExplicitCommitBusyAllowsAdditionalWritesAndSavepointsBeforeRetry) {
  TempDatabase db{"commit-busy-unsealed"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 10)");
  ASSERT_EQ(1U, Query(conn_b, "SELECT id FROM Items").size());

  auto select_a = Must(conn_a.Prepare(Utf8View{"SELECT id FROM Items"}));
  ASSERT_TRUE(select_a.statement.has_value());
  ASSERT_EQ(WriteStep::kRow, Must(select_a.statement->Step()));

  Exec(conn_b, "BEGIN IMMEDIATE");
  Exec(conn_b, "INSERT INTO Items VALUES(2, 20)");

  // COMMIT hits kBusy while conn_a holds SHARED, but the transaction stays open and unsealed!
  auto busy_commit = TryExec(conn_b, "COMMIT");
  ASSERT_FALSE(busy_commit.has_value());
  EXPECT_EQ(ErrorCode::kBusy, busy_commit.error().code());
  EXPECT_EQ(DatabaseLock::kPending, conn_b.database_lock());
  EXPECT_FALSE(conn_b.autocommit());

  // Further writes and savepoints inside the still-open transaction succeed cleanly.
  Exec(conn_b, "SAVEPOINT sp");
  Exec(conn_b, "INSERT INTO Items VALUES(3, 30)");
  Exec(conn_b, "INSERT INTO Items VALUES(4, 40)");
  Exec(conn_b, "ROLLBACK TO sp");
  Exec(conn_b, "RELEASE sp");
  Exec(conn_b, "INSERT INTO Items VALUES(5, 50)");

  // Release conn_a's SHARED lock and retry COMMIT.
  ASSERT_EQ(WriteStep::kDone, Must(select_a.statement->Step()));
  ASSERT_TRUE(select_a.statement->Finalize().has_value());

  Exec(conn_b, "COMMIT");
  EXPECT_TRUE(conn_b.autocommit());
  EXPECT_EQ(DatabaseLock::kNone, conn_b.database_lock());

  const auto rows = Query(conn_a, "SELECT id, v FROM Items ORDER BY id");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(5, rows[2][0].integer_value());
}

TEST(ConcurrencyLockingTest, InterruptDuringBlockedExplicitCommitRollsBackAndReleasesPending) {
  TempDatabase db{"interrupt-explicit-commit"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 10)");
  ASSERT_EQ(1U, Query(conn_b, "SELECT id FROM Items").size());

  auto select_a = Must(conn_a.Prepare(Utf8View{"SELECT id FROM Items"}));
  ASSERT_TRUE(select_a.statement.has_value());
  ASSERT_EQ(WriteStep::kRow, Must(select_a.statement->Step()));

  Exec(conn_b, "BEGIN IMMEDIATE");
  Exec(conn_b, "INSERT INTO Items VALUES(2, 20)");
  conn_b.SetBusyTimeout(std::chrono::milliseconds{5000});

  auto commit_stmt = Must(conn_b.Prepare(Utf8View{"COMMIT"}));
  ASSERT_TRUE(commit_stmt.statement.has_value());
  std::thread interrupter([&conn_b]() {
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    conn_b.Interrupt();
  });
  const auto stepped = commit_stmt.statement->Step();
  interrupter.join();
  static_cast<void>(commit_stmt.statement->Finalize());

  ASSERT_FALSE(stepped.has_value());
  EXPECT_EQ(ErrorCode::kInterrupted, stepped.error().code());
  EXPECT_FALSE(conn_b.is_interrupted());
  EXPECT_TRUE(conn_b.autocommit());
  EXPECT_EQ(DatabaseLock::kNone, conn_b.database_lock());

  ASSERT_EQ(WriteStep::kDone, Must(select_a.statement->Step()));
  ASSERT_TRUE(select_a.statement->Finalize().has_value());

  // Transaction was rolled back atomically and conn_b is immediately reusable.
  const auto rows = Query(conn_b, "SELECT id FROM Items ORDER BY id");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
}

TEST(ConcurrencyLockingTest, InterruptDuringAutocommitImplicitCommitRollsBackAndClearsFlag) {
  TempDatabase db{"interrupt-autocommit-commit"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));

  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 10)");
  ASSERT_EQ(1U, Query(conn_b, "SELECT id FROM Items").size());

  auto select_a = Must(conn_a.Prepare(Utf8View{"SELECT id FROM Items"}));
  ASSERT_TRUE(select_a.statement.has_value());
  ASSERT_EQ(WriteStep::kRow, Must(select_a.statement->Step()));

  // Autocommit INSERT acquires RESERVED cleanly while conn_a holds SHARED, then blocks inside
  // CompletePendingSuccess() -> Pager::Commit() -> EnsureExclusiveLock()!
  conn_b.SetBusyTimeout(std::chrono::milliseconds{5000});
  auto insert_b = Must(conn_b.Prepare(Utf8View{"INSERT INTO Items VALUES(2, 20)"}));
  ASSERT_TRUE(insert_b.statement.has_value());

  std::thread interrupter([&conn_b]() {
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    conn_b.Interrupt();
  });
  const auto stepped = insert_b.statement->Step();
  interrupter.join();
  static_cast<void>(insert_b.statement->Finalize());

  ASSERT_FALSE(stepped.has_value());
  EXPECT_EQ(ErrorCode::kInterrupted, stepped.error().code());
  EXPECT_FALSE(conn_b.is_interrupted());
  EXPECT_TRUE(conn_b.autocommit());
  EXPECT_EQ(DatabaseLock::kNone, conn_b.database_lock());

  ASSERT_EQ(WriteStep::kDone, Must(select_a.statement->Step()));
  ASSERT_TRUE(select_a.statement->Finalize().has_value());

  // Subsequent statements on conn_b succeed immediately (no leaked interrupt flag).
  Exec(conn_b, "INSERT INTO Items VALUES(3, 30)");
  const auto rows = Query(conn_b, "SELECT id FROM Items ORDER BY id");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(3, rows[1][0].integer_value());
}

TEST(ConcurrencyLockingTest, RollbackSucceedsEvenWhenInterruptFlagIsPreSet) {
  TempDatabase db{"rollback-ignores-interrupt"};
  WriteSession session = Must(WriteSession::Open(db.path_string()));
  Exec(session, "CREATE TABLE Items(id INTEGER PRIMARY KEY)");
  Exec(session, "BEGIN IMMEDIATE");
  Exec(session, "INSERT INTO Items VALUES(1)");

  auto rollback_stmt = Must(session.Prepare(Utf8View{"ROLLBACK"}));
  ASSERT_TRUE(rollback_stmt.statement.has_value());

  session.Interrupt();
  EXPECT_TRUE(session.is_interrupted());
  ASSERT_EQ(WriteStep::kDone, Must(rollback_stmt.statement->Step()));
  ASSERT_TRUE(rollback_stmt.statement->Finalize().has_value());

  EXPECT_FALSE(session.is_interrupted());
  EXPECT_TRUE(session.autocommit());
  EXPECT_EQ(DatabaseLock::kNone, session.database_lock());
  EXPECT_TRUE(Query(session, "SELECT id FROM Items").empty());
}

}  // namespace
}  // namespace modern_sqlite
