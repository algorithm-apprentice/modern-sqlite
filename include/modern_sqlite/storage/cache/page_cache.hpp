#ifndef MODERN_SQLITE_STORAGE_CACHE_PAGE_CACHE_HPP_
#define MODERN_SQLITE_STORAGE_CACHE_PAGE_CACHE_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite {

class PageCache;
class PageCacheTestPeer;
class Pager;

class PageFrame final {
 public:
  struct HeaderHint {
    std::uint64_t key = 0;
    std::uint64_t word0 = 0;
    std::uint64_t word1 = 0;
  };

  struct IndexPivotHint {
    std::uint64_t key = 0;
    std::uint16_t cell_count = 0;
    // 0 = empty, 1 = warmed, 2 = int64 interior, 3 = ineligible, 4 = text interior,
    // 5 = table leaf bounds (pivots[0..1], prefix_len=dense), 6 = table interior pivots[0..14],
    // 7 = int64 index leaf fence bounds (pivots[0..1]),
    // 8 = text index leaf fence bounds (pivots[0..1], optional homog rowid bounds in pivots[2..4]
    //     when pivots[9]==0, or 7 sample words in pivots[2..8] with packed indices in
    //     pivots[9..10]).
    std::uint8_t state = 0;
    std::uint8_t prefix_len = 0;
    std::uint64_t prefix_word = 0;
    std::array<std::int64_t, 15> pivots{};

    void Clear() noexcept {
      key = 0U;
      cell_count = 0U;
      state = 0U;
      prefix_len = 0U;
      prefix_word = 0U;
    }
  };

  PageFrame(const PageFrame&) = delete;
  PageFrame& operator=(const PageFrame&) = delete;
  PageFrame(PageFrame&&) = delete;
  PageFrame& operator=(PageFrame&&) = delete;
  ~PageFrame() = default;

  [[nodiscard]] PageNumber page_number() const noexcept { return page_number_; }
  [[nodiscard]] ByteView bytes() const noexcept { return ByteView{cached_view_}; }
  [[nodiscard]] bool dirty() const noexcept { return dirty_; }
  [[nodiscard]] const HeaderHint& header_hint() const noexcept { return header_hint_; }
  void SetHeaderHint(HeaderHint hint) const noexcept { header_hint_ = hint; }
  [[nodiscard]] IndexPivotHint& index_pivot_hint() const noexcept { return index_pivot_hint_; }
  void ClearPivotHint() noexcept { index_pivot_hint_.Clear(); }
  void ClearHeaderHintOnly() noexcept { header_hint_.key = 0U; }
  void ClearHeaderHint() noexcept {
    header_hint_.key = 0U;
    index_pivot_hint_.Clear();
  }

 private:
  friend class PageCache;
  friend class Pager;

  PageFrame(PageNumber page_number, ByteBuffer bytes) noexcept
      : page_number_(page_number), bytes_(std::move(bytes)) {
    cached_view_ = bytes_.mutable_view();
  }

  void SetBytes(ByteBuffer bytes) noexcept {
    bytes_ = std::move(bytes);
    cached_view_ = bytes_.mutable_view();
  }

  // Hot read/write metadata packed into the opening bytes of PageCache::Entry so
  // peek, header-hint check, and unpinned dirty borrow hit a single cache line,
  // and leaf bounds (index_pivot_hint_.{key..pivots[4]}) sit in the adjacent line.
  MutableByteView cached_view_{};
  mutable HeaderHint header_hint_{};
  PageNumber page_number_;
  bool dirty_ = false;
  bool dont_write_ = false;
  mutable IndexPivotHint index_pivot_hint_{};
  ByteBuffer bytes_;
};

struct PageCacheOptions {
  ByteCount page_size;
  std::size_t capacity_pages = 0;
};

struct PageWritebackRequest {
  PageNumber page_number;
  bool journal_sync_required = false;
};

struct PageCachePressure {
  std::size_t excess_pages = 0;
  std::optional<PageWritebackRequest> writeback;
};

// Externally serialized. The cache must outlive every pin, and references or
// byte views obtained from a pin remain valid only while that pin lives.
class PageCache final {
 private:
  friend class Pager;
  friend class PageCacheTestPeer;

  struct Entry;
  struct ConstructionKey final {};

 public:
  class Pin final {
   public:
    Pin(const Pin&) = delete;
    Pin& operator=(const Pin&) = delete;
    Pin(Pin&& other) noexcept
        : cache_(std::exchange(other.cache_, nullptr)),
          entry_(std::exchange(other.entry_, nullptr)),
          frame_(std::exchange(other.frame_, nullptr)),
          exclusive_(std::exchange(other.exclusive_, false)) {}
    Pin& operator=(Pin&& other) noexcept {
      if (this == &other) {
        return *this;
      }
      if (cache_ != nullptr) {
        Reset();
      }
      cache_ = std::exchange(other.cache_, nullptr);
      entry_ = std::exchange(other.entry_, nullptr);
      frame_ = std::exchange(other.frame_, nullptr);
      exclusive_ = std::exchange(other.exclusive_, false);
      return *this;
    }
    ~Pin() {
      if (cache_ != nullptr) {
        Reset();
      }
    }

    [[nodiscard]] const PageFrame& frame() const noexcept { return *frame_; }
    [[nodiscard]] const PageFrame* operator->() const noexcept { return frame_; }
    [[nodiscard]] const PageFrame& operator*() const noexcept { return *frame_; }
    // The returned view must not outlive this pin or a subsequent MarkClean().
    [[nodiscard]] Result<MutableByteView> mutable_bytes();

    [[nodiscard]] Status MarkDirty();
    [[nodiscard]] Status MarkClean();
    [[nodiscard]] Status MarkNeedsSync();
    [[nodiscard]] Status MarkDontWrite();
    [[nodiscard]] bool exclusive() const noexcept { return exclusive_; }
    [[nodiscard]] bool sole() const noexcept;
    [[nodiscard]] bool needs_sync() const noexcept;
    [[nodiscard]] bool dont_write() const noexcept;

   private:
    friend class PageCache;
    friend class Pager;

    Pin(PageCache& cache, Entry& entry, const PageFrame& frame, bool exclusive) noexcept
        : cache_(&cache), entry_(&entry), frame_(&frame), exclusive_(exclusive) {}

    [[nodiscard]] MutableByteView MutableBytesForSoleDirtyPager(
        bool preserve_header_hint = false) const noexcept;
    void Reset() noexcept;

    PageCache* cache_;
    Entry* entry_;
    const PageFrame* frame_;
    bool exclusive_ = false;
  };

  [[nodiscard]] static Result<std::unique_ptr<PageCache>> Create(PageCacheOptions options);

  explicit PageCache(ConstructionKey, PageCacheOptions options) noexcept
      : page_size_(options.page_size), capacity_pages_(options.capacity_pages) {}
  PageCache(const PageCache&) = delete;
  PageCache& operator=(const PageCache&) = delete;
  PageCache(PageCache&&) = delete;
  PageCache& operator=(PageCache&&) = delete;
  ~PageCache();

  [[nodiscard]] Result<Pin> Insert(PageNumber page_number, ByteBuffer bytes);
  [[nodiscard]] Result<Pin> InsertExclusive(PageNumber page_number, ByteBuffer bytes);
  [[nodiscard]] Result<std::optional<Pin>> Lookup(PageNumber page_number);
  [[nodiscard]] Result<std::optional<Pin>> LookupExclusive(PageNumber page_number);
  [[nodiscard]] std::optional<Pin> TryLookupFast(PageNumber page_number) noexcept;
  [[nodiscard]] std::optional<Pin> TryLookupExclusiveFast(PageNumber page_number) noexcept;
  class BorrowableSlot final {
   public:
    BorrowableSlot() noexcept = default;
    [[nodiscard]] const PageFrame* frame() const noexcept { return frame_; }
    [[nodiscard]] bool valid() const noexcept { return frame_ != nullptr && entry_ != nullptr; }

   private:
    friend class PageCache;
    friend class Pager;

    BorrowableSlot(const PageFrame* frame, Entry* entry) noexcept : frame_(frame), entry_(entry) {}

    const PageFrame* frame_ = nullptr;
    Entry* entry_ = nullptr;
  };

  [[nodiscard]] const PageFrame* TryPeekCachedFrameFast(PageNumber page_number) const noexcept {
    const std::uint32_t pg = page_number.value();
    if (pg < direct_pages_.size()) [[likely]] {
      const Entry* const entry = direct_pages_[pg];
      if (exclusive_pin_count_ == 0U) [[likely]] {
        return entry != nullptr ? &entry->frame : nullptr;
      }
      return (entry != nullptr && !entry->exclusively_pinned) ? &entry->frame : nullptr;
    }
    return TryPeekCachedFrameSlow(page_number);
  }
  [[nodiscard]] const PageFrame* TryPeekCachedFrameSlow(PageNumber page_number) const noexcept;
  [[nodiscard]] inline BorrowableSlot TryPeekBorrowableSlotFast(
      PageNumber page_number) const noexcept;
  [[nodiscard]] BorrowableSlot TryPeekBorrowableSlotSlow(PageNumber page_number) const noexcept;
  struct UnpinnedDirtyBorrowOptions {
    bool preserve_header_hint = false;
    bool preserve_pivot_hint = false;
    bool require_needs_sync = false;
    bool allow_clean_to_dirty = false;
  };
  [[nodiscard]] MutableByteView TryBorrowUnpinnedDirtyBytes(
      PageNumber page_number, UnpinnedDirtyBorrowOptions options) noexcept;
  [[nodiscard]] inline MutableByteView TryBorrowUnpinnedAlreadyDirtySlot(
      BorrowableSlot slot, PageNumber page_number, bool preserve_header_hint,
      bool preserve_pivot_hint) noexcept;
  [[nodiscard]] bool IsPageDirtyForPager(PageNumber page_number) const noexcept;
  [[nodiscard]] Status Discard(PageNumber page_number);
  [[nodiscard]] Status DiscardAfter(std::uint32_t page_count);
  [[nodiscard]] Status Clear();
  [[nodiscard]] std::size_t ReclaimClean() noexcept;
  void SetCapacityPages(std::size_t capacity_pages) noexcept;
  void ClearSyncFlags() noexcept;

  [[nodiscard]] std::optional<PageWritebackRequest> writeback_candidate() const noexcept;
  [[nodiscard]] PageCachePressure pressure() const noexcept;
  [[nodiscard]] ByteCount page_size() const noexcept { return page_size_; }
  [[nodiscard]] std::size_t capacity_pages() const noexcept { return capacity_pages_; }
  [[nodiscard]] std::size_t page_count() const noexcept { return active_page_count_; }
  [[nodiscard]] std::size_t allocated_slot_count() const noexcept { return entries_.size(); }
  [[nodiscard]] std::size_t peak_allocated_slot_count() const noexcept {
    return peak_allocated_slot_count_;
  }
  [[nodiscard]] std::size_t dirty_page_count() const noexcept { return dirty_page_count_; }
  [[nodiscard]] std::size_t pin_count() const noexcept { return total_pin_count_; }
  [[nodiscard]] std::size_t exclusive_pin_count() const noexcept { return exclusive_pin_count_; }

 private:
  class Fill final {
   public:
    Fill(const Fill&) = delete;
    Fill& operator=(const Fill&) = delete;
    Fill(Fill&& other) noexcept;
    Fill& operator=(Fill&& other) noexcept;
    ~Fill();

    [[nodiscard]] MutableByteView mutable_bytes() noexcept;
    [[nodiscard]] Result<Pin> Publish(bool exclusive);

   private:
    friend class PageCache;

    Fill(PageCache& cache, Entry& entry, PageNumber page_number) noexcept
        : cache_(&cache), entry_(&entry), page_number_(page_number) {}

    void Reset() noexcept;

    PageCache* cache_;
    Entry* entry_;
    PageNumber page_number_;
  };

  struct PageCacheRekey {
    Pin* pin = nullptr;
    PageNumber final_page;
  };

  struct Entry final {
    Entry(PageNumber page_number, ByteBuffer bytes) noexcept
        : frame(page_number, std::move(bytes)) {}

    Entry(const Entry&) = delete;
    Entry& operator=(const Entry&) = delete;
    Entry(Entry&&) = delete;
    Entry& operator=(Entry&&) = delete;
    ~Entry() = default;

    // PageFrame sits at offset 0 so &entry->frame == entry with zero pointer adjustment,
    // and its opening 64 bytes hold cached_view_, header_hint_, page_number_, dirty_,
    // dont_write_, and index_pivot_hint_.{key, cell_count, state, prefix_len}.
    PageFrame frame;
    std::size_t pin_count = 0;
    Entry* hash_next = nullptr;
    Entry* clean_previous = nullptr;
    Entry* clean_next = nullptr;
    Entry* dirty_previous = nullptr;
    Entry* dirty_next = nullptr;
    Entry* free_next = nullptr;
    bool active = false;
    bool in_clean_list = false;
    bool in_dirty_list = false;
    bool exclusively_pinned = false;
    bool needs_sync = false;
  };

  [[nodiscard]] Result<Fill> PrepareFill(PageNumber page_number);
  [[nodiscard]] Pin PublishFill(Fill& fill, bool exclusive) noexcept;
  void AbortFill(Fill& fill) noexcept;

  [[nodiscard]] Pin Acquire(Entry& entry, bool exclusive) noexcept;
  [[nodiscard]] bool OwnsPinForPager(const Pin& pin) const noexcept;
  [[nodiscard]] Status PromoteExclusiveForPager(Pin& pin);
  [[nodiscard]] Status DemoteExclusiveForPager(Pin& pin);
  [[nodiscard]] Status RestoreBytesForPager(Pin& pin, ByteView bytes);
  [[nodiscard]] std::optional<ByteView> CachedBytesForPager(PageNumber page_number) const noexcept;
  [[nodiscard]] bool NeedsSyncForPager(PageNumber page_number) const noexcept;
  void MarkDirtyForPager(PageNumber page_number) noexcept;
  void MarkNeedsSyncForPager(PageNumber page_number) noexcept;
  [[nodiscard]] bool MarkDontWriteForPager(PageNumber page_number) noexcept;
  [[nodiscard]] Status PermuteExclusiveForPager(std::span<const PageCacheRekey> pages);
  void Release(Entry& entry) noexcept;
  void MarkDirty(Entry& entry) noexcept;
  void MarkClean(Entry& entry) noexcept;
  void MarkNeedsSync(Entry& entry) noexcept;
  void MarkDontWrite(Entry& entry) noexcept;

  [[nodiscard]] Entry* Find(PageNumber page_number) const noexcept;
  [[nodiscard]] std::size_t HashIndex(PageNumber page_number) const noexcept;
  void MaybeGrowHash() noexcept;
  void LinkHash(Entry& entry) noexcept;
  void UnlinkHash(Entry& entry) noexcept;

  [[nodiscard]] Result<Entry*> AcquireFillSlot();
  [[nodiscard]] Result<Entry*> AllocateEntry();
  [[nodiscard]] Entry* TakeFreeSlot() noexcept;
  [[nodiscard]] Entry* TakeCleanVictim() noexcept;
  void RetainOrDestroyFreeSlot(Entry& entry) noexcept;
  void PushFreeSlot(Entry& entry) noexcept;
  void RemoveFreeSlot(Entry& entry) noexcept;
  void DestroyEntry(Entry& entry) noexcept;
  void RemoveActive(Entry& entry) noexcept;
  void ResetEntry(Entry& entry) noexcept;

  void AppendCleanNewest(Entry& entry) noexcept;
  void RemoveClean(Entry& entry) noexcept;
  void AppendDirtyNewest(Entry& entry) noexcept;
  void RemoveDirty(Entry& entry) noexcept;
  void RefreshDirtyRecency(Entry& entry) noexcept;
  void RepairSyncedCandidate() noexcept;
  void EnforceCapacity() noexcept;

  static constexpr std::size_t kInitialHashBuckets = 256;
  static constexpr std::size_t kMaximumDirectPages = 65536;
  static constexpr std::size_t kMaximumPermutationPages = 5;

  // Hot lookup/borrow metadata packed into PageCache's opening 64-byte cache line.
  ByteCount page_size_;
  std::size_t capacity_pages_;
  std::vector<Entry*> direct_pages_;
  std::size_t exclusive_pin_count_ = 0;
  std::size_t total_pin_count_ = 0;
  std::size_t active_page_count_ = 0;
  std::vector<std::unique_ptr<Entry>> entries_;
  std::vector<Entry*> buckets_;
  Entry* free_slots_ = nullptr;
  Entry* clean_oldest_ = nullptr;
  Entry* clean_newest_ = nullptr;
  Entry* dirty_oldest_ = nullptr;
  Entry* dirty_newest_ = nullptr;
  mutable Entry* synced_candidate_ = nullptr;
  std::size_t peak_allocated_slot_count_ = 0;
  std::size_t dirty_page_count_ = 0;
  std::size_t synced_dirty_count_ = 0;
};

inline PageCache::BorrowableSlot PageCache::TryPeekBorrowableSlotFast(
    PageNumber page_number) const noexcept {
  const std::uint32_t pg = page_number.value();
  if (pg < direct_pages_.size()) [[likely]] {
    Entry* const entry = direct_pages_[pg];
    if (exclusive_pin_count_ == 0U) [[likely]] {
      return entry != nullptr ? BorrowableSlot{&entry->frame, entry} : BorrowableSlot{};
    }
    return (entry != nullptr && !entry->exclusively_pinned) ? BorrowableSlot{&entry->frame, entry}
                                                            : BorrowableSlot{};
  }
  return TryPeekBorrowableSlotSlow(page_number);
}

inline MutableByteView PageCache::TryBorrowUnpinnedAlreadyDirtySlot(
    BorrowableSlot slot, PageNumber page_number, bool preserve_header_hint,
    bool preserve_pivot_hint) noexcept {
  Entry* const entry = slot.entry_;
  if (entry == nullptr || entry->frame.page_number_ != page_number || !entry->frame.dirty_ ||
      entry->frame.dont_write_ ||
      (total_pin_count_ != 0U && (entry->pin_count != 0U || entry->exclusively_pinned)))
      [[unlikely]] {
    return {};
  }
  if (!preserve_pivot_hint) {
    entry->frame.ClearPivotHint();
  }
  if (!preserve_header_hint) {
    entry->frame.ClearHeaderHintOnly();
  }
  return entry->frame.cached_view_;
}

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_STORAGE_CACHE_PAGE_CACHE_HPP_
