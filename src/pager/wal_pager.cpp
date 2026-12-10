#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <limits>
#include <new>
#include <span>
#include <utility>
#include <vector>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/pager/pager.hpp"

namespace modern_sqlite {
namespace {

constexpr std::uint64_t kWalSavepointOwnerToken = 0x57414c5350543031ULL;
constexpr std::uint32_t kSqliteVersion = 3054000U;
constexpr std::size_t kDatabaseHeaderBytes = 100U;

[[nodiscard]] Error Misuse(const char* message) {
  return Error::Create(ErrorCode::Misuse, message);
}

[[nodiscard]] Error Busy(const char* message) { return Error::Create(ErrorCode::Busy, message); }

[[nodiscard]] Error Corruption(const char* message) {
  return Error::Create(ErrorCode::Corruption, message);
}

[[nodiscard]] Error NotDatabase(const char* message) {
  return Error::Create(ErrorCode::NotDatabase, message);
}

[[nodiscard]] Error ReadOnly(const char* message) {
  return Error::Create(ErrorCode::ReadOnly, message);
}

[[nodiscard]] Error Internal(const char* message) {
  return Error::Create(ErrorCode::Internal, message);
}

[[nodiscard]] Result<std::uint32_t> PhysicalPageCount(FileSize database_size, ByteCount page_size) {
  const std::uint64_t size = database_size.value();
  const std::uint64_t page_bytes = page_size.value();
  const std::uint64_t pages = (size / page_bytes) + ((size % page_bytes) != 0U ? 1U : 0U);
  if (pages > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        Error::Create(ErrorCode::TooLarge, "database page count exceeds 32-bit range"));
  }
  return static_cast<std::uint32_t>(pages);
}

}  // namespace

Status Pager::AttachWal(ByteCount page_size) {
  if (wal_ != nullptr) {
    return {};
  }
  auto opened = Wal::Open(*vfs_, *file_, path_, page_size, !writable());
  if (!opened.has_value()) {
    return std::unexpected(std::move(opened.error()));
  }
  wal_ = std::move(*opened);
  InvalidateWalSnapshotCache();
  wal_main_db_nonempty_ = false;
  return {};
}

Result<Pager::Snapshot> Pager::ReadWalSnapshot() {
  assert(wal_ != nullptr);
  auto db_size = file_->Size();
  if (!db_size.has_value()) {
    return std::unexpected(std::move(db_size.error()));
  }
  if (db_size->value() != 0U) {
    wal_main_db_nonempty_ = true;
  }

  auto page1_frame = wal_->FindFrame(PageNumber{1});
  if (!page1_frame.has_value()) {
    return std::unexpected(std::move(page1_frame.error()));
  }

  if (!page1_frame->has_value() && db_size->value() == 0U) {
    return Snapshot{
        .header = std::nullopt,
        .page_size = wal_->page_size(),
        .page_count = 0U,
        .change_token = std::nullopt,
    };
  }

  std::array<std::byte, kDatabaseHeaderBytes> header_bytes{};
  if (page1_frame->has_value()) {
    ByteBuffer page1{wal_->page_size()};
    auto read = wal_->ReadFrame(**page1_frame, page1.mutable_view());
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    std::ranges::copy(page1.view().first(kDatabaseHeaderBytes), header_bytes.begin());
  } else {
    auto read = file_->ReadAt(header_bytes, FileOffset{0});
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    if (read->bytes_read().value() < kDatabaseHeaderBytes) {
      return std::unexpected(NotDatabase("nonempty WAL database has a truncated header"));
    }
  }

  auto header = ParseDatabaseHeader(header_bytes);
  if (!header.has_value()) {
    return std::unexpected(std::move(header.error()));
  }

  std::uint32_t page_count = 0U;
  if (wal_->max_frame() > 0U && wal_->page_count() > 0U) {
    page_count = wal_->page_count();
  } else {
    auto physical = PhysicalPageCount(*db_size, header->page_size());
    if (!physical.has_value()) {
      return std::unexpected(std::move(physical.error()));
    }
    page_count = *physical;
    if (header->header_page_count() != 0U &&
        header->file_change_counter() == header->version_valid_for()) {
      if (header->header_page_count() > *physical) {
        return std::unexpected(
            Corruption("database header page count exceeds the physical file page count"));
      }
      page_count = header->header_page_count();
    }
  }

  const ByteCount ps = header->page_size();
  const std::array<std::byte, 16> change_token = header->change_token_;
  return Snapshot{
      .header = *header,
      .page_size = ps,
      .page_count = page_count,
      .change_token = change_token,
  };
}

Status Pager::BeginWalRead(std::uint32_t& busy_attempts) try {
  assert(wal_ != nullptr);
  if (wal_snapshot_valid_ && wal_cached_header_.has_value() && cache_ != nullptr &&
      wal_->TryBeginReadTransactionUnchangedFast()) {
    current_page_count_ = wal_cached_page_count_;
    state_ = PagerState::Reader;
    return {};
  }
  bool snapshot_changed = false;
  while (true) {
    auto begun = wal_->BeginReadTransaction(snapshot_changed, false, interrupt_flag_);
    if (begun.has_value()) {
      break;
    }
    if (begun.error().code() == ErrorCode::Busy) {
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
    return begun;
  }

  if (!snapshot_changed && wal_snapshot_valid_ && wal_cached_header_.has_value() &&
      cache_ != nullptr) {
    current_page_count_ = wal_cached_page_count_;
    state_ = PagerState::Reader;
    return {};
  }

  InvalidateWalSnapshotCache();
  auto snapshot = [&]() -> Result<Snapshot> {
    try {
      return ReadWalSnapshot();
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }();
  if (!snapshot.has_value()) {
    [[maybe_unused]] const auto ended = wal_->EndReadTransaction();
    return std::unexpected(std::move(snapshot.error()));
  }
  wal_->SetPageSizeIfEmpty(snapshot->page_size);

  const bool page_size_changed = cache_ != nullptr && cache_->page_size() != snapshot->page_size;
  const bool identity_changed =
      has_seen_snapshot_ && (snapshot_changed || last_change_token_ != snapshot->change_token);
  const bool invalidated = page_size_changed || identity_changed;

  if (cache_ == nullptr || page_size_changed) {
    auto configured = SetPageSize(snapshot->page_size);
    if (!configured.has_value()) {
      [[maybe_unused]] const auto ended = wal_->EndReadTransaction();
      return configured;
    }
  } else if (identity_changed) {
    assert(cache_->pin_count() == 0U);
    assert(cache_->dirty_page_count() == 0U);
    static_cast<void>(cache_->ReclaimClean());
  }

  if (invalidated) {
    ++data_version_;
  }
  has_seen_snapshot_ = true;
  last_change_token_ = snapshot->change_token;
  current_header_ = snapshot->header;
  current_page_count_ = snapshot->page_count;
  if (current_header_.has_value()) {
    wal_cached_header_ = current_header_;
    wal_cached_page_count_ = current_page_count_;
    wal_snapshot_valid_ = true;
  }
  state_ = PagerState::Reader;
  return {};
} catch (const std::bad_alloc&) {
  [[maybe_unused]] const auto ended = wal_->EndReadTransaction();
  return std::unexpected(Error::OutOfMemory());
}

bool Pager::TryBeginFastWalRead() noexcept {
  if (state_ != PagerState::Open || wal_ == nullptr || wal_needs_auto_checkpoint_ ||
      !wal_snapshot_valid_ || !wal_cached_header_.has_value() || cache_ == nullptr ||
      IsInterrupted()) {
    return false;
  }
  if (!wal_->TryBeginReadTransactionUnchangedFast()) {
    return false;
  }
  current_page_count_ = wal_cached_page_count_;
  state_ = PagerState::Reader;
  return true;
}

bool Pager::TryEndFastWalRead() noexcept {
  if (state_ != PagerState::Reader || wal_ == nullptr || wal_needs_auto_checkpoint_ ||
      (cache_ != nullptr && cache_->pin_count() != 0U)) {
    return false;
  }
  if (!wal_->TryEndReadTransactionFast()) {
    return false;
  }
  state_ = PagerState::Open;
  current_page_count_ = 0U;
  if (!wal_snapshot_valid_) {
    current_header_.reset();
  }
  return true;
}

Status Pager::SpillWalPage(PageNumber page_number, PageCache::Pin& pin) {
  assert(wal_ != nullptr);
  const WalFrameWrite frame{
      .page_number = page_number,
      .bytes = (*pin).bytes(),
  };
  auto appended = wal_->AppendFrames(std::span{&frame, 1U}, 0U, std::nullopt);
  if (!appended.has_value()) {
    ReportWriteCoordinatorFailure(appended.error().code());
    return appended;
  }
  auto clean = pin.MarkClean();
  if (!clean.has_value()) {
    ReportWriteCoordinatorFailure(clean.error().code());
    return clean;
  }
  state_ = PagerState::WriterDatabaseModified;
  return {};
}

Status Pager::FlushAllDirtyPagesToWal() {
  assert(wal_ != nullptr);
  while (cache_->dirty_page_count() != 0U) {
    const auto candidate = cache_->writeback_candidate();
    if (!candidate.has_value()) {
      return std::unexpected(Busy("dirty pages remain pinned during WAL flush"));
    }
    auto pin = cache_->LookupExclusive(candidate->page_number);
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    if (!pin->has_value()) {
      return std::unexpected(Internal("dirty WAL candidate is absent from cache"));
    }
    auto spilled = SpillWalPage(candidate->page_number, **pin);
    if (!spilled.has_value()) {
      return spilled;
    }
  }
  return {};
}

Result<JournalSavepointId> Pager::CreateWalSavepoint() try {
  assert(wal_ != nullptr);
  auto flushed = FlushAllDirtyPagesToWal();
  if (!flushed.has_value()) {
    return std::unexpected(std::move(flushed.error()));
  }
  const JournalSavepointId id{kWalSavepointOwnerToken, next_wal_savepoint_id_++};
  wal_savepoints_.push_back(WalSavepointRecord{
      .id = id,
      .wal_savepoint = wal_->Savepoint(),
      .page_count = current_page_count_,
      .transaction_modified = transaction_modified_,
      .image_size_changed = image_size_changed_,
      .header = current_header_,
  });
  return id;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Pager::ReleaseWalSavepoint(JournalSavepointId savepoint) {
  const auto it = std::ranges::find_if(
      wal_savepoints_, [&](const WalSavepointRecord& rec) { return rec.id == savepoint; });
  if (it == wal_savepoints_.end()) {
    return std::unexpected(Misuse("WAL savepoint identifier is invalid"));
  }
  wal_savepoints_.erase(it, wal_savepoints_.end());
  return {};
}

Status Pager::RollbackToWalSavepoint(JournalSavepointId savepoint) {
  assert(wal_ != nullptr);
  const auto it = std::ranges::find_if(
      wal_savepoints_, [&](const WalSavepointRecord& rec) { return rec.id == savepoint; });
  if (it == wal_savepoints_.end()) {
    return std::unexpected(Misuse("WAL savepoint identifier is invalid"));
  }
  const WalSavepointRecord record = *it;

  write_attempt_sealed_ = true;
  AdvanceWriteTransactionGeneration();

  auto cleared = cache_->Clear();
  if (!cleared.has_value()) {
    return cleared;
  }
  auto undone = wal_->RollbackToSavepoint(record.wal_savepoint);
  if (!undone.has_value()) {
    return EnterError(std::move(undone.error()));
  }

  wal_savepoints_.erase(it + 1, wal_savepoints_.end());
  current_page_count_ = record.page_count;
  transaction_modified_ = record.transaction_modified;
  image_size_changed_ = record.image_size_changed;
  current_header_ = record.header;
  write_coordinator_failure_.reset();
  write_attempt_sealed_ = false;
  write_coordinator_claimed_ = false;
  state_ = transaction_modified_ ? PagerState::WriterDatabaseModified : PagerState::WriterLocked;
  return {};
}

Status Pager::CommitWal() try {
  assert(wal_ != nullptr);
  write_attempt_sealed_ = true;
  AdvanceWriteTransactionGeneration();

  if (!transaction_modified_) {
    wal_savepoints_.clear();
    auto ended = wal_->EndWriteTransaction();
    if (!ended.has_value()) {
      return EnterError(std::move(ended.error()));
    }
    if (current_header_.has_value()) {
      wal_cached_header_ = current_header_;
      wal_cached_page_count_ = current_page_count_;
      wal_snapshot_valid_ = true;
    }
    ResetWriteState();
    state_ = PagerState::Reader;
    return {};
  }

  const bool need_page1_update =
      !current_header_.has_value() || current_header_->write_version() != 2U ||
      current_header_->read_version() != 2U ||
      current_header_->header_page_count() != current_page_count_ || image_size_changed_ ||
      cache_->dirty_page_count() == 0U || cache_->IsPageDirtyForPager(PageNumber{1});
  if (need_page1_update) {
    auto counter = UpdateChangeCounter();
    if (!counter.has_value()) {
      return counter;
    }
  }

  const std::optional<SyncMode> commit_sync = WalCommitSyncMode();
  constexpr std::size_t kSmallCommitPages = 16U;
  std::array<std::optional<PageCache::Pin>, kSmallCommitPages> small_pins{};
  std::size_t small_count = 0U;
  std::vector<PageCache::Pin> large_pins;

  while (const auto candidate = cache_->writeback_candidate()) {
    std::optional<PageCache::Pin> fast_pin = cache_->TryLookupExclusiveFast(candidate->page_number);
    if (!fast_pin.has_value()) {
      auto pin = cache_->LookupExclusive(candidate->page_number);
      if (!pin.has_value()) {
        return std::unexpected(std::move(pin.error()));
      }
      if (!pin->has_value()) {
        return std::unexpected(Internal("dirty WAL commit page is absent from cache"));
      }
      fast_pin = std::move(*pin);
    }
    if (large_pins.empty() && small_count < kSmallCommitPages) {
      small_pins[small_count++].emplace(std::move(*fast_pin));
    } else {
      if (large_pins.empty()) {
        large_pins.reserve(std::max<std::size_t>(cache_->dirty_page_count(), kSmallCommitPages));
        for (std::size_t i = 0U; i < small_count; ++i) {
          large_pins.push_back(std::move(*small_pins[i]));
          small_pins[i].reset();
        }
        small_count = 0U;
      }
      large_pins.push_back(std::move(*fast_pin));
    }
  }

  const std::size_t collected = large_pins.empty() ? small_count : large_pins.size();
  if (cache_->dirty_page_count() > collected) {
    return std::unexpected(Busy("dirty pages remain pinned during WAL commit"));
  }

  if (collected == 0U) {
    auto page1 = AcquirePage(PageNumber{1}, true);
    if (!page1.has_value()) {
      return std::unexpected(std::move(page1.error()));
    }
    small_pins[0].emplace(std::move(*page1));
    small_count = 1U;
  }

  if (large_pins.empty()) {
    std::array<WalFrameWrite, kSmallCommitPages> small_frames{};
    for (std::size_t i = 0U; i < small_count; ++i) {
      small_frames[i] = WalFrameWrite{
          .page_number = (*small_pins[i])->page_number(),
          .bytes = (*small_pins[i])->bytes(),
      };
    }
    if (small_count > 1U) {
      std::sort(small_frames.begin(),
                small_frames.begin() + static_cast<std::ptrdiff_t>(small_count),
                [](const WalFrameWrite& lhs, const WalFrameWrite& rhs) noexcept {
                  return lhs.page_number < rhs.page_number;
                });
    }
    auto appended =
        wal_->AppendFrames(std::span<const WalFrameWrite>{small_frames.data(), small_count},
                           current_page_count_, commit_sync);
    if (!appended.has_value()) {
      return appended;
    }
    for (std::size_t i = 0U; i < small_count; ++i) {
      if ((*small_pins[i])->dirty()) {
        auto clean = small_pins[i]->MarkClean();
        if (!clean.has_value()) {
          return EnterError(std::move(clean.error()));
        }
      }
      small_pins[i].reset();
    }
  } else {
    std::ranges::sort(large_pins, [](const PageCache::Pin& lhs, const PageCache::Pin& rhs) {
      return lhs->page_number() < rhs->page_number();
    });
    std::vector<WalFrameWrite> frames;
    frames.reserve(large_pins.size());
    for (const PageCache::Pin& pin : large_pins) {
      frames.push_back(WalFrameWrite{
          .page_number = pin->page_number(),
          .bytes = pin->bytes(),
      });
    }
    auto appended = wal_->AppendFrames(frames, current_page_count_, commit_sync);
    if (!appended.has_value()) {
      return appended;
    }
    for (PageCache::Pin& pin : large_pins) {
      if (pin->dirty()) {
        auto clean = pin.MarkClean();
        if (!clean.has_value()) {
          return EnterError(std::move(clean.error()));
        }
      }
    }
    large_pins.clear();
  }

  wal_savepoints_.clear();
  if (current_header_.has_value()) {
    last_change_token_ = current_header_->change_token_;
  }
  if (wal_auto_checkpoint_frames_ > 0U && wal_->max_frame() >= wal_auto_checkpoint_frames_) {
    wal_needs_auto_checkpoint_ = true;
  } else if (!wal_main_db_nonempty_) {
    const auto db_size = file_->Size();
    if (db_size.has_value()) {
      if (db_size->value() == 0U) {
        // SQLite requires a non-empty main database file (with version 2/2 header)
        // so other WAL connections do not treat the -wal sidecar as orphaned.
        wal_needs_auto_checkpoint_ = true;
      } else {
        wal_main_db_nonempty_ = true;
      }
    }
  }

  auto ended = wal_->EndWriteTransaction();
  if (!ended.has_value()) {
    return EnterError(std::move(ended.error()));
  }
  if (current_header_.has_value()) {
    wal_cached_header_ = current_header_;
    wal_cached_page_count_ = current_page_count_;
    wal_snapshot_valid_ = true;
  }
  ResetWriteState();
  state_ = PagerState::Reader;
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Pager::RollbackWal() {
  assert(wal_ != nullptr);
  InvalidateWalSnapshotCache();
  write_attempt_sealed_ = true;
  AdvanceWriteTransactionGeneration();
  wal_savepoints_.clear();

  auto cleared = cache_->Clear();
  if (!cleared.has_value()) {
    return cleared;
  }
  auto undone = wal_->Undo();
  if (!undone.has_value()) {
    return EnterError(std::move(undone.error()));
  }
  auto ended = wal_->EndWriteTransaction();
  if (!ended.has_value()) {
    return EnterError(std::move(ended.error()));
  }

  current_header_ = transaction_start_header_;
  last_change_token_ = transaction_start_change_token_;
  current_page_count_ = transaction_start_page_count_;
  ResetWriteState();
  state_ = PagerState::Reader;
  return {};
}

void Pager::DeleteInactiveRollbackJournalIfPresent() {
  if (options_.exclusive_in_memory || storage_mode_ == StorageMode::Ephemeral ||
      journal_path_.empty() || file_ == nullptr || journal_transaction_ != nullptr) {
    return;
  }
  // Only unlink a leftover PERSIST/TRUNCATE journal while holding at least
  // DatabaseLock::Reserved (after hot-journal recovery has already run), so an active
  // concurrent writer's newly created zero-header journal can never be unlinked.
  bool opened_read = false;
  bool acquired_reserved = false;
  if (state_ == PagerState::Open) {
    if (!BeginRead().has_value()) {
      return;
    }
    opened_read = true;
    if (wal_ != nullptr) {
      [[maybe_unused]] const auto ended = EndRead();
      return;
    }
  }
  if (database_lock_ < DatabaseLock::Reserved) {
    if (!file_->Lock(DatabaseLock::Reserved).has_value()) {
      SyncDatabaseLock();
      if (opened_read) {
        [[maybe_unused]] const auto ended = EndRead();
      }
      return;
    }
    database_lock_ = DatabaseLock::Reserved;
    acquired_reserved = true;
  }
  // Directly delete without gating on Access(Exists) because POSIX/Win32 Access(Exists)
  // intentionally reports false for 0-byte TRUNCATE journal files.
  [[maybe_unused]] const auto deleted = vfs_->Delete(journal_path_, DirectorySync::No);
  if (acquired_reserved) {
    [[maybe_unused]] const auto unlocked = file_->Unlock(DatabaseLock::Shared);
    SyncDatabaseLock();
  }
  if (opened_read) {
    [[maybe_unused]] const auto ended = EndRead();
  }
}

Result<JournalMode> Pager::SetJournalMode(JournalMode mode) try {
  if (state_ == PagerState::Error) {
    return std::unexpected(StoredError().error());
  }
  if (!writable()) {
    return std::unexpected(ReadOnly("journal mode cannot be changed on a read-only pager"));
  }
  if (storage_mode_ == StorageMode::Ephemeral) {
    return std::unexpected(Misuse("ephemeral pager does not support changing journal mode"));
  }

  if (options_.exclusive_in_memory) {
    if (mode != JournalMode::Memory && mode != JournalMode::Off) {
      return rollback_mode_;
    }
    if (journal_transaction_ != nullptr ||
        (state_ != PagerState::Open && state_ != PagerState::Reader &&
         state_ != PagerState::WriterLocked)) {
      return rollback_mode_;
    }
    if (rollback_journal_ != nullptr) {
      if (auto set = rollback_journal_->SetMode(mode); !set.has_value()) {
        return std::unexpected(std::move(set.error()));
      }
    }
    rollback_mode_ = mode;
    return rollback_mode_;
  }

  if (mode == JournalMode::Wal) {
    if (state_ != PagerState::Open) {
      return std::unexpected(Misuse("journal mode cannot be changed inside an active transaction"));
    }
    if (wal_ != nullptr) {
      return JournalMode::Wal;
    }
    auto begun = BeginRead();
    if (!begun.has_value()) {
      return std::unexpected(std::move(begun.error()));
    }
    if (wal_ != nullptr) {
      auto ended = EndRead();
      if (!ended.has_value()) {
        return std::unexpected(std::move(ended.error()));
      }
      return JournalMode::Wal;
    }

    if (current_page_count_ == 0U) {
      DeleteInactiveRollbackJournalIfPresent();
      auto attached = AttachWal(options_.empty_database_page_size);
      if (!attached.has_value()) {
        [[maybe_unused]] const auto ended = EndRead();
        return std::unexpected(std::move(attached.error()));
      }
      state_ = PagerState::Open;
      current_header_.reset();
      current_page_count_ = 0U;
      return JournalMode::Wal;
    }

    const JournalMode previous_rollback_mode = rollback_mode_;
    if (rollback_journal_ != nullptr && previous_rollback_mode != JournalMode::Delete) {
      if (auto set = rollback_journal_->SetMode(JournalMode::Delete); !set.has_value()) {
        [[maybe_unused]] const auto ended = EndRead();
        return std::unexpected(std::move(set.error()));
      }
      rollback_mode_ = JournalMode::Delete;
    }
    struct RollbackModeRestoreGuard final {
      Pager& pager;
      JournalMode previous_mode;
      bool armed = true;
      ~RollbackModeRestoreGuard() {
        if (armed) {
          if (pager.rollback_journal_ != nullptr) {
            [[maybe_unused]] const auto restored = pager.rollback_journal_->SetMode(previous_mode);
          }
          pager.rollback_mode_ = previous_mode;
        }
      }
    };
    RollbackModeRestoreGuard mode_guard{
        .pager = *this,
        .previous_mode = previous_rollback_mode,
        .armed = true,
    };

    auto write_begun = BeginWrite();
    if (!write_begun.has_value()) {
      [[maybe_unused]] const auto ended = EndRead();
      return std::unexpected(std::move(write_begun.error()));
    }
    auto exclusive = AcquireExclusiveLock();
    if (!exclusive.has_value()) {
      [[maybe_unused]] const auto rolled = Rollback();
      [[maybe_unused]] const auto ended = EndRead();
      return std::unexpected(std::move(exclusive.error()));
    }
    {
      auto page1 = WritePage(PageNumber{1});
      if (!page1.has_value()) {
        [[maybe_unused]] const auto rolled = Rollback();
        [[maybe_unused]] const auto ended = EndRead();
        return std::unexpected(std::move(page1.error()));
      }
      auto bytes = page1->mutable_bytes();
      if (!bytes.has_value()) {
        [[maybe_unused]] const auto rolled = Rollback();
        [[maybe_unused]] const auto ended = EndRead();
        return std::unexpected(std::move(bytes.error()));
      }
      (*bytes)[18U] = std::byte{2};
      (*bytes)[19U] = std::byte{2};
    }

    struct SwitchingFlagGuard final {
      bool& flag;
      ~SwitchingFlagGuard() noexcept { flag = false; }
    };
    switching_to_wal_ = true;
    const SwitchingFlagGuard switching_guard{switching_to_wal_};
    auto committed = Commit();
    if (!committed.has_value()) {
      if (state_ == PagerState::WriterFinished) {
        [[maybe_unused]] const auto finished = CompleteWriteCleanup(WriteCompletion::Commit);
      } else {
        [[maybe_unused]] const auto rolled = Rollback();
      }
      [[maybe_unused]] const auto ended = EndRead();
      return std::unexpected(std::move(committed.error()));
    }

    const ByteCount ps = page_size();
    auto attached = AttachWal(ps);
    if (!attached.has_value()) {
      [[maybe_unused]] const auto ended = EndRead();
      return std::unexpected(std::move(attached.error()));
    }
    mode_guard.armed = false;
    state_ = PagerState::Open;
    current_header_.reset();
    current_page_count_ = 0U;
    return JournalMode::Wal;
  }

  // Non-WAL target mode (Delete / Truncate / Persist / Memory / Off).
  // When idle and wal_ is null, probe disk so a WAL switch performed by another connection is
  // detected and switched cleanly out of WAL mode.
  if (wal_ == nullptr) {
    if (state_ == PagerState::Open) {
      auto begun = BeginRead();
      if (!begun.has_value()) {
        return std::unexpected(std::move(begun.error()));
      }
      auto ended = EndRead();
      if (!ended.has_value()) {
        return std::unexpected(std::move(ended.error()));
      }
    }
    if (wal_ == nullptr) {
      if (journal_transaction_ != nullptr ||
          (state_ != PagerState::Open && state_ != PagerState::Reader &&
           state_ != PagerState::WriterLocked)) {
        return rollback_mode_;
      }
      const bool leaving_persistent_journal =
          (rollback_mode_ == JournalMode::Truncate || rollback_mode_ == JournalMode::Persist) &&
          (mode == JournalMode::Delete || mode == JournalMode::Memory || mode == JournalMode::Off);
      if (rollback_journal_ != nullptr) {
        if (auto set = rollback_journal_->SetMode(mode); !set.has_value()) {
          return std::unexpected(std::move(set.error()));
        }
      }
      rollback_mode_ = mode;
      if (leaving_persistent_journal) {
        DeleteInactiveRollbackJournalIfPresent();
      }
      return rollback_mode_;
    }
  }
  if (state_ != PagerState::Open) {
    return std::unexpected(Misuse("journal mode cannot be changed inside an active transaction"));
  }
  auto exclusive = AcquireLockWithBusy(DatabaseLock::Exclusive);
  if (!exclusive.has_value()) {
    [[maybe_unused]] const auto downgraded = file_->Unlock(DatabaseLock::Shared);
    SyncDatabaseLock();
    return std::unexpected(std::move(exclusive.error()));
  }

  const std::optional<SyncMode> ckpt_sync = WalCheckpointSyncMode();
  auto ckpt =
      wal_->Checkpoint(WalCheckpointMode::Truncate, &busy_handler_, interrupt_flag_, ckpt_sync);
  if (!ckpt.has_value() || ckpt->busy) {
    [[maybe_unused]] const auto downgraded = file_->Unlock(DatabaseLock::Shared);
    SyncDatabaseLock();
    if (!ckpt.has_value()) {
      return std::unexpected(std::move(ckpt.error()));
    }
    return std::unexpected(
        Busy("cannot switch out of WAL mode while other connections are active"));
  }

  auto db_size = file_->Size();
  if (!db_size.has_value()) {
    [[maybe_unused]] const auto downgraded = file_->Unlock(DatabaseLock::Shared);
    SyncDatabaseLock();
    return std::unexpected(std::move(db_size.error()));
  }
  if (db_size->value() >= kDatabaseHeaderBytes) {
    ByteBuffer page1{page_size()};
    auto read = file_->ReadAt(page1.mutable_view(), FileOffset{0});
    if (!read.has_value()) {
      [[maybe_unused]] const auto downgraded = file_->Unlock(DatabaseLock::Shared);
      SyncDatabaseLock();
      return std::unexpected(std::move(read.error()));
    }
    if (read->bytes_read().value() < kDatabaseHeaderBytes) {
      [[maybe_unused]] const auto downgraded = file_->Unlock(DatabaseLock::Shared);
      SyncDatabaseLock();
      return std::unexpected(NotDatabase("WAL database header is truncated during mode switch"));
    }
    const MutableByteView bytes = page1.mutable_view();
    auto parsed = ParseDatabaseHeader(bytes.first(kDatabaseHeaderBytes));
    if (!parsed.has_value()) {
      [[maybe_unused]] const auto downgraded = file_->Unlock(DatabaseLock::Shared);
      SyncDatabaseLock();
      return std::unexpected(std::move(parsed.error()));
    }
    bytes[18U] = std::byte{1};
    bytes[19U] = std::byte{1};
    const std::uint32_t next_counter =
        LoadBigEndian<std::uint32_t>(std::span<const std::byte, 4>{bytes.data() + 24U, 4U}) + 1U;
    StoreBigEndian<std::uint32_t>(std::span<std::byte, 4>{bytes.data() + 24U, 4U}, next_counter);
    StoreBigEndian<std::uint32_t>(std::span<std::byte, 4>{bytes.data() + 92U, 4U}, next_counter);
    StoreBigEndian<std::uint32_t>(std::span<std::byte, 4>{bytes.data() + 96U, 4U}, kSqliteVersion);
    auto written = file_->WriteAt(page1.view().first(read->bytes_read().value()), FileOffset{0});
    if (!written.has_value()) {
      [[maybe_unused]] const auto downgraded = file_->Unlock(DatabaseLock::Shared);
      SyncDatabaseLock();
      return std::unexpected(std::move(written.error()));
    }
    if (ckpt_sync.has_value()) {
      auto synced = file_->Sync(SyncOptions{.mode = *ckpt_sync, .data_only = false});
      if (!synced.has_value()) {
        [[maybe_unused]] const auto downgraded = file_->Unlock(DatabaseLock::Shared);
        SyncDatabaseLock();
        return std::unexpected(std::move(synced.error()));
      }
    }
  }

  auto closed = wal_->Close(ckpt_sync.has_value(), ckpt_sync.value_or(SyncMode::Normal));
  wal_.reset();
  wal_savepoints_.clear();
  wal_needs_auto_checkpoint_ = false;
  InvalidateWalSnapshotCache();
  wal_main_db_nonempty_ = false;
  if (cache_ != nullptr) {
    [[maybe_unused]] const auto cleared = cache_->Clear();
  }
  has_seen_snapshot_ = false;
  last_change_token_.reset();
  current_header_.reset();
  current_page_count_ = 0U;
  SyncDatabaseLock();
  ++data_version_;
  if (!closed.has_value()) {
    return std::unexpected(std::move(closed.error()));
  }
  if (rollback_journal_ != nullptr) {
    if (auto set = rollback_journal_->SetMode(mode); !set.has_value()) {
      return std::unexpected(std::move(set.error()));
    }
  }
  rollback_mode_ = mode;
  return rollback_mode_;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<WalCheckpointResult> Pager::CheckpointWal(WalCheckpointMode mode) try {
  if (state_ == PagerState::Error) {
    return std::unexpected(StoredError().error());
  }
  if (!writable()) {
    return std::unexpected(ReadOnly("cannot checkpoint on a read-only pager"));
  }
  if (state_ != PagerState::Open) {
    return std::unexpected(Misuse("WAL checkpoint requires an idle pager outside a transaction"));
  }
  if (wal_ == nullptr) {
    auto begun = BeginRead();
    if (!begun.has_value()) {
      return std::unexpected(std::move(begun.error()));
    }
    auto ended = EndRead();
    if (!ended.has_value()) {
      return std::unexpected(std::move(ended.error()));
    }
    if (wal_ == nullptr) {
      return WalCheckpointResult{};
    }
  }
  InvalidateWalSnapshotCache();
  return wal_->Checkpoint(mode, &busy_handler_, interrupt_flag_, WalCheckpointSyncMode());
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

}  // namespace modern_sqlite
