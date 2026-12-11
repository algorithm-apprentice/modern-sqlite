#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include "modern_sqlite/connection_pool.hpp"
#include "modern_sqlite/database.hpp"

namespace modern_sqlite {
namespace {

// Compile-time Ranges & memory-safety contract verification.
static_assert(std::ranges::input_range<QueryRange<std::int64_t>>);
static_assert(std::ranges::input_range<QueryRange<std::int64_t, std::string_view, ByteView>>);
static_assert(SqlReadable<std::string_view>);
static_assert(SqlReadable<ByteView>);
static_assert(SqlReadable<std::optional<std::string_view>>);
static_assert(SqlReadable<std::optional<ByteView>>);
static_assert(!SqlReadable<std::optional<void*>>);
static_assert(!SqlBindable<std::optional<void*>>);
static_assert(!SqlOwningReadable<std::optional<void*>>);
static_assert(!SqlOwningReadable<std::string_view>);
static_assert(!SqlOwningReadable<ByteView>);
static_assert(!SqlOwningReadable<std::optional<std::string_view>>);
static_assert(!SqlOwningReadable<std::optional<ByteView>>);
static_assert(SqlOwningReadable<std::int64_t>);
static_assert(SqlOwningReadable<std::int32_t>);
static_assert(SqlOwningReadable<bool>);
static_assert(SqlOwningReadable<float>);
static_assert(SqlOwningReadable<double>);
static_assert(SqlOwningReadable<std::string>);
static_assert(SqlOwningReadable<ByteBuffer>);
static_assert(SqlOwningReadable<std::optional<std::string>>);

[[nodiscard]] std::int64_t FreeTripleFn(std::int64_t x) noexcept { return x * 3; }

class ScopedTempDir final {
 public:
  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("modern_sqlite_cpp23_api_" + std::string{tag} + "_" + std::to_string(ticks) + "_" +
            std::to_string(id));
    std::filesystem::create_directories(dir_);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  [[nodiscard]] std::string file(std::string_view name) const { return (dir_ / name).string(); }

 private:
  std::filesystem::path dir_;
};

TEST(Cpp23DatabaseApiTest, ExecuteBindZeroCopyStreamingAndOwningQueries) {
  auto opened = Database::OpenInMemory({.foreign_keys = true});
  ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
  Database& db = *opened;
  EXPECT_TRUE(db.valid());
  EXPECT_TRUE(db.in_memory());
  EXPECT_TRUE(db.autocommit());

  ASSERT_TRUE(db.Execute("CREATE TABLE records("
                         "  id INTEGER PRIMARY KEY,"
                         "  flag INTEGER NOT NULL,"
                         "  score REAL NOT NULL,"
                         "  label TEXT,"
                         "  payload BLOB"
                         ");")
                  .has_value());

  const std::array<std::byte, 4> raw_blob{
      std::byte{0xDE},
      std::byte{0xAD},
      std::byte{0xBE},
      std::byte{0xEF},
  };
  ASSERT_TRUE(db.Execute("INSERT INTO records VALUES (?1, ?2, ?3, ?4, ?5);", 1, true, 12.5, "alpha",
                         ByteView{raw_blob})
                  .has_value());
  EXPECT_EQ(db.changes(), 1U);
  EXPECT_EQ(db.last_insert_rowid(), 1);

  ASSERT_TRUE(db.Execute("INSERT INTO records VALUES (?1, ?2, ?3, ?4, ?5);", std::uint64_t{2U},
                         false, 99.25, std::optional<std::string>{std::nullopt},
                         static_cast<const char*>(nullptr))
                  .has_value());

  // Overflowing uint64 (> INT64_MAX) returns OutOfRange cleanly without UB.
  {
    const Status bad = db.Execute("INSERT INTO records VALUES (?1, 0, 0.0, NULL, NULL);",
                                  std::numeric_limits<std::uint64_t>::max());
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code(), ErrorCode::OutOfRange);
  }

  // Zero-copy streaming Query with std::string_view & ByteView over std::ranges input_range.
  {
    auto query = db.Query<std::int64_t, bool, double, std::optional<std::string_view>,
                          std::optional<ByteView>>(
        "SELECT id, flag, score, label, payload FROM records ORDER BY id;");
    ASSERT_TRUE(query.has_value()) << query.error().ToString();

    std::vector<std::int64_t> ids;
    for (auto&& row_res : *query) {
      ASSERT_TRUE(row_res.has_value()) << row_res.error().ToString();
      const auto& [id, flag, score, label, payload] = *row_res;
      ids.push_back(id);
      if (id == 1) {
        EXPECT_TRUE(flag);
        EXPECT_DOUBLE_EQ(score, 12.5);
        ASSERT_TRUE(label.has_value());
        EXPECT_EQ(*label, "alpha");
        ASSERT_TRUE(payload.has_value());
        ASSERT_EQ(payload->size(), 4U);
        EXPECT_EQ((*payload)[0], std::byte{0xDE});
        EXPECT_EQ((*payload)[3], std::byte{0xEF});
      } else {
        EXPECT_EQ(id, 2);
        EXPECT_FALSE(flag);
        EXPECT_DOUBLE_EQ(score, 99.25);
        EXPECT_FALSE(label.has_value());
        EXPECT_FALSE(payload.has_value());
      }
    }
    EXPECT_EQ(ids, (std::vector<std::int64_t>{1, 2}));
  }

  // Owning QueryAll, QueryRow, and QueryScalar (including NotFound, TypeMismatch, OutOfRange).
  {
    auto all = db.QueryAll<std::int64_t, std::optional<std::string>>(
        "SELECT id, label FROM records ORDER BY id;");
    ASSERT_TRUE(all.has_value()) << all.error().ToString();
    ASSERT_EQ(all->size(), 2U);
    EXPECT_EQ(std::get<0>((*all)[0]), 1);
    EXPECT_EQ(std::get<1>((*all)[0]), std::optional<std::string>{"alpha"});
    EXPECT_EQ(std::get<0>((*all)[1]), 2);
    EXPECT_EQ(std::get<1>((*all)[1]), std::nullopt);
  }
  {
    auto row =
        db.QueryRow<std::string, double>("SELECT label, score FROM records WHERE id = ?1;", 1);
    ASSERT_TRUE(row.has_value()) << row.error().ToString();
    ASSERT_TRUE(row->has_value());
    EXPECT_EQ(std::get<0>(**row), "alpha");
    EXPECT_DOUBLE_EQ(std::get<1>(**row), 12.5);

    auto empty_row = db.QueryRow<std::int64_t>("SELECT id FROM records WHERE id = ?1;", 999);
    ASSERT_TRUE(empty_row.has_value());
    EXPECT_FALSE(empty_row->has_value());
  }
  {
    auto cnt = db.QueryScalar<std::int64_t>("SELECT count(*) FROM records;");
    ASSERT_TRUE(cnt.has_value());
    EXPECT_EQ(*cnt, 2);

    auto missing = db.QueryScalar<std::int64_t>("SELECT id FROM records WHERE id = 999;");
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().code(), ErrorCode::NotFound);

    auto wrong_type = db.QueryScalar<std::int64_t>("SELECT label FROM records WHERE id = 1;");
    ASSERT_FALSE(wrong_type.has_value());
    EXPECT_EQ(wrong_type.error().code(), ErrorCode::TypeMismatch);

    auto overflow_i32 = db.QueryScalar<std::int32_t>("SELECT 9223372036854775000;");
    ASSERT_FALSE(overflow_i32.has_value());
    EXPECT_EQ(overflow_i32.error().code(), ErrorCode::OutOfRange);
  }

  // Reusable Statement with named parameters and trailing comment handling in Prepare().
  {
    auto multi = db.Prepare("SELECT 1; SELECT 2;");
    ASSERT_FALSE(multi.has_value());
    EXPECT_EQ(multi.error().code(), ErrorCode::Misuse);

    auto stmt = db.Prepare("UPDATE records SET label = :lbl WHERE id = :id; -- comment");
    ASSERT_TRUE(stmt.has_value()) << stmt.error().ToString();
    EXPECT_EQ(stmt->parameter_count(), 2U);
    ASSERT_TRUE(stmt->Bind(":lbl", "beta").has_value());
    ASSERT_TRUE(stmt->Bind(":id", 2).has_value());
    ASSERT_TRUE(stmt->Execute().has_value());
    EXPECT_EQ(*db.QueryScalar<std::string>("SELECT label FROM records WHERE id = 2;"), "beta");

    auto missing_param = stmt->Bind(":nonexistent", 1);
    ASSERT_FALSE(missing_param.has_value());
    EXPECT_EQ(missing_param.error().code(), ErrorCode::NotFound);
  }
}

TEST(Cpp23DatabaseApiTest, RaiiTransactionsSavepointsAndLambdaUdfs) {
  auto opened = Database::OpenInMemory();
  ASSERT_TRUE(opened.has_value());
  Database& db = *opened;

  ASSERT_TRUE(db.Execute("CREATE TABLE accounts(id INTEGER PRIMARY KEY, bal INTEGER NOT NULL);")
                  .has_value());

  // Uncommitted RAII Transaction rolls back automatically on scope exit.
  {
    auto tx = db.BeginTransaction(TransactionMode::Immediate);
    ASSERT_TRUE(tx.has_value());
    EXPECT_TRUE(tx->active());
    EXPECT_FALSE(db.autocommit());
    ASSERT_TRUE(db.Execute("INSERT INTO accounts VALUES (1, 100);").has_value());
  }
  EXPECT_TRUE(db.autocommit());
  EXPECT_EQ(*db.QueryScalar<std::int64_t>("SELECT count(*) FROM accounts;"), 0);

  // Committed RAII Transaction + nested RAII Savepoint with special characters in name.
  {
    auto tx = db.BeginTransaction();
    ASSERT_TRUE(tx.has_value());
    ASSERT_TRUE(db.Execute("INSERT INTO accounts VALUES (1, 100);").has_value());
    {
      auto sp = db.BeginSavepoint("sp\"rollback_me");
      ASSERT_TRUE(sp.has_value()) << sp.error().ToString();
      ASSERT_TRUE(db.Execute("INSERT INTO accounts VALUES (2, 200);").has_value());
      // Let sp fall out of scope without Release() -> rolls back row 2, keeps row 1.
    }
    {
      auto sp_keep = db.BeginSavepoint("sp_keep");
      ASSERT_TRUE(sp_keep.has_value());
      ASSERT_TRUE(db.Execute("INSERT INTO accounts VALUES (3, 300);").has_value());
      ASSERT_TRUE(sp_keep->Release().has_value());
      EXPECT_FALSE(sp_keep->active());
    }
    ASSERT_TRUE(tx->Commit().has_value());
    EXPECT_FALSE(tx->active());
  }
  EXPECT_EQ(*db.QueryAll<std::int64_t>("SELECT id FROM accounts ORDER BY id;"),
            (std::vector<std::int64_t>{1, 3}));

  // WithTransaction rolls back on callback error and commits on success.
  {
    const Status failed = db.WithTransaction(TransactionMode::Immediate, [](Database& d) -> Status {
      if (auto st = d.Execute("INSERT INTO accounts VALUES (4, 400);"); !st.has_value()) {
        return st;
      }
      return std::unexpected(Error::Generic("intentional abort"));
    });
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(*db.QueryScalar<std::int64_t>("SELECT count(*) FROM accounts;"), 2);

    const Result<std::int64_t> total =
        db.WithTransaction(TransactionMode::Immediate, [](Database& d) -> Result<std::int64_t> {
          if (auto st = d.Execute("INSERT INTO accounts VALUES (4, 400);"); !st.has_value()) {
            return std::unexpected(std::move(st.error()));
          }
          return d.QueryScalar<std::int64_t>("SELECT sum(bal) FROM accounts;");
        });
    ASSERT_TRUE(total.has_value()) << total.error().ToString();
    EXPECT_EQ(*total, 800);
  }

  // Type-safe C++23 lambda scalar UDFs: 0-arg, multi-arg, zero-copy string_view, optional, Result.
  ASSERT_TRUE(db.CreateFunction("const_magic", []() -> std::int64_t { return 42; }).has_value());
  ASSERT_TRUE(db.CreateFunction("hypot2", [](double a, double b) -> double {
                  return std::hypot(a, b);
                }).has_value());
  ASSERT_TRUE(db.CreateFunction("word_len", [](std::string_view sv) -> std::int64_t {
                  return static_cast<std::int64_t>(sv.size());
                }).has_value());
  ASSERT_TRUE(db.CreateFunction("opt_double",
                                [](std::optional<std::int64_t> x) -> std::optional<std::int64_t> {
                                  if (!x.has_value()) {
                                    return std::nullopt;
                                  }
                                  return *x * 2;
                                })
                  .has_value());
  ASSERT_TRUE(
      db.CreateFunction("checked_div", [](std::int64_t a, std::int64_t b) -> Result<double> {
          if (b == 0) {
            return std::unexpected(Error::Generic("division by zero"));
          }
          return static_cast<double>(a) / static_cast<double>(b);
        }).has_value());

  EXPECT_EQ(*db.QueryScalar<std::int64_t>("SELECT const_magic();"), 42);
  EXPECT_DOUBLE_EQ(*db.QueryScalar<double>("SELECT hypot2(3.0, 4.0);"), 5.0);
  EXPECT_EQ(*db.QueryScalar<std::int64_t>("SELECT word_len('modern_sqlite');"), 13);
  EXPECT_EQ(*db.QueryScalar<std::optional<std::int64_t>>("SELECT opt_double(21);"),
            std::optional<std::int64_t>{42});
  EXPECT_EQ(*db.QueryScalar<std::optional<std::int64_t>>("SELECT opt_double(NULL);"), std::nullopt);
  EXPECT_DOUBLE_EQ(*db.QueryScalar<double>("SELECT checked_div(10, 4);"), 2.5);
  {
    auto div0 = db.QueryScalar<double>("SELECT checked_div(10, 0);");
    ASSERT_FALSE(div0.has_value());
    EXPECT_EQ(div0.error().code(), ErrorCode::Generic);
  }
}

TEST(Cpp23DatabaseApiTest, ConnectionPoolLifecycleRollbackAndConcurrentWalStress) {
  // Invalid options & :memory: multi-connection guard.
  EXPECT_FALSE(ConnectionPool::Create(":memory:", {.max_connections = 4U}).has_value());
  EXPECT_FALSE(
      ConnectionPool::Create("x.db", {.min_connections = 3U, .max_connections = 2U}).has_value());

  const ScopedTempDir tmp{"pool_wal"};
  const std::string db_path = tmp.file("pool.db");

  // Initialize WAL database and pre-populate 8 disjoint shards so BEGIN CONCURRENT commits scale.
  {
    auto init = Database::Open(db_path, {.wal_mode = true});
    ASSERT_TRUE(init.has_value()) << init.error().ToString();
    EXPECT_TRUE(init->wal_mode());
    ASSERT_TRUE(
        init->Execute(
                "CREATE TABLE shards(id INTEGER PRIMARY KEY, pad TEXT, hits INTEGER NOT NULL);"
                "BEGIN;")
            .has_value());
    const std::string pad(3000U, 'p');
    for (int i = 1; i <= 8; ++i) {
      ASSERT_TRUE(init->Execute("INSERT INTO shards VALUES (?1, ?2, 0);", i, pad).has_value());
    }
    ASSERT_TRUE(init->Execute("COMMIT;").has_value());
  }

  std::atomic<int> on_connect_calls{0};
  auto pool_res = ConnectionPool::Create(
      db_path,
      ConnectionPoolOptions{
          .min_connections = 2U,
          .max_connections = 4U,
          .acquire_timeout = std::chrono::milliseconds{2000},
          .database_options = {.wal_mode = true, .busy_timeout = std::chrono::milliseconds{5000}},
          .on_connect = [&](Database& d) -> Status {
            on_connect_calls.fetch_add(1, std::memory_order_relaxed);
            return d.Execute("PRAGMA synchronous = NORMAL;");
          },
      });
  ASSERT_TRUE(pool_res.has_value()) << pool_res.error().ToString();
  ConnectionPool& pool = *pool_res;
  EXPECT_EQ(pool.max_connections(), 4U);
  EXPECT_EQ(pool.open_connections(), 2U);
  EXPECT_EQ(pool.idle_connections(), 2U);
  EXPECT_EQ(on_connect_calls.load(), 2);

  // Returning a connection with an open uncommitted transaction automatically rolls it back.
  {
    auto conn = pool.Acquire();
    ASSERT_TRUE(conn.has_value()) << conn.error().ToString();
    ASSERT_TRUE((*conn)->Execute("BEGIN; UPDATE shards SET hits = 999 WHERE id = 1;").has_value());
    EXPECT_FALSE((*conn)->autocommit());
  }
  {
    auto conn = pool.Acquire();
    ASSERT_TRUE(conn.has_value());
    EXPECT_TRUE((*conn)->autocommit());
    EXPECT_EQ(*(*conn)->QueryScalar<std::int64_t>("SELECT hits FROM shards WHERE id = 1;"), 0);
  }

  // Acquire timeout fires when all max_connections are leased.
  {
    std::vector<PooledConnection> leases;
    for (std::size_t i = 0U; i < 4U; ++i) {
      auto c = pool.Acquire();
      ASSERT_TRUE(c.has_value()) << c.error().ToString();
      leases.push_back(std::move(*c));
    }
    EXPECT_EQ(pool.open_connections(), 4U);
    EXPECT_EQ(pool.idle_connections(), 0U);
    auto timed_out = pool.Acquire(std::chrono::milliseconds{30});
    ASSERT_FALSE(timed_out.has_value());
    EXPECT_EQ(timed_out.error().code(), ErrorCode::Busy);
  }
  EXPECT_EQ(pool.idle_connections(), 4U);

  // 8 concurrent threads sharing the 4-connection pool using BEGIN CONCURRENT +
  // WithConcurrentRetry.
  constexpr int kThreads = 8;
  constexpr int kIncrementsPerThread = 20;
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, shard_id = t + 1]() {
      for (int step = 0; step < kIncrementsPerThread; ++step) {
        auto conn = pool.Acquire(std::chrono::milliseconds{5000});
        if (!conn.has_value()) {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        const Status st = (*conn)->WithConcurrentRetry(32U, [&](Database& d) -> Status {
          return d.Execute("UPDATE shards SET hits = hits + 1 WHERE id = ?1;", shard_id);
        });
        if (!st.has_value()) {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
      }
    });
  }
  for (std::thread& w : workers) {
    w.join();
  }
  EXPECT_EQ(failures.load(), 0);

  // Verify exact counts and PRAGMA integrity_check.
  {
    auto conn = pool.Acquire();
    ASSERT_TRUE(conn.has_value());
    EXPECT_EQ(*(*conn)->QueryScalar<std::int64_t>("SELECT sum(hits) FROM shards;"),
              kThreads * kIncrementsPerThread);
    EXPECT_EQ(*(*conn)->QueryScalar<std::string>("PRAGMA integrity_check;"), "ok");
  }

  // Out-of-order destruction safety: PooledConnection safely outlives ConnectionPool::Close() /
  // destructor without use-after-free.
  {
    std::optional<PooledConnection> surviving;
    {
      auto local_pool =
          ConnectionPool::Create(db_path, {.min_connections = 1U, .max_connections = 2U});
      ASSERT_TRUE(local_pool.has_value());
      auto c = local_pool->Acquire();
      ASSERT_TRUE(c.has_value());
      surviving.emplace(std::move(*c));
    }
    ASSERT_TRUE(surviving->valid());
    EXPECT_EQ(*(*surviving)->QueryScalar<std::int64_t>("SELECT count(*) FROM shards;"), 8);
  }

  // Throwing on_connect must NOT leak reserved slots or deadlock the pool.
  {
    std::atomic<int> calls{0};
    auto pool2 = ConnectionPool::Create(
        db_path, ConnectionPoolOptions{
                     .min_connections = 0U,
                     .max_connections = 1U,
                     .acquire_timeout = std::chrono::milliseconds{200},
                     .on_connect = [&](Database&) -> Status {
                       if (calls.fetch_add(1) == 0) {
                         throw std::runtime_error("transient on_connect failure");
                       }
                       return {};
                     },
                 });
    ASSERT_TRUE(pool2.has_value());
    auto first = pool2->Acquire();
    ASSERT_FALSE(first.has_value());
    EXPECT_EQ(first.error().code(), ErrorCode::Generic);
    EXPECT_EQ(pool2->open_connections(), 0U);
    auto second = pool2->Acquire();
    ASSERT_TRUE(second.has_value()) << second.error().ToString();
    EXPECT_EQ(pool2->open_connections(), 1U);
  }
}

TEST(Cpp23DatabaseApiTest, EdgeCasesReturningCommitErrorsQueryMoveUdfExceptionsAndReuse) {
  auto opened = Database::OpenInMemory({.foreign_keys = true});
  ASSERT_TRUE(opened.has_value());
  Database& db = *opened;

  // 1. Free noexcept function pointer, null pointer rejection, and throwing lambda UDF safety.
  ASSERT_TRUE(db.CreateFunction("triple_free", FreeTripleFn).has_value());
  EXPECT_EQ(*db.QueryScalar<std::int64_t>("SELECT triple_free(14);"), 42);
  std::int64_t (*null_fn)(std::int64_t) = nullptr;
  EXPECT_FALSE(db.CreateFunction("null_udf", null_fn).has_value());

  ASSERT_TRUE(db.CreateFunction("boom", [](std::int64_t x) -> std::int64_t {
                  if (x < 0) {
                    throw std::runtime_error("negative not allowed");
                  }
                  return x;
                }).has_value());
  EXPECT_EQ(*db.QueryScalar<std::int64_t>("SELECT boom(7);"), 7);
  {
    auto err = db.QueryScalar<std::int64_t>("SELECT boom(-1);");
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error().code(), ErrorCode::Generic);
  }

  // 2. Statement::Execute reuse after a constraint failure must clear stale prior error.
  ASSERT_TRUE(
      db.Execute("CREATE TABLE u(id INTEGER PRIMARY KEY); INSERT INTO u VALUES (1);").has_value());
  {
    auto st = db.Prepare("INSERT INTO u VALUES (?1);");
    ASSERT_TRUE(st.has_value());
    ASSERT_FALSE(st->Execute(1).has_value());  // Duplicate PK -> Constraint
    ASSERT_TRUE(st->Execute(2).has_value());   // Reuse succeeds!
    EXPECT_EQ(*db.QueryScalar<std::int64_t>("SELECT count(*) FROM u;"), 2);
  }

  // 3. QueryRow / QueryScalar must surface Finalize() commit errors on DML ... RETURNING!
  ASSERT_TRUE(db.Execute("CREATE TABLE parent(id INTEGER PRIMARY KEY);"
                         "CREATE TABLE child(id INTEGER PRIMARY KEY, pid INT REFERENCES parent(id) "
                         "DEFERRABLE INITIALLY DEFERRED);")
                  .has_value());
  {
    auto res = db.QueryScalar<std::int64_t>("INSERT INTO child VALUES (1, 999) RETURNING id;");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code(), ErrorCode::Constraint);
    EXPECT_EQ(*db.QueryScalar<std::int64_t>("SELECT count(*) FROM child;"), 0);
  }

  // 4. Moving a started QueryRange leaves moved-from cleanly exhausted and target valid.
  {
    auto q1 = db.Query<std::int64_t>("SELECT id FROM u ORDER BY id;");
    ASSERT_TRUE(q1.has_value());
    auto it1 = q1->begin();
    ASSERT_NE(it1, q1->end());
    ASSERT_TRUE((*it1).has_value());
    EXPECT_EQ(**it1, 1);

    auto q2 = std::move(*q1);
    EXPECT_EQ(q1->begin(), q1->end());
    auto it2 = q2.begin();
    ASSERT_NE(it2, q2.end());
    EXPECT_EQ(**it2, 1);
    ++it2;
    ASSERT_NE(it2, q2.end());
    EXPECT_EQ(**it2, 2);
    ++it2;
    EXPECT_EQ(it2, q2.end());

    // 5. Dereferencing / incrementing default-constructed, end, or moved-from iterators returns
    //    ErrorCode::Misuse cleanly instead of calling std::terminate(), and keeps prior error
    //    messages alive across subsequent invalid dereferences on the same thread.
    QueryRange<std::int64_t>::Iterator default_it{};
    EXPECT_EQ(default_it, q2.end());
    ++default_it;
    const auto& default_res = *default_it;
    ASSERT_FALSE(default_res.has_value());
    EXPECT_EQ(default_res.error().code(), ErrorCode::Misuse);
    const std::string_view kept_msg = default_res.error().message();

    const auto& end_res = *it2;
    ASSERT_FALSE(end_res.has_value());
    EXPECT_EQ(end_res.error().code(), ErrorCode::Misuse);
    EXPECT_EQ(kept_msg, "query iterator is not dereferenceable");

    // Even if a caller moves out of `*default_it`, the next invalid deref restores
    // ErrorCode::Misuse.
    const Result<std::int64_t> stolen = std::move(*default_it);
    ASSERT_FALSE(stolen.has_value());
    const auto& restored_res = *default_it;
    ASSERT_FALSE(restored_res.has_value());
    EXPECT_EQ(restored_res.error().code(), ErrorCode::Misuse);

    const auto moved_it = q1->begin();
    EXPECT_EQ(moved_it, q1->end());
    const auto& moved_res = *moved_it;
    ASSERT_FALSE(moved_res.has_value());
    EXPECT_EQ(moved_res.error().code(), ErrorCode::Misuse);
  }

  // 6. Accessing a released or moved-from PooledConnection returns ErrorCode::Misuse instead of
  //    terminating.
  {
    auto pool = ConnectionPool::Create(":memory:", {.min_connections = 1U, .max_connections = 1U});
    ASSERT_TRUE(pool.has_value());
    auto conn = pool->Acquire();
    ASSERT_TRUE(conn.has_value());
    auto moved_conn = std::move(*conn);
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    EXPECT_FALSE(conn->valid());
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    const Status moved_st = (*conn)->Execute("SELECT 1;");
    ASSERT_FALSE(moved_st.has_value());
    EXPECT_EQ(moved_st.error().code(), ErrorCode::Misuse);

    moved_conn.Release();
    EXPECT_FALSE(moved_conn.valid());
    const Status st = moved_conn->Execute("SELECT 1;");
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code(), ErrorCode::Misuse);
  }
}

}  // namespace
}  // namespace modern_sqlite
