#ifndef MODERN_SQLITE_TESTS_UNIT_PAGER_WRITE_PAGER_UNIT_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_PAGER_WRITE_PAGER_UNIT_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "write_pager_test_support.hpp"

#if defined(_WIN32)
#include "tests/support/windows_temporary_directory.hpp"
#endif

namespace modern_sqlite::write_pager_unit_test_support {

inline constexpr std::string_view kInputPath = "writable.db";
inline constexpr std::string_view kCanonicalPath = "/canonical/writable.db";
inline constexpr std::size_t kPageSize = 512;
inline constexpr std::uint32_t kSqliteVersion = 3'054'000;

void Store32(MutableByteView bytes, std::size_t offset, std::uint32_t value);
struct DatabaseImageFormat {
  std::uint8_t write_version = 1;
  std::uint8_t read_version = 1;
};

[[nodiscard]] std::vector<std::byte> MakeDatabaseImage(std::uint32_t page_count = 2,
                                                       DatabaseImageFormat format = {});
struct MemoryFileState {
  std::vector<std::byte> bytes;
  std::vector<std::byte> durable_bytes;
  bool present = true;
  bool durable_present = true;
  bool writes_are_durable = false;
  FileProperties properties{
      .sector_size = ByteCount{kPageSize},
      .device_characteristics = {},
  };
  DatabaseLock lock = DatabaseLock::None;
  std::vector<DatabaseLock> locks;
  std::vector<DatabaseLock> unlocks;
  std::optional<DatabaseLock> failing_lock;
  std::optional<DatabaseLock> failing_unlock;
  std::optional<std::size_t> failing_read_attempt;
  std::optional<std::size_t> failing_write_attempt;
  std::optional<std::pair<FileOffset, ByteCount>> short_read;
  int lock_failures_remaining = 0;
  int unlock_failures_remaining = 0;
  int sync_failures_remaining = 0;
  int truncate_failures_remaining = 0;
  int size_failures_remaining = 0;
  bool partial_write_before_failure = false;
  std::size_t read_count = 0;
  std::size_t read_attempt_count = 0;
  std::size_t write_attempt_count = 0;
  std::size_t sync_count = 0;
  std::size_t write_count = 0;
  std::size_t truncate_count = 0;
};

struct MemoryVfsState {
  std::map<std::string, std::shared_ptr<MemoryFileState>, std::less<>> files;
  std::vector<std::shared_ptr<MemoryFileState>> temporary_files;
  std::vector<std::string> trace;
  std::vector<std::pair<std::string, FileOpenOptions>> opens;
  std::vector<std::string> accesses;
  std::size_t full_path_count = 0;
  std::optional<std::string> failing_delete;
  std::optional<ErrorCode> failing_temporary_open;
  int delete_failures_remaining = 0;
  bool unlink_before_delete_failure = false;
  std::optional<std::size_t> fail_after_mutation;
  std::size_t mutation_count = 0;
  bool mutation_cut_triggered = false;

  [[nodiscard]] bool CutAfterMutation() {
    ++mutation_count;
    if (fail_after_mutation == mutation_count) {
      mutation_cut_triggered = true;
      fail_after_mutation.reset();
      return true;
    }
    return false;
  }

  void Crash() {
    for (auto& [path, file] : files) {
      static_cast<void>(path);
      file->bytes = file->durable_bytes;
      file->present = file->durable_present;
      file->lock = DatabaseLock::None;
    }
    for (const std::shared_ptr<MemoryFileState>& file : temporary_files) {
      file->bytes = file->durable_bytes;
      file->present = file->durable_present;
      file->lock = DatabaseLock::None;
    }
  }
};

class MemoryFile final : public File {
 public:
  MemoryFile(std::shared_ptr<MemoryFileState> state, std::shared_ptr<MemoryVfsState> vfs_state,
             std::string name, FileAccessMode access, bool delete_on_close)
      : state_(std::move(state)),
        vfs_state_(std::move(vfs_state)),
        name_(std::move(name)),
        access_(access),
        delete_on_close_(delete_on_close) {}

  ~MemoryFile() override {
    state_->lock = DatabaseLock::None;
    if (delete_on_close_) {
      state_->present = false;
      state_->bytes.clear();
    }
  }

 private:
  [[nodiscard]] Result<ByteCount> DoReadAt(MutableByteView destination,
                                           FileOffset offset) override {
    ++state_->read_attempt_count;
    if (state_->failing_read_attempt == state_->read_attempt_count) {
      state_->failing_read_attempt.reset();
      vfs_state_->trace.push_back("read-error:" + name_);
      return std::unexpected(Error::Create(ErrorCode::Io, "injected read failure"));
    }
    if (offset.value() > std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "test offset is too large"));
    }
    const auto start = static_cast<std::size_t>(offset.value());
    if (start >= state_->bytes.size()) {
      return ByteCount{0};
    }
    ++state_->read_count;
    std::size_t count = std::min(destination.size(), state_->bytes.size() - start);
    if (state_->short_read.has_value() && state_->short_read->first == offset &&
        destination.size() > state_->short_read->second.value()) {
      count = std::min(count, state_->short_read->second.value());
      state_->short_read.reset();
      vfs_state_->trace.push_back("read-short:" + name_);
    }
    std::ranges::copy_n(state_->bytes.begin() + static_cast<std::ptrdiff_t>(start),
                        static_cast<std::ptrdiff_t>(count), destination.begin());
    return ByteCount{count};
  }

  [[nodiscard]] Status DoWriteAt(ByteView source, FileOffset offset) override {
    if (access_ != FileAccessMode::ReadWrite) {
      return std::unexpected(Error::Create(ErrorCode::ReadOnly, "test file is read-only"));
    }
    if (offset.value() > std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "test offset is too large"));
    }
    const auto start = static_cast<std::size_t>(offset.value());
    if (source.size() > std::numeric_limits<std::size_t>::max() - start) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "test write is too large"));
    }
    const std::size_t end = start + source.size();
    ++state_->write_attempt_count;
    if (state_->failing_write_attempt == state_->write_attempt_count) {
      state_->failing_write_attempt.reset();
      if (state_->partial_write_before_failure && !source.empty()) {
        const std::size_t partial_size = std::max<std::size_t>(1, source.size() / 2U);
        const std::size_t partial_end = start + partial_size;
        if (partial_end > state_->bytes.size()) {
          state_->bytes.resize(partial_end);
        }
        std::ranges::copy_n(source.begin(), static_cast<std::ptrdiff_t>(partial_size),
                            state_->bytes.begin() + static_cast<std::ptrdiff_t>(start));
        state_->present = true;
        if (state_->writes_are_durable) {
          state_->durable_bytes = state_->bytes;
          state_->durable_present = true;
        }
      }
      vfs_state_->trace.push_back("write-error:" + name_);
      return std::unexpected(Error::Create(ErrorCode::Io, "injected write failure"));
    }
    if (end > state_->bytes.size()) {
      state_->bytes.resize(end);
    }
    std::ranges::copy(source, state_->bytes.begin() + static_cast<std::ptrdiff_t>(start));
    state_->present = true;
    if (state_->writes_are_durable) {
      state_->durable_bytes = state_->bytes;
      state_->durable_present = true;
    }
    ++state_->write_count;
    vfs_state_->trace.push_back("write:" + name_);
    if (vfs_state_->CutAfterMutation()) {
      return std::unexpected(Error::Create(ErrorCode::Io, "injected crash after write"));
    }
    return {};
  }

  [[nodiscard]] Status DoTruncate(FileSize size) override {
    if (access_ != FileAccessMode::ReadWrite) {
      return std::unexpected(Error::Create(ErrorCode::ReadOnly, "test file is read-only"));
    }
    if (size.value() > std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "test size is too large"));
    }
    if (state_->truncate_failures_remaining > 0) {
      --state_->truncate_failures_remaining;
      vfs_state_->trace.push_back("truncate-error:" + name_);
      return std::unexpected(Error::Create(ErrorCode::Io, "injected truncate failure"));
    }
    state_->bytes.resize(static_cast<std::size_t>(size.value()));
    state_->present = true;
    if (state_->writes_are_durable) {
      state_->durable_bytes = state_->bytes;
      state_->durable_present = true;
    }
    ++state_->truncate_count;
    vfs_state_->trace.push_back("truncate:" + name_);
    if (vfs_state_->CutAfterMutation()) {
      return std::unexpected(Error::Create(ErrorCode::Io, "injected crash after truncate"));
    }
    return {};
  }

  [[nodiscard]] Status DoSync(SyncOptions) override {
    if (state_->sync_failures_remaining > 0) {
      --state_->sync_failures_remaining;
      vfs_state_->trace.push_back("sync-error:" + name_);
      return std::unexpected(Error::Create(ErrorCode::Io, "injected sync failure"));
    }
    ++state_->sync_count;
    state_->durable_bytes = state_->bytes;
    state_->durable_present = state_->present;
    vfs_state_->trace.push_back("sync:" + name_);
    if (vfs_state_->CutAfterMutation()) {
      return std::unexpected(Error::Create(ErrorCode::Io, "injected crash after sync"));
    }
    return {};
  }

  [[nodiscard]] Result<FileSize> DoSize() override {
    if (state_->size_failures_remaining > 0) {
      --state_->size_failures_remaining;
      return std::unexpected(Error::Create(ErrorCode::Io, "injected size failure"));
    }
    return FileSize{state_->bytes.size()};
  }

  [[nodiscard]] Status DoLock(DatabaseLock lock) override {
    state_->locks.push_back(lock);
    if (state_->failing_lock == lock && state_->lock_failures_remaining > 0) {
      --state_->lock_failures_remaining;
      return std::unexpected(Error::Create(ErrorCode::Busy, "injected lock conflict"));
    }
    state_->lock = lock;
    return {};
  }

  [[nodiscard]] Status DoUnlock(DatabaseLock lock) override {
    state_->unlocks.push_back(lock);
    if (state_->failing_unlock == lock && state_->unlock_failures_remaining > 0) {
      --state_->unlock_failures_remaining;
      return std::unexpected(Error::Create(ErrorCode::Io, "injected unlock failure"));
    }
    state_->lock = lock;
    return {};
  }

  [[nodiscard]] Result<bool> DoHasReservedLock() override {
    return state_->lock >= DatabaseLock::Reserved;
  }

  [[nodiscard]] FileProperties DoProperties() const noexcept override { return state_->properties; }

  [[nodiscard]] Result<std::optional<MutableByteView>> DoMapSharedMemory(
      SharedMemoryRegionIndex, ByteCount, SharedMemoryMapMode) override {
    return std::optional<MutableByteView>{};
  }

  [[nodiscard]] Status DoLockSharedMemory(SharedMemoryLockRange, SharedMemoryLockOperation,
                                          SharedMemoryLockMode) override {
    return {};
  }

  void DoSharedMemoryBarrier() noexcept override {}

  [[nodiscard]] Status DoUnmapSharedMemory(SharedMemoryUnmapMode) override { return {}; }

  std::shared_ptr<MemoryFileState> state_;
  std::shared_ptr<MemoryVfsState> vfs_state_;
  std::string name_;
  FileAccessMode access_;
  bool delete_on_close_;
};

class MemoryVfs final : public Vfs {
 public:
  explicit MemoryVfs(std::shared_ptr<MemoryVfsState> state) : state_(std::move(state)) {}

 private:
  [[nodiscard]] Result<OpenedFile> DoOpen(std::optional<std::string_view> path,
                                          FileOpenOptions options) override {
    const std::string name = path.has_value() ? std::string{*path} : "<temporary>";
    state_->opens.emplace_back(name, options);

    std::shared_ptr<MemoryFileState> file_state;
    if (!path.has_value()) {
      if (state_->failing_temporary_open.has_value()) {
        const ErrorCode code = *state_->failing_temporary_open;
        state_->failing_temporary_open.reset();
        return std::unexpected(Error::Create(code, "injected temporary open failure"));
      }
      file_state = std::make_shared<MemoryFileState>();
      file_state->durable_present = false;
      state_->temporary_files.push_back(file_state);
    } else {
      const auto existing = state_->files.find(*path);
      if (existing == state_->files.end()) {
        if (!options.create) {
          return std::unexpected(Error::Create(ErrorCode::NotFound, "test file is absent"));
        }
        file_state = std::make_shared<MemoryFileState>();
        file_state->durable_present = false;
        state_->files.emplace(std::string{*path}, file_state);
      } else {
        file_state = existing->second;
        if (!file_state->present && !options.create) {
          return std::unexpected(Error::Create(ErrorCode::NotFound, "test file is absent"));
        }
        if (options.exclusive_create && file_state->present) {
          return std::unexpected(Error::Create(ErrorCode::CannotOpen, "test file already exists"));
        }
      }
    }
    file_state->present = true;
    return OpenedFile{
        .file = std::make_unique<MemoryFile>(file_state, state_, name, options.access,
                                             options.delete_on_close),
        .access = options.access,
    };
  }

  [[nodiscard]] Status DoDelete(std::string_view path, DirectorySync) override {
    const auto file = state_->files.find(path);
    if (file == state_->files.end() || !file->second->present) {
      return std::unexpected(Error::Create(ErrorCode::NotFound, "test file is absent"));
    }
    if (state_->failing_delete == path && state_->delete_failures_remaining > 0) {
      --state_->delete_failures_remaining;
      if (state_->unlink_before_delete_failure) {
        file->second->present = false;
        file->second->bytes.clear();
        file->second->durable_present = false;
        file->second->durable_bytes.clear();
      }
      state_->trace.push_back("delete-error:" + std::string{path});
      return std::unexpected(Error::Create(ErrorCode::Io, "injected delete failure"));
    }
    file->second->present = false;
    file->second->bytes.clear();
    file->second->durable_present = false;
    file->second->durable_bytes.clear();
    state_->trace.push_back("delete:" + std::string{path});
    if (state_->CutAfterMutation()) {
      return std::unexpected(Error::Create(ErrorCode::Io, "injected crash after delete"));
    }
    return {};
  }

  [[nodiscard]] Result<bool> DoAccess(std::string_view path, FileAccessQuery) override {
    state_->accesses.emplace_back(path);
    const auto file = state_->files.find(path);
    return file != state_->files.end() && file->second->present;
  }

  [[nodiscard]] Result<std::string> DoFullPath(std::string_view path) override {
    ++state_->full_path_count;
    if (path == kInputPath) {
      return std::string{kCanonicalPath};
    }
    return std::string{path};
  }

  [[nodiscard]] Result<ByteCount> DoRandomBytes(MutableByteView output) override {
    std::ranges::fill(output, std::byte{0x5a});
    return ByteCount{output.size()};
  }

  [[nodiscard]] Result<std::chrono::microseconds> DoSleepFor(
      std::chrono::microseconds duration) override {
    return duration;
  }

  [[nodiscard]] Result<WallClockTime> DoCurrentTime() override { return WallClockTime{}; }

  [[nodiscard]] ByteCount DoMaximumPathLength() const noexcept override { return ByteCount{512}; }

  std::shared_ptr<MemoryVfsState> state_;
};

class WritableEnvironment final {
 public:
  explicit WritableEnvironment(std::vector<std::byte> database = MakeDatabaseImage())
      : state(std::make_shared<MemoryVfsState>()),
        main(std::make_shared<MemoryFileState>()),
        vfs(state) {
    main->bytes = std::move(database);
    main->durable_bytes = main->bytes;
    state->files.emplace(std::string{kCanonicalPath}, main);
  }

  [[nodiscard]] bool JournalPresent() const {
    const auto journal = state->files.find(std::string{kCanonicalPath} + "-journal");
    return journal != state->files.end() && journal->second->present;
  }

  [[nodiscard]] std::size_t TraceIndex(std::string_view event) const {
    const auto iterator = std::ranges::find(state->trace, event);
    return iterator == state->trace.end()
               ? std::numeric_limits<std::size_t>::max()
               : static_cast<std::size_t>(std::distance(state->trace.begin(), iterator));
  }

  [[nodiscard]] std::shared_ptr<MemoryFileState> PrepareJournalFile() {
    const std::string path = std::string{kCanonicalPath} + "-journal";
    auto journal = std::make_shared<MemoryFileState>();
    journal->present = false;
    journal->durable_present = false;
    state->files.insert_or_assign(path, journal);
    return journal;
  }

  [[nodiscard]] std::shared_ptr<MemoryFileState> JournalFile() const {
    return state->files.at(std::string{kCanonicalPath} + "-journal");
  }

  void Crash() { state->Crash(); }

  std::shared_ptr<MemoryVfsState> state;
  std::shared_ptr<MemoryFileState> main;
  MemoryVfs vfs;
};

class TemporaryDirectory final {
 public:
  TemporaryDirectory() {
#if !defined(_WIN32)
    std::error_code error;
    const std::filesystem::path base = std::filesystem::temp_directory_path(error);
    if (error) {
      return;
    }
    path_ = (base / "modern-sqlite-write-pager-XXXXXX").string();
    valid_ = ::mkdtemp(path_.data()) != nullptr;
#endif
  }

  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

  ~TemporaryDirectory() {
#if !defined(_WIN32)
    if (valid_) {
      std::error_code error;
      std::filesystem::remove_all(path_, error);
    }
#endif
  }

  [[nodiscard]] bool valid() const noexcept {
#if defined(_WIN32)
    return true;
#else
    return valid_;
#endif
  }
  [[nodiscard]] std::filesystem::path DatabasePath() const {
#if defined(_WIN32)
    return native_directory_.NativePath(kDatabaseName);
#else
    return std::filesystem::path{path_} / kDatabaseName;
#endif
  }

  [[nodiscard]] std::string Utf8DatabasePath() const {
#if defined(_WIN32)
    return native_directory_.Path(kDatabaseName);
#else
    return DatabasePath().string();
#endif
  }

 private:
  static constexpr std::string_view kDatabaseName = "database-\xc3\xa9.sqlite";
#if defined(_WIN32)
  test_support::WindowsTemporaryDirectory native_directory_;
#else
  std::string path_;
  bool valid_ = false;
#endif
};

[[nodiscard]] bool WriteBytes(const std::filesystem::path& path, ByteView bytes);
[[nodiscard]] std::unique_ptr<Pager> OpenWritable(WritableEnvironment& environment,
                                                  std::size_t cache_pages = 4);
[[nodiscard]] std::unique_ptr<Pager> OpenEphemeral(WritableEnvironment& environment,
                                                   std::size_t cache_pages = 1);
[[nodiscard]] std::unique_ptr<Pager> OpenEphemeralMemory(WritableEnvironment& environment,
                                                         std::size_t cache_pages);
[[nodiscard]] bool CommitOnePageChange(WritableEnvironment& environment);
[[nodiscard]] bool CommitSpilledChange(WritableEnvironment& environment);
[[nodiscard]] bool DirtyFivePages(Pager& pager, std::uint32_t marker_base);
[[nodiscard]] bool CommitMultipleJournalCohorts(WritableEnvironment& environment);
[[nodiscard]] std::unique_ptr<Pager> PrepareMixedJournalCohorts(WritableEnvironment& environment);
[[nodiscard]] bool RollbackMixedJournalCohorts(WritableEnvironment& environment);
[[nodiscard]] std::unique_ptr<Pager> PrepareMixedSavepointCohorts(
    WritableEnvironment& environment, std::optional<JournalSavepointId>& savepoint);
[[nodiscard]] bool RollbackMixedSavepointCohorts(WritableEnvironment& environment);
[[nodiscard]] bool RollbackSpilledChange(WritableEnvironment& environment);
[[nodiscard]] bool CommitGrowth(WritableEnvironment& environment, bool skip_tail_write);
[[nodiscard]] bool CommitAfterSavepointGrowth(WritableEnvironment& environment);
[[nodiscard]] bool CommitShrink(WritableEnvironment& environment);
[[nodiscard]] bool RecoverWritableImage(WritableEnvironment& environment);

}  // namespace modern_sqlite::write_pager_unit_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_PAGER_WRITE_PAGER_UNIT_TEST_SUPPORT_HPP
