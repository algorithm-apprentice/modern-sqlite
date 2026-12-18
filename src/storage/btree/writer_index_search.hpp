#ifndef MODERN_SQLITE_STORAGE_BTREE_WRITER_INDEX_SEARCH_HPP_
#define MODERN_SQLITE_STORAGE_BTREE_WRITER_INDEX_SEARCH_HPP_

#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/cache/page_cache.hpp"

namespace modern_sqlite::btree_internal {

[[nodiscard]] ByteView TryEncodeIndexRecordStack(std::span<const SqlValue> values, bool allow_const,
                                                 std::array<std::byte, 256>& buf) noexcept;

inline void UpdateTextLeafSamplesOnInsert(PageFrame::IndexPivotHint& hint,
                                          std::size_t ins_idx) noexcept {
  if (hint.pivots[9] == 0) {
    return;
  }
  if (hint.cell_count >= 65535U) [[unlikely]] {
    hint.pivots[4] = 0;
    hint.pivots[9] = 0;
    return;
  }
  const auto packed_lo = std::bit_cast<std::uint64_t>(hint.pivots[9]);
  const auto packed_hi = std::bit_cast<std::uint64_t>(hint.pivots[10]);
  if (hint.cell_count < 32767U && ins_idx < 32768U) [[likely]] {
    const std::uint64_t ins4 = static_cast<std::uint64_t>(ins_idx) * 0x0001000100010001ULL;
    const std::uint64_t inc_lo =
        (((packed_lo | 0x8000800080008000ULL) - ins4) >> 15U) & 0x0001000100010001ULL;
    const std::uint64_t ins3 = static_cast<std::uint64_t>(ins_idx) * 0x0000000100010001ULL;
    const std::uint64_t inc_hi =
        (((packed_hi | 0x0000800080008000ULL) - ins3) >> 15U) & 0x0000000100010001ULL;
    hint.pivots[9] = std::bit_cast<std::int64_t>(packed_lo + inc_lo);
    hint.pivots[10] = std::bit_cast<std::int64_t>(packed_hi + inc_hi);
    return;
  }
  std::uint64_t upd_lo = 0U;
  for (std::size_t k = 0U; k < 4U; ++k) {
    auto idx = static_cast<std::uint32_t>((packed_lo >> (k * 16U)) & 0xFFFFU);
    if (ins_idx <= idx) {
      ++idx;
    }
    upd_lo |= static_cast<std::uint64_t>(idx) << (k * 16U);
  }
  std::uint64_t upd_hi = 0U;
  for (std::size_t k = 0U; k < 3U; ++k) {
    auto idx = static_cast<std::uint32_t>((packed_hi >> (k * 16U)) & 0xFFFFU);
    if (ins_idx <= idx) {
      ++idx;
    }
    upd_hi |= static_cast<std::uint64_t>(idx) << (k * 16U);
  }
  hint.pivots[9] = std::bit_cast<std::int64_t>(upd_lo);
  hint.pivots[10] = std::bit_cast<std::int64_t>(upd_hi);
}

inline void UpdateTextLeafSamplesOnDelete(PageFrame::IndexPivotHint& hint,
                                          std::size_t del_idx) noexcept {
  if (hint.pivots[9] == 0) {
    return;
  }
  const auto packed_lo = std::bit_cast<std::uint64_t>(hint.pivots[9]);
  const auto packed_hi = std::bit_cast<std::uint64_t>(hint.pivots[10]);
  constexpr std::uint64_t kOnes = 0x0001000100010001ULL;
  constexpr std::uint64_t kMsb4 = 0x8000800080008000ULL;
  constexpr std::uint64_t kMsb3 = 0x0000800080008000ULL;
  // All SQLite B-tree leaf cell indices satisfy idx <= (65536 - 8) / 6 = 10921 < 0x8000.
  assert(del_idx < 0x8000U);
  const std::uint64_t d4 = static_cast<std::uint64_t>(del_idx) * kOnes;
  const std::uint64_t eq_lo = packed_lo ^ d4;
  const std::uint64_t eq_hi = packed_hi ^ d4;
  if ((((eq_lo - kOnes) & ~eq_lo & kMsb4) | ((eq_hi - kOnes) & ~eq_hi & kMsb3)) != 0U) {
    hint.pivots[4] = 0;
    hint.pivots[9] = 0;
    return;
  }
  // No lane equals del_idx; for 0 <= idx, del_idx < 0x8000:
  // (0x8000 + del_idx) - idx has MSB 0 iff idx > del_idx, with zero cross-lane borrow/carry.
  const std::uint64_t base_d = d4 | kMsb4;
  const std::uint64_t dec_lo = (~(base_d - packed_lo) & kMsb4) >> 15U;
  const std::uint64_t dec_hi = (~(base_d - packed_hi) & kMsb3) >> 15U;
  hint.pivots[9] = std::bit_cast<std::int64_t>(packed_lo - dec_lo);
  hint.pivots[10] = std::bit_cast<std::int64_t>(packed_hi - dec_hi);
}

}  // namespace modern_sqlite::btree_internal

#endif  // MODERN_SQLITE_STORAGE_BTREE_WRITER_INDEX_SEARCH_HPP_
