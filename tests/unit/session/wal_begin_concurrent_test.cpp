#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "modern_sqlite/diagnostics/storage_inspector.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class ConcurrentTempDb final {
 public:
  explicit ConcurrentTempDb(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("modern_sqlite_wal_conc_" + std::string{tag} + "_" + std::to_string(now) + "_" +
            std::to_string(id));
    std::filesystem::create_directories(dir_);
    db_path_ = dir_ / "test.db";
  }

  ~ConcurrentTempDb() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  ConcurrentTempDb(const ConcurrentTempDb&) = delete;
  ConcurrentTempDb& operator=(const ConcurrentTempDb&) = delete;

  [[nodiscard]] std::string path_str() const { return db_path_.string(); }

 private:
  std::filesystem::path dir_;
  std::filesystem::path db_path_;
};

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

void Exec(WriteSession& session, std::string_view sql) {
  const Status st = ExecStatus(session, sql);
  ASSERT_TRUE(st.has_value()) << sql << " failed: " << st.error().message();
}

std::int64_t QueryInt(WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  EXPECT_TRUE(prepared.has_value()) << sql;
  if (!prepared.has_value() || !prepared->statement.has_value()) {
    return -1;
  }
  WriteStatement stmt = std::move(*prepared->statement);
  auto step = stmt.Step();
  EXPECT_TRUE(step.has_value() && *step == WriteStep::Row) << sql;
  std::int64_t result = -1;
  if (step.has_value() && *step == WriteStep::Row && !stmt.row().empty()) {
    if (const auto val = stmt.row()[0].integer_value(); val.has_value()) {
      result = *val;
    }
  }
  [[maybe_unused]] const Status fin = stmt.Finalize();
  return result;
}

std::string QueryText(WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  EXPECT_TRUE(prepared.has_value()) << sql;
  if (!prepared.has_value() || !prepared->statement.has_value()) {
    return {};
  }
  WriteStatement stmt = std::move(*prepared->statement);
  auto step = stmt.Step();
  EXPECT_TRUE(step.has_value() && *step == WriteStep::Row) << sql;
  std::string result;
  if (step.has_value() && *step == WriteStep::Row && !stmt.row().empty()) {
    if (const auto text = stmt.row()[0].text_value(); text.has_value()) {
      result = std::string{text->bytes()};
    }
  }
  [[maybe_unused]] const Status fin = stmt.Finalize();
  return result;
}

TEST(WalBeginConcurrentTest, SyntaxAndNonReservedIdentifierCompatibility) {
  const ConcurrentTempDb db{"syntax"};
  auto opened = WriteSession::Open(db.path_str());
  ASSERT_TRUE(opened.has_value());
  WriteSession& s = *opened;

  Exec(s, "PRAGMA journal_mode = WAL;");
  // CONCURRENT remains usable as an unquoted table/column identifier.
  Exec(s, "CREATE TABLE concurrent(id INTEGER PRIMARY KEY, concurrent INTEGER NOT NULL);");
  Exec(s, "INSERT INTO concurrent(id, concurrent) VALUES (1, 10);");

  Exec(s, "BEGIN CONCURRENT;");
  Exec(s, "UPDATE concurrent SET concurrent = 20 WHERE id = 1;");
  Exec(s, "COMMIT;");
  EXPECT_EQ(QueryInt(s, "SELECT concurrent FROM concurrent WHERE id = 1;"), 20);

  Exec(s, "begin concurrent transaction;");
  Exec(s, "UPDATE concurrent SET concurrent = 30 WHERE id = 1;");
  Exec(s, "END TRANSACTION;");
  EXPECT_EQ(QueryInt(s, "SELECT concurrent FROM concurrent WHERE id = 1;"), 30);
  EXPECT_EQ(QueryText(s, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, DisjointTablesCommitConcurrentlyAndEvictStaleCache) {
  const ConcurrentTempDb db{"disjoint-tables"};
  auto s1_res = WriteSession::Open(db.path_str());
  auto s2_res = WriteSession::Open(db.path_str());
  ASSERT_TRUE(s1_res.has_value());
  ASSERT_TRUE(s2_res.has_value());
  WriteSession& s1 = *s1_res;
  WriteSession& s2 = *s2_res;

  Exec(s1, "PRAGMA journal_mode = WAL;");
  Exec(s1, "CREATE TABLE t1(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
  Exec(s1, "CREATE TABLE t2(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
  Exec(s1, "INSERT INTO t1 VALUES (1, 100);");
  Exec(s1, "INSERT INTO t2 VALUES (1, 200);");

  // Warm s2's page cache with t1 BEFORE starting BEGIN CONCURRENT to verify stale clean
  // cache eviction after s2 commits behind s1.
  EXPECT_EQ(QueryInt(s2, "SELECT val FROM t1 WHERE id = 1;"), 100);
  EXPECT_EQ(QueryInt(s2, "SELECT val FROM t2 WHERE id = 1;"), 200);

  // Both transactions open concurrently and mutate disjoint tables.
  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s2, "BEGIN CONCURRENT;");

  Exec(s1, "UPDATE t1 SET val = 111 WHERE id = 1;");
  Exec(s2, "UPDATE t2 SET val = 222 WHERE id = 1;");

  // Neither writer holds the WAL write lock while open; both commit cleanly.
  Exec(s1, "COMMIT;");
  Exec(s2, "COMMIT;");

  // s2 MUST observe s1's committed update on t1 (no stale clean cache page!).
  EXPECT_EQ(QueryInt(s2, "SELECT val FROM t1 WHERE id = 1;"), 111);
  EXPECT_EQ(QueryInt(s2, "SELECT val FROM t2 WHERE id = 1;"), 222);
  EXPECT_EQ(QueryInt(s1, "SELECT val FROM t2 WHERE id = 1;"), 222);
  EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, DisjointLeafPagesInSameTableCommitConcurrently) {
  const ConcurrentTempDb db{"disjoint-pages"};
  auto s1_res = WriteSession::Open(db.path_str());
  auto s2_res = WriteSession::Open(db.path_str());
  ASSERT_TRUE(s1_res.has_value());
  ASSERT_TRUE(s2_res.has_value());
  WriteSession& s1 = *s1_res;
  WriteSession& s2 = *s2_res;

  Exec(s1, "PRAGMA journal_mode = WAL;");
  Exec(s1, "CREATE TABLE big(id INTEGER PRIMARY KEY, payload TEXT NOT NULL);");
  Exec(s1, "BEGIN;");
  const std::string pad(200, 'x');
  for (int i = 1; i <= 200; ++i) {
    Exec(s1, "INSERT INTO big VALUES (" + std::to_string(i) + ", '" + pad + "');");
  }
  Exec(s1, "COMMIT;");

  // Warm both connections so schema catalog is already cached.
  EXPECT_EQ(QueryInt(s1, "SELECT count(*) FROM big;"), 200);
  EXPECT_EQ(QueryInt(s2, "SELECT count(*) FROM big;"), 200);

  // Row 1 and Row 200 live on distant leaf pages of the same B-tree (shared interior root is
  // read-only, neither leaf splits on same-length UPDATE).
  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s2, "BEGIN CONCURRENT;");
  const std::string pad_a(200, 'a');
  const std::string pad_b(200, 'b');
  Exec(s1, "UPDATE big SET payload = '" + pad_a + "' WHERE id = 1;");
  Exec(s2, "UPDATE big SET payload = '" + pad_b + "' WHERE id = 200;");

  Exec(s1, "COMMIT;");
  Exec(s2, "COMMIT;");

  EXPECT_EQ(QueryText(s1, "SELECT substr(payload, 1, 1) FROM big WHERE id = 1;"), "a");
  EXPECT_EQ(QueryText(s1, "SELECT substr(payload, 1, 1) FROM big WHERE id = 200;"), "b");
  EXPECT_EQ(QueryText(s2, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, WriteWriteConflictAbortsWithBusySnapshotAndPreservesRollback) {
  const ConcurrentTempDb db{"ww-conflict"};
  auto s1_res = WriteSession::Open(db.path_str());
  auto s2_res = WriteSession::Open(db.path_str());
  ASSERT_TRUE(s1_res.has_value());
  ASSERT_TRUE(s2_res.has_value());
  WriteSession& s1 = *s1_res;
  WriteSession& s2 = *s2_res;

  Exec(s1, "PRAGMA journal_mode = WAL;");
  Exec(s1, "CREATE TABLE shared_t(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
  Exec(s1, "INSERT INTO shared_t VALUES (1, 10), (2, 20);");

  EXPECT_EQ(QueryInt(s2, "SELECT val FROM shared_t WHERE id = 1;"), 10);

  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s2, "BEGIN CONCURRENT;");
  Exec(s1, "UPDATE shared_t SET val = 11 WHERE id = 1;");
  Exec(s2, "UPDATE shared_t SET val = 22 WHERE id = 2;");

  Exec(s1, "COMMIT;");
  // Same leaf page modified by both transactions -> s2 commit fails with Busy (snapshot conflict).
  const Status c2 = ExecStatus(s2, "COMMIT;");
  ASSERT_FALSE(c2.has_value());
  EXPECT_EQ(c2.error().code(), ErrorCode::Busy);
  EXPECT_NE(c2.error().message().find("concurrent transaction conflict"), std::string_view::npos);
  // Transaction remains cleanly open until ROLLBACK.
  EXPECT_FALSE(s2.autocommit());
  Exec(s2, "ROLLBACK;");
  EXPECT_TRUE(s2.autocommit());

  EXPECT_EQ(QueryInt(s2, "SELECT val FROM shared_t WHERE id = 1;"), 11);
  EXPECT_EQ(QueryInt(s2, "SELECT val FROM shared_t WHERE id = 2;"), 20);
  EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, PreventsWriteSkewSerializableSnapshotIsolation) {
  const ConcurrentTempDb db{"write-skew"};
  auto s1_res = WriteSession::Open(db.path_str());
  auto s2_res = WriteSession::Open(db.path_str());
  ASSERT_TRUE(s1_res.has_value());
  ASSERT_TRUE(s2_res.has_value());
  WriteSession& s1 = *s1_res;
  WriteSession& s2 = *s2_res;

  Exec(s1, "PRAGMA journal_mode = WAL;");
  Exec(s1, "CREATE TABLE a(id INTEGER PRIMARY KEY, on_call INTEGER NOT NULL);");
  Exec(s1, "CREATE TABLE b(id INTEGER PRIMARY KEY, on_call INTEGER NOT NULL);");
  Exec(s1, "INSERT INTO a VALUES (1, 1);");
  Exec(s1, "INSERT INTO b VALUES (1, 1);");
  EXPECT_EQ(QueryInt(s2, "SELECT on_call FROM a WHERE id = 1;"), 1);

  // Classic write-skew:
  // Tx1 reads a and b, sees both on_call=1, sets a=0.
  // Tx2 reads a and b, sees both on_call=1, sets b=0.
  // Under SSI (page-level OCC), second committer MUST fail with snapshot conflict.
  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s2, "BEGIN CONCURRENT;");

  EXPECT_EQ(QueryInt(s1, "SELECT on_call FROM b WHERE id = 1;"), 1);
  EXPECT_EQ(QueryInt(s2, "SELECT on_call FROM a WHERE id = 1;"), 1);

  Exec(s1, "UPDATE a SET on_call = 0 WHERE id = 1;");
  Exec(s2, "UPDATE b SET on_call = 0 WHERE id = 1;");

  Exec(s1, "COMMIT;");
  const Status c2 = ExecStatus(s2, "COMMIT;");
  ASSERT_FALSE(c2.has_value());
  EXPECT_EQ(c2.error().code(), ErrorCode::Busy);
  Exec(s2, "ROLLBACK;");

  // Invariant a.on_call + b.on_call >= 1 is strictly preserved.
  const std::int64_t total =
      QueryInt(s1, "SELECT (SELECT on_call FROM a) + (SELECT on_call FROM b);");
  EXPECT_EQ(total, 1);
  EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, ConcurrentDdlAndGrowthAndShrinkConflictDetection) {
  const ConcurrentTempDb db{"ddl-growth-shrink"};
  auto s1_res = WriteSession::Open(db.path_str());
  auto s2_res = WriteSession::Open(db.path_str());
  ASSERT_TRUE(s1_res.has_value());
  ASSERT_TRUE(s2_res.has_value());
  WriteSession& s1 = *s1_res;
  WriteSession& s2 = *s2_res;

  Exec(s1, "PRAGMA auto_vacuum = INCREMENTAL;");
  Exec(s1, "PRAGMA journal_mode = WAL;");
  Exec(s1, "CREATE TABLE t1(id INTEGER PRIMARY KEY, body TEXT NOT NULL);");
  Exec(s1, "CREATE TABLE t2(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
  Exec(s1, "INSERT INTO t1 VALUES (1, 'seed');");
  Exec(s1, "INSERT INTO t2 VALUES (1, 1);");
  EXPECT_EQ(QueryInt(s2, "SELECT val FROM t2 WHERE id = 1;"), 1);

  // 1. Concurrent DDL (schema_cookie change on Page 1) aborts concurrent DML commit.
  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s2, "BEGIN CONCURRENT;");
  Exec(s1, "CREATE TABLE t3(x INTEGER);");
  Exec(s2, "UPDATE t2 SET val = 2 WHERE id = 1;");
  Exec(s1, "COMMIT;");
  const Status ddl_conflict = ExecStatus(s2, "COMMIT;");
  ASSERT_FALSE(ddl_conflict.has_value());
  EXPECT_EQ(ddl_conflict.error().code(), ErrorCode::Busy);
  Exec(s2, "ROLLBACK;");

  // Refresh s2 catalog after DDL.
  EXPECT_EQ(QueryInt(s2, "SELECT val FROM t2 WHERE id = 1;"), 1);

  // 2. Single-side DB growth (t1 allocates new pages) vs disjoint in-page UPDATE on t2 (warm
  //    catalog): t2 commits cleanly without shrinking page_count!
  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s2, "BEGIN CONCURRENT;");
  const std::string chunk(800, 'g');
  for (int i = 2; i <= 40; ++i) {
    Exec(s1, "INSERT INTO t1 VALUES (" + std::to_string(i) + ", '" + chunk + "');");
  }
  Exec(s2, "UPDATE t2 SET val = 42 WHERE id = 1;");
  Exec(s1, "COMMIT;");
  Exec(s2, "COMMIT;");
  EXPECT_EQ(QueryInt(s1, "SELECT count(*) FROM t1;"), 40);
  EXPECT_EQ(QueryInt(s1, "SELECT val FROM t2 WHERE id = 1;"), 42);
  EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");

  // 3. Dual DB growth (both transactions allocate new pages) -> second committer conflicts cleanly.
  EXPECT_EQ(QueryInt(s2, "SELECT val FROM t2 WHERE id = 1;"), 42);
  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s2, "BEGIN CONCURRENT;");
  for (int i = 41; i <= 70; ++i) {
    Exec(s1, "INSERT INTO t1 VALUES (" + std::to_string(i) + ", '" + chunk + "');");
    Exec(s2, "INSERT INTO t3 VALUES (" + std::to_string(i) + ");");
  }
  // Force t3 to also allocate at least one new page.
  for (int i = 100; i <= 600; ++i) {
    Exec(s2, "INSERT INTO t3 VALUES (" + std::to_string(i) + ");");
  }
  Exec(s1, "COMMIT;");
  const Status dual_growth = ExecStatus(s2, "COMMIT;");
  ASSERT_FALSE(dual_growth.has_value());
  EXPECT_EQ(dual_growth.error().code(), ErrorCode::Busy);
  Exec(s2, "ROLLBACK;");
  EXPECT_EQ(QueryInt(s1, "SELECT count(*) FROM t1;"), 70);
  EXPECT_EQ(QueryInt(s1, "SELECT count(*) FROM t3;"), 0);
  EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");

  // 4. DB shrink via incremental_vacuum conflicts with concurrent writer.
  Exec(s1, "DELETE FROM t1 WHERE id > 2;");
  EXPECT_EQ(QueryInt(s2, "SELECT val FROM t2 WHERE id = 1;"), 42);
  Exec(s2, "BEGIN CONCURRENT;");
  Exec(s2, "UPDATE t2 SET val = 99 WHERE id = 1;");
  Exec(s1, "PRAGMA incremental_vacuum;");
  const Status shrink_conflict = ExecStatus(s2, "COMMIT;");
  ASSERT_FALSE(shrink_conflict.has_value());
  EXPECT_EQ(shrink_conflict.error().code(), ErrorCode::Busy);
  Exec(s2, "ROLLBACK;");
  EXPECT_EQ(QueryInt(s1, "SELECT val FROM t2 WHERE id = 1;"), 42);
  EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, NestedSavepointsAndConstraintRollbackInsideConcurrentTx) {
  const ConcurrentTempDb db{"savepoints"};
  auto s1_res = WriteSession::Open(db.path_str());
  auto s2_res = WriteSession::Open(db.path_str());
  ASSERT_TRUE(s1_res.has_value());
  ASSERT_TRUE(s2_res.has_value());
  WriteSession& s1 = *s1_res;
  WriteSession& s2 = *s2_res;

  Exec(s1, "PRAGMA journal_mode = WAL;");
  Exec(s1, "CREATE TABLE u1(id INTEGER PRIMARY KEY, v TEXT NOT NULL UNIQUE);");
  Exec(s1, "CREATE TABLE u2(id INTEGER PRIMARY KEY, v INTEGER NOT NULL);");
  Exec(s1, "INSERT INTO u1 VALUES (1, 'a');");
  Exec(s1, "INSERT INTO u2 VALUES (1, 1);");
  EXPECT_EQ(QueryInt(s2, "SELECT v FROM u2 WHERE id = 1;"), 1);

  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s2, "BEGIN CONCURRENT;");

  // Multi-row INSERT failing halfway on UNIQUE constraint triggers statement savepoint rollback.
  const Status dup = ExecStatus(s1, "INSERT INTO u1 VALUES (2, 'b'), (3, 'c'), (4, 'a');");
  ASSERT_FALSE(dup.has_value());
  EXPECT_EQ(dup.error().code(), ErrorCode::Constraint);
  EXPECT_EQ(QueryInt(s1, "SELECT count(*) FROM u1;"), 1);

  // Nested user savepoints with repeated ROLLBACK TO and newly allocated pages.
  Exec(s1, "INSERT INTO u1 VALUES (2, 'b');");
  Exec(s1, "SAVEPOINT sp1;");
  Exec(s1, "INSERT INTO u1 VALUES (3, 'c');");
  Exec(s1, "SAVEPOINT sp2;");
  Exec(s1, "UPDATE u1 SET v = 'c2' WHERE id = 3;");
  Exec(s1, "ROLLBACK TO sp2;");
  EXPECT_EQ(QueryText(s1, "SELECT v FROM u1 WHERE id = 3;"), "c");
  // Repeat ROLLBACK TO sp2 after another mutation.
  Exec(s1, "UPDATE u1 SET v = 'c3' WHERE id = 3;");
  Exec(s1, "ROLLBACK TO sp2;");
  EXPECT_EQ(QueryText(s1, "SELECT v FROM u1 WHERE id = 3;"), "c");
  Exec(s1, "RELEASE sp2;");
  Exec(s1, "ROLLBACK TO sp1;");
  EXPECT_EQ(QueryInt(s1, "SELECT count(*) FROM u1;"), 2);
  Exec(s1, "RELEASE sp1;");

  // Concurrent writer s2 modifies disjoint u2 and commits first; s1 commits cleanly afterwards.
  Exec(s2, "UPDATE u2 SET v = 77 WHERE id = 1;");
  Exec(s2, "COMMIT;");
  Exec(s1, "COMMIT;");

  EXPECT_EQ(QueryInt(s1, "SELECT count(*) FROM u1;"), 2);
  EXPECT_EQ(QueryText(s1, "SELECT v FROM u1 WHERE id = 2;"), "b");
  EXPECT_EQ(QueryInt(s1, "SELECT v FROM u2 WHERE id = 1;"), 77);
  EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, ReadOnlyConcurrentAndNonWalFallback) {
  const ConcurrentTempDb db{"readonly-and-nonwal"};
  auto s1_res = WriteSession::Open(db.path_str());
  auto s2_res = WriteSession::Open(db.path_str());
  ASSERT_TRUE(s1_res.has_value());
  ASSERT_TRUE(s2_res.has_value());
  WriteSession& s1 = *s1_res;
  WriteSession& s2 = *s2_res;

  // Non-WAL DELETE mode gracefully degrades BEGIN CONCURRENT to normal deferred behavior.
  Exec(s1, "CREATE TABLE t(id INTEGER PRIMARY KEY, v INTEGER);");
  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s1, "INSERT INTO t VALUES (1, 10);");
  Exec(s1, "COMMIT;");
  EXPECT_EQ(QueryInt(s1, "SELECT v FROM t WHERE id = 1;"), 10);

  // In WAL mode, a read-only BEGIN CONCURRENT commits cleanly even while another writer
  // holds an active BEGIN IMMEDIATE write lock!
  Exec(s1, "PRAGMA journal_mode = WAL;");
  EXPECT_EQ(QueryInt(s2, "SELECT v FROM t WHERE id = 1;"), 10);

  Exec(s1, "BEGIN IMMEDIATE;");
  Exec(s1, "UPDATE t SET v = 20 WHERE id = 1;");

  Exec(s2, "BEGIN CONCURRENT;");
  EXPECT_EQ(QueryInt(s2, "SELECT v FROM t WHERE id = 1;"), 10);
  Exec(s2, "COMMIT;");

  Exec(s1, "COMMIT;");
  EXPECT_EQ(QueryInt(s2, "SELECT v FROM t WHERE id = 1;"), 20);
}

TEST(WalBeginConcurrentTest, MultiThreadParallelDisjointShardWriters) {
  const ConcurrentTempDb db{"mt-shards"};
  constexpr int kThreads = 4;
  constexpr int kIterations = 40;

  {
    auto init = WriteSession::Open(db.path_str());
    ASSERT_TRUE(init.has_value());
    Exec(*init, "PRAGMA journal_mode = WAL;");
    Exec(*init, "PRAGMA synchronous = NORMAL;");
    for (int t = 0; t < kThreads; ++t) {
      const std::string tbl = "shard_" + std::to_string(t);
      Exec(*init, "CREATE TABLE " + tbl + "(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
      Exec(*init, "INSERT INTO " + tbl + " VALUES (1, 0);");
    }
  }

  std::atomic<int> ready_count{0};
  std::atomic<bool> go{false};
  std::atomic<int> conflicts{0};
  std::atomic<int> failures{0};
  std::mutex err_mu;
  std::string first_err;

  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      auto conn_res = WriteSession::Open(db.path_str());
      if (!conn_res.has_value()) {
        failures.fetch_add(1);
        return;
      }
      WriteSession& conn = *conn_res;
      conn.SetBusyTimeout(std::chrono::milliseconds{5000});
      const std::string tbl = "shard_" + std::to_string(t);
      // Warm catalog before starting parallel concurrent transactions.
      if (QueryInt(conn, "SELECT val FROM " + tbl + " WHERE id = 1;") != 0) {
        failures.fetch_add(1);
        return;
      }

      ready_count.fetch_add(1);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      for (int i = 0; i < kIterations; ++i) {
        Status beg = ExecStatus(conn, "BEGIN CONCURRENT;");
        if (!beg.has_value()) {
          failures.fetch_add(1);
          const std::scoped_lock lk{err_mu};
          if (first_err.empty()) {
            first_err = "BEGIN failed: " + std::string{beg.error().message()};
          }
          return;
        }
        Status upd = ExecStatus(conn, "UPDATE " + tbl + " SET val = val + 1 WHERE id = 1;");
        if (!upd.has_value()) {
          failures.fetch_add(1);
          const std::scoped_lock lk{err_mu};
          if (first_err.empty()) {
            first_err = "UPDATE failed: " + std::string{upd.error().message()};
          }
          [[maybe_unused]] const Status rb = ExecStatus(conn, "ROLLBACK;");
          return;
        }
        Status com = ExecStatus(conn, "COMMIT;");
        if (!com.has_value()) {
          if (com.error().code() == ErrorCode::Busy) {
            conflicts.fetch_add(1);
            [[maybe_unused]] const Status rb = ExecStatus(conn, "ROLLBACK;");
            --i;  // retry
            continue;
          }
          failures.fetch_add(1);
          const std::scoped_lock lk{err_mu};
          if (first_err.empty()) {
            first_err = "COMMIT failed: " + std::string{com.error().message()};
          }
          [[maybe_unused]] const Status rb = ExecStatus(conn, "ROLLBACK;");
          return;
        }
      }
    });
  }

  while (ready_count.load(std::memory_order_acquire) < kThreads) {
    std::this_thread::yield();
  }
  go.store(true, std::memory_order_release);

  for (std::thread& w : workers) {
    w.join();
  }

  EXPECT_EQ(failures.load(), 0) << first_err;
  // Disjoint shard tables should commit with zero page conflicts!
  EXPECT_EQ(conflicts.load(), 0);

  auto verify = WriteSession::Open(db.path_str());
  ASSERT_TRUE(verify.has_value());
  for (int t = 0; t < kThreads; ++t) {
    const std::string tbl = "shard_" + std::to_string(t);
    EXPECT_EQ(QueryInt(*verify, "SELECT val FROM " + tbl + " WHERE id = 1;"), kIterations);
  }
  EXPECT_EQ(QueryText(*verify, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, BusyTimeoutRetriesTransientWriteLockThenCommitsDisjoint) {
  const ConcurrentTempDb db{"busy-retry-disjoint"};
  auto s1_res = WriteSession::Open(db.path_str());
  auto s2_res = WriteSession::Open(db.path_str());
  ASSERT_TRUE(s1_res.has_value());
  ASSERT_TRUE(s2_res.has_value());
  WriteSession& s1 = *s1_res;
  WriteSession& s2 = *s2_res;

  Exec(s1, "PRAGMA journal_mode = WAL;");
  Exec(s1, "CREATE TABLE a(id INTEGER PRIMARY KEY, v INTEGER NOT NULL);");
  Exec(s1, "CREATE TABLE b(id INTEGER PRIMARY KEY, v INTEGER NOT NULL);");
  Exec(s1, "INSERT INTO a VALUES (1, 1);");
  Exec(s1, "INSERT INTO b VALUES (1, 1);");
  EXPECT_EQ(QueryInt(s2, "SELECT v FROM b WHERE id = 1;"), 1);

  // s2 starts BEGIN CONCURRENT on table b before s1 acquires BEGIN IMMEDIATE on table a.
  Exec(s2, "BEGIN CONCURRENT;");
  Exec(s2, "UPDATE b SET v = 22 WHERE id = 1;");

  Exec(s1, "BEGIN IMMEDIATE;");
  Exec(s1, "UPDATE a SET v = 11 WHERE id = 1;");

  s2.SetBusyTimeout(std::chrono::milliseconds{3000});
  std::atomic<bool> s2_done{false};
  Status s2_commit_status{};
  std::thread t2([&]() {
    s2_commit_status = ExecStatus(s2, "COMMIT;");
    s2_done.store(true, std::memory_order_release);
  });

  // Hold WAL_WRITE_LOCK briefly so s2 exercises WaitBusy retries, then commit s1.
  std::this_thread::sleep_for(std::chrono::milliseconds{40});
  EXPECT_FALSE(s2_done.load(std::memory_order_acquire));
  Exec(s1, "COMMIT;");
  t2.join();

  ASSERT_TRUE(s2_commit_status.has_value()) << s2_commit_status.error().message();
  EXPECT_EQ(QueryInt(s1, "SELECT v FROM a WHERE id = 1;"), 11);
  EXPECT_EQ(QueryInt(s1, "SELECT v FROM b WHERE id = 1;"), 22);
  EXPECT_EQ(QueryInt(s2, "SELECT v FROM a WHERE id = 1;"), 11);
  EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, DirtyPagesExceedCacheSizeDoNotSpillPrematurely) {
  const ConcurrentTempDb db{"cache-pressure"};
  auto s1_res = WriteSession::Open(db.path_str());
  auto s2_res = WriteSession::Open(db.path_str());
  ASSERT_TRUE(s1_res.has_value());
  ASSERT_TRUE(s2_res.has_value());
  WriteSession& s1 = *s1_res;
  WriteSession& s2 = *s2_res;

  Exec(s1, "PRAGMA journal_mode = WAL;");
  Exec(s1, "CREATE TABLE bulk(id INTEGER PRIMARY KEY, body TEXT NOT NULL);");
  Exec(s1, "CREATE TABLE other(id INTEGER PRIMARY KEY, v INTEGER NOT NULL);");
  Exec(s1, "INSERT INTO other VALUES (1, 1);");
  Exec(s1, "BEGIN;");
  const std::string pad(900, 'p');
  for (int i = 1; i <= 80; ++i) {
    Exec(s1, "INSERT INTO bulk VALUES (" + std::to_string(i) + ", '" + pad + "');");
  }
  Exec(s1, "COMMIT;");

  // Constrain s1 cache to 4 pages while modifying ~20 pages inside BEGIN CONCURRENT.
  Exec(s1, "PRAGMA cache_size = 4;");
  EXPECT_EQ(QueryInt(s1, "SELECT count(*) FROM bulk;"), 80);
  EXPECT_EQ(QueryInt(s2, "SELECT v FROM other WHERE id = 1;"), 1);

  // Rollback after exceeding cache_size must leave zero changes and allow s2 to commit cleanly.
  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s2, "BEGIN CONCURRENT;");
  const std::string pad_q(900, 'q');
  for (int i = 1; i <= 80; ++i) {
    Exec(s1, "UPDATE bulk SET body = '" + pad_q + "' WHERE id = " + std::to_string(i) + ";");
  }
  Exec(s2, "UPDATE other SET v = 99 WHERE id = 1;");
  Exec(s2, "COMMIT;");
  Exec(s1, "ROLLBACK;");
  EXPECT_EQ(QueryText(s1, "SELECT substr(body, 1, 1) FROM bulk WHERE id = 1;"), "p");
  EXPECT_EQ(QueryInt(s1, "SELECT v FROM other WHERE id = 1;"), 99);

  // Now commit after modifying > cache_size pages concurrently with s2 on disjoint table.
  Exec(s1, "BEGIN CONCURRENT;");
  Exec(s2, "BEGIN CONCURRENT;");
  for (int i = 1; i <= 80; ++i) {
    Exec(s1, "UPDATE bulk SET body = '" + pad_q + "' WHERE id = " + std::to_string(i) + ";");
  }
  Exec(s2, "UPDATE other SET v = 123 WHERE id = 1;");
  Exec(s2, "COMMIT;");
  Exec(s1, "COMMIT;");

  EXPECT_EQ(QueryText(s2, "SELECT substr(body, 1, 1) FROM bulk WHERE id = 80;"), "q");
  EXPECT_EQ(QueryInt(s1, "SELECT v FROM other WHERE id = 1;"), 123);
  EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, MultiThreadMixedDisjointAndHotCounterLinearizability) {
  const ConcurrentTempDb db{"mt-mixed-hot"};
  constexpr int kThreads = 6;
  constexpr int kIterations = 25;

  {
    auto init = WriteSession::Open(db.path_str());
    ASSERT_TRUE(init.has_value());
    Exec(*init, "PRAGMA journal_mode = WAL;");
    Exec(*init, "PRAGMA synchronous = NORMAL;");
    Exec(*init, "CREATE TABLE hot(id INTEGER PRIMARY KEY, total INTEGER NOT NULL);");
    Exec(*init, "INSERT INTO hot VALUES (1, 0);");
    for (int t = 0; t < kThreads; ++t) {
      Exec(*init, "CREATE TABLE s_" + std::to_string(t) +
                      "(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
      Exec(*init, "INSERT INTO s_" + std::to_string(t) + " VALUES (1, 0);");
    }
  }

  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  std::atomic<int> retries{0};
  std::atomic<int> failures{0};
  std::mutex err_mu;
  std::string first_err;

  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      auto conn_res = WriteSession::Open(db.path_str());
      if (!conn_res.has_value()) {
        failures.fetch_add(1);
        return;
      }
      WriteSession& conn = *conn_res;
      conn.SetBusyTimeout(std::chrono::milliseconds{5000});
      const std::string shard = "s_" + std::to_string(t);
      (void)QueryInt(conn, "SELECT total FROM hot WHERE id = 1;");

      ready.fetch_add(1);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      for (int i = 0; i < kIterations; ++i) {
        while (true) {
          Status st = ExecStatus(conn, "BEGIN CONCURRENT;");
          if (!st.has_value()) {
            failures.fetch_add(1);
            const std::scoped_lock lk{err_mu};
            if (first_err.empty()) {
              first_err = "BEGIN failed: " + std::string{st.error().message()};
            }
            return;
          }
          // Every 5th iteration touches the shared hot counter (provoking real BUSY_SNAPSHOT
          // conflicts & retries); other iterations touch only the private shard.
          const bool touch_hot = (i % 5) == 0;
          st = ExecStatus(conn, "UPDATE " + shard + " SET val = val + 1 WHERE id = 1;");
          if (st.has_value() && touch_hot) {
            st = ExecStatus(conn, "UPDATE hot SET total = total + 1 WHERE id = 1;");
          }
          if (st.has_value()) {
            st = ExecStatus(conn, "COMMIT;");
          }
          if (st.has_value()) {
            break;
          }
          [[maybe_unused]] const Status rb = ExecStatus(conn, "ROLLBACK;");
          if (st.error().code() == ErrorCode::Busy) {
            retries.fetch_add(1);
            continue;
          }
          failures.fetch_add(1);
          const std::scoped_lock lk{err_mu};
          if (first_err.empty()) {
            first_err = "Tx failed: " + std::string{st.error().message()};
          }
          return;
        }
      }
    });
  }

  while (ready.load(std::memory_order_acquire) < kThreads) {
    std::this_thread::yield();
  }
  go.store(true, std::memory_order_release);
  for (std::thread& w : workers) {
    w.join();
  }

  EXPECT_EQ(failures.load(), 0) << first_err;
  auto verify = WriteSession::Open(db.path_str());
  ASSERT_TRUE(verify.has_value());
  for (int t = 0; t < kThreads; ++t) {
    EXPECT_EQ(QueryInt(*verify, "SELECT val FROM s_" + std::to_string(t) + " WHERE id = 1;"),
              kIterations);
  }
  EXPECT_EQ(QueryInt(*verify, "SELECT total FROM hot WHERE id = 1;"), kThreads * (kIterations / 5));
  EXPECT_EQ(QueryText(*verify, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, AdversarialRegressionsSavepointShrinkPage1PrepareScopeAndCursor) {
  // 1. Dirty page + SAVEPOINT + cursor-scan UPDATE (WritePage(PageNumber) path) + ROLLBACK TO.
  {
    const ConcurrentTempDb db{"adv-savepoint-writepage"};
    auto s_res = WriteSession::Open(db.path_str());
    ASSERT_TRUE(s_res.has_value());
    WriteSession& s = *s_res;
    Exec(s, "PRAGMA journal_mode = WAL;");
    Exec(s, "CREATE TABLE t(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
    Exec(s, "INSERT INTO t VALUES (1, 10), (2, 20), (3, 30);");

    Exec(s, "BEGIN CONCURRENT;");
    // Dirty the leaf page first so state_ == WriterCacheModified.
    Exec(s, "UPDATE t SET val = 11 WHERE id = 1;");
    Exec(s, "SAVEPOINT sp1;");
    // Cursor-scan multi-row UPDATE exercises WritePage(PageNumber) on already-dirty page.
    Exec(s, "UPDATE t SET val = val + 100 WHERE val >= 10;");
    EXPECT_EQ(QueryInt(s, "SELECT sum(val) FROM t;"), 361);
    Exec(s, "ROLLBACK TO sp1;");
    EXPECT_EQ(QueryInt(s, "SELECT sum(val) FROM t;"), 61);
    EXPECT_EQ(QueryInt(s, "SELECT val FROM t WHERE id = 1;"), 11);
    EXPECT_EQ(QueryInt(s, "SELECT val FROM t WHERE id = 2;"), 20);
    Exec(s, "RELEASE sp1;");
    Exec(s, "COMMIT;");
    EXPECT_EQ(QueryInt(s, "SELECT sum(val) FROM t;"), 61);
    EXPECT_EQ(QueryText(s, "PRAGMA integrity_check;"), "ok");
  }

  // 2. Concurrent shrink (incremental_vacuum) committing behind a disjoint non-Page1 UPDATE
  //    must publish shrunk commit_page_count matching Page 1 header_page_count.
  {
    const ConcurrentTempDb db{"adv-shrink-behind-update"};
    auto s1_res = WriteSession::Open(db.path_str());
    auto s2_res = WriteSession::Open(db.path_str());
    ASSERT_TRUE(s1_res.has_value());
    ASSERT_TRUE(s2_res.has_value());
    WriteSession& s1 = *s1_res;
    WriteSession& s2 = *s2_res;

    Exec(s1, "PRAGMA auto_vacuum = INCREMENTAL;");
    Exec(s1, "PRAGMA journal_mode = WAL;");
    Exec(s1, "CREATE TABLE t1(id INTEGER PRIMARY KEY, v INTEGER NOT NULL);");
    Exec(s1, "CREATE TABLE t2(id INTEGER PRIMARY KEY, body TEXT NOT NULL);");
    Exec(s1, "INSERT INTO t1 VALUES (1, 1);");
    const std::string big(900, 'z');
    Exec(s1, "BEGIN;");
    for (int i = 1; i <= 40; ++i) {
      Exec(s1, "INSERT INTO t2 VALUES (" + std::to_string(i) + ", '" + big + "');");
    }
    Exec(s1, "COMMIT;");
    Exec(s1, "DELETE FROM t2 WHERE id > 1;");
    const std::int64_t pages_before = QueryInt(s1, "PRAGMA page_count;");
    ASSERT_GT(QueryInt(s1, "PRAGMA freelist_count;"), 0);
    EXPECT_EQ(QueryInt(s2, "SELECT v FROM t1 WHERE id = 1;"), 1);

    // s1 updates t1 (disjoint non-Page1 write), s2 runs incremental_vacuum (shrinks DB).
    Exec(s1, "BEGIN CONCURRENT;");
    Exec(s2, "BEGIN CONCURRENT;");
    Exec(s1, "UPDATE t1 SET v = 77 WHERE id = 1;");
    Exec(s2, "PRAGMA incremental_vacuum;");
    Exec(s1, "COMMIT;");
    Exec(s2, "COMMIT;");

    const std::int64_t pages_after = QueryInt(s1, "PRAGMA page_count;");
    EXPECT_LT(pages_after, pages_before);
    EXPECT_EQ(QueryInt(s1, "PRAGMA freelist_count;"), 0);
    EXPECT_EQ(QueryInt(s1, "SELECT v FROM t1 WHERE id = 1;"), 77);
    EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");
  }

  // 3. Concurrent Page 1 write (user_version + freelist update) committing behind disjoint UPDATE
  //    must run UpdateChangeCounter() and refresh cached DatabaseHeader.
  {
    const ConcurrentTempDb db{"adv-page1-behind-update"};
    auto s1_res = WriteSession::Open(db.path_str());
    auto s2_res = WriteSession::Open(db.path_str());
    ASSERT_TRUE(s1_res.has_value());
    ASSERT_TRUE(s2_res.has_value());
    WriteSession& s1 = *s1_res;
    WriteSession& s2 = *s2_res;

    Exec(s1, "PRAGMA journal_mode = WAL;");
    Exec(s1, "CREATE TABLE a(id INTEGER PRIMARY KEY, v INTEGER);");
    Exec(s1, "CREATE TABLE b(id INTEGER PRIMARY KEY, body TEXT);");
    Exec(s1, "INSERT INTO a VALUES (1, 1);");
    const std::string big(900, 'm');
    Exec(s1, "BEGIN;");
    for (int i = 1; i <= 30; ++i) {
      Exec(s1, "INSERT INTO b VALUES (" + std::to_string(i) + ", '" + big + "');");
    }
    Exec(s1, "COMMIT;");
    EXPECT_EQ(QueryInt(s2, "SELECT v FROM a WHERE id = 1;"), 1);

    Exec(s1, "BEGIN CONCURRENT;");
    Exec(s2, "BEGIN CONCURRENT;");
    Exec(s1, "UPDATE a SET v = 99 WHERE id = 1;");
    Exec(s2, "DELETE FROM b WHERE id > 1;");
    Exec(s2, "PRAGMA user_version = 42;");
    Exec(s1, "COMMIT;");
    Exec(s2, "COMMIT;");

    // s2's cached header MUST reflect the new user_version and freelist_count immediately.
    EXPECT_EQ(QueryInt(s2, "PRAGMA user_version;"), 42);
    EXPECT_GT(QueryInt(s2, "PRAGMA freelist_count;"), 0);
    EXPECT_EQ(QueryInt(s1, "PRAGMA user_version;"), 42);
    EXPECT_EQ(QueryInt(s2, "SELECT v FROM a WHERE id = 1;"), 99);
    EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");
  }

  // 4. Failed PrepareReadScope inside BEGIN CONCURRENT must NOT disarm concurrent read tracking
  //    or allow write skew!
  {
    const ConcurrentTempDb db{"adv-prepare-scope-write-skew"};
    auto s1_res = WriteSession::Open(db.path_str());
    auto s2_res = WriteSession::Open(db.path_str());
    ASSERT_TRUE(s1_res.has_value());
    ASSERT_TRUE(s2_res.has_value());
    WriteSession& s1 = *s1_res;
    WriteSession& s2 = *s2_res;

    Exec(s1, "PRAGMA journal_mode = WAL;");
    Exec(s1, "CREATE TABLE a(id INTEGER PRIMARY KEY, on_call INTEGER);");
    Exec(s1, "CREATE TABLE b(id INTEGER PRIMARY KEY, on_call INTEGER);");
    Exec(s1, "INSERT INTO a VALUES (1, 1);");
    Exec(s1, "INSERT INTO b VALUES (1, 1);");
    EXPECT_EQ(QueryInt(s2, "SELECT on_call FROM a WHERE id = 1;"), 1);

    Exec(s1, "BEGIN CONCURRENT;");
    Exec(s2, "BEGIN CONCURRENT;");

    // Trigger PrepareReadScope (failed compile against missing table) BEFORE any statement
    // executes.
    const auto bad_prep = s2.Prepare(Utf8View{"SELECT * FROM no_such_table;"});
    EXPECT_FALSE(bad_prep.has_value());

    // Now run classic write skew: s2 reads a and writes b; s1 reads b and writes a.
    EXPECT_EQ(QueryInt(s1, "SELECT on_call FROM b WHERE id = 1;"), 1);
    EXPECT_EQ(QueryInt(s2, "SELECT on_call FROM a WHERE id = 1;"), 1);
    Exec(s1, "UPDATE a SET on_call = 0 WHERE id = 1;");
    Exec(s2, "UPDATE b SET on_call = 0 WHERE id = 1;");

    Exec(s1, "COMMIT;");
    const Status c2 = ExecStatus(s2, "COMMIT;");
    ASSERT_FALSE(c2.has_value());
    EXPECT_EQ(c2.error().code(), ErrorCode::Busy);
    Exec(s2, "ROLLBACK;");
    EXPECT_EQ(QueryInt(s1, "SELECT (SELECT on_call FROM a) + (SELECT on_call FROM b);"), 1);
  }

  // 5. Surviving open SELECT cursor across BEGIN CONCURRENT COMMIT when another writer touched
  //    Page 1 must preserve a valid DatabaseHeader so subsequent writes do not fail with Corrupt.
  {
    const ConcurrentTempDb db{"adv-surviving-cursor-page1"};
    auto s1_res = WriteSession::Open(db.path_str());
    auto s2_res = WriteSession::Open(db.path_str());
    ASSERT_TRUE(s1_res.has_value());
    ASSERT_TRUE(s2_res.has_value());
    WriteSession& s1 = *s1_res;
    WriteSession& s2 = *s2_res;

    Exec(s1, "PRAGMA journal_mode = WAL;");
    Exec(s1, "CREATE TABLE t1(id INTEGER PRIMARY KEY, body TEXT);");
    Exec(s1, "CREATE TABLE t2(id INTEGER PRIMARY KEY, v INTEGER);");
    Exec(s1, "INSERT INTO t1 VALUES (1, 'init');");
    Exec(s1, "INSERT INTO t2 VALUES (1, 1), (2, 2);");
    EXPECT_EQ(QueryInt(s2, "SELECT v FROM t2 WHERE id = 1;"), 1);

    Exec(s1, "BEGIN CONCURRENT;");
    Exec(s2, "BEGIN CONCURRENT;");

    // Leave a SELECT cursor open on s2 across COMMIT!
    auto q_res = s2.Prepare(Utf8View{"SELECT id, v FROM t2 ORDER BY id;"});
    ASSERT_TRUE(q_res.has_value() && q_res->statement.has_value());
    WriteStatement open_read = std::move(*q_res->statement);
    auto first_row = open_read.Step();
    ASSERT_TRUE(first_row.has_value() && *first_row == WriteStep::Row);

    // s1 grows t1 (allocating new pages -> updates Page 1 header_page_count).
    const std::string big(900, 'c');
    for (int i = 2; i <= 35; ++i) {
      Exec(s1, "INSERT INTO t1 VALUES (" + std::to_string(i) + ", '" + big + "');");
    }
    Exec(s2, "UPDATE t2 SET v = 50 WHERE id = 2;");

    Exec(s1, "COMMIT;");
    Exec(s2, "COMMIT;");

    // Before finalizing open_read (Pager stayed in Reader), run another write on s2!
    Exec(s2, "UPDATE t2 SET v = 60 WHERE id = 2;");
    [[maybe_unused]] const Status fin = open_read.Finalize();
    EXPECT_EQ(QueryInt(s2, "SELECT v FROM t2 WHERE id = 2;"), 60);
    EXPECT_EQ(QueryInt(s2, "SELECT count(*) FROM t1;"), 35);
    EXPECT_EQ(QueryText(s1, "PRAGMA integrity_check;"), "ok");
  }
}

}  // namespace
}  // namespace modern_sqlite
