#ifndef MODERN_SQLITE_STORAGE_BTREE_CURSOR_SEARCH_HPP_
#define MODERN_SQLITE_STORAGE_BTREE_CURSOR_SEARCH_HPP_

#include <compare>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/cache/page_cache.hpp"
#include "modern_sqlite/storage/database_format.hpp"

namespace modern_sqlite::btree_internal {

[[nodiscard]] inline Error MakeCursorError(ErrorCode code, std::string_view message) noexcept {
  try {
    return Error::Create(code, std::string{message});
  } catch (const std::bad_alloc&) {
    return Error::OutOfMemory();
  } catch (const std::length_error&) {
    return Error::OutOfMemory();
  }
}

[[nodiscard]] inline bool IsValidSeekMode(BtreeSeekMode mode) noexcept {
  switch (mode) {
    case BtreeSeekMode::kEqual:
    case BtreeSeekMode::kGreaterOrEqual:
    case BtreeSeekMode::kGreater:
    case BtreeSeekMode::kLessOrEqual:
    case BtreeSeekMode::kLess:
      return true;
  }
  return false;
}

[[nodiscard]] inline Result<RecordCodecOptions> RecordOptionsFor(const DatabaseHeader& header) {
  auto schema_format = NormalizeSchemaFormat(header.schema_format());
  if (!schema_format.has_value()) {
    return std::unexpected(std::move(schema_format.error()));
  }
  auto text_encoding = NormalizeTextEncoding(header.text_encoding());
  if (!text_encoding.has_value()) {
    return std::unexpected(std::move(text_encoding.error()));
  }
  if (*text_encoding != DatabaseTextEncoding::kUtf8) {
    return std::unexpected(
        MakeCursorError(ErrorCode::kProtocol, "UTF-16 index comparison is not implemented"));
  }
  return RecordCodecOptions{.schema_format = *schema_format};
}

[[nodiscard]] inline EqualPrefixResult PrefixResultFor(BtreeSeekMode mode) noexcept {
  switch (mode) {
    case BtreeSeekMode::kEqual:
      return EqualPrefixResult::kEquivalent;
    case BtreeSeekMode::kGreaterOrEqual:
    case BtreeSeekMode::kLess:
      return EqualPrefixResult::kGreater;
    case BtreeSeekMode::kGreater:
    case BtreeSeekMode::kLessOrEqual:
      return EqualPrefixResult::kLess;
  }
  return EqualPrefixResult::kEquivalent;
}

[[nodiscard]] inline std::optional<BtreePageView> TryParseCachedPage(
    const PageFrame& frame, PageNumber expected_page, BtreePageGeometry geometry) noexcept {
  const ByteView bytes = frame.bytes();
  if (bytes.size() == geometry.page_size().value() && expected_page.value() != 0U &&
      frame.page_number() == expected_page) {
    const std::uint64_t key = BtreePageView::HeaderHintKey(expected_page, geometry);
    const PageFrame::HeaderHint& hint = frame.header_hint();
    if (hint.key == key) {
      MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
          instrumentation::BtreeReadWorkMetric::PageHeaderParse);
      return BtreePageView::FromCachedHeader(bytes, expected_page, geometry, hint.word0,
                                             hint.word1);
    }
  }
  return std::nullopt;
}

[[nodiscard]] inline Result<BtreePageView> ParseCachedPage(const PageFrame& frame,
                                                           PageNumber expected_page,
                                                           BtreePageGeometry geometry) {
  const ByteView bytes = frame.bytes();
  if (bytes.size() == geometry.page_size().value() && expected_page.value() != 0U &&
      frame.page_number() == expected_page) {
    const std::uint64_t key = BtreePageView::HeaderHintKey(expected_page, geometry);
    const PageFrame::HeaderHint& hint = frame.header_hint();
    if (hint.key == key) {
      MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
          instrumentation::BtreeReadWorkMetric::PageHeaderParse);
      return BtreePageView::FromCachedHeader(bytes, expected_page, geometry, hint.word0,
                                             hint.word1);
    }
    auto parsed = BtreePageView::Parse(bytes, expected_page, geometry);
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    std::uint64_t w0 = 0U;
    std::uint64_t w1 = 0U;
    parsed->EncodeHeaderHint(w0, w1);
    frame.SetHeaderHint(PageFrame::HeaderHint{.key = key, .word0 = w0, .word1 = w1});
    return *parsed;
  }
  return BtreePageView::Parse(bytes, expected_page, geometry);
}

template <typename CompareCell>
[[nodiscard]] Result<BtreePageSearchResult> SearchIndexCells(std::size_t cell_count,
                                                             CompareCell&& compare_cell) {
  if (cell_count == 0U) {
    return BtreePageSearchResult{.cell_index = 0, .insertion_index = 0, .comparison = -1};
  }
  std::size_t lower = 0;
  std::size_t upper = cell_count;
  std::size_t index = 0;
  int comparison = 0;
  while (lower < upper) {
    index = lower + (upper - lower - 1U) / 2U;
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::kBtreeComparisons, 1);
    auto ordering = compare_cell(index);
    if (!ordering.has_value()) {
      return std::unexpected(std::move(ordering.error()));
    }
    if (*ordering == std::weak_ordering::less) {
      lower = index + 1U;
      comparison = -1;
    } else if (*ordering == std::weak_ordering::greater) {
      upper = index;
      comparison = 1;
    } else {
      return BtreePageSearchResult{
          .cell_index = index,
          .insertion_index = index,
          .comparison = 0,
      };
    }
  }
  return BtreePageSearchResult{
      .cell_index = index,
      .insertion_index = lower,
      .comparison = comparison,
  };
}

struct LoadedBtreeRoot {
  ReadPagePin pin;
  BtreePageView view;
};

[[nodiscard]] inline Result<LoadedBtreeRoot> LoadBtreeRoot(Pager& pager, PageNumber root_page,
                                                           BtreePageGeometry geometry, bool table) {
  auto pin = pager.ReadPage(root_page);
  if (!pin.has_value()) {
    return std::unexpected(std::move(pin.error()));
  }
  auto page = ParseCachedPage(pin->frame(), root_page, geometry);
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  if (page->is_table() != table) {
    return std::unexpected(
        MakeCursorError(ErrorCode::kCorruption, "B-tree root has the wrong tree kind"));
  }
  if (page->cell_count() == 0 && !page->is_leaf() && root_page != PageNumber{1}) {
    return std::unexpected(MakeCursorError(
        ErrorCode::kCorruption, "only page one may contain an empty interior B-tree root"));
  }
  return LoadedBtreeRoot{.pin = std::move(*pin), .view = *page};
}

template <typename CursorCoreT>
[[nodiscard]] Result<std::uint64_t> CountBtreeEntries(CursorCoreT& core) {
  auto ready = core.ResetToRoot();
  if (!ready.has_value()) {
    return std::unexpected(std::move(ready.error()));
  }
  if (!*ready) {
    return 0;
  }
  std::uint64_t entries = 0;
  while (true) {
    auto page = core.CurrentPage();
    if (!page.has_value()) {
      return std::unexpected(std::move(page.error()));
    }
    if ((*page)->is_leaf() || !core.is_table_cursor()) {
      const auto cells = static_cast<std::uint64_t>((*page)->cell_count());
      if (cells > std::numeric_limits<std::uint64_t>::max() - entries) {
        return std::unexpected(
            MakeCursorError(ErrorCode::kCorruption, "B-tree entry count is out of range"));
      }
      entries += cells;
    }
    if ((*page)->is_leaf()) {
      while (true) {
        if (core.frame_depth() == 1U) {
          return entries;
        }
        core.PopFrame();
        page = core.CurrentPage();
        if (!page.has_value()) {
          return std::unexpected(std::move(page.error()));
        }
        if (core.current_frame_index() < (*page)->cell_count()) {
          core.SetCurrentIndex(core.current_frame_index() + 1U);
          break;
        }
      }
    }
    auto descended = core.DescendChild(core.current_frame_index(), **page);
    if (!descended.has_value()) {
      return std::unexpected(std::move(descended.error()));
    }
  }
}

}  // namespace modern_sqlite::btree_internal

#endif  // MODERN_SQLITE_STORAGE_BTREE_CURSOR_SEARCH_HPP_
