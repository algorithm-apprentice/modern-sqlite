#include "modern_sqlite/pager/pager.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"

namespace modern_sqlite {
namespace {

constexpr std::size_t kDatabaseHeaderBytes = 100;
constexpr std::uint64_t kPendingByte = 0x40000000ULL;

constexpr std::array<std::byte, 16> kDatabaseMagic{
    std::byte{0x53}, std::byte{0x51}, std::byte{0x4c}, std::byte{0x69},
    std::byte{0x74}, std::byte{0x65}, std::byte{0x20}, std::byte{0x66},
    std::byte{0x6f}, std::byte{0x72}, std::byte{0x6d}, std::byte{0x61},
    std::byte{0x74}, std::byte{0x20}, std::byte{0x33}, std::byte{0x00},
};

[[nodiscard]] Error Misuse(std::string message) {
  return Error::Create(ErrorCode::Misuse, std::move(message));
}

[[nodiscard]] Error NotDatabase(std::string message) {
  return Error::Create(ErrorCode::NotDatabase, std::move(message));
}

[[nodiscard]] Error Corruption(std::string message) {
  return Error::Create(ErrorCode::Corruption, std::move(message));
}

[[nodiscard]] Error Internal(std::string message) {
  return Error::Create(ErrorCode::Internal, std::move(message));
}

[[nodiscard]] Error TooLarge(std::string message) {
  return Error::Create(ErrorCode::TooLarge, std::move(message));
}

[[nodiscard]] Error Protocol(std::string message) {
  return Error::Create(ErrorCode::Protocol, std::move(message));
}

[[nodiscard]] Error Busy(std::string message) {
  return Error::Create(ErrorCode::Busy, std::move(message));
}

[[nodiscard]] Error Interrupted(std::string message) {
  return Error::Create(ErrorCode::Interrupted, std::move(message));
}

[[nodiscard]] bool IsValidPageSize(ByteCount page_size) noexcept {
  return page_size.value() >= 512 && page_size.value() <= 65536 &&
         std::has_single_bit(page_size.value());
}

[[nodiscard]] std::uint8_t ByteAt(ByteView bytes, std::size_t offset) noexcept {
  return std::to_integer<std::uint8_t>(bytes[offset]);
}

[[nodiscard]] std::uint32_t Load32(ByteView bytes, std::size_t offset) noexcept {
  return LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes.data() + offset, sizeof(std::uint32_t)});
}

[[nodiscard]] Result<std::uint32_t> PhysicalPageCount(FileSize file_size, ByteCount page_size) {
  const auto divisor = static_cast<std::uint64_t>(page_size.value());
  const std::uint64_t quotient = file_size.value() / divisor;
  const std::uint64_t remainder = file_size.value() % divisor;
  const std::uint64_t pages = quotient + static_cast<std::uint64_t>(remainder != 0);
  if (pages > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(TooLarge("database page count exceeds the pager page-number range"));
  }
  return static_cast<std::uint32_t>(pages);
}

}  // namespace

Result<DatabaseHeader> ParseDatabaseHeader(ByteView bytes) {
  if (bytes.size() < kDatabaseHeaderBytes) {
    return std::unexpected(NotDatabase("database header is shorter than 100 bytes"));
  }
  if (!std::ranges::equal(kDatabaseMagic, bytes.first(kDatabaseMagic.size()))) {
    return std::unexpected(NotDatabase("database header magic is not SQLite format 3"));
  }

  const auto encoded_page_size = LoadBigEndian<std::uint16_t>(
      std::span<const std::byte, sizeof(std::uint16_t)>{bytes.data() + 16, sizeof(std::uint16_t)});
  const std::size_t page_size =
      encoded_page_size == 1 ? 65536 : static_cast<std::size_t>(encoded_page_size);
  if (!IsValidPageSize(ByteCount{page_size})) {
    return std::unexpected(NotDatabase("database header page size is invalid"));
  }

  const std::uint8_t read_version = ByteAt(bytes, 19);
  if (read_version > 2) {
    return std::unexpected(NotDatabase("database header read version is invalid"));
  }
  if (ByteAt(bytes, 21) != 64 || ByteAt(bytes, 22) != 32 || ByteAt(bytes, 23) != 32) {
    return std::unexpected(NotDatabase("database header payload fractions are invalid"));
  }

  const std::size_t reserved_bytes = ByteAt(bytes, 20);
  if (reserved_bytes > page_size || page_size - reserved_bytes < 480) {
    return std::unexpected(NotDatabase("database header usable page size is too small"));
  }

  DatabaseHeader header;
  header.page_size_ = ByteCount{page_size};
  header.reserved_bytes_ = ByteCount{reserved_bytes};
  header.usable_size_ = ByteCount{page_size - reserved_bytes};
  header.write_version_ = ByteAt(bytes, 18);
  header.read_version_ = read_version;
  header.file_change_counter_ = Load32(bytes, 24);
  header.header_page_count_ = Load32(bytes, 28);
  header.first_freelist_trunk_ = PageNumber{Load32(bytes, 32)};
  header.freelist_page_count_ = Load32(bytes, 36);
  header.schema_cookie_ = Load32(bytes, 40);
  header.schema_format_ = Load32(bytes, 44);
  header.suggested_cache_size_ = std::bit_cast<std::int32_t>(Load32(bytes, 48));
  header.largest_root_page_ = PageNumber{Load32(bytes, 52)};
  header.text_encoding_ = Load32(bytes, 56);
  header.user_version_ = Load32(bytes, 60);
  header.incremental_vacuum_ = Load32(bytes, 64);
  header.application_id_ = Load32(bytes, 68);
  header.version_valid_for_ = Load32(bytes, 92);
  header.sqlite_version_ = Load32(bytes, 96);
  std::ranges::copy(bytes.subspan(24, header.change_token_.size()), header.change_token_.begin());
  return header;
}

Result<MutableByteView> WritePagePin::mutable_bytes() noexcept { return pin_.mutable_bytes(); }

Result<std::unique_ptr<Pager>> Pager::Open(Vfs& vfs, std::string_view path, PagerOptions options) {
  try {
    if (!IsValidPageSize(options.empty_database_page_size)) {
      return std::unexpected(
          Misuse("empty-database page size must be a power of two from 512 through 65536"));
    }

    auto full_path = vfs.FullPath(path);
    if (!full_path.has_value()) {
      return std::unexpected(std::move(full_path.error()));
    }
    auto opened = vfs.Open(*full_path, FileOpenOptions{
                                           .kind = FileKind::MainDatabase,
                                           .access = FileAccessMode::ReadOnly,
                                       });
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }

    return std::make_unique<Pager>(ConstructionKey{}, vfs, std::move(*full_path),
                                   std::move(opened->file), options, StorageMode::ReadOnly);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<std::unique_ptr<Pager>> Pager::OpenWritable(Vfs& vfs, std::string_view path,
                                                   WritablePagerOptions options) {
  try {
    if (!IsValidPageSize(options.pager.empty_database_page_size)) {
      return std::unexpected(
          Misuse("empty-database page size must be a power of two from 512 through 65536"));
    }

    auto full_path = vfs.FullPath(path);
    if (!full_path.has_value()) {
      return std::unexpected(std::move(full_path.error()));
    }
    auto opened = vfs.Open(*full_path, FileOpenOptions{
                                           .kind = FileKind::MainDatabase,
                                           .access = FileAccessMode::ReadWrite,
                                           .create = options.create_if_missing,
                                       });
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    auto properties = opened->file->Properties();
    if (!properties.has_value()) {
      return std::unexpected(std::move(properties.error()));
    }
    auto sector_size = ResolveRollbackJournalSectorSize(*properties);
    if (!sector_size.has_value()) {
      return std::unexpected(std::move(sector_size.error()));
    }
    RollbackJournalOptions journal_options = options.journal;
    if (options.pager.exclusive_in_memory) {
      journal_options.in_memory = true;
    }
    auto rollback = RollbackJournal::Create(vfs, *full_path, *properties, journal_options);
    if (!rollback.has_value()) {
      return std::unexpected(std::move(rollback.error()));
    }

    return std::make_unique<Pager>(
        ConstructionKey{}, vfs, std::move(*full_path), std::move(opened->file), options.pager,
        StorageMode::RollbackJournal, *properties, std::move(*rollback), *sector_size);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<std::unique_ptr<Pager>> Pager::OpenEphemeral(Vfs& vfs, PagerOptions options) {
  try {
    if (!IsValidPageSize(options.empty_database_page_size)) {
      return std::unexpected(
          Misuse("empty-database page size must be a power of two from 512 through 65536"));
    }

    auto opened = vfs.Open(std::nullopt, FileOpenOptions{
                                             .kind = FileKind::TransientDatabase,
                                             .access = FileAccessMode::ReadWrite,
                                             .create = true,
                                             .exclusive_create = true,
                                             .delete_on_close = true,
                                         });
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    return std::make_unique<Pager>(ConstructionKey{}, vfs, std::string{}, std::move(opened->file),
                                   options, StorageMode::Ephemeral);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<std::unique_ptr<Pager>> Pager::OpenEphemeralMemory(Vfs& services, PagerOptions options) {
  try {
    if (!IsValidPageSize(options.empty_database_page_size)) {
      return std::unexpected(
          Misuse("empty-database page size must be a power of two from 512 through 65536"));
    }
    if (options.cache_capacity_pages == 0U) {
      return std::unexpected(Misuse("in-memory ephemeral Pager requires a nonzero page limit"));
    }
    if (options.cache_capacity_pages > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(TooLarge("in-memory ephemeral Pager page limit is not representable"));
    }
    return std::make_unique<Pager>(ConstructionKey{}, services, std::string{},
                                   std::unique_ptr<File>{}, options, StorageMode::Ephemeral);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Pager::Pager(ConstructionKey, Vfs& vfs, std::string path, std::unique_ptr<File> file,
             PagerOptions options, StorageMode storage_mode,
             std::optional<FileProperties> file_properties,
             std::unique_ptr<RollbackJournal> rollback_journal, ByteCount journal_sector_size)
    : vfs_(&vfs),
      path_(std::move(path)),
      journal_path_(path_ + "-journal"),
      wal_path_(path_ + "-wal"),
      file_(std::move(file)),
      options_(options),
      storage_mode_(storage_mode),
      file_properties_(file_properties),
      rollback_journal_(std::move(rollback_journal)),
      journal_sector_size_(journal_sector_size),
      id_([]() noexcept {
        static std::atomic<std::uint64_t> next_id{1U};
        return next_id.fetch_add(1U, std::memory_order_relaxed);
      }()),
      rollback_mode_(rollback_journal_ != nullptr
                         ? rollback_journal_->mode()
                         : (storage_mode_ == StorageMode::Ephemeral ? JournalMode::Memory
                                                                    : JournalMode::Delete)),
      lifetime_token_(std::make_shared<pager_internal::PagerLifetime>(
          pager_internal::PagerLifetime{.pager = this})) {
  assert(file_ != nullptr || memory_ephemeral());
  assert((storage_mode_ == StorageMode::RollbackJournal) == (rollback_journal_ != nullptr));
  assert(storage_mode_ != StorageMode::Ephemeral || path_.empty());
}

Pager::~Pager() {
  if (wal_ != nullptr) {
    const std::optional<SyncMode> ckpt_sync = WalCheckpointSyncMode();
    [[maybe_unused]] const auto closed =
        wal_->Close(ckpt_sync.has_value(), ckpt_sync.value_or(SyncMode::Normal));
    wal_.reset();
  }
  lifetime_token_->pager = nullptr;
  assert(cache_ == nullptr || cache_->pin_count() == 0);
}

Status Pager::RandomBytes(MutableByteView output) { return vfs_->RandomBytes(output); }

void Pager::SetBusyHandler(BusyHandler handler) { busy_handler_ = std::move(handler); }

void Pager::SetBusyTimeout(std::chrono::milliseconds timeout) {
  if (timeout <= std::chrono::milliseconds{0}) {
    busy_handler_ = nullptr;
    return;
  }
  const std::int64_t timeout_ms = timeout.count();
  busy_handler_ = [this, timeout_ms](std::uint32_t prior_invocations) -> bool {
    static constexpr std::array<std::int64_t, 12> kDelaysMs = {
        1, 2, 5, 10, 15, 20, 25, 25, 25, 50, 50, 100,
    };
    static constexpr std::array<std::int64_t, 12> kTotalsMs = {
        0, 1, 3, 8, 18, 33, 53, 78, 103, 128, 178, 228,
    };
    std::int64_t delay_ms = 0;
    std::int64_t prior_ms = 0;
    if (prior_invocations < kDelaysMs.size()) {
      delay_ms = kDelaysMs[prior_invocations];
      prior_ms = kTotalsMs[prior_invocations];
    } else {
      delay_ms = kDelaysMs.back();
      prior_ms = kTotalsMs.back() +
                 static_cast<std::int64_t>(prior_invocations - (kDelaysMs.size() - 1U)) * delay_ms;
    }
    if (prior_ms >= timeout_ms) {
      return false;
    }
    if (prior_ms + delay_ms > timeout_ms) {
      delay_ms = timeout_ms - prior_ms;
    }
    if (delay_ms <= 0) {
      return false;
    }
    constexpr std::int64_t kMaxSleepSliceMs = 25;
    std::int64_t remaining_ms = delay_ms;
    while (remaining_ms > 0) {
      if (IsInterrupted()) {
        return false;
      }
      const std::int64_t slice_ms = std::min(remaining_ms, kMaxSleepSliceMs);
      const auto slept = vfs_->SleepFor(std::chrono::microseconds{slice_ms * 1000});
      if (!slept.has_value()) {
        return false;
      }
      remaining_ms -= slice_ms;
    }
    return !IsInterrupted();
  };
}

void Pager::SetInterruptFlag(const std::atomic<bool>* flag) noexcept { interrupt_flag_ = flag; }

bool Pager::IsInterrupted() const noexcept {
  return interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_acquire);
}

Result<bool> Pager::WaitBusy(std::uint32_t prior_invocations) {
  if (IsInterrupted()) {
    return std::unexpected(Interrupted("database operation was interrupted"));
  }
  if (!busy_handler_) {
    return false;
  }
  // Copy locally so a re-entrant SetBusyHandler/SetBusyTimeout change inside the callback
  // cannot destroy the active std::function target while it is executing.
  BusyHandler handler;
  try {
    handler = busy_handler_;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
  const bool retry = handler(prior_invocations);
  if (IsInterrupted()) {
    return std::unexpected(Interrupted("database operation was interrupted"));
  }
  return retry;
}

void Pager::SyncDatabaseLock() noexcept {
  if (file_ == nullptr) {
    return;
  }
  if (const auto observed = file_->current_lock(); observed.has_value()) {
    database_lock_ = *observed;
  }
}

Status Pager::AcquireLockWithBusy(DatabaseLock target, std::uint32_t initial_busy_attempts) {
  std::uint32_t busy_attempts = initial_busy_attempts;
  while (true) {
    if (IsInterrupted()) {
      return std::unexpected(Interrupted("database lock acquisition was interrupted"));
    }
    auto locked = file_->Lock(target);
    SyncDatabaseLock();
    if (locked.has_value()) {
      database_lock_ = target;
      return {};
    }
    if (locked.error().code() != ErrorCode::Busy) {
      return locked;
    }
    auto retry = WaitBusy(busy_attempts);
    if (!retry.has_value()) {
      return std::unexpected(std::move(retry.error()));
    }
    if (!*retry) {
      return locked;
    }
    if (busy_attempts < std::numeric_limits<std::uint32_t>::max()) {
      ++busy_attempts;
    }
  }
}

Status Pager::BeginRead() {
  std::uint32_t busy_attempts = 0;
  return BeginRead(busy_attempts);
}

Status Pager::BeginRead(std::uint32_t& busy_attempts) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (state_ != PagerState::Open) {
    return std::unexpected(Misuse("a read transaction is already active"));
  }
  if (IsInterrupted()) {
    return std::unexpected(Interrupted("read transaction was interrupted"));
  }
  if (storage_mode_ == StorageMode::Ephemeral) {
    try {
      auto applied = ApplySnapshot(Snapshot{
          .header = std::nullopt,
          .page_size = options_.empty_database_page_size,
          .page_count = 0,
          .change_token = std::nullopt,
      });
      if (!applied.has_value()) {
        return applied;
      }
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
    state_ = PagerState::Reader;
    return {};
  }
  if (options_.exclusive_in_memory && exclusive_snapshot_valid_ && wal_ == nullptr &&
      database_lock_ == DatabaseLock::None) {
    current_page_count_ = exclusive_cached_page_count_;
    state_ = PagerState::Reader;
    return {};
  }
  if (wal_ != nullptr) {
    try {
      return BeginWalRead(busy_attempts);
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
  auto retained_cleanup = ReleaseRetainedLock();
  if (!retained_cleanup.has_value()) {
    return retained_cleanup;
  }

  while (true) {
    if (IsInterrupted()) {
      return std::unexpected(Interrupted("read transaction was interrupted"));
    }
    auto locked = file_->Lock(DatabaseLock::Shared);
    SyncDatabaseLock();
    if (!locked.has_value()) {
      if (locked.error().code() == ErrorCode::Busy) {
        auto retry = WaitBusy(busy_attempts);
        if (!retry.has_value()) {
          return std::unexpected(std::move(retry.error()));
        }
        if (*retry) {
          if (busy_attempts < std::numeric_limits<std::uint32_t>::max()) {
            ++busy_attempts;
          }
          continue;
        }
      }
      return std::unexpected(std::move(locked.error()));
    }
    database_lock_ = DatabaseLock::Shared;

    try {
      auto recovered = RecoverHotJournalIfNeeded();
      if (!recovered.has_value()) {
        if (recovered.error().code() == ErrorCode::Busy) {
          Error busy_error = std::move(recovered.error());
          if (database_lock_ != DatabaseLock::None) {
            auto cleaned = FailBegin(std::move(busy_error));
            busy_error = std::move(cleaned.error());
          }
          if (database_lock_ == DatabaseLock::None && busy_error.code() == ErrorCode::Busy) {
            auto retry = WaitBusy(busy_attempts);
            if (!retry.has_value()) {
              return std::unexpected(std::move(retry.error()));
            }
            if (*retry) {
              if (busy_attempts < std::numeric_limits<std::uint32_t>::max()) {
                ++busy_attempts;
              }
              continue;
            }
          }
          return std::unexpected(std::move(busy_error));
        }
        return FailBegin(std::move(recovered.error()));
      }
      const std::optional<FileSize> known_size = *recovered;
      std::array<std::byte, kDatabaseHeaderBytes> raw_header{};
      const std::array<std::byte, kDatabaseHeaderBytes>* prefetched_header = nullptr;
      std::size_t prefetched_header_bytes = 0U;
      if (known_size.has_value() && known_size->value() >= kDatabaseHeaderBytes &&
          rollback_snapshot_valid_ && rollback_cached_header_.has_value() && cache_ != nullptr &&
          known_size->value() == rollback_cached_database_size_) [[likely]] {
        auto read = file_->ReadAt(raw_header, FileOffset{0});
        if (!read.has_value()) {
          return FailBegin(std::move(read.error()));
        }
        prefetched_header_bytes = read->bytes_read().value();
        prefetched_header = &raw_header;
        if (prefetched_header_bytes == kDatabaseHeaderBytes &&
            std::memcmp(raw_header.data(), rollback_cached_header_bytes_.data(),
                        kDatabaseHeaderBytes) == 0) [[likely]] {
          auto wal = CheckWal();
          if (!wal.has_value()) {
            return FailBegin(std::move(wal.error()));
          }
          current_header_ = rollback_cached_header_;
          current_page_count_ = rollback_cached_page_count_;
          state_ = PagerState::Reader;
          return {};
        }
      }
      std::uint64_t snapshot_db_size = 0U;
      auto snapshot = ReadSnapshot(known_size, prefetched_header, prefetched_header_bytes,
                                   &raw_header, &snapshot_db_size);
      if (!snapshot.has_value()) {
        return FailBegin(std::move(snapshot.error()));
      }
      if (snapshot->attach_wal) {
        InvalidateRollbackSnapshotCache();
        auto attached = AttachWal(snapshot->page_size);
        if (!attached.has_value()) {
          return FailBegin(std::move(attached.error()));
        }
        auto wal_read = BeginWalRead(busy_attempts);
        if (!wal_read.has_value()) {
          Error err = std::move(wal_read.error());
          wal_->Detach();
          wal_.reset();
          SyncDatabaseLock();
          return std::unexpected(std::move(err));
        }
        return {};
      }
      auto applied = ApplySnapshot(*snapshot);
      if (!applied.has_value()) {
        return FailBegin(std::move(applied.error()));
      }
      if (snapshot->header.has_value() && !options_.exclusive_in_memory) {
        rollback_cached_header_bytes_ = raw_header;
        rollback_cached_header_ = snapshot->header;
        rollback_cached_database_size_ = snapshot_db_size;
        rollback_cached_page_count_ = snapshot->page_count;
        rollback_snapshot_valid_ = true;
      } else {
        InvalidateRollbackSnapshotCache();
      }
    } catch (const std::bad_alloc&) {
      return FailBegin(Error::OutOfMemory());
    }

    state_ = PagerState::Reader;
    return {};
  }
}

Status Pager::EndRead() {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (state_ != PagerState::Reader) {
    return std::unexpected(Misuse("no read transaction is active"));
  }
  assert(cache_ != nullptr);
  if (cache_->pin_count() != 0) {
    return std::unexpected(Busy("cannot end a read transaction with pinned pages"));
  }

  return CleanupReadState();
}

Status Pager::CleanupReadState() {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (in_write_transaction()) {
    return std::unexpected(Misuse("cannot clean up read state during a write transaction"));
  }
  if (storage_mode_ == StorageMode::Ephemeral) {
    if (cache_ != nullptr && cache_->pin_count() != 0) {
      return std::unexpected(Busy("cannot clean up read state with pinned pages"));
    }
    state_ = PagerState::Open;
    current_header_.reset();
    current_page_count_ = 0;
    return {};
  }
  if (wal_ != nullptr) {
    if (cache_ != nullptr && cache_->pin_count() != 0) {
      return std::unexpected(Busy("cannot clean up read state with pinned pages"));
    }
    auto ended = wal_->EndReadTransaction();
    if (!ended.has_value()) {
      return ended;
    }
    state_ = PagerState::Open;
    current_page_count_ = 0;
    if (!wal_snapshot_valid_) {
      current_header_.reset();
    }
    if (wal_needs_auto_checkpoint_) {
      wal_needs_auto_checkpoint_ = false;
      InvalidateWalSnapshotCache();
      current_header_.reset();
      [[maybe_unused]] const auto ckpt = wal_->Checkpoint(WalCheckpointMode::Passive, nullptr,
                                                          interrupt_flag_, WalCheckpointSyncMode());
    }
    return {};
  }
  if (options_.exclusive_in_memory && wal_ == nullptr && database_lock_ == DatabaseLock::None) {
    if (cache_ != nullptr && cache_->pin_count() != 0) {
      return std::unexpected(Busy("cannot clean up read state with pinned pages"));
    }
    state_ = PagerState::Open;
    current_page_count_ = 0;
    if (!exclusive_snapshot_valid_) {
      current_header_.reset();
    }
    return {};
  }
  if (database_lock_ == DatabaseLock::None) {
    return {};
  }
  if (cache_ != nullptr && cache_->pin_count() != 0) {
    return std::unexpected(Busy("cannot clean up read state with pinned pages"));
  }

  auto unlocked = file_->Unlock(DatabaseLock::None);
  if (!unlocked.has_value()) {
    SyncDatabaseLock();
    return std::unexpected(std::move(unlocked.error()));
  }
  database_lock_ = DatabaseLock::None;
  state_ = PagerState::Open;
  current_header_.reset();
  current_page_count_ = 0;
  return {};
}

Status Pager::ValidatePageNumber(PageNumber page_number) const {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (state_ == PagerState::WriterFinished) {
    return std::unexpected(Misuse("page validation is unavailable while write cleanup is pending"));
  }
  if (!in_read_transaction()) {
    return std::unexpected(Misuse("page validation requires an active read transaction"));
  }
  if (page_number.value() == 0 || page_number.value() > current_page_count_) {
    return std::unexpected(Corruption("database page number is outside the current snapshot"));
  }

  const std::uint64_t locking_page =
      cached_locking_page_ != 0U
          ? static_cast<std::uint64_t>(cached_locking_page_)
          : ((kPendingByte / static_cast<std::uint64_t>(page_size().value())) + 1U);
  if (page_number.value() == locking_page) {
    return std::unexpected(Corruption("database references the reserved locking page"));
  }
  return {};
}

std::optional<ReadPagePin> Pager::TryReadCachedPage(PageNumber page_number) noexcept {
  const std::uint32_t pg = page_number.value();
  const bool concurrent_ok =
      !concurrent_tracking_ ||
      (pg != 1U && pg <= concurrent_snapshot_page_count_ && concurrent_touched_pages_.has_value() &&
       concurrent_touched_pages_->Test(page_number));
  if (concurrent_ok && pg != 0U && pg <= current_page_count_ && pg != cached_locking_page_ &&
      cached_locking_page_ != 0U &&
      (state_ == PagerState::Reader ||
       ((state_ == PagerState::WriterLocked || state_ == PagerState::WriterCacheModified ||
         state_ == PagerState::WriterDatabaseModified) &&
        !write_attempt_sealed_ && !final_image_ && !write_failure_code().has_value() &&
        cache_ != nullptr &&
        (memory_ephemeral() || cache_->page_count() <= cache_->capacity_pages())))) {
    if (auto hit = cache_->TryLookupFast(page_number); hit.has_value()) {
      return ReadPagePin{std::move(*hit)};
    }
  }
  return std::nullopt;
}

Result<ReadPagePin> Pager::ReadPage(PageNumber page_number) {
  if (page_number.value() != 0U && page_number.value() <= current_page_count_ &&
      page_number.value() != cached_locking_page_ && cached_locking_page_ != 0U &&
      (state_ == PagerState::Reader ||
       ((state_ == PagerState::WriterLocked || state_ == PagerState::WriterCacheModified ||
         state_ == PagerState::WriterDatabaseModified) &&
        !write_attempt_sealed_ && !final_image_ && !write_failure_code().has_value() &&
        cache_ != nullptr &&
        (memory_ephemeral() || cache_->page_count() <= cache_->capacity_pages())))) {
    if (concurrent_tracking_) {
      auto recorded = RecordConcurrentTouch(page_number, false);
      if (!recorded.has_value()) {
        return std::unexpected(std::move(recorded.error()));
      }
    }
    if (auto hit = cache_->TryLookupFast(page_number); hit.has_value()) {
      return ReadPagePin{std::move(*hit)};
    }
    auto pin = AcquirePage(page_number, false,
                           /*skip_cache_lookup=*/cache_->exclusive_pin_count() == 0U);
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    return ReadPagePin{std::move(*pin)};
  }
  auto valid = ValidatePageNumber(page_number);
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  if (concurrent_tracking_) {
    auto recorded = RecordConcurrentTouch(page_number, false);
    if (!recorded.has_value()) {
      return std::unexpected(std::move(recorded.error()));
    }
  }
  if (in_write_transaction()) {
    auto pressure = MaintainCachePressure();
    if (!pressure.has_value()) {
      return std::unexpected(std::move(pressure.error()));
    }
  }
  auto pin = AcquirePage(page_number, false);
  if (!pin.has_value()) {
    return std::unexpected(std::move(pin.error()));
  }
  return ReadPagePin{std::move(*pin)};
}

Result<ReadPagePin> Pager::ReadPage1WithoutConcurrentSchemaMark() {
  auto valid = ValidatePageNumber(PageNumber{1});
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  if (in_write_transaction()) {
    auto pressure = MaintainCachePressure();
    if (!pressure.has_value()) {
      return std::unexpected(std::move(pressure.error()));
    }
  }
  auto pin = AcquirePage(PageNumber{1}, false);
  if (!pin.has_value()) {
    return std::unexpected(std::move(pin.error()));
  }
  return ReadPagePin{std::move(*pin)};
}

Result<bool> Pager::ReadOverflowDirect(PageNumber page_number,
                                       MutableByteView link_and_payload) try {
  auto valid = ValidatePageNumber(page_number);
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  if (link_and_payload.size() <= sizeof(std::uint32_t) ||
      link_and_payload.size() > page_size().value()) {
    return std::unexpected(Misuse("direct overflow read must contain a link and page payload"));
  }
  if (file_ == nullptr || cache_->dirty_page_count() != 0U || wal_ != nullptr) {
    return false;
  }
  if (!file_properties_.has_value()) {
    auto properties = file_->Properties();
    if (!properties.has_value()) {
      return std::unexpected(std::move(properties.error()));
    }
    file_properties_ = *properties;
  }
  if (!file_properties_->device_characteristics.Has(DeviceCapability::SubpageRead)) {
    return false;
  }
  const auto offset = static_cast<std::uint64_t>(page_number.value() - 1U) * page_size().value();
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::PagesRead, 1U);
  auto read = file_->ReadAt(link_and_payload, FileOffset{offset});
  if (!read.has_value()) {
    return std::unexpected(std::move(read.error()));
  }
  if (!read->complete()) {
    constexpr int kSqliteIoShortRead = 522;
    auto error = Error::FromSqliteCode(kSqliteIoShortRead, "direct overflow read was incomplete");
    return std::unexpected(error.has_value() ? std::move(*error)
                                             : Error::Io("direct overflow read was incomplete"));
  }
  return true;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

const DatabaseHeader* Pager::header() const noexcept { return TryHeaderFast(); }

Result<Pager::Snapshot> Pager::ReadSnapshot(std::optional<FileSize> known_database_size,
                                            const std::array<std::byte, 100>* prefetched_header,
                                            std::size_t prefetched_header_bytes,
                                            std::array<std::byte, 100>* raw_header_out,
                                            std::uint64_t* database_size_out) {
  std::optional<FileSize> database_size = known_database_size;
  if (!database_size.has_value()) {
    auto queried = file_->Size();
    if (!queried.has_value()) {
      return std::unexpected(std::move(queried.error()));
    }
    database_size = *queried;
  }
  if (database_size_out != nullptr) {
    *database_size_out = database_size->value();
  }

  if (database_size->value() == 0) {
    auto wal_exists = vfs_->Access(wal_path_, FileAccessQuery::Exists);
    if (!wal_exists.has_value()) {
      return std::unexpected(std::move(wal_exists.error()));
    }
    if (*wal_exists) {
      auto wal = vfs_->Open(wal_path_, FileOpenOptions{
                                           .kind = FileKind::WriteAheadLog,
                                           .access = FileAccessMode::ReadOnly,
                                       });
      if (!wal.has_value()) {
        return std::unexpected(std::move(wal.error()));
      }
      auto size = wal->file->Size();
      if (!size.has_value()) {
        return std::unexpected(std::move(size.error()));
      }
      if (size->value() != 0U) {
        if (size->value() >= kWalHeaderSize) {
          std::array<std::byte, kWalHeaderSize> raw_wal_hdr{};
          auto hdr_read = wal->file->ReadAt(raw_wal_hdr, FileOffset{0});
          if (!hdr_read.has_value()) {
            return std::unexpected(std::move(hdr_read.error()));
          }
          if (hdr_read->bytes_read().value() == kWalHeaderSize) {
            auto decoded = DecodeWalHeader(raw_wal_hdr);
            if (!decoded.has_value()) {
              return std::unexpected(std::move(decoded.error()));
            }
            if (decoded->has_value()) {
              return Snapshot{
                  .header = std::nullopt,
                  .page_size = (*decoded)->page_size,
                  .page_count = 0U,
                  .change_token = std::nullopt,
                  .attach_wal = true,
              };
            }
          }
        }
        return std::unexpected(Protocol("WAL sidecar requires WAL snapshot support"));
      }
    }
    return Snapshot{
        .header = std::nullopt,
        .page_size = options_.empty_database_page_size,
        .page_count = 0,
        .change_token = std::nullopt,
    };
  }

  std::array<std::byte, kDatabaseHeaderBytes> header_bytes{};
  std::size_t header_bytes_read = 0U;
  if (prefetched_header != nullptr) {
    header_bytes = *prefetched_header;
    header_bytes_read = prefetched_header_bytes;
  } else {
    auto read = file_->ReadAt(header_bytes, FileOffset{0});
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    header_bytes_read = read->bytes_read().value();
  }
  if (header_bytes_read < kDatabaseHeaderBytes) {
    return std::unexpected(NotDatabase("nonempty database has a truncated header"));
  }
  if (raw_header_out != nullptr) {
    *raw_header_out = header_bytes;
  }

  auto header = ParseDatabaseHeader(header_bytes);
  if (!header.has_value()) {
    return std::unexpected(std::move(header.error()));
  }
  if (header->read_version() == 2U) {
    if (header->write_version() == 2U) {
      return Snapshot{
          .header = *header,
          .page_size = header->page_size(),
          .page_count = 0U,
          .change_token = header->change_token_,
          .attach_wal = true,
      };
    }
    return std::unexpected(Protocol("WAL database snapshots require matching format version 2"));
  }

  auto wal = CheckWal();
  if (!wal.has_value()) {
    return std::unexpected(std::move(wal.error()));
  }

  auto physical_pages = PhysicalPageCount(*database_size, header->page_size());
  if (!physical_pages.has_value()) {
    return std::unexpected(std::move(physical_pages.error()));
  }
  std::uint32_t page_count = *physical_pages;
  if (header->header_page_count() != 0 &&
      header->file_change_counter() == header->version_valid_for()) {
    if (header->header_page_count() > *physical_pages) {
      return std::unexpected(
          Corruption("database header page count exceeds the physical file page count"));
    }
    page_count = header->header_page_count();
  }

  const ByteCount page_size = header->page_size();
  const std::array<std::byte, 16> change_token = header->change_token_;
  return Snapshot{
      .header = *header,
      .page_size = page_size,
      .page_count = page_count,
      .change_token = change_token,
  };
}

Result<bool> Pager::CheckHotJournal(FileSize database_size) {
  if (database_size.value() == 0) {
    return false;
  }

  auto exists = vfs_->Access(journal_path_, FileAccessQuery::Exists);
  if (!exists.has_value()) {
    return std::unexpected(std::move(exists.error()));
  }
  if (!*exists) {
    return false;
  }

  auto reserved = file_->HasReservedLock();
  if (!reserved.has_value()) {
    return std::unexpected(std::move(reserved.error()));
  }
  if (*reserved) {
    return false;
  }

  auto journal = vfs_->Open(journal_path_, FileOpenOptions{
                                               .kind = FileKind::MainJournal,
                                               .access = FileAccessMode::ReadOnly,
                                           });
  if (!journal.has_value()) {
    if (journal.error().code() == ErrorCode::CannotOpen) {
      auto still_exists = vfs_->Access(journal_path_, FileAccessQuery::Exists);
      if (still_exists.has_value() && !*still_exists) {
        return false;
      }
    }
    return std::unexpected(std::move(journal.error()));
  }
  std::array<std::byte, 1> first{};
  auto read = journal->file->ReadAt(first, FileOffset{0});
  if (!read.has_value()) {
    return std::unexpected(std::move(read.error()));
  }
  return read->bytes_read().value() > 0U && first.front() != std::byte{0};
}

Status Pager::CheckWal() {
  auto exists = vfs_->Access(wal_path_, FileAccessQuery::Exists);
  if (!exists.has_value()) {
    return std::unexpected(std::move(exists.error()));
  }
  if (!*exists) {
    return {};
  }

  auto wal = vfs_->Open(wal_path_, FileOpenOptions{
                                       .kind = FileKind::WriteAheadLog,
                                       .access = FileAccessMode::ReadOnly,
                                   });
  if (!wal.has_value()) {
    return std::unexpected(std::move(wal.error()));
  }
  auto size = wal->file->Size();
  if (!size.has_value()) {
    return std::unexpected(std::move(size.error()));
  }
  if (size->value() != 0) {
    return std::unexpected(Protocol("WAL sidecar requires WAL snapshot support"));
  }
  return {};
}

Status Pager::SetPageSize(ByteCount page_size) try {
  exclusive_snapshot_valid_ = false;
  InvalidateWalSnapshotCache();
  InvalidateRollbackSnapshotCache();
  assert(IsValidPageSize(page_size));
  if (cache_ != nullptr && cache_->page_size() == page_size) {
    return {};
  }
  assert(cache_ == nullptr || cache_->pin_count() == 0U);
  ByteBuffer scratch{ByteCount{page_size.value() + 8U}};
  auto replacement = PageCache::Create(PageCacheOptions{
      .page_size = page_size,
      .capacity_pages = options_.cache_capacity_pages,
  });
  if (!replacement.has_value()) {
    return std::unexpected(std::move(replacement.error()));
  }
  cache_ = std::move(*replacement);
  page_scratch_ = std::move(scratch);
  cached_locking_page_ = static_cast<std::uint32_t>(
      (kPendingByte / static_cast<std::uint64_t>(page_size.value())) + 1U);
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Pager::SetEmptyDatabasePageSize(ByteCount page_size) {
  if (!IsValidPageSize(page_size)) {
    return {};
  }
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (current_page_count_ != 0U || current_header_.has_value() || in_read_transaction() ||
      in_write_transaction() || state_ != PagerState::Open) {
    return {};
  }
  if (memory_ephemeral()) {
    if (cache_ != nullptr && cache_->page_count() != 0U) {
      return {};
    }
    options_.empty_database_page_size = page_size;
    return SetPageSize(page_size);
  }
  // Probe disk + any WAL sidecar under a brief read snapshot so we never overwrite page size
  // when a WAL sidecar or another connection has already initialized the database.
  auto begun = BeginRead();
  if (!begun.has_value()) {
    return begun;
  }
  const bool is_empty = current_page_count_ == 0U && header() == nullptr;
  auto ended = EndRead();
  if (!ended.has_value()) {
    return ended;
  }
  if (!is_empty) {
    return {};
  }
  options_.empty_database_page_size = page_size;
  if (wal_ != nullptr) {
    wal_->SetPageSizeIfEmpty(page_size);
  }
  return SetPageSize(page_size);
}

void Pager::SetCacheCapacityPages(std::size_t capacity_pages) noexcept {
  const auto max_pages = static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)());
  std::size_t min_pages = 1U;
  if (memory_ephemeral() && cache_ != nullptr) {
    min_pages = std::max<std::size_t>(1U, cache_->page_count());
  }
  const std::size_t clamped = std::clamp<std::size_t>(capacity_pages, min_pages, max_pages);
  options_.cache_capacity_pages = clamped;
  if (cache_ != nullptr) {
    cache_->SetCapacityPages(clamped);
  }
}

Status Pager::ApplySnapshot(Snapshot snapshot) {
  const bool page_size_changed = cache_ != nullptr && cache_->page_size() != snapshot.page_size;
  const bool identity_changed = has_seen_snapshot_ && last_change_token_ != snapshot.change_token;
  const bool invalidated = page_size_changed || identity_changed;

  if (cache_ == nullptr || page_size_changed) {
    auto configured = SetPageSize(snapshot.page_size);
    if (!configured.has_value()) {
      return configured;
    }
  } else if (identity_changed) {
    assert(cache_->pin_count() == 0);
    assert(cache_->dirty_page_count() == 0);
    static_cast<void>(cache_->ReclaimClean());
    assert(cache_->page_count() == 0);
  }

  if (invalidated) {
    ++data_version_;
  }
  has_seen_snapshot_ = true;
  last_change_token_ = snapshot.change_token;
  current_header_ = snapshot.header;
  current_page_count_ = snapshot.page_count;
  if (options_.exclusive_in_memory && wal_ == nullptr) {
    exclusive_cached_header_ = current_header_;
    exclusive_cached_page_count_ = current_page_count_;
    exclusive_snapshot_valid_ = true;
  }
  return {};
}

Status Pager::FailBegin(Error setup_error) {
  if (state_ == PagerState::Error || database_lock_ == DatabaseLock::None) {
    return std::unexpected(std::move(setup_error));
  }
  auto unlocked = file_->Unlock(DatabaseLock::None);
  if (unlocked.has_value()) {
    database_lock_ = DatabaseLock::None;
    return std::unexpected(std::move(setup_error));
  }
  SyncDatabaseLock();
  if (setup_error.code() == ErrorCode::OutOfMemory) {
    return std::unexpected(std::move(unlocked.error()));
  }

  std::string message{"read transaction setup failed with "};
  message.append(setup_error.ToString());
  message.append("; shared-lock cleanup failed with ");
  message.append(unlocked.error().ToString());
  return std::unexpected(Error::Create(unlocked.error().code(), std::move(message)));
}

Status Pager::ReleaseRetainedLock() {
  assert(state_ == PagerState::Open);
  return CleanupReadState();
}

Result<PageCache::Pin> Pager::AcquirePage(PageNumber page_number, bool exclusive,
                                          bool skip_cache_lookup) try {
  assert(cache_ != nullptr);
  if (!skip_cache_lookup) {
    auto found = exclusive ? cache_->LookupExclusive(page_number) : cache_->Lookup(page_number);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (found->has_value()) {
      return std::move(found->value());
    }
  } else {
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::CacheMisses, 1U);
  }
  if (memory_ephemeral()) {
    return std::unexpected(Internal("in-memory ephemeral page is absent from the cache"));
  }

  const std::uint64_t page_size_value = static_cast<std::uint64_t>(cache_->page_size().value());
  const auto page_index = static_cast<std::uint64_t>(page_number.value() - 1U);
  if (page_index > std::numeric_limits<std::uint64_t>::max() / page_size_value) {
    return std::unexpected(TooLarge("database page offset is not representable"));
  }
  const std::uint64_t offset = page_index * page_size_value;
  auto fill = cache_->PrepareFill(page_number);
  if (!fill.has_value()) {
    return std::unexpected(std::move(fill.error()));
  }
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::PagesRead, 1U);
  if (wal_ != nullptr && wal_->has_readable_frames()) {
    auto frame = wal_->FindFrame(page_number);
    if (!frame.has_value()) {
      return std::unexpected(std::move(frame.error()));
    }
    if (frame->has_value()) {
      auto read = wal_->ReadFrame(**frame, fill->mutable_bytes());
      if (!read.has_value()) {
        return std::unexpected(std::move(read.error()));
      }
      auto published = fill->Publish(exclusive);
      if (!published.has_value()) {
        return std::unexpected(std::move(published.error()));
      }
      return std::move(*published);
    }
  }
  auto read = file_->ReadAt(fill->mutable_bytes(), FileOffset{offset});
  if (!read.has_value()) {
    return std::unexpected(std::move(read.error()));
  }
  auto published = fill->Publish(exclusive);
  if (!published.has_value()) {
    return std::unexpected(std::move(published.error()));
  }
  return std::move(*published);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Pager::StoredError() const {
  try {
    return std::unexpected(Error::Create(persistent_error_.value_or(ErrorCode::Internal),
                                         "pager is in a persistent error state"));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
