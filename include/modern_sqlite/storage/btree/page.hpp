#ifndef MODERN_SQLITE_STORAGE_BTREE_PAGE_HPP_
#define MODERN_SQLITE_STORAGE_BTREE_PAGE_HPP_

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite {

class BtreePageGeometry final {
 public:
  [[nodiscard]] static Result<BtreePageGeometry> Create(ByteCount page_size, ByteCount usable_size);
  [[nodiscard]] static constexpr BtreePageGeometry Default4096() noexcept {
    constexpr std::size_t kPs = 4096U;
    return BtreePageGeometry{
        ByteCount{kPs},
        ByteCount{kPs},
        ByteCount{((kPs - 12U) * 32U / 255U) - 23U},
        ByteCount{((kPs - 12U) * 64U / 255U) - 23U},
        ByteCount{kPs - 35U},
        ByteCount{kPs - 4U},
        PageNumber{static_cast<std::uint32_t>((0x40000000ULL >> 12U) + 1U)},
    };
  }
  [[nodiscard]] static constexpr std::optional<BtreePageGeometry> TryCreateFast(
      ByteCount page_size, ByteCount usable_size) noexcept {
    const std::size_t ps = page_size.value();
    const std::size_t us = usable_size.value();
    if (ps < 512U || ps > 65536U || !std::has_single_bit(ps) || us < 480U || us > ps ||
        ps - us > 255U) {
      return std::nullopt;
    }
    const std::size_t min_local = ((us - 12U) * 32U / 255U) - 23U;
    const std::size_t max_idx_local = ((us - 12U) * 64U / 255U) - 23U;
    const std::size_t max_tbl_local = us - 35U;
    const std::size_t overflow_cap = us - 4U;
    const std::uint64_t lock_pg = (0x40000000ULL >> std::countr_zero(ps)) + 1U;
    if (lock_pg > 0xfffffffeULL) {
      return std::nullopt;
    }
    return BtreePageGeometry{
        page_size,
        usable_size,
        ByteCount{min_local},
        ByteCount{max_idx_local},
        ByteCount{max_tbl_local},
        ByteCount{overflow_cap},
        PageNumber{static_cast<std::uint32_t>(lock_pg)},
    };
  }

  [[nodiscard]] constexpr ByteCount page_size() const noexcept { return page_size_; }
  [[nodiscard]] constexpr ByteCount usable_size() const noexcept { return usable_size_; }
  [[nodiscard]] constexpr ByteCount minimum_local_payload() const noexcept {
    return minimum_local_payload_;
  }
  [[nodiscard]] constexpr ByteCount maximum_index_local_payload() const noexcept {
    return maximum_index_local_payload_;
  }
  [[nodiscard]] constexpr ByteCount maximum_table_leaf_local_payload() const noexcept {
    return maximum_table_leaf_local_payload_;
  }
  [[nodiscard]] constexpr ByteCount overflow_payload_capacity() const noexcept {
    return overflow_payload_capacity_;
  }
  [[nodiscard]] constexpr PageNumber locking_page() const noexcept { return locking_page_; }

 private:
  constexpr BtreePageGeometry(ByteCount page_size, ByteCount usable_size,
                              ByteCount minimum_local_payload,
                              ByteCount maximum_index_local_payload,
                              ByteCount maximum_table_leaf_local_payload,
                              ByteCount overflow_payload_capacity, PageNumber locking_page) noexcept
      : page_size_(page_size),
        usable_size_(usable_size),
        minimum_local_payload_(minimum_local_payload),
        maximum_index_local_payload_(maximum_index_local_payload),
        maximum_table_leaf_local_payload_(maximum_table_leaf_local_payload),
        overflow_payload_capacity_(overflow_payload_capacity),
        locking_page_(locking_page) {}

  ByteCount page_size_;
  ByteCount usable_size_;
  ByteCount minimum_local_payload_;
  ByteCount maximum_index_local_payload_;
  ByteCount maximum_table_leaf_local_payload_;
  ByteCount overflow_payload_capacity_;
  PageNumber locking_page_;
};

enum class BtreePageType : std::uint8_t {
  InteriorIndex = 0x02,
  InteriorTable = 0x05,
  LeafIndex = 0x0a,
  LeafTable = 0x0d,
};

[[nodiscard]] constexpr std::size_t ComputeBtreeLocalPayloadSize(
    BtreePageGeometry geometry, BtreePageType type, std::size_t payload_size) noexcept {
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

class BtreePageView;

class BtreeCellView final {
 public:
  [[nodiscard]] constexpr std::optional<PageNumber> left_child() const noexcept {
    return left_child_;
  }
  [[nodiscard]] constexpr std::optional<std::int64_t> rowid() const noexcept { return rowid_; }
  [[nodiscard]] constexpr ByteCount payload_size() const noexcept { return payload_size_; }
  [[nodiscard]] constexpr ByteView local_payload() const noexcept { return local_payload_; }
  [[nodiscard]] constexpr std::optional<PageNumber> first_overflow_page() const noexcept {
    return first_overflow_page_;
  }
  [[nodiscard]] constexpr ByteCount encoded_size() const noexcept { return encoded_size_; }

 private:
  friend class BtreePageView;

  constexpr BtreeCellView(std::optional<PageNumber> left_child, std::optional<std::int64_t> rowid,
                          ByteCount payload_size, ByteView local_payload,
                          std::optional<PageNumber> first_overflow_page,
                          ByteCount encoded_size) noexcept
      : left_child_(left_child),
        rowid_(rowid),
        payload_size_(payload_size),
        local_payload_(local_payload),
        first_overflow_page_(first_overflow_page),
        encoded_size_(encoded_size) {}

  std::optional<PageNumber> left_child_;
  std::optional<std::int64_t> rowid_;
  ByteCount payload_size_;
  ByteView local_payload_;
  std::optional<PageNumber> first_overflow_page_;
  ByteCount encoded_size_;
};

struct BtreeFreeblock {
  ByteCount offset;
  ByteCount size;
};

class BtreeFreeblockCursor final {
 public:
  [[nodiscard]] std::optional<BtreeFreeblock> Next() noexcept;

 private:
  friend class BtreePageFreeSpace;

  constexpr BtreeFreeblockCursor(ByteView page, std::uint16_t next_offset) noexcept
      : page_(page), next_offset_(next_offset) {}

  ByteView page_;
  std::uint16_t next_offset_;
};

class BtreePageFreeSpace final {
 public:
  [[nodiscard]] constexpr ByteCount total() const noexcept { return total_; }
  [[nodiscard]] constexpr BtreeFreeblockCursor freeblocks() const noexcept {
    return BtreeFreeblockCursor{page_, first_freeblock_};
  }

 private:
  friend class BtreePageView;

  constexpr BtreePageFreeSpace(ByteView page, std::uint16_t first_freeblock,
                               ByteCount total) noexcept
      : page_(page), first_freeblock_(first_freeblock), total_(total) {}

  ByteView page_;
  std::uint16_t first_freeblock_;
  ByteCount total_;
};

struct BtreePageSearchResult {
  std::size_t cell_index;
  std::size_t insertion_index;
  int comparison;
};

struct IndexInt64ProbeOptions {
  std::int64_t target = 0;
  int prefix_bias = 0;
  bool descending = false;
  bool allow_const_ints = true;
};

struct IndexTwoInt64ProbeOptions {
  std::int64_t target0 = 0;
  std::int64_t target1 = 0;
  int prefix_bias = 0;
  bool descending0 = false;
  bool descending1 = false;
  bool allow_const_ints = true;
  bool has_third_int64 = false;
  std::int64_t target2 = 0;
  bool descending2 = false;
};

struct IndexTextProbeOptions {
  std::string_view target{};
  int prefix_bias = 0;
  bool descending = false;
  bool allow_const_ints = true;
  bool has_second_int64 = false;
  std::int64_t target1 = 0;
  bool descending1 = false;
  bool has_third_int64 = false;
  std::int64_t target2 = 0;
  bool descending2 = false;
  bool has_precomputed_words = false;
  std::uint64_t target_w0 = 0;
  std::uint64_t target_w1 = 0;
};

struct IndexLeafInt64Bounds {
  std::int64_t k_first = 0;
  std::int64_t k_last = 0;
};

struct BtreeHeaderHintWords {
  std::uint64_t word0 = 0;
  std::uint64_t word1 = 0;
};

struct BtreeCachedHeaderFields {
  BtreePageType type = BtreePageType::LeafTable;
  std::uint8_t fragmented_free_bytes = 0;
  std::uint16_t first_freeblock = 0;
  std::size_t cell_count = 0;
  std::size_t cell_content_offset = 0;
  std::size_t cell_pointer_array_offset = 0;
  std::optional<PageNumber> rightmost_child{};
};

struct TableLeafRowidBounds {
  std::int64_t k_first = 0;
  std::int64_t k_last = 0;
  bool dense = false;
};

struct InteriorRowidRange {
  std::size_t lo = 0;
  std::size_t hi = 0;
};

struct RawInteriorTablePage {
  ByteView page{};
  std::size_t cell_pointer_array_offset = 0U;
  std::size_t cell_content_offset = 0U;
  std::size_t usable_size = 0U;
  std::uint32_t locking_page = 0U;
};

struct RawIndexPageView {
  ByteView page{};
  std::size_t cell_pointer_array_offset = 0U;
  std::size_t cell_count = 0U;
  std::size_t cell_content_offset = 0U;
  std::size_t usable_size = 0U;
  std::size_t max_local = 0U;
  std::uint32_t locking_page = 0U;
  bool is_leaf = false;
};

namespace btree_internal {
class BtreeWriterCore;
}  // namespace btree_internal

struct BtreeCellSpan {
  ByteCount offset;
  ByteCount encoded_size;
};

class BtreePageView final {
 public:
  [[nodiscard]] static Result<BtreePageView> Parse(ByteView page, PageNumber page_number,
                                                   BtreePageGeometry geometry);
  [[nodiscard]] static constexpr std::uint64_t HeaderHintKey(
      PageNumber page_number, const BtreePageGeometry& geometry) noexcept {
    return (static_cast<std::uint64_t>(page_number.value()) << 32U) |
           (static_cast<std::uint64_t>(geometry.usable_size().value() - 1U) << 16U) |
           static_cast<std::uint64_t>(geometry.page_size().value() - 1U);
  }
  [[nodiscard]] static constexpr BtreeCachedHeaderFields DecodeHeaderHint(
      BtreeHeaderHintWords words) noexcept {
    const auto raw_content = static_cast<std::size_t>((words.word0 >> 48U) & 0xFFFFU);
    return BtreeCachedHeaderFields{
        .type = static_cast<BtreePageType>(static_cast<std::uint8_t>(words.word0 & 0xFFU)),
        .fragmented_free_bytes = static_cast<std::uint8_t>((words.word0 >> 8U) & 0xFFU),
        .first_freeblock = static_cast<std::uint16_t>((words.word0 >> 16U) & 0xFFFFU),
        .cell_count = static_cast<std::size_t>((words.word0 >> 32U) & 0xFFFFU),
        .cell_content_offset = raw_content == 0U ? 65536U : raw_content,
        .cell_pointer_array_offset = static_cast<std::size_t>((words.word1 >> 33U) & 0xFFFFU),
        .rightmost_child = ((words.word1 >> 32U) & 1U) != 0U
                               ? std::optional<PageNumber>{PageNumber{
                                     static_cast<std::uint32_t>(words.word1 & 0xFFFFFFFFU)}}
                               : std::nullopt,
    };
  }
  [[nodiscard]] static constexpr std::uint64_t EncodeHeaderHintWord0(
      const BtreeCachedHeaderFields& fields) noexcept {
    const std::uint64_t raw_content = fields.cell_content_offset == 65536U
                                          ? 0U
                                          : static_cast<std::uint64_t>(fields.cell_content_offset);
    return static_cast<std::uint64_t>(static_cast<std::uint8_t>(fields.type)) |
           (static_cast<std::uint64_t>(fields.fragmented_free_bytes) << 8U) |
           (static_cast<std::uint64_t>(fields.first_freeblock) << 16U) |
           (static_cast<std::uint64_t>(fields.cell_count) << 32U) | (raw_content << 48U);
  }
  [[nodiscard]] static constexpr BtreePageView FromCachedHeader(ByteView page,
                                                                PageNumber page_number,
                                                                const BtreePageGeometry& geometry,
                                                                std::uint64_t word0,
                                                                std::uint64_t word1) noexcept {
    const BtreeCachedHeaderFields fields =
        DecodeHeaderHint(BtreeHeaderHintWords{.word0 = word0, .word1 = word1});
    return BtreePageView{
        page,
        page_number,
        geometry,
        fields.type,
        fields.cell_pointer_array_offset,
        fields.cell_count,
        fields.cell_content_offset,
        fields.first_freeblock,
        fields.fragmented_free_bytes,
        fields.rightmost_child,
    };
  }
  void EncodeHeaderHint(std::uint64_t& word0_out, std::uint64_t& word1_out) const noexcept {
    word0_out = EncodeHeaderHintWord0(BtreeCachedHeaderFields{
        .type = type_,
        .fragmented_free_bytes = fragmented_free_bytes_,
        .first_freeblock = first_freeblock_,
        .cell_count = cell_count_,
        .cell_content_offset = cell_content_offset_,
    });
    word1_out =
        (rightmost_child_.has_value()
             ? (static_cast<std::uint64_t>(rightmost_child_->value()) | (std::uint64_t{1} << 32U))
             : 0U) |
        (static_cast<std::uint64_t>(cell_pointer_array_offset_) << 33U);
  }

  [[nodiscard]] constexpr PageNumber page_number() const noexcept { return page_number_; }
  [[nodiscard]] constexpr BtreePageType type() const noexcept { return type_; }
  [[nodiscard]] constexpr bool is_leaf() const noexcept {
    return type_ == BtreePageType::LeafIndex || type_ == BtreePageType::LeafTable;
  }
  [[nodiscard]] constexpr bool is_table() const noexcept {
    return type_ == BtreePageType::InteriorTable || type_ == BtreePageType::LeafTable;
  }
  [[nodiscard]] constexpr std::size_t cell_count() const noexcept { return cell_count_; }
  [[nodiscard]] constexpr ByteCount cell_content_offset() const noexcept {
    return ByteCount{cell_content_offset_};
  }
  [[nodiscard]] constexpr ByteCount fragmented_free_bytes() const noexcept {
    return ByteCount{fragmented_free_bytes_};
  }
  [[nodiscard]] constexpr std::optional<PageNumber> rightmost_child() const noexcept {
    return rightmost_child_;
  }
  [[nodiscard]] Result<ByteCount> cell_offset(std::size_t index) const;
  [[nodiscard]] Result<BtreeCellSpan> cell_span(std::size_t index) const;
  [[nodiscard]] Result<BtreeCellView> cell(std::size_t index) const;
  [[nodiscard]] bool TryDecodeTableLeafLocalCellFast(std::size_t index, ByteView& local_payload_out,
                                                     std::int64_t& rowid_out) const noexcept {
    if (type_ != BtreePageType::LeafTable || index >= cell_count_) [[unlikely]] {
      return false;
    }
    if (TryDecodeRawTableLeafLocalCell(page_, cell_pointer_array_offset_, cell_content_offset_,
                                       geometry_.usable_size().value(), index, local_payload_out,
                                       rowid_out)) [[likely]] {
      return true;
    }
    return TryDecodeLeafLocalCellSlow(index, local_payload_out, &rowid_out);
  }
  [[nodiscard]] bool TryDecodeIndexLeafLocalCellFast(std::size_t index,
                                                     ByteView& local_payload_out) const noexcept {
    if (type_ != BtreePageType::LeafIndex || index >= cell_count_) [[unlikely]] {
      return false;
    }
    const std::size_t usable_size = geometry_.usable_size().value();
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, page_.data() + cell_pointer_array_offset_ + (index * 2U),
                sizeof(raw_off));
    const std::size_t offset =
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
    if (offset < cell_content_offset_ || offset > usable_size - 4U) [[unlikely]] {
      return false;
    }
    const std::byte* const ptr = page_.data() + offset;
    const std::size_t avail = usable_size - offset;
    const auto p0 = std::to_integer<std::uint8_t>(ptr[0]);
    std::size_t payload_size = p0;
    std::size_t p_hdr = 1U;
    if (p0 >= 0x80U) {
      const auto p1 = std::to_integer<std::uint8_t>(ptr[1]);
      if (p1 >= 0x80U) {
        return TryDecodeLeafLocalCellSlow(index, local_payload_out, nullptr);
      }
      payload_size = (static_cast<std::size_t>(p0 & 0x7FU) << 7U) | p1;
      p_hdr = 2U;
    }
    if (payload_size <= geometry_.maximum_index_local_payload().value() &&
        p_hdr + payload_size <= avail) [[likely]] {
      local_payload_out = ByteView{ptr + p_hdr, payload_size};
      return true;
    }
    return TryDecodeLeafLocalCellSlow(index, local_payload_out, nullptr);
  }
  [[nodiscard]] bool TryDecodeLeafLocalCell(std::size_t index, ByteView& local_payload_out,
                                            std::int64_t* rowid_out = nullptr) const noexcept {
    if (!is_leaf() || index >= cell_count_) {
      return false;
    }
    const std::size_t usable_size = geometry_.usable_size().value();
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, page_.data() + cell_pointer_array_offset_ + (index * 2U),
                sizeof(raw_off));
    const std::size_t offset =
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
    if (offset < cell_content_offset_ || offset > usable_size - 4U) {
      return false;
    }
    const std::byte* const ptr = page_.data() + offset;
    const std::size_t avail = usable_size - offset;
    const auto b0 = std::to_integer<std::uint8_t>(ptr[0]);
    if (b0 < 0x80U) {
      const std::size_t payload_size = b0;
      std::size_t cursor = 1U;
      if (type_ == BtreePageType::LeafTable) {
        if (cursor >= avail) {
          return false;
        }
        const auto r0 = std::to_integer<std::uint8_t>(ptr[1]);
        if (r0 < 0x80U) {
          if (rowid_out != nullptr) {
            *rowid_out = static_cast<std::int64_t>(r0);
          }
          cursor = 2U;
        } else if (avail >= 3U && std::to_integer<std::uint8_t>(ptr[2]) < 0x80U) {
          if (rowid_out != nullptr) {
            *rowid_out = static_cast<std::int64_t>(
                (static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) |
                static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(ptr[2])));
          }
          cursor = 3U;
        } else if (avail >= 4U && std::to_integer<std::uint8_t>(ptr[3]) < 0x80U) {
          if (rowid_out != nullptr) {
            *rowid_out = static_cast<std::int64_t>(
                (static_cast<std::uint64_t>(r0 & 0x7FU) << 14U) |
                (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(ptr[2]) & 0x7FU) << 7U) |
                static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(ptr[3])));
          }
          cursor = 4U;
        } else {
          return TryDecodeLeafLocalCellSlow(index, local_payload_out, rowid_out);
        }
        if (payload_size > geometry_.maximum_table_leaf_local_payload().value()) {
          return false;
        }
      } else {
        if (payload_size > geometry_.maximum_index_local_payload().value()) {
          return false;
        }
        if (cursor + payload_size < 4U && 4U > avail) {
          return false;
        }
      }
      if (cursor > avail || payload_size > avail - cursor) {
        return false;
      }
      local_payload_out = ByteView{ptr + cursor, payload_size};
      return true;
    }
    return TryDecodeLeafLocalCellSlow(index, local_payload_out, rowid_out);
  }
  [[nodiscard]] bool TryDecodeIndexLocalCell(std::size_t index,
                                             ByteView& local_payload_out) const noexcept;
  [[nodiscard]] bool TryReadInteriorChild(std::size_t child_slot,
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
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, page_.data() + cell_pointer_array_offset_ + (child_slot * 2U),
                sizeof(raw_off));
    const std::size_t offset =
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
    if (offset < cell_content_offset_ || offset > usable_size - 5U) {
      return false;
    }
    std::uint32_t raw_le = 0U;
    std::memcpy(&raw_le, page_.data() + offset, sizeof(raw_le));
    const std::uint32_t raw =
        std::endian::native == std::endian::little ? std::byteswap(raw_le) : raw_le;
    if (raw == 0U || raw > 0xfffffffeU || raw == geometry_.locking_page().value()) {
      return false;
    }
    child_out = PageNumber{raw};
    return true;
  }
  [[nodiscard]] bool TrySearchIndexInt64(IndexInt64ProbeOptions options,
                                         BtreePageSearchResult& result) const noexcept;
  [[nodiscard]] bool TrySearchIndexInt64Range(IndexInt64ProbeOptions options, std::uint32_t lo,
                                              std::uint32_t hi,
                                              BtreePageSearchResult& result) const noexcept;
  [[nodiscard]] bool TryBuildIndexInt64Pivots(
      bool allow_const_ints, bool descending,
      std::span<std::int64_t, 15> pivots_out) const noexcept;
  [[nodiscard]] bool TrySearchIndexTwoInt64(IndexTwoInt64ProbeOptions options,
                                            BtreePageSearchResult& result) const noexcept;
  [[nodiscard]] bool TrySearchIndexTwoInt64Range(IndexTwoInt64ProbeOptions options,
                                                 std::uint32_t lo, std::uint32_t hi,
                                                 BtreePageSearchResult& result) const noexcept;
  [[nodiscard]] bool TryBuildIndexInt64LeafBounds(bool allow_const_ints, bool descending,
                                                  IndexLeafInt64Bounds& out) const noexcept;
  [[nodiscard]] bool TrySearchIndexTextBinary(IndexTextProbeOptions options,
                                              BtreePageSearchResult& result) const noexcept;
  [[nodiscard]] bool TrySearchIndexTextBinaryRange(IndexTextProbeOptions options, std::uint32_t lo,
                                                   std::uint32_t hi,
                                                   BtreePageSearchResult& result) const noexcept;
  [[nodiscard]] bool TryCompareIndexCellInt64(std::size_t index, IndexInt64ProbeOptions options,
                                              int& cmp_out) const noexcept;
  [[nodiscard]] Result<BtreePageSearchResult> SearchRowid(std::int64_t rowid) const;
  [[nodiscard]] bool TrySearchRowid(std::int64_t rowid,
                                    BtreePageSearchResult& result) const noexcept;
  [[nodiscard]] bool TryBuildTableLeafBounds(TableLeafRowidBounds& bounds_out) const noexcept;
  [[nodiscard]] bool TryPeekLeafRowidWithBounds(std::int64_t rowid, TableLeafRowidBounds bounds,
                                                bool& found_out,
                                                ByteView& local_payload_out) const noexcept;
  [[nodiscard]] bool TryBuildTableInteriorPivots(
      std::span<std::int64_t, 15> pivots_out) const noexcept;
  [[nodiscard]] bool TrySearchInteriorRowidRange(std::int64_t rowid, InteriorRowidRange range,
                                                 std::size_t& insertion_index_out) const noexcept;
  [[nodiscard]] Result<BtreePageFreeSpace> AnalyzeFreeSpace() const;
  [[nodiscard]] constexpr std::uint16_t first_freeblock() const noexcept {
    return first_freeblock_;
  }

  [[nodiscard]] static bool TryDecodeRawTableLeafLocalCell(
      ByteView page, std::size_t cell_pointer_array_offset, std::size_t cell_content_offset,
      std::size_t usable_size, std::size_t index, ByteView& local_payload_out,
      std::int64_t& rowid_out, std::size_t* cell_offset_out = nullptr) noexcept {
    if (usable_size < 480U || page.size() < usable_size ||
        cell_pointer_array_offset > usable_size ||
        index >= ((usable_size - cell_pointer_array_offset) >> 1U)) [[unlikely]] {
      return false;
    }
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, page.data() + cell_pointer_array_offset + (index * 2U), sizeof(raw_off));
    const std::size_t offset =
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
    if (offset < cell_content_offset || offset > usable_size - 4U) [[unlikely]] {
      return false;
    }
    const std::byte* const ptr = page.data() + offset;
    const std::size_t avail = usable_size - offset;
    const auto p0 = std::to_integer<std::uint8_t>(ptr[0]);
    std::size_t payload_size = p0;
    std::size_t rid_off = 1U;
    if (p0 >= 0x80U) [[unlikely]] {
      const auto p1 = std::to_integer<std::uint8_t>(ptr[1]);
      if (p1 >= 0x80U) [[unlikely]] {
        return false;
      }
      payload_size = (static_cast<std::size_t>(p0 & 0x7FU) << 7U) | p1;
      if (payload_size > usable_size - 35U) [[unlikely]] {
        return false;
      }
      rid_off = 2U;
    }
    const auto r0 = std::to_integer<std::uint8_t>(ptr[rid_off]);
    std::size_t cursor = rid_off + 1U;
    std::uint64_t rid = r0;
    if (r0 >= 0x80U) {
      const auto r1 = std::to_integer<std::uint8_t>(ptr[rid_off + 1U]);
      rid = (static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) | (r1 & 0x7FU);
      cursor = rid_off + 2U;
      if (r1 >= 0x80U) {
        if (avail < rid_off + 3U) [[unlikely]] {
          return false;
        }
        const auto r2 = std::to_integer<std::uint8_t>(ptr[rid_off + 2U]);
        rid = (rid << 7U) | (r2 & 0x7FU);
        cursor = rid_off + 3U;
        if (r2 >= 0x80U) {
          if (avail < rid_off + 4U) [[unlikely]] {
            return false;
          }
          const auto r3 = std::to_integer<std::uint8_t>(ptr[rid_off + 3U]);
          if (r3 >= 0x80U) [[unlikely]] {
            return false;
          }
          rid = (rid << 7U) | r3;
          cursor = rid_off + 4U;
        }
      }
    }
    if (cursor + payload_size > avail) [[unlikely]] {
      return false;
    }
    rowid_out = static_cast<std::int64_t>(rid);
    if (cell_offset_out != nullptr) {
      *cell_offset_out = offset;
    }
    local_payload_out = ByteView{ptr + cursor, payload_size};
    return true;
  }

 private:
  friend class BtreeDatabase;
  friend class btree_internal::BtreeWriterCore;

  [[nodiscard]] static bool TrySearchRawIndexTwoInt64Range(const RawIndexPageView& page,
                                                           IndexTwoInt64ProbeOptions options,
                                                           std::uint32_t lo, std::uint32_t hi,
                                                           BtreePageSearchResult& result) noexcept;
  [[nodiscard]] static bool TrySearchRawIndexTextBinaryRange(
      const RawIndexPageView& page, IndexTextProbeOptions options, std::uint32_t lo,
      std::uint32_t hi, BtreePageSearchResult& result) noexcept;

  [[nodiscard]] static bool TrySearchRawInteriorRowidRange(
      const RawInteriorTablePage& page, std::int64_t rowid, InteriorRowidRange range,
      std::size_t& insertion_index_out) noexcept;
  [[nodiscard]] bool TryDecodeLeafLocalCellSlow(std::size_t index, ByteView& local_payload_out,
                                                std::int64_t* rowid_out) const noexcept;

  constexpr BtreePageView(ByteView page, PageNumber page_number, BtreePageGeometry geometry,
                          BtreePageType type, std::size_t cell_pointer_array_offset,
                          std::size_t cell_count, std::size_t cell_content_offset,
                          std::uint16_t first_freeblock, std::uint8_t fragmented_free_bytes,
                          std::optional<PageNumber> rightmost_child) noexcept
      : page_(page),
        page_number_(page_number),
        geometry_(geometry),
        type_(type),
        cell_pointer_array_offset_(cell_pointer_array_offset),
        cell_count_(cell_count),
        cell_content_offset_(cell_content_offset),
        first_freeblock_(first_freeblock),
        fragmented_free_bytes_(fragmented_free_bytes),
        rightmost_child_(rightmost_child) {}

  ByteView page_;
  PageNumber page_number_;
  BtreePageGeometry geometry_;
  BtreePageType type_;
  std::size_t cell_pointer_array_offset_;
  std::size_t cell_count_;
  std::size_t cell_content_offset_;
  std::uint16_t first_freeblock_;
  std::uint8_t fragmented_free_bytes_;
  std::optional<PageNumber> rightmost_child_;
};

class OverflowPageView final {
 public:
  [[nodiscard]] static Result<OverflowPageView> Parse(ByteView page, BtreePageGeometry geometry);
  [[nodiscard]] static Result<std::optional<PageNumber>> DecodeNextPage(
      std::span<const std::byte, sizeof(std::uint32_t)> link, BtreePageGeometry geometry);

  [[nodiscard]] constexpr std::optional<PageNumber> next_page() const noexcept {
    return next_page_;
  }
  [[nodiscard]] constexpr ByteView payload() const noexcept { return payload_; }

 private:
  constexpr OverflowPageView(std::optional<PageNumber> next_page, ByteView payload) noexcept
      : next_page_(next_page), payload_(payload) {}

  std::optional<PageNumber> next_page_;
  ByteView payload_;
};

class FreelistTrunkView final {
 public:
  [[nodiscard]] static Result<FreelistTrunkView> Parse(ByteView page, BtreePageGeometry geometry);

  [[nodiscard]] constexpr std::optional<PageNumber> next_trunk() const noexcept {
    return next_trunk_;
  }
  [[nodiscard]] constexpr std::size_t leaf_count() const noexcept { return leaf_count_; }
  [[nodiscard]] Result<PageNumber> leaf_page(std::size_t index) const;

 private:
  constexpr FreelistTrunkView(ByteView page, BtreePageGeometry geometry,
                              std::optional<PageNumber> next_trunk, std::size_t leaf_count) noexcept
      : page_(page), geometry_(geometry), next_trunk_(next_trunk), leaf_count_(leaf_count) {}

  ByteView page_;
  BtreePageGeometry geometry_;
  std::optional<PageNumber> next_trunk_;
  std::size_t leaf_count_;
};

enum class PointerMapType : std::uint8_t {
  RootPage = 1,
  FreePage = 2,
  FirstOverflow = 3,
  LaterOverflow = 4,
  BtreeChild = 5,
};

struct PointerMapEntry {
  PointerMapType type;
  std::optional<PageNumber> parent;
};

[[nodiscard]] Result<PageNumber> PointerMapPageFor(PageNumber target, BtreePageGeometry geometry);
[[nodiscard]] Result<bool> IsPointerMapPage(PageNumber page_number, BtreePageGeometry geometry);

class PointerMapView final {
 public:
  [[nodiscard]] static Result<PointerMapView> Parse(ByteView page, PageNumber page_number,
                                                    BtreePageGeometry geometry);

  [[nodiscard]] Result<PointerMapEntry> entry(PageNumber target) const;
  // Validates encoded fields but leaves parent semantics to the consumer.
  [[nodiscard]] Result<PointerMapEntry> raw_entry(PageNumber target) const;

 private:
  constexpr PointerMapView(ByteView page, PageNumber page_number,
                           BtreePageGeometry geometry) noexcept
      : page_(page), page_number_(page_number), geometry_(geometry) {}

  ByteView page_;
  PageNumber page_number_;
  BtreePageGeometry geometry_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_STORAGE_BTREE_PAGE_HPP_
