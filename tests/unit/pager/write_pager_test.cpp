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

namespace modern_sqlite {
namespace {

constexpr std::string_view kInputPath = "writable.db";
constexpr std::string_view kCanonicalPath = "/canonical/writable.db";
constexpr std::size_t kPageSize = 512;
constexpr std::uint32_t kSqliteVersion = 3'054'000;

void Store32(MutableByteView bytes, std::size_t offset, std::uint32_t value) {
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(value)>{bytes.data() + offset, sizeof(value)}, value);
}

struct DatabaseImageFormat {
  std::uint8_t write_version = 1;
  std::uint8_t read_version = 1;
};

[[nodiscard]] std::vector<std::byte> MakeDatabaseImage(std::uint32_t page_count = 2,
                                                       DatabaseImageFormat format = {}) {
  std::vector<std::byte> bytes(kPageSize * page_count);
  constexpr std::array<std::byte, 16> kMagic{
      std::byte{0x53}, std::byte{0x51}, std::byte{0x4c}, std::byte{0x69},
      std::byte{0x74}, std::byte{0x65}, std::byte{0x20}, std::byte{0x66},
      std::byte{0x6f}, std::byte{0x72}, std::byte{0x6d}, std::byte{0x61},
      std::byte{0x74}, std::byte{0x20}, std::byte{0x33}, std::byte{0x00},
  };
  std::ranges::copy(kMagic, bytes.begin());
  bytes[16] = std::byte{0x02};
  bytes[17] = std::byte{0x00};
  bytes[18] = static_cast<std::byte>(format.write_version);
  bytes[19] = static_cast<std::byte>(format.read_version);
  bytes[21] = std::byte{64};
  bytes[22] = std::byte{32};
  bytes[23] = std::byte{32};
  Store32(bytes, 24, 7);
  Store32(bytes, 28, page_count);
  Store32(bytes, 44, 4);
  Store32(bytes, 56, 1);
  Store32(bytes, 92, 7);
  Store32(bytes, 96, kSqliteVersion);
  for (std::uint32_t page = 1; page <= page_count; ++page) {
    bytes[(static_cast<std::size_t>(page) - 1U) * kPageSize + 100U] = static_cast<std::byte>(page);
  }
  return bytes;
}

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
  DatabaseLock lock = DatabaseLock::kNone;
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
      file->lock = DatabaseLock::kNone;
    }
    for (const std::shared_ptr<MemoryFileState>& file : temporary_files) {
      file->bytes = file->durable_bytes;
      file->present = file->durable_present;
      file->lock = DatabaseLock::kNone;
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
    state_->lock = DatabaseLock::kNone;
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
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected read failure"));
    }
    if (offset.value() > std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::Create(ErrorCode::kTooLarge, "test offset is too large"));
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
    if (access_ != FileAccessMode::kReadWrite) {
      return std::unexpected(Error::Create(ErrorCode::kReadOnly, "test file is read-only"));
    }
    if (offset.value() > std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::Create(ErrorCode::kTooLarge, "test offset is too large"));
    }
    const auto start = static_cast<std::size_t>(offset.value());
    if (source.size() > std::numeric_limits<std::size_t>::max() - start) {
      return std::unexpected(Error::Create(ErrorCode::kTooLarge, "test write is too large"));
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
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected write failure"));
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
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected crash after write"));
    }
    return {};
  }

  [[nodiscard]] Status DoTruncate(FileSize size) override {
    if (access_ != FileAccessMode::kReadWrite) {
      return std::unexpected(Error::Create(ErrorCode::kReadOnly, "test file is read-only"));
    }
    if (size.value() > std::numeric_limits<std::size_t>::max()) {
      return std::unexpected(Error::Create(ErrorCode::kTooLarge, "test size is too large"));
    }
    if (state_->truncate_failures_remaining > 0) {
      --state_->truncate_failures_remaining;
      vfs_state_->trace.push_back("truncate-error:" + name_);
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected truncate failure"));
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
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected crash after truncate"));
    }
    return {};
  }

  [[nodiscard]] Status DoSync(SyncOptions) override {
    if (state_->sync_failures_remaining > 0) {
      --state_->sync_failures_remaining;
      vfs_state_->trace.push_back("sync-error:" + name_);
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected sync failure"));
    }
    ++state_->sync_count;
    state_->durable_bytes = state_->bytes;
    state_->durable_present = state_->present;
    vfs_state_->trace.push_back("sync:" + name_);
    if (vfs_state_->CutAfterMutation()) {
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected crash after sync"));
    }
    return {};
  }

  [[nodiscard]] Result<FileSize> DoSize() override {
    if (state_->size_failures_remaining > 0) {
      --state_->size_failures_remaining;
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected size failure"));
    }
    return FileSize{state_->bytes.size()};
  }

  [[nodiscard]] Status DoLock(DatabaseLock lock) override {
    state_->locks.push_back(lock);
    if (state_->failing_lock == lock && state_->lock_failures_remaining > 0) {
      --state_->lock_failures_remaining;
      return std::unexpected(Error::Create(ErrorCode::kBusy, "injected lock conflict"));
    }
    state_->lock = lock;
    return {};
  }

  [[nodiscard]] Status DoUnlock(DatabaseLock lock) override {
    state_->unlocks.push_back(lock);
    if (state_->failing_unlock == lock && state_->unlock_failures_remaining > 0) {
      --state_->unlock_failures_remaining;
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected unlock failure"));
    }
    state_->lock = lock;
    return {};
  }

  [[nodiscard]] Result<bool> DoHasReservedLock() override {
    return state_->lock >= DatabaseLock::kReserved;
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
          return std::unexpected(Error::Create(ErrorCode::kNotFound, "test file is absent"));
        }
        file_state = std::make_shared<MemoryFileState>();
        file_state->durable_present = false;
        state_->files.emplace(std::string{*path}, file_state);
      } else {
        file_state = existing->second;
        if (!file_state->present && !options.create) {
          return std::unexpected(Error::Create(ErrorCode::kNotFound, "test file is absent"));
        }
        if (options.exclusive_create && file_state->present) {
          return std::unexpected(Error::Create(ErrorCode::kCannotOpen, "test file already exists"));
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
      return std::unexpected(Error::Create(ErrorCode::kNotFound, "test file is absent"));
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
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected delete failure"));
    }
    file->second->present = false;
    file->second->bytes.clear();
    file->second->durable_present = false;
    file->second->durable_bytes.clear();
    state_->trace.push_back("delete:" + std::string{path});
    if (state_->CutAfterMutation()) {
      return std::unexpected(Error::Create(ErrorCode::kIo, "injected crash after delete"));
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

[[nodiscard]] bool WriteBytes(const std::filesystem::path& path, ByteView bytes) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    return false;
  }
  output.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
  return output.good();
}

[[nodiscard]] std::unique_ptr<Pager> OpenWritable(WritableEnvironment& environment,
                                                  std::size_t cache_pages = 4) {
  auto opened = Pager::OpenWritable(environment.vfs, kInputPath,
                                    WritablePagerOptions{
                                        .pager =
                                            PagerOptions{
                                                .empty_database_page_size = ByteCount{kPageSize},
                                                .cache_capacity_pages = cache_pages,
                                            },
                                        .journal =
                                            RollbackJournalOptions{
                                                .legacy_page_size = ByteCount{kPageSize},
                                            },
                                    });
  if (!opened.has_value()) {
    return nullptr;
  }
  return std::move(*opened);
}

[[nodiscard]] std::unique_ptr<Pager> OpenEphemeral(WritableEnvironment& environment,
                                                   std::size_t cache_pages = 1) {
  auto opened =
      Pager::OpenEphemeral(environment.vfs, PagerOptions{
                                                .empty_database_page_size = ByteCount{kPageSize},
                                                .cache_capacity_pages = cache_pages,
                                            });
  if (!opened.has_value()) {
    return nullptr;
  }
  return std::move(*opened);
}

[[nodiscard]] std::unique_ptr<Pager> OpenEphemeralMemory(WritableEnvironment& environment,
                                                         std::size_t cache_pages) {
  auto opened = Pager::OpenEphemeralMemory(environment.vfs,
                                           PagerOptions{
                                               .empty_database_page_size = ByteCount{kPageSize},
                                               .cache_capacity_pages = cache_pages,
                                           });
  if (!opened.has_value()) {
    return nullptr;
  }
  return std::move(*opened);
}

[[nodiscard]] bool CommitOnePageChange(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  {
    auto writable = pager->WritePage(PageNumber{2});
    if (!writable.has_value()) {
      return false;
    }
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  return pager->Commit().has_value();
}

[[nodiscard]] bool CommitSpilledChange(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  {
    auto writable = pager->WritePage(PageNumber{2});
    if (!writable.has_value()) {
      return false;
    }
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    const auto writable = pager->WritePage(PageNumber{1});
    if (!writable.has_value()) {
      return false;
    }
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    if (!trigger.has_value()) {
      return false;
    }
  }
  return pager->Commit().has_value();
}

[[nodiscard]] bool DirtyFivePages(Pager& pager, std::uint32_t marker_base) {
  for (std::uint32_t page_number = 1; page_number <= 5; ++page_number) {
    auto page = pager.WritePage(PageNumber{page_number});
    if (!page.has_value()) {
      return false;
    }
    page->mutable_bytes().value()[100] = static_cast<std::byte>(marker_base + page_number);
  }
  return true;
}

[[nodiscard]] bool CommitMultipleJournalCohorts(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment, 2);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !DirtyFivePages(*pager, 0x20U)) {
    return false;
  }
  return pager->Commit().has_value();
}

[[nodiscard]] std::unique_ptr<Pager> PrepareMixedJournalCohorts(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment, 2);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !DirtyFivePages(*pager, 0x10U)) {
    return nullptr;
  }
  return pager;
}

[[nodiscard]] bool RollbackMixedJournalCohorts(WritableEnvironment& environment) {
  const std::unique_ptr<Pager> pager = PrepareMixedJournalCohorts(environment);
  return pager != nullptr && pager->Rollback().has_value();
}

[[nodiscard]] std::unique_ptr<Pager> PrepareMixedSavepointCohorts(
    WritableEnvironment& environment, std::optional<JournalSavepointId>& savepoint) {
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return nullptr;
  }
  const auto saved = pager->CreateSavepoint();
  if (!saved.has_value()) {
    return nullptr;
  }
  savepoint = *saved;
  for (const PageNumber number : std::array{PageNumber{2}, PageNumber{1}}) {
    auto page = pager->WritePage(number);
    if (!page.has_value()) {
      return nullptr;
    }
    page->mutable_bytes().value()[100] = std::byte{0x11};
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    if (!trigger.has_value()) {
      return nullptr;
    }
  }
  {
    auto page = pager->WritePage(PageNumber{3});
    if (!page.has_value()) {
      return nullptr;
    }
    page->mutable_bytes().value()[100] = std::byte{0x33};
  }
  return pager;
}

[[nodiscard]] bool RollbackMixedSavepointCohorts(WritableEnvironment& environment) {
  std::optional<JournalSavepointId> savepoint;
  const std::unique_ptr<Pager> pager = PrepareMixedSavepointCohorts(environment, savepoint);
  return pager != nullptr && savepoint.has_value() &&
         pager->RollbackToSavepoint(*savepoint).has_value() && pager->Rollback().has_value();
}

[[nodiscard]] bool RollbackSpilledChange(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  {
    auto writable = pager->WritePage(PageNumber{2});
    if (!writable.has_value()) {
      return false;
    }
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    const auto writable = pager->WritePage(PageNumber{1});
    if (!writable.has_value()) {
      return false;
    }
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    if (!trigger.has_value()) {
      return false;
    }
  }
  return pager->Rollback().has_value();
}

[[nodiscard]] bool CommitGrowth(WritableEnvironment& environment, bool skip_tail_write) {
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  {
    auto appended = pager->AllocatePage();
    if (!appended.has_value()) {
      return false;
    }
    appended->mutable_bytes().value()[100] = std::byte{0x7f};
    if (skip_tail_write && !pager->MarkPageDontWrite(*appended).has_value()) {
      return false;
    }
  }
  {
    auto header = pager->WritePage(PageNumber{1});
    if (!header.has_value()) {
      return false;
    }
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 3);
  }
  return pager->Commit().has_value();
}

[[nodiscard]] bool CommitAfterSavepointGrowth(WritableEnvironment& environment) {
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  const auto savepoint = pager->CreateSavepoint();
  if (!savepoint.has_value()) {
    return false;
  }
  {
    const auto appended = pager->AllocatePage();
    if (!appended.has_value()) {
      return false;
    }
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    if (!header.has_value()) {
      return false;
    }
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    if (!trigger.has_value()) {
      return false;
    }
  }
  return pager->RollbackToSavepoint(*savepoint).has_value() && pager->Commit().has_value();
}

[[nodiscard]] bool CommitShrink(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  {
    auto header = pager->WritePage(PageNumber{1});
    if (!header.has_value()) {
      return false;
    }
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 2);
  }
  return pager->TruncateImage(2).has_value() && pager->Commit().has_value();
}

[[nodiscard]] bool RecoverWritableImage(WritableEnvironment& environment) {
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  return pager != nullptr && pager->BeginRead().has_value();
}

TEST(WritePager, OpensReadWriteAndTransitionsThroughAnEmptyWriteTransaction) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_FALSE(environment.state->opens.empty());
  EXPECT_EQ(FileAccessMode::kReadWrite, environment.state->opens.front().second.access);
  EXPECT_TRUE(environment.state->opens.front().second.create);
  EXPECT_TRUE(pager->writable());
  EXPECT_EQ(PagerState::kOpen, pager->state());

  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  EXPECT_EQ(PagerState::kWriterLocked, pager->state());
  ASSERT_EQ(2U, environment.main->locks.size());
  EXPECT_EQ(DatabaseLock::kShared, environment.main->locks[0]);
  EXPECT_EQ(DatabaseLock::kReserved, environment.main->locks[1]);
  EXPECT_FALSE(environment.JournalPresent());

  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(PagerState::kReader, pager->state());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_TRUE(pager->EndRead().has_value());
}

TEST(EphemeralPager, OpensOnePathlessTransientFileWithoutDurabilityProtocols) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeral(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_EQ(1U, environment.state->opens.size());
  EXPECT_EQ("<temporary>", environment.state->opens[0].first);
  EXPECT_EQ((FileOpenOptions{
                .kind = FileKind::kTransientDatabase,
                .access = FileAccessMode::kReadWrite,
                .create = true,
                .exclusive_create = true,
                .delete_on_close = true,
            }),
            environment.state->opens[0].second);
  ASSERT_EQ(1U, environment.state->temporary_files.size());
  const std::shared_ptr<MemoryFileState> temporary = environment.state->temporary_files.front();
  EXPECT_TRUE(temporary->present);
  EXPECT_TRUE(pager->writable());
  EXPECT_TRUE(pager->path().empty());

  ASSERT_TRUE(pager->BeginRead().has_value());
  EXPECT_EQ(PagerState::kReader, pager->state());
  EXPECT_EQ(nullptr, pager->header());
  EXPECT_EQ(0U, pager->page_count());
  ASSERT_TRUE(pager->EndRead().has_value());
  EXPECT_EQ(PagerState::kOpen, pager->state());
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  EXPECT_EQ(PagerState::kWriterLocked, pager->state());
  EXPECT_TRUE(pager->ClaimWriteCoordinator().has_value());
  const auto duplicate = pager->ClaimWriteCoordinator();
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::kLocked, duplicate.error().code());

  const auto savepoint = pager->CreateSavepoint();
  ASSERT_FALSE(savepoint.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, savepoint.error().code());
  const auto committed = pager->Commit();
  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, committed.error().code());
  const auto rolled_back = pager->Rollback();
  ASSERT_FALSE(rolled_back.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, rolled_back.error().code());

  EXPECT_TRUE(temporary->locks.empty());
  EXPECT_TRUE(temporary->unlocks.empty());
  EXPECT_EQ(0U, temporary->sync_count);
  EXPECT_EQ(0U, temporary->write_count);
  EXPECT_EQ(0U, environment.state->full_path_count);
  EXPECT_TRUE(environment.state->accesses.empty());
  pager.reset();
  EXPECT_FALSE(temporary->present);
}

TEST(EphemeralPager, ValidatesBeforeVfsUseAndPropagatesPathlessOpenFailure) {
  WritableEnvironment environment;
  const auto invalid =
      Pager::OpenEphemeral(environment.vfs, PagerOptions{
                                                .empty_database_page_size = ByteCount{513},
                                                .cache_capacity_pages = 1,
                                            });
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, invalid.error().code());
  EXPECT_TRUE(environment.state->opens.empty());

  environment.state->failing_temporary_open = ErrorCode::kIo;
  const auto failed =
      Pager::OpenEphemeral(environment.vfs, PagerOptions{
                                                .empty_database_page_size = ByteCount{kPageSize},
                                                .cache_capacity_pages = 1,
                                            });
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::kIo, failed.error().code());
  EXPECT_EQ(1U, environment.state->opens.size());
  EXPECT_TRUE(environment.state->temporary_files.empty());
}

TEST(EphemeralPager, MemoryModeRetainsDirtyPagesWithoutVfsAndEnforcesPageLimit) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeralMemory(environment, 2U);
  ASSERT_NE(nullptr, pager);
  EXPECT_TRUE(environment.state->opens.empty());
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto first = pager->AllocatePage();
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ(PageNumber{1}, first->frame().page_number());
    auto bytes = first->mutable_bytes();
    ASSERT_TRUE(bytes.has_value());
    (*bytes)[100] = std::byte{0x5a};
  }
  {
    auto second = pager->AllocatePage();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(PageNumber{2}, second->frame().page_number());
  }
  const auto exceeded = pager->AllocatePage();
  ASSERT_FALSE(exceeded.has_value());
  EXPECT_EQ(ErrorCode::kTooLarge, exceeded.error().code());

  auto first = pager->ReadPage(PageNumber{1});
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(std::byte{0x5a}, first->frame().bytes()[100]);
  std::array<std::byte, 8> direct_output{};
  const auto direct = pager->ReadOverflowDirect(PageNumber{1}, direct_output);
  ASSERT_TRUE(direct.has_value());
  EXPECT_FALSE(*direct);
  EXPECT_TRUE(
      std::ranges::all_of(direct_output, [](std::byte byte) { return byte == std::byte{0}; }));
  EXPECT_TRUE(environment.state->opens.empty());
  EXPECT_TRUE(environment.state->accesses.empty());
}

TEST(EphemeralPager, MemoryModeRejectsInvalidPageGeometryBeforeVfsUse) {
  WritableEnvironment environment;
  const auto invalid_page =
      Pager::OpenEphemeralMemory(environment.vfs, PagerOptions{
                                                      .empty_database_page_size = ByteCount{513},
                                                      .cache_capacity_pages = 2,
                                                  });
  ASSERT_FALSE(invalid_page.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, invalid_page.error().code());
  const auto zero_limit = Pager::OpenEphemeralMemory(
      environment.vfs, PagerOptions{
                           .empty_database_page_size = ByteCount{kPageSize},
                           .cache_capacity_pages = 0,
                       });
  ASSERT_FALSE(zero_limit.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, zero_limit.error().code());
  const auto oversized_limit = Pager::OpenEphemeralMemory(
      environment.vfs, PagerOptions{
                           .empty_database_page_size = ByteCount{kPageSize},
                           .cache_capacity_pages = std::numeric_limits<std::size_t>::max(),
                       });
  ASSERT_FALSE(oversized_limit.has_value());
  EXPECT_EQ(ErrorCode::kTooLarge, oversized_limit.error().code());
  EXPECT_TRUE(environment.state->opens.empty());
}

TEST(EphemeralPager, SpillsDirtyPagesDirectlyAndReadsThemBack) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeral(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::shared_ptr<MemoryFileState> temporary = environment.state->temporary_files.front();

  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(PageNumber{1}, page->frame().page_number());
    page->mutable_bytes().value()[100] = std::byte{0x11};
  }
  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(PageNumber{2}, page->frame().page_number());
    page->mutable_bytes().value()[100] = std::byte{0x22};
  }
  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(PageNumber{3}, page->frame().page_number());
    page->mutable_bytes().value()[100] = std::byte{0x33};
  }
  EXPECT_GT(temporary->write_count, 0U);
  EXPECT_EQ(0U, temporary->sync_count);
  EXPECT_TRUE(temporary->locks.empty());
  EXPECT_TRUE(temporary->unlocks.empty());
  EXPECT_FALSE(environment.JournalPresent());

  const std::size_t reads_before = temporary->read_count;
  auto first = pager->ReadPage(PageNumber{1});
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(std::byte{0x11}, first->frame().bytes()[100]);
  EXPECT_GT(temporary->read_count, reads_before);
}

TEST(EphemeralPager, PropagatesSpilledPageReadFailureAndRemainsRetryable) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeral(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::shared_ptr<MemoryFileState> temporary = environment.state->temporary_files.front();

  for (std::uint32_t expected = 1; expected <= 3; ++expected) {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(PageNumber{expected}, page->frame().page_number());
    page->mutable_bytes().value()[100] = static_cast<std::byte>(expected);
  }
  temporary->failing_read_attempt = temporary->read_attempt_count + 1U;

  const auto failed = pager->ReadPage(PageNumber{1});
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::kIo, failed.error().code());
  EXPECT_FALSE(pager->write_failure_code().has_value());

  const auto retried = pager->ReadPage(PageNumber{1});
  ASSERT_TRUE(retried.has_value());
  EXPECT_EQ(std::byte{1}, retried->frame().bytes()[100]);
}

TEST(EphemeralPager, PromotesAndPermutesPagesWithoutJournalCapture) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeral(environment, 4);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::shared_ptr<MemoryFileState> temporary = environment.state->temporary_files.front();

  {
    auto allocated = pager->AllocatePage();
    ASSERT_TRUE(allocated.has_value());
    allocated->mutable_bytes().value()[100] = std::byte{0x11};
  }
  auto read = pager->ReadPage(PageNumber{1});
  ASSERT_TRUE(read.has_value());
  auto promoted = pager->WritePage(std::move(*read));
  ASSERT_TRUE(promoted.has_value());
  promoted->mutable_bytes().value()[100] = std::byte{0x22};
  auto second = pager->AllocatePage();
  ASSERT_TRUE(second.has_value());
  second->mutable_bytes().value()[100] = std::byte{0x33};

  std::array<PageNumberRekey, 2> rekeys{
      PageNumberRekey{
          .pin = &*promoted,
          .final_page = PageNumber{2},
      },
      PageNumberRekey{
          .pin = &*second,
          .final_page = PageNumber{1},
      },
  };
  ASSERT_TRUE(pager->PermutePageNumbers(rekeys).has_value());
  EXPECT_EQ(PageNumber{2}, promoted->frame().page_number());
  EXPECT_EQ(PageNumber{1}, second->frame().page_number());
  EXPECT_EQ(0U, temporary->write_count);
  EXPECT_EQ(0U, temporary->sync_count);
  EXPECT_FALSE(environment.JournalPresent());
}

TEST(EphemeralPager, PoisonsTheWriteGenerationAfterDirectIoFailure) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenEphemeral(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::shared_ptr<MemoryFileState> temporary = environment.state->temporary_files.front();

  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x11};
  }
  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x22};
  }
  temporary->failing_write_attempt = temporary->write_attempt_count + 1U;

  const auto failed = pager->AllocatePage();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::kIo, failed.error().code());
  EXPECT_EQ(ErrorCode::kIo, pager->write_failure_code());
  const auto blocked = pager->AllocatePage();
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::kIo, blocked.error().code());

  pager.reset();
  EXPECT_FALSE(temporary->present);
}

TEST(WritePager, ClaimsOneWriteCoordinatorPerAdmittedGeneration) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  EXPECT_EQ(0U, pager->write_transaction_generation());

  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::uint64_t first_generation = pager->write_transaction_generation();
  EXPECT_GT(first_generation, 0U);
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  const auto duplicate = pager->ClaimWriteCoordinator();
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::kLocked, duplicate.error().code());

  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  EXPECT_GT(pager->write_transaction_generation(), first_generation);
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());

  ASSERT_TRUE(pager->Rollback().has_value());
  const std::uint64_t rolled_back_generation = pager->write_transaction_generation();
  ASSERT_TRUE(pager->BeginWrite().has_value());
  EXPECT_GT(pager->write_transaction_generation(), rolled_back_generation);
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, FailedCommitKeepsTheWriteCoordinatorClaimLatched) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  const std::uint64_t transaction_generation = pager->write_transaction_generation();
  environment.main->failing_read_attempt = environment.main->read_attempt_count + 1U;

  const auto first = pager->Commit();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::kIo, first.error().code());
  EXPECT_GT(pager->write_transaction_generation(), transaction_generation);
  const auto reopened = pager->ClaimWriteCoordinator();
  ASSERT_FALSE(reopened.has_value());
  EXPECT_EQ(ErrorCode::kLocked, reopened.error().code());
  const auto write = pager->WritePage(PageNumber{2});
  ASSERT_FALSE(write.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, write.error().code());
  const auto allocated = pager->AllocatePage();
  ASSERT_FALSE(allocated.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, allocated.error().code());
  const auto late_savepoint = pager->CreateSavepoint();
  ASSERT_FALSE(late_savepoint.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, late_savepoint.error().code());
  const auto released = pager->ReleaseSavepoint(*savepoint);
  ASSERT_FALSE(released.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, released.error().code());
  const auto truncated = pager->TruncateImage(pager->page_count());
  ASSERT_FALSE(truncated.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, truncated.error().code());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, BusyExclusiveLockDuringCommitKeepsWriteTransactionUnsealed) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  const std::uint64_t transaction_generation = pager->write_transaction_generation();
  environment.main->failing_lock = DatabaseLock::kExclusive;
  environment.main->lock_failures_remaining = 1;

  const auto first = pager->Commit();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::kBusy, first.error().code());
  EXPECT_EQ(transaction_generation, pager->write_transaction_generation());
  {
    auto additional = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(additional.has_value());
    additional->mutable_bytes().value()[101] = std::byte{0x55};
  }
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  EXPECT_EQ(std::byte{0x55}, environment.main->bytes[kPageSize + 101U]);
}

TEST(WritePager, CoordinatorFailurePoisonsTheGenerationAndRollsBackExactly) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const std::vector<std::byte> committed = environment.main->bytes;

  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x5a};
  }
  constexpr ErrorCode failure_code = ErrorCode::kBusy;
  pager->ReportWriteCoordinatorFailure(failure_code);
  EXPECT_EQ(failure_code, pager->write_failure_code());

  const auto blocked = pager->ClaimWriteCoordinator();
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(failure_code, blocked.error().code());
  const auto late_savepoint = pager->CreateSavepoint();
  ASSERT_FALSE(late_savepoint.has_value());
  EXPECT_EQ(failure_code, late_savepoint.error().code());
  const auto committed_partial_image = pager->Commit();
  ASSERT_FALSE(committed_partial_image.has_value());
  EXPECT_EQ(failure_code, committed_partial_image.error().code());
  const auto direct_write = pager->WritePage(PageNumber{1});
  ASSERT_FALSE(direct_write.has_value());
  EXPECT_EQ(failure_code, direct_write.error().code());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  EXPECT_FALSE(pager->write_failure_code().has_value());
  ASSERT_TRUE(pager->ClaimWriteCoordinator().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(committed, environment.main->bytes);
}

TEST(WritePager, EmptyInitializationRollbackCommitsAsANoOp) {
  WritableEnvironment environment{std::vector<std::byte>{}};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  ASSERT_TRUE(test::InitializeEmptyBtreeImage(*pager).has_value());
  environment.main->failing_lock = DatabaseLock::kExclusive;
  environment.main->lock_failures_remaining = 1;
  const auto failed_commit = pager->Commit();
  ASSERT_FALSE(failed_commit.has_value());
  EXPECT_EQ(ErrorCode::kBusy, failed_commit.error().code());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  EXPECT_EQ(0U, pager->page_count());
  const std::size_t database_writes = environment.main->write_count;
  const std::size_t database_syncs = environment.main->sync_count;
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(database_writes, environment.main->write_count);
  EXPECT_EQ(database_syncs, environment.main->sync_count);
  EXPECT_TRUE(environment.main->bytes.empty());
}

TEST(WritePager, RejectsUnsupportedWriteFormatsBeforeReservedLock) {
  WritableEnvironment environment{
      MakeDatabaseImage(2, DatabaseImageFormat{.write_version = 2, .read_version = 1})};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());

  const auto begun = pager->BeginWrite();

  ASSERT_FALSE(begun.has_value());
  EXPECT_EQ(ErrorCode::kProtocol, begun.error().code());
  ASSERT_EQ(1U, environment.main->locks.size());
  EXPECT_EQ(DatabaseLock::kShared, environment.main->locks.front());
  EXPECT_FALSE(environment.JournalPresent());
}

TEST(WritePager, GrantsExclusiveMutableAccessOnlyAfterJournalCapture) {
  WritableEnvironment environment;
  const std::byte original = environment.main->bytes[kPageSize + 100U];
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  std::optional<ReadPagePin> reader;
  {
    auto read = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(read.has_value());
    reader.emplace(std::move(*read));
  }
  const auto busy = pager->WritePage(PageNumber{2});
  ASSERT_FALSE(busy.has_value());
  EXPECT_EQ(ErrorCode::kBusy, busy.error().code());
  reader.reset();

  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    EXPECT_TRUE(environment.JournalPresent());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
    const auto aliased_read = pager->ReadPage(PageNumber{2});
    ASSERT_FALSE(aliased_read.has_value());
    EXPECT_EQ(ErrorCode::kBusy, aliased_read.error().code());
  }
  EXPECT_EQ(PagerState::kWriterCacheModified, pager->state());

  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(original, environment.main->bytes[kPageSize + 100U]);
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_EQ(PagerState::kReader, pager->state());
}

TEST(WritePager, CommitsJournalBeforeDatabaseAndDatabaseBeforeJournalDeletion) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  EXPECT_EQ(PagerState::kReader, pager->state());
  EXPECT_FALSE(environment.JournalPresent());
  const std::string journal_name = std::string{kCanonicalPath} + "-journal";
  const std::size_t journal_sync = environment.TraceIndex("sync:" + journal_name);
  const std::size_t database_write = environment.TraceIndex("write:" + std::string{kCanonicalPath});
  const std::size_t database_sync = environment.TraceIndex("sync:" + std::string{kCanonicalPath});
  const std::size_t journal_delete = environment.TraceIndex("delete:" + journal_name);
  EXPECT_LT(journal_sync, database_write);
  EXPECT_LT(database_write, database_sync);
  EXPECT_LT(database_sync, journal_delete);
  EXPECT_EQ(8U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 24, 4}));
}

TEST(WritePager, RollsBackToASavepointWithoutEndingTheWriteTransaction) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  EXPECT_TRUE(pager->in_write_transaction());
  {
    auto restored = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(std::byte{2}, restored->frame().bytes()[100]);
  }
  EXPECT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, SpillsUnderPressureAndFullRollbackRestoresTheDatabase) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    const auto writable = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(writable.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }

  EXPECT_EQ(PagerState::kWriterDatabaseModified, pager->state());
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, SpillsADurableOlderPageWithoutSynchronizingANewerCohort) {
  WritableEnvironment environment{MakeDatabaseImage(5)};
  std::unique_ptr<Pager> pager = OpenWritable(environment, 2);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto dirty = [&pager](PageNumber page_number, std::byte marker) {
    auto page = pager->WritePage(page_number);
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = marker;
  };

  dirty(PageNumber{1}, std::byte{0x11});
  dirty(PageNumber{2}, std::byte{0x22});
  dirty(PageNumber{3}, std::byte{0x33});
  dirty(PageNumber{4}, std::byte{0x44});
  const std::size_t syncs_after_first_spill = environment.JournalFile()->sync_count;
  ASSERT_GT(syncs_after_first_spill, 0U);

  dirty(PageNumber{5}, std::byte{0x55});

  EXPECT_EQ(syncs_after_first_spill, environment.JournalFile()->sync_count);
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, FullRollbackDoesNotPublishANewerUnsynchronizedCohort) {
  WritableEnvironment environment{MakeDatabaseImage(5)};
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  std::unique_ptr<Pager> pager = OpenWritable(environment, 2);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(DirtyFivePages(*pager, 0x10U));
  ASSERT_EQ(PagerState::kWriterDatabaseModified, pager->state());
  const auto journal = environment.JournalFile();
  const std::uint32_t durable_records =
      LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
          journal->bytes.data() + 8, sizeof(std::uint32_t)});
  ASSERT_GT(durable_records, 0U);
  ASSERT_LT(durable_records, 5U);
  const std::size_t journal_syncs = journal->sync_count;
  const std::size_t database_writes = environment.main->write_count;
  journal->sync_failures_remaining = 1;

  const auto rolled_back = pager->Rollback();

  ASSERT_TRUE(rolled_back.has_value()) << rolled_back.error().ToString();
  EXPECT_EQ(journal_syncs, journal->sync_count);
  EXPECT_EQ(1, journal->sync_failures_remaining);
  EXPECT_EQ(durable_records, environment.main->write_count - database_writes);
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
  EXPECT_EQ(1U, environment.main->sync_count);
  const auto restored = pager->ReadPage(PageNumber{5});
  ASSERT_TRUE(restored.has_value());
  EXPECT_EQ(std::byte{5}, restored->frame().bytes()[100]);
}

TEST(WritePager, SavepointRollbackWritesOnlyItsDurableMainPrefixWithoutPublishingTheTail) {
  for (const bool safe_append : {false, true}) {
    SCOPED_TRACE(safe_append);
    WritableEnvironment environment{MakeDatabaseImage(3)};
    if (safe_append) {
      environment.main->properties.device_characteristics =
          DeviceCharacteristics{}.With(DeviceCapability::kSafeAppend);
    }
    const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
    std::optional<JournalSavepointId> savepoint;
    const std::unique_ptr<Pager> pager = PrepareMixedSavepointCohorts(environment, savepoint);
    ASSERT_NE(nullptr, pager);
    ASSERT_TRUE(savepoint.has_value());
    ASSERT_EQ(PagerState::kWriterDatabaseModified, pager->state());
    const auto journal = environment.JournalFile();
    ASSERT_NE(nullptr, journal);
    const std::size_t syncs = journal->sync_count;
    ASSERT_GT(syncs, 0U);
    const std::size_t writes = environment.main->write_count;
    journal->sync_failures_remaining = 1;

    ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

    EXPECT_EQ(syncs, journal->sync_count);
    EXPECT_EQ(1, journal->sync_failures_remaining);
    EXPECT_EQ(writes + 2U, environment.main->write_count);
    EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
    {
      const auto restored = pager->ReadPage(PageNumber{3});
      ASSERT_TRUE(restored.has_value());
      EXPECT_EQ(std::byte{3}, restored->frame().bytes()[100]);
      EXPECT_TRUE(restored->frame().dirty());
    }
    const std::size_t repeated_writes = environment.main->write_count;
    ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
    EXPECT_EQ(repeated_writes + 2U, environment.main->write_count);
    EXPECT_EQ(syncs, journal->sync_count);
    EXPECT_EQ(1, journal->sync_failures_remaining);
    ASSERT_TRUE(pager->Rollback().has_value());
    EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
  }
}

TEST(WritePager, SavepointRollbackKeepsUnsynchronizedStatementImagesOutOfTheDatabase) {
  for (const bool safe_append : {false, true}) {
    SCOPED_TRACE(safe_append);
    WritableEnvironment environment{MakeDatabaseImage(5)};
    if (safe_append) {
      environment.main->properties.device_characteristics =
          DeviceCharacteristics{}.With(DeviceCapability::kSafeAppend);
    }
    const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
    const std::unique_ptr<Pager> pager = PrepareMixedJournalCohorts(environment);
    ASSERT_NE(nullptr, pager);
    const auto savepoint = pager->CreateSavepoint();
    ASSERT_TRUE(savepoint.has_value());
    {
      auto page = pager->WritePage(PageNumber{5});
      ASSERT_TRUE(page.has_value());
      page->mutable_bytes().value()[100] = std::byte{0x77};
    }
    const auto journal = environment.JournalFile();
    ASSERT_NE(nullptr, journal);
    const std::size_t syncs = journal->sync_count;
    const std::size_t writes = environment.main->write_count;
    journal->sync_failures_remaining = 1;

    ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

    EXPECT_EQ(syncs, journal->sync_count);
    EXPECT_EQ(1, journal->sync_failures_remaining);
    EXPECT_EQ(writes, environment.main->write_count);
    EXPECT_EQ(std::byte{5}, environment.main->bytes[4U * kPageSize + 100U]);
    {
      const auto restored = pager->ReadPage(PageNumber{5});
      ASSERT_TRUE(restored.has_value());
      EXPECT_EQ(std::byte{0x15}, restored->frame().bytes()[100]);
      EXPECT_TRUE(restored->frame().dirty());
    }
    ASSERT_TRUE(pager->Rollback().has_value());
    EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
  }
}

TEST(WritePager, DontWriteRevokesAccessAndSkipsTheDatabaseWrite) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
    EXPECT_FALSE(page->writable());
    EXPECT_FALSE(page->mutable_bytes().has_value());
    const std::array<PageNumberRekey, 1> same_page{
        PageNumberRekey{.pin = &*page, .final_page = PageNumber{2}},
    };
    const auto moved = pager->PermutePageNumbers(same_page);
    ASSERT_FALSE(moved.has_value());
    EXPECT_EQ(ErrorCode::kMisuse, moved.error().code());
  }

  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
  EXPECT_EQ(1U, environment.main->write_count);
}

TEST(WritePager, DontWriteSpillPublishesWritebackReadinessWithoutRepublishingALaterTail) {
  WritableEnvironment environment{MakeDatabaseImage(4)};
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  for (const PageNumber number : std::array{PageNumber{2}, PageNumber{3}}) {
    auto page = pager->WritePage(number);
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  const auto journal = environment.JournalFile();
  ASSERT_NE(nullptr, journal);
  const std::size_t syncs = journal->sync_count;
  ASSERT_GT(syncs, 0U);
  EXPECT_EQ(0U, environment.main->write_count);
  ASSERT_EQ(PagerState::kWriterDatabaseModified, pager->state());
  {
    auto page = pager->WritePage(PageNumber{4});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x77};
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }

  EXPECT_EQ(syncs, journal->sync_count);
  EXPECT_EQ(0U, environment.main->write_count);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(2U, environment.main->write_count);
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
}

TEST(WritePager, ReauthorizesADontWritePinBeforeLaterMutation) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
    ASSERT_TRUE(pager->WritePage(*page).has_value());
    EXPECT_TRUE(page->writable());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  EXPECT_EQ(2U, environment.main->write_count);
}

TEST(WritePager, FullRollbackSkipsEqualSizeTruncationAndRetainsArmedFailure) {
  WritableEnvironment environment{MakeDatabaseImage(4)};
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  for (const PageNumber number : std::array{PageNumber{2}, PageNumber{3}}) {
    auto page = pager->WritePage(number);
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(PagerState::kWriterDatabaseModified, pager->state());
  ASSERT_EQ(0U, environment.main->write_count);
  environment.main->truncate_failures_remaining = 1;

  ASSERT_TRUE(pager->Rollback().has_value());

  EXPECT_EQ(1, environment.main->truncate_failures_remaining);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_EQ(2U, environment.main->write_count);
  EXPECT_EQ(1U, environment.main->sync_count);
  EXPECT_EQ(PagerState::kReader, pager->state());
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
}

TEST(WritePager, FullRollbackReportsActualSizeFailureBeforeRestoringImages) {
  WritableEnvironment environment{MakeDatabaseImage(4)};
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  for (const PageNumber number : std::array{PageNumber{2}, PageNumber{3}}) {
    auto page = pager->WritePage(number);
    ASSERT_TRUE(page.has_value());
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(PagerState::kWriterDatabaseModified, pager->state());
  environment.main->size_failures_remaining = 1;

  const auto rolled_back = pager->Rollback();

  ASSERT_FALSE(rolled_back.has_value());
  EXPECT_EQ(ErrorCode::kIo, rolled_back.error().code());
  EXPECT_EQ(PagerState::kError, pager->state());
  EXPECT_TRUE(environment.JournalPresent());
  EXPECT_EQ(0, environment.main->size_failures_remaining);
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
}

TEST(WritePager, SavepointsDisableDontWrite) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    ASSERT_TRUE(pager->MarkPageDontWrite(*page).has_value());
    EXPECT_TRUE(page->writable());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  ASSERT_TRUE(pager->ReleaseSavepoint(*savepoint).has_value());

  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, CacheOnlySavepointRollbackDoesNotConsumePendingJournalSynchronizationFailure) {
  WritableEnvironment environment;
  const std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  const std::shared_ptr<MemoryFileState> journal = environment.JournalFile();
  ASSERT_NE(nullptr, journal);
  journal->sync_failures_remaining = 1;
  const std::size_t locks = environment.main->locks.size();

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  EXPECT_EQ(0U, journal->sync_count);
  EXPECT_EQ(1, journal->sync_failures_remaining);
  EXPECT_EQ(locks, environment.main->locks.size());
  EXPECT_EQ(PagerState::kWriterCacheModified, pager->state());
  {
    const auto restored = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(std::byte{2}, restored->frame().bytes()[100]);
  }
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);

  const auto committed = pager->Commit();
  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::kIo, committed.error().code());
  EXPECT_EQ(0, journal->sync_failures_remaining);
  EXPECT_EQ(0U, environment.main->write_count);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(PagerState::kReader, pager->state());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, SavepointRollbackDoesNotPublishAnUnchangedScope) {
  WritableEnvironment environment;
  const std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  EXPECT_EQ(0U, environment.JournalFile()->sync_count);

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  EXPECT_EQ(0U, environment.JournalFile()->sync_count);
  {
    const auto restored = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(std::byte{0x7f}, restored->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, AllocatesZeroFilledPagesAndRollbackRemovesThem) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(PageNumber{3}, page->frame().page_number());
    EXPECT_TRUE(std::ranges::all_of(page->frame().bytes(),
                                    [](std::byte value) { return value == std::byte{0}; }));
  }
  EXPECT_EQ(3U, pager->page_count());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(2U, pager->page_count());
  EXPECT_EQ(kPageSize * 2U, environment.main->bytes.size());
}

TEST(WritePager, MakesTruncationTerminalAndDurableBeforePhysicalCleanup) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 2);
  }
  auto retained_result = pager->ReadPage(PageNumber{2});
  ASSERT_TRUE(retained_result.has_value());
  std::optional<ReadPagePin> retained;
  retained.emplace(std::move(*retained_result));
  const auto pinned = pager->TruncateImage(2);
  ASSERT_FALSE(pinned.has_value());
  EXPECT_EQ(ErrorCode::kBusy, pinned.error().code());
  retained.reset();

  ASSERT_TRUE(pager->TruncateImage(2).has_value());
  const auto later_write = pager->WritePage(PageNumber{2});
  ASSERT_FALSE(later_write.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, later_write.error().code());
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(kPageSize * 2U, environment.main->bytes.size());
  EXPECT_EQ(2U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 28, 4}));
}

TEST(WritePager, ReopensAndRecoversAHotJournalBeforePublishingTheSnapshot) {
  WritableEnvironment environment;
  {
    std::unique_ptr<Pager> crashed = OpenWritable(environment, 1);
    ASSERT_NE(nullptr, crashed);
    ASSERT_TRUE(crashed->BeginRead().has_value());
    ASSERT_TRUE(crashed->BeginWrite().has_value());
    {
      auto writable = crashed->WritePage(PageNumber{2});
      ASSERT_TRUE(writable.has_value());
      writable->mutable_bytes().value()[100] = std::byte{0x7f};
    }
    {
      const auto writable = crashed->WritePage(PageNumber{1});
      ASSERT_TRUE(writable.has_value());
    }
    {
      const auto trigger = crashed->ReadPage(PageNumber{1});
      ASSERT_TRUE(trigger.has_value());
    }
    ASSERT_TRUE(environment.JournalPresent());
    EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  }

  std::unique_ptr<Pager> recovered = OpenWritable(environment);
  ASSERT_NE(nullptr, recovered);
  ASSERT_TRUE(recovered->BeginRead().has_value());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
  {
    auto page = recovered->ReadPage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(std::byte{2}, page->frame().bytes()[100]);
  }
}

TEST(WritePager, RetainsHotJournalWhenTheRecoveryHeaderReadIsShort) {
  WritableEnvironment environment;
  {
    std::unique_ptr<Pager> crashed = OpenWritable(environment, 1);
    ASSERT_NE(nullptr, crashed);
    ASSERT_TRUE(crashed->BeginRead().has_value());
    ASSERT_TRUE(crashed->BeginWrite().has_value());
    {
      auto writable = crashed->WritePage(PageNumber{2});
      ASSERT_TRUE(writable.has_value());
      writable->mutable_bytes().value()[100] = std::byte{0x7f};
    }
    {
      const auto writable = crashed->WritePage(PageNumber{1});
      ASSERT_TRUE(writable.has_value());
    }
    ASSERT_TRUE(crashed->ReadPage(PageNumber{1}).has_value());
    ASSERT_TRUE(environment.JournalPresent());
    ASSERT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  }

  const auto journal = environment.JournalFile();
  const std::size_t journal_size = journal->bytes.size();
  journal->short_read = std::pair{FileOffset{0}, ByteCount{4}};
  auto failed = OpenWritable(environment);
  ASSERT_NE(nullptr, failed);
  const auto recovered = failed->BeginRead();

  EXPECT_FALSE(recovered.has_value());
  if (!recovered.has_value()) {
    EXPECT_EQ(ErrorCode::kIo, recovered.error().code());
    EXPECT_EQ(10, recovered.error().primary_sqlite_code());
    EXPECT_EQ(10 | (2 << 8), recovered.error().sqlite_code());
  }
  EXPECT_EQ(PagerState::kError, failed->state());
  EXPECT_FALSE(failed->in_read_transaction());
  EXPECT_EQ(nullptr, failed->header());
  EXPECT_TRUE(environment.JournalPresent());
  EXPECT_EQ(journal_size, journal->bytes.size());
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize + 100U]);
  failed.reset();

  auto retry = OpenWritable(environment);
  ASSERT_NE(nullptr, retry);
  ASSERT_TRUE(retry->BeginRead().has_value());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, UpdatesTheChangeCounterOnlyOnceAcrossExclusiveLockRetry) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  environment.main->failing_lock = DatabaseLock::kExclusive;
  environment.main->lock_failures_remaining = 1;

  const auto first = pager->Commit();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::kBusy, first.error().code());
  EXPECT_EQ(PagerState::kWriterCacheModified, pager->state());
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(8U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 24, 4}));
  EXPECT_EQ(8U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 92, 4}));
}

TEST(WritePager, RollsBackAfterAPartiallyFailedDatabaseWrite) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    std::ranges::fill(writable->mutable_bytes().value(), std::byte{0x7f});
  }
  environment.main->failing_write_attempt = environment.main->write_attempt_count + 1U;
  environment.main->partial_write_before_failure = true;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::kIo, committed.error().code());
  ASSERT_NE(original, environment.main->bytes);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(original, environment.main->bytes);
  EXPECT_EQ(PagerState::kReader, pager->state());
}

TEST(WritePager, SavepointRollbackRetainsSpilledGrowthUntilCommit) {
  WritableEnvironment environment;
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
    appended->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    const auto trigger = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(kPageSize * 3U, environment.main->bytes.size());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  EXPECT_EQ(2U, pager->page_count());
  EXPECT_EQ(kPageSize * 3U, environment.main->bytes.size());
  EXPECT_EQ(0U, environment.main->truncate_count);
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(kPageSize * 2U, environment.main->bytes.size());
  EXPECT_EQ(1U, environment.main->truncate_count);
}

TEST(WritePager, SavepointRollbackRetainsExtentFailureUntilFinalizedCleanup) {
  for (const bool fail_size : {true, false}) {
    SCOPED_TRACE(fail_size);
    WritableEnvironment environment;
    const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
    ASSERT_NE(nullptr, pager);
    ASSERT_TRUE(pager->BeginRead().has_value());
    ASSERT_TRUE(pager->BeginWrite().has_value());
    const auto savepoint = pager->CreateSavepoint();
    ASSERT_TRUE(savepoint.has_value());
    {
      const auto appended = pager->AllocatePage();
      ASSERT_TRUE(appended.has_value());
    }
    {
      const auto header = pager->WritePage(PageNumber{1});
      ASSERT_TRUE(header.has_value());
    }
    {
      const auto trigger = pager->ReadPage(PageNumber{1});
      ASSERT_TRUE(trigger.has_value());
    }
    ASSERT_EQ(3U * kPageSize, environment.main->bytes.size());
    if (fail_size) {
      environment.main->size_failures_remaining = 1;
    } else {
      environment.main->truncate_failures_remaining = 1;
    }

    ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

    EXPECT_EQ(2U, pager->page_count());
    EXPECT_EQ(3U * kPageSize, environment.main->bytes.size());
    EXPECT_EQ(0U, environment.main->truncate_count);
    EXPECT_EQ(fail_size ? 1 : 0, environment.main->size_failures_remaining);
    EXPECT_EQ(fail_size ? 0 : 1, environment.main->truncate_failures_remaining);
    const auto committed = pager->Commit();
    ASSERT_FALSE(committed.has_value());
    EXPECT_EQ(ErrorCode::kIo, committed.error().code());
    EXPECT_EQ(PagerState::kWriterFinished, pager->state());
    EXPECT_FALSE(environment.JournalPresent());
    EXPECT_EQ(3U * kPageSize, environment.main->bytes.size());
    const std::size_t writes = environment.main->write_count;
    const std::size_t syncs = environment.main->sync_count;

    ASSERT_TRUE(pager->Commit().has_value());

    EXPECT_EQ(2U * kPageSize, environment.main->bytes.size());
    EXPECT_EQ(1U, environment.main->truncate_count);
    EXPECT_EQ(writes, environment.main->write_count);
    EXPECT_EQ(syncs, environment.main->sync_count);
    EXPECT_EQ(PagerState::kReader, pager->state());
  }
}

TEST(WritePager, NestedRepeatedSavepointRollbackRetainsTheLargestSpilledExtentUntilCommit) {
  WritableEnvironment environment;
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto outer = pager->CreateSavepoint();
  ASSERT_TRUE(outer.has_value());
  {
    const auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(3U * kPageSize, environment.main->bytes.size());
  const auto inner = pager->CreateSavepoint();
  ASSERT_TRUE(inner.has_value());
  {
    const auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(4U * kPageSize, environment.main->bytes.size());
  for (unsigned attempt = 0; attempt < 2U; ++attempt) {
    SCOPED_TRACE(attempt);
    ASSERT_TRUE(pager->RollbackToSavepoint(*inner).has_value());
    EXPECT_EQ(3U, pager->page_count());
    EXPECT_EQ(4U * kPageSize, environment.main->bytes.size());
    EXPECT_EQ(0U, environment.main->truncate_count);
  }
  ASSERT_TRUE(pager->RollbackToSavepoint(*outer).has_value());
  EXPECT_EQ(2U, pager->page_count());
  EXPECT_EQ(4U * kPageSize, environment.main->bytes.size());
  EXPECT_EQ(0U, environment.main->truncate_count);

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(2U * kPageSize, environment.main->bytes.size());
  EXPECT_EQ(1U, environment.main->truncate_count);
}

TEST(WritePager, ReturnedToEmptySavepointCleansSpilledBytesDuringNoOpCommit) {
  test::WritePagerFixedVfs vfs{false};
  const std::unique_ptr<Pager> pager = test::OpenWritePager(vfs, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  ASSERT_TRUE(test::InitializeEmptyBtreeImage(*pager).has_value());
  {
    const auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(2U * test::kWritePagerPageSize, vfs.database_bytes().size());
  const std::size_t writes = vfs.total_database_writes();
  const std::size_t syncs = vfs.total_database_syncs();

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  EXPECT_EQ(0U, pager->page_count());
  EXPECT_EQ(2U * test::kWritePagerPageSize, vfs.database_bytes().size());
  EXPECT_EQ(writes, vfs.total_database_writes());
  EXPECT_EQ(syncs, vfs.total_database_syncs());
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_TRUE(vfs.database_bytes().empty());
  EXPECT_EQ(writes, vfs.total_database_writes());
  EXPECT_EQ(syncs, vfs.total_database_syncs());
  EXPECT_EQ(PagerState::kReader, pager->state());
}

TEST(WritePager, WriterFinishedAllowsOnlyTheMatchingCleanupRetry) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  environment.main->failing_unlock = DatabaseLock::kShared;
  environment.main->unlock_failures_remaining = 1;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::kIo, committed.error().code());
  EXPECT_EQ(PagerState::kWriterFinished, pager->state());
  const auto read = pager->ReadPage(PageNumber{1});
  ASSERT_FALSE(read.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, read.error().code());
  const auto rollback = pager->Rollback();
  ASSERT_FALSE(rollback.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, rollback.error().code());
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(PagerState::kReader, pager->state());
}

TEST(WritePager, CacheOnlyRollbackPerformsNoDatabaseIo) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->Rollback().has_value());

  EXPECT_EQ(original, environment.main->bytes);
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_EQ(0U, environment.JournalFile()->sync_count);
  const auto restored = pager->ReadPage(PageNumber{2});
  ASSERT_TRUE(restored.has_value());
  EXPECT_EQ(std::byte{2}, restored->frame().bytes()[100]);
}

TEST(WritePager, CacheOnlySavepointRollbackRestoresTheCachedImageWithoutDatabaseIo) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x33};
  }
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  {
    auto restored = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(std::byte{0x33}, restored->frame().bytes()[100]);
  }
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, SavepointReplayPreservesADirtyCachedImageAfterDatabaseWriteback) {
  for (const bool fail_write : {false, true}) {
    SCOPED_TRACE(fail_write);
    WritableEnvironment environment{MakeDatabaseImage(3)};
    const std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
    ASSERT_NE(nullptr, pager);
    ASSERT_TRUE(pager->BeginRead().has_value());
    ASSERT_TRUE(pager->BeginWrite().has_value());
    {
      auto second = pager->WritePage(PageNumber{2});
      ASSERT_TRUE(second.has_value());
      second->mutable_bytes().value()[100] = std::byte{0x22};
    }
    {
      auto third = pager->WritePage(PageNumber{3});
      ASSERT_TRUE(third.has_value());
      third->mutable_bytes().value()[100] = std::byte{0x33};
    }
    {
      const auto trigger = pager->ReadPage(PageNumber{1});
      ASSERT_TRUE(trigger.has_value());
    }
    ASSERT_EQ(PagerState::kWriterDatabaseModified, pager->state());
    const auto savepoint = pager->CreateSavepoint();
    ASSERT_TRUE(savepoint.has_value());
    {
      auto third = pager->WritePage(PageNumber{3});
      ASSERT_TRUE(third.has_value());
      third->mutable_bytes().value()[100] = std::byte{0x77};
    }
    const std::size_t writes = environment.main->write_count;
    if (fail_write) {
      environment.main->failing_write_attempt = environment.main->write_attempt_count + 1U;
    }

    const auto rolled_back = pager->RollbackToSavepoint(*savepoint);

    if (fail_write) {
      ASSERT_FALSE(rolled_back.has_value());
      EXPECT_EQ(ErrorCode::kIo, rolled_back.error().code());
      EXPECT_EQ(writes, environment.main->write_count);
      EXPECT_EQ(std::byte{3}, environment.main->bytes[2U * kPageSize + 100U]);
    } else {
      ASSERT_TRUE(rolled_back.has_value());
      EXPECT_EQ(writes + 1U, environment.main->write_count);
      EXPECT_EQ(std::byte{0x33}, environment.main->bytes[2U * kPageSize + 100U]);
    }
    {
      const auto restored = pager->ReadPage(PageNumber{3});
      ASSERT_TRUE(restored.has_value());
      EXPECT_EQ(fail_write ? std::byte{0x77} : std::byte{0x33}, restored->frame().bytes()[100]);
      EXPECT_TRUE(restored->frame().dirty());
    }
    ASSERT_TRUE(pager->Rollback().has_value());
    EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
    EXPECT_EQ(std::byte{3}, environment.main->bytes[2U * kPageSize + 100U]);
  }
}

TEST(WritePager, SavepointReplayPreservesTheWriterLockedStateWhenNothingChanged) {
  WritableEnvironment environment;
  const std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());

  EXPECT_EQ(PagerState::kWriterLocked, pager->state());
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(PagerState::kReader, pager->state());
}

TEST(WritePager, JournalRecordFailureNeverGrantsMutableAccessAndRequiresRollback) {
  WritableEnvironment environment;
  const std::shared_ptr<MemoryFileState> journal = environment.PrepareJournalFile();
  journal->failing_write_attempt = 2;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  const auto first = pager->WritePage(PageNumber{2});

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::kIo, first.error().code());
  EXPECT_EQ(PagerState::kWriterLocked, pager->state());
  EXPECT_EQ(ErrorCode::kIo, pager->write_failure_code());
  const auto claimed = pager->ClaimWriteCoordinator();
  ASSERT_FALSE(claimed.has_value());
  EXPECT_EQ(ErrorCode::kIo, claimed.error().code());
  const auto second = pager->WritePage(PageNumber{2});
  ASSERT_FALSE(second.has_value());
  EXPECT_EQ(ErrorCode::kIo, second.error().code());
  const auto allocated = pager->AllocatePage();
  ASSERT_FALSE(allocated.has_value());
  EXPECT_EQ(ErrorCode::kIo, allocated.error().code());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_FALSE(savepoint.has_value());
  EXPECT_EQ(ErrorCode::kIo, savepoint.error().code());
  const auto truncated = pager->TruncateImage(1);
  ASSERT_FALSE(truncated.has_value());
  EXPECT_EQ(ErrorCode::kIo, truncated.error().code());
  const auto committed = pager->Commit();
  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::kIo, committed.error().code());
  EXPECT_EQ(0U, environment.main->write_count);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_FALSE(environment.JournalPresent());
}

TEST(WritePager, PromotesTheSoleReadPinWithoutEvictionOrReread) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment, 0);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto read = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(read.has_value());
    const PageFrame* const frame = &read->frame();
    const std::size_t reads = environment.main->read_count;

    auto write = pager->WritePage(std::move(*read));

    ASSERT_TRUE(write.has_value());
    EXPECT_EQ(frame, &write->frame());
    EXPECT_EQ(reads, environment.main->read_count);
    write->mutable_bytes().value()[100] = std::byte{0x6a};
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, HandsOffWritePermissionWithoutReleasingOrRereadingTheFrame) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment, 0);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  constexpr std::size_t kMarkerOffset = 100;
  constexpr std::byte kChangedMarker{0x6a};

  {
    auto write = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(write.has_value());
    const PageFrame* const frame = &write->frame();
    {
      auto bytes = write->mutable_bytes();
      ASSERT_TRUE(bytes.has_value());
      (*bytes)[kMarkerOffset] = kChangedMarker;
    }
    const std::size_t events = environment.state->trace.size();
    const std::size_t pins = pager->cache_pin_count();

    auto read = pager->ReadPage(std::move(*write));

    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(frame, &read->frame());
    EXPECT_TRUE(read->frame().dirty());
    EXPECT_EQ(kChangedMarker, read->frame().bytes()[kMarkerOffset]);
    EXPECT_EQ(events, environment.state->trace.size());
    EXPECT_EQ(pins, pager->cache_pin_count());
    EXPECT_TRUE(read->sole());
    auto peer = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(peer.has_value());
    EXPECT_EQ(frame, &peer->frame());
    EXPECT_FALSE(read->sole());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, RejectsConsumedAndForeignWritePinHandoffs) {
  WritableEnvironment environment;
  WritableEnvironment foreign_environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  std::unique_ptr<Pager> foreign = OpenWritable(foreign_environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_NE(nullptr, foreign);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(foreign->BeginRead().has_value());
  ASSERT_TRUE(foreign->BeginWrite().has_value());
  {
    auto write = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(write.has_value());
    auto read = pager->ReadPage(std::move(*write));
    ASSERT_TRUE(read.has_value());
    const auto consumed = pager->ReadPage(std::move(*write));
    ASSERT_FALSE(consumed.has_value());
    EXPECT_EQ(ErrorCode::kMisuse, consumed.error().code());
    auto wrong_owner = foreign->WritePage(PageNumber{2});
    ASSERT_TRUE(wrong_owner.has_value());
    const std::size_t events = environment.state->trace.size();
    const std::size_t foreign_events = foreign_environment.state->trace.size();
    const auto rejected = pager->ReadPage(std::move(*wrong_owner));
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::kMisuse, rejected.error().code());
    EXPECT_EQ(events, environment.state->trace.size());
    EXPECT_EQ(foreign_events, foreign_environment.state->trace.size());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
  ASSERT_TRUE(foreign->Rollback().has_value());
}

TEST(WritePager, RePromotesAHandedOffFrameOnlyAfterItsReadPeerCloses) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto write = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(write.has_value());
    const PageFrame* const frame = &write->frame();
    auto read = pager->ReadPage(std::move(*write));
    ASSERT_TRUE(read.has_value());
    auto peer = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(peer.has_value());
    const auto blocked = pager->WritePage(std::move(*read));
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(ErrorCode::kBusy, blocked.error().code());
    auto promoted = pager->WritePage(std::move(*peer));
    ASSERT_TRUE(promoted.has_value());
    EXPECT_EQ(frame, &promoted->frame());
    EXPECT_TRUE(promoted->mutable_bytes().has_value());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, RejectsReadPinPromotionWhileAnotherPinExists) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto first = pager->ReadPage(PageNumber{2});
    auto second = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());

    const auto promoted = pager->WritePage(std::move(*first));

    ASSERT_FALSE(promoted.has_value());
    EXPECT_EQ(ErrorCode::kBusy, promoted.error().code());
    EXPECT_EQ(PageNumber{2}, second->frame().page_number());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, PromotedReadPinJournalFailureReleasesTheCleanFrame) {
  WritableEnvironment environment;
  const std::shared_ptr<MemoryFileState> journal = environment.PrepareJournalFile();
  journal->failing_write_attempt = 2;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  const PageFrame* frame = nullptr;
  std::size_t reads = 0;
  {
    auto read = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(read.has_value());
    frame = &read->frame();
    reads = environment.main->read_count;

    const auto promoted = pager->WritePage(std::move(*read));

    ASSERT_FALSE(promoted.has_value());
    EXPECT_EQ(ErrorCode::kIo, promoted.error().code());
  }
  {
    auto read = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(frame, &read->frame());
    EXPECT_FALSE(read->frame().dirty());
    EXPECT_EQ(std::byte{2}, read->frame().bytes()[100]);
    EXPECT_EQ(reads, environment.main->read_count);
  }
  EXPECT_EQ(ErrorCode::kIo, pager->write_failure_code());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_FALSE(environment.JournalPresent());
}

TEST(WritePager, RejectsAConsumedReadPinWithoutDereferencingIt) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  auto read = pager->ReadPage(PageNumber{2});
  ASSERT_TRUE(read.has_value());
  {
    const auto promoted = pager->WritePage(std::move(*read));
    ASSERT_TRUE(promoted.has_value());
  }

  const auto repeated = pager->WritePage(std::move(*read));

  ASSERT_FALSE(repeated.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, repeated.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, RejectsForeignPermutationPinsBeforeOpeningTheJournal) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  WritableEnvironment foreign_environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  std::unique_ptr<Pager> foreign_pager = OpenWritable(foreign_environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_NE(nullptr, foreign_pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(foreign_pager->BeginRead().has_value());
  ASSERT_TRUE(foreign_pager->BeginWrite().has_value());

  {
    auto second = foreign_pager->WritePage(PageNumber{2});
    auto third = foreign_pager->WritePage(PageNumber{3});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    std::array<PageNumberRekey, 2> rekeys{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
        PageNumberRekey{.pin = &*third, .final_page = PageNumber{2}},
    };

    const auto permuted = pager->PermutePageNumbers(rekeys);

    ASSERT_FALSE(permuted.has_value());
    EXPECT_EQ(ErrorCode::kMisuse, permuted.error().code());
    EXPECT_EQ(PageNumber{2}, second->frame().page_number());
    EXPECT_EQ(PageNumber{3}, third->frame().page_number());
    EXPECT_FALSE(environment.JournalPresent());
  }
  ASSERT_TRUE(foreign_pager->Rollback().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, RejectsInvalidPermutationWithoutChangingPageNumbers) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto second = pager->WritePage(PageNumber{2});
    auto third = pager->WritePage(PageNumber{3});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    std::array<PageNumberRekey, 2> rekeys{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
        PageNumberRekey{.pin = &*third, .final_page = PageNumber{3}},
    };

    const auto permuted = pager->PermutePageNumbers(rekeys);

    ASSERT_FALSE(permuted.has_value());
    EXPECT_EQ(ErrorCode::kMisuse, permuted.error().code());
    EXPECT_EQ(PageNumber{2}, second->frame().page_number());
    EXPECT_EQ(PageNumber{3}, third->frame().page_number());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, RejectsASinglePageMoveThatIsNotAPermutation) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto second = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(second.has_value());
    std::array<PageNumberRekey, 1> rekeys{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
    };

    const auto permuted = pager->PermutePageNumbers(rekeys);

    ASSERT_FALSE(permuted.has_value());
    EXPECT_EQ(ErrorCode::kMisuse, permuted.error().code());
    EXPECT_EQ(PageNumber{2}, second->frame().page_number());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, PermutesCapturedDirtyPageNumbersAndSavepointRestoresThem) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());

  {
    auto second = pager->WritePage(PageNumber{2});
    auto third = pager->WritePage(PageNumber{3});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    second->mutable_bytes().value()[100] = std::byte{0x22};
    third->mutable_bytes().value()[100] = std::byte{0x33};
    std::array<PageNumberRekey, 2> rekeys{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
        PageNumberRekey{.pin = &*third, .final_page = PageNumber{2}},
    };

    ASSERT_TRUE(pager->PermutePageNumbers(rekeys).has_value());
    EXPECT_EQ(PageNumber{3}, second->frame().page_number());
    EXPECT_EQ(PageNumber{2}, third->frame().page_number());
    EXPECT_EQ(std::byte{0x22}, second->frame().bytes()[100]);
    EXPECT_EQ(std::byte{0x33}, third->frame().bytes()[100]);
  }

  {
    auto second = pager->ReadPage(PageNumber{2});
    auto third = pager->ReadPage(PageNumber{3});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    EXPECT_EQ(std::byte{0x33}, second->frame().bytes()[100]);
    EXPECT_EQ(std::byte{0x22}, third->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  {
    auto second = pager->ReadPage(PageNumber{2});
    auto third = pager->ReadPage(PageNumber{3});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    EXPECT_EQ(std::byte{2}, second->frame().bytes()[100]);
    EXPECT_EQ(std::byte{3}, third->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, PermutesAThreePageCycleWithoutExposingTheLockingSentinel) {
  WritableEnvironment environment{MakeDatabaseImage(4)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  {
    auto second = pager->WritePage(PageNumber{2});
    auto third = pager->WritePage(PageNumber{3});
    auto fourth = pager->WritePage(PageNumber{4});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    ASSERT_TRUE(fourth.has_value());
    second->mutable_bytes().value()[100] = std::byte{0x22};
    third->mutable_bytes().value()[100] = std::byte{0x33};
    fourth->mutable_bytes().value()[100] = std::byte{0x44};
    std::array<PageNumberRekey, 3> rekeys{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
        PageNumberRekey{.pin = &*third, .final_page = PageNumber{4}},
        PageNumberRekey{.pin = &*fourth, .final_page = PageNumber{2}},
    };

    ASSERT_TRUE(pager->PermutePageNumbers(rekeys).has_value());
    EXPECT_EQ(PageNumber{3}, second->frame().page_number());
    EXPECT_EQ(PageNumber{4}, third->frame().page_number());
    EXPECT_EQ(PageNumber{2}, fourth->frame().page_number());
  }
  {
    auto second = pager->ReadPage(PageNumber{2});
    auto third = pager->ReadPage(PageNumber{3});
    auto fourth = pager->ReadPage(PageNumber{4});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    ASSERT_TRUE(fourth.has_value());
    EXPECT_EQ(std::byte{0x44}, second->frame().bytes()[100]);
    EXPECT_EQ(std::byte{0x22}, third->frame().bytes()[100]);
    EXPECT_EQ(std::byte{0x33}, fourth->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, ContentHistorySurvivesSavepointRollbackAndClearsWithOuterRollback) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(pager->MarkPageContentRequired(PageNumber{2}).has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  ASSERT_TRUE(pager->MarkPageContentRequired(PageNumber{1}).has_value());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  EXPECT_TRUE(pager->PageContentRequired(PageNumber{1}));
  EXPECT_TRUE(pager->PageContentRequired(PageNumber{2}));
  ASSERT_TRUE(pager->Rollback().has_value());

  ASSERT_TRUE(pager->BeginWrite().has_value());
  EXPECT_FALSE(pager->PageContentRequired(PageNumber{1}));
  EXPECT_FALSE(pager->PageContentRequired(PageNumber{2}));
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, JournalSyncFailurePermitsOnlyRollbackAndDoesNotWriteTheDatabase) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  environment.JournalFile()->sync_failures_remaining = 1;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::kIo, committed.error().code());
  const auto write = pager->WritePage(PageNumber{1});
  ASSERT_FALSE(write.has_value());
  EXPECT_EQ(ErrorCode::kIo, write.error().code());
  EXPECT_EQ(0U, environment.main->write_count);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(PagerState::kReader, pager->state());
}

TEST(WritePager, DatabaseSyncFailureRollsBackEveryWrittenPage) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  environment.main->sync_failures_remaining = 1;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::kIo, committed.error().code());
  ASSERT_NE(original, environment.main->bytes);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(original, environment.main->bytes);
  EXPECT_EQ(PagerState::kReader, pager->state());
}

TEST(WritePager, CommitJournalDeletionFailureEntersPersistentError) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  environment.state->failing_delete = std::string{kCanonicalPath} + "-journal";
  environment.state->delete_failures_remaining = 1;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::kIo, committed.error().code());
  EXPECT_EQ(PagerState::kError, pager->state());
  EXPECT_TRUE(environment.JournalPresent());
  const auto rollback = pager->Rollback();
  ASSERT_FALSE(rollback.has_value());
  EXPECT_EQ(ErrorCode::kIo, rollback.error().code());
}

TEST(WritePager, RollbackJournalDeletionFailureEntersPersistentError) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  environment.state->failing_delete = std::string{kCanonicalPath} + "-journal";
  environment.state->delete_failures_remaining = 1;

  const auto rolled_back = pager->Rollback();

  ASSERT_FALSE(rolled_back.has_value());
  EXPECT_EQ(ErrorCode::kIo, rolled_back.error().code());
  EXPECT_EQ(PagerState::kError, pager->state());
  EXPECT_TRUE(environment.JournalPresent());
}

TEST(WritePager, PostCommitTruncateFailureRetriesOnlyCleanup) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 2);
  }
  ASSERT_TRUE(pager->TruncateImage(2).has_value());
  environment.main->truncate_failures_remaining = 1;

  const auto first = pager->Commit();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::kIo, first.error().code());
  EXPECT_EQ(PagerState::kWriterFinished, pager->state());
  EXPECT_FALSE(environment.JournalPresent());
  const std::size_t writes = environment.main->write_count;
  const std::size_t syncs = environment.main->sync_count;
  ASSERT_TRUE(pager->Commit().has_value());
  EXPECT_EQ(writes, environment.main->write_count);
  EXPECT_EQ(syncs, environment.main->sync_count);
  EXPECT_EQ(kPageSize * 2U, environment.main->bytes.size());
}

TEST(WritePager, HotRecoveryContentionReleasesSharedLockBeforeRetry) {
  WritableEnvironment environment;
  {
    std::unique_ptr<Pager> crashed = OpenWritable(environment, 1);
    ASSERT_NE(nullptr, crashed);
    ASSERT_TRUE(crashed->BeginRead().has_value());
    ASSERT_TRUE(crashed->BeginWrite().has_value());
    {
      auto writable = crashed->WritePage(PageNumber{2});
      ASSERT_TRUE(writable.has_value());
      writable->mutable_bytes().value()[100] = std::byte{0x7f};
    }
    {
      const auto writable = crashed->WritePage(PageNumber{1});
      ASSERT_TRUE(writable.has_value());
    }
    {
      const auto trigger = crashed->ReadPage(PageNumber{1});
      ASSERT_TRUE(trigger.has_value());
    }
  }
  environment.main->failing_lock = DatabaseLock::kExclusive;
  environment.main->lock_failures_remaining = 1;
  std::unique_ptr<Pager> recovered = OpenWritable(environment);
  ASSERT_NE(nullptr, recovered);

  const auto first = recovered->BeginRead();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::kBusy, first.error().code());
  EXPECT_EQ(DatabaseLock::kNone, environment.main->lock);
  EXPECT_EQ(PagerState::kOpen, recovered->state());
  ASSERT_TRUE(recovered->BeginRead().has_value());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, RepeatedLargeSectorWritesDoNotReloadProtectedNeighbors) {
  WritableEnvironment environment{MakeDatabaseImage(8)};
  environment.main->properties.sector_size = ByteCount{4096};
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x33};
  }
  const std::size_t reads_after_capture = environment.main->read_count;

  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[101] = std::byte{0x44};
  }

  EXPECT_EQ(reads_after_capture, environment.main->read_count);
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, LargeSectorRescanAcceptsExistingWritablePeerPins) {
  WritableEnvironment environment{MakeDatabaseImage(8)};
  environment.main->properties.sector_size = ByteCount{4096};
  std::unique_ptr<Pager> pager = OpenWritable(environment, 8);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto second = pager->WritePage(PageNumber{2});
    auto third = pager->WritePage(PageNumber{3});
    auto fourth = pager->WritePage(PageNumber{4});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(third.has_value());
    ASSERT_TRUE(fourth.has_value());
    second->mutable_bytes().value()[100] = std::byte{0x22};
    third->mutable_bytes().value()[100] = std::byte{0x33};
    fourth->mutable_bytes().value()[100] = std::byte{0x44};
    const std::array<PageNumberRekey, 3> cycle{
        PageNumberRekey{.pin = &*second, .final_page = PageNumber{3}},
        PageNumberRekey{.pin = &*third, .final_page = PageNumber{4}},
        PageNumberRekey{.pin = &*fourth, .final_page = PageNumber{2}},
    };

    ASSERT_TRUE(pager->PermutePageNumbers(cycle).has_value());

    EXPECT_EQ(PageNumber{3}, second->frame().page_number());
    EXPECT_EQ(PageNumber{4}, third->frame().page_number());
    EXPECT_EQ(PageNumber{2}, fourth->frame().page_number());
  }
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, LargeSectorCaptureDirtiesEveryProtectedPeer) {
  WritableEnvironment environment{MakeDatabaseImage(8)};
  environment.main->properties.sector_size = ByteCount{4096};
  std::unique_ptr<Pager> pager = OpenWritable(environment, 8);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto writable = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(writable.has_value());
    writable->mutable_bytes().value()[100] = std::byte{0x7f};
  }

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(8U, environment.main->write_count);
  EXPECT_EQ(2U, environment.JournalFile()->sync_count);
}

TEST(WritePager, CommitsLogicalGrowthWhenPageOneMatchesTheNewImageSize) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
    appended->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 3);
  }

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(3U, pager->page_count());
  EXPECT_EQ(kPageSize * 3U, environment.main->bytes.size());
  EXPECT_EQ(3U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 28, 4}));
  EXPECT_EQ(std::byte{0x7f}, environment.main->bytes[kPageSize * 2U + 100U]);
  ASSERT_TRUE(pager->EndRead().has_value());
  ASSERT_TRUE(pager->BeginRead().has_value());
  auto appended = pager->ReadPage(PageNumber{3});
  ASSERT_TRUE(appended.has_value());
  EXPECT_EQ(std::byte{0x7f}, appended->frame().bytes()[100]);
}

TEST(WritePager, GrowsASkippedTailWithOneZeroPageWriteBeforeDatabaseSync) {
  WritableEnvironment environment;

  ASSERT_TRUE(CommitGrowth(environment, true));

  ASSERT_EQ(3U * kPageSize, environment.main->bytes.size());
  EXPECT_EQ(2U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_EQ(1U, environment.main->sync_count);
  EXPECT_TRUE(std::ranges::all_of(ByteView{environment.main->bytes}.subspan(2U * kPageSize),
                                  [](std::byte value) { return value == std::byte{0}; }));
  const auto synced =
      std::ranges::find(environment.state->trace, "sync:" + std::string{kCanonicalPath});
  ASSERT_NE(environment.state->trace.end(), synced);
  EXPECT_EQ(2, std::count(environment.state->trace.begin(), synced,
                          "write:" + std::string{kCanonicalPath}));
}

TEST(WritePager, DoesNotExtendAPartialFinalPageByLessThanOneFullPage) {
  WritableEnvironment environment;
  environment.main->bytes.push_back(std::byte{0x39});

  ASSERT_TRUE(CommitGrowth(environment, true));

  ASSERT_EQ(2U * kPageSize + 1U, environment.main->bytes.size());
  EXPECT_EQ(std::byte{0x39}, environment.main->bytes.back());
  EXPECT_EQ(1U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_EQ(1U, environment.main->sync_count);
}

TEST(WritePager, RecoversTheOriginalImageAfterAPartialZeroTailWriteFailure) {
  WritableEnvironment environment;
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  const std::unique_ptr<Pager> pager = OpenWritable(environment, 4);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
    ASSERT_TRUE(pager->MarkPageDontWrite(*appended).has_value());
  }
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    Store32(header->mutable_bytes().value(), 28, 3U);
  }
  environment.main->failing_write_attempt = environment.main->write_attempt_count + 2U;
  environment.main->partial_write_before_failure = true;

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::kIo, committed.error().code());
  EXPECT_TRUE(environment.JournalPresent());
  ASSERT_EQ(2U * kPageSize + kPageSize / 2U, environment.main->bytes.size());
  EXPECT_EQ(0U, environment.main->truncate_count);
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(1U, environment.main->truncate_count);
  EXPECT_EQ(PagerState::kReader, pager->state());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
}

TEST(WritePager, DoesNotPhysicallyExtendTheLockingPageAtCommit) {
  test::WritePagerFixedVfs vfs;
  constexpr std::uint32_t kLockingPage = 0x40000000U / kPageSize + 1U;
  vfs.SetReportedPageCount(kLockingPage - 1U);
  const std::unique_ptr<Pager> pager = test::OpenWritePager(vfs, 4);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    const auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
    ASSERT_EQ(PageNumber{kLockingPage + 1U}, appended->frame().page_number());
  }
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    Store32(header->mutable_bytes().value(), 28, kLockingPage);
  }
  ASSERT_TRUE(pager->TruncateImage(kLockingPage).has_value());

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(1U, vfs.total_database_writes());
  EXPECT_EQ(kLockingPage, pager->page_count());
  EXPECT_EQ(PagerState::kReader, pager->state());
}

TEST(WritePager, SpilledGrowthRollbackRestoresTheOriginalPhysicalImage) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
    appended->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(kPageSize * 3U, environment.main->bytes.size());

  ASSERT_TRUE(pager->Rollback().has_value());

  EXPECT_EQ(original, environment.main->bytes);
  EXPECT_EQ(2U, pager->page_count());
}

TEST(WritePager, ActualRollbackShrinkConsumesFailureAndLeavesTheJournalRecoverable) {
  WritableEnvironment environment;
  const ByteBuffer original = ByteBuffer::CopyOf(environment.main->bytes);
  std::unique_ptr<Pager> pager = OpenWritable(environment, 1);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    const auto appended = pager->AllocatePage();
    ASSERT_TRUE(appended.has_value());
  }
  {
    const auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
  }
  {
    const auto trigger = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(trigger.has_value());
  }
  ASSERT_EQ(3U * kPageSize, environment.main->bytes.size());
  environment.main->truncate_failures_remaining = 1;

  const auto rolled_back = pager->Rollback();

  ASSERT_FALSE(rolled_back.has_value());
  EXPECT_EQ(ErrorCode::kIo, rolled_back.error().code());
  EXPECT_EQ(0, environment.main->truncate_failures_remaining);
  EXPECT_EQ(PagerState::kError, pager->state());
  EXPECT_TRUE(environment.JournalPresent());
  pager.reset();
  pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
}

TEST(WritePager, TerminalShrinkRollbackRestoresTheOriginalImage) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 2);
  }
  ASSERT_TRUE(pager->TruncateImage(2).has_value());

  ASSERT_TRUE(pager->Rollback().has_value());

  EXPECT_EQ(original, environment.main->bytes);
  EXPECT_EQ(3U, pager->page_count());
  auto tail = pager->ReadPage(PageNumber{3});
  ASSERT_TRUE(tail.has_value());
  EXPECT_EQ(std::byte{3}, tail->frame().bytes()[100]);
}

TEST(WritePager, FinalImageRejectsEveryOperationExceptCommitOrFullRollback) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 2);
  }
  ASSERT_TRUE(pager->TruncateImage(2).has_value());

  const auto write = pager->WritePage(PageNumber{1});
  const auto allocate = pager->AllocatePage();
  const auto create = pager->CreateSavepoint();
  const auto release = pager->ReleaseSavepoint(*savepoint);
  const auto savepoint_rollback = pager->RollbackToSavepoint(*savepoint);
  const auto truncate = pager->TruncateImage(1);

  ASSERT_FALSE(write.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, write.error().code());
  ASSERT_FALSE(allocate.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, allocate.error().code());
  ASSERT_FALSE(create.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, create.error().code());
  ASSERT_FALSE(release.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, release.error().code());
  ASSERT_FALSE(savepoint_rollback.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, savepoint_rollback.error().code());
  ASSERT_FALSE(truncate.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, truncate.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, LivePinsBlockCommitRollbackAndSavepointRollback) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  std::optional<WritePagePin> writable;
  {
    auto acquired = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(acquired.has_value());
    writable.emplace(std::move(*acquired));
  }

  const auto commit = pager->Commit();
  const auto rollback = pager->Rollback();
  const auto savepoint_rollback = pager->RollbackToSavepoint(*savepoint);

  ASSERT_FALSE(commit.has_value());
  EXPECT_EQ(ErrorCode::kBusy, commit.error().code());
  ASSERT_FALSE(rollback.has_value());
  EXPECT_EQ(ErrorCode::kBusy, rollback.error().code());
  ASSERT_FALSE(savepoint_rollback.has_value());
  EXPECT_EQ(ErrorCode::kBusy, savepoint_rollback.error().code());
  writable.reset();
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, SavepointCreationAllowsReadPinsButRejectsWritePins) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    const auto read = pager->ReadPage(PageNumber{1});
    ASSERT_TRUE(read.has_value());
    ASSERT_TRUE(pager->CreateSavepoint().has_value());
  }
  std::optional<WritePagePin> write;
  {
    auto acquired = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(acquired.has_value());
    write.emplace(std::move(*acquired));
  }

  const auto blocked = pager->CreateSavepoint();

  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::kBusy, blocked.error().code());
  write.reset();
  ASSERT_TRUE(pager->CreateSavepoint().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, NestedSavepointRollbackRestoresEachCapturedGeneration) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x11};
  }
  const auto outer = pager->CreateSavepoint();
  ASSERT_TRUE(outer.has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x22};
  }
  const auto inner = pager->CreateSavepoint();
  ASSERT_TRUE(inner.has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x33};
  }

  ASSERT_TRUE(pager->RollbackToSavepoint(*inner).has_value());
  {
    auto page = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(std::byte{0x22}, page->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->RollbackToSavepoint(*outer).has_value());
  {
    auto page = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(std::byte{0x11}, page->frame().bytes()[100]);
  }
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(std::byte{2}, environment.main->bytes[kPageSize + 100U]);
}

TEST(WritePager, SavepointRollbackReappliesOneChangeCounterUpdateAfterCommitRetry) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  environment.main->failing_lock = DatabaseLock::kExclusive;
  environment.main->lock_failures_remaining = 1;
  ASSERT_FALSE(pager->Commit().has_value());

  ASSERT_TRUE(pager->RollbackToSavepoint(*savepoint).has_value());
  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(8U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 24, 4}));
}

TEST(WritePager, RollbackCleanupFailureRetriesOnlyTheLockDowngrade) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page = pager->WritePage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    page->mutable_bytes().value()[100] = std::byte{0x7f};
  }
  environment.main->failing_unlock = DatabaseLock::kShared;
  environment.main->unlock_failures_remaining = 1;

  const auto first = pager->Rollback();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::kIo, first.error().code());
  EXPECT_EQ(PagerState::kWriterFinished, pager->state());
  EXPECT_FALSE(environment.JournalPresent());
  const std::size_t writes = environment.main->write_count;
  const std::size_t syncs = environment.main->sync_count;
  const auto commit = pager->Commit();
  ASSERT_FALSE(commit.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, commit.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(writes, environment.main->write_count);
  EXPECT_EQ(syncs, environment.main->sync_count);
  EXPECT_EQ(PagerState::kReader, pager->state());
}

TEST(WritePager, CreatesAndCommitsAValidPageOneFromAnEmptyDatabase) {
  WritableEnvironment environment{{}};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  EXPECT_EQ(0U, pager->page_count());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto page_one = pager->AllocatePage();
    ASSERT_TRUE(page_one.has_value());
    ASSERT_EQ(PageNumber{1}, page_one->frame().page_number());
    const std::vector<std::byte> image = MakeDatabaseImage(1);
    std::ranges::copy(image, page_one->mutable_bytes().value().begin());
  }

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_EQ(kPageSize, environment.main->bytes.size());
  EXPECT_EQ(1U, pager->page_count());
  EXPECT_EQ(8U, LoadBigEndian<std::uint32_t>(
                    std::span<const std::byte, 4>{environment.main->bytes.data() + 24, 4}));
  ASSERT_TRUE(pager->EndRead().has_value());
  ASSERT_TRUE(pager->BeginRead().has_value());
  EXPECT_EQ(1U, pager->page_count());
}

TEST(WritePager, ReservedLockContentionLeavesTheReaderRetryable) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  environment.main->failing_lock = DatabaseLock::kReserved;
  environment.main->lock_failures_remaining = 1;

  const auto first = pager->BeginWrite();

  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(ErrorCode::kBusy, first.error().code());
  EXPECT_EQ(PagerState::kReader, pager->state());
  EXPECT_EQ(DatabaseLock::kShared, environment.main->lock);
  EXPECT_FALSE(environment.JournalPresent());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, SavepointOnlyCommitFinalizesWithoutDatabaseIo) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  ASSERT_TRUE(pager->CreateSavepoint().has_value());
  ASSERT_TRUE(environment.JournalPresent());

  ASSERT_TRUE(pager->Commit().has_value());

  EXPECT_FALSE(environment.JournalPresent());
  EXPECT_EQ(0U, environment.main->write_count);
  EXPECT_EQ(0U, environment.main->sync_count);
  EXPECT_EQ(0U, environment.main->truncate_count);
  EXPECT_EQ(PagerState::kReader, pager->state());
}

TEST(WritePager, GrowthCommitMismatchSealsTheGenerationUntilRollback) {
  WritableEnvironment environment;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    const auto page = pager->AllocatePage();
    ASSERT_TRUE(page.has_value());
  }

  const auto invalid = pager->Commit();

  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, invalid.error().code());
  EXPECT_EQ(0U, environment.main->write_count);
  const auto header = pager->WritePage(PageNumber{1});
  ASSERT_FALSE(header.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, header.error().code());
  const auto retried = pager->Commit();
  ASSERT_FALSE(retried.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, retried.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(kPageSize * 2U, environment.main->bytes.size());
}

TEST(WritePager, CommitRejectsPageSizeChangesOutsideTheActiveGeometry) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    header->mutable_bytes().value()[16] = std::byte{0x04};
    header->mutable_bytes().value()[17] = std::byte{0x00};
  }

  const auto committed = pager->Commit();

  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, committed.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(original, environment.main->bytes);
}

TEST(WritePager, SavepointRollbackRejectsAnIncompatibleRestoredPageSize) {
  WritableEnvironment environment;
  const std::vector<std::byte> original = environment.main->bytes;
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    header->mutable_bytes().value()[16] = std::byte{0x04};
    header->mutable_bytes().value()[17] = std::byte{0x00};
  }
  const auto savepoint = pager->CreateSavepoint();
  ASSERT_TRUE(savepoint.has_value());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    header->mutable_bytes().value()[68] = std::byte{0x7f};
  }

  const auto restored = pager->RollbackToSavepoint(*savepoint);

  ASSERT_FALSE(restored.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, restored.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
  EXPECT_EQ(original, environment.main->bytes);
}

TEST(WritePager, TruncateImageRejectsMissingOrMismatchedPageOneAndZeroSize) {
  WritableEnvironment environment{MakeDatabaseImage(3)};
  std::unique_ptr<Pager> pager = OpenWritable(environment);
  ASSERT_NE(nullptr, pager);
  ASSERT_TRUE(pager->BeginRead().has_value());
  ASSERT_TRUE(pager->BeginWrite().has_value());

  const auto clean_header = pager->TruncateImage(2);
  ASSERT_FALSE(clean_header.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, clean_header.error().code());
  {
    auto header = pager->WritePage(PageNumber{1});
    ASSERT_TRUE(header.has_value());
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, 4>{header->mutable_bytes().value().data() + 28, 4}, 1);
  }
  const auto mismatch = pager->TruncateImage(2);
  ASSERT_FALSE(mismatch.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, mismatch.error().code());
  const auto zero = pager->TruncateImage(0);
  ASSERT_FALSE(zero.has_value());
  EXPECT_EQ(ErrorCode::kMisuse, zero.error().code());
  ASSERT_TRUE(pager->Rollback().has_value());
}

TEST(WritePager, PosixVfsCommitsAndRecoversAHotJournal) {
  const TemporaryDirectory directory;
  ASSERT_TRUE(directory.valid());
  const std::filesystem::path database_path = directory.DatabasePath();
  std::filesystem::path journal_path = database_path;
  journal_path += "-journal";
  const std::string vfs_path = directory.Utf8DatabasePath();
  const std::vector<std::byte> original = MakeDatabaseImage();
  ASSERT_TRUE(WriteBytes(database_path, original));

  NativeVfs vfs;
  {
    auto opened = Pager::OpenWritable(vfs, vfs_path,
                                      WritablePagerOptions{
                                          .pager =
                                              PagerOptions{
                                                  .empty_database_page_size = ByteCount{kPageSize},
                                                  .cache_capacity_pages = 4,
                                              },
                                          .journal =
                                              RollbackJournalOptions{
                                                  .legacy_page_size = ByteCount{kPageSize},
                                              },
                                      });
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<Pager> pager = std::move(*opened);
    ASSERT_TRUE(pager->BeginRead().has_value());
    ASSERT_TRUE(pager->BeginWrite().has_value());
    {
      auto page = pager->WritePage(PageNumber{2});
      ASSERT_TRUE(page.has_value());
      page->mutable_bytes().value()[100] = std::byte{0x44};
    }
    ASSERT_TRUE(pager->Commit().has_value());
    ASSERT_TRUE(pager->EndRead().has_value());
  }
  EXPECT_FALSE(std::filesystem::exists(journal_path));
  {
    auto opened = Pager::Open(vfs, vfs_path,
                              PagerOptions{
                                  .empty_database_page_size = ByteCount{kPageSize},
                                  .cache_capacity_pages = 4,
                              });
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<Pager> pager = std::move(*opened);
    ASSERT_TRUE(pager->BeginRead().has_value());
    auto page = pager->ReadPage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(std::byte{0x44}, page->frame().bytes()[100]);
  }

  ASSERT_TRUE(WriteBytes(database_path, original));
  {
    auto opened = Pager::OpenWritable(vfs, vfs_path,
                                      WritablePagerOptions{
                                          .pager =
                                              PagerOptions{
                                                  .empty_database_page_size = ByteCount{kPageSize},
                                                  .cache_capacity_pages = 1,
                                              },
                                          .journal =
                                              RollbackJournalOptions{
                                                  .legacy_page_size = ByteCount{kPageSize},
                                              },
                                      });
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<Pager> crashed = std::move(*opened);
    ASSERT_TRUE(crashed->BeginRead().has_value());
    ASSERT_TRUE(crashed->BeginWrite().has_value());
    {
      auto page = crashed->WritePage(PageNumber{2});
      ASSERT_TRUE(page.has_value());
      page->mutable_bytes().value()[100] = std::byte{0x7f};
    }
    {
      const auto page = crashed->WritePage(PageNumber{1});
      ASSERT_TRUE(page.has_value());
    }
    {
      const auto trigger = crashed->ReadPage(PageNumber{1});
      ASSERT_TRUE(trigger.has_value());
    }
    ASSERT_TRUE(std::filesystem::exists(journal_path));
  }
  {
    auto opened = Pager::OpenWritable(vfs, vfs_path,
                                      WritablePagerOptions{
                                          .pager =
                                              PagerOptions{
                                                  .empty_database_page_size = ByteCount{kPageSize},
                                                  .cache_capacity_pages = 4,
                                              },
                                          .journal =
                                              RollbackJournalOptions{
                                                  .legacy_page_size = ByteCount{kPageSize},
                                              },
                                      });
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<Pager> recovered = std::move(*opened);
    ASSERT_TRUE(recovered->BeginRead().has_value());
    auto page = recovered->ReadPage(PageNumber{2});
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(std::byte{2}, page->frame().bytes()[100]);
  }
  EXPECT_FALSE(std::filesystem::exists(journal_path));
}

TEST(WritePager, PosixVfsHonorsSuperJournalExistenceDuringColdRecovery) {
  for (const std::optional<std::size_t> master_size :
       std::array<std::optional<std::size_t>, 3>{std::nullopt, 0U, 1U}) {
    SCOPED_TRACE(master_size.has_value() ? std::to_string(*master_size) : "missing");
    const TemporaryDirectory directory;
    ASSERT_TRUE(directory.valid());
    const std::filesystem::path native_database_path = directory.DatabasePath();
    std::filesystem::path native_journal_path = native_database_path;
    native_journal_path += "-journal";
    std::filesystem::path native_master_path = native_database_path;
    native_master_path += "-mj000000900";
    const std::string database_path = directory.Utf8DatabasePath();
    const std::string journal_path = database_path + "-journal";
    const std::string master_path = database_path + "-mj000000900";
    const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage());
    ASSERT_TRUE(WriteBytes(native_database_path, original.view()));
    NativeVfs vfs;
    const WritablePagerOptions options{
        .pager =
            PagerOptions{
                .empty_database_page_size = ByteCount{kPageSize},
                .cache_capacity_pages = 1,
            },
        .journal =
            RollbackJournalOptions{
                .legacy_page_size = ByteCount{kPageSize},
            },
    };
    {
      auto crashed = Pager::OpenWritable(vfs, database_path, options);
      ASSERT_TRUE(crashed.has_value());
      ASSERT_TRUE((*crashed)->BeginRead().has_value());
      ASSERT_TRUE((*crashed)->BeginWrite().has_value());
      {
        auto page = (*crashed)->WritePage(PageNumber{2});
        ASSERT_TRUE(page.has_value());
        page->mutable_bytes().value()[100] = std::byte{0x7f};
      }
      {
        const auto header = (*crashed)->WritePage(PageNumber{1});
        ASSERT_TRUE(header.has_value());
      }
      {
        const auto trigger = (*crashed)->ReadPage(PageNumber{1});
        ASSERT_TRUE(trigger.has_value());
      }
    }
    ByteBuffer before_recovery{original.size()};
    {
      auto database = vfs.Open(database_path, FileOpenOptions{});
      ASSERT_TRUE(database.has_value());
      const auto read = database->file->ReadAt(before_recovery.mutable_view(), FileOffset{0});
      ASSERT_TRUE(read.has_value());
      ASSERT_TRUE(read->complete());
      ASSERT_EQ(std::byte{0x7f}, before_recovery.view()[kPageSize + 100U]);
    }
    {
      auto journal = vfs.Open(journal_path, FileOpenOptions{
                                                .kind = FileKind::kMainJournal,
                                                .access = FileAccessMode::kReadWrite,
                                            });
      ASSERT_TRUE(journal.has_value());
      const auto size = journal->file->Size();
      ASSERT_TRUE(size.has_value());
      const ByteView name = AsBytes(master_path);
      ByteBuffer trailer{ByteCount{4U + name.size() + 16U}};
      Store32(trailer.mutable_view(), 0, static_cast<std::uint32_t>(0x40000000U / kPageSize + 1U));
      ASSERT_TRUE(CopyBytes(trailer.mutable_view().subspan(4), name).has_value());
      const std::size_t tail = 4U + name.size();
      Store32(trailer.mutable_view(), tail, static_cast<std::uint32_t>(name.size()));
      std::uint32_t checksum = 0;
      for (const std::byte value : name) {
        const auto signed_value = std::bit_cast<std::int8_t>(std::to_integer<std::uint8_t>(value));
        checksum += static_cast<std::uint32_t>(static_cast<std::int32_t>(signed_value));
      }
      Store32(trailer.mutable_view(), tail + 4U, checksum);
      ASSERT_TRUE(CopyBytes(trailer.mutable_view().subspan(tail + 8U),
                            AsBytes("\xd9\xd5\x05\xf9\x20\xa1\x63\xd7"))
                      .has_value());
      ASSERT_TRUE(journal->file->WriteAt(trailer.view(), FileOffset{size->value()}).has_value());
      ASSERT_TRUE(journal->file->Sync(SyncOptions{}).has_value());
    }
    if (master_size.has_value()) {
      auto master = vfs.Open(master_path, FileOpenOptions{
                                              .kind = FileKind::kSuperJournal,
                                              .access = FileAccessMode::kReadWrite,
                                              .create = true,
                                              .exclusive_create = true,
                                          });
      ASSERT_TRUE(master.has_value());
      if (*master_size != 0U) {
        const std::array<std::byte, 1> content{std::byte{1}};
        ASSERT_TRUE(master->file->WriteAt(content, FileOffset{0}).has_value());
      }
      ASSERT_TRUE(master->file->Sync(SyncOptions{}).has_value());
    }
    const bool rollback = master_size.has_value() && *master_size != 0U;
    {
      auto recovered = Pager::OpenWritable(vfs, database_path, options);
      ASSERT_TRUE(recovered.has_value());
      ASSERT_TRUE((*recovered)->BeginRead().has_value());
      {
        const auto page = (*recovered)->ReadPage(PageNumber{2});
        ASSERT_TRUE(page.has_value());
        EXPECT_EQ(rollback ? std::byte{2} : std::byte{0x7f}, page->frame().bytes()[100]);
      }
      ASSERT_TRUE((*recovered)->EndRead().has_value());
    }
    {
      auto database = vfs.Open(database_path, FileOpenOptions{});
      ASSERT_TRUE(database.has_value());
      ByteBuffer recovered_image{original.size()};
      const auto read = database->file->ReadAt(recovered_image.mutable_view(), FileOffset{0});
      const auto size = database->file->Size();
      ASSERT_TRUE(read.has_value());
      ASSERT_TRUE(read->complete());
      ASSERT_TRUE(size.has_value());
      EXPECT_EQ(original.size().value(), size->value());
      EXPECT_TRUE(std::ranges::equal(rollback ? original.view() : before_recovery.view(),
                                     recovered_image.view()));
    }
    EXPECT_FALSE(std::filesystem::exists(native_journal_path));
    EXPECT_EQ(master_size.has_value(), std::filesystem::exists(native_master_path));
  }
}

TEST(WritePagerCrashGolden, MatchesOnlyTheCompleteAuthenticatedCommittedLogicalImage) {
  const ByteBuffer committed = ByteBuffer::CopyOf(MakeDatabaseImage());
  ByteBuffer oversized{ByteCount{committed.size().value() + kPageSize}};
  std::ranges::fill(oversized.mutable_view(), std::byte{0xa5});
  ASSERT_TRUE(CopyBytes(oversized.mutable_view(), committed.view()).has_value());

  EXPECT_TRUE(test::MatchesCommittedLogicalImage(committed.view(), committed.view()));
  EXPECT_TRUE(test::MatchesCommittedLogicalImage(oversized.view(), committed.view()));
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(oversized.view(), oversized.view()));
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(
      committed.view().first(committed.size().value() - 1U), committed.view()));
  oversized.mutable_view()[100] ^= std::byte{1};
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(oversized.view(), committed.view()));
}

TEST(WritePagerCrashGolden, RejectsUnauthenticatedOrInconsistentCommittedSize) {
  const ByteBuffer committed = ByteBuffer::CopyOf(MakeDatabaseImage());
  ByteBuffer invalid = committed.Clone();
  Store32(invalid.mutable_view(), 92, 8U);
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(invalid.view(), invalid.view()));
  Store32(invalid.mutable_view(), 92, 7U);
  Store32(invalid.mutable_view(), 28, 3U);
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(invalid.view(), invalid.view()));
  Store32(invalid.mutable_view(), 28, 0U);
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(invalid.view(), invalid.view()));
  Store32(invalid.mutable_view(), 28, 2U);
  invalid.mutable_view()[0] = std::byte{0};
  EXPECT_FALSE(test::MatchesCommittedLogicalImage(invalid.view(), invalid.view()));
  EXPECT_FALSE(test::MatchesCommittedLogicalImage({}, {}));
}

TEST(WritePager, EveryOnePageCommitCrashCutRecoversTheOldOrCommittedImage) {
  WritableEnvironment baseline;
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(CommitOnePageChange(baseline));
  const std::vector<std::byte> committed = baseline.main->bytes;
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);

  const std::vector<std::byte> original = MakeDatabaseImage();
  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment;
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(CommitOnePageChange(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_TRUE(environment.main->bytes == original || environment.main->bytes == committed);
    if (environment.JournalPresent()) {
      const std::vector<std::byte>& journal = environment.JournalFile()->bytes;
      ASSERT_FALSE(journal.empty());
      EXPECT_EQ(std::byte{0}, journal.front());
    }
  }
}

TEST(WritePager, EverySpilledCommitCrashCutRecoversTheOldOrCommittedImage) {
  WritableEnvironment baseline;
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(CommitSpilledChange(baseline));
  const std::vector<std::byte> committed = baseline.main->bytes;
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);

  const std::vector<std::byte> original = MakeDatabaseImage();
  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment;
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(CommitSpilledChange(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_TRUE(environment.main->bytes == original || environment.main->bytes == committed);
  }
}

TEST(WritePager, EveryMultiCohortCommitCrashCutRecoversTheOldOrCommittedImage) {
  WritableEnvironment baseline{MakeDatabaseImage(5)};
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(CommitMultipleJournalCohorts(baseline));
  const std::vector<std::byte> committed = baseline.main->bytes;
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);

  const std::vector<std::byte> original = MakeDatabaseImage(5);
  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment{MakeDatabaseImage(5)};
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(CommitMultipleJournalCohorts(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_TRUE(environment.main->bytes == original || environment.main->bytes == committed);
  }
}

TEST(WritePager, EveryGrowthCommitCrashCutRecoversTheOldOrCommittedImage) {
  for (const bool skip_tail_write : {false, true}) {
    SCOPED_TRACE(skip_tail_write);
    WritableEnvironment baseline;
    baseline.main->writes_are_durable = true;
    ASSERT_TRUE(CommitGrowth(baseline, skip_tail_write));
    const ByteBuffer committed = ByteBuffer::CopyOf(baseline.main->bytes);
    const std::size_t mutation_count = baseline.state->mutation_count;
    ASSERT_GT(mutation_count, 0U);
    const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage());
    for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
      SCOPED_TRACE(cut);
      WritableEnvironment environment;
      environment.main->writes_are_durable = true;
      environment.state->fail_after_mutation = cut;

      static_cast<void>(CommitGrowth(environment, skip_tail_write));

      ASSERT_TRUE(environment.state->mutation_cut_triggered);
      environment.Crash();
      environment.state->mutation_count = 0;
      ASSERT_TRUE(RecoverWritableImage(environment));
      const ByteView recovered{environment.main->bytes};
      EXPECT_TRUE(std::ranges::equal(recovered, original.view()) ||
                  std::ranges::equal(recovered, committed.view()));
    }
  }
}

TEST(WritePager, EverySavepointGrowthCommitCrashCutRecoversTheOldOrCommittedLogicalImage) {
  WritableEnvironment baseline;
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(CommitAfterSavepointGrowth(baseline));
  const ByteBuffer committed = ByteBuffer::CopyOf(baseline.main->bytes);
  ASSERT_EQ(2U * kPageSize, committed.size().value());
  const std::size_t mutations = baseline.state->mutation_count;
  ASSERT_GT(mutations, 0U);
  const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage());
  for (std::size_t cut = 1; cut <= mutations; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment;
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(CommitAfterSavepointGrowth(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    const ByteView recovered{environment.main->bytes};
    const bool old_image = std::ranges::equal(recovered, original.view());
    const bool committed_image = test::MatchesCommittedLogicalImage(recovered, committed.view());
    EXPECT_TRUE(old_image || committed_image);
  }
}

TEST(WritePager, EveryShrinkCommitCrashCutRecoversTheOldOrLogicalCommittedImage) {
  WritableEnvironment baseline{MakeDatabaseImage(3)};
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(CommitShrink(baseline));
  const std::vector<std::byte> committed = baseline.main->bytes;
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);

  const std::vector<std::byte> original = MakeDatabaseImage(3);
  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment{original};
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(CommitShrink(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    const bool old_image = environment.main->bytes == original;
    const bool committed_image =
        test::MatchesCommittedLogicalImage(ByteView{environment.main->bytes}, ByteView{committed});
    EXPECT_TRUE(old_image || committed_image);
  }
}

TEST(WritePager, EverySpilledRollbackCrashCutRecoversTheOriginalImage) {
  WritableEnvironment baseline;
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(RollbackSpilledChange(baseline));
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);

  const std::vector<std::byte> original = MakeDatabaseImage();
  ASSERT_EQ(original, baseline.main->bytes);
  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment;
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(RollbackSpilledChange(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_EQ(original, environment.main->bytes);
  }
}

TEST(WritePager, EveryMixedCohortRollbackCrashCutRecoversTheOriginalImage) {
  WritableEnvironment baseline{MakeDatabaseImage(5)};
  baseline.main->writes_are_durable = true;
  ASSERT_TRUE(RollbackMixedJournalCohorts(baseline));
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);
  const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage(5));

  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment{MakeDatabaseImage(5)};
    environment.main->writes_are_durable = true;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(RollbackMixedJournalCohorts(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
  }
}

TEST(WritePager, EveryMixedSavepointRollbackCrashCutRecoversTheOriginalImage) {
  for (const bool safe_append : {false, true}) {
    SCOPED_TRACE(safe_append);
    WritableEnvironment baseline{MakeDatabaseImage(3)};
    baseline.main->writes_are_durable = true;
    if (safe_append) {
      baseline.main->properties.device_characteristics =
          DeviceCharacteristics{}.With(DeviceCapability::kSafeAppend);
    }
    ASSERT_TRUE(RollbackMixedSavepointCohorts(baseline));
    const std::size_t mutation_count = baseline.state->mutation_count;
    ASSERT_GT(mutation_count, 0U);
    const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage(3));
    for (std::size_t cut = 1U; cut <= mutation_count; ++cut) {
      SCOPED_TRACE(cut);
      WritableEnvironment environment{MakeDatabaseImage(3)};
      environment.main->writes_are_durable = true;
      if (safe_append) {
        environment.main->properties.device_characteristics =
            DeviceCharacteristics{}.With(DeviceCapability::kSafeAppend);
      }
      environment.state->fail_after_mutation = cut;

      static_cast<void>(RollbackMixedSavepointCohorts(environment));

      ASSERT_TRUE(environment.state->mutation_cut_triggered);
      environment.Crash();
      environment.state->mutation_count = 0;
      ASSERT_TRUE(RecoverWritableImage(environment));
      EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
    }
  }
}

TEST(WritePager, EveryMixedCohortHotRecoverySecondCrashCutRecoversTheOriginalImage) {
  WritableEnvironment baseline{MakeDatabaseImage(5)};
  baseline.main->writes_are_durable = true;
  {
    const std::unique_ptr<Pager> crashed = PrepareMixedJournalCohorts(baseline);
    ASSERT_NE(nullptr, crashed);
    ASSERT_EQ(PagerState::kWriterDatabaseModified, crashed->state());
  }
  baseline.Crash();
  baseline.state->mutation_count = 0;
  ASSERT_TRUE(RecoverWritableImage(baseline));
  const std::size_t mutation_count = baseline.state->mutation_count;
  ASSERT_GT(mutation_count, 0U);
  const ByteBuffer original = ByteBuffer::CopyOf(MakeDatabaseImage(5));

  for (std::size_t cut = 1; cut <= mutation_count; ++cut) {
    SCOPED_TRACE(cut);
    WritableEnvironment environment{MakeDatabaseImage(5)};
    environment.main->writes_are_durable = true;
    {
      const std::unique_ptr<Pager> crashed = PrepareMixedJournalCohorts(environment);
      ASSERT_NE(nullptr, crashed);
    }
    environment.Crash();
    environment.state->mutation_count = 0;
    environment.state->fail_after_mutation = cut;

    static_cast<void>(RecoverWritableImage(environment));

    ASSERT_TRUE(environment.state->mutation_cut_triggered);
    environment.Crash();
    environment.state->mutation_count = 0;
    ASSERT_TRUE(RecoverWritableImage(environment));
    EXPECT_TRUE(std::ranges::equal(original.view(), ByteView{environment.main->bytes}));
  }
}

}  // namespace
}  // namespace modern_sqlite
