#ifndef MODERN_SQLITE_PAGER_PAGER_HPP_
#define MODERN_SQLITE_PAGER_PAGER_HPP_

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/storage/cache/page_cache.hpp"
#include "modern_sqlite/storage/journal/journal.hpp"
#include "modern_sqlite/storage/journal/rollback_journal.hpp"
#include "modern_sqlite/storage/journal/wal.hpp"
#include "modern_sqlite/storage/page_bitvec.hpp"

namespace modern_sqlite {

class BtreeWriteSession;

namespace btree_internal {
class BtreeWriterCore;
}

class DatabaseHeader final {
 public:
  [[nodiscard]] ByteCount page_size() const noexcept { return page_size_; }
  [[nodiscard]] ByteCount reserved_bytes() const noexcept { return reserved_bytes_; }
  [[nodiscard]] ByteCount usable_size() const noexcept { return usable_size_; }
  [[nodiscard]] std::uint8_t write_version() const noexcept { return write_version_; }
  [[nodiscard]] std::uint8_t read_version() const noexcept { return read_version_; }
  [[nodiscard]] std::uint32_t file_change_counter() const noexcept { return file_change_counter_; }
  [[nodiscard]] std::uint32_t header_page_count() const noexcept { return header_page_count_; }
  [[nodiscard]] PageNumber first_freelist_trunk() const noexcept { return first_freelist_trunk_; }
  [[nodiscard]] std::uint32_t freelist_page_count() const noexcept { return freelist_page_count_; }
  [[nodiscard]] std::uint32_t schema_cookie() const noexcept { return schema_cookie_; }
  [[nodiscard]] std::uint32_t schema_format() const noexcept { return schema_format_; }
  [[nodiscard]] std::int32_t suggested_cache_size() const noexcept { return suggested_cache_size_; }
  [[nodiscard]] PageNumber largest_root_page() const noexcept { return largest_root_page_; }
  [[nodiscard]] std::uint32_t text_encoding() const noexcept { return text_encoding_; }
  [[nodiscard]] std::uint32_t user_version() const noexcept { return user_version_; }
  [[nodiscard]] std::uint32_t incremental_vacuum() const noexcept { return incremental_vacuum_; }
  [[nodiscard]] std::uint32_t application_id() const noexcept { return application_id_; }
  [[nodiscard]] std::uint32_t version_valid_for() const noexcept { return version_valid_for_; }
  [[nodiscard]] std::uint32_t sqlite_version() const noexcept { return sqlite_version_; }

 private:
  friend Result<DatabaseHeader> ParseDatabaseHeader(ByteView bytes);
  friend class Pager;

  DatabaseHeader() = default;

  ByteCount page_size_;
  ByteCount reserved_bytes_;
  ByteCount usable_size_;
  std::uint8_t write_version_ = 0;
  std::uint8_t read_version_ = 0;
  std::uint32_t file_change_counter_ = 0;
  std::uint32_t header_page_count_ = 0;
  PageNumber first_freelist_trunk_;
  std::uint32_t freelist_page_count_ = 0;
  std::uint32_t schema_cookie_ = 0;
  std::uint32_t schema_format_ = 0;
  std::int32_t suggested_cache_size_ = 0;
  PageNumber largest_root_page_;
  std::uint32_t text_encoding_ = 0;
  std::uint32_t user_version_ = 0;
  std::uint32_t incremental_vacuum_ = 0;
  std::uint32_t application_id_ = 0;
  std::uint32_t version_valid_for_ = 0;
  std::uint32_t sqlite_version_ = 0;
  std::array<std::byte, 16> change_token_{};
};

[[nodiscard]] Result<DatabaseHeader> ParseDatabaseHeader(ByteView bytes);

struct PagerOptions {
  ByteCount empty_database_page_size{4096};
  std::size_t cache_capacity_pages = 512;
  bool exclusive_in_memory = false;
};

struct WritablePagerOptions {
  PagerOptions pager;
  RollbackJournalOptions journal;
  bool create_if_missing = true;
};

enum class PagerState : std::uint8_t {
  Open,
  Reader,
  WriterLocked,
  WriterCacheModified,
  WriterDatabaseModified,
  WriterFinished,
  Error,
};

class Pager;

namespace pager_internal {

struct PagerLifetime final {
  Pager* pager;
};

}  // namespace pager_internal

class ReadPagePin final {
 public:
  ReadPagePin(const ReadPagePin&) = delete;
  ReadPagePin& operator=(const ReadPagePin&) = delete;
  ReadPagePin(ReadPagePin&&) noexcept = default;
  ReadPagePin& operator=(ReadPagePin&&) noexcept = default;
  ~ReadPagePin() = default;

  [[nodiscard]] const PageFrame& frame() const noexcept { return pin_.frame(); }
  [[nodiscard]] const PageFrame* operator->() const noexcept { return &frame(); }
  [[nodiscard]] const PageFrame& operator*() const noexcept { return frame(); }
  [[nodiscard]] bool sole() const noexcept { return pin_.sole(); }

 private:
  friend class Pager;

  explicit ReadPagePin(PageCache::Pin pin) noexcept : pin_(std::move(pin)) {}

  PageCache::Pin pin_;
};

class WritePagePin final {
 public:
  WritePagePin(const WritePagePin&) = delete;
  WritePagePin& operator=(const WritePagePin&) = delete;
  WritePagePin(WritePagePin&&) noexcept = default;
  WritePagePin& operator=(WritePagePin&&) noexcept = default;
  ~WritePagePin() = default;

  [[nodiscard]] const PageFrame& frame() const noexcept { return pin_.frame(); }
  [[nodiscard]] const PageFrame* operator->() const noexcept { return &frame(); }
  [[nodiscard]] const PageFrame& operator*() const noexcept { return frame(); }
  [[nodiscard]] Result<MutableByteView> mutable_bytes() noexcept;
  [[nodiscard]] bool writable() const noexcept { return !pin_.dont_write(); }
  [[nodiscard]] bool sole() const noexcept { return pin_.sole(); }

 private:
  friend class Pager;

  explicit WritePagePin(PageCache::Pin pin) noexcept : pin_(std::move(pin)) {}

  PageCache::Pin pin_;
};

struct PageNumberRekey {
  WritePagePin* pin;
  PageNumber final_page;
};

// Externally serialized. The VFS must outlive the pager, and the pager must
// outlive every page pin returned by ReadPage().
class Pager final {
 private:
  struct ConstructionKey final {};
  class RecoveryTarget;

  enum class WriteCompletion : std::uint8_t {
    None,
    Commit,
    Rollback,
  };

  enum class StorageMode : std::uint8_t {
    ReadOnly,
    RollbackJournal,
    Ephemeral,
  };

  struct Snapshot {
    std::optional<DatabaseHeader> header;
    ByteCount page_size;
    std::uint32_t page_count = 0;
    std::optional<std::array<std::byte, 16>> change_token;
    bool attach_wal = false;
  };

  struct WalSavepointRecord {
    JournalSavepointId id;
    WalSavepoint wal_savepoint;
    std::uint32_t page_count = 0;
    bool transaction_modified = false;
    bool image_size_changed = false;
    std::optional<DatabaseHeader> header;
  };

  struct ConcurrentSavedPage {
    PageNumber page_number;
    bool existed_dirty = false;
    std::optional<ByteBuffer> bytes;
  };

  struct ConcurrentSavepointRecord {
    JournalSavepointId id;
    std::uint32_t page_count = 0;
    bool transaction_modified = false;
    bool image_size_changed = false;
    std::optional<DatabaseHeader> header;
    std::vector<ConcurrentSavedPage> saved_pages;
    std::optional<PageBitvec> captured_pages;
  };

 public:
  [[nodiscard]] static Result<std::unique_ptr<Pager>> Open(Vfs& vfs, std::string_view path,
                                                           PagerOptions options = {});
  [[nodiscard]] static Result<std::unique_ptr<Pager>> OpenWritable(
      Vfs& vfs, std::string_view path, WritablePagerOptions options = {});
  [[nodiscard]] static Result<std::unique_ptr<Pager>> OpenEphemeral(Vfs& vfs,
                                                                    PagerOptions options = {});
  [[nodiscard]] static Result<std::unique_ptr<Pager>> OpenEphemeralMemory(
      Vfs& services, PagerOptions options = {});

  Pager(ConstructionKey, Vfs& vfs, std::string path, std::unique_ptr<File> file,
        PagerOptions options, StorageMode storage_mode,
        std::optional<FileProperties> file_properties = std::nullopt,
        std::unique_ptr<RollbackJournal> rollback_journal = nullptr,
        ByteCount journal_sector_size = {});
  Pager(const Pager&) = delete;
  Pager& operator=(const Pager&) = delete;
  Pager(Pager&&) = delete;
  Pager& operator=(Pager&&) = delete;
  ~Pager();

  [[nodiscard]] Status BeginRead();
  [[nodiscard]] Status BeginRead(std::uint32_t& busy_attempts);
  [[nodiscard]] Status EndRead();
  // Non-Result fast path for exclusive in-memory read snapshots.
  [[nodiscard]] bool TryBeginExclusiveMemoryRead() noexcept {
    if (state_ == PagerState::Open && options_.exclusive_in_memory && exclusive_snapshot_valid_ &&
        wal_ == nullptr && database_lock_ == DatabaseLock::None) {
      current_page_count_ = exclusive_cached_page_count_;
      state_ = PagerState::Reader;
      return true;
    }
    return false;
  }
  [[nodiscard]] bool TryEndExclusiveMemoryRead() noexcept {
    if (state_ == PagerState::Reader && options_.exclusive_in_memory && wal_ == nullptr &&
        database_lock_ == DatabaseLock::None && (cache_ == nullptr || cache_->pin_count() == 0U)) {
      state_ = PagerState::Open;
      current_page_count_ = 0U;
      if (!exclusive_snapshot_valid_) {
        current_header_.reset();
      }
      return true;
    }
    return false;
  }
  // Non-Result steady-state fast path for unchanged WAL read snapshots.
  [[nodiscard]] bool TryBeginFastWalRead() noexcept;
  [[nodiscard]] bool TryEndFastWalRead() noexcept;
  [[nodiscard]] Status CleanupReadState();
  void ArmConcurrentTransaction() noexcept;
  void DisarmConcurrentTransaction() noexcept;
  [[nodiscard]] Status BeginWrite();
  [[nodiscard]] Status BeginConcurrentWrite();
  [[nodiscard]] bool concurrent_tracking() const noexcept { return concurrent_tracking_; }
  [[nodiscard]] bool wal_concurrent_write() const noexcept { return wal_concurrent_write_; }
  [[nodiscard]] Status AcquireExclusiveLock(std::uint32_t initial_busy_attempts = 0);
  [[nodiscard]] Status ClaimWriteCoordinator();
  void SetBusyHandler(BusyHandler handler);
  [[nodiscard]] bool has_busy_handler() const noexcept { return static_cast<bool>(busy_handler_); }
  void SetBusyTimeout(std::chrono::milliseconds timeout);
  void SetInterruptFlag(const std::atomic<bool>* flag) noexcept;
  [[nodiscard]] bool IsInterrupted() const noexcept;
  [[nodiscard]] Result<bool> WaitBusy(std::uint32_t prior_invocations);
  [[nodiscard]] DatabaseLock database_lock() const noexcept { return database_lock_; }
  [[nodiscard]] JournalMode journal_mode() const noexcept {
    return wal_ != nullptr ? JournalMode::Wal : rollback_mode_;
  }
  [[nodiscard]] Result<JournalMode> SetJournalMode(JournalMode mode);
  [[nodiscard]] Result<WalCheckpointResult> CheckpointWal(
      WalCheckpointMode mode = WalCheckpointMode::Passive);
  void SetWalAutoCheckpoint(std::uint32_t frame_threshold) noexcept {
    wal_auto_checkpoint_frames_ = frame_threshold;
  }
  [[nodiscard]] std::uint32_t wal_auto_checkpoint() const noexcept {
    return wal_auto_checkpoint_frames_;
  }
  [[nodiscard]] Status Commit();
  [[nodiscard]] Status Rollback();
  [[nodiscard]] Result<JournalSavepointId> CreateSavepoint();
  [[nodiscard]] Status ReleaseSavepoint(JournalSavepointId savepoint);
  [[nodiscard]] Status RollbackToSavepoint(JournalSavepointId savepoint);
  [[nodiscard]] Result<WritePagePin> WritePage(PageNumber page_number);
  [[nodiscard]] Result<WritePagePin> WritePage(ReadPagePin&& pin);
  [[nodiscard]] Status WritePage(WritePagePin& pin);
  // Borrows writable bytes directly from a sole dirty read pin when no journaling or cache
  // maintenance is required; returns an empty view to request normal WritePage() promotion.
  [[nodiscard]] MutableByteView TryBorrowAlreadyWritableBytes(
      const ReadPagePin& pin, bool preserve_header_hint = false) noexcept;
  enum class UnpinnedWritableHintPolicy : std::uint8_t {
    ClearAll = 0,
    PreserveHeader = 1,
    PreserveHeaderAndPivot = 2,
    PreservePivotOnly = 3,
  };

  // Zero-pin writable borrow for an unpinned dirty cached page whose rollback capture is clear.
  [[nodiscard]] MutableByteView TryBorrowUnpinnedWritableBytes(
      PageNumber page_number,
      UnpinnedWritableHintPolicy hint_policy = UnpinnedWritableHintPolicy::ClearAll) noexcept;
  // Single-lookup zero-pin writable borrow for a slot already obtained from
  // TryFastReadCacheForPeek.
  [[nodiscard]] MutableByteView TryBorrowUnpinnedWritableSlot(
      PageCache::BorrowableSlot slot, PageNumber page_number,
      UnpinnedWritableHintPolicy hint_policy = UnpinnedWritableHintPolicy::ClearAll) noexcept {
    const std::uint32_t pg = page_number.value();
    if (slot.valid() && (storage_mode_ == StorageMode::Ephemeral || wal_ != nullptr) &&
        (state_ == PagerState::WriterCacheModified ||
         state_ == PagerState::WriterDatabaseModified) &&
        !wal_concurrent_write_ && !write_attempt_sealed_ && !final_image_ &&
        !write_failure_code().has_value() && cache_ != nullptr && pg != 0U &&
        pg <= current_page_count_ && pg != cached_locking_page_ && cached_locking_page_ != 0U &&
        journal_sector_size_.value() <= page_size().value()) [[likely]] {
      const bool preserve_header =
          hint_policy == UnpinnedWritableHintPolicy::PreserveHeader ||
          hint_policy == UnpinnedWritableHintPolicy::PreserveHeaderAndPivot;
      const bool preserve_pivot =
          hint_policy == UnpinnedWritableHintPolicy::PreserveHeaderAndPivot ||
          hint_policy == UnpinnedWritableHintPolicy::PreservePivotOnly;
      if (const MutableByteView fast = cache_->TryBorrowUnpinnedAlreadyDirtySlot(
              slot, page_number, preserve_header, preserve_pivot);
          !fast.empty()) [[likely]] {
        transaction_modified_ = true;
        return fast;
      }
    }
    return TryBorrowUnpinnedWritableBytes(page_number, hint_policy);
  }
  [[nodiscard]] Status MarkPageDontWrite(WritePagePin& pin);
  [[nodiscard]] Status MarkPageDontWrite(PageNumber page_number);
  [[nodiscard]] Status PermutePageNumbers(std::span<const PageNumberRekey> pages);
  [[nodiscard]] Result<WritePagePin> AllocatePage();
  [[nodiscard]] Status TruncateImage(std::uint32_t page_count);
  [[nodiscard]] Status ShrinkPageCount(std::uint32_t page_count);
  [[nodiscard]] Status ReplaceDatabaseImage(std::span<const ByteView> pages);
  [[nodiscard]] Status ValidatePageNumber(PageNumber page_number) const;
  [[nodiscard]] Result<ReadPagePin> ReadPage(PageNumber page_number);
  // Non-Result cache-hit read path; returns std::nullopt on cache miss or slow/error pager state.
  [[nodiscard]] std::optional<ReadPagePin> TryReadCachedPage(PageNumber page_number) noexcept;
  // Zero-pin synchronous frame peek for read-only descent within an active read transaction.
  [[nodiscard]] const PageFrame* TryPeekCachedFrame(PageNumber page_number) const noexcept {
    const std::uint32_t pg = page_number.value();
    const bool concurrent_ok =
        !concurrent_tracking_ ||
        (pg != 1U && pg <= concurrent_snapshot_page_count_ &&
         concurrent_touched_pages_.has_value() && concurrent_touched_pages_->Test(page_number));
    if (concurrent_ok && pg != 0U && pg <= current_page_count_ && pg != cached_locking_page_ &&
        cached_locking_page_ != 0U && cache_ != nullptr &&
        (state_ == PagerState::Reader ||
         ((state_ == PagerState::WriterLocked || state_ == PagerState::WriterCacheModified ||
           state_ == PagerState::WriterDatabaseModified) &&
          !write_attempt_sealed_ && !final_image_ && !write_failure_code().has_value() &&
          (memory_ephemeral() || cache_->page_count() <= cache_->capacity_pages())))) {
      return cache_->TryPeekCachedFrameFast(page_number);
    }
    return nullptr;
  }
  // Returns the underlying cache for repeated zero-pin peeks in a single non-concurrent descent.
  [[nodiscard]] const PageCache* TryFastReadCacheForPeek() const noexcept {
    if (!concurrent_tracking_ && cached_locking_page_ != 0U && cache_ != nullptr &&
        (state_ == PagerState::Reader ||
         ((state_ == PagerState::WriterLocked || state_ == PagerState::WriterCacheModified ||
           state_ == PagerState::WriterDatabaseModified) &&
          !write_attempt_sealed_ && !final_image_ && !write_failure_code().has_value() &&
          (memory_ephemeral() || cache_->page_count() <= cache_->capacity_pages())))) {
      return cache_.get();
    }
    return nullptr;
  }
  // Faster cache accessor for write paths that have already validated an active write transaction
  // with no write failure via BtreeWriterCore::IsActiveFast().
  [[nodiscard]] const PageCache* TryFastWriteCacheForPeek() const noexcept {
    if (!concurrent_tracking_ && cached_locking_page_ != 0U && cache_ != nullptr &&
        (state_ == PagerState::WriterLocked || state_ == PagerState::WriterCacheModified ||
         state_ == PagerState::WriterDatabaseModified) &&
        !write_attempt_sealed_ && !final_image_ &&
        (memory_ephemeral() || cache_->page_count() <= cache_->capacity_pages())) {
      return cache_.get();
    }
    return nullptr;
  }
  [[nodiscard]] Result<bool> ReadOverflowDirect(PageNumber page_number,
                                                MutableByteView link_and_payload);
  // Mutable views from the consumed write pin must no longer be used.
  [[nodiscard]] Result<ReadPagePin> ReadPage(WritePagePin&& pin);

  [[nodiscard]] bool in_read_transaction() const noexcept {
    return state_ != PagerState::Open && state_ != PagerState::Error;
  }
  [[nodiscard]] const DatabaseHeader* header() const noexcept;
  [[nodiscard]] const DatabaseHeader* TryHeaderFast() const noexcept {
    if (!in_read_transaction()) {
      return nullptr;
    }
    if (current_header_.has_value()) {
      return &*current_header_;
    }
    if (exclusive_snapshot_valid_ && exclusive_cached_header_.has_value()) {
      return &*exclusive_cached_header_;
    }
    if (wal_snapshot_valid_ && wal_cached_header_.has_value()) {
      return &*wal_cached_header_;
    }
    return nullptr;
  }
  [[nodiscard]] ByteCount page_size() const noexcept {
    if (cache_ == nullptr) {
      return options_.empty_database_page_size;
    }
    return cache_->page_size();
  }
  [[nodiscard]] std::size_t cache_capacity_pages() const noexcept {
    return options_.cache_capacity_pages;
  }
  [[nodiscard]] std::size_t cache_page_count() const noexcept {
    return cache_ == nullptr ? 0U : cache_->page_count();
  }
  [[nodiscard]] std::size_t cache_allocated_page_count() const noexcept {
    return cache_ == nullptr ? 0U : cache_->allocated_slot_count();
  }
  [[nodiscard]] std::size_t cache_peak_allocated_page_count() const noexcept {
    return cache_ == nullptr ? 0U : cache_->peak_allocated_slot_count();
  }
  [[nodiscard]] std::size_t cache_pin_count() const noexcept {
    return cache_ == nullptr ? 0U : cache_->pin_count();
  }
  [[nodiscard]] bool uses_vfs(const Vfs& vfs) const noexcept { return vfs_ == &vfs; }
  [[nodiscard]] std::uint32_t page_count() const noexcept { return current_page_count_; }
  [[nodiscard]] std::uint64_t id() const noexcept { return id_; }
  [[nodiscard]] std::uint64_t data_version() const noexcept { return data_version_; }
  [[nodiscard]] std::uint64_t write_transaction_generation() const noexcept {
    return write_transaction_generation_;
  }
  [[nodiscard]] Status RandomBytes(MutableByteView output);
  [[nodiscard]] Result<std::uint32_t> IncrementSchemaCookie();
  [[nodiscard]] Status SetSchemaCookie(std::uint32_t cookie);
  [[nodiscard]] Status SetUserVersion(std::uint32_t user_version);
  [[nodiscard]] Status SetIncrementalVacuumFlag(std::uint32_t value);
  [[nodiscard]] Status SetApplicationId(std::uint32_t application_id);
  [[nodiscard]] Status EnsureMinimumSchemaFormat(std::uint32_t minimum_format);
  [[nodiscard]] Status SetEmptyDatabasePageSize(ByteCount page_size);
  void SetCacheCapacityPages(std::size_t capacity_pages) noexcept;
  void SetSynchronousMode(SynchronousMode mode) noexcept {
    synchronous_level_ = static_cast<std::uint8_t>(mode);
    if (rollback_journal_ != nullptr) {
      rollback_journal_->SetSynchronousMode(synchronous_mode());
    }
  }
  void SetSynchronousLevel(std::uint8_t level) noexcept {
    synchronous_level_ = level;
    if (rollback_journal_ != nullptr) {
      rollback_journal_->SetSynchronousMode(synchronous_mode());
    }
  }
  [[nodiscard]] SynchronousMode synchronous_mode() const noexcept {
    return synchronous_level_ <= 3U ? static_cast<SynchronousMode>(synchronous_level_)
                                    : SynchronousMode::Extra;
  }
  [[nodiscard]] std::uint8_t synchronous_level() const noexcept { return synchronous_level_; }
  [[nodiscard]] std::optional<ErrorCode> write_failure_code() const noexcept {
    if (write_coordinator_failure_.has_value()) {
      return write_coordinator_failure_;
    }
    if (journal_transaction_ == nullptr) {
      return std::nullopt;
    }
    const JournalTransactionState journal_state = journal_transaction_->state();
    if (journal_state != JournalTransactionState::Failed &&
        journal_state != JournalTransactionState::Error) {
      return std::nullopt;
    }
    return journal_transaction_->failure_code().value_or(ErrorCode::Internal);
  }
  void ReportWriteCoordinatorFailure(ErrorCode code) noexcept;
  [[nodiscard]] Status MarkPageContentRequired(PageNumber page_number);
  [[nodiscard]] bool PageContentRequired(PageNumber page_number) const noexcept;
  [[nodiscard]] std::string_view path() const noexcept { return path_; }
  [[nodiscard]] PagerState state() const noexcept { return state_; }
  [[nodiscard]] bool writable() const noexcept { return storage_mode_ != StorageMode::ReadOnly; }
  [[nodiscard]] bool in_write_transaction() const noexcept {
    return state_ == PagerState::WriterLocked || state_ == PagerState::WriterCacheModified ||
           state_ == PagerState::WriterDatabaseModified || state_ == PagerState::WriterFinished;
  }
  [[nodiscard]] bool is_final_image() const noexcept { return final_image_; }
  [[nodiscard]] bool transaction_modified() const noexcept { return transaction_modified_; }
  [[nodiscard]] bool IsPageDirty(PageNumber page_number) const noexcept {
    return cache_ != nullptr && cache_->IsPageDirtyForPager(page_number);
  }

 private:
  friend class BtreeWriteSession;
  friend class btree_internal::BtreeWriterCore;

  // Reads Page 1 solely for structural header/root validation without marking
  // sqlite_schema cells as read for concurrent commit conflict checks.
  [[nodiscard]] Result<ReadPagePin> ReadPage1WithoutConcurrentSchemaMark();

  [[nodiscard]] std::shared_ptr<pager_internal::PagerLifetime> lifetime_token() const noexcept {
    return lifetime_token_;
  }

  [[nodiscard]] MutableByteView page_scratch_bytes() noexcept {
    return page_scratch_.mutable_view();
  }

  [[nodiscard]] Result<Snapshot> ReadSnapshot(
      std::optional<FileSize> known_database_size = std::nullopt,
      const std::array<std::byte, 100>* prefetched_header = nullptr,
      std::size_t prefetched_header_bytes = 0U,
      std::array<std::byte, 100>* raw_header_out = nullptr,
      std::uint64_t* database_size_out = nullptr);
  [[nodiscard]] Result<Snapshot> ReadWalSnapshot();
  [[nodiscard]] Status AttachWal(ByteCount page_size);
  [[nodiscard]] Status BeginWalRead(std::uint32_t& busy_attempts);
  [[nodiscard]] Status CommitWal();
  [[nodiscard]] Status CommitWalConcurrent();
  [[nodiscard]] Status FlushWalCommitFrames(std::uint32_t commit_page_count,
                                            std::optional<SyncMode> commit_sync);
  [[nodiscard]] Status RollbackWal();
  [[nodiscard]] Status SpillWalPage(PageNumber page_number, PageCache::Pin& pin);
  [[nodiscard]] Result<JournalSavepointId> CreateWalSavepoint();
  [[nodiscard]] Status ReleaseWalSavepoint(JournalSavepointId savepoint);
  [[nodiscard]] Status RollbackToWalSavepoint(JournalSavepointId savepoint);
  [[nodiscard]] Status RecordConcurrentTouch(PageNumber page_number, bool is_write);
  [[nodiscard]] Status CaptureConcurrentSavepointPage(PageNumber page_number,
                                                      const PageFrame& frame);
  [[nodiscard]] Result<JournalSavepointId> CreateConcurrentSavepoint();
  [[nodiscard]] Status ReleaseConcurrentSavepoint(JournalSavepointId savepoint);
  [[nodiscard]] Status RollbackToConcurrentSavepoint(JournalSavepointId savepoint);
  [[nodiscard]] Status FlushAllDirtyPagesToWal();
  [[nodiscard]] Result<bool> CheckHotJournal(FileSize database_size);
  [[nodiscard]] Status CheckWal();
  enum class HeaderField32Offset : std::size_t {
    SchemaCookie = 40U,
    UserVersion = 60U,
    IncrementalVacuum = 64U,
    ApplicationId = 68U,
  };

  [[nodiscard]] Status WriteHeaderField32(HeaderField32Offset field, std::uint32_t value);
  [[nodiscard]] Status SetPageSize(ByteCount page_size);
  [[nodiscard]] Status ApplySnapshot(Snapshot snapshot);
  [[nodiscard]] Status FailBegin(Error setup_error);
  [[nodiscard]] Status ReleaseRetainedLock();
  [[nodiscard]] Result<std::optional<FileSize>> RecoverHotJournalIfNeeded();
  void SyncDatabaseLock() noexcept;
  [[nodiscard]] Status AcquireLockWithBusy(DatabaseLock target,
                                           std::uint32_t initial_busy_attempts = 0);
  [[nodiscard]] Result<PageCache::Pin> AcquirePage(PageNumber page_number, bool exclusive,
                                                   bool skip_cache_lookup = false);
  [[nodiscard]] std::optional<SyncMode> DatabaseSyncMode() const noexcept {
    switch (synchronous_mode()) {
      case SynchronousMode::Off:
        return std::nullopt;
      case SynchronousMode::Normal:
      case SynchronousMode::Full:
        return SyncMode::Normal;
      case SynchronousMode::Extra:
        return SyncMode::Full;
    }
    return SyncMode::Normal;
  }
  [[nodiscard]] std::optional<SyncMode> WalCommitSyncMode() const noexcept {
    switch (synchronous_mode()) {
      case SynchronousMode::Off:
      case SynchronousMode::Normal:
        return std::nullopt;
      case SynchronousMode::Full:
        return SyncMode::Normal;
      case SynchronousMode::Extra:
        return SyncMode::Full;
    }
    return std::nullopt;
  }
  [[nodiscard]] std::optional<SyncMode> WalCheckpointSyncMode() const noexcept {
    return DatabaseSyncMode();
  }
  void DeleteInactiveRollbackJournalIfPresent();
  void InvalidateWalSnapshotCache() noexcept {
    wal_snapshot_valid_ = false;
    wal_cached_header_.reset();
    wal_cached_page_count_ = 0U;
  }
  void InvalidateRollbackSnapshotCache() noexcept {
    rollback_snapshot_valid_ = false;
    rollback_cached_header_.reset();
    rollback_cached_database_size_ = 0U;
    rollback_cached_page_count_ = 0U;
  }
  [[nodiscard]] Status MaintainCachePressure();
  [[nodiscard]] Status EnsureJournalTransaction();
  [[nodiscard]] Status PreparePageWrite(PageNumber page_number, PageCache::Pin& target,
                                        std::uint32_t logical_page_count);
  [[nodiscard]] Status CaptureSector(PageNumber page_number, PageCache::Pin& target,
                                     std::uint32_t logical_page_count);
  [[nodiscard]] Status EnsureExclusiveLock();
  [[nodiscard]] Status ResizeDatabaseFile(std::uint32_t page_count);
  [[nodiscard]] Status SyncJournalForWriteback();
  [[nodiscard]] Status SpillPage(PageNumber page_number);
  [[nodiscard]] Status UpdateChangeCounter();
  [[nodiscard]] Status FlushDirtyPages();
  [[nodiscard]] Status CompleteWriteCleanup(WriteCompletion completion);
  [[nodiscard]] Status RefreshCurrentHeader();
  [[nodiscard]] Status EnterError(Error error);
  [[nodiscard]] Status StoredError() const;
  void AdvanceWriteTransactionGeneration() noexcept;
  void ResetWriteState() noexcept;
  [[nodiscard]] bool memory_ephemeral() const noexcept {
    return storage_mode_ == StorageMode::Ephemeral && file_ == nullptr;
  }

  Vfs* vfs_;
  std::string path_;
  std::string journal_path_;
  std::string wal_path_;
  std::unique_ptr<File> file_;
  PagerOptions options_;
  StorageMode storage_mode_;
  std::optional<FileProperties> file_properties_;
  std::unique_ptr<RollbackJournal> rollback_journal_;
  ByteCount journal_sector_size_;
  std::unique_ptr<Wal> wal_;
  std::vector<WalSavepointRecord> wal_savepoints_;
  std::vector<ConcurrentSavepointRecord> concurrent_savepoints_;
  std::optional<PageBitvec> concurrent_touched_pages_;
  std::uint32_t concurrent_snapshot_page_count_ = 0;
  std::uint64_t next_wal_savepoint_id_ = 1U;
  std::uint32_t wal_auto_checkpoint_frames_ = 1000U;
  bool wal_needs_auto_checkpoint_ = false;
  bool switching_to_wal_ = false;
  bool concurrent_tracking_ = false;
  bool wal_concurrent_write_ = false;
  bool concurrent_read_page1_ = false;
  bool concurrent_wrote_page1_ = false;
  std::unique_ptr<PageCache> cache_;
  ByteBuffer page_scratch_;
  std::unique_ptr<JournalTransaction> journal_transaction_;
  std::optional<PageBitvec> page_content_required_;
  std::optional<std::array<std::byte, 16>> last_change_token_;
  std::optional<DatabaseHeader> current_header_;
  std::optional<DatabaseHeader> exclusive_cached_header_;
  std::optional<DatabaseHeader> wal_cached_header_;
  std::optional<DatabaseHeader> rollback_cached_header_;
  std::array<std::byte, 100> rollback_cached_header_bytes_{};
  std::optional<DatabaseHeader> transaction_start_header_;
  std::optional<std::array<std::byte, 16>> transaction_start_change_token_;
  std::uint64_t rollback_cached_database_size_ = 0;
  std::uint32_t current_page_count_ = 0;
  std::uint32_t exclusive_cached_page_count_ = 0;
  std::uint32_t wal_cached_page_count_ = 0;
  std::uint32_t rollback_cached_page_count_ = 0;
  std::uint32_t cached_locking_page_ = 0;
  std::uint32_t transaction_start_page_count_ = 0;
  // Native write-attempt extent estimate; a failed write may overestimate.
  std::uint32_t database_file_page_count_ = 0;
  std::uint64_t id_ = 0;
  std::uint64_t data_version_ = 0;
  std::uint64_t write_transaction_generation_ = 0;
  PagerState state_ = PagerState::Open;
  JournalMode rollback_mode_ = JournalMode::Delete;
  std::uint8_t synchronous_level_ = static_cast<std::uint8_t>(SynchronousMode::Full);
  DatabaseLock database_lock_ = DatabaseLock::None;
  WriteCompletion completion_ = WriteCompletion::None;
  std::optional<ErrorCode> persistent_error_;
  std::optional<ErrorCode> write_coordinator_failure_;
  bool has_seen_snapshot_ = false;
  bool transaction_modified_ = false;
  bool image_size_changed_ = false;
  bool change_counter_updated_ = false;
  bool final_image_ = false;
  bool journal_finalized_ = false;
  std::shared_ptr<pager_internal::PagerLifetime> lifetime_token_;
  BusyHandler busy_handler_;
  // Non-owning pointer to session-owned interrupt flag; cleared before destruction.
  const std::atomic<bool>* interrupt_flag_ = nullptr;
  bool write_coordinator_claimed_ = false;
  bool write_attempt_sealed_ = false;
  bool exclusive_snapshot_valid_ = false;
  bool wal_snapshot_valid_ = false;
  bool rollback_snapshot_valid_ = false;
  bool wal_main_db_nonempty_ = false;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_PAGER_PAGER_HPP_
