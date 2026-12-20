#ifndef MODERN_SQLITE_TESTS_UNIT_SESSION_READ_SESSION_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_SESSION_READ_SESSION_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <compare>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/session/read_session.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "src/session/session_internal.hpp"

namespace modern_sqlite::read_session_test_support {

static_assert(!std::is_copy_constructible_v<ReadSession>);
static_assert(!std::is_copy_assignable_v<ReadSession>);
static_assert(std::is_nothrow_move_constructible_v<ReadSession>);
static_assert(std::is_nothrow_move_assignable_v<ReadSession>);
static_assert(!std::is_copy_constructible_v<ReadStatement>);
static_assert(!std::is_copy_assignable_v<ReadStatement>);
static_assert(std::is_nothrow_move_constructible_v<ReadStatement>);
static_assert(std::is_nothrow_move_assignable_v<ReadStatement>);

inline constexpr std::string_view kIntegratedAggregateSql =
    "SELECT nullable IS NULL AS missing_value,"
    "count() AS row_count,"
    "min(label) AS first_label,"
    "group_concat(label ORDER BY id DESC) FILTER (WHERE value>=?1) AS labels,"
    "count(DISTINCT value<0) AS signs "
    "FROM model_rows "
    "GROUP BY nullable IS NULL "
    "HAVING count()>?2 "
    "ORDER BY 1";

inline constexpr std::string_view kSpillingAggregateCompoundSql =
    "SELECT count(),group_concat(label ORDER BY id DESC) "
    "FROM model_rows GROUP BY nullable IS NULL "
    "UNION SELECT 99,'unused' LIMIT 1";

template <typename T>
[[nodiscard]] T TakeValue(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void RequireStatus(Status status);
[[nodiscard]] std::filesystem::path FixturePath();
[[nodiscard]] std::filesystem::path ReadCompatibilityFixturePath();
[[nodiscard]] std::filesystem::path MembershipFixturePath();
[[nodiscard]] std::filesystem::path IndexFixturePath();
[[nodiscard]] std::filesystem::path JoinedIndexFixturePath();
[[nodiscard]] std::filesystem::path SessionFixturePath(std::string_view name);
[[nodiscard]] std::filesystem::path UniquePath(std::string_view label);
class TemporaryFile final {
 public:
  struct Contents {
    std::string_view bytes;
  };

  TemporaryFile(std::string_view label, Contents contents)
      : path_(UniquePath(label)), journal_path_(path_), wal_path_(path_) {
    journal_path_ += "-journal";
    wal_path_ += "-wal";
    std::ofstream stream(path_, std::ios::binary | std::ios::trunc);
    if (!stream) {
      throw std::runtime_error{"unable to create session test file"};
    }
    stream.write(contents.bytes.data(), static_cast<std::streamsize>(contents.bytes.size()));
    if (!stream) {
      throw std::runtime_error{"unable to write session test file"};
    }
  }

  TemporaryFile(std::string_view label, const std::filesystem::path& source)
      : path_(UniquePath(label)), journal_path_(path_), wal_path_(path_) {
    journal_path_ += "-journal";
    wal_path_ += "-wal";
    RewriteFrom(source);
  }

  TemporaryFile(const TemporaryFile&) = delete;
  TemporaryFile& operator=(const TemporaryFile&) = delete;

  ~TemporaryFile() noexcept {
    std::error_code error;
    std::filesystem::remove(path_, error);
    std::filesystem::remove(journal_path_, error);
    std::filesystem::remove(wal_path_, error);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  void RewriteFrom(const std::filesystem::path& source) {
    std::ifstream input(source, std::ios::binary);
    if (!input) {
      throw std::runtime_error{"unable to open session fixture"};
    }
    const std::vector<char> bytes{std::istreambuf_iterator<char>{input},
                                  std::istreambuf_iterator<char>{}};
    std::ofstream output(path_, std::ios::binary | std::ios::trunc);
    if (!output) {
      throw std::runtime_error{"unable to rewrite session test database"};
    }
    if (!bytes.empty()) {
      output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    if (!output) {
      throw std::runtime_error{"unable to write session fixture bytes"};
    }
  }

 private:
  std::filesystem::path path_;
  std::filesystem::path journal_path_;
  std::filesystem::path wal_path_;
};

struct UnlockFailureState {
  int failures_remaining = 0;
  std::size_t attempts = 0;
  std::size_t delegated_calls = 0;
  bool fail_reads = false;
  std::optional<std::size_t> successful_reads_before_failure{};
};

class UnlockFailingFile final : public File {
 public:
  UnlockFailingFile(std::unique_ptr<File> delegate, std::shared_ptr<UnlockFailureState> state)
      : delegate_(std::move(delegate)), state_(std::move(state)) {}

 private:
  Result<ByteCount> DoReadAt(MutableByteView destination, FileOffset offset) override {
    ++state_->delegated_calls;
    if (state_->fail_reads) {
      return std::unexpected(Error::Create(ErrorCode::Io, "injected read failure"));
    }
    if (state_->successful_reads_before_failure.has_value()) {
      if (*state_->successful_reads_before_failure == 0U) {
        return std::unexpected(Error::Create(ErrorCode::Io, "injected retry read failure"));
      }
      --*state_->successful_reads_before_failure;
    }
    auto read = delegate_->ReadAt(destination, offset);
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    return read->bytes_read();
  }

  Status DoWriteAt(ByteView source, FileOffset offset) override {
    ++state_->delegated_calls;
    return delegate_->WriteAt(source, offset);
  }

  Status DoTruncate(FileSize size) override {
    ++state_->delegated_calls;
    return delegate_->Truncate(size);
  }

  Status DoSync(SyncOptions options) override {
    ++state_->delegated_calls;
    return delegate_->Sync(options);
  }

  Result<FileSize> DoSize() override {
    ++state_->delegated_calls;
    return delegate_->Size();
  }

  Status DoLock(DatabaseLock lock) override {
    ++state_->delegated_calls;
    return delegate_->Lock(lock);
  }

  Status DoUnlock(DatabaseLock lock) override {
    ++state_->delegated_calls;
    ++state_->attempts;
    if (state_->failures_remaining > 0) {
      --state_->failures_remaining;
      return std::unexpected(Error::Create(ErrorCode::Io, "injected unlock failure"));
    }
    return delegate_->Unlock(lock);
  }

  Result<bool> DoHasReservedLock() override {
    ++state_->delegated_calls;
    return delegate_->HasReservedLock();
  }

  [[nodiscard]] FileProperties DoProperties() const noexcept override {
    ++state_->delegated_calls;
    auto properties = delegate_->Properties();
    if (properties.has_value()) {
      return *properties;
    }
    return FileProperties{
        .sector_size = ByteCount{1},
        .device_characteristics = {},
    };
  }

  Result<std::optional<MutableByteView>> DoMapSharedMemory(SharedMemoryRegionIndex region,
                                                           ByteCount region_size,
                                                           SharedMemoryMapMode mode) override {
    ++state_->delegated_calls;
    return delegate_->MapSharedMemory(region, region_size, mode);
  }

  Status DoLockSharedMemory(SharedMemoryLockRange range, SharedMemoryLockOperation operation,
                            SharedMemoryLockMode mode) override {
    ++state_->delegated_calls;
    return delegate_->LockSharedMemory(range, operation, mode);
  }

  void DoSharedMemoryBarrier() noexcept override {
    ++state_->delegated_calls;
    delegate_->SharedMemoryBarrier();
  }

  Status DoUnmapSharedMemory(SharedMemoryUnmapMode mode) override {
    ++state_->delegated_calls;
    return delegate_->UnmapSharedMemory(mode);
  }

  std::unique_ptr<File> delegate_;
  std::shared_ptr<UnlockFailureState> state_;
};

class UnlockFailingVfs final : public Vfs {
 public:
  explicit UnlockFailingVfs(std::shared_ptr<UnlockFailureState> state) : state_(std::move(state)) {}

 private:
  Result<OpenedFile> DoOpen(std::optional<std::string_view> path,
                            FileOpenOptions options) override {
    ++state_->delegated_calls;
    auto opened = delegate_.Open(path, options);
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    const FileAccessMode access = opened->access;
    auto file = std::make_unique<UnlockFailingFile>(std::move(opened->file), state_);
    return OpenedFile{
        .file = std::move(file),
        .access = access,
    };
  }

  Status DoDelete(std::string_view path, DirectorySync directory_sync) override {
    ++state_->delegated_calls;
    return delegate_.Delete(path, directory_sync);
  }

  Result<bool> DoAccess(std::string_view path, FileAccessQuery query) override {
    ++state_->delegated_calls;
    return delegate_.Access(path, query);
  }

  Result<std::string> DoFullPath(std::string_view path) override {
    ++state_->delegated_calls;
    return delegate_.FullPath(path);
  }

  Result<ByteCount> DoRandomBytes(MutableByteView output) override {
    ++state_->delegated_calls;
    auto random = delegate_.RandomBytes(output);
    if (!random.has_value()) {
      return std::unexpected(std::move(random.error()));
    }
    return ByteCount{output.size()};
  }

  Result<std::chrono::microseconds> DoSleepFor(std::chrono::microseconds duration) override {
    ++state_->delegated_calls;
    return delegate_.SleepFor(duration);
  }

  Result<WallClockTime> DoCurrentTime() override {
    ++state_->delegated_calls;
    return delegate_.CurrentTime();
  }

  [[nodiscard]] ByteCount DoMaximumPathLength() const noexcept override {
    ++state_->delegated_calls;
    return delegate_.MaximumPathLength();
  }

  NativeVfs delegate_;
  std::shared_ptr<UnlockFailureState> state_;
};

struct TemporaryFileState {
  std::optional<std::size_t> writes_until_failure{};
  std::size_t open_count = 0;
  std::size_t live_count = 0;
  std::size_t peak_live_count = 0;
  std::optional<FileOffset> main_read_failure_offset{};
  std::size_t main_read_failures = 0;
};

class TemporaryTrackingFile final : public File {
 public:
  TemporaryTrackingFile(std::unique_ptr<File> delegate, std::shared_ptr<TemporaryFileState> state,
                        bool temporary)
      : delegate_(std::move(delegate)), state_(std::move(state)), temporary_(temporary) {
    if (temporary_) {
      ++state_->open_count;
      ++state_->live_count;
      if (state_->live_count > state_->peak_live_count) {
        state_->peak_live_count = state_->live_count;
      }
    }
  }

  ~TemporaryTrackingFile() override {
    if (temporary_) {
      --state_->live_count;
    }
  }

 private:
  Result<ByteCount> DoReadAt(MutableByteView destination, FileOffset offset) override {
    if (!temporary_ && state_->main_read_failure_offset == offset) {
      state_->main_read_failure_offset.reset();
      ++state_->main_read_failures;
      return std::unexpected(Error::Create(ErrorCode::Io, "injected source cursor read failure"));
    }
    auto read = delegate_->ReadAt(destination, offset);
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    return read->bytes_read();
  }

  Status DoWriteAt(ByteView source, FileOffset offset) override {
    if (temporary_ && state_->writes_until_failure.has_value()) {
      if (*state_->writes_until_failure == 0U) {
        state_->writes_until_failure.reset();
        return std::unexpected(Error::Create(ErrorCode::Io, "injected temporary write failure"));
      }
      --*state_->writes_until_failure;
    }
    return delegate_->WriteAt(source, offset);
  }

  Status DoTruncate(FileSize size) override { return delegate_->Truncate(size); }

  Status DoSync(SyncOptions options) override { return delegate_->Sync(options); }

  Result<FileSize> DoSize() override { return delegate_->Size(); }

  Status DoLock(DatabaseLock lock) override { return delegate_->Lock(lock); }

  Status DoUnlock(DatabaseLock lock) override { return delegate_->Unlock(lock); }

  Result<bool> DoHasReservedLock() override { return delegate_->HasReservedLock(); }

  [[nodiscard]] FileProperties DoProperties() const noexcept override {
    auto properties = delegate_->Properties();
    if (properties.has_value()) {
      return *properties;
    }
    return FileProperties{
        .sector_size = ByteCount{1},
        .device_characteristics = {},
    };
  }

  Result<std::optional<MutableByteView>> DoMapSharedMemory(SharedMemoryRegionIndex region,
                                                           ByteCount region_size,
                                                           SharedMemoryMapMode mode) override {
    return delegate_->MapSharedMemory(region, region_size, mode);
  }

  Status DoLockSharedMemory(SharedMemoryLockRange range, SharedMemoryLockOperation operation,
                            SharedMemoryLockMode mode) override {
    return delegate_->LockSharedMemory(range, operation, mode);
  }

  void DoSharedMemoryBarrier() noexcept override { delegate_->SharedMemoryBarrier(); }

  Status DoUnmapSharedMemory(SharedMemoryUnmapMode mode) override {
    return delegate_->UnmapSharedMemory(mode);
  }

  std::unique_ptr<File> delegate_;
  std::shared_ptr<TemporaryFileState> state_;
  bool temporary_;
};

class TemporaryTrackingVfs final : public Vfs {
 public:
  explicit TemporaryTrackingVfs(std::shared_ptr<TemporaryFileState> state)
      : state_(std::move(state)) {}

 private:
  Result<OpenedFile> DoOpen(std::optional<std::string_view> path,
                            FileOpenOptions options) override {
    auto opened = delegate_.Open(path, options);
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    const FileAccessMode access = opened->access;
    auto file =
        std::make_unique<TemporaryTrackingFile>(std::move(opened->file), state_, !path.has_value());
    return OpenedFile{
        .file = std::move(file),
        .access = access,
    };
  }

  Status DoDelete(std::string_view path, DirectorySync directory_sync) override {
    return delegate_.Delete(path, directory_sync);
  }

  Result<bool> DoAccess(std::string_view path, FileAccessQuery query) override {
    return delegate_.Access(path, query);
  }

  Result<std::string> DoFullPath(std::string_view path) override {
    return delegate_.FullPath(path);
  }

  Result<ByteCount> DoRandomBytes(MutableByteView output) override {
    auto random = delegate_.RandomBytes(output);
    if (!random.has_value()) {
      return std::unexpected(std::move(random.error()));
    }
    return ByteCount{output.size()};
  }

  Result<std::chrono::microseconds> DoSleepFor(std::chrono::microseconds duration) override {
    return delegate_.SleepFor(duration);
  }

  Result<WallClockTime> DoCurrentTime() override { return delegate_.CurrentTime(); }

  [[nodiscard]] ByteCount DoMaximumPathLength() const noexcept override {
    return delegate_.MaximumPathLength();
  }

  NativeVfs delegate_;
  std::shared_ptr<TemporaryFileState> state_;
};

[[nodiscard]] ReadStatement PrepareStatement(ReadSession& session, std::string_view sql);
[[nodiscard]] std::int64_t IntegerValue(const SqlValue& value);
[[nodiscard]] std::string_view TextValue(const SqlValue& value);
void ExpectIntegratedAggregateMetadata(const ReadStatement& statement);
void ExpectIntegratedAggregateFirstExecution(ReadStatement& statement);
void ExpectIntegratedAggregateReboundExecution(ReadStatement& statement);
void ExerciseIntegratedAggregate(ReadStatement& statement);
void ExercisePreservedRightMatchFailure(std::string_view sql, std::int64_t expected);

}  // namespace modern_sqlite::read_session_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_SESSION_READ_SESSION_TEST_SUPPORT_HPP
