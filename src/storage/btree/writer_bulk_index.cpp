#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "writer_internal.hpp"

namespace modern_sqlite::btree_internal {
namespace {

struct EncodedIntSpec {
  std::uint8_t serial_type = 0;
  std::uint8_t byte_len = 0;
};

[[nodiscard]] constexpr EncodedIntSpec IntSerialSpecFormat4(std::int64_t value) noexcept {
  if (value == 0) {
    return EncodedIntSpec{.serial_type = 8U, .byte_len = 0U};
  }
  if (value == 1) {
    return EncodedIntSpec{.serial_type = 9U, .byte_len = 0U};
  }
  if (value >= -128 && value <= 127) {
    return EncodedIntSpec{.serial_type = 1U, .byte_len = 1U};
  }
  if (value >= -32768 && value <= 32767) {
    return EncodedIntSpec{.serial_type = 2U, .byte_len = 2U};
  }
  if (value >= -8388608 && value <= 8388607) {
    return EncodedIntSpec{.serial_type = 3U, .byte_len = 3U};
  }
  if (value >= std::numeric_limits<std::int32_t>::min() &&
      value <= std::numeric_limits<std::int32_t>::max()) {
    return EncodedIntSpec{.serial_type = 4U, .byte_len = 4U};
  }
  if (value >= -140737488355328LL && value <= 140737488355327LL) {
    return EncodedIntSpec{.serial_type = 5U, .byte_len = 6U};
  }
  return EncodedIntSpec{.serial_type = 6U, .byte_len = 8U};
}

inline void WriteBigEndianSigned(std::byte* dst, std::int64_t value, EncodedIntSpec spec) noexcept {
  const auto bits = std::bit_cast<std::uint64_t>(value);
  switch (spec.byte_len) {
    case 0U:
      return;
    case 1U:
      dst[0] = static_cast<std::byte>(bits & 0xFFU);
      return;
    case 2U: {
      const auto u16 = static_cast<std::uint16_t>(bits);
      const std::uint16_t be =
          std::endian::native == std::endian::little ? std::byteswap(u16) : u16;
      std::memcpy(dst, &be, sizeof(be));
      return;
    }
    case 3U:
      dst[0] = static_cast<std::byte>((bits >> 16U) & 0xFFU);
      dst[1] = static_cast<std::byte>((bits >> 8U) & 0xFFU);
      dst[2] = static_cast<std::byte>(bits & 0xFFU);
      return;
    case 4U: {
      const auto u32 = static_cast<std::uint32_t>(bits);
      const std::uint32_t be =
          std::endian::native == std::endian::little ? std::byteswap(u32) : u32;
      std::memcpy(dst, &be, sizeof(be));
      return;
    }
    case 6U: {
      dst[0] = static_cast<std::byte>((bits >> 40U) & 0xFFU);
      dst[1] = static_cast<std::byte>((bits >> 32U) & 0xFFU);
      const auto low32 = static_cast<std::uint32_t>(bits);
      const std::uint32_t be =
          std::endian::native == std::endian::little ? std::byteswap(low32) : low32;
      std::memcpy(dst + 2U, &be, sizeof(be));
      return;
    }
    default: {
      const std::uint64_t be =
          std::endian::native == std::endian::little ? std::byteswap(bits) : bits;
      std::memcpy(dst, &be, sizeof(be));
      return;
    }
  }
}

[[nodiscard]] constexpr std::size_t LeafCellSize(BulkIndexInt64Pair pair) noexcept {
  const EncodedIntSpec s0 = IntSerialSpecFormat4(pair.key);
  const EncodedIntSpec s1 = IntSerialSpecFormat4(pair.rowid);
  // 1B payload length varint + 3B record header + body bytes (always 4..20 bytes).
  return 4U + static_cast<std::size_t>(s0.byte_len) + static_cast<std::size_t>(s1.byte_len);
}

[[nodiscard]] constexpr std::size_t InteriorCellSize(BulkIndexInt64Pair pair) noexcept {
  return 4U + LeafCellSize(pair);
}

inline void WriteLeafIndexCell(std::byte* dst, BulkIndexInt64Pair pair) noexcept {
  const EncodedIntSpec s0 = IntSerialSpecFormat4(pair.key);
  const EncodedIntSpec s1 = IntSerialSpecFormat4(pair.rowid);
  const auto payload_len =
      static_cast<std::uint8_t>(3U + static_cast<std::size_t>(s0.byte_len) + s1.byte_len);
  dst[0] = static_cast<std::byte>(payload_len);
  dst[1] = std::byte{3};
  dst[2] = static_cast<std::byte>(s0.serial_type);
  dst[3] = static_cast<std::byte>(s1.serial_type);
  WriteBigEndianSigned(dst + 4U, pair.key, s0);
  WriteBigEndianSigned(dst + 4U + s0.byte_len, pair.rowid, s1);
}

inline void WriteU16Be(std::byte* dst, std::uint16_t value) noexcept {
  const std::uint16_t be =
      std::endian::native == std::endian::little ? std::byteswap(value) : value;
  std::memcpy(dst, &be, sizeof(be));
}

inline void WriteU32Be(std::byte* dst, std::uint32_t value) noexcept {
  const std::uint32_t be =
      std::endian::native == std::endian::little ? std::byteswap(value) : value;
  std::memcpy(dst, &be, sizeof(be));
}

void WriteLeafIndexPageBytes(MutableByteView page, BtreePageGeometry geometry,
                             std::span<const BulkIndexInt64Pair> cells) noexcept {
  const std::size_t usable_size = geometry.usable_size().value();
  std::byte* const data = page.data();
  std::size_t content_off = usable_size;
  std::byte* ptr_slot = data + 8U;
  for (const BulkIndexInt64Pair& pair : cells) {
    const std::size_t csz = LeafCellSize(pair);
    content_off -= csz;
    WriteLeafIndexCell(data + content_off, pair);
    WriteU16Be(ptr_slot, static_cast<std::uint16_t>(content_off));
    ptr_slot += 2U;
  }
  const auto pointer_end = static_cast<std::size_t>(ptr_slot - data);
  if (content_off > pointer_end) {
    std::memset(data + pointer_end, 0, content_off - pointer_end);
  }
  if (usable_size < page.size()) {
    std::memset(data + usable_size, 0, page.size() - usable_size);
  }
  data[0] = std::byte{static_cast<std::uint8_t>(BtreePageType::kLeafIndex)};
  WriteU16Be(data + 1U, 0U);
  WriteU16Be(data + 3U, static_cast<std::uint16_t>(cells.size()));
  WriteU16Be(data + 5U, content_off == 65536U ? 0U : static_cast<std::uint16_t>(content_off));
  data[7] = std::byte{0};
}

struct InteriorEntry {
  PageNumber left_child;
  BulkIndexInt64Pair pair;
};

void WriteInteriorIndexPageBytes(MutableByteView page, BtreePageGeometry geometry,
                                 std::span<const InteriorEntry> cells,
                                 PageNumber rightmost_child) noexcept {
  const std::size_t usable_size = geometry.usable_size().value();
  std::byte* const data = page.data();
  std::size_t content_off = usable_size;
  std::byte* ptr_slot = data + 12U;
  for (const InteriorEntry& entry : cells) {
    const std::size_t csz = InteriorCellSize(entry.pair);
    content_off -= csz;
    WriteU32Be(data + content_off, entry.left_child.value());
    WriteLeafIndexCell(data + content_off + 4U, entry.pair);
    WriteU16Be(ptr_slot, static_cast<std::uint16_t>(content_off));
    ptr_slot += 2U;
  }
  const auto pointer_end = static_cast<std::size_t>(ptr_slot - data);
  if (content_off > pointer_end) {
    std::memset(data + pointer_end, 0, content_off - pointer_end);
  }
  if (usable_size < page.size()) {
    std::memset(data + usable_size, 0, page.size() - usable_size);
  }
  data[0] = std::byte{static_cast<std::uint8_t>(BtreePageType::kInteriorIndex)};
  WriteU16Be(data + 1U, 0U);
  WriteU16Be(data + 3U, static_cast<std::uint16_t>(cells.size()));
  WriteU16Be(data + 5U, content_off == 65536U ? 0U : static_cast<std::uint16_t>(content_off));
  data[7] = std::byte{0};
  WriteU32Be(data + 8U, rightmost_child.value());
}

}  // namespace

Result<bool> TryBulkBuildSortedInt64Index(Pager& pager, PageNumber root_page,
                                          BtreePageGeometry geometry,
                                          std::span<const BulkIndexInt64Pair> sorted_pairs) {
  const std::size_t usable_size = geometry.usable_size().value();
  const DatabaseHeader* const hdr = pager.header();
  if (hdr == nullptr || hdr->freelist_page_count() != 0U ||
      hdr->largest_root_page().value() != 0U || root_page.value() < 2U ||
      root_page == geometry.locking_page() || usable_size < 480U) {
    return false;
  }
  const std::uint32_t initial_page_count = pager.page_count();
  // Verify root is an empty leaf index page before allocating or mutating anything.
  {
    auto read_root = pager.ReadPage(root_page);
    if (!read_root.has_value()) {
      return std::unexpected(std::move(read_root.error()));
    }
    auto parsed = BtreePageView::Parse(read_root->frame().bytes(), root_page, geometry);
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    if (parsed->type() != BtreePageType::kLeafIndex || parsed->cell_count() != 0U ||
        parsed->first_freeblock() != 0U || parsed->fragmented_free_bytes().value() != 0U) {
      return false;
    }
  }
  if (sorted_pairs.empty()) {
    return true;
  }

  // Height-1 fast path: all entries fit directly in root_page.
  const std::size_t total_count = sorted_pairs.size();
  const std::size_t max_leaf_cells = (usable_size - 8U) / 6U;
  if (total_count <= max_leaf_cells) {
    std::size_t used = 8U;
    bool fits_single = true;
    for (const BulkIndexInt64Pair& pair : sorted_pairs) {
      used += 2U + LeafCellSize(pair);
      if (used > usable_size) {
        fits_single = false;
        break;
      }
    }
    if (fits_single) {
      auto write_root = pager.WritePage(root_page);
      if (!write_root.has_value()) {
        return std::unexpected(std::move(write_root.error()));
      }
      auto bytes = write_root->mutable_bytes();
      if (!bytes.has_value()) {
        return std::unexpected(std::move(bytes.error()));
      }
      WriteLeafIndexPageBytes(*bytes, geometry, sorted_pairs);
      return true;
    }
  }

  try {
    // Height >= 2: build leaf pages left-to-right, promoting separator entries into level.
    std::vector<InteriorEntry> level;
    level.reserve((total_count / 128U) + 4U);
    PageNumber rightmost_child{};

    std::size_t index = 0U;
    while (index < total_count) {
      std::size_t used = 8U;
      std::size_t end = index;
      while (end < total_count && (end - index) < max_leaf_cells) {
        const std::size_t add = 2U + LeafCellSize(sorted_pairs[end]);
        if (used + add > usable_size) {
          break;
        }
        used += add;
        ++end;
      }
      if (end == index) {
        return false;
      }
      // Never promote the final pair as a separator (every leaf page must have >= 1 cell).
      if (end == total_count - 1U) {
        if (end - index < 2U) {
          return false;
        }
        --end;
      }
      auto alloc = pager.AllocatePage();
      if (!alloc.has_value()) {
        return std::unexpected(std::move(alloc.error()));
      }
      const PageNumber leaf_page = alloc->frame().page_number();
      auto bytes = alloc->mutable_bytes();
      if (!bytes.has_value()) {
        return std::unexpected(std::move(bytes.error()));
      }
      WriteLeafIndexPageBytes(*bytes, geometry, sorted_pairs.subspan(index, end - index));
      if (end < total_count) {
        level.push_back(InteriorEntry{.left_child = leaf_page, .pair = sorted_pairs[end]});
        index = end + 1U;
      } else {
        rightmost_child = leaf_page;
        index = total_count;
      }
    }

    // Build interior levels bottom-up until the top level fits in root_page.
    const std::size_t max_interior_cells = (usable_size - 12U) / 10U;
    while (true) {
      bool fits_root = level.size() <= max_interior_cells;
      if (fits_root) {
        std::size_t used = 12U;
        for (const InteriorEntry& entry : level) {
          used += 2U + InteriorCellSize(entry.pair);
          if (used > usable_size) {
            fits_root = false;
            break;
          }
        }
      }
      if (fits_root) {
        auto write_root = pager.WritePage(root_page);
        if (!write_root.has_value()) {
          return std::unexpected(std::move(write_root.error()));
        }
        auto bytes = write_root->mutable_bytes();
        if (!bytes.has_value()) {
          return std::unexpected(std::move(bytes.error()));
        }
        WriteInteriorIndexPageBytes(*bytes, geometry, level, rightmost_child);
        if (pager.page_count() != initial_page_count) {
          auto page_one = pager.WritePage(PageNumber{1});
          if (!page_one.has_value()) {
            return std::unexpected(std::move(page_one.error()));
          }
          auto p1_bytes = page_one->mutable_bytes();
          if (!p1_bytes.has_value()) {
            return std::unexpected(std::move(p1_bytes.error()));
          }
          WriteU32Be(p1_bytes->data() + 28U, pager.page_count());
        }
        return true;
      }

      std::vector<InteriorEntry> next_level;
      next_level.reserve((level.size() / 64U) + 4U);
      PageNumber next_rightmost{};
      const std::size_t level_count = level.size();
      std::size_t pos = 0U;
      while (pos < level_count) {
        std::size_t used = 12U;
        std::size_t end = pos;
        while (end < level_count && (end - pos) < max_interior_cells) {
          const std::size_t add = 2U + InteriorCellSize(level[end].pair);
          if (used + add > usable_size) {
            break;
          }
          used += add;
          ++end;
        }
        if (end == pos) {
          return false;
        }
        if (end == level_count - 1U) {
          if (end - pos < 2U) {
            return false;
          }
          --end;
        }
        auto alloc = pager.AllocatePage();
        if (!alloc.has_value()) {
          return std::unexpected(std::move(alloc.error()));
        }
        const PageNumber interior_page = alloc->frame().page_number();
        auto bytes = alloc->mutable_bytes();
        if (!bytes.has_value()) {
          return std::unexpected(std::move(bytes.error()));
        }
        const PageNumber page_rightmost =
            (end < level_count) ? level[end].left_child : rightmost_child;
        WriteInteriorIndexPageBytes(*bytes, geometry,
                                    std::span<const InteriorEntry>{level}.subspan(pos, end - pos),
                                    page_rightmost);
        if (end < level_count) {
          next_level.push_back(InteriorEntry{.left_child = interior_page, .pair = level[end].pair});
          pos = end + 1U;
        } else {
          next_rightmost = interior_page;
          pos = level_count;
        }
      }
      level = std::move(next_level);
      rightmost_child = next_rightmost;
    }
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite::btree_internal
