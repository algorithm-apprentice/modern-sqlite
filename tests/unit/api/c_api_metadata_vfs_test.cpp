#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"

namespace {

constexpr int kOpenRwc = static_cast<int>(static_cast<unsigned int>(SQLITE_OPEN_READWRITE) |
                                          static_cast<unsigned int>(SQLITE_OPEN_CREATE));
constexpr int kOpenRwcUri = static_cast<int>(static_cast<unsigned int>(SQLITE_OPEN_READWRITE) |
                                             static_cast<unsigned int>(SQLITE_OPEN_CREATE) |
                                             static_cast<unsigned int>(SQLITE_OPEN_URI));

class TempDir {
 public:
  explicit TempDir(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const auto id = counter.fetch_add(1U, std::memory_order_relaxed);
    path_ = std::filesystem::temp_directory_path() /
            ("modern_sqlite_c_api_meta_" + std::string{tag} + "_" + std::to_string(id));
    std::filesystem::remove_all(path_);
    std::filesystem::create_directories(path_);
  }

  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] std::string FilePath(std::string_view name) const {
    return (path_ / name).generic_string();
  }

 private:
  std::filesystem::path path_{};
};

struct DbCloser {
  void operator()(sqlite3* db) const noexcept {
    if (db != nullptr) {
      sqlite3_close(db);
    }
  }
};
using DbPtr = std::unique_ptr<sqlite3, DbCloser>;

struct StmtCloser {
  void operator()(sqlite3_stmt* stmt) const noexcept {
    if (stmt != nullptr) {
      sqlite3_finalize(stmt);
    }
  }
};
using StmtPtr = std::unique_ptr<sqlite3_stmt, StmtCloser>;

DbPtr OpenMemory() {
  sqlite3* raw = nullptr;
  EXPECT_EQ(sqlite3_open_v2(":memory:", &raw, kOpenRwc, nullptr), SQLITE_OK);
  return DbPtr{raw};
}

StmtPtr Prepare(sqlite3* db, const char* sql) {
  sqlite3_stmt* raw = nullptr;
  EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &raw, nullptr), SQLITE_OK)
      << "SQL failed: " << sql << " -> " << sqlite3_errmsg(db);
  return StmtPtr{raw};
}

void ExecOk(sqlite3* db, const char* sql) {
  char* err = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
  const std::string msg = err != nullptr ? err : "";
  sqlite3_free(err);
  ASSERT_EQ(rc, SQLITE_OK) << "SQL failed: " << sql << " -> " << msg;
}

std::string Utf16PtrToAscii(const void* ptr) {
  if (ptr == nullptr) {
    return "<null>";
  }
  const auto* u16 = static_cast<const char16_t*>(ptr);
  std::string out;
  while (*u16 != u'\0') {
    out.push_back(static_cast<char>(*u16));
    ++u16;
  }
  return out;
}

TEST(CApiColumnMetadataTest, OriginMetadataCoversAllQueryShapesAndUtf16) {
  EXPECT_EQ(sqlite3_compileoption_used("ENABLE_COLUMN_METADATA"), 1);

  const TempDir tmp{"origin"};
  const std::string aux_path = tmp.FilePath("aux.db");
  const DbPtr db = OpenMemory();
  ASSERT_NE(db, nullptr);

  const std::string setup =
      "CREATE TABLE t1(id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL COLLATE NOCASE, "
      "val REAL, raw);"
      "CREATE TABLE t2(k TEXT PRIMARY KEY, v INT) WITHOUT ROWID;"
      "CREATE TABLE t3(a TEXT, b INT);"
      "CREATE TEMP TABLE tt(x INT, y TEXT);"
      "CREATE VIEW v1 AS SELECT id AS vid, name, id + 1 AS plus1 FROM t1;"
      "CREATE VIEW v2 AS SELECT vid AS v2id, name FROM v1;"
      "CREATE VIRTUAL TABLE ft USING fts5(title, body);"
      "ATTACH DATABASE '" +
      aux_path +
      "' AS aux;"
      "CREATE TABLE aux.atbl(aid INTEGER PRIMARY KEY, aval TEXT NOT NULL);";
  ExecOk(db.get(), setup.c_str());

  // 1. Base table, alias, expression, parenthesized column, rowid aliases, and UTF-16 getters.
  {
    const StmtPtr st =
        Prepare(db.get(), "SELECT id, name AS n, (name), id + 1, rowid, _rowid_, oid, 42 FROM t1");
    ASSERT_NE(st, nullptr);
    ASSERT_EQ(sqlite3_column_count(st.get()), 8);

    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t1");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "id");
    EXPECT_EQ(Utf16PtrToAscii(sqlite3_column_database_name16(st.get(), 0)), "main");
    EXPECT_EQ(Utf16PtrToAscii(sqlite3_column_table_name16(st.get(), 0)), "t1");
    EXPECT_EQ(Utf16PtrToAscii(sqlite3_column_origin_name16(st.get(), 0)), "id");

    // Alias preserves original column name.
    EXPECT_STREQ(sqlite3_column_name(st.get(), 1), "n");
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 1), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 1), "t1");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 1), "name");

    // Parenthesized column reference preserves origin.
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 2), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 2), "t1");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 2), "name");

    // Computed expression & literal have NULL origin metadata.
    EXPECT_EQ(sqlite3_column_database_name(st.get(), 3), nullptr);
    EXPECT_EQ(sqlite3_column_table_name(st.get(), 3), nullptr);
    EXPECT_EQ(sqlite3_column_origin_name(st.get(), 3), nullptr);
    EXPECT_EQ(sqlite3_column_database_name16(st.get(), 3), nullptr);
    EXPECT_EQ(sqlite3_column_database_name(st.get(), 7), nullptr);

    // rowid/_rowid_/oid on IPK table resolve to the IPK column ("id").
    for (const int col : {4, 5, 6}) {
      EXPECT_STREQ(sqlite3_column_database_name(st.get(), col), "main");
      EXPECT_STREQ(sqlite3_column_table_name(st.get(), col), "t1");
      EXPECT_STREQ(sqlite3_column_origin_name(st.get(), col), "id");
    }

    // Out-of-bounds & null safety.
    EXPECT_EQ(sqlite3_column_database_name(st.get(), -1), nullptr);
    EXPECT_EQ(sqlite3_column_table_name(st.get(), 99), nullptr);
    EXPECT_EQ(sqlite3_column_origin_name(nullptr, 0), nullptr);
    EXPECT_EQ(sqlite3_column_origin_name16(nullptr, 0), nullptr);
  }

  // 2. Non-IPK rowid returns ("main", "t3", "rowid") (matching SQLite 3.54.1).
  {
    const StmtPtr st = Prepare(db.get(), "SELECT rowid, _rowid_, oid, a FROM t3");
    ASSERT_NE(st, nullptr);
    for (const int col : {0, 1, 2}) {
      EXPECT_STREQ(sqlite3_column_database_name(st.get(), col), "main");
      EXPECT_STREQ(sqlite3_column_table_name(st.get(), col), "t3");
      EXPECT_STREQ(sqlite3_column_origin_name(st.get(), col), "rowid");
    }
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 3), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 3), "t3");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 3), "a");
  }

  // 3. Views (including nested), CTEs, derived tables, compound SELECT, window functions, JOIN.
  {
    const StmtPtr st = Prepare(db.get(), "SELECT v2id, name FROM v2");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t1");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "id");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 1), "name");
  }
  {
    const StmtPtr st = Prepare(db.get(), "SELECT plus1 FROM v1");
    ASSERT_NE(st, nullptr);
    EXPECT_EQ(sqlite3_column_origin_name(st.get(), 0), nullptr);
  }
  {
    const StmtPtr st =
        Prepare(db.get(), "WITH c AS (SELECT id, name FROM t1) SELECT id, name FROM c");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t1");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "id");
  }
  {
    const StmtPtr st = Prepare(db.get(), "SELECT d.id, d.name FROM (SELECT id, name FROM t1) AS d");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t1");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 1), "name");
  }
  {
    const StmtPtr st = Prepare(db.get(), "SELECT id, name FROM t1 UNION ALL SELECT x, y FROM tt");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t1");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "id");
  }
  {
    const StmtPtr st = Prepare(db.get(), "SELECT id, SUM(val) OVER () FROM t1");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t1");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "id");
    EXPECT_EQ(sqlite3_column_origin_name(st.get(), 1), nullptr);
  }
  {
    const StmtPtr st =
        Prepare(db.get(), "SELECT t3.a, tt.x, atbl.aval FROM t3 JOIN tt JOIN aux.atbl");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t3");
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 1), "temp");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 1), "tt");
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 2), "aux");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 2), "atbl");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 2), "aval");
  }

  // 4. sqlite_master / sqlite_temp_master / aux.sqlite_master, FTS5 vtab, WITHOUT ROWID.
  {
    const StmtPtr st = Prepare(db.get(), "SELECT name FROM sqlite_master");
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "sqlite_master");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "name");
  }
  {
    const StmtPtr st = Prepare(db.get(), "SELECT name FROM sqlite_temp_master");
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "temp");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "sqlite_temp_master");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "name");
  }
  {
    const StmtPtr st = Prepare(db.get(), "SELECT name FROM aux.sqlite_master");
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "aux");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "sqlite_master");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "name");
  }
  {
    const StmtPtr st = Prepare(db.get(), "SELECT title, body FROM ft");
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "ft");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "title");
  }
  {
    const StmtPtr st = Prepare(db.get(), "SELECT k, v FROM t2");
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t2");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "k");
  }

  // 5. INSERT/UPDATE/DELETE ... RETURNING origin metadata (matching SQLite 3.54.1).
  {
    const StmtPtr st =
        Prepare(db.get(), "INSERT INTO t1(name, val) VALUES ('a', 1.0) RETURNING id, name, id + 1");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t1");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "id");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 1), "name");
    EXPECT_EQ(sqlite3_column_origin_name(st.get(), 2), nullptr);
  }
  {
    const StmtPtr st = Prepare(db.get(), "UPDATE t3 SET a = 'x' RETURNING a, b");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t3");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "a");
  }
  {
    const StmtPtr st = Prepare(db.get(), "DELETE FROM t3 RETURNING *");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t3");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "a");
  }
  {
    const StmtPtr st = Prepare(db.get(), "SELECT (SELECT id FROM t1)");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "t1");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "id");
  }
  {
    ExecOk(db.get(), "CREATE TABLE g(a INT, b INT GENERATED ALWAYS AS (a + 1) VIRTUAL);");
    const StmtPtr st = Prepare(db.get(), "SELECT b FROM g");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "main");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "g");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "b");
  }
  {
    const StmtPtr st = Prepare(
        db.get(),
        "WITH RECURSIVE r(x) AS (SELECT id FROM t1 UNION ALL SELECT x + 1 FROM r WHERE x < 2) "
        "SELECT x FROM r");
    ASSERT_NE(st, nullptr);
    EXPECT_EQ(sqlite3_column_database_name(st.get(), 0), nullptr);
    EXPECT_EQ(sqlite3_column_table_name(st.get(), 0), nullptr);
    EXPECT_EQ(sqlite3_column_origin_name(st.get(), 0), nullptr);
  }
  {
    const StmtPtr st =
        Prepare(db.get(), "SELECT id FROM t1 UNION SELECT x FROM tt ORDER BY 1 COLLATE NOCASE");
    ASSERT_NE(st, nullptr);
    EXPECT_STREQ(sqlite3_column_database_name(st.get(), 0), "temp");
    EXPECT_STREQ(sqlite3_column_table_name(st.get(), 0), "tt");
    EXPECT_STREQ(sqlite3_column_origin_name(st.get(), 0), "x");
  }
}

TEST(CApiColumnMetadataTest, TableColumnMetadataMatchesSqliteContract) {
  const TempDir tmp{"tcm"};
  const std::string aux_path = tmp.FilePath("aux.db");
  const DbPtr db = OpenMemory();
  ASSERT_NE(db, nullptr);

  const std::string setup =
      "CREATE TABLE t1(id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL COLLATE NOCASE, "
      "raw);"
      "CREATE TABLE t2(k1 INT, k2 TEXT, v INT, PRIMARY KEY(k1, k2)) WITHOUT ROWID;"
      "CREATE TABLE t3(a TEXT, b INT);"
      "CREATE TEMP TABLE tt(x INT);"
      "CREATE VIEW v1 AS SELECT id FROM t1;"
      "CREATE VIRTUAL TABLE ft USING fts5(title, body);"
      "ATTACH DATABASE '" +
      aux_path +
      "' AS aux;"
      "CREATE TABLE aux.atbl(aid INTEGER PRIMARY KEY, aval TEXT NOT NULL);";
  ExecOk(db.get(), setup.c_str());

  const char* dt = nullptr;
  const char* cs = nullptr;
  int nn = -1;
  int pk = -1;
  int ai = -1;

  // AUTOINCREMENT IPK column.
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t1", "id", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_STREQ(dt, "INTEGER");
  EXPECT_STREQ(cs, "BINARY");
  EXPECT_EQ(nn, 0);
  EXPECT_EQ(pk, 1);
  EXPECT_EQ(ai, 1);

  // NOT NULL + custom collation.
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t1", "name", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_STREQ(dt, "TEXT");
  EXPECT_STREQ(cs, "NOCASE");
  EXPECT_EQ(nn, 1);
  EXPECT_EQ(pk, 0);
  EXPECT_EQ(ai, 0);

  // Untyped column -> pzDataType == nullptr.
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t1", "raw", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_EQ(dt, nullptr);
  EXPECT_STREQ(cs, "BINARY");
  EXPECT_EQ(nn, 0);
  EXPECT_EQ(pk, 0);
  EXPECT_EQ(ai, 0);

  // zColumnName == NULL probes table existence and returns rowid metadata.
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t1", nullptr, &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_STREQ(dt, "INTEGER");
  EXPECT_STREQ(cs, "BINARY");
  EXPECT_EQ(nn, 0);
  EXPECT_EQ(pk, 1);
  EXPECT_EQ(ai, 0);

  // rowid on IPK table reflects AUTOINCREMENT, on non-IPK table returns INTEGER/BINARY/pk=1/ai=0.
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t1", "rowid", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_EQ(pk, 1);
  EXPECT_EQ(ai, 1);
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t3", "rowid", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_STREQ(dt, "INTEGER");
  EXPECT_EQ(pk, 1);
  EXPECT_EQ(ai, 0);

  // WITHOUT ROWID composite PK: nn=1, pk=1; rowid rejected; NULL column still succeeds.
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t2", "k1", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_EQ(nn, 1);
  EXPECT_EQ(pk, 1);
  EXPECT_EQ(ai, 0);
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t2", "rowid", &dt, &cs, &nn, &pk, &ai),
            SQLITE_ERROR);
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t2", nullptr, &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);

  // temp, attached, unqualified lookup, sqlite_master, and virtual table.
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "temp", "tt", "x", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_STREQ(dt, "INT");
  EXPECT_EQ(
      sqlite3_table_column_metadata(db.get(), nullptr, "atbl", "aval", &dt, &cs, &nn, &pk, &ai),
      SQLITE_OK);
  EXPECT_STREQ(dt, "TEXT");
  EXPECT_EQ(nn, 1);
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "sqlite_master", "rootpage", &dt, &cs,
                                          &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_STREQ(dt, "INT");
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "ft", "title", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);

  // Views, missing tables, missing columns, null pointers, empty schema name, and schema shadowing.
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "v1", "id", &dt, &cs, &nn, &pk, &ai),
            SQLITE_ERROR);
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "", "t1", "id", &dt, &cs, &nn, &pk, &ai),
            SQLITE_ERROR);
  ExecOk(db.get(), "CREATE TEMP VIEW t3 AS SELECT 1 AS a;");
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), nullptr, "t3", "a", &dt, &cs, &nn, &pk, &ai),
            SQLITE_ERROR);
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t3", "a", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_STREQ(dt, "TEXT");
  // Main view shadows attached table; main vtab takes precedence over attached table.
  ExecOk(db.get(),
         "CREATE TABLE aux.v1(id INTEGER PRIMARY KEY);"
         "CREATE TABLE aux.ft(aux_only INT);");
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), nullptr, "v1", "id", &dt, &cs, &nn, &pk, &ai),
            SQLITE_ERROR);
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "aux", "v1", "id", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK);
  EXPECT_EQ(
      sqlite3_table_column_metadata(db.get(), nullptr, "ft", "title", &dt, &cs, &nn, &pk, &ai),
      SQLITE_OK);
  EXPECT_EQ(
      sqlite3_table_column_metadata(db.get(), nullptr, "ft", "aux_only", &dt, &cs, &nn, &pk, &ai),
      SQLITE_ERROR);
  EXPECT_EQ(
      sqlite3_table_column_metadata(db.get(), "main", "missing", "id", &dt, &cs, &nn, &pk, &ai),
      SQLITE_ERROR);
  EXPECT_EQ(
      sqlite3_table_column_metadata(db.get(), "main", "t1", "missing", &dt, &cs, &nn, &pk, &ai),
      SQLITE_ERROR);
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", nullptr, "id", &dt, &cs, &nn, &pk, &ai),
            SQLITE_MISUSE);
  // Optional output pointers may be nullptr.
  EXPECT_EQ(sqlite3_table_column_metadata(db.get(), "main", "t1", "id", nullptr, nullptr, nullptr,
                                          nullptr, nullptr),
            SQLITE_OK);
}

TEST(CApiDriverStatusTest, StatusDbStatusStmtStatusHeapLimitsAndDiagnostics) {
  const TempDir tmp{"status"};
  const std::string db_path = tmp.FilePath("stat.db");
  const std::string aux_path = tmp.FilePath("aux.db");

  sqlite3* raw_db = nullptr;
  ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &raw_db, kOpenRwc, nullptr), SQLITE_OK);
  const DbPtr db{raw_db};

  // Global status + malloc tracking + highwater reset.
  sqlite3_int64 cur64 = 0;
  sqlite3_int64 hi64 = 0;
  ASSERT_EQ(sqlite3_status64(SQLITE_STATUS_MEMORY_USED, &cur64, &hi64, 0), SQLITE_OK);
  const sqlite3_int64 before_used = cur64;
  void* block = sqlite3_malloc64(8192U);
  ASSERT_NE(block, nullptr);
  ASSERT_EQ(sqlite3_status64(SQLITE_STATUS_MEMORY_USED, &cur64, &hi64, 0), SQLITE_OK);
  EXPECT_GE(cur64, before_used + 8192);
  EXPECT_GE(hi64, cur64);
  sqlite3_int64 cnt = 0;
  sqlite3_int64 cnt_hi = 0;
  ASSERT_EQ(sqlite3_status64(SQLITE_STATUS_MALLOC_COUNT, &cnt, &cnt_hi, 0), SQLITE_OK);
  EXPECT_GE(cnt, 1);
  sqlite3_int64 sz_cur = -1;
  sqlite3_int64 sz_max = 0;
  ASSERT_EQ(sqlite3_status64(SQLITE_STATUS_MALLOC_SIZE, &sz_cur, &sz_max, 0), SQLITE_OK);
  EXPECT_EQ(sz_cur, 0);
  EXPECT_GE(sz_max, 8192);
  sqlite3_free(block);

  int cur32 = 0;
  int hi32 = 0;
  EXPECT_EQ(sqlite3_status(SQLITE_STATUS_MEMORY_USED, &cur32, &hi32, 1), SQLITE_OK);
  // Resetting MEMORY_USED highwater must NOT clobber MALLOC_SIZE highwater.
  sz_max = 0;
  ASSERT_EQ(sqlite3_status64(SQLITE_STATUS_MALLOC_SIZE, &sz_cur, &sz_max, 0), SQLITE_OK);
  EXPECT_GE(sz_max, 8192);
  EXPECT_EQ(sqlite3_status(999, &cur32, &hi32, 0), SQLITE_MISUSE);
  EXPECT_EQ(sqlite3_status(SQLITE_STATUS_MEMORY_USED, nullptr, &hi32, 0), SQLITE_MISUSE);

  // Soft & hard heap limits with RAII restoration.
  struct HeapLimitResetGuard {
    ~HeapLimitResetGuard() {
      sqlite3_hard_heap_limit64(0);
      sqlite3_soft_heap_limit64(0);
    }
  };
  const HeapLimitResetGuard heap_guard;

  EXPECT_EQ(sqlite3_soft_heap_limit64(-1), 0);
  EXPECT_EQ(sqlite3_hard_heap_limit64(-1), 0);
  EXPECT_EQ(sqlite3_soft_heap_limit64(65536LL), 0);
  EXPECT_EQ(sqlite3_soft_heap_limit64(-1), 65536LL);
  EXPECT_EQ(sqlite3_hard_heap_limit64(16384LL), 0);
  // Hard limit clamps soft limit downward when smaller.
  EXPECT_EQ(sqlite3_soft_heap_limit64(-1), 16384LL);
  EXPECT_EQ(sqlite3_malloc64(32768ULL), nullptr);
  EXPECT_EQ(sqlite3_hard_heap_limit64(0), 16384LL);
  // Setting hard_heap_limit64(0) also resets soft_heap_limit64 to 0 (matching SQLite malloc.c).
  EXPECT_EQ(sqlite3_soft_heap_limit64(-1), 0);
  void* ok_after_reset = sqlite3_malloc64(32768ULL);
  EXPECT_NE(ok_after_reset, nullptr);
  sqlite3_free(ok_after_reset);

  // sqlite3_db_name across main, temp, and attached schemas.
  ExecOk(db.get(), ("ATTACH DATABASE '" + aux_path + "' AS aux;").c_str());
  EXPECT_STREQ(sqlite3_db_name(db.get(), 0), "main");
  EXPECT_STREQ(sqlite3_db_name(db.get(), 1), "temp");
  EXPECT_STREQ(sqlite3_db_name(db.get(), 2), "aux");
  EXPECT_EQ(sqlite3_db_name(db.get(), 3), nullptr);
  EXPECT_EQ(sqlite3_db_name(db.get(), -1), nullptr);

  // sqlite3_db_status (cache, schema, stmt, deferred FKs) & cacheflush / release_memory.
  ExecOk(db.get(),
         "PRAGMA foreign_keys = ON;"
         "CREATE TABLE parent(id INTEGER PRIMARY KEY);"
         "CREATE TABLE child(id INTEGER PRIMARY KEY, pid INT REFERENCES parent(id) DEFERRABLE "
         "INITIALLY DEFERRED);"
         "INSERT INTO parent VALUES (1);"
         "INSERT INTO child VALUES (1, 1);");
  int db_cur = 0;
  int db_hi = 0;
  EXPECT_EQ(sqlite3_db_status(db.get(), SQLITE_DBSTATUS_CACHE_USED, &db_cur, &db_hi, 0), SQLITE_OK);
  EXPECT_GT(db_cur, 0);
  EXPECT_EQ(sqlite3_db_status(db.get(), SQLITE_DBSTATUS_SCHEMA_USED, &db_cur, &db_hi, 0),
            SQLITE_OK);
  EXPECT_GT(db_cur, 0);
  EXPECT_EQ(sqlite3_db_status(db.get(), 999, &db_cur, &db_hi, 0), SQLITE_ERROR);
  EXPECT_EQ(sqlite3_db_status(db.get(), SQLITE_DBSTATUS_CACHE_USED, nullptr, &db_hi, 0),
            SQLITE_MISUSE);

  // Deferred FK counter while inside a transaction with an unresolved deferred violation.
  ExecOk(db.get(), "BEGIN; INSERT INTO child VALUES (2, 999);");
  EXPECT_EQ(sqlite3_db_status(db.get(), SQLITE_DBSTATUS_DEFERRED_FKS, &db_cur, &db_hi, 0),
            SQLITE_OK);
  EXPECT_EQ(db_cur, 1);
  ExecOk(db.get(), "ROLLBACK;");
  EXPECT_EQ(sqlite3_db_status(db.get(), SQLITE_DBSTATUS_DEFERRED_FKS, &db_cur, &db_hi, 0),
            SQLITE_OK);
  EXPECT_EQ(db_cur, 0);

  // sqlite3_stmt_status (VM_STEP, RUN, REPREPARE, MEMUSED) & STMT_USED.
  {
    const StmtPtr st = Prepare(db.get(), "SELECT id FROM parent");
    ASSERT_NE(st, nullptr);
    EXPECT_GT(sqlite3_stmt_status(st.get(), SQLITE_STMTSTATUS_MEMUSED, 0), 0);
    EXPECT_EQ(sqlite3_db_status(db.get(), SQLITE_DBSTATUS_STMT_USED, &db_cur, &db_hi, 0),
              SQLITE_OK);
    EXPECT_GT(db_cur, 0);

    EXPECT_EQ(sqlite3_step(st.get()), SQLITE_ROW);
    EXPECT_EQ(sqlite3_step(st.get()), SQLITE_DONE);
    EXPECT_EQ(sqlite3_stmt_status(st.get(), SQLITE_STMTSTATUS_RUN, 0), 1);
    EXPECT_EQ(sqlite3_stmt_status(st.get(), SQLITE_STMTSTATUS_VM_STEP, 0), 2);
    EXPECT_EQ(sqlite3_stmt_status(st.get(), SQLITE_STMTSTATUS_RUN, 1), 1);
    EXPECT_EQ(sqlite3_stmt_status(st.get(), SQLITE_STMTSTATUS_RUN, 0), 0);

    // Schema mutation triggers automatic reprepare on next step.
    sqlite3_reset(st.get());
    ExecOk(db.get(), "ALTER TABLE parent ADD COLUMN note TEXT;");
    EXPECT_EQ(sqlite3_step(st.get()), SQLITE_ROW);
    EXPECT_GE(sqlite3_stmt_status(st.get(), SQLITE_STMTSTATUS_REPREPARE, 0), 1);
    EXPECT_GE(sqlite3_stmt_status(st.get(), SQLITE_STMTSTATUS_REPREPARE, 1), 1);
    EXPECT_EQ(sqlite3_stmt_status(st.get(), SQLITE_STMTSTATUS_REPREPARE, 0), 0);
  }

  // Cache flush & release memory.
  EXPECT_EQ(sqlite3_db_cacheflush(db.get()), SQLITE_OK);
  EXPECT_EQ(sqlite3_db_release_memory(db.get()), SQLITE_OK);
  EXPECT_GE(sqlite3_release_memory(4096), 0);

  // Error offset, system_errno, randomness, normalized_sql, value_* helpers.
  {
    sqlite3_stmt* bad = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db.get(), "SELECT FROM parent", -1, &bad, nullptr), SQLITE_ERROR);
    EXPECT_EQ(bad, nullptr);
    EXPECT_EQ(sqlite3_error_offset(db.get()), 7);

    EXPECT_EQ(sqlite3_prepare_v2(db.get(), "SELECT no_such_col FROM parent", -1, &bad, nullptr),
              SQLITE_ERROR);
    EXPECT_EQ(sqlite3_error_offset(db.get()), 7);

    EXPECT_EQ(sqlite3_prepare_v2(db.get(), "SELECT 1 +", -1, &bad, nullptr), SQLITE_ERROR);
    EXPECT_EQ(sqlite3_error_offset(db.get()), -1);

    const StmtPtr ok_st =
        Prepare(db.get(), "/* comment */ SELECT  id,  'hello'  FROM  \"parent\"  -- tail\n");
    EXPECT_EQ(sqlite3_error_offset(db.get()), -1);
    EXPECT_EQ(sqlite3_error_offset(nullptr), -1);
    EXPECT_EQ(sqlite3_system_errno(db.get()), 0);
    EXPECT_EQ(sqlite3_system_errno(nullptr), 0);

    const char* norm = sqlite3_normalized_sql(ok_st.get());
    ASSERT_NE(norm, nullptr);
    EXPECT_STREQ(norm, "SELECT id, ? FROM \"parent\"");

    // Verify comment token separation, unterminated block comment, and backtick/bracket quotes.
    const StmtPtr norm_st1 = Prepare(db.get(), "SELECT/*c*/id/*c*/FROM/*c*/parent /*unterminated");
    ASSERT_NE(norm_st1, nullptr);
    EXPECT_STREQ(sqlite3_normalized_sql(norm_st1.get()), "SELECT id FROM parent");

    const StmtPtr norm_st2 = Prepare(db.get(), "SELECT `id` AS [it's] FROM parent");
    ASSERT_NE(norm_st2, nullptr);
    EXPECT_STREQ(sqlite3_normalized_sql(norm_st2.get()), "SELECT `id` AS [it's] FROM parent");

    EXPECT_EQ(sqlite3_step(ok_st.get()), SQLITE_ROW);
    sqlite3_value* val = sqlite3_column_value(ok_st.get(), 1);
    EXPECT_EQ(sqlite3_value_encoding(val), SQLITE_UTF8);
    EXPECT_EQ(sqlite3_value_frombind(val), 0);
    EXPECT_EQ(sqlite3_value_nochange(val), 0);
  }

  std::array<unsigned char, 32> rnd{};
  sqlite3_randomness(static_cast<int>(rnd.size()), rnd.data());
  EXPECT_TRUE(std::ranges::any_of(rnd, [](unsigned char b) { return b != 0U; }));
  sqlite3_randomness(0, nullptr);

  // sqlite3_file_control on default built-in VFS.
  char* vfs_name = nullptr;
  ASSERT_EQ(
      sqlite3_file_control(db.get(), "main", SQLITE_FCNTL_VFSNAME, static_cast<void*>(&vfs_name)),
      SQLITE_OK);
  ASSERT_NE(vfs_name, nullptr);
  EXPECT_GT(std::strlen(vfs_name), 0U);
  sqlite3_free(vfs_name);

  sqlite3_vfs* vfs_ptr = nullptr;
  ASSERT_EQ(sqlite3_file_control(db.get(), "main", SQLITE_FCNTL_VFS_POINTER,
                                 static_cast<void*>(&vfs_ptr)),
            SQLITE_OK);
  EXPECT_EQ(vfs_ptr, sqlite3_vfs_find(nullptr));

  std::uint32_t dv1 = 0U;
  ASSERT_EQ(sqlite3_file_control(db.get(), "main", SQLITE_FCNTL_DATA_VERSION, &dv1), SQLITE_OK);
  ExecOk(db.get(), "INSERT INTO parent(id) VALUES (2);");
  std::uint32_t dv2 = 0U;
  ASSERT_EQ(sqlite3_file_control(db.get(), "main", SQLITE_FCNTL_DATA_VERSION, &dv2), SQLITE_OK);
  EXPECT_GT(dv2, dv1);

  int lock_state = -1;
  EXPECT_EQ(sqlite3_file_control(db.get(), "main", SQLITE_FCNTL_LOCKSTATE, &lock_state), SQLITE_OK);
  EXPECT_GE(lock_state, SQLITE_LOCK_NONE);

  int has_moved = -1;
  EXPECT_EQ(sqlite3_file_control(db.get(), "main", SQLITE_FCNTL_HAS_MOVED, &has_moved), SQLITE_OK);
  EXPECT_EQ(has_moved, 0);

  EXPECT_EQ(sqlite3_file_control(db.get(), "main", 99999, nullptr), SQLITE_NOTFOUND);
  EXPECT_EQ(sqlite3_file_control(db.get(), "", SQLITE_FCNTL_HAS_MOVED, &has_moved), SQLITE_ERROR);
  EXPECT_EQ(sqlite3_file_control(db.get(), "no_such_db", SQLITE_FCNTL_HAS_MOVED, &has_moved),
            SQLITE_ERROR);
}

TEST(CApiUriFilenameTest, UriParametersAndFilenameHelpersMatchSqlite) {
  const TempDir tmp{"uri"};
  const std::string main_path = tmp.FilePath("u.db");
  const std::string aux_path = tmp.FilePath("aux.db");
  const std::string uri = "file:" + main_path +
                          "?foo=bar%20baz&flag=yes&off=false&num=42&hex=0x10&neghex=-0x10&pos=+7"
                          "&badnum=abc&empty=&bare&nul=ab%00cd#ignored_fragment";

  sqlite3* raw = nullptr;
  ASSERT_EQ(sqlite3_open_v2(uri.c_str(), &raw, kOpenRwcUri, nullptr), SQLITE_OK);
  const DbPtr db{raw};
  ExecOk(db.get(), ("ATTACH DATABASE '" + aux_path + "' AS aux;").c_str());

  const sqlite3_filename fn = sqlite3_db_filename(db.get(), "main");
  ASSERT_NE(fn, nullptr);
  EXPECT_STREQ(sqlite3_uri_parameter(fn, "foo"), "bar baz");
  EXPECT_STREQ(sqlite3_uri_parameter(fn, "empty"), "");
  EXPECT_STREQ(sqlite3_uri_parameter(fn, "bare"), "");
  EXPECT_STREQ(sqlite3_uri_parameter(fn, "nul"), "ab");
  EXPECT_EQ(sqlite3_uri_parameter(fn, "missing"), nullptr);

  EXPECT_EQ(sqlite3_uri_boolean(fn, "flag", 0), 1);
  EXPECT_EQ(sqlite3_uri_boolean(fn, "off", 1), 0);
  EXPECT_EQ(sqlite3_uri_boolean(fn, "missing", 1), 1);
  EXPECT_EQ(sqlite3_uri_boolean(fn, "missing", 0), 0);
  EXPECT_EQ(sqlite3_uri_boolean(fn, "empty", 1), 1);

  EXPECT_EQ(sqlite3_uri_int64(fn, "num", -1), 42);
  EXPECT_EQ(sqlite3_uri_int64(fn, "hex", -1), 16);
  EXPECT_EQ(sqlite3_uri_int64(fn, "neghex", -1), -16);
  EXPECT_EQ(sqlite3_uri_int64(fn, "pos", -1), 7);
  EXPECT_EQ(sqlite3_uri_int64(fn, "badnum", -7), -7);
  EXPECT_EQ(sqlite3_uri_int64(fn, "missing", 99), 99);

  EXPECT_STREQ(sqlite3_uri_key(fn, 0), "foo");
  EXPECT_STREQ(sqlite3_uri_key(fn, 1), "flag");
  EXPECT_STREQ(sqlite3_uri_key(fn, 2), "off");
  EXPECT_STREQ(sqlite3_uri_key(fn, 3), "num");
  EXPECT_STREQ(sqlite3_uri_key(fn, 4), "hex");
  EXPECT_STREQ(sqlite3_uri_key(fn, 5), "neghex");
  EXPECT_STREQ(sqlite3_uri_key(fn, 6), "pos");
  EXPECT_STREQ(sqlite3_uri_key(fn, 7), "badnum");
  EXPECT_STREQ(sqlite3_uri_key(fn, 8), "empty");
  EXPECT_STREQ(sqlite3_uri_key(fn, 9), "bare");
  EXPECT_STREQ(sqlite3_uri_key(fn, 10), "nul");
  EXPECT_EQ(sqlite3_uri_key(fn, 11), nullptr);
  EXPECT_EQ(sqlite3_uri_key(fn, -1), nullptr);

  const std::string base = sqlite3_filename_database(fn);
  EXPECT_STREQ(sqlite3_filename_journal(fn), (base + "-journal").c_str());
  EXPECT_STREQ(sqlite3_filename_wal(fn), (base + "-wal").c_str());

  // Attached database filename helpers.
  const sqlite3_filename aux_fn = sqlite3_db_filename(db.get(), "aux");
  ASSERT_NE(aux_fn, nullptr);
  const std::string aux_base = sqlite3_filename_database(aux_fn);
  EXPECT_STREQ(sqlite3_filename_journal(aux_fn), (aux_base + "-journal").c_str());
  EXPECT_STREQ(sqlite3_filename_wal(aux_fn), (aux_base + "-wal").c_str());

  // Memory DB returns "" for database/journal/wal, NULL returns NULL.
  const DbPtr mem = OpenMemory();
  const sqlite3_filename mem_fn = sqlite3_db_filename(mem.get(), "main");
  EXPECT_STREQ(sqlite3_filename_database(mem_fn), "");
  EXPECT_STREQ(sqlite3_filename_journal(mem_fn), "");
  EXPECT_STREQ(sqlite3_filename_wal(mem_fn), "");
  EXPECT_EQ(sqlite3_filename_database(nullptr), nullptr);
  EXPECT_EQ(sqlite3_filename_journal(nullptr), nullptr);
  EXPECT_EQ(sqlite3_filename_wal(nullptr), nullptr);
}

// ============================================================================
// Custom VFS #1: Logging/wrapper VFS delegating to built-in default sqlite3_vfs
// ============================================================================

struct LoggingVfsStats {
  sqlite3_vfs* inner = nullptr;
  std::atomic<int> opens{0};
  std::atomic<int> reads{0};
  std::atomic<int> writes{0};
  std::atomic<int> syncs{0};
  std::atomic<int> locks{0};
  std::atomic<int> unlocks{0};
  std::atomic<int> closes{0};
  std::atomic<int> deletes{0};
  std::atomic<int> accesses{0};
  std::atomic<int> full_paths{0};
  std::atomic<int> custom_fcntls{0};
  std::string observed_uri_opt{};
  std::string observed_uri_opt_at_close{};
  std::string observed_journal_uri_opt{};
  std::string observed_journal_db_name{};
  std::string observed_journal_j_name{};
  std::string observed_journal_w_name{};
};

constexpr int kCustomFcntlOpcode = 0x7001;

struct LoggingFile {
  sqlite3_file base;
  LoggingVfsStats* stats;
  sqlite3_file* inner;
  sqlite3_filename opened_name;
};

int LogClose(sqlite3_file* f) {
  auto* lf = reinterpret_cast<LoggingFile*>(f);
  lf->stats->closes.fetch_add(1, std::memory_order_relaxed);
  if (lf->opened_name != nullptr) {
    if (const char* opt = sqlite3_uri_parameter(lf->opened_name, "custom_opt"); opt != nullptr) {
      lf->stats->observed_uri_opt_at_close = opt;
    }
  }
  int rc = SQLITE_OK;
  if (lf->inner != nullptr && lf->inner->pMethods != nullptr) {
    rc = lf->inner->pMethods->xClose(lf->inner);
  }
  std::free(lf->inner);
  lf->inner = nullptr;
  return rc;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters,misc-const-correctness)
int LogRead(sqlite3_file* f, void* buf, int amt, sqlite3_int64 off) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  lf->stats->reads.fetch_add(1, std::memory_order_relaxed);
  return lf->inner->pMethods->xRead(lf->inner, buf, amt, off);
}

int LogWrite(sqlite3_file* f, const void* buf, int amt, sqlite3_int64 off) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  lf->stats->writes.fetch_add(1, std::memory_order_relaxed);
  return lf->inner->pMethods->xWrite(lf->inner, buf, amt, off);
}

int LogTruncate(sqlite3_file* f, sqlite3_int64 sz) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  return lf->inner->pMethods->xTruncate(lf->inner, sz);
}

int LogSync(sqlite3_file* f, int flags) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  lf->stats->syncs.fetch_add(1, std::memory_order_relaxed);
  return lf->inner->pMethods->xSync(lf->inner, flags);
}

int LogFileSize(sqlite3_file* f, sqlite3_int64* sz) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  return lf->inner->pMethods->xFileSize(lf->inner, sz);
}

int LogLock(sqlite3_file* f, int lock) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  lf->stats->locks.fetch_add(1, std::memory_order_relaxed);
  return lf->inner->pMethods->xLock(lf->inner, lock);
}

int LogUnlock(sqlite3_file* f, int lock) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  lf->stats->unlocks.fetch_add(1, std::memory_order_relaxed);
  return lf->inner->pMethods->xUnlock(lf->inner, lock);
}

int LogCheckReservedLock(sqlite3_file* f, int* out) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  return lf->inner->pMethods->xCheckReservedLock(lf->inner, out);
}

int LogFileControl(sqlite3_file* f, int op, void* arg) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  if (op == kCustomFcntlOpcode && arg != nullptr) {
    lf->stats->custom_fcntls.fetch_add(1, std::memory_order_relaxed);
    *static_cast<int*>(arg) = 12345;
    return SQLITE_OK;
  }
  if (op == SQLITE_FCNTL_VFSNAME && arg != nullptr) {
    auto** const pz = static_cast<char**>(arg);
    const int rc = lf->inner->pMethods->xFileControl(lf->inner, op, arg);
    if (rc == SQLITE_OK) {
      char* const inner_name = *pz;
      *pz = inner_name != nullptr ? sqlite3_mprintf("test_logging_vfs/%s", inner_name)
                                  : sqlite3_mprintf("test_logging_vfs");
      sqlite3_free(inner_name);
      return *pz != nullptr ? SQLITE_OK : SQLITE_NOMEM;
    }
    return rc;
  }
  return lf->inner->pMethods->xFileControl(lf->inner, op, arg);
}

int LogSectorSize(sqlite3_file* f) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  return lf->inner->pMethods->xSectorSize(lf->inner);
}

int LogDeviceCharacteristics(sqlite3_file* f) {
  const auto* lf = reinterpret_cast<const LoggingFile*>(f);
  return lf->inner->pMethods->xDeviceCharacteristics(lf->inner);
}
// NOLINTEND(bugprone-easily-swappable-parameters,misc-const-correctness)

const sqlite3_io_methods kLoggingIoMethods = {
    .iVersion = 1,
    .xClose = LogClose,
    .xRead = LogRead,
    .xWrite = LogWrite,
    .xTruncate = LogTruncate,
    .xSync = LogSync,
    .xFileSize = LogFileSize,
    .xLock = LogLock,
    .xUnlock = LogUnlock,
    .xCheckReservedLock = LogCheckReservedLock,
    .xFileControl = LogFileControl,
    .xSectorSize = LogSectorSize,
    .xDeviceCharacteristics = LogDeviceCharacteristics,
    .xShmMap = nullptr,
    .xShmLock = nullptr,
    .xShmBarrier = nullptr,
    .xShmUnmap = nullptr,
    .xFetch = nullptr,
    .xUnfetch = nullptr,
};

int LogVfsOpen(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
               sqlite3_filename zName, sqlite3_file* pFile, int flags, int* pOutFlags) {
  auto* stats = static_cast<LoggingVfsStats*>(pVfs->pAppData);
  stats->opens.fetch_add(1, std::memory_order_relaxed);
  if ((static_cast<unsigned int>(flags) & static_cast<unsigned int>(SQLITE_OPEN_MAIN_DB)) != 0U &&
      zName != nullptr) {
    if (const char* opt = sqlite3_uri_parameter(zName, "custom_opt"); opt != nullptr) {
      stats->observed_uri_opt = opt;
    }
  }
  if ((static_cast<unsigned int>(flags) & static_cast<unsigned int>(SQLITE_OPEN_MAIN_JOURNAL)) !=
          0U &&
      zName != nullptr) {
    if (const char* opt = sqlite3_uri_parameter(zName, "custom_opt"); opt != nullptr) {
      stats->observed_journal_uri_opt = opt;
    }
    if (const char* dbn = sqlite3_filename_database(zName); dbn != nullptr) {
      stats->observed_journal_db_name = dbn;
    }
    if (const char* jn = sqlite3_filename_journal(zName); jn != nullptr) {
      stats->observed_journal_j_name = jn;
    }
    if (const char* wn = sqlite3_filename_wal(zName); wn != nullptr) {
      stats->observed_journal_w_name = wn;
    }
  }
  auto* lf = reinterpret_cast<LoggingFile*>(pFile);
  lf->base.pMethods = nullptr;
  lf->stats = stats;
  lf->opened_name = zName;
  lf->inner =
      static_cast<sqlite3_file*>(std::calloc(1U, static_cast<std::size_t>(stats->inner->szOsFile)));
  if (lf->inner == nullptr) {
    return SQLITE_NOMEM;
  }
  const int rc = stats->inner->xOpen(stats->inner, zName, lf->inner, flags, pOutFlags);
  if (rc != SQLITE_OK) {
    std::free(lf->inner);
    lf->inner = nullptr;
    return rc;
  }
  lf->base.pMethods = &kLoggingIoMethods;
  return SQLITE_OK;
}

int LogVfsDelete(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
                 const char* zName, int syncDir) {
  auto* stats = static_cast<LoggingVfsStats*>(pVfs->pAppData);
  stats->deletes.fetch_add(1, std::memory_order_relaxed);
  return stats->inner->xDelete(stats->inner, zName, syncDir);
}

int LogVfsAccess(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
                 const char* zName, int flags, int* pResOut) {
  auto* stats = static_cast<LoggingVfsStats*>(pVfs->pAppData);
  stats->accesses.fetch_add(1, std::memory_order_relaxed);
  return stats->inner->xAccess(stats->inner, zName, flags, pResOut);
}

int LogVfsFullPathname(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
                       const char* zName, int nOut, char* zOut) {
  auto* stats = static_cast<LoggingVfsStats*>(pVfs->pAppData);
  stats->full_paths.fetch_add(1, std::memory_order_relaxed);
  return stats->inner->xFullPathname(stats->inner, zName, nOut, zOut);
}

int LogVfsRandomness(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
                     int nByte, char* zOut) {
  const auto* stats = static_cast<const LoggingVfsStats*>(pVfs->pAppData);
  return stats->inner->xRandomness(stats->inner, nByte, zOut);
}

int LogVfsSleep(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
                int us) {
  const auto* stats = static_cast<const LoggingVfsStats*>(pVfs->pAppData);
  return stats->inner->xSleep(stats->inner, us);
}

int LogVfsCurrentTime(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
                      double* prNow) {
  const auto* stats = static_cast<const LoggingVfsStats*>(pVfs->pAppData);
  return stats->inner->xCurrentTime(stats->inner, prNow);
}

int LogVfsGetLastError(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
                       int nBuf, char* zBuf) {
  const auto* stats = static_cast<const LoggingVfsStats*>(pVfs->pAppData);
  return stats->inner->xGetLastError(stats->inner, nBuf, zBuf);
}

int LogVfsCurrentTimeInt64(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
                           sqlite3_int64* piNow) {
  const auto* stats = static_cast<const LoggingVfsStats*>(pVfs->pAppData);
  return stats->inner->xCurrentTimeInt64(stats->inner, piNow);
}

TEST(CApiVfsTest, WrapperLoggingVfsRegistrationUriAndFileControl) {
  sqlite3_vfs* dflt = sqlite3_vfs_find(nullptr);
  ASSERT_NE(dflt, nullptr);
  EXPECT_NE(dflt->zName, nullptr);
  EXPECT_EQ(sqlite3_vfs_find(dflt->zName), dflt);
  EXPECT_EQ(sqlite3_vfs_find("no_such_vfs_xyz"), nullptr);

  // Validation of bad sqlite3_vfs_register arguments.
  EXPECT_EQ(sqlite3_vfs_register(nullptr, 0), SQLITE_MISUSE);
  sqlite3_vfs invalid_vfs{};
  EXPECT_EQ(sqlite3_vfs_register(&invalid_vfs, 0), SQLITE_MISUSE);

  LoggingVfsStats stats{};
  stats.inner = dflt;
  sqlite3_vfs log_vfs{};
  log_vfs.iVersion = 2;
  log_vfs.szOsFile = static_cast<int>(sizeof(LoggingFile));
  log_vfs.mxPathname = dflt->mxPathname;
  log_vfs.zName = "test_logging_vfs";
  log_vfs.pAppData = &stats;
  log_vfs.xOpen = LogVfsOpen;
  log_vfs.xDelete = LogVfsDelete;
  log_vfs.xAccess = LogVfsAccess;
  log_vfs.xFullPathname = LogVfsFullPathname;
  log_vfs.xRandomness = LogVfsRandomness;
  log_vfs.xSleep = LogVfsSleep;
  log_vfs.xCurrentTime = LogVfsCurrentTime;
  log_vfs.xGetLastError = LogVfsGetLastError;
  log_vfs.xCurrentTimeInt64 = LogVfsCurrentTimeInt64;

  struct UnregGuard {
    sqlite3_vfs* vfs;
    ~UnregGuard() { sqlite3_vfs_unregister(vfs); }
  };
  const UnregGuard guard{&log_vfs};

  ASSERT_EQ(sqlite3_vfs_register(&log_vfs, 0), SQLITE_OK);
  EXPECT_EQ(sqlite3_vfs_find("test_logging_vfs"), &log_vfs);
  EXPECT_EQ(sqlite3_vfs_find(nullptr), dflt);

  const TempDir tmp{"log_vfs"};
  const std::string db_path = tmp.FilePath("logged.db");
  const std::string uri = "file:" + db_path + "?vfs=test_logging_vfs&custom_opt=hello_vfs";

  {
    sqlite3* raw = nullptr;
    // URI ?vfs= must take precedence over the explicit zVfs parameter (dflt->zName).
    ASSERT_EQ(sqlite3_open_v2(uri.c_str(), &raw, kOpenRwcUri, dflt->zName), SQLITE_OK);
    const DbPtr db{raw};

    // URI parameter was readable inside custom VFS xOpen!
    EXPECT_EQ(stats.observed_uri_opt, "hello_vfs");

    // Verify SQLITE_FCNTL_VFSNAME (shim-chained), VFS_POINTER, FILE_POINTER, and custom opcode.
    char* vname = nullptr;
    ASSERT_EQ(
        sqlite3_file_control(db.get(), "main", SQLITE_FCNTL_VFSNAME, static_cast<void*>(&vname)),
        SQLITE_OK);
    const std::string expected_vname = std::string{"test_logging_vfs/"} + dflt->zName;
    EXPECT_STREQ(vname, expected_vname.c_str());
    sqlite3_free(vname);

    sqlite3_vfs* vp = nullptr;
    ASSERT_EQ(
        sqlite3_file_control(db.get(), "main", SQLITE_FCNTL_VFS_POINTER, static_cast<void*>(&vp)),
        SQLITE_OK);
    EXPECT_EQ(vp, &log_vfs);

    sqlite3_file* fp = nullptr;
    ASSERT_EQ(
        sqlite3_file_control(db.get(), "main", SQLITE_FCNTL_FILE_POINTER, static_cast<void*>(&fp)),
        SQLITE_OK);
    EXPECT_NE(fp, nullptr);

    int custom_out = 0;
    ASSERT_EQ(sqlite3_file_control(db.get(), "main", kCustomFcntlOpcode, &custom_out), SQLITE_OK);
    EXPECT_EQ(custom_out, 12345);
    EXPECT_EQ(stats.custom_fcntls.load(), 1);

    ExecOk(db.get(), "CREATE TABLE kv(k INT PRIMARY KEY, v TEXT);");
    ExecOk(db.get(), "INSERT INTO kv VALUES (1, 'one'), (2, 'two');");

    // Verify journal xOpen saw main DB URI params and proper
    // sqlite3_filename_{database,journal,wal}.
    EXPECT_EQ(stats.observed_journal_uri_opt, "hello_vfs");
    EXPECT_FALSE(stats.observed_journal_db_name.empty());
    EXPECT_FALSE(stats.observed_journal_db_name.ends_with("-journal"));
    EXPECT_EQ(stats.observed_journal_j_name, stats.observed_journal_db_name + "-journal");
    EXPECT_EQ(stats.observed_journal_w_name, stats.observed_journal_db_name + "-wal");
  }

  // Verify BuiltinShmLock bounds and flag validation (no uint8_t truncation bypass).
  {
    auto* raw_builtin =
        static_cast<sqlite3_file*>(std::calloc(1U, static_cast<std::size_t>(dflt->szOsFile)));
    ASSERT_NE(raw_builtin, nullptr);
    int out_flags = 0;
    ASSERT_EQ(dflt->xOpen(dflt, db_path.c_str(), raw_builtin,
                          static_cast<int>(static_cast<unsigned int>(SQLITE_OPEN_READWRITE) |
                                           static_cast<unsigned int>(SQLITE_OPEN_MAIN_DB)),
                          &out_flags),
              SQLITE_OK);
    ASSERT_NE(raw_builtin->pMethods, nullptr);
    ASSERT_NE(raw_builtin->pMethods->xShmLock, nullptr);
    const int valid_lock_flags = static_cast<int>(static_cast<unsigned int>(SQLITE_SHM_LOCK) |
                                                  static_cast<unsigned int>(SQLITE_SHM_EXCLUSIVE));
    EXPECT_EQ(raw_builtin->pMethods->xShmLock(raw_builtin, 256, 1, valid_lock_flags),
              SQLITE_IOERR_SHMLOCK);
    EXPECT_EQ(raw_builtin->pMethods->xShmLock(raw_builtin, 0, 1, 0), SQLITE_IOERR_SHMLOCK);
    EXPECT_EQ(raw_builtin->pMethods->xShmLock(
                  raw_builtin, 0, 1,
                  static_cast<int>(static_cast<unsigned int>(SQLITE_SHM_LOCK) |
                                   static_cast<unsigned int>(SQLITE_SHM_UNLOCK) |
                                   static_cast<unsigned int>(SQLITE_SHM_SHARED))),
              SQLITE_IOERR_SHMLOCK);
    EXPECT_EQ(raw_builtin->pMethods->xClose(raw_builtin), SQLITE_OK);
    std::free(raw_builtin);
  }

  EXPECT_GT(stats.opens.load(), 0);
  EXPECT_GT(stats.writes.load(), 0);
  EXPECT_GT(stats.syncs.load(), 0);
  EXPECT_GT(stats.locks.load(), 0);
  EXPECT_GT(stats.unlocks.load(), 0);
  EXPECT_GT(stats.closes.load(), 0);
  EXPECT_EQ(stats.observed_uri_opt_at_close, "hello_vfs");
  EXPECT_GT(stats.full_paths.load(), 0);

  // Re-register as default VFS (makeDflt=1), open without explicit zVfs, read back rows.
  ASSERT_EQ(sqlite3_vfs_register(&log_vfs, 1), SQLITE_OK);
  EXPECT_EQ(sqlite3_vfs_find(nullptr), &log_vfs);
  const int opens_before = stats.opens.load();
  {
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
    const DbPtr db{raw};
    const StmtPtr st = Prepare(db.get(), "SELECT COUNT(*), SUM(k) FROM kv");
    ASSERT_EQ(sqlite3_step(st.get()), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(st.get(), 0), 2);
    EXPECT_EQ(sqlite3_column_int(st.get(), 1), 3);
  }
  EXPECT_GT(stats.opens.load(), opens_before);
  EXPECT_GT(stats.reads.load(), 0);

  ASSERT_EQ(sqlite3_vfs_unregister(&log_vfs), SQLITE_OK);
  EXPECT_EQ(sqlite3_vfs_find("test_logging_vfs"), nullptr);
  EXPECT_EQ(sqlite3_vfs_find(nullptr), dflt);
}

// ============================================================================
// Custom VFS #2: Completely standalone RAM sqlite3_vfs (zero OS file I/O)
// ============================================================================

struct RamStore {
  std::mutex mutex{};
  std::map<std::string, std::vector<unsigned char>> files{};
};

struct RamFile {
  sqlite3_file base;
  RamStore* store;
  std::string* name;
  bool delete_on_close;
};

int RamClose(sqlite3_file* f) {
  auto* rf = reinterpret_cast<RamFile*>(f);
  if (rf->delete_on_close && rf->name != nullptr) {
    const std::scoped_lock lock{rf->store->mutex};
    rf->store->files.erase(*rf->name);
  }
  delete rf->name;
  rf->name = nullptr;
  return SQLITE_OK;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters,misc-const-correctness)
int RamRead(sqlite3_file* f, void* buf, int amt, sqlite3_int64 off) {
  const auto* rf = reinterpret_cast<const RamFile*>(f);
  const std::scoped_lock lock{rf->store->mutex};
  const auto& data = rf->store->files[*rf->name];
  const auto start = static_cast<std::size_t>(off);
  const auto want = static_cast<std::size_t>(amt);
  if (start >= data.size()) {
    std::memset(buf, 0, want);
    return SQLITE_IOERR_SHORT_READ;
  }
  const std::size_t avail = std::min(want, data.size() - start);
  std::memcpy(buf, data.data() + start, avail);
  if (avail < want) {
    std::memset(static_cast<unsigned char*>(buf) + avail, 0, want - avail);
    return SQLITE_IOERR_SHORT_READ;
  }
  return SQLITE_OK;
}

int RamWrite(sqlite3_file* f, const void* buf, int amt, sqlite3_int64 off) {
  const auto* rf = reinterpret_cast<const RamFile*>(f);
  const std::scoped_lock lock{rf->store->mutex};
  auto& data = rf->store->files[*rf->name];
  const auto start = static_cast<std::size_t>(off);
  const auto len = static_cast<std::size_t>(amt);
  if (start + len > data.size()) {
    data.resize(start + len, 0U);
  }
  std::memcpy(data.data() + start, buf, len);
  return SQLITE_OK;
}

int RamTruncate(sqlite3_file* f, sqlite3_int64 sz) {
  const auto* rf = reinterpret_cast<const RamFile*>(f);
  const std::scoped_lock lock{rf->store->mutex};
  auto& data = rf->store->files[*rf->name];
  if (static_cast<std::size_t>(sz) < data.size()) {
    data.resize(static_cast<std::size_t>(sz));
  }
  return SQLITE_OK;
}

int RamSync(sqlite3_file*, int) { return SQLITE_OK; }

int RamFileSize(sqlite3_file* f, sqlite3_int64* sz) {
  const auto* rf = reinterpret_cast<const RamFile*>(f);
  const std::scoped_lock lock{rf->store->mutex};
  *sz = static_cast<sqlite3_int64>(rf->store->files[*rf->name].size());
  return SQLITE_OK;
}
// NOLINTEND(bugprone-easily-swappable-parameters,misc-const-correctness)

int RamLock(sqlite3_file*, int) { return SQLITE_OK; }
int RamUnlock(sqlite3_file*, int) { return SQLITE_OK; }
int RamCheckReservedLock(sqlite3_file*, int* out) {
  *out = 0;
  return SQLITE_OK;
}
int RamFileControl(sqlite3_file*, int, void*) { return SQLITE_NOTFOUND; }
int RamSectorSize(sqlite3_file*) { return 4096; }
int RamDeviceCharacteristics(sqlite3_file*) { return SQLITE_IOCAP_POWERSAFE_OVERWRITE; }

const sqlite3_io_methods kRamIoMethods = {
    .iVersion = 1,
    .xClose = RamClose,
    .xRead = RamRead,
    .xWrite = RamWrite,
    .xTruncate = RamTruncate,
    .xSync = RamSync,
    .xFileSize = RamFileSize,
    .xLock = RamLock,
    .xUnlock = RamUnlock,
    .xCheckReservedLock = RamCheckReservedLock,
    .xFileControl = RamFileControl,
    .xSectorSize = RamSectorSize,
    .xDeviceCharacteristics = RamDeviceCharacteristics,
    .xShmMap = nullptr,
    .xShmLock = nullptr,
    .xShmBarrier = nullptr,
    .xShmUnmap = nullptr,
    .xFetch = nullptr,
    .xUnfetch = nullptr,
};

int RamVfsOpen(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
               sqlite3_filename zName, sqlite3_file* pFile, int flags, int* pOutFlags) {
  auto* store = static_cast<RamStore*>(pVfs->pAppData);
  auto* rf = reinterpret_cast<RamFile*>(pFile);
  const auto uflags = static_cast<unsigned int>(flags);
  std::string key;
  if (zName == nullptr || zName[0] == '\0') {
    static std::atomic<std::uint64_t> tmp_id{0U};
    key = "/ram/tmp_" + std::to_string(tmp_id.fetch_add(1U, std::memory_order_relaxed));
  } else {
    key = zName;
  }
  {
    const std::scoped_lock lock{store->mutex};
    const bool exists = store->files.contains(key);
    if (!exists && (uflags & static_cast<unsigned int>(SQLITE_OPEN_CREATE)) == 0U) {
      return SQLITE_CANTOPEN;
    }
    if (!exists) {
      store->files.emplace(key, std::vector<unsigned char>{});
    }
  }
  rf->base.pMethods = &kRamIoMethods;
  rf->store = store;
  rf->name = new std::string(std::move(key));
  rf->delete_on_close = (uflags & static_cast<unsigned int>(SQLITE_OPEN_DELETEONCLOSE)) != 0U;
  if (pOutFlags != nullptr) {
    *pOutFlags = flags;
  }
  return SQLITE_OK;
}

int RamVfsDelete(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
                 const char* zName, int) {
  auto* store = static_cast<RamStore*>(pVfs->pAppData);
  const std::scoped_lock lock{store->mutex};
  return store->files.erase(zName) > 0U ? SQLITE_OK : SQLITE_IOERR_DELETE_NOENT;
}

int RamVfsAccess(sqlite3_vfs* pVfs,  // NOLINT(misc-const-correctness)
                 const char* zName, int, int* pResOut) {
  auto* store = static_cast<RamStore*>(pVfs->pAppData);
  const std::scoped_lock lock{store->mutex};
  *pResOut = store->files.contains(zName) ? 1 : 0;
  return SQLITE_OK;
}

int RamVfsFullPathname(sqlite3_vfs*, const char* zName, int nOut, char* zOut) {
  if (zName == nullptr || zOut == nullptr || nOut <= 0) {
    return SQLITE_CANTOPEN;
  }
  const std::string full = zName[0] == '/' ? std::string{zName} : ("/ram/" + std::string{zName});
  if (full.size() + 1U > static_cast<std::size_t>(nOut)) {
    return SQLITE_CANTOPEN;
  }
  std::memcpy(zOut, full.c_str(), full.size() + 1U);
  return SQLITE_OK;
}

TEST(CApiVfsTest, StandaloneRamVfsPersistsAcrossConnectionsWithoutDiskIo) {
  RamStore store{};
  sqlite3_vfs ram_vfs{};
  ram_vfs.iVersion = 1;
  ram_vfs.szOsFile = static_cast<int>(sizeof(RamFile));
  ram_vfs.mxPathname = 256;
  ram_vfs.zName = "test_ram_vfs";
  ram_vfs.pAppData = &store;
  ram_vfs.xOpen = RamVfsOpen;
  ram_vfs.xDelete = RamVfsDelete;
  ram_vfs.xAccess = RamVfsAccess;
  ram_vfs.xFullPathname = RamVfsFullPathname;

  struct UnregGuard {
    sqlite3_vfs* vfs;
    ~UnregGuard() { sqlite3_vfs_unregister(vfs); }
  };
  const UnregGuard guard{&ram_vfs};

  ASSERT_EQ(sqlite3_vfs_register(&ram_vfs, 0), SQLITE_OK);

  // Connection 1 writes & commits to virtual path "app.db" purely in RamStore.
  {
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open_v2("app.db", &raw, kOpenRwc, "test_ram_vfs"), SQLITE_OK);
    const DbPtr db{raw};
    ExecOk(db.get(),
           "CREATE TABLE notes(id INTEGER PRIMARY KEY, body TEXT);"
           "INSERT INTO notes VALUES (1, 'alpha'), (2, 'beta');"
           "BEGIN; INSERT INTO notes VALUES (3, 'rolled_back'); ROLLBACK;"
           "UPDATE notes SET body = 'BETA' WHERE id = 2;");
  }

  ASSERT_TRUE(store.files.contains("/ram/app.db"));
  EXPECT_GE(store.files["/ram/app.db"].size(), 4096U);

  // Connection 2 reopens the virtual RAM database read-only and verifies persistence & integrity.
  {
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open_v2("app.db", &raw, SQLITE_OPEN_READONLY, "test_ram_vfs"), SQLITE_OK);
    const DbPtr db{raw};
    const StmtPtr st = Prepare(db.get(), "SELECT id, body FROM notes ORDER BY id");
    ASSERT_EQ(sqlite3_step(st.get()), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(st.get(), 0), 1);
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st.get(), 1)), "alpha");
    ASSERT_EQ(sqlite3_step(st.get()), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(st.get(), 0), 2);
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(st.get(), 1)), "BETA");
    EXPECT_EQ(sqlite3_step(st.get()), SQLITE_DONE);

    const StmtPtr ic = Prepare(db.get(), "PRAGMA integrity_check");
    ASSERT_EQ(sqlite3_step(ic.get()), SQLITE_ROW);
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(ic.get(), 0)), "ok");
  }
}

}  // namespace
