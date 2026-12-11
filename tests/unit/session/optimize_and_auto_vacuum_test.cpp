#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/diagnostics/storage_inspector.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace modern_sqlite {
namespace {

class TempDbPath final {
 public:
  explicit TempDbPath(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ =
        std::filesystem::temp_directory_path() / ("modern_sqlite_opt_av_" + std::string{tag} + "_" +
                                                  std::to_string(now) + "_" + std::to_string(id));
    std::filesystem::create_directories(dir_);
    db_path_ = dir_ / "test.db";
  }

  ~TempDbPath() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  TempDbPath(const TempDbPath&) = delete;
  TempDbPath& operator=(const TempDbPath&) = delete;

  [[nodiscard]] std::string path_str() const { return db_path_.string(); }
  [[nodiscard]] const std::filesystem::path& db_path() const noexcept { return db_path_; }
  [[nodiscard]] std::filesystem::path child(std::string_view name) const { return dir_ / name; }

 private:
  std::filesystem::path dir_;
  std::filesystem::path db_path_;
};

std::vector<std::vector<SqlValue>> QueryRows(WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    ADD_FAILURE() << "Prepare failed for [" << sql << "]: " << prepared.error().message();
    return {};
  }
  if (!prepared->statement.has_value()) {
    return {};
  }
  std::vector<std::vector<SqlValue>> rows;
  while (true) {
    auto step = prepared->statement->Step();
    if (!step.has_value()) {
      ADD_FAILURE() << "Step failed for [" << sql << "]: " << step.error().message();
      [[maybe_unused]] const Status fin = prepared->statement->Finalize();
      return {};
    }
    if (*step == WriteStep::Done) {
      break;
    }
    const auto row_view = prepared->statement->row();
    std::vector<SqlValue> row;
    row.reserve(row_view.size());
    for (const SqlValue& v : row_view) {
      row.push_back(v.Clone());
    }
    rows.push_back(std::move(row));
  }
  const Status fin = prepared->statement->Finalize();
  if (!fin.has_value()) {
    ADD_FAILURE() << "Finalize failed for [" << sql << "]: " << fin.error().message();
  }
  return rows;
}

void Exec(WriteSession& session, std::string_view sql) {
  static_cast<void>(QueryRows(session, sql));
}

std::int64_t QueryInt(WriteSession& session, std::string_view sql) {
  const auto rows = QueryRows(session, sql);
  if (rows.empty() || rows[0].empty()) {
    ADD_FAILURE() << "Expected scalar integer from [" << sql << "]";
    return -1;
  }
  const auto val = rows[0][0].integer_value();
  if (!val.has_value()) {
    ADD_FAILURE() << "Expected integer column from [" << sql << "]";
    return -1;
  }
  return *val;
}

std::string QueryText(WriteSession& session, std::string_view sql) {
  const auto rows = QueryRows(session, sql);
  if (rows.empty() || rows[0].empty()) {
    ADD_FAILURE() << "Expected scalar text from [" << sql << "]";
    return {};
  }
  const auto val = rows[0][0].text_value();
  if (!val.has_value()) {
    ADD_FAILURE() << "Expected text column from [" << sql << "]";
    return {};
  }
  return std::string{val->bytes()};
}

std::vector<std::string> QueryTextColumn(WriteSession& session, std::string_view sql) {
  const auto rows = QueryRows(session, sql);
  std::vector<std::string> out;
  out.reserve(rows.size());
  for (const auto& r : rows) {
    if (!r.empty()) {
      if (const auto txt = r[0].text_value(); txt.has_value()) {
        out.emplace_back(txt->bytes());
      }
    }
  }
  return out;
}

void ExpectCleanStorageInspection(std::string_view path, bool expect_auto_vacuum,
                                  std::optional<std::uint32_t> expect_inc_flag = std::nullopt) {
  NativeVfs vfs;
  auto report = InspectDatabase(vfs, path);
  ASSERT_TRUE(report.has_value()) << report.error().message();
  if (!report->ok()) {
    for (const StorageIssue& issue : report->issues) {
      ADD_FAILURE() << "StorageInspector issue on page "
                    << issue.page.value_or(PageNumber{}).value() << ": " << issue.message;
    }
  }
  EXPECT_TRUE(report->ok());
  ASSERT_TRUE(report->header.has_value());
  EXPECT_EQ(report->header->auto_vacuum, expect_auto_vacuum);
  if (expect_inc_flag.has_value()) {
    EXPECT_EQ(report->header->incremental_vacuum, *expect_inc_flag);
  }
}

TEST(AutoVacuumTest, FullAutoVacuumShrinksMultiPtrmapPagesOverflowAndDropsRoots) {
  const TempDbPath tmp{"full"};
  {
    auto opened =
        WriteSession::Open(tmp.path_str(), WriteSessionOptions{.create_if_missing = true});
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
    WriteSession& db = *opened;

    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 0);
    Exec(db, "PRAGMA page_size = 512");
    Exec(db, "PRAGMA auto_vacuum = FULL");
    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 1);

    // Create tables + index; first root lands at page 3 (page 2 is ptrmap #1).
    Exec(db, "CREATE TABLE t1(id INTEGER PRIMARY KEY, body TEXT, tag TEXT)");
    Exec(db, "CREATE INDEX ix_t1_tag ON t1(tag)");
    Exec(db, "CREATE TABLE t2(id INTEGER PRIMARY KEY, body TEXT)");
    EXPECT_EQ(QueryInt(db, "SELECT rootpage FROM sqlite_schema WHERE name = 't1'"), 3);
    EXPECT_EQ(QueryInt(db, "SELECT rootpage FROM sqlite_schema WHERE name = 'ix_t1_tag'"), 4);
    EXPECT_EQ(QueryInt(db, "SELECT rootpage FROM sqlite_schema WHERE name = 't2'"), 5);

    // Insert enough overflow-bearing rows to span multiple pointer-map pages (512-byte pages =>
    // 102 entries per pointer-map page, so >150 pages crosses into ptrmap #2 and #3!).
    Exec(db, "BEGIN");
    const std::string big_a(1800U, 'A');
    const std::string big_b(1600U, 'B');
    for (int i = 1; i <= 60; ++i) {
      Exec(db, "INSERT INTO t1 VALUES (" + std::to_string(i) + ", '" + big_a + "', 'tag_" +
                   std::to_string(i % 10) + "')");
    }
    for (int i = 1; i <= 25; ++i) {
      Exec(db, "INSERT INTO t2 VALUES (" + std::to_string(i) + ", '" + big_b + "')");
    }
    Exec(db, "COMMIT");

    const std::int64_t peak_pages = QueryInt(db, "PRAGMA page_count");
    EXPECT_GT(peak_pages, 250);
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), 0);
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    ExpectCleanStorageInspection(tmp.path_str(), true, 0U);

    // Update some rows (grow & shrink overflow chains) and delete 90% of rows from t1.
    Exec(db, "UPDATE t1 SET body = 'tiny' WHERE id <= 5");
    Exec(db, "DELETE FROM t1 WHERE id > 6");
    const std::int64_t shrunk_pages = QueryInt(db, "PRAGMA page_count");
    EXPECT_LT(shrunk_pages, peak_pages / 2);
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), 0);
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM t1"), 6);
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM t2"), 25);
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    ExpectCleanStorageInspection(tmp.path_str(), true, 0U);

    // Verify physical on-disk file actually truncated to shrunk_pages * 512!
    const auto disk_bytes = std::filesystem::file_size(tmp.db_path());
    EXPECT_EQ(disk_bytes, static_cast<std::uintmax_t>(shrunk_pages * 512));

    // Drop t1 (roots 3 & 4, below t2's root 5) -> t2's root must relocate cleanly down to page 3!
    Exec(db, "DROP TABLE t1");
    EXPECT_EQ(QueryInt(db, "SELECT rootpage FROM sqlite_schema WHERE name = 't2'"), 3);
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM t2"), 25);
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), 0);
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    ExpectCleanStorageInspection(tmp.path_str(), true, 0U);

    // Create a new table after relocations, then drop all tables -> shrinks all the way to 1 page!
    Exec(db, "CREATE TABLE t3(k TEXT PRIMARY KEY, v INT) WITHOUT ROWID");
    Exec(db, "INSERT INTO t3 VALUES ('alpha', 1), ('beta', 2)");
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    ExpectCleanStorageInspection(tmp.path_str(), true, 0U);

    Exec(db, "DROP TABLE t2");
    Exec(db, "DROP TABLE t3");
    EXPECT_EQ(QueryInt(db, "PRAGMA page_count"), 1);
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), 0);
    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 1);
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    ExpectCleanStorageInspection(tmp.path_str(), true, 0U);
  }
}

TEST(AutoVacuumTest, IncrementalVacuumStepRollbackSavepointWalAndModeTransitions) {
  const TempDbPath tmp{"inc"};
  {
    auto opened =
        WriteSession::Open(tmp.path_str(), WriteSessionOptions{.create_if_missing = true});
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
    WriteSession& db = *opened;

    Exec(db, "PRAGMA page_size = 1024");
    Exec(db, "PRAGMA auto_vacuum = INCREMENTAL");
    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 2);
    EXPECT_EQ(QueryInt(db, "SELECT auto_vacuum FROM pragma_auto_vacuum"), 2);

    Exec(db, "CREATE TABLE items(id INTEGER PRIMARY KEY, payload TEXT)");
    const std::string payload(3200U, 'Z');
    Exec(db, "BEGIN");
    for (int i = 1; i <= 12; ++i) {
      Exec(db, "INSERT INTO items VALUES (" + std::to_string(i) + ", '" + payload + "')");
    }
    Exec(db, "COMMIT");

    const std::int64_t pages_before_del = QueryInt(db, "PRAGMA page_count");
    Exec(db, "DELETE FROM items WHERE id > 2");
    // In INCREMENTAL mode, freed pages stay on the freelist until PRAGMA incremental_vacuum!
    const std::int64_t free_after_del = QueryInt(db, "PRAGMA freelist_count");
    EXPECT_GT(free_after_del, 10);
    EXPECT_EQ(QueryInt(db, "PRAGMA page_count"), pages_before_del);
    ExpectCleanStorageInspection(tmp.path_str(), true, 1U);

    // Step 1 page, then step 3 pages, then test negative arg (frees 1 page per SQLite 3.54.1).
    Exec(db, "PRAGMA incremental_vacuum(1)");
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), free_after_del - 1);
    Exec(db, "PRAGMA incremental_vacuum(3)");
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), free_after_del - 4);
    Exec(db, "PRAGMA incremental_vacuum(-5)");
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), free_after_del - 5);
    ExpectCleanStorageInspection(tmp.path_str(), true, 1U);

    // Explicit transaction rollback restores freelist_count & page_count atomically.
    const std::int64_t free_pre_tx = QueryInt(db, "PRAGMA freelist_count");
    const std::int64_t pages_pre_tx = QueryInt(db, "PRAGMA page_count");
    Exec(db, "BEGIN");
    Exec(db, "PRAGMA incremental_vacuum(4)");
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), free_pre_tx - 4);
    EXPECT_LT(QueryInt(db, "PRAGMA page_count"), pages_pre_tx);
    Exec(db, "ROLLBACK");
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), free_pre_tx);
    EXPECT_EQ(QueryInt(db, "PRAGMA page_count"), pages_pre_tx);
    ExpectCleanStorageInspection(tmp.path_str(), true, 1U);

    // Savepoint rollback after incremental_vacuum + subsequent allocation in same transaction!
    Exec(db, "BEGIN");
    Exec(db, "SAVEPOINT sp1");
    Exec(db, "PRAGMA incremental_vacuum(2)");
    Exec(db, "INSERT INTO items VALUES (100, '" + payload + "')");
    Exec(db, "ROLLBACK TO sp1");
    Exec(db, "RELEASE sp1");
    Exec(db, "COMMIT");
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), free_pre_tx);
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM items"), 2);
    ExpectCleanStorageInspection(tmp.path_str(), true, 1U);

    // Drain ALL remaining free pages via PRAGMA incremental_vacuum (0 / omitted).
    Exec(db, "PRAGMA incremental_vacuum");
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), 0);
    EXPECT_LT(QueryInt(db, "PRAGMA page_count"), pages_before_del / 2);
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    ExpectCleanStorageInspection(tmp.path_str(), true, 1U);

    // Immediate toggle INCREMENTAL <-> FULL without VACUUM.
    Exec(db, "PRAGMA auto_vacuum = FULL");
    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 1);
    ExpectCleanStorageInspection(tmp.path_str(), true, 0U);
    Exec(db, "PRAGMA auto_vacuum = bogus_value");
    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 1);

    // Switch FULL -> NONE takes effect only after VACUUM!
    Exec(db, "PRAGMA auto_vacuum = NONE");
    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 1);
    Exec(db, "VACUUM");
    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 0);
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM items"), 2);
    ExpectCleanStorageInspection(tmp.path_str(), false, 0U);

    // PRAGMA incremental_vacuum on NONE mode is a silent no-op.
    Exec(db, "PRAGMA incremental_vacuum(5)");
    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 0);

    // Switch NONE -> INCREMENTAL via VACUUM, then test WAL mode + checkpoint truncation.
    Exec(db, "PRAGMA auto_vacuum = INCREMENTAL");
    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 0);
    Exec(db, "VACUUM");
    EXPECT_EQ(QueryInt(db, "PRAGMA auto_vacuum"), 2);
    ExpectCleanStorageInspection(tmp.path_str(), true, 1U);

    EXPECT_EQ(QueryText(db, "PRAGMA journal_mode = WAL"), "wal");
    Exec(db, "BEGIN");
    for (int i = 20; i <= 30; ++i) {
      Exec(db, "INSERT INTO items VALUES (" + std::to_string(i) + ", '" + payload + "')");
    }
    Exec(db, "COMMIT");
    const std::int64_t wal_peak = QueryInt(db, "PRAGMA page_count");
    Exec(db, "DELETE FROM items WHERE id >= 20");
    Exec(db, "PRAGMA incremental_vacuum(0)");
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), 0);
    EXPECT_LT(QueryInt(db, "PRAGMA page_count"), wal_peak);
    Exec(db, "PRAGMA wal_checkpoint(TRUNCATE)");
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    EXPECT_EQ(QueryText(db, "PRAGMA journal_mode = DELETE"), "delete");
    ExpectCleanStorageInspection(tmp.path_str(), true, 1U);
  }

  // Read-only connection rejects both FULL <-> INCREMENTAL toggle AND incremental_vacuum cleanly.
  {
    auto ro = WriteSession::Open(tmp.path_str(), WriteSessionOptions{.read_only = true});
    ASSERT_TRUE(ro.has_value()) << ro.error().message();
    EXPECT_EQ(QueryInt(*ro, "PRAGMA auto_vacuum"), 2);
    {
      auto prep = ro->Prepare(Utf8View{"PRAGMA auto_vacuum = FULL"});
      ASSERT_TRUE(prep.has_value());
      ASSERT_TRUE(prep->statement.has_value());
      WriteStatement& stmt = *prep->statement;
      auto step = stmt.Step();
      EXPECT_FALSE(step.has_value());
      EXPECT_EQ(step.error().code(), ErrorCode::ReadOnly);
      [[maybe_unused]] const Status fin = stmt.Finalize();
    }
    {
      auto prep = ro->Prepare(Utf8View{"PRAGMA incremental_vacuum(1)"});
      ASSERT_TRUE(prep.has_value());
      ASSERT_TRUE(prep->statement.has_value());
      WriteStatement& stmt = *prep->statement;
      auto step = stmt.Step();
      EXPECT_FALSE(step.has_value());
      EXPECT_EQ(step.error().code(), ErrorCode::ReadOnly);
      [[maybe_unused]] const Status fin = stmt.Finalize();
    }
  }
}

TEST(AutoVacuumTest, RegressionSpillShrinkReallocInPlaceOverflowAndFreshConnectionVacuum) {
  // 1. Small cache_size spill -> incremental_vacuum (ShrinkPageCount) -> re-allocate + spill ->
  //    ROLLBACK & ROLLBACK TO SAVEPOINT must preserve page integrity on disk (P0-1 regression).
  {
    const TempDbPath tmp{"spill_shrink"};
    auto opened =
        WriteSession::Open(tmp.path_str(), WriteSessionOptions{.create_if_missing = true});
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
    WriteSession& db = *opened;

    Exec(db, "PRAGMA page_size = 512");
    Exec(db, "PRAGMA auto_vacuum = INCREMENTAL");
    Exec(db, "PRAGMA cache_size = 8");
    Exec(db, "CREATE TABLE blob_t(id INTEGER PRIMARY KEY, body TEXT)");
    const std::string chunk(1800U, 'K');
    Exec(db, "BEGIN");
    for (int i = 1; i <= 20; ++i) {
      Exec(db, "INSERT INTO blob_t VALUES (" + std::to_string(i) + ", '" + chunk + "')");
    }
    Exec(db, "COMMIT");
    Exec(db, "DELETE FROM blob_t WHERE id > 5");
    const std::int64_t expected_pages = QueryInt(db, "PRAGMA page_count");
    const std::int64_t expected_free = QueryInt(db, "PRAGMA freelist_count");
    ASSERT_GT(expected_free, 20);

    // Dirty enough pages to trigger WriterDatabaseModified cache spill, then shrink, then insert
    // enough new rows to re-allocate & spill the shrunk page numbers, then ROLLBACK!
    Exec(db, "BEGIN");
    for (int i = 1; i <= 5; ++i) {
      Exec(db, "UPDATE blob_t SET body = '" + std::string(1800U, 'M') +
                   "' WHERE id = " + std::to_string(i));
    }
    Exec(db, "PRAGMA incremental_vacuum(15)");
    for (int i = 21; i <= 30; ++i) {
      Exec(db, "INSERT INTO blob_t VALUES (" + std::to_string(i) + ", '" + std::string(1800U, 'N') +
                   "')");
    }
    Exec(db, "ROLLBACK");

    EXPECT_EQ(QueryInt(db, "PRAGMA page_count"), expected_pages);
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), expected_free);
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM blob_t"), 5);
    EXPECT_EQ(QueryText(db, "SELECT substr(body, 1, 4) FROM blob_t WHERE id = 1"), "KKKK");
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    ExpectCleanStorageInspection(tmp.path_str(), true, 1U);

    // Repeat with SAVEPOINT + ROLLBACK TO SAVEPOINT.
    Exec(db, "BEGIN");
    Exec(db, "UPDATE blob_t SET body = '" + std::string(1800U, 'P') + "' WHERE id = 1");
    Exec(db, "SAVEPOINT sp");
    Exec(db, "PRAGMA incremental_vacuum(12)");
    for (int i = 31; i <= 38; ++i) {
      Exec(db, "INSERT INTO blob_t VALUES (" + std::to_string(i) + ", '" + std::string(1800U, 'Q') +
                   "')");
    }
    Exec(db, "ROLLBACK TO sp");
    Exec(db, "RELEASE sp");
    Exec(db, "COMMIT");
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM blob_t"), 5);
    EXPECT_EQ(QueryText(db, "SELECT substr(body, 1, 4) FROM blob_t WHERE id = 1"), "PPPP");
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    ExpectCleanStorageInspection(tmp.path_str(), true, 1U);
  }

  // 2. Equal-encoded-size in-place UPDATE replacing non-overflowing cell (44B local -> 46B cell)
  //    with overflowing cell (547B payload -> 2B varint + 1B rid + 39B local + 4B ovfl = 46B cell)
  //    on a 512-byte page under auto_vacuum = FULL (P0-2 regression).
  {
    const TempDbPath tmp{"inplace_ovfl"};
    auto opened =
        WriteSession::Open(tmp.path_str(), WriteSessionOptions{.create_if_missing = true});
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
    WriteSession& db = *opened;

    Exec(db, "PRAGMA page_size = 512");
    Exec(db, "PRAGMA auto_vacuum = FULL");
    Exec(db, "CREATE TABLE eq(id INTEGER PRIMARY KEY, x TEXT)");
    // 41-byte TEXT => record payload = 1(hdrlen) + 1(NULL id) + 1(serial=95) + 41 = 44B local =>
    // 46B cell.
    Exec(db, "INSERT INTO eq VALUES (1, '" + std::string(41U, 'a') + "')");
    // 543-byte TEXT => record payload = 1(hdrlen) + 1(NULL id) + 2(serial=1099) + 543 = 547B =>
    // 2B payload varint + 1B rid + 39B local + 4B first_overflow = 46B cell (exact same size!).
    Exec(db, "UPDATE eq SET x = '" + std::string(543U, 'b') + "' WHERE id = 1");
    EXPECT_EQ(QueryInt(db, "SELECT length(x) FROM eq WHERE id = 1"), 543);
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    ExpectCleanStorageInspection(tmp.path_str(), true, 0U);
  }

  // 3. Fresh connection reopen -> VACUUM & VACUUM INTO without issuing PRAGMA auto_vacuum must
  //    preserve existing FULL / INCREMENTAL mode (P0-3 regression).
  {
    const TempDbPath tmp{"fresh_vac"};
    const std::string into_path = tmp.child("vac_into.db").string();
    {
      auto opened =
          WriteSession::Open(tmp.path_str(), WriteSessionOptions{.create_if_missing = true});
      ASSERT_TRUE(opened.has_value()) << opened.error().message();
      Exec(*opened, "PRAGMA auto_vacuum = INCREMENTAL");
      Exec(*opened, "CREATE TABLE keep(id INTEGER PRIMARY KEY, v TEXT)");
      Exec(*opened, "INSERT INTO keep VALUES (1, 'hello'), (2, 'world')");
    }
    {
      auto reopened = WriteSession::Open(tmp.path_str());
      ASSERT_TRUE(reopened.has_value()) << reopened.error().message();
      Exec(*reopened, "VACUUM");
      EXPECT_EQ(QueryInt(*reopened, "PRAGMA auto_vacuum"), 2);
      EXPECT_EQ(QueryInt(*reopened, "SELECT count(*) FROM keep"), 2);
      ExpectCleanStorageInspection(tmp.path_str(), true, 1U);

      Exec(*reopened, "VACUUM INTO '" + into_path + "'");
      ExpectCleanStorageInspection(into_path, true, 1U);
    }
  }
}

TEST(PragmaOptimizeTest, DebugMaskAnalyzeStalenessAndTouchedTableTracking) {
  const TempDbPath tmp{"optimize"};
  {
    auto opened =
        WriteSession::Open(tmp.path_str(), WriteSessionOptions{.create_if_missing = true});
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
    WriteSession& db = *opened;

    // Verify pragma_list exposes all 3 new PRAGMAs.
    const auto pragmas = QueryTextColumn(db, "PRAGMA pragma_list");
    EXPECT_NE(std::ranges::find(pragmas, "auto_vacuum"), pragmas.end());
    EXPECT_NE(std::ranges::find(pragmas, "incremental_vacuum"), pragmas.end());
    EXPECT_NE(std::ranges::find(pragmas, "optimize"), pragmas.end());

    Exec(db, "CREATE TABLE no_idx(id INTEGER PRIMARY KEY, a TEXT)");
    Exec(db, "CREATE TABLE with_idx(id INTEGER PRIMARY KEY, a TEXT)");
    Exec(db, "CREATE INDEX ix_a ON with_idx(a)");
    Exec(db, "CREATE TABLE with_uniq(id INTEGER PRIMARY KEY, u TEXT UNIQUE)");
    Exec(db, "CREATE TABLE empty_idx(id INTEGER PRIMARY KEY, a TEXT)");
    Exec(db, "CREATE INDEX ix_empty ON empty_idx(a)");
    Exec(db, "CREATE TABLE wr_tbl(k TEXT PRIMARY KEY, v INT) WITHOUT ROWID");

    Exec(db, "INSERT INTO no_idx VALUES (1, 'x'), (2, 'y')");
    Exec(db, "INSERT INTO with_idx VALUES (1, 'x'), (2, 'y')");
    Exec(db, "INSERT INTO with_uniq VALUES (1, 'x'), (2, 'y')");
    Exec(db, "INSERT INTO wr_tbl VALUES ('k1', 1), ('k2', 2)");

    // Mask without 0x0002 is a silent no-op.
    EXPECT_TRUE(QueryTextColumn(db, "PRAGMA optimize(0x0000)").empty());
    EXPECT_TRUE(QueryTextColumn(db, "PRAGMA optimize(0x0001)").empty());

    // 0x0003 (debug + analyze, no check-all): emits indexed non-empty tables, skips no_idx &
    // empty_idx.
    const auto dbg_default = QueryTextColumn(db, "PRAGMA optimize(0x0003)");
    EXPECT_EQ(dbg_default.size(), 3U);
    EXPECT_NE(std::ranges::find(dbg_default, "ANALYZE \"main\".\"with_idx\""), dbg_default.end());
    EXPECT_NE(std::ranges::find(dbg_default, "ANALYZE \"main\".\"with_uniq\""), dbg_default.end());
    EXPECT_NE(std::ranges::find(dbg_default, "ANALYZE \"main\".\"wr_tbl\""), dbg_default.end());
    EXPECT_EQ(std::ranges::find(dbg_default, "ANALYZE \"main\".\"no_idx\""), dbg_default.end());
    EXPECT_EQ(std::ranges::find(dbg_default, "ANALYZE \"main\".\"empty_idx\""), dbg_default.end());

    // 0x10003 (debug + analyze + check-all): also includes no_idx (still skips empty_idx!).
    const auto dbg_all = QueryTextColumn(db, "PRAGMA optimize(0x10003)");
    EXPECT_EQ(dbg_all.size(), 4U);
    EXPECT_NE(std::ranges::find(dbg_all, "ANALYZE \"main\".\"no_idx\""), dbg_all.end());

    // Execute PRAGMA optimize(0x10002) -> populates sqlite_stat1; subsequent check returns empty.
    Exec(db, "PRAGMA optimize(0x10002)");
    EXPECT_GT(QueryInt(db, "SELECT count(*) FROM sqlite_stat1"), 0);
    EXPECT_TRUE(QueryTextColumn(db, "PRAGMA optimize(0x10003)").empty());

    // Grow with_idx and with_uniq by >10x (2 -> 30 rows) and close connection.
    Exec(db, "BEGIN");
    for (int i = 3; i <= 30; ++i) {
      Exec(db,
           "INSERT INTO with_idx VALUES (" + std::to_string(i) + ", 'v" + std::to_string(i) + "')");
      Exec(db, "INSERT INTO with_uniq VALUES (" + std::to_string(i) + ", 'u" + std::to_string(i) +
                   "')");
    }
    Exec(db, "COMMIT");
  }

  // Fresh connection: before querying any table, 0x0003 returns empty; 0x10003 sees both stale
  // tables.
  {
    auto opened = WriteSession::Open(tmp.path_str());
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
    WriteSession& db = *opened;

    EXPECT_TRUE(QueryTextColumn(db, "PRAGMA optimize(0x0003)").empty());
    const auto all_stale = QueryTextColumn(db, "PRAGMA optimize(0x10003)");
    EXPECT_EQ(all_stale.size(), 2U);

    // Query only with_idx -> now 0x0003 recommends ONLY with_idx!
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM with_idx WHERE a = 'v10'"), 1);
    const auto after_query = QueryTextColumn(db, "PRAGMA optimize(0x0003)");
    ASSERT_EQ(after_query.size(), 1U);
    EXPECT_EQ(after_query[0], "ANALYZE \"main\".\"with_idx\"");

    // Default PRAGMA optimize runs ANALYZE on with_idx (leaving with_uniq untouched).
    Exec(db, "PRAGMA optimize");
    EXPECT_TRUE(QueryTextColumn(db, "PRAGMA optimize(0x0003)").empty());
    const auto remaining_stale = QueryTextColumn(db, "PRAGMA optimize(0x10003)");
    ASSERT_EQ(remaining_stale.size(), 1U);
    EXPECT_EQ(remaining_stale[0], "ANALYZE \"main\".\"with_uniq\"");

    // Shrink with_idx by >10x (30 -> 2 rows) -> 0x0003 detects 10x shrinkage too!
    Exec(db, "DELETE FROM with_idx WHERE id > 2");
    const auto after_shrink = QueryTextColumn(db, "PRAGMA optimize(0x0003)");
    ASSERT_EQ(after_shrink.size(), 1U);
    EXPECT_EQ(after_shrink[0], "ANALYZE \"main\".\"with_idx\"");
    Exec(db, "PRAGMA optimize");
    EXPECT_TRUE(QueryTextColumn(db, "PRAGMA optimize(0x0003)").empty());

    // Delete ALL rows from previously analyzed with_idx (2 -> 0 rows) -> detected by optimize!
    Exec(db, "DELETE FROM with_idx");
    const auto after_empty = QueryTextColumn(db, "PRAGMA optimize(0x0003)");
    ASSERT_EQ(after_empty.size(), 1U);
    EXPECT_EQ(after_empty[0], "ANALYZE \"main\".\"with_idx\"");
    Exec(db, "PRAGMA optimize");
    EXPECT_TRUE(QueryTextColumn(db, "PRAGMA optimize(0x0003)").empty());
  }

  // Read-only connection: PRAGMA optimize succeeds silently without ReadOnly error.
  {
    auto ro = WriteSession::Open(tmp.path_str(), WriteSessionOptions{.read_only = true});
    ASSERT_TRUE(ro.has_value()) << ro.error().message();
    EXPECT_TRUE(QueryRows(*ro, "PRAGMA optimize(0x10002)").empty());
  }
}

TEST(AutoVacuumTest, UnfilteredDeleteFastTruncateSavepointAndIncrementalVacuum) {
  const TempDbPath tmp{"fast-truncate"};
  {
    auto opened =
        WriteSession::Open(tmp.path_str(), WriteSessionOptions{.create_if_missing = true});
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
    WriteSession& db = *opened;

    Exec(db, "PRAGMA auto_vacuum = INCREMENTAL");
    Exec(db, "CREATE TABLE bulk(id INTEGER PRIMARY KEY, pad BLOB)");
    Exec(db, "CREATE VIRTUAL TABLE notes USING fts5(title, body)");
    Exec(db, "INSERT INTO notes VALUES ('doc1', 'modern sqlite storage')");

    // Deleting from an empty table reports 0 changes cleanly.
    Exec(db, "DELETE FROM bulk");
    EXPECT_EQ(db.changes(), 0U);

    // Populate multi-page table with overflow payloads while FTS5 coexists in the DB.
    Exec(db, "BEGIN");
    for (int i = 1; i <= 250; ++i) {
      Exec(db, "INSERT INTO bulk VALUES (" + std::to_string(i) + ", zeroblob(1800))");
    }
    Exec(db, "COMMIT");
    const std::int64_t pages_full = QueryInt(db, "PRAGMA page_count");
    ASSERT_GT(pages_full, 40);

    // Unfiltered DELETE inside SAVEPOINT followed by ROLLBACK TO restores all 250 rows.
    Exec(db, "BEGIN");
    Exec(db, "SAVEPOINT sp_del");
    Exec(db, "DELETE FROM bulk");
    EXPECT_EQ(db.changes(), 250U);
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM bulk"), 0);
    Exec(db, "ROLLBACK TO sp_del");
    Exec(db, "RELEASE sp_del");
    Exec(db, "COMMIT");
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM bulk"), 250);

    // Committed unfiltered DELETE reports exact changes(), frees pages for incremental_vacuum,
    // and leaves coexisting FTS5 table intact and searchable.
    Exec(db, "DELETE FROM bulk");
    EXPECT_EQ(db.changes(), 250U);
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM bulk"), 0);
    EXPECT_GT(QueryInt(db, "PRAGMA freelist_count"), 30);
    Exec(db, "PRAGMA incremental_vacuum");
    EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), 0);
    EXPECT_LT(QueryInt(db, "PRAGMA page_count"), pages_full / 2);
    EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM notes WHERE notes MATCH 'storage'"), 1);
    EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
  }
  ExpectCleanStorageInspection(tmp.path_str(), true, 1U);
}

TEST(AutoVacuumTest, BatchedIncrementalVacuumLargeTreeAndSecondaryIndexIntegrity) {
  const TempDbPath tmp{"batched_inc_vac"};
  {
    auto opened =
        WriteSession::Open(tmp.path_str(), WriteSessionOptions{.create_if_missing = true});
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
    WriteSession& db = *opened;

    Exec(db, "PRAGMA auto_vacuum = INCREMENTAL");
    Exec(db, "CREATE TABLE big(id INTEGER PRIMARY KEY, tag TEXT, pad BLOB)");
    Exec(db, "CREATE INDEX idx_big_tag ON big(tag)");

    for (int cycle = 0; cycle < 2; ++cycle) {
      Exec(db, "DELETE FROM big");
      Exec(db, "PRAGMA incremental_vacuum");
      Exec(db, "BEGIN");
      for (int i = 1; i <= 300; ++i) {
        Exec(db, "INSERT INTO big VALUES (" + std::to_string(i) + ", 't_" + std::to_string(i % 40) +
                     "', zeroblob(1500))");
      }
      Exec(db, "COMMIT");
      const std::int64_t pages_peak = QueryInt(db, "PRAGMA page_count");
      ASSERT_GT(pages_peak, 80);

      Exec(db, "DELETE FROM big WHERE id > 60");
      const std::int64_t free_after_del = QueryInt(db, "PRAGMA freelist_count");
      EXPECT_GT(free_after_del, 50);

      // Partial batched vacuum then full batched vacuum.
      Exec(db, "PRAGMA incremental_vacuum(15)");
      EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), free_after_del - 15);
      Exec(db, "PRAGMA incremental_vacuum");
      EXPECT_EQ(QueryInt(db, "PRAGMA freelist_count"), 0);
      EXPECT_LT(QueryInt(db, "PRAGMA page_count"), pages_peak / 2);
      EXPECT_EQ(QueryInt(db, "SELECT count(*) FROM big"), 60);
      EXPECT_EQ(QueryText(db, "PRAGMA integrity_check"), "ok");
    }
  }
  ExpectCleanStorageInspection(tmp.path_str(), true, 1U);
}

}  // namespace
}  // namespace modern_sqlite
