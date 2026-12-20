#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "modern_sqlite/storage/journal/wal.hpp"

namespace modern_sqlite {

namespace {

constexpr std::size_t kMaxTrackedOtherPages = 256U;
constexpr std::size_t kMaxCoalescedBatchFrames = 64U;
constexpr std::uint32_t kMaxLockYieldSpins = 32U;

[[nodiscard]] Error Busy(const char* message) { return Error::Create(ErrorCode::Busy, message); }

[[nodiscard]] Error Misuse(const char* message) {
  return Error::Create(ErrorCode::Misuse, message);
}

[[nodiscard]] Error Full(const char* message) { return Error::Create(ErrorCode::Full, message); }

[[nodiscard]] Error Interrupted(const char* message) {
  return Error::Create(ErrorCode::Interrupted, message);
}

[[nodiscard]] bool IsFlagInterrupted(const std::atomic<bool>* flag) noexcept {
  return flag != nullptr && flag->load(std::memory_order_acquire);
}

[[nodiscard]] bool IsAllZeroSalt(const std::array<std::byte, 8>& salt) noexcept {
  return std::ranges::all_of(salt, [](std::byte b) { return b == std::byte{0}; });
}

[[nodiscard]] std::size_t RegionPgnoByteOffset(SharedMemoryRegionIndex region,
                                               std::uint32_t slot_one_based) noexcept {
  const std::size_t base = region.value() == 0U ? kWalIndexTotalHdrSize : 0U;
  return base + (static_cast<std::size_t>(slot_one_based - 1U) * sizeof(std::uint32_t));
}

[[nodiscard]] std::uint32_t RegionCapacity(std::uint32_t region) noexcept {
  return region == 0U ? kWalHashtableNPageOne : kWalHashtableNPage;
}

[[nodiscard]] std::uint32_t AtomicLoadU32(
    MutableByteView region, ByteOffset byte_offset,
    std::memory_order order = std::memory_order_relaxed) noexcept {
  auto* const slot = reinterpret_cast<std::uint32_t*>(region.data() + byte_offset.value());
  return std::atomic_ref<std::uint32_t>{*slot}.load(order);
}

[[nodiscard]] std::optional<SyncMode> MergeSyncMode(std::optional<SyncMode> lhs,
                                                    std::optional<SyncMode> rhs) noexcept {
  if (!lhs.has_value()) {
    return rhs;
  }
  if (!rhs.has_value()) {
    return lhs;
  }
  if (*lhs == SyncMode::Full || *rhs == SyncMode::Full) {
    return SyncMode::Full;
  }
  return SyncMode::Normal;
}

void RecordOtherWrittenPage(WalConcurrentCommitValidation& validation, PageNumber page) noexcept {
  if (validation.other_written_pages_overflow) {
    return;
  }
  if (validation.other_written_pages.size() < kMaxTrackedOtherPages) {
    try {
      validation.other_written_pages.push_back(page);
    } catch (...) {
      validation.other_written_pages_overflow = true;
      validation.other_written_pages.clear();
    }
  } else {
    validation.other_written_pages_overflow = true;
    validation.other_written_pages.clear();
  }
}

void UpdateAtomicMax(std::atomic<std::uint64_t>& target, std::uint64_t candidate) noexcept {
  std::uint64_t current = target.load(std::memory_order_relaxed);
  while (candidate > current &&
         !target.compare_exchange_weak(current, candidate, std::memory_order_relaxed)) {
  }
}

[[nodiscard]] bool PageConflictsWithRequest(const WalConcurrentGroupCommitRequest& req,
                                            PageNumber pg) noexcept {
  if (req.touched_pages != nullptr && pg.value() <= req.touched_pages->size() &&
      req.touched_pages->Test(pg)) {
    return true;
  }
  for (const WalFrameWrite& fw : req.frames) {
    if (fw.page_number == pg) {
      return true;
    }
  }
  return false;
}

struct PendingEntry {
  const WalConcurrentGroupCommitRequest* req = nullptr;
  WalIndexHeader snapshot_hdr{};
  WalIndexHeader final_hdr{};
  Result<WalConcurrentGroupCommitResult> outcome{WalConcurrentGroupCommitResult{}};
  bool promoted_leader = false;
  bool retry_loop = false;
  bool completed = false;
  std::condition_variable cv;
};

struct BatchFrame {
  PageNumber page_number{1};
  ByteView bytes;
  std::uint32_t commit_db_size = 0U;
};

struct AcceptedTx {
  PendingEntry* entry = nullptr;
  WalConcurrentCommitValidation validation{};
  std::size_t written_begin = 0U;
  std::size_t written_end = 0U;
};

}  // namespace

struct Wal::GroupCommitQueue final {
  struct Registry {
    std::mutex mu;
    std::unordered_map<std::uintptr_t, std::weak_ptr<Wal::GroupCommitQueue>> queues;
  };

  [[nodiscard]] static Registry& GlobalRegistry() {
    static Registry registry;
    return registry;
  }

  // Must be called while holding `mu`. Records an in-process leader that has already acquired OS
  // WAL_WRITE_LOCK.
  void ClaimLeadershipLocked(PendingEntry* leader) noexcept {
    active_leader = leader;
    ++leadership_epoch;
  }

  // Must be called while holding `mu`. Hands leadership to the next pending waiter (if any) or
  // marks the queue idle, ONLY if `expected_leader` still owns `active_leader`.
  void HandoffLeadershipLocked(PendingEntry* expected_leader) noexcept {
    if (active_leader != expected_leader) {
      return;
    }
    if (!pending.empty()) {
      PendingEntry* const next_leader = pending.front();
      pending.erase(pending.begin());
      active_leader = next_leader;
      next_leader->promoted_leader = true;
      next_leader->cv.notify_one();
    } else {
      active_leader = nullptr;
    }
  }

  // Must be called while holding `mu`. If `expected_leader` still owns `active_leader`, releases
  // leadership and wakes all pending waiters so each connection can independently enforce its own
  // busy_timeout / busy_handler / interrupt_flag against external OS WAL_WRITE_LOCK contention.
  // Returns true if leadership was released, or false if another in-process leader displaced us.
  [[nodiscard]] bool ReleaseAllForExternalContentionLocked(PendingEntry* expected_leader) noexcept {
    if (active_leader != expected_leader) {
      return false;
    }
    active_leader = nullptr;
    for (PendingEntry* const waiter : pending) {
      waiter->retry_loop = true;
      waiter->cv.notify_one();
    }
    pending.clear();
    return true;
  }

  std::mutex mu;
  PendingEntry* active_leader = nullptr;
  std::uint64_t leadership_epoch = 0U;
  std::vector<PendingEntry*> pending;
  std::atomic<std::uint64_t> batches_committed{0U};
  std::atomic<std::uint64_t> transactions_committed{0U};
  std::atomic<std::uint64_t> syncs_performed{0U};
  std::atomic<std::uint64_t> max_batch_size{0U};
  struct BatchValidationResult {
    std::vector<AcceptedTx> accepted{};
    std::vector<PageNumber> batch_written_pages{};
    std::uint32_t running_max_frame = 0U;
    std::uint32_t batch_commit_page_count = 0U;
    std::optional<SyncMode> strongest_sync = std::nullopt;
  };

  [[nodiscard]] Result<std::optional<WalConcurrentGroupCommitResult>>
  AcquireLeadershipOrCompleteFollower(Wal& wal, PendingEntry& self,
                                      const WalConcurrentGroupCommitRequest& request,
                                      bool& holds_leadership);
  void ValidateBatch(Wal& wal, const WalIndexHeader& live, std::uint16_t leader_encoded_page_size,
                     std::span<PendingEntry* const> batch, BatchValidationResult& out);
  void FlushAcceptedBatch(Wal& wal, BatchValidationResult& validated);
};

Result<std::optional<WalConcurrentGroupCommitResult>>
Wal::GroupCommitQueue::AcquireLeadershipOrCompleteFollower(
    Wal& wal, PendingEntry& self, const WalConcurrentGroupCommitRequest& request,
    bool& holds_leadership) {
  std::uint32_t busy_attempts = 0U;
  std::uint32_t spin_attempts = 0U;

  while (true) {
    if (IsFlagInterrupted(request.interrupt_flag)) {
      return std::unexpected(Interrupted("concurrent commit was interrupted"));
    }

    bool promoted_attempt = false;
    std::uint64_t epoch_before = 0U;
    {
      std::unique_lock lock{mu};
      if (active_leader != nullptr) {
        self.promoted_leader = false;
        self.retry_loop = false;
        self.completed = false;
        pending.push_back(&self);
        self.cv.wait(lock, [&]() noexcept {
          return self.completed || self.promoted_leader || self.retry_loop;
        });
        if (self.completed) {
          if (self.outcome.has_value() && self.outcome->committed) {
            wal.hdr_ = self.final_hdr;
            wal.write_start_hdr_ = wal.hdr_;
            wal.has_valid_header_ = true;
            wal.CacheHeaderWords();
          }
          if (!self.outcome.has_value()) {
            return std::unexpected(std::move(self.outcome.error()));
          }
          return std::optional<WalConcurrentGroupCommitResult>{std::move(*self.outcome)};
        }
        if (self.retry_loop) {
          continue;
        }
        // Promoted from previous wave: `active_leader` was set to `&self`.
        promoted_attempt = true;
      }
      epoch_before = leadership_epoch;
    }

    // Guard promoted leadership across wal.LockSlots() so even a throwing custom VFS never strands
    // `active_leader` and pending waiters.
    struct PromotedGuard final {
      GroupCommitQueue* queue = nullptr;
      PendingEntry* self_entry = nullptr;
      bool active = false;

      ~PromotedGuard() noexcept {
        if (active) {
          const std::scoped_lock lock{queue->mu};
          [[maybe_unused]] const bool released =
              queue->ReleaseAllForExternalContentionLocked(self_entry);
        }
      }
    };
    PromotedGuard promoted_guard{
        .queue = this,
        .self_entry = &self,
        .active = promoted_attempt,
    };

    // Attempt one non-blocking acquisition of OS WAL_WRITE_LOCK.
    auto locked = wal.LockSlots(kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive);
    if (locked.has_value()) {
      wal.write_lock_ = true;
      {
        const std::scoped_lock lock{mu};
        ClaimLeadershipLocked(&self);
      }
      promoted_guard.active = false;
      holds_leadership = true;
      return std::nullopt;
    }

    // Lock acquisition failed. Atomically release our promoted slot (if we still own it) and check
    // whether an in-process group-commit Leader is active or ran concurrently.
    bool displaced_by_in_process_leader = false;
    bool in_process_leader = false;
    bool epoch_advanced = false;
    {
      const std::scoped_lock lock{mu};
      if (promoted_attempt) {
        promoted_guard.active = false;
        displaced_by_in_process_leader = !ReleaseAllForExternalContentionLocked(&self);
      }
      in_process_leader = (active_leader != nullptr);
      epoch_advanced = (leadership_epoch != epoch_before);
    }

    if (locked.error().code() == ErrorCode::Busy) {
      // If an in-process group-commit Leader currently holds WAL_WRITE_LOCK or completed a wave
      // while we attempted to lock, loop immediately to join its queue (or retry cleanly) instead
      // of returning spurious Busy or sleeping in our busy_handler.
      if (in_process_leader || displaced_by_in_process_leader || epoch_advanced) {
        continue;
      }

      // External WAL_WRITE_LOCK holder: apply THIS connection's own busy_handler / interrupt_flag.
      if (request.busy_handler != nullptr && *request.busy_handler) {
        if (spin_attempts < kMaxLockYieldSpins) {
          ++spin_attempts;
          std::this_thread::yield();
          continue;
        }
        const bool retry = (*request.busy_handler)(busy_attempts);
        if (IsFlagInterrupted(request.interrupt_flag)) {
          return std::unexpected(Interrupted("concurrent commit was interrupted"));
        }
        if (retry) {
          if (busy_attempts < std::numeric_limits<std::uint32_t>::max()) {
            ++busy_attempts;
          }
          continue;
        }
      }
    }
    return std::unexpected(std::move(locked.error()));
  }
}

void Wal::GroupCommitQueue::ValidateBatch(Wal& wal, const WalIndexHeader& live,
                                          std::uint16_t leader_encoded_page_size,
                                          std::span<PendingEntry* const> batch,
                                          BatchValidationResult& out) {
  out.accepted.reserve(batch.size());
  out.running_max_frame = live.max_frame;
  const std::uint32_t live_backfill = wal.LoadBackfill();
  const bool leader_page_size_matches_live = live.encoded_page_size == leader_encoded_page_size;

  for (PendingEntry* const entry : batch) {
    const WalConcurrentGroupCommitRequest& req = *entry->req;
    const WalIndexHeader& snap = entry->snapshot_hdr;
    WalConcurrentCommitValidation validation{};

    bool rejected = false;
    if (live != snap) {
      const bool salt_broken = snap.max_frame > 0U
                                   ? (live.salt != snap.salt)
                                   : ((!IsAllZeroSalt(snap.salt) && live.salt != snap.salt) ||
                                      live_backfill != 0U || live.max_frame == 0U);
      if (live.max_frame <= snap.max_frame || live.encoded_page_size != snap.encoded_page_size ||
          live.big_endian_checksum != snap.big_endian_checksum || salt_broken ||
          live.page_count == 0U || live.page_count < req.snapshot_page_count) {
        entry->outcome =
            std::unexpected(Busy("concurrent transaction conflict (snapshot out of date)"));
        rejected = true;
      } else if (live.page_count != req.snapshot_page_count) {
        // Database size grew since this snapshot; delegate to solo path for Page 1 verification.
        entry->outcome = WalConcurrentGroupCommitResult{.fallback_solo = true};
        rejected = true;
      }

      if (!rejected) {
        validation.other_committed = true;
        validation.live_page_count = live.page_count;
        std::uint32_t frame = snap.max_frame + 1U;
        while (frame <= live.max_frame && !rejected) {
          const std::uint32_t region = WalFrameRegion(frame);
          auto mapped = wal.MapRegion(region, false);
          if (!mapped.has_value()) {
            entry->outcome = std::unexpected(std::move(mapped.error()));
            rejected = true;
            break;
          }
          if (mapped->empty()) {
            entry->outcome =
                std::unexpected(Busy("concurrent transaction conflict (snapshot out of date)"));
            rejected = true;
            break;
          }
          const std::uint32_t i_zero = WalRegionZeroFrame(region);
          const std::uint32_t cap = RegionCapacity(region);
          const auto region_last_frame = static_cast<std::uint32_t>(
              std::min<std::uint64_t>(live.max_frame, static_cast<std::uint64_t>(i_zero) + cap));
          for (std::uint32_t f = frame;; ++f) {
            const std::uint32_t slot = f - i_zero;
            const std::size_t pgno_offset =
                RegionPgnoByteOffset(SharedMemoryRegionIndex{region}, slot);
            const std::uint32_t pgno =
                AtomicLoadU32(*mapped, ByteOffset{pgno_offset}, std::memory_order_acquire);
            if (pgno == 0U) {
              entry->outcome =
                  std::unexpected(Busy("concurrent transaction conflict (snapshot out of date)"));
              rejected = true;
              break;
            }
            if (pgno == 1U) {
              if (req.read_page1 || req.dirty_page1 || req.image_size_changed) {
                entry->outcome =
                    std::unexpected(Busy("concurrent transaction conflict (snapshot out of date)"));
              } else {
                // Page 1 changed without touching our read set; let solo path verify schema
                // compatibility against Page 1 header.
                entry->outcome = WalConcurrentGroupCommitResult{.fallback_solo = true};
              }
              rejected = true;
              break;
            }
            if (PageConflictsWithRequest(req, PageNumber{pgno})) {
              entry->outcome =
                  std::unexpected(Busy("concurrent transaction conflict (snapshot out of date)"));
              rejected = true;
              break;
            }
            RecordOtherWrittenPage(validation, PageNumber{pgno});
            if (f == region_last_frame) {
              break;
            }
          }
          if (region_last_frame == std::numeric_limits<std::uint32_t>::max()) {
            break;
          }
          frame = region_last_frame + 1U;
        }
      }
    } else {
      validation.live_page_count = live.page_count;
    }

    // Check compatibility with Leader's page size, batch commit page count, and intra-batch
    // conflict sets from earlier out.accepted transactions in this same wave.
    if (!rejected) {
      const std::uint32_t tx_page_count =
          validation.other_committed ? live.page_count : req.current_page_count;
      if (!leader_page_size_matches_live || tx_page_count == 0U ||
          (!out.accepted.empty() && tx_page_count != out.batch_commit_page_count)) {
        entry->outcome = WalConcurrentGroupCommitResult{.fallback_solo = true};
        rejected = true;
      }
      if (!rejected) {
        for (const PageNumber pg : out.batch_written_pages) {
          if (PageConflictsWithRequest(req, pg)) {
            entry->outcome =
                std::unexpected(Busy("concurrent transaction conflict (snapshot out of date)"));
            rejected = true;
            break;
          }
        }
      }
      if (!rejected) {
        if (req.frames.size() > std::numeric_limits<std::uint32_t>::max() - out.running_max_frame) {
          entry->outcome = std::unexpected(Full("WAL frame count exceeds 32-bit limit"));
          rejected = true;
        } else {
          for (const WalFrameWrite& fw : req.frames) {
            if (fw.bytes.size() != wal.page_size_.value()) {
              entry->outcome =
                  std::unexpected(Misuse("WAL frame payload size does not match page size"));
              rejected = true;
              break;
            }
          }
        }
      }
      if (!rejected) {
        if (out.accepted.empty()) {
          out.batch_commit_page_count = tx_page_count;
        }
        const std::size_t written_begin = out.batch_written_pages.size();
        for (const WalFrameWrite& fw : req.frames) {
          out.batch_written_pages.push_back(fw.page_number);
        }
        const std::size_t written_end = out.batch_written_pages.size();
        out.running_max_frame += static_cast<std::uint32_t>(req.frames.size());
        out.strongest_sync = MergeSyncMode(out.strongest_sync, req.sync_mode);
        out.accepted.push_back(AcceptedTx{
            .entry = entry,
            .validation = std::move(validation),
            .written_begin = written_begin,
            .written_end = written_end,
        });
      }
    }
  }
}

void Wal::GroupCommitQueue::FlushAcceptedBatch(Wal& wal, BatchValidationResult& validated) {
  Status io_status{};
  if (!validated.accepted.empty()) {
    io_status = wal.EnsureWalFileOpen(true);
    if (io_status.has_value() && wal.hdr_.max_frame == 0U) {
      io_status = wal.WriteWalFileHeader();
    }
    if (io_status.has_value()) {
      std::vector<BatchFrame> flat_frames;
      flat_frames.reserve(validated.batch_written_pages.size());
      for (const AcceptedTx& tx : validated.accepted) {
        const auto frames = tx.entry->req->frames;
        for (std::size_t j = 0U; j < frames.size(); ++j) {
          flat_frames.push_back(BatchFrame{
              .page_number = frames[j].page_number,
              .bytes = frames[j].bytes,
              .commit_db_size = (j + 1U == frames.size()) ? validated.batch_commit_page_count : 0U,
          });
        }
      }

      const WalChecksumByteOrder order = wal.hdr_.big_endian_checksum != 0U
                                             ? WalChecksumByteOrder::BigEndian
                                             : WalChecksumByteOrder::LittleEndian;
      const std::size_t frame_size = kWalFrameHeaderSize + wal.page_size_.value();
      const std::size_t target_chunk = std::min(flat_frames.size(), kMaxCoalescedBatchFrames);
      const std::size_t desired_bytes = target_chunk * frame_size;
      std::size_t max_chunk = 1U;
      if (wal.frame_write_scratch_.size().value() < desired_bytes) {
        try {
          wal.frame_write_scratch_ = ByteBuffer{ByteCount{desired_bytes}};
          max_chunk = target_chunk;
        } catch (const std::bad_alloc&) {
          if (wal.frame_write_scratch_.size().value() < frame_size) {
            wal.frame_write_scratch_ = ByteBuffer{ByteCount{frame_size}};
          }
          max_chunk = 1U;
        }
      } else {
        max_chunk = std::min(target_chunk, wal.frame_write_scratch_.size().value() / frame_size);
        if (max_chunk == 0U) {
          max_chunk = 1U;
        }
      }

      std::array<WalChecksum, kMaxCoalescedBatchFrames> chunk_cksums{};
      std::size_t pos = 0U;
      while (pos < flat_frames.size() && io_status.has_value()) {
        const std::size_t count = std::min(max_chunk, flat_frames.size() - pos);
        const std::uint32_t first_frame_no = wal.hdr_.max_frame + 1U;
        WalChecksum running_cksum = wal.hdr_.frame_checksum;
        const MutableByteView scratch = wal.frame_write_scratch_.mutable_view();
        for (std::size_t b = 0U; b < count; ++b) {
          const BatchFrame& bf = flat_frames[pos + b];
          const std::size_t slot_offset = b * frame_size;
          io_status = EncodeWalFrameHeader(
              bf.page_number, bf.commit_db_size, wal.hdr_.salt, order, running_cksum, bf.bytes,
              scratch.subspan(slot_offset, kWalFrameHeaderSize).first<24U>());
          if (!io_status.has_value()) {
            break;
          }
          std::memcpy(scratch.data() + slot_offset + kWalFrameHeaderSize, bf.bytes.data(),
                      bf.bytes.size());
          chunk_cksums[b] = running_cksum;
        }
        if (!io_status.has_value()) {
          break;
        }
        const std::uint64_t offset = WalFrameOffset(first_frame_no, wal.page_size_);
        io_status = wal.wal_file_->WriteAt(
            wal.frame_write_scratch_.view().first(count * frame_size), FileOffset{offset});
        if (!io_status.has_value()) {
          break;
        }
        for (std::size_t b = 0U; b < count; ++b) {
          const std::uint32_t frame_no = first_frame_no + static_cast<std::uint32_t>(b);
          io_status = wal.AppendToIndex(frame_no, flat_frames[pos + b].page_number);
          if (!io_status.has_value()) {
            break;
          }
          wal.hdr_.max_frame = frame_no;
          wal.hdr_.frame_checksum = chunk_cksums[b];
        }
        pos += count;
      }
    }

    if (io_status.has_value() && validated.strongest_sync.has_value()) {
      io_status =
          wal.wal_file_->Sync(SyncOptions{.mode = *validated.strongest_sync, .data_only = false});
    }

    if (io_status.has_value()) {
      wal.hdr_.page_count = validated.batch_commit_page_count;
      ++wal.hdr_.change_counter;
      io_status = wal.WriteIndexHeader();
    }

    if (!io_status.has_value()) {
      if (wal.hdr_.max_frame != wal.write_start_hdr_.max_frame) {
        wal.hdr_ = wal.write_start_hdr_;
        [[maybe_unused]] const auto cleaned = wal.CleanupHash();
      }
      for (const AcceptedTx& tx : validated.accepted) {
        tx.entry->outcome = std::unexpected(io_status.error());
      }
    } else {
      const WalIndexHeader published_hdr = wal.hdr_;
      batches_committed.fetch_add(1U, std::memory_order_relaxed);
      transactions_committed.fetch_add(validated.accepted.size(), std::memory_order_relaxed);
      if (validated.strongest_sync.has_value()) {
        syncs_performed.fetch_add(1U, std::memory_order_relaxed);
      }
      UpdateAtomicMax(max_batch_size, validated.accepted.size());

      const bool multi_tx_batch = validated.accepted.size() > 1U;
      for (AcceptedTx& tx : validated.accepted) {
        if (multi_tx_batch) {
          tx.validation.other_committed = true;
          for (std::size_t idx = 0U; idx < validated.batch_written_pages.size(); ++idx) {
            if (idx >= tx.written_begin && idx < tx.written_end) {
              continue;
            }
            RecordOtherWrittenPage(tx.validation, validated.batch_written_pages[idx]);
          }
        }
        tx.entry->final_hdr = published_hdr;
        tx.entry->outcome = WalConcurrentGroupCommitResult{
            .committed = true,
            .fallback_solo = false,
            .validation = std::move(tx.validation),
            .commit_page_count = validated.batch_commit_page_count,
        };
      }
    }
  }
}

std::shared_ptr<Wal::GroupCommitQueue> Wal::EnsureGroupCommitQueue() {
  if (heap_shm_mode_ || shm_regions_.empty() || shm_regions_[0].empty()) {
    return nullptr;
  }
  const auto key = reinterpret_cast<std::uintptr_t>(shm_regions_[0].data());
  if (group_commit_queue_ != nullptr && group_commit_key_ == key) {
    return group_commit_queue_;
  }
  GroupCommitQueue::Registry& registry = GroupCommitQueue::GlobalRegistry();
  const std::scoped_lock lock{registry.mu};
  if (registry.queues.size() > 64U) {
    std::erase_if(registry.queues, [](const auto& kv) { return kv.second.expired(); });
  }
  auto& slot = registry.queues[key];
  std::shared_ptr<GroupCommitQueue> queue = slot.lock();
  if (queue == nullptr) {
    queue = std::make_shared<GroupCommitQueue>();
    slot = queue;
  }
  group_commit_queue_ = queue;
  group_commit_key_ = key;
  return queue;
}

void Wal::ReleaseGroupCommitQueue() noexcept {
  group_commit_queue_.reset();
  group_commit_key_ = 0U;
}

WalGroupCommitStats Wal::group_commit_stats() const noexcept {
  if (group_commit_queue_ == nullptr) {
    return {};
  }
  return WalGroupCommitStats{
      .batches_committed = group_commit_queue_->batches_committed.load(std::memory_order_acquire),
      .transactions_committed =
          group_commit_queue_->transactions_committed.load(std::memory_order_acquire),
      .syncs_performed = group_commit_queue_->syncs_performed.load(std::memory_order_acquire),
      .max_batch_size = group_commit_queue_->max_batch_size.load(std::memory_order_acquire),
  };
}

Result<WalConcurrentGroupCommitResult> Wal::CommitConcurrentGrouped(
    const WalConcurrentGroupCommitRequest& request) try {
  if (read_only_ || heap_shm_mode_) {
    return std::unexpected(Error::Create(ErrorCode::ReadOnly, "cannot write on a read-only WAL"));
  }
  if (read_lock_ < 0) {
    return std::unexpected(Misuse("WAL concurrent commit requires an active read transaction"));
  }
  if (write_lock_) {
    return std::unexpected(Misuse("WAL write transaction is already active"));
  }
  if (request.frames.empty() || request.dirty_page1 || request.image_size_changed ||
      read_lock_ == 0 || shm_regions_.empty() || shm_regions_[0].empty()) {
    return WalConcurrentGroupCommitResult{.fallback_solo = true};
  }
  if (IsFlagInterrupted(request.interrupt_flag)) {
    return std::unexpected(Interrupted("concurrent commit was interrupted"));
  }

  const std::shared_ptr<GroupCommitQueue> queue = EnsureGroupCommitQueue();
  if (queue == nullptr) {
    return WalConcurrentGroupCommitResult{.fallback_solo = true};
  }

  PendingEntry self{};
  self.req = &request;
  self.snapshot_hdr = hdr_;

  // Phase 1: Either complete as a Follower behind an active Leader holding WAL_WRITE_LOCK, OR
  // acquire OS WAL_WRITE_LOCK ourselves and become the active Leader.
  //
  // Critical invariants:
  // 1. `queue->active_leader` tracks exact owner identity (`&self`) so overlapping/displaced
  //    leaders can never clobber a live Leader's ownership or evict its pending followers.
  // 2. `queue->active_leader` is NEVER held across `busy_handler` sleeps. If an external writer
  //    (BEGIN IMMEDIATE, CHECKPOINT, or another process) holds WAL_WRITE_LOCK, leadership is
  //    released and queued followers wake to enforce their own `busy_timeout` / `busy_handler` /
  //    `interrupt_flag` independently — preventing cross-connection deadlocks and starvation.
  bool holds_leadership = false;
  auto acquired =
      queue->AcquireLeadershipOrCompleteFollower(*this, self, request, holds_leadership);
  if (!acquired.has_value()) {
    return std::unexpected(std::move(acquired.error()));
  }
  if (acquired->has_value()) {
    return std::move(**acquired);
  }

  // Phase 2: We now hold BOTH OS WAL_WRITE_LOCK (`write_lock_ == true`) AND
  // `queue->active_leader == &self`. Use an RAII guard so ANY exit path (including non-`bad_alloc`
  // exceptions) ALWAYS restores leader header/cache state, releases WAL_WRITE_LOCK, completes all
  // stolen followers, and hands off leadership.
  std::vector<PendingEntry*> batch;
  const WalIndexHeader saved_leader_hdr = hdr_;
  const bool saved_has_valid_header = has_valid_header_;

  struct LeaderCleanupGuard final {
    Wal* wal = nullptr;
    GroupCommitQueue* queue = nullptr;
    PendingEntry* self_entry = nullptr;
    std::vector<PendingEntry*>* batch = nullptr;
    WalIndexHeader saved_hdr{};
    bool saved_valid_header = false;
    bool active = true;

    ~LeaderCleanupGuard() noexcept {
      if (!active) {
        return;
      }
      if (wal->write_lock_) {
        bool cleanup_ok = true;
        if (wal->hdr_.max_frame != wal->write_start_hdr_.max_frame) {
          wal->hdr_ = wal->write_start_hdr_;
          try {
            [[maybe_unused]] const auto cleaned = wal->CleanupHash();
          } catch (...) {
            cleanup_ok = false;
          }
        }
        wal->hdr_ = saved_hdr;
        wal->write_start_hdr_ = saved_hdr;
        wal->has_valid_header_ = cleanup_ok && saved_valid_header;
        if (wal->has_valid_header_) {
          wal->CacheHeaderWords();
        }
        wal->write_lock_ = false;
        wal->UnlockSlotsNoThrow(kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive);
      }
      const std::scoped_lock lock{queue->mu};
      for (std::size_t idx = 1U; idx < batch->size(); ++idx) {
        PendingEntry* const follower = (*batch)[idx];
        if (!follower->completed) {
          follower->outcome = std::unexpected(Error::OutOfMemory());
          follower->completed = true;
          follower->cv.notify_one();
        }
      }
      queue->HandoffLeadershipLocked(self_entry);
    }
  };
  LeaderCleanupGuard cleanup_guard{
      .wal = this,
      .queue = queue.get(),
      .self_entry = &self,
      .batch = &batch,
      .saved_hdr = saved_leader_hdr,
      .saved_valid_header = saved_has_valid_header,
      .active = holds_leadership,
  };

  // Steal all currently queued followers into this wave's batch.
  {
    const std::scoped_lock lock{queue->mu};
    batch.reserve(1U + queue->pending.size());
    batch.push_back(&self);
    batch.insert(batch.end(), queue->pending.begin(), queue->pending.end());
    queue->pending.clear();
  }

  // Refresh live -shm header once under WAL_WRITE_LOCK.
  ShmBarrier();
  const WalIndexHeader live = LoadLiveHeader(0U);
  const WalIndexHeader live_copy = LoadLiveHeader(1U);
  const std::uint16_t leader_encoded_page_size = EncodeWalIndexPageSize(page_size_);

  if (live != live_copy || !ValidateWalIndexHeader(live)) {
    const Error conflict = Busy("concurrent transaction conflict (snapshot out of date)");
    for (PendingEntry* const entry : batch) {
      entry->outcome = std::unexpected(conflict);
    }
  } else {
    hdr_ = live;
    write_start_hdr_ = live;

    GroupCommitQueue::BatchValidationResult validated{};
    queue->ValidateBatch(*this, live, leader_encoded_page_size, batch, validated);
    queue->FlushAcceptedBatch(*this, validated);
  }

  // Release OS WAL_WRITE_LOCK and synchronize leader's local header & cached header words!
  write_lock_ = false;
  UnlockSlotsNoThrow(kWalWriteLock, 1U, SharedMemoryLockMode::Exclusive);
  if (self.outcome.has_value() && self.outcome->committed) {
    hdr_ = self.final_hdr;
    write_start_hdr_ = hdr_;
    has_valid_header_ = true;
    CacheHeaderWords();
  } else {
    hdr_ = saved_leader_hdr;
    write_start_hdr_ = hdr_;
    has_valid_header_ = saved_has_valid_header;
    if (has_valid_header_) {
      CacheHeaderWords();
    }
  }

  // Complete all followers in this wave and seamlessly pass leadership if more waiters arrived.
  {
    const std::scoped_lock lock{queue->mu};
    for (std::size_t idx = 1U; idx < batch.size(); ++idx) {
      batch[idx]->completed = true;
      batch[idx]->cv.notify_one();
    }
    queue->HandoffLeadershipLocked(&self);
  }
  cleanup_guard.active = false;

  return std::move(self.outcome);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

}  // namespace modern_sqlite
