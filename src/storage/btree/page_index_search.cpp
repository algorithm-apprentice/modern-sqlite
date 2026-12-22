#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/storage/btree/page.hpp"

namespace modern_sqlite {
namespace {

constexpr std::uint32_t kMaximumPageNumber = 0xfffffffeU;

[[nodiscard]] std::uint16_t Load16(ByteView bytes, std::size_t offset) noexcept {
  return LoadBigEndian<std::uint16_t>(std::span<const std::byte, sizeof(std::uint16_t)>{
      bytes.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint16_t)});
}

[[nodiscard]] std::uint32_t Load32(ByteView bytes, std::size_t offset) noexcept {
  return LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint32_t)});
}

[[nodiscard]] bool IsValidPageReference(PageNumber page_number,
                                        std::uint32_t locking_page) noexcept {
  return page_number.value() != 0 && page_number.value() <= kMaximumPageNumber &&
         page_number.value() != locking_page;
}

}  // namespace

namespace {

struct IndexCellDecodeContext {
  ByteView page;
  std::size_t ptr_array = 0;
  std::size_t cell_count = 0;
  std::size_t cell_content_offset = 0;
  std::size_t max_offset = 0;
  std::size_t usable_size = 0;
  std::size_t max_local = 0;
  std::uint32_t locking_page = 0;
  bool leaf = false;
  bool allow_const_ints = true;
};

[[nodiscard]] bool TryDecodeIndexCellInt64Slow(const IndexCellDecodeContext& ctx, std::size_t index,
                                               std::int64_t& value_out) noexcept {
  const std::byte* const page_data = ctx.page.data();
  const std::byte* const ptr = page_data + ctx.ptr_array + index * 2U;
  const std::size_t offset =
      (static_cast<std::size_t>(std::to_integer<std::uint8_t>(ptr[0])) << 8U) |
      static_cast<std::size_t>(std::to_integer<std::uint8_t>(ptr[1]));
  if (offset < ctx.cell_content_offset || offset > ctx.max_offset) {
    return false;
  }
  const std::byte* const cell_ptr = page_data + offset;
  const std::size_t avail = ctx.usable_size - offset;
  std::size_t cursor = 0U;
  if (!ctx.leaf) {
    const std::uint32_t raw_child =
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(cell_ptr[0])) << 24U) |
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(cell_ptr[1])) << 16U) |
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(cell_ptr[2])) << 8U) |
        static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(cell_ptr[3]));
    if (raw_child == 0U || raw_child > kMaximumPageNumber || raw_child == ctx.locking_page) {
      return false;
    }
    cursor = 4U;
  }
  const auto b0 = std::to_integer<std::uint8_t>(cell_ptr[cursor]);
  if (b0 >= 0x80U) {
    return false;
  }
  const std::size_t payload_size = b0;
  ++cursor;
  if (payload_size < 2U || payload_size > ctx.max_local || payload_size > avail - cursor) {
    return false;
  }
  const std::byte* const rec = cell_ptr + cursor;
  const auto hdr = std::to_integer<std::uint8_t>(rec[0]);
  if (hdr < 2U || hdr >= 0x80U || hdr > payload_size) {
    return false;
  }
  const auto st0 = std::to_integer<std::uint8_t>(rec[1]);
  if (!IsRecordIntSerialType(st0, ctx.allow_const_ints)) {
    return false;
  }
  const std::size_t sz0 = RecordSmallSerialTypeByteSize(st0);
  std::size_t body = hdr + sz0;
  if (body > payload_size) {
    return false;
  }
  for (std::size_t h = 2U; h < hdr; ++h) {
    const auto st = std::to_integer<std::uint8_t>(rec[h]);
    if (st >= 0x80U || st == 10U || st == 11U ||
        (!ctx.allow_const_ints && (st == 8U || st == 9U))) {
      return false;
    }
    const std::size_t sz = st < 12U ? static_cast<std::size_t>(RecordSmallSerialTypeByteSize(st))
                                    : static_cast<std::size_t>((st - 12U) >> 1U);
    if (sz > payload_size - body) {
      return false;
    }
    body += sz;
  }
  if (body != payload_size) {
    return false;
  }
  const std::size_t body_offset = offset + cursor + hdr;
  value_out = DecodeRecordSignedIntFast(ByteView{rec + hdr, ctx.usable_size - body_offset}, st0);
  return true;
}

[[nodiscard]] bool TryDecodeIndexCellInt64(const IndexCellDecodeContext& ctx, std::size_t index,
                                           std::int64_t& value_out) noexcept {
  return TryDecodeIndexCellInt64Slow(ctx, index, value_out);
}

struct DecodedTwoInt64 {
  std::int64_t first = 0;
  std::int64_t second = 0;
  std::int64_t third = 0;
  bool has_third = false;
};

[[nodiscard]] bool TryDecodeIndexCellTwoInt64(const IndexCellDecodeContext& ctx, std::size_t index,
                                              DecodedTwoInt64& values_out) noexcept {
  const std::size_t offset = Load16(ctx.page, ctx.ptr_array + index * 2U);
  if (offset < ctx.cell_content_offset || offset > ctx.max_offset) {
    return false;
  }
  const std::byte* const cell_ptr = ctx.page.data() + offset;
  const std::size_t avail = ctx.usable_size - offset;
  std::size_t cursor = 0U;
  if (!ctx.leaf) {
    const PageNumber child{Load32(ByteView{cell_ptr, avail}, 0U)};
    if (!IsValidPageReference(child, ctx.locking_page)) {
      return false;
    }
    cursor = 4U;
  }
  std::size_t payload_size = 0U;
  const auto b0 = std::to_integer<std::uint8_t>(cell_ptr[cursor]);
  if (b0 < 0x80U) [[likely]] {
    payload_size = b0;
    ++cursor;
  } else if (cursor + 1U < avail && std::to_integer<std::uint8_t>(cell_ptr[cursor + 1U]) < 0x80U) {
    payload_size = (static_cast<std::size_t>(b0 & 0x7FU) << 7U) |
                   static_cast<std::size_t>(std::to_integer<std::uint8_t>(cell_ptr[cursor + 1U]));
    cursor += 2U;
  } else {
    return false;
  }
  if (payload_size > ctx.max_local || payload_size > avail - cursor || payload_size < 3U) {
    return false;
  }
  if (ctx.leaf && cursor + payload_size < 4U && 4U > avail) {
    return false;
  }
  const std::byte* const rec = cell_ptr + cursor;
  const auto hdr_size = std::to_integer<std::uint8_t>(rec[0]);
  if (hdr_size < 3U || hdr_size >= 0x80U || hdr_size > payload_size) {
    return false;
  }
  const auto st0 = std::to_integer<std::uint8_t>(rec[1]);
  const auto st1 = std::to_integer<std::uint8_t>(rec[2]);
  if (!IsRecordIntSerialType(st0, ctx.allow_const_ints) ||
      !IsRecordIntSerialType(st1, ctx.allow_const_ints)) {
    return false;
  }
  const std::size_t sz0 = RecordSmallSerialTypeByteSize(st0);
  const std::size_t sz1 = RecordSmallSerialTypeByteSize(st1);
  std::size_t body = hdr_size + sz0 + sz1;
  if (body > payload_size) {
    return false;
  }
  std::uint8_t st2 = 0U;
  bool third_is_int = false;
  for (std::size_t h = 3U; h < hdr_size; ++h) {
    const auto st = std::to_integer<std::uint8_t>(rec[h]);
    if (st >= 0x80U || st == 10U || st == 11U ||
        (!ctx.allow_const_ints && (st == 8U || st == 9U))) {
      return false;
    }
    if (h == 3U && IsRecordIntSerialType(st, ctx.allow_const_ints)) {
      st2 = st;
      third_is_int = true;
    }
    const std::size_t sz = st < 12U ? static_cast<std::size_t>(RecordSmallSerialTypeByteSize(st))
                                    : static_cast<std::size_t>((st - 12U) >> 1U);
    if (sz > payload_size - body) {
      return false;
    }
    body += sz;
  }
  if (body != payload_size) {
    return false;
  }
  const std::size_t body0_off = offset + cursor + hdr_size;
  values_out.first =
      DecodeRecordSignedIntFast(ByteView{rec + hdr_size, ctx.usable_size - body0_off}, st0);
  values_out.second = DecodeRecordSignedIntFast(
      ByteView{rec + hdr_size + sz0, ctx.usable_size - body0_off - sz0}, st1);
  if (third_is_int) {
    values_out.third = DecodeRecordSignedIntFast(
        ByteView{rec + hdr_size + sz0 + sz1, ctx.usable_size - body0_off - sz0 - sz1}, st2);
    values_out.has_third = true;
  } else {
    values_out.third = 0;
    values_out.has_third = false;
  }
  return true;
}

struct IndexCellFastParams {
  const std::byte* page_data = nullptr;
  const std::byte* ptr_base = nullptr;
  std::uint32_t content_off = 0;
  std::uint32_t max_off = 0;
  std::uint32_t usable_size = 0;
  std::uint32_t max_local = 0;
  std::uint32_t locking_page = 0;
};

struct IndexSearchRange {
  std::uint32_t lo = 0;
  std::uint32_t hi = 0;
};

template <bool kLeaf>
[[nodiscard]] inline bool DecodeIndexInt64CellFast(const IndexCellDecodeContext& ctx,
                                                   const IndexCellFastParams& p,
                                                   std::uint32_t index,
                                                   std::int64_t& lv_out) noexcept {
  constexpr std::uint32_t kPrefix = kLeaf ? 1U : 5U;
  std::uint16_t raw_off = 0U;
  std::memcpy(&raw_off, p.ptr_base + (static_cast<std::size_t>(index) * 2U), sizeof(raw_off));
  const std::uint32_t offset =
      std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
  if (offset < p.content_off || offset > p.max_off) [[unlikely]] {
    return false;
  }
  const std::byte* const cell_ptr = p.page_data + offset;
  if constexpr (!kLeaf) {
    std::uint32_t raw_le = 0U;
    std::memcpy(&raw_le, cell_ptr, sizeof(raw_le));
    const std::uint32_t raw_child =
        std::endian::native == std::endian::little ? std::byteswap(raw_le) : raw_le;
    if (raw_child == 0U || raw_child > kMaximumPageNumber || raw_child == p.locking_page)
        [[unlikely]] {
      return false;
    }
  }
  const std::uint32_t payload_size = std::to_integer<std::uint8_t>(cell_ptr[kPrefix - 1U]);
  const std::byte* const rec = cell_ptr + kPrefix;
  if (payload_size < 0x80U && payload_size >= 3U && payload_size <= p.max_local &&
      payload_size <= p.usable_size - (offset + kPrefix)) [[likely]] {
    const auto hdr_size = std::to_integer<std::uint8_t>(rec[0]);
    const std::uint32_t body_offset = offset + kPrefix + hdr_size;
    if ((hdr_size == 3U || hdr_size == 4U) && payload_size >= hdr_size &&
        body_offset + 8U <= p.usable_size) [[likely]] {
      const auto st0 = std::to_integer<std::uint8_t>(rec[1]);
      const auto st1 = std::to_integer<std::uint8_t>(rec[2]);
      if (static_cast<std::uint8_t>(st0 - 1U) <= 5U && static_cast<std::uint8_t>(st1 - 1U) <= 5U)
          [[likely]] {
        const std::uint32_t sz0 = st0 <= 4U ? st0 : static_cast<std::uint32_t>((st0 - 2U) << 1U);
        const std::uint32_t sz1 = st1 <= 4U ? st1 : static_cast<std::uint32_t>((st1 - 2U) << 1U);
        bool len_ok = false;
        if (hdr_size == 3U) {
          len_ok = (3U + sz0 + sz1 == payload_size);
        } else {
          const auto st2 = std::to_integer<std::uint8_t>(rec[3]);
          if (static_cast<std::uint8_t>(st2 - 1U) <= 5U) {
            const std::uint32_t sz2 =
                st2 <= 4U ? st2 : static_cast<std::uint32_t>((st2 - 2U) << 1U);
            len_ok = (4U + sz0 + sz1 + sz2 == payload_size);
          }
        }
        if (len_ok) [[likely]] {
          std::uint64_t raw = 0U;
          std::memcpy(&raw, rec + hdr_size, sizeof(raw));
          const std::uint64_t be =
              std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
          const std::uint32_t shift = 64U - (sz0 << 3U);
          const std::uint64_t m = std::uint64_t{0} - (be >> 63U);
          lv_out = std::bit_cast<std::int64_t>(((be ^ m) >> shift) ^ m);
          return true;
        }
      }
    }
  }
  return TryDecodeIndexCellInt64Slow(ctx, index, lv_out);
}

template <bool kLeaf, bool kDesc, bool kPositiveBias>
[[nodiscard]] bool TrySearchIndexInt64Biased(const IndexCellDecodeContext& ctx, std::int64_t target,
                                             IndexSearchRange range,
                                             BtreePageSearchResult& result) noexcept {
  const IndexCellFastParams fp{
      .page_data = ctx.page.data(),
      .ptr_base = ctx.page.data() + ctx.ptr_array,
      .content_off = static_cast<std::uint32_t>(ctx.cell_content_offset),
      .max_off = static_cast<std::uint32_t>(ctx.max_offset),
      .usable_size = static_cast<std::uint32_t>(ctx.usable_size),
      .max_local = static_cast<std::uint32_t>(ctx.max_local),
      .locking_page = ctx.locking_page,
  };
  const auto n = static_cast<std::uint32_t>(ctx.cell_count);

  const auto go_right_of = [target](std::int64_t lv) noexcept -> bool {
    if constexpr (!kDesc && kPositiveBias) {
      return lv < target;
    } else if constexpr (!kDesc && !kPositiveBias) {
      return lv <= target;
    } else if constexpr (kDesc && kPositiveBias) {
      return lv > target;
    } else {
      return lv >= target;
    }
  };

  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) {
    // Tight 1-decode-site branchless Khuong-Morin lower-bound binary search on [range.lo,
    // range.hi).
    std::uint32_t base = range.lo;
    std::uint32_t len = range.hi - range.lo;
    while (len > 0U) {
      const std::uint32_t half = len >> 1U;
      const std::uint32_t mid = base + half;
      std::int64_t lv = 0;
      if (!DecodeIndexInt64CellFast<kLeaf>(ctx, fp, mid, lv)) {
        return false;
      }
      const bool gr = go_right_of(lv);
      base = gr ? (mid + 1U) : base;
      len = gr ? (len - half - 1U) : half;
    }
    if (base < n) [[likely]] {
      result = BtreePageSearchResult{.cell_index = base, .insertion_index = base, .comparison = 1};
    } else {
      result = BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
    }
    return true;
  } else {
    std::uint32_t lower = range.lo;
    std::uint32_t upper = range.hi;
    std::uint32_t last_index = 0U;
    bool last_go_right = false;
    std::uint32_t probes = 0U;
    while (lower < upper) {
      const std::uint32_t index = lower + ((upper - lower - 1U) >> 1U);
      std::int64_t lv = 0;
      if (!DecodeIndexInt64CellFast<kLeaf>(ctx, fp, index, lv)) {
        return false;
      }
      ++probes;
      const bool go_right = go_right_of(lv);
      lower = go_right ? (index + 1U) : lower;
      upper = go_right ? upper : index;
      last_index = index;
      last_go_right = go_right;
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, probes);
    for (std::uint32_t p_i = 0U; p_i < probes; ++p_i) {
      MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
    }
    result = BtreePageSearchResult{
        .cell_index = last_index,
        .insertion_index = lower,
        .comparison = last_go_right ? -1 : 1,
    };
    return true;
  }
}

[[nodiscard]] bool TrySearchIndexInt64RangeRare(const IndexCellDecodeContext& ctx,
                                                IndexInt64ProbeOptions options,
                                                IndexSearchRange range,
                                                BtreePageSearchResult& result) noexcept {
  const bool pos = options.prefix_bias > 0;
  if (ctx.leaf) {
    if (!options.descending) {
      return TrySearchIndexInt64Biased<true, false, false>(ctx, options.target, range, result);
    }
    return pos ? TrySearchIndexInt64Biased<true, true, true>(ctx, options.target, range, result)
               : TrySearchIndexInt64Biased<true, true, false>(ctx, options.target, range, result);
  }
  if (!options.descending) {
    return TrySearchIndexInt64Biased<false, false, false>(ctx, options.target, range, result);
  }
  return pos ? TrySearchIndexInt64Biased<false, true, true>(ctx, options.target, range, result)
             : TrySearchIndexInt64Biased<false, true, false>(ctx, options.target, range, result);
}

[[nodiscard]] inline std::int64_t DecodeBigEndianSigned64Fast(const std::byte* ptr,
                                                              std::uint32_t sz) noexcept {
  std::uint64_t raw = 0U;
  std::memcpy(&raw, ptr, sizeof(raw));
  const std::uint64_t be = std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
  const std::uint32_t shift = 64U - (sz << 3U);
  // C++23 guarantees two's-complement arithmetic right shift on std::int64_t.
  // NOLINTNEXTLINE(bugprone-signed-bitwise,hicpp-signed-bitwise)
  return std::bit_cast<std::int64_t>(be) >> shift;
}

struct IndexTwoInt64Target {
  std::int64_t target0 = 0;
  std::int64_t target1 = 0;
  std::int64_t target2 = 0;
  int prefix_bias = 0;
  bool has_third = false;
  bool desc2 = false;
};

template <bool kLeaf, bool kDesc0, bool kDesc1>
[[nodiscard]] inline bool CompareIndexTwoInt64CellFast(const IndexCellDecodeContext& ctx,
                                                       const IndexCellFastParams& p,
                                                       std::uint32_t index,
                                                       IndexTwoInt64Target target,
                                                       int& cmp_out) noexcept {
  constexpr std::uint32_t kPrefix = kLeaf ? 1U : 5U;
  std::uint16_t raw_off = 0U;
  std::memcpy(&raw_off, p.ptr_base + (static_cast<std::size_t>(index) * 2U), sizeof(raw_off));
  const std::uint32_t offset =
      std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
  if (offset < p.content_off || offset > p.max_off) [[unlikely]] {
    return false;
  }
  const std::byte* const cell_ptr = p.page_data + offset;
  if constexpr (!kLeaf) {
    std::uint32_t raw_le = 0U;
    std::memcpy(&raw_le, cell_ptr, sizeof(raw_le));
    const std::uint32_t raw_child =
        std::endian::native == std::endian::little ? std::byteswap(raw_le) : raw_le;
    if (raw_child == 0U || raw_child > kMaximumPageNumber || raw_child == p.locking_page)
        [[unlikely]] {
      return false;
    }
  }
  const std::uint32_t payload_size = std::to_integer<std::uint8_t>(cell_ptr[kPrefix - 1U]);
  const std::byte* const rec = cell_ptr + kPrefix;
  const std::uint32_t body_offset = offset + kPrefix + 3U;
  if (!target.has_third && payload_size < 0x80U && payload_size >= 3U &&
      payload_size <= p.max_local && payload_size <= p.usable_size - (offset + kPrefix) &&
      std::to_integer<std::uint8_t>(rec[0]) == 3U && body_offset + 8U <= p.usable_size) [[likely]] {
    const auto st0 = std::to_integer<std::uint8_t>(rec[1]);
    const auto st1 = std::to_integer<std::uint8_t>(rec[2]);
    if (static_cast<std::uint8_t>(st0 - 1U) <= 5U && static_cast<std::uint8_t>(st1 - 1U) <= 5U)
        [[likely]] {
      const std::uint32_t sz0 = st0 <= 4U ? st0 : static_cast<std::uint32_t>((st0 - 2U) << 1U);
      const std::uint32_t sz1 = st1 <= 4U ? st1 : static_cast<std::uint32_t>((st1 - 2U) << 1U);
      if (3U + sz0 + sz1 != payload_size) [[unlikely]] {
        return false;
      }
      const std::int64_t v0 = DecodeBigEndianSigned64Fast(rec + 3U, sz0);
      if (v0 != target.target0) [[likely]] {
        cmp_out = (v0 < target.target0) ? (kDesc0 ? 1 : -1) : (kDesc0 ? -1 : 1);
        return true;
      }
      const std::int64_t v1 =
          (body_offset + sz0 + 8U <= p.usable_size)
              ? DecodeBigEndianSigned64Fast(rec + 3U + sz0, sz1)
              : DecodeRecordSignedIntFast(
                    ByteView{rec + 3U + sz0, p.usable_size - (body_offset + sz0)}, st1);
      if (v1 != target.target1) {
        cmp_out = (v1 < target.target1) ? (kDesc1 ? 1 : -1) : (kDesc1 ? -1 : 1);
      } else {
        cmp_out = target.prefix_bias;
      }
      return true;
    }
  }
  DecodedTwoInt64 decoded{};
  if (!TryDecodeIndexCellTwoInt64(ctx, index, decoded)) {
    return false;
  }
  if (decoded.first != target.target0) {
    cmp_out = (decoded.first < target.target0) ? (kDesc0 ? 1 : -1) : (kDesc0 ? -1 : 1);
  } else if (decoded.second != target.target1) {
    cmp_out = (decoded.second < target.target1) ? (kDesc1 ? 1 : -1) : (kDesc1 ? -1 : 1);
  } else if (target.has_third) {
    if (!decoded.has_third) {
      return false;
    }
    if (decoded.third != target.target2) {
      cmp_out =
          (decoded.third < target.target2) ? (target.desc2 ? 1 : -1) : (target.desc2 ? -1 : 1);
    } else {
      cmp_out = target.prefix_bias;
    }
  } else {
    cmp_out = target.prefix_bias;
  }
  return true;
}

template <bool kLeaf, bool kDesc0, bool kDesc1, bool kHasGuess = false, bool kHasThird = false>
[[nodiscard]] bool TrySearchIndexTwoInt64Fast(const IndexCellDecodeContext& ctx,
                                              IndexTwoInt64Target target, IndexSearchRange range,
                                              BtreePageSearchResult& result,
                                              std::uint32_t guess_hint = 0U) noexcept {
  constexpr std::uint32_t kPrefix = kLeaf ? 1U : 5U;
  const std::byte* const page_data = ctx.page.data();
  const std::byte* const ptr_base = page_data + ctx.ptr_array;
  const auto content_off = static_cast<std::uint32_t>(ctx.cell_content_offset);
  const auto max_off = static_cast<std::uint32_t>(ctx.max_offset);
  if (max_off < content_off) [[unlikely]] {
    return false;
  }
  const std::uint32_t off_span = max_off - content_off;
  const auto usable_size = static_cast<std::uint32_t>(ctx.usable_size);
  const auto max_local = static_cast<std::uint32_t>(ctx.max_local);
  constexpr std::uint32_t kFastMargin = kHasThird ? 36U : 32U;
  const std::uint32_t fast_max_off = usable_size >= kFastMargin ? (usable_size - kFastMargin) : 0U;
  const std::uint32_t locking_page = ctx.locking_page;
  const std::uint32_t valid_st_mask = ctx.allow_const_ints ? 0x37EU : 0x07EU;
  const IndexCellFastParams fp{
      .page_data = page_data,
      .ptr_base = ptr_base,
      .content_off = content_off,
      .max_off = max_off,
      .usable_size = usable_size,
      .max_local = max_local,
      .locking_page = locking_page,
  };
  const auto n = static_cast<std::uint32_t>(ctx.cell_count);
  std::uint32_t base = range.lo;
  std::uint32_t len = range.hi - range.lo;
  const auto decode_size = [](std::uint32_t st) noexcept -> std::uint32_t {
    return st >= 8U ? 0U : (st <= 4U ? st : ((st - 2U) << 1U));
  };
  if constexpr (kLeaf && kHasGuess) {
    std::uint32_t lo = base;
    std::uint32_t hi = base + len;
    std::uint32_t probe = guess_hint;
    std::uint32_t step = 4U;
    int dir = 0;
    for (int iter = 0; iter < 3 && lo < hi; ++iter) {
      std::uint16_t raw_off = 0U;
      std::memcpy(&raw_off, ptr_base + (static_cast<std::size_t>(probe) * 2U), sizeof(raw_off));
      const std::uint32_t offset =
          std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
      if (offset - content_off > off_span) [[unlikely]] {
        return false;
      }
      int cmp = 0;
      bool fast_done = false;
      if (offset <= fast_max_off) [[likely]] {
        const std::byte* const cell_ptr = page_data + offset;
        const std::uint32_t payload_size = std::to_integer<std::uint8_t>(cell_ptr[0]);
        const std::byte* const rec = cell_ptr + 1U;
        const auto st0 = std::to_integer<std::uint8_t>(rec[1]);
        const auto st1 = std::to_integer<std::uint8_t>(rec[2]);
        if constexpr (!kHasThird) {
          if (std::to_integer<std::uint8_t>(rec[0]) == 3U && st0 < 10U && st1 < 10U &&
              (((valid_st_mask >> st0) & (valid_st_mask >> st1) & 1U) != 0U)) [[likely]] {
            const std::uint32_t sz0 = decode_size(st0);
            const std::uint32_t sz1 = decode_size(st1);
            if (3U + sz0 + sz1 != payload_size) [[unlikely]] {
              return false;
            }
            const std::int64_t v0 = sz0 == 0U ? static_cast<std::int64_t>(st0 - 8U)
                                              : DecodeBigEndianSigned64Fast(rec + 3U, sz0);
            if (v0 != target.target0) [[likely]] {
              cmp = (v0 < target.target0) ? (kDesc0 ? 1 : -1) : (kDesc0 ? -1 : 1);
            } else {
              const std::int64_t v1 = sz1 == 0U ? static_cast<std::int64_t>(st1 - 8U)
                                                : DecodeBigEndianSigned64Fast(rec + 3U + sz0, sz1);
              cmp = v1 != target.target1
                        ? ((v1 < target.target1) ? (kDesc1 ? 1 : -1) : (kDesc1 ? -1 : 1))
                        : target.prefix_bias;
            }
            fast_done = true;
          }
        } else if (std::to_integer<std::uint8_t>(rec[0]) == 4U) [[likely]] {
          const auto st2 = std::to_integer<std::uint8_t>(rec[3]);
          if (st0 < 10U && st1 < 10U && st2 < 10U &&
              (((valid_st_mask >> st0) & (valid_st_mask >> st1) & (valid_st_mask >> st2) & 1U) !=
               0U)) [[likely]] {
            const std::uint32_t sz0 = decode_size(st0);
            const std::uint32_t sz1 = decode_size(st1);
            const std::uint32_t sz2 = decode_size(st2);
            if (4U + sz0 + sz1 + sz2 != payload_size) [[unlikely]] {
              return false;
            }
            const std::int64_t v0 = sz0 == 0U ? static_cast<std::int64_t>(st0 - 8U)
                                              : DecodeBigEndianSigned64Fast(rec + 4U, sz0);
            if (v0 != target.target0) [[likely]] {
              cmp = (v0 < target.target0) ? (kDesc0 ? 1 : -1) : (kDesc0 ? -1 : 1);
            } else {
              const std::int64_t v1 = sz1 == 0U ? static_cast<std::int64_t>(st1 - 8U)
                                                : DecodeBigEndianSigned64Fast(rec + 4U + sz0, sz1);
              if (v1 != target.target1) {
                cmp = (v1 < target.target1) ? (kDesc1 ? 1 : -1) : (kDesc1 ? -1 : 1);
              } else {
                const std::int64_t v2 =
                    sz2 == 0U ? static_cast<std::int64_t>(st2 - 8U)
                              : DecodeBigEndianSigned64Fast(rec + 4U + sz0 + sz1, sz2);
                cmp = v2 != target.target2 ? ((v2 < target.target2) ? (target.desc2 ? 1 : -1)
                                                                    : (target.desc2 ? -1 : 1))
                                           : target.prefix_bias;
              }
            }
            fast_done = true;
          }
        }
      }
      if (!fast_done &&
          !CompareIndexTwoInt64CellFast<true, kDesc0, kDesc1>(ctx, fp, probe, target, cmp)) {
        return false;
      }
      if (cmp == 0) {
        result =
            BtreePageSearchResult{.cell_index = probe, .insertion_index = probe, .comparison = 0};
        return true;
      }
      if (cmp < 0) {
        lo = probe + 1U;
        if (dir < 0) {
          break;
        }
        dir = 1;
        probe = (hi - lo <= step) ? (hi - 1U) : (lo + step - 1U);
      } else {
        hi = probe;
        if (dir > 0) {
          break;
        }
        dir = -1;
        probe = (hi - lo <= step) ? lo : (hi - step);
      }
      step <<= 2U;
    }
    base = lo;
    len = hi - lo;
  }
  while (len > 0U) {
    const std::uint32_t half = len >> 1U;
    const std::uint32_t mid = base + half;
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, ptr_base + (static_cast<std::size_t>(mid) * 2U), sizeof(raw_off));
    const std::uint32_t offset =
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
    if (offset - content_off > off_span) [[unlikely]] {
      return false;
    }
    const std::byte* const cell_ptr = page_data + offset;
    if constexpr (!kLeaf) {
      std::uint32_t raw_le = 0U;
      std::memcpy(&raw_le, cell_ptr, sizeof(raw_le));
      const std::uint32_t raw_child =
          std::endian::native == std::endian::little ? std::byteswap(raw_le) : raw_le;
      if (raw_child == 0U || raw_child > kMaximumPageNumber || raw_child == locking_page)
          [[unlikely]] {
        return false;
      }
    }
    if (offset <= fast_max_off) [[likely]] {
      const std::uint32_t payload_size = std::to_integer<std::uint8_t>(cell_ptr[kPrefix - 1U]);
      const std::byte* const rec = cell_ptr + kPrefix;
      const auto st0 = std::to_integer<std::uint8_t>(rec[1]);
      const auto st1 = std::to_integer<std::uint8_t>(rec[2]);
      if constexpr (!kHasThird) {
        const auto hdr = std::to_integer<std::uint8_t>(rec[0]);
        if ((hdr == 3U || hdr == 4U) && payload_size < 0x80U && payload_size <= max_local &&
            payload_size <= usable_size - (offset + kPrefix) && st0 < 10U && st1 < 10U &&
            (((valid_st_mask >> st0) & (valid_st_mask >> st1) & 1U) != 0U)) [[likely]] {
          const std::uint32_t sz0 = decode_size(st0);
          const std::uint32_t sz1 = decode_size(st1);
          bool payload_ok = false;
          if (hdr == 3U) {
            payload_ok = (3U + sz0 + sz1 == payload_size);
          } else {
            const auto st2 = std::to_integer<std::uint8_t>(rec[3]);
            if (st2 < 0x80U && st2 != 10U && st2 != 11U &&
                (ctx.allow_const_ints || (st2 != 8U && st2 != 9U))) [[likely]] {
              const std::uint32_t sz2 =
                  st2 < 12U ? static_cast<std::uint32_t>(RecordSmallSerialTypeByteSize(st2))
                            : ((static_cast<std::uint32_t>(st2) - 12U) >> 1U);
              payload_ok = (4U + sz0 + sz1 + sz2 == payload_size);
            }
          }
          if (payload_ok) [[likely]] {
            const std::int64_t v0 = sz0 == 0U ? static_cast<std::int64_t>(st0 - 8U)
                                              : DecodeBigEndianSigned64Fast(rec + hdr, sz0);
            bool gr = false;
            if (v0 != target.target0) [[likely]] {
              gr = kDesc0 ? (v0 > target.target0) : (v0 < target.target0);
            } else {
              const std::int64_t v1 = sz1 == 0U ? static_cast<std::int64_t>(st1 - 8U)
                                                : DecodeBigEndianSigned64Fast(rec + hdr + sz0, sz1);
              if (v1 != target.target1) {
                gr = kDesc1 ? (v1 > target.target1) : (v1 < target.target1);
              } else if (target.prefix_bias == 0) {
                result = BtreePageSearchResult{
                    .cell_index = mid,
                    .insertion_index = mid,
                    .comparison = 0,
                };
                return true;
              } else {
                gr = target.prefix_bias < 0;
              }
            }
            base = gr ? (mid + 1U) : base;
            len = gr ? (len - half - 1U) : half;
            continue;
          }
        }
      } else if (std::to_integer<std::uint8_t>(rec[0]) == 4U) [[likely]] {
        const auto st2 = std::to_integer<std::uint8_t>(rec[3]);
        if (st0 < 10U && st1 < 10U && st2 < 10U &&
            (((valid_st_mask >> st0) & (valid_st_mask >> st1) & (valid_st_mask >> st2) & 1U) != 0U))
            [[likely]] {
          const std::uint32_t sz0 = decode_size(st0);
          const std::uint32_t sz1 = decode_size(st1);
          const std::uint32_t sz2 = decode_size(st2);
          if (4U + sz0 + sz1 + sz2 != payload_size) [[unlikely]] {
            return false;
          }
          const std::int64_t v0 = sz0 == 0U ? static_cast<std::int64_t>(st0 - 8U)
                                            : DecodeBigEndianSigned64Fast(rec + 4U, sz0);
          bool gr = false;
          if (v0 != target.target0) [[likely]] {
            gr = kDesc0 ? (v0 > target.target0) : (v0 < target.target0);
          } else {
            const std::int64_t v1 = sz1 == 0U ? static_cast<std::int64_t>(st1 - 8U)
                                              : DecodeBigEndianSigned64Fast(rec + 4U + sz0, sz1);
            if (v1 != target.target1) {
              gr = kDesc1 ? (v1 > target.target1) : (v1 < target.target1);
            } else {
              const std::int64_t v2 = sz2 == 0U
                                          ? static_cast<std::int64_t>(st2 - 8U)
                                          : DecodeBigEndianSigned64Fast(rec + 4U + sz0 + sz1, sz2);
              if (v2 != target.target2) {
                gr = target.desc2 ? (v2 > target.target2) : (v2 < target.target2);
              } else if (target.prefix_bias == 0) {
                result = BtreePageSearchResult{
                    .cell_index = mid,
                    .insertion_index = mid,
                    .comparison = 0,
                };
                return true;
              } else {
                gr = target.prefix_bias < 0;
              }
            }
          }
          base = gr ? (mid + 1U) : base;
          len = gr ? (len - half - 1U) : half;
          continue;
        }
      }
    }
    int cmp = 0;
    if (!CompareIndexTwoInt64CellFast<kLeaf, kDesc0, kDesc1>(ctx, fp, mid, target, cmp)) {
      return false;
    }
    if (cmp == 0) {
      result = BtreePageSearchResult{
          .cell_index = mid,
          .insertion_index = mid,
          .comparison = 0,
      };
      return true;
    }
    const bool gr = cmp < 0;
    base = gr ? (mid + 1U) : base;
    len = gr ? (len - half - 1U) : half;
  }
  if (base < n) [[likely]] {
    result = BtreePageSearchResult{.cell_index = base, .insertion_index = base, .comparison = 1};
  } else {
    result = BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
  }
  return true;
}

}  // namespace

bool BtreePageView::TrySearchRawIndexTwoInt64WithGuess(const RawIndexPageView& page,
                                                       IndexTwoInt64ProbeOptions options,
                                                       std::uint32_t guess,
                                                       BtreePageSearchResult& result) noexcept {
  if (!page.is_leaf || page.cell_count == 0U || page.usable_size < 480U ||
      page.page.size() < page.usable_size || page.cell_pointer_array_offset > page.usable_size ||
      page.cell_count > (page.usable_size - page.cell_pointer_array_offset) / 2U) {
    return false;
  }
  if (guess >= page.cell_count) {
    return TrySearchRawIndexTwoInt64Range(page, options, 0U,
                                          static_cast<std::uint32_t>(page.cell_count), result);
  }
  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) {
    const IndexCellDecodeContext ctx{
        .page = page.page,
        .ptr_array = page.cell_pointer_array_offset,
        .cell_count = page.cell_count,
        .cell_content_offset = page.cell_content_offset,
        .max_offset = page.usable_size - 4U,
        .usable_size = page.usable_size,
        .max_local = page.max_local,
        .locking_page = page.locking_page,
        .leaf = true,
        .allow_const_ints = options.allow_const_ints,
    };
    const IndexTwoInt64Target target{
        .target0 = options.target0,
        .target1 = options.target1,
        .target2 = options.target2,
        .prefix_bias = options.prefix_bias,
        .has_third = options.has_third_int64,
        .desc2 = options.descending2,
    };
    const IndexSearchRange range{.lo = 0U, .hi = static_cast<std::uint32_t>(page.cell_count)};
    if (options.has_third_int64) [[unlikely]] {
      if (!options.descending0 && !options.descending1) {
        return TrySearchIndexTwoInt64Fast<true, false, false, true, true>(ctx, target, range,
                                                                          result, guess);
      }
      if (!options.descending0 && options.descending1) {
        return TrySearchIndexTwoInt64Fast<true, false, true, true, true>(ctx, target, range, result,
                                                                         guess);
      }
      if (options.descending0 && !options.descending1) {
        return TrySearchIndexTwoInt64Fast<true, true, false, true, true>(ctx, target, range, result,
                                                                         guess);
      }
      return TrySearchIndexTwoInt64Fast<true, true, true, true, true>(ctx, target, range, result,
                                                                      guess);
    }
    if (!options.descending0 && !options.descending1) {
      return TrySearchIndexTwoInt64Fast<true, false, false, true, false>(ctx, target, range, result,
                                                                         guess);
    }
    if (!options.descending0 && options.descending1) {
      return TrySearchIndexTwoInt64Fast<true, false, true, true, false>(ctx, target, range, result,
                                                                        guess);
    }
    if (options.descending0 && !options.descending1) {
      return TrySearchIndexTwoInt64Fast<true, true, false, true, false>(ctx, target, range, result,
                                                                        guess);
    }
    return TrySearchIndexTwoInt64Fast<true, true, true, true, false>(ctx, target, range, result,
                                                                     guess);
  } else {
    return TrySearchRawIndexTwoInt64Range(page, options, 0U,
                                          static_cast<std::uint32_t>(page.cell_count), result);
  }
}

bool BtreePageView::TrySearchIndexTwoInt64WithGuess(IndexTwoInt64ProbeOptions options,
                                                    std::uint32_t guess,
                                                    BtreePageSearchResult& result) const noexcept {
  if (type_ != BtreePageType::LeafIndex || cell_count_ == 0U || guess >= cell_count_) {
    return TrySearchIndexTwoInt64Range(options, 0U, static_cast<std::uint32_t>(cell_count_),
                                       result);
  }
  return TrySearchRawIndexTwoInt64WithGuess(
      RawIndexPageView{
          .page = page_,
          .cell_pointer_array_offset = cell_pointer_array_offset_,
          .cell_count = cell_count_,
          .cell_content_offset = cell_content_offset_,
          .usable_size = geometry_.usable_size().value(),
          .max_local = geometry_.maximum_index_local_payload().value(),
          .locking_page = geometry_.locking_page().value(),
          .is_leaf = true,
      },
      options, guess, result);
}

bool BtreePageView::TryBuildIndexInt64LeafBounds(bool allow_const_ints, bool descending,
                                                 IndexLeafInt64Bounds& out) const noexcept {
  if (type_ != BtreePageType::LeafIndex || cell_count_ < 8U) {
    return false;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const IndexCellDecodeContext ctx{
      .page = page_,
      .ptr_array = cell_pointer_array_offset_,
      .cell_count = cell_count_,
      .cell_content_offset = cell_content_offset_,
      .max_offset = usable_size - 4U,
      .usable_size = usable_size,
      .max_local = geometry_.maximum_index_local_payload().value(),
      .locking_page = geometry_.locking_page().value(),
      .leaf = true,
      .allow_const_ints = allow_const_ints,
  };
  const IndexCellFastParams fp{
      .page_data = ctx.page.data(),
      .ptr_base = ctx.page.data() + ctx.ptr_array,
      .content_off = static_cast<std::uint32_t>(ctx.cell_content_offset),
      .max_off = static_cast<std::uint32_t>(ctx.max_offset),
      .usable_size = static_cast<std::uint32_t>(ctx.usable_size),
      .max_local = static_cast<std::uint32_t>(ctx.max_local),
      .locking_page = ctx.locking_page,
  };
  std::int64_t k_first = 0;
  std::int64_t k_last = 0;
  if (!DecodeIndexInt64CellFast<true>(ctx, fp, 0U, k_first) ||
      !DecodeIndexInt64CellFast<true>(ctx, fp, static_cast<std::uint32_t>(cell_count_ - 1U),
                                      k_last)) {
    return false;
  }
  if (!descending ? (k_first > k_last) : (k_first < k_last)) {
    return false;
  }
  out = IndexLeafInt64Bounds{.k_first = k_first, .k_last = k_last};
  return true;
}

bool BtreePageView::TrySearchIndexTwoInt64(IndexTwoInt64ProbeOptions options,
                                           BtreePageSearchResult& result) const noexcept {
  return TrySearchIndexTwoInt64Range(options, 0U, static_cast<std::uint32_t>(cell_count_), result);
}

bool BtreePageView::TrySearchRawIndexTwoInt64Range(const RawIndexPageView& page,
                                                   IndexTwoInt64ProbeOptions options,
                                                   std::uint32_t lo, std::uint32_t hi,
                                                   BtreePageSearchResult& result) noexcept {
  if (page.usable_size < 480U || page.page.size() < page.usable_size ||
      page.cell_pointer_array_offset > page.usable_size ||
      page.cell_count > (page.usable_size - page.cell_pointer_array_offset) / 2U) {
    return false;
  }
  if (page.cell_count == 0U) {
    result = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
    return true;
  }
  if (lo > hi || hi > page.cell_count) {
    return false;
  }
  const bool leaf = page.is_leaf;
  const IndexCellDecodeContext ctx{
      .page = page.page,
      .ptr_array = page.cell_pointer_array_offset,
      .cell_count = page.cell_count,
      .cell_content_offset = page.cell_content_offset,
      .max_offset = page.usable_size - (leaf ? 4U : 5U),
      .usable_size = page.usable_size,
      .max_local = page.max_local,
      .locking_page = page.locking_page,
      .leaf = leaf,
      .allow_const_ints = options.allow_const_ints,
  };
  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) {
    const IndexTwoInt64Target target{
        .target0 = options.target0,
        .target1 = options.target1,
        .target2 = options.target2,
        .prefix_bias = options.prefix_bias,
        .has_third = options.has_third_int64,
        .desc2 = options.descending2,
    };
    const IndexSearchRange range{.lo = lo, .hi = hi};
    if (options.has_third_int64) [[unlikely]] {
      if (leaf) {
        if (!options.descending0 && !options.descending1) {
          return TrySearchIndexTwoInt64Fast<true, false, false, false, true>(ctx, target, range,
                                                                             result);
        }
        if (!options.descending0 && options.descending1) {
          return TrySearchIndexTwoInt64Fast<true, false, true, false, true>(ctx, target, range,
                                                                            result);
        }
        if (options.descending0 && !options.descending1) {
          return TrySearchIndexTwoInt64Fast<true, true, false, false, true>(ctx, target, range,
                                                                            result);
        }
        return TrySearchIndexTwoInt64Fast<true, true, true, false, true>(ctx, target, range,
                                                                         result);
      }
      if (!options.descending0 && !options.descending1) {
        return TrySearchIndexTwoInt64Fast<false, false, false, false, true>(ctx, target, range,
                                                                            result);
      }
      if (!options.descending0 && options.descending1) {
        return TrySearchIndexTwoInt64Fast<false, false, true, false, true>(ctx, target, range,
                                                                           result);
      }
      if (options.descending0 && !options.descending1) {
        return TrySearchIndexTwoInt64Fast<false, true, false, false, true>(ctx, target, range,
                                                                           result);
      }
      return TrySearchIndexTwoInt64Fast<false, true, true, false, true>(ctx, target, range, result);
    }
    if (leaf) {
      if (!options.descending0 && !options.descending1) {
        return TrySearchIndexTwoInt64Fast<true, false, false, false, false>(ctx, target, range,
                                                                            result);
      }
      if (!options.descending0 && options.descending1) {
        return TrySearchIndexTwoInt64Fast<true, false, true, false, false>(ctx, target, range,
                                                                           result);
      }
      if (options.descending0 && !options.descending1) {
        return TrySearchIndexTwoInt64Fast<true, true, false, false, false>(ctx, target, range,
                                                                           result);
      }
      return TrySearchIndexTwoInt64Fast<true, true, true, false, false>(ctx, target, range, result);
    }
    if (!options.descending0 && !options.descending1) {
      return TrySearchIndexTwoInt64Fast<false, false, false, false, false>(ctx, target, range,
                                                                           result);
    }
    if (!options.descending0 && options.descending1) {
      return TrySearchIndexTwoInt64Fast<false, false, true>(ctx, target, range, result);
    }
    if (options.descending0 && !options.descending1) {
      return TrySearchIndexTwoInt64Fast<false, true, false>(ctx, target, range, result);
    }
    return TrySearchIndexTwoInt64Fast<false, true, true>(ctx, target, range, result);
  } else {
    std::size_t lower = lo;
    std::size_t upper = hi;
    std::size_t index = lo < page.cell_count ? lo : (page.cell_count - 1U);
    int comparison = lo < page.cell_count ? 1 : -1;
    std::uint64_t probes = 0U;
    while (lower < upper) {
      index = lower + (upper - lower - 1U) / 2U;
      DecodedTwoInt64 decoded{};
      if (!TryDecodeIndexCellTwoInt64(ctx, index, decoded)) {
        return false;
      }
      ++probes;
      int cmp = options.prefix_bias;
      if (decoded.first < options.target0) {
        cmp = options.descending0 ? 1 : -1;
      } else if (decoded.first > options.target0) {
        cmp = options.descending0 ? -1 : 1;
      } else if (decoded.second < options.target1) {
        cmp = options.descending1 ? 1 : -1;
      } else if (decoded.second > options.target1) {
        cmp = options.descending1 ? -1 : 1;
      } else if (options.has_third_int64) {
        if (!decoded.has_third) {
          return false;
        }
        if (decoded.third < options.target2) {
          cmp = options.descending2 ? 1 : -1;
        } else if (decoded.third > options.target2) {
          cmp = options.descending2 ? -1 : 1;
        }
      }
      if (cmp < 0) {
        lower = index + 1U;
        comparison = -1;
      } else if (cmp > 0) {
        upper = index;
        comparison = 1;
      } else {
        MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, probes);
        for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
          MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
              instrumentation::BtreeReadWorkMetric::CellDecode);
        }
        result =
            BtreePageSearchResult{.cell_index = index, .insertion_index = index, .comparison = 0};
        return true;
      }
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, probes);
    for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
      MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
    }
    result = BtreePageSearchResult{
        .cell_index = index, .insertion_index = lower, .comparison = comparison};
    return true;
  }
}

bool BtreePageView::TrySearchIndexTwoInt64Range(IndexTwoInt64ProbeOptions options, std::uint32_t lo,
                                                std::uint32_t hi,
                                                BtreePageSearchResult& result) const noexcept {
  if (is_table()) {
    return false;
  }
  return TrySearchRawIndexTwoInt64Range(
      RawIndexPageView{
          .page = page_,
          .cell_pointer_array_offset = cell_pointer_array_offset_,
          .cell_count = cell_count_,
          .cell_content_offset = cell_content_offset_,
          .usable_size = geometry_.usable_size().value(),
          .max_local = geometry_.maximum_index_local_payload().value(),
          .locking_page = geometry_.locking_page().value(),
          .is_leaf = (type_ == BtreePageType::LeafIndex),
      },
      options, lo, hi, result);
}

namespace {

struct IndexTextPageParams {
  const std::byte* base_page = nullptr;
  const std::byte* ptr_array = nullptr;
  std::size_t cell_count = 0;
  std::size_t cell_content_offset = 0;
  std::size_t max_offset = 0;
  std::size_t usable_size = 0;
  std::size_t max_local = 0;
  std::uint32_t locking_page = 0;
  std::uint64_t target_w0 = 0;
  std::uint64_t target_w1 = 0;
};

template <bool kLeaf>
[[nodiscard]] bool TryCompareIndexTextCell(const IndexTextPageParams& p,
                                           const IndexTextProbeOptions& options, std::size_t idx,
                                           int& cmp_out) noexcept {
  std::uint16_t raw_off = 0U;
  std::memcpy(&raw_off, p.ptr_array + (idx * 2U), sizeof(raw_off));
  const std::size_t offset =
      std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
  if (offset < p.cell_content_offset || offset > p.max_offset) [[unlikely]] {
    return false;
  }
  const std::byte* const cell = p.base_page + offset;
  const std::size_t avail = p.usable_size - offset;
  std::size_t cur = kLeaf ? 0U : 4U;
  if constexpr (!kLeaf) {
    std::uint32_t raw_child = 0U;
    std::memcpy(&raw_child, cell, sizeof(raw_child));
    const PageNumber child{std::endian::native == std::endian::little ? std::byteswap(raw_child)
                                                                      : raw_child};
    if (!IsValidPageReference(child, p.locking_page)) [[unlikely]] {
      return false;
    }
  }
  if (cur >= avail) [[unlikely]] {
    return false;
  }
  std::size_t payload_size = 0U;
  const auto b0 = std::to_integer<std::uint8_t>(cell[cur]);
  if (b0 < 0x80U) [[likely]] {
    payload_size = b0;
    ++cur;
  } else if (cur + 1U < avail && std::to_integer<std::uint8_t>(cell[cur + 1U]) < 0x80U) {
    payload_size = (static_cast<std::size_t>(b0 & 0x7FU) << 7U) |
                   static_cast<std::size_t>(std::to_integer<std::uint8_t>(cell[cur + 1U]));
    cur += 2U;
  } else {
    return false;
  }
  if (payload_size > p.max_local || payload_size < 2U || payload_size > avail - cur) [[unlikely]] {
    return false;
  }
  if constexpr (kLeaf) {
    if (cur + payload_size < 4U && 4U > avail) [[unlikely]] {
      return false;
    }
  }
  const std::byte* const rec = cell + cur;
  const auto hdr = std::to_integer<std::uint8_t>(rec[0]);
  if (hdr >= 0x80U || hdr < 2U || hdr > payload_size) [[unlikely]] {
    return false;
  }
  std::uint32_t st = 0U;
  std::size_t st1_pos = 2U;
  const auto s0 = std::to_integer<std::uint8_t>(rec[1]);
  if (s0 < 0x80U) [[likely]] {
    st = s0;
  } else if (hdr >= 3U && std::to_integer<std::uint8_t>(rec[2]) < 0x80U) {
    st = (static_cast<std::uint32_t>(s0 & 0x7FU) << 7U) |
         static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(rec[2]));
    st1_pos = 3U;
  } else {
    return false;
  }
  if (st < 13U || (st & 1U) == 0U) [[unlikely]] {
    if (st == 10U || st == 11U || (!options.allow_const_ints && (st == 8U || st == 9U))) {
      return false;
    }
    if (st <= 9U) {
      cmp_out = options.descending ? 1 : -1;
      return true;
    }
    cmp_out = options.descending ? -1 : 1;
    return true;
  }
  const auto text_len = static_cast<std::size_t>((st - 13U) >> 1U);
  if (text_len > payload_size - hdr) [[unlikely]] {
    return false;
  }
  const std::byte* const cell_text = rec + hdr;
  const std::string_view target = options.target;
  const std::size_t target_size = target.size();
  const std::size_t common = text_len < target_size ? text_len : target_size;
  int diff = 0;
  if (common > 0U) {
    if (common <= 8U && offset + cur + hdr + 8U <= p.usable_size) [[likely]] {
      std::uint64_t wa0 = 0U;
      std::memcpy(&wa0, cell_text, 8U);
      if constexpr (std::endian::native == std::endian::little) {
        wa0 = std::byteswap(wa0);
      }
      const auto shift = static_cast<std::uint32_t>((8U - common) << 3U);
      const std::uint64_t ca = wa0 >> shift;
      const std::uint64_t cb = p.target_w0 >> shift;
      if (ca != cb) {
        diff = ca < cb ? -1 : 1;
      }
    } else if (common >= 8U) {
      std::uint64_t wa0 = 0U;
      std::memcpy(&wa0, cell_text, 8U);
      if constexpr (std::endian::native == std::endian::little) {
        wa0 = std::byteswap(wa0);
      }
      if (wa0 != p.target_w0) {
        diff = wa0 < p.target_w0 ? -1 : 1;
      } else if (common > 8U) {
        if (common <= 16U && offset + cur + hdr + 16U <= p.usable_size) [[likely]] {
          std::uint64_t wa1 = 0U;
          std::memcpy(&wa1, cell_text + 8U, 8U);
          if constexpr (std::endian::native == std::endian::little) {
            wa1 = std::byteswap(wa1);
          }
          const auto shift1 = static_cast<std::uint32_t>((16U - common) << 3U);
          const std::uint64_t ca1 = wa1 >> shift1;
          const std::uint64_t cb1 = p.target_w1 >> shift1;
          if (ca1 != cb1) {
            diff = ca1 < cb1 ? -1 : 1;
          }
        } else {
          std::size_t off = 8U;
          if (common >= 16U) {
            std::uint64_t wa1 = 0U;
            std::memcpy(&wa1, cell_text + 8U, 8U);
            if constexpr (std::endian::native == std::endian::little) {
              wa1 = std::byteswap(wa1);
            }
            if (wa1 != p.target_w1) {
              diff = wa1 < p.target_w1 ? -1 : 1;
              off = common;
            } else {
              off = 16U;
            }
          }
          if (off < common) {
            diff = std::memcmp(cell_text + off, target.data() + off, common - off);
          }
        }
      }
    } else {
      for (std::size_t k = 0U; k < common; ++k) {
        const auto ca = std::to_integer<std::uint8_t>(cell_text[k]);
        const auto cb = static_cast<std::uint8_t>(target[k]);
        if (ca != cb) {
          diff = ca < cb ? -1 : 1;
          break;
        }
      }
    }
  }
  if (diff == 0) {
    diff = text_len < target_size ? -1 : (text_len > target_size ? 1 : 0);
  }
  if (diff < 0) {
    cmp_out = options.descending ? 1 : -1;
  } else if (diff > 0) {
    cmp_out = options.descending ? -1 : 1;
  } else if (options.has_second_int64) {
    if (st1_pos >= hdr) [[unlikely]] {
      return false;
    }
    const auto st1 = std::to_integer<std::uint8_t>(rec[st1_pos]);
    if (st1 == 0U) {
      cmp_out = options.descending1 ? 1 : -1;
      return true;
    }
    std::int64_t val1 = 0;
    std::uint32_t sz1 = 0U;
    if (static_cast<std::uint8_t>(st1 - 1U) <= 5U) [[likely]] {
      sz1 = st1 <= 4U ? st1 : static_cast<std::uint32_t>((st1 - 2U) << 1U);
      if (sz1 > payload_size - hdr - text_len) [[unlikely]] {
        return false;
      }
      const std::size_t v1_off = offset + cur + hdr + text_len;
      val1 = (v1_off + 8U <= p.usable_size)
                 ? DecodeBigEndianSigned64Fast(rec + hdr + text_len, sz1)
                 : DecodeRecordSignedIntFast(
                       ByteView{rec + hdr + text_len, payload_size - hdr - text_len}, st1);
    } else if (options.allow_const_ints && (st1 == 8U || st1 == 9U)) {
      val1 = static_cast<std::int64_t>(st1 - 8U);
    } else {
      return false;
    }
    if (val1 < options.target1) {
      cmp_out = options.descending1 ? 1 : -1;
    } else if (val1 > options.target1) {
      cmp_out = options.descending1 ? -1 : 1;
    } else if (options.has_third_int64) {
      const std::size_t st2_pos = st1_pos + 1U;
      if (st2_pos >= hdr) [[unlikely]] {
        return false;
      }
      const auto st2 = std::to_integer<std::uint8_t>(rec[st2_pos]);
      if (st2 == 0U) {
        cmp_out = options.descending2 ? 1 : -1;
        return true;
      }
      std::int64_t val2 = 0;
      const std::size_t body2_rel = hdr + text_len + sz1;
      if (static_cast<std::uint8_t>(st2 - 1U) <= 5U) [[likely]] {
        const std::uint32_t sz2 = st2 <= 4U ? st2 : static_cast<std::uint32_t>((st2 - 2U) << 1U);
        if (sz2 > payload_size - body2_rel) [[unlikely]] {
          return false;
        }
        const std::size_t v2_off = offset + cur + body2_rel;
        val2 = (v2_off + 8U <= p.usable_size)
                   ? DecodeBigEndianSigned64Fast(rec + body2_rel, sz2)
                   : DecodeRecordSignedIntFast(ByteView{rec + body2_rel, payload_size - body2_rel},
                                               st2);
      } else if (options.allow_const_ints && (st2 == 8U || st2 == 9U)) {
        val2 = static_cast<std::int64_t>(st2 - 8U);
      } else {
        return false;
      }
      if (val2 < options.target2) {
        cmp_out = options.descending2 ? 1 : -1;
      } else if (val2 > options.target2) {
        cmp_out = options.descending2 ? -1 : 1;
      } else {
        cmp_out = options.prefix_bias;
      }
    } else {
      cmp_out = options.prefix_bias;
    }
  } else {
    cmp_out = options.prefix_bias;
  }
  return true;
}

template <bool kLeaf, bool kDesc0, bool kShortTarget>
[[nodiscard]] bool TrySearchIndexTextBinaryFast(const IndexTextPageParams& p,
                                                const IndexTextProbeOptions& options,
                                                IndexSearchRange range,
                                                BtreePageSearchResult& result) noexcept {
  constexpr std::uint32_t kPrefix = kLeaf ? 1U : 5U;
  static constexpr std::array<std::uint8_t, 10> kIntSizes = {0U, 1U, 2U, 3U, 4U,
                                                             6U, 8U, 0U, 0U, 0U};
  static constexpr std::array<std::uint64_t, 9> kTopByteMasks = {
      0x0000000000000000ULL, 0xFF00000000000000ULL, 0xFFFF000000000000ULL,
      0xFFFFFF0000000000ULL, 0xFFFFFFFF00000000ULL, 0xFFFFFFFFFF000000ULL,
      0xFFFFFFFFFFFF0000ULL, 0xFFFFFFFFFFFFFF00ULL, 0xFFFFFFFFFFFFFFFFULL,
  };
  const std::byte* const base_page = p.base_page;
  const std::byte* const ptr_array = p.ptr_array;
  const auto content_off = static_cast<std::uint32_t>(p.cell_content_offset);
  const auto max_off = static_cast<std::uint32_t>(p.max_offset);
  if (max_off < content_off) [[unlikely]] {
    return false;
  }
  const std::uint32_t off_span = max_off - content_off;
  const auto usable_size = static_cast<std::uint32_t>(p.usable_size);
  const std::uint32_t fast_payload_cap =
      p.max_local < 68U ? static_cast<std::uint32_t>(p.max_local) : 68U;
  constexpr std::uint32_t kFastCellMargin = kPrefix + 76U;
  const std::uint32_t fast_max_off =
      usable_size >= kFastCellMargin ? (usable_size - kFastCellMargin) : 0U;
  const std::uint32_t locking_page = p.locking_page;
  const auto target_size = static_cast<std::uint32_t>(options.target.size());
  const std::uint64_t target_w0 = p.target_w0;
  const bool fast_two_col = options.has_second_int64 && !options.has_third_int64;
  const std::uint32_t valid_st_mask = options.allow_const_ints ? 0x37EU : 0x07EU;

  std::uint32_t base = range.lo;
  std::uint32_t len = range.hi - range.lo;
  while (len > 0U) {
    const std::uint32_t half = len >> 1U;
    const std::uint32_t mid = base + half;
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, ptr_array + (static_cast<std::size_t>(mid) * 2U), sizeof(raw_off));
    const std::uint32_t offset =
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
    if (offset - content_off > off_span) [[unlikely]] {
      return false;
    }
    const std::byte* const cell = base_page + offset;
    if constexpr (!kLeaf) {
      std::uint32_t raw_le = 0U;
      std::memcpy(&raw_le, cell, sizeof(raw_le));
      const std::uint32_t raw_child =
          std::endian::native == std::endian::little ? std::byteswap(raw_le) : raw_le;
      if (raw_child == 0U || raw_child > kMaximumPageNumber || raw_child == locking_page)
          [[unlikely]] {
        return false;
      }
    }
    if (offset <= fast_max_off) [[likely]] {
      const std::uint32_t payload_size = std::to_integer<std::uint8_t>(cell[kPrefix - 1U]);
      const std::byte* const rec = cell + kPrefix;
      const std::uint32_t hdr = std::to_integer<std::uint8_t>(rec[0]);
      const std::uint32_t s0 = std::to_integer<std::uint8_t>(rec[1]);
      if (hdr >= 3U && hdr <= 12U && payload_size <= fast_payload_cap && (s0 - 13U) <= 114U &&
          (s0 & 1U) != 0U) [[likely]] {
        const std::uint32_t text_len = (s0 - 13U) >> 1U;
        if (hdr + text_len <= payload_size) [[likely]] {
          std::uint64_t wa0 = 0U;
          std::memcpy(&wa0, rec + hdr, 8U);
          if constexpr (std::endian::native == std::endian::little) {
            wa0 = std::byteswap(wa0);
          }
          if constexpr (kShortTarget) {
            const std::uint64_t masked_wa0 =
                wa0 & kTopByteMasks.data()[text_len < 8U ? text_len : 8U];
            if (masked_wa0 != target_w0) [[likely]] {
              const bool go_right = kDesc0 ? (masked_wa0 > target_w0) : (masked_wa0 < target_w0);
              base = go_right ? (mid + 1U) : base;
              len = go_right ? (len - half - 1U) : half;
              continue;
            }
            if (text_len != target_size) [[likely]] {
              const bool go_right = kDesc0 ? (text_len > target_size) : (text_len < target_size);
              base = go_right ? (mid + 1U) : base;
              len = go_right ? (len - half - 1U) : half;
              continue;
            }
            if (fast_two_col) [[likely]] {
              const auto st1 = std::to_integer<std::uint8_t>(rec[2]);
              if (st1 < 10U && ((valid_st_mask >> st1) & 1U) != 0U) [[likely]] {
                const std::uint32_t sz1 = kIntSizes.data()[st1];
                const bool payload_ok = hdr == 3U ? (3U + text_len + sz1 == payload_size)
                                                  : (hdr + text_len + sz1 <= payload_size);
                if (payload_ok) [[likely]] {
                  const std::int64_t v1 =
                      sz1 == 0U ? static_cast<std::int64_t>(st1 - 8U)
                                : DecodeBigEndianSigned64Fast(rec + hdr + text_len, sz1);
                  if (v1 != options.target1) [[likely]] {
                    const bool go_right =
                        options.descending1 ? (v1 > options.target1) : (v1 < options.target1);
                    base = go_right ? (mid + 1U) : base;
                    len = go_right ? (len - half - 1U) : half;
                    continue;
                  }
                  if (options.prefix_bias == 0) {
                    result = BtreePageSearchResult{
                        .cell_index = mid,
                        .insertion_index = mid,
                        .comparison = 0,
                    };
                    return true;
                  }
                  const bool go_right = options.prefix_bias < 0;
                  base = go_right ? (mid + 1U) : base;
                  len = go_right ? (len - half - 1U) : half;
                  continue;
                }
              }
            } else if (!options.has_second_int64) {
              if (options.prefix_bias == 0) {
                result = BtreePageSearchResult{
                    .cell_index = mid,
                    .insertion_index = mid,
                    .comparison = 0,
                };
                return true;
              }
              const bool go_right = options.prefix_bias < 0;
              base = go_right ? (mid + 1U) : base;
              len = go_right ? (len - half - 1U) : half;
              continue;
            }
          } else if (text_len >= 8U && wa0 != target_w0) [[likely]] {
            const bool go_right = kDesc0 ? (wa0 > target_w0) : (wa0 < target_w0);
            base = go_right ? (mid + 1U) : base;
            len = go_right ? (len - half - 1U) : half;
            continue;
          }
        }
      }
    }
    int cmp = 0;
    if (!TryCompareIndexTextCell<kLeaf>(p, options, mid, cmp)) {
      return false;
    }
    if (cmp == 0) {
      result = BtreePageSearchResult{
          .cell_index = mid,
          .insertion_index = mid,
          .comparison = 0,
      };
      return true;
    }
    const bool go_right = cmp < 0;
    base = go_right ? (mid + 1U) : base;
    len = go_right ? (len - half - 1U) : half;
  }
  if (base < p.cell_count) [[likely]] {
    result = BtreePageSearchResult{.cell_index = base, .insertion_index = base, .comparison = 1};
  } else {
    result = BtreePageSearchResult{
        .cell_index = p.cell_count - 1U, .insertion_index = p.cell_count, .comparison = -1};
  }
  return true;
}

[[nodiscard]] inline std::uint64_t LoadBe8TextBytes(std::string_view sv,
                                                    std::size_t start_off = 0U) noexcept {
  if (start_off >= sv.size()) {
    return 0U;
  }
  const std::size_t len = sv.size() - start_off;
  const char* const p = sv.data() + start_off;
  if (len >= 8U) {
    std::uint64_t w = 0U;
    std::memcpy(&w, p, 8U);
    if constexpr (std::endian::native == std::endian::little) {
      w = std::byteswap(w);
    }
    return w;
  }
  std::uint64_t w = 0U;
  std::size_t off = 0U;
  if (len >= 4U) {
    std::uint32_t v4 = 0U;
    std::memcpy(&v4, p, 4U);
    if constexpr (std::endian::native == std::endian::little) {
      v4 = std::byteswap(v4);
    }
    w = static_cast<std::uint64_t>(v4) << 32U;
    off = 4U;
  }
  if (len - off >= 2U) {
    std::uint16_t v2 = 0U;
    std::memcpy(&v2, p + off, 2U);
    if constexpr (std::endian::native == std::endian::little) {
      v2 = std::byteswap(v2);
    }
    w |= static_cast<std::uint64_t>(v2) << ((6U - off) * 8U);
    off += 2U;
  }
  if (off < len) {
    w |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(p[off])) << ((7U - off) * 8U);
  }
  return w;
}

[[nodiscard]] IndexTextPageParams MakeIndexTextPageParams(
    const RawIndexPageView& page, const IndexTextProbeOptions& options) noexcept {
  const std::size_t usable_size = page.usable_size;
  const bool leaf = page.is_leaf;
  const std::byte* const base_page = page.page.data();
  const std::byte* const ptr_array = base_page + page.cell_pointer_array_offset;
  const std::string_view target = options.target;
  const std::size_t target_size = target.size();
  const std::uint64_t target_w0 = options.has_precomputed_words
                                      ? options.target_w0
                                      : (target_size != 0U ? LoadBe8TextBytes(target, 0U) : 0U);
  const std::uint64_t target_w1 = options.has_precomputed_words
                                      ? options.target_w1
                                      : (target_size > 8U ? LoadBe8TextBytes(target, 8U) : 0U);
  return IndexTextPageParams{
      .base_page = base_page,
      .ptr_array = ptr_array,
      .cell_count = page.cell_count,
      .cell_content_offset = page.cell_content_offset,
      .max_offset = usable_size - (leaf ? 4U : 5U),
      .usable_size = usable_size,
      .max_local = page.max_local,
      .locking_page = page.locking_page,
      .target_w0 = target_w0,
      .target_w1 = target_w1,
  };
}

}  // namespace

bool BtreePageView::TrySearchIndexTextBinary(IndexTextProbeOptions options,
                                             BtreePageSearchResult& result) const noexcept {
  return TrySearchIndexTextBinaryRange(options, 0U, static_cast<std::uint32_t>(cell_count_),
                                       result);
}

bool BtreePageView::TrySearchRawIndexTextBinaryRange(const RawIndexPageView& page,
                                                     IndexTextProbeOptions options,
                                                     std::uint32_t lo, std::uint32_t hi,
                                                     BtreePageSearchResult& result) noexcept {
  if (options.has_third_int64 && !options.has_second_int64) {
    return false;
  }
  if (page.usable_size < 480U || page.page.size() < page.usable_size ||
      page.cell_pointer_array_offset > page.usable_size ||
      page.cell_count > (page.usable_size - page.cell_pointer_array_offset) / 2U) {
    return false;
  }
  if (page.cell_count == 0U) {
    result = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
    return true;
  }
  if (lo > hi || hi > page.cell_count) {
    return false;
  }
  const bool leaf = page.is_leaf;
  const IndexTextPageParams params = MakeIndexTextPageParams(page, options);

  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) {
    const IndexSearchRange range{.lo = lo, .hi = hi};
    const bool short_target = options.target.size() <= 8U;
    if (leaf) {
      if (!options.descending) {
        return short_target
                   ? TrySearchIndexTextBinaryFast<true, false, true>(params, options, range, result)
                   : TrySearchIndexTextBinaryFast<true, false, false>(params, options, range,
                                                                      result);
      }
      return short_target
                 ? TrySearchIndexTextBinaryFast<true, true, true>(params, options, range, result)
                 : TrySearchIndexTextBinaryFast<true, true, false>(params, options, range, result);
    }
    if (!options.descending) {
      return short_target
                 ? TrySearchIndexTextBinaryFast<false, false, true>(params, options, range, result)
                 : TrySearchIndexTextBinaryFast<false, false, false>(params, options, range,
                                                                     result);
    }
    return short_target
               ? TrySearchIndexTextBinaryFast<false, true, true>(params, options, range, result)
               : TrySearchIndexTextBinaryFast<false, true, false>(params, options, range, result);
  } else {
    std::size_t lower = lo;
    std::size_t upper = hi;
    std::size_t index = lo < page.cell_count ? lo : (page.cell_count - 1U);
    int comparison = lo < page.cell_count ? 1 : -1;
    std::uint64_t probes = 0U;
    while (lower < upper) {
      index = lower + ((upper - lower - 1U) >> 1U);
      int cmp = 0;
      const bool ok = leaf ? TryCompareIndexTextCell<true>(params, options, index, cmp)
                           : TryCompareIndexTextCell<false>(params, options, index, cmp);
      if (!ok) {
        return false;
      }
      ++probes;
      if (cmp < 0) {
        lower = index + 1U;
        comparison = -1;
      } else if (cmp > 0) {
        upper = index;
        comparison = 1;
      } else {
        MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, probes);
        for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
          MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
              instrumentation::BtreeReadWorkMetric::CellDecode);
        }
        result =
            BtreePageSearchResult{.cell_index = index, .insertion_index = index, .comparison = 0};
        return true;
      }
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, probes);
    for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
      MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
    }
    result = BtreePageSearchResult{
        .cell_index = index, .insertion_index = lower, .comparison = comparison};
    return true;
  }
}

bool BtreePageView::TrySearchIndexTextBinaryRange(IndexTextProbeOptions options, std::uint32_t lo,
                                                  std::uint32_t hi,
                                                  BtreePageSearchResult& result) const noexcept {
  if (is_table()) {
    return false;
  }
  return TrySearchRawIndexTextBinaryRange(
      RawIndexPageView{
          .page = page_,
          .cell_pointer_array_offset = cell_pointer_array_offset_,
          .cell_count = cell_count_,
          .cell_content_offset = cell_content_offset_,
          .usable_size = geometry_.usable_size().value(),
          .max_local = geometry_.maximum_index_local_payload().value(),
          .locking_page = geometry_.locking_page().value(),
          .is_leaf = (type_ == BtreePageType::LeafIndex),
      },
      options, lo, hi, result);
}

bool BtreePageView::TryBuildIndexTextLeafBounds(bool allow_const_ints, bool descending,
                                                IndexLeafTextBounds& out) const noexcept {
  if (type_ != BtreePageType::LeafIndex || cell_count_ < 8U) {
    return false;
  }
  static constexpr std::array<std::uint8_t, 10> kIntSizes = {0U, 1U, 2U, 3U, 4U,
                                                             6U, 8U, 0U, 0U, 0U};
  const std::uint32_t valid_st_mask = allow_const_ints ? 0x37EU : 0x07EU;
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t max_offset = usable_size - 4U;
  const std::size_t max_local = geometry_.maximum_index_local_payload().value();
  const std::byte* const base_page = page_.data();
  const std::byte* const ptr_array = base_page + cell_pointer_array_offset_;

  struct DecodedLeafTextCell {
    std::string_view text{};
    bool has_int1 = false;
    std::int64_t int1 = 0;
  };
  const auto decode_leaf_text = [&](std::size_t idx,
                                    DecodedLeafTextCell& decoded) noexcept -> bool {
    decoded = {};
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, ptr_array + (idx * 2U), sizeof(raw_off));
    const std::size_t offset =
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
    if (offset < cell_content_offset_ || offset > max_offset) {
      return false;
    }
    const std::byte* const cell = base_page + offset;
    const std::size_t avail = usable_size - offset;
    std::size_t cur = 0U;
    std::size_t payload_size = 0U;
    const auto b0 = std::to_integer<std::uint8_t>(cell[0]);
    if (b0 < 0x80U) {
      payload_size = b0;
      cur = 1U;
    } else if (avail >= 2U && std::to_integer<std::uint8_t>(cell[1]) < 0x80U) {
      payload_size = (static_cast<std::size_t>(b0 & 0x7FU) << 7U) |
                     static_cast<std::size_t>(std::to_integer<std::uint8_t>(cell[1]));
      cur = 2U;
    } else {
      return false;
    }
    if (payload_size > max_local || payload_size < 2U || payload_size > avail - cur) {
      return false;
    }
    const std::byte* const rec = cell + cur;
    const auto hdr = std::to_integer<std::uint8_t>(rec[0]);
    if (hdr >= 0x80U || hdr < 2U || hdr > payload_size) {
      return false;
    }
    std::uint32_t st = 0U;
    const auto s0 = std::to_integer<std::uint8_t>(rec[1]);
    if (s0 < 0x80U) {
      st = s0;
    } else if (hdr >= 3U && std::to_integer<std::uint8_t>(rec[2]) < 0x80U) {
      st = (static_cast<std::uint32_t>(s0 & 0x7FU) << 7U) |
           static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(rec[2]));
    } else {
      return false;
    }
    if (st < 13U || (st & 1U) == 0U) {
      return false;
    }
    const auto text_len = static_cast<std::size_t>((st - 13U) >> 1U);
    if (text_len > payload_size - hdr) {
      return false;
    }
    decoded.text = std::string_view{reinterpret_cast<const char*>(rec + hdr), text_len};
    if (hdr == 3U && s0 < 0x80U) {
      const auto st1 = std::to_integer<std::uint8_t>(rec[2]);
      if (st1 < 10U && ((valid_st_mask >> st1) & 1U) != 0U) {
        const std::uint32_t sz1 = kIntSizes[st1];
        if (3U + text_len + sz1 == payload_size) {
          const std::size_t v1_off = offset + cur + 3U + text_len;
          decoded.int1 =
              sz1 == 0U
                  ? static_cast<std::int64_t>(st1 - 8U)
                  : ((v1_off + 8U <= usable_size)
                         ? DecodeBigEndianSigned64Fast(rec + 3U + text_len, sz1)
                         : DecodeRecordSignedIntFast(ByteView{rec + 3U + text_len, sz1}, st1));
          decoded.has_int1 = true;
        }
      }
    }
    return true;
  };

  DecodedLeafTextCell first_cell{};
  DecodedLeafTextCell last_cell{};
  if (!decode_leaf_text(0U, first_cell) || !decode_leaf_text(cell_count_ - 1U, last_cell)) {
    return false;
  }
  const std::string_view first_sv = first_cell.text;
  const std::string_view last_sv = last_cell.text;
  const int fl_cmp = first_sv.compare(last_sv);
  if ((!descending && fl_cmp > 0) || (descending && fl_cmp < 0)) {
    return false;
  }
  std::size_t plen = 0U;
  const auto max_p = std::min<std::size_t>({first_sv.size(), last_sv.size(), 8U});
  while (plen < max_p && first_sv[plen] == last_sv[plen]) {
    ++plen;
  }
  const auto load_be8 = [](std::string_view sv, std::size_t off) noexcept -> std::uint64_t {
    return LoadBe8TextBytes(sv, off);
  };
  const std::uint64_t prefix_word =
      plen == 0U ? 0U : (load_be8(first_sv, 0U) >> ((8U - plen) * 8U));
  const std::uint64_t w_first = load_be8(first_sv, plen);
  const std::uint64_t w_last = load_be8(last_sv, plen);
  const bool homog_i1 =
      fl_cmp == 0 && first_sv.size() <= 8U && first_cell.has_int1 && last_cell.has_int1;
  bool has_samples = false;
  std::array<std::uint64_t, 7> sample_words{};
  std::array<std::uint16_t, 7> sample_indices{};
  if (!homog_i1 && w_first != w_last && cell_count_ >= 24U && cell_count_ <= 65535U) {
    has_samples = true;
    std::uint64_t prev_w = w_first;
    for (std::size_t k = 0U; k < 7U; ++k) {
      const std::size_t sidx = ((k + 1U) * cell_count_) >> 3U;
      DecodedLeafTextCell sc{};
      if (!decode_leaf_text(sidx, sc) || sc.text.size() < plen) {
        has_samples = false;
        break;
      }
      if (plen != 0U && (load_be8(sc.text, 0U) >> ((8U - plen) * 8U)) != prefix_word) {
        has_samples = false;
        break;
      }
      const std::uint64_t sw = load_be8(sc.text, plen);
      if (!descending ? (sw < prev_w || sw > w_last) : (sw > prev_w || sw < w_last)) {
        has_samples = false;
        break;
      }
      sample_words[k] = sw;
      sample_indices[k] = static_cast<std::uint16_t>(sidx);
      prev_w = sw;
    }
  }
  out = IndexLeafTextBounds{
      .prefix_word = prefix_word,
      .w_first = w_first,
      .w_last = w_last,
      .prefix_len = static_cast<std::uint8_t>(plen),
      .same_text_int64 = homog_i1,
      .has_samples = has_samples,
      .same_text_len = homog_i1 ? static_cast<std::uint16_t>(first_sv.size()) : std::uint16_t{0U},
      .second_first = homog_i1 ? first_cell.int1 : 0,
      .second_last = homog_i1 ? last_cell.int1 : 0,
      .sample_words = sample_words,
      .sample_indices = sample_indices,
  };
  return true;
}

bool BtreePageView::TryBuildIndexTextPivots(bool allow_const_ints, bool descending,
                                            IndexTextPivotBuildResult& out) const noexcept {
  if (is_table() || cell_count_ < 16U) {
    return false;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const bool leaf = type_ == BtreePageType::LeafIndex;
  const std::size_t max_offset = usable_size - (leaf ? 4U : 5U);
  const std::size_t max_local = geometry_.maximum_index_local_payload().value();
  const std::byte* const base_page = page_.data();
  const std::byte* const ptr_array = base_page + cell_pointer_array_offset_;

  const auto decode_text_key = [&](std::size_t idx, std::string_view& sv_out) noexcept -> bool {
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, ptr_array + (idx * 2U), sizeof(raw_off));
    const std::size_t offset =
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
    if (offset < cell_content_offset_ || offset > max_offset) {
      return false;
    }
    const std::byte* const cell = base_page + offset;
    const std::size_t avail = usable_size - offset;
    std::size_t cur = leaf ? 0U : 4U;
    if (!leaf) {
      std::uint32_t raw_child = 0U;
      std::memcpy(&raw_child, cell, sizeof(raw_child));
      const PageNumber child{std::endian::native == std::endian::little ? std::byteswap(raw_child)
                                                                        : raw_child};
      if (!IsValidPageReference(child, geometry_.locking_page().value())) {
        return false;
      }
    }
    if (cur >= avail) {
      return false;
    }
    std::size_t payload_size = 0U;
    const auto b0 = std::to_integer<std::uint8_t>(cell[cur]);
    if (b0 < 0x80U) {
      payload_size = b0;
      ++cur;
    } else if (cur + 1U < avail && std::to_integer<std::uint8_t>(cell[cur + 1U]) < 0x80U) {
      payload_size = (static_cast<std::size_t>(b0 & 0x7FU) << 7U) |
                     static_cast<std::size_t>(std::to_integer<std::uint8_t>(cell[cur + 1U]));
      cur += 2U;
    } else {
      return false;
    }
    if (payload_size > max_local || payload_size < 2U || payload_size > avail - cur) {
      return false;
    }
    if (leaf && cur + payload_size < 4U && 4U > avail) {
      return false;
    }
    const std::byte* const rec = cell + cur;
    const auto hdr = std::to_integer<std::uint8_t>(rec[0]);
    if (hdr >= 0x80U || hdr < 2U || hdr > payload_size) {
      return false;
    }
    std::uint32_t st = 0U;
    const auto s0 = std::to_integer<std::uint8_t>(rec[1]);
    if (s0 < 0x80U) {
      st = s0;
    } else if (hdr >= 3U && std::to_integer<std::uint8_t>(rec[2]) < 0x80U) {
      st = (static_cast<std::uint32_t>(s0 & 0x7FU) << 7U) |
           static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(rec[2]));
    } else {
      return false;
    }
    if (!allow_const_ints && (st == 8U || st == 9U)) {
      return false;
    }
    if (st < 13U || (st & 1U) == 0U) {
      return false;  // Not TEXT -> page contains mixed storage classes.
    }
    const auto text_len = static_cast<std::size_t>((st - 13U) >> 1U);
    if (text_len > payload_size - hdr) {
      return false;
    }
    sv_out = std::string_view{reinterpret_cast<const char*>(rec + hdr), text_len};
    return true;
  };

  std::string_view first_sv{};
  std::string_view last_sv{};
  if (!decode_text_key(0U, first_sv) || !decode_text_key(cell_count_ - 1U, last_sv)) {
    return false;
  }
  const int fl_cmp = first_sv.compare(last_sv);
  if ((!descending && fl_cmp > 0) || (descending && fl_cmp < 0)) {
    return false;
  }

  std::size_t plen = 0U;
  const auto max_p = std::min<std::size_t>({first_sv.size(), last_sv.size(), 8U});
  while (plen < max_p && first_sv[plen] == last_sv[plen]) {
    ++plen;
  }
  const auto load_be8 = [](std::string_view sv, std::size_t off) noexcept -> std::uint64_t {
    return LoadBe8TextBytes(sv, off);
  };

  const std::uint64_t pref_word = plen == 0U ? 0U : (load_be8(first_sv, 0U) >> ((8U - plen) * 8U));
  static constexpr std::array<std::uint8_t, 15> kEytzRank = {8, 4, 12, 2, 6,  10, 14, 1,
                                                             3, 5, 7,  9, 11, 13, 15};
  std::array<std::uint64_t, 15> ordered_words{};
  const auto n = static_cast<std::uint32_t>(cell_count_);
  for (std::size_t j = 0U; j < 15U; ++j) {
    const std::size_t p_idx = (static_cast<std::uint32_t>(kEytzRank[j]) * n) >> 4U;
    std::string_view sv{};
    if (!decode_text_key(p_idx, sv)) {
      return false;
    }
    if (plen > 0U) {
      if (sv.size() < plen) {
        return false;
      }
      const std::uint64_t sp = load_be8(sv, 0U) >> ((8U - plen) * 8U);
      if (sp != pref_word) {
        return false;
      }
    }
    const std::uint64_t w = load_be8(sv, plen);
    out.pivots[j] = std::bit_cast<std::int64_t>(w);
    ordered_words[kEytzRank[j] - 1U] = w;
  }
  for (std::size_t i = 1U; i < 15U; ++i) {
    if (!descending ? (ordered_words[i] < ordered_words[i - 1U])
                    : (ordered_words[i] > ordered_words[i - 1U])) {
      return false;
    }
  }
  // If all 15 pivot slices are identical (e.g. >16-byte shared prefix), skip Eytzinger overhead.
  if (ordered_words[0] == ordered_words[14]) {
    return false;
  }
  out.prefix_len = static_cast<std::uint8_t>(plen);
  out.prefix_word = pref_word;
  return true;
}

bool BtreePageView::TrySearchIndexInt64(IndexInt64ProbeOptions options,
                                        BtreePageSearchResult& result) const noexcept {
  if (is_table()) {
    return false;
  }
  if (cell_count_ == 0U) {
    result = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
    return true;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const bool leaf = type_ == BtreePageType::LeafIndex;
  const IndexCellDecodeContext ctx{
      .page = page_,
      .ptr_array = cell_pointer_array_offset_,
      .cell_count = cell_count_,
      .cell_content_offset = cell_content_offset_,
      .max_offset = usable_size - (leaf ? 4U : 5U),
      .usable_size = usable_size,
      .max_local = geometry_.maximum_index_local_payload().value(),
      .locking_page = geometry_.locking_page().value(),
      .leaf = leaf,
      .allow_const_ints = options.allow_const_ints,
  };

  if (options.prefix_bias != 0) {
    return TrySearchIndexInt64Range(options, 0U, static_cast<std::uint32_t>(cell_count_), result);
  }

  std::size_t lower = 0U;
  std::size_t upper = cell_count_;
  std::size_t index = 0U;
  int comparison = 0;
  std::uint64_t probes = 0U;
  while (lower < upper) {
    index = lower + (upper - lower - 1U) / 2U;
    std::int64_t lv = 0;
    if (!TryDecodeIndexCellInt64(ctx, index, lv)) {
      return false;
    }
    ++probes;
    int cmp = 0;
    if (lv < options.target) {
      cmp = options.descending ? 1 : -1;
    } else if (lv > options.target) {
      cmp = options.descending ? -1 : 1;
    } else {
      cmp = options.prefix_bias;
    }
    if (cmp < 0) {
      lower = index + 1U;
      comparison = -1;
    } else if (cmp > 0) {
      upper = index;
      comparison = 1;
    } else {
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, probes);
      for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
        MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
      }
      result =
          BtreePageSearchResult{.cell_index = index, .insertion_index = index, .comparison = 0};
      return true;
    }
  }
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, probes);
  for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
    MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
  }
  result = BtreePageSearchResult{
      .cell_index = index, .insertion_index = lower, .comparison = comparison};
  return true;
}

bool BtreePageView::TrySearchIndexInt64Range(IndexInt64ProbeOptions options, std::uint32_t lo,
                                             std::uint32_t hi,
                                             BtreePageSearchResult& result) const noexcept {
  if (is_table() || options.prefix_bias == 0 || lo > hi || hi > cell_count_) {
    return false;
  }
  if (cell_count_ == 0U) {
    result = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
    return true;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const bool leaf = type_ == BtreePageType::LeafIndex;
  const IndexCellDecodeContext ctx{
      .page = page_,
      .ptr_array = cell_pointer_array_offset_,
      .cell_count = cell_count_,
      .cell_content_offset = cell_content_offset_,
      .max_offset = usable_size - (leaf ? 4U : 5U),
      .usable_size = usable_size,
      .max_local = geometry_.maximum_index_local_payload().value(),
      .locking_page = geometry_.locking_page().value(),
      .leaf = leaf,
      .allow_const_ints = options.allow_const_ints,
  };
  const IndexSearchRange range{.lo = lo, .hi = hi};
  if (!options.descending && options.prefix_bias > 0) [[likely]] {
    return leaf ? TrySearchIndexInt64Biased<true, false, true>(ctx, options.target, range, result)
                : TrySearchIndexInt64Biased<false, false, true>(ctx, options.target, range, result);
  }
  return TrySearchIndexInt64RangeRare(ctx, options, range, result);
}

bool BtreePageView::TryBuildIndexInt64Pivots(
    bool allow_const_ints, bool descending, std::span<std::int64_t, 15> pivots_out) const noexcept {
  if (is_table() || cell_count_ < 16U) {
    return false;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const bool leaf = type_ == BtreePageType::LeafIndex;
  const IndexCellDecodeContext ctx{
      .page = page_,
      .ptr_array = cell_pointer_array_offset_,
      .cell_count = cell_count_,
      .cell_content_offset = cell_content_offset_,
      .max_offset = usable_size - (leaf ? 4U : 5U),
      .usable_size = usable_size,
      .max_local = geometry_.maximum_index_local_payload().value(),
      .locking_page = geometry_.locking_page().value(),
      .leaf = leaf,
      .allow_const_ints = allow_const_ints,
  };
  const IndexCellFastParams fp{
      .page_data = ctx.page.data(),
      .ptr_base = ctx.page.data() + ctx.ptr_array,
      .content_off = static_cast<std::uint32_t>(ctx.cell_content_offset),
      .max_off = static_cast<std::uint32_t>(ctx.max_offset),
      .usable_size = static_cast<std::uint32_t>(ctx.usable_size),
      .max_local = static_cast<std::uint32_t>(ctx.max_local),
      .locking_page = ctx.locking_page,
  };
  const auto n = static_cast<std::uint32_t>(cell_count_);

  std::array<std::int64_t, 15> sorted{};
  for (std::uint32_t s = 0U; s < 15U; ++s) {
    const std::uint32_t idx = ((s + 1U) * n) >> 4U;
    const bool ok = leaf ? DecodeIndexInt64CellFast<true>(ctx, fp, idx, sorted[s])
                         : DecodeIndexInt64CellFast<false>(ctx, fp, idx, sorted[s]);
    if (!ok) {
      return false;
    }
  }
  for (std::size_t s = 1U; s < 15U; ++s) {
    if (!descending ? (sorted[s] < sorted[s - 1U]) : (sorted[s] > sorted[s - 1U])) {
      return false;
    }
  }
  static constexpr std::array<std::uint8_t, 15> kEytzingerOrder{7U, 3U, 11U, 1U, 5U,  9U,  13U, 0U,
                                                                2U, 4U, 6U,  8U, 10U, 12U, 14U};
  for (std::size_t j = 0U; j < 15U; ++j) {
    pivots_out[j] = sorted[kEytzingerOrder[j]];
  }
  return true;
}

bool BtreePageView::TryCompareIndexCellInt64(std::size_t index, IndexInt64ProbeOptions options,
                                             int& cmp_out) const noexcept {
  if (is_table() || index >= cell_count_) {
    return false;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const bool leaf = type_ == BtreePageType::LeafIndex;
  const IndexCellDecodeContext ctx{
      .page = page_,
      .ptr_array = cell_pointer_array_offset_,
      .cell_count = cell_count_,
      .cell_content_offset = cell_content_offset_,
      .max_offset = usable_size - (leaf ? 4U : 5U),
      .usable_size = usable_size,
      .max_local = geometry_.maximum_index_local_payload().value(),
      .locking_page = geometry_.locking_page().value(),
      .leaf = leaf,
      .allow_const_ints = options.allow_const_ints,
  };
  std::int64_t lv = 0;
  if (!TryDecodeIndexCellInt64(ctx, index, lv)) {
    return false;
  }
  MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
  int cmp = lv < options.target ? -1 : (lv > options.target ? 1 : 0);
  if (options.descending) {
    cmp = -cmp;
  }
  cmp_out = cmp;
  return true;
}

}  // namespace modern_sqlite
