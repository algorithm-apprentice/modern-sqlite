#ifndef MODERN_SQLITE_SRC_STORAGE_BTREE_PAGE_HINT_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_STORAGE_BTREE_PAGE_HINT_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <tuple>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/cache/page_cache.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite::btree_internal {

inline constexpr std::uint64_t kLeafFreeBytesValidBit = std::uint64_t{1} << 17U;
inline constexpr std::uint64_t kLeafFreeBytesMask = 0x1FFFFULL;

inline constexpr std::uint8_t kPivotStateEmpty = 0U;
inline constexpr std::uint8_t kPivotStateWarmed = 1U;
inline constexpr std::uint8_t kPivotStateInt64IndexInterior = 2U;
inline constexpr std::uint8_t kPivotStateIneligible = 3U;
inline constexpr std::uint8_t kPivotStateTableLeafBounds = 5U;
inline constexpr std::uint8_t kPivotStateTableInterior = 6U;
inline constexpr std::uint8_t kPivotStateInt64IndexLeaf = 7U;

inline constexpr std::uint64_t kPivotTagInt64IndexInterior = 0x2000000000000000ULL;
inline constexpr std::uint64_t kPivotTagInt64IndexLeaf = 0x7000000000000000ULL;

struct PivotHintIdentity {
  std::uint64_t key = 0U;
  std::uint32_t cell_count = 0U;
};

[[nodiscard]] constexpr std::uint64_t PivotHintKey(std::uint64_t hint_key, std::uint64_t tag,
                                                   bool desc0) noexcept {
  return hint_key ^ (tag | (desc0 ? 1ULL : 0ULL));
}

[[nodiscard]] inline bool MatchesPivotHint(const PageFrame::IndexPivotHint& hint,
                                           std::uint8_t state, PivotHintIdentity id) noexcept {
  return hint.state == state && hint.key == id.key && hint.cell_count == id.cell_count;
}

inline void StoreIneligiblePivotHint(PageFrame::IndexPivotHint& hint,
                                     PivotHintIdentity id) noexcept {
  hint.key = id.key;
  hint.cell_count = static_cast<std::uint16_t>(id.cell_count);
  hint.state = kPivotStateIneligible;
}

struct CachedHeaderHintMatch {
  PageNumber page_number{};
  std::size_t page_size = 0U;
  std::uint64_t hint_key = 0U;
};

[[nodiscard]] inline bool TryDecodeCachedHeaderHint(
    const PageFrame& frame, CachedHeaderHintMatch expected, BtreeCachedHeaderFields& fields_out,
    std::optional<std::size_t>* cached_free_out = nullptr) noexcept {
  const ByteView bytes = frame.bytes();
  const PageFrame::HeaderHint& hh = frame.header_hint();
  if (hh.key != expected.hint_key || frame.page_number() != expected.page_number ||
      bytes.size() != expected.page_size) [[unlikely]] {
    return false;
  }
  fields_out =
      BtreePageView::DecodeHeaderHint(BtreeHeaderHintWords{.word0 = hh.word0, .word1 = hh.word1});
  if (cached_free_out != nullptr) {
    if (!fields_out.rightmost_child.has_value() && (hh.word1 & kLeafFreeBytesValidBit) != 0U) {
      *cached_free_out = static_cast<std::size_t>(hh.word1 & kLeafFreeBytesMask);
    } else {
      cached_free_out->reset();
    }
  }
  return true;
}

[[nodiscard]] inline bool EnsureTableLeafBoundsHint(const BtreePageView& page_view,
                                                    const PageFrame& frame,
                                                    std::uint64_t hint_key) noexcept {
  const auto n = static_cast<std::uint32_t>(page_view.cell_count());
  const PivotHintIdentity id{.key = hint_key, .cell_count = n};
  PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
  if (MatchesPivotHint(hint, kPivotStateTableLeafBounds, id)) [[likely]] {
    return true;
  }
  if (MatchesPivotHint(hint, kPivotStateIneligible, id)) {
    return false;
  }
  TableLeafRowidBounds bounds{};
  if (page_view.TryBuildTableLeafBounds(bounds)) {
    hint.key = hint_key;
    hint.cell_count = static_cast<std::uint16_t>(n);
    hint.pivots[0] = bounds.k_first;
    hint.pivots[1] = bounds.k_last;
    hint.prefix_len = bounds.dense ? 1U : 0U;
    hint.state = kPivotStateTableLeafBounds;
    return true;
  }
  StoreIneligiblePivotHint(hint, id);
  return false;
}

[[nodiscard]] inline bool EnsureTableInteriorPivotsHint(const BtreePageView& page_view,
                                                        const PageFrame& frame,
                                                        std::uint64_t hint_key) noexcept {
  const auto n = static_cast<std::uint32_t>(page_view.cell_count());
  const PivotHintIdentity id{.key = hint_key, .cell_count = n};
  PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
  if (MatchesPivotHint(hint, kPivotStateTableInterior, id)) [[likely]] {
    return true;
  }
  if (MatchesPivotHint(hint, kPivotStateIneligible, id)) {
    return false;
  }
  if (page_view.TryBuildTableInteriorPivots(hint.pivots)) {
    hint.key = hint_key;
    hint.cell_count = static_cast<std::uint16_t>(n);
    hint.state = kPivotStateTableInterior;
    return true;
  }
  StoreIneligiblePivotHint(hint, id);
  return false;
}

// Evaluates the 15 cached separator pivots for an interior table page.
// Returns true and sets exact_slot_out on an exact separator key match;
// otherwise returns false and narrows range_out to the single 1/16th bucket.
[[nodiscard]] inline bool NarrowTableInteriorPivotSlot(const PageFrame::IndexPivotHint& hint,
                                                       std::int64_t rowid, std::size_t cell_count,
                                                       std::size_t& exact_slot_out,
                                                       InteriorRowidRange& range_out) noexcept {
  static_assert(std::tuple_size_v<decltype(hint.pivots)> == 15U);
  const std::int64_t* const piv = hint.pivots.data();
  std::size_t j = 0U;
  j += (piv[j + 7U] < rowid) ? 8U : 0U;
  j += (piv[j + 3U] < rowid) ? 4U : 0U;
  j += (piv[j + 1U] < rowid) ? 2U : 0U;
  j += (piv[j] < rowid) ? 1U : 0U;
  if (j < 15U && piv[j] == rowid) {
    exact_slot_out = ((j + 1U) * cell_count) / 16U;
    return true;
  }
  range_out = InteriorRowidRange{
      .lo = (j == 0U) ? 0U : (((j * cell_count) / 16U) + 1U),
      .hi = (j == 15U) ? cell_count : (((j + 1U) * cell_count) / 16U),
  };
  return false;
}

struct IndexInt64PivotRequest {
  std::uint64_t hint_key = 0U;
  bool allow_const_ints = false;
  bool descending = false;
};

[[nodiscard]] inline bool EnsureIndexInt64InteriorPivotsHint(
    const BtreePageView& page_view, const PageFrame& frame,
    IndexInt64PivotRequest request) noexcept {
  const auto n = static_cast<std::uint32_t>(page_view.cell_count());
  const PivotHintIdentity id{
      .key = PivotHintKey(request.hint_key, kPivotTagInt64IndexInterior, request.descending),
      .cell_count = n,
  };
  PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
  if (MatchesPivotHint(hint, kPivotStateInt64IndexInterior, id)) [[likely]] {
    return true;
  }
  if (MatchesPivotHint(hint, kPivotStateIneligible, id)) {
    return false;
  }
  if (page_view.TryBuildIndexInt64Pivots(request.allow_const_ints, request.descending,
                                         hint.pivots)) {
    hint.key = id.key;
    hint.cell_count = static_cast<std::uint16_t>(n);
    hint.state = kPivotStateInt64IndexInterior;
    return true;
  }
  StoreIneligiblePivotHint(hint, id);
  return false;
}

}  // namespace modern_sqlite::btree_internal

#endif  // MODERN_SQLITE_SRC_STORAGE_BTREE_PAGE_HINT_INTERNAL_HPP_
