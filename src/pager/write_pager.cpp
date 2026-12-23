#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"

namespace modern_sqlite {
namespace {

constexpr std::uint64_t kPendingByte = 0x40000000ULL;
constexpr std::uint32_t kSqliteVersion = 3'054'000;

[[nodiscard]] std::uint32_t LockingPage(ByteCount page_size) noexcept {
  return static_cast<std::uint32_t>((kPendingByte / static_cast<std::uint64_t>(page_size.value())) +
                                    1U);
}

[[nodiscard]] Result<FileOffset> PageOffset(PageNumber page_number, ByteCount page_size) {
  const auto page_index = static_cast<std::uint64_t>(page_number.value() - 1U);
  const auto size = static_cast<std::uint64_t>(page_size.value());
  if (page_index > std::numeric_limits<std::uint64_t>::max() / size) {
    return std::unexpected(Error::TooLarge("database page offset is not representable"));
  }
  return FileOffset{page_index * size};
}

[[nodiscard]] Result<FileSize> DatabaseSize(std::uint32_t page_count, ByteCount page_size) {
  const auto count = static_cast<std::uint64_t>(page_count);
  const auto size = static_cast<std::uint64_t>(page_size.value());
  if (count > std::numeric_limits<std::uint64_t>::max() / size) {
    return std::unexpected(Error::TooLarge("database file size is not representable"));
  }
  return FileSize{count * size};
}

}  // namespace

class Pager::RecoveryTarget final : public JournalRecoveryTarget {
 public:
  RecoveryTarget(Pager& pager, bool write_database) noexcept
      : pager_(&pager), write_database_(write_database) {}

  [[nodiscard]] Status PreparePlayback(JournalPlaybackInfo info) override {
    info_ = info;
    if (pager_->cache_ != nullptr && pager_->cache_->pin_count() != 0) {
      return std::unexpected(Error::Busy("journal playback cannot replace pinned pages"));
    }

    if (info.kind == JournalPlaybackKind::SavepointRollback) {
      if (pager_->cache_ == nullptr || pager_->cache_->page_size() != info.page_size) {
        return std::unexpected(
            Error::Internal("savepoint playback page size does not match the pager cache"));
      }
      return {};
    }

    if (pager_->cache_ == nullptr || pager_->cache_->page_size() != info.page_size) {
      return pager_->SetPageSize(info.page_size);
    }
    return pager_->cache_->Clear();
  }

  [[nodiscard]] Status ResizeDatabase(std::uint32_t page_count) override {
    if (!info_.has_value()) {
      return std::unexpected(Error::Internal("recovery target resize requires playback metadata"));
    }
    const JournalPlaybackInfo info = *info_;
    if (info.kind == JournalPlaybackKind::SavepointRollback &&
        pager_->rollback_mode_ == JournalMode::Off) {
      return {};
    }
    pager_->current_page_count_ = page_count;
    if (info.kind == JournalPlaybackKind::SavepointRollback) {
      pager_->change_counter_updated_ = false;
      return pager_->cache_->DiscardAfter(page_count);
    }
    if (!write_database_) {
      return {};
    }
    if (pager_->rollback_mode_ == JournalMode::Off) {
      return {};
    }

    return pager_->ResizeDatabaseFile(page_count);
  }

  [[nodiscard]] Status RestorePage(JournalPageImage image) override {
    if (!info_.has_value()) {
      return std::unexpected(Error::Internal("recovery target restore requires playback metadata"));
    }
    const JournalPlaybackInfo info = *info_;
    if (info.kind != JournalPlaybackKind::SavepointRollback) {
      if (!image.main_journal_durability.has_value()) {
        return std::unexpected(
            Error::Internal("main-journal playback requires durability metadata"));
      }
      if (!write_database_ || *image.main_journal_durability != RollbackImageDurability::Durable) {
        return {};
      }
      return WriteDatabasePage(image);
    }
    auto found = pager_->cache_->LookupExclusive(image.page_number);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }

    std::optional<PageCache::Pin> pin;
    if (found->has_value()) {
      pin.emplace(std::move(found->value()));
    }

    const bool durable = image.main_journal_durability.has_value()
                             ? *image.main_journal_durability == RollbackImageDurability::Durable
                             : !pin.has_value() || !pin->needs_sync();
    if (write_database_ && durable) {
      auto written = WriteDatabasePage(image);
      if (!written.has_value()) {
        return written;
      }
    } else if (!image.main_journal_durability.has_value() && !pin.has_value()) {
      auto fill = pager_->cache_->PrepareFill(image.page_number);
      if (!fill.has_value()) {
        return std::unexpected(std::move(fill.error()));
      }
      const auto copied = CopyBytes(fill->mutable_bytes(), image.bytes);
      if (!copied.has_value()) {
        return std::unexpected(Error::Internal("savepoint image does not fit its cache fill"));
      }
      auto cached = fill->Publish(true);
      if (!cached.has_value()) {
        return std::unexpected(std::move(cached.error()));
      }
      return cached->MarkDirty();
    }
    if (pin.has_value()) {
      return pager_->cache_->RestoreBytesForPager(*pin, image.bytes);
    }
    return {};
  }

  [[nodiscard]] Status SyncDatabase() override {
    if (!write_database_) {
      return {};
    }
    const std::optional<SyncMode> sync_mode = pager_->DatabaseSyncMode();
    if (!sync_mode.has_value()) {
      return {};
    }
    return pager_->file_->Sync(SyncOptions{
        .mode = *sync_mode,
        .data_only = false,
    });
  }

  [[nodiscard]] Status CompletePlayback(JournalPlaybackInfo info) override {
    if (info.kind == JournalPlaybackKind::SavepointRollback) {
      return pager_->RefreshCurrentHeader();
    }
    return {};
  }

 private:
  [[nodiscard]] Status WriteDatabasePage(JournalPageImage image) {
    if (!info_.has_value()) {
      return std::unexpected(
          Error::Internal("recovery target database write requires playback metadata"));
    }
    auto offset = PageOffset(image.page_number, info_->page_size);
    if (!offset.has_value()) {
      return std::unexpected(std::move(offset.error()));
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::PagesWritten, 1U);
    auto written = pager_->file_->WriteAt(image.bytes, *offset);
    pager_->database_file_page_count_ =
        std::max(pager_->database_file_page_count_, image.page_number.value());
    if (!written.has_value()) {
      return std::unexpected(std::move(written.error()));
    }
    return {};
  }

  Pager* pager_;
  bool write_database_;
  std::optional<JournalPlaybackInfo> info_;
};

Status Pager::BeginWrite() {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (!writable()) {
    return std::unexpected(Error::Make(ErrorCode::ReadOnly, "pager was not opened for writing"));
  }
  if (state_ != PagerState::Reader) {
    return std::unexpected(Error::Misuse("write transaction requires reader state"));
  }
  if (IsInterrupted()) {
    return std::unexpected(
        Error::Make(ErrorCode::Interrupted, "write transaction was interrupted"));
  }
  if (!current_header_.has_value() && exclusive_snapshot_valid_) {
    current_header_ = exclusive_cached_header_;
  }
  if (!current_header_.has_value() && wal_snapshot_valid_) {
    current_header_ = wal_cached_header_;
  }
  if (current_header_.has_value()) {
    const bool rollback_ok = wal_ == nullptr && current_header_->write_version() == 1U &&
                             current_header_->read_version() == 1U;
    const bool wal_ok = wal_ != nullptr && current_header_->write_version() == 2U &&
                        current_header_->read_version() == 2U;
    if (!rollback_ok && !wal_ok) {
      return std::unexpected(
          Error::Protocol("database format does not permit writes in current mode"));
    }
  }

  exclusive_snapshot_valid_ = false;
  wal_snapshot_valid_ = false;
  InvalidateRollbackSnapshotCache();
  if (wal_ != nullptr) {
    auto wal_write = wal_->BeginWriteTransaction();
    if (!wal_write.has_value()) {
      return wal_write;
    }
    wal_savepoints_.clear();
  } else if (storage_mode_ != StorageMode::Ephemeral) {
    if (options_.exclusive_in_memory && database_lock_ == DatabaseLock::None) {
      auto shared = file_->Lock(DatabaseLock::Shared);
      SyncDatabaseLock();
      if (!shared.has_value()) {
        return std::unexpected(std::move(shared.error()));
      }
      database_lock_ = DatabaseLock::Shared;
    }
    auto locked = file_->Lock(DatabaseLock::Reserved);
    SyncDatabaseLock();
    if (!locked.has_value()) {
      return std::unexpected(std::move(locked.error()));
    }
    database_lock_ = DatabaseLock::Reserved;
  }
  transaction_start_header_ = current_header_;
  transaction_start_change_token_ = last_change_token_;
  transaction_start_page_count_ = current_page_count_;
  database_file_page_count_ = current_page_count_;
  transaction_modified_ = false;
  image_size_changed_ = false;
  change_counter_updated_ = false;
  final_image_ = false;
  journal_finalized_ = false;
  completion_ = WriteCompletion::None;
  AdvanceWriteTransactionGeneration();
  write_coordinator_claimed_ = false;
  write_coordinator_failure_.reset();
  write_attempt_sealed_ = false;
  page_content_required_.reset();
  state_ = PagerState::WriterLocked;
  return {};
}

Status Pager::BeginConcurrentWrite() {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (!writable()) {
    return std::unexpected(Error::Make(ErrorCode::ReadOnly, "pager was not opened for writing"));
  }
  if (state_ != PagerState::Reader) {
    return std::unexpected(Error::Misuse("concurrent write transaction requires reader state"));
  }
  if (IsInterrupted()) {
    return std::unexpected(
        Error::Make(ErrorCode::Interrupted, "write transaction was interrupted"));
  }
  if (!current_header_.has_value() && exclusive_snapshot_valid_) {
    current_header_ = exclusive_cached_header_;
  }
  if (!current_header_.has_value() && wal_snapshot_valid_) {
    current_header_ = wal_cached_header_;
  }
  // Empty databases, non-WAL databases, read-only heap-shm WALs, or snapshots that were not
  // armed with a WAL read-mark slot (1..4) serialize via BeginWrite().
  if (wal_ == nullptr || current_page_count_ == 0U || wal_->heap_shm_mode() ||
      !concurrent_tracking_ || !wal_->holds_wal_read_mark_slot() ||
      !concurrent_touched_pages_.has_value()) {
    DisarmConcurrentTransaction();
    return BeginWrite();
  }
  if (current_header_.has_value() &&
      (current_header_->write_version() != 2U || current_header_->read_version() != 2U)) {
    return std::unexpected(
        Error::Protocol("database format does not permit writes in current mode"));
  }

  exclusive_snapshot_valid_ = false;
  wal_snapshot_valid_ = false;
  InvalidateRollbackSnapshotCache();
  wal_savepoints_.clear();
  concurrent_savepoints_.clear();
  wal_concurrent_write_ = true;
  transaction_start_header_ = current_header_;
  transaction_start_change_token_ = last_change_token_;
  transaction_start_page_count_ = current_page_count_;
  database_file_page_count_ = current_page_count_;
  transaction_modified_ = false;
  image_size_changed_ = false;
  change_counter_updated_ = false;
  final_image_ = false;
  journal_finalized_ = false;
  completion_ = WriteCompletion::None;
  AdvanceWriteTransactionGeneration();
  write_coordinator_claimed_ = false;
  write_coordinator_failure_.reset();
  write_attempt_sealed_ = false;
  page_content_required_.reset();
  state_ = PagerState::WriterLocked;
  return {};
}

Status Pager::ClaimWriteCoordinator() {
  try {
    if (state_ == PagerState::Error) {
      return StoredError();
    }
    if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
      return std::unexpected(
          Error::Misuse("write coordinator claim requires a mutable write transaction"));
    }
    if (const auto failure = write_failure_code(); failure.has_value()) {
      return std::unexpected(
          Error::Make(*failure, "write coordinator claim requires transaction rollback"));
    }
    if (write_coordinator_claimed_) {
      return std::unexpected(Error::Locked("the write transaction already has a coordinator"));
    }
    if (write_attempt_sealed_) {
      return std::unexpected(
          Error::Misuse("write coordinator claim requires commit or rollback cleanup"));
    }
    write_coordinator_claimed_ = true;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WritePagePin> Pager::WritePage(PageNumber page_number) {
  try {
    if (state_ == PagerState::WriterCacheModified && !write_attempt_sealed_ && !final_image_ &&
        !write_failure_code().has_value() && page_number.value() != 0U &&
        page_number.value() <= current_page_count_ && page_number.value() != cached_locking_page_ &&
        cached_locking_page_ != 0U && cache_ != nullptr &&
        journal_sector_size_.value() <= page_size().value() &&
        (memory_ephemeral() || cache_->page_count() <= cache_->capacity_pages())) {
      std::optional<PageCache::Pin> pin = cache_->TryLookupExclusiveFast(page_number);
      if (!pin.has_value()) {
        auto acquired = AcquirePage(page_number, true);
        if (!acquired.has_value()) {
          return std::unexpected(std::move(acquired.error()));
        }
        pin.emplace(std::move(*acquired));
      }
      if (!wal_concurrent_write_ && pin->frame().dirty() &&
          (storage_mode_ == StorageMode::Ephemeral || wal_ != nullptr ||
           (journal_transaction_ != nullptr && !journal_transaction_->NeedsCapture(page_number) &&
            (pin->needs_sync() || !(page_number.value() > transaction_start_page_count_ &&
                                    !journal_transaction_->journal_ever_synced()))))) {
        auto dirty = pin->MarkDirty();
        if (!dirty.has_value()) {
          return std::unexpected(std::move(dirty.error()));
        }
        transaction_modified_ = true;
        return WritePagePin{std::move(*pin)};
      }
      auto prepared = PreparePageWrite(page_number, *pin, current_page_count_);
      if (!prepared.has_value()) {
        return std::unexpected(std::move(prepared.error()));
      }
      auto dirty = pin->MarkDirty();
      if (!dirty.has_value()) {
        return std::unexpected(std::move(dirty.error()));
      }
      transaction_modified_ = true;
      return WritePagePin{std::move(*pin)};
    }
    if (state_ == PagerState::Error) {
      return std::unexpected(StoredError().error());
    }
    if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
      return std::unexpected(Error::Misuse("writable page requires an active write transaction"));
    }
    if (const auto failure = write_failure_code(); failure.has_value()) {
      return std::unexpected(Error::Make(*failure, "writable page requires transaction rollback"));
    }
    if (write_attempt_sealed_) {
      return std::unexpected(Error::Misuse("writable page requires commit or rollback cleanup"));
    }
    if (final_image_) {
      return std::unexpected(
          Error::Misuse("logical truncation has finalized the transaction image"));
    }

    auto valid = ValidatePageNumber(page_number);
    if (!valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
    auto pressure = MaintainCachePressure();
    if (!pressure.has_value()) {
      return std::unexpected(std::move(pressure.error()));
    }
    auto pin = AcquirePage(page_number, true);
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    auto prepared = PreparePageWrite(page_number, *pin, current_page_count_);
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    auto dirty = pin->MarkDirty();
    if (!dirty.has_value()) {
      return std::unexpected(std::move(dirty.error()));
    }

    transaction_modified_ = true;
    if (state_ == PagerState::WriterLocked) {
      state_ = PagerState::WriterCacheModified;
    }
    return WritePagePin{std::move(*pin)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WritePagePin> Pager::WritePage(ReadPagePin&& read_pin) {
  try {
    if (state_ == PagerState::Error) {
      return std::unexpected(StoredError().error());
    }
    if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
      return std::unexpected(Error::Misuse("writable page requires an active write transaction"));
    }
    if (const auto failure = write_failure_code(); failure.has_value()) {
      return std::unexpected(Error::Make(*failure, "writable page requires transaction rollback"));
    }
    if (write_attempt_sealed_) {
      return std::unexpected(Error::Misuse("writable page requires commit or rollback cleanup"));
    }
    if (final_image_) {
      return std::unexpected(
          Error::Misuse("logical truncation has finalized the transaction image"));
    }

    PageCache::Pin pin = std::move(read_pin.pin_);
    if (!cache_->OwnsPinForPager(pin)) {
      return std::unexpected(Error::Misuse("page promotion requires a pin from this pager"));
    }
    const PageNumber page_number = pin.frame().page_number();
    if (!wal_concurrent_write_ && state_ == PagerState::WriterCacheModified &&
        pin.frame().dirty() && journal_sector_size_.value() <= page_size().value() &&
        (storage_mode_ == StorageMode::Ephemeral || wal_ != nullptr ||
         (journal_transaction_ != nullptr && !journal_transaction_->NeedsCapture(page_number) &&
          (pin.needs_sync() || !(page_number.value() > transaction_start_page_count_ &&
                                 !journal_transaction_->journal_ever_synced()))))) {
      auto promoted = cache_->PromoteExclusiveForPager(pin);
      if (!promoted.has_value()) {
        return std::unexpected(std::move(promoted.error()));
      }
      auto dirty = pin.MarkDirty();
      if (!dirty.has_value()) {
        return std::unexpected(std::move(dirty.error()));
      }
      transaction_modified_ = true;
      return WritePagePin{std::move(pin)};
    }
    auto valid = ValidatePageNumber(page_number);
    if (!valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
    auto pressure = MaintainCachePressure();
    if (!pressure.has_value()) {
      return std::unexpected(std::move(pressure.error()));
    }

    auto promoted = cache_->PromoteExclusiveForPager(pin);
    if (!promoted.has_value()) {
      return std::unexpected(std::move(promoted.error()));
    }
    auto prepared = PreparePageWrite(page_number, pin, current_page_count_);
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    auto dirty = pin.MarkDirty();
    if (!dirty.has_value()) {
      return std::unexpected(std::move(dirty.error()));
    }

    transaction_modified_ = true;
    if (state_ == PagerState::WriterLocked) {
      state_ = PagerState::WriterCacheModified;
    }
    return WritePagePin{std::move(pin)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<ReadPagePin> Pager::ReadPage(WritePagePin&& write_pin) {
  try {
    if (state_ == PagerState::Error) {
      return std::unexpected(StoredError().error());
    }
    if (!in_read_transaction()) {
      return std::unexpected(Error::Misuse("page demotion requires an active read transaction"));
    }
    PageCache::Pin pin = std::move(write_pin.pin_);
    if (cache_ == nullptr || !cache_->OwnsPinForPager(pin)) {
      return std::unexpected(Error::Misuse("page demotion requires a pin from this pager"));
    }
    auto demoted = cache_->DemoteExclusiveForPager(pin);
    if (!demoted.has_value()) {
      return std::unexpected(std::move(demoted.error()));
    }
    return ReadPagePin{std::move(pin)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

MutableByteView Pager::TryBorrowAlreadyWritableBytes(const ReadPagePin& read_pin,
                                                     bool preserve_header_hint) noexcept {
  if (wal_concurrent_write_ ||
      (state_ != PagerState::WriterCacheModified && state_ != PagerState::WriterDatabaseModified) ||
      write_attempt_sealed_ || final_image_ || write_failure_code().has_value() ||
      cache_ == nullptr || journal_sector_size_.value() > page_size().value() ||
      !cache_->OwnsPinForPager(read_pin.pin_) || !read_pin.pin_.sole() ||
      !read_pin.frame().dirty() || read_pin.pin_.dont_write()) {
    return {};
  }
  const PageNumber page_number = read_pin.frame().page_number();
  const bool capture_clear =
      storage_mode_ == StorageMode::Ephemeral || wal_ != nullptr ||
      (journal_transaction_ != nullptr &&
       (journal_transaction_->savepoint_count() == 0U ||
        !journal_transaction_->NeedsCapture(page_number)) &&
       (read_pin.pin_.needs_sync() || !(page_number.value() > transaction_start_page_count_ &&
                                        !journal_transaction_->journal_ever_synced())));
  if (!capture_clear) {
    return {};
  }
  const MutableByteView writable =
      read_pin.pin_.MutableBytesForSoleDirtyPager(preserve_header_hint);
  if (!writable.empty()) {
    transaction_modified_ = true;
  }
  return writable;
}

MutableByteView Pager::TryBorrowUnpinnedWritableBytes(
    PageNumber page_number, UnpinnedWritableHintPolicy hint_policy) noexcept {
  const std::uint32_t pg = page_number.value();
  const bool wal_or_ephemeral = (storage_mode_ == StorageMode::Ephemeral || wal_ != nullptr);
  const bool valid_state = state_ == PagerState::WriterCacheModified ||
                           state_ == PagerState::WriterDatabaseModified ||
                           (wal_or_ephemeral && state_ == PagerState::WriterLocked);
  if (wal_concurrent_write_ || !valid_state || write_attempt_sealed_ || final_image_ ||
      write_failure_code().has_value() || cache_ == nullptr || pg == 0U ||
      pg > current_page_count_ || pg == cached_locking_page_ || cached_locking_page_ == 0U ||
      journal_sector_size_.value() > page_size().value()) {
    return {};
  }
  bool require_needs_sync = false;
  if (!wal_or_ephemeral) {
    if (journal_transaction_ == nullptr || (journal_transaction_->savepoint_count() != 0U &&
                                            journal_transaction_->NeedsCapture(page_number))) {
      return {};
    }
    require_needs_sync =
        pg > transaction_start_page_count_ && !journal_transaction_->journal_ever_synced();
  }
  const bool allow_clean_to_dirty =
      wal_or_ephemeral && (memory_ephemeral() || cache_->page_count() <= cache_->capacity_pages());
  const bool preserve_header = hint_policy == UnpinnedWritableHintPolicy::PreserveHeader ||
                               hint_policy == UnpinnedWritableHintPolicy::PreserveHeaderAndPivot;
  const bool preserve_pivot = hint_policy == UnpinnedWritableHintPolicy::PreserveHeaderAndPivot ||
                              hint_policy == UnpinnedWritableHintPolicy::PreservePivotOnly;
  const MutableByteView writable = cache_->TryBorrowUnpinnedDirtyBytes(
      page_number, PageCache::UnpinnedDirtyBorrowOptions{
                       .preserve_header_hint = preserve_header,
                       .preserve_pivot_hint = preserve_pivot,
                       .require_needs_sync = require_needs_sync,
                       .allow_clean_to_dirty = allow_clean_to_dirty,
                   });
  if (!writable.empty()) {
    transaction_modified_ = true;
    if (state_ == PagerState::WriterLocked) {
      state_ = PagerState::WriterCacheModified;
    }
  }
  return writable;
}

Status Pager::WritePage(WritePagePin& write_pin) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
    return std::unexpected(Error::Misuse("writable page requires an active write transaction"));
  }
  if (const auto failure = write_failure_code(); failure.has_value()) {
    return std::unexpected(Error::Make(*failure, "writable page requires transaction rollback"));
  }
  if (write_attempt_sealed_ || final_image_) {
    return std::unexpected(Error::Misuse("writable page requires a mutable transaction image"));
  }
  if (!cache_->OwnsPinForPager(write_pin.pin_) || !write_pin.pin_.exclusive() ||
      !write_pin.frame().dirty()) {
    return std::unexpected(
        Error::Misuse("writable page reauthorization requires a dirty exclusive pin"));
  }
  if (write_pin.writable()) {
    return {};
  }

  const PageNumber page_number = write_pin.frame().page_number();
  auto valid = ValidatePageNumber(page_number);
  if (!valid.has_value()) {
    return valid;
  }
  auto prepared = PreparePageWrite(page_number, write_pin.pin_, current_page_count_);
  if (!prepared.has_value()) {
    return prepared;
  }
  auto dirty = write_pin.pin_.MarkDirty();
  if (!dirty.has_value()) {
    return dirty;
  }
  transaction_modified_ = true;
  if (state_ == PagerState::WriterLocked) {
    state_ = PagerState::WriterCacheModified;
  }
  return {};
}

Status Pager::MarkPageDontWrite(WritePagePin& write_pin) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished || write_attempt_sealed_ ||
      final_image_) {
    return std::unexpected(
        Error::Misuse("DONT_WRITE requires an active mutable write transaction"));
  }
  if (const auto failure = write_failure_code(); failure.has_value()) {
    return std::unexpected(Error::Make(*failure, "DONT_WRITE requires transaction rollback"));
  }
  if (!cache_->OwnsPinForPager(write_pin.pin_) || !write_pin.pin_.exclusive() ||
      !write_pin.frame().dirty()) {
    return std::unexpected(Error::Misuse("DONT_WRITE requires a dirty exclusive pin"));
  }
  if (storage_mode_ == StorageMode::Ephemeral || wal_ != nullptr) {
    return {};
  }
  if (journal_transaction_ == nullptr) {
    return std::unexpected(Error::Internal("DONT_WRITE requires an active rollback journal"));
  }
  if (journal_transaction_->savepoint_count() != 0U) {
    return {};
  }
  return write_pin.pin_.MarkDontWrite();
}

Status Pager::MarkPageDontWrite(PageNumber page_number) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished || write_attempt_sealed_ ||
      final_image_) {
    return std::unexpected(
        Error::Misuse("DONT_WRITE requires an active mutable write transaction"));
  }
  if (const auto failure = write_failure_code(); failure.has_value()) {
    return std::unexpected(Error::Make(*failure, "DONT_WRITE requires transaction rollback"));
  }
  auto valid = ValidatePageNumber(page_number);
  if (!valid.has_value()) {
    return valid;
  }
  if (storage_mode_ == StorageMode::Ephemeral || wal_ != nullptr) {
    return {};
  }
  if (journal_transaction_ == nullptr) {
    return std::unexpected(Error::Internal("DONT_WRITE requires an active rollback journal"));
  }
  if (journal_transaction_->savepoint_count() != 0U) {
    return {};
  }
  static_cast<void>(cache_->MarkDontWriteForPager(page_number));
  return {};
}

Result<std::uint32_t> Pager::IncrementSchemaCookie() {
  if (current_page_count_ == 0U) {
    return std::unexpected(
        Error::Misuse("schema cookie increment requires an initialized database"));
  }
  auto page_one = WritePage(PageNumber{1});
  if (!page_one.has_value()) {
    return std::unexpected(std::move(page_one.error()));
  }
  auto bytes = page_one->mutable_bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  constexpr std::size_t kSchemaCookieOffset = 40U;
  if (bytes->size() < kSchemaCookieOffset + sizeof(std::uint32_t)) {
    return std::unexpected(
        Error::Make(ErrorCode::Corruption, "database page 1 is too small for the schema cookie"));
  }
  const auto encoded = std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes->data() + kSchemaCookieOffset, sizeof(std::uint32_t)};
  const std::uint32_t next = LoadBigEndian<std::uint32_t>(encoded) + 1U;
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{bytes->data() + kSchemaCookieOffset,
                                                  sizeof(std::uint32_t)},
      next);
  auto parsed = ParseDatabaseHeader(*bytes);
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  current_header_ = *parsed;
  return next;
}

Status Pager::WriteHeaderField32(HeaderField32Offset field, std::uint32_t value) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (current_page_count_ == 0U) {
    return std::unexpected(
        Error::Misuse("database header update requires an initialized database"));
  }
  auto page_one = WritePage(PageNumber{1});
  if (!page_one.has_value()) {
    return std::unexpected(std::move(page_one.error()));
  }
  auto bytes = page_one->mutable_bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  const auto offset = static_cast<std::size_t>(field);
  if (bytes->size() < offset + sizeof(std::uint32_t)) {
    return std::unexpected(
        Error::Make(ErrorCode::Corruption, "database page 1 is too small for header field"));
  }
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{bytes->data() + offset, sizeof(std::uint32_t)},
      value);
  auto parsed = ParseDatabaseHeader(*bytes);
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  current_header_ = *parsed;
  return {};
}

Status Pager::SetSchemaCookie(std::uint32_t cookie) {
  return WriteHeaderField32(HeaderField32Offset::SchemaCookie, cookie);
}

Status Pager::SetUserVersion(std::uint32_t user_version) {
  return WriteHeaderField32(HeaderField32Offset::UserVersion, user_version);
}

Status Pager::SetIncrementalVacuumFlag(std::uint32_t value) {
  return WriteHeaderField32(HeaderField32Offset::IncrementalVacuum, value);
}

Status Pager::SetApplicationId(std::uint32_t application_id) {
  return WriteHeaderField32(HeaderField32Offset::ApplicationId, application_id);
}

Status Pager::EnsureMinimumSchemaFormat(std::uint32_t minimum_format) {
  if (current_page_count_ == 0U) {
    return std::unexpected(Error::Misuse("schema format update requires an initialized database"));
  }
  if (current_header_.has_value() && current_header_->schema_format() >= minimum_format) {
    return {};
  }
  auto page_one = WritePage(PageNumber{1});
  if (!page_one.has_value()) {
    return std::unexpected(std::move(page_one.error()));
  }
  auto bytes = page_one->mutable_bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  constexpr std::size_t kSchemaFormatOffset = 44U;
  if (bytes->size() < kSchemaFormatOffset + sizeof(std::uint32_t)) {
    return std::unexpected(
        Error::Make(ErrorCode::Corruption, "database page 1 is too small for the schema format"));
  }
  const auto encoded = std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes->data() + kSchemaFormatOffset, sizeof(std::uint32_t)};
  const auto current = LoadBigEndian<std::uint32_t>(encoded);
  if (current >= minimum_format) {
    return {};
  }
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{bytes->data() + kSchemaFormatOffset,
                                                  sizeof(std::uint32_t)},
      minimum_format);
  auto parsed = ParseDatabaseHeader(*bytes);
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  current_header_ = *parsed;
  return {};
}

Status Pager::PermutePageNumbers(std::span<const PageNumberRekey> pages) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
    return std::unexpected(Error::Misuse("page permutation requires an active write transaction"));
  }
  if (const auto failure = write_failure_code(); failure.has_value()) {
    return std::unexpected(Error::Make(*failure, "page permutation requires transaction rollback"));
  }
  if (write_attempt_sealed_ || final_image_) {
    return std::unexpected(Error::Misuse("page permutation requires a mutable transaction image"));
  }
  if (pages.size() > 5U) {
    return std::unexpected(Error::Misuse("page permutation supports at most five pages"));
  }
  if (pages.empty()) {
    return {};
  }

  std::array<PageNumber, 5> current{};
  std::array<PageNumber, 5> target{};
  for (std::size_t index = 0; index < pages.size(); ++index) {
    if (pages[index].pin == nullptr) {
      return std::unexpected(Error::Misuse("page permutation contains a null pin"));
    }
    const WritePagePin& pin = *pages[index].pin;
    if (!cache_->OwnsPinForPager(pin.pin_)) {
      return std::unexpected(Error::Misuse("page permutation requires pins from this pager"));
    }
    if (!pin.pin_.exclusive() || !pin.frame().dirty() || !pin.writable()) {
      return std::unexpected(Error::Misuse("page permutation requires dirty exclusive pins"));
    }
    current[index] = pin.frame().page_number();
    target[index] = pages[index].final_page;
    auto valid = ValidatePageNumber(target[index]);
    if (!valid.has_value()) {
      return valid;
    }
    for (std::size_t prior = 0; prior < index; ++prior) {
      if (current[prior] == current[index] || target[prior] == target[index]) {
        return std::unexpected(Error::Misuse("page permutation contains duplicate pages"));
      }
    }
  }
  for (std::size_t index = 0; index < pages.size(); ++index) {
    const auto targets = std::span{target}.first(pages.size());
    if (std::ranges::find(targets, current[index]) == targets.end()) {
      return std::unexpected(Error::Misuse("page permutation targets must match its source pages"));
    }
  }
  if (pages.size() == 1U) {
    return {};
  }
  bool changes_page_number = false;
  for (std::size_t index = 0; index < pages.size(); ++index) {
    if (current[index] != target[index]) {
      changes_page_number = true;
      break;
    }
  }
  if (!changes_page_number) {
    return {};
  }

  for (std::size_t index = 0; index < pages.size(); ++index) {
    auto prepared = PreparePageWrite(current[index], pages[index].pin->pin_, current_page_count_);
    if (!prepared.has_value()) {
      return prepared;
    }
  }

  std::array<PageCache::PageCacheRekey, 5> cache_rekeys{};
  for (std::size_t index = 0; index < pages.size(); ++index) {
    cache_rekeys[index] = PageCache::PageCacheRekey{
        .pin = &pages[index].pin->pin_,
        .final_page = target[index],
    };
  }
  auto moved = cache_->PermuteExclusiveForPager(std::span{cache_rekeys}.first(pages.size()));
  if (!moved.has_value()) {
    return EnterError(std::move(moved.error()));
  }
  return {};
}

Result<WritePagePin> Pager::AllocatePage() {
  try {
    if (state_ == PagerState::Error) {
      return std::unexpected(StoredError().error());
    }
    if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
      return std::unexpected(Error::Misuse("page allocation requires an active write transaction"));
    }
    if (const auto failure = write_failure_code(); failure.has_value()) {
      return std::unexpected(
          Error::Make(*failure, "page allocation requires transaction rollback"));
    }
    if (write_attempt_sealed_) {
      return std::unexpected(Error::Misuse("page allocation requires commit or rollback cleanup"));
    }
    if (final_image_) {
      return std::unexpected(
          Error::Misuse("logical truncation has finalized the transaction image"));
    }

    auto pressure = MaintainCachePressure();
    if (!pressure.has_value()) {
      return std::unexpected(std::move(pressure.error()));
    }
    if (current_page_count_ == std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(Error::TooLarge("database page-number space is exhausted"));
    }
    std::uint32_t candidate = current_page_count_ + 1U;
    if (candidate == LockingPage(page_size())) {
      if (candidate == std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(Error::TooLarge("database page-number space is exhausted"));
      }
      ++candidate;
    }
    if (memory_ephemeral() &&
        candidate > static_cast<std::uint32_t>(options_.cache_capacity_pages)) {
      return std::unexpected(Error::TooLarge("in-memory ephemeral Pager page limit exceeded"));
    }

    std::optional<Error> setup_error;
    {
      ByteBuffer bytes{page_size()};
      auto inserted = cache_->InsertExclusive(PageNumber{candidate}, std::move(bytes));
      if (!inserted.has_value()) {
        return std::unexpected(std::move(inserted.error()));
      }
      PageCache::Pin pin = std::move(*inserted);

      auto prepared = PreparePageWrite(PageNumber{candidate}, pin, candidate);
      if (!prepared.has_value()) {
        setup_error.emplace(std::move(prepared.error()));
      } else {
        Status sync_mark;
        if (storage_mode_ != StorageMode::Ephemeral && wal_ == nullptr &&
            journal_transaction_ != nullptr && candidate <= transaction_start_page_count_ &&
            journal_transaction_->main_journal_dirty() && !pin.needs_sync()) {
          sync_mark = pin.MarkNeedsSync();
        }
        if (!sync_mark.has_value()) {
          setup_error.emplace(std::move(sync_mark.error()));
        } else {
          auto dirty = pin.MarkDirty();
          if (!dirty.has_value()) {
            setup_error.emplace(std::move(dirty.error()));
          } else {
            current_page_count_ = candidate;
            transaction_modified_ = true;
            image_size_changed_ = true;
            if (state_ == PagerState::WriterLocked) {
              state_ = PagerState::WriterCacheModified;
            }
            return WritePagePin{std::move(pin)};
          }
        }
      }
    }
    auto discarded = cache_->Discard(PageNumber{candidate});
    if (!discarded.has_value()) {
      return std::unexpected(std::move(discarded.error()));
    }
    return std::unexpected(std::move(*setup_error));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status Pager::MarkPageContentRequired(PageNumber page_number) {
  auto valid = ValidatePageNumber(page_number);
  if (!valid.has_value()) {
    return valid;
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
    return std::unexpected(
        Error::Misuse("page content history requires an active write transaction"));
  }
  if (!page_content_required_.has_value()) {
    auto created = PageBitvec::Create(current_page_count_);
    if (!created.has_value()) {
      return std::unexpected(std::move(created.error()));
    }
    page_content_required_.emplace(std::move(*created));
  }
  if (page_number.value() <= page_content_required_->size()) {
    return page_content_required_->Set(page_number);
  }
  return {};
}

bool Pager::PageContentRequired(PageNumber page_number) const noexcept {
  if (!page_content_required_.has_value() || page_number.value() == 0U) {
    return false;
  }
  if (page_number.value() > page_content_required_->size()) {
    return true;
  }
  return page_content_required_->Test(page_number);
}

Status Pager::TruncateImage(std::uint32_t page_count) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
    return std::unexpected(
        Error::Misuse("logical truncation requires an active write transaction"));
  }
  if (const auto failure = write_failure_code(); failure.has_value()) {
    return std::unexpected(
        Error::Make(*failure, "logical truncation requires transaction rollback"));
  }
  if (write_attempt_sealed_) {
    return std::unexpected(Error::Misuse("logical truncation requires commit or rollback cleanup"));
  }
  if (final_image_) {
    return std::unexpected(
        Error::Misuse("logical truncation already finalized the transaction image"));
  }
  if (page_count > current_page_count_) {
    return std::unexpected(Error::Misuse("logical truncation cannot extend the database image"));
  }
  if (page_count == current_page_count_) {
    return {};
  }
  if (page_count == 0U) {
    return std::unexpected(Error::Misuse("a nonempty database cannot commit a zero-page image"));
  }
  if (cache_ == nullptr || cache_->pin_count() != 0) {
    return std::unexpected(Error::Busy("logical truncation requires all page pins to be released"));
  }

  {
    auto page_one = cache_->LookupExclusive(PageNumber{1});
    if (!page_one.has_value()) {
      return std::unexpected(std::move(page_one.error()));
    }
    if (!page_one->has_value() || !(**page_one)->dirty()) {
      return std::unexpected(Error::Misuse("logical truncation requires a dirty cached page 1"));
    }
    const ByteView bytes = (***page_one).bytes();
    const auto encoded_page_count =
        LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
            bytes.data() + 28, sizeof(std::uint32_t)});
    if (encoded_page_count != page_count) {
      return std::unexpected(
          Error::Misuse("page 1 does not contain the requested logical page count"));
    }
  }

  if (wal_concurrent_write_) {
    const std::uint32_t locking_page = LockingPage(page_size());
    for (std::uint32_t p = page_count + 1U; p <= current_page_count_; ++p) {
      if (p == locking_page) {
        continue;
      }
      if (auto recorded = RecordConcurrentTouch(PageNumber{p}, true); !recorded.has_value()) {
        return recorded;
      }
    }
  }

  auto discarded = cache_->DiscardAfter(page_count);
  if (!discarded.has_value()) {
    return discarded;
  }
  current_page_count_ = page_count;
  transaction_modified_ = true;
  image_size_changed_ = true;
  final_image_ = true;
  if (state_ == PagerState::WriterLocked) {
    state_ = PagerState::WriterCacheModified;
  }
  return {};
}

Status Pager::ShrinkPageCount(std::uint32_t page_count) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
    return std::unexpected(Error::Misuse("page-count shrink requires an active write transaction"));
  }
  if (const auto failure = write_failure_code(); failure.has_value()) {
    return std::unexpected(
        Error::Make(*failure, "page-count shrink requires transaction rollback"));
  }
  if (write_attempt_sealed_ || final_image_) {
    return std::unexpected(Error::Misuse("page-count shrink requires a mutable write transaction"));
  }
  if (page_count > current_page_count_) {
    return std::unexpected(Error::Misuse("page-count shrink cannot extend the database image"));
  }
  if (page_count == current_page_count_) {
    return {};
  }
  if (page_count == 0U || page_count == LockingPage(page_size())) {
    return std::unexpected(Error::Misuse("page-count shrink target is invalid"));
  }
  if (cache_ == nullptr || cache_->pin_count() != 0U) {
    return std::unexpected(Error::Busy("page-count shrink requires all page pins to be released"));
  }

  std::optional<DatabaseHeader> updated_header;
  {
    auto page_one = cache_->LookupExclusive(PageNumber{1});
    if (!page_one.has_value()) {
      return std::unexpected(std::move(page_one.error()));
    }
    if (!page_one->has_value() || !(**page_one)->dirty()) {
      return std::unexpected(Error::Misuse("page-count shrink requires a dirty cached page 1"));
    }
    const ByteView bytes = (***page_one).bytes();
    const auto encoded_page_count =
        LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
            bytes.data() + 28, sizeof(std::uint32_t)});
    if (encoded_page_count != page_count) {
      return std::unexpected(
          Error::Misuse("page 1 does not contain the requested logical page count"));
    }
    auto parsed = ParseDatabaseHeader(bytes);
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    updated_header = *parsed;
  }

  if (storage_mode_ != StorageMode::Ephemeral && wal_ == nullptr) {
    auto journal = EnsureJournalTransaction();
    if (!journal.has_value()) {
      return journal;
    }
    const std::uint32_t locking_page = LockingPage(page_size());
    for (std::uint32_t p = page_count + 1U; p <= current_page_count_; ++p) {
      if (p == locking_page) {
        continue;
      }
      if (!journal_transaction_->NeedsCapture(PageNumber{p})) {
        continue;
      }
      auto pin = AcquirePage(PageNumber{p}, true);
      if (!pin.has_value()) {
        return std::unexpected(std::move(pin.error()));
      }
      auto prepared = PreparePageWrite(PageNumber{p}, *pin, current_page_count_);
      if (!prepared.has_value()) {
        return prepared;
      }
    }
  } else if (wal_concurrent_write_) {
    const std::uint32_t locking_page = LockingPage(page_size());
    for (std::uint32_t p = page_count + 1U; p <= current_page_count_; ++p) {
      if (p == locking_page) {
        continue;
      }
      if (auto recorded = RecordConcurrentTouch(PageNumber{p}, true); !recorded.has_value()) {
        return recorded;
      }
      if (!concurrent_savepoints_.empty()) {
        auto found = cache_->LookupExclusive(PageNumber{p});
        if (!found.has_value()) {
          return std::unexpected(std::move(found.error()));
        }
        if (found->has_value() && (**found)->dirty()) {
          auto cap = CaptureConcurrentSavepointPage(PageNumber{p}, (**found).frame());
          if (!cap.has_value()) {
            return cap;
          }
        }
      }
    }
  }

  auto discarded = cache_->DiscardAfter(page_count);
  if (!discarded.has_value()) {
    return discarded;
  }
  current_page_count_ = page_count;
  current_header_ = *updated_header;
  transaction_modified_ = true;
  image_size_changed_ = true;
  if (state_ == PagerState::WriterLocked) {
    state_ = PagerState::WriterCacheModified;
  }
  return {};
}

Status Pager::ReplaceDatabaseImage(std::span<const ByteView> pages) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
    return std::unexpected(Error::Misuse("image replacement requires an active write transaction"));
  }
  if (const auto failure = write_failure_code(); failure.has_value()) {
    return std::unexpected(
        Error::Make(*failure, "image replacement requires transaction rollback"));
  }
  if (write_attempt_sealed_ || final_image_) {
    return std::unexpected(Error::Misuse("image replacement requires a mutable write transaction"));
  }
  if (pages.empty() || pages.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(Error::Misuse("image replacement requires at least one page"));
  }
  const std::size_t expected_size = page_size().value();
  for (const ByteView& page : pages) {
    if (page.size() != expected_size) {
      return std::unexpected(Error::Misuse("replacement page size does not match target pager"));
    }
  }
  const auto target_pages = static_cast<std::uint32_t>(pages.size());
  const std::uint32_t locking_page = LockingPage(page_size());
  if (target_pages == locking_page) {
    return std::unexpected(
        Error::Misuse("replacement page count cannot end on the pending-byte locking page"));
  }
  const std::uint32_t old_change_counter =
      current_header_.has_value() ? current_header_->file_change_counter() : 0U;
  const std::uint32_t old_schema_cookie =
      current_header_.has_value() ? current_header_->schema_cookie() : 0U;
  const std::byte version_byte = wal_ != nullptr ? std::byte{2} : std::byte{1};
  const auto patch_page_one = [&](MutableByteView dst) -> Status {
    if (dst.size() < 100U) {
      return std::unexpected(Error::Make(ErrorCode::Corruption, "replacement page 1 is too small"));
    }
    dst[18] = version_byte;
    dst[19] = version_byte;
    // Restore the target DB's pre-replacement file_change_counter so UpdateChangeCounter() on
    // commit strictly advances old_change_counter + 1 (preventing stale cache hits in concurrent
    // connections when the staging/source image had a lower change counter).
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, sizeof(std::uint32_t)>{dst.data() + 24, sizeof(std::uint32_t)},
        old_change_counter);
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, sizeof(std::uint32_t)>{dst.data() + 28, sizeof(std::uint32_t)},
        target_pages);
    StoreBigEndian<std::uint32_t>(
        std::span<std::byte, sizeof(std::uint32_t)>{dst.data() + 40, sizeof(std::uint32_t)},
        old_schema_cookie + 1U);
    auto parsed = ParseDatabaseHeader(dst);
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    current_header_ = *parsed;
    return {};
  };

  for (std::uint32_t p = 1U; p <= target_pages; ++p) {
    if (p == locking_page) {
      // Never write to SQLite's pending-byte locking page (databases >= 1 GiB).
      continue;
    }
    auto pin = p <= current_page_count_ ? WritePage(PageNumber{p}) : AllocatePage();
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    auto dst = pin->mutable_bytes();
    if (!dst.has_value()) {
      return std::unexpected(std::move(dst.error()));
    }
    std::memcpy(dst->data(), pages[p - 1U].data(), expected_size);
    if (p == 1U) {
      if (auto patched = patch_page_one(*dst); !patched.has_value()) {
        return patched;
      }
    }
  }
  const bool need_page_one_redirty =
      target_pages < current_page_count_ ||
      (wal_ != nullptr && !cache_->IsPageDirtyForPager(PageNumber{1U}));
  if (need_page_one_redirty) {
    // Re-dirty page 1 if shrinking or if cache eviction spilled page 1 mid-loop in WAL mode, so
    // Commit()/CommitWal() always runs UpdateChangeCounter() and advances old_change_counter + 1.
    {
      auto page_one = WritePage(PageNumber{1U});
      if (!page_one.has_value()) {
        return std::unexpected(std::move(page_one.error()));
      }
      auto dst = page_one->mutable_bytes();
      if (!dst.has_value()) {
        return std::unexpected(std::move(dst.error()));
      }
      std::memcpy(dst->data(), pages[0].data(), expected_size);
      if (auto patched = patch_page_one(*dst); !patched.has_value()) {
        return patched;
      }
    }
    if (target_pages < current_page_count_) {
      if (auto trunc = TruncateImage(target_pages); !trunc.has_value()) {
        return trunc;
      }
    }
  }
  return {};
}

Result<JournalSavepointId> Pager::CreateSavepoint() {
  if (state_ == PagerState::Error) {
    return std::unexpected(StoredError().error());
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished || final_image_) {
    return std::unexpected(
        Error::Misuse("savepoint creation requires a mutable write transaction"));
  }
  if (storage_mode_ == StorageMode::Ephemeral) {
    return std::unexpected(Error::Misuse("ephemeral pager does not support savepoints"));
  }
  if (const auto failure = write_failure_code(); failure.has_value()) {
    return std::unexpected(
        Error::Make(*failure, "savepoint creation requires transaction rollback"));
  }
  if (write_attempt_sealed_) {
    return std::unexpected(Error::Misuse("savepoint creation requires commit or rollback cleanup"));
  }
  if (cache_ != nullptr && cache_->exclusive_pin_count() != 0U) {
    return std::unexpected(
        Error::Busy("savepoint creation requires all write pins to be released"));
  }
  if (wal_ != nullptr) {
    return wal_concurrent_write_ ? CreateConcurrentSavepoint() : CreateWalSavepoint();
  }
  auto journal = EnsureJournalTransaction();
  if (!journal.has_value()) {
    return std::unexpected(std::move(journal.error()));
  }
  return journal_transaction_->CreateSavepoint(current_page_count_);
}

Status Pager::ReleaseSavepoint(JournalSavepointId savepoint) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (storage_mode_ == StorageMode::Ephemeral) {
    return std::unexpected(Error::Misuse("ephemeral pager does not support savepoints"));
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished || final_image_ ||
      (wal_ == nullptr && journal_transaction_ == nullptr)) {
    return std::unexpected(Error::Misuse("savepoint release requires a mutable write transaction"));
  }
  if (const auto failure = write_failure_code(); failure.has_value()) {
    return std::unexpected(
        Error::Make(*failure, "savepoint release requires transaction rollback"));
  }
  if (write_attempt_sealed_) {
    return std::unexpected(Error::Misuse("savepoint release requires commit or rollback cleanup"));
  }
  if (wal_ != nullptr) {
    return wal_concurrent_write_ ? ReleaseConcurrentSavepoint(savepoint)
                                 : ReleaseWalSavepoint(savepoint);
  }
  return journal_transaction_->ReleaseSavepoint(savepoint);
}

Status Pager::RollbackToSavepoint(JournalSavepointId savepoint) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (storage_mode_ == StorageMode::Ephemeral) {
    return std::unexpected(Error::Misuse("ephemeral pager does not support savepoints"));
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished || final_image_ ||
      (wal_ == nullptr && journal_transaction_ == nullptr)) {
    return std::unexpected(
        Error::Misuse("savepoint rollback requires a mutable write transaction"));
  }
  if (cache_ != nullptr && cache_->pin_count() != 0) {
    return std::unexpected(Error::Busy("savepoint rollback requires all page pins to be released"));
  }
  if (wal_ != nullptr) {
    return wal_concurrent_write_ ? RollbackToConcurrentSavepoint(savepoint)
                                 : RollbackToWalSavepoint(savepoint);
  }
  write_attempt_sealed_ = true;
  AdvanceWriteTransactionGeneration();
  RecoveryTarget target{*this, state_ == PagerState::WriterDatabaseModified};
  auto rolled_back = journal_transaction_->RollbackToSavepoint(savepoint, target);
  if (!rolled_back.has_value()) {
    if (journal_transaction_->state() == JournalTransactionState::Error) {
      return EnterError(std::move(rolled_back.error()));
    }
    return rolled_back;
  }
  image_size_changed_ = current_page_count_ != transaction_start_page_count_;
  const bool restored_empty_transaction =
      current_page_count_ == 0U && transaction_start_page_count_ == 0U;
  if (restored_empty_transaction) {
    transaction_modified_ = false;
  }
  write_coordinator_failure_.reset();
  write_attempt_sealed_ = false;
  write_coordinator_claimed_ = false;
  return {};
}

Status Pager::Commit() {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (storage_mode_ == StorageMode::Ephemeral) {
    return std::unexpected(Error::Misuse("ephemeral pager is discarded instead of committed"));
  }
  if (state_ == PagerState::WriterFinished) {
    if (completion_ != WriteCompletion::Commit) {
      return std::unexpected(Error::Misuse("rollback cleanup cannot be completed by commit"));
    }
    return CompleteWriteCleanup(WriteCompletion::Commit);
  }
  if (!in_write_transaction()) {
    return std::unexpected(Error::Misuse("commit requires an active write transaction"));
  }
  if (const auto failure = write_failure_code(); failure.has_value()) {
    return std::unexpected(Error::Make(*failure, "commit requires transaction rollback"));
  }
  if (cache_ != nullptr && cache_->pin_count() != 0) {
    return std::unexpected(Error::Busy("commit requires all page pins to be released"));
  }
  if (wal_ != nullptr) {
    return CommitWal();
  }

  if (!transaction_modified_) {
    write_attempt_sealed_ = true;
    AdvanceWriteTransactionGeneration();
    if (journal_transaction_ != nullptr) {
      RecoveryTarget target{*this, false};
      auto discarded = journal_transaction_->Rollback(target);
      if (!discarded.has_value()) {
        if (journal_transaction_->state() == JournalTransactionState::Error) {
          return EnterError(std::move(discarded.error()));
        }
        return discarded;
      }
    }
    journal_finalized_ = true;
    completion_ = WriteCompletion::Commit;
    state_ = PagerState::WriterFinished;
    return CompleteWriteCleanup(WriteCompletion::Commit);
  }

  auto journal = EnsureJournalTransaction();
  if (!journal.has_value()) {
    return journal;
  }
  auto exclusive = EnsureExclusiveLock();
  if (!exclusive.has_value()) {
    return exclusive;
  }
  write_attempt_sealed_ = true;
  AdvanceWriteTransactionGeneration();
  auto counter = UpdateChangeCounter();
  if (!counter.has_value()) {
    return counter;
  }
  auto synced_journal = SyncJournalForWriteback();
  if (!synced_journal.has_value()) {
    return synced_journal;
  }
  auto flushed = FlushDirtyPages();
  if (!flushed.has_value()) {
    return flushed;
  }
  if (current_page_count_ > database_file_page_count_) {
    auto authorized = journal_transaction_->AuthorizeDatabaseResize(std::span<const PageNumber>{});
    if (!authorized.has_value()) {
      return authorized;
    }
    const std::uint32_t target_page_count = current_page_count_ == LockingPage(page_size())
                                                ? current_page_count_ - 1U
                                                : current_page_count_;
    auto grown = ResizeDatabaseFile(target_page_count);
    if (!grown.has_value()) {
      journal_transaction_->ReportDatabaseFailure(grown.error().code());
      return grown;
    }
  }
  if (const std::optional<SyncMode> db_sync = DatabaseSyncMode(); db_sync.has_value()) {
    auto synced_database = file_->Sync(SyncOptions{
        .mode = *db_sync,
        .data_only = false,
    });
    if (!synced_database.has_value()) {
      journal_transaction_->ReportDatabaseFailure(synced_database.error().code());
      return synced_database;
    }
  }
  auto marked = journal_transaction_->MarkDatabaseSynced();
  if (!marked.has_value()) {
    return marked;
  }

  completion_ = WriteCompletion::Commit;
  state_ = PagerState::WriterFinished;
  auto finalized = journal_transaction_->Commit();
  if (!finalized.has_value()) {
    return EnterError(std::move(finalized.error()));
  }
  journal_finalized_ = true;
  return CompleteWriteCleanup(WriteCompletion::Commit);
}

Status Pager::Rollback() {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (storage_mode_ == StorageMode::Ephemeral) {
    return std::unexpected(Error::Misuse("ephemeral pager is discarded instead of rolled back"));
  }
  if (state_ == PagerState::WriterFinished) {
    if (completion_ != WriteCompletion::Rollback) {
      return std::unexpected(Error::Misuse("committed transaction cannot be rolled back"));
    }
    return CompleteWriteCleanup(WriteCompletion::Rollback);
  }
  if (!in_write_transaction()) {
    return std::unexpected(Error::Misuse("rollback requires an active write transaction"));
  }
  if (cache_ != nullptr && cache_->pin_count() != 0) {
    return std::unexpected(Error::Busy("rollback requires all page pins to be released"));
  }
  if (wal_ != nullptr) {
    return RollbackWal();
  }

  write_attempt_sealed_ = true;
  AdvanceWriteTransactionGeneration();
  if (journal_transaction_ != nullptr) {
    RecoveryTarget target{*this, state_ == PagerState::WriterDatabaseModified};
    auto rolled_back = journal_transaction_->Rollback(target);
    if (!rolled_back.has_value()) {
      if (journal_transaction_->state() == JournalTransactionState::Error) {
        return EnterError(std::move(rolled_back.error()));
      }
      return rolled_back;
    }
  }

  journal_finalized_ = true;
  completion_ = WriteCompletion::Rollback;
  state_ = PagerState::WriterFinished;
  return CompleteWriteCleanup(WriteCompletion::Rollback);
}

Result<std::optional<FileSize>> Pager::RecoverHotJournalIfNeeded() {
  auto size = file_->Size();
  if (!size.has_value()) {
    return std::unexpected(std::move(size.error()));
  }
  auto hot = CheckHotJournal(*size);
  if (!hot.has_value()) {
    return std::unexpected(std::move(hot.error()));
  }
  if (!*hot) {
    return std::optional<FileSize>{*size};
  }
  InvalidateRollbackSnapshotCache();
  if (!writable()) {
    return std::unexpected(
        Error::Protocol("hot rollback journal requires recovery before the database can be read"));
  }

  auto exclusive = file_->Lock(DatabaseLock::Exclusive);
  if (!exclusive.has_value()) {
    SyncDatabaseLock();
    Error lock_error = std::move(exclusive.error());
    auto unlocked = file_->Unlock(DatabaseLock::None);
    SyncDatabaseLock();
    if (unlocked.has_value()) {
      database_lock_ = DatabaseLock::None;
      return std::unexpected(std::move(lock_error));
    }
    return std::unexpected(std::move(unlocked.error()));
  }
  database_lock_ = DatabaseLock::Exclusive;

  auto still_exists = vfs_->Access(journal_path_, FileAccessQuery::Exists);
  if (!still_exists.has_value()) {
    Error check_error = std::move(still_exists.error());
    const auto unlocked = file_->Unlock(DatabaseLock::None);
    SyncDatabaseLock();
    if (unlocked.has_value()) {
      database_lock_ = DatabaseLock::None;
    }
    return std::unexpected(std::move(check_error));
  }
  bool journal_active = *still_exists;
  if (journal_active) {
    auto journal = vfs_->Open(journal_path_, FileOpenOptions{
                                                 .kind = FileKind::MainJournal,
                                                 .access = FileAccessMode::ReadOnly,
                                             });
    if (!journal.has_value()) {
      Error open_error = std::move(journal.error());
      const auto unlocked = file_->Unlock(DatabaseLock::None);
      SyncDatabaseLock();
      if (unlocked.has_value()) {
        database_lock_ = DatabaseLock::None;
      }
      return std::unexpected(std::move(open_error));
    }
    std::array<std::byte, 1> first{};
    auto read = journal->file->ReadAt(first, FileOffset{0});
    if (!read.has_value()) {
      Error read_error = std::move(read.error());
      const auto unlocked = file_->Unlock(DatabaseLock::None);
      SyncDatabaseLock();
      if (unlocked.has_value()) {
        database_lock_ = DatabaseLock::None;
      }
      return std::unexpected(std::move(read_error));
    }
    journal_active = read->bytes_read().value() > 0U && first.front() != std::byte{0};
  }
  if (!journal_active) {
    auto downgraded = file_->Unlock(DatabaseLock::Shared);
    if (!downgraded.has_value()) {
      SyncDatabaseLock();
      return std::unexpected(EnterError(std::move(downgraded.error())).error());
    }
    database_lock_ = DatabaseLock::Shared;
    return std::optional<FileSize>{std::nullopt};
  }

  RecoveryTarget target{*this, true};
  auto recovered = RecoverHotJournal(*rollback_journal_, target);
  if (!recovered.has_value()) {
    Error error = std::move(recovered.error());
    const auto unlocked = file_->Unlock(DatabaseLock::None);
    SyncDatabaseLock();
    if (unlocked.has_value()) {
      database_lock_ = DatabaseLock::None;
    }
    return std::unexpected(EnterError(std::move(error)).error());
  }
  auto downgraded = file_->Unlock(DatabaseLock::Shared);
  if (!downgraded.has_value()) {
    SyncDatabaseLock();
    return std::unexpected(EnterError(std::move(downgraded.error())).error());
  }
  database_lock_ = DatabaseLock::Shared;
  return std::optional<FileSize>{std::nullopt};
}

Status Pager::MaintainCachePressure() {
  if (!in_write_transaction() || state_ == PagerState::WriterLocked ||
      state_ == PagerState::WriterFinished || cache_ == nullptr) {
    return {};
  }
  if (memory_ephemeral() || wal_concurrent_write_) {
    return {};
  }
  while (true) {
    const PageCachePressure pressure = cache_->pressure();
    if (pressure.excess_pages == 0 || !pressure.writeback.has_value()) {
      return {};
    }
    auto spilled = SpillPage(pressure.writeback->page_number);
    if (!spilled.has_value()) {
      return spilled;
    }
  }
}

Status Pager::EnsureJournalTransaction() {
  if (journal_transaction_ != nullptr) {
    if (journal_transaction_->state() == JournalTransactionState::Active) {
      return {};
    }
    const ErrorCode code = journal_transaction_->failure_code().value_or(ErrorCode::Internal);
    return std::unexpected(Error::Make(code, "journal transaction requires full rollback"));
  }
  if (rollback_journal_ == nullptr || journal_sector_size_.value() == 0) {
    return std::unexpected(Error::Internal("writable pager has no rollback journal"));
  }
  auto begun = JournalTransaction::Begin(*rollback_journal_,
                                         JournalTransactionInfo{
                                             .page_size = page_size(),
                                             .sector_size = journal_sector_size_,
                                             .original_page_count = transaction_start_page_count_,
                                         });
  if (!begun.has_value()) {
    return std::unexpected(std::move(begun.error()));
  }
  journal_transaction_ = std::move(*begun);
  return {};
}

Status Pager::PreparePageWrite(PageNumber page_number, PageCache::Pin& target,
                               std::uint32_t logical_page_count) {
  if (storage_mode_ == StorageMode::Ephemeral) {
    return {};
  }
  if (wal_ != nullptr) {
    if (wal_concurrent_write_) {
      if (auto cap = CaptureConcurrentSavepointPage(page_number, target.frame());
          !cap.has_value()) {
        return cap;
      }
      return RecordConcurrentTouch(page_number, true);
    }
    return {};
  }
  auto journal = EnsureJournalTransaction();
  if (!journal.has_value()) {
    return journal;
  }
  return CaptureSector(page_number, target, logical_page_count);
}

void Pager::ReportWriteCoordinatorFailure(ErrorCode code) noexcept {
  if (!write_coordinator_failure_.has_value()) {
    write_coordinator_failure_ = code;
  }
}

Status Pager::CaptureSector(PageNumber page_number, PageCache::Pin& target,
                            std::uint32_t logical_page_count) {
  assert(journal_transaction_ != nullptr);
  const std::uint64_t page_size_value = page_size().value();
  const std::uint64_t sector_size_value = journal_sector_size_.value();
  if (sector_size_value <= page_size_value && !journal_transaction_->NeedsCapture(page_number)) {
    if (target.needs_sync() || !(page_number.value() > transaction_start_page_count_ &&
                                 !journal_transaction_->journal_ever_synced())) {
      return {};
    }
    return target.MarkNeedsSync();
  }
  const std::uint64_t pages_per_sector =
      sector_size_value > page_size_value ? sector_size_value / page_size_value : 1U;
  const std::uint64_t requested = page_number.value();
  const std::uint64_t first = ((requested - 1U) / pages_per_sector) * pages_per_sector + 1U;
  const std::uint64_t last = first + pages_per_sector - 1U;
  const std::uint64_t upper =
      std::min<std::uint64_t>(last, std::max(logical_page_count, transaction_start_page_count_));
  const std::uint32_t locking_page =
      cached_locking_page_ != 0U ? cached_locking_page_ : LockingPage(page_size());

  bool sector_needs_sync = page_number.value() > transaction_start_page_count_ &&
                           !journal_transaction_->journal_ever_synced();
  for (std::uint64_t current = first; current <= upper; ++current) {
    if (current == locking_page) {
      continue;
    }
    const PageNumber current_page{static_cast<std::uint32_t>(current)};
    sector_needs_sync =
        sector_needs_sync || journal_transaction_->NeedsMainJournalCapture(current_page);
    if (current_page == page_number) {
      sector_needs_sync = sector_needs_sync || target.needs_sync();
      continue;
    }
    sector_needs_sync = sector_needs_sync || cache_->NeedsSyncForPager(current_page);
  }

  for (std::uint64_t current = first; current <= upper; ++current) {
    if (current == locking_page) {
      continue;
    }
    const PageNumber current_page{static_cast<std::uint32_t>(current)};
    const bool needs_main_capture = journal_transaction_->NeedsMainJournalCapture(current_page);
    if (!journal_transaction_->NeedsCapture(current_page)) {
      continue;
    }
    if (current_page == page_number) {
      if (needs_main_capture) {
        auto marked = target.MarkNeedsSync();
        if (!marked.has_value()) {
          return marked;
        }
      }
      auto captured = journal_transaction_->CapturePage(JournalPageImage{
          .page_number = current_page,
          .bytes = target.frame().bytes(),
      });
      if (!captured.has_value()) {
        return captured;
      }
      continue;
    }

    std::optional<ByteView> cached_bytes = cache_->CachedBytesForPager(current_page);
    std::optional<PageCache::Pin> neighbor;
    if (!cached_bytes.has_value()) {
      auto acquired = AcquirePage(current_page, false);
      if (!acquired.has_value()) {
        return std::unexpected(std::move(acquired.error()));
      }
      neighbor.emplace(std::move(*acquired));
      cached_bytes = neighbor->frame().bytes();
    }
    if (needs_main_capture) {
      cache_->MarkDirtyForPager(current_page);
      cache_->MarkNeedsSyncForPager(current_page);
    }
    auto captured = journal_transaction_->CapturePage(JournalPageImage{
        .page_number = current_page,
        .bytes = *cached_bytes,
    });
    if (!captured.has_value()) {
      return captured;
    }
  }

  if (!sector_needs_sync) {
    return {};
  }
  for (std::uint64_t current = first; current <= upper; ++current) {
    if (current == locking_page) {
      continue;
    }
    const PageNumber current_page{static_cast<std::uint32_t>(current)};
    if (current_page == page_number) {
      auto marked = target.MarkNeedsSync();
      if (!marked.has_value()) {
        return marked;
      }
      continue;
    }
    cache_->MarkNeedsSyncForPager(current_page);
  }
  return {};
}

Status Pager::AcquireExclusiveLock(std::uint32_t initial_busy_attempts) {
  if (state_ == PagerState::Error) {
    return StoredError();
  }
  if (!in_write_transaction() || state_ == PagerState::WriterFinished) {
    return std::unexpected(Error::Misuse("exclusive lock requires an active write transaction"));
  }
  if (storage_mode_ == StorageMode::Ephemeral || wal_ != nullptr ||
      database_lock_ == DatabaseLock::Exclusive) {
    return {};
  }
  return AcquireLockWithBusy(DatabaseLock::Exclusive, initial_busy_attempts);
}

Status Pager::EnsureExclusiveLock() {
  if (database_lock_ == DatabaseLock::Exclusive) {
    return {};
  }
  return AcquireLockWithBusy(DatabaseLock::Exclusive);
}

Status Pager::ResizeDatabaseFile(std::uint32_t page_count) {
  assert(file_ != nullptr);
  assert(database_lock_ == DatabaseLock::Exclusive);
  assert(state_ == PagerState::Open || state_ == PagerState::WriterDatabaseModified ||
         state_ == PagerState::WriterFinished);
  auto target_size = DatabaseSize(page_count, page_size());
  if (!target_size.has_value()) {
    return std::unexpected(std::move(target_size.error()));
  }
  auto actual_size = file_->Size();
  if (!actual_size.has_value()) {
    return std::unexpected(std::move(actual_size.error()));
  }
  if (*actual_size == *target_size) {
    return {};
  }
  if (*actual_size > *target_size) {
    auto truncated = file_->Truncate(*target_size);
    if (!truncated.has_value()) {
      return truncated;
    }
  } else if (target_size->value() - actual_size->value() >= page_size().value()) {
    const MutableByteView temporary = page_scratch_.mutable_view().first(page_size().value());
    std::ranges::fill(temporary, std::byte{0});
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::PagesWritten, 1U);
    auto grown = file_->WriteAt(temporary, FileOffset{target_size->value() - page_size().value()});
    if (!grown.has_value()) {
      return grown;
    }
  }
  database_file_page_count_ = page_count;
  return {};
}

Status Pager::SyncJournalForWriteback() {
  auto exclusive = EnsureExclusiveLock();
  if (!exclusive.has_value()) {
    return exclusive;
  }
  auto synced = journal_transaction_->SyncJournal();
  if (!synced.has_value()) {
    return synced;
  }
  cache_->ClearSyncFlags();
  state_ = PagerState::WriterDatabaseModified;
  return {};
}

Status Pager::SpillPage(PageNumber page_number) {
  auto pin = cache_->LookupExclusive(page_number);
  if (!pin.has_value()) {
    return std::unexpected(std::move(pin.error()));
  }
  if (!pin->has_value()) {
    return std::unexpected(Error::Internal("dirty writeback candidate is absent from the cache"));
  }
  if (!(**pin)->dirty()) {
    return std::unexpected(Error::Internal("writeback candidate is not dirty"));
  }

  if (wal_ != nullptr) {
    return SpillWalPage(page_number, **pin);
  }

  if (storage_mode_ == StorageMode::Ephemeral) {
    if (memory_ephemeral()) {
      return std::unexpected(Error::Internal("in-memory ephemeral Pager cannot spill a page"));
    }
    auto offset = PageOffset(page_number, page_size());
    if (!offset.has_value()) {
      ReportWriteCoordinatorFailure(offset.error().code());
      return std::unexpected(std::move(offset.error()));
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::PagesWritten, 1U);
    auto written = file_->WriteAt((***pin).bytes(), *offset);
    database_file_page_count_ = std::max(database_file_page_count_, page_number.value());
    if (!written.has_value()) {
      ReportWriteCoordinatorFailure(written.error().code());
      return written;
    }
    auto clean = (**pin).MarkClean();
    if (!clean.has_value()) {
      ReportWriteCoordinatorFailure(clean.error().code());
      return clean;
    }
    state_ = PagerState::WriterDatabaseModified;
    return {};
  }

  assert(journal_transaction_ != nullptr);
  auto exclusive = EnsureExclusiveLock();
  if (!exclusive.has_value()) {
    return exclusive;
  }
  if ((**pin).needs_sync() || state_ == PagerState::WriterCacheModified) {
    auto synced = SyncJournalForWriteback();
    if (!synced.has_value()) {
      return synced;
    }
  }
  if ((**pin).needs_sync()) {
    return std::unexpected(Error::Internal("journal sync did not clear the writeback page flag"));
  }
  if ((**pin).dont_write()) {
    return (**pin).MarkClean();
  }
  auto authorized =
      journal_transaction_->AuthorizeDatabaseWrite(page_number, RollbackImageDurability::Durable);
  if (!authorized.has_value()) {
    return authorized;
  }
  auto offset = PageOffset(page_number, page_size());
  if (!offset.has_value()) {
    journal_transaction_->ReportDatabaseFailure(offset.error().code());
    return std::unexpected(std::move(offset.error()));
  }
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::PagesWritten, 1U);
  auto written = file_->WriteAt((***pin).bytes(), *offset);
  database_file_page_count_ = std::max(database_file_page_count_, page_number.value());
  if (!written.has_value()) {
    journal_transaction_->ReportDatabaseFailure(written.error().code());
    return written;
  }
  auto clean = (**pin).MarkClean();
  if (!clean.has_value()) {
    return clean;
  }
  state_ = PagerState::WriterDatabaseModified;
  return {};
}

Status Pager::UpdateChangeCounter() {
  if (change_counter_updated_) {
    return {};
  }
  if (current_page_count_ == 0U) {
    return std::unexpected(Error::Misuse("modified transactions require database page 1"));
  }
  auto page_one = AcquirePage(PageNumber{1}, true);
  if (!page_one.has_value()) {
    return std::unexpected(std::move(page_one.error()));
  }
  if (!page_one->frame().dirty()) {
    if (final_image_) {
      return std::unexpected(Error::Misuse("logical truncation requires page 1 to remain dirty"));
    }
    auto prepared = PreparePageWrite(PageNumber{1}, *page_one, current_page_count_);
    if (!prepared.has_value()) {
      return prepared;
    }
    auto dirty = page_one->MarkDirty();
    if (!dirty.has_value()) {
      return dirty;
    }
  } else if (storage_mode_ != StorageMode::Ephemeral && wal_ == nullptr &&
             journal_transaction_->NeedsCapture(PageNumber{1})) {
    auto captured = CaptureSector(PageNumber{1}, *page_one, current_page_count_);
    if (!captured.has_value()) {
      return captured;
    }
  }

  auto mutable_bytes = page_one->mutable_bytes();
  if (!mutable_bytes.has_value()) {
    return std::unexpected(std::move(mutable_bytes.error()));
  }
  if (wal_ != nullptr) {
    (*mutable_bytes)[18U] = std::byte{2};
    (*mutable_bytes)[19U] = std::byte{2};
  }
  auto parsed = ParseDatabaseHeader(*mutable_bytes);
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  const bool allow_wal_header = wal_ != nullptr || switching_to_wal_;
  if (allow_wal_header) {
    if (parsed->write_version() != 2U || parsed->read_version() != 2U) {
      return std::unexpected(Error::Protocol("committed WAL database header must use WAL format"));
    }
  } else if (parsed->write_version() != 1U || parsed->read_version() != 1U) {
    return std::unexpected(
        Error::Protocol("committed database header must use rollback-journal format"));
  }
  if (parsed->page_size() != page_size()) {
    return std::unexpected(
        Error::Misuse("page 1 page size does not match the active pager geometry"));
  }
  if (image_size_changed_) {
    const auto encoded_page_count =
        LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
            mutable_bytes->data() + 28, sizeof(std::uint32_t)});
    if (encoded_page_count != current_page_count_) {
      return std::unexpected(
          Error::Misuse("page 1 logical page count does not match the pager image"));
    }
  }
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{mutable_bytes->data() + 28,
                                                  sizeof(std::uint32_t)},
      current_page_count_);

  const auto current_counter =
      LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
          mutable_bytes->data() + 24, sizeof(std::uint32_t)});
  const std::uint32_t next_counter = current_counter + 1U;
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{mutable_bytes->data() + 24,
                                                  sizeof(std::uint32_t)},
      next_counter);
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{mutable_bytes->data() + 92,
                                                  sizeof(std::uint32_t)},
      next_counter);
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{mutable_bytes->data() + 96,
                                                  sizeof(std::uint32_t)},
      kSqliteVersion);

  parsed = ParseDatabaseHeader(*mutable_bytes);
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  current_header_ = *parsed;
  change_counter_updated_ = true;
  return {};
}

Status Pager::FlushDirtyPages() {
  while (cache_->dirty_page_count() != 0) {
    const auto candidate = cache_->writeback_candidate();
    if (!candidate.has_value()) {
      return std::unexpected(Error::Busy("dirty pages remain pinned during commit"));
    }
    auto spilled = SpillPage(candidate->page_number);
    if (!spilled.has_value()) {
      return spilled;
    }
  }
  return {};
}

Status Pager::CompleteWriteCleanup(WriteCompletion completion) {
  if (state_ != PagerState::WriterFinished || completion_ != completion || !journal_finalized_) {
    return std::unexpected(Error::Internal("write completion state is inconsistent"));
  }

  if (completion == WriteCompletion::Commit && database_file_page_count_ > current_page_count_) {
    auto truncated = ResizeDatabaseFile(current_page_count_);
    if (!truncated.has_value()) {
      return truncated;
    }
  }

  auto downgraded = file_->Unlock(DatabaseLock::Shared);
  if (!downgraded.has_value()) {
    SyncDatabaseLock();
    return std::unexpected(std::move(downgraded.error()));
  }
  database_lock_ = DatabaseLock::Shared;

  if (completion == WriteCompletion::Rollback) {
    current_header_ = transaction_start_header_;
    last_change_token_ = transaction_start_change_token_;
    current_page_count_ = transaction_start_page_count_;
  } else if (current_header_.has_value()) {
    last_change_token_ = current_header_->change_token_;
  }
  InvalidateRollbackSnapshotCache();
  ResetWriteState();
  state_ = PagerState::Reader;
  return {};
}

Status Pager::RefreshCurrentHeader() {
  if (current_page_count_ == 0U) {
    current_header_.reset();
    return {};
  }
  auto page_one = AcquirePage(PageNumber{1}, false);
  if (!page_one.has_value()) {
    return std::unexpected(std::move(page_one.error()));
  }
  auto parsed = ParseDatabaseHeader(page_one->frame().bytes());
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  if (parsed->page_size() != page_size()) {
    return std::unexpected(
        Error::Misuse("page 1 page size does not match the active pager geometry"));
  }
  current_header_ = *parsed;
  return {};
}

Status Pager::EnterError(Error error) {
  InvalidateWalSnapshotCache();
  InvalidateRollbackSnapshotCache();
  wal_main_db_nonempty_ = false;
  persistent_error_ = error.code();
  state_ = PagerState::Error;
  return std::unexpected(std::move(error));
}

void Pager::ResetWriteState() noexcept {
  journal_transaction_.reset();
  transaction_start_header_.reset();
  transaction_start_change_token_.reset();
  transaction_start_page_count_ = 0;
  database_file_page_count_ = 0;
  completion_ = WriteCompletion::None;
  transaction_modified_ = false;
  image_size_changed_ = false;
  change_counter_updated_ = false;
  final_image_ = false;
  journal_finalized_ = false;
  write_coordinator_failure_.reset();
  write_attempt_sealed_ = false;
  page_content_required_.reset();
  wal_concurrent_write_ = false;
  concurrent_savepoints_.clear();
}

void Pager::AdvanceWriteTransactionGeneration() noexcept { ++write_transaction_generation_; }

}  // namespace modern_sqlite
