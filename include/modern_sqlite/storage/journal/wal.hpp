#ifndef MODERN_SQLITE_STORAGE_JOURNAL_WAL_HPP_
#define MODERN_SQLITE_STORAGE_JOURNAL_WAL_HPP_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/storage/journal/wal_format.hpp"
#include "modern_sqlite/storage/page_bitvec.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite {

struct WalFrameWrite {
  PageNumber page_number{1};
  ByteView bytes;
};

struct WalConcurrentCommitValidation {
  bool other_committed = false;
  bool other_wrote_page1 = false;
  bool other_written_pages_overflow = false;
  std::uint32_t live_page_count = 0;
  std::uint32_t live_page1_frame = 0;
  std::vector<PageNumber> other_written_pages{};
};

struct WalGroupCommitStats {
  std::uint64_t batches_committed = 0;
  std::uint64_t transactions_committed = 0;
  std::uint64_t syncs_performed = 0;
  std::uint64_t max_batch_size = 0;
};

struct WalConcurrentGroupCommitRequest {
  std::span<const WalFrameWrite> frames;
  const PageBitvec* touched_pages = nullptr;
  bool read_page1 = false;
  bool dirty_page1 = false;
  bool image_size_changed = false;
  std::uint32_t snapshot_page_count = 0;
  std::uint32_t current_page_count = 0;
  std::optional<SyncMode> sync_mode = std::nullopt;
  const BusyHandler* busy_handler = nullptr;
  const std::atomic<bool>* interrupt_flag = nullptr;
};

struct WalConcurrentGroupCommitResult {
  bool committed = false;
  bool fallback_solo = false;
  WalConcurrentCommitValidation validation{};
  std::uint32_t commit_page_count = 0;
};

struct WalSavepoint {
  std::uint32_t max_frame = 0;
  std::uint32_t page_count = 0;
  WalChecksum frame_checksum{};
  std::uint32_t checkpoint_sequence = 0;

  constexpr bool operator==(const WalSavepoint&) const noexcept = default;
};

// Coordinates SQLite 3.54.0 compatible WAL (-wal) and WAL-index (-shm) state.
// Externally serialized per connection; Vfs and db_file must outlive Wal.
class Wal final {
 public:
  [[nodiscard]] static Result<std::unique_ptr<Wal>> Open(Vfs& vfs, File& db_file,
                                                         std::string_view db_path,
                                                         ByteCount page_size, bool read_only);

  Wal(Vfs& vfs, File& db_file, std::string wal_path, std::unique_ptr<File> wal_file,
      ByteCount page_size, bool read_only);
  Wal(const Wal&) = delete;
  Wal& operator=(const Wal&) = delete;
  Wal(Wal&&) = delete;
  Wal& operator=(Wal&&) = delete;
  ~Wal();

  [[nodiscard]] Status BeginReadTransaction(bool& snapshot_changed, bool use_wal = false,
                                            const std::atomic<bool>* interrupt_flag = nullptr,
                                            bool for_concurrent = false);
  // Zero-Result steady-state fast path when the WAL-index header is unchanged and uncontended.
  [[nodiscard]] bool TryBeginReadTransactionUnchangedFast() noexcept;
  [[nodiscard]] Status EndReadTransaction();
  [[nodiscard]] bool TryEndReadTransactionFast() noexcept;

  [[nodiscard]] Result<std::optional<std::uint32_t>> FindFrame(PageNumber page_number);
  [[nodiscard]] Status ReadFrame(std::uint32_t frame_number, MutableByteView output);

  [[nodiscard]] Status BeginWriteTransaction();
  [[nodiscard]] Result<WalConcurrentCommitValidation> BeginConcurrentCommit(
      const PageBitvec* touched_pages, bool read_page1, bool dirty_page1, bool image_size_changed,
      std::uint32_t snapshot_page_count);
  [[nodiscard]] Result<WalConcurrentGroupCommitResult> CommitConcurrentGrouped(
      const WalConcurrentGroupCommitRequest& request);
  [[nodiscard]] WalGroupCommitStats group_commit_stats() const noexcept;
  [[nodiscard]] Status AbortConcurrentCommit();
  [[nodiscard]] Status UndoConcurrentCommit();
  [[nodiscard]] Status EndWriteTransaction();

  [[nodiscard]] WalSavepoint Savepoint() const noexcept;
  [[nodiscard]] Status RollbackToSavepoint(const WalSavepoint& savepoint);
  [[nodiscard]] Status Undo();

  [[nodiscard]] Status AppendFrames(std::span<const WalFrameWrite> frames,
                                    std::uint32_t db_size_on_commit,
                                    std::optional<SyncMode> sync_mode);

  [[nodiscard]] Result<WalCheckpointResult> Checkpoint(WalCheckpointMode mode,
                                                       const BusyHandler* busy_handler,
                                                       const std::atomic<bool>* interrupt_flag,
                                                       std::optional<SyncMode> sync_mode);

  [[nodiscard]] Status Close(bool sync_on_close, SyncMode sync_mode = SyncMode::Normal);
  void Detach() noexcept;
  void SetPageSizeIfEmpty(ByteCount page_size) noexcept;

  [[nodiscard]] bool in_read_transaction() const noexcept { return read_lock_ >= 0; }
  [[nodiscard]] bool holds_wal_read_mark_slot() const noexcept { return read_lock_ > 0; }
  [[nodiscard]] bool in_write_transaction() const noexcept { return write_lock_; }
  [[nodiscard]] bool heap_shm_mode() const noexcept { return heap_shm_mode_; }
  [[nodiscard]] bool has_readable_frames() const noexcept {
    return read_lock_ > 0 && hdr_.max_frame != 0U;
  }
  [[nodiscard]] std::uint32_t max_frame() const noexcept { return hdr_.max_frame; }
  [[nodiscard]] std::uint32_t page_count() const noexcept { return hdr_.page_count; }
  [[nodiscard]] ByteCount page_size() const noexcept { return page_size_; }
  [[nodiscard]] const WalIndexHeader& header() const noexcept { return hdr_; }

 private:
  struct ReadMarkSlot {
    std::uint32_t index = 0;
  };

  struct HeapWalFingerprint {
    bool has_wal_file = false;
    std::uint64_t wal_size = 0U;
    bool has_wal_header = false;
    std::array<std::byte, kWalHeaderSize> wal_header{};
    bool has_next_frame_header = false;
    std::array<std::byte, kWalFrameHeaderSize> next_frame_header{};

    [[nodiscard]] bool operator==(const HeapWalFingerprint&) const noexcept = default;
  };

  class ShmLockGuard final {
   public:
    ShmLockGuard(Wal& wal, std::uint8_t first_slot, std::uint8_t count,
                 SharedMemoryLockMode mode) noexcept
        : wal_(&wal), first_slot_(first_slot), count_(count), mode_(mode) {}
    ShmLockGuard(const ShmLockGuard&) = delete;
    ShmLockGuard& operator=(const ShmLockGuard&) = delete;
    ShmLockGuard(ShmLockGuard&& other) noexcept
        : wal_(other.wal_),
          first_slot_(other.first_slot_),
          count_(other.count_),
          mode_(other.mode_) {
      other.wal_ = nullptr;
    }
    ShmLockGuard& operator=(ShmLockGuard&&) = delete;
    ~ShmLockGuard() noexcept { Release(); }

    void Release() noexcept {
      if (wal_ != nullptr) {
        wal_->UnlockSlotsNoThrow(first_slot_, count_, mode_);
        wal_ = nullptr;
      }
    }

   private:
    Wal* wal_ = nullptr;
    std::uint8_t first_slot_ = 0;
    std::uint8_t count_ = 0;
    SharedMemoryLockMode mode_ = SharedMemoryLockMode::Exclusive;
  };

  [[nodiscard]] Status EnsureWalFileOpen(bool create_if_missing);
  [[nodiscard]] Status EnterHeapShmMode();
  [[nodiscard]] Result<HeapWalFingerprint> ProbeHeapWalFingerprint();
  [[nodiscard]] Status RefreshHeapIndexIfNeeded(bool& snapshot_changed,
                                                const std::atomic<bool>* interrupt_flag);
  void ShmBarrier() noexcept;
  [[nodiscard]] Result<MutableByteView> MapRegion(std::uint32_t region_index, bool extend,
                                                  bool allow_heap_fallback = false);
  [[nodiscard]] Status LockSlots(std::uint8_t first_slot, std::uint8_t count,
                                 SharedMemoryLockMode mode);
  void UnlockSlotsNoThrow(std::uint8_t first_slot, std::uint8_t count,
                          SharedMemoryLockMode mode) noexcept;
  [[nodiscard]] Status BusyLockSlots(std::uint8_t first_slot, std::uint8_t count,
                                     const BusyHandler* busy_handler,
                                     const std::atomic<bool>* interrupt_flag,
                                     std::uint32_t& busy_attempts);

  [[nodiscard]] Result<bool> TryReadIndexHeader(bool& snapshot_changed,
                                                bool allow_heap_fallback = false);
  [[nodiscard]] Status ReadIndexHeader(bool& snapshot_changed,
                                       const std::atomic<bool>* interrupt_flag,
                                       bool allow_heap_fallback = false);
  [[nodiscard]] Status RecoverIndex(const std::atomic<bool>* interrupt_flag);
  [[nodiscard]] Status WriteIndexHeader();
  [[nodiscard]] Status AppendToIndex(std::uint32_t frame_number, PageNumber page_number);
  [[nodiscard]] Status CleanupHash();
  [[nodiscard]] Status RestartHeader();
  [[nodiscard]] Status RestartLogForWrite();
  [[nodiscard]] Status WriteWalFileHeader();

  [[nodiscard]] std::uint32_t LoadBackfill() const noexcept;
  void StoreBackfill(std::uint32_t value) noexcept;
  void StoreBackfillAttempted(std::uint32_t value) noexcept;
  [[nodiscard]] std::uint32_t LoadReadMark(std::size_t index) const noexcept;
  void StoreReadMark(ReadMarkSlot slot, std::uint32_t value) noexcept;
  [[nodiscard]] WalIndexHeader LoadLiveHeader(std::size_t copy_index) const noexcept;
  void CacheHeaderWords() noexcept;
  [[nodiscard]] bool LiveHeaderMatchesCached(std::size_t copy_index) const noexcept;

  struct GroupCommitQueue;
  [[nodiscard]] std::shared_ptr<GroupCommitQueue> EnsureGroupCommitQueue();
  void ReleaseGroupCommitQueue() noexcept;

  Vfs& vfs_;
  File& db_file_;
  std::string wal_path_;
  std::unique_ptr<File> wal_file_;
  ByteCount page_size_{4096};
  bool read_only_ = false;
  bool heap_shm_mode_ = false;
  bool closed_ = false;
  bool has_valid_header_ = false;
  bool write_lock_ = false;
  int read_lock_ = -1;
  std::uint32_t preferred_read_slot_ = 1U;
  std::uint32_t checkpoint_sequence_ = 0;
  WalIndexHeader hdr_{};
  WalIndexHeader write_start_hdr_{};
  WalIndexHeader concurrent_commit_snapshot_hdr_{};
  std::array<std::uint32_t, kWalIndexHdrSize / sizeof(std::uint32_t)> cached_hdr_words_{};
  std::optional<HeapWalFingerprint> heap_wal_fingerprint_{};
  std::vector<ByteBuffer> heap_shm_regions_;
  std::vector<MutableByteView> shm_regions_;
  ByteBuffer frame_write_scratch_;
  std::shared_ptr<GroupCommitQueue> group_commit_queue_;
  std::uintptr_t group_commit_key_ = 0U;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_STORAGE_JOURNAL_WAL_HPP_
