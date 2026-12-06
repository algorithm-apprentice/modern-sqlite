#include "modern_sqlite/storage/btree/cursor.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <compare>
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
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "cursor_search.hpp"
#include "cursor_state.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite {
namespace {

using btree_internal::BtreeCursorPhase;
using btree_internal::CursorAccess;
using btree_internal::IsValidSeekMode;
using btree_internal::ParseCachedPage;
using btree_internal::PayloadReadExtent;
using btree_internal::PrefixResultFor;
using btree_internal::RecordOptionsFor;
using btree_internal::TryParseCachedPage;

[[nodiscard]] Error MakeError(ErrorCode code, std::string_view message) noexcept {
  return btree_internal::MakeCursorError(code, message);
}

[[nodiscard]] Error Misuse(std::string_view message) noexcept {
  return btree_internal::MakeCursorError(ErrorCode::kMisuse, message);
}

[[nodiscard]] Error Corruption(std::string_view message) noexcept {
  return btree_internal::MakeCursorError(ErrorCode::kCorruption, message);
}

[[nodiscard]] Error SchemaChanged(std::string_view message) noexcept {
  return btree_internal::MakeCursorError(ErrorCode::kSchemaChanged, message);
}

class CursorCore final : public btree_internal::CursorState {
 private:
  template <typename CursorCoreT>
  friend Result<std::uint64_t> btree_internal::CountBtreeEntries(CursorCoreT&);

  struct Frame {
    explicit Frame(ReadPagePin page_pin) noexcept : pin(std::move(page_pin)) {}

    ReadPagePin pin;
    std::size_t index = 0;
  };

  using RootPage = btree_internal::LoadedBtreeRoot;

  [[nodiscard]] static Result<RootPage> LoadRoot(Pager& pager, PageNumber root_page,
                                                 BtreePageGeometry geometry, bool table) {
    return btree_internal::LoadBtreeRoot(pager, root_page, geometry, table);
  }

 public:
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
      return std::unexpected(Misuse("opening a B-tree cursor requires a read transaction"));
    }
    if (root_page.value() == 0) {
      return std::unexpected(Misuse("B-tree root page zero is invalid"));
    }

    const std::uint64_t data_version = pager.data_version();
    if (pager.page_count() == 0) {
      if (!table || root_page != PageNumber{1}) {
        return std::unexpected(
            Corruption("an empty database contains only an empty table root at page one"));
      }
      return std::make_unique<Impl>(database, root_page, table, data_version, std::nullopt, true,
                                    std::nullopt, RecordCodecOptions{});
    }

    const DatabaseHeader* header = pager.header();
    if (header == nullptr) {
      return std::unexpected(Corruption("nonempty database is missing its header"));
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
    if (!index_info_.has_value()) {
      std::terminate();
    }
    return index_info_->columns();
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

  [[nodiscard]] Result<std::uint64_t> CountEntries() {
    DiscardSavedPosition();
    auto counted = CountEntriesImpl();
    InvalidatePosition();
    return counted;
  }

  [[nodiscard]] Result<bool> First() {
    DiscardSavedPosition();
    auto ready = ResetToRoot();
    if (!ready.has_value()) {
      return FailMovement(std::move(ready.error()));
    }
    if (!*ready) {
      InvalidatePosition();
      return false;
    }
    auto descended = DescendLeftmost();
    if (!descended.has_value()) {
      return FailMovement(std::move(descended.error()));
    }
    state_ = BtreeCursorPhase::Valid;
    return true;
  }

  [[nodiscard]] Result<bool> Last() {
    DiscardSavedPosition();
    auto ready = ResetToRoot();
    if (!ready.has_value()) {
      return FailMovement(std::move(ready.error()));
    }
    if (!*ready) {
      InvalidatePosition();
      return false;
    }
    auto descended = DescendRightmost();
    if (!descended.has_value()) {
      return FailMovement(std::move(descended.error()));
    }
    state_ = BtreeCursorPhase::Valid;
    return true;
  }

  [[nodiscard]] bool has_index_info() const noexcept { return index_info_.has_value(); }

  void Close() noexcept {
    CloseForReuse();
    index_info_.reset();
  }

  void CloseForReuse() noexcept {
    if (frame_count_ != 0U || is_attached() || page_view_.has_value() ||
        root_page_view_.has_value() || cell_view_.has_value()) {
      if (state_ == BtreeCursorPhase::RequireSeek || state_ == BtreeCursorPhase::SkipNext) {
        DiscardSavedPosition();
      }
      ReleasePathPages();
      Detach();
    }
    empty_database_ = false;
  }

  [[nodiscard]] Status ReopenRootCommon(BtreeDatabase& database, PageNumber root_page, bool table,
                                        RecordCodecOptions options) {
    Pager& pager = database.pager();
    if (!pager.in_read_transaction()) {
      return std::unexpected(Misuse("opening a B-tree cursor requires a read transaction"));
    }
    if (root_page.value() == 0) {
      return std::unexpected(Misuse("B-tree root page zero is invalid"));
    }
    pager_ = &pager;
    table_ = table;
    data_version_ = pager.data_version();
    record_options_ = options;
    if (pager.page_count() == 0) {
      if (!table) {
        return std::unexpected(Corruption("an empty database contains no index B-tree"));
      }
      if (root_page != PageNumber{1}) {
        return std::unexpected(
            Corruption("an empty database contains only an empty table root at page one"));
      }
      geometry_.reset();
      empty_database_ = true;
      Reattach(database, PageNumber{}, CursorAccess::Read);
      return {};
    }
    const DatabaseHeader* header = pager.header();
    if (header == nullptr) {
      return std::unexpected(Corruption("nonempty database is missing its header"));
    }
    if (!geometry_.has_value() || geometry_->page_size() != header->page_size() ||
        geometry_->usable_size() != header->usable_size()) {
      auto geometry = BtreePageGeometry::Create(header->page_size(), header->usable_size());
      if (!geometry.has_value()) {
        return std::unexpected(std::move(geometry.error()));
      }
      geometry_ = *geometry;
    }
    std::optional<ReadPagePin> pin = pager.TryReadCachedPage(root_page);
    if (!pin.has_value()) {
      auto read = pager.ReadPage(root_page);
      if (!read.has_value()) {
        return std::unexpected(std::move(read.error()));
      }
      pin.emplace(std::move(*read));
    }
    std::optional<BtreePageView> page = TryParseCachedPage(pin->frame(), root_page, *geometry_);
    if (!page.has_value()) {
      auto parsed = ParseCachedPage(pin->frame(), root_page, *geometry_);
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      page.emplace(*parsed);
    }
    const BtreePageView root_view = *page;
    if (root_view.is_table() != table) {
      return std::unexpected(Corruption("B-tree root has the wrong tree kind"));
    }
    if (root_view.cell_count() == 0 && !root_view.is_leaf() && root_page != PageNumber{1}) {
      return std::unexpected(Corruption("only page one may contain an empty interior B-tree root"));
    }
    empty_database_ = false;
    Reattach(database, root_page, CursorAccess::Read);
    frames_[0].emplace(std::move(*pin));
    frame_count_ = 1U;
    root_page_view_.emplace(root_view);
    page_view_.emplace(root_view);
    return {};
  }

  [[nodiscard]] bool TryReopenFastCommon(BtreeDatabase& database, PageNumber root_page,
                                         bool table) noexcept {
    if (frame_count_ != 0U || is_attached() || !geometry_.has_value() || root_page.value() == 0U) {
      return false;
    }
    Pager& pager = database.pager();
    if (!pager.in_read_transaction() || pager.page_count() == 0U ||
        pager.page_size() != geometry_->page_size()) {
      return false;
    }
    const std::uint64_t dv = pager.data_version();
    if (dv != data_version_) {
      const DatabaseHeader* const header = pager.header();
      if (header == nullptr || header->usable_size() != geometry_->usable_size() ||
          (!table && (header->schema_format() != 4U || header->text_encoding() != 1U ||
                      record_options_.schema_format != DatabaseSchemaFormat::kFour))) {
        return false;
      }
    }
    std::optional<ReadPagePin> pin = pager.TryReadCachedPage(root_page);
    if (!pin.has_value()) {
      return false;
    }
    const auto page = TryParseCachedPage(pin->frame(), root_page, *geometry_);
    if (!page.has_value() || page->is_table() != table ||
        (page->cell_count() == 0U && !page->is_leaf() && root_page != PageNumber{1})) {
      return false;
    }
    pager_ = &pager;
    table_ = table;
    data_version_ = dv;
    empty_database_ = false;
    AttachFresh(database, root_page, CursorAccess::Read);
    frames_[0].emplace(std::move(*pin));
    frame_count_ = 1U;
    root_page_view_.emplace(*page);
    page_view_.emplace(*page);
    return true;
  }

  [[nodiscard]] Status ReopenPreservingInfo(BtreeDatabase& database, PageNumber root_page,
                                            RecordCodecOptions options) {
    CloseForReuse();
    return ReopenRootCommon(database, root_page, false, options);
  }

  [[nodiscard]] Status Reopen(BtreeDatabase& database, PageNumber root_page, bool table,
                              std::optional<IndexComparisonInfo> index_info = std::nullopt,
                              RecordCodecOptions options = {}) {
    Close();
    auto reopened = ReopenRootCommon(database, root_page, table, options);
    if (reopened.has_value() && !empty_database_) {
      index_info_ = std::move(index_info);
    }
    return reopened;
  }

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

  [[nodiscard]] Result<bool> Next() {
    cell_view_.reset();
    if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() && page_view_->is_leaf() &&
        pager_->in_read_transaction() && pager_->data_version() == data_version_ &&
        frame_count_ > 0U) {
      if (auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
        const std::size_t next_index = opt->index + 1U;
        if (next_index < page_view_->cell_count()) {
          InvalidateOverflowPages();
          opt->index = next_index;
          return true;
        }
      }
    }
    auto prepared = PrepareStep(true);
    if (!prepared.has_value()) {
      return FailMovement(std::move(prepared.error()));
    }
    if (prepared->has_value()) {
      return **prepared;
    }
    auto advanced = NextImpl();
    if (!advanced.has_value()) {
      return FailMovement(std::move(advanced.error()));
    }
    if (!*advanced) {
      InvalidatePosition();
    }
    return *advanced;
  }

  [[nodiscard]] Result<bool> Previous() {
    cell_view_.reset();
    auto prepared = PrepareStep(false);
    if (!prepared.has_value()) {
      return FailMovement(std::move(prepared.error()));
    }
    if (prepared->has_value()) {
      return **prepared;
    }
    auto retreated = PreviousImpl();
    if (!retreated.has_value()) {
      return FailMovement(std::move(retreated.error()));
    }
    if (!*retreated) {
      InvalidatePosition();
    }
    return *retreated;
  }

  [[nodiscard]] Result<bool> SeekTable(std::int64_t target, BtreeSeekMode mode) {
    DiscardSavedPosition();
    if (!IsValidSeekMode(mode)) {
      InvalidatePosition();
      return std::unexpected(Misuse("invalid B-tree seek mode"));
    }
    auto nearest = MoveToTableKey(target);
    if (!nearest.has_value()) {
      return FailMovement(std::move(nearest.error()));
    }
    return ApplySeekMode(*nearest, mode);
  }

  [[nodiscard]] Frame& FrameAt(std::size_t depth) noexcept {
    auto& slot = frames_[depth];
    if (!slot.has_value()) {
      std::terminate();
    }
    return *slot;
  }

  [[nodiscard]] bool TryLoadChildIntoPageViewFast(std::size_t next_depth, PageNumber child_page,
                                                  BtreePageGeometry geom,
                                                  bool expect_table) noexcept {
    if (next_depth < frame_count_) {
      if (auto& existing = frames_[next_depth];
          existing.has_value() && existing->pin.frame().page_number() == child_page) {
        existing->index = 0U;
        if (next_depth + 1U == frame_count_ && page_view_.has_value() &&
            page_view_->page_number() == child_page && page_view_->cell_count() > 0U &&
            page_view_->is_table() == expect_table) {
          MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
              instrumentation::BtreeReadWorkMetric::PageHeaderParse);
          return true;
        }
        if (auto view = TryParseCachedPage(existing->pin.frame(), child_page, geom);
            view.has_value() && view->cell_count() > 0U && view->is_table() == expect_table) {
          page_view_.emplace(*view);
          return true;
        }
      }
    }
    std::optional<ReadPagePin> child_pin = pager_->TryReadCachedPage(child_page);
    if (!child_pin.has_value()) {
      return false;
    }
    const PageFrame& frame = child_pin->frame();
    const ByteView bytes = frame.bytes();
    const std::uint64_t key = BtreePageView::HeaderHintKey(child_page, geom);
    const PageFrame::HeaderHint& hint = frame.header_hint();
    if (bytes.size() != geom.page_size().value() || child_page.value() == 0U ||
        frame.page_number() != child_page || hint.key != key) {
      return false;
    }
    const BtreePageView view =
        BtreePageView::FromCachedHeader(bytes, child_page, geom, hint.word0, hint.word1);
    if (view.cell_count() == 0U || view.is_table() != expect_table) {
      return false;
    }
    MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
        instrumentation::BtreeReadWorkMetric::PageHeaderParse);
    for (std::size_t fi = next_depth; fi < frame_count_; ++fi) {
      frames_[fi].reset();
    }
    frames_[next_depth].emplace(std::move(*child_pin));
    frame_count_ = next_depth + 1U;
    page_view_.emplace(view);
    return true;
  }

  [[nodiscard]] bool TrySeekTableEqualLocalFast(std::int64_t target,
                                                BtreeSeekLocalResult& out) noexcept {
    if (!table_ || empty_database_ || resume_seek_from_depth_ ||
        (state_ != BtreeCursorPhase::Invalid && state_ != BtreeCursorPhase::Valid) ||
        frame_count_ < 1U || !frames_[0].has_value() || !pager_->in_read_transaction() ||
        pager_->data_version() != data_version_ || !geometry_.has_value() ||
        !root_page_view_.has_value() || root_page_view_->cell_count() == 0U) {
      return false;
    }
    const BtreePageGeometry geom = *geometry_;
    const BtreePageView* cur_page = &*root_page_view_;
    InvalidateOverflowPages();
    cell_view_.reset();
    std::size_t depth = 0U;
    while (true) {
      BtreePageSearchResult search{};
      if (!cur_page->TrySearchRowid(target, search)) {
        if (depth > 0U) {
          for (std::size_t fi = depth + 1U; fi < frame_count_; ++fi) {
            frames_[fi].reset();
          }
          frame_count_ = depth + 1U;
          state_ = BtreeCursorPhase::Invalid;
          resume_seek_from_depth_ = true;
        }
        return false;
      }
      if (!cur_page->is_leaf()) {
        const std::size_t next_depth = depth + 1U;
        PageNumber child_page{};
        if (next_depth >= kMaximumBtreeDepth ||
            !cur_page->TryReadInteriorChild(search.insertion_index, child_page)) {
          for (std::size_t fi = depth + 1U; fi < frame_count_; ++fi) {
            frames_[fi].reset();
          }
          frame_count_ = depth + 1U;
          if (depth == 0U) {
            page_view_ = root_page_view_;
          }
          state_ = BtreeCursorPhase::Invalid;
          resume_seek_from_depth_ = true;
          return false;
        }
        FrameAt(depth).index = search.insertion_index;
        if (!TryLoadChildIntoPageViewFast(next_depth, child_page, geom, true)) {
          for (std::size_t fi = next_depth; fi < frame_count_; ++fi) {
            frames_[fi].reset();
          }
          frame_count_ = next_depth;
          if (depth == 0U) {
            page_view_ = root_page_view_;
          }
          state_ = BtreeCursorPhase::Invalid;
          resume_descend_child_ = true;
          return false;
        }
        if (!page_view_.has_value()) {
          std::terminate();
        }
        cur_page = &*page_view_;
        depth = next_depth;
        continue;
      }
      for (std::size_t fi = depth + 1U; fi < frame_count_; ++fi) {
        frames_[fi].reset();
      }
      frame_count_ = depth + 1U;
      Frame& leaf_frame = FrameAt(depth);
      leaf_frame.index = search.cell_index;
      if (depth == 0U) {
        page_view_ = root_page_view_;
      }
      state_ = BtreeCursorPhase::Valid;
      if (search.comparison != 0) {
        InvalidatePosition();
        out = BtreeSeekLocalResult{.found = false};
        return true;
      }
      out = BtreeSeekLocalResult{
          .found = true,
          .leaf_page = leaf_frame.pin.frame().page_number(),
          .cell_index = search.cell_index,
      };
      out.has_local =
          cur_page->TryDecodeLeafLocalCell(search.cell_index, out.local_payload, &out.rowid);
      return true;
    }
  }

  [[nodiscard]] bool TrySeekIndexInt64GeLocalFast(std::int64_t target,
                                                  BtreeSeekLocalResult& out) noexcept {
    if (table_ || empty_database_ || resume_seek_from_depth_ ||
        (state_ != BtreeCursorPhase::Invalid && state_ != BtreeCursorPhase::Valid) ||
        frame_count_ < 1U || !frames_[0].has_value() || !pager_->in_read_transaction() ||
        pager_->data_version() != data_version_ || !geometry_.has_value() ||
        !root_page_view_.has_value() || root_page_view_->cell_count() == 0U ||
        !index_info_.has_value()) {
      return false;
    }
    const std::span<const IndexColumnOrder> columns = index_info_->columns();
    if (columns.empty() || (columns[0].direction() != IndexSortDirection::kAscending &&
                            columns[0].direction() != IndexSortDirection::kDescending)) {
      return false;
    }
    const IndexInt64ProbeOptions probe{
        .target = target,
        .prefix_bias = 1,
        .descending = columns[0].direction() == IndexSortDirection::kDescending,
        .allow_const_ints = record_options_.schema_format >= DatabaseSchemaFormat::kFour,
    };
    const BtreePageGeometry geom = *geometry_;
    const BtreePageView* cur_page = &*root_page_view_;
    InvalidateOverflowPages();
    cell_view_.reset();
    std::size_t depth = 0U;
    while (true) {
      BtreePageSearchResult found_pos{};
      if (!cur_page->TrySearchIndexInt64(probe, found_pos)) {
        if (depth > 0U) {
          for (std::size_t fi = depth + 1U; fi < frame_count_; ++fi) {
            frames_[fi].reset();
          }
          frame_count_ = depth + 1U;
          state_ = BtreeCursorPhase::Invalid;
          resume_seek_from_depth_ = true;
        }
        return false;
      }
      if (found_pos.comparison == 0 || cur_page->is_leaf()) {
        for (std::size_t fi = depth + 1U; fi < frame_count_; ++fi) {
          frames_[fi].reset();
        }
        frame_count_ = depth + 1U;
        if (depth == 0U) {
          page_view_ = root_page_view_;
        }
        if (cur_page->is_leaf() && found_pos.comparison < 0 &&
            found_pos.insertion_index < cur_page->cell_count()) {
          FrameAt(depth).index = found_pos.insertion_index;
          state_ = BtreeCursorPhase::Valid;
          out = BtreeSeekLocalResult{.found = true};
          if (cur_page->TryDecodeLeafLocalCell(found_pos.insertion_index, out.local_payload)) {
            MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
                instrumentation::BtreeReadWorkMetric::CellDecode);
            out.has_local = true;
          }
          return true;
        }
        if (found_pos.comparison >= 0) {
          FrameAt(depth).index = found_pos.cell_index;
          state_ = BtreeCursorPhase::Valid;
          out = BtreeSeekLocalResult{.found = true};
          if (cur_page->is_leaf() &&
              cur_page->TryDecodeLeafLocalCell(found_pos.cell_index, out.local_payload)) {
            MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
                instrumentation::BtreeReadWorkMetric::CellDecode);
            out.has_local = true;
          } else {
            out.has_local =
                cur_page->TryDecodeIndexLocalCell(found_pos.cell_index, out.local_payload);
          }
          return true;
        }
        // Past last cell on leaf: leave positioned at cell_index so fallback advances to next leaf.
        FrameAt(depth).index = found_pos.cell_index;
        state_ = BtreeCursorPhase::Valid;
        resume_seek_from_leaf_advance_ = true;
        return false;
      }
      const std::size_t next_depth = depth + 1U;
      PageNumber child_page{};
      if (next_depth >= kMaximumBtreeDepth ||
          !cur_page->TryReadInteriorChild(found_pos.insertion_index, child_page) ||
          !TryLoadChildIntoPageViewFast(next_depth, child_page, geom, false)) {
        for (std::size_t fi = next_depth; fi < frame_count_; ++fi) {
          frames_[fi].reset();
        }
        frame_count_ = next_depth;
        if (depth == 0U) {
          page_view_ = root_page_view_;
        }
        FrameAt(depth).index = found_pos.insertion_index;
        state_ = BtreeCursorPhase::Invalid;
        resume_descend_child_ = true;
        return false;
      }
      FrameAt(depth).index = found_pos.insertion_index;
      if (!page_view_.has_value()) {
        std::terminate();
      }
      cur_page = &*page_view_;
      depth = next_depth;
    }
  }

  [[nodiscard]] Result<BtreeSeekLocalResult> FinishTableSeekFromCurrentDepth(std::int64_t target,
                                                                             BtreeSeekMode mode) {
    while (true) {
      auto current_page = CurrentPage();
      if (!current_page.has_value()) {
        InvalidatePosition();
        return std::unexpected(std::move(current_page.error()));
      }
      const BtreePageView& page = **current_page;
      auto search = page.SearchRowid(target);
      if (!search.has_value()) {
        InvalidatePosition();
        return std::unexpected(std::move(search.error()));
      }
      if (!page.is_leaf()) {
        auto descended = DescendChild(search->insertion_index, page);
        if (!descended.has_value()) {
          InvalidatePosition();
          return std::unexpected(std::move(descended.error()));
        }
        continue;
      }
      SetCurrentIndex(search->cell_index);
      state_ = BtreeCursorPhase::Valid;
      auto found = ApplySeekMode(search->comparison, mode);
      if (!found.has_value()) {
        return std::unexpected(std::move(found.error()));
      }
      BtreeSeekLocalResult out{.found = *found};
      if (*found && state_ == BtreeCursorPhase::Valid && page_view_.has_value() &&
          page_view_->is_leaf() && frame_count_ > 0U) {
        if (const auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
          out.leaf_page = opt->pin.frame().page_number();
          out.cell_index = opt->index;
          out.has_local =
              page_view_->TryDecodeLeafLocalCell(opt->index, out.local_payload, &out.rowid);
        }
      }
      return out;
    }
  }

  [[nodiscard]] Result<BtreeSeekLocalResult> SeekTableWithLocal(std::int64_t target,
                                                                BtreeSeekMode mode) {
    if (mode == BtreeSeekMode::kEqual && !resume_descend_child_ && !resume_seek_from_depth_) {
      BtreeSeekLocalResult fast_out{};
      if (TrySeekTableEqualLocalFast(target, fast_out)) {
        return fast_out;
      }
    }
    if (resume_descend_child_) {
      resume_descend_child_ = false;
      auto current_page = CurrentPage();
      if (!current_page.has_value()) {
        InvalidatePosition();
        return std::unexpected(std::move(current_page.error()));
      }
      auto descended = DescendChild(CurrentFrame().index, **current_page);
      if (!descended.has_value()) {
        InvalidatePosition();
        return std::unexpected(std::move(descended.error()));
      }
      return FinishTableSeekFromCurrentDepth(target, mode);
    }
    if (resume_seek_from_depth_) {
      resume_seek_from_depth_ = false;
      return FinishTableSeekFromCurrentDepth(target, mode);
    }
    auto found = SeekTable(target, mode);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    BtreeSeekLocalResult out{.found = *found};
    if (*found && state_ == BtreeCursorPhase::Valid && page_view_.has_value() &&
        page_view_->is_leaf() && frame_count_ > 0U) {
      if (const auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
        out.leaf_page = opt->pin.frame().page_number();
        out.cell_index = opt->index;
        out.has_local =
            page_view_->TryDecodeLeafLocalCell(opt->index, out.local_payload, &out.rowid);
      }
    }
    return out;
  }

  [[nodiscard]] Result<BtreeSeekLocalResult> SeekIndexWithLocal(std::span<const SqlValue> key,
                                                                BtreeSeekMode mode) {
    if (mode == BtreeSeekMode::kGreaterOrEqual && key.size() == 1U &&
        key[0].type() == SqlValueType::kInteger && !resume_descend_child_ &&
        !resume_seek_from_depth_ && !resume_seek_from_leaf_advance_) {
      BtreeSeekLocalResult fast_out{};
      if (TrySeekIndexInt64GeLocalFast(key[0].integer_value().value_or(0), fast_out)) {
        return fast_out;
      }
    }
    if (resume_seek_from_leaf_advance_) {
      resume_seek_from_leaf_advance_ = false;
      auto applied = ApplySeekMode(-1, mode);
      if (!applied.has_value()) {
        return std::unexpected(std::move(applied.error()));
      }
      BtreeSeekLocalResult out{.found = *applied};
      if (*applied && state_ == BtreeCursorPhase::Valid && page_view_.has_value() &&
          frame_count_ > 0U) {
        if (const auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
          out.has_local = page_view_->TryDecodeIndexLocalCell(opt->index, out.local_payload);
        }
      }
      return out;
    }
    if (resume_descend_child_) {
      resume_descend_child_ = false;
      auto current_page = CurrentPage();
      if (!current_page.has_value()) {
        InvalidatePosition();
        return std::unexpected(std::move(current_page.error()));
      }
      auto descended = DescendChild(CurrentFrame().index, **current_page);
      if (!descended.has_value()) {
        InvalidatePosition();
        return std::unexpected(std::move(descended.error()));
      }
      resume_seek_from_depth_ = true;
    }
    const bool from_depth = std::exchange(resume_seek_from_depth_, false);
    auto found = SeekIndexValues(key, mode, from_depth);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    BtreeSeekLocalResult out{.found = *found};
    if (*found && state_ == BtreeCursorPhase::Valid && page_view_.has_value() &&
        frame_count_ > 0U) {
      if (const auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
        out.has_local = page_view_->TryDecodeIndexLocalCell(opt->index, out.local_payload);
      }
    }
    return out;
  }

  [[nodiscard]] Result<bool> SeekIndexValues(std::span<const SqlValue> key, BtreeSeekMode mode,
                                             bool from_current_depth = false) {
    if (!from_current_depth) {
      DiscardSavedPosition();
      if (!IsValidSeekMode(mode)) {
        InvalidatePosition();
        return std::unexpected(Misuse("invalid B-tree seek mode"));
      }
      if (table_) {
        return FailMovement(Misuse("index positioning requires an index cursor"));
      }
      const bool root_live =
          !empty_database_ &&
          (state_ == BtreeCursorPhase::Invalid || state_ == BtreeCursorPhase::Valid) &&
          frame_count_ >= 1U && root_page_view_.has_value() && root_page_view_->cell_count() > 0U &&
          frames_[0].has_value() && pager_->in_read_transaction() &&
          pager_->data_version() == data_version_;
      if (root_live) {
        InvalidateOverflowPages();
        cell_view_.reset();
        if (frame_count_ > 1U) {
          for (std::size_t fi = 1U; fi < frame_count_; ++fi) {
            frames_[fi].reset();
          }
          frame_count_ = 1U;
        }
        page_view_ = root_page_view_;
        state_ = BtreeCursorPhase::Invalid;
        if (auto& root_frame = frames_[0]; root_frame.has_value()) {
          root_frame->index = 0U;
        }
      } else {
        auto ready = ResetToRoot();
        if (!ready.has_value()) {
          return FailMovement(std::move(ready.error()));
        }
        if (!*ready) {
          return ApplySeekMode(-1, mode);
        }
      }
    }

    const EqualPrefixResult prefix_result = PrefixResultFor(mode);
    const std::span<const IndexColumnOrder> columns = IndexColumns();
    const bool fast_int_key = key.size() == 1U && key[0].type() == SqlValueType::kInteger &&
                              (columns[0].direction() == IndexSortDirection::kAscending ||
                               columns[0].direction() == IndexSortDirection::kDescending);
    const std::int64_t target_int = fast_int_key ? key[0].integer_value().value_or(0) : 0;
    const bool descending =
        fast_int_key && columns[0].direction() == IndexSortDirection::kDescending;
    const int prefix_bias = prefix_result == EqualPrefixResult::kLess
                                ? -1
                                : (prefix_result == EqualPrefixResult::kGreater ? 1 : 0);
    const bool allow_const_ints = record_options_.schema_format >= DatabaseSchemaFormat::kFour;
    ByteBuffer scratch;
    while (true) {
      auto current_page = CurrentPage();
      if (!current_page.has_value()) {
        return FailMovement(std::move(current_page.error()));
      }
      const BtreePageView& page = **current_page;
      BtreePageSearchResult found_pos{};
      if (!(fast_int_key && page.TrySearchIndexInt64(
                                IndexInt64ProbeOptions{
                                    .target = target_int,
                                    .prefix_bias = prefix_bias,
                                    .descending = descending,
                                    .allow_const_ints = allow_const_ints,
                                },
                                found_pos))) {
        auto search = btree_internal::SearchIndexCells(
            page.cell_count(),
            [this, &page, key, columns, prefix_result,
             &scratch](std::size_t index) -> Result<std::weak_ordering> {
              ByteView local_payload{};
              if (page.TryDecodeIndexLocalCell(index, local_payload)) {
                auto compared = CompareEncodedIndexRecord(local_payload, key, columns,
                                                          prefix_result, record_options_);
                if (!compared.has_value()) {
                  return std::unexpected(std::move(compared.error()));
                }
                return compared->ordering;
              }
              SetCurrentIndex(index);
              auto cell = page.cell(index);
              if (!cell.has_value()) {
                return std::unexpected(std::move(cell.error()));
              }
              auto compared = CompareCell(*cell, key, columns, prefix_result, scratch);
              InvalidateOverflowPages();
              return compared;
            });
        if (!search.has_value()) {
          return FailMovement(std::move(search.error()));
        }
        found_pos = *search;
      }
      if (found_pos.comparison == 0 || page.is_leaf()) {
        if (page.is_leaf() && found_pos.comparison < 0 && mode == BtreeSeekMode::kGreaterOrEqual &&
            found_pos.insertion_index < page.cell_count()) {
          SetCurrentIndex(found_pos.insertion_index);
          state_ = BtreeCursorPhase::Valid;
          return true;
        }
        if (page.is_leaf() && found_pos.comparison > 0 && mode == BtreeSeekMode::kLessOrEqual &&
            found_pos.cell_index > 0U) {
          SetCurrentIndex(found_pos.cell_index - 1U);
          state_ = BtreeCursorPhase::Valid;
          return true;
        }
        SetCurrentIndex(found_pos.cell_index);
        state_ = BtreeCursorPhase::Valid;
        return ApplySeekMode(found_pos.comparison, mode);
      }
      auto descended = DescendChild(found_pos.insertion_index, page);
      if (!descended.has_value()) {
        return FailMovement(std::move(descended.error()));
      }
    }
  }

  [[nodiscard]] Result<std::weak_ordering> CompareCurrentValues(std::span<const SqlValue> key) {
    if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() &&
        pager_->in_read_transaction() && pager_->data_version() == data_version_ &&
        frame_count_ > 0U) {
      const BtreePageView& page = *page_view_;
      const std::size_t current_index = CurrentFrame().index;
      const auto columns = IndexColumns();
      if (key.size() == 1U && key[0].type() == SqlValueType::kInteger &&
          (columns[0].direction() == IndexSortDirection::kAscending ||
           columns[0].direction() == IndexSortDirection::kDescending)) {
        int cmp = 0;
        if (page.TryCompareIndexCellInt64(
                current_index,
                IndexInt64ProbeOptions{
                    .target = key[0].integer_value().value_or(0),
                    .prefix_bias = 0,
                    .descending = columns[0].direction() == IndexSortDirection::kDescending,
                    .allow_const_ints =
                        record_options_.schema_format >= DatabaseSchemaFormat::kFour,
                },
                cmp)) {
          MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::kBtreeComparisons, 1);
          return cmp < 0 ? std::weak_ordering::less
                         : (cmp > 0 ? std::weak_ordering::greater : std::weak_ordering::equivalent);
        }
      }
      ByteView local_payload{};
      if (page.TryDecodeIndexLocalCell(current_index, local_payload)) {
        MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::kBtreeComparisons, 1);
        auto compared = CompareEncodedIndexRecord(local_payload, key, columns,
                                                  EqualPrefixResult::kEquivalent, record_options_);
        if (!compared.has_value()) {
          return std::unexpected(std::move(compared.error()));
        }
        return compared->ordering;
      }
    }
    auto cell = CurrentCell();
    if (!cell.has_value()) {
      return std::unexpected(std::move(cell.error()));
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::kBtreeComparisons, 1);
    ByteBuffer scratch;
    return CompareCell(**cell, key, IndexColumns(), EqualPrefixResult::kEquivalent, scratch);
  }

  [[nodiscard]] Result<const BtreeCellView*> CurrentCell() {
    if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() &&
        pager_->in_read_transaction() && pager_->data_version() == data_version_ &&
        frame_count_ > 0U) {
      if (!cell_view_.has_value()) {
        auto cell = page_view_->cell(CurrentFrame().index);
        if (!cell.has_value()) {
          return std::unexpected(std::move(cell.error()));
        }
        cell_view_.emplace(*cell);
      }
      return &*cell_view_;
    }
    auto snapshot = CheckSnapshot();
    if (!snapshot.has_value()) {
      return std::unexpected(std::move(snapshot.error()));
    }
    if (state_ == BtreeCursorPhase::RequireSeek || state_ == BtreeCursorPhase::SkipNext) {
      auto restored = RestorePosition();
      if (!restored.has_value()) {
        return std::unexpected(std::move(restored.error()));
      }
      if (!*restored) {
        return std::unexpected(
            MakeError(ErrorCode::kNotFound, "original B-tree entry was deleted"));
      }
    }
    return PositionedCell();
  }

  [[nodiscard]] Result<FileOffset> CurrentPayloadOffset() {
    auto cell = CurrentCell();
    if (!cell.has_value()) {
      return std::unexpected(std::move(cell.error()));
    }
    if (!geometry_.has_value()) {
      return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
    }
    const auto geometry = *geometry_;
    const auto& frame = CurrentFrame().pin.frame();
    return btree_internal::PayloadFileOffset(frame.page_number(), geometry, frame.bytes(), **cell);
  }

  [[nodiscard]] Status ReadCellPayload(
      const BtreeCellView& cell, ByteOffset offset, MutableByteView destination,
      PayloadReadExtent extent = PayloadReadExtent::RequestedRange) {
    auto snapshot = CheckSnapshot();
    if (!snapshot.has_value()) {
      return std::unexpected(std::move(snapshot.error()));
    }
    return CopyCellPayloadRange(cell, offset, destination, extent);
  }

 private:
  [[nodiscard]] Status CopyCellPayloadRange(const BtreeCellView& cell, ByteOffset offset,
                                            MutableByteView destination, PayloadReadExtent extent) {
    if (!geometry_.has_value()) {
      return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
    }
    return ReadPayloadRange(cell, *geometry_, offset, destination, extent);
  }

 public:
  [[nodiscard]] Status EnsureCompletePayloadPossible(const BtreeCellView& cell) {
    const std::size_t payload_size = cell.payload_size().value();
    const std::size_t local_size = cell.local_payload().size();
    if (payload_size <= local_size) {
      return {};
    }
    if (!geometry_.has_value()) {
      return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
    }
    const BtreePageGeometry geometry = geometry_.value();
    const std::size_t remaining = payload_size - local_size;
    const std::size_t capacity = geometry.overflow_payload_capacity().value();
    const std::size_t required = 1U + (remaining - 1U) / capacity;
    if (required > pager_->page_count()) {
      return std::unexpected(Corruption("B-tree payload cannot fit in the current snapshot"));
    }
    return {};
  }

  [[nodiscard]] Result<ByteBuffer> CopyPayload() try {
    auto cell = CurrentCell();
    if (!cell.has_value()) {
      return std::unexpected(std::move(cell.error()));
    }
    auto possible = EnsureCompletePayloadPossible(**cell);
    if (!possible.has_value()) {
      return std::unexpected(std::move(possible.error()));
    }
    ByteBuffer copied{(*cell)->payload_size()};
    auto read = ReadCellPayload(**cell, ByteOffset{0}, copied.mutable_view());
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    return copied;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }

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
                                                              ByteCount maximum_record_bytes) {
    auto possible = EnsureCompletePayloadPossible(cell);
    if (!possible.has_value()) {
      return std::unexpected(std::move(possible.error()));
    }
    if (cell.payload_size() > maximum_record_bytes) {
      return std::unexpected(
          MakeError(ErrorCode::kTooLarge, "B-tree record exceeds the requested size limit"));
    }
    if (cell.local_payload().size() == cell.payload_size().value()) {
      return RecordPrefixView::Parse(cell.local_payload(), cell.payload_size(), requested_fields,
                                     record_options());
    }
    bool complete_chain_read = false;
    const auto fail_after_chain_validation =
        [this, &cell, &complete_chain_read](Error error) -> Result<RecordPrefixView> {
      if (!complete_chain_read) {
        auto read = ReadCellPayload(cell, ByteOffset{0}, {}, PayloadReadExtent::CompletePayload);
        if (!read.has_value()) {
          return std::unexpected(std::move(read.error()));
        }
      }
      return std::unexpected(std::move(error));
    };
    auto header_size = RecordPrefixView::RequiredHeaderSize(cell.local_payload(),
                                                            cell.payload_size(), record_options());
    if (!header_size.has_value()) {
      return fail_after_chain_validation(std::move(header_size.error()));
    }
    ByteView header = cell.local_payload();
    if (header_size->value() > header.size()) {
      auto read = ReadComparisonPrefix(cell, *header_size, scratch);
      if (!read.has_value()) {
        return std::unexpected(std::move(read.error()));
      }
      complete_chain_read = true;
      header = scratch.view().first(header_size->value());
    }
    auto prefix_size = RecordPrefixView::RequiredPrefixSize(header, cell.payload_size(),
                                                            requested_fields, record_options());
    header = {};
    if (!prefix_size.has_value()) {
      return fail_after_chain_validation(std::move(prefix_size.error()));
    }

    ByteView encoded;
    if (prefix_size->value() <= cell.local_payload().size()) {
      auto read = ReadCellPayload(cell, ByteOffset{0}, {}, PayloadReadExtent::CompletePayload);
      if (!read.has_value()) {
        return std::unexpected(std::move(read.error()));
      }
      encoded = cell.local_payload().first(prefix_size->value());
    } else if (complete_chain_read && *prefix_size == *header_size) {
      encoded = scratch.view().first(prefix_size->value());
    } else {
      auto read = ReadComparisonPrefix(cell, *prefix_size, scratch);
      if (!read.has_value()) {
        return std::unexpected(std::move(read.error()));
      }
      encoded = scratch.view().first(prefix_size->value());
    }
    auto record =
        RecordPrefixView::Parse(encoded, cell.payload_size(), requested_fields, record_options());
    if (!record.has_value()) {
      return std::unexpected(std::move(record.error()));
    }
    return *record;
  }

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
                                                                   ByteBuffer& scratch) {
    const auto compare = [this, &key,
                          key_field_count](const auto& record) -> Result<std::weak_ordering> {
      return CompareRecordPrefixes(record, key, IndexColumns().first(key_field_count));
    };
    return CompareCellPrefix(cell, key_field_count, compare, scratch);
  }

  [[nodiscard]] Status ReadComparisonPrefix(const BtreeCellView& cell, ByteCount size,
                                            ByteBuffer& scratch) {
    if (scratch.size() < size) {
      scratch = ByteBuffer{};
      try {
        scratch = ByteBuffer{size};
      } catch (const std::bad_alloc&) {
        return std::unexpected(Error::OutOfMemory());
      } catch (const std::length_error&) {
        return std::unexpected(Error::OutOfMemory());
      }
    }
    return ReadCellPayload(cell, ByteOffset{0}, scratch.mutable_view().first(size.value()),
                           PayloadReadExtent::CompletePayload);
  }

 private:
  [[nodiscard]] Result<bool> ApplySeekMode(int comparison, BtreeSeekMode mode) {
    if (state_ != BtreeCursorPhase::Valid) {
      return false;
    }
    Result<bool> positioned{true};
    switch (mode) {
      case BtreeSeekMode::kEqual:
        positioned = comparison == 0;
        break;
      case BtreeSeekMode::kGreaterOrEqual:
        if (comparison < 0) {
          positioned = NextImpl();
        }
        break;
      case BtreeSeekMode::kGreater:
        if (comparison <= 0) {
          positioned = NextImpl();
        }
        break;
      case BtreeSeekMode::kLessOrEqual:
        if (comparison > 0) {
          positioned = PreviousImpl();
        }
        break;
      case BtreeSeekMode::kLess:
        if (comparison >= 0) {
          positioned = PreviousImpl();
        }
        break;
    }
    if (!positioned.has_value()) {
      return FailMovement(std::move(positioned.error()));
    }
    if (!*positioned) {
      InvalidatePosition();
    }
    return *positioned;
  }

  template <typename CompareCell>
  [[nodiscard]] Result<int> MoveToIndexKey(CompareCell&& compare_cell) {
    if (table_) {
      return std::unexpected(Misuse("index positioning requires an index cursor"));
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
      auto search = btree_internal::SearchIndexCells(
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

  [[nodiscard]] Result<int> MoveToTableKey(std::int64_t target) {
    if (!table_) {
      return std::unexpected(Misuse("rowid positioning requires a table cursor"));
    }
    const bool root_live =
        !empty_database_ &&
        (state_ == BtreeCursorPhase::Invalid || state_ == BtreeCursorPhase::Valid) &&
        frame_count_ >= 1U && root_page_view_.has_value() && root_page_view_->cell_count() > 0U &&
        frames_[0].has_value() && pager_->in_read_transaction() &&
        pager_->data_version() == data_version_;
    if (root_live) {
      InvalidateOverflowPages();
      cell_view_.reset();
      if (frame_count_ > 1U) {
        for (std::size_t fi = 1U; fi < frame_count_; ++fi) {
          frames_[fi].reset();
        }
        frame_count_ = 1U;
      }
      page_view_ = root_page_view_;
      state_ = BtreeCursorPhase::Invalid;
      if (auto& root_frame = frames_[0]; root_frame.has_value()) {
        root_frame->index = 0U;
      }
    } else {
      auto ready = ResetToRoot();
      if (!ready.has_value()) {
        return std::unexpected(std::move(ready.error()));
      }
      if (!*ready) {
        return -1;
      }
    }
    while (true) {
      auto current_page = CurrentPage();
      if (!current_page.has_value()) {
        return std::unexpected(std::move(current_page.error()));
      }
      const BtreePageView& page = **current_page;
      auto search = page.SearchRowid(target);
      if (!search.has_value()) {
        return std::unexpected(std::move(search.error()));
      }
      if (!page.is_leaf()) {
        auto descended = DescendChild(search->insertion_index, page);
        if (!descended.has_value()) {
          return std::unexpected(std::move(descended.error()));
        }
        continue;
      }
      SetCurrentIndex(search->cell_index);
      state_ = BtreeCursorPhase::Valid;
      return search->comparison;
    }
  }

 public:
  CursorCore(BtreeDatabase& database, PageNumber root_page, bool table, std::uint64_t data_version,
             std::optional<BtreePageGeometry> geometry, bool empty_database,
             std::optional<IndexComparisonInfo> index_info = std::nullopt,
             RecordCodecOptions options = {}) noexcept
      : CursorState(database, empty_database ? PageNumber{} : root_page, CursorAccess::Read),
        pager_(&database.pager()),
        table_(table),
        data_version_(data_version),
        geometry_(geometry),
        empty_database_(empty_database),
        index_info_(std::move(index_info)),
        record_options_(options) {}

 private:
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

  [[nodiscard]] Result<const BtreePageView*> CurrentPage() const {
    if (!page_view_.has_value()) {
      if (!geometry_.has_value()) {
        return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
      }
      const Frame& frame = CurrentFrame();
      auto page =
          ParseCachedPage(frame.pin.frame(), frame.pin.frame().page_number(), geometry_.value());
      if (!page.has_value()) {
        return std::unexpected(std::move(page.error()));
      }
      page_view_.emplace(*page);
    }
    return &*page_view_;
  }

  [[nodiscard]] Result<const BtreeCellView*> PositionedCell() {
    if (state_ != BtreeCursorPhase::Valid) {
      return std::unexpected(Misuse("B-tree cursor is not positioned"));
    }
    if (!cell_view_.has_value()) {
      auto page = CurrentPage();
      if (!page.has_value()) {
        return std::unexpected(std::move(page.error()));
      }
      auto cell = (*page)->cell(CurrentFrame().index);
      if (!cell.has_value()) {
        return std::unexpected(std::move(cell.error()));
      }
      cell_view_.emplace(*cell);
    }
    return &*cell_view_;
  }

  [[nodiscard]] Status CheckSnapshot() {
    if (state_ == BtreeCursorPhase::Fault) {
      auto tripped = CheckTripped();
      if (!tripped.has_value()) {
        return tripped;
      }
      return std::unexpected(SchemaChanged("B-tree cursor belongs to an obsolete pager snapshot"));
    }
    if (!pager_->in_read_transaction()) {
      return std::unexpected(Misuse("B-tree cursor requires an active read transaction"));
    }
    if (pager_->data_version() != data_version_) {
      state_ = BtreeCursorPhase::Fault;
      InvalidatePosition();
      return std::unexpected(SchemaChanged("B-tree cursor belongs to an obsolete pager snapshot"));
    }
    return {};
  }

  [[nodiscard]] Status CheckPositionActive() override { return CheckSnapshot(); }

  [[nodiscard]] Result<btree_internal::CursorPositionData> CapturePositionKey() override {
    auto cell = PositionedCell();
    if (!cell.has_value()) {
      return std::unexpected(std::move(cell.error()));
    }
    if (table_) {
      const auto rowid = (*cell)->rowid();
      if (!rowid.has_value()) {
        return std::unexpected(Corruption("table B-tree cell is missing its rowid"));
      }
      return btree_internal::CursorPositionData{*rowid};
    }
    const std::size_t size = (*cell)->payload_size().value();
    if (size > std::numeric_limits<std::size_t>::max() - btree_internal::kSavedIndexKeyPadding) {
      return std::unexpected(MakeError(ErrorCode::kTooLarge, "saved index key is too large"));
    }
    try {
      ByteBuffer key{ByteCount{size + btree_internal::kSavedIndexKeyPadding}};
      auto copied = CopyCellPayloadRange(**cell, ByteOffset{0}, key.mutable_view().first(size),
                                         PayloadReadExtent::CompletePayload);
      if (!copied.has_value()) {
        return std::unexpected(std::move(copied.error()));
      }
      std::ranges::fill(key.mutable_view().last(btree_internal::kSavedIndexKeyPadding),
                        std::byte{0});
      return btree_internal::CursorPositionData{std::move(key)};
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  [[nodiscard]] Result<int> MoveToSavedKey(const btree_internal::CursorPositionData& key) override {
    if (const auto* rowid = std::get_if<std::int64_t>(&key); rowid != nullptr) {
      return MoveToTableKey(*rowid);
    }
    const auto* bytes = std::get_if<ByteBuffer>(&key);
    if (table_ || !index_info_.has_value() || bytes == nullptr ||
        bytes->size().value() < btree_internal::kSavedIndexKeyPadding) {
      return std::unexpected(Corruption("saved index position is missing its encoded key"));
    }
    const IndexComparisonInfo& info = *index_info_;
    const ByteView encoded =
        bytes->view().first(bytes->size().value() - btree_internal::kSavedIndexKeyPadding);
    auto unpacked = UnpackedIndexRecord::Decode(encoded, info, record_options_);
    if (!unpacked.has_value()) {
      return std::unexpected(std::move(unpacked.error()));
    }
    ByteBuffer scratch;
    return MoveToIndexKey([this, &unpacked, &info, &scratch](const BtreeCellView& cell) {
      return CompareCell(cell, unpacked->fields(), info.all_columns(),
                         EqualPrefixResult::kEquivalent, scratch);
    });
  }

  void InvalidatePositionMetadata() noexcept override {
    InvalidateOverflowPages();
    cell_view_.reset();
    page_view_.reset();
    root_page_view_.reset();
  }

  void ReleasePathPages() noexcept override {
    InvalidatePositionMetadata();
    for (std::size_t index = 0; index < frame_count_; ++index) {
      frames_[index].reset();
    }
    frame_count_ = 0;
    resume_seek_from_depth_ = false;
    resume_descend_child_ = false;
    resume_seek_from_leaf_advance_ = false;
  }

  void InvalidatePosition() noexcept {
    InvalidateOverflowPages();
    resume_seek_from_depth_ = false;
    resume_descend_child_ = false;
    resume_seek_from_leaf_advance_ = false;
    if (state_ != BtreeCursorPhase::Fault) {
      state_ = BtreeCursorPhase::Invalid;
    }
    cell_view_.reset();
    if (frame_count_ != 1U) {
      page_view_ = root_page_view_;
    }
    for (std::size_t index = 1; index < frame_count_; ++index) {
      frames_[index].reset();
    }
    if (auto& root = frames_[0]; root.has_value()) {
      frame_count_ = 1;
      root->index = 0;
    } else {
      frame_count_ = 0;
    }
  }

  [[nodiscard]] Result<bool> FailMovement(Error error) {
    InvalidatePosition();
    return std::unexpected(std::move(error));
  }

  [[nodiscard]] Result<bool> ResetToRoot() {
    cell_view_.reset();
    auto snapshot = CheckSnapshot();
    if (!snapshot.has_value()) {
      return std::unexpected(std::move(snapshot.error()));
    }
    InvalidatePosition();
    if (empty_database_) {
      return false;
    }
    if (frame_count_ == 0U) {
      if (!geometry_.has_value()) {
        return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
      }
      auto root = LoadRoot(*pager_, root_page_, *geometry_, table_);
      if (!root.has_value()) {
        return std::unexpected(std::move(root.error()));
      }
      frames_[0].emplace(std::move(root->pin));
      frame_count_ = 1;
      root_page_view_.emplace(root->view);
      page_view_.emplace(root->view);
    }

    auto current_page = CurrentPage();
    if (!current_page.has_value()) {
      return std::unexpected(std::move(current_page.error()));
    }
    const BtreePageView& root = **current_page;
    if (root.cell_count() > 0) {
      return true;
    }
    if (root.is_leaf()) {
      return false;
    }
    if (root_page_ != PageNumber{1}) {
      return std::unexpected(Corruption("only page one may contain an empty interior B-tree root"));
    }
    auto descended = DescendChild(0, root);
    if (!descended.has_value()) {
      return std::unexpected(std::move(descended.error()));
    }
    return true;
  }

  [[nodiscard]] Result<PageNumber> ChildAt(const BtreePageView& page,
                                           std::size_t child_slot) const {
    if (page.is_leaf() || child_slot > page.cell_count()) {
      return std::unexpected(Corruption("B-tree child slot is invalid"));
    }
    if (child_slot == page.cell_count()) {
      if (!page.rightmost_child().has_value()) {
        return std::unexpected(Corruption("B-tree interior page is missing its rightmost child"));
      }
      return *page.rightmost_child();
    }
    auto cell = page.cell(child_slot);
    if (!cell.has_value()) {
      return std::unexpected(std::move(cell.error()));
    }
    if (!cell->left_child().has_value()) {
      return std::unexpected(Corruption("B-tree interior cell is missing its left child"));
    }
    return *cell->left_child();
  }

  [[nodiscard]] Status DescendChild(std::size_t child_slot, const BtreePageView& parent) {
    if (frame_count_ >= kMaximumBtreeDepth) {
      return std::unexpected(Corruption("B-tree depth exceeds SQLite's cursor limit"));
    }
    PageNumber child_page_number{};
    if (!parent.TryReadInteriorChild(child_slot, child_page_number)) {
      auto checked_child = ChildAt(parent, child_slot);
      if (!checked_child.has_value()) {
        return std::unexpected(std::move(checked_child.error()));
      }
      child_page_number = *checked_child;
    }
    SetCurrentIndex(child_slot);

    std::optional<ReadPagePin> child_pin = pager_->TryReadCachedPage(child_page_number);
    if (!child_pin.has_value()) {
      auto read = pager_->ReadPage(child_page_number);
      if (!read.has_value()) {
        return std::unexpected(std::move(read.error()));
      }
      child_pin.emplace(std::move(*read));
    }
    if (!geometry_.has_value()) {
      return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
    }
    std::optional<BtreePageView> child =
        TryParseCachedPage(child_pin->frame(), child_page_number, geometry_.value());
    if (!child.has_value()) {
      auto parsed = ParseCachedPage(child_pin->frame(), child_page_number, geometry_.value());
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      child.emplace(*parsed);
    }
    const BtreePageView child_view = *child;
    if (child_view.cell_count() == 0) {
      return std::unexpected(Corruption("non-root B-tree page is empty"));
    }
    if (child_view.is_table() != table_) {
      return std::unexpected(Corruption("B-tree child has the wrong tree kind"));
    }

    cell_view_.reset();
    page_view_.reset();
    frames_[frame_count_].emplace(std::move(*child_pin));
    ++frame_count_;
    page_view_.emplace(child_view);
    return {};
  }

  [[nodiscard]] Status DescendLeftmost() {
    while (true) {
      auto current_page = CurrentPage();
      if (!current_page.has_value()) {
        return std::unexpected(std::move(current_page.error()));
      }
      const BtreePageView& page = **current_page;
      if (page.is_leaf()) {
        SetCurrentIndex(0);
        return {};
      }
      auto descended = DescendChild(0, page);
      if (!descended.has_value()) {
        return std::unexpected(std::move(descended.error()));
      }
    }
  }

  [[nodiscard]] Status DescendRightmost() {
    while (true) {
      auto current_page = CurrentPage();
      if (!current_page.has_value()) {
        return std::unexpected(std::move(current_page.error()));
      }
      const BtreePageView& page = **current_page;
      if (page.is_leaf()) {
        SetCurrentIndex(page.cell_count() - 1U);
        return {};
      }
      auto descended = DescendChild(page.cell_count(), page);
      if (!descended.has_value()) {
        return std::unexpected(std::move(descended.error()));
      }
    }
  }

  void PopFrame() noexcept {
    assert(frame_count_ > 1);
    InvalidateOverflowPages();
    cell_view_.reset();
    page_view_.reset();
    frames_[frame_count_ - 1U].reset();
    --frame_count_;
  }

  [[nodiscard]] bool is_table_cursor() const noexcept { return table_; }
  [[nodiscard]] std::size_t frame_depth() const noexcept { return frame_count_; }
  [[nodiscard]] std::size_t current_frame_index() const noexcept { return CurrentFrame().index; }

  [[nodiscard]] Result<std::uint64_t> CountEntriesImpl() {
    return btree_internal::CountBtreeEntries(*this);
  }

  [[nodiscard]] Result<bool> NextImpl() {
    auto current_page = CurrentPage();
    if (!current_page.has_value()) {
      return std::unexpected(std::move(current_page.error()));
    }
    const BtreePageView& page = **current_page;

    const std::size_t next_index = CurrentFrame().index + 1U;
    if (next_index < page.cell_count()) {
      SetCurrentIndex(next_index);
      if (page.is_leaf()) {
        return true;
      }
      auto descended = DescendChild(next_index, page);
      if (!descended.has_value()) {
        return std::unexpected(std::move(descended.error()));
      }
      auto leftmost = DescendLeftmost();
      if (!leftmost.has_value()) {
        return std::unexpected(std::move(leftmost.error()));
      }
      return true;
    }

    if (!page.is_leaf()) {
      auto descended = DescendChild(page.cell_count(), page);
      if (!descended.has_value()) {
        return std::unexpected(std::move(descended.error()));
      }
      auto leftmost = DescendLeftmost();
      if (!leftmost.has_value()) {
        return std::unexpected(std::move(leftmost.error()));
      }
      return true;
    }

    while (frame_count_ > 1U) {
      PopFrame();
      auto parent_page = CurrentPage();
      if (!parent_page.has_value()) {
        return std::unexpected(std::move(parent_page.error()));
      }
      const BtreePageView& parent = **parent_page;
      const std::size_t child_slot = CurrentFrame().index;
      if (child_slot >= parent.cell_count()) {
        continue;
      }
      if (!table_) {
        return true;
      }

      auto descended = DescendChild(child_slot + 1U, parent);
      if (!descended.has_value()) {
        return std::unexpected(std::move(descended.error()));
      }
      auto leftmost = DescendLeftmost();
      if (!leftmost.has_value()) {
        return std::unexpected(std::move(leftmost.error()));
      }
      return true;
    }
    return false;
  }

  [[nodiscard]] Result<bool> PreviousImpl() {
    auto current_page = CurrentPage();
    if (!current_page.has_value()) {
      return std::unexpected(std::move(current_page.error()));
    }
    const BtreePageView& page = **current_page;

    if (!page.is_leaf()) {
      auto descended = DescendChild(CurrentFrame().index, page);
      if (!descended.has_value()) {
        return std::unexpected(std::move(descended.error()));
      }
      auto rightmost = DescendRightmost();
      if (!rightmost.has_value()) {
        return std::unexpected(std::move(rightmost.error()));
      }
      return true;
    }

    if (CurrentFrame().index > 0) {
      SetCurrentIndex(CurrentFrame().index - 1U);
      return true;
    }

    while (frame_count_ > 1U) {
      PopFrame();
      auto parent_page = CurrentPage();
      if (!parent_page.has_value()) {
        return std::unexpected(std::move(parent_page.error()));
      }
      const BtreePageView& parent = **parent_page;
      const std::size_t child_slot = CurrentFrame().index;
      if (child_slot == 0) {
        continue;
      }
      SetCurrentIndex(child_slot - 1U);
      if (!table_) {
        return true;
      }

      auto descended = DescendChild(child_slot - 1U, parent);
      if (!descended.has_value()) {
        return std::unexpected(std::move(descended.error()));
      }
      auto rightmost = DescendRightmost();
      if (!rightmost.has_value()) {
        return std::unexpected(std::move(rightmost.error()));
      }
      return true;
    }
    return false;
  }

  Pager* pager_;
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

[[nodiscard]] Error MovedFromCursor() noexcept {
  return Misuse("operation on a moved-from B-tree cursor");
}

}  // namespace

struct TableBtreeCursor::Impl {
  template <typename... Args>
  explicit Impl(Args&&... args) noexcept : core(std::forward<Args>(args)...) {}

  CursorCore core;
};

struct IndexBtreeCursor::Impl {
  template <typename... Args>
  explicit Impl(Args&&... args) noexcept : core(std::forward<Args>(args)...) {}

  CursorCore core;
};

TableBtreeCursor::TableBtreeCursor(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

TableBtreeCursor::TableBtreeCursor(TableBtreeCursor&&) noexcept = default;

TableBtreeCursor& TableBtreeCursor::operator=(TableBtreeCursor&&) noexcept = default;

TableBtreeCursor::~TableBtreeCursor() = default;

Result<TableBtreeCursor> TableBtreeCursor::Open(BtreeDatabase& database, PageNumber root_page) try {
  auto impl = CursorCore::OpenInto<Impl>(database, root_page, true);
  if (!impl.has_value()) {
    return std::unexpected(std::move(impl.error()));
  }
  return TableBtreeCursor{std::move(*impl)};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

bool TableBtreeCursor::valid() const noexcept { return impl_ != nullptr && impl_->core.valid(); }

void TableBtreeCursor::Close() noexcept {
  if (impl_ != nullptr) {
    impl_->core.Close();
  }
}

Status TableBtreeCursor::Reopen(BtreeDatabase& database, PageNumber root_page) try {
  if (impl_ == nullptr) {
    auto opened = Open(database, root_page);
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    impl_ = std::move(opened->impl_);
    return {};
  }
  return impl_->core.Reopen(database, root_page, true);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

bool TableBtreeCursor::TryReopenFast(BtreeDatabase& database, PageNumber root_page) noexcept {
  return impl_ != nullptr && impl_->core.TryReopenFastCommon(database, root_page, true);
}

bool TableBtreeCursor::HasMoved() const noexcept {
  return impl_ != nullptr && impl_->core.HasMoved();
}

bool TableBtreeCursor::HasPosition() const noexcept {
  return impl_ != nullptr && impl_->core.HasPosition();
}

Result<bool> TableBtreeCursor::RestorePosition() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.RestorePosition();
}

Status TableBtreeCursor::ClearPosition() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  impl_->core.ClearPosition();
  return {};
}

void TableBtreeCursor::ParkPosition() noexcept {
  if (impl_ != nullptr) {
    impl_->core.ParkPosition();
  }
}

Result<std::uint64_t> TableBtreeCursor::CountEntries() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.CountEntries();
}

Result<bool> TableBtreeCursor::First() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.First();
}

Result<bool> TableBtreeCursor::Last() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Last();
}

Result<bool> TableBtreeCursor::Next() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Next();
}

bool TableBtreeCursor::TryNextLeafLocal(ByteView& local_payload_out,
                                        std::int64_t* rowid_out) noexcept {
  return impl_ != nullptr && impl_->core.TryNextLeafLocal(local_payload_out, rowid_out);
}

bool TableBtreeCursor::TryBorrowLocalPayload(ByteView& local_payload_out,
                                             std::int64_t* rowid_out) const noexcept {
  return impl_ != nullptr && impl_->core.TryBorrowLocalPayload(local_payload_out, rowid_out);
}

bool TableBtreeCursor::TryBorrowLeafBatch(BtreeLeafBatch& out) const noexcept {
  return impl_ != nullptr && impl_->core.TryBorrowLeafBatch(out);
}

void TableBtreeCursor::CommitLeafIndex(std::size_t cell_index) noexcept {
  if (impl_ != nullptr) {
    impl_->core.CommitLeafIndex(cell_index);
  }
}

Result<bool> TableBtreeCursor::Previous() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Previous();
}

Result<bool> TableBtreeCursor::Seek(std::int64_t rowid, BtreeSeekMode mode) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.SeekTable(rowid, mode);
}

Result<BtreeSeekLocalResult> TableBtreeCursor::SeekWithLocal(std::int64_t rowid,
                                                             BtreeSeekMode mode) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.SeekTableWithLocal(rowid, mode);
}

bool TableBtreeCursor::TrySeekEqualLocalFast(std::int64_t rowid,
                                             BtreeSeekLocalResult& out) noexcept {
  return impl_ != nullptr && impl_->core.TrySeekTableEqualLocalFast(rowid, out);
}

bool TableBtreeCursor::TryCurrentLeafPosition(PageNumber& leaf_page_out,
                                              std::size_t& cell_index_out) const noexcept {
  return impl_ != nullptr && impl_->core.TryCurrentLeafPosition(leaf_page_out, cell_index_out);
}

Result<std::int64_t> TableBtreeCursor::rowid() const {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  const std::optional<std::int64_t> rowid = (*cell)->rowid();
  if (!rowid.has_value()) {
    return std::unexpected(Corruption("table B-tree cell is missing its rowid"));
  }
  return *rowid;
}

Result<FileOffset> TableBtreeCursor::payload_offset() const {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.CurrentPayloadOffset();
}

Result<BtreePayloadView> TableBtreeCursor::payload() const {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return BtreePayloadView{(*cell)->payload_size(), (*cell)->local_payload()};
}

Status TableBtreeCursor::ReadPayload(ByteOffset offset, MutableByteView destination) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return impl_->core.ReadCellPayload(**cell, offset, destination);
}

Result<ByteBuffer> TableBtreeCursor::CopyPayload() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.CopyPayload();
}

IndexBtreeCursor::IndexBtreeCursor(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

IndexBtreeCursor::IndexBtreeCursor(IndexBtreeCursor&&) noexcept = default;

IndexBtreeCursor& IndexBtreeCursor::operator=(IndexBtreeCursor&&) noexcept = default;

IndexBtreeCursor::~IndexBtreeCursor() = default;

Result<IndexBtreeCursor> IndexBtreeCursor::Open(BtreeDatabase& database, PageNumber root_page,
                                                IndexComparisonInfo comparison_info) try {
  const Pager& pager = database.pager();
  if (!pager.in_read_transaction()) {
    return std::unexpected(Misuse("opening an index cursor requires a read transaction"));
  }
  if (root_page.value() == 0) {
    return std::unexpected(Misuse("B-tree root page zero is invalid"));
  }
  if (comparison_info.columns().empty()) {
    return std::unexpected(Misuse("index cursor requires comparison metadata"));
  }
  if (pager.page_count() == 0) {
    return std::unexpected(Corruption("an empty database contains no index B-tree"));
  }
  const DatabaseHeader* header = pager.header();
  if (header == nullptr) {
    return std::unexpected(Corruption("nonempty database is missing its header"));
  }
  auto options = RecordOptionsFor(*header);
  if (!options.has_value()) {
    return std::unexpected(std::move(options.error()));
  }
  auto impl =
      CursorCore::OpenInto<Impl>(database, root_page, false, std::move(comparison_info), *options);
  if (!impl.has_value()) {
    return std::unexpected(std::move(impl.error()));
  }

  return IndexBtreeCursor{std::move(*impl)};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

bool IndexBtreeCursor::valid() const noexcept { return impl_ != nullptr && impl_->core.valid(); }

void IndexBtreeCursor::Close() noexcept {
  if (impl_ != nullptr) {
    impl_->core.Close();
  }
}

void IndexBtreeCursor::CloseForReuse() noexcept {
  if (impl_ != nullptr) {
    impl_->core.CloseForReuse();
  }
}

Status IndexBtreeCursor::Reopen(BtreeDatabase& database, PageNumber root_page) try {
  if (impl_ == nullptr || !impl_->core.has_index_info()) {
    return std::unexpected(
        Misuse("reusing an index cursor requires preserved comparison metadata"));
  }
  const Pager& pager = database.pager();
  if (!pager.in_read_transaction()) {
    return std::unexpected(Misuse("opening an index cursor requires a read transaction"));
  }
  if (root_page.value() == 0) {
    return std::unexpected(Misuse("B-tree root page zero is invalid"));
  }
  if (pager.page_count() == 0) {
    return std::unexpected(Corruption("an empty database contains no index B-tree"));
  }
  const DatabaseHeader* header = pager.header();
  if (header == nullptr) {
    return std::unexpected(Corruption("nonempty database is missing its header"));
  }
  RecordCodecOptions options{};
  if (header->schema_format() == 4U && header->text_encoding() == 1U) {
    options.schema_format = DatabaseSchemaFormat::kFour;
  } else {
    auto resolved = RecordOptionsFor(*header);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    options = *resolved;
  }
  return impl_->core.ReopenPreservingInfo(database, root_page, options);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

bool IndexBtreeCursor::TryReopenFast(BtreeDatabase& database, PageNumber root_page) noexcept {
  return impl_ != nullptr && impl_->core.has_index_info() &&
         impl_->core.TryReopenFastCommon(database, root_page, false);
}

Status IndexBtreeCursor::Reopen(BtreeDatabase& database, PageNumber root_page,
                                IndexComparisonInfo comparison_info) try {
  if (impl_ == nullptr) {
    auto opened = Open(database, root_page, std::move(comparison_info));
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    impl_ = std::move(opened->impl_);
    return {};
  }
  const Pager& pager = database.pager();
  if (!pager.in_read_transaction()) {
    return std::unexpected(Misuse("opening an index cursor requires a read transaction"));
  }
  if (root_page.value() == 0) {
    return std::unexpected(Misuse("B-tree root page zero is invalid"));
  }
  if (comparison_info.columns().empty()) {
    return std::unexpected(Misuse("index cursor requires comparison metadata"));
  }
  if (pager.page_count() == 0) {
    return std::unexpected(Corruption("an empty database contains no index B-tree"));
  }
  const DatabaseHeader* header = pager.header();
  if (header == nullptr) {
    return std::unexpected(Corruption("nonempty database is missing its header"));
  }
  auto options = RecordOptionsFor(*header);
  if (!options.has_value()) {
    return std::unexpected(std::move(options.error()));
  }
  return impl_->core.Reopen(database, root_page, false, std::move(comparison_info), *options);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

bool IndexBtreeCursor::HasMoved() const noexcept {
  return impl_ != nullptr && impl_->core.HasMoved();
}

bool IndexBtreeCursor::HasPosition() const noexcept {
  return impl_ != nullptr && impl_->core.HasPosition();
}

Result<bool> IndexBtreeCursor::RestorePosition() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.RestorePosition();
}

Status IndexBtreeCursor::ClearPosition() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  impl_->core.ClearPosition();
  return {};
}

void IndexBtreeCursor::ParkPosition() noexcept {
  if (impl_ != nullptr) {
    impl_->core.ParkPosition();
  }
}

Result<std::uint64_t> IndexBtreeCursor::CountEntries() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.CountEntries();
}

Result<bool> IndexBtreeCursor::First() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.First();
}

Result<bool> IndexBtreeCursor::Last() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Last();
}

Result<bool> IndexBtreeCursor::Next() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Next();
}

bool IndexBtreeCursor::TryNextLeafLocal(ByteView& local_payload_out) noexcept {
  return impl_ != nullptr && impl_->core.TryNextLeafLocal(local_payload_out, nullptr);
}

bool IndexBtreeCursor::TryBorrowLocalPayload(ByteView& local_payload_out) const noexcept {
  return impl_ != nullptr && impl_->core.TryBorrowLocalPayload(local_payload_out, nullptr);
}

bool IndexBtreeCursor::TryBorrowLeafBatch(BtreeLeafBatch& out) const noexcept {
  return impl_ != nullptr && impl_->core.TryBorrowLeafBatch(out);
}

void IndexBtreeCursor::CommitLeafIndex(std::size_t cell_index) noexcept {
  if (impl_ != nullptr) {
    impl_->core.CommitLeafIndex(cell_index);
  }
}

Result<bool> IndexBtreeCursor::Previous() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Previous();
}

Result<bool> IndexBtreeCursor::Seek(std::span<const SqlValue> key, BtreeSeekMode mode) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  if (key.empty()) {
    impl_->core.ClearPosition();
    return std::unexpected(Misuse("index seek key must not be empty"));
  }
  if (key.size() > impl_->core.IndexColumns().size()) {
    impl_->core.ClearPosition();
    return std::unexpected(Misuse("index seek key is longer than the comparison metadata"));
  }
  return impl_->core.SeekIndexValues(key, mode);
}

Result<BtreeSeekLocalResult> IndexBtreeCursor::SeekWithLocal(std::span<const SqlValue> key,
                                                             BtreeSeekMode mode) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  if (key.empty()) {
    impl_->core.ClearPosition();
    return std::unexpected(Misuse("index seek key must not be empty"));
  }
  if (key.size() > impl_->core.IndexColumns().size()) {
    impl_->core.ClearPosition();
    return std::unexpected(Misuse("index seek key is longer than the comparison metadata"));
  }
  return impl_->core.SeekIndexWithLocal(key, mode);
}

bool IndexBtreeCursor::TrySeekInt64GeLocalFast(std::int64_t key,
                                               BtreeSeekLocalResult& out) noexcept {
  return impl_ != nullptr && impl_->core.TrySeekIndexInt64GeLocalFast(key, out);
}

Result<std::weak_ordering> IndexBtreeCursor::CompareCurrent(std::span<const SqlValue> key) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  if (key.empty()) {
    return std::unexpected(Misuse("index comparison key must not be empty"));
  }
  if (key.size() > impl_->core.IndexColumns().size()) {
    return std::unexpected(Misuse("index comparison key is longer than the comparison metadata"));
  }
  return impl_->core.CompareCurrentValues(key);
}

Result<std::weak_ordering> IndexBtreeCursor::CompareCurrentRecordPrefix(
    const RecordView& key, std::size_t key_field_count) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  if (key_field_count == 0U || key_field_count > key.field_count() ||
      key_field_count > impl_->core.IndexColumns().size()) {
    return std::unexpected(Misuse("encoded index comparison prefix is invalid"));
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::kBtreeComparisons, 1);
  ByteBuffer scratch;
  return impl_->core.CompareCellRecordPrefix(**cell, key, key_field_count, scratch);
}

Result<RecordPrefixView> IndexBtreeCursor::ReadRecordPrefix(std::size_t requested_fields,
                                                            ByteBuffer& scratch,
                                                            ByteCount maximum_record_bytes) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  if (requested_fields == 0U) {
    return std::unexpected(Misuse("index record prefix requires at least one requested field"));
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return impl_->core.ReadCellRecordPrefix(**cell, requested_fields, scratch, maximum_record_bytes);
}

Result<BtreePayloadView> IndexBtreeCursor::payload() const {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return BtreePayloadView{(*cell)->payload_size(), (*cell)->local_payload()};
}

Status IndexBtreeCursor::ReadPayload(ByteOffset offset, MutableByteView destination) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return impl_->core.ReadCellPayload(**cell, offset, destination);
}

Result<ByteBuffer> IndexBtreeCursor::CopyPayload() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.CopyPayload();
}

}  // namespace modern_sqlite
