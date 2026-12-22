#ifndef MODERN_SQLITE_SRC_STORAGE_BTREE_CURSOR_CORE_HPP_
#define MODERN_SQLITE_SRC_STORAGE_BTREE_CURSOR_CORE_HPP_

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "cursor_search.hpp"
#include "cursor_state.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite::btree_internal {

[[nodiscard]] inline Error MovedFromCursor() noexcept {
  return MakeCursorError(ErrorCode::Misuse, "operation on a moved-from B-tree cursor");
}

class CursorCore final : public CursorState {
 private:
  template <typename CursorCoreT>
  friend Result<std::uint64_t> CountBtreeEntries(CursorCoreT&);

  struct Frame {
    explicit Frame(ReadPagePin page_pin) noexcept : pin(std::move(page_pin)) {}

    ReadPagePin pin;
    std::size_t index = 0;
  };

  using RootPage = LoadedBtreeRoot;

  [[nodiscard]] static Result<RootPage> LoadRoot(Pager& pager, PageNumber root_page,
                                                 BtreePageGeometry geometry, bool table) {
    return LoadBtreeRoot(pager, root_page, geometry, table);
  }

 public:
  CursorCore(BtreeDatabase& database, PageNumber root_page, bool table, std::uint64_t data_version,
             std::optional<BtreePageGeometry> geometry, bool empty_database,
             std::optional<IndexComparisonInfo> index_info = std::nullopt,
             RecordCodecOptions options = {}) noexcept
      : CursorState(database, empty_database ? PageNumber{} : root_page, CursorAccess::Read),
        pager_(&database.pager()),
        pager_id_(database.pager().id()),
        table_(table),
        data_version_(data_version),
        geometry_(geometry),
        empty_database_(empty_database),
        index_info_(std::move(index_info)),
        record_options_(options) {}

  CursorCore(const CursorCore&) = delete;
  CursorCore& operator=(const CursorCore&) = delete;
  CursorCore(CursorCore&&) noexcept = default;
  CursorCore& operator=(CursorCore&&) = delete;
  ~CursorCore() override { Detach(); }

  template <typename Impl>
  [[nodiscard]] static Result<std::unique_ptr<Impl>> OpenInto(
      BtreeDatabase& database, PageNumber root_page, bool table,
      std::optional<IndexComparisonInfo> index_info = std::nullopt,
      RecordCodecOptions options = {}) {
    Pager& pager = database.pager();
    if (!pager.in_read_transaction()) {
      return std::unexpected(MakeCursorError(
          ErrorCode::Misuse, "opening a B-tree cursor requires a read transaction"));
    }
    if (root_page.value() == 0) {
      return std::unexpected(
          MakeCursorError(ErrorCode::Misuse, "B-tree root page zero is invalid"));
    }

    const std::uint64_t data_version = pager.data_version();
    if (pager.page_count() == 0) {
      if (!table || root_page != PageNumber{1}) {
        return std::unexpected(
            MakeCursorError(ErrorCode::Corruption,
                            "an empty database contains only an empty table root at page one"));
      }
      return std::make_unique<Impl>(database, root_page, table, data_version, std::nullopt, true,
                                    std::nullopt, RecordCodecOptions{});
    }

    const DatabaseHeader* header = pager.header();
    if (header == nullptr) {
      return std::unexpected(
          MakeCursorError(ErrorCode::Corruption, "nonempty database is missing its header"));
    }
    auto geometry = BtreePageGeometry::Create(header->page_size(), header->usable_size());
    if (!geometry.has_value()) {
      return std::unexpected(std::move(geometry.error()));
    }

    auto root = LoadRoot(pager, root_page, *geometry, table);
    if (!root.has_value()) {
      return std::unexpected(std::move(root.error()));
    }
    auto impl = std::make_unique<Impl>(database, root_page, table, data_version, *geometry, false,
                                       std::move(index_info), options);
    impl->core.frames_[0].emplace(std::move(root->pin));
    impl->core.frame_count_ = 1;
    impl->core.root_page_view_.emplace(root->view);
    impl->core.page_view_.emplace(root->view);
    return impl;
  }

  [[nodiscard]] bool valid() const noexcept { return state_ == BtreeCursorPhase::Valid; }

  [[nodiscard]] std::span<const IndexColumnOrder> IndexColumns() const noexcept {
    return index_info_.has_value() ? index_info_->columns() : std::span<const IndexColumnOrder>{};
  }

  [[nodiscard]] RecordCodecOptions record_options() const noexcept { return record_options_; }

  void ClearPosition() noexcept {
    DiscardSavedPosition();
    InvalidatePosition();
  }

  void ParkPosition() noexcept {
    if (state_ == BtreeCursorPhase::Valid || state_ == BtreeCursorPhase::Invalid) {
      InvalidateOverflowPages();
      cell_view_.reset();
      state_ = BtreeCursorPhase::Invalid;
      return;
    }
    ClearPosition();
  }

  [[nodiscard]] Result<std::uint64_t> CountEntries();
  [[nodiscard]] Result<bool> First();
  [[nodiscard]] Result<bool> Last();
  [[nodiscard]] bool has_index_info() const noexcept { return index_info_.has_value(); }
  void SetIndexInfo(IndexComparisonInfo info) noexcept { index_info_.emplace(std::move(info)); }
  void Close() noexcept;
  void CloseForReuse() noexcept;
  [[nodiscard]] Status ReopenRootCommon(BtreeDatabase& database, PageNumber root_page, bool table,
                                        RecordCodecOptions options);
  [[nodiscard]] bool TryReopenFastCommon(BtreeDatabase& database, PageNumber root_page,
                                         bool table) noexcept;
  [[nodiscard]] Status ReopenPreservingInfo(BtreeDatabase& database, PageNumber root_page,
                                            RecordCodecOptions options);
  [[nodiscard]] Status Reopen(BtreeDatabase& database, PageNumber root_page, bool table,
                              std::optional<IndexComparisonInfo> index_info = std::nullopt,
                              RecordCodecOptions options = {});

  [[nodiscard]] bool TryNextLeafLocal(ByteView& local_payload_out,
                                      std::int64_t* rowid_out = nullptr) noexcept {
    if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() && page_view_->is_leaf() &&
        pager_->in_read_transaction() && pager_->data_version() == data_version_ &&
        frame_count_ > 0U) {
      if (auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
        const std::size_t next_index = opt->index + 1U;
        if (next_index < page_view_->cell_count() &&
            page_view_->TryDecodeLeafLocalCell(next_index, local_payload_out, rowid_out)) {
          cell_view_.reset();
          InvalidateOverflowPages();
          opt->index = next_index;
          return true;
        }
      }
    }
    return false;
  }

  [[nodiscard]] bool TryPreviousLeafLocal(ByteView& local_payload_out,
                                          std::int64_t* rowid_out = nullptr) noexcept {
    if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() && page_view_->is_leaf() &&
        pager_->in_read_transaction() && pager_->data_version() == data_version_ &&
        frame_count_ > 0U) {
      if (auto& opt = frames_[frame_count_ - 1U]; opt.has_value() && opt->index > 0U) {
        const std::size_t prev_index = opt->index - 1U;
        if (page_view_->TryDecodeLeafLocalCell(prev_index, local_payload_out, rowid_out)) {
          cell_view_.reset();
          InvalidateOverflowPages();
          opt->index = prev_index;
          return true;
        }
      }
    }
    return false;
  }

  [[nodiscard]] bool TryBorrowLeafBatch(BtreeLeafBatch& out) const noexcept {
    if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() && page_view_->is_leaf() &&
        pager_->in_read_transaction() && pager_->data_version() == data_version_ &&
        frame_count_ > 0U) {
      if (const auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
        out = BtreeLeafBatch{
            .page = &*page_view_,
            .current_index = opt->index,
            .cell_count = page_view_->cell_count(),
        };
        return true;
      }
    }
    return false;
  }

  void CommitLeafIndex(std::size_t cell_index) noexcept {
    if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() && page_view_->is_leaf() &&
        frame_count_ > 0U && cell_index < page_view_->cell_count()) {
      if (auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
        cell_view_.reset();
        InvalidateOverflowPages();
        opt->index = cell_index;
      }
    }
  }

  [[nodiscard]] bool TryBorrowLocalPayload(ByteView& local_payload_out,
                                           std::int64_t* rowid_out = nullptr) const noexcept {
    if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() &&
        pager_->in_read_transaction() && pager_->data_version() == data_version_ &&
        frame_count_ > 0U) {
      if (const auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
        if (table_) {
          return page_view_->is_leaf() &&
                 page_view_->TryDecodeLeafLocalCell(opt->index, local_payload_out, rowid_out);
        }
        return page_view_->TryDecodeIndexLocalCell(opt->index, local_payload_out);
      }
    }
    return false;
  }

  [[nodiscard]] bool TryCurrentLeafPosition(PageNumber& leaf_page_out,
                                            std::size_t& cell_index_out) const noexcept {
    if (state_ == BtreeCursorPhase::Valid && table_ && page_view_.has_value() &&
        page_view_->is_leaf() && pager_->in_read_transaction() &&
        pager_->data_version() == data_version_ && frame_count_ > 0U) {
      if (const auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
        leaf_page_out = opt->pin.frame().page_number();
        cell_index_out = opt->index;
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] Result<bool> Next();
  [[nodiscard]] Result<bool> Previous();
  [[nodiscard]] Result<bool> SeekTable(std::int64_t target, BtreeSeekMode mode);

  [[nodiscard]] Frame& FrameAt(std::size_t depth) noexcept {
    auto& slot = frames_[depth];
    if (!slot.has_value()) {
      std::terminate();
    }
    return *slot;
  }

  [[nodiscard]] bool TryLoadChildIntoPageViewFast(std::size_t next_depth, PageNumber child_page,
                                                  BtreePageGeometry geom,
                                                  bool expect_table) noexcept;
  [[nodiscard]] bool TrySeekTableEqualLocalFast(std::int64_t target,
                                                BtreeSeekLocalResult& out) noexcept;
  [[nodiscard]] bool TryPeekTableEqualLocalFast(std::int64_t target,
                                                BtreeSeekLocalResult& out) const noexcept;
  [[nodiscard]] bool TrySeekIndexInt64EqualLocalFast(std::int64_t target,
                                                     BtreeSeekLocalResult& out) noexcept;
  [[nodiscard]] bool TryPeekIndexInt64EqualLocalFast(std::int64_t target,
                                                     BtreeSeekLocalResult& out) const noexcept;
  [[nodiscard]] bool TrySeekIndexInt64GeLocalFast(std::int64_t target,
                                                  BtreeSeekLocalResult& out) noexcept;
  [[nodiscard]] bool TrySeekIndexInt64LeLocalFast(std::int64_t target,
                                                  BtreeSeekLocalResult& out) noexcept;
  [[nodiscard]] bool TrySeekIndexEqualLocalFast(std::span<const SqlValue> key,
                                                BtreeSeekLocalResult& out) noexcept;
  [[nodiscard]] bool TryPeekIndexEqualLocalFast(std::span<const SqlValue> key,
                                                BtreeSeekLocalResult& out) const noexcept;
  [[nodiscard]] bool TrySeekIndexGeLocalFast(std::span<const SqlValue> key,
                                             BtreeSeekLocalResult& out) noexcept;
  template <bool ExactEqual, typename PageSearchFn>
  [[nodiscard]] bool TrySeekIndexWithPageSearch(PageSearchFn&& search_page,
                                                BtreeSeekLocalResult& out) noexcept;
  template <typename PageSearchFn>
  [[nodiscard]] bool TryPeekIndexEqualWithPageSearch(PageSearchFn&& search_page,
                                                     BtreeSeekLocalResult& out) const noexcept;
  template <bool ExactEqual, typename RunSearchFn>
  [[nodiscard]] bool DispatchIndexInt64LocalFast(std::int64_t target,
                                                 RunSearchFn&& run_search) const noexcept;
  template <bool ExactEqual, typename RunSearchFn>
  [[nodiscard]] bool DispatchIndexLocalFast(std::span<const SqlValue> key,
                                            RunSearchFn&& run_search) const noexcept;
  [[nodiscard]] Result<BtreeSeekLocalResult> FinishTableSeekFromCurrentDepth(std::int64_t target,
                                                                             BtreeSeekMode mode);
  [[nodiscard]] Result<BtreeSeekLocalResult> SeekTableWithLocal(std::int64_t target,
                                                                BtreeSeekMode mode);
  [[nodiscard]] Result<BtreeSeekLocalResult> SeekIndexWithLocal(std::span<const SqlValue> key,
                                                                BtreeSeekMode mode);
  [[nodiscard]] Result<bool> SeekIndexValues(std::span<const SqlValue> key, BtreeSeekMode mode,
                                             bool from_current_depth = false);
  [[nodiscard]] Result<std::weak_ordering> CompareCurrentValues(std::span<const SqlValue> key);
  [[nodiscard]] Result<const BtreeCellView*> CurrentCell();
  [[nodiscard]] Result<FileOffset> CurrentPayloadOffset();
  [[nodiscard]] Status ReadCellPayload(
      const BtreeCellView& cell, ByteOffset offset, MutableByteView destination,
      PayloadReadExtent extent = PayloadReadExtent::RequestedRange);
  [[nodiscard]] Status EnsureCompletePayloadPossible(const BtreeCellView& cell);
  [[nodiscard]] Result<ByteBuffer> CopyPayload();

  template <typename Compare>
  [[nodiscard]] Result<std::weak_ordering> CompareCellPrefix(const BtreeCellView& cell,
                                                             std::size_t requested_fields,
                                                             Compare&& compare,
                                                             ByteBuffer& scratch) {
    if (cell.local_payload().size() == cell.payload_size().value()) {
      auto record = RecordView::Parse(cell.local_payload(), record_options());
      if (!record.has_value()) {
        return std::unexpected(std::move(record.error()));
      }
      return compare(*record);
    }
    auto record = ReadCellRecordPrefix(cell, requested_fields, scratch,
                                       ByteCount{std::numeric_limits<std::size_t>::max()});
    if (!record.has_value()) {
      return std::unexpected(std::move(record.error()));
    }
    return compare(*record);
  }

  [[nodiscard]] Result<RecordPrefixView> ReadCellRecordPrefix(const BtreeCellView& cell,
                                                              std::size_t requested_fields,
                                                              ByteBuffer& scratch,
                                                              ByteCount maximum_record_bytes);

  template <typename KeyField>
  [[nodiscard]] Result<std::weak_ordering> CompareCell(const BtreeCellView& cell,
                                                       std::span<const KeyField> key,
                                                       std::span<const IndexColumnOrder> columns,
                                                       EqualPrefixResult equal_prefix_result,
                                                       ByteBuffer& scratch) {
    const auto compare = [columns, key,
                          equal_prefix_result](const auto& record) -> Result<std::weak_ordering> {
      auto comparison = CompareIndexRecord(record, key, columns, equal_prefix_result);
      if (!comparison.has_value()) {
        return std::unexpected(std::move(comparison.error()));
      }
      return comparison->ordering;
    };
    return CompareCellPrefix(cell, key.size(), compare, scratch);
  }

  [[nodiscard]] Result<std::weak_ordering> CompareCellRecordPrefix(const BtreeCellView& cell,
                                                                   const RecordView& key,
                                                                   std::size_t key_field_count,
                                                                   ByteBuffer& scratch);
  [[nodiscard]] Status ReadComparisonPrefix(const BtreeCellView& cell, ByteCount size,
                                            ByteBuffer& scratch);

 private:
  [[nodiscard]] Status CopyCellPayloadRange(const BtreeCellView& cell, ByteOffset offset,
                                            MutableByteView destination, PayloadReadExtent extent);
  [[nodiscard]] Result<bool> ApplySeekMode(int comparison, BtreeSeekMode mode);

  template <typename CompareCellFn>
  [[nodiscard]] Result<int> MoveToIndexKey(CompareCellFn&& compare_cell) {
    if (table_) {
      return std::unexpected(
          MakeCursorError(ErrorCode::Misuse, "index positioning requires an index cursor"));
    }
    auto ready = ResetToRoot();
    if (!ready.has_value()) {
      return std::unexpected(std::move(ready.error()));
    }
    if (!*ready) {
      return -1;
    }
    while (true) {
      auto current_page = CurrentPage();
      if (!current_page.has_value()) {
        return std::unexpected(std::move(current_page.error()));
      }
      const BtreePageView& page = **current_page;
      auto search = SearchIndexCells(
          page.cell_count(),
          [this, &page, &compare_cell](std::size_t index) -> Result<std::weak_ordering> {
            SetCurrentIndex(index);
            auto cell = page.cell(index);
            if (!cell.has_value()) {
              return std::unexpected(std::move(cell.error()));
            }
            auto compared = compare_cell(*cell);
            InvalidateOverflowPages();
            return compared;
          });
      if (!search.has_value()) {
        return std::unexpected(std::move(search.error()));
      }
      if (search->comparison == 0 || page.is_leaf()) {
        SetCurrentIndex(search->cell_index);
        state_ = BtreeCursorPhase::Valid;
        return search->comparison;
      }
      auto descended = DescendChild(search->insertion_index, page);
      if (!descended.has_value()) {
        return std::unexpected(std::move(descended.error()));
      }
    }
  }

  [[nodiscard]] Result<int> MoveToTableKey(std::int64_t target);

  [[nodiscard]] Frame& CurrentFrame() {
    if (frame_count_ == 0) {
      std::terminate();
    }
    auto& slot = frames_[frame_count_ - 1U];
    if (!slot.has_value()) {
      std::terminate();
    }
    return *slot;
  }

  [[nodiscard]] const Frame& CurrentFrame() const {
    if (frame_count_ == 0) {
      std::terminate();
    }
    const auto& slot = frames_[frame_count_ - 1U];
    if (!slot.has_value()) {
      std::terminate();
    }
    return *slot;
  }

  void SetCurrentIndex(std::size_t index) noexcept {
    InvalidateOverflowPages();
    cell_view_.reset();
    CurrentFrame().index = index;
  }

  [[nodiscard]] Result<const BtreePageView*> CurrentPage() const;
  [[nodiscard]] Result<const BtreeCellView*> PositionedCell();
  [[nodiscard]] Status CheckSnapshot();
  [[nodiscard]] Status CheckPositionActive() override { return CheckSnapshot(); }
  [[nodiscard]] Result<CursorPositionData> CapturePositionKey() override;
  [[nodiscard]] Result<int> MoveToSavedKey(const CursorPositionData& key) override;
  void InvalidatePositionMetadata() noexcept override;
  void ReleasePathPages() noexcept override;
  void InvalidatePosition() noexcept;
  [[nodiscard]] Result<bool> FailMovement(Error error);
  [[nodiscard]] Result<bool> ResetToRoot();
  [[nodiscard]] Result<PageNumber> ChildAt(const BtreePageView& page, std::size_t child_slot) const;
  [[nodiscard]] Status DescendChild(std::size_t child_slot, const BtreePageView& parent);
  [[nodiscard]] Status DescendLeftmost();
  [[nodiscard]] Status DescendRightmost();
  void PopFrame() noexcept;

  [[nodiscard]] bool is_table_cursor() const noexcept { return table_; }
  [[nodiscard]] std::size_t frame_depth() const noexcept { return frame_count_; }
  [[nodiscard]] std::size_t current_frame_index() const noexcept { return CurrentFrame().index; }
  [[nodiscard]] Result<std::uint64_t> CountEntriesImpl();
  [[nodiscard]] Result<bool> NextImpl();
  [[nodiscard]] Result<bool> PreviousImpl();

  Pager* pager_;
  std::uint64_t pager_id_;
  bool table_;
  std::uint64_t data_version_;
  std::optional<BtreePageGeometry> geometry_;
  bool empty_database_;
  std::optional<IndexComparisonInfo> index_info_;
  RecordCodecOptions record_options_;
  std::array<std::optional<Frame>, kMaximumBtreeDepth> frames_;
  // End the current-frame borrow before releasing its owning pins.
  mutable std::optional<BtreePageView> root_page_view_;
  mutable std::optional<BtreePageView> page_view_;
  std::optional<BtreeCellView> cell_view_;
  std::size_t frame_count_ = 0;
  bool resume_seek_from_depth_ = false;
  bool resume_descend_child_ = false;
  bool resume_seek_from_leaf_advance_ = false;
};

}  // namespace modern_sqlite::btree_internal

namespace modern_sqlite {

struct TableBtreeCursor::Impl {
  template <typename... Args>
  explicit Impl(Args&&... args) noexcept : core(std::forward<Args>(args)...) {}

  btree_internal::CursorCore core;
};

struct IndexBtreeCursor::Impl {
  template <typename... Args>
  explicit Impl(Args&&... args) noexcept : core(std::forward<Args>(args)...) {}

  btree_internal::CursorCore core;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SRC_STORAGE_BTREE_CURSOR_CORE_HPP_
