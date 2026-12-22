#include "c_api_test_support.hpp"

namespace {

using namespace c_api_test_support;

TEST(Sqlite3CApiTest, TextIndexPointLookupAndPivotHintEdgeCases) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE u(id INTEGER PRIMARY KEY, email TEXT, v INT);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr), SQLITE_OK);
  {
    sqlite3_stmt* ins = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "INSERT INTO u VALUES(?1, ?2, ?3);", -1, &ins, nullptr),
              SQLITE_OK);
    char buf[64];
    for (int i = 1; i <= 500; ++i) {
      const int n = std::snprintf(buf, sizeof(buf), "user_%06d@example.com", i);
      ASSERT_EQ(sqlite3_bind_int64(ins, 1, i), SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_text(ins, 2, buf, n, SQLITE_STATIC), SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_int64(ins, 3, i * 10), SQLITE_OK);
      ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);
    }
    // Duplicate email key, empty string, short string, and embedded NUL.
    ASSERT_EQ(sqlite3_bind_int64(ins, 1, 501), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(ins, 2, "user_000250@example.com", -1, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(ins, 3, 9999), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
    ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);

    ASSERT_EQ(sqlite3_bind_int64(ins, 1, 502), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(ins, 2, "", 0, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(ins, 3, 42), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
    ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);

    const char nul_key[10] = {'u', 's', 'e', 'r', '_', '\0', '1', '2', '3', '4'};
    ASSERT_EQ(sqlite3_bind_int64(ins, 1, 503), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(ins, 2, nul_key, 10, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(ins, 3, 777), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(ins), SQLITE_OK);
  }
  ASSERT_EQ(sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);

  // Test ASC index (multi-leaf, warms and uses Eytzinger TEXT pivot hint).
  ASSERT_EQ(
      sqlite3_exec(db, "CREATE INDEX idx_u_email_asc ON u(email);", nullptr, nullptr, nullptr),
      SQLITE_OK);
  auto verify_queries = [&](const char* sql) {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, sql, -1, &st, nullptr), SQLITE_OK);
    char buf[64];
    // Run 3 passes so pivot hint transitions 0 -> 1 -> 4 and hits Eytzinger on every page.
    for (int pass = 0; pass < 3; ++pass) {
      for (int id : {1, 2, 17, 128, 249, 251, 399, 500}) {
        const int n = std::snprintf(buf, sizeof(buf), "user_%06d@example.com", id);
        ASSERT_EQ(sqlite3_bind_text(st, 1, buf, n, SQLITE_STATIC), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
        EXPECT_EQ(sqlite3_column_int64(st, 0), id * 10);
        ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
        ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
      }
      // Duplicate key returns both rows.
      ASSERT_EQ(sqlite3_bind_text(st, 1, "user_000250@example.com", -1, SQLITE_STATIC), SQLITE_OK);
      std::int64_t dup_sum = 0;
      int dup_cnt = 0;
      while (sqlite3_step(st) == SQLITE_ROW) {
        dup_sum += sqlite3_column_int64(st, 0);
        ++dup_cnt;
      }
      EXPECT_EQ(dup_cnt, 2);
      EXPECT_EQ(dup_sum, 2500 + 9999);
      ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);

      // Missing keys: before min, short prefix, between, after max, NULL.
      for (const char* miss : {"a", "user", "user_000250@example.org", "zzzz"}) {
        ASSERT_EQ(sqlite3_bind_text(st, 1, miss, -1, SQLITE_STATIC), SQLITE_OK);
        EXPECT_EQ(sqlite3_step(st), SQLITE_DONE);
        ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
      }
      ASSERT_EQ(sqlite3_bind_null(st, 1), SQLITE_OK);
      EXPECT_EQ(sqlite3_step(st), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);

      // Empty string and embedded NUL key.
      ASSERT_EQ(sqlite3_bind_text(st, 1, "", 0, SQLITE_STATIC), SQLITE_OK);
      ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
      EXPECT_EQ(sqlite3_column_int64(st, 0), 42);
      ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);

      const char nul_key[10] = {'u', 's', 'e', 'r', '_', '\0', '1', '2', '3', '4'};
      ASSERT_EQ(sqlite3_bind_text(st, 1, nul_key, 10, SQLITE_STATIC), SQLITE_OK);
      ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
      EXPECT_EQ(sqlite3_column_int64(st, 0), 777);
      ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  };
  verify_queries("SELECT v FROM u WHERE email = ?1;");

  // Mutate page to confirm pivot hint invalidation works cleanly.
  ASSERT_EQ(sqlite3_exec(db, "UPDATE u SET v = 12345 WHERE email = 'user_000128@example.com';",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT v FROM u WHERE email = ?1;", -1, &st, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(st, 1, "user_000128@example.com", -1, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int64(st, 0), 12345);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }
  ASSERT_EQ(sqlite3_exec(db, "UPDATE u SET v = 1280 WHERE email = 'user_000128@example.com';",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  // Switch to DESC index and re-verify every case.
  ASSERT_EQ(sqlite3_exec(db, "DROP INDEX idx_u_email_asc;", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE INDEX idx_u_email_desc ON u(email DESC);", nullptr, nullptr,
                         nullptr),
            SQLITE_OK);
  verify_queries("SELECT v FROM u WHERE email = ?1;");

  // Non-BINARY collation (NOCASE) must not use binary fast path.
  ASSERT_EQ(
      sqlite3_exec(db, "CREATE TABLE nc(id INTEGER PRIMARY KEY, k TEXT COLLATE NOCASE, v INT);",
                   nullptr, nullptr, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE INDEX idx_nc_k ON nc(k);", nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO nc VALUES(1, 'Alpha', 100), (2, 'Beta', 200);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT v FROM nc WHERE k = ?1;", -1, &st, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(st, 1, "alpha", -1, SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int64(st, 0), 100);
    ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, TextBinaryHashGroupByEdgeCases) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE g(id INTEGER PRIMARY KEY, tag TEXT, v INT);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr), SQLITE_OK);
  {
    sqlite3_stmt* ins = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "INSERT INTO g VALUES(?1, ?2, ?3);", -1, &ins, nullptr),
              SQLITE_OK);
    char tag[32];
    for (int i = 1; i <= 400; ++i) {
      const int bucket = i % 20;
      const int n = bucket == 0 ? 0 : std::snprintf(tag, sizeof(tag), "tag_%02d", bucket);
      ASSERT_EQ(sqlite3_bind_int64(ins, 1, i), SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_text(ins, 2, tag, n, SQLITE_STATIC), SQLITE_OK);
      if (i % 40 == 0) {
        ASSERT_EQ(sqlite3_bind_null(ins, 3), SQLITE_OK);
      } else {
        ASSERT_EQ(sqlite3_bind_int64(ins, 3, i), SQLITE_OK);
      }
      ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_finalize(ins), SQLITE_OK);
  }
  ASSERT_EQ(sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);

  // Verify sorted TEXT BINARY group order (empty string "" first, then tag_01..tag_19) +
  // aggregates.
  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(
                  db, "SELECT tag, count(*), count(v), sum(v), min(v), max(v) FROM g GROUP BY tag;",
                  -1, &st, nullptr),
              SQLITE_OK);
    int rows = 0;
    std::string prev;
    while (sqlite3_step(st) == SQLITE_ROW) {
      const auto* t = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
      ASSERT_NE(t, nullptr);
      const std::string cur(t, static_cast<std::size_t>(sqlite3_column_bytes(st, 0)));
      if (rows > 0) {
        EXPECT_LT(prev, cur);
      }
      if (rows == 0) {
        EXPECT_EQ(cur, "");
        EXPECT_EQ(sqlite3_column_int64(st, 1), 20);
        EXPECT_EQ(sqlite3_column_int64(st, 2), 10);  // half of bucket 0 had NULL v
      } else {
        EXPECT_EQ(sqlite3_column_int64(st, 1), 20);
        EXPECT_EQ(sqlite3_column_int64(st, 2), 20);
      }
      prev = cur;
      ++rows;
    }
    EXPECT_EQ(rows, 20);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }

  // GROUP BY COLLATE NOCASE must merge 'Abc' and 'abc' via fallback (not binary hash).
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE gnc(tag TEXT, v INT);", nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO gnc VALUES('Abc', 1), ('abc', 2), ('XYZ', 3);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(
        sqlite3_prepare_v2(db, "SELECT count(*), sum(v) FROM gnc GROUP BY tag COLLATE NOCASE;", -1,
                           &st, nullptr),
        SQLITE_OK);
    int groups = 0;
    std::int64_t total_sum = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
      ++groups;
      total_sum += sqlite3_column_int64(st, 1);
    }
    EXPECT_EQ(groups, 2);
    EXPECT_EQ(total_sum, 6);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }

  // Mixed NULL + INTEGER + TEXT keys must fall back cleanly to exact SQLite grouping.
  ASSERT_EQ(sqlite3_exec(db, "INSERT INTO g VALUES(401, NULL, 5), (402, NULL, 7);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  {
    sqlite3_stmt* st = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT tag, sum(v) FROM g GROUP BY tag;", -1, &st, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_type(st, 0), SQLITE_NULL);
    EXPECT_EQ(sqlite3_column_int64(st, 1), 12);
    ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  }

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, CompositeIndexRangeTableAggregateEdgeCases) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(
      sqlite3_exec(db, "CREATE TABLE orders(id INTEGER PRIMARY KEY, cust_id INT, ts INT, v INT);",
                   nullptr, nullptr, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr), SQLITE_OK);
  {
    sqlite3_stmt* ins = nullptr;
    ASSERT_EQ(
        sqlite3_prepare_v2(db, "INSERT INTO orders VALUES(?1, ?2, ?3, ?4);", -1, &ins, nullptr),
        SQLITE_OK);
    // Insert 1,200 rows with duplicate (cust_id, ts) pairs spanning multiple leaves.
    for (int i = 1; i <= 1200; ++i) {
      const int cust = (i % 10) + 1;
      const int ts = ((i / 10) % 20) * 50;  // 0, 50, 100, ..., 950 (6 duplicates per (cust, ts))
      ASSERT_EQ(sqlite3_bind_int64(ins, 1, i), SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_int64(ins, 2, cust), SQLITE_OK);
      ASSERT_EQ(sqlite3_bind_int64(ins, 3, ts), SQLITE_OK);
      if (i % 30 == 0) {
        ASSERT_EQ(sqlite3_bind_null(ins, 4), SQLITE_OK);
      } else {
        ASSERT_EQ(sqlite3_bind_int64(ins, 4, i * 3), SQLITE_OK);
      }
      ASSERT_EQ(sqlite3_step(ins), SQLITE_DONE);
      ASSERT_EQ(sqlite3_reset(ins), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_finalize(ins), SQLITE_OK);
  }
  ASSERT_EQ(sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);

  auto verify_against_full_scan = [&](const char* index_ddl) {
    ASSERT_EQ(sqlite3_exec(db, index_ddl, nullptr, nullptr, nullptr), SQLITE_OK);
    const std::array<const char*, 6> queries = {
        "SELECT sum(v) FROM orders WHERE cust_id = ?1 AND ts BETWEEN 200 AND 700;",
        "SELECT sum(v) FROM orders WHERE cust_id = ?1 AND ts > 200 AND ts < 700;",
        "SELECT count(v) FROM orders WHERE cust_id = ?1 AND ts BETWEEN 200 AND 700;",
        "SELECT min(v) FROM orders WHERE cust_id = ?1 AND ts BETWEEN 200 AND 700;",
        "SELECT max(v) FROM orders WHERE cust_id = ?1 AND ts BETWEEN 200 AND 700;",
        "SELECT total(v) FROM orders WHERE cust_id = ?1 AND ts BETWEEN 9999 AND 10000;",
    };
    const std::array<const char*, 6> ref_queries = {
        "SELECT sum(v) FROM orders WHERE +cust_id = ?1 AND +ts BETWEEN 200 AND 700;",
        "SELECT sum(v) FROM orders WHERE +cust_id = ?1 AND +ts > 200 AND +ts < 700;",
        "SELECT count(v) FROM orders WHERE +cust_id = ?1 AND +ts BETWEEN 200 AND 700;",
        "SELECT min(v) FROM orders WHERE +cust_id = ?1 AND +ts BETWEEN 200 AND 700;",
        "SELECT max(v) FROM orders WHERE +cust_id = ?1 AND +ts BETWEEN 200 AND 700;",
        "SELECT total(v) FROM orders WHERE +cust_id = ?1 AND +ts BETWEEN 9999 AND 10000;",
    };
    for (std::size_t q = 0; q < queries.size(); ++q) {
      sqlite3_stmt* st = nullptr;
      sqlite3_stmt* ref = nullptr;
      ASSERT_EQ(sqlite3_prepare_v2(db, queries[q], -1, &st, nullptr), SQLITE_OK);
      ASSERT_EQ(sqlite3_prepare_v2(db, ref_queries[q], -1, &ref, nullptr), SQLITE_OK);
      for (int c = 1; c <= 11; ++c) {
        if (c == 11) {
          ASSERT_EQ(sqlite3_bind_null(st, 1), SQLITE_OK);
          ASSERT_EQ(sqlite3_bind_null(ref, 1), SQLITE_OK);
        } else {
          ASSERT_EQ(sqlite3_bind_int64(st, 1, c), SQLITE_OK);
          ASSERT_EQ(sqlite3_bind_int64(ref, 1, c), SQLITE_OK);
        }
        ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
        const int st_type = sqlite3_column_type(st, 0);
        const std::int64_t st_int = st_type == SQLITE_INTEGER ? sqlite3_column_int64(st, 0) : 0;
        const double st_dbl = st_type == SQLITE_FLOAT ? sqlite3_column_double(st, 0) : 0.0;
        ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
        ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);

        ASSERT_EQ(sqlite3_step(ref), SQLITE_ROW);
        EXPECT_EQ(st_type, sqlite3_column_type(ref, 0));
        if (st_type == SQLITE_INTEGER) {
          EXPECT_EQ(st_int, sqlite3_column_int64(ref, 0));
        } else if (st_type == SQLITE_FLOAT) {
          EXPECT_DOUBLE_EQ(st_dbl, sqlite3_column_double(ref, 0));
        }
        ASSERT_EQ(sqlite3_step(ref), SQLITE_DONE);
        ASSERT_EQ(sqlite3_reset(ref), SQLITE_OK);
      }
      ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
      ASSERT_EQ(sqlite3_finalize(ref), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_exec(db, "DROP INDEX idx_ord;", nullptr, nullptr, nullptr), SQLITE_OK);
  };

  verify_against_full_scan("CREATE INDEX idx_ord ON orders(cust_id ASC, ts ASC);");
  verify_against_full_scan("CREATE INDEX idx_ord ON orders(cust_id ASC, ts DESC);");
  verify_against_full_scan("CREATE INDEX idx_ord ON orders(cust_id DESC, ts ASC);");
  verify_against_full_scan("CREATE INDEX idx_ord ON orders(cust_id DESC, ts DESC);");

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, DateTimeAndPrintfEndToEndSqlAndIndexes) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE events("
                         "  id INTEGER PRIMARY KEY,"
                         "  ts TEXT,"
                         "  day TEXT GENERATED ALWAYS AS (date(ts)) STORED,"
                         "  label TEXT GENERATED ALWAYS AS (format('%s [%s]', date(ts), "
                         "strftime('%H:%M', ts))) VIRTUAL"
                         ");",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE INDEX idx_ev_day ON events(day);", nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "INSERT INTO events(id, ts) VALUES"
                         "(1, '2024-01-31 09:15:00'),"
                         "(2, '2024-02-29 23:45:30.500');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  sqlite3_stmt* st = nullptr;
  ASSERT_EQ(
      sqlite3_prepare_v2(db,
                         "SELECT label, printf('%04d:%s', id, date(ts, '+1 month', 'floor')), "
                         "unixepoch(ts, 'subsec'), timediff('2024-03-01 00:00:00', ts) "
                         "FROM events WHERE date(ts) = '2024-01-31';",
                         -1, &st, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "2024-01-31 [09:15]");
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 1)), "0001:2024-02-29");
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 2), 1706692500.0);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 3)),
               "+0000-00-29 14:45:00.000");
  ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
  ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, TempTableAndAttachDetachDatabase) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE main_t(id INT PRIMARY KEY, v TEXT);"
                         "INSERT INTO main_t VALUES (1, 'm1'), (2, 'm2');"
                         "CREATE TEMP TABLE temp_t(id INT PRIMARY KEY, w INT);"
                         "INSERT INTO temp_t VALUES (1, 100), (2, 200);"
                         "ATTACH ':memory:' AS aux;"
                         "CREATE TABLE aux.aux_t(id INT PRIMARY KEY, tag TEXT);"
                         "INSERT INTO aux.aux_t VALUES (1, 'a1'), (2, 'a2');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  sqlite3_stmt* st = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db,
                               "SELECT m.v || ':' || a.tag, t.w FROM main_t m "
                               "JOIN temp_t t ON m.id = t.id "
                               "JOIN aux.aux_t a ON a.id = m.id ORDER BY m.id;",
                               -1, &st, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "m1:a1");
  EXPECT_EQ(sqlite3_column_int64(st, 1), 100);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "m2:a2");
  EXPECT_EQ(sqlite3_column_int64(st, 1), 200);
  ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
  ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);

  ASSERT_EQ(sqlite3_exec(db, "DETACH DATABASE aux;", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_NE(sqlite3_exec(db, "SELECT * FROM aux.aux_t;", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, MutexPrimitivesConfigAndOpenFlags) {
  struct RestoreSerializedGuard {
    ~RestoreSerializedGuard() {
      (void)sqlite3_shutdown();
      (void)sqlite3_config(SQLITE_CONFIG_SERIALIZED);
      (void)sqlite3_initialize();
    }
  } restore_guard;

  EXPECT_EQ(sqlite3_threadsafe(), 1);

  // Null mutex handles follow SQLite no-op rules.
  sqlite3_mutex_enter(nullptr);
  EXPECT_EQ(sqlite3_mutex_try(nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_mutex_held(nullptr), 1);
  EXPECT_EQ(sqlite3_mutex_notheld(nullptr), 1);
  sqlite3_mutex_leave(nullptr);
  sqlite3_mutex_free(nullptr);

  // Recursive mutex supports nested enter/leave and reports held/notheld accurately.
  sqlite3_mutex* rec = sqlite3_mutex_alloc(SQLITE_MUTEX_RECURSIVE);
  ASSERT_NE(rec, nullptr);
  EXPECT_EQ(sqlite3_mutex_held(rec), 0);
  EXPECT_EQ(sqlite3_mutex_notheld(rec), 1);
  sqlite3_mutex_enter(rec);
  EXPECT_EQ(sqlite3_mutex_held(rec), 1);
  EXPECT_EQ(sqlite3_mutex_notheld(rec), 0);
  EXPECT_EQ(sqlite3_mutex_try(rec), SQLITE_OK);
  sqlite3_mutex_leave(rec);
  EXPECT_EQ(sqlite3_mutex_held(rec), 1);
  sqlite3_mutex_leave(rec);
  EXPECT_EQ(sqlite3_mutex_held(rec), 0);
  sqlite3_mutex_free(rec);

  // Fast (non-recursive) mutex returns SQLITE_BUSY on same-thread try_lock.
  sqlite3_mutex* fast = sqlite3_mutex_alloc(SQLITE_MUTEX_FAST);
  ASSERT_NE(fast, nullptr);
  sqlite3_mutex_enter(fast);
  EXPECT_EQ(sqlite3_mutex_try(fast), SQLITE_BUSY);
  sqlite3_mutex_leave(fast);
  sqlite3_mutex_free(fast);

  // Static mutexes return stable singleton pointers and survive free().
  sqlite3_mutex* st1 = sqlite3_mutex_alloc(SQLITE_MUTEX_STATIC_MAIN);
  sqlite3_mutex* st2 = sqlite3_mutex_alloc(SQLITE_MUTEX_STATIC_MAIN);
  ASSERT_NE(st1, nullptr);
  EXPECT_EQ(st1, st2);
  sqlite3_mutex_free(st1);

  // Default serialized mode equips connections with a mutex unless NOMUTEX is requested.
  sqlite3* db_default = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db_default), SQLITE_OK);
  EXPECT_NE(sqlite3_db_mutex(db_default), nullptr);
  ASSERT_EQ(sqlite3_close(db_default), SQLITE_OK);

  sqlite3* db_nomutex = nullptr;
  ASSERT_EQ(
      sqlite3_open_v2(":memory:", &db_nomutex,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr),
      SQLITE_OK);
  EXPECT_EQ(sqlite3_db_mutex(db_nomutex), nullptr);
  ASSERT_EQ(sqlite3_close(db_nomutex), SQLITE_OK);

  // sqlite3_config fails with SQLITE_MISUSE while initialized, succeeds after shutdown.
  EXPECT_EQ(sqlite3_config(SQLITE_CONFIG_MULTITHREAD), SQLITE_MISUSE);
  ASSERT_EQ(sqlite3_shutdown(), SQLITE_OK);
  ASSERT_EQ(sqlite3_config(SQLITE_CONFIG_MULTITHREAD), SQLITE_OK);

  sqlite3* db_mt_default = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db_mt_default), SQLITE_OK);
  EXPECT_EQ(sqlite3_db_mutex(db_mt_default), nullptr);
  ASSERT_EQ(sqlite3_close(db_mt_default), SQLITE_OK);

  sqlite3* db_mt_full = nullptr;
  ASSERT_EQ(
      sqlite3_open_v2(":memory:", &db_mt_full,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr),
      SQLITE_OK);
  EXPECT_NE(sqlite3_db_mutex(db_mt_full), nullptr);
  ASSERT_EQ(sqlite3_close(db_mt_full), SQLITE_OK);

  ASSERT_EQ(sqlite3_shutdown(), SQLITE_OK);
  ASSERT_EQ(sqlite3_config(SQLITE_CONFIG_SINGLETHREAD), SQLITE_OK);
  EXPECT_EQ(sqlite3_mutex_alloc(SQLITE_MUTEX_RECURSIVE), nullptr);
  sqlite3* db_st = nullptr;
  ASSERT_EQ(
      sqlite3_open_v2(":memory:", &db_st,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr),
      SQLITE_OK);
  EXPECT_EQ(sqlite3_db_mutex(db_st), nullptr);
  ASSERT_EQ(sqlite3_close(db_st), SQLITE_OK);
}

TEST(Sqlite3CApiTest, SerializedSingleConnectionConcurrentThreads) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_NE(sqlite3_db_mutex(db), nullptr);
  ASSERT_EQ(
      sqlite3_exec(db, "CREATE TABLE log(id INTEGER PRIMARY KEY AUTOINCREMENT, tid INT, v INT);",
                   nullptr, nullptr, nullptr),
      SQLITE_OK);

  constexpr int kThreads = 8;
  constexpr int kItersPerThread = 40;
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  workers.reserve(static_cast<std::size_t>(kThreads));
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([db, t, &failures]() {
      for (int i = 0; i < kItersPerThread; ++i) {
        // Atomic single-step INSERT statement + sqlite3_exec SELECT on the shared connection.
        sqlite3_stmt* ins = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT INTO log(tid, v) VALUES(?, ?);", -1, &ins, nullptr) !=
            SQLITE_OK) {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        if (sqlite3_bind_int(ins, 1, t) != SQLITE_OK || sqlite3_bind_int(ins, 2, i) != SQLITE_OK ||
            sqlite3_step(ins) != SQLITE_DONE || sqlite3_finalize(ins) != SQLITE_OK) {
          (void)sqlite3_finalize(ins);
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        if ((i % 5) == 0) {
          // Hold db_mutex across multi-step prepare -> step(ROW) -> column -> finalize so
          // another thread cannot interleave an INSERT while our SELECT holds an active snapshot.
          sqlite3_mutex* const mtx = sqlite3_db_mutex(db);
          sqlite3_mutex_enter(mtx);
          sqlite3_stmt* q = nullptr;
          bool ok = sqlite3_prepare_v2(db, "SELECT count(*) FROM log WHERE tid = ?;", -1, &q,
                                       nullptr) == SQLITE_OK;
          if (ok) {
            ok = sqlite3_bind_int(q, 1, t) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW &&
                 sqlite3_column_int64(q, 0) >= 1 && sqlite3_finalize(q) == SQLITE_OK;
          }
          sqlite3_mutex_leave(mtx);
          if (!ok) {
            failures.fetch_add(1, std::memory_order_relaxed);
            return;
          }
        }
        if ((i % 7) == 0) {
          // Concurrent sqlite3_exec holds db_mutex internally for its entire lifecycle.
          const std::string sql = "SELECT count(*) FROM log WHERE tid = " + std::to_string(t) + ";";
          if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
            failures.fetch_add(1, std::memory_order_relaxed);
            return;
          }
        }
      }
    });
  }
  for (std::thread& w : workers) {
    w.join();
  }
  EXPECT_EQ(failures.load(), 0);

  sqlite3_stmt* verify = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT count(*), sum(v) FROM log;", -1, &verify, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_step(verify), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int64(verify, 0), kThreads * kItersPerThread);
  const std::int64_t expected_sum =
      static_cast<std::int64_t>(kThreads) * (kItersPerThread * (kItersPerThread - 1) / 2);
  EXPECT_EQ(sqlite3_column_int64(verify, 1), expected_sum);
  ASSERT_EQ(sqlite3_finalize(verify), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, ConcurrentInterruptFromAnotherThread) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_NE(sqlite3_db_mutex(db), nullptr);

  std::atomic<bool> query_started{false};
  std::atomic<int> step_rc{SQLITE_OK};
  std::thread runner([db, &query_started, &step_rc]() {
    sqlite3_stmt* st = nullptr;
    const int prep = sqlite3_prepare_v2(
        db,
        "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 5000000) "
        "SELECT sum(x) FROM c;",
        -1, &st, nullptr);
    if (prep != SQLITE_OK) {
      step_rc.store(prep, std::memory_order_release);
      query_started.store(true, std::memory_order_release);
      return;
    }
    query_started.store(true, std::memory_order_release);
    step_rc.store(sqlite3_step(st), std::memory_order_release);
    (void)sqlite3_finalize(st);
  });

  while (!query_started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  // Must NOT deadlock waiting on db->mutex held by runner!
  sqlite3_interrupt(db);
  runner.join();

  EXPECT_EQ(step_rc.load(std::memory_order_acquire), SQLITE_INTERRUPT);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, MultiConnectionWalConcurrentReadersWritersAndCheckpoint) {
  TempDbPath temp{"wal_mt"};
  const std::string db_path = temp.path_str();

  {
    sqlite3* setup = nullptr;
    ASSERT_EQ(sqlite3_open(db_path.c_str(), &setup), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(setup,
                           "PRAGMA journal_mode=WAL;"
                           "CREATE TABLE kv(id INTEGER PRIMARY KEY, val INT);",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_close(setup), SQLITE_OK);
  }

  constexpr int kWrites = 80;
  constexpr int kReaders = 4;
  std::atomic<bool> writer_done{false};
  std::atomic<int> errors{0};

  std::thread writer([&]() {
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
      errors.fetch_add(1, std::memory_order_relaxed);
      writer_done.store(true, std::memory_order_release);
      return;
    }
    (void)sqlite3_busy_timeout(db, 5000);
    for (int i = 1; i <= kWrites; ++i) {
      const std::string sql = "INSERT INTO kv(id, val) VALUES(" + std::to_string(i) + ", " +
                              std::to_string(i * 10) + ");";
      if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
        errors.fetch_add(1, std::memory_order_relaxed);
        break;
      }
    }
    (void)sqlite3_close(db);
    writer_done.store(true, std::memory_order_release);
  });

  std::vector<std::thread> readers;
  readers.reserve(static_cast<std::size_t>(kReaders));
  for (int r = 0; r < kReaders; ++r) {
    readers.emplace_back([&]() {
      sqlite3* db = nullptr;
      if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
        errors.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      (void)sqlite3_busy_timeout(db, 5000);
      std::int64_t prev_cnt = 0;
      while (!writer_done.load(std::memory_order_acquire)) {
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT count(*), coalesce(sum(val), 0) FROM kv;", -1, &q,
                               nullptr) != SQLITE_OK) {
          errors.fetch_add(1, std::memory_order_relaxed);
          break;
        }
        const int rc = sqlite3_step(q);
        if (rc == SQLITE_ROW) {
          const std::int64_t cnt = sqlite3_column_int64(q, 0);
          const std::int64_t sum = sqlite3_column_int64(q, 1);
          if (cnt < prev_cnt || sum != cnt * (cnt + 1) * 5) {
            errors.fetch_add(1, std::memory_order_relaxed);
          }
          prev_cnt = cnt;
        } else {
          errors.fetch_add(1, std::memory_order_relaxed);
        }
        (void)sqlite3_finalize(q);
      }
      (void)sqlite3_close(db);
    });
  }

  std::thread checkpointer([&]() {
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
      errors.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    (void)sqlite3_busy_timeout(db, 5000);
    while (!writer_done.load(std::memory_order_acquire)) {
      int log_frames = 0;
      int ckpt_frames = 0;
      const int rc = sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_PASSIVE, &log_frames,
                                               &ckpt_frames);
      if (rc != SQLITE_OK && rc != SQLITE_BUSY) {
        errors.fetch_add(1, std::memory_order_relaxed);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    (void)sqlite3_close(db);
  });

  writer.join();
  for (std::thread& r : readers) {
    r.join();
  }
  checkpointer.join();

  EXPECT_EQ(errors.load(), 0);

  sqlite3* verify = nullptr;
  ASSERT_EQ(sqlite3_open(db_path.c_str(), &verify), SQLITE_OK);
  sqlite3_stmt* st = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(verify, "SELECT count(*), sum(val) FROM kv;", -1, &st, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int64(st, 0), kWrites);
  EXPECT_EQ(sqlite3_column_int64(st, 1), kWrites * (kWrites + 1) * 5);
  ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);

  ASSERT_EQ(sqlite3_prepare_v2(verify, "PRAGMA integrity_check;", -1, &st, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "ok");
  ASSERT_EQ(sqlite3_finalize(st), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(verify), SQLITE_OK);
}

TEST(CApiTest, ValueSubtypePropagationAndCapiContracts) {
  EXPECT_EQ(sqlite3_value_subtype(nullptr), 0U);
  sqlite3_result_subtype(nullptr, 42U);

  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);

  auto fn_get_sub = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_int(ctx, static_cast<int>(sqlite3_value_subtype(argv[0])));
  };
  auto fn_set_int = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_int(ctx, 42);
    sqlite3_result_subtype(ctx, static_cast<unsigned int>(sqlite3_value_int(argv[0])));
  };
  auto fn_set_real = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_double(ctx, 3.5);
    sqlite3_result_subtype(ctx, static_cast<unsigned int>(sqlite3_value_int(argv[0])));
  };
  auto fn_set_null = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_null(ctx);
    sqlite3_result_subtype(ctx, static_cast<unsigned int>(sqlite3_value_int(argv[0])));
  };
  auto fn_set_text = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_text(ctx, "hello", 5, SQLITE_TRANSIENT);
    sqlite3_result_subtype(ctx, static_cast<unsigned int>(sqlite3_value_int(argv[0])));
  };
  auto fn_set_blob = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    static constexpr char kBlob[2] = {'\x01', '\x02'};
    sqlite3_result_blob(ctx, kBlob, 2, SQLITE_STATIC);
    sqlite3_result_subtype(ctx, static_cast<unsigned int>(sqlite3_value_int(argv[0])));
  };
  auto fn_sub_then_text = [](sqlite3_context* ctx, int, sqlite3_value**) {
    sqlite3_result_subtype(ctx, 99U);
    sqlite3_result_text(ctx, "overwritten", -1, SQLITE_STATIC);
  };
  auto fn_echo_val = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    ASSERT_EQ(argc, 1);
    sqlite3_result_value(ctx, argv[0]);
  };
  auto agg_step = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    auto* acc = static_cast<unsigned int*>(sqlite3_aggregate_context(ctx, sizeof(unsigned int)));
    if (acc != nullptr && argc == 1) {
      *acc += sqlite3_value_subtype(argv[0]);
    }
  };
  auto agg_final = [](sqlite3_context* ctx) {
    const auto* acc = static_cast<const unsigned int*>(sqlite3_aggregate_context(ctx, 0));
    sqlite3_result_int(ctx, acc != nullptr ? static_cast<int>(*acc) : 0);
    sqlite3_result_subtype(ctx, 200U);
  };
  auto win_inverse = [](sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    auto* acc = static_cast<unsigned int*>(sqlite3_aggregate_context(ctx, sizeof(unsigned int)));
    if (acc != nullptr && argc == 1) {
      *acc -= sqlite3_value_subtype(argv[0]);
    }
  };
  auto win_value = [](sqlite3_context* ctx) {
    const auto* acc = static_cast<const unsigned int*>(sqlite3_aggregate_context(ctx, 0));
    sqlite3_result_int(ctx, acc != nullptr ? static_cast<int>(*acc) : 0);
    sqlite3_result_subtype(ctx, 201U);
  };

  ASSERT_EQ(sqlite3_create_function_v2(db, "get_sub", 1, SQLITE_UTF8 | SQLITE_SUBTYPE, nullptr,
                                       fn_get_sub, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "set_int", 1, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_set_int, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "set_real", 1, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_set_real, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "set_null", 1, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_set_null, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "set_text", 1, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_set_text, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "set_blob", 1, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_set_blob, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "sub_then_text", 0, SQLITE_UTF8 | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_sub_then_text, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "echo_val", 1,
                                       SQLITE_UTF8 | SQLITE_SUBTYPE | SQLITE_RESULT_SUBTYPE,
                                       nullptr, fn_echo_val, nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_function_v2(db, "sum_subs", 1,
                                       SQLITE_UTF8 | SQLITE_SUBTYPE | SQLITE_RESULT_SUBTYPE,
                                       nullptr, nullptr, agg_step, agg_final, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_create_window_function(
                db, "win_subs", 1, SQLITE_UTF8 | SQLITE_SUBTYPE | SQLITE_RESULT_SUBTYPE, nullptr,
                agg_step, agg_final, win_value, win_inverse, nullptr),
            SQLITE_OK);

  const auto query_int_and_col_sub = [&](const char* sql) -> std::pair<int, unsigned int> {
    sqlite3_stmt* st = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &st, nullptr), SQLITE_OK) << sql;
    EXPECT_EQ(sqlite3_step(st), SQLITE_ROW) << sql;
    const int iv = sqlite3_column_int(st, 0);
    const unsigned int sub = sqlite3_value_subtype(sqlite3_column_value(st, 0));
    EXPECT_EQ(sqlite3_finalize(st), SQLITE_OK);
    return {iv, sub};
  };

  // All 5 SQL types + 8-bit truncation (300 & 0xFF == 44) + result overwrite clearing subtype.
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_int(77))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_real(88))").first, 88);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_null(99))").first, 99);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_text(123))").first, 123);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_blob(255))").first, 255);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_text(300))").first, 44);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(sub_then_text())").first, 0);

  // Built-in JSON vs JSONB subtypes.
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(json('[1,2]'))").first, 74);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(jsonb('[1,2]'))").first, 0);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(json_extract('{\"a\":[1]}', '$.a'))").first, 74);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(jsonb_extract('{\"a\":[1]}', '$.a'))").first, 0);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub('{\"a\":1}' -> '$.a')").first, 74);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub('{\"a\":1}' ->> '$.a')").first, 0);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(json_quote('hi'))").first, 74);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(json_pretty('{}'))").first, 0);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(json_group_array(1))").first, 74);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(jsonb_group_array(1))").first, 0);

  // Column value subtype & sqlite3_result_value & SQL expression propagation.
  EXPECT_EQ(query_int_and_col_sub("SELECT set_text(77)").second, 77U);
  EXPECT_EQ(query_int_and_col_sub("SELECT json('[1,2]')").second, 74U);
  EXPECT_EQ(query_int_and_col_sub("SELECT jsonb('[1,2]')").second, 0U);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(echo_val(set_text(77)))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(COALESCE(NULL, set_text(77)))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(CASE WHEN 1 THEN set_text(77) END)").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(IFNULL(NULL, set_text(77)))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(IIF(1, set_text(77), 'x'))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(NULLIF(set_text(77), 'zzz'))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(CAST(set_text(77) AS TEXT))").first, 77);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(CAST(set_text(77) AS INTEGER))").first, 0);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(set_text(77) || '')").first, 0);

  // Custom aggregate & window functions with subtypes.
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE nums(n INT); INSERT INTO nums VALUES (10), (20), (30);",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(query_int_and_col_sub("SELECT sum_subs(set_int(n)) FROM nums"),
            (std::pair<int, unsigned int>{60, 200U}));
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(sum_subs(set_int(n))) FROM nums").first, 200);
  EXPECT_EQ(
      query_int_and_col_sub("SELECT win_subs(set_int(n)) OVER (ORDER BY n) FROM nums LIMIT 1"),
      (std::pair<int, unsigned int>{10, 201U}));

  // sqlite3_value_dup preserves subtype; sqlite3_bind_value strips subtype; table storage strips.
  sqlite3_stmt* s1 = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT set_text(77)", -1, &s1, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(s1), SQLITE_ROW);
  sqlite3_value* dup = sqlite3_value_dup(sqlite3_column_value(s1, 0));
  ASSERT_NE(dup, nullptr);
  EXPECT_EQ(sqlite3_value_subtype(dup), 77U);
  ASSERT_EQ(sqlite3_finalize(s1), SQLITE_OK);

  sqlite3_stmt* s2 = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT get_sub(?1), ?1", -1, &s2, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_value(s2, 1, dup), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(s2), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int(s2, 0), 0);
  EXPECT_EQ(sqlite3_value_subtype(sqlite3_column_value(s2, 1)), 0U);
  ASSERT_EQ(sqlite3_finalize(s2), SQLITE_OK);
  sqlite3_value_free(dup);

  ASSERT_EQ(
      sqlite3_exec(db, "CREATE TABLE stored(v TEXT); INSERT INTO stored VALUES (set_text(77));",
                   nullptr, nullptr, nullptr),
      SQLITE_OK);
  EXPECT_EQ(query_int_and_col_sub("SELECT get_sub(v) FROM stored").first, 0);

  // P0-7: sqlite3_reset() clears NULL-with-subtype registers cleanly across re-executions.
  sqlite3_stmt* reset_st = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT CASE WHEN ?1 THEN set_null(99) ELSE NULL END", -1,
                               &reset_st, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_int(reset_st, 1, 1), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(reset_st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_value_subtype(sqlite3_column_value(reset_st, 0)), 99U);
  ASSERT_EQ(sqlite3_reset(reset_st), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_int(reset_st, 1, 0), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(reset_st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_value_subtype(sqlite3_column_value(reset_st, 0)), 0U);
  ASSERT_EQ(sqlite3_finalize(reset_st), SQLITE_OK);

  // P1-1: Tight SQLITE_LIMIT_LENGTH uses exact JSONB header size, not worst-case 9 bytes.
  const int prev_limit = sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 10);
  sqlite3_stmt* lim_st = nullptr;
  ASSERT_EQ(
      sqlite3_prepare_v2(db, "SELECT hex(jsonb_group_array(1)), hex(jsonb_group_object('a', 1))",
                         -1, &lim_st, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_step(lim_st), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(lim_st, 0)), "2B1331");
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(lim_st, 1)), "4C17611331");
  ASSERT_EQ(sqlite3_finalize(lim_st), SQLITE_OK);
  sqlite3_limit(db, SQLITE_LIMIT_LENGTH, prev_limit);

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
}

TEST(Sqlite3CApiTest, CachedRowPointerAndContendedMutexSemantics) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TABLE r(id INTEGER PRIMARY KEY, i INT, f REAL, t TEXT, n INT, "
                         "               b BLOB);"
                         "INSERT INTO r VALUES (1, 12345, 2.5, '42', NULL, X'616263'), "
                         "                     (2, -7, 3.75, '3.5', 99, X'');",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);

  // 1. Cached row fast path, slow coercion paths, out-of-bounds, DONE & Reset invalidation.
  sqlite3_stmt* st = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT i, f, t, n, b FROM r ORDER BY id;", -1, &st, nullptr),
            SQLITE_OK);
  // Before first step: no active row.
  EXPECT_EQ(sqlite3_data_count(st), 0);
  EXPECT_EQ(sqlite3_column_type(st, 0), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_int64(st, 0), 0);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 1), 0.0);
  EXPECT_EQ(sqlite3_column_bytes(st, 2), 0);
  EXPECT_EQ(sqlite3_column_text(st, 2), nullptr);

  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_data_count(st), 5);
  // Fast paths on native types (including BLOB bytes fast path + BLOB->text slow path).
  EXPECT_EQ(sqlite3_column_type(st, 0), SQLITE_INTEGER);
  EXPECT_EQ(sqlite3_column_int64(st, 0), 12345);
  EXPECT_EQ(sqlite3_column_type(st, 1), SQLITE_FLOAT);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 1), 2.5);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 0), 12345.0);
  EXPECT_EQ(sqlite3_column_type(st, 2), SQLITE_TEXT);
  EXPECT_EQ(sqlite3_column_bytes(st, 2), 2);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 2)), "42");
  EXPECT_EQ(sqlite3_column_type(st, 3), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_int64(st, 3), 0);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 3), 0.0);
  EXPECT_EQ(sqlite3_column_bytes(st, 3), 0);
  EXPECT_EQ(sqlite3_column_text(st, 3), nullptr);
  EXPECT_EQ(sqlite3_column_type(st, 4), SQLITE_BLOB);
  EXPECT_EQ(sqlite3_column_bytes(st, 4), 3);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 4)), "abc");
  // Slow coercion paths (ColumnInt64Slow / ColumnDoubleSlow / ColumnBytesSlow / ColumnTextSlow).
  EXPECT_EQ(sqlite3_column_int64(st, 2), 42);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 2), 42.0);
  EXPECT_EQ(sqlite3_column_bytes(st, 0), 5);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "12345");
  // Out-of-bounds indices.
  EXPECT_EQ(sqlite3_column_type(st, -1), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_type(st, 5), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_int64(st, 5), 0);
  EXPECT_EQ(sqlite3_column_text(st, 5), nullptr);

  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int64(st, 0), -7);
  EXPECT_DOUBLE_EQ(sqlite3_column_double(st, 2), 3.5);
  EXPECT_EQ(sqlite3_column_int64(st, 3), 99);

  ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
  // After DONE, cached row must be cleared.
  EXPECT_EQ(sqlite3_data_count(st), 0);
  EXPECT_EQ(sqlite3_column_type(st, 0), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_int64(st, 0), 0);
  EXPECT_EQ(sqlite3_column_text(st, 2), nullptr);

  // Re-step after Reset and verify mid-row Reset clears cached row.
  ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  EXPECT_EQ(sqlite3_data_count(st), 5);
  EXPECT_EQ(sqlite3_column_int64(st, 0), 12345);
  ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
  EXPECT_EQ(sqlite3_data_count(st), 0);
  EXPECT_EQ(sqlite3_column_type(st, 0), SQLITE_NULL);
  EXPECT_EQ(sqlite3_column_int64(st, 0), 0);

  // 2. Non-VM rows (PRAGMA / EXPLAIN) via cached row pointer.
  {
    sqlite3_stmt* ps = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "PRAGMA table_info(r);", -1, &ps, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(ps), SQLITE_ROW);
    EXPECT_EQ(sqlite3_data_count(ps), 6);
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(ps, 1)), "id");
    ASSERT_EQ(sqlite3_finalize(ps), SQLITE_OK);
  }

  // 3. Trace callback reading columns via cached row pointer during StepSlow, plus deferred
  // finalize during SQLITE_TRACE_ROW clearing cached row cleanly.
  std::vector<std::int64_t> traced_ids;
  ASSERT_EQ(sqlite3_trace_v2(
                db, SQLITE_TRACE_ROW,
                [](unsigned mask, void* ctx, void* p, void*) -> int {
                  if ((mask & SQLITE_TRACE_ROW) != 0U) {
                    auto* ids = static_cast<std::vector<std::int64_t>*>(ctx);
                    auto* s = static_cast<sqlite3_stmt*>(p);
                    ids->push_back(sqlite3_column_int64(s, 0));
                  }
                  return 0;
                },
                &traced_ids),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
  ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
  EXPECT_EQ(traced_ids, (std::vector<std::int64_t>{12345, -7}));
  ASSERT_EQ(sqlite3_reset(st), SQLITE_OK);
  ASSERT_EQ(sqlite3_trace_v2(
                db, SQLITE_TRACE_ROW,
                [](unsigned mask, void*, void* p, void*) -> int {
                  if ((mask & SQLITE_TRACE_ROW) != 0U) {
                    (void)sqlite3_finalize(static_cast<sqlite3_stmt*>(p));
                  }
                  return 0;
                },
                nullptr),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_step(st), SQLITE_MISUSE);
  ASSERT_EQ(sqlite3_trace_v2(db, 0U, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

  // 4. Contended sqlite3_mutex::EnterContended() + cross-thread held/notheld + unbalanced leave.
  sqlite3_mutex* mtx = sqlite3_mutex_alloc(SQLITE_MUTEX_RECURSIVE);
  ASSERT_NE(mtx, nullptr);
  sqlite3_mutex_leave(mtx);  // Unbalanced leave on unheld mutex must be a safe no-op.
  sqlite3_mutex_enter(mtx);
  EXPECT_EQ(sqlite3_mutex_held(mtx), 1);
  std::atomic<bool> worker_waiting{false};
  std::atomic<bool> worker_acquired{false};
  std::atomic<int> worker_saw_held_before{1};
  std::atomic<int> worker_saw_held_after{0};
  std::thread waiter([&]() {
    worker_saw_held_before.store(sqlite3_mutex_held(mtx), std::memory_order_release);
    worker_waiting.store(true, std::memory_order_release);
    sqlite3_mutex_enter(mtx);  // Blocks in EnterContended() until main thread releases.
    worker_saw_held_after.store(sqlite3_mutex_held(mtx), std::memory_order_release);
    worker_acquired.store(true, std::memory_order_release);
    sqlite3_mutex_leave(mtx);
  });
  while (!worker_waiting.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  EXPECT_FALSE(worker_acquired.load(std::memory_order_acquire));
  sqlite3_mutex_leave(mtx);
  waiter.join();
  EXPECT_EQ(worker_saw_held_before.load(std::memory_order_acquire), 0);
  EXPECT_EQ(worker_saw_held_after.load(std::memory_order_acquire), 1);
  EXPECT_TRUE(worker_acquired.load(std::memory_order_acquire));
  EXPECT_EQ(sqlite3_mutex_held(mtx), 0);
  sqlite3_mutex_free(mtx);
}

TEST(CApiTest, AtomicRecursiveMutexContentionAndTryEnter) {
  // Non-recursive fast mutex must reject recursive sqlite3_mutex_try on the same thread.
  sqlite3_mutex* fast_mtx = sqlite3_mutex_alloc(SQLITE_MUTEX_FAST);
  ASSERT_NE(fast_mtx, nullptr);
  EXPECT_EQ(sqlite3_mutex_try(fast_mtx), SQLITE_OK);
  EXPECT_EQ(sqlite3_mutex_held(fast_mtx), 1);
  EXPECT_EQ(sqlite3_mutex_try(fast_mtx), SQLITE_BUSY);
  sqlite3_mutex_leave(fast_mtx);
  EXPECT_EQ(sqlite3_mutex_notheld(fast_mtx), 1);
  EXPECT_EQ(sqlite3_mutex_try(fast_mtx), SQLITE_OK);
  sqlite3_mutex_leave(fast_mtx);
  sqlite3_mutex_free(fast_mtx);

  // Multi-thread contention + recursive re-entry + immediate post-handoff free.
  constexpr int kThreads = 4;
  constexpr int kIters = 2500;
  sqlite3_mutex* rec_mtx = sqlite3_mutex_alloc(SQLITE_MUTEX_RECURSIVE);
  ASSERT_NE(rec_mtx, nullptr);
  int shared_counter = 0;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&]() {
      for (int i = 0; i < kIters; ++i) {
        sqlite3_mutex_enter(rec_mtx);
        if ((i % 4) == 0) {
          EXPECT_EQ(sqlite3_mutex_try(rec_mtx), SQLITE_OK);
          ++shared_counter;
          sqlite3_mutex_leave(rec_mtx);
        } else {
          ++shared_counter;
        }
        EXPECT_EQ(sqlite3_mutex_held(rec_mtx), 1);
        sqlite3_mutex_leave(rec_mtx);
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  EXPECT_EQ(shared_counter, kThreads * kIters);
  EXPECT_EQ(sqlite3_mutex_notheld(rec_mtx), 1);
  sqlite3_mutex_free(rec_mtx);

  // Handoff + immediate destruction under contention (verifies LeaveContended holds mutex
  // while signaling wait_cv so waiter cannot destroy mutex prematurely).
  for (int round = 0; round < 64; ++round) {
    sqlite3_mutex* handoff = sqlite3_mutex_alloc(SQLITE_MUTEX_RECURSIVE);
    ASSERT_NE(handoff, nullptr);
    sqlite3_mutex_enter(handoff);
    std::atomic<bool> started{false};
    std::thread destroyer([&]() {
      started.store(true, std::memory_order_release);
      sqlite3_mutex_enter(handoff);
      sqlite3_mutex_leave(handoff);
      sqlite3_mutex_free(handoff);
    });
    while (!started.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    sqlite3_mutex_leave(handoff);
    destroyer.join();
  }
}

TEST(CApiTest, FastBindAndResetEdgeCases) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(k INTEGER PRIMARY KEY, v INT, tag TEXT);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);

  // Overwriting a bound pointer via sqlite3_bind_int64 / sqlite3_bind_text must still invoke
  // the pointer destructor callback cleanly.
  sqlite3_stmt* stmt = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT ?1, ?2;", -1, &stmt, nullptr), SQLITE_OK);
  int destroyed_count = 0;
  const auto destroy_ptr = [](void* p) { ++(*static_cast<int*>(p)); };
  ASSERT_EQ(sqlite3_bind_pointer(stmt, 1, &destroyed_count, "test_ptr", destroy_ptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_pointer(stmt, 2, &destroyed_count, "test_ptr", destroy_ptr), SQLITE_OK);
  EXPECT_EQ(destroyed_count, 0);
  ASSERT_EQ(sqlite3_bind_int64(stmt, 1, 42), SQLITE_OK);
  EXPECT_EQ(destroyed_count, 1);
  ASSERT_EQ(sqlite3_bind_text(stmt, 2, "hello", 5, SQLITE_STATIC), SQLITE_OK);
  EXPECT_EQ(destroyed_count, 2);
  ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int64(stmt, 0), 42);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1)), "hello");
  ASSERT_EQ(sqlite3_reset(stmt), SQLITE_OK);

  // Dynamically lowering SQLITE_LIMIT_LENGTH after prepare must still be enforced by bind_text.
  const int prev_limit = sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 4);
  EXPECT_EQ(sqlite3_bind_text(stmt, 2, "12345", 5, SQLITE_STATIC), SQLITE_TOOBIG);
  EXPECT_EQ(sqlite3_bind_text(stmt, 2, "1234", 4, SQLITE_STATIC), SQLITE_OK);
  (void)sqlite3_limit(db, SQLITE_LIMIT_LENGTH, prev_limit);
  ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);

  // Mid-scan sqlite3_reset on a virtual table (pragma_table_info) must cleanly invoke slow path.
  sqlite3_stmt* vtab_stmt = nullptr;
  ASSERT_EQ(
      sqlite3_prepare_v2(db, "SELECT name FROM pragma_table_info('t');", -1, &vtab_stmt, nullptr),
      SQLITE_OK);
  ASSERT_EQ(sqlite3_step(vtab_stmt), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(vtab_stmt, 0)), "k");
  ASSERT_EQ(sqlite3_reset(vtab_stmt), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(vtab_stmt), SQLITE_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(vtab_stmt, 0)), "k");
  ASSERT_EQ(sqlite3_finalize(vtab_stmt), SQLITE_OK);

  // Mid-row sqlite3_reset when a VM register or cached column_values holds a pointer with a
  // re-entrant destructor (calling sqlite3_finalize + sqlite3_mutex_leave) must use ResetSlow.
  struct ReentrantPtrCtx {
    sqlite3* db = nullptr;
    sqlite3_stmt* stmt = nullptr;
    int destroyed = 0;
  };
  ReentrantPtrCtx rctx{.db = db, .stmt = nullptr, .destroyed = 0};
  const auto make_ptr_fn = [](sqlite3_context* ctx, int, sqlite3_value**) {
    auto* c = static_cast<ReentrantPtrCtx*>(sqlite3_user_data(ctx));
    sqlite3_result_pointer(ctx, c, "reentrant_ptr", [](void* p) {
      auto* rc = static_cast<ReentrantPtrCtx*>(p);
      ++rc->destroyed;
      if (rc->stmt != nullptr) {
        (void)sqlite3_finalize(rc->stmt);
        rc->stmt = nullptr;
      }
      sqlite3_mutex_leave(sqlite3_db_mutex(rc->db));
    });
  };
  ASSERT_EQ(sqlite3_create_function_v2(db, "make_reentrant_ptr", 0, SQLITE_UTF8, &rctx, make_ptr_fn,
                                       nullptr, nullptr, nullptr),
            SQLITE_OK);
  // Case A: Pointer held only in VM register (column_values empty).
  {
    sqlite3_stmt* ptr_stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT make_reentrant_ptr();", -1, &ptr_stmt, nullptr),
              SQLITE_OK);
    rctx.stmt = ptr_stmt;
    ASSERT_EQ(sqlite3_step(ptr_stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_reset(ptr_stmt), SQLITE_OK);
    EXPECT_EQ(rctx.destroyed, 1);
  }
  // Case B: Pointer also materialized in pStmt->column_values via sqlite3_column_value.
  {
    sqlite3_stmt* ptr_stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT make_reentrant_ptr();", -1, &ptr_stmt, nullptr),
              SQLITE_OK);
    rctx.stmt = ptr_stmt;
    ASSERT_EQ(sqlite3_step(ptr_stmt), SQLITE_ROW);
    ASSERT_NE(sqlite3_column_value(ptr_stmt, 0), nullptr);
    EXPECT_EQ(sqlite3_reset(ptr_stmt), SQLITE_OK);
    EXPECT_EQ(rctx.destroyed, 2);
  }

  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

  // Case C: Custom C-API VFS in WAL mode where xShmLock fires during mid-row sqlite3_reset
  // and re-entrantly invokes sqlite3_finalize + sqlite3_mutex_leave.
  struct ShmHookState {
    sqlite3_vfs* inner = nullptr;
    sqlite3* db = nullptr;
    sqlite3_stmt* stmt = nullptr;
    bool armed = false;
    int fired = 0;
  };
  struct ShmWrapFile {
    sqlite3_file base;
    sqlite3_file* inner;
    ShmHookState* state;
  };
  static const sqlite3_io_methods kShmWrapIo = {
      .iVersion = 2,
      .xClose = [](sqlite3_file* f) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        const int rc = wf->inner->pMethods->xClose(wf->inner);
        std::free(wf->inner);
        wf->inner = nullptr;
        return rc;
      },
      .xRead = [](sqlite3_file* f, void* p, int n, sqlite3_int64 off) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xRead(wf->inner, p, n, off);
      },
      .xWrite = [](sqlite3_file* f, const void* p, int n, sqlite3_int64 off) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xWrite(wf->inner, p, n, off);
      },
      .xTruncate = [](sqlite3_file* f, sqlite3_int64 sz) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xTruncate(wf->inner, sz);
      },
      .xSync = [](sqlite3_file* f, int fl) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xSync(wf->inner, fl);
      },
      .xFileSize = [](sqlite3_file* f, sqlite3_int64* sz) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xFileSize(wf->inner, sz);
      },
      .xLock = [](sqlite3_file* f, int lvl) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xLock(wf->inner, lvl);
      },
      .xUnlock = [](sqlite3_file* f, int lvl) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xUnlock(wf->inner, lvl);
      },
      .xCheckReservedLock = [](sqlite3_file* f, int* out) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xCheckReservedLock(wf->inner, out);
      },
      .xFileControl = [](sqlite3_file* f, int op, void* arg) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xFileControl(wf->inner, op, arg);
      },
      .xSectorSize = [](sqlite3_file* f) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xSectorSize(wf->inner);
      },
      .xDeviceCharacteristics = [](sqlite3_file* f) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xDeviceCharacteristics(wf->inner);
      },
      .xShmMap = [](sqlite3_file* f, int pg, int sz, int ext, void volatile** pp) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xShmMap(wf->inner, pg, sz, ext, pp);
      },
      .xShmLock = [](sqlite3_file* f, int off, int n, int fl) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        if (wf->state->armed && wf->state->stmt != nullptr) {
          wf->state->armed = false;
          ++wf->state->fired;
          sqlite3_stmt* s = wf->state->stmt;
          wf->state->stmt = nullptr;
          (void)sqlite3_finalize(s);
          sqlite3_mutex_leave(sqlite3_db_mutex(wf->state->db));
        }
        return wf->inner->pMethods->xShmLock(wf->inner, off, n, fl);
      },
      .xShmBarrier =
          [](sqlite3_file* f) {
            auto* wf = reinterpret_cast<ShmWrapFile*>(f);
            wf->inner->pMethods->xShmBarrier(wf->inner);
          },
      .xShmUnmap = [](sqlite3_file* f, int del) -> int {
        auto* wf = reinterpret_cast<ShmWrapFile*>(f);
        return wf->inner->pMethods->xShmUnmap(wf->inner, del);
      },
      .xFetch = nullptr,
      .xUnfetch = nullptr,
  };
  sqlite3_vfs* const default_vfs = sqlite3_vfs_find(nullptr);
  ASSERT_NE(default_vfs, nullptr);
  ShmHookState shm_state{.inner = default_vfs, .db = nullptr, .stmt = nullptr};
  sqlite3_vfs shm_vfs = *default_vfs;
  shm_vfs.szOsFile = static_cast<int>(sizeof(ShmWrapFile));
  shm_vfs.zName = "test_reentrant_shm_vfs";
  shm_vfs.pAppData = &shm_state;
  shm_vfs.xOpen = [](sqlite3_vfs* vfs, sqlite3_filename name, sqlite3_file* f, int flags,
                     int* out_flags) -> int {
    auto* st = static_cast<ShmHookState*>(vfs->pAppData);
    auto* wf = reinterpret_cast<ShmWrapFile*>(f);
    wf->base.pMethods = nullptr;
    wf->state = st;
    wf->inner =
        static_cast<sqlite3_file*>(std::calloc(1U, static_cast<std::size_t>(st->inner->szOsFile)));
    if (wf->inner == nullptr) {
      return SQLITE_NOMEM;
    }
    const int rc = st->inner->xOpen(st->inner, name, wf->inner, flags, out_flags);
    if (rc != SQLITE_OK) {
      std::free(wf->inner);
      wf->inner = nullptr;
      return rc;
    }
    wf->base.pMethods = &kShmWrapIo;
    return SQLITE_OK;
  };
  shm_vfs.xDelete = [](sqlite3_vfs* vfs, const char* name, int sync_dir) -> int {
    auto* st = static_cast<ShmHookState*>(vfs->pAppData);
    return st->inner->xDelete(st->inner, name, sync_dir);
  };
  shm_vfs.xAccess = [](sqlite3_vfs* vfs, const char* name, int flags, int* out) -> int {
    auto* st = static_cast<ShmHookState*>(vfs->pAppData);
    return st->inner->xAccess(st->inner, name, flags, out);
  };
  shm_vfs.xFullPathname = [](sqlite3_vfs* vfs, const char* name, int n, char* out) -> int {
    auto* st = static_cast<ShmHookState*>(vfs->pAppData);
    return st->inner->xFullPathname(st->inner, name, n, out);
  };
  ASSERT_EQ(sqlite3_vfs_register(&shm_vfs, 0), SQLITE_OK);
  {
    const TempDbPath wal_path{"wal_reentrant_shm_reset"};
    sqlite3* wal_db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(wal_path.path_str().c_str(), &wal_db,
                              SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, "test_reentrant_shm_vfs"),
              SQLITE_OK);
    shm_state.db = wal_db;
    ASSERT_EQ(sqlite3_exec(wal_db,
                           "PRAGMA journal_mode=WAL; CREATE TABLE wt(id INTEGER PRIMARY KEY, v "
                           "INT); INSERT INTO wt VALUES(1, 10), (2, 20);",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_stmt* ws = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(wal_db, "SELECT id, v FROM wt ORDER BY id;", -1, &ws, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(ws), SQLITE_ROW);
    shm_state.stmt = ws;
    shm_state.armed = true;
    EXPECT_EQ(sqlite3_reset(ws), SQLITE_OK);
    EXPECT_EQ(shm_state.fired, 1);
    ASSERT_EQ(sqlite3_close(wal_db), SQLITE_OK);
  }
  ASSERT_EQ(sqlite3_vfs_unregister(&shm_vfs), SQLITE_OK);
}
}  // namespace
