#include "modern_sqlite/storage/btree/page.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/coding.hpp"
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

[[nodiscard]] Error MakeError(ErrorCode code, std::string_view message) noexcept {
  try {
    return Error::Create(code, std::string{message});
  } catch (const std::bad_alloc&) {
    return Error::OutOfMemory();
  } catch (const std::length_error&) {
    return Error::OutOfMemory();
  }
}

[[nodiscard]] Error Misuse(std::string_view message) noexcept {
  return MakeError(ErrorCode::kMisuse, message);
}

[[nodiscard]] Error Corruption(std::string_view message) noexcept {
  return MakeError(ErrorCode::kCorruption, message);
}

[[nodiscard]] Error OutOfRange(std::string_view message) noexcept {
  return MakeError(ErrorCode::kOutOfRange, message);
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
    return std::unexpected(Corruption(message));
  }
  return std::optional<PageNumber>{page_number};
}

[[nodiscard]] Result<PageNumber> DecodeRequiredPageReference(std::uint32_t raw_page_number,
                                                             BtreePageGeometry geometry,
                                                             std::string_view message) {
  const PageNumber page_number{raw_page_number};
  if (!IsValidPageReference(page_number, geometry)) {
    return std::unexpected(Corruption(message));
  }
  return page_number;
}

[[nodiscard]] std::size_t LocalPayloadSize(BtreePageGeometry geometry, BtreePageType type,
                                           std::size_t payload_size) noexcept {
  const std::size_t maximum = type == BtreePageType::kLeafTable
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
    case static_cast<std::uint8_t>(BtreePageType::kInteriorIndex):
      return BtreePageType::kInteriorIndex;
    case static_cast<std::uint8_t>(BtreePageType::kInteriorTable):
      return BtreePageType::kInteriorTable;
    case static_cast<std::uint8_t>(BtreePageType::kLeafIndex):
      return BtreePageType::kLeafIndex;
    case static_cast<std::uint8_t>(BtreePageType::kLeafTable):
      return BtreePageType::kLeafTable;
    default:
      return std::unexpected(Corruption("B-tree page has an invalid type"));
  }
}

}  // namespace

Result<BtreePageGeometry> BtreePageGeometry::Create(ByteCount page_size, ByteCount usable_size) {
  const std::size_t page_size_value = page_size.value();
  const std::size_t usable_size_value = usable_size.value();
  if (page_size_value < kMinimumPageSize || page_size_value > kMaximumPageSize ||
      !std::has_single_bit(page_size_value)) {
    return std::unexpected(
        Misuse("B-tree page size must be a power of two from 512 through 65536"));
  }
  if (usable_size_value < kMinimumUsableSize || usable_size_value > page_size_value) {
    return std::unexpected(Misuse("B-tree usable size must be between 480 and the page size"));
  }
  if (page_size_value - usable_size_value > kMaximumReservedBytes) {
    return std::unexpected(
        Misuse("B-tree reserved region must fit the one-byte database-header field"));
  }

  const std::size_t minimum_local_payload = ((usable_size_value - 12U) * 32U / 255U) - 23U;
  const std::size_t maximum_index_local_payload = ((usable_size_value - 12U) * 64U / 255U) - 23U;
  const std::size_t maximum_table_leaf_local_payload = usable_size_value - 35U;
  const std::size_t overflow_payload_capacity = usable_size_value - 4U;
  const std::uint64_t locking_page =
      kPendingByte / static_cast<std::uint64_t>(page_size_value) + 1U;
  if (locking_page > kMaximumPageNumber) {
    return std::unexpected(Misuse("B-tree locking page exceeds the page-number range"));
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
    return std::unexpected(Misuse("B-tree page buffer must match the configured page size"));
  }
  if (page_number.value() == 0) {
    return std::unexpected(Misuse("B-tree page zero is invalid"));
  }
  if (!IsValidPageReference(page_number, geometry)) {
    return std::unexpected(Corruption("B-tree page number is reserved or out of range"));
  }

  const std::size_t header_offset = page_number == PageNumber{1} ? 100U : 0U;
  auto decoded_type = DecodePageType(page[header_offset]);
  if (!decoded_type.has_value()) {
    return std::unexpected(std::move(decoded_type.error()));
  }
  const BtreePageType type = *decoded_type;
  const bool is_leaf = type == BtreePageType::kLeafIndex || type == BtreePageType::kLeafTable;
  const bool is_table = type == BtreePageType::kInteriorTable || type == BtreePageType::kLeafTable;
  if (page_number == PageNumber{1} && !is_table) {
    return std::unexpected(Corruption("database page one must contain a table B-tree"));
  }

  const std::size_t header_size = is_leaf ? 8U : 12U;
  const std::size_t usable_size = geometry.usable_size().value();
  if (header_offset + header_size > usable_size) {
    return std::unexpected(Corruption("B-tree page header exceeds the usable region"));
  }

  const std::size_t cell_count = Load16(page, header_offset + 3U);
  const std::size_t maximum_cell_count = (geometry.page_size().value() - 8U) / 6U;
  if (cell_count > maximum_cell_count) {
    return std::unexpected(Corruption("B-tree page cell count exceeds SQLite's limit"));
  }

  const std::uint16_t raw_content_offset = Load16(page, header_offset + 5U);
  const std::size_t cell_content_offset = raw_content_offset == 0 ? 65536U : raw_content_offset;
  const std::size_t cell_pointer_array_offset = header_offset + header_size;
  const std::size_t cell_pointer_array_end = cell_pointer_array_offset + cell_count * 2U;
  if (cell_content_offset > usable_size || cell_pointer_array_end > cell_content_offset) {
    return std::unexpected(Corruption("B-tree cell pointer array crosses the cell content area"));
  }
  if (cell_count == 0 && cell_content_offset != usable_size) {
    return std::unexpected(Corruption("empty B-tree page has an invalid cell content offset"));
  }

  const auto fragmented_free_bytes = std::to_integer<std::uint8_t>(page[header_offset + 7U]);
  if (fragmented_free_bytes > 60U) {
    return std::unexpected(Corruption("B-tree page has too many fragmented free bytes"));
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

BtreePageView BtreePageView::FromCachedHeader(ByteView page, PageNumber page_number,
                                              BtreePageGeometry geometry, std::uint64_t word0,
                                              std::uint64_t word1) noexcept {
  MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::PageHeaderParse);
  const auto type = static_cast<BtreePageType>(static_cast<std::uint8_t>(word0 & 0xFFU));
  const auto fragmented = static_cast<std::uint8_t>((word0 >> 8U) & 0xFFU);
  const auto first_freeblock = static_cast<std::uint16_t>((word0 >> 16U) & 0xFFFFU);
  const auto cell_count = static_cast<std::size_t>((word0 >> 32U) & 0xFFFFU);
  const auto raw_content = static_cast<std::size_t>((word0 >> 48U) & 0xFFFFU);
  const std::size_t cell_content_offset = raw_content == 0U ? 65536U : raw_content;
  const auto cell_pointer_array_offset = static_cast<std::size_t>((word1 >> 33U) & 0xFFFFU);
  const std::optional<PageNumber> rightmost_child =
      ((word1 >> 32U) & 1U) != 0U
          ? std::optional<PageNumber>{PageNumber{static_cast<std::uint32_t>(word1 & 0xFFFFFFFFU)}}
          : std::nullopt;
  return BtreePageView{
      page,       page_number,         geometry,        type,       cell_pointer_array_offset,
      cell_count, cell_content_offset, first_freeblock, fragmented, rightmost_child,
  };
}

Result<BtreePageSearchResult> BtreePageView::SearchRowid(std::int64_t rowid) const {
  if (!is_table()) {
    return std::unexpected(Misuse("rowid search requires a table B-tree page"));
  }
  if (cell_count_ == 0U) {
    return BtreePageSearchResult{.cell_index = 0, .insertion_index = 0, .comparison = -1};
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const bool leaf = type_ == BtreePageType::kLeafTable;
  const std::size_t minimum_cell_size = leaf ? 4U : 5U;
  const std::size_t max_offset = usable_size - minimum_cell_size;
  std::int32_t lower = 0;
  std::int32_t upper = static_cast<std::int32_t>(cell_count_) - 1;
  std::int32_t index = upper / 2;
  while (true) {
    MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
    const std::size_t offset =
        Load16(page_, cell_pointer_array_offset_ + static_cast<std::size_t>(index) * 2U);
    if (offset < cell_content_offset_ || offset > max_offset) {
      return std::unexpected(Corruption("B-tree cell offset is outside the content area"));
    }
    const std::byte* const cell_ptr = page_.data() + offset;
    const std::size_t cell_avail = usable_size - offset;
    std::size_t cursor = 0U;
    if (!leaf) {
      const PageNumber child{Load32(ByteView{cell_ptr, cell_avail}, 0U)};
      if (!IsValidPageReference(child, geometry_)) {
        return std::unexpected(Corruption("B-tree interior cell has an invalid left child"));
      }
      cursor = 4U;
    } else {
      const auto p0 = std::to_integer<std::uint8_t>(cell_ptr[0]);
      if (p0 < 0x80U) {
        cursor = 1U;
      } else {
        const auto decoded_payload = DecodeSqliteVarintFast(ByteView{cell_ptr, cell_avail});
        if (!decoded_payload.has_value()) {
          return std::unexpected(Corruption("B-tree cell varint is truncated"));
        }
        if (decoded_payload->value > kMaximumPayloadSize) {
          return std::unexpected(Corruption("B-tree cell payload size exceeds SQLite's limit"));
        }
        cursor = decoded_payload->bytes_consumed.value();
      }
    }
    if (cursor >= cell_avail) {
      return std::unexpected(Corruption("B-tree cell varint is truncated"));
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
        return std::unexpected(Corruption("B-tree cell varint is truncated"));
      }
      key = std::bit_cast<std::int64_t>(decoded_rowid->value);
    }
    MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::kBtreeComparisons, 1);
    int comparison = 0;
    if (key < rowid) {
      lower = index + 1;
      comparison = -1;
    } else if (key > rowid) {
      upper = index - 1;
      comparison = 1;
    } else {
      return BtreePageSearchResult{
          .cell_index = static_cast<std::size_t>(index),
          .insertion_index = static_cast<std::size_t>(index),
          .comparison = 0,
      };
    }
    if (lower > upper) {
      return BtreePageSearchResult{
          .cell_index = static_cast<std::size_t>(index),
          .insertion_index = static_cast<std::size_t>(lower),
          .comparison = comparison,
      };
    }
    index = (lower + upper) / 2;
  }
}

bool BtreePageView::TryReadInteriorChild(std::size_t child_slot,
                                         PageNumber& child_out) const noexcept {
  if (is_leaf() || child_slot > cell_count_) {
    return false;
  }
  if (child_slot == cell_count_) {
    if (!rightmost_child_.has_value()) {
      return false;
    }
    child_out = *rightmost_child_;
    return true;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t offset = Load16(page_, cell_pointer_array_offset_ + child_slot * 2U);
  if (offset < cell_content_offset_ || offset > usable_size - 5U) {
    return false;
  }
  const PageNumber child{Load32(page_, offset)};
  if (!IsValidPageReference(child, geometry_)) {
    return false;
  }
  child_out = child;
  return true;
}

bool BtreePageView::TryDecodeLeafLocalCell(std::size_t index, ByteView& local_payload_out,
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
  if (type_ == BtreePageType::kLeafTable) {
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
  const bool leaf = type_ == BtreePageType::kLeafIndex;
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

namespace {

struct IndexCellDecodeContext {
  ByteView page;
  BtreePageGeometry geometry;
  std::size_t ptr_array = 0;
  std::size_t cell_content_offset = 0;
  std::size_t max_offset = 0;
  std::size_t usable_size = 0;
  std::size_t max_local = 0;
  bool leaf = false;
  bool allow_const_ints = true;
};

[[nodiscard]] bool TryDecodeIndexCellInt64(const IndexCellDecodeContext& ctx, std::size_t index,
                                           std::int64_t& value_out) noexcept {
  constexpr std::array<std::uint8_t, 12> kSmallSizes{0, 1, 2, 3, 4, 6, 8, 8, 0, 0, 0, 0};
  const std::size_t offset = Load16(ctx.page, ctx.ptr_array + index * 2U);
  if (offset < ctx.cell_content_offset || offset > ctx.max_offset) {
    return false;
  }
  const std::byte* const cell_ptr = ctx.page.data() + offset;
  const std::size_t avail = ctx.usable_size - offset;
  std::size_t cursor = 0U;
  if (!ctx.leaf) {
    const PageNumber child{Load32(ByteView{cell_ptr, avail}, 0U)};
    if (!IsValidPageReference(child, ctx.geometry)) {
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
  if (payload_size > ctx.max_local || payload_size > avail - cursor || payload_size < 3U) {
    return false;
  }
  if (ctx.leaf && cursor + payload_size < 4U && 4U > avail) {
    return false;
  }
  const std::byte* const rec = cell_ptr + cursor;
  const auto hdr = std::to_integer<std::uint8_t>(rec[0]);
  if (hdr < 2U || hdr >= 0x80U || hdr > payload_size) {
    return false;
  }
  const auto st0 = std::to_integer<std::uint8_t>(rec[1]);
  if (!((st0 >= 1U && st0 <= 6U) || (ctx.allow_const_ints && (st0 == 8U || st0 == 9U)))) {
    return false;
  }
  const std::size_t sz0 = kSmallSizes[st0];
  if (hdr == 3U) {
    const auto st1 = std::to_integer<std::uint8_t>(rec[2]);
    if (st1 >= 0x80U || st1 == 10U || st1 == 11U ||
        (!ctx.allow_const_ints && (st1 == 8U || st1 == 9U))) {
      return false;
    }
    const std::size_t sz1 = st1 < 12U ? static_cast<std::size_t>(kSmallSizes[st1])
                                      : static_cast<std::size_t>((st1 - 12U) >> 1U);
    if (3U + sz0 + sz1 != payload_size) {
      return false;
    }
  } else {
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
      const std::size_t sz = st < 12U ? static_cast<std::size_t>(kSmallSizes[st])
                                      : static_cast<std::size_t>((st - 12U) >> 1U);
      if (sz > payload_size - body) {
        return false;
      }
      body += sz;
    }
    if (body != payload_size) {
      return false;
    }
  }

  const std::byte* const p = rec + hdr;
  switch (st0) {
    case 8U:
      value_out = 0;
      return true;
    case 9U:
      value_out = 1;
      return true;
    case 1U: {
      const auto u = std::to_integer<std::uint8_t>(p[0]);
      value_out =
          (u & 0x80U) != 0U ? static_cast<std::int64_t>(u) - 256 : static_cast<std::int64_t>(u);
      return true;
    }
    case 2U: {
      const auto u = static_cast<std::uint16_t>(
          (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0])) << 8U) |
          static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1])));
      value_out = static_cast<std::int64_t>(static_cast<std::int16_t>(u));
      return true;
    }
    case 3U: {
      const auto m0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0]));
      const std::uint32_t u =
          (m0 << 16U) | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1])) << 8U) |
          static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2]));
      const std::uint32_t ext = (m0 & 0x80U) != 0U ? (u | 0xFF000000U) : u;
      value_out = static_cast<std::int64_t>(static_cast<std::int32_t>(ext));
      return true;
    }
    case 4U: {
      const std::uint32_t u =
          (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0])) << 24U) |
          (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1])) << 16U) |
          (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2])) << 8U) |
          static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[3]));
      value_out = static_cast<std::int64_t>(static_cast<std::int32_t>(u));
      return true;
    }
    case 5U: {
      const auto m0 = static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[0]));
      const std::uint64_t u =
          (m0 << 40U) | (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 32U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[2])) << 24U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[3])) << 16U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[4])) << 8U) |
          static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[5]));
      const std::uint64_t ext = (m0 & 0x80U) != 0U ? (u | 0xFFFF000000000000ULL) : u;
      value_out = std::bit_cast<std::int64_t>(ext);
      return true;
    }
    default: {
      const std::uint64_t u =
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[0])) << 56U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 48U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[2])) << 40U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[3])) << 32U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[4])) << 24U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[5])) << 16U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[6])) << 8U) |
          static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[7]));
      value_out = std::bit_cast<std::int64_t>(u);
      return true;
    }
  }
}

[[nodiscard]] std::int64_t DecodeSmallIntBySerialType(const std::byte* p,
                                                      std::uint8_t st) noexcept {
  if (st == 8U || st == 9U) {
    return static_cast<std::int64_t>(st - 8U);
  }
  constexpr std::array<std::uint8_t, 7> kLens{0, 1, 2, 3, 4, 6, 8};
  const std::size_t n = kLens[st];
  const auto first_byte = std::to_integer<std::uint8_t>(p[0]);
  std::int64_t v = (first_byte & 0x80U) != 0U ? static_cast<std::int64_t>(first_byte) - 256
                                              : static_cast<std::int64_t>(first_byte);
  for (std::size_t i = 1U; i < n; ++i) {
    v = static_cast<std::int64_t>((static_cast<std::uint64_t>(v) << 8U) |
                                  std::to_integer<std::uint8_t>(p[i]));
  }
  return v;
}

struct DecodedTwoInt64 {
  std::int64_t first = 0;
  std::int64_t second = 0;
};

[[nodiscard]] bool TryDecodeIndexCellTwoInt64(const IndexCellDecodeContext& ctx, std::size_t index,
                                              DecodedTwoInt64& values_out) noexcept {
  constexpr std::array<std::uint8_t, 10> kIntSizes{0, 1, 2, 3, 4, 6, 8, 0, 0, 0};
  const std::size_t offset = Load16(ctx.page, ctx.ptr_array + index * 2U);
  if (offset < ctx.cell_content_offset || offset > ctx.max_offset) {
    return false;
  }
  const std::byte* const cell_ptr = ctx.page.data() + offset;
  const std::size_t avail = ctx.usable_size - offset;
  std::size_t cursor = 0U;
  if (!ctx.leaf) {
    const PageNumber child{Load32(ByteView{cell_ptr, avail}, 0U)};
    if (!IsValidPageReference(child, ctx.geometry)) {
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
  if (payload_size > ctx.max_local || payload_size > avail - cursor || payload_size < 3U) {
    return false;
  }
  if (ctx.leaf && cursor + payload_size < 4U && 4U > avail) {
    return false;
  }
  const std::byte* const rec = cell_ptr + cursor;
  if (std::to_integer<std::uint8_t>(rec[0]) != 3U) {
    return false;
  }
  const auto st0 = std::to_integer<std::uint8_t>(rec[1]);
  const auto st1 = std::to_integer<std::uint8_t>(rec[2]);
  const auto is_int = [allow = ctx.allow_const_ints](std::uint8_t st) noexcept -> bool {
    return (st >= 1U && st <= 6U) || (allow && (st == 8U || st == 9U));
  };
  if (!is_int(st0) || !is_int(st1)) {
    return false;
  }
  const std::size_t sz0 = kIntSizes[st0];
  const std::size_t sz1 = kIntSizes[st1];
  if (3U + sz0 + sz1 != payload_size) {
    return false;
  }
  values_out.first = DecodeSmallIntBySerialType(rec + 3U, st0);
  values_out.second = DecodeSmallIntBySerialType(rec + 3U + sz0, st1);
  return true;
}

}  // namespace

bool BtreePageView::TrySearchIndexTwoInt64(IndexTwoInt64ProbeOptions options,
                                           BtreePageSearchResult& result) const noexcept {
  if (is_table()) {
    return false;
  }
  if (cell_count_ == 0U) {
    result = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
    return true;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const bool leaf = type_ == BtreePageType::kLeafIndex;
  const IndexCellDecodeContext ctx{
      .page = page_,
      .geometry = geometry_,
      .ptr_array = cell_pointer_array_offset_,
      .cell_content_offset = cell_content_offset_,
      .max_offset = usable_size - (leaf ? 4U : 5U),
      .usable_size = usable_size,
      .max_local = geometry_.maximum_index_local_payload().value(),
      .leaf = leaf,
      .allow_const_ints = options.allow_const_ints,
  };
  std::size_t lower = 0U;
  std::size_t upper = cell_count_;
  std::size_t index = 0U;
  int comparison = 0;
  std::uint64_t probes = 0U;
  while (lower < upper) {
    index = lower + (upper - lower - 1U) / 2U;
    DecodedTwoInt64 decoded{};
    if (!TryDecodeIndexCellTwoInt64(ctx, index, decoded)) {
      return false;
    }
    ++probes;
    int cmp = 0;
    if (decoded.first < options.target0) {
      cmp = options.descending0 ? 1 : -1;
    } else if (decoded.first > options.target0) {
      cmp = options.descending0 ? -1 : 1;
    } else if (decoded.second < options.target1) {
      cmp = options.descending1 ? 1 : -1;
    } else if (decoded.second > options.target1) {
      cmp = options.descending1 ? -1 : 1;
    }
    if (cmp < 0) {
      lower = index + 1U;
      comparison = -1;
    } else if (cmp > 0) {
      upper = index;
      comparison = 1;
    } else {
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::kBtreeComparisons, probes);
      for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
        MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
      }
      result =
          BtreePageSearchResult{.cell_index = index, .insertion_index = index, .comparison = 0};
      return true;
    }
  }
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::kBtreeComparisons, probes);
  for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
    MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
  }
  result = BtreePageSearchResult{
      .cell_index = index, .insertion_index = lower, .comparison = comparison};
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
  const bool leaf = type_ == BtreePageType::kLeafIndex;
  const IndexCellDecodeContext ctx{
      .page = page_,
      .geometry = geometry_,
      .ptr_array = cell_pointer_array_offset_,
      .cell_content_offset = cell_content_offset_,
      .max_offset = usable_size - (leaf ? 4U : 5U),
      .usable_size = usable_size,
      .max_local = geometry_.maximum_index_local_payload().value(),
      .leaf = leaf,
      .allow_const_ints = options.allow_const_ints,
  };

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
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::kBtreeComparisons, probes);
      for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
        MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
      }
      result =
          BtreePageSearchResult{.cell_index = index, .insertion_index = index, .comparison = 0};
      return true;
    }
  }
  MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::kBtreeComparisons, probes);
  for (std::uint64_t p_i = 0U; p_i < probes; ++p_i) {
    MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(instrumentation::BtreeReadWorkMetric::CellDecode);
  }
  result = BtreePageSearchResult{
      .cell_index = index, .insertion_index = lower, .comparison = comparison};
  return true;
}

bool BtreePageView::TryCompareIndexCellInt64(std::size_t index, IndexInt64ProbeOptions options,
                                             int& cmp_out) const noexcept {
  if (is_table() || index >= cell_count_) {
    return false;
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const bool leaf = type_ == BtreePageType::kLeafIndex;
  const IndexCellDecodeContext ctx{
      .page = page_,
      .geometry = geometry_,
      .ptr_array = cell_pointer_array_offset_,
      .cell_content_offset = cell_content_offset_,
      .max_offset = usable_size - (leaf ? 4U : 5U),
      .usable_size = usable_size,
      .max_local = geometry_.maximum_index_local_payload().value(),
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

Result<ByteCount> BtreePageView::cell_offset(std::size_t index) const {
  if (index >= cell_count_) {
    return std::unexpected(OutOfRange("B-tree cell index is out of range"));
  }
  const std::size_t offset = Load16(page_, cell_pointer_array_offset_ + index * 2U);
  const std::size_t minimum_offset = cell_content_offset_;
  const std::size_t minimum_cell_size = is_leaf() ? 4U : 5U;
  const std::size_t usable_size = geometry_.usable_size().value();
  if (offset < minimum_offset || offset > usable_size - minimum_cell_size) {
    return std::unexpected(Corruption("B-tree cell offset is outside the content area"));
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
    return std::unexpected(Corruption("B-tree cell offset is outside the content area"));
  }
  const ByteView cell_bytes = page_.subspan(offset, usable_size - offset);
  std::size_t cursor = 0U;
  if (!leaf) {
    const PageNumber child{Load32(cell_bytes, 0U)};
    if (!IsValidPageReference(child, geometry_)) {
      return std::unexpected(Corruption("B-tree interior cell has an invalid left child"));
    }
    cursor = 4U;
  }
  if (type_ == BtreePageType::kInteriorTable) {
    const auto decoded_rowid = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
    if (!decoded_rowid.has_value()) {
      return std::unexpected(Corruption("B-tree cell varint is truncated"));
    }
    cursor += decoded_rowid->bytes_consumed.value();
    return BtreeCellSpan{.offset = ByteCount{offset}, .encoded_size = ByteCount{cursor}};
  }
  const auto decoded_payload_size = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
  if (!decoded_payload_size.has_value()) {
    return std::unexpected(Corruption("B-tree cell varint is truncated"));
  }
  if (decoded_payload_size->value > kMaximumPayloadSize) {
    return std::unexpected(Corruption("B-tree cell payload size exceeds SQLite's limit"));
  }
  cursor += decoded_payload_size->bytes_consumed.value();
  const auto payload_size = static_cast<std::size_t>(decoded_payload_size->value);
  if (type_ == BtreePageType::kLeafTable) {
    if (cursor >= cell_bytes.size()) {
      return std::unexpected(Corruption("B-tree cell varint is truncated"));
    }
    const auto decoded_rowid = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
    if (!decoded_rowid.has_value()) {
      return std::unexpected(Corruption("B-tree cell varint is truncated"));
    }
    cursor += decoded_rowid->bytes_consumed.value();
  }
  const std::size_t max_local = type_ == BtreePageType::kLeafTable
                                    ? geometry_.maximum_table_leaf_local_payload().value()
                                    : geometry_.maximum_index_local_payload().value();
  if (payload_size <= max_local) {
    if (cursor > cell_bytes.size() || payload_size > cell_bytes.size() - cursor) {
      return std::unexpected(Corruption("B-tree cell body exceeds the usable page region"));
    }
    cursor += payload_size;
  } else {
    const std::size_t local_payload_size = LocalPayloadSize(geometry_, type_, payload_size);
    if (cursor > cell_bytes.size() || local_payload_size > cell_bytes.size() - cursor ||
        4U > cell_bytes.size() - cursor - local_payload_size) {
      return std::unexpected(Corruption("B-tree cell body exceeds the usable page region"));
    }
    cursor += local_payload_size;
    const PageNumber first_overflow{Load32(cell_bytes, cursor)};
    if (!IsValidPageReference(first_overflow, geometry_)) {
      return std::unexpected(Corruption("B-tree cell has an invalid first overflow page"));
    }
    cursor += 4U;
  }
  if (leaf) {
    cursor = std::max(cursor, std::size_t{4});
    if (cursor > cell_bytes.size()) {
      return std::unexpected(Corruption("B-tree leaf cell does not contain its four-byte minimum"));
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
    return std::unexpected(Corruption("B-tree cell offset is outside the content area"));
  }

  const ByteView cell_bytes = page_.subspan(offset, usable_size - offset);
  std::size_t cursor = 0;
  std::optional<PageNumber> left_child;
  std::optional<std::int64_t> rowid;

  if (!leaf) {
    const PageNumber child{Load32(cell_bytes, 0)};
    if (!IsValidPageReference(child, geometry_)) {
      return std::unexpected(Corruption("B-tree interior cell has an invalid left child"));
    }
    left_child = child;
    cursor = 4;
  }

  if (type_ == BtreePageType::kInteriorTable) {
    const auto decoded_rowid = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
    if (!decoded_rowid.has_value()) {
      return std::unexpected(Corruption("B-tree cell varint is truncated"));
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
    return std::unexpected(Corruption("B-tree cell varint is truncated"));
  }
  if (decoded_payload_size->value > kMaximumPayloadSize) {
    return std::unexpected(Corruption("B-tree cell payload size exceeds SQLite's limit"));
  }
  cursor += decoded_payload_size->bytes_consumed.value();
  const auto payload_size = static_cast<std::size_t>(decoded_payload_size->value);

  if (type_ == BtreePageType::kLeafTable) {
    if (cursor >= cell_bytes.size()) {
      return std::unexpected(Corruption("B-tree cell varint is truncated"));
    }
    const auto decoded_rowid = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
    if (!decoded_rowid.has_value()) {
      return std::unexpected(Corruption("B-tree cell varint is truncated"));
    }
    rowid = std::bit_cast<std::int64_t>(decoded_rowid->value);
    cursor += decoded_rowid->bytes_consumed.value();
  }

  const std::size_t max_local = type_ == BtreePageType::kLeafTable
                                    ? geometry_.maximum_table_leaf_local_payload().value()
                                    : geometry_.maximum_index_local_payload().value();
  if (payload_size <= max_local) {
    if (cursor > cell_bytes.size() || payload_size > cell_bytes.size() - cursor) {
      return std::unexpected(Corruption("B-tree cell body exceeds the usable page region"));
    }
    const ByteView local_payload = cell_bytes.subspan(cursor, payload_size);
    cursor += payload_size;
    if (leaf) {
      cursor = std::max(cursor, std::size_t{4});
      if (cursor > cell_bytes.size()) {
        return std::unexpected(
            Corruption("B-tree leaf cell does not contain its four-byte minimum"));
      }
    }
    return BtreeCellView{
        left_child, rowid, ByteCount{payload_size}, local_payload, std::nullopt, ByteCount{cursor},
    };
  }

  const std::size_t local_payload_size = LocalPayloadSize(geometry_, type_, payload_size);
  if (cursor > cell_bytes.size() || local_payload_size > cell_bytes.size() - cursor ||
      4U > cell_bytes.size() - cursor - local_payload_size) {
    return std::unexpected(Corruption("B-tree cell body exceeds the usable page region"));
  }

  const ByteView local_payload = cell_bytes.subspan(cursor, local_payload_size);
  cursor += local_payload_size;
  const PageNumber first_overflow{Load32(cell_bytes, cursor)};
  if (!IsValidPageReference(first_overflow, geometry_)) {
    return std::unexpected(Corruption("B-tree cell has an invalid first overflow page"));
  }
  cursor += 4U;

  if (leaf) {
    cursor = std::max(cursor, std::size_t{4});
    if (cursor > cell_bytes.size()) {
      return std::unexpected(Corruption("B-tree leaf cell does not contain its four-byte minimum"));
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
    return std::unexpected(Corruption("first B-tree freeblock precedes the cell content area"));
  }

  while (freeblock_offset != 0) {
    const std::size_t offset = freeblock_offset;
    if (offset > usable_size - 4U) {
      return std::unexpected(Corruption("B-tree freeblock header exceeds the usable region"));
    }
    const std::uint16_t next = Load16(page_, offset);
    const std::size_t size = Load16(page_, offset + 2U);
    if (size < 4U) {
      return std::unexpected(Corruption("B-tree freeblock is smaller than four bytes"));
    }
    if (size > usable_size - offset) {
      return std::unexpected(Corruption("B-tree freeblock exceeds the usable region"));
    }
    free_bytes += size;
    if (next != 0 && static_cast<std::size_t>(next) < offset + size + 4U) {
      return std::unexpected(
          Corruption("B-tree freeblocks are unordered or insufficiently separated"));
    }
    freeblock_offset = next;
  }

  if (free_bytes > usable_size || free_bytes < pointer_array_end) {
    return std::unexpected(Corruption("B-tree free-space total is inconsistent"));
  }
  return BtreePageFreeSpace{
      page_,
      first_freeblock_,
      ByteCount{free_bytes - pointer_array_end},
  };
}

Result<OverflowPageView> OverflowPageView::Parse(ByteView page, BtreePageGeometry geometry) {
  if (page.size() != geometry.page_size().value()) {
    return std::unexpected(Misuse("overflow page buffer must match the configured page size"));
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
    return std::unexpected(Misuse("freelist trunk buffer must match the configured page size"));
  }
  auto next_trunk = DecodeOptionalPageReference(
      Load32(page, 0), geometry, "freelist trunk has an invalid next-trunk reference");
  if (!next_trunk.has_value()) {
    return std::unexpected(std::move(next_trunk.error()));
  }

  const std::uint32_t raw_leaf_count = Load32(page, 4);
  const std::size_t maximum_leaf_count = geometry.usable_size().value() / 4U - 2U;
  if (raw_leaf_count > maximum_leaf_count) {
    return std::unexpected(Corruption("freelist trunk leaf count exceeds the usable region"));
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
    return std::unexpected(Misuse("pointer-map target page zero is invalid"));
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
    return std::unexpected(Misuse("pointer-map page zero is invalid"));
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
    return std::unexpected(Misuse("pointer-map buffer must match the configured page size"));
  }
  auto is_pointer_map = IsPointerMapPage(page_number, geometry);
  if (!is_pointer_map.has_value()) {
    return std::unexpected(std::move(is_pointer_map.error()));
  }
  if (!*is_pointer_map) {
    return std::unexpected(Misuse("page number does not identify a pointer-map page"));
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
  if (raw_type < static_cast<std::uint8_t>(PointerMapType::kRootPage) ||
      raw_type > static_cast<std::uint8_t>(PointerMapType::kBtreeChild)) {
    return std::unexpected(Corruption("pointer-map entry has an invalid type"));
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
  if (type == PointerMapType::kRootPage || type == PointerMapType::kFreePage) {
    if (raw_parent != 0) {
      return std::unexpected(Corruption("root and free pointer-map entries must have parent zero"));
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
