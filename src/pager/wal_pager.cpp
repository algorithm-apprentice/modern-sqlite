#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <limits>
#include <new>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/pager/pager.hpp"

namespace modern_sqlite {
namespace {

constexpr std::uint64_t kWalSavepointOwnerToken = 0x57414c5350543031ULL;
constexpr std::uint64_t kConcurrentSavepointOwnerToken = 0x434f4e4353505431ULL;
constexpr std::uint32_t kSqliteVersion = 3054000U;
constexpr std::size_t kDatabaseHeaderBytes = 100U;
constexpr std::size_t kConcurrentSavepointLinearThreshold = 16U;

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
  InvalidateRollbackSnapshotCache();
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

void Pager::ArmConcurrentTransaction() noexcept {
  concurrent_tracking_ = true;
  wal_concurrent_write_ = false;
  concurrent_read_page1_ = false;
  concurrent_wrote_page1_ = false;
  concurrent_snapshot_page_count_ = 0U;
  concurrent_touched_pages_.reset();
  concurrent_savepoints_.clear();
}

void Pager::DisarmConcurrentTransaction() noexcept {
  concurrent_tracking_ = false;
  wal_concurrent_write_ = false;
  concurrent_read_page1_ = false;
  concurrent_wrote_page1_ = false;
  concurrent_snapshot_page_count_ = 0U;
  concurrent_touched_pages_.reset();
  concurrent_savepoints_.clear();
}

Status Pager::BeginWalRead(std::uint32_t& busy_attempts) try {
  assert(wal_ != nullptr);
  if (!concurrent_tracking_ && wal_snapshot_valid_ && wal_cached_header_.has_value() &&
      cache_ != nullptr && wal_->TryBeginReadTransactionUnchangedFast()) {
    current_page_count_ = wal_cached_page_count_;
    state_ = PagerState::Reader;
    return {};
  }
  bool snapshot_changed = false;
  while (true) {
    auto begun = wal_->BeginReadTransaction(snapshot_changed, false, interrupt_flag_,
                                            /*for_concurrent=*/concurrent_tracking_);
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

  const auto init_concurrent_snapshot = [&]() -> Status {
    if (!concurrent_tracking_) {
      return {};
    }
    concurrent_read_page1_ = false;
    concurrent_wrote_page1_ = false;
    concurrent_snapshot_page_count_ = current_page_count_;
    concurrent_touched_pages_.reset();
    if (current_page_count_ > 0U) {
      auto bitvec = PageBitvec::Create(current_page_count_);
      if (!bitvec.has_value()) {
        [[maybe_unused]] const auto ended = wal_->EndReadTransaction();
        return std::unexpected(std::move(bitvec.error()));
      }
      concurrent_touched_pages_.emplace(std::move(*bitvec));
    }
    return {};
  };

  if (!snapshot_changed && wal_snapshot_valid_ && wal_cached_header_.has_value() &&
      cache_ != nullptr) {
    current_page_count_ = wal_cached_page_count_;
    if (auto init = init_concurrent_snapshot(); !init.has_value()) {
      return init;
    }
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
  if (auto init = init_concurrent_snapshot(); !init.has_value()) {
    return init;
  }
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
  if (concurrent_tracking_ || state_ != PagerState::Open || wal_ == nullptr ||
      wal_needs_auto_checkpoint_ || !wal_snapshot_valid_ || !wal_cached_header_.has_value() ||
      cache_ == nullptr || IsInterrupted()) {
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
  constexpr std::size_t kBatchSize = 64U;
  while (cache_->dirty_page_count() != 0U) {
    std::array<std::optional<PageCache::Pin>, kBatchSize> pins{};
    std::array<WalFrameWrite, kBatchSize> frames{};
    std::size_t count = 0U;
    while (count < kBatchSize && cache_->dirty_page_count() > count) {
      const auto candidate = cache_->writeback_candidate();
      if (!candidate.has_value()) {
        if (count == 0U) {
          return std::unexpected(Busy("dirty pages remain pinned during WAL flush"));
        }
        break;
      }
      auto pin = cache_->LookupExclusive(candidate->page_number);
      if (!pin.has_value()) {
        return std::unexpected(std::move(pin.error()));
      }
      if (!pin->has_value()) {
        return std::unexpected(Internal("dirty WAL candidate is absent from cache"));
      }
      const PageCache::Pin& slot = pins[count].emplace(std::move(**pin));
      frames[count] = WalFrameWrite{
          .page_number = slot->page_number(),
          .bytes = slot->bytes(),
      };
      ++count;
    }
    auto appended =
        wal_->AppendFrames(std::span<const WalFrameWrite>{frames.data(), count}, 0U, std::nullopt);
    if (!appended.has_value()) {
      ReportWriteCoordinatorFailure(appended.error().code());
      return appended;
    }
    for (std::size_t i = 0U; i < count; ++i) {
      std::optional<PageCache::Pin>& entry = pins[i];
      if (entry.has_value()) {
        auto clean = entry->MarkClean();
        if (!clean.has_value()) {
          ReportWriteCoordinatorFailure(clean.error().code());
          return clean;
        }
        entry.reset();
      }
    }
    state_ = PagerState::WriterDatabaseModified;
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

Status Pager::RecordConcurrentTouch(PageNumber page_number, bool is_write) {
  if (!concurrent_tracking_) {
    return {};
  }
  if (page_number == PageNumber{1}) {
    if (is_write) {
      concurrent_wrote_page1_ = true;
    } else {
      concurrent_read_page1_ = true;
    }
    return {};
  }
  if (page_number.value() <= concurrent_snapshot_page_count_ &&
      concurrent_touched_pages_.has_value()) {
    return concurrent_touched_pages_->Set(page_number);
  }
  return {};
}

Status Pager::CaptureConcurrentSavepointPage(PageNumber page_number, const PageFrame& frame) try {
  if (!wal_concurrent_write_ || concurrent_savepoints_.empty()) {
    return {};
  }
  const std::uint32_t pg = page_number.value();
  for (ConcurrentSavepointRecord& sp : concurrent_savepoints_) {
    if (pg > sp.page_count) {
      continue;
    }
    bool already_captured = false;
    if (sp.captured_pages.has_value()) {
      already_captured = sp.captured_pages->Test(page_number);
    } else {
      for (const ConcurrentSavedPage& saved : sp.saved_pages) {
        if (saved.page_number == page_number) {
          already_captured = true;
          break;
        }
      }
    }
    if (already_captured) {
      continue;
    }
    ConcurrentSavedPage entry{
        .page_number = page_number,
        .existed_dirty = frame.dirty(),
        .bytes = std::nullopt,
    };
    if (entry.existed_dirty) {
      entry.bytes = ByteBuffer::CopyOf(frame.bytes());
    }
    // Reserve before mutating captured_pages so OOM cannot leave the bitvec ahead of saved_pages.
    sp.saved_pages.reserve(sp.saved_pages.size() + 1U);
    if (std::optional<PageBitvec>& captured = sp.captured_pages; captured.has_value()) {
      auto marked = captured->Set(page_number);
      if (!marked.has_value()) {
        return marked;
      }
    } else if (sp.saved_pages.size() >= kConcurrentSavepointLinearThreshold) {
      auto bitvec = PageBitvec::Create(sp.page_count);
      if (!bitvec.has_value()) {
        return std::unexpected(std::move(bitvec.error()));
      }
      for (const ConcurrentSavedPage& existing : sp.saved_pages) {
        auto marked = bitvec->Set(existing.page_number);
        if (!marked.has_value()) {
          return marked;
        }
      }
      auto marked = bitvec->Set(page_number);
      if (!marked.has_value()) {
        return marked;
      }
      sp.captured_pages.emplace(std::move(*bitvec));
    }
    sp.saved_pages.push_back(std::move(entry));
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<JournalSavepointId> Pager::CreateConcurrentSavepoint() try {
  assert(wal_concurrent_write_);
  const JournalSavepointId id{kConcurrentSavepointOwnerToken, next_wal_savepoint_id_++};
  concurrent_savepoints_.push_back(ConcurrentSavepointRecord{
      .id = id,
      .page_count = current_page_count_,
      .transaction_modified = transaction_modified_,
      .image_size_changed = image_size_changed_,
      .header = current_header_,
      .saved_pages = {},
      .captured_pages = std::nullopt,
  });
  return id;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status Pager::ReleaseConcurrentSavepoint(JournalSavepointId savepoint) {
  const auto it = std::ranges::find_if(
      concurrent_savepoints_,
      [&](const ConcurrentSavepointRecord& rec) { return rec.id == savepoint; });
  if (it == concurrent_savepoints_.end()) {
    return std::unexpected(Misuse("concurrent WAL savepoint identifier is invalid"));
  }
  concurrent_savepoints_.erase(it, concurrent_savepoints_.end());
  return {};
}

Status Pager::RollbackToConcurrentSavepoint(JournalSavepointId savepoint) try {
  assert(wal_concurrent_write_);
  const auto it = std::ranges::find_if(
      concurrent_savepoints_,
      [&](const ConcurrentSavepointRecord& rec) { return rec.id == savepoint; });
  if (it == concurrent_savepoints_.end()) {
    return std::unexpected(Misuse("concurrent WAL savepoint identifier is invalid"));
  }
  const auto target_index = static_cast<std::size_t>(it - concurrent_savepoints_.begin());
  const std::uint32_t target_page_count = it->page_count;
  const bool target_modified = it->transaction_modified;
  const bool target_size_changed = it->image_size_changed;
  const std::optional<DatabaseHeader> target_header = it->header;

  write_attempt_sealed_ = true;
  AdvanceWriteTransactionGeneration();

  for (std::size_t idx = concurrent_savepoints_.size(); idx-- > target_index;) {
    const ConcurrentSavepointRecord& sp = concurrent_savepoints_[idx];
    for (const ConcurrentSavedPage& saved : sp.saved_pages) {
      if (saved.page_number.value() > target_page_count) {
        continue;
      }
      if (saved.existed_dirty) {
        if (!saved.bytes.has_value()) {
          return EnterError(Internal("concurrent savepoint dirty page image is missing"));
        }
        const ByteView saved_view = saved.bytes->view();
        auto found = cache_->LookupExclusive(saved.page_number);
        if (!found.has_value()) {
          return EnterError(std::move(found.error()));
        }
        if (found->has_value()) {
          auto restored = cache_->RestoreBytesForPager(**found, saved_view);
          if (!restored.has_value()) {
            return EnterError(std::move(restored.error()));
          }
          if (!(**found)->dirty()) {
            auto dirty = (**found).MarkDirty();
            if (!dirty.has_value()) {
              return EnterError(std::move(dirty.error()));
            }
          }
        } else {
          auto fill = cache_->PrepareFill(saved.page_number);
          if (!fill.has_value()) {
            return EnterError(std::move(fill.error()));
          }
          const auto copied = CopyBytes(fill->mutable_bytes(), saved_view);
          if (!copied.has_value()) {
            return EnterError(Internal("concurrent savepoint image does not fit cache fill"));
          }
          auto published = fill->Publish(true);
          if (!published.has_value()) {
            return EnterError(std::move(published.error()));
          }
          auto dirty = published->MarkDirty();
          if (!dirty.has_value()) {
            return EnterError(std::move(dirty.error()));
          }
        }
      } else {
        auto discarded = cache_->Discard(saved.page_number);
        if (!discarded.has_value()) {
          return EnterError(std::move(discarded.error()));
        }
      }
    }
  }

  auto truncated = cache_->DiscardAfter(target_page_count);
  if (!truncated.has_value()) {
    return EnterError(std::move(truncated.error()));
  }

  concurrent_savepoints_.erase(
      concurrent_savepoints_.begin() + static_cast<std::ptrdiff_t>(target_index + 1U),
      concurrent_savepoints_.end());
  concurrent_savepoints_[target_index].saved_pages.clear();
  concurrent_savepoints_[target_index].captured_pages.reset();

  current_page_count_ = target_page_count;
  transaction_modified_ = target_modified;
  image_size_changed_ = target_size_changed;
  current_header_ = target_header;
  if (!cache_->IsPageDirtyForPager(PageNumber{1})) {
    concurrent_wrote_page1_ = false;
  }
  write_coordinator_failure_.reset();
  write_attempt_sealed_ = false;
  write_coordinator_claimed_ = false;
  state_ =
      cache_->dirty_page_count() != 0U ? PagerState::WriterCacheModified : PagerState::WriterLocked;
  return {};
} catch (const std::bad_alloc&) {
  return EnterError(Error::OutOfMemory());
}

Status Pager::FlushWalCommitFrames(std::uint32_t commit_page_count,
                                   std::optional<SyncMode> commit_sync) {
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
                           commit_page_count, commit_sync);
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
    auto appended = wal_->AppendFrames(frames, commit_page_count, commit_sync);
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
  return {};
}

Status Pager::CommitWalConcurrent() try {
  assert(wal_ != nullptr);
  assert(wal_concurrent_write_);

  if (!transaction_modified_ || cache_->dirty_page_count() == 0U) {
    write_attempt_sealed_ = true;
    AdvanceWriteTransactionGeneration();
    wal_savepoints_.clear();
    concurrent_savepoints_.clear();
    ResetWriteState();
    DisarmConcurrentTransaction();
    state_ = PagerState::Reader;
    return {};
  }

  const bool dirty_page1 = concurrent_wrote_page1_ || cache_->IsPageDirtyForPager(PageNumber{1});
  const PageBitvec* const touched =
      concurrent_touched_pages_.has_value() ? &*concurrent_touched_pages_ : nullptr;

  const bool group_eligible = !wal_->heap_shm_mode() && !dirty_page1 && !image_size_changed_ &&
                              current_header_.has_value() &&
                              current_header_->write_version() == 2U &&
                              current_header_->read_version() == 2U &&
                              current_header_->header_page_count() == current_page_count_;
  if (group_eligible) {
    constexpr std::size_t kSmallCommitPages = 16U;
    std::array<std::optional<PageCache::Pin>, kSmallCommitPages> small_pins{};
    std::size_t small_count = 0U;
    std::vector<PageCache::Pin> large_pins;

    while (const auto candidate = cache_->writeback_candidate()) {
      std::optional<PageCache::Pin> fast_pin =
          cache_->TryLookupExclusiveFast(candidate->page_number);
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

    if (collected > 0U) {
      std::array<WalFrameWrite, kSmallCommitPages> small_frames{};
      std::vector<WalFrameWrite> large_frames;
      std::span<const WalFrameWrite> frame_span;
      if (large_pins.empty()) {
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
        frame_span = std::span<const WalFrameWrite>{small_frames.data(), small_count};
      } else {
        std::ranges::sort(large_pins, [](const PageCache::Pin& lhs, const PageCache::Pin& rhs) {
          return lhs->page_number() < rhs->page_number();
        });
        large_frames.reserve(large_pins.size());
        for (const PageCache::Pin& pin : large_pins) {
          large_frames.push_back(WalFrameWrite{
              .page_number = pin->page_number(),
              .bytes = pin->bytes(),
          });
        }
        frame_span = large_frames;
      }

      const WalConcurrentGroupCommitRequest req{
          .frames = frame_span,
          .touched_pages = touched,
          .read_page1 = concurrent_read_page1_,
          .dirty_page1 = false,
          .image_size_changed = false,
          .snapshot_page_count = transaction_start_page_count_,
          .current_page_count = current_page_count_,
          .sync_mode = WalCommitSyncMode(),
          .busy_handler = busy_handler_ ? &busy_handler_ : nullptr,
          .interrupt_flag = interrupt_flag_,
      };
      auto grouped = wal_->CommitConcurrentGrouped(req);
      if (!grouped.has_value()) {
        return std::unexpected(std::move(grouped.error()));
      }
      if (grouped->committed) {
        if (large_pins.empty()) {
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

        write_attempt_sealed_ = true;
        AdvanceWriteTransactionGeneration();
        wal_savepoints_.clear();
        concurrent_savepoints_.clear();
        if (wal_auto_checkpoint_frames_ > 0U && wal_->max_frame() >= wal_auto_checkpoint_frames_) {
          wal_needs_auto_checkpoint_ = true;
        } else if (!wal_main_db_nonempty_) {
          const auto db_size = file_->Size();
          if (db_size.has_value()) {
            if (db_size->value() == 0U) {
              wal_needs_auto_checkpoint_ = true;
            } else {
              wal_main_db_nonempty_ = true;
            }
          }
        }
        const WalConcurrentCommitValidation& validation = grouped->validation;
        if (validation.other_committed) {
          bool discard_fallback = validation.other_written_pages_overflow;
          if (!discard_fallback) {
            for (const PageNumber pg : validation.other_written_pages) {
              if (const Status disc = cache_->Discard(pg); !disc.has_value()) {
                discard_fallback = true;
                break;
              }
            }
          }
          if (discard_fallback) {
            static_cast<void>(cache_->ReclaimClean());
          }
          ++data_version_;
          current_page_count_ = grouped->commit_page_count;
        }
        if (current_header_.has_value()) {
          last_change_token_ = current_header_->change_token_;
          wal_cached_header_ = current_header_;
          wal_cached_page_count_ = current_page_count_;
          wal_snapshot_valid_ = true;
        }
        ResetWriteState();
        DisarmConcurrentTransaction();
        state_ = PagerState::Reader;
        return {};
      }
      // grouped->fallback_solo == true: drop pins and fall through to solo commit path.
    }
  }

  std::uint32_t busy_attempts = 0U;
  std::uint32_t spin_attempts = 0U;
  constexpr std::uint32_t kMaxLockYieldSpins = 32U;
  WalConcurrentCommitValidation validation{};
  while (true) {
    if (IsInterrupted()) {
      return std::unexpected(
          Error::Create(ErrorCode::Interrupted, "concurrent commit was interrupted"));
    }
    auto begun = wal_->BeginConcurrentCommit(touched, concurrent_read_page1_, dirty_page1,
                                             image_size_changed_, transaction_start_page_count_);
    if (begun.has_value()) {
      validation = std::move(*begun);
      break;
    }
    // Retry transient WAL_WRITE_LOCK contention via brief yields + busy_handler, but return
    // immediately on permanent snapshot conflicts (SQLITE_BUSY_SNAPSHOT).
    if (begun.error().code() == ErrorCode::Busy &&
        begun.error().message().find("concurrent transaction conflict") == std::string_view::npos) {
      if (busy_handler_ && spin_attempts < kMaxLockYieldSpins) {
        ++spin_attempts;
        std::this_thread::yield();
        continue;
      }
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
    return std::unexpected(std::move(begun.error()));
  }

  std::optional<DatabaseHeader> live_other_page1_header;
  if (validation.other_wrote_page1) {
    if (!transaction_start_header_.has_value() || validation.live_page1_frame == 0U) {
      [[maybe_unused]] const auto aborted = wal_->AbortConcurrentCommit();
      return std::unexpected(Busy("concurrent transaction conflict (snapshot out of date)"));
    }
    ByteBuffer page1_buf{page_size()};
    auto read = wal_->ReadFrame(validation.live_page1_frame, page1_buf.mutable_view());
    if (!read.has_value()) {
      [[maybe_unused]] const auto aborted = wal_->AbortConcurrentCommit();
      return read;
    }
    auto live_hdr1 = ParseDatabaseHeader(page1_buf.view().first(kDatabaseHeaderBytes));
    if (!live_hdr1.has_value()) {
      [[maybe_unused]] const auto aborted = wal_->AbortConcurrentCommit();
      return std::unexpected(std::move(live_hdr1.error()));
    }
    const DatabaseHeader& snap = *transaction_start_header_;
    const bool compatible = live_hdr1->schema_cookie() == snap.schema_cookie() &&
                            live_hdr1->schema_format() == snap.schema_format() &&
                            live_hdr1->text_encoding() == snap.text_encoding() &&
                            live_hdr1->write_version() == 2U && live_hdr1->read_version() == 2U &&
                            live_hdr1->largest_root_page() == snap.largest_root_page() &&
                            live_hdr1->incremental_vacuum() == snap.incremental_vacuum() &&
                            live_hdr1->user_version() == snap.user_version() &&
                            live_hdr1->application_id() == snap.application_id();
    if (!compatible) {
      [[maybe_unused]] const auto aborted = wal_->AbortConcurrentCommit();
      return std::unexpected(Busy("concurrent transaction conflict (schema changed)"));
    }
    live_other_page1_header = *live_hdr1;
  }

  write_attempt_sealed_ = true;
  AdvanceWriteTransactionGeneration();
  concurrent_savepoints_.clear();

  // If this transaction resized the database (growth or shrink), BeginConcurrentCommit already
  // verified live.page_count == transaction_start_page_count_, so current_page_count_ is exact.
  const std::uint32_t commit_page_count =
      image_size_changed_
          ? current_page_count_
          : (validation.other_committed ? validation.live_page_count : current_page_count_);
  if (!validation.other_wrote_page1) {
    const bool need_page1_update =
        !current_header_.has_value() || current_header_->write_version() != 2U ||
        current_header_->read_version() != 2U ||
        current_header_->header_page_count() != commit_page_count || image_size_changed_ ||
        cache_->dirty_page_count() == 0U || cache_->IsPageDirtyForPager(PageNumber{1});
    if (need_page1_update) {
      auto counter = UpdateChangeCounter();
      if (!counter.has_value()) {
        [[maybe_unused]] const auto undone = wal_->UndoConcurrentCommit();
        return counter;
      }
    }
  }

  auto flushed = FlushWalCommitFrames(commit_page_count, WalCommitSyncMode());
  if (!flushed.has_value()) {
    [[maybe_unused]] const auto undone = wal_->UndoConcurrentCommit();
    return flushed;
  }

  wal_savepoints_.clear();
  concurrent_savepoints_.clear();
  if (wal_auto_checkpoint_frames_ > 0U && wal_->max_frame() >= wal_auto_checkpoint_frames_) {
    wal_needs_auto_checkpoint_ = true;
  } else if (!wal_main_db_nonempty_) {
    const auto db_size = file_->Size();
    if (db_size.has_value()) {
      if (db_size->value() == 0U) {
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
  if (validation.other_committed) {
    // Another writer committed pages into the WAL before us; surgically discard only the
    // pages modified by intervening commits (or reclaim all clean pages if >256 frames
    // intervened) so this connection's own hot pages stay warm while guaranteeing zero stale
    // reads on subsequent transactions.
    bool discard_fallback = validation.other_written_pages_overflow;
    if (!discard_fallback) {
      for (const PageNumber pg : validation.other_written_pages) {
        if (const Status disc = cache_->Discard(pg); !disc.has_value()) {
          discard_fallback = true;
          break;
        }
      }
    }
    if (discard_fallback) {
      static_cast<void>(cache_->ReclaimClean());
    }
    ++data_version_;
    current_page_count_ = commit_page_count;
    if (live_other_page1_header.has_value()) {
      current_header_ = *live_other_page1_header;
    }
    if (current_header_.has_value()) {
      last_change_token_ = current_header_->change_token_;
      wal_cached_header_ = current_header_;
      wal_cached_page_count_ = commit_page_count;
      wal_snapshot_valid_ = true;
    } else {
      InvalidateWalSnapshotCache();
      last_change_token_.reset();
    }
  } else if (current_header_.has_value()) {
    last_change_token_ = current_header_->change_token_;
    wal_cached_header_ = current_header_;
    wal_cached_page_count_ = current_page_count_;
    wal_snapshot_valid_ = true;
  }
  ResetWriteState();
  DisarmConcurrentTransaction();
  state_ = PagerState::Reader;
  return {};
} catch (const std::bad_alloc&) {
  if (wal_->in_write_transaction() && !write_attempt_sealed_) {
    [[maybe_unused]] const auto aborted = wal_->AbortConcurrentCommit();
  } else if (wal_->in_write_transaction()) {
    [[maybe_unused]] const auto undone = wal_->UndoConcurrentCommit();
  }
  return std::unexpected(Error::OutOfMemory());
}

Status Pager::CommitWal() try {
  assert(wal_ != nullptr);
  if (wal_concurrent_write_) {
    return CommitWalConcurrent();
  }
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

  auto flushed = FlushWalCommitFrames(current_page_count_, WalCommitSyncMode());
  if (!flushed.has_value()) {
    return flushed;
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
  concurrent_savepoints_.clear();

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
  DisarmConcurrentTransaction();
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
  InvalidateRollbackSnapshotCache();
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
