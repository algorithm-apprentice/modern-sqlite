#ifndef MODERN_SQLITE_STORAGE_BTREE_WRITER_INDEX_SEARCH_HPP_
#define MODERN_SQLITE_STORAGE_BTREE_WRITER_INDEX_SEARCH_HPP_

#include <bit>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>

#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/cache/page_cache.hpp"
#include "writer_core.hpp"

namespace modern_sqlite::btree_internal {

struct PreparedIndexKey {
  enum class Kind : std::uint8_t { Generic, OneInt64, TwoInt64, TextBinary };
  Kind kind = Kind::Generic;
  bool allow_const = false;
  bool desc0 = false;
  bool desc1 = false;
  bool desc2 = false;
  bool has_second_int64 = false;
  bool has_third_int64 = false;
  int prefix_bias = 0;
  std::int64_t target0 = 0;
  std::int64_t target1 = 0;
  std::int64_t target2 = 0;
  std::string_view text{};
};

[[nodiscard]] inline PreparedIndexKey PrepareIndexKey(std::span<const SqlValue> key,
                                                      std::span<const IndexColumnOrder> columns,
                                                      RecordCodecOptions record_options,
                                                      int prefix_bias) noexcept {
  const auto has_default_null_placement = [](const IndexColumnOrder& col) noexcept {
    return col.null_placement() == (col.direction() == IndexSortDirection::Descending
                                        ? IndexNullPlacement::Last
                                        : IndexNullPlacement::First);
  };
  const auto valid_dir = [](const IndexColumnOrder& col) noexcept {
    return col.direction() == IndexSortDirection::Ascending ||
           col.direction() == IndexSortDirection::Descending;
  };
  const bool allow_const = record_options.schema_format >= DatabaseSchemaFormat::Four;
  if (key.empty() || columns.size() < key.size()) {
    return PreparedIndexKey{.kind = PreparedIndexKey::Kind::Generic,
                            .allow_const = allow_const,
                            .prefix_bias = prefix_bias};
  }
  if ((key.size() == 2U || (key.size() == 3U && key[2].type() == SqlValueType::Integer &&
                            has_default_null_placement(columns[2]) && valid_dir(columns[2]))) &&
      key[0].type() == SqlValueType::Integer && key[1].type() == SqlValueType::Integer &&
      has_default_null_placement(columns[0]) && has_default_null_placement(columns[1]) &&
      valid_dir(columns[0]) && valid_dir(columns[1])) [[likely]] {
    const bool has_third = key.size() == 3U;
    return PreparedIndexKey{
        .kind = PreparedIndexKey::Kind::TwoInt64,
        .allow_const = allow_const,
        .desc0 = columns[0].direction() == IndexSortDirection::Descending,
        .desc1 = columns[1].direction() == IndexSortDirection::Descending,
        .desc2 = has_third && columns[2].direction() == IndexSortDirection::Descending,
        .has_third_int64 = has_third,
        .prefix_bias = prefix_bias,
        .target0 = key[0].integer_value().value_or(0),
        .target1 = key[1].integer_value().value_or(0),
        .target2 = has_third ? key[2].integer_value().value_or(0) : 0,
    };
  }
  const bool second_int_ok = key.size() >= 2U && key[1].type() == SqlValueType::Integer &&
                             has_default_null_placement(columns[1]) && valid_dir(columns[1]);
  const bool third_int_ok = key.size() == 3U && key[2].type() == SqlValueType::Integer &&
                            has_default_null_placement(columns[2]) && valid_dir(columns[2]);
  if ((key.size() == 1U || (key.size() == 2U && second_int_ok) ||
       (key.size() == 3U && second_int_ok && third_int_ok)) &&
      key[0].type() == SqlValueType::Text && &columns[0].collation() == &BinaryCollation() &&
      has_default_null_placement(columns[0]) && valid_dir(columns[0])) {
    if (const auto text_val = key[0].text_value(); text_val.has_value()) {
      return PreparedIndexKey{
          .kind = PreparedIndexKey::Kind::TextBinary,
          .allow_const = allow_const,
          .desc0 = columns[0].direction() == IndexSortDirection::Descending,
          .desc1 = key.size() >= 2U && columns[1].direction() == IndexSortDirection::Descending,
          .desc2 = key.size() == 3U && columns[2].direction() == IndexSortDirection::Descending,
          .has_second_int64 = key.size() >= 2U,
          .has_third_int64 = key.size() == 3U,
          .prefix_bias = prefix_bias,
          .target1 = key.size() >= 2U ? key[1].integer_value().value_or(0) : 0,
          .target2 = key.size() == 3U ? key[2].integer_value().value_or(0) : 0,
          .text = text_val->bytes(),
      };
    }
  }
  if (key.size() == 1U && key[0].type() == SqlValueType::Integer &&
      has_default_null_placement(columns[0]) &&
      (columns[0].direction() == IndexSortDirection::Ascending ||
       columns[0].direction() == IndexSortDirection::Descending)) {
    return PreparedIndexKey{
        .kind = PreparedIndexKey::Kind::OneInt64,
        .allow_const = allow_const,
        .desc0 = columns[0].direction() == IndexSortDirection::Descending,
        .prefix_bias = prefix_bias,
        .target0 = key[0].integer_value().value_or(0),
    };
  }
  return PreparedIndexKey{.kind = PreparedIndexKey::Kind::Generic,
                          .allow_const = allow_const,
                          .prefix_bias = prefix_bias};
}

[[nodiscard]] inline std::uint64_t LoadBe8TextWord(std::string_view s, std::size_t off) noexcept {
  if (off >= s.size()) {
    return 0U;
  }
  const std::size_t rem = s.size() - off;
  std::uint64_t w = 0U;
  std::memcpy(&w, s.data() + off, rem >= 8U ? 8U : rem);
  if constexpr (std::endian::native == std::endian::little) {
    w = std::byteswap(w);
  }
  return w;
}

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
inline void NarrowInt64InteriorRange(const BtreePageView& view, const PageFrame* frame,
                                     std::uint64_t hint_key, const PreparedIndexKey& pk,
                                     std::uint32_t& lo, std::uint32_t& hi) noexcept {
  const auto n = static_cast<std::uint32_t>(view.cell_count());
  if (frame == nullptr || hint_key == 0U || n < 16U) {
    return;
  }
  PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
  const std::uint64_t pkey = hint_key ^ (pk.desc0 ? 0x2000000000000001ULL : 0x2000000000000000ULL);
  if (hint.state != 2U || hint.key != pkey || hint.cell_count != n) {
    if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
      if (view.TryBuildIndexInt64Pivots(pk.allow_const, pk.desc0, hint.pivots)) {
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
    std::uint32_t k_lo = 1U;
    std::uint32_t k_hi = 1U;
    for (int step = 0; step < 4; ++step) {
      const std::int64_t p_lo = hint.pivots[k_lo - 1U];
      const std::int64_t p_hi = hint.pivots[k_hi - 1U];
      k_lo = (k_lo << 1U) +
             static_cast<std::uint32_t>(pk.desc0 ? (p_lo > pk.target0) : (p_lo < pk.target0));
      k_hi = (k_hi << 1U) +
             static_cast<std::uint32_t>(pk.desc0 ? (p_hi >= pk.target0) : (p_hi <= pk.target0));
    }
    const std::uint32_t j_lo = k_lo - 16U;
    const std::uint32_t j_hi = k_hi - 16U;
    lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
    hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
  }
}
#endif

[[nodiscard]] inline bool TrySearchIndexPagePrepared(
    const BtreePageView& view, const PreparedIndexKey& pk, std::span<const SqlValue> key,
    std::span<const IndexColumnOrder> columns, RecordCodecOptions record_options,
    BtreePageSearchResult& result_out, [[maybe_unused]] const PageFrame* frame = nullptr,
    [[maybe_unused]] std::uint64_t hint_key = 0U) noexcept {
  const auto n = static_cast<std::uint32_t>(view.cell_count());
  if (n == 0U) {
    result_out = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
    return true;
  }
  if (pk.kind == PreparedIndexKey::Kind::TwoInt64) [[likely]] {
    const IndexTwoInt64ProbeOptions opts{
        .target0 = pk.target0,
        .target1 = pk.target1,
        .prefix_bias = pk.prefix_bias,
        .descending0 = pk.desc0,
        .descending1 = pk.desc1,
        .allow_const_ints = pk.allow_const,
        .has_third_int64 = pk.has_third_int64,
        .target2 = pk.target2,
        .descending2 = pk.desc2,
    };
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    if (view.is_leaf() && frame != nullptr && hint_key != 0U && n >= 8U) [[likely]] {
      PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
      const std::uint64_t pkey =
          hint_key ^ (pk.desc0 ? 0x7000000000000001ULL : 0x7000000000000000ULL);
      if (hint.state != 7U || hint.key != pkey || hint.cell_count != n) {
        if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
          IndexLeafInt64Bounds bounds{};
          if (view.TryBuildIndexInt64LeafBounds(pk.allow_const, pk.desc0, bounds)) {
            hint.key = pkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.pivots[0] = bounds.k_first;
            hint.pivots[1] = bounds.k_last;
            hint.state = 7U;
          } else {
            hint.key = pkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.state = 3U;
          }
        }
      }
      if (hint.state == 7U) [[likely]] {
        const std::int64_t kf = hint.pivots[0];
        const std::int64_t kl = hint.pivots[1];
        if (!pk.desc0 ? (pk.target0 < kf) : (pk.target0 > kf)) {
          result_out =
              BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
          return true;
        }
        if (!pk.desc0 ? (pk.target0 > kl) : (pk.target0 < kl)) {
          result_out =
              BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
          return true;
        }
        const std::uint64_t span =
            pk.desc0 ? (static_cast<std::uint64_t>(kf) - static_cast<std::uint64_t>(kl))
                     : (static_cast<std::uint64_t>(kl) - static_cast<std::uint64_t>(kf));
        if (span > 0U) [[likely]] {
          const std::uint64_t delta =
              pk.desc0 ? (static_cast<std::uint64_t>(kf) - static_cast<std::uint64_t>(pk.target0))
                       : (static_cast<std::uint64_t>(pk.target0) - static_cast<std::uint64_t>(kf));
          std::uint32_t guess = 0U;
          if (delta < (std::uint64_t{1} << 40U)) [[likely]] {
            const std::uint64_t num = delta * static_cast<std::uint64_t>(n - 1U);
            if (span <= std::numeric_limits<std::uint32_t>::max() &&
                num <= std::numeric_limits<std::uint32_t>::max()) [[likely]] {
              guess = static_cast<std::uint32_t>(num) / static_cast<std::uint32_t>(span);
            } else {
              guess = static_cast<std::uint32_t>(num / span);
            }
          } else {
            guess = static_cast<std::uint32_t>(
                (static_cast<double>(delta) / static_cast<double>(span)) *
                static_cast<double>(n - 1U));
          }
          if (guess >= n) {
            guess = n - 1U;
          }
          if (view.TrySearchIndexTwoInt64WithGuess(opts, guess, result_out)) {
            return true;
          }
        }
      }
    }
#endif
    std::uint32_t lo = 0U;
    std::uint32_t hi = n;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    if (!view.is_leaf()) {
      NarrowInt64InteriorRange(view, frame, hint_key, pk, lo, hi);
    }
#endif
    if (view.TrySearchIndexTwoInt64Range(opts, lo, hi, result_out)) {
      return true;
    }
  } else if (pk.kind == PreparedIndexKey::Kind::TextBinary) {
    const std::string_view sv = pk.text;
    const IndexTextProbeOptions opts{
        .target = sv,
        .prefix_bias = pk.prefix_bias,
        .descending = pk.desc0,
        .allow_const_ints = pk.allow_const,
        .has_second_int64 = pk.has_second_int64,
        .target1 = pk.target1,
        .descending1 = pk.desc1,
        .has_third_int64 = pk.has_third_int64,
        .target2 = pk.target2,
        .descending2 = pk.desc2,
    };
    std::uint32_t lo = 0U;
    std::uint32_t hi = n;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    if (frame != nullptr && hint_key != 0U && !view.is_leaf() && n >= 16U) {
      PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
      const std::uint64_t pkey =
          hint_key ^ (pk.desc0 ? 0x4000000000000001ULL : 0x4000000000000000ULL);
      if (hint.state != 4U || hint.key != pkey || hint.cell_count != n) {
        if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
          IndexTextPivotBuildResult built{};
          if (view.TryBuildIndexTextPivots(pk.allow_const, pk.desc0, built)) {
            hint.key = pkey;
            hint.prefix_word = built.prefix_word;
            hint.pivots = built.pivots;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.prefix_len = built.prefix_len;
            hint.state = 4U;
          } else {
            hint.key = pkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.state = 3U;
          }
        }
      }
      if (hint.state == 4U && sv.size() >= hint.prefix_len) [[likely]] {
        const bool pref_ok =
            hint.prefix_len == 0U ||
            (LoadBe8TextWord(sv, 0U) >> ((8U - hint.prefix_len) * 8U)) == hint.prefix_word;
        if (pref_ok) {
          const std::uint64_t tw = LoadBe8TextWord(sv, hint.prefix_len);
          std::uint32_t k_lo = 1U;
          std::uint32_t k_hi = 1U;
          for (int step = 0; step < 4; ++step) {
            const auto p_lo = std::bit_cast<std::uint64_t>(hint.pivots[k_lo - 1U]);
            const auto p_hi = std::bit_cast<std::uint64_t>(hint.pivots[k_hi - 1U]);
            k_lo = (k_lo << 1U) + static_cast<std::uint32_t>(pk.desc0 ? (p_lo > tw) : (p_lo < tw));
            k_hi =
                (k_hi << 1U) + static_cast<std::uint32_t>(pk.desc0 ? (p_hi >= tw) : (p_hi <= tw));
          }
          const std::uint32_t j_lo = k_lo - 16U;
          const std::uint32_t j_hi = k_hi - 16U;
          lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
          hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
        }
      }
    }
#endif
    if (view.TrySearchIndexTextBinaryRange(opts, lo, hi, result_out)) {
      return true;
    }
  } else if (pk.kind == PreparedIndexKey::Kind::OneInt64) {
    const IndexInt64ProbeOptions probe_options{
        .target = pk.target0,
        .prefix_bias = pk.prefix_bias,
        .descending = pk.desc0,
        .allow_const_ints = pk.allow_const,
    };
    if (pk.prefix_bias == 0) {
      if (view.TrySearchIndexInt64(probe_options, result_out)) {
        return true;
      }
    } else {
      std::uint32_t lo = 0U;
      std::uint32_t hi = n;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
      if (!view.is_leaf()) {
        NarrowInt64InteriorRange(view, frame, hint_key, pk, lo, hi);
      }
#endif
      if (view.TrySearchIndexInt64Range(probe_options, lo, hi, result_out)) {
        return true;
      }
    }
  }

  const EqualPrefixResult eq_mode =
      pk.prefix_bias == 0
          ? EqualPrefixResult::Equivalent
          : (pk.prefix_bias > 0 ? EqualPrefixResult::Greater : EqualPrefixResult::Less);
  std::size_t lower = 0U;
  std::size_t upper = view.cell_count();
  std::size_t index = 0U;
  int comparison = -1;
  while (lower < upper) {
    index = lower + ((upper - lower - 1U) / 2U);
    ByteView local_payload{};
    if (!view.TryDecodeIndexLocalCell(index, local_payload)) {
      return false;
    }
    auto cmp = CompareEncodedIndexRecord(local_payload, key, columns, eq_mode, record_options);
    if (!cmp.has_value()) {
      return false;
    }
    if (cmp->ordering == std::weak_ordering::less) {
      lower = index + 1U;
      comparison = -1;
    } else if (cmp->ordering == std::weak_ordering::greater) {
      upper = index;
      comparison = 1;
    } else {
      result_out =
          BtreePageSearchResult{.cell_index = index, .insertion_index = index, .comparison = 0};
      return true;
    }
  }
  result_out = BtreePageSearchResult{
      .cell_index = index, .insertion_index = lower, .comparison = comparison};
  return true;
}

inline bool BtreeWriterCore::TrySearchCachedIndexPageRaw(
    const RawIndexPageView& raw_page, const PreparedIndexKey& pk, const PageFrame& frame,
    std::uint64_t hint_key, BtreePageSearchResult& result_out) noexcept {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  const auto n = static_cast<std::uint32_t>(raw_page.cell_count);
  if (n == 0U) {
    result_out = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
    return true;
  }
  if (pk.kind == PreparedIndexKey::Kind::TwoInt64) [[likely]] {
    const IndexTwoInt64ProbeOptions opts{
        .target0 = pk.target0,
        .target1 = pk.target1,
        .prefix_bias = pk.prefix_bias,
        .descending0 = pk.desc0,
        .descending1 = pk.desc1,
        .allow_const_ints = pk.allow_const,
        .has_third_int64 = pk.has_third_int64,
        .target2 = pk.target2,
        .descending2 = pk.desc2,
    };
    if (raw_page.is_leaf) {
      if (n >= 8U) [[likely]] {
        const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
        const std::uint64_t pkey =
            hint_key ^ (pk.desc0 ? 0x7000000000000001ULL : 0x7000000000000000ULL);
        if (hint.state == 7U && hint.key == pkey && hint.cell_count == n) [[likely]] {
          const std::int64_t kf = hint.pivots[0];
          const std::int64_t kl = hint.pivots[1];
          if (!pk.desc0 ? (pk.target0 < kf) : (pk.target0 > kf)) {
            result_out =
                BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
            return true;
          }
          if (!pk.desc0 ? (pk.target0 > kl) : (pk.target0 < kl)) {
            result_out =
                BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
            return true;
          }
          const std::uint64_t span =
              pk.desc0 ? (static_cast<std::uint64_t>(kf) - static_cast<std::uint64_t>(kl))
                       : (static_cast<std::uint64_t>(kl) - static_cast<std::uint64_t>(kf));
          if (span > 0U) [[likely]] {
            const std::uint64_t delta =
                pk.desc0
                    ? (static_cast<std::uint64_t>(kf) - static_cast<std::uint64_t>(pk.target0))
                    : (static_cast<std::uint64_t>(pk.target0) - static_cast<std::uint64_t>(kf));
            std::uint32_t guess = 0U;
            if (delta < (std::uint64_t{1} << 40U)) [[likely]] {
              const std::uint64_t num = delta * static_cast<std::uint64_t>(n - 1U);
              if (span <= std::numeric_limits<std::uint32_t>::max() &&
                  num <= std::numeric_limits<std::uint32_t>::max()) [[likely]] {
                guess = static_cast<std::uint32_t>(num) / static_cast<std::uint32_t>(span);
              } else {
                guess = static_cast<std::uint32_t>(num / span);
              }
            } else {
              guess = static_cast<std::uint32_t>(
                  (static_cast<double>(delta) / static_cast<double>(span)) *
                  static_cast<double>(n - 1U));
            }
            if (guess >= n) {
              guess = n - 1U;
            }
            if (BtreePageView::TrySearchRawIndexTwoInt64WithGuess(raw_page, opts, guess,
                                                                  result_out)) {
              return true;
            }
          }
        } else if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
          return false;
        }
      }
      return BtreePageView::TrySearchRawIndexTwoInt64Range(raw_page, opts, 0U, n, result_out);
    }
    std::uint32_t lo = 0U;
    std::uint32_t hi = n;
    if (n >= 16U) [[likely]] {
      const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
      const std::uint64_t pkey =
          hint_key ^ (pk.desc0 ? 0x2000000000000001ULL : 0x2000000000000000ULL);
      if (hint.state == 2U && hint.key == pkey && hint.cell_count == n) [[likely]] {
        std::uint32_t k_lo = 1U;
        std::uint32_t k_hi = 1U;
        for (int step = 0; step < 4; ++step) {
          const std::int64_t p_lo = hint.pivots[k_lo - 1U];
          const std::int64_t p_hi = hint.pivots[k_hi - 1U];
          k_lo = (k_lo << 1U) +
                 static_cast<std::uint32_t>(pk.desc0 ? (p_lo > pk.target0) : (p_lo < pk.target0));
          k_hi = (k_hi << 1U) +
                 static_cast<std::uint32_t>(pk.desc0 ? (p_hi >= pk.target0) : (p_hi <= pk.target0));
        }
        const std::uint32_t j_lo = k_lo - 16U;
        const std::uint32_t j_hi = k_hi - 16U;
        lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
        hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
      } else if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
        return false;
      }
    }
    return BtreePageView::TrySearchRawIndexTwoInt64Range(raw_page, opts, lo, hi, result_out);
  }
  if (pk.kind == PreparedIndexKey::Kind::TextBinary) {
    const std::string_view sv = pk.text;
    const IndexTextProbeOptions opts{
        .target = sv,
        .prefix_bias = pk.prefix_bias,
        .descending = pk.desc0,
        .allow_const_ints = pk.allow_const,
        .has_second_int64 = pk.has_second_int64,
        .target1 = pk.target1,
        .descending1 = pk.desc1,
        .has_third_int64 = pk.has_third_int64,
        .target2 = pk.target2,
        .descending2 = pk.desc2,
    };
    std::uint32_t lo = 0U;
    std::uint32_t hi = n;
    if (!raw_page.is_leaf && n >= 16U) {
      const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
      const std::uint64_t pkey =
          hint_key ^ (pk.desc0 ? 0x4000000000000001ULL : 0x4000000000000000ULL);
      if (hint.state == 4U && hint.key == pkey && hint.cell_count == n) [[likely]] {
        if (sv.size() >= hint.prefix_len) [[likely]] {
          const bool pref_ok =
              hint.prefix_len == 0U ||
              (LoadBe8TextWord(sv, 0U) >> ((8U - hint.prefix_len) * 8U)) == hint.prefix_word;
          if (pref_ok) {
            const std::uint64_t tw = LoadBe8TextWord(sv, hint.prefix_len);
            std::uint32_t k_lo = 1U;
            std::uint32_t k_hi = 1U;
            for (int step = 0; step < 4; ++step) {
              const auto p_lo = std::bit_cast<std::uint64_t>(hint.pivots[k_lo - 1U]);
              const auto p_hi = std::bit_cast<std::uint64_t>(hint.pivots[k_hi - 1U]);
              k_lo =
                  (k_lo << 1U) + static_cast<std::uint32_t>(pk.desc0 ? (p_lo > tw) : (p_lo < tw));
              k_hi =
                  (k_hi << 1U) + static_cast<std::uint32_t>(pk.desc0 ? (p_hi >= tw) : (p_hi <= tw));
            }
            const std::uint32_t j_lo = k_lo - 16U;
            const std::uint32_t j_hi = k_hi - 16U;
            lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
            hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
          }
        }
      } else if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
        return false;
      }
    }
    return BtreePageView::TrySearchRawIndexTextBinaryRange(raw_page, opts, lo, hi, result_out);
  }
  return false;
#else
  (void)raw_page;
  (void)pk;
  (void)frame;
  (void)hint_key;
  (void)result_out;
  return false;
#endif
}

inline bool BtreeWriterCore::TryMatchLastIndexLeaf(
    PageNumber root_page, const BtreePageGeometry& geom, const PreparedIndexKey& pk,
    const PageCache* fast_cache, std::uint32_t page_count, PageNumber& leaf_out) const noexcept {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  if (pk.kind != PreparedIndexKey::Kind::TwoInt64 || fast_cache == nullptr) {
    return false;
  }
  const RootEntry* const entry = FindRootEntry(root_page);
  if (entry == nullptr || !entry->last_index_leaf_valid ||
      entry->last_index_write_generation != pager_->write_transaction_generation() ||
      entry->last_index_desc0 != pk.desc0) {
    return false;
  }
  const PageNumber lp = entry->last_index_leaf;
  if (lp.value() == 0U || lp == root_page || lp.value() > page_count || lp == geom.locking_page()) {
    return false;
  }
  const std::int64_t kf = entry->last_index_k_first;
  const std::int64_t kl = entry->last_index_k_last;
  // Strictly inside (k_first, k_last) guarantees no sibling leaf or interior divider can own pk.
  if (!pk.desc0 ? !(pk.target0 > kf && pk.target0 < kl) : !(pk.target0 < kf && pk.target0 > kl)) {
    return false;
  }
  const PageFrame* const peek = fast_cache->TryPeekCachedFrameFast(lp);
  if (peek == nullptr || peek->page_number() != lp) {
    return false;
  }
  const std::uint64_t hkey = BtreePageView::HeaderHintKey(lp, geom);
  const PageFrame::HeaderHint& hh = peek->header_hint();
  if (hh.key != hkey || static_cast<BtreePageType>(static_cast<std::uint8_t>(hh.word0 & 0xFFU)) !=
                            BtreePageType::LeafIndex) {
    return false;
  }
  const auto n = static_cast<std::uint32_t>((hh.word0 >> 32U) & 0xFFFFU);
  const std::uint64_t pkey = hkey ^ (pk.desc0 ? 0x7000000000000001ULL : 0x7000000000000000ULL);
  const PageFrame::IndexPivotHint& lh = peek->index_pivot_hint();
  if (lh.state != 7U || lh.key != pkey || lh.cell_count != n || lh.pivots[0] != kf ||
      lh.pivots[1] != kl) {
    return false;
  }
  leaf_out = lp;
  return true;
#else
  (void)root_page;
  (void)geom;
  (void)pk;
  (void)fast_cache;
  (void)page_count;
  (void)leaf_out;
  return false;
#endif
}

inline void BtreeWriterCore::RecordLastIndexLeaf(PageNumber root_page, PageNumber leaf_page,
                                                 std::int64_t k_first, std::int64_t k_last,
                                                 bool desc0) const noexcept {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  if (leaf_page == root_page) {
    return;
  }
  if (const RootEntry* const entry = FindRootEntry(root_page); entry != nullptr) {
    entry->last_index_leaf = leaf_page;
    entry->last_index_k_first = k_first;
    entry->last_index_k_last = k_last;
    entry->last_index_write_generation = pager_->write_transaction_generation();
    entry->last_index_desc0 = desc0;
    entry->last_index_leaf_valid = true;
  }
#else
  (void)root_page;
  (void)leaf_page;
  (void)k_first;
  (void)k_last;
  (void)desc0;
#endif
}

}  // namespace modern_sqlite::btree_internal

#endif  // MODERN_SQLITE_STORAGE_BTREE_WRITER_INDEX_SEARCH_HPP_
