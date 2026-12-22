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

#include "cursor_core.hpp"
#include "cursor_search.hpp"
#include "cursor_state.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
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
  return btree_internal::MakeCursorError(ErrorCode::Misuse, message);
}

using btree_internal::CursorCore;
using btree_internal::MovedFromCursor;

}  // namespace

namespace btree_internal {

Result<bool> CursorCore::SeekTable(std::int64_t target, BtreeSeekMode mode) {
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

bool CursorCore::TryLoadChildIntoPageViewFast(std::size_t next_depth, PageNumber child_page,
                                              BtreePageGeometry geom, bool expect_table) noexcept {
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
  MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::PageHeaderParse);
  for (std::size_t fi = next_depth; fi < frame_count_; ++fi) {
    frames_[fi].reset();
  }
  frames_[next_depth].emplace(std::move(*child_pin));
  frame_count_ = next_depth + 1U;
  page_view_.emplace(view);
  return true;
}

bool CursorCore::TrySeekTableEqualLocalFast(std::int64_t target,
                                            BtreeSeekLocalResult& out) noexcept {
  if (!table_ || empty_database_ || resume_seek_from_depth_ || resume_descend_child_ ||
      resume_seek_from_leaf_advance_ ||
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

bool CursorCore::TryPeekTableEqualLocalFast(std::int64_t target,
                                            BtreeSeekLocalResult& out) const noexcept {
  if (!table_ || empty_database_ || resume_seek_from_depth_ || resume_descend_child_ ||
      resume_seek_from_leaf_advance_ ||
      (state_ != BtreeCursorPhase::Invalid && state_ != BtreeCursorPhase::Valid) ||
      frame_count_ < 1U || !frames_[0].has_value() || !pager_->in_read_transaction() ||
      pager_->data_version() != data_version_ || !geometry_.has_value() ||
      !root_page_view_.has_value() || root_page_view_->cell_count() == 0U) {
    return false;
  }
  const BtreePageGeometry geom = *geometry_;
  BtreePageView cur_page = *root_page_view_;
  const std::optional<Frame>& root_frame = frames_[0];
  if (!root_frame.has_value()) {
    return false;
  }
  PageNumber cur_page_num = root_frame->pin.frame().page_number();
  std::size_t depth = 0U;
  while (true) {
    BtreePageSearchResult search{};
    if (!cur_page.TrySearchRowid(target, search)) {
      return false;
    }
    if (!cur_page.is_leaf()) {
      const std::size_t next_depth = depth + 1U;
      PageNumber child_page{};
      if (next_depth >= kMaximumBtreeDepth ||
          !cur_page.TryReadInteriorChild(search.insertion_index, child_page)) {
        return false;
      }
      const PageFrame* const peek = pager_->TryPeekCachedFrame(child_page);
      if (peek == nullptr) {
        return false;
      }
      const ByteView bytes = peek->bytes();
      const std::uint64_t key = BtreePageView::HeaderHintKey(child_page, geom);
      const PageFrame::HeaderHint& hint = peek->header_hint();
      if (bytes.size() != geom.page_size().value() || child_page.value() == 0U ||
          peek->page_number() != child_page || hint.key != key) {
        return false;
      }
      const BtreePageView next_view =
          BtreePageView::FromCachedHeader(bytes, child_page, geom, hint.word0, hint.word1);
      if (next_view.cell_count() == 0U || !next_view.is_table()) {
        return false;
      }
      MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
          instrumentation::BtreeReadWorkMetric::PageHeaderParse);
      cur_page = next_view;
      cur_page_num = child_page;
      depth = next_depth;
      continue;
    }
    if (search.comparison != 0) {
      out = BtreeSeekLocalResult{.found = false};
      return true;
    }
    BtreeSeekLocalResult res{
        .found = true,
        .leaf_page = cur_page_num,
        .cell_index = search.cell_index,
    };
    if (!cur_page.TryDecodeLeafLocalCell(search.cell_index, res.local_payload, &res.rowid) ||
        res.local_payload.empty()) {
      return false;
    }
    res.has_local = true;
    out = res;
    return true;
  }
}

namespace {

[[nodiscard]] constexpr bool HasDefaultNullPlacement(const IndexColumnOrder& col) noexcept {
  return col.direction() == IndexSortDirection::Descending
             ? col.null_placement() == IndexNullPlacement::Last
             : col.null_placement() == IndexNullPlacement::First;
}

[[nodiscard]] inline bool TrySearchIndexInt64WithPivots(const PageFrame& frame,
                                                        const BtreePageView& page,
                                                        BtreePageGeometry geom,
                                                        const IndexInt64ProbeOptions& probe,
                                                        BtreePageSearchResult& out) noexcept {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  const auto n = static_cast<std::uint32_t>(page.cell_count());
  if (n >= 16U && probe.prefix_bias != 0) [[likely]] {
    const std::uint64_t pkey = BtreePageView::HeaderHintKey(page.page_number(), geom) ^
                               (probe.descending ? 0x2000000000000001ULL : 0x2000000000000000ULL);
    PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
    if (hint.state != 2U || hint.key != pkey || hint.cell_count != n) {
      if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
        if (page.TryBuildIndexInt64Pivots(probe.allow_const_ints, probe.descending, hint.pivots)) {
          hint.key = pkey;
          hint.cell_count = static_cast<std::uint16_t>(n);
          hint.state = 2U;
        } else {
          hint.key = pkey;
          hint.cell_count = static_cast<std::uint16_t>(n);
          hint.state = 3U;
        }
      }
    }
    if (hint.state == 2U) [[likely]] {
      static_assert(std::tuple_size_v<decltype(hint.pivots)> == 15U);
      const std::int64_t* const piv = hint.pivots.data();
      const bool desc = probe.descending;
      const bool upper = probe.prefix_bias < 0;
      const std::int64_t target = probe.target;
      std::uint32_t k = 1U;
      if (upper) {
        for (int step = 0; step < 4; ++step) {
          const std::int64_t p = piv[k - 1U];
          k = (k << 1U) + static_cast<std::uint32_t>(desc ? (p >= target) : (p <= target));
        }
      } else {
        for (int step = 0; step < 4; ++step) {
          const std::int64_t p = piv[k - 1U];
          k = (k << 1U) + static_cast<std::uint32_t>(desc ? (p > target) : (p < target));
        }
      }
      const std::uint32_t j = k - 16U;
      const std::uint32_t lo = j == 0U ? 0U : (((j * n) >> 4U) + 1U);
      const std::uint32_t hi = j == 15U ? n : (((j + 1U) * n) >> 4U);
      return page.TrySearchIndexInt64Range(probe, lo, hi, out);
    }
  }
#else
  (void)frame;
  (void)geom;
#endif
  return page.TrySearchIndexInt64(probe, out);
}

}  // namespace

template <bool ExactEqual, typename PageSearchFn>
bool CursorCore::TrySeekIndexWithPageSearch(PageSearchFn&& search_page,
                                            BtreeSeekLocalResult& out) noexcept {
  if (!geometry_.has_value() || !root_page_view_.has_value()) {
    return false;
  }
  const BtreePageGeometry geom = *geometry_;
  const BtreePageView* cur_page = &*root_page_view_;
  InvalidateOverflowPages();
  cell_view_.reset();
  std::size_t depth = 0U;
  while (true) {
    BtreePageSearchResult found_pos{};
    if (!search_page(FrameAt(depth).pin.frame(), *cur_page, geom, found_pos)) {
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
      if constexpr (ExactEqual) {
        if (found_pos.comparison != 0) {
          state_ = BtreeCursorPhase::Invalid;
          out = BtreeSeekLocalResult{.found = false};
          return true;
        }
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
      } else {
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

template <typename PageSearchFn>
bool CursorCore::TryPeekIndexEqualWithPageSearch(PageSearchFn&& search_page,
                                                 BtreeSeekLocalResult& out) const noexcept {
  const std::optional<Frame>& root_frame = frames_[0];
  if (!geometry_.has_value() || !root_page_view_.has_value() || frame_count_ < 1U ||
      !root_frame.has_value()) {
    return false;
  }
  const BtreePageGeometry geom = *geometry_;
  BtreePageView cur_page = *root_page_view_;
  const PageFrame* cur_frame = &root_frame->pin.frame();
  const PageCache* const fast_cache = pager_->TryFastReadCacheForPeek();
  std::size_t depth = 0U;
  while (true) {
    BtreePageSearchResult found_pos{};
    if (!search_page(*cur_frame, cur_page, geom, found_pos)) {
      return false;
    }
    if (found_pos.comparison == 0) {
      BtreeSeekLocalResult res{.found = true};
      const bool decoded =
          cur_page.is_leaf()
              ? cur_page.TryDecodeLeafLocalCell(found_pos.cell_index, res.local_payload)
              : cur_page.TryDecodeIndexLocalCell(found_pos.cell_index, res.local_payload);
      if (!decoded || res.local_payload.empty()) {
        return false;
      }
      if (cur_page.is_leaf()) {
        MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
      }
      res.has_local = true;
      out = res;
      return true;
    }
    if (cur_page.is_leaf()) {
      out = BtreeSeekLocalResult{.found = false};
      return true;
    }
    const std::size_t next_depth = depth + 1U;
    PageNumber child_page{};
    if (next_depth >= kMaximumBtreeDepth ||
        !cur_page.TryReadInteriorChild(found_pos.insertion_index, child_page)) {
      return false;
    }
    const PageFrame* const peek = fast_cache != nullptr
                                      ? fast_cache->TryPeekCachedFrameFast(child_page)
                                      : pager_->TryPeekCachedFrame(child_page);
    if (peek == nullptr) {
      return false;
    }
    const ByteView bytes = peek->bytes();
    const std::uint64_t key = BtreePageView::HeaderHintKey(child_page, geom);
    const PageFrame::HeaderHint& hint = peek->header_hint();
    if (bytes.size() != geom.page_size().value() || child_page.value() == 0U ||
        peek->page_number() != child_page || hint.key != key) {
      return false;
    }
    const BtreePageView next_view =
        BtreePageView::FromCachedHeader(bytes, child_page, geom, hint.word0, hint.word1);
    if (next_view.cell_count() == 0U || next_view.is_table()) {
      return false;
    }
    MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
        instrumentation::BtreeReadWorkMetric::PageHeaderParse);
    cur_page = next_view;
    cur_frame = peek;
    depth = next_depth;
  }
}

template <bool ExactEqual, typename RunSearchFn>
bool CursorCore::DispatchIndexInt64LocalFast(std::int64_t target,
                                             RunSearchFn&& run_search) const noexcept {
  if (table_ || empty_database_ || resume_seek_from_depth_ || resume_descend_child_ ||
      resume_seek_from_leaf_advance_ ||
      (state_ != BtreeCursorPhase::Invalid && state_ != BtreeCursorPhase::Valid) ||
      frame_count_ < 1U || !frames_[0].has_value() || !pager_->in_read_transaction() ||
      pager_->data_version() != data_version_ || !geometry_.has_value() ||
      !root_page_view_.has_value() || root_page_view_->cell_count() == 0U ||
      !index_info_.has_value()) {
    return false;
  }
  const std::span<const IndexColumnOrder> columns = index_info_->columns();
  if (columns.empty() ||
      (columns[0].direction() != IndexSortDirection::Ascending &&
       columns[0].direction() != IndexSortDirection::Descending) ||
      !HasDefaultNullPlacement(columns[0])) {
    return false;
  }
  const IndexInt64ProbeOptions probe{
      .target = target,
      .prefix_bias = ExactEqual ? 0 : 1,
      .descending = columns[0].direction() == IndexSortDirection::Descending,
      .allow_const_ints = record_options_.schema_format >= DatabaseSchemaFormat::Four,
  };
  return run_search([&](const PageFrame& frame, const BtreePageView& page, BtreePageGeometry geom,
                        BtreePageSearchResult& found) noexcept {
    return TrySearchIndexInt64WithPivots(frame, page, geom, probe, found);
  });
}

bool CursorCore::TrySeekIndexInt64EqualLocalFast(std::int64_t target,
                                                 BtreeSeekLocalResult& out) noexcept {
  return DispatchIndexInt64LocalFast<true>(target, [&](auto&& search) noexcept {
    return TrySeekIndexWithPageSearch<true>(search, out);
  });
}

bool CursorCore::TryPeekIndexInt64EqualLocalFast(std::int64_t target,
                                                 BtreeSeekLocalResult& out) const noexcept {
  return DispatchIndexInt64LocalFast<true>(
      target, [&](auto&& search) noexcept { return TryPeekIndexEqualWithPageSearch(search, out); });
}

bool CursorCore::TrySeekIndexInt64GeLocalFast(std::int64_t target,
                                              BtreeSeekLocalResult& out) noexcept {
  return DispatchIndexInt64LocalFast<false>(target, [&](auto&& search) noexcept {
    return TrySeekIndexWithPageSearch<false>(search, out);
  });
}

template <bool ExactEqual, typename RunSearchFn>
bool CursorCore::DispatchIndexLocalFast(std::span<const SqlValue> key,
                                        RunSearchFn&& run_search) const noexcept {
  if (key.empty() || table_ || empty_database_ || resume_seek_from_depth_ ||
      resume_descend_child_ || resume_seek_from_leaf_advance_ ||
      (state_ != BtreeCursorPhase::Invalid && state_ != BtreeCursorPhase::Valid) ||
      frame_count_ < 1U || !frames_[0].has_value() || !pager_->in_read_transaction() ||
      pager_->data_version() != data_version_ || !geometry_.has_value() ||
      !root_page_view_.has_value() || root_page_view_->cell_count() == 0U ||
      !index_info_.has_value()) {
    return false;
  }
  const std::span<const IndexColumnOrder> columns = index_info_->columns();
  if (key.size() > columns.size()) {
    return false;
  }
  const auto valid_fast_col = [](const IndexColumnOrder& col) noexcept {
    return (col.direction() == IndexSortDirection::Ascending ||
            col.direction() == IndexSortDirection::Descending) &&
           HasDefaultNullPlacement(col);
  };
  if (!valid_fast_col(columns[0])) {
    return false;
  }
  constexpr int kPrefixBias = ExactEqual ? 0 : 1;
  const bool allow_const_ints = record_options_.schema_format >= DatabaseSchemaFormat::Four;
  if (key.size() == 1U && key[0].type() == SqlValueType::Integer) {
    const IndexInt64ProbeOptions probe{
        .target = key[0].integer_value().value_or(0),
        .prefix_bias = kPrefixBias,
        .descending = columns[0].direction() == IndexSortDirection::Descending,
        .allow_const_ints = allow_const_ints,
    };
    return run_search([&](const PageFrame& frame, const BtreePageView& page, BtreePageGeometry geom,
                          BtreePageSearchResult& found) noexcept {
      return TrySearchIndexInt64WithPivots(frame, page, geom, probe, found);
    });
  }
  if ((key.size() == 2U || (key.size() == 3U && key[2].type() == SqlValueType::Integer &&
                            valid_fast_col(columns[2]))) &&
      key[0].type() == SqlValueType::Integer && key[1].type() == SqlValueType::Integer &&
      valid_fast_col(columns[1])) {
    const IndexTwoInt64ProbeOptions probe{
        .target0 = key[0].integer_value().value_or(0),
        .target1 = key[1].integer_value().value_or(0),
        .prefix_bias = kPrefixBias,
        .descending0 = columns[0].direction() == IndexSortDirection::Descending,
        .descending1 = columns[1].direction() == IndexSortDirection::Descending,
        .allow_const_ints = allow_const_ints,
        .has_third_int64 = key.size() == 3U,
        .target2 = key.size() == 3U ? key[2].integer_value().value_or(0) : 0,
        .descending2 = key.size() == 3U && columns[2].direction() == IndexSortDirection::Descending,
    };
    return run_search([&](const PageFrame&, const BtreePageView& page, BtreePageGeometry,
                          BtreePageSearchResult& found) noexcept {
      return page.TrySearchIndexTwoInt64(probe, found);
    });
  }
  if (key[0].type() == SqlValueType::Text && &columns[0].collation() == &BinaryCollation() &&
      (key.size() == 1U ||
       (key.size() == 2U && key[1].type() == SqlValueType::Integer && valid_fast_col(columns[1])) ||
       (key.size() == 3U && key[1].type() == SqlValueType::Integer &&
        key[2].type() == SqlValueType::Integer && valid_fast_col(columns[1]) &&
        valid_fast_col(columns[2])))) {
    const IndexTextProbeOptions probe{
        .target = key[0].text_value().value_or(Utf8View{}).bytes(),
        .prefix_bias = kPrefixBias,
        .descending = columns[0].direction() == IndexSortDirection::Descending,
        .allow_const_ints = allow_const_ints,
        .has_second_int64 = key.size() >= 2U,
        .target1 = key.size() >= 2U ? key[1].integer_value().value_or(0) : 0,
        .descending1 = key.size() >= 2U && columns[1].direction() == IndexSortDirection::Descending,
        .has_third_int64 = key.size() == 3U,
        .target2 = key.size() == 3U ? key[2].integer_value().value_or(0) : 0,
        .descending2 = key.size() == 3U && columns[2].direction() == IndexSortDirection::Descending,
    };
    return run_search([&](const PageFrame&, const BtreePageView& page, BtreePageGeometry,
                          BtreePageSearchResult& found) noexcept {
      return page.TrySearchIndexTextBinary(probe, found);
    });
  }
  return false;
}

bool CursorCore::TrySeekIndexEqualLocalFast(std::span<const SqlValue> key,
                                            BtreeSeekLocalResult& out) noexcept {
  return DispatchIndexLocalFast<true>(
      key, [&](auto&& search) noexcept { return TrySeekIndexWithPageSearch<true>(search, out); });
}

bool CursorCore::TryPeekIndexEqualLocalFast(std::span<const SqlValue> key,
                                            BtreeSeekLocalResult& out) const noexcept {
  return DispatchIndexLocalFast<true>(
      key, [&](auto&& search) noexcept { return TryPeekIndexEqualWithPageSearch(search, out); });
}

bool CursorCore::TrySeekIndexGeLocalFast(std::span<const SqlValue> key,
                                         BtreeSeekLocalResult& out) noexcept {
  return DispatchIndexLocalFast<false>(
      key, [&](auto&& search) noexcept { return TrySeekIndexWithPageSearch<false>(search, out); });
}

bool CursorCore::TrySeekIndexInt64LeLocalFast(std::int64_t target,
                                              BtreeSeekLocalResult& out) noexcept {
  if (table_ || empty_database_ || resume_seek_from_depth_ || resume_descend_child_ ||
      resume_seek_from_leaf_advance_ ||
      (state_ != BtreeCursorPhase::Invalid && state_ != BtreeCursorPhase::Valid) ||
      frame_count_ < 1U || !frames_[0].has_value() || !pager_->in_read_transaction() ||
      pager_->data_version() != data_version_ || !geometry_.has_value() ||
      !root_page_view_.has_value() || root_page_view_->cell_count() == 0U ||
      !index_info_.has_value()) {
    return false;
  }
  const std::span<const IndexColumnOrder> columns = index_info_->columns();
  if (columns.empty() ||
      (columns[0].direction() != IndexSortDirection::Ascending &&
       columns[0].direction() != IndexSortDirection::Descending) ||
      !HasDefaultNullPlacement(columns[0])) {
    return false;
  }
  const IndexInt64ProbeOptions probe{
      .target = target,
      .prefix_bias = -1,
      .descending = columns[0].direction() == IndexSortDirection::Descending,
      .allow_const_ints = record_options_.schema_format >= DatabaseSchemaFormat::Four,
  };
  const BtreePageGeometry geom = *geometry_;
  const BtreePageView* cur_page = &*root_page_view_;
  InvalidateOverflowPages();
  cell_view_.reset();
  std::size_t depth = 0U;
  while (true) {
    BtreePageSearchResult found_pos{};
    if (!TrySearchIndexInt64WithPivots(FrameAt(depth).pin.frame(), *cur_page, geom, probe,
                                       found_pos)) {
      if (depth > 0U) {
        for (std::size_t fi = depth + 1U; fi < frame_count_; ++fi) {
          frames_[fi].reset();
        }
        frame_count_ = depth + 1U;
        state_ = BtreeCursorPhase::Invalid;
      }
      return false;
    }
    if (cur_page->is_leaf()) {
      for (std::size_t fi = depth + 1U; fi < frame_count_; ++fi) {
        frames_[fi].reset();
      }
      frame_count_ = depth + 1U;
      if (depth == 0U) {
        page_view_ = root_page_view_;
      }
      if (found_pos.insertion_index == 0U) {
        state_ = BtreeCursorPhase::Invalid;
        return false;
      }
      const std::size_t hit = found_pos.insertion_index - 1U;
      FrameAt(depth).index = hit;
      state_ = BtreeCursorPhase::Valid;
      out = BtreeSeekLocalResult{.found = true};
      if (cur_page->TryDecodeLeafLocalCell(hit, out.local_payload)) {
        MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
        out.has_local = true;
      }
      return true;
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
      state_ = BtreeCursorPhase::Invalid;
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

Result<BtreeSeekLocalResult> CursorCore::FinishTableSeekFromCurrentDepth(std::int64_t target,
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

Result<BtreeSeekLocalResult> CursorCore::SeekTableWithLocal(std::int64_t target,
                                                            BtreeSeekMode mode) {
  if (mode == BtreeSeekMode::Equal && !resume_descend_child_ && !resume_seek_from_depth_) {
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
      out.has_local = page_view_->TryDecodeLeafLocalCell(opt->index, out.local_payload, &out.rowid);
    }
  }
  return out;
}

Result<BtreeSeekLocalResult> CursorCore::SeekIndexWithLocal(std::span<const SqlValue> key,
                                                            BtreeSeekMode mode) {
  if (mode == BtreeSeekMode::GreaterOrEqual && !resume_descend_child_ && !resume_seek_from_depth_ &&
      !resume_seek_from_leaf_advance_) {
    BtreeSeekLocalResult fast_out{};
    if (TrySeekIndexGeLocalFast(key, fast_out)) {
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
  if (*found && state_ == BtreeCursorPhase::Valid && page_view_.has_value() && frame_count_ > 0U) {
    if (const auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
      out.has_local = page_view_->TryDecodeIndexLocalCell(opt->index, out.local_payload);
    }
  }
  return out;
}

Result<bool> CursorCore::SeekIndexValues(std::span<const SqlValue> key, BtreeSeekMode mode,
                                         bool from_current_depth) {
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
      resume_seek_from_depth_ = false;
      resume_descend_child_ = false;
      resume_seek_from_leaf_advance_ = false;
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
  if (columns.empty()) {
    return FailMovement(Misuse("index cursor has no comparison metadata"));
  }
  const auto valid_fast_col = [](const IndexColumnOrder& col) noexcept {
    return (col.direction() == IndexSortDirection::Ascending ||
            col.direction() == IndexSortDirection::Descending) &&
           HasDefaultNullPlacement(col);
  };
  const bool fast_int_key =
      key.size() == 1U && key[0].type() == SqlValueType::Integer && valid_fast_col(columns[0]);
  const bool fast_two_int_key = (key.size() == 2U || (key.size() == 3U && columns.size() >= 3U &&
                                                      key[2].type() == SqlValueType::Integer &&
                                                      valid_fast_col(columns[2]))) &&
                                columns.size() >= 2U && key[0].type() == SqlValueType::Integer &&
                                key[1].type() == SqlValueType::Integer &&
                                valid_fast_col(columns[0]) && valid_fast_col(columns[1]);
  const bool fast_text_key =
      !key.empty() && key[0].type() == SqlValueType::Text &&
      &columns[0].collation() == &BinaryCollation() && valid_fast_col(columns[0]) &&
      (key.size() == 1U ||
       (key.size() == 2U && columns.size() >= 2U && key[1].type() == SqlValueType::Integer &&
        valid_fast_col(columns[1])) ||
       (key.size() == 3U && columns.size() >= 3U && key[1].type() == SqlValueType::Integer &&
        key[2].type() == SqlValueType::Integer && valid_fast_col(columns[1]) &&
        valid_fast_col(columns[2])));
  const std::int64_t target_int =
      (fast_int_key || fast_two_int_key) ? key[0].integer_value().value_or(0) : 0;
  const std::int64_t target_int1 = (fast_two_int_key || (fast_text_key && key.size() >= 2U))
                                       ? key[1].integer_value().value_or(0)
                                       : 0;
  const std::int64_t target_int2 = ((fast_two_int_key || fast_text_key) && key.size() == 3U)
                                       ? key[2].integer_value().value_or(0)
                                       : 0;
  const std::string_view target_text =
      fast_text_key ? key[0].text_value().value_or(Utf8View{}).bytes() : std::string_view{};
  const bool descending = columns[0].direction() == IndexSortDirection::Descending;
  const bool descending1 =
      columns.size() >= 2U && columns[1].direction() == IndexSortDirection::Descending;
  const bool descending2 =
      columns.size() >= 3U && columns[2].direction() == IndexSortDirection::Descending;
  const int prefix_bias = prefix_result == EqualPrefixResult::Less
                              ? -1
                              : (prefix_result == EqualPrefixResult::Greater ? 1 : 0);
  const bool allow_const_ints = record_options_.schema_format >= DatabaseSchemaFormat::Four;
  ByteBuffer scratch;
  while (true) {
    auto current_page = CurrentPage();
    if (!current_page.has_value()) {
      return FailMovement(std::move(current_page.error()));
    }
    const BtreePageView& page = **current_page;
    BtreePageSearchResult found_pos{};
    const bool fast_hit = (fast_int_key && page.TrySearchIndexInt64(
                                               IndexInt64ProbeOptions{
                                                   .target = target_int,
                                                   .prefix_bias = prefix_bias,
                                                   .descending = descending,
                                                   .allow_const_ints = allow_const_ints,
                                               },
                                               found_pos)) ||
                          (fast_two_int_key && page.TrySearchIndexTwoInt64(
                                                   IndexTwoInt64ProbeOptions{
                                                       .target0 = target_int,
                                                       .target1 = target_int1,
                                                       .prefix_bias = prefix_bias,
                                                       .descending0 = descending,
                                                       .descending1 = descending1,
                                                       .allow_const_ints = allow_const_ints,
                                                       .has_third_int64 = key.size() == 3U,
                                                       .target2 = target_int2,
                                                       .descending2 = descending2,
                                                   },
                                                   found_pos)) ||
                          (fast_text_key && page.TrySearchIndexTextBinary(
                                                IndexTextProbeOptions{
                                                    .target = target_text,
                                                    .prefix_bias = prefix_bias,
                                                    .descending = descending,
                                                    .allow_const_ints = allow_const_ints,
                                                    .has_second_int64 = key.size() >= 2U,
                                                    .target1 = target_int1,
                                                    .descending1 = descending1,
                                                    .has_third_int64 = key.size() == 3U,
                                                    .target2 = target_int2,
                                                    .descending2 = descending2,
                                                },
                                                found_pos));
    if (!fast_hit) {
      auto search = btree_internal::SearchIndexCells(
          page.cell_count(),
          [this, &page, key, columns, prefix_result,
           &scratch](std::size_t index) -> Result<std::weak_ordering> {
            ByteView local_payload{};
            if (page.TryDecodeIndexLocalCell(index, local_payload)) {
              auto compared = CompareEncodedIndexRecord(local_payload, key, columns, prefix_result,
                                                        record_options_);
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
      if (page.is_leaf() && found_pos.comparison < 0 && mode == BtreeSeekMode::GreaterOrEqual &&
          found_pos.insertion_index < page.cell_count()) {
        SetCurrentIndex(found_pos.insertion_index);
        state_ = BtreeCursorPhase::Valid;
        return true;
      }
      if (page.is_leaf() && found_pos.comparison > 0 && mode == BtreeSeekMode::LessOrEqual &&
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

Result<std::weak_ordering> CursorCore::CompareCurrentValues(std::span<const SqlValue> key) {
  if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() &&
      pager_->in_read_transaction() && pager_->data_version() == data_version_ &&
      frame_count_ > 0U) {
    const BtreePageView& page = *page_view_;
    const std::size_t current_index = CurrentFrame().index;
    const auto columns = IndexColumns();
    if (columns.empty()) {
      return std::unexpected(Misuse("index cursor has no comparison metadata"));
    }
    if (key.size() == 1U && key[0].type() == SqlValueType::Integer &&
        (columns[0].direction() == IndexSortDirection::Ascending ||
         columns[0].direction() == IndexSortDirection::Descending)) {
      int cmp = 0;
      if (page.TryCompareIndexCellInt64(
              current_index,
              IndexInt64ProbeOptions{
                  .target = key[0].integer_value().value_or(0),
                  .prefix_bias = 0,
                  .descending = columns[0].direction() == IndexSortDirection::Descending,
                  .allow_const_ints = record_options_.schema_format >= DatabaseSchemaFormat::Four,
              },
              cmp)) {
        MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
        return cmp < 0 ? std::weak_ordering::less
                       : (cmp > 0 ? std::weak_ordering::greater : std::weak_ordering::equivalent);
      }
    }
    ByteView local_payload{};
    if (page.TryDecodeIndexLocalCell(current_index, local_payload)) {
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
      auto compared = CompareEncodedIndexRecord(local_payload, key, columns,
                                                EqualPrefixResult::Equivalent, record_options_);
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
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
  ByteBuffer scratch;
  return CompareCell(**cell, key, IndexColumns(), EqualPrefixResult::Equivalent, scratch);
}

Result<RecordPrefixView> CursorCore::ReadCellRecordPrefix(const BtreeCellView& cell,
                                                          std::size_t requested_fields,
                                                          ByteBuffer& scratch,
                                                          ByteCount maximum_record_bytes) {
  auto possible = EnsureCompletePayloadPossible(cell);
  if (!possible.has_value()) {
    return std::unexpected(std::move(possible.error()));
  }
  if (cell.payload_size() > maximum_record_bytes) {
    return std::unexpected(
        MakeError(ErrorCode::TooLarge, "B-tree record exceeds the requested size limit"));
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
  auto header_size = RecordPrefixView::RequiredHeaderSize(cell.local_payload(), cell.payload_size(),
                                                          record_options());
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

Result<std::weak_ordering> CursorCore::CompareCellRecordPrefix(const BtreeCellView& cell,
                                                               const RecordView& key,
                                                               std::size_t key_field_count,
                                                               ByteBuffer& scratch) {
  const auto compare = [this, &key,
                        key_field_count](const auto& record) -> Result<std::weak_ordering> {
    return CompareRecordPrefixes(record, key, IndexColumns().first(key_field_count));
  };
  return CompareCellPrefix(cell, key_field_count, compare, scratch);
}

Status CursorCore::ReadComparisonPrefix(const BtreeCellView& cell, ByteCount size,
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

Result<bool> CursorCore::ApplySeekMode(int comparison, BtreeSeekMode mode) {
  if (state_ != BtreeCursorPhase::Valid) {
    return false;
  }
  Result<bool> positioned{true};
  switch (mode) {
    case BtreeSeekMode::Equal:
      positioned = comparison == 0;
      break;
    case BtreeSeekMode::GreaterOrEqual:
      if (comparison < 0) {
        positioned = NextImpl();
      }
      break;
    case BtreeSeekMode::Greater:
      if (comparison <= 0) {
        positioned = NextImpl();
      }
      break;
    case BtreeSeekMode::LessOrEqual:
      if (comparison > 0) {
        positioned = PreviousImpl();
      }
      break;
    case BtreeSeekMode::Less:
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

Result<int> CursorCore::MoveToTableKey(std::int64_t target) {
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
    resume_seek_from_depth_ = false;
    resume_descend_child_ = false;
    resume_seek_from_leaf_advance_ = false;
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

}  // namespace btree_internal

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

bool TableBtreeCursor::TryPeekEqualLocalFast(std::int64_t rowid,
                                             BtreeSeekLocalResult& out) const noexcept {
  return impl_ != nullptr && impl_->core.TryPeekTableEqualLocalFast(rowid, out);
}

Result<bool> IndexBtreeCursor::Seek(std::span<const SqlValue> key, BtreeSeekMode mode) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  if (!impl_->core.has_index_info()) {
    impl_->core.ClearPosition();
    return std::unexpected(Misuse("index cursor is closed"));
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
  if (!impl_->core.has_index_info()) {
    impl_->core.ClearPosition();
    return std::unexpected(Misuse("index cursor is closed"));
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

bool IndexBtreeCursor::TrySeekInt64EqualLocalFast(std::int64_t key,
                                                  BtreeSeekLocalResult& out) noexcept {
  return impl_ != nullptr && impl_->core.TrySeekIndexInt64EqualLocalFast(key, out);
}

bool IndexBtreeCursor::TryPeekInt64EqualLocalFast(std::int64_t key,
                                                  BtreeSeekLocalResult& out) const noexcept {
  return impl_ != nullptr && impl_->core.TryPeekIndexInt64EqualLocalFast(key, out);
}

bool IndexBtreeCursor::TrySeekInt64GeLocalFast(std::int64_t key,
                                               BtreeSeekLocalResult& out) noexcept {
  return impl_ != nullptr && impl_->core.TrySeekIndexInt64GeLocalFast(key, out);
}

bool IndexBtreeCursor::TrySeekInt64LeLocalFast(std::int64_t key,
                                               BtreeSeekLocalResult& out) noexcept {
  return impl_ != nullptr && impl_->core.TrySeekIndexInt64LeLocalFast(key, out);
}

bool IndexBtreeCursor::TrySeekEqualLocalFast(std::span<const SqlValue> key,
                                             BtreeSeekLocalResult& out) noexcept {
  return impl_ != nullptr && impl_->core.TrySeekIndexEqualLocalFast(key, out);
}

bool IndexBtreeCursor::TryPeekEqualLocalFast(std::span<const SqlValue> key,
                                             BtreeSeekLocalResult& out) const noexcept {
  return impl_ != nullptr && impl_->core.TryPeekIndexEqualLocalFast(key, out);
}

bool IndexBtreeCursor::TrySeekGeLocalFast(std::span<const SqlValue> key,
                                          BtreeSeekLocalResult& out) noexcept {
  return impl_ != nullptr && impl_->core.TrySeekIndexGeLocalFast(key, out);
}

Result<std::weak_ordering> IndexBtreeCursor::CompareCurrent(std::span<const SqlValue> key) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  if (!impl_->core.has_index_info()) {
    return std::unexpected(Misuse("index cursor is closed"));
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
  if (!impl_->core.has_index_info()) {
    return std::unexpected(Misuse("index cursor is closed"));
  }
  if (key_field_count == 0U || key_field_count > key.field_count() ||
      key_field_count > impl_->core.IndexColumns().size()) {
    return std::unexpected(Misuse("encoded index comparison prefix is invalid"));
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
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

}  // namespace modern_sqlite
