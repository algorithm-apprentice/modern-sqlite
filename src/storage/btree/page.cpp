#include "modern_sqlite/storage/btree/page.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"

namespace modern_sqlite {
namespace {

constexpr std::size_t kMinimumPageSize = 512;
constexpr std::size_t kMaximumPageSize = 65536;
constexpr std::size_t kMinimumUsableSize = 480;
constexpr std::size_t kMaximumReservedBytes = 255;
constexpr std::uint32_t kMaximumPageNumber = 0xfffffffeU;
constexpr std::uint64_t kPendingByte = 0x40000000ULL;
constexpr std::uint64_t kMaximumPayloadSize = 0x7fffffffULL;

[[nodiscard]] Error OutOfRange(std::string_view message) noexcept {
  return Error::OutOfRange(message);
}

[[nodiscard]] std::uint16_t Load16(ByteView bytes, std::size_t offset) noexcept {
  return LoadBigEndian<std::uint16_t>(std::span<const std::byte, sizeof(std::uint16_t)>{
      bytes.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint16_t)});
}

[[nodiscard]] std::uint32_t Load32(ByteView bytes, std::size_t offset) noexcept {
  return LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint32_t)});
}

[[nodiscard]] bool IsValidPageReference(PageNumber page_number,
                                        BtreePageGeometry geometry) noexcept {
  return page_number.value() != 0 && page_number.value() <= kMaximumPageNumber &&
         page_number != geometry.locking_page();
}

[[nodiscard]] Result<std::optional<PageNumber>> DecodeOptionalPageReference(
    std::uint32_t raw_page_number, BtreePageGeometry geometry, std::string_view message) {
  if (raw_page_number == 0) {
    return std::optional<PageNumber>{};
  }
  const PageNumber page_number{raw_page_number};
  if (!IsValidPageReference(page_number, geometry)) {
    return std::unexpected(Error::Corruption(message));
  }
  return std::optional<PageNumber>{page_number};
}

[[nodiscard]] Result<PageNumber> DecodeRequiredPageReference(std::uint32_t raw_page_number,
                                                             BtreePageGeometry geometry,
                                                             std::string_view message) {
  const PageNumber page_number{raw_page_number};
  if (!IsValidPageReference(page_number, geometry)) {
    return std::unexpected(Error::Corruption(message));
  }
  return page_number;
}

[[nodiscard]] std::size_t LocalPayloadSize(BtreePageGeometry geometry, BtreePageType type,
                                           std::size_t payload_size) noexcept {
  const std::size_t maximum = type == BtreePageType::LeafTable
                                  ? geometry.maximum_table_leaf_local_payload().value()
                                  : geometry.maximum_index_local_payload().value();
  if (payload_size <= maximum) {
    return payload_size;
  }

  const std::size_t minimum = geometry.minimum_local_payload().value();
  const std::size_t candidate =
      minimum + ((payload_size - minimum) % geometry.overflow_payload_capacity().value());
  return candidate <= maximum ? candidate : minimum;
}

[[nodiscard]] Result<BtreePageType> DecodePageType(std::byte value) {
  switch (std::to_integer<std::uint8_t>(value)) {
    case static_cast<std::uint8_t>(BtreePageType::InteriorIndex):
      return BtreePageType::InteriorIndex;
    case static_cast<std::uint8_t>(BtreePageType::InteriorTable):
      return BtreePageType::InteriorTable;
    case static_cast<std::uint8_t>(BtreePageType::LeafIndex):
      return BtreePageType::LeafIndex;
    case static_cast<std::uint8_t>(BtreePageType::LeafTable):
      return BtreePageType::LeafTable;
    default:
      return std::unexpected(Error::Corruption("B-tree page has an invalid type"));
  }
}

}  // namespace

Result<BtreePageGeometry> BtreePageGeometry::Create(ByteCount page_size, ByteCount usable_size) {
  const std::size_t page_size_value = page_size.value();
  const std::size_t usable_size_value = usable_size.value();
  if (page_size_value < kMinimumPageSize || page_size_value > kMaximumPageSize ||
      !std::has_single_bit(page_size_value)) {
    return std::unexpected(
        Error::Misuse("B-tree page size must be a power of two from 512 through 65536"));
  }
  if (usable_size_value < kMinimumUsableSize || usable_size_value > page_size_value) {
    return std::unexpected(
        Error::Misuse("B-tree usable size must be between 480 and the page size"));
  }
  if (page_size_value - usable_size_value > kMaximumReservedBytes) {
    return std::unexpected(
        Error::Misuse("B-tree reserved region must fit the one-byte database-header field"));
  }

  const std::size_t minimum_local_payload = ((usable_size_value - 12U) * 32U / 255U) - 23U;
  const std::size_t maximum_index_local_payload = ((usable_size_value - 12U) * 64U / 255U) - 23U;
  const std::size_t maximum_table_leaf_local_payload = usable_size_value - 35U;
  const std::size_t overflow_payload_capacity = usable_size_value - 4U;
  const std::uint64_t locking_page =
      kPendingByte / static_cast<std::uint64_t>(page_size_value) + 1U;
  if (locking_page > kMaximumPageNumber) {
    return std::unexpected(Error::Misuse("B-tree locking page exceeds the page-number range"));
  }

  return BtreePageGeometry{
      page_size,
      usable_size,
      ByteCount{minimum_local_payload},
      ByteCount{maximum_index_local_payload},
      ByteCount{maximum_table_leaf_local_payload},
      ByteCount{overflow_payload_capacity},
      PageNumber{static_cast<std::uint32_t>(locking_page)},
  };
}

std::optional<BtreeFreeblock> BtreeFreeblockCursor::Next() noexcept {
  if (next_offset_ == 0) {
    return std::nullopt;
  }
  const std::uint16_t current_offset = next_offset_;
  next_offset_ = Load16(page_, current_offset);
  return BtreeFreeblock{
      .offset = ByteCount{current_offset},
      .size = ByteCount{Load16(page_, static_cast<std::size_t>(current_offset) + 2U)},
  };
}

Result<BtreePageView> BtreePageView::Parse(ByteView page, PageNumber page_number,
                                           BtreePageGeometry geometry) {
  MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::PageHeaderParse);
  if (page.size() != geometry.page_size().value()) {
    return std::unexpected(Error::Misuse("B-tree page buffer must match the configured page size"));
  }
  if (page_number.value() == 0) {
    return std::unexpected(Error::Misuse("B-tree page zero is invalid"));
  }
  if (!IsValidPageReference(page_number, geometry)) {
    return std::unexpected(Error::Corruption("B-tree page number is reserved or out of range"));
  }

  const std::size_t header_offset = page_number == PageNumber{1} ? 100U : 0U;
  auto decoded_type = DecodePageType(page[header_offset]);
  if (!decoded_type.has_value()) {
    return std::unexpected(std::move(decoded_type.error()));
  }
  const BtreePageType type = *decoded_type;
  const bool is_leaf = type == BtreePageType::LeafIndex || type == BtreePageType::LeafTable;
  const bool is_table = type == BtreePageType::InteriorTable || type == BtreePageType::LeafTable;
  if (page_number == PageNumber{1} && !is_table) {
    return std::unexpected(Error::Corruption("database page one must contain a table B-tree"));
  }

  const std::size_t header_size = is_leaf ? 8U : 12U;
  const std::size_t usable_size = geometry.usable_size().value();
  if (header_offset + header_size > usable_size) {
    return std::unexpected(Error::Corruption("B-tree page header exceeds the usable region"));
  }

  const std::size_t cell_count = Load16(page, header_offset + 3U);
  const std::size_t maximum_cell_count = (geometry.page_size().value() - 8U) / 6U;
  if (cell_count > maximum_cell_count) {
    return std::unexpected(Error::Corruption("B-tree page cell count exceeds SQLite's limit"));
  }

  const std::uint16_t raw_content_offset = Load16(page, header_offset + 5U);
  const std::size_t cell_content_offset = raw_content_offset == 0 ? 65536U : raw_content_offset;
  const std::size_t cell_pointer_array_offset = header_offset + header_size;
  const std::size_t cell_pointer_array_end = cell_pointer_array_offset + cell_count * 2U;
  if (cell_content_offset > usable_size || cell_pointer_array_end > cell_content_offset) {
    return std::unexpected(
        Error::Corruption("B-tree cell pointer array crosses the cell content area"));
  }
  if (cell_count == 0 && cell_content_offset != usable_size) {
    return std::unexpected(
        Error::Corruption("empty B-tree page has an invalid cell content offset"));
  }

  const auto fragmented_free_bytes = std::to_integer<std::uint8_t>(page[header_offset + 7U]);
  if (fragmented_free_bytes > 60U) {
    return std::unexpected(Error::Corruption("B-tree page has too many fragmented free bytes"));
  }

  std::optional<PageNumber> rightmost_child;
  if (!is_leaf) {
    auto decoded_child =
        DecodeRequiredPageReference(Load32(page, header_offset + 8U), geometry,
                                    "B-tree interior page has an invalid rightmost child");
    if (!decoded_child.has_value()) {
      return std::unexpected(std::move(decoded_child.error()));
    }
    rightmost_child = *decoded_child;
  }

  return BtreePageView{
      page,
      page_number,
      geometry,
      type,
      cell_pointer_array_offset,
      cell_count,
      cell_content_offset,
      Load16(page, header_offset + 1U),
      fragmented_free_bytes,
      rightmost_child,
  };
}

namespace {

struct RowidSearchContext {
  ByteView page;
  BtreePageGeometry geometry;
  std::size_t ptr_array = 0;
  std::size_t cell_count = 0;
  std::size_t cell_content_offset = 0;
};

struct RowidCellDecodeParams {
  const std::byte* page_data = nullptr;
  const std::byte* ptr_base = nullptr;
  std::size_t cell_content_offset = 0;
  std::size_t usable_size = 0;
  std::size_t max_offset = 0;
  std::uint32_t locking_page = 0;
};

template <bool kLeaf>
[[nodiscard]] inline bool DecodeRowidCellKey(const RowidCellDecodeParams& p, std::size_t idx,
                                             std::int64_t& key_out) noexcept {
  std::uint16_t raw_off = 0U;
  std::memcpy(&raw_off, p.ptr_base + (idx * 2U), sizeof(raw_off));
  const std::size_t offset =
      std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
  if (offset < p.cell_content_offset || offset > p.max_offset) [[unlikely]] {
    return false;
  }
  const std::byte* const cell_ptr = p.page_data + offset;
  const std::size_t cell_avail = p.usable_size - offset;
  std::size_t cursor = 0U;
  if constexpr (!kLeaf) {
    std::uint32_t raw_child = 0U;
    std::memcpy(&raw_child, cell_ptr, sizeof(raw_child));
    const std::uint32_t child =
        std::endian::native == std::endian::little ? std::byteswap(raw_child) : raw_child;
    if (child == 0U || child > kMaximumPageNumber || child == p.locking_page) [[unlikely]] {
      return false;
    }
    cursor = 4U;
  } else {
    const auto p0 = std::to_integer<std::uint8_t>(cell_ptr[0]);
    if (p0 < 0x80U) [[likely]] {
      cursor = 1U;
    } else if (cell_avail >= 2U && std::to_integer<std::uint8_t>(cell_ptr[1]) < 0x80U) {
      cursor = 2U;
    } else {
      return false;
    }
  }
  if (cursor >= cell_avail) [[unlikely]] {
    return false;
  }
  const std::byte* const rp = cell_ptr + cursor;
  const std::size_t ravail = cell_avail - cursor;
  const auto r0 = std::to_integer<std::uint8_t>(rp[0]);
  if (r0 < 0x80U) {
    key_out = static_cast<std::int64_t>(r0);
    return true;
  }
  if (ravail >= 2U && std::to_integer<std::uint8_t>(rp[1]) < 0x80U) {
    key_out =
        static_cast<std::int64_t>((static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) |
                                  static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[1])));
    return true;
  }
  if (ravail >= 3U && std::to_integer<std::uint8_t>(rp[2]) < 0x80U) {
    key_out = static_cast<std::int64_t>(
        (static_cast<std::uint64_t>(r0 & 0x7FU) << 14U) |
        (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[1]) & 0x7FU) << 7U) |
        static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[2])));
    return true;
  }
  return false;
}

template <bool kLeaf>
[[nodiscard]] bool TrySearchRowidFast(const RowidSearchContext& ctx, std::int64_t rowid,
                                      BtreePageSearchResult& out) noexcept {
  const std::size_t usable_size = ctx.geometry.usable_size().value();
  const RowidCellDecodeParams dp{
      .page_data = ctx.page.data(),
      .ptr_base = ctx.page.data() + ctx.ptr_array,
      .cell_content_offset = ctx.cell_content_offset,
      .usable_size = usable_size,
      .max_offset = usable_size - (kLeaf ? 4U : 5U),
      .locking_page = ctx.geometry.locking_page().value(),
  };

  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) {
    const std::size_t n = ctx.cell_count;
    if constexpr (!kLeaf) {
      if (n >= 4U) [[likely]] {
        // Interior table pages hold separator keys where exact matches are rare; tight branchless
        // lower-bound binary search avoids FP division and branch mispredictions.
        std::size_t base = 0U;
        std::size_t len = n;
        std::int64_t ge_key = 0;
        while (len > 0U) {
          const std::size_t half = len >> 1U;
          const std::size_t mid = base + half;
          std::int64_t key = 0;
          if (!DecodeRowidCellKey<false>(dp, mid, key)) {
            return false;
          }
          const bool lt = key < rowid;
          if (!lt) {
            ge_key = key;
          }
          base = lt ? (mid + 1U) : base;
          len = lt ? (len - half - 1U) : half;
        }
        if (base < n) {
          out = BtreePageSearchResult{
              .cell_index = base,
              .insertion_index = base,
              .comparison = (ge_key == rowid) ? 0 : 1,
          };
        } else {
          out = BtreePageSearchResult{
              .cell_index = n - 1U,
              .insertion_index = n,
              .comparison = -1,
          };
        }
        return true;
      }
    } else if (n >= 4U) [[likely]] {
      std::int64_t k_first = 0;
      std::int64_t k_last = 0;
      if (!DecodeRowidCellKey<kLeaf>(dp, 0U, k_first) ||
          !DecodeRowidCellKey<kLeaf>(dp, n - 1U, k_last)) {
        return false;
      }
      if (rowid <= k_first) {
        out = BtreePageSearchResult{
            .cell_index = 0U,
            .insertion_index = 0U,
            .comparison = (rowid == k_first) ? 0 : 1,
        };
        return true;
      }
      if (rowid >= k_last) {
        out = BtreePageSearchResult{
            .cell_index = n - 1U,
            .insertion_index = (rowid == k_last) ? (n - 1U) : n,
            .comparison = (rowid == k_last) ? 0 : -1,
        };
        return true;
      }
      if (k_last > k_first) [[likely]] {
        const std::uint64_t span =
            static_cast<std::uint64_t>(k_last) - static_cast<std::uint64_t>(k_first);
        const std::uint64_t delta =
            static_cast<std::uint64_t>(rowid) - static_cast<std::uint64_t>(k_first);
        if constexpr (kLeaf) {
          if (span == static_cast<std::uint64_t>(n - 1U)) [[likely]] {
            const auto exact = static_cast<std::size_t>(delta);
            std::int64_t ekey = 0;
            if (!DecodeRowidCellKey<true>(dp, exact, ekey)) {
              return false;
            }
            if (ekey == rowid) [[likely]] {
              out = BtreePageSearchResult{
                  .cell_index = exact, .insertion_index = exact, .comparison = 0};
              return true;
            }
          }
        }
        const std::size_t lo = 1U;
        std::size_t hi = n - 1U;
        std::size_t approx = 1U;
        if (span <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            [[likely]] {
          const auto f_delta = static_cast<double>(static_cast<std::int64_t>(delta));
          const auto f_span = static_cast<double>(static_cast<std::int64_t>(span));
          const auto f_n = static_cast<double>(static_cast<std::int32_t>(n - 1U));
          approx = static_cast<std::size_t>(static_cast<std::int32_t>((f_delta * f_n) / f_span));
        } else {
          approx =
              static_cast<std::size_t>((static_cast<double>(delta) * static_cast<double>(n - 1U)) /
                                       static_cast<double>(span));
        }
        const std::size_t guess = std::clamp<std::size_t>(approx, 1U, n - 2U);

        // Single-site interpolation + 1-step neighbor probe + branchless binary search.
        std::size_t probe = guess;
        std::int32_t phase = 0;  // 0 = guess, 1 = neighbor +1, -1 = neighbor -1, 2 = binsearch
        std::size_t base = lo;
        std::size_t len = hi - lo;
        while (true) {
          std::int64_t key = 0;
          if (!DecodeRowidCellKey<kLeaf>(dp, probe, key)) {
            return false;
          }
          if (phase == 0) {
            if (key == rowid) [[likely]] {
              out = BtreePageSearchResult{
                  .cell_index = probe, .insertion_index = probe, .comparison = 0};
              return true;
            }
            if (key < rowid) {
              if (probe + 1U >= n - 1U) {
                out = BtreePageSearchResult{
                    .cell_index = n - 1U, .insertion_index = n - 1U, .comparison = 1};
                return true;
              }
              phase = 1;
              ++probe;
            } else {
              if (probe <= 1U) {
                out =
                    BtreePageSearchResult{.cell_index = 1U, .insertion_index = 1U, .comparison = 1};
                return true;
              }
              phase = -1;
              --probe;
            }
            continue;
          }
          if (phase == 1) {
            if (key >= rowid) [[likely]] {
              out = BtreePageSearchResult{
                  .cell_index = probe,
                  .insertion_index = probe,
                  .comparison = (key == rowid) ? 0 : 1,
              };
              return true;
            }
            base = probe + 1U;
            len = (n - 1U) - base;
            if (len == 0U) {
              out = BtreePageSearchResult{
                  .cell_index = n - 1U, .insertion_index = n - 1U, .comparison = 1};
              return true;
            }
            phase = 2;
            probe = base + (len >> 1U);
            continue;
          }
          if (phase == -1) {
            if (key <= rowid) [[likely]] {
              const std::size_t hit = (key == rowid) ? probe : (probe + 1U);
              out = BtreePageSearchResult{
                  .cell_index = hit,
                  .insertion_index = hit,
                  .comparison = (key == rowid) ? 0 : 1,
              };
              return true;
            }
            hi = probe;
            base = 1U;
            len = hi - 1U;
            if (len == 0U) {
              out = BtreePageSearchResult{.cell_index = hi, .insertion_index = hi, .comparison = 1};
              return true;
            }
            phase = 2;
            probe = base + (len >> 1U);
            continue;
          }
          // Phase 2: tight branchless binary search on [base, base + len).
          if (key == rowid) {
            out = BtreePageSearchResult{
                .cell_index = probe, .insertion_index = probe, .comparison = 0};
            return true;
          }
          const std::size_t half = len >> 1U;
          const bool lt = key < rowid;
          base = lt ? (probe + 1U) : base;
          len = lt ? (len - half - 1U) : half;
          if (len == 0U) {
            out =
                BtreePageSearchResult{.cell_index = base, .insertion_index = base, .comparison = 1};
            return true;
          }
          probe = base + (len >> 1U);
        }
      }
    }
  }

  std::int32_t lower = 0;
  std::int32_t upper = static_cast<std::int32_t>(ctx.cell_count) - 1;
  auto index = static_cast<std::int32_t>(static_cast<std::uint32_t>(upper) >> 1U);
  std::uint64_t probes = 0U;
  while (true) {
    const auto idx = static_cast<std::size_t>(index);
    std::int64_t key = 0;
    if (!DecodeRowidCellKey<kLeaf>(dp, idx, key)) {
      return false;
    }
    ++probes;
    if (key == rowid) {
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, probes);
      for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
        MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
      }
      out = BtreePageSearchResult{
          .cell_index = idx,
          .insertion_index = idx,
          .comparison = 0,
      };
      return true;
    }
    const bool lt = key < rowid;
    lower = lt ? (index + 1) : lower;
    upper = lt ? upper : (index - 1);
    if (lower > upper) {
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, probes);
      for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
        MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
      }
      out = BtreePageSearchResult{
          .cell_index = idx,
          .insertion_index = static_cast<std::size_t>(lower),
          .comparison = lt ? -1 : 1,
      };
      return true;
    }
    index = static_cast<std::int32_t>(static_cast<std::uint32_t>(lower + upper) >> 1U);
  }
}

template <bool kLeaf>
[[nodiscard]] Result<BtreePageSearchResult> SearchRowidSlow(const RowidSearchContext& ctx,
                                                            std::int64_t rowid) {
  const std::size_t usable_size = ctx.geometry.usable_size().value();
  const std::size_t max_offset = usable_size - (kLeaf ? 4U : 5U);
  const std::byte* const page_data = ctx.page.data();
  const std::byte* const ptr_base = page_data + ctx.ptr_array;
  std::int32_t lower = 0;
  std::int32_t upper = static_cast<std::int32_t>(ctx.cell_count) - 1;
  std::int32_t index = upper / 2;
  while (true) {
    MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
    const auto idx = static_cast<std::size_t>(index);
    const std::size_t offset =
        (static_cast<std::size_t>(std::to_integer<std::uint8_t>(ptr_base[idx * 2U])) << 8U) |
        static_cast<std::size_t>(std::to_integer<std::uint8_t>(ptr_base[idx * 2U + 1U]));
    if (offset < ctx.cell_content_offset || offset > max_offset) {
      return std::unexpected(Error::Corruption("B-tree cell offset is outside the content area"));
    }
    const std::byte* const cell_ptr = page_data + offset;
    const std::size_t cell_avail = usable_size - offset;
    std::size_t cursor = 0U;
    if constexpr (!kLeaf) {
      const PageNumber child{Load32(ByteView{cell_ptr, cell_avail}, 0U)};
      if (!IsValidPageReference(child, ctx.geometry)) {
        return std::unexpected(Error::Corruption("B-tree interior cell has an invalid left child"));
      }
      cursor = 4U;
    } else {
      const auto p0 = std::to_integer<std::uint8_t>(cell_ptr[0]);
      if (p0 < 0x80U) {
        cursor = 1U;
      } else {
        const auto decoded_payload = DecodeSqliteVarintFast(ByteView{cell_ptr, cell_avail});
        if (!decoded_payload.has_value()) {
          return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
        }
        if (decoded_payload->value > kMaximumPayloadSize) {
          return std::unexpected(
              Error::Corruption("B-tree cell payload size exceeds SQLite's limit"));
        }
        cursor = decoded_payload->bytes_consumed.value();
      }
    }
    if (cursor >= cell_avail) {
      return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
    }
    std::int64_t key = 0;
    const auto r0 = std::to_integer<std::uint8_t>(cell_ptr[cursor]);
    if (r0 < 0x80U) {
      key = static_cast<std::int64_t>(r0);
    } else if (cursor + 1U < cell_avail &&
               std::to_integer<std::uint8_t>(cell_ptr[cursor + 1U]) < 0x80U) {
      key = static_cast<std::int64_t>(
          ((static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) |
           static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(cell_ptr[cursor + 1U]))));
    } else if (cursor + 2U < cell_avail &&
               std::to_integer<std::uint8_t>(cell_ptr[cursor + 2U]) < 0x80U) {
      key = static_cast<std::int64_t>(
          ((static_cast<std::uint64_t>(r0 & 0x7FU) << 14U) |
           (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(cell_ptr[cursor + 1U]) & 0x7FU)
            << 7U) |
           static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(cell_ptr[cursor + 2U]))));
    } else {
      const auto decoded_rowid =
          DecodeSqliteVarintFast(ByteView{cell_ptr + cursor, cell_avail - cursor});
      if (!decoded_rowid.has_value()) {
        return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
      }
      key = std::bit_cast<std::int64_t>(decoded_rowid->value);
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::BtreeComparisons, 1);
    if (key == rowid) {
      return BtreePageSearchResult{
          .cell_index = idx,
          .insertion_index = idx,
          .comparison = 0,
      };
    }
    const bool lt = key < rowid;
    lower = lt ? (index + 1) : lower;
    upper = lt ? upper : (index - 1);
    if (lower > upper) {
      return BtreePageSearchResult{
          .cell_index = idx,
          .insertion_index = static_cast<std::size_t>(lower),
          .comparison = lt ? -1 : 1,
      };
    }
    index = (lower + upper) / 2;
  }
}

}  // namespace

Result<BtreePageSearchResult> BtreePageView::SearchRowid(std::int64_t rowid) const {
  if (!is_table()) {
    return std::unexpected(Error::Misuse("rowid search requires a table B-tree page"));
  }
  if (cell_count_ == 0U) {
    return BtreePageSearchResult{.cell_index = 0, .insertion_index = 0, .comparison = -1};
  }
  const RowidSearchContext ctx{
      .page = page_,
      .geometry = geometry_,
      .ptr_array = cell_pointer_array_offset_,
      .cell_count = cell_count_,
      .cell_content_offset = cell_content_offset_,
  };
  BtreePageSearchResult fast{};
  if (type_ == BtreePageType::LeafTable) {
    if (TrySearchRowidFast<true>(ctx, rowid, fast)) {
      return fast;
    }
    return SearchRowidSlow<true>(ctx, rowid);
  }
  if (TrySearchRowidFast<false>(ctx, rowid, fast)) {
    return fast;
  }
  return SearchRowidSlow<false>(ctx, rowid);
}

bool BtreePageView::TrySearchRowid(std::int64_t rowid,
                                   BtreePageSearchResult& result) const noexcept {
  if (!is_table() || cell_count_ == 0U) {
    return false;
  }
  const RowidSearchContext ctx{
      .page = page_,
      .geometry = geometry_,
      .ptr_array = cell_pointer_array_offset_,
      .cell_count = cell_count_,
      .cell_content_offset = cell_content_offset_,
  };
  if (type_ == BtreePageType::LeafTable) {
    return TrySearchRowidFast<true>(ctx, rowid, result);
  }
  return TrySearchRowidFast<false>(ctx, rowid, result);
}

bool BtreePageView::TryBuildTableLeafBounds(TableLeafRowidBounds& bounds_out) const noexcept {
  if (type_ != BtreePageType::LeafTable || cell_count_ < 4U) {
    return false;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const RowidCellDecodeParams dp{
      .page_data = page_.data(),
      .ptr_base = page_.data() + cell_pointer_array_offset_,
      .cell_content_offset = cell_content_offset_,
      .usable_size = usable_size,
      .max_offset = usable_size - 4U,
      .locking_page = geometry_.locking_page().value(),
  };
  std::int64_t k_first = 0;
  std::int64_t k_last = 0;
  if (!DecodeRowidCellKey<true>(dp, 0U, k_first) ||
      !DecodeRowidCellKey<true>(dp, cell_count_ - 1U, k_last) || k_last < k_first) {
    return false;
  }
  const std::uint64_t span =
      static_cast<std::uint64_t>(k_last) - static_cast<std::uint64_t>(k_first);
  bounds_out = TableLeafRowidBounds{
      .k_first = k_first,
      .k_last = k_last,
      .dense = (span == static_cast<std::uint64_t>(cell_count_ - 1U)),
  };
  return true;
}

bool BtreePageView::TryPeekLeafRowidWithBounds(std::int64_t rowid, TableLeafRowidBounds bounds,
                                               bool& found_out,
                                               ByteView& local_payload_out) const noexcept {
  if (type_ != BtreePageType::LeafTable || cell_count_ < 4U) {
    return false;
  }
  if (rowid < bounds.k_first || rowid > bounds.k_last) {
    found_out = false;
    local_payload_out = {};
    return true;
  }
  if (bounds.dense) [[likely]] {
    const auto exact = static_cast<std::size_t>(static_cast<std::uint64_t>(rowid) -
                                                static_cast<std::uint64_t>(bounds.k_first));
    std::int64_t ekey = 0;
    if (TryDecodeTableLeafLocalCellFast(exact, local_payload_out, ekey) && ekey == rowid)
        [[likely]] {
      found_out = true;
      return true;
    }
    return false;
  }
  if (rowid == bounds.k_first) {
    std::int64_t ekey = 0;
    if (TryDecodeTableLeafLocalCellFast(0U, local_payload_out, ekey) && ekey == rowid) {
      found_out = true;
      return true;
    }
    return false;
  }
  if (rowid == bounds.k_last) {
    std::int64_t ekey = 0;
    if (TryDecodeTableLeafLocalCellFast(cell_count_ - 1U, local_payload_out, ekey) &&
        ekey == rowid) {
      found_out = true;
      return true;
    }
    return false;
  }
  const std::size_t n = cell_count_;
  const std::size_t usable_size = geometry_.usable_size().value();
  const RowidCellDecodeParams dp{
      .page_data = page_.data(),
      .ptr_base = page_.data() + cell_pointer_array_offset_,
      .cell_content_offset = cell_content_offset_,
      .usable_size = usable_size,
      .max_offset = usable_size - 4U,
      .locking_page = geometry_.locking_page().value(),
  };
  const std::uint64_t span =
      static_cast<std::uint64_t>(bounds.k_last) - static_cast<std::uint64_t>(bounds.k_first);
  const std::uint64_t delta =
      static_cast<std::uint64_t>(rowid) - static_cast<std::uint64_t>(bounds.k_first);
  std::size_t approx = 1U;
  if (span <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) [[likely]] {
    const auto f_delta = static_cast<double>(static_cast<std::int64_t>(delta));
    const auto f_span = static_cast<double>(static_cast<std::int64_t>(span));
    const auto f_n = static_cast<double>(static_cast<std::int32_t>(n - 1U));
    approx = static_cast<std::size_t>(static_cast<std::int32_t>((f_delta * f_n) / f_span));
  } else {
    approx = static_cast<std::size_t>((static_cast<double>(delta) * static_cast<double>(n - 1U)) /
                                      static_cast<double>(span));
  }
  std::size_t probe = std::clamp<std::size_t>(approx, 1U, n - 2U);
  std::int64_t key = 0;
  if (!DecodeRowidCellKey<true>(dp, probe, key)) {
    return false;
  }
  if (key == rowid) [[likely]] {
    if (TryDecodeLeafLocalCell(probe, local_payload_out)) {
      found_out = true;
      return true;
    }
    return false;
  }
  std::size_t base = 1U;
  std::size_t len = 0U;
  if (key < rowid) {
    if (probe + 1U >= n - 1U) {
      found_out = false;
      local_payload_out = {};
      return true;
    }
    ++probe;
    if (!DecodeRowidCellKey<true>(dp, probe, key)) {
      return false;
    }
    if (key >= rowid) {
      if (key == rowid) {
        if (!TryDecodeLeafLocalCell(probe, local_payload_out)) {
          return false;
        }
        found_out = true;
        return true;
      }
      found_out = false;
      local_payload_out = {};
      return true;
    }
    base = probe + 1U;
    len = (n - 1U) - base;
  } else {
    if (probe <= 1U) {
      found_out = false;
      local_payload_out = {};
      return true;
    }
    --probe;
    if (!DecodeRowidCellKey<true>(dp, probe, key)) {
      return false;
    }
    if (key <= rowid) {
      if (key == rowid) {
        if (!TryDecodeLeafLocalCell(probe, local_payload_out)) {
          return false;
        }
        found_out = true;
        return true;
      }
      found_out = false;
      local_payload_out = {};
      return true;
    }
    base = 1U;
    len = probe - 1U;
  }
  while (len > 0U) {
    const std::size_t half = len >> 1U;
    const std::size_t mid = base + half;
    if (!DecodeRowidCellKey<true>(dp, mid, key)) {
      return false;
    }
    if (key == rowid) {
      if (!TryDecodeLeafLocalCell(mid, local_payload_out)) {
        return false;
      }
      found_out = true;
      return true;
    }
    const bool lt = key < rowid;
    base = lt ? (mid + 1U) : base;
    len = lt ? (len - half - 1U) : half;
  }
  found_out = false;
  local_payload_out = {};
  return true;
}

bool BtreePageView::TryBuildTableInteriorPivots(
    std::span<std::int64_t, 15> pivots_out) const noexcept {
  if (type_ != BtreePageType::InteriorTable || cell_count_ < 16U) {
    return false;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const RowidCellDecodeParams dp{
      .page_data = page_.data(),
      .ptr_base = page_.data() + cell_pointer_array_offset_,
      .cell_content_offset = cell_content_offset_,
      .usable_size = usable_size,
      .max_offset = usable_size - 5U,
      .locking_page = geometry_.locking_page().value(),
  };
  for (std::size_t j = 0U; j < 15U; ++j) {
    const std::size_t idx = ((j + 1U) * cell_count_) / 16U;
    std::int64_t key = 0;
    if (!DecodeRowidCellKey<false>(dp, idx, key)) {
      return false;
    }
    if (j != 0U && key <= pivots_out[j - 1U]) {
      return false;
    }
    pivots_out[j] = key;
  }
  return true;
}

bool BtreePageView::TrySearchRawInteriorRowidRange(const RawInteriorTablePage& page,
                                                   std::int64_t rowid, InteriorRowidRange range,
                                                   std::size_t& insertion_index_out) noexcept {
  if (range.lo > range.hi || page.usable_size < 5U || page.page.size() < page.usable_size ||
      page.cell_pointer_array_offset > page.usable_size ||
      range.hi > (page.usable_size - page.cell_pointer_array_offset) / 2U) {
    return false;
  }
  const RowidCellDecodeParams dp{
      .page_data = page.page.data(),
      .ptr_base = page.page.data() + page.cell_pointer_array_offset,
      .cell_content_offset = page.cell_content_offset,
      .usable_size = page.usable_size,
      .max_offset = page.usable_size - 5U,
      .locking_page = page.locking_page,
  };
  std::size_t base = range.lo;
  std::size_t len = range.hi - range.lo;
  while (len > 0U) {
    const std::size_t half = len >> 1U;
    const std::size_t mid = base + half;
    std::int64_t key = 0;
    if (!DecodeRowidCellKey<false>(dp, mid, key)) {
      return false;
    }
    const bool lt = key < rowid;
    base = lt ? (mid + 1U) : base;
    len = lt ? (len - half - 1U) : half;
  }
  insertion_index_out = base;
  return true;
}

bool BtreePageView::TrySearchInteriorRowidRange(std::int64_t rowid, InteriorRowidRange range,
                                                std::size_t& insertion_index_out) const noexcept {
  if (type_ != BtreePageType::InteriorTable || range.lo > range.hi || range.hi > cell_count_) {
    return false;
  }
  return TrySearchRawInteriorRowidRange(
      RawInteriorTablePage{
          .page = page_,
          .cell_pointer_array_offset = cell_pointer_array_offset_,
          .cell_content_offset = cell_content_offset_,
          .usable_size = geometry_.usable_size().value(),
          .locking_page = geometry_.locking_page().value(),
      },
      rowid, range, insertion_index_out);
}

bool BtreePageView::TryDecodeLeafLocalCellSlow(std::size_t index, ByteView& local_payload_out,
                                               std::int64_t* rowid_out) const noexcept {
  if (!is_leaf() || index >= cell_count_) {
    return false;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t offset = Load16(page_, cell_pointer_array_offset_ + index * 2U);
  if (offset < cell_content_offset_ || offset > usable_size - 4U) {
    return false;
  }
  const std::byte* const ptr = page_.data() + offset;
  const std::size_t avail = usable_size - offset;
  std::size_t cursor = 0U;
  std::size_t payload_size = 0U;
  const auto b0 = std::to_integer<std::uint8_t>(ptr[0]);
  if (b0 < 0x80U) {
    payload_size = b0;
    cursor = 1U;
  } else {
    const auto decoded = DecodeSqliteVarintFast(ByteView{ptr, avail});
    if (!decoded.has_value() || decoded->value > kMaximumPayloadSize) {
      return false;
    }
    payload_size = static_cast<std::size_t>(decoded->value);
    cursor = decoded->bytes_consumed.value();
  }
  if (type_ == BtreePageType::LeafTable) {
    if (cursor >= avail) {
      return false;
    }
    const auto r0 = std::to_integer<std::uint8_t>(ptr[cursor]);
    if (r0 < 0x80U) {
      if (rowid_out != nullptr) {
        *rowid_out = static_cast<std::int64_t>(r0);
      }
      ++cursor;
    } else {
      const auto decoded_rid = DecodeSqliteVarintFast(ByteView{ptr + cursor, avail - cursor});
      if (!decoded_rid.has_value()) {
        return false;
      }
      if (rowid_out != nullptr) {
        *rowid_out = std::bit_cast<std::int64_t>(decoded_rid->value);
      }
      cursor += decoded_rid->bytes_consumed.value();
    }
    if (payload_size > geometry_.maximum_table_leaf_local_payload().value()) {
      return false;
    }
  } else if (payload_size > geometry_.maximum_index_local_payload().value()) {
    return false;
  }
  if (cursor > avail || payload_size > avail - cursor) {
    return false;
  }
  local_payload_out = ByteView{ptr + cursor, payload_size};
  return true;
}

bool BtreePageView::TryDecodeIndexLocalCell(std::size_t index,
                                            ByteView& local_payload_out) const noexcept {
  if (is_table() || index >= cell_count_) {
    return false;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const bool leaf = type_ == BtreePageType::LeafIndex;
  const std::size_t offset = Load16(page_, cell_pointer_array_offset_ + index * 2U);
  if (offset < cell_content_offset_ || offset > usable_size - (leaf ? 4U : 5U)) {
    return false;
  }
  const std::byte* const ptr = page_.data() + offset;
  const std::size_t avail = usable_size - offset;
  std::size_t cursor = 0U;
  if (!leaf) {
    const PageNumber child{Load32(ByteView{ptr, avail}, 0U)};
    if (!IsValidPageReference(child, geometry_)) {
      return false;
    }
    cursor = 4U;
  }
  std::size_t payload_size = 0U;
  const auto b0 = std::to_integer<std::uint8_t>(ptr[cursor]);
  if (b0 < 0x80U) {
    payload_size = b0;
    ++cursor;
  } else {
    const auto decoded = DecodeSqliteVarintFast(ByteView{ptr + cursor, avail - cursor});
    if (!decoded.has_value() || decoded->value > kMaximumPayloadSize) {
      return false;
    }
    payload_size = static_cast<std::size_t>(decoded->value);
    cursor += decoded->bytes_consumed.value();
  }
  if (payload_size > geometry_.maximum_index_local_payload().value()) {
    return false;
  }
  if (cursor > avail || payload_size > avail - cursor) {
    return false;
  }
  if (leaf && cursor + payload_size < 4U && 4U > avail) {
    return false;
  }
  MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
  local_payload_out = ByteView{ptr + cursor, payload_size};
  return true;
}

Result<ByteCount> BtreePageView::cell_offset(std::size_t index) const {
  if (index >= cell_count_) {
    return std::unexpected(OutOfRange("B-tree cell index is out of range"));
  }
  const std::size_t offset = Load16(page_, cell_pointer_array_offset_ + index * 2U);
  const std::size_t minimum_offset = cell_content_offset_;
  const std::size_t minimum_cell_size = is_leaf() ? 4U : 5U;
  const std::size_t usable_size = geometry_.usable_size().value();
  if (offset < minimum_offset || offset > usable_size - minimum_cell_size) {
    return std::unexpected(Error::Corruption("B-tree cell offset is outside the content area"));
  }
  return ByteCount{offset};
}

Result<BtreeCellSpan> BtreePageView::cell_span(std::size_t index) const {
  MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
  if (index >= cell_count_) {
    return std::unexpected(OutOfRange("B-tree cell index is out of range"));
  }
  const std::size_t offset = Load16(page_, cell_pointer_array_offset_ + index * 2U);
  const bool leaf = is_leaf();
  const std::size_t usable_size = geometry_.usable_size().value();
  if (offset < cell_content_offset_ || offset > usable_size - (leaf ? 4U : 5U)) {
    return std::unexpected(Error::Corruption("B-tree cell offset is outside the content area"));
  }
  const ByteView cell_bytes = page_.subspan(offset, usable_size - offset);
  std::size_t cursor = 0U;
  if (!leaf) {
    const PageNumber child{Load32(cell_bytes, 0U)};
    if (!IsValidPageReference(child, geometry_)) {
      return std::unexpected(Error::Corruption("B-tree interior cell has an invalid left child"));
    }
    cursor = 4U;
  }
  if (type_ == BtreePageType::InteriorTable) {
    const auto decoded_rowid = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
    if (!decoded_rowid.has_value()) {
      return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
    }
    cursor += decoded_rowid->bytes_consumed.value();
    return BtreeCellSpan{.offset = ByteCount{offset}, .encoded_size = ByteCount{cursor}};
  }
  const auto decoded_payload_size = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
  if (!decoded_payload_size.has_value()) {
    return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
  }
  if (decoded_payload_size->value > kMaximumPayloadSize) {
    return std::unexpected(Error::Corruption("B-tree cell payload size exceeds SQLite's limit"));
  }
  cursor += decoded_payload_size->bytes_consumed.value();
  const auto payload_size = static_cast<std::size_t>(decoded_payload_size->value);
  if (type_ == BtreePageType::LeafTable) {
    if (cursor >= cell_bytes.size()) {
      return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
    }
    const auto decoded_rowid = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
    if (!decoded_rowid.has_value()) {
      return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
    }
    cursor += decoded_rowid->bytes_consumed.value();
  }
  const std::size_t max_local = type_ == BtreePageType::LeafTable
                                    ? geometry_.maximum_table_leaf_local_payload().value()
                                    : geometry_.maximum_index_local_payload().value();
  if (payload_size <= max_local) {
    if (cursor > cell_bytes.size() || payload_size > cell_bytes.size() - cursor) {
      return std::unexpected(Error::Corruption("B-tree cell body exceeds the usable page region"));
    }
    cursor += payload_size;
  } else {
    const std::size_t local_payload_size = LocalPayloadSize(geometry_, type_, payload_size);
    if (cursor > cell_bytes.size() || local_payload_size > cell_bytes.size() - cursor ||
        4U > cell_bytes.size() - cursor - local_payload_size) {
      return std::unexpected(Error::Corruption("B-tree cell body exceeds the usable page region"));
    }
    cursor += local_payload_size;
    const PageNumber first_overflow{Load32(cell_bytes, cursor)};
    if (!IsValidPageReference(first_overflow, geometry_)) {
      return std::unexpected(Error::Corruption("B-tree cell has an invalid first overflow page"));
    }
    cursor += 4U;
  }
  if (leaf) {
    cursor = std::max(cursor, std::size_t{4});
    if (cursor > cell_bytes.size()) {
      return std::unexpected(
          Error::Corruption("B-tree leaf cell does not contain its four-byte minimum"));
    }
  }
  return BtreeCellSpan{.offset = ByteCount{offset}, .encoded_size = ByteCount{cursor}};
}

Result<BtreeCellView> BtreePageView::cell(std::size_t index) const {
  MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
  if (index >= cell_count_) {
    return std::unexpected(OutOfRange("B-tree cell index is out of range"));
  }
  const std::size_t offset = Load16(page_, cell_pointer_array_offset_ + index * 2U);
  const bool leaf = is_leaf();
  const std::size_t usable_size = geometry_.usable_size().value();
  if (offset < cell_content_offset_ || offset > usable_size - (leaf ? 4U : 5U)) {
    return std::unexpected(Error::Corruption("B-tree cell offset is outside the content area"));
  }

  const ByteView cell_bytes = page_.subspan(offset, usable_size - offset);
  std::size_t cursor = 0;
  std::optional<PageNumber> left_child;
  std::optional<std::int64_t> rowid;

  if (!leaf) {
    const PageNumber child{Load32(cell_bytes, 0)};
    if (!IsValidPageReference(child, geometry_)) {
      return std::unexpected(Error::Corruption("B-tree interior cell has an invalid left child"));
    }
    left_child = child;
    cursor = 4;
  }

  if (type_ == BtreePageType::InteriorTable) {
    const auto decoded_rowid = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
    if (!decoded_rowid.has_value()) {
      return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
    }
    cursor += decoded_rowid->bytes_consumed.value();
    return BtreeCellView{
        left_child,   std::bit_cast<std::int64_t>(decoded_rowid->value),
        ByteCount{0}, {},
        std::nullopt, ByteCount{cursor},
    };
  }

  const auto decoded_payload_size = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
  if (!decoded_payload_size.has_value()) {
    return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
  }
  if (decoded_payload_size->value > kMaximumPayloadSize) {
    return std::unexpected(Error::Corruption("B-tree cell payload size exceeds SQLite's limit"));
  }
  cursor += decoded_payload_size->bytes_consumed.value();
  const auto payload_size = static_cast<std::size_t>(decoded_payload_size->value);

  if (type_ == BtreePageType::LeafTable) {
    if (cursor >= cell_bytes.size()) {
      return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
    }
    const auto decoded_rowid = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
    if (!decoded_rowid.has_value()) {
      return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
    }
    rowid = std::bit_cast<std::int64_t>(decoded_rowid->value);
    cursor += decoded_rowid->bytes_consumed.value();
  }

  const std::size_t max_local = type_ == BtreePageType::LeafTable
                                    ? geometry_.maximum_table_leaf_local_payload().value()
                                    : geometry_.maximum_index_local_payload().value();
  if (payload_size <= max_local) {
    if (cursor > cell_bytes.size() || payload_size > cell_bytes.size() - cursor) {
      return std::unexpected(Error::Corruption("B-tree cell body exceeds the usable page region"));
    }
    const ByteView local_payload = cell_bytes.subspan(cursor, payload_size);
    cursor += payload_size;
    if (leaf) {
      cursor = std::max(cursor, std::size_t{4});
      if (cursor > cell_bytes.size()) {
        return std::unexpected(
            Error::Corruption("B-tree leaf cell does not contain its four-byte minimum"));
      }
    }
    return BtreeCellView{
        left_child, rowid, ByteCount{payload_size}, local_payload, std::nullopt, ByteCount{cursor},
    };
  }

  const std::size_t local_payload_size = LocalPayloadSize(geometry_, type_, payload_size);
  if (cursor > cell_bytes.size() || local_payload_size > cell_bytes.size() - cursor ||
      4U > cell_bytes.size() - cursor - local_payload_size) {
    return std::unexpected(Error::Corruption("B-tree cell body exceeds the usable page region"));
  }

  const ByteView local_payload = cell_bytes.subspan(cursor, local_payload_size);
  cursor += local_payload_size;
  const PageNumber first_overflow{Load32(cell_bytes, cursor)};
  if (!IsValidPageReference(first_overflow, geometry_)) {
    return std::unexpected(Error::Corruption("B-tree cell has an invalid first overflow page"));
  }
  cursor += 4U;

  if (leaf) {
    cursor = std::max(cursor, std::size_t{4});
    if (cursor > cell_bytes.size()) {
      return std::unexpected(
          Error::Corruption("B-tree leaf cell does not contain its four-byte minimum"));
    }
  }

  return BtreeCellView{
      left_child, rowid, ByteCount{payload_size}, local_payload, first_overflow, ByteCount{cursor},
  };
}

Result<BtreePageFreeSpace> BtreePageView::AnalyzeFreeSpace() const {
  const std::size_t pointer_array_end = cell_pointer_array_offset_ + cell_count_ * 2U;
  const std::size_t usable_size = geometry_.usable_size().value();
  std::size_t free_bytes = cell_content_offset_ + static_cast<std::size_t>(fragmented_free_bytes_);
  std::uint16_t freeblock_offset = first_freeblock_;

  if (freeblock_offset != 0 && freeblock_offset < cell_content_offset_) {
    return std::unexpected(
        Error::Corruption("first B-tree freeblock precedes the cell content area"));
  }

  while (freeblock_offset != 0) {
    const std::size_t offset = freeblock_offset;
    if (offset > usable_size - 4U) {
      return std::unexpected(
          Error::Corruption("B-tree freeblock header exceeds the usable region"));
    }
    const std::uint16_t next = Load16(page_, offset);
    const std::size_t size = Load16(page_, offset + 2U);
    if (size < 4U) {
      return std::unexpected(Error::Corruption("B-tree freeblock is smaller than four bytes"));
    }
    if (size > usable_size - offset) {
      return std::unexpected(Error::Corruption("B-tree freeblock exceeds the usable region"));
    }
    free_bytes += size;
    if (next != 0 && static_cast<std::size_t>(next) < offset + size + 4U) {
      return std::unexpected(
          Error::Corruption("B-tree freeblocks are unordered or insufficiently separated"));
    }
    freeblock_offset = next;
  }

  if (free_bytes > usable_size || free_bytes < pointer_array_end) {
    return std::unexpected(Error::Corruption("B-tree free-space total is inconsistent"));
  }
  return BtreePageFreeSpace{
      page_,
      first_freeblock_,
      ByteCount{free_bytes - pointer_array_end},
  };
}

Result<OverflowPageView> OverflowPageView::Parse(ByteView page, BtreePageGeometry geometry) {
  if (page.size() != geometry.page_size().value()) {
    return std::unexpected(
        Error::Misuse("overflow page buffer must match the configured page size"));
  }
  auto next_page = DecodeNextPage(
      std::span<const std::byte, sizeof(std::uint32_t)>{page.data(), sizeof(std::uint32_t)},
      geometry);
  if (!next_page.has_value()) {
    return std::unexpected(std::move(next_page.error()));
  }
  return OverflowPageView{
      *next_page,
      page.subspan(4, geometry.overflow_payload_capacity().value()),
  };
}

Result<std::optional<PageNumber>> OverflowPageView::DecodeNextPage(
    std::span<const std::byte, sizeof(std::uint32_t)> link, BtreePageGeometry geometry) {
  return DecodeOptionalPageReference(LoadBigEndian<std::uint32_t>(link), geometry,
                                     "overflow page has an invalid next-page reference");
}

Result<FreelistTrunkView> FreelistTrunkView::Parse(ByteView page, BtreePageGeometry geometry) {
  if (page.size() != geometry.page_size().value()) {
    return std::unexpected(
        Error::Misuse("freelist trunk buffer must match the configured page size"));
  }
  auto next_trunk = DecodeOptionalPageReference(
      Load32(page, 0), geometry, "freelist trunk has an invalid next-trunk reference");
  if (!next_trunk.has_value()) {
    return std::unexpected(std::move(next_trunk.error()));
  }

  const std::uint32_t raw_leaf_count = Load32(page, 4);
  const std::size_t maximum_leaf_count = geometry.usable_size().value() / 4U - 2U;
  if (raw_leaf_count > maximum_leaf_count) {
    return std::unexpected(
        Error::Corruption("freelist trunk leaf count exceeds the usable region"));
  }
  const std::size_t leaf_count = raw_leaf_count;
  for (std::size_t index = 0; index < leaf_count; ++index) {
    auto leaf = DecodeRequiredPageReference(Load32(page, 8U + index * 4U), geometry,
                                            "freelist trunk has an invalid leaf-page reference");
    if (!leaf.has_value()) {
      return std::unexpected(std::move(leaf.error()));
    }
  }

  return FreelistTrunkView{page, geometry, *next_trunk, leaf_count};
}

Result<PageNumber> FreelistTrunkView::leaf_page(std::size_t index) const {
  if (index >= leaf_count_) {
    return std::unexpected(OutOfRange("freelist trunk leaf index is out of range"));
  }
  return DecodeRequiredPageReference(Load32(page_, 8U + index * 4U), geometry_,
                                     "freelist trunk has an invalid leaf-page reference");
}

Result<PageNumber> PointerMapPageFor(PageNumber target, BtreePageGeometry geometry) {
  if (target.value() == 0) {
    return std::unexpected(Error::Misuse("pointer-map target page zero is invalid"));
  }
  if (target == PageNumber{1} || target == geometry.locking_page() ||
      target.value() > kMaximumPageNumber) {
    return std::unexpected(OutOfRange("page has no pointer-map entry"));
  }

  const std::uint64_t pages_per_map =
      static_cast<std::uint64_t>(geometry.usable_size().value() / 5U + 1U);
  const std::uint64_t map_index = (static_cast<std::uint64_t>(target.value()) - 2U) / pages_per_map;
  std::uint64_t map_page = map_index * pages_per_map + 2U;
  if (map_page == geometry.locking_page().value()) {
    ++map_page;
  }
  if (map_page > kMaximumPageNumber) {
    return std::unexpected(OutOfRange("pointer-map page exceeds the page-number range"));
  }
  return PageNumber{static_cast<std::uint32_t>(map_page)};
}

Result<bool> IsPointerMapPage(PageNumber page_number, BtreePageGeometry geometry) {
  if (page_number.value() == 0) {
    return std::unexpected(Error::Misuse("pointer-map page zero is invalid"));
  }
  if (page_number == PageNumber{1} || page_number == geometry.locking_page()) {
    return false;
  }
  if (page_number.value() > kMaximumPageNumber) {
    return std::unexpected(OutOfRange("pointer-map page number is out of range"));
  }
  auto map_page = PointerMapPageFor(page_number, geometry);
  if (!map_page.has_value()) {
    return std::unexpected(std::move(map_page.error()));
  }
  return *map_page == page_number;
}

Result<PointerMapView> PointerMapView::Parse(ByteView page, PageNumber page_number,
                                             BtreePageGeometry geometry) {
  if (page.size() != geometry.page_size().value()) {
    return std::unexpected(Error::Misuse("pointer-map buffer must match the configured page size"));
  }
  auto is_pointer_map = IsPointerMapPage(page_number, geometry);
  if (!is_pointer_map.has_value()) {
    return std::unexpected(std::move(is_pointer_map.error()));
  }
  if (!*is_pointer_map) {
    return std::unexpected(Error::Misuse("page number does not identify a pointer-map page"));
  }
  return PointerMapView{page, page_number, geometry};
}

Result<PointerMapEntry> PointerMapView::raw_entry(PageNumber target) const {
  auto map_page = PointerMapPageFor(target, geometry_);
  if (!map_page.has_value()) {
    return std::unexpected(std::move(map_page.error()));
  }
  if (*map_page != page_number_ || target == page_number_) {
    return std::unexpected(OutOfRange("pointer-map target does not belong to this map page"));
  }

  const std::uint64_t relative_page =
      static_cast<std::uint64_t>(target.value()) - page_number_.value() - 1U;
  const std::uint64_t raw_offset = relative_page * 5U;
  if (raw_offset + 5U > geometry_.usable_size().value()) {
    return std::unexpected(OutOfRange("pointer-map target offset is out of range"));
  }
  const auto offset = static_cast<std::size_t>(raw_offset);
  const auto raw_type = std::to_integer<std::uint8_t>(page_[offset]);
  if (raw_type < static_cast<std::uint8_t>(PointerMapType::RootPage) ||
      raw_type > static_cast<std::uint8_t>(PointerMapType::BtreeChild)) {
    return std::unexpected(Error::Corruption("pointer-map entry has an invalid type"));
  }

  const auto type = static_cast<PointerMapType>(raw_type);
  const std::uint32_t raw_parent = Load32(page_, offset + 1U);
  return PointerMapEntry{
      .type = type,
      .parent = raw_parent == 0U ? std::nullopt : std::optional{PageNumber{raw_parent}},
  };
}

Result<PointerMapEntry> PointerMapView::entry(PageNumber target) const {
  auto decoded = raw_entry(target);
  if (!decoded.has_value()) {
    return std::unexpected(std::move(decoded.error()));
  }
  const auto type = decoded->type;
  const auto raw_parent = decoded->parent.value_or(PageNumber{}).value();
  if (type == PointerMapType::RootPage || type == PointerMapType::FreePage) {
    if (raw_parent != 0) {
      return std::unexpected(
          Error::Corruption("root and free pointer-map entries must have parent zero"));
    }
    return PointerMapEntry{.type = type, .parent = std::nullopt};
  }

  auto parent = DecodeRequiredPageReference(raw_parent, geometry_,
                                            "pointer-map entry has an invalid parent reference");
  if (!parent.has_value()) {
    return std::unexpected(std::move(parent.error()));
  }
  return PointerMapEntry{.type = type, .parent = *parent};
}

}  // namespace modern_sqlite
