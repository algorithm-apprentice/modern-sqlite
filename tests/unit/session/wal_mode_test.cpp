#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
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
#include "modern_sqlite/storage/journal/wal.hpp"

namespace modern_sqlite {
namespace {

class TempWalDatabase final {
 public:
  explicit TempWalDatabase(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0};
    static const auto kRunNonce =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    path_ = std::filesystem::temp_directory_path() /
            ("modern-sqlite-wal-" + std::string{label} + "-" + std::to_string(kRunNonce) + "-" +
             std::to_string(counter.fetch_add(1U)) + ".db");
    RemoveFiles();
  }

  ~TempWalDatabase() { RemoveFiles(); }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
  [[nodiscard]] std::string path_string() const { return path_.string(); }
  [[nodiscard]] std::filesystem::path wal_path() const { return path_.string() + "-wal"; }
  [[nodiscard]] std::filesystem::path shm_path() const { return path_.string() + "-shm"; }

 private:
  void RemoveFiles() const noexcept {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    std::filesystem::remove(path_.string() + "-journal", ec);
    std::filesystem::remove(path_.string() + "-wal", ec);
    std::filesystem::remove(path_.string() + "-shm", ec);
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

TEST(WalModeTest, EnableOnEmptyAndPopulatedDatabaseAndCleanCloseCheckpoints) {
  // 1. Enable WAL on a brand-new empty DB.
  {
    TempWalDatabase db{"empty-enable"};
    {
      WriteSession writer = Must(WriteSession::Open(db.path_string()));
      EXPECT_FALSE(writer.wal_mode());
      EXPECT_TRUE(Must(writer.SetWalMode(true)));
      EXPECT_TRUE(writer.wal_mode());

      Exec(writer, "CREATE TABLE Items(id INTEGER PRIMARY KEY, name TEXT)");
      Exec(writer, "INSERT INTO Items VALUES(1, 'alpha')");
      Exec(writer, "INSERT INTO Items VALUES(2, 'beta')");
      EXPECT_TRUE(std::filesystem::exists(db.wal_path()));
      EXPECT_TRUE(std::filesystem::exists(db.shm_path()));
    }
    // Last connection closing checkpoints and removes -wal and -shm.
    EXPECT_FALSE(std::filesystem::exists(db.wal_path()));
    EXPECT_FALSE(std::filesystem::exists(db.shm_path()));

    // Reopening automatically detects WAL mode from page 1 header (version 2/2).
    ReadSession reader = Must(ReadSession::Open(db.path_string()));
    const auto rows = QueryRead(reader, "SELECT id, name FROM Items ORDER BY id");
    EXPECT_TRUE(reader.wal_mode());
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ("alpha", rows[0][1].text_value()->bytes());
    EXPECT_EQ("beta", rows[1][1].text_value()->bytes());
  }

  // 2. Enable WAL on an existing rollback-mode DB.
  {
    TempWalDatabase db{"populated-enable"};
    {
      WriteSession writer = Must(WriteSession::Open(db.path_string()));
      Exec(writer, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
      Exec(writer, "INSERT INTO Items VALUES(1, 10)");
      EXPECT_FALSE(writer.wal_mode());
      EXPECT_TRUE(Must(writer.SetWalMode(true)));
      EXPECT_TRUE(writer.wal_mode());
      Exec(writer, "INSERT INTO Items VALUES(2, 20)");
    }
    WriteSession reopen = Must(WriteSession::Open(db.path_string()));
    const auto rows = Query(reopen, "SELECT id, v FROM Items ORDER BY id");
    EXPECT_TRUE(reopen.wal_mode());
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(10, rows[0][1].integer_value());
    EXPECT_EQ(20, rows[1][1].integer_value());
  }
}

TEST(WalModeTest, ConcurrentReaderAndWriterMvccSnapshotIsolation) {
  TempWalDatabase db{"mvcc-isolation"};
  WriteSession writer = Must(WriteSession::Open(db.path_string()));
  EXPECT_TRUE(Must(writer.SetWalMode(true)));
  writer.SetWalAutoCheckpoint(0U);
  Exec(writer, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(writer, "INSERT INTO Items VALUES(1, 10)");
  Exec(writer, "INSERT INTO Items VALUES(2, 20)");

  ReadSession reader_a = Must(ReadSession::Open(db.path_string()));
  ReadSession reader_b = Must(ReadSession::Open(db.path_string()));

  // reader_a starts a SELECT and suspends after row 1, pinning the v1 WAL snapshot.
  auto select_a = Must(reader_a.Prepare(Utf8View{"SELECT id, v FROM Items ORDER BY id"}));
  ASSERT_TRUE(select_a.statement.has_value());
  ASSERT_EQ(ReadStep::kRow, Must(select_a.statement->Step()));
  EXPECT_EQ(10, select_a.statement->row()[1].integer_value());

  // While reader_a is suspended, writer commits multiple mutations without blocking!
  Exec(writer, "UPDATE Items SET v = 200 WHERE id = 2");
  Exec(writer, "INSERT INTO Items VALUES(3, 300)");

  // New reader_b sees the latest committed v2 snapshot immediately.
  const auto rows_b = QueryRead(reader_b, "SELECT id, v FROM Items ORDER BY id");
  ASSERT_EQ(3U, rows_b.size());
  EXPECT_EQ(200, rows_b[1][1].integer_value());
  EXPECT_EQ(300, rows_b[2][1].integer_value());

  // Suspended reader_a STILL sees its isolated v1 snapshot (v = 20, no row 3)!
  ASSERT_EQ(ReadStep::kRow, Must(select_a.statement->Step()));
  EXPECT_EQ(20, select_a.statement->row()[1].integer_value());
  ASSERT_EQ(ReadStep::kDone, Must(select_a.statement->Step()));
  ASSERT_TRUE(select_a.statement->Finalize().has_value());

  // After finishing, reader_a's next query picks up the v2 snapshot.
  const auto rows_a_after = QueryRead(reader_a, "SELECT id, v FROM Items ORDER BY id");
  ASSERT_EQ(3U, rows_a_after.size());
  EXPECT_EQ(200, rows_a_after[1][1].integer_value());
  EXPECT_EQ(300, rows_a_after[2][1].integer_value());
}

TEST(WalModeTest, StaleDeferredSnapshotUpgradeReturnsBusyImmediately) {
  TempWalDatabase db{"stale-snapshot-upgrade"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));
  EXPECT_TRUE(Must(conn_a.SetWalMode(true)));
  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 10)");

  // conn_a begins a DEFERRED transaction and reads snapshot v1.
  std::uint32_t busy_calls = 0U;
  conn_a.SetBusyHandler([&busy_calls](std::uint32_t) {
    ++busy_calls;
    return true;
  });
  Exec(conn_a, "BEGIN DEFERRED");
  ASSERT_EQ(1U, Query(conn_a, "SELECT id FROM Items").size());

  // conn_b commits v2 concurrently while conn_a holds its v1 read snapshot.
  Exec(conn_b, "INSERT INTO Items VALUES(2, 20)");

  // conn_a tries to upgrade its stale v1 snapshot to a write transaction -> must fail immediately
  // with kBusy (SQLITE_BUSY_SNAPSHOT) without invoking busy handler!
  const auto upgrade = TryExec(conn_a, "INSERT INTO Items VALUES(3, 30)");
  ASSERT_FALSE(upgrade.has_value());
  EXPECT_EQ(ErrorCode::kBusy, upgrade.error().code());
  EXPECT_EQ(0U, busy_calls);
  EXPECT_FALSE(conn_a.autocommit());

  // Rolling back and retrying in a fresh transaction succeeds cleanly.
  Exec(conn_a, "ROLLBACK");
  Exec(conn_a, "INSERT INTO Items VALUES(3, 30)");
  EXPECT_EQ(3U, Query(conn_a, "SELECT id FROM Items").size());
}

TEST(WalModeTest, SavepointsRollbackAndSmallCacheSpillInWalMode) {
  TempWalDatabase db{"wal-savepoints-spill"};
  {
    WriteSession session = Must(WriteSession::Open(db.path_string()));
    EXPECT_TRUE(Must(session.SetWalMode(true)));
    session.SetWalAutoCheckpoint(0U);

    Exec(session, "CREATE TABLE BlobData(id INTEGER PRIMARY KEY, payload BLOB)");
    Exec(session, "INSERT INTO BlobData VALUES(1, x'01')");

    // 1. Nested savepoints with partial rollback and release.
    Exec(session, "BEGIN IMMEDIATE");
    Exec(session, "INSERT INTO BlobData VALUES(2, x'02')");
    Exec(session, "SAVEPOINT s1");
    Exec(session, "INSERT INTO BlobData VALUES(3, x'03')");
    Exec(session, "SAVEPOINT s2");
    for (int i = 10; i < 40; ++i) {
      Exec(session, "INSERT INTO BlobData VALUES(" + std::to_string(i) + ", zeroblob(1500))");
    }
    Exec(session, "ROLLBACK TO s2");
    Exec(session, "RELEASE s1");
    Exec(session, "COMMIT");

    const auto after_sp = Query(session, "SELECT id FROM BlobData ORDER BY id");
    ASSERT_EQ(3U, after_sp.size());
    EXPECT_EQ(1, after_sp[0][0].integer_value());
    EXPECT_EQ(2, after_sp[1][0].integer_value());
    EXPECT_EQ(3, after_sp[2][0].integer_value());

    // 2. Full transaction rollback after inserting multi-page data in WAL mode.
    Exec(session, "BEGIN IMMEDIATE");
    for (int i = 100; i < 140; ++i) {
      Exec(session, "INSERT INTO BlobData VALUES(" + std::to_string(i) + ", zeroblob(1500))");
    }
    Exec(session, "ROLLBACK");

    const auto after_rb = Query(session, "SELECT id FROM BlobData ORDER BY id");
    ASSERT_EQ(3U, after_rb.size());
  }

  // 3. Direct small-cache Pager test forcing uncommitted WAL frame spills + Undo rollback.
  {
    TempWalDatabase spill_db{"wal-pager-spill"};
    {
      WriteSession setup = Must(WriteSession::Open(spill_db.path_string()));
      EXPECT_TRUE(Must(setup.SetWalMode(true)));
      Exec(setup, "CREATE TABLE T(id INTEGER PRIMARY KEY, data BLOB)");
      for (int i = 1; i <= 12; ++i) {
        Exec(setup, "INSERT INTO T VALUES(" + std::to_string(i) + ", zeroblob(2500))");
      }
    }

    NativeVfs vfs;
    WritablePagerOptions spill_options;
    spill_options.pager.cache_capacity_pages = 3U;
    auto pager = Must(Pager::OpenWritable(vfs, spill_db.path_string(), spill_options));
    ASSERT_TRUE(pager->BeginRead().has_value());
    EXPECT_EQ(JournalMode::kWal, pager->journal_mode());
    const std::uint32_t initial_pages = pager->page_count();
    ASSERT_GE(initial_pages, 6U);
    ASSERT_TRUE(pager->BeginWrite().has_value());
    // Dirty 6 distinct pages with a 3-page cache -> forces dirty spills into -wal!
    for (std::uint32_t p = 2U; p <= 6U; ++p) {
      auto pin = Must(pager->WritePage(PageNumber{p}));
      auto bytes = Must(pin.mutable_bytes());
      bytes[0] = std::byte{0xab};
    }
    EXPECT_EQ(PagerState::kWriterDatabaseModified, pager->state());
    // Rollback must discard uncommitted spilled frames cleanly!
    ASSERT_TRUE(pager->Rollback().has_value());
    ASSERT_TRUE(pager->EndRead().has_value());
    pager.reset();

    WriteSession check = Must(WriteSession::Open(spill_db.path_string()));
    EXPECT_EQ(12U, Query(check, "SELECT id FROM T").size());
  }
}

TEST(WalModeTest, CheckpointModesRespectActiveReadersAndTruncateWal) {
  TempWalDatabase db{"wal-checkpoints"};
  WriteSession writer = Must(WriteSession::Open(db.path_string()));
  EXPECT_TRUE(Must(writer.SetWalMode(true)));
  writer.SetWalAutoCheckpoint(0U);

  Exec(writer, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(writer, "INSERT INTO Items VALUES(1, 10)");

  // Pin an older snapshot in reader_a.
  ReadSession reader_a = Must(ReadSession::Open(db.path_string()));
  auto select_a = Must(reader_a.Prepare(Utf8View{"SELECT id, v FROM Items ORDER BY id"}));
  ASSERT_TRUE(select_a.statement.has_value());
  ASSERT_EQ(ReadStep::kRow, Must(select_a.statement->Step()));

  // Append more committed frames after reader_a's read mark.
  Exec(writer, "INSERT INTO Items VALUES(2, 20)");
  Exec(writer, "INSERT INTO Items VALUES(3, 30)");
  ASSERT_GT(std::filesystem::file_size(db.wal_path()), 0U);

  // PASSIVE checkpoint cannot backfill past reader_a's read mark.
  const auto passive = Must(writer.CheckpointWal(WriteSession::CheckpointMode::kPassive));
  EXPECT_TRUE(passive.busy);
  EXPECT_GT(passive.log_frames, 0U);
  EXPECT_LT(passive.checkpointed_frames, passive.log_frames);

  // Drain reader_a so its read-mark lock is released.
  ASSERT_EQ(ReadStep::kDone, Must(select_a.statement->Step()));
  ASSERT_TRUE(select_a.statement->Finalize().has_value());

  // FULL checkpoint backfills every remaining frame.
  const auto full = Must(writer.CheckpointWal(WriteSession::CheckpointMode::kFull));
  EXPECT_FALSE(full.busy);
  EXPECT_EQ(full.log_frames, full.checkpointed_frames);

  // Write one more row and run TRUNCATE checkpoint: -wal must shrink to 0 bytes!
  Exec(writer, "INSERT INTO Items VALUES(4, 40)");
  const auto trunc = Must(writer.CheckpointWal(WriteSession::CheckpointMode::kTruncate));
  EXPECT_FALSE(trunc.busy);
  EXPECT_EQ(0U, trunc.log_frames);
  EXPECT_EQ(0U, trunc.checkpointed_frames);
  EXPECT_EQ(0U, std::filesystem::file_size(db.wal_path()));

  // Subsequent writes restart the WAL cleanly from frame 1.
  Exec(writer, "INSERT INTO Items VALUES(5, 50)");
  EXPECT_GT(std::filesystem::file_size(db.wal_path()), 0U);
  EXPECT_EQ(5U, QueryRead(reader_a, "SELECT id FROM Items").size());
}

TEST(WalModeTest, AutoCheckpointTriggersAtConfiguredThreshold) {
  TempWalDatabase db{"wal-autocheckpoint"};
  WriteSession writer = Must(WriteSession::Open(db.path_string()));
  EXPECT_TRUE(Must(writer.SetWalMode(true)));
  writer.SetWalAutoCheckpoint(4U);
  EXPECT_EQ(4U, writer.wal_auto_checkpoint());

  Exec(writer, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  for (int i = 1; i <= 6; ++i) {
    Exec(writer,
         "INSERT INTO Items VALUES(" + std::to_string(i) + ", " + std::to_string(i * 10) + ")");
  }

  // Auto-checkpoint already backfilled frames, so a passive check finds all frames checkpointed
  // or nearly checkpointed (at most the trailing frames after the last threshold trigger).
  const auto ckpt = Must(writer.CheckpointWal(WriteSession::CheckpointMode::kPassive));
  EXPECT_FALSE(ckpt.busy);
  EXPECT_EQ(ckpt.log_frames, ckpt.checkpointed_frames);
  EXPECT_EQ(6U, Query(writer, "SELECT id FROM Items").size());
}

TEST(WalModeTest, CrashRecoveryRebuildsMissingShmAndIgnoresTornTrailingFrames) {
  TempWalDatabase db{"wal-crash-recovery"};
  {
    // Hold a second open handle so the first writer does NOT delete -wal on close, simulating
    // a crash that left -wal intact with uncheckpointed committed transactions!
    WriteSession anchor = Must(WriteSession::Open(db.path_string()));
    EXPECT_TRUE(Must(anchor.SetWalMode(true)));
    anchor.SetWalAutoCheckpoint(0U);
    Exec(anchor, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
    Exec(anchor, "INSERT INTO Items VALUES(1, 100)");

    WriteSession writer = Must(WriteSession::Open(db.path_string()));
    writer.SetWalAutoCheckpoint(0U);
    Exec(writer, "INSERT INTO Items VALUES(2, 200)");
    Exec(writer, "INSERT INTO Items VALUES(3, 300)");
    ASSERT_TRUE(std::filesystem::exists(db.wal_path()));

    // Copy the live -wal and main .db files before clean close deletes them.
    const std::filesystem::path saved_db = db.path_string() + ".saved";
    const std::filesystem::path saved_wal = db.path_string() + "-wal.saved";
    std::filesystem::copy_file(db.path(), saved_db,
                               std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(db.wal_path(), saved_wal,
                               std::filesystem::copy_options::overwrite_existing);
  }

  // Restore the crashed .db + -wal image WITHOUT -shm, and append torn/corrupt trailing bytes!
  const std::filesystem::path saved_db = db.path_string() + ".saved";
  const std::filesystem::path saved_wal = db.path_string() + "-wal.saved";
  struct SavedCleanup final {
    std::filesystem::path db_copy;
    std::filesystem::path wal_copy;
    ~SavedCleanup() noexcept {
      std::error_code ec;
      std::filesystem::remove(db_copy, ec);
      std::filesystem::remove(wal_copy, ec);
    }
  };
  const SavedCleanup cleanup{.db_copy = saved_db, .wal_copy = saved_wal};
  std::filesystem::rename(saved_db, db.path());
  std::filesystem::rename(saved_wal, db.wal_path());
  std::filesystem::remove(db.shm_path());
  {
    NativeVfs vfs;
    auto wal_file = Must(vfs.Open(db.wal_path().string(), FileOpenOptions{
                                                              .kind = FileKind::kWriteAheadLog,
                                                              .access = FileAccessMode::kReadWrite,
                                                          }));
    const FileSize cur = Must(wal_file.file->Size());
    std::vector<std::byte> junk(512U, std::byte{0xee});
    ASSERT_TRUE(wal_file.file->WriteAt(junk, FileOffset{cur.value()}).has_value());
  }

  // Opening with ReadSession alone must recover -shm from -wal and see all 3 committed rows!
  {
    ReadSession reader = Must(ReadSession::Open(db.path_string()));
    const auto rows = QueryRead(reader, "SELECT id, v FROM Items ORDER BY id");
    EXPECT_TRUE(reader.wal_mode());
    ASSERT_EQ(3U, rows.size());
    EXPECT_EQ(100, rows[0][1].integer_value());
    EXPECT_EQ(200, rows[1][1].integer_value());
    EXPECT_EQ(300, rows[2][1].integer_value());
  }

  // Opening with WriteSession allows further commits on top of the recovered WAL!
  {
    WriteSession writer = Must(WriteSession::Open(db.path_string()));
    Exec(writer, "INSERT INTO Items VALUES(4, 400)");
    const auto rows = Query(writer, "SELECT count(*), sum(v) FROM Items");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(4, rows[0][0].integer_value());
    EXPECT_EQ(1000, rows[0][1].integer_value());
  }
}

TEST(WalModeTest, SwitchingBackToDeleteModeRequiresExclusiveAccessAndRemovesSidecars) {
  TempWalDatabase db{"wal-to-delete"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  EXPECT_TRUE(Must(conn_a.SetWalMode(true)));
  conn_a.SetWalAutoCheckpoint(0U);
  Exec(conn_a, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(conn_a, "INSERT INTO Items VALUES(1, 42)");

  {
    ReadSession reader = Must(ReadSession::Open(db.path_string()));
    ASSERT_EQ(1U, QueryRead(reader, "SELECT id FROM Items").size());
    EXPECT_TRUE(reader.wal_mode());

    // While reader is attached to WAL, switching back to DELETE mode fails with kBusy!
    const auto blocked = conn_a.SetWalMode(false);
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(ErrorCode::kBusy, blocked.error().code());
    EXPECT_TRUE(conn_a.wal_mode());
  }

  // Once reader closes, switching back to DELETE succeeds, checkpoints, and deletes sidecars!
  EXPECT_FALSE(Must(conn_a.SetWalMode(false)));
  EXPECT_FALSE(conn_a.wal_mode());
  EXPECT_FALSE(std::filesystem::exists(db.wal_path()));
  EXPECT_FALSE(std::filesystem::exists(db.shm_path()));

  Exec(conn_a, "INSERT INTO Items VALUES(2, 84)");
  const auto rows = Query(conn_a, "SELECT id, v FROM Items ORDER BY id");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(42, rows[0][1].integer_value());
  EXPECT_EQ(84, rows[1][1].integer_value());
}

TEST(WalModeTest, MultiRegionWalIndexOver4062FramesRecoversAndCheckpoints) {
  TempWalDatabase db{"wal-multi-region"};
  constexpr std::size_t kPageSize = 512U;
  constexpr std::uint32_t kTotalFrames =
      kWalHashtableNPageOne + 80U;  // 4142 frames (regions 0 + 1)

  NativeVfs vfs;
  auto db_open = Must(vfs.Open(db.path_string(), FileOpenOptions{
                                                     .kind = FileKind::kMainDatabase,
                                                     .access = FileAccessMode::kReadWrite,
                                                     .create = true,
                                                 }));
  ASSERT_TRUE(db_open.file->Lock(DatabaseLock::kShared).has_value());

  {
    auto wal = Must(Wal::Open(vfs, *db_open.file, db.path_string(), ByteCount{kPageSize}, false));
    bool changed = false;
    ASSERT_TRUE(wal->BeginReadTransaction(changed).has_value());
    ASSERT_TRUE(wal->BeginWriteTransaction().has_value());

    std::vector<std::byte> page_buf(kPageSize, std::byte{0});
    for (std::uint32_t f = 1U; f <= kTotalFrames; ++f) {
      const std::uint32_t pgno = ((f - 1U) % 64U) + 1U;
      page_buf[0] = static_cast<std::byte>(f & 0xffU);
      page_buf[1] = static_cast<std::byte>((f >> 8U) & 0xffU);
      const WalFrameWrite frame{.page_number = PageNumber{pgno}, .bytes = page_buf};
      const std::uint32_t commit_pages = (f == kTotalFrames) ? 64U : 0U;
      ASSERT_TRUE(wal->AppendFrames(std::span{&frame, 1U}, commit_pages, std::nullopt).has_value());
    }
    ASSERT_TRUE(wal->EndWriteTransaction().has_value());
    ASSERT_TRUE(wal->EndReadTransaction().has_value());

    // Verify lookups return the latest frames from region 1 (> 4062)!
    ASSERT_TRUE(wal->BeginReadTransaction(changed).has_value());
    const auto latest_pg1 = Must(wal->FindFrame(PageNumber{1}));
    ASSERT_TRUE(latest_pg1.has_value());
    EXPECT_GT(*latest_pg1, kWalHashtableNPageOne);
    std::vector<std::byte> out(kPageSize);
    ASSERT_TRUE(wal->ReadFrame(*latest_pg1, out).has_value());
    EXPECT_EQ(static_cast<std::byte>(*latest_pg1 & 0xffU), out[0]);
    EXPECT_EQ(static_cast<std::byte>((*latest_pg1 >> 8U) & 0xffU), out[1]);
    ASSERT_TRUE(wal->EndReadTransaction().has_value());

    // Wipe -shm and force full multi-region recovery from -wal!
    ASSERT_TRUE(db_open.file->UnmapSharedMemory(SharedMemoryUnmapMode::kDelete).has_value());
  }

  // Reopen WAL without -shm -> RecoverIndex rebuilds regions 0 and 1, then TRUNCATE checkpoints!
  {
    auto wal = Must(Wal::Open(vfs, *db_open.file, db.path_string(), ByteCount{kPageSize}, false));
    bool changed = false;
    ASSERT_TRUE(wal->BeginReadTransaction(changed).has_value());
    EXPECT_EQ(kTotalFrames, wal->max_frame());
    const auto recovered_pg1 = Must(wal->FindFrame(PageNumber{1}));
    ASSERT_TRUE(recovered_pg1.has_value());
    EXPECT_GT(*recovered_pg1, kWalHashtableNPageOne);
    ASSERT_TRUE(wal->EndReadTransaction().has_value());

    const auto ckpt =
        Must(wal->Checkpoint(WalCheckpointMode::kTruncate, nullptr, nullptr, SyncMode::kNormal));
    EXPECT_FALSE(ckpt.busy);
    EXPECT_EQ(0U, ckpt.log_frames);
    ASSERT_TRUE(wal->Close(true).has_value());
  }
}

TEST(WalModeTest, CrossConnectionSchemaRefreshAndMultiThreadedReadersWriters) {
  TempWalDatabase db{"wal-multithread"};
  {
    WriteSession setup = Must(WriteSession::Open(db.path_string()));
    EXPECT_TRUE(Must(setup.SetWalMode(true)));
    Exec(setup, "CREATE TABLE Log(id INTEGER PRIMARY KEY, worker INTEGER, seq INTEGER)");
  }

  // Cross-connection schema refresh in WAL mode.
  {
    WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
    WriteSession conn_b = Must(WriteSession::Open(db.path_string()));
    auto insert_b = Must(conn_b.Prepare(Utf8View{"INSERT INTO Log(worker, seq) VALUES(?1, ?2)"}));
    ASSERT_TRUE(insert_b.statement.has_value());

    Exec(conn_a, "CREATE UNIQUE INDEX idx_log_worker_seq ON Log(worker, seq)");
    Exec(conn_a, "INSERT INTO Log(worker, seq) VALUES(99, 1)");

    ASSERT_TRUE(insert_b.statement->Bind(1, SqlValue::Integer(99)).has_value());
    ASSERT_TRUE(insert_b.statement->Bind(2, SqlValue::Integer(1)).has_value());
    const auto dup = insert_b.statement->Step();
    ASSERT_FALSE(dup.has_value());
    EXPECT_EQ(ErrorCode::kConstraint, dup.error().code());
    static_cast<void>(insert_b.statement->Finalize());
    Exec(conn_a, "DELETE FROM Log");
  }

  // Multi-threaded concurrent WAL writers + readers.
  constexpr int kWriters = 2;
  constexpr int kReaders = 2;
  constexpr int kRowsPerWriter = 30;
  std::atomic<bool> writers_done{false};
  std::atomic<int> total_reads{0};
  std::mutex error_mutex;
  std::vector<std::string> errors;
  auto record_error = [&](std::string msg) {
    const std::scoped_lock lock{error_mutex};
    errors.push_back(std::move(msg));
  };

  std::vector<std::thread> writer_threads;
  for (int w = 0; w < kWriters; ++w) {
    writer_threads.emplace_back([&, w]() {
      try {
        WriteSession writer = Must(WriteSession::Open(db.path_string()));
        writer.SetBusyTimeout(std::chrono::milliseconds{5000});
        auto stmt = Must(writer.Prepare(Utf8View{"INSERT INTO Log(worker, seq) VALUES(?1, ?2)"}));
        if (!stmt.statement.has_value()) {
          record_error("empty writer statement");
          return;
        }
        for (int seq = 0; seq < kRowsPerWriter; ++seq) {
          if (!stmt.statement->Bind(1, SqlValue::Integer(w)).has_value() ||
              !stmt.statement->Bind(2, SqlValue::Integer(seq)).has_value() ||
              Must(stmt.statement->Step()) != WriteStep::kDone ||
              !stmt.statement->Reset().has_value()) {
            record_error("writer execution failed");
            return;
          }
        }
        static_cast<void>(stmt.statement->Finalize());
      } catch (const std::exception& ex) {
        record_error(std::string{"writer exception: "} + ex.what());
      }
    });
  }

  std::vector<std::thread> reader_threads;
  for (int r = 0; r < kReaders; ++r) {
    reader_threads.emplace_back([&]() {
      try {
        ReadSession reader = Must(ReadSession::Open(db.path_string()));
        reader.SetBusyTimeout(std::chrono::milliseconds{5000});
        auto stmt = Must(reader.Prepare(Utf8View{"SELECT count(*) FROM Log"}));
        if (!stmt.statement.has_value()) {
          record_error("empty reader statement");
          return;
        }
        std::int64_t previous = 0;
        while (!writers_done.load(std::memory_order_acquire) || total_reads.load() == 0) {
          if (Must(stmt.statement->Step()) != ReadStep::kRow) {
            record_error("reader expected row");
            return;
          }
          const std::int64_t cur = stmt.statement->row()[0].integer_value().value_or(-1);
          if (cur < previous) {
            record_error("reader saw non-monotonic count");
            return;
          }
          previous = cur;
          if (Must(stmt.statement->Step()) != ReadStep::kDone ||
              !stmt.statement->Reset().has_value()) {
            record_error("reader finish failed");
            return;
          }
          total_reads.fetch_add(1, std::memory_order_relaxed);
        }
        static_cast<void>(stmt.statement->Finalize());
      } catch (const std::exception& ex) {
        record_error(std::string{"reader exception: "} + ex.what());
      }
    });
  }

  for (auto& t : writer_threads) {
    t.join();
  }
  writers_done.store(true, std::memory_order_release);
  for (auto& t : reader_threads) {
    t.join();
  }

  ASSERT_TRUE(errors.empty()) << errors.front();
  EXPECT_GT(total_reads.load(), 0);

  WriteSession verify = Must(WriteSession::Open(db.path_string()));
  const auto totals = Query(verify, "SELECT count(*), sum(seq) FROM Log");
  ASSERT_EQ(1U, totals.size());
  EXPECT_EQ(kWriters * kRowsPerWriter, totals[0][0].integer_value());
  EXPECT_EQ(kWriters * (kRowsPerWriter * (kRowsPerWriter - 1) / 2), totals[0][1].integer_value());
}

TEST(WalModeTest, FreshWriteSessionCanDisableWalBeforeAnyQuery) {
  TempWalDatabase db{"fresh-disable-wal"};
  {
    WriteSession setup = Must(WriteSession::Open(db.path_string()));
    EXPECT_TRUE(Must(setup.SetWalMode(true)));
    Exec(setup, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
    Exec(setup, "INSERT INTO Items VALUES(1, 77)");
  }

  // Open a brand-new WriteSession and call SetWalMode(false) BEFORE running any query!
  WriteSession fresh = Must(WriteSession::Open(db.path_string()));
  EXPECT_FALSE(Must(fresh.SetWalMode(false)));
  EXPECT_FALSE(fresh.wal_mode());
  EXPECT_FALSE(std::filesystem::exists(db.wal_path()));
  EXPECT_FALSE(std::filesystem::exists(db.shm_path()));

  // Reopening verifies page 1 was rewritten back to rollback-journal mode (version 1/1).
  ReadSession verify = Must(ReadSession::Open(db.path_string()));
  const auto rows = QueryRead(verify, "SELECT v FROM Items WHERE id = 1");
  EXPECT_FALSE(verify.wal_mode());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(77, rows[0][0].integer_value());
}

TEST(WalModeTest, ReadLockUpgradeAfterCheckpointAndPostCommitReadWithReadLockZero) {
  TempWalDatabase db{"wal-restart-readlock"};
  {
    WriteSession setup = Must(WriteSession::Open(db.path_string()));
    EXPECT_TRUE(Must(setup.SetWalMode(true)));
    setup.SetWalAutoCheckpoint(0U);
    Exec(setup, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
    Exec(setup, "INSERT INTO Items VALUES(1, 10)");
  }

  // Scenario A (C2a): conn_a begins DEFERRED read holding READ_LOCK(1) on uncheckpointed WAL,
  // conn_b finishes PASSIVE checkpoint (nBackfill == mxFrame), then conn_a upgrades to write ->
  // must NOT self-deadlock with kMisuse on READ_LOCK(1)!
  {
    WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
    WriteSession conn_b = Must(WriteSession::Open(db.path_string()));
    conn_a.SetWalAutoCheckpoint(0U);
    conn_b.SetWalAutoCheckpoint(0U);
    Exec(conn_b, "INSERT INTO Items VALUES(2, 20)");

    Exec(conn_a, "BEGIN DEFERRED");
    ASSERT_EQ(2U, Query(conn_a, "SELECT id FROM Items").size());
    const auto ckpt = Must(conn_b.CheckpointWal(WriteSession::CheckpointMode::kPassive));
    EXPECT_EQ(ckpt.log_frames, ckpt.checkpointed_frames);

    Exec(conn_a, "INSERT INTO Items VALUES(3, 30)");
    Exec(conn_a, "COMMIT");
    EXPECT_EQ(3U, Query(conn_b, "SELECT id FROM Items").size());
  }

  // Scenario B (C2b): Pager begins read on fully checkpointed WAL (READ_LOCK(0)), writes &
  // commits, and immediately reads the committed page BEFORE EndRead() -> must see new bytes!
  {
    NativeVfs vfs;
    auto pager = Must(Pager::OpenWritable(vfs, db.path_string()));
    ASSERT_TRUE(pager->BeginRead().has_value());
    EXPECT_EQ(JournalMode::kWal, pager->journal_mode());
    ASSERT_TRUE(pager->BeginWrite().has_value());
    {
      auto pin = Must(pager->WritePage(PageNumber{2}));
      auto bytes = Must(pin.mutable_bytes());
      bytes[4095] = std::byte{0x5e};
    }
    ASSERT_TRUE(pager->Commit().has_value());
    // Still in PagerState::kReader: read page 2 immediately from WAL!
    {
      auto check = Must(pager->ReadPage(PageNumber{2}));
      EXPECT_EQ(std::byte{0x5e}, check->bytes()[4095]);
    }
    ASSERT_TRUE(pager->EndRead().has_value());
  }
}

TEST(WalModeTest, SavepointRollbackAcrossWalRestartAndConcurrentCleanupHash) {
  // Scenario A (C3): Savepoint created before WAL restart, then rolled back after WAL restart!
  {
    TempWalDatabase db{"wal-sp-restart"};
    constexpr std::size_t kPageSize = 512U;
    NativeVfs vfs;
    auto db_file = Must(vfs.Open(db.path_string(), FileOpenOptions{
                                                       .kind = FileKind::kMainDatabase,
                                                       .access = FileAccessMode::kReadWrite,
                                                       .create = true,
                                                   }));
    ASSERT_TRUE(db_file.file->Lock(DatabaseLock::kShared).has_value());
    auto wal = Must(Wal::Open(vfs, *db_file.file, db.path_string(), ByteCount{kPageSize}, false));

    bool changed = false;
    std::vector<std::byte> p1(kPageSize, std::byte{0x11});
    std::vector<std::byte> p2(kPageSize, std::byte{0x22});
    std::vector<std::byte> p3(kPageSize, std::byte{0x33});

    // Commit frame 1, then checkpoint it so nBackfill == mxFrame == 1.
    ASSERT_TRUE(wal->BeginReadTransaction(changed).has_value());
    ASSERT_TRUE(wal->BeginWriteTransaction().has_value());
    const WalFrameWrite f1{.page_number = PageNumber{1}, .bytes = p1};
    ASSERT_TRUE(wal->AppendFrames(std::span{&f1, 1U}, 1U, SyncMode::kNormal).has_value());
    ASSERT_TRUE(wal->EndWriteTransaction().has_value());
    ASSERT_TRUE(wal->EndReadTransaction().has_value());
    const auto ckpt =
        Must(wal->Checkpoint(WalCheckpointMode::kPassive, nullptr, nullptr, SyncMode::kNormal));
    EXPECT_EQ(1U, ckpt.checkpointed_frames);

    // Next transaction starts at READ_LOCK(0) with mxFrame == 1 == nBackfill; take savepoint
    // BEFORE AppendFrames triggers WAL restart, append frame, rollback to savepoint, then commit!
    ASSERT_TRUE(wal->BeginReadTransaction(changed).has_value());
    ASSERT_TRUE(wal->BeginWriteTransaction().has_value());
    const WalSavepoint sp = wal->Savepoint();
    const WalFrameWrite f2{.page_number = PageNumber{1}, .bytes = p2};
    ASSERT_TRUE(wal->AppendFrames(std::span{&f2, 1U}, 0U, std::nullopt).has_value());
    // Rollback across the WAL restart must rewind to frame 0 cleanly!
    ASSERT_TRUE(wal->RollbackToSavepoint(sp).has_value());
    EXPECT_EQ(0U, wal->max_frame());
    // Now commit p3 cleanly and verify it survives -shm deletion & recovery!
    const WalFrameWrite f3{.page_number = PageNumber{1}, .bytes = p3};
    ASSERT_TRUE(wal->AppendFrames(std::span{&f3, 1U}, 1U, SyncMode::kNormal).has_value());
    ASSERT_TRUE(wal->EndWriteTransaction().has_value());
    ASSERT_TRUE(wal->EndReadTransaction().has_value());
    ASSERT_TRUE(db_file.file->UnmapSharedMemory(SharedMemoryUnmapMode::kDelete).has_value());
    wal->Detach();
    wal.reset();

    // Recover from -wal without -shm -> must recover p3 with valid checksum!
    ASSERT_TRUE(db_file.file->Lock(DatabaseLock::kShared).has_value());
    auto recovered =
        Must(Wal::Open(vfs, *db_file.file, db.path_string(), ByteCount{kPageSize}, false));
    ASSERT_TRUE(recovered->BeginReadTransaction(changed).has_value());
    EXPECT_EQ(1U, recovered->max_frame());
    const auto found = Must(recovered->FindFrame(PageNumber{1}));
    ASSERT_TRUE(found.has_value());
    std::vector<std::byte> out(kPageSize);
    ASSERT_TRUE(recovered->ReadFrame(*found, out).has_value());
    EXPECT_EQ(p3, out);
    ASSERT_TRUE(recovered->EndReadTransaction().has_value());
    ASSERT_TRUE(recovered->Close(true).has_value());
  }

  // Scenario B (C1): Concurrent reader continuously probes committed WAL frames while writer
  // repeatedly spills uncommitted frames and rolls back (CleanupHash must NEVER disrupt reader!).
  {
    TempWalDatabase db{"wal-concurrent-cleanup"};
    WriteSession writer = Must(WriteSession::Open(db.path_string()));
    EXPECT_TRUE(Must(writer.SetWalMode(true)));
    writer.SetWalAutoCheckpoint(0U);
    Exec(writer, "CREATE TABLE T(id INTEGER PRIMARY KEY, payload BLOB)");
    for (int i = 1; i <= 10; ++i) {
      Exec(writer, "INSERT INTO T VALUES(" + std::to_string(i) + ", zeroblob(1200))");
    }

    std::atomic<bool> stop{false};
    std::atomic<bool> reader_failed{false};
    std::thread reader_thread([&]() {
      ReadSession reader = Must(ReadSession::Open(db.path_string()));
      while (!stop.load(std::memory_order_acquire)) {
        const auto rows = QueryRead(reader, "SELECT count(*) FROM T");
        if (rows.size() != 1U || rows[0][0].integer_value() != 10) {
          reader_failed.store(true, std::memory_order_release);
          return;
        }
      }
    });

    for (int iter = 0; iter < 15; ++iter) {
      Exec(writer, "BEGIN IMMEDIATE");
      Exec(writer, "SAVEPOINT sp");
      Exec(writer, "INSERT INTO T VALUES(100, zeroblob(1500))");
      Exec(writer, "INSERT INTO T VALUES(101, zeroblob(1500))");
      Exec(writer, "ROLLBACK TO sp");
      Exec(writer, "ROLLBACK");
    }

    stop.store(true, std::memory_order_release);
    reader_thread.join();
    EXPECT_FALSE(reader_failed.load(std::memory_order_acquire));
  }
}

TEST(WalModeTest, CheckpointFullFallsBackToPassiveWhenWriteLockIsHeld) {
  TempWalDatabase db{"wal-ckpt-fallback"};
  WriteSession writer = Must(WriteSession::Open(db.path_string()));
  WriteSession ckpt_conn = Must(WriteSession::Open(db.path_string()));
  EXPECT_TRUE(Must(writer.SetWalMode(true)));
  writer.SetWalAutoCheckpoint(0U);
  Exec(writer, "CREATE TABLE Items(id INTEGER PRIMARY KEY, v INTEGER)");
  Exec(writer, "INSERT INTO Items VALUES(1, 10)");
  Exec(writer, "INSERT INTO Items VALUES(2, 20)");

  // writer holds WAL_WRITE_LOCK open in an active explicit transaction.
  Exec(writer, "BEGIN IMMEDIATE");
  Exec(writer, "INSERT INTO Items VALUES(3, 30)");

  // ckpt_conn runs FULL checkpoint with no busy handler: WAL_WRITE_LOCK is busy, so it must fall
  // back to PASSIVE, backfill previously committed frames (up to writer's read mark), and report
  // busy = true!
  const auto res = Must(ckpt_conn.CheckpointWal(WriteSession::CheckpointMode::kFull));
  EXPECT_TRUE(res.busy);
  EXPECT_GT(res.log_frames, 0U);
  EXPECT_GT(res.checkpointed_frames, 0U);

  Exec(writer, "COMMIT");
  const auto full = Must(ckpt_conn.CheckpointWal(WriteSession::CheckpointMode::kTruncate));
  EXPECT_FALSE(full.busy);
  EXPECT_EQ(0U, full.log_frames);
}

class SyncCountingFile final : public File {
 public:
  SyncCountingFile(std::unique_ptr<File> inner, std::atomic<std::size_t>* sync_counter) noexcept
      : inner_(std::move(inner)), sync_counter_(sync_counter) {}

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
    if (sync_counter_ != nullptr) {
      sync_counter_->fetch_add(1U, std::memory_order_relaxed);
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
  std::atomic<std::size_t>* sync_counter_ = nullptr;
};

class SyncCountingVfs final : public Vfs {
 public:
  std::atomic<std::size_t> db_syncs{0};
  std::atomic<std::size_t> wal_syncs{0};

 protected:
  [[nodiscard]] Result<OpenedFile> DoOpen(std::optional<std::string_view> path,
                                          FileOpenOptions options) override {
    auto opened = inner_.Open(path, options);
    if (!opened.has_value()) {
      return opened;
    }
    std::atomic<std::size_t>* counter = nullptr;
    if (options.kind == FileKind::kMainDatabase) {
      counter = &db_syncs;
    } else if (options.kind == FileKind::kWriteAheadLog) {
      counter = &wal_syncs;
    }
    opened->file = std::make_unique<SyncCountingFile>(std::move(opened->file), counter);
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
};

TEST(WalModeTest, SynchronousModesControlCommitAndCheckpointSyncsAndSkipUnmodifiedPage1) {
  const TempWalDatabase db{"wal-sync-modes"};
  {
    WriteSession setup = Must(WriteSession::Open(db.path_string()));
    EXPECT_TRUE(Must(setup.SetWalMode(true)));
    Exec(setup, "CREATE TABLE T(id INTEGER PRIMARY KEY, pad BLOB)");
    Exec(setup, "INSERT INTO T VALUES(1, zeroblob(100))");
    (void)Must(setup.CheckpointWal(WriteSession::CheckpointMode::kTruncate));
  }

  SyncCountingVfs vfs;
  auto pager = Must(Pager::OpenWritable(vfs, db.path_string()));
  pager->SetWalAutoCheckpoint(0U);

  const auto mutate_page2_and_commit = [&](std::byte tag) {
    ASSERT_TRUE(pager->BeginRead().has_value());
    EXPECT_EQ(JournalMode::kWal, pager->journal_mode());
    ASSERT_TRUE(pager->BeginWrite().has_value());
    {
      auto pin = Must(pager->WritePage(PageNumber{2}));
      const auto bytes = Must(pin.mutable_bytes());
      bytes[4095] = tag;
    }
    ASSERT_TRUE(pager->Commit().has_value());
    ASSERT_TRUE(pager->EndRead().has_value());
  };

  // FULL: commits sync the -wal file; checkpoint syncs both -wal and main .db.
  pager->SetSynchronousMode(SynchronousMode::kFull);
  vfs.db_syncs.store(0U);
  vfs.wal_syncs.store(0U);
  mutate_page2_and_commit(std::byte{0x11});
  EXPECT_EQ(1U, vfs.wal_syncs.load());
  EXPECT_EQ(0U, vfs.db_syncs.load());
  const auto full_ckpt = Must(pager->CheckpointWal(WalCheckpointMode::kPassive));
  // Only page 2 was modified (page 1 was not touched), so only 1 WAL frame was written!
  EXPECT_EQ(1U, full_ckpt.log_frames);
  EXPECT_EQ(1U, full_ckpt.checkpointed_frames);
  EXPECT_GE(vfs.wal_syncs.load(), 2U);
  EXPECT_GE(vfs.db_syncs.load(), 1U);
  (void)Must(pager->CheckpointWal(WalCheckpointMode::kTruncate));

  // NORMAL: commits do NOT sync -wal or .db; checkpoint syncs both -wal and main .db.
  pager->SetSynchronousMode(SynchronousMode::kNormal);
  vfs.db_syncs.store(0U);
  vfs.wal_syncs.store(0U);
  mutate_page2_and_commit(std::byte{0x22});
  mutate_page2_and_commit(std::byte{0x23});
  EXPECT_EQ(0U, vfs.wal_syncs.load());
  EXPECT_EQ(0U, vfs.db_syncs.load());
  const auto normal_ckpt = Must(pager->CheckpointWal(WalCheckpointMode::kPassive));
  EXPECT_EQ(2U, normal_ckpt.log_frames);
  EXPECT_EQ(2U, normal_ckpt.checkpointed_frames);
  EXPECT_GE(vfs.wal_syncs.load(), 1U);
  EXPECT_GE(vfs.db_syncs.load(), 1U);
  (void)Must(pager->CheckpointWal(WalCheckpointMode::kTruncate));

  // OFF: neither commit nor checkpoint syncs either file.
  pager->SetSynchronousMode(SynchronousMode::kOff);
  vfs.db_syncs.store(0U);
  vfs.wal_syncs.store(0U);
  mutate_page2_and_commit(std::byte{0x33});
  const auto off_ckpt = Must(pager->CheckpointWal(WalCheckpointMode::kPassive));
  EXPECT_EQ(1U, off_ckpt.log_frames);
  EXPECT_EQ(1U, off_ckpt.checkpointed_frames);
  (void)Must(pager->CheckpointWal(WalCheckpointMode::kTruncate));
  EXPECT_EQ(0U, vfs.wal_syncs.load());
  EXPECT_EQ(0U, vfs.db_syncs.load());

  // Verify the last committed byte survived across checkpoints.
  ASSERT_TRUE(pager->BeginRead().has_value());
  {
    const auto page2 = Must(pager->ReadPage(PageNumber{2}));
    EXPECT_EQ(std::byte{0x33}, page2->bytes()[4095]);
  }
  ASSERT_TRUE(pager->EndRead().has_value());
}

TEST(WalModeTest, FastWalReadsPointUpdatesSavepointsAndColdCacheLookups) {
  const TempWalDatabase db{"wal-fast-paths"};
  WriteSession conn_a = Must(WriteSession::Open(db.path_string()));
  WriteSession conn_b = Must(WriteSession::Open(db.path_string()));
  EXPECT_TRUE(Must(conn_a.SetWalMode(true)));
  Exec(conn_a, "PRAGMA synchronous = NORMAL");
  Exec(conn_b, "PRAGMA synchronous = NORMAL");
  Exec(conn_a, "CREATE TABLE T(id INTEGER PRIMARY KEY, k INTEGER, v INTEGER, pad TEXT)");
  Exec(conn_a, "CREATE INDEX idx_t_k ON T(k)");

  const auto prepare_stmt = [](WriteSession& session, std::string_view sql) -> WriteStatement {
    auto prepared = Must(session.Prepare(Utf8View{sql}));
    if (!prepared.statement.has_value()) {
      throw std::runtime_error("expected non-empty statement");
    }
    return std::move(*prepared.statement);
  };

  // Bulk insert > 3000 rows so the table & index span > 40 pages (coalesced WAL commit +
  // batched multi-run checkpoint).
  Exec(conn_a, "BEGIN");
  {
    WriteStatement ins =
        prepare_stmt(conn_a, "INSERT INTO T VALUES(?1, ?2, ?3, 'wal_fast_payload_0123456789')");
    for (std::int64_t i = 1; i <= 3000; ++i) {
      ASSERT_TRUE(ins.BindInt64(1, i).has_value());
      ASSERT_TRUE(ins.BindInt64(2, i * 13).has_value());
      ASSERT_TRUE(ins.BindInt64(3, i * 100).has_value());
      EXPECT_EQ(WriteStep::kDone, Must(ins.Step()));
      ASSERT_TRUE(ins.Reset().has_value());
    }
  }
  Exec(conn_a, "COMMIT");

  WriteStatement sel_id = prepare_stmt(conn_a, "SELECT v FROM T WHERE id = ?1");
  WriteStatement sel_k = prepare_stmt(conn_a, "SELECT v FROM T WHERE k = ?1");
  const auto query_one = [](WriteStatement& st, std::int64_t param) -> std::int64_t {
    EXPECT_TRUE(st.BindInt64(1, param).has_value());
    WriteStep step = WriteStep::kDone;
    if (!st.TryStepFast(step)) {
      step = Must(st.Step());
    }
    EXPECT_EQ(WriteStep::kRow, step);
    const std::optional<std::int64_t> maybe_value = st.row()[0].integer_value();
    EXPECT_TRUE(maybe_value.has_value());
    const std::int64_t value = maybe_value.value_or(0);
    if (!st.TryStepFast(step)) {
      step = Must(st.Step());
    }
    EXPECT_EQ(WriteStep::kDone, step);
    EXPECT_TRUE(st.Reset().has_value());
    return value;
  };

  // Repeated steady-state autocommit WAL reads hit TryBeginFastWalRead / TryEndFastWalRead.
  for (std::int64_t id : {1, 500, 1500, 3000, 1500}) {
    EXPECT_EQ(id * 100, query_one(sel_id, id));
    EXPECT_EQ(id * 100, query_one(sel_k, id * 13));
  }

  // Autocommit single-row point updates from conn_b hit clean-page WAL borrow + page-1 skip;
  // conn_a must immediately observe the updated values (WAL snapshot invalidation).
  WriteStatement upd_b = prepare_stmt(conn_b, "UPDATE T SET v = v + 7 WHERE id = ?1");
  for (std::int64_t id : {10, 1500, 2999}) {
    ASSERT_TRUE(upd_b.BindInt64(1, id).has_value());
    EXPECT_EQ(WriteStep::kDone, Must(upd_b.Step()));
    ASSERT_TRUE(upd_b.Reset().has_value());
    EXPECT_EQ((id * 100) + 7, query_one(sel_id, id));
    EXPECT_EQ((id * 100) + 7, query_one(sel_k, id * 13));
  }

  // Savepoint rollback in WAL mode after fast point update must discard rolled-back mutation.
  Exec(conn_b, "BEGIN");
  Exec(conn_b, "UPDATE T SET v = v + 1 WHERE id = 10");
  Exec(conn_b, "SAVEPOINT sp1");
  Exec(conn_b, "UPDATE T SET v = v + 1000 WHERE id = 10");
  Exec(conn_b, "ROLLBACK TO sp1");
  Exec(conn_b, "RELEASE sp1");
  Exec(conn_b, "COMMIT");
  EXPECT_EQ(1008, query_one(sel_id, 10));

  // Checkpoint both sequential and scattered WAL frames and verify cold-cache tiny-buffer reads.
  const auto ckpt = Must(conn_a.CheckpointWal(WriteSession::CheckpointMode::kTruncate));
  EXPECT_FALSE(ckpt.busy);
  EXPECT_EQ(0U, ckpt.log_frames);

  WriteSession cold = Must(WriteSession::Open(db.path_string()));
  Exec(cold, "PRAGMA cache_size = -64");
  WriteStatement cold_id = prepare_stmt(cold, "SELECT v FROM T WHERE id = ?1");
  WriteStatement cold_k = prepare_stmt(cold, "SELECT v FROM T WHERE k = ?1");
  for (int i = 0; i < 64; ++i) {
    const std::int64_t id = ((i * 197) % 3000) + 1;
    std::int64_t expected = id * 100;
    if (id == 10) {
      expected += 8;
    } else if (id == 1500 || id == 2999) {
      expected += 7;
    }
    EXPECT_EQ(expected, query_one(cold_id, id));
    EXPECT_EQ(expected, query_one(cold_k, id * 13));
  }
}

}  // namespace
}  // namespace modern_sqlite
