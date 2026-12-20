#ifndef MODERN_SQLITE_STORAGE_BTREE_WRITER_INTERNAL_HPP_
#define MODERN_SQLITE_STORAGE_BTREE_WRITER_INTERNAL_HPP_

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "cursor_state.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite::btree_internal {

inline constexpr std::size_t kMaximumMutationPages = 32;
inline constexpr std::size_t kStagedCellSlots = 4;
inline constexpr std::size_t kMaximumCellSources = 6;

struct StagedCell {
  std::size_t index;
  ByteView bytes;
  MutableByteView writable_bytes;
};

struct MutationPageRekey {
  std::size_t owner_slot;
  PageNumber final_page;
};

class MutationPageOwner final {
 public:
  explicit MutationPageOwner(Pager& pager, BtreeDatabase* database = nullptr) noexcept;

  MutationPageOwner(const MutationPageOwner&) = delete;
  MutationPageOwner& operator=(const MutationPageOwner&) = delete;
  MutationPageOwner(MutationPageOwner&&) = delete;
  MutationPageOwner& operator=(MutationPageOwner&&) = delete;
  ~MutationPageOwner() = default;

  [[nodiscard]] bool IsActiveFast() const noexcept {
    return pager_ != nullptr && pager_->in_write_transaction() &&
           pager_->state() != PagerState::WriterFinished &&
           pager_->write_transaction_generation() == generation_ &&
           !pager_->write_failure_code().has_value();
  }
  [[nodiscard]] Status CheckActive() const {
    if (IsActiveFast()) [[likely]] {
      return {};
    }
    return CheckActiveSlow();
  }
  [[nodiscard]] Result<std::size_t> AcquireRead(PageNumber page_number);
  [[nodiscard]] Result<std::size_t> AcquireWrite(PageNumber page_number);
  [[nodiscard]] Result<std::size_t> AllocatePage();
  [[nodiscard]] Result<std::size_t> Borrow(PageNumber page_number) const;
  [[nodiscard]] Status Promote(std::size_t slot);
  [[nodiscard]] Status DemoteWrites(std::uint64_t mutation_checkpoint);
  struct SlotDemotion {
    std::size_t slot;
    std::uint64_t mutation_checkpoint;
  };
  [[nodiscard]] Status DemoteSlot(SlotDemotion request);
  [[nodiscard]] Status MarkDontWrite(PageNumber page_number);
  [[nodiscard]] Status RequireSolePin(std::size_t slot) const;
  [[nodiscard]] Status PermutePageNumbers(std::span<const MutationPageRekey> pages);
  void Release(std::size_t slot) noexcept;
  void ReleaseAll() noexcept;
  void ResetForReuse(Pager& pager, BtreeDatabase* database = nullptr) noexcept;

  [[nodiscard]] Result<std::reference_wrapper<const PageFrame>> Frame(std::size_t slot) const {
    if (slot >= pages_.size()) {
      return std::unexpected(Error::Misuse("mutation page slot is out of range"));
    }
    const OwnedPage& page = pages_[slot];
    if (const auto* read = std::get_if<ReadPagePin>(&page.pin); read != nullptr) {
      return std::cref(read->frame());
    }
    if (const auto* write = std::get_if<WritePagePin>(&page.pin); write != nullptr) {
      return std::cref(write->frame());
    }
    return std::unexpected(Error::Misuse("mutation page slot is empty"));
  }

  [[nodiscard]] Result<MutableByteView> MutableBytes(std::size_t slot) {
    if (auto active = CheckActive(); !active.has_value()) [[unlikely]] {
      return std::unexpected(std::move(active.error()));
    }
    if (slot >= pages_.size()) {
      return std::unexpected(Error::Misuse("mutation page slot is out of range"));
    }
    auto* write = std::get_if<WritePagePin>(&pages_[slot].pin);
    if (write == nullptr) {
      return std::unexpected(Error::Misuse("mutation page is not writable"));
    }
    return write->mutable_bytes();
  }

  [[nodiscard]] MutableByteView TryBorrowFastWritable(std::size_t slot,
                                                      bool preserve_header_hint = false) noexcept;

  [[nodiscard]] std::optional<std::size_t> Find(PageNumber page_number) const noexcept {
    for (std::uint32_t mask = occupied_mask_; mask != 0U; mask &= mask - 1U) {
      const auto slot = static_cast<std::size_t>(std::countr_zero(mask));
      if (pages_[slot].page_number == page_number) {
        return slot;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] bool IsWritable(std::size_t slot) const noexcept {
    return slot < pages_.size() && std::holds_alternative<WritePagePin>(pages_[slot].pin);
  }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] Pager& pager() const noexcept { return *pager_; }
  [[nodiscard]] std::uint64_t mutation_sequence() const noexcept { return mutation_sequence_; }
  [[nodiscard]] std::uint64_t operation_checkpoint() const noexcept {
    return operation_checkpoint_;
  }
  void NoteMutation() noexcept { ++mutation_sequence_; }
  void SyncTransactionGeneration() const noexcept {
    generation_ = pager_->write_transaction_generation();
  }
  void MarkRollbackRequiredAfter(ErrorCode code, std::uint64_t checkpoint) noexcept;

 private:
  friend class MutableBtreePage;

  struct OwnedPage {
    PageNumber page_number;
    std::variant<std::monostate, ReadPagePin, WritePagePin> pin;
    std::array<std::optional<StagedCell>, kStagedCellSlots> staged_cells{};
    std::size_t staged_count = 0;
  };

  [[nodiscard]] Status CheckActiveSlow() const;
  [[nodiscard]] Result<std::size_t> EmptySlot() const;

  Pager* pager_;
  BtreeDatabase* database_ = nullptr;
  mutable std::uint64_t generation_;
  std::uint64_t operation_checkpoint_ = 0;
  std::array<OwnedPage, kMaximumMutationPages> pages_{};
  std::uint32_t occupied_mask_ = 0;
  std::size_t size_ = 0;
  std::uint64_t mutation_sequence_ = 0;
};

struct AllocatedBtreePage {
  PageNumber page_number;
  std::size_t owner_slot;
  bool reused_freelist;
};

class TemporaryOwnedPage final {
 public:
  TemporaryOwnedPage(MutationPageOwner& owner, PageNumber page_number, bool temporary) noexcept
      : owner_(&owner), page_number_(page_number), temporary_(temporary) {}

  TemporaryOwnedPage(const TemporaryOwnedPage&) = delete;
  TemporaryOwnedPage& operator=(const TemporaryOwnedPage&) = delete;
  void Keep() noexcept { temporary_ = false; }
  ~TemporaryOwnedPage() {
    if (!temporary_) {
      return;
    }
    const std::optional<std::size_t> slot = owner_->Find(page_number_);
    if (slot.has_value()) {
      owner_->Release(*slot);
    }
  }

 private:
  MutationPageOwner* owner_;
  PageNumber page_number_;
  bool temporary_;
};

inline constexpr std::uint64_t kLeafFreeBytesValidBit = std::uint64_t{1} << 17U;
inline constexpr std::uint64_t kLeafFreeBytesMask = 0x1FFFFULL;

// Overlap-safe for len <= 16 (stages bytes in registers before storing); requires disjoint
// buffers for len > 16.
inline void CopySmallCellBytes(std::byte* dst, const std::byte* src, std::size_t len) noexcept {
  if (len >= 8U && len <= 16U) [[likely]] {
    std::uint64_t lo = 0U;
    std::uint64_t hi = 0U;
    std::memcpy(&lo, src, 8U);
    std::memcpy(&hi, src + (len - 8U), 8U);
    std::memcpy(dst, &lo, 8U);
    std::memcpy(dst + (len - 8U), &hi, 8U);
    return;
  }
  if (len >= 4U && len < 8U) [[likely]] {
    std::uint32_t lo = 0U;
    std::uint32_t hi = 0U;
    std::memcpy(&lo, src, 4U);
    std::memcpy(&hi, src + (len - 4U), 4U);
    std::memcpy(dst, &lo, 4U);
    std::memcpy(dst + (len - 4U), &hi, 4U);
    return;
  }
  if (len > 16U) {
    std::memcpy(dst, src, len);
    return;
  }
  if (len != 0U) {
    const std::byte b0 = src[0];
    const std::byte b1 = src[len >> 1U];
    const std::byte b2 = src[len - 1U];
    dst[0] = b0;
    dst[len >> 1U] = b1;
    dst[len - 1U] = b2;
  }
}

[[nodiscard]] inline std::optional<std::size_t> TryGetCachedLeafFreeBytes(
    const PageFrame& frame, PageNumber page_number, const BtreePageGeometry& geom) noexcept {
  const PageFrame::HeaderHint& hint = frame.header_hint();
  if (hint.key == BtreePageView::HeaderHintKey(page_number, geom) &&
      ((hint.word1 >> 32U) & 1U) == 0U && (hint.word1 & kLeafFreeBytesValidBit) != 0U) {
    return static_cast<std::size_t>(hint.word1 & kLeafFreeBytesMask);
  }
  return std::nullopt;
}

inline void UpdateLeafHeaderHintWithKey(
    const PageFrame& frame, std::uint64_t key, BtreePageType type, std::size_t header_offset,
    std::size_t cell_count, std::size_t content_offset, std::size_t first_freeblock,
    std::size_t fragmented_bytes,
    std::optional<std::size_t> known_free_bytes = std::nullopt) noexcept {
  const std::uint64_t raw_content =
      content_offset == 65536U ? 0U : static_cast<std::uint64_t>(content_offset);
  const std::uint64_t word0 = static_cast<std::uint64_t>(static_cast<std::uint8_t>(type)) |
                              (static_cast<std::uint64_t>(fragmented_bytes) << 8U) |
                              (static_cast<std::uint64_t>(first_freeblock) << 16U) |
                              (static_cast<std::uint64_t>(cell_count) << 32U) |
                              (raw_content << 48U);
  const std::uint64_t free_bits =
      (known_free_bytes.has_value() && *known_free_bytes <= 65536U)
          ? (kLeafFreeBytesValidBit | static_cast<std::uint64_t>(*known_free_bytes))
          : 0U;
  const std::uint64_t word1 = (static_cast<std::uint64_t>(header_offset + 8U) << 33U) | free_bits;
  frame.SetHeaderHint(PageFrame::HeaderHint{
      .key = key,
      .word0 = word0,
      .word1 = word1,
  });
}

inline void UpdateLeafHeaderHint(
    const PageFrame& frame, PageNumber page_number, const BtreePageGeometry& geom,
    BtreePageType type, std::size_t header_offset, std::size_t cell_count,
    std::size_t content_offset, std::size_t first_freeblock, std::size_t fragmented_bytes,
    std::optional<std::size_t> known_free_bytes = std::nullopt) noexcept {
  UpdateLeafHeaderHintWithKey(frame, BtreePageView::HeaderHintKey(page_number, geom), type,
                              header_offset, cell_count, content_offset, first_freeblock,
                              fragmented_bytes, known_free_bytes);
}

inline void UpdateInteriorHeaderHint(const PageFrame& frame, PageNumber page_number,
                                     const BtreePageGeometry& geom, BtreePageType type,
                                     std::size_t header_offset, std::size_t cell_count,
                                     std::size_t content_offset, std::size_t first_freeblock,
                                     std::size_t fragmented_bytes,
                                     PageNumber rightmost_child) noexcept {
  const std::uint64_t raw_content =
      content_offset == 65536U ? 0U : static_cast<std::uint64_t>(content_offset);
  const std::uint64_t word0 = static_cast<std::uint64_t>(static_cast<std::uint8_t>(type)) |
                              (static_cast<std::uint64_t>(fragmented_bytes) << 8U) |
                              (static_cast<std::uint64_t>(first_freeblock) << 16U) |
                              (static_cast<std::uint64_t>(cell_count) << 32U) |
                              (raw_content << 48U);
  const std::uint64_t word1 = (static_cast<std::uint64_t>(header_offset + 12U) << 33U) |
                              (std::uint64_t{1} << 32U) |
                              static_cast<std::uint64_t>(rightmost_child.value());
  frame.SetHeaderHint(PageFrame::HeaderHint{
      .key = BtreePageView::HeaderHintKey(page_number, geom),
      .word0 = word0,
      .word1 = word1,
  });
}

[[nodiscard]] inline bool TryParseFrameHeaderCached(
    const PageFrame& frame, PageNumber expected_page, const BtreePageGeometry& geometry,
    std::optional<BtreePageView>& out, std::optional<std::size_t>* cached_free_out = nullptr,
    std::uint64_t* hint_key_out = nullptr) noexcept {
  const ByteView bytes = frame.bytes();
  if (bytes.size() == geometry.page_size().value() && expected_page.value() != 0U &&
      frame.page_number() == expected_page) {
    const std::uint64_t key = BtreePageView::HeaderHintKey(expected_page, geometry);
    if (hint_key_out != nullptr) {
      *hint_key_out = key;
    }
    const PageFrame::HeaderHint& hint = frame.header_hint();
    if (hint.key == key) {
      if (cached_free_out != nullptr && ((hint.word1 >> 32U) & 1U) == 0U &&
          (hint.word1 & kLeafFreeBytesValidBit) != 0U) {
        *cached_free_out = static_cast<std::size_t>(hint.word1 & kLeafFreeBytesMask);
      }
      out.emplace(
          BtreePageView::FromCachedHeader(bytes, expected_page, geometry, hint.word0, hint.word1));
      return true;
    }
  }
  return false;
}

class BtreeWriteWorkspace;

[[nodiscard]] Result<AllocatedBtreePage> AllocateBtreePage(
    MutationPageOwner& owner, BtreePageGeometry geometry,
    std::optional<PageNumber> nearby = std::nullopt);
[[nodiscard]] Status FreeBtreePage(MutationPageOwner& owner, BtreePageGeometry geometry,
                                   PageNumber page_number);
[[nodiscard]] Result<PageNumber> CreateBtreeRoot(MutationPageOwner& owner,
                                                 BtreePageGeometry geometry, bool table);
[[nodiscard]] Result<std::uint64_t> ClearBtree(MutationPageOwner& owner, BtreePageGeometry geometry,
                                               PageNumber root_page);
[[nodiscard]] Status DropBtree(MutationPageOwner& owner, BtreePageGeometry geometry,
                               PageNumber root_page);

struct FormattedCell {
  ByteView bytes;
  std::size_t payload_size;
  std::optional<PageNumber> first_overflow_page;
};

[[nodiscard]] Result<FormattedCell> FillTableLeafCell(MutationPageOwner& owner,
                                                      BtreePageGeometry geometry,
                                                      BtreeWriteWorkspace& workspace,
                                                      std::int64_t rowid, ByteView payload);
[[nodiscard]] Result<FormattedCell> FillIndexCell(MutationPageOwner& owner,
                                                  BtreePageGeometry geometry,
                                                  BtreeWriteWorkspace& workspace, ByteView payload,
                                                  BtreePageType type,
                                                  std::optional<PageNumber> left_child);
[[nodiscard]] Status ClearCellOverflow(MutationPageOwner& owner, BtreePageGeometry geometry,
                                       const BtreeCellView& cell);

enum class CellLocatorFlags : std::uint8_t {
  Borrowed = 0,
  Copied = 1,
  Staged = 2,
};

struct CellLocator {
  std::uint32_t offset;
  std::uint16_t size;
  std::uint8_t source_slot;
  std::uint8_t flags;
};
static_assert(sizeof(CellLocator) == 8);

class BtreeWriteWorkspace final {
 public:
  // Reconstruction bytes must outlive the workspace's active use.
  [[nodiscard]] static Result<BtreeWriteWorkspace> Create(ByteCount page_size,
                                                          MutableByteView rebuild_scratch);

  BtreeWriteWorkspace(const BtreeWriteWorkspace&) = delete;
  BtreeWriteWorkspace& operator=(const BtreeWriteWorkspace&) = delete;
  BtreeWriteWorkspace(BtreeWriteWorkspace&&) noexcept = default;
  BtreeWriteWorkspace& operator=(BtreeWriteWorkspace&&) noexcept = default;
  ~BtreeWriteWorkspace() = default;

  [[nodiscard]] MutableByteView cell_scratch_with_prefix() noexcept {
    return cell_scratch_.mutable_view();
  }
  [[nodiscard]] MutableByteView cell_scratch() noexcept {
    return cell_scratch_.mutable_view().subspan(4U);
  }
  [[nodiscard]] MutableByteView rebuild_scratch() noexcept { return rebuild_scratch_; }

  [[nodiscard]] std::vector<CellLocator>& balance_cells_scratch() noexcept {
    return balance_cells_scratch_;
  }
  [[nodiscard]] std::optional<ByteBuffer>& balance_copied_scratch() noexcept {
    return balance_copied_scratch_;
  }
  [[nodiscard]] Result<MutableByteView> AcquireBalanceParentOverflow(std::size_t slot,
                                                                     ByteCount page_size);

 private:
  BtreeWriteWorkspace(ByteBuffer cell_scratch, MutableByteView rebuild_scratch) noexcept;

  ByteBuffer cell_scratch_;
  MutableByteView rebuild_scratch_;
  std::vector<CellLocator> balance_cells_scratch_;
  std::optional<ByteBuffer> balance_copied_scratch_;
  std::array<std::optional<ByteBuffer>, 2> balance_parent_overflow_scratch_{};
};

class CellArray;

class MutableBtreePage final {
 public:
  [[nodiscard]] static Result<MutableBtreePage> Open(MutationPageOwner& owner,
                                                     std::size_t owner_slot,
                                                     BtreePageGeometry geometry);
  [[nodiscard]] static Result<MutableBtreePage> OpenParsed(MutationPageOwner& owner,
                                                           std::size_t owner_slot,
                                                           BtreePageGeometry geometry,
                                                           const BtreePageView& view,
                                                           std::size_t free_bytes);
  [[nodiscard]] static Result<MutableBtreePage> Initialize(MutationPageOwner& owner,
                                                           std::size_t owner_slot,
                                                           BtreePageGeometry geometry,
                                                           BtreePageType type);

  MutableBtreePage(const MutableBtreePage&) = delete;
  MutableBtreePage& operator=(const MutableBtreePage&) = delete;
  MutableBtreePage(MutableBtreePage&& other) noexcept;
  MutableBtreePage& operator=(MutableBtreePage&&) = delete;
  ~MutableBtreePage() = default;

  [[nodiscard]] Status Zero(BtreePageType type);
  [[nodiscard]] Status Defragment(std::size_t maximum_fragments, BtreeWriteWorkspace& workspace);
  [[nodiscard]] Result<std::size_t> AllocateSpace(std::size_t size, BtreeWriteWorkspace& workspace);
  [[nodiscard]] Status FreeSpace(std::size_t offset, std::size_t size);
  [[nodiscard]] Status DropCell(std::size_t index);
  [[nodiscard]] Status OverwritePayload(std::size_t index, ByteView payload,
                                        BtreeWriteWorkspace& workspace);
  [[nodiscard]] Status InsertCell(std::size_t index, ByteView cell,
                                  std::optional<PageNumber> left_child, MutableByteView staged_copy,
                                  BtreeWriteWorkspace& workspace, bool cell_trusted = false);
  [[nodiscard]] Status SetRightmostChild(PageNumber child);
  [[nodiscard]] Status Rebuild(const CellArray& cells, std::size_t first, std::size_t count,
                               BtreeWriteWorkspace& workspace);
  [[nodiscard]] Status Edit(const CellArray& cells, std::size_t old_first, std::size_t new_first,
                            std::size_t count, BtreeWriteWorkspace& workspace);
  [[nodiscard]] static Status BalanceQuick(MutableBtreePage& parent, MutableBtreePage& page,
                                           BtreeWriteWorkspace& workspace);
  [[nodiscard]] static Status BalanceNonroot(MutableBtreePage& parent, MutableBtreePage& page,
                                             std::size_t parent_child_index,
                                             MutableByteView parent_overflow,
                                             BtreeWriteWorkspace& workspace, bool parent_is_root,
                                             bool bulk_load = false);
  [[nodiscard]] static Result<MutableBtreePage> BalanceDeeper(MutableBtreePage& root);

  void ClearStagedCells() noexcept;

  [[nodiscard]] PageNumber page_number() const noexcept { return page_number_; }
  [[nodiscard]] BtreePageType type() const noexcept { return type_; }
  [[nodiscard]] bool is_leaf() const noexcept;
  [[nodiscard]] bool is_table() const noexcept;
  [[nodiscard]] std::size_t cell_count() const noexcept { return cell_count_; }
  [[nodiscard]] std::size_t free_bytes() const noexcept { return free_bytes_; }
  [[nodiscard]] std::size_t staged_count() const noexcept {
    return owner_ == nullptr ? 0U : staged_count_;
  }
  [[nodiscard]] std::optional<StagedCell> staged_cell(std::size_t slot) const noexcept;
  [[nodiscard]] std::size_t header_offset() const noexcept { return header_offset_; }
  [[nodiscard]] std::size_t cell_pointer_offset() const noexcept { return cell_pointer_offset_; }

 private:
  friend class CellArray;
  friend class WritableCursor;

  struct NonrootBalancer;

  struct Metadata {
    std::size_t header_offset;
    std::size_t cell_pointer_offset;
    std::size_t cell_count;
    std::size_t free_bytes;
  };

  MutableBtreePage(MutationPageOwner& owner, std::size_t owner_slot, BtreePageGeometry geometry,
                   PageNumber page_number, BtreePageType type, Metadata metadata) noexcept;

  struct FreeSortedRanges {
    std::size_t prefix_first = 0U;
    std::size_t prefix_count = 0U;
    std::size_t suffix_first = 0U;
    std::size_t suffix_count = 0U;
  };

  struct FreeSortedResult {
    std::size_t prefix_freed = 0U;
    std::size_t suffix_freed = 0U;
    std::size_t freeblock_count = 0U;
    bool overflowed_stack = false;
  };

  [[nodiscard]] Result<MutableByteView> Bytes();
  [[nodiscard]] Result<ByteView> Bytes() const;
  [[nodiscard]] Result<ByteView> LogicalCell(std::size_t index) const;
  [[nodiscard]] Status DropLogicalCell(std::size_t index);
  [[nodiscard]] Status SetChildAt(std::size_t child_index, PageNumber child);
  [[nodiscard]] Status EditImpl(const CellArray& cells, std::size_t old_first,
                                std::size_t new_first, std::size_t count,
                                BtreeWriteWorkspace& workspace, bool verified_cells,
                                CellArray* mutable_cells = nullptr,
                                std::optional<std::size_t> known_total_bytes = std::nullopt);
  [[nodiscard]] Result<FreeSortedResult> FreeSpaceSortedInBytes(MutableByteView dst,
                                                                CellArray& cells,
                                                                FreeSortedRanges ranges);
  [[nodiscard]] Status RebuildFromSnapshot(
      const CellArray& cells, std::size_t first, std::size_t count, ByteView target_copy,
      bool verified_cells = false, std::optional<std::size_t> known_total_bytes = std::nullopt,
      CellArray* mutable_cells = nullptr);
  [[nodiscard]] Status ValidateCellImage(ByteView cell, std::optional<PageNumber> left_child) const;
  [[nodiscard]] Result<std::optional<std::size_t>> FindFreeblock(std::size_t size);
  [[nodiscard]] Result<std::optional<std::size_t>> FindFreeblockInBytes(MutableByteView bytes,
                                                                        std::size_t size,
                                                                        bool note_mutation);
  [[nodiscard]] Status FreeSpaceInBytes(MutableByteView bytes, std::size_t offset, std::size_t size,
                                        bool note_mutation);

  MutationPageOwner* owner_;
  std::size_t owner_slot_;
  BtreePageGeometry geometry_;
  PageNumber page_number_;
  BtreePageType type_;
  std::size_t header_offset_;
  std::size_t cell_pointer_offset_;
  std::size_t cell_count_;
  std::size_t free_bytes_;
  std::array<std::optional<StagedCell>, kStagedCellSlots>& staged_cells_;
  std::size_t& staged_count_;
};

class CellArray final {
 public:
  [[nodiscard]] static Result<CellArray> Create(BtreePageGeometry geometry);
  [[nodiscard]] static Result<CellArray> CreateFromWorkspace(BtreePageGeometry geometry,
                                                             BtreeWriteWorkspace& workspace);

  CellArray(const CellArray&) = delete;
  CellArray& operator=(const CellArray&) = delete;
  CellArray(CellArray&&) noexcept = default;
  CellArray& operator=(CellArray&&) noexcept = default;
  ~CellArray() = default;

  void ReturnToWorkspace(BtreeWriteWorkspace& workspace) noexcept {
    cell_count_ = 0U;
    workspace.balance_cells_scratch() = std::move(cells_);
    workspace.balance_copied_scratch() = std::move(copied_cells_);
  }

  [[nodiscard]] Status AppendPage(const MutableBtreePage& page);
  [[nodiscard]] Status AppendPage(const MutableBtreePage& page, const BtreePageView& view);
  [[nodiscard]] Status AppendPage(ByteView page, PageNumber page_number);
  [[nodiscard]] Status AppendPage(ByteView page, PageNumber page_number, const BtreePageView& view);
  [[nodiscard]] Status AppendPageLazy(const MutableBtreePage& page, const BtreePageView& view);
  [[nodiscard]] Status AppendPageLazy(ByteView page, PageNumber page_number,
                                      const BtreePageView& view);
  [[nodiscard]] Status AppendBorrowed(ByteView source, std::size_t offset, std::size_t size);
  [[nodiscard]] Status AppendCopied(ByteView cell);
  [[nodiscard]] Result<ByteView> Cell(std::size_t index) const;
  [[nodiscard]] std::uint16_t TryEnsureCellSizeFast(std::size_t index) noexcept {
    if (index >= cell_count_) [[unlikely]] {
      return 0U;
    }
    CellLocator& loc = cells_[index];
    if (loc.size != 0U) [[likely]] {
      return loc.size;
    }
    if (lazy_page_type_ == BtreePageType::LeafIndex &&
        loc.flags == static_cast<std::uint8_t>(CellLocatorFlags::Borrowed)) [[likely]] {
      const std::size_t usable_size = geometry_.usable_size().value();
      const std::size_t offset = loc.offset;
      if (offset < usable_size) [[likely]] {
        const std::byte* const ptr = sources_[loc.source_slot].data() + offset;
        const auto b0 = std::to_integer<std::uint8_t>(ptr[0]);
        if (b0 < 0x80U && b0 <= geometry_.maximum_index_local_payload().value()) [[likely]] {
          const std::size_t sz = b0 < 3U ? 4U : (1U + static_cast<std::size_t>(b0));
          if (sz <= usable_size - offset) [[likely]] {
            loc.size = static_cast<std::uint16_t>(sz);
            return loc.size;
          }
        }
      }
    }
    return 0U;
  }
  [[nodiscard]] Result<std::size_t> EnsureCellSize(std::size_t index) {
    if (const std::uint16_t fast = TryEnsureCellSizeFast(index); fast != 0U) [[likely]] {
      return static_cast<std::size_t>(fast);
    }
    if (index >= cell_count_) {
      return std::unexpected(
          Error::Create(ErrorCode::Corruption, "non-root balance cell index is out of range"));
    }
    return ComputeAndCacheCellSize(index);
  }
  [[nodiscard]] Result<ByteView> CellEnsure(std::size_t index);
  [[nodiscard]] Result<std::size_t> PopulateCellSizes(std::size_t first, std::size_t count);
  struct BalancePackRequest {
    std::size_t old_page_count = 0;
    std::size_t maximum_new_pages = 0;
    std::int64_t signed_usable_space = 0;
    bool leaf_data = false;
    bool bulk_load = false;
  };
  [[nodiscard]] Status PackBalanceRanges(BalancePackRequest req,
                                         std::span<std::size_t> new_cell_ends,
                                         std::span<std::int64_t> new_sizes,
                                         std::size_t& new_page_count_out);

  [[nodiscard]] std::size_t size() const noexcept { return cell_count_; }
  [[nodiscard]] const CellLocator& locator(std::size_t index) const noexcept {
    return cells_[index];
  }
  [[nodiscard]] std::size_t source_count() const noexcept { return source_count_; }

 private:
  friend class MutableBtreePage;

  CellArray(BtreePageGeometry geometry, std::size_t maximum_cells, std::vector<CellLocator> cells,
            ByteBuffer copied_cells) noexcept;

  [[nodiscard]] Result<std::uint8_t> SourceSlot(ByteView source);
  [[nodiscard]] Status AppendStaged(ByteView cell);
  [[nodiscard]] Status AppendLocator(std::uint8_t source_slot, std::size_t offset, std::size_t size,
                                     CellLocatorFlags flags);
  [[nodiscard]] Result<std::optional<std::size_t>> OffsetWithinTarget(std::size_t index,
                                                                      ByteView target) const;
  [[nodiscard]] std::optional<std::size_t> OffsetWithinTargetVerified(
      std::size_t index, ByteView target) const noexcept {
    const CellLocator& loc = cells_[index];
    if (loc.flags == static_cast<std::uint8_t>(CellLocatorFlags::Staged)) {
      return std::nullopt;
    }
    const ByteView source = sources_[loc.source_slot];
    if (source.data() == target.data() && source.size() == target.size()) {
      return loc.offset;
    }
    return std::nullopt;
  }
  [[nodiscard]] ByteView ResolveVerifiedNonTarget(std::size_t index) const noexcept {
    const CellLocator& loc = cells_[index];
    const ByteView source = loc.flags == static_cast<std::uint8_t>(CellLocatorFlags::Staged)
                                ? staged_sources_[loc.source_slot]
                                : sources_[loc.source_slot];
    return ByteView{source.data() + loc.offset, loc.size};
  }
  [[nodiscard]] ByteView ResolveVerifiedForTarget(std::size_t index, ByteView target,
                                                  ByteView target_copy) const noexcept {
    const CellLocator& loc = cells_[index];
    if (loc.flags == static_cast<std::uint8_t>(CellLocatorFlags::Staged)) {
      return staged_sources_[loc.source_slot];
    }
    const ByteView source = sources_[loc.source_slot];
    if (source.data() == target.data() && source.size() == target.size()) {
      return ByteView{target_copy.data() + loc.offset, loc.size};
    }
    return ByteView{source.data() + loc.offset, loc.size};
  }
  [[nodiscard]] Result<ByteView> ResolveForTarget(std::size_t index, ByteView target,
                                                  ByteView target_copy) const;
  [[nodiscard]] Result<std::size_t> ComputeAndCacheCellSizeFromBase(std::size_t index,
                                                                    ByteView source);
  [[nodiscard]] Result<std::size_t> ComputeAndCacheCellSize(std::size_t index);

  BtreePageGeometry geometry_;
  std::size_t maximum_cells_;
  std::vector<CellLocator> cells_;
  std::size_t cell_count_ = 0;
  ByteBuffer copied_cells_;
  std::size_t copied_size_ = 0;
  std::array<ByteView, kMaximumCellSources> sources_{};
  std::size_t source_count_ = 0;
  std::array<ByteView, kStagedCellSlots> staged_sources_{};
  std::size_t staged_source_count_ = 0;
  BtreePageType lazy_page_type_ = BtreePageType::LeafTable;
};

struct TableSeekResult {
  std::size_t insertion_index;
  int comparison;
  bool exact;
  std::size_t tree_depth;
  bool rightmost = false;
};

struct WritableTableRow {
  std::int64_t rowid;
  ByteView payload;
};

struct IndexSeekResult {
  std::size_t insertion_index;
  int comparison;
  bool exact;
  std::size_t tree_depth;
};

enum class BtreeInsertMode : std::uint8_t {
  InsertOnly,
  Replace,
  KeepExisting,
};

class WritableCursor final : public CursorState {
 public:
  [[nodiscard]] static Result<WritableCursor> OpenTable(BtreeDatabase& database,
                                                        MutationPageOwner& owner,
                                                        PageNumber root_page);
  [[nodiscard]] static Result<WritableCursor> OpenTable(BtreeDatabase& database,
                                                        MutationPageOwner& owner,
                                                        PageNumber root_page,
                                                        BtreePageGeometry geometry);
  [[nodiscard]] static Result<WritableCursor> OpenIndex(BtreeDatabase& database,
                                                        MutationPageOwner& owner,
                                                        PageNumber root_page,
                                                        IndexComparisonInfo comparison_info,
                                                        RecordCodecOptions options);
  [[nodiscard]] static Result<WritableCursor> OpenIndex(
      BtreeDatabase& database, MutationPageOwner& owner, PageNumber root_page,
      IndexComparisonInfo comparison_info, RecordCodecOptions options, BtreePageGeometry geometry);

  WritableCursor(const WritableCursor&) = delete;
  WritableCursor& operator=(const WritableCursor&) = delete;
  WritableCursor(WritableCursor&& other) noexcept;
  WritableCursor& operator=(WritableCursor&&) = delete;
  ~WritableCursor() override;

  [[nodiscard]] Status CheckActive() const;
  [[nodiscard]] Result<TableSeekResult> SeekTable(std::int64_t rowid);
  [[nodiscard]] Result<bool> SeekTableMode(std::int64_t rowid, BtreeSeekMode mode);
  [[nodiscard]] Result<bool> FirstTable();
  [[nodiscard]] Result<bool> NextTable();
  [[nodiscard]] bool TryBorrowCurrentTableLocalFast(ByteView& payload_out,
                                                    std::int64_t* rowid_out) const noexcept;
  [[nodiscard]] bool TryNextTableLocalFast(bool& has_next_out, ByteView& payload_out,
                                           std::int64_t& rowid_out) noexcept;
  [[nodiscard]] bool TryFastReplaceCurrentTable(ByteView payload) noexcept;
  [[nodiscard]] bool TryFastDeleteCurrentTableAndNext(bool& has_next_out) noexcept;
  [[nodiscard]] Result<BtreeCellView> CurrentTableCell();
  [[nodiscard]] Result<FileOffset> CurrentTablePayloadOffset();
  [[nodiscard]] Status ReadTablePayload(ByteOffset offset, MutableByteView destination);
  [[nodiscard]] Result<WritableTableRow> CurrentTableRow(std::vector<std::byte>& scratch);
  [[nodiscard]] Result<IndexSeekResult> SeekIndex(std::span<const SqlValue> key,
                                                  std::vector<std::byte>& scratch);
  [[nodiscard]] Result<IndexSeekResult> SeekIndexRecord(const RecordView& key,
                                                        std::vector<std::byte>& scratch);
  [[nodiscard]] Result<BtreePageView> CurrentPage() const;
  [[nodiscard]] Status PromoteCurrent();
  [[nodiscard]] Status Balance(MutableBtreePage page, BtreeWriteWorkspace& workspace,
                               PageNumber* quick_rightmost_leaf_out = nullptr);
  [[nodiscard]] Status InsertTable(std::int64_t rowid, ByteView payload, BtreeInsertMode mode,
                                   BtreeWriteWorkspace& workspace,
                                   PageNumber* rightmost_leaf_out = nullptr);
  [[nodiscard]] Status ReplaceCurrentTable(ByteView payload, BtreeWriteWorkspace& workspace,
                                           bool reseek_after = true);
  [[nodiscard]] Status InsertIndex(ByteView record, std::span<const SqlValue> key,
                                   BtreeInsertMode mode, std::vector<std::byte>& seek_scratch,
                                   BtreeWriteWorkspace& workspace, bool verified_encoding = false);
  [[nodiscard]] Result<bool> InsertIndexRecord(ByteView record, BtreeInsertMode mode,
                                               std::vector<std::byte>& seek_scratch,
                                               BtreeWriteWorkspace& workspace);
  [[nodiscard]] Status BeginIndexAppend();
  [[nodiscard]] Result<bool> TryFastAppendIndexLeaf(ByteView record);
  [[nodiscard]] Status AppendIndexRecord(const RecordView& record, BtreeWriteWorkspace& workspace);
  [[nodiscard]] Status DeleteTable(std::int64_t rowid, BtreeWriteWorkspace& workspace);
  [[nodiscard]] Result<bool> DeleteCurrentTableAndNext(BtreeWriteWorkspace& workspace);
  [[nodiscard]] Status DeleteIndex(std::span<const SqlValue> key,
                                   std::vector<std::byte>& seek_scratch,
                                   BtreeWriteWorkspace& workspace);
  [[nodiscard]] Status DeleteIndexRecord(ByteView record, std::vector<std::byte>& seek_scratch,
                                         BtreeWriteWorkspace& workspace);
  [[nodiscard]] Result<bool> DeleteLastIndex(BtreeWriteWorkspace& workspace);
  [[nodiscard]] Status MoveToParent();
  [[nodiscard]] Status ResetToRoot();

  [[nodiscard]] std::size_t depth() const noexcept { return frame_count_; }
  [[nodiscard]] std::size_t current_index() const noexcept;
  [[nodiscard]] std::size_t current_owner_slot() const noexcept;
  [[nodiscard]] bool table() const noexcept { return table_; }
  [[nodiscard]] std::span<const IndexColumnOrder> IndexColumns() const noexcept {
    return comparison_info_.has_value() ? comparison_info_->columns()
                                        : std::span<const IndexColumnOrder>{};
  }
  [[nodiscard]] RecordCodecOptions record_options() const noexcept { return record_options_; }

 private:
  [[nodiscard]] static Result<WritableCursor> OpenWith(
      BtreeDatabase& database, MutationPageOwner& owner, PageNumber root_page, bool table,
      BtreePageGeometry geometry, std::optional<IndexComparisonInfo> comparison_info,
      RecordCodecOptions options);
  [[nodiscard]] static Result<std::size_t> LoadRootSlot(MutationPageOwner& owner,
                                                        PageNumber root_page, bool table,
                                                        BtreePageGeometry geometry);
  [[nodiscard]] Status CheckPositionActive() override { return CheckActive(); }
  [[nodiscard]] Result<CursorPositionData> CapturePositionKey() override;
  [[nodiscard]] Result<BtreePageView> CurrentPathPage() const;
  void ReleasePathPages() noexcept override;
  void InvalidatePositionMetadata() noexcept override { InvalidateOverflowPages(); }
  [[nodiscard]] Result<int> MoveToSavedKey(const CursorPositionData& key) override;
  [[nodiscard]] Result<TableSeekResult> SeekTableImpl(std::int64_t rowid);

  template <typename Compare>
  [[nodiscard]] Result<IndexSeekResult> SeekIndexWith(std::vector<std::byte>& scratch,
                                                      Compare&& compare);
  [[nodiscard]] Status InsertIndexAt(ByteView record, const IndexSeekResult& seek,
                                     BtreeInsertMode mode, BtreeWriteWorkspace& workspace);
  [[nodiscard]] Status DeleteIndexAt(const IndexSeekResult& seek, BtreeWriteWorkspace& workspace);

  struct Frame {
    std::size_t owner_slot = 0;
    std::size_t child_index = 0;
  };

  WritableCursor(BtreeDatabase& database, MutationPageOwner& owner, PageNumber root_page,
                 bool table, BtreePageGeometry geometry, std::size_t root_slot,
                 std::optional<IndexComparisonInfo> comparison_info,
                 RecordCodecOptions options) noexcept;

  [[nodiscard]] Result<PageNumber> ChildAt(const BtreePageView& page,
                                           std::size_t child_index) const;
  [[nodiscard]] Result<ByteView> ReadCellPayload(const BtreeCellView& cell,
                                                 std::vector<std::byte>& scratch);
  [[nodiscard]] Status CheckPayloadShape(const BtreeCellView& cell) const;
  [[nodiscard]] Status ReadCellPayloadInto(const BtreeCellView& cell, MutableByteView destination);
  [[nodiscard]] Status InsertFormattedCell(MutableBtreePage page, std::size_t insertion_index,
                                           bool replacing, ByteView cell,
                                           std::optional<PageNumber> left_child,
                                           BtreeWriteWorkspace& workspace,
                                           PageNumber* quick_rightmost_leaf_out = nullptr);
  [[nodiscard]] Status Descend(std::size_t child_index, const BtreePageView& parent);
  [[nodiscard]] Status DescendLeftmost();
  [[nodiscard]] Status DescendRightmost();
  void InvalidatePosition() noexcept;
  void SetCurrentIndex(std::size_t index) noexcept;
  void ReleaseDescendants() noexcept;
  void EnterFault() noexcept;

  MutationPageOwner* owner_;
  bool table_;
  bool bulk_load_ = false;
  BtreePageGeometry geometry_;
  std::optional<IndexComparisonInfo> comparison_info_;
  RecordCodecOptions record_options_;
  std::array<Frame, kMaximumBtreeDepth> frames_{};
  std::size_t frame_count_ = 0;
  std::size_t current_index_ = 0;
};

[[nodiscard]] Result<bool> TryBulkBuildSortedInt64Index(
    Pager& pager, PageNumber root_page, BtreePageGeometry geometry,
    std::span<const BulkIndexInt64Pair> sorted_pairs);
[[nodiscard]] Result<bool> TryBulkBuildSortedRealIndex(
    Pager& pager, PageNumber root_page, BtreePageGeometry geometry,
    std::span<const BulkIndexRealPair> sorted_pairs);

}  // namespace modern_sqlite::btree_internal

#endif  // MODERN_SQLITE_STORAGE_BTREE_WRITER_INTERNAL_HPP_
