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

struct GroupCommitVfsControl {
  std::atomic<std::size_t> wal_syncs{0U};
  std::atomic<std::size_t> wal_full_syncs{0U};
  std::atomic<std::size_t> sync_entered{0U};
  std::atomic<std::size_t> sync_delay_ms{0U};
  std::atomic<std::size_t> fail_next_wal_syncs{0U};
};

class GroupCommitTestFile final : public File {
 public:
  GroupCommitTestFile(std::unique_ptr<File> inner, GroupCommitVfsControl* ctrl,
                      bool is_wal) noexcept
      : inner_(std::move(inner)), ctrl_(ctrl), is_wal_(is_wal) {}

 protected:
  [[nodiscard]] Result<ByteCount> DoReadAt(MutableByteView destination,
                                           FileOffset offset) override {
    auto res = inner_->ReadAt(destination, offset);
    if (!res.has_value()) {
      return std::unexpected(std::move(res.error()));
    }
    return res->bytes_read();
  }
  [[nodiscard]] Status DoWriteAt(ByteView source, FileOffset offset) override {
    return inner_->WriteAt(source, offset);
  }
  [[nodiscard]] Status DoTruncate(FileSize size) override { return inner_->Truncate(size); }
  [[nodiscard]] Status DoSync(SyncOptions options) override {
    if (is_wal_ && ctrl_ != nullptr) {
      ctrl_->sync_entered.fetch_add(1U, std::memory_order_release);
      const std::size_t delay = ctrl_->sync_delay_ms.load(std::memory_order_acquire);
      if (delay > 0U) {
        std::this_thread::sleep_for(std::chrono::milliseconds{delay});
      }
      ctrl_->wal_syncs.fetch_add(1U, std::memory_order_relaxed);
      if (options.mode == SyncMode::Full) {
        ctrl_->wal_full_syncs.fetch_add(1U, std::memory_order_relaxed);
      }
      std::size_t to_fail = ctrl_->fail_next_wal_syncs.load(std::memory_order_acquire);
      while (to_fail > 0U && !ctrl_->fail_next_wal_syncs.compare_exchange_weak(
                                 to_fail, to_fail - 1U, std::memory_order_acq_rel)) {
      }
      if (to_fail > 0U) {
        return std::unexpected(Error::Create(ErrorCode::Io, "injected WAL sync failure"));
      }
    }
    return inner_->Sync(options);
  }
  [[nodiscard]] Result<FileSize> DoSize() override { return inner_->Size(); }
  [[nodiscard]] Status DoLock(DatabaseLock lock) override { return inner_->Lock(lock); }
  [[nodiscard]] Status DoUnlock(DatabaseLock lock) override { return inner_->Unlock(lock); }
  [[nodiscard]] Result<bool> DoHasReservedLock() override { return inner_->HasReservedLock(); }
  [[nodiscard]] std::optional<DatabaseLock> DoCurrentLock() const noexcept override {
    return inner_->current_lock();
  }
  [[nodiscard]] FileProperties DoProperties() const noexcept override {
    auto props = inner_->Properties();
    return props.has_value() ? *props : FileProperties{};
  }
  [[nodiscard]] Result<std::optional<MutableByteView>> DoMapSharedMemory(
      SharedMemoryRegionIndex region, ByteCount region_size, SharedMemoryMapMode mode) override {
    return inner_->MapSharedMemory(region, region_size, mode);
  }
  [[nodiscard]] Status DoLockSharedMemory(SharedMemoryLockRange range,
                                          SharedMemoryLockOperation operation,
                                          SharedMemoryLockMode mode) override {
    return inner_->LockSharedMemory(range, operation, mode);
  }
  void DoSharedMemoryBarrier() noexcept override { inner_->SharedMemoryBarrier(); }
  [[nodiscard]] Status DoUnmapSharedMemory(SharedMemoryUnmapMode mode) override {
    return inner_->UnmapSharedMemory(mode);
  }

 private:
  std::unique_ptr<File> inner_;
  GroupCommitVfsControl* ctrl_ = nullptr;
  bool is_wal_ = false;
};

class GroupCommitTestVfs final : public Vfs {
 public:
  explicit GroupCommitTestVfs(GroupCommitVfsControl* ctrl) noexcept : ctrl_(ctrl) {}

 protected:
  [[nodiscard]] Result<OpenedFile> DoOpen(std::optional<std::string_view> path,
                                          FileOpenOptions options) override {
    auto opened = inner_.Open(path, options);
    if (!opened.has_value()) {
      return opened;
    }
    opened->file = std::make_unique<GroupCommitTestFile>(std::move(opened->file), ctrl_,
                                                         options.kind == FileKind::WriteAheadLog);
    return opened;
  }
  [[nodiscard]] Status DoDelete(std::string_view path, DirectorySync directory_sync) override {
    return inner_.Delete(path, directory_sync);
  }
  [[nodiscard]] Result<bool> DoAccess(std::string_view path, FileAccessQuery query) override {
    return inner_.Access(path, query);
  }
  [[nodiscard]] Result<std::string> DoFullPath(std::string_view path) override {
    return inner_.FullPath(path);
  }
  [[nodiscard]] Result<ByteCount> DoRandomBytes(MutableByteView output) override {
    auto res = inner_.RandomBytes(output);
    if (!res.has_value()) {
      return std::unexpected(std::move(res.error()));
    }
    return ByteCount{output.size()};
  }
  [[nodiscard]] Result<std::chrono::microseconds> DoSleepFor(
      std::chrono::microseconds duration) override {
    return inner_.SleepFor(duration);
  }
  [[nodiscard]] Result<WallClockTime> DoCurrentTime() override { return inner_.CurrentTime(); }
  [[nodiscard]] ByteCount DoMaximumPathLength() const noexcept override {
    return inner_.MaximumPathLength();
  }

 private:
  NativeVfs inner_;
  GroupCommitVfsControl* ctrl_ = nullptr;
};

TEST(WalBeginConcurrentTest, GroupCommitBatchesSyncCallsAcrossConcurrentDisjointWriters) {
  const ConcurrentTempDb db{"group-commit-batch"};
  constexpr int kThreads = 8;
  constexpr int kTxPerThread = 10;
  GroupCommitVfsControl ctrl;

  auto setup_res = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
  ASSERT_TRUE(setup_res.has_value());
  WriteSession& setup = *setup_res;
  Exec(setup, "PRAGMA journal_mode = WAL;");
  Exec(setup, "PRAGMA synchronous = FULL;");
  Exec(setup, "PRAGMA wal_autocheckpoint = 100000;");
  for (int t = 0; t < kThreads; ++t) {
    const std::string tbl = "gc_" + std::to_string(t);
    Exec(setup, "CREATE TABLE " + tbl + "(id INTEGER PRIMARY KEY, cnt INTEGER NOT NULL);");
    Exec(setup, "INSERT INTO " + tbl + " VALUES (1, 0);");
  }

  std::vector<std::unique_ptr<WriteSession>> sessions;
  sessions.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    auto conn = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
    ASSERT_TRUE(conn.has_value());
    conn->SetBusyTimeout(std::chrono::milliseconds{10000});
    Exec(*conn, "PRAGMA synchronous = FULL;");
    Exec(*conn, "PRAGMA wal_autocheckpoint = 100000;");
    // Warm up WAL snapshot & BOTH own table and peer table in cache so post-commit check
    // genuinely verifies sibling clean-cache eviction!
    const int peer = (t + 1) % kThreads;
    EXPECT_EQ(QueryInt(*conn, "SELECT cnt FROM gc_" + std::to_string(t) + " WHERE id = 1;"), 0);
    EXPECT_EQ(QueryInt(*conn, "SELECT cnt FROM gc_" + std::to_string(peer) + " WHERE id = 1;"), 0);
    sessions.push_back(std::make_unique<WriteSession>(std::move(*conn)));
  }

  // Enable a 5ms simulated fsync latency so concurrent committers deterministically batch even on
  // slow / TSan CI runners.
  ctrl.wal_syncs.store(0U, std::memory_order_release);
  ctrl.sync_delay_ms.store(5U, std::memory_order_release);

  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  std::atomic<int> committed{0};
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      WriteSession& conn = *sessions[static_cast<std::size_t>(t)];
      const std::string upd = "UPDATE gc_" + std::to_string(t) + " SET cnt = cnt + 1 WHERE id = 1;";
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int i = 0; i < kTxPerThread; ++i) {
        if (!ExecStatus(conn, "BEGIN CONCURRENT;").has_value() ||
            !ExecStatus(conn, upd).has_value() || !ExecStatus(conn, "COMMIT;").has_value()) {
          [[maybe_unused]] const Status rb = ExecStatus(conn, "ROLLBACK;");
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        committed.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  while (ready.load(std::memory_order_acquire) < kThreads) {
    std::this_thread::yield();
  }
  go.store(true, std::memory_order_release);
  for (auto& w : workers) {
    w.join();
  }
  ctrl.sync_delay_ms.store(0U, std::memory_order_release);

  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(committed.load(), kThreads * kTxPerThread);
  // 80 full-durability commits across 8 concurrent writers must amortize into strictly < 40 syncs.
  const std::size_t syncs = ctrl.wal_syncs.load(std::memory_order_acquire);
  EXPECT_GT(syncs, 0U);
  EXPECT_LT(syncs, static_cast<std::size_t>((kThreads * kTxPerThread) / 2));

  // Verify every connection sees all other connections' committed updates (no stale cache!).
  for (int t = 0; t < kThreads; ++t) {
    EXPECT_EQ(QueryInt(setup, "SELECT cnt FROM gc_" + std::to_string(t) + " WHERE id = 1;"),
              kTxPerThread);
    const int peer = (t + 1) % kThreads;
    EXPECT_EQ(QueryInt(*sessions[static_cast<std::size_t>(t)],
                       "SELECT cnt FROM gc_" + std::to_string(peer) + " WHERE id = 1;"),
              kTxPerThread);
  }
  EXPECT_EQ(QueryText(setup, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest,
     GroupCommitEnforcesIntraBatchConflictsAndPreservesNonConflictingPeers) {
  const ConcurrentTempDb db{"group-commit-conflicts"};
  constexpr int kHotThreads = 3;
  constexpr int kDisjointThreads = 3;
  constexpr int kIterations = 6;
  GroupCommitVfsControl ctrl;

  auto setup_res = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
  ASSERT_TRUE(setup_res.has_value());
  WriteSession& setup = *setup_res;
  Exec(setup, "PRAGMA journal_mode = WAL;");
  Exec(setup, "PRAGMA synchronous = FULL;");
  Exec(setup, "PRAGMA wal_autocheckpoint = 100000;");
  Exec(setup, "CREATE TABLE hot(id INTEGER PRIMARY KEY, total INTEGER NOT NULL);");
  Exec(setup, "INSERT INTO hot VALUES (1, 0);");
  for (int d = 0; d < kDisjointThreads; ++d) {
    Exec(setup,
         "CREATE TABLE d_" + std::to_string(d) + "(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
    Exec(setup, "INSERT INTO d_" + std::to_string(d) + " VALUES (1, 0);");
  }

  std::vector<std::unique_ptr<WriteSession>> sessions;
  for (int i = 0; i < kHotThreads + kDisjointThreads; ++i) {
    auto conn = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
    ASSERT_TRUE(conn.has_value());
    conn->SetBusyTimeout(std::chrono::milliseconds{10000});
    Exec(*conn, "PRAGMA synchronous = FULL;");
    Exec(*conn, "PRAGMA wal_autocheckpoint = 100000;");
    EXPECT_EQ(QueryInt(*conn, "SELECT total FROM hot WHERE id = 1;"), 0);
    sessions.push_back(std::make_unique<WriteSession>(std::move(*conn)));
  }

  ctrl.sync_delay_ms.store(2U, std::memory_order_release);
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  std::atomic<int> busy_retries{0};
  std::atomic<int> unexpected_errors{0};
  std::vector<std::thread> workers;

  for (int i = 0; i < kHotThreads + kDisjointThreads; ++i) {
    workers.emplace_back([&, i]() {
      WriteSession& conn = *sessions[static_cast<std::size_t>(i)];
      const bool is_hot = i < kHotThreads;
      const std::string sql = is_hot ? "UPDATE hot SET total = total + 1 WHERE id = 1;"
                                     : "UPDATE d_" + std::to_string(i - kHotThreads) +
                                           " SET val = val + 1 WHERE id = 1;";
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int iter = 0; iter < kIterations; ++iter) {
        while (true) {
          Status st = ExecStatus(conn, "BEGIN CONCURRENT;");
          if (st.has_value()) {
            st = ExecStatus(conn, sql);
          }
          if (st.has_value()) {
            st = ExecStatus(conn, "COMMIT;");
          }
          if (st.has_value()) {
            break;
          }
          [[maybe_unused]] const Status rb = ExecStatus(conn, "ROLLBACK;");
          if (st.error().code() == ErrorCode::Busy) {
            busy_retries.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          unexpected_errors.fetch_add(1, std::memory_order_relaxed);
          return;
        }
      }
    });
  }
  while (ready.load(std::memory_order_acquire) < kHotThreads + kDisjointThreads) {
    std::this_thread::yield();
  }
  go.store(true, std::memory_order_release);
  for (auto& w : workers) {
    w.join();
  }
  ctrl.sync_delay_ms.store(0U, std::memory_order_release);

  EXPECT_EQ(unexpected_errors.load(), 0);
  EXPECT_EQ(QueryInt(setup, "SELECT total FROM hot WHERE id = 1;"), kHotThreads * kIterations);
  for (int d = 0; d < kDisjointThreads; ++d) {
    EXPECT_EQ(QueryInt(setup, "SELECT val FROM d_" + std::to_string(d) + " WHERE id = 1;"),
              kIterations);
  }

  // Also verify intra-batch write-skew isolation: T1 reads A writes B, T2 reads B writes A while
  // queued behind a 15ms wave so T1 and T2 land in the exact same group-commit batch!
  Exec(setup, "CREATE TABLE ws_a(id INTEGER PRIMARY KEY, on_call INTEGER NOT NULL);");
  Exec(setup, "CREATE TABLE ws_b(id INTEGER PRIMARY KEY, on_call INTEGER NOT NULL);");
  Exec(setup, "INSERT INTO ws_a VALUES (1, 1);");
  Exec(setup, "INSERT INTO ws_b VALUES (1, 1);");
  Exec(setup, "CREATE TABLE ws_hold(id INTEGER PRIMARY KEY, v INTEGER NOT NULL);");
  Exec(setup, "INSERT INTO ws_hold VALUES (1, 0);");

  auto c_hold = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
  auto c_t1 = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
  auto c_t2 = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
  ASSERT_TRUE(c_hold.has_value() && c_t1.has_value() && c_t2.has_value());
  for (WriteSession* s : {&*c_hold, &*c_t1, &*c_t2}) {
    s->SetBusyTimeout(std::chrono::milliseconds{10000});
    Exec(*s, "PRAGMA synchronous = FULL;");
    Exec(*s, "PRAGMA wal_autocheckpoint = 100000;");
    EXPECT_EQ(QueryInt(*s, "SELECT on_call FROM ws_a WHERE id = 1;"), 1);
  }
  Exec(*c_hold, "BEGIN CONCURRENT;");
  Exec(*c_hold, "UPDATE ws_hold SET v = 1 WHERE id = 1;");
  Exec(*c_t1, "BEGIN CONCURRENT;");
  Exec(*c_t2, "BEGIN CONCURRENT;");
  EXPECT_EQ(QueryInt(*c_t1, "SELECT on_call FROM ws_b WHERE id = 1;"), 1);
  EXPECT_EQ(QueryInt(*c_t2, "SELECT on_call FROM ws_a WHERE id = 1;"), 1);
  Exec(*c_t1, "UPDATE ws_a SET on_call = 0 WHERE id = 1;");
  Exec(*c_t2, "UPDATE ws_b SET on_call = 0 WHERE id = 1;");

  ctrl.sync_delay_ms.store(15U, std::memory_order_release);
  Status r_hold{};
  Status r_t1{};
  Status r_t2{};
  std::thread th_hold([&]() { r_hold = ExecStatus(*c_hold, "COMMIT;"); });
  std::this_thread::sleep_for(std::chrono::milliseconds{3});
  std::thread th_t1([&]() { r_t1 = ExecStatus(*c_t1, "COMMIT;"); });
  std::thread th_t2([&]() { r_t2 = ExecStatus(*c_t2, "COMMIT;"); });
  th_hold.join();
  th_t1.join();
  th_t2.join();
  ctrl.sync_delay_ms.store(0U, std::memory_order_release);

  EXPECT_TRUE(r_hold.has_value());
  EXPECT_TRUE(r_t1.has_value() != r_t2.has_value());
  if (!r_t1.has_value()) {
    EXPECT_EQ(r_t1.error().code(), ErrorCode::Busy);
    Exec(*c_t1, "ROLLBACK;");
  }
  if (!r_t2.has_value()) {
    EXPECT_EQ(r_t2.error().code(), ErrorCode::Busy);
    Exec(*c_t2, "ROLLBACK;");
  }
  EXPECT_EQ(QueryInt(setup, "SELECT (SELECT on_call FROM ws_a) + (SELECT on_call FROM ws_b);"), 1);
  EXPECT_EQ(QueryText(setup, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest, GroupCommitPropagatesSyncFailureAndMergesMixedSyncModes) {
  const ConcurrentTempDb db{"group-commit-fault-and-sync"};
  constexpr int kThreads = 4;
  GroupCommitVfsControl ctrl;

  auto setup_res = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
  ASSERT_TRUE(setup_res.has_value());
  WriteSession& setup = *setup_res;
  Exec(setup, "PRAGMA journal_mode = WAL;");
  Exec(setup, "PRAGMA synchronous = FULL;");
  Exec(setup, "PRAGMA wal_autocheckpoint = 100000;");
  for (int t = 0; t < kThreads; ++t) {
    Exec(setup,
         "CREATE TABLE m_" + std::to_string(t) + "(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
    Exec(setup, "INSERT INTO m_" + std::to_string(t) + " VALUES (1, 0);");
  }

  std::vector<std::unique_ptr<WriteSession>> sessions;
  for (int t = 0; t < kThreads; ++t) {
    auto conn = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
    ASSERT_TRUE(conn.has_value());
    conn->SetBusyTimeout(std::chrono::milliseconds{10000});
    Exec(*conn, "PRAGMA wal_autocheckpoint = 100000;");
    // Mix NORMAL (0..1), FULL (2), and EXTRA (3) synchronous modes across the same DB!
    if (t < 2) {
      Exec(*conn, "PRAGMA synchronous = NORMAL;");
    } else if (t == 2) {
      Exec(*conn, "PRAGMA synchronous = FULL;");
    } else {
      Exec(*conn, "PRAGMA synchronous = EXTRA;");
    }
    EXPECT_EQ(QueryInt(*conn, "SELECT val FROM m_" + std::to_string(t) + " WHERE id = 1;"), 0);
    sessions.push_back(std::make_unique<WriteSession>(std::move(*conn)));
  }

  // Part 1: Mixed synchronous modes (NORMAL + FULL + EXTRA) batch behind a brief sync delay so
  // the batch executes SyncMode::Full while amortizing total WAL syncs (< kThreads).
  ctrl.wal_syncs.store(0U, std::memory_order_release);
  ctrl.wal_full_syncs.store(0U, std::memory_order_release);
  ctrl.sync_delay_ms.store(12U, std::memory_order_release);
  {
    // Kick off session 2 (FULL) 2ms ahead to hold wave 1's 12ms sync so sessions 0, 1 (NORMAL)
    // and 3 (EXTRA) coalesce into wave 2 together!
    std::atomic<int> ok_count{0};
    std::vector<std::thread> workers;
    workers.emplace_back([&]() {
      WriteSession& conn = *sessions[2];
      if (ExecStatus(conn, "BEGIN CONCURRENT;").has_value() &&
          ExecStatus(conn, "UPDATE m_2 SET val = 1 WHERE id = 1;").has_value() &&
          ExecStatus(conn, "COMMIT;").has_value()) {
        ok_count.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds{2});
    for (const int t : {0, 1, 3}) {
      workers.emplace_back([&, t]() {
        WriteSession& conn = *sessions[static_cast<std::size_t>(t)];
        if (ExecStatus(conn, "BEGIN CONCURRENT;").has_value() &&
            ExecStatus(conn, "UPDATE m_" + std::to_string(t) + " SET val = 1 WHERE id = 1;")
                .has_value() &&
            ExecStatus(conn, "COMMIT;").has_value()) {
          ok_count.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
    for (auto& w : workers) {
      w.join();
    }
    EXPECT_EQ(ok_count.load(), kThreads);
    EXPECT_GE(ctrl.wal_full_syncs.load(std::memory_order_acquire), 1U);
    EXPECT_LT(ctrl.wal_syncs.load(std::memory_order_acquire), static_cast<std::size_t>(kThreads));
  }

  // Part 2: Inject an I/O failure on WAL Sync(); every affected writer must return ErrorCode::Io
  // cleanly without hanging, and subsequent writes after clearing the fault must succeed cleanly.
  for (int t = 0; t < kThreads; ++t) {
    Exec(*sessions[static_cast<std::size_t>(t)], "PRAGMA synchronous = FULL;");
  }
  ctrl.fail_next_wal_syncs.store(1U, std::memory_order_release);
  {
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> io_errors{0};
    std::atomic<int> committed_ok{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
      workers.emplace_back([&, t]() {
        WriteSession& conn = *sessions[static_cast<std::size_t>(t)];
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        Status st = ExecStatus(conn, "BEGIN CONCURRENT;");
        if (st.has_value()) {
          st = ExecStatus(conn, "UPDATE m_" + std::to_string(t) + " SET val = 2 WHERE id = 1;");
        }
        if (st.has_value()) {
          st = ExecStatus(conn, "COMMIT;");
        }
        if (st.has_value()) {
          committed_ok.fetch_add(1, std::memory_order_relaxed);
        } else {
          if (st.error().code() == ErrorCode::Io) {
            io_errors.fetch_add(1, std::memory_order_relaxed);
          }
          [[maybe_unused]] const Status rb = ExecStatus(conn, "ROLLBACK;");
        }
      });
    }
    while (ready.load(std::memory_order_acquire) < kThreads) {
      std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    for (auto& w : workers) {
      w.join();
    }
    EXPECT_GE(io_errors.load(), 1);
    EXPECT_EQ(io_errors.load() + committed_ok.load(), kThreads);
  }
  ctrl.sync_delay_ms.store(0U, std::memory_order_release);
  ctrl.fail_next_wal_syncs.store(0U, std::memory_order_release);

  // Subsequent recovery commit on every session succeeds and DB passes integrity_check.
  for (int t = 0; t < kThreads; ++t) {
    WriteSession& conn = *sessions[static_cast<std::size_t>(t)];
    Exec(conn, "BEGIN CONCURRENT;");
    Exec(conn, "UPDATE m_" + std::to_string(t) + " SET val = 99 WHERE id = 1;");
    Exec(conn, "COMMIT;");
  }
  for (int t = 0; t < kThreads; ++t) {
    EXPECT_EQ(QueryInt(setup, "SELECT val FROM m_" + std::to_string(t) + " WHERE id = 1;"), 99);
  }
  EXPECT_EQ(QueryText(setup, "PRAGMA integrity_check;"), "ok");
}

TEST(WalBeginConcurrentTest,
     GroupCommitRejectedLeaderRestoresCachedHeaderAndExternalWriterNeverStarvesPeers) {
  // Part 1 (P0-1 regression): A stale Leader (conflicting on table x) leads wave 2 and commits a
  // fresh Follower (disjoint table y). After Leader rolls back, its cached header words must stay
  // coherent so an immediate SELECT sees y=77 and a fresh BEGIN CONCURRENT commits immediately!
  {
    const ConcurrentTempDb db{"group-commit-rejected-leader-cache"};
    GroupCommitVfsControl ctrl;
    auto s_init = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
    auto s_wave1 = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
    auto s_stale = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
    auto s_fresh = WriteSession::Open(std::make_unique<GroupCommitTestVfs>(&ctrl), db.path_str());
    ASSERT_TRUE(s_init.has_value() && s_wave1.has_value() && s_stale.has_value() &&
                s_fresh.has_value());
    Exec(*s_init, "PRAGMA journal_mode = WAL;");
    Exec(*s_init, "PRAGMA synchronous = FULL;");
    Exec(*s_init, "PRAGMA wal_autocheckpoint = 100000;");
    Exec(*s_init, "CREATE TABLE x(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
    Exec(*s_init, "CREATE TABLE y(id INTEGER PRIMARY KEY, val INTEGER NOT NULL);");
    Exec(*s_init, "INSERT INTO x VALUES (1, 0);");
    Exec(*s_init, "INSERT INTO y VALUES (1, 0);");
    for (WriteSession* s : {&*s_wave1, &*s_stale, &*s_fresh}) {
      s->SetBusyTimeout(std::chrono::milliseconds{10000});
      Exec(*s, "PRAGMA synchronous = FULL;");
      Exec(*s, "PRAGMA wal_autocheckpoint = 100000;");
      EXPECT_EQ(QueryInt(*s, "SELECT val FROM x WHERE id = 1;"), 0);
      EXPECT_EQ(QueryInt(*s, "SELECT val FROM y WHERE id = 1;"), 0);
    }

    // s_stale opens snapshot at x=0, modifies x; s_wave1 also modifies x (will win wave 1!).
    // s_fresh modifies disjoint y.
    Exec(*s_stale, "BEGIN CONCURRENT;");
    Exec(*s_stale, "UPDATE x SET val = 11 WHERE id = 1;");
    Exec(*s_wave1, "BEGIN CONCURRENT;");
    Exec(*s_wave1, "UPDATE x SET val = 22 WHERE id = 1;");
    Exec(*s_fresh, "BEGIN CONCURRENT;");
    Exec(*s_fresh, "UPDATE y SET val = 77 WHERE id = 1;");

    ctrl.sync_entered.store(0U, std::memory_order_release);
    ctrl.sync_delay_ms.store(25U, std::memory_order_release);
    Status r_w1{};
    Status r_stale{};
    Status r_fresh{};
    std::thread th_w1([&]() { r_w1 = ExecStatus(*s_wave1, "COMMIT;"); });
    // Deterministically wait until wave 1 holds WAL_WRITE_LOCK and enters Sync(), then enqueue
    // s_stale FIRST (so s_stale becomes wave 2 Leader) and s_fresh SECOND (so s_stale commits
    // s_fresh while failing itself).
    while (ctrl.sync_entered.load(std::memory_order_acquire) == 0U) {
      std::this_thread::yield();
    }
    std::thread th_stale([&]() { r_stale = ExecStatus(*s_stale, "COMMIT;"); });
    std::this_thread::sleep_for(std::chrono::milliseconds{4});
    std::thread th_fresh([&]() { r_fresh = ExecStatus(*s_fresh, "COMMIT;"); });
    th_w1.join();
    th_stale.join();
    th_fresh.join();
    ctrl.sync_delay_ms.store(0U, std::memory_order_release);

    ASSERT_TRUE(r_w1.has_value());
    ASSERT_TRUE(r_fresh.has_value());
    ASSERT_FALSE(r_stale.has_value());
    EXPECT_EQ(r_stale.error().code(), ErrorCode::Busy);
    Exec(*s_stale, "ROLLBACK;");

    // Immediately read & write on s_stale with NO other writer touching the WAL: must neither
    // see stale y=0 nor hit the 100-retry Protocol error!
    EXPECT_EQ(QueryInt(*s_stale, "SELECT val FROM y WHERE id = 1;"), 77);
    EXPECT_EQ(QueryInt(*s_stale, "SELECT val FROM x WHERE id = 1;"), 22);
    Exec(*s_stale, "BEGIN CONCURRENT;");
    Exec(*s_stale, "UPDATE x SET val = 33 WHERE id = 1;");
    Exec(*s_stale, "COMMIT;");
    EXPECT_EQ(QueryInt(*s_init, "SELECT val FROM x WHERE id = 1;"), 33);
    EXPECT_EQ(QueryText(*s_init, "PRAGMA integrity_check;"), "ok");
  }

  // Part 2 (P0-2 regression): External BEGIN IMMEDIATE holds WAL_WRITE_LOCK while Conn B waits
  // with a long busy_timeout. Conn C (busy_timeout = 0) must return ErrorCode::Busy immediately,
  // and Conn D (interrupted) must return ErrorCode::Interrupted immediately — zero deadlock!
  {
    const ConcurrentTempDb db{"group-commit-external-writer-liveness"};
    auto s_a = WriteSession::Open(db.path_str());
    auto s_b = WriteSession::Open(db.path_str());
    auto s_c = WriteSession::Open(db.path_str());
    auto s_d = WriteSession::Open(db.path_str());
    ASSERT_TRUE(s_a.has_value() && s_b.has_value() && s_c.has_value() && s_d.has_value());
    Exec(*s_a, "PRAGMA journal_mode = WAL;");
    Exec(*s_a, "PRAGMA synchronous = FULL;");
    Exec(*s_a, "CREATE TABLE ta(id INTEGER PRIMARY KEY, v INTEGER);");
    Exec(*s_a, "CREATE TABLE tb(id INTEGER PRIMARY KEY, v INTEGER);");
    Exec(*s_a, "CREATE TABLE tc(id INTEGER PRIMARY KEY, v INTEGER);");
    Exec(*s_a, "CREATE TABLE td(id INTEGER PRIMARY KEY, v INTEGER);");
    Exec(*s_a, "INSERT INTO ta VALUES (1, 0);");
    Exec(*s_a, "INSERT INTO tb VALUES (1, 0);");
    Exec(*s_a, "INSERT INTO tc VALUES (1, 0);");
    Exec(*s_a, "INSERT INTO td VALUES (1, 0);");
    for (WriteSession* s : {&*s_b, &*s_c, &*s_d}) {
      EXPECT_EQ(QueryInt(*s, "SELECT v FROM ta WHERE id = 1;"), 0);
    }

    s_b->SetBusyTimeout(std::chrono::milliseconds{5000});
    s_c->SetBusyTimeout(std::chrono::milliseconds{0});
    s_d->SetBusyTimeout(std::chrono::milliseconds{5000});

    // Conn A holds OS WAL_WRITE_LOCK via BEGIN IMMEDIATE + write.
    Exec(*s_a, "BEGIN IMMEDIATE;");
    Exec(*s_a, "UPDATE ta SET v = 1 WHERE id = 1;");

    Exec(*s_b, "BEGIN CONCURRENT;");
    Exec(*s_b, "UPDATE tb SET v = 2 WHERE id = 1;");
    Exec(*s_c, "BEGIN CONCURRENT;");
    Exec(*s_c, "UPDATE tc SET v = 3 WHERE id = 1;");
    Exec(*s_d, "BEGIN CONCURRENT;");
    Exec(*s_d, "UPDATE td SET v = 4 WHERE id = 1;");

    Status r_b{};
    std::thread th_b([&]() { r_b = ExecStatus(*s_b, "COMMIT;"); });
    // Give Conn B time to attempt WAL_WRITE_LOCK and enter its own busy_handler wait.
    std::this_thread::sleep_for(std::chrono::milliseconds{25});

    // Conn C (busy_timeout = 0) MUST fail with Busy promptly (not block behind B's 5s timeout!).
    const auto c_t0 = std::chrono::steady_clock::now();
    const Status r_c = ExecStatus(*s_c, "COMMIT;");
    const auto c_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - c_t0);
    ASSERT_FALSE(r_c.has_value());
    EXPECT_EQ(r_c.error().code(), ErrorCode::Busy);
    EXPECT_LT(c_elapsed.count(), 1000);
    Exec(*s_c, "ROLLBACK;");

    // Conn D (busy_timeout = 5s) interrupted after 25ms MUST return Interrupted promptly!
    const auto d_t0 = std::chrono::steady_clock::now();
    Status r_d{};
    std::thread th_d([&]() { r_d = ExecStatus(*s_d, "COMMIT;"); });
    std::this_thread::sleep_for(std::chrono::milliseconds{25});
    s_d->Interrupt();
    th_d.join();
    const auto d_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - d_t0);
    ASSERT_FALSE(r_d.has_value());
    EXPECT_EQ(r_d.error().code(), ErrorCode::Interrupted);
    EXPECT_LT(d_elapsed.count(), 1000);
    [[maybe_unused]] const Status rb_d = ExecStatus(*s_d, "ROLLBACK;");

    // Now release Conn A -> Conn B completes its disjoint commit cleanly!
    Exec(*s_a, "COMMIT;");
    th_b.join();
    ASSERT_TRUE(r_b.has_value()) << r_b.error().message();
    EXPECT_EQ(QueryInt(*s_a, "SELECT v FROM ta WHERE id = 1;"), 1);
    EXPECT_EQ(QueryInt(*s_a, "SELECT v FROM tb WHERE id = 1;"), 2);
    EXPECT_EQ(QueryInt(*s_a, "SELECT v FROM tc WHERE id = 1;"), 0);
    EXPECT_EQ(QueryInt(*s_a, "SELECT v FROM td WHERE id = 1;"), 0);
    EXPECT_EQ(QueryText(*s_a, "PRAGMA integrity_check;"), "ok");
  }
}

}  // namespace
}  // namespace modern_sqlite
