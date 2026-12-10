#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/session/write_session.hpp"

namespace {

using modern_sqlite::ByteCount;
using modern_sqlite::ByteView;
using modern_sqlite::DatabaseLock;
using modern_sqlite::DirectorySync;
using modern_sqlite::Error;
using modern_sqlite::ErrorCode;
using modern_sqlite::File;
using modern_sqlite::FileAccessMode;
using modern_sqlite::FileAccessQuery;
using modern_sqlite::FileKind;
using modern_sqlite::FileOffset;
using modern_sqlite::FileOpenOptions;
using modern_sqlite::FileProperties;
using modern_sqlite::FileSize;
using modern_sqlite::MutableByteView;
using modern_sqlite::NativeVfs;
using modern_sqlite::OpenedFile;
using modern_sqlite::Result;
using modern_sqlite::SharedMemoryLockMode;
using modern_sqlite::SharedMemoryLockOperation;
using modern_sqlite::SharedMemoryLockRange;
using modern_sqlite::SharedMemoryMapMode;
using modern_sqlite::SharedMemoryRegionIndex;
using modern_sqlite::SharedMemoryUnmapMode;
using modern_sqlite::SqlValue;
using modern_sqlite::SqlValueType;
using modern_sqlite::Status;
using modern_sqlite::SyncMode;
using modern_sqlite::SyncOptions;
using modern_sqlite::Utf8View;
using modern_sqlite::Vfs;
using modern_sqlite::WallClockTime;
using modern_sqlite::WriteSession;
using modern_sqlite::WriteStep;

class ScopedTempDir final {
 public:
  explicit ScopedTempDir(std::string_view label) {
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("modern_sqlite_durability_" + std::string{label} + "_" + std::to_string(stamp) + "_" +
            std::to_string(id));
    std::filesystem::create_directories(dir_);
  }

  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  [[nodiscard]] std::string FilePath(std::string_view name) const {
    return (dir_ / std::string{name}).string();
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return dir_; }

 private:
  std::filesystem::path dir_;
};

std::string FormatValue(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return "NULL";
    case SqlValueType::Integer:
      if (const auto v = value.integer_value(); v.has_value()) {
        return std::to_string(*v);
      }
      return "?";
    case SqlValueType::Real:
      if (const auto v = value.real_value(); v.has_value()) {
        return std::to_string(*v);
      }
      return "?";
    case SqlValueType::Text:
      if (const auto v = value.text_value(); v.has_value()) {
        return std::string{v->bytes()};
      }
      return "?";
    case SqlValueType::Blob:
      if (const auto v = value.blob_value(); v.has_value()) {
        return "<blob:" + std::to_string(v->size()) + ">";
      }
      return "?";
  }
  return "<unknown>";
}

Result<std::vector<std::string>> TryQueryFirstColumn(WriteSession& session, std::string_view sql) {
  auto prepared = session.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  std::vector<std::string> rows;
  if (!prepared->statement.has_value()) {
    return rows;
  }
  auto& stmt = *prepared->statement;
  while (true) {
    auto step = stmt.Step();
    if (!step.has_value()) {
      [[maybe_unused]] const Status ignored = stmt.Finalize();
      return std::unexpected(std::move(step.error()));
    }
    if (*step == WriteStep::Done) {
      break;
    }
    const auto vals = stmt.row();
    if (!vals.empty()) {
      rows.push_back(FormatValue(vals[0U]));
    }
  }
  auto finalized = stmt.Finalize();
  if (!finalized.has_value()) {
    return std::unexpected(std::move(finalized.error()));
  }
  return rows;
}

Status TryExec(WriteSession& session, std::string_view sql) {
  std::size_t offset = 0U;
  while (offset < sql.size()) {
    auto prepared = session.Prepare(Utf8View{sql.substr(offset)});
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (prepared->statement.has_value()) {
      auto& stmt = *prepared->statement;
      while (true) {
        auto step = stmt.Step();
        if (!step.has_value()) {
          [[maybe_unused]] const Status ignored = stmt.Finalize();
          return std::unexpected(std::move(step.error()));
        }
        if (*step == WriteStep::Done) {
          break;
        }
      }
      auto finalized = stmt.Finalize();
      if (!finalized.has_value()) {
        return std::unexpected(std::move(finalized.error()));
      }
    }
    if (prepared->next_offset.value() == 0U) {
      break;
    }
    offset += prepared->next_offset.value();
  }
  return {};
}

std::vector<std::string> QueryFirstColumn(WriteSession& session, std::string_view sql) {
  auto result = TryQueryFirstColumn(session, sql);
  EXPECT_TRUE(result.has_value()) << (result.has_value() ? "" : result.error().message());
  return result.has_value() ? std::move(*result) : std::vector<std::string>{};
}

void Exec(WriteSession& session, std::string_view sql) {
  const Status st = TryExec(session, sql);
  ASSERT_TRUE(st.has_value()) << (st.has_value() ? "" : st.error().message()) << " SQL: " << sql;
}

std::vector<std::byte> ReadDiskBytes(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input.is_open()) {
    return {};
  }
  const std::streamoff size = input.tellg();
  if (size <= 0) {
    return {};
  }
  input.seekg(0, std::ios::beg);
  std::vector<std::byte> bytes(static_cast<std::size_t>(size));
  input.read(reinterpret_cast<char*>(bytes.data()), size);
  return bytes;
}

void WriteDiskBytes(const std::filesystem::path& path, const std::vector<std::byte>& bytes) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!bytes.empty()) {
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
}

struct SyncCounters {
  std::size_t db_normal_syncs = 0U;
  std::size_t db_full_syncs = 0U;
  std::size_t journal_normal_syncs = 0U;
  std::size_t journal_full_syncs = 0U;
  std::size_t wal_normal_syncs = 0U;
  std::size_t wal_full_syncs = 0U;
  std::size_t journal_deletes_no_dir_sync = 0U;
  std::size_t journal_deletes_with_dir_sync = 0U;
};

struct CrashCheckpoint {
  std::map<std::string, std::vector<std::byte>> files;
  std::string last_write_path;
  std::uint64_t last_write_offset = 0U;
  std::vector<std::byte> last_write_prefix;
};

struct FaultState {
  NativeVfs base_vfs;
  SyncCounters counters;

  // Fault injection controls: fail the mutation operation when write_op_count == fault_at.
  bool fault_enabled = false;
  bool fault_triggered = false;
  std::size_t fault_at = 0U;
  std::size_t write_op_count = 0U;
  ErrorCode fault_code = ErrorCode::Io;

  // Crash/power-loss recording: tracks durable file images (updated on Sync/Delete) and
  // captures snapshots at every unsynced write boundary.
  bool record_power_loss = false;
  std::map<std::string, std::vector<std::byte>> durable_files;
  std::vector<CrashCheckpoint> power_loss_points;

  void ResetCounters() noexcept { counters = SyncCounters{}; }

  void ArmFault(std::size_t trigger_op, ErrorCode code) noexcept {
    fault_enabled = true;
    fault_triggered = false;
    fault_at = trigger_op;
    write_op_count = 0U;
    fault_code = code;
  }

  void DisarmFault() noexcept {
    fault_enabled = false;
    fault_triggered = false;
    write_op_count = 0U;
  }

  Status MaybeInjectFault(std::string_view op_name) {
    if (!fault_enabled) {
      return {};
    }
    if (fault_triggered) {
      return std::unexpected(
          Error::Create(fault_code, std::string{"injected "} + std::string{op_name}));
    }
    const std::size_t current = write_op_count++;
    if (current == fault_at) {
      fault_triggered = true;
      return std::unexpected(
          Error::Create(fault_code, std::string{"injected "} + std::string{op_name}));
    }
    return {};
  }

  void SyncDurableFile(const std::string& path) {
    if (!record_power_loss || path.empty()) {
      return;
    }
    durable_files[path] = ReadDiskBytes(std::filesystem::path{path});
  }

  void RecordVolatileWrite(const std::string& path, FileOffset offset, ByteView source) {
    if (!record_power_loss || path.empty()) {
      return;
    }
    CrashCheckpoint cp;
    cp.files = durable_files;
    cp.last_write_path = path;
    cp.last_write_offset = offset.value();
    const std::size_t torn_len = std::min<std::size_t>(source.size(), 512U);
    cp.last_write_prefix.assign(source.begin(),
                                source.begin() + static_cast<std::ptrdiff_t>(torn_len));
    power_loss_points.push_back(std::move(cp));
  }
};

class FaultInjectingFile final : public File {
 public:
  FaultInjectingFile(std::unique_ptr<File> inner, std::shared_ptr<FaultState> state, FileKind kind,
                     std::string path)
      : inner_(std::move(inner)), state_(std::move(state)), kind_(kind), path_(std::move(path)) {}

 protected:
  [[nodiscard]] Result<ByteCount> DoReadAt(MutableByteView destination,
                                           FileOffset offset) override {
    auto read = inner_->ReadAt(destination, offset);
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    return read->bytes_read();
  }

  [[nodiscard]] Status DoWriteAt(ByteView source, FileOffset offset) override {
    if (auto fault = state_->MaybeInjectFault("WriteAt"); !fault.has_value()) {
      return fault;
    }
    state_->RecordVolatileWrite(path_, offset, source);
    return inner_->WriteAt(source, offset);
  }

  [[nodiscard]] Status DoTruncate(FileSize size) override {
    if (auto fault = state_->MaybeInjectFault("Truncate"); !fault.has_value()) {
      return fault;
    }
    return inner_->Truncate(size);
  }

  [[nodiscard]] Status DoSync(SyncOptions options) override {
    if (auto fault = state_->MaybeInjectFault("Sync"); !fault.has_value()) {
      return fault;
    }
    auto synced = inner_->Sync(options);
    if (!synced.has_value()) {
      return synced;
    }
    const bool full = options.mode == SyncMode::Full;
    if (kind_ == FileKind::MainDatabase) {
      if (full) {
        ++state_->counters.db_full_syncs;
      } else {
        ++state_->counters.db_normal_syncs;
      }
    } else if (kind_ == FileKind::MainJournal) {
      if (full) {
        ++state_->counters.journal_full_syncs;
      } else {
        ++state_->counters.journal_normal_syncs;
      }
    } else if (kind_ == FileKind::WriteAheadLog) {
      if (full) {
        ++state_->counters.wal_full_syncs;
      } else {
        ++state_->counters.wal_normal_syncs;
      }
    }
    state_->SyncDurableFile(path_);
    return {};
  }

  [[nodiscard]] Result<FileSize> DoSize() override { return inner_->Size(); }
  [[nodiscard]] Status DoLock(DatabaseLock lock) override { return inner_->Lock(lock); }
  [[nodiscard]] Status DoUnlock(DatabaseLock lock) override { return inner_->Unlock(lock); }
  [[nodiscard]] Result<bool> DoHasReservedLock() override { return inner_->HasReservedLock(); }
  [[nodiscard]] std::optional<DatabaseLock> DoCurrentLock() const noexcept override {
    return inner_->current_lock();
  }

  [[nodiscard]] FileProperties DoProperties() const noexcept override {
    // Strip SafeAppend / Sequential so RollbackJournal exercises full two-phase sync barriers.
    const auto props = inner_->Properties();
    return FileProperties{
        .sector_size = props.has_value() ? props->sector_size : ByteCount{4096},
        .device_characteristics = {},
    };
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
  std::shared_ptr<FaultState> state_;
  FileKind kind_;
  std::string path_;
};

class FaultInjectingVfs final : public Vfs {
 public:
  explicit FaultInjectingVfs(std::shared_ptr<FaultState> state) : state_(std::move(state)) {}

 protected:
  [[nodiscard]] Result<OpenedFile> DoOpen(std::optional<std::string_view> path,
                                          FileOpenOptions options) override {
    auto opened = state_->base_vfs.Open(path, options);
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    std::string resolved;
    if (path.has_value()) {
      auto full = state_->base_vfs.FullPath(*path);
      resolved = full.has_value() ? std::move(*full) : std::string{*path};
    }
    return OpenedFile{
        .file = std::make_unique<FaultInjectingFile>(std::move(opened->file), state_, options.kind,
                                                     std::move(resolved)),
        .access = opened->access,
    };
  }

  [[nodiscard]] Status DoDelete(std::string_view path, DirectorySync directory_sync) override {
    const bool is_journal = path.ends_with("-journal");
    if (is_journal) {
      if (directory_sync == DirectorySync::Yes) {
        ++state_->counters.journal_deletes_with_dir_sync;
      } else {
        ++state_->counters.journal_deletes_no_dir_sync;
      }
    }
    auto deleted = state_->base_vfs.Delete(path, directory_sync);
    if (deleted.has_value() && state_->record_power_loss) {
      auto full = state_->base_vfs.FullPath(path);
      const std::string key = full.has_value() ? *full : std::string{path};
      if (directory_sync == DirectorySync::Yes || !is_journal) {
        state_->durable_files.erase(key);
      }
    }
    return deleted;
  }

  [[nodiscard]] Result<bool> DoAccess(std::string_view path, FileAccessQuery query) override {
    return state_->base_vfs.Access(path, query);
  }

  [[nodiscard]] Result<std::string> DoFullPath(std::string_view path) override {
    return state_->base_vfs.FullPath(path);
  }

  [[nodiscard]] Result<ByteCount> DoRandomBytes(MutableByteView output) override {
    auto st = state_->base_vfs.RandomBytes(output);
    if (!st.has_value()) {
      return std::unexpected(std::move(st.error()));
    }
    return ByteCount{output.size()};
  }

  [[nodiscard]] Result<std::chrono::microseconds> DoSleepFor(
      std::chrono::microseconds duration) override {
    return state_->base_vfs.SleepFor(duration);
  }

  [[nodiscard]] Result<WallClockTime> DoCurrentTime() override {
    return state_->base_vfs.CurrentTime();
  }

  [[nodiscard]] ByteCount DoMaximumPathLength() const noexcept override {
    return state_->base_vfs.MaximumPathLength();
  }

 private:
  std::shared_ptr<FaultState> state_;
};

TEST(DurabilityAndFaultInjectionTest, AllSixJournalModesDiskArtifactsAndSemantics) {
  const ScopedTempDir tmp{"journal-modes"};
  const std::string db_path = tmp.FilePath("modes.db");
  const std::filesystem::path journal_path{db_path + "-journal"};

  auto opened = WriteSession::Open(db_path);
  ASSERT_TRUE(opened.has_value()) << opened.error().message();
  WriteSession& session = *opened;

  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode"), (std::vector<std::string>{"delete"}));
  Exec(session, "CREATE TABLE items(id INTEGER PRIMARY KEY, val TEXT)");
  Exec(session, "INSERT INTO items VALUES (1, 'init')");
  EXPECT_FALSE(std::filesystem::exists(journal_path));

  // TRUNCATE: leaves a 0-byte -journal file after commit, supports full rollback & savepoints.
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = TRUNCATE"),
            (std::vector<std::string>{"truncate"}));
  Exec(session, "INSERT INTO items VALUES (2, 'trunc')");
  ASSERT_TRUE(std::filesystem::exists(journal_path));
  EXPECT_EQ(std::filesystem::file_size(journal_path), 0U);
  Exec(session, "BEGIN; INSERT INTO items VALUES (99, 'rolled'); ROLLBACK;");
  EXPECT_EQ(QueryFirstColumn(session, "SELECT count(*) FROM items"),
            (std::vector<std::string>{"2"}));
  ASSERT_TRUE(std::filesystem::exists(journal_path));
  EXPECT_EQ(std::filesystem::file_size(journal_path), 0U);

  // PERSIST: keeps non-empty -journal file with first 28 bytes zeroed; reuses across txns.
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = PERSIST"),
            (std::vector<std::string>{"persist"}));
  Exec(session, "INSERT INTO items VALUES (3, 'persisted')");
  ASSERT_TRUE(std::filesystem::exists(journal_path));
  const auto persist_bytes = ReadDiskBytes(journal_path);
  ASSERT_GE(persist_bytes.size(), 28U);
  for (std::size_t i = 0U; i < 28U; ++i) {
    EXPECT_EQ(persist_bytes[i], std::byte{0}) << "header byte " << i;
  }
  // Rollback and savepoint under PERSIST (smaller write inside oversized journal file).
  Exec(session,
       "BEGIN; INSERT INTO items VALUES (100, 'tmp'); SAVEPOINT s1; "
       "INSERT INTO items VALUES (101, 'tmp2'); ROLLBACK TO s1; ROLLBACK;");
  EXPECT_EQ(QueryFirstColumn(session, "SELECT count(*) FROM items"),
            (std::vector<std::string>{"3"}));

  // MEMORY: unlinks stale persistent -journal and journals strictly in RAM.
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = MEMORY"),
            (std::vector<std::string>{"memory"}));
  EXPECT_FALSE(std::filesystem::exists(journal_path));
  Exec(session, "INSERT INTO items VALUES (4, 'mem')");
  EXPECT_FALSE(std::filesystem::exists(journal_path));
  Exec(session,
       "BEGIN; INSERT INTO items VALUES (102, 'm1'); SAVEPOINT sp; "
       "INSERT INTO items VALUES (103, 'm2'); ROLLBACK TO sp; COMMIT;");
  EXPECT_EQ(QueryFirstColumn(session, "SELECT id FROM items ORDER BY id"),
            (std::vector<std::string>{"1", "2", "3", "4", "102"}));
  EXPECT_FALSE(std::filesystem::exists(journal_path));

  // OFF: zero journal file; SAVEPOINT rollback is a no-op; clean cache rollback reverts unspilled.
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = OFF"),
            (std::vector<std::string>{"off"}));
  Exec(session,
       "BEGIN; SAVEPOINT s_off; INSERT INTO items VALUES (5, 'off_ok'); "
       "ROLLBACK TO s_off; COMMIT;");
  EXPECT_EQ(QueryFirstColumn(session, "SELECT count(*) FROM items WHERE id = 5"),
            (std::vector<std::string>{"1"}));
  EXPECT_FALSE(std::filesystem::exists(journal_path));
  Exec(session, "BEGIN; INSERT INTO items VALUES (104, 'unspilled'); ROLLBACK;");
  EXPECT_EQ(QueryFirstColumn(session, "SELECT count(*) FROM items WHERE id = 104"),
            (std::vector<std::string>{"0"}));

  // Transition PERSIST -> WAL must not leave a stale -journal file on disk.
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = PERSIST"),
            (std::vector<std::string>{"persist"}));
  Exec(session, "INSERT INTO items VALUES (6, 'before_wal')");
  ASSERT_TRUE(std::filesystem::exists(journal_path));
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = WAL"),
            (std::vector<std::string>{"wal"}));
  EXPECT_FALSE(std::filesystem::exists(journal_path));
  Exec(session, "INSERT INTO items VALUES (7, 'in_wal')");

  // Transition WAL -> TRUNCATE directly.
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = TRUNCATE"),
            (std::vector<std::string>{"truncate"}));
  Exec(session, "INSERT INTO items VALUES (8, 'after_wal')");
  ASSERT_TRUE(std::filesystem::exists(journal_path));
  EXPECT_EQ(std::filesystem::file_size(journal_path), 0U);

  // Mid-transaction transitions: non-WAL <-> non-WAL allowed before dirtying, ignored after dirty.
  Exec(session, "BEGIN");
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = PERSIST"),
            (std::vector<std::string>{"persist"}));
  EXPECT_FALSE(TryExec(session, "PRAGMA journal_mode = WAL").has_value());
  Exec(session, "INSERT INTO items VALUES (9, 'dirty')");
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = DELETE"),
            (std::vector<std::string>{"persist"}));
  Exec(session, "COMMIT");
  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = DELETE"),
            (std::vector<std::string>{"delete"}));
  EXPECT_FALSE(std::filesystem::exists(journal_path));

  // Verify leaving TRUNCATE (0-byte -journal) removes the file for DELETE, MEMORY, OFF, and WAL.
  for (const std::string_view target_mode : {"DELETE", "MEMORY", "OFF"}) {
    EXPECT_EQ(QueryFirstColumn(session, "PRAGMA journal_mode = TRUNCATE"),
              (std::vector<std::string>{"truncate"}));
    Exec(session, "UPDATE items SET val = 'tr' WHERE id = 1");
    ASSERT_TRUE(std::filesystem::exists(journal_path)) << "target=" << target_mode;
    EXPECT_EQ(std::filesystem::file_size(journal_path), 0U) << "target=" << target_mode;
    EXPECT_EQ(
        QueryFirstColumn(session, "PRAGMA journal_mode = " + std::string{target_mode}),
        (std::vector<std::string>{
            target_mode == "DELETE" ? "delete" : (target_mode == "MEMORY" ? "memory" : "off")}))
        << "target=" << target_mode;
    EXPECT_FALSE(std::filesystem::exists(journal_path))
        << "stale 0-byte journal after " << target_mode;
  }

  // Empty-DB TRUNCATE -> WAL cleanup.
  {
    const std::string empty_db = tmp.FilePath("empty_trunc.db");
    const std::filesystem::path empty_journal{empty_db + "-journal"};
    WriteDiskBytes(empty_journal, {});
    ASSERT_TRUE(std::filesystem::exists(empty_journal));
    auto empty_sess = WriteSession::Open(empty_db);
    ASSERT_TRUE(empty_sess.has_value());
    EXPECT_EQ(QueryFirstColumn(*empty_sess, "PRAGMA journal_mode = WAL"),
              (std::vector<std::string>{"wal"}));
    EXPECT_FALSE(std::filesystem::exists(empty_journal));
  }

  // Concurrent active writer protection: Connection B leaving PERSIST must NEVER unlink
  // Connection A's active (not-yet-synced, zero-magic) rollback journal!
  {
    const std::string race_db = tmp.FilePath("concurrent_journal_race.db");
    const std::filesystem::path race_journal{race_db + "-journal"};
    auto conn_a = WriteSession::Open(race_db);
    auto conn_b = WriteSession::Open(race_db);
    ASSERT_TRUE(conn_a.has_value() && conn_b.has_value());
    Exec(*conn_a,
         "CREATE TABLE r(id INTEGER PRIMARY KEY, v INT);"
         "INSERT INTO r VALUES (1, 10);");
    EXPECT_EQ(QueryFirstColumn(*conn_b, "PRAGMA journal_mode = PERSIST"),
              (std::vector<std::string>{"persist"}));

    // Connection A holds Reserved lock with an active, unsynced zero-magic -journal.
    Exec(*conn_a, "BEGIN; UPDATE r SET v = 20 WHERE id = 1;");
    ASSERT_TRUE(std::filesystem::exists(race_journal));

    // Connection B leaves PERSIST -> DELETE while Connection A's write transaction is active.
    EXPECT_EQ(QueryFirstColumn(*conn_b, "PRAGMA journal_mode = DELETE"),
              (std::vector<std::string>{"delete"}));
    // Connection A's active journal MUST still exist!
    EXPECT_TRUE(std::filesystem::exists(race_journal));

    // Connection A rolls back cleanly using its intact journal, then commits a new update.
    Exec(*conn_a, "ROLLBACK");
    EXPECT_EQ(QueryFirstColumn(*conn_a, "SELECT v FROM r WHERE id = 1"),
              (std::vector<std::string>{"10"}));
    Exec(*conn_a, "UPDATE r SET v = 30 WHERE id = 1");
    EXPECT_EQ(QueryFirstColumn(*conn_b, "SELECT v FROM r WHERE id = 1"),
              (std::vector<std::string>{"30"}));
    EXPECT_EQ(QueryFirstColumn(*conn_b, "PRAGMA integrity_check"),
              (std::vector<std::string>{"ok"}));
  }

  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA integrity_check"), (std::vector<std::string>{"ok"}));

  // :memory: database supports toggling between memory and off only.
  auto mem_opened = WriteSession::Open(":memory:");
  ASSERT_TRUE(mem_opened.has_value());
  EXPECT_EQ(QueryFirstColumn(*mem_opened, "PRAGMA journal_mode"),
            (std::vector<std::string>{"memory"}));
  EXPECT_EQ(QueryFirstColumn(*mem_opened, "PRAGMA journal_mode = DELETE"),
            (std::vector<std::string>{"memory"}));
  EXPECT_EQ(QueryFirstColumn(*mem_opened, "PRAGMA journal_mode = OFF"),
            (std::vector<std::string>{"off"}));
  EXPECT_EQ(QueryFirstColumn(*mem_opened, "PRAGMA journal_mode = WAL"),
            (std::vector<std::string>{"off"}));
  EXPECT_EQ(QueryFirstColumn(*mem_opened, "PRAGMA journal_mode = MEMORY"),
            (std::vector<std::string>{"memory"}));
}

TEST(DurabilityAndFaultInjectionTest, SynchronousModesWireExactPagerAndJournalSyncBarriers) {
  const ScopedTempDir tmp{"sync-levels"};
  const std::string db_path = tmp.FilePath("sync.db");
  const auto state = std::make_shared<FaultState>();

  auto opened = WriteSession::Open(std::make_unique<FaultInjectingVfs>(state), db_path);
  ASSERT_TRUE(opened.has_value()) << opened.error().message();
  WriteSession& session = *opened;

  Exec(session, "CREATE TABLE kv(k INTEGER PRIMARY KEY, v TEXT)");

  // 1. DELETE mode across OFF / NORMAL / FULL / EXTRA.
  Exec(session, "PRAGMA journal_mode = DELETE");

  Exec(session, "PRAGMA synchronous = OFF");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (1, 'off')");
  EXPECT_EQ(state->counters.journal_normal_syncs, 0U);
  EXPECT_EQ(state->counters.journal_full_syncs, 0U);
  EXPECT_EQ(state->counters.db_normal_syncs, 0U);
  EXPECT_EQ(state->counters.db_full_syncs, 0U);
  EXPECT_EQ(state->counters.journal_deletes_with_dir_sync, 0U);
  EXPECT_EQ(state->counters.journal_deletes_no_dir_sync, 1U);

  Exec(session, "PRAGMA synchronous = NORMAL");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (2, 'normal')");
  EXPECT_EQ(state->counters.journal_normal_syncs, 1U);
  EXPECT_EQ(state->counters.journal_full_syncs, 0U);
  EXPECT_EQ(state->counters.db_normal_syncs, 1U);
  EXPECT_EQ(state->counters.db_full_syncs, 0U);
  EXPECT_EQ(state->counters.journal_deletes_with_dir_sync, 0U);

  Exec(session, "PRAGMA synchronous = FULL");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (3, 'full')");
  EXPECT_EQ(state->counters.journal_normal_syncs, 2U);
  EXPECT_EQ(state->counters.journal_full_syncs, 0U);
  EXPECT_EQ(state->counters.db_normal_syncs, 1U);
  EXPECT_EQ(state->counters.db_full_syncs, 0U);
  EXPECT_EQ(state->counters.journal_deletes_with_dir_sync, 0U);

  Exec(session, "PRAGMA synchronous = EXTRA");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (4, 'extra')");
  EXPECT_EQ(state->counters.journal_normal_syncs, 0U);
  EXPECT_EQ(state->counters.journal_full_syncs, 2U);
  EXPECT_EQ(state->counters.db_normal_syncs, 0U);
  EXPECT_EQ(state->counters.db_full_syncs, 1U);
  EXPECT_EQ(state->counters.journal_deletes_with_dir_sync, 1U);

  // 2. TRUNCATE & PERSIST sync barriers across OFF / NORMAL / FULL / EXTRA.
  Exec(session, "PRAGMA journal_mode = TRUNCATE");
  Exec(session, "PRAGMA synchronous = OFF");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (50, 'trunc_off')");
  EXPECT_EQ(state->counters.journal_normal_syncs, 0U);
  EXPECT_EQ(state->counters.journal_full_syncs, 0U);
  EXPECT_EQ(state->counters.db_normal_syncs, 0U);

  Exec(session, "PRAGMA synchronous = NORMAL");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (51, 'trunc_normal')");
  EXPECT_EQ(state->counters.journal_normal_syncs, 1U);
  EXPECT_EQ(state->counters.db_normal_syncs, 1U);

  Exec(session, "PRAGMA synchronous = FULL");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (52, 'trunc_full')");
  // 2 journal syncs (pre/post header publish) + 1 post-truncate sync.
  EXPECT_EQ(state->counters.journal_normal_syncs, 3U);
  EXPECT_EQ(state->counters.db_normal_syncs, 1U);

  Exec(session, "PRAGMA synchronous = EXTRA");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (5, 'trunc_extra')");
  EXPECT_EQ(state->counters.journal_full_syncs, 3U);
  EXPECT_EQ(state->counters.db_full_syncs, 1U);

  Exec(session, "PRAGMA journal_mode = PERSIST");
  Exec(session, "PRAGMA synchronous = OFF");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (60, 'persist_off')");
  EXPECT_EQ(state->counters.journal_normal_syncs, 0U);
  EXPECT_EQ(state->counters.db_normal_syncs, 0U);

  Exec(session, "PRAGMA synchronous = NORMAL");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (61, 'persist_normal')");
  // 1 journal sync (header publish) + 1 post-zero-header sync.
  EXPECT_EQ(state->counters.journal_normal_syncs, 2U);
  EXPECT_EQ(state->counters.db_normal_syncs, 1U);

  Exec(session, "PRAGMA synchronous = FULL");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (62, 'persist_full')");
  // 2 journal syncs (pre/post header publish) + 1 post-zero-header sync.
  EXPECT_EQ(state->counters.journal_normal_syncs, 3U);
  EXPECT_EQ(state->counters.db_normal_syncs, 1U);

  Exec(session, "PRAGMA synchronous = EXTRA");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (6, 'persist_extra')");
  EXPECT_EQ(state->counters.journal_full_syncs, 3U);
  EXPECT_EQ(state->counters.db_full_syncs, 1U);

  // 3. WAL mode with EXTRA uses SyncMode::Full on commit & checkpoint.
  Exec(session, "PRAGMA journal_mode = WAL");
  Exec(session, "PRAGMA wal_autocheckpoint = 0");
  state->ResetCounters();
  Exec(session, "INSERT INTO kv VALUES (7, 'wal_extra')");
  EXPECT_GE(state->counters.wal_full_syncs, 1U);
  EXPECT_EQ(state->counters.wal_normal_syncs, 0U);
  Exec(session, "PRAGMA wal_checkpoint(TRUNCATE)");
  EXPECT_GE(state->counters.db_full_syncs, 1U);

  EXPECT_EQ(QueryFirstColumn(session, "PRAGMA integrity_check"), (std::vector<std::string>{"ok"}));
}

TEST(DurabilityAndFaultInjectionTest,
     PostCommitPowerLossDurabilityUnderFullSyncForTruncateAndPersist) {
  for (const std::string_view mode : {"TRUNCATE", "PERSIST"}) {
    const ScopedTempDir tmp{"post_commit_full_" + std::string{mode}};
    const std::string db_path = tmp.FilePath("dur.db");
    const auto state = std::make_shared<FaultState>();

    {
      auto session = WriteSession::Open(std::make_unique<FaultInjectingVfs>(state), db_path);
      ASSERT_TRUE(session.has_value());
      Exec(*session, "PRAGMA journal_mode = " + std::string{mode});
      Exec(*session, "PRAGMA synchronous = FULL");
      Exec(*session, "CREATE TABLE t(id INTEGER PRIMARY KEY, v INT)");
      Exec(*session, "INSERT INTO t VALUES (1, 100)");

      state->record_power_loss = true;
      const auto full_db = state->base_vfs.FullPath(db_path);
      ASSERT_TRUE(full_db.has_value());
      state->durable_files[*full_db] = ReadDiskBytes(std::filesystem::path{*full_db});
      if (std::filesystem::exists(*full_db + "-journal")) {
        state->durable_files[*full_db + "-journal"] =
            ReadDiskBytes(std::filesystem::path{*full_db + "-journal"});
      }
      // Commit a transaction under FULL synchronous mode.
      Exec(*session, "UPDATE t SET v = 999 WHERE id = 1");
      state->record_power_loss = false;
    }

    // Power fails immediately AFTER COMMIT returns: durable_files MUST preserve v = 999!
    const ScopedTempDir crash_dir{"post_commit_crash"};
    const std::string crash_db = crash_dir.FilePath("dur.db");
    for (const auto& [orig_path, bytes] : state->durable_files) {
      WriteDiskBytes(crash_dir.path() / std::filesystem::path{orig_path}.filename(), bytes);
    }
    auto recovered = WriteSession::Open(crash_db);
    ASSERT_TRUE(recovered.has_value()) << mode;
    EXPECT_EQ(QueryFirstColumn(*recovered, "PRAGMA integrity_check"),
              (std::vector<std::string>{"ok"}))
        << mode;
    EXPECT_EQ(QueryFirstColumn(*recovered, "SELECT v FROM t WHERE id = 1"),
              (std::vector<std::string>{"999"}))
        << "mode=" << mode << " reverted a committed transaction on post-commit power loss!";
  }
}

TEST(DurabilityAndFaultInjectionTest, ExhaustiveIoAndEnospcFaultSweepPreservesAtomicity) {
  struct Scenario {
    std::string name;
    std::string journal_mode;
    std::string setup_sql;
    std::string txn_sql;
    std::string verify_sql;
    std::string pre_value;
    std::string post_value;
  };

  const std::vector<Scenario> scenarios{
      {
          .name = "delete_btree_index",
          .journal_mode = "DELETE",
          .setup_sql = "CREATE TABLE t(id INTEGER PRIMARY KEY, k TEXT, v INT);"
                       "CREATE INDEX idx_t_k ON t(k);"
                       "INSERT INTO t VALUES (1,'a',10),(2,'b',20),(3,'c',30);",
          .txn_sql = "BEGIN; UPDATE t SET v = v + 100 WHERE id <= 2; "
                     "INSERT INTO t VALUES (4,'d',40); DELETE FROM t WHERE id = 3; COMMIT;",
          .verify_sql = "SELECT sum(v) FROM t",
          .pre_value = "60",
          .post_value = "270",
      },
      {
          .name = "persist_without_rowid",
          .journal_mode = "PERSIST",
          .setup_sql = "CREATE TABLE wr(k TEXT PRIMARY KEY, n INT) WITHOUT ROWID;"
                       "CREATE INDEX idx_wr_n ON wr(n);"
                       "INSERT INTO wr VALUES ('alpha',1),('beta',2);",
          .txn_sql = "BEGIN; UPDATE wr SET n = 10 WHERE k = 'alpha'; "
                     "INSERT INTO wr VALUES ('gamma',30); COMMIT;",
          .verify_sql = "SELECT sum(n) FROM wr",
          .pre_value = "3",
          .post_value = "42",
      },
      {
          .name = "truncate_fts5_lsm",
          .journal_mode = "TRUNCATE",
          .setup_sql = "CREATE VIRTUAL TABLE docs USING fts5(title, body);"
                       "INSERT INTO docs VALUES ('one','alpha beta'),('two','beta gamma');",
          .txn_sql = "BEGIN; INSERT INTO docs VALUES ('three','alpha delta'); "
                     "INSERT INTO docs(docs) VALUES ('optimize'); COMMIT;",
          .verify_sql = "SELECT count(*) FROM docs WHERE docs MATCH 'alpha'",
          .pre_value = "1",
          .post_value = "2",
      },
      {
          .name = "wal_checkpoint_and_dml",
          .journal_mode = "WAL",
          .setup_sql = "CREATE TABLE w(id INTEGER PRIMARY KEY, pad TEXT);"
                       "INSERT INTO w VALUES (1, 'v1'),(2, 'v2');",
          .txn_sql = "BEGIN; UPDATE w SET pad = 'v1_new' WHERE id = 1; "
                     "INSERT INTO w VALUES (3, 'v3'); COMMIT;",
          .verify_sql = "SELECT count(*) || ':' || max(pad) FROM w",
          .pre_value = "2:v2",
          .post_value = "3:v3",
      },
      {
          .name = "delete_vacuum",
          .journal_mode = "DELETE",
          .setup_sql = "CREATE TABLE v(id INTEGER PRIMARY KEY, pad BLOB);"
                       "INSERT INTO v VALUES (1, zeroblob(3000)),(2, zeroblob(3000)),"
                       "(3, zeroblob(3000));"
                       "DELETE FROM v WHERE id = 2;",
          .txn_sql = "VACUUM;",
          .verify_sql = "SELECT count(*) || ':' || sum(id) FROM v",
          .pre_value = "2:4",
          .post_value = "2:4",
      },
      {
          .name = "persist_alter_table",
          .journal_mode = "PERSIST",
          .setup_sql = "CREATE TABLE alt(id INTEGER PRIMARY KEY, a INT, b INT);"
                       "INSERT INTO alt VALUES (1, 10, 20),(2, 30, 40);",
          .txn_sql = "BEGIN; ALTER TABLE alt ADD COLUMN c INT DEFAULT 5; "
                     "UPDATE alt SET a = a + 1; COMMIT;",
          .verify_sql = "SELECT sum(a) FROM alt",
          .pre_value = "40",
          .post_value = "42",
      },
  };

  for (const Scenario& sc : scenarios) {
    for (const ErrorCode code : {ErrorCode::Io, ErrorCode::Full}) {
      // Create clean template database once per scenario/error-code.
      const ScopedTempDir base_dir{"fault_base_" + sc.name};
      const std::string base_db = base_dir.FilePath("base.db");
      {
        auto setup = WriteSession::Open(base_db);
        ASSERT_TRUE(setup.has_value());
        Exec(*setup, "PRAGMA journal_mode = " + sc.journal_mode);
        Exec(*setup, "PRAGMA synchronous = FULL");
        Exec(*setup, sc.setup_sql);
        if (sc.journal_mode == "WAL") {
          Exec(*setup, "PRAGMA wal_checkpoint(TRUNCATE)");
        }
      }

      // Sweep fault injection at every single write/truncate/sync operation boundary!
      constexpr std::size_t kMaxFaultSteps = 64U;
      std::size_t tested_faults = 0U;
      for (std::size_t step = 0U; step < kMaxFaultSteps; ++step) {
        const ScopedTempDir iter_dir{"fault_iter"};
        const std::string iter_db = iter_dir.FilePath("iter.db");
        std::filesystem::copy_file(base_db, iter_db);
        if (std::filesystem::exists(base_db + "-journal")) {
          std::filesystem::copy_file(base_db + "-journal", iter_db + "-journal");
        }

        const auto state = std::make_shared<FaultState>();
        {
          auto session = WriteSession::Open(std::make_unique<FaultInjectingVfs>(state), iter_db);
          ASSERT_TRUE(session.has_value()) << sc.name << " step=" << step;
          Exec(*session, "PRAGMA journal_mode = " + sc.journal_mode);
          Exec(*session, "PRAGMA synchronous = FULL");
          state->ArmFault(step, code);
          const Status st = TryExec(*session, sc.txn_sql);
          const bool triggered = state->fault_triggered;
          state->DisarmFault();
          if (!triggered) {
            ASSERT_TRUE(st.has_value())
                << sc.name << " step=" << step << " err=" << st.error().message();
            break;
          }
          EXPECT_FALSE(st.has_value()) << sc.name << " fault at step=" << step << " was ignored";
          ++tested_faults;
        }

        // Reopen with a completely fresh NativeVfs WriteSession -> hot-journal / WAL recovery!
        auto recovered = WriteSession::Open(iter_db);
        ASSERT_TRUE(recovered.has_value())
            << sc.name << " reopen failed at step=" << step << ": " << recovered.error().message();
        EXPECT_EQ(QueryFirstColumn(*recovered, "PRAGMA integrity_check"),
                  (std::vector<std::string>{"ok"}))
            << sc.name << " integrity failed at step=" << step;
        const auto observed = QueryFirstColumn(*recovered, sc.verify_sql);
        ASSERT_EQ(observed.size(), 1U);
        EXPECT_TRUE(observed[0] == sc.pre_value || observed[0] == sc.post_value)
            << sc.name << " non-atomic state at step=" << step << ": got=" << observed[0]
            << " expected=" << sc.pre_value << " or " << sc.post_value;
      }
      EXPECT_GT(tested_faults, 0U) << sc.name;
    }
  }
}

TEST(DurabilityAndFaultInjectionTest, PowerLossAndTorn512ByteSectorRecoverySweep) {
  for (const std::string_view mode : {"DELETE", "TRUNCATE", "PERSIST", "WAL"}) {
    const ScopedTempDir tmp{"powerloss_" + std::string{mode}};
    const std::string db_path = tmp.FilePath("pl.db");
    const auto state = std::make_shared<FaultState>();

    {
      auto session = WriteSession::Open(std::make_unique<FaultInjectingVfs>(state), db_path);
      ASSERT_TRUE(session.has_value());
      Exec(*session, "PRAGMA journal_mode = " + std::string{mode});
      Exec(*session, "PRAGMA synchronous = EXTRA");
      Exec(*session, "CREATE TABLE ledger(id INTEGER PRIMARY KEY, bal INT, tag TEXT)");
      Exec(*session, "CREATE INDEX idx_ledger_tag ON ledger(tag)");
      Exec(*session, "INSERT INTO ledger VALUES (1, 1000, 'acct1'),(2, 1000, 'acct2')");
      if (mode == "WAL") {
        Exec(*session, "PRAGMA wal_checkpoint(TRUNCATE)");
      }
      // Snapshot clean durable baseline right before the target atomic transfer.
      state->record_power_loss = true;
      auto full_db = state->base_vfs.FullPath(db_path);
      ASSERT_TRUE(full_db.has_value());
      state->durable_files[*full_db] = ReadDiskBytes(std::filesystem::path{*full_db});
      if (std::filesystem::exists(*full_db + "-journal")) {
        state->durable_files[*full_db + "-journal"] =
            ReadDiskBytes(std::filesystem::path{*full_db + "-journal"});
      }
      if (std::filesystem::exists(*full_db + "-wal")) {
        state->durable_files[*full_db + "-wal"] =
            ReadDiskBytes(std::filesystem::path{*full_db + "-wal"});
      }

      Exec(*session,
           "BEGIN; UPDATE ledger SET bal = bal - 250 WHERE id = 1; "
           "UPDATE ledger SET bal = bal + 250 WHERE id = 2; "
           "INSERT INTO ledger VALUES (3, 0, 'audit'); COMMIT;");
      state->record_power_loss = false;
    }

    ASSERT_FALSE(state->power_loss_points.empty()) << "mode=" << mode;
    for (std::size_t idx = 0U; idx < state->power_loss_points.size(); ++idx) {
      const CrashCheckpoint& cp = state->power_loss_points[idx];
      for (const bool apply_torn_sector : {false, true}) {
        const ScopedTempDir crash_dir{"crash_copy"};
        const std::string crash_db = crash_dir.FilePath("pl.db");

        for (const auto& [orig_path, bytes] : cp.files) {
          const std::string filename = std::filesystem::path{orig_path}.filename().string();
          WriteDiskBytes(crash_dir.path() / filename, bytes);
        }
        if (apply_torn_sector && !cp.last_write_path.empty() && !cp.last_write_prefix.empty()) {
          const std::string filename =
              std::filesystem::path{cp.last_write_path}.filename().string();
          const std::filesystem::path target = crash_dir.path() / filename;
          auto bytes = ReadDiskBytes(target);
          const std::size_t needed =
              static_cast<std::size_t>(cp.last_write_offset) + cp.last_write_prefix.size();
          if (bytes.size() < needed) {
            bytes.resize(needed, std::byte{0});
          }
          std::ranges::copy(cp.last_write_prefix,
                            bytes.begin() + static_cast<std::ptrdiff_t>(cp.last_write_offset));
          WriteDiskBytes(target, bytes);
        }

        auto recovered = WriteSession::Open(crash_db);
        ASSERT_TRUE(recovered.has_value())
            << "mode=" << mode << " cp=" << idx << " torn=" << apply_torn_sector
            << " err=" << recovered.error().message();
        EXPECT_EQ(QueryFirstColumn(*recovered, "PRAGMA integrity_check"),
                  (std::vector<std::string>{"ok"}))
            << "mode=" << mode << " cp=" << idx << " torn=" << apply_torn_sector;
        // Conservation invariant: total balance must ALWAYS be 2000, and either pre (2 rows)
        // or post (3 rows, bal1=750, bal2=1250).
        const auto summary =
            QueryFirstColumn(*recovered, "SELECT count(*) || ':' || sum(bal) FROM ledger");
        ASSERT_EQ(summary.size(), 1U);
        EXPECT_TRUE(summary[0] == "2:2000" || summary[0] == "3:2000")
            << "mode=" << mode << " cp=" << idx << " torn=" << apply_torn_sector
            << " summary=" << summary[0];
      }
    }
  }
}

TEST(DurabilityAndFaultInjectionTest, PersistOversizedJournalReusesFileAndRecoversHotCrash) {
  const ScopedTempDir tmp{"persist-oversized"};
  const std::string db_path = tmp.FilePath("oversized.db");
  const std::filesystem::path journal_path{db_path + "-journal"};
  const auto state = std::make_shared<FaultState>();

  {
    auto session = WriteSession::Open(std::make_unique<FaultInjectingVfs>(state), db_path);
    ASSERT_TRUE(session.has_value());
    Exec(*session, "PRAGMA journal_mode = PERSIST");
    Exec(*session, "PRAGMA synchronous = EXTRA");
    Exec(*session, "CREATE TABLE big(id INTEGER PRIMARY KEY, pad BLOB)");
    // Transaction 1: modify many pages to grow the persisted -journal file.
    Exec(*session,
         "BEGIN;"
         "INSERT INTO big VALUES (1, zeroblob(3500)),(2, zeroblob(3500)),"
         "(3, zeroblob(3500)),(4, zeroblob(3500)),(5, zeroblob(3500)),"
         "(6, zeroblob(3500)),(7, zeroblob(3500)),(8, zeroblob(3500));"
         "COMMIT;");
    Exec(*session, "BEGIN; UPDATE big SET pad = zeroblob(3501); COMMIT;");
    ASSERT_TRUE(std::filesystem::exists(journal_path));
    const std::uintmax_t large_journal_size = std::filesystem::file_size(journal_path);
    EXPECT_GT(large_journal_size, 16384U);

    // Transaction 2: tiny 1-row update reuses the large -journal without shrinking it.
    Exec(*session, "UPDATE big SET pad = zeroblob(10) WHERE id = 1");
    EXPECT_EQ(std::filesystem::file_size(journal_path), large_journal_size);

    // Transaction 3: simulate power loss mid-commit of a tiny update inside the large -journal.
    state->record_power_loss = true;
    auto full_db = state->base_vfs.FullPath(db_path);
    ASSERT_TRUE(full_db.has_value());
    state->durable_files[*full_db] = ReadDiskBytes(std::filesystem::path{*full_db});
    state->durable_files[*full_db + "-journal"] =
        ReadDiskBytes(std::filesystem::path{*full_db + "-journal"});
    Exec(*session, "UPDATE big SET pad = zeroblob(20) WHERE id = 1");
    state->record_power_loss = false;
    EXPECT_EQ(std::filesystem::file_size(journal_path), large_journal_size);
  }

  ASSERT_FALSE(state->power_loss_points.empty());
  for (std::size_t idx = 0U; idx < state->power_loss_points.size(); ++idx) {
    const ScopedTempDir crash_dir{"oversized_crash"};
    const std::string crash_db = crash_dir.FilePath("oversized.db");
    for (const auto& [orig_path, bytes] : state->power_loss_points[idx].files) {
      WriteDiskBytes(crash_dir.path() / std::filesystem::path{orig_path}.filename(), bytes);
    }
    auto recovered = WriteSession::Open(crash_db);
    ASSERT_TRUE(recovered.has_value()) << "cp=" << idx;
    EXPECT_EQ(QueryFirstColumn(*recovered, "PRAGMA integrity_check"),
              (std::vector<std::string>{"ok"}))
        << "cp=" << idx;
    const auto len = QueryFirstColumn(*recovered, "SELECT length(pad) FROM big WHERE id = 1");
    ASSERT_EQ(len.size(), 1U);
    EXPECT_TRUE(len[0] == "10" || len[0] == "20") << "cp=" << idx << " len=" << len[0];
    EXPECT_EQ(QueryFirstColumn(*recovered, "SELECT count(*) FROM big"),
              (std::vector<std::string>{"8"}))
        << "cp=" << idx;
  }
}

}  // namespace
