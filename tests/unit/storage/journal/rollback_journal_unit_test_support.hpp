#ifndef MODERN_SQLITE_TESTS_UNIT_STORAGE_JOURNAL_ROLLBACK_JOURNAL_UNIT_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_STORAGE_JOURNAL_ROLLBACK_JOURNAL_UNIT_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/storage/journal/rollback_journal.hpp"

namespace modern_sqlite::rollback_journal_test_support {

inline constexpr std::array<std::byte, 8> kJournalMagic{
    std::byte{0xd9}, std::byte{0xd5}, std::byte{0x05}, std::byte{0xf9},
    std::byte{0x20}, std::byte{0xa1}, std::byte{0x63}, std::byte{0xd7},
};

struct IoEvent {
  std::string operation;
  std::string path;
  std::uint64_t offset = 0;
  std::size_t size = 0;
  SyncOptions sync_options{};
  DirectorySync directory_sync = DirectorySync::No;
};

struct MemoryFileState {
  std::vector<std::byte> bytes;
  std::vector<std::byte> durable_bytes;
  FileProperties properties{
      .sector_size = ByteCount{4096},
      .device_characteristics = DeviceCharacteristics{},
  };
  std::string path;
  std::vector<IoEvent>* events = nullptr;
  std::size_t sync_calls = 0;
  std::optional<std::size_t> failing_sync_call;
  bool fail_publish_write = false;
  bool fail_next_read = false;
  std::optional<std::uint64_t> failing_read_offset;
  std::optional<std::pair<FileOffset, ByteCount>> short_read;
  bool fail_next_size = false;
  bool fail_next_write = false;
  std::size_t write_calls = 0;
  std::optional<std::size_t> failing_write_call;
  bool fail_next_truncate = false;
};

void RecordEvent(const MemoryFileState& state, std::string operation, std::uint64_t offset = 0,
                 std::size_t size = 0, SyncOptions sync_options = {},
                 DirectorySync directory_sync = DirectorySync::No);
class MemoryFile final : public File {
 public:
  explicit MemoryFile(std::shared_ptr<MemoryFileState> state) : state_(std::move(state)) {}

 protected:
  Result<ByteCount> DoReadAt(MutableByteView destination, FileOffset offset) override {
    RecordEvent(*state_, "read", offset.value(), destination.size());
    if (state_->fail_next_read) {
      state_->fail_next_read = false;
      return std::unexpected(Error::Create(ErrorCode::Io, "injected memory-file read failure"));
    }
    if (state_->failing_read_offset == offset.value()) {
      state_->failing_read_offset.reset();
      return std::unexpected(Error::Create(ErrorCode::Io, "injected record read failure"));
    }
    if (offset.value() > std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "memory-file offset is too large"));
    }
    const auto start = static_cast<std::size_t>(offset.value());
    if (start >= state_->bytes.size()) {
      return ByteCount{0};
    }
    std::size_t count = std::min(destination.size(), state_->bytes.size() - start);
    if (state_->short_read.has_value() && state_->short_read->first == offset) {
      count = std::min(count, state_->short_read->second.value());
      state_->short_read.reset();
    }
    std::ranges::copy(ByteView{state_->bytes}.subspan(start, count), destination.begin());
    return ByteCount{count};
  }

  Status DoWriteAt(ByteView source, FileOffset offset) override {
    RecordEvent(*state_, "write", offset.value(), source.size());
    ++state_->write_calls;
    if (state_->fail_next_write) {
      state_->fail_next_write = false;
      return std::unexpected(Error::Create(ErrorCode::Io, "injected memory-file write failure"));
    }
    if (state_->failing_write_call == state_->write_calls) {
      state_->failing_write_call.reset();
      return std::unexpected(Error::Create(ErrorCode::Io, "injected memory-file write failure"));
    }
    if (offset.value() > std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "memory-file offset is too large"));
    }
    const auto start = static_cast<std::size_t>(offset.value());
    if (source.size() > std::numeric_limits<std::size_t>::max() - start) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "memory-file write is too large"));
    }
    const std::size_t end = start + source.size();
    if (state_->bytes.size() < end) {
      state_->bytes.resize(end);
    }
    if (state_->fail_publish_write && offset.value() == 0U && source.size() == 12U) {
      state_->fail_publish_write = false;
      state_->bytes[start] = source.front();
      return std::unexpected(
          Error::Create(ErrorCode::Io, "injected torn journal-header publication"));
    }
    std::ranges::copy(source, state_->bytes.begin() + static_cast<std::ptrdiff_t>(start));
    return {};
  }

  Status DoTruncate(FileSize size) override {
    RecordEvent(*state_, "truncate", size.value());
    if (state_->fail_next_truncate) {
      state_->fail_next_truncate = false;
      return std::unexpected(Error::Create(ErrorCode::Io, "injected memory-file truncate failure"));
    }
    if (size.value() > std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "memory-file size is too large"));
    }
    state_->bytes.resize(static_cast<std::size_t>(size.value()));
    return {};
  }

  Status DoSync(SyncOptions options) override {
    RecordEvent(*state_, "sync", 0, 0, options);
    ++state_->sync_calls;
    if (state_->failing_sync_call == state_->sync_calls) {
      state_->failing_sync_call.reset();
      return std::unexpected(Error::Create(ErrorCode::Io, "injected memory-file sync failure"));
    }
    state_->durable_bytes = state_->bytes;
    return {};
  }

  Result<FileSize> DoSize() override {
    RecordEvent(*state_, "size");
    if (state_->fail_next_size) {
      state_->fail_next_size = false;
      return std::unexpected(Error::Create(ErrorCode::Io, "injected memory-file size failure"));
    }
    return FileSize{state_->bytes.size()};
  }

  Status DoLock(DatabaseLock) override { return {}; }
  Status DoUnlock(DatabaseLock) override { return {}; }
  Result<bool> DoHasReservedLock() override { return false; }
  [[nodiscard]] FileProperties DoProperties() const noexcept override { return state_->properties; }

  Result<std::optional<MutableByteView>> DoMapSharedMemory(SharedMemoryRegionIndex, ByteCount,
                                                           SharedMemoryMapMode) override {
    return std::optional<MutableByteView>{};
  }

  Status DoLockSharedMemory(SharedMemoryLockRange, SharedMemoryLockOperation,
                            SharedMemoryLockMode) override {
    return {};
  }

  void DoSharedMemoryBarrier() noexcept override {}
  Status DoUnmapSharedMemory(SharedMemoryUnmapMode) override { return {}; }

 private:
  std::shared_ptr<MemoryFileState> state_;
};

class MemoryVfs final : public Vfs {
 public:
  FileProperties journal_properties{
      .sector_size = ByteCount{8192},
      .device_characteristics = DeviceCharacteristics{}.With(DeviceCapability::Sequential),
  };
  std::vector<IoEvent> events;
  std::size_t open_calls = 0;
  std::optional<Error> open_error;
  std::optional<Error> delete_error;
  std::optional<Error> access_error;
  std::optional<Error> randomness_error;
  bool throw_bad_alloc_on_open = false;
  bool throw_bad_alloc_on_full_path = false;
  bool unlink_before_delete_error = false;
  std::optional<std::size_t> temporary_write_failure_call;

  [[nodiscard]] const std::vector<std::byte>& Bytes(std::string_view path) const {
    return files_.at(std::string{path})->bytes;
  }

  [[nodiscard]] std::vector<std::byte>& MutableBytes(std::string_view path) {
    return files_.at(std::string{path})->bytes;
  }

  [[nodiscard]] const std::vector<std::byte>& TemporaryBytes(std::size_t index) const {
    return temporary_files_.at(index)->bytes;
  }

  [[nodiscard]] std::vector<std::byte>& MutableTemporaryBytes(std::size_t index) {
    return temporary_files_.at(index)->bytes;
  }

  [[nodiscard]] std::size_t temporary_file_count() const noexcept {
    return temporary_files_.size();
  }

  [[nodiscard]] bool HasFile(std::string_view path) const {
    return files_.contains(std::string{path});
  }

  void PutFile(std::string path, std::vector<std::byte> bytes = {}) {
    auto state = std::make_shared<MemoryFileState>();
    state->bytes = std::move(bytes);
    state->durable_bytes = state->bytes;
    state->properties = journal_properties;
    state->path = path;
    state->events = &events;
    files_.insert_or_assign(std::move(path), std::move(state));
  }

  void FailSync(std::string_view path, std::size_t relative_call) {
    auto& state = *files_.at(std::string{path});
    state.failing_sync_call = state.sync_calls + relative_call;
  }

  void FailPublishWrite(std::string_view path) {
    files_.at(std::string{path})->fail_publish_write = true;
  }

  void FailNextRead(std::string_view path) { files_.at(std::string{path})->fail_next_read = true; }

  void FailReadAt(std::string_view path, std::uint64_t offset) {
    files_.at(std::string{path})->failing_read_offset = offset;
  }

  void ShortReadAt(std::string_view path, FileOffset offset, ByteCount maximum_bytes) {
    files_.at(std::string{path})->short_read = std::pair{offset, maximum_bytes};
  }

  void FailNextSize(std::string_view path) { files_.at(std::string{path})->fail_next_size = true; }

  void FailNextWrite(std::string_view path) {
    files_.at(std::string{path})->fail_next_write = true;
  }

  void FailTemporaryWriteCall(std::size_t call) { temporary_write_failure_call = call; }

  void FailNextTruncate(std::string_view path) {
    files_.at(std::string{path})->fail_next_truncate = true;
  }

  void Crash() {
    for (auto& [path, state] : files_) {
      static_cast<void>(path);
      state->bytes = state->durable_bytes;
    }
    for (const auto& state : temporary_files_) {
      state->bytes = state->durable_bytes;
    }
  }

  void ClearEvents() { events.clear(); }

 protected:
  Result<OpenedFile> DoOpen(std::optional<std::string_view> path,
                            FileOpenOptions options) override {
    ++open_calls;
    if (throw_bad_alloc_on_open) {
      throw_bad_alloc_on_open = false;
      throw std::bad_alloc{};
    }
    if (open_error.has_value()) {
      return std::unexpected(*open_error);
    }
    std::shared_ptr<MemoryFileState> state;
    if (path.has_value()) {
      const std::string key{*path};
      const auto found = files_.find(key);
      if (found == files_.end()) {
        if (!options.create) {
          return std::unexpected(Error::Create(ErrorCode::NotFound, "memory file is absent"));
        }
        state = std::make_shared<MemoryFileState>();
        state->properties = journal_properties;
        state->path = key;
        state->events = &events;
        files_.emplace(key, state);
      } else {
        if (options.exclusive_create) {
          return std::unexpected(Error::Create(ErrorCode::Busy, "memory file already exists"));
        }
        state = found->second;
      }
    } else {
      state = std::make_shared<MemoryFileState>();
      state->properties = journal_properties;
      state->path = "<temporary-" + std::to_string(temporary_sequence_++) + ">";
      state->events = &events;
      state->failing_write_call = temporary_write_failure_call;
      temporary_write_failure_call.reset();
      temporary_files_.push_back(state);
    }
    RecordEvent(*state, "open");
    return OpenedFile{
        .file = std::make_unique<MemoryFile>(std::move(state)),
        .access = FileAccessMode::ReadWrite,
    };
  }

  Status DoDelete(std::string_view path, DirectorySync directory_sync) override {
    const auto found = files_.find(std::string{path});
    if (found == files_.end()) {
      return std::unexpected(Error::Create(ErrorCode::NotFound, "memory file is absent"));
    }
    RecordEvent(*found->second, "delete", 0, 0, {}, directory_sync);
    if (delete_error.has_value()) {
      if (unlink_before_delete_error) {
        files_.erase(found);
      }
      return std::unexpected(*delete_error);
    }
    files_.erase(found);
    return {};
  }

  Result<bool> DoAccess(std::string_view path, FileAccessQuery) override {
    if (access_error.has_value()) {
      return std::unexpected(*access_error);
    }
    return files_.contains(std::string{path});
  }

  Result<std::string> DoFullPath(std::string_view path) override {
    if (throw_bad_alloc_on_full_path) {
      throw_bad_alloc_on_full_path = false;
      throw std::bad_alloc{};
    }
    if (path.starts_with('/')) {
      return std::string{path};
    }
    return "/" + std::string{path};
  }

  Result<ByteCount> DoRandomBytes(MutableByteView output) override {
    if (randomness_error.has_value()) {
      return std::unexpected(*randomness_error);
    }
    constexpr std::array<std::byte, 4> kSeed{
        std::byte{0x12},
        std::byte{0x34},
        std::byte{0x56},
        std::byte{0x78},
    };
    if (output.size() != kSeed.size()) {
      return std::unexpected(Error::Create(ErrorCode::Internal, "unexpected random request"));
    }
    std::ranges::copy(kSeed, output.begin());
    return ByteCount{output.size()};
  }

  Result<std::chrono::microseconds> DoSleepFor(std::chrono::microseconds duration) override {
    return duration;
  }

  Result<WallClockTime> DoCurrentTime() override { return WallClockTime{}; }
  [[nodiscard]] ByteCount DoMaximumPathLength() const noexcept override { return ByteCount{512}; }

 private:
  std::map<std::string, std::shared_ptr<MemoryFileState>, std::less<>> files_;
  std::vector<std::shared_ptr<MemoryFileState>> temporary_files_;
  std::size_t temporary_sequence_ = 0;
};

[[nodiscard]] FileProperties Properties(
    ByteCount sector_size, DeviceCharacteristics characteristics = DeviceCharacteristics{});
[[nodiscard]] std::unique_ptr<RollbackJournal> CreateJournal(
    MemoryVfs& vfs, FileProperties database_properties,
    RollbackJournalOptions options = RollbackJournalOptions{});
[[nodiscard]] std::unique_ptr<JournalTransaction> BeginTransaction(
    RollbackJournal& journal, ByteCount page_size = ByteCount{512},
    ByteCount sector_size = ByteCount{512}, std::uint32_t original_page_count = 3);
[[nodiscard]] std::uint32_t ReadU32(const std::vector<std::byte>& bytes, std::size_t offset);
[[nodiscard]] std::vector<std::byte> Page(std::byte seed);
[[nodiscard]] std::filesystem::path FixturePath(std::string_view filename);
[[nodiscard]] std::vector<std::byte> ReadFixture(std::string_view filename);
[[nodiscard]] std::size_t SyncCount(const MemoryVfs& vfs);
class RecordingTarget final : public JournalRecoveryTarget {
 public:
  std::optional<JournalPlaybackInfo> prepared_info;
  std::optional<JournalPlaybackInfo> completed_info;
  std::optional<std::uint32_t> resized_page_count;
  std::vector<PageNumber> restored_pages;
  std::vector<std::vector<std::byte>> restored_images;
  std::vector<std::optional<RollbackImageDurability>> restored_durabilities;
  std::size_t sync_count = 0;

  Status PreparePlayback(JournalPlaybackInfo info) override {
    prepared_info = info;
    return {};
  }

  Status ResizeDatabase(std::uint32_t page_count) override {
    resized_page_count = page_count;
    return {};
  }

  Status RestorePage(JournalPageImage image) override {
    restored_pages.push_back(image.page_number);
    restored_images.emplace_back(image.bytes.begin(), image.bytes.end());
    restored_durabilities.push_back(image.main_journal_durability);
    return {};
  }

  Status SyncDatabase() override {
    ++sync_count;
    return {};
  }

  Status CompletePlayback(JournalPlaybackInfo info) override {
    completed_info = info;
    return {};
  }
};

class TemporaryDatabasePath final {
 public:
  TemporaryDatabasePath() {
    static std::atomic<std::uint64_t> sequence{0};
    path_ = std::filesystem::temp_directory_path() /
            ("modern-sqlite-rollback-" +
             std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".db");
    journal_path_ = path_;
    journal_path_ += "-journal";
  }

  TemporaryDatabasePath(const TemporaryDatabasePath&) = delete;
  TemporaryDatabasePath& operator=(const TemporaryDatabasePath&) = delete;

  ~TemporaryDatabasePath() noexcept {
    std::error_code error;
    std::filesystem::remove(journal_path_, error);
    std::filesystem::remove(path_, error);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
  [[nodiscard]] const std::filesystem::path& journal_path() const noexcept { return journal_path_; }

 private:
  std::filesystem::path path_;
  std::filesystem::path journal_path_;
};

void AppendU32(std::vector<std::byte>& bytes, std::uint32_t value);
void AppendSuperJournal(std::vector<std::byte>& bytes, std::string_view path,
                        std::uint32_t leading_page_number = 0xdeadbeefU);

}  // namespace modern_sqlite::rollback_journal_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_STORAGE_JOURNAL_ROLLBACK_JOURNAL_UNIT_TEST_SUPPORT_HPP
