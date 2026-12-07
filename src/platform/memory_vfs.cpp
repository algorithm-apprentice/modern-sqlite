#include "modern_sqlite/platform/memory_vfs.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"

namespace modern_sqlite {
namespace {

constexpr std::size_t kMemoryBlockSize = 4096U;
constexpr std::size_t kMaximumMemoryPathLength = 4096U;

[[nodiscard]] std::uint64_t BlocksForByteSize(std::uint64_t byte_size) noexcept {
  return (byte_size / kMemoryBlockSize) + ((byte_size % kMemoryBlockSize) != 0U ? 1U : 0U);
}

struct MemoryBlob final {
  std::mutex mutex;
  std::vector<ByteBuffer> blocks;
  std::uint64_t size = 0U;
  DatabaseLock lock = DatabaseLock::None;
  std::size_t open_handles = 0U;
};

struct MemoryFileMode final {
  bool writable = false;
  bool delete_on_close = false;
  bool is_main_database = false;
};

}  // namespace

struct MemoryVfs::State final {
  std::mutex mutex;
  std::unordered_map<std::string, std::shared_ptr<MemoryBlob>> files;
  std::atomic<std::uint64_t> max_main_db_bytes{(std::numeric_limits<std::uint64_t>::max)()};
};

class MemoryVfs::MemoryFile final : public File {
 public:
  MemoryFile(std::shared_ptr<MemoryVfs::State> vfs_state, std::shared_ptr<MemoryBlob> blob,
             std::optional<std::string> named_path, MemoryFileMode mode) noexcept
      : vfs_state_(std::move(vfs_state)),
        blob_(std::move(blob)),
        named_path_(std::move(named_path)),
        mode_(mode) {}

  ~MemoryFile() override {
    try {
      if (blob_ != nullptr) {
        const std::scoped_lock lock(blob_->mutex);
        if (blob_->open_handles > 0U) {
          --blob_->open_handles;
        }
        if (blob_->open_handles == 0U) {
          blob_->lock = DatabaseLock::None;
        }
      }
      if (mode_.delete_on_close && named_path_.has_value() && vfs_state_ != nullptr) {
        const std::scoped_lock lock(vfs_state_->mutex);
        const auto it = vfs_state_->files.find(*named_path_);
        if (it != vfs_state_->files.end() && it->second == blob_) {
          vfs_state_->files.erase(it);
        }
      }
    } catch (...) {
      // Destructor must not throw.
      return;
    }
  }

 protected:
  [[nodiscard]] Result<ByteCount> DoReadAt(MutableByteView destination,
                                           FileOffset offset) override {
    const std::scoped_lock lock(blob_->mutex);
    if (offset.value() >= blob_->size) {
      return ByteCount{0U};
    }
    const std::uint64_t available = blob_->size - offset.value();
    const auto to_read =
        static_cast<std::size_t>(std::min<std::uint64_t>(available, destination.size()));
    std::size_t copied = 0U;
    std::uint64_t cursor = offset.value();
    while (copied < to_read) {
      const auto block_index = static_cast<std::size_t>(cursor / kMemoryBlockSize);
      const auto block_offset = static_cast<std::size_t>(cursor % kMemoryBlockSize);
      const std::size_t chunk = std::min(to_read - copied, kMemoryBlockSize - block_offset);
      const ByteView src = blob_->blocks[block_index].view().subspan(block_offset, chunk);
      std::memcpy(destination.data() + copied, src.data(), chunk);
      copied += chunk;
      cursor += chunk;
    }
    return ByteCount{copied};
  }

  [[nodiscard]] Status DoWriteAt(ByteView source, FileOffset offset) override try {
    if (!mode_.writable) {
      return std::unexpected(
          Error::Create(ErrorCode::ReadOnly, "cannot write to a read-only in-memory file"));
    }
    if (source.empty()) {
      return {};
    }
    if (offset.value() >
        (std::numeric_limits<std::uint64_t>::max)() - static_cast<std::uint64_t>(source.size())) {
      return std::unexpected(
          Error::Create(ErrorCode::TooLarge, "in-memory file write range overflows 64 bits"));
    }
    const std::scoped_lock lock(blob_->mutex);
    const std::uint64_t end = offset.value() + static_cast<std::uint64_t>(source.size());
    if (mode_.is_main_database && vfs_state_ != nullptr) {
      const std::uint64_t limit = vfs_state_->max_main_db_bytes.load(std::memory_order_acquire);
      if (end > limit) {
        return std::unexpected(Error::Create(ErrorCode::Full, "database or disk is full"));
      }
    }
    const std::uint64_t needed_blocks_u64 = BlocksForByteSize(end);
    if (needed_blocks_u64 > (std::numeric_limits<std::size_t>::max)()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "in-memory file exceeds capacity"));
    }
    const auto needed_blocks = static_cast<std::size_t>(needed_blocks_u64);
    while (blob_->blocks.size() < needed_blocks) {
      // ByteBuffer(ByteCount) already zero-initializes all bytes.
      blob_->blocks.emplace_back(ByteCount{kMemoryBlockSize});
    }
    std::size_t written = 0U;
    std::uint64_t cursor = offset.value();
    while (written < source.size()) {
      const auto block_index = static_cast<std::size_t>(cursor / kMemoryBlockSize);
      const auto block_offset = static_cast<std::size_t>(cursor % kMemoryBlockSize);
      const std::size_t chunk = std::min(source.size() - written, kMemoryBlockSize - block_offset);
      const MutableByteView dst =
          blob_->blocks[block_index].mutable_view().subspan(block_offset, chunk);
      std::memcpy(dst.data(), source.data() + written, chunk);
      written += chunk;
      cursor += chunk;
    }
    if (end > blob_->size) {
      blob_->size = end;
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status DoTruncate(FileSize size) override {
    if (!mode_.writable) {
      return std::unexpected(
          Error::Create(ErrorCode::ReadOnly, "cannot truncate a read-only in-memory file"));
    }
    const std::scoped_lock lock(blob_->mutex);
    if (size.value() >= blob_->size) {
      return {};
    }
    blob_->size = size.value();
    const auto kept_blocks = static_cast<std::size_t>(BlocksForByteSize(blob_->size));
    if (kept_blocks < blob_->blocks.size()) {
      blob_->blocks.resize(kept_blocks);
    }
    const auto tail_offset = static_cast<std::size_t>(blob_->size % kMemoryBlockSize);
    if (tail_offset != 0U && !blob_->blocks.empty()) {
      const MutableByteView tail = blob_->blocks.back().mutable_view().subspan(tail_offset);
      std::ranges::fill(tail, std::byte{0});
    }
    return {};
  }

  [[nodiscard]] Status DoSync(SyncOptions) override { return {}; }

  [[nodiscard]] Result<FileSize> DoSize() override {
    const std::scoped_lock lock(blob_->mutex);
    return FileSize{blob_->size};
  }

  [[nodiscard]] Status DoLock(DatabaseLock target) override {
    if (!mode_.writable &&
        static_cast<std::uint8_t>(target) > static_cast<std::uint8_t>(DatabaseLock::Shared)) {
      return std::unexpected(
          Error::Create(ErrorCode::ReadOnly, "cannot acquire write lock on read-only file"));
    }
    const std::scoped_lock lock(blob_->mutex);
    if (static_cast<std::uint8_t>(target) > static_cast<std::uint8_t>(blob_->lock)) {
      blob_->lock = target;
    }
    current_lock_.store(blob_->lock, std::memory_order_release);
    return {};
  }

  [[nodiscard]] Status DoUnlock(DatabaseLock target) override {
    const std::scoped_lock lock(blob_->mutex);
    if (static_cast<std::uint8_t>(target) < static_cast<std::uint8_t>(blob_->lock)) {
      blob_->lock = target;
    }
    current_lock_.store(blob_->lock, std::memory_order_release);
    return {};
  }

  [[nodiscard]] Result<bool> DoHasReservedLock() override {
    const std::scoped_lock lock(blob_->mutex);
    return static_cast<std::uint8_t>(blob_->lock) >=
           static_cast<std::uint8_t>(DatabaseLock::Reserved);
  }

  [[nodiscard]] std::optional<DatabaseLock> DoCurrentLock() const noexcept override {
    return current_lock_.load(std::memory_order_acquire);
  }

  [[nodiscard]] FileProperties DoProperties() const noexcept override {
    return FileProperties{
        .sector_size = ByteCount{kMemoryBlockSize},
        .device_characteristics = DeviceCharacteristics{}
                                      .With(DeviceCapability::PowersafeOverwrite)
                                      .With(DeviceCapability::SafeAppend),
    };
  }

  [[nodiscard]] Result<std::optional<MutableByteView>> DoMapSharedMemory(
      SharedMemoryRegionIndex, ByteCount, SharedMemoryMapMode) override {
    return std::unexpected(
        Error::Create(ErrorCode::Protocol, "in-memory databases do not support WAL shared memory"));
  }

  [[nodiscard]] Status DoLockSharedMemory(SharedMemoryLockRange, SharedMemoryLockOperation,
                                          SharedMemoryLockMode) override {
    return std::unexpected(
        Error::Create(ErrorCode::Protocol, "in-memory databases do not support WAL shared memory"));
  }

  void DoSharedMemoryBarrier() noexcept override {}

  [[nodiscard]] Status DoUnmapSharedMemory(SharedMemoryUnmapMode) override { return {}; }

 private:
  std::shared_ptr<MemoryVfs::State> vfs_state_;
  std::shared_ptr<MemoryBlob> blob_;
  std::optional<std::string> named_path_;
  MemoryFileMode mode_{};
  std::atomic<DatabaseLock> current_lock_{DatabaseLock::None};
};

MemoryVfs::MemoryVfs() : state_(std::make_shared<State>()) {}
MemoryVfs::~MemoryVfs() = default;

void MemoryVfs::SetMainDatabaseMaxBytes(std::optional<std::uint64_t> max_bytes) noexcept {
  if (state_ != nullptr) {
    state_->max_main_db_bytes.store(max_bytes.value_or((std::numeric_limits<std::uint64_t>::max)()),
                                    std::memory_order_release);
  }
}

Result<OpenedFile> MemoryVfs::DoOpen(std::optional<std::string_view> path,
                                     FileOpenOptions options) try {
  if (!path.has_value()) {
    auto blob = std::make_shared<MemoryBlob>();
    blob->open_handles = 1U;
    return OpenedFile{
        .file =
            std::make_unique<MemoryFile>(state_, std::move(blob), std::nullopt,
                                         MemoryFileMode{.writable = true, .delete_on_close = true}),
        .access = FileAccessMode::ReadWrite,
    };
  }

  const std::string key{*path};
  const MemoryFileMode mode{
      .writable = options.access == FileAccessMode::ReadWrite,
      .delete_on_close = options.delete_on_close,
      .is_main_database = options.kind == FileKind::MainDatabase,
  };

  std::unique_ptr<MemoryFile> file;
  {
    const std::scoped_lock lock(state_->mutex);
    const auto it = state_->files.find(key);
    if (it != state_->files.end()) {
      if (options.exclusive_create) {
        return std::unexpected(
            Error::Create(ErrorCode::CannotOpen, "in-memory file already exists: " + key));
      }
      const auto blob = it->second;
      file = std::make_unique<MemoryFile>(state_, blob, key, mode);
      const std::scoped_lock blob_lock(blob->mutex);
      ++blob->open_handles;
    } else {
      if (!options.create) {
        return std::unexpected(
            Error::Create(ErrorCode::CannotOpen, "in-memory file does not exist: " + key));
      }
      auto blob = std::make_shared<MemoryBlob>();
      file = std::make_unique<MemoryFile>(state_, blob, key, mode);
      state_->files.emplace(key, blob);
      const std::scoped_lock blob_lock(blob->mutex);
      blob->open_handles = 1U;
    }
  }

  return OpenedFile{
      .file = std::move(file),
      .access = options.access,
  };
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status MemoryVfs::DoDelete(std::string_view path, DirectorySync) try {
  const std::scoped_lock lock(state_->mutex);
  state_->files.erase(std::string{path});
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<bool> MemoryVfs::DoAccess(std::string_view path, FileAccessQuery) try {
  const std::scoped_lock lock(state_->mutex);
  return state_->files.contains(std::string{path});
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<std::string> MemoryVfs::DoFullPath(std::string_view path) try {
  return std::string{path};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<ByteCount> MemoryVfs::DoRandomBytes(MutableByteView output) {
  try {
    std::random_device rng;
    std::size_t index = 0U;
    while (index < output.size()) {
      const unsigned int word = rng();
      const std::size_t chunk = std::min(sizeof(word), output.size() - index);
      std::memcpy(output.data() + index, &word, chunk);
      index += chunk;
    }
    return ByteCount{output.size()};
  } catch (...) {
    const auto seed =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    std::mt19937_64 fallback(seed);
    std::size_t index = 0U;
    while (index < output.size()) {
      const std::uint64_t word = fallback();
      const std::size_t chunk = std::min(sizeof(word), output.size() - index);
      std::memcpy(output.data() + index, &word, chunk);
      index += chunk;
    }
    return ByteCount{output.size()};
  }
}

Result<std::chrono::microseconds> MemoryVfs::DoSleepFor(std::chrono::microseconds duration) {
  if (duration.count() > 0) {
    std::this_thread::sleep_for(duration);
  }
  return duration;
}

Result<WallClockTime> MemoryVfs::DoCurrentTime() {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
}

ByteCount MemoryVfs::DoMaximumPathLength() const noexcept {
  return ByteCount{kMaximumMemoryPathLength};
}

}  // namespace modern_sqlite
