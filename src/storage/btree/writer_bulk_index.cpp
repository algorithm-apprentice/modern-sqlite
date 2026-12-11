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
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "writer_internal.hpp"

namespace modern_sqlite::btree_internal {
namespace {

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

inline void WriteU64Be(std::byte* dst, std::uint64_t value) noexcept {
  const std::uint64_t be =
      std::endian::native == std::endian::little ? std::byteswap(value) : value;
  std::memcpy(dst, &be, sizeof(be));
}

struct Int64IndexCellTraits {
  using Pair = BulkIndexInt64Pair;
  static constexpr std::size_t kMinLeafCellBytes = 4U;
  static constexpr std::size_t kMinInteriorCellBytes = 8U;

  [[nodiscard]] static constexpr std::size_t LeafCellSize(Pair pair) noexcept {
    const RecordIntSpec s0 = SelectRecordIntSpec(pair.key, true);
    const RecordIntSpec s1 = SelectRecordIntSpec(pair.rowid, true);
    // 1B payload length varint + 3B record header + body bytes (always 4..20 bytes).
    return 4U + static_cast<std::size_t>(s0.byte_len) + static_cast<std::size_t>(s1.byte_len);
  }

  [[nodiscard]] static constexpr std::size_t InteriorCellSize(Pair pair) noexcept {
    return 4U + LeafCellSize(pair);
  }

  static void WriteLeafCell(std::byte* dst, Pair pair) noexcept {
    const RecordIntSpec s0 = SelectRecordIntSpec(pair.key, true);
    const RecordIntSpec s1 = SelectRecordIntSpec(pair.rowid, true);
    const auto payload_len =
        static_cast<std::uint8_t>(3U + static_cast<std::size_t>(s0.byte_len) + s1.byte_len);
    dst[0] = static_cast<std::byte>(payload_len);
    dst[1] = std::byte{3};
    dst[2] = static_cast<std::byte>(s0.serial_type);
    dst[3] = static_cast<std::byte>(s1.serial_type);
    EncodeRecordSignedInt(dst + 4U, pair.key, s0.byte_len);
    EncodeRecordSignedInt(dst + 4U + s0.byte_len, pair.rowid, s1.byte_len);
  }
};

struct RealIndexCellTraits {
  using Pair = BulkIndexRealPair;
  static constexpr std::size_t kMinLeafCellBytes = 4U;
  static constexpr std::size_t kMinInteriorCellBytes = 8U;

  [[nodiscard]] static constexpr std::size_t LeafCellSize(Pair pair) noexcept {
    const RecordIntSpec s1 = SelectRecordIntSpec(pair.rowid, true);
    if (pair.is_integer) {
      const RecordIntSpec s0 = SelectRecordIntSpec(pair.int_key, true);
      return 4U + static_cast<std::size_t>(s0.byte_len) + static_cast<std::size_t>(s1.byte_len);
    }
    // 1B payload length varint + 3B record header + 8B IEEE 754 double + rowid bytes (12..20
    // bytes).
    return 12U + static_cast<std::size_t>(s1.byte_len);
  }

  [[nodiscard]] static constexpr std::size_t InteriorCellSize(Pair pair) noexcept {
    return 4U + LeafCellSize(pair);
  }

  static void WriteLeafCell(std::byte* dst, Pair pair) noexcept {
    const RecordIntSpec s1 = SelectRecordIntSpec(pair.rowid, true);
    if (pair.is_integer) {
      const RecordIntSpec s0 = SelectRecordIntSpec(pair.int_key, true);
      const auto payload_len =
          static_cast<std::uint8_t>(3U + static_cast<std::size_t>(s0.byte_len) + s1.byte_len);
      dst[0] = static_cast<std::byte>(payload_len);
      dst[1] = std::byte{3};
      dst[2] = static_cast<std::byte>(s0.serial_type);
      dst[3] = static_cast<std::byte>(s1.serial_type);
      EncodeRecordSignedInt(dst + 4U, pair.int_key, s0.byte_len);
      EncodeRecordSignedInt(dst + 4U + s0.byte_len, pair.rowid, s1.byte_len);
      return;
    }
    const auto payload_len = static_cast<std::uint8_t>(11U + static_cast<std::size_t>(s1.byte_len));
    dst[0] = static_cast<std::byte>(payload_len);
    dst[1] = std::byte{3};
    dst[2] = std::byte{7};  // Serial type 7 = 8-byte IEEE 754 big-endian real
    dst[3] = static_cast<std::byte>(s1.serial_type);
    WriteU64Be(dst + 4U, std::bit_cast<std::uint64_t>(pair.key));
    EncodeRecordSignedInt(dst + 12U, pair.rowid, s1.byte_len);
  }
};

template <typename Traits>
struct BulkInteriorEntry {
  PageNumber left_child;
  typename Traits::Pair pair;
};

template <typename Traits>
void WriteLeafIndexPageBytes(MutableByteView page, BtreePageGeometry geometry,
                             std::span<const typename Traits::Pair> cells) noexcept {
  const std::size_t usable_size = geometry.usable_size().value();
  std::byte* const data = page.data();
  std::size_t content_off = usable_size;
  std::byte* ptr_slot = data + 8U;
  for (const typename Traits::Pair& pair : cells) {
    const std::size_t csz = Traits::LeafCellSize(pair);
    content_off -= csz;
    Traits::WriteLeafCell(data + content_off, pair);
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
  data[0] = std::byte{static_cast<std::uint8_t>(BtreePageType::LeafIndex)};
  WriteU16Be(data + 1U, 0U);
  WriteU16Be(data + 3U, static_cast<std::uint16_t>(cells.size()));
  WriteU16Be(data + 5U, content_off == 65536U ? 0U : static_cast<std::uint16_t>(content_off));
  data[7] = std::byte{0};
}

template <typename Traits>
void WriteInteriorIndexPageBytes(MutableByteView page, BtreePageGeometry geometry,
                                 std::span<const BulkInteriorEntry<Traits>> cells,
                                 PageNumber rightmost_child) noexcept {
  const std::size_t usable_size = geometry.usable_size().value();
  std::byte* const data = page.data();
  std::size_t content_off = usable_size;
  std::byte* ptr_slot = data + 12U;
  for (const BulkInteriorEntry<Traits>& entry : cells) {
    const std::size_t csz = Traits::InteriorCellSize(entry.pair);
    content_off -= csz;
    WriteU32Be(data + content_off, entry.left_child.value());
    Traits::WriteLeafCell(data + content_off + 4U, entry.pair);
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
  data[0] = std::byte{static_cast<std::uint8_t>(BtreePageType::InteriorIndex)};
  WriteU16Be(data + 1U, 0U);
  WriteU16Be(data + 3U, static_cast<std::uint16_t>(cells.size()));
  WriteU16Be(data + 5U, content_off == 65536U ? 0U : static_cast<std::uint16_t>(content_off));
  data[7] = std::byte{0};
  WriteU32Be(data + 8U, rightmost_child.value());
}

struct BulkPageAllocator {
  Pager& pager;
  BtreePageGeometry geometry;
  PageNumber root_page;
  std::uint32_t initial_page_count = 0U;
  std::uint32_t free_count = 0U;
  PageNumber first_trunk{};
  bool freelist_dirty = false;
  bool mutated = false;

  [[nodiscard]] Status Init() {
    initial_page_count = pager.page_count();
    auto p1 = pager.ReadPage(PageNumber{1U});
    if (!p1.has_value()) {
      return std::unexpected(std::move(p1.error()));
    }
    const ByteView bytes = p1->frame().bytes();
    first_trunk = PageNumber{LoadBigEndian<std::uint32_t>(bytes.subspan(32U, 4U).first<4U>())};
    free_count = LoadBigEndian<std::uint32_t>(bytes.subspan(36U, 4U).first<4U>());
    if (free_count >= initial_page_count) {
      return std::unexpected(
          Error::Create(ErrorCode::Corruption, "database freelist count exceeds its page count"));
    }
    return {};
  }

  [[nodiscard]] Result<WritePagePin> Allocate() {
    if (free_count == 0U) {
      auto alloc = pager.AllocatePage();
      if (!alloc.has_value()) {
        if (mutated) {
          pager.ReportWriteCoordinatorFailure(alloc.error().code());
        }
        return std::unexpected(std::move(alloc.error()));
      }
      mutated = true;
      return alloc;
    }
    const std::uint32_t page_count = pager.page_count();
    if (first_trunk.value() < 2U || first_trunk.value() > page_count ||
        first_trunk == geometry.locking_page() || first_trunk == root_page) {
      if (mutated) {
        pager.ReportWriteCoordinatorFailure(ErrorCode::Corruption);
      }
      return std::unexpected(
          Error::Create(ErrorCode::Corruption, "database freelist trunk reference is invalid"));
    }
    auto trunk_read = pager.ReadPage(first_trunk);
    if (!trunk_read.has_value()) {
      if (mutated) {
        pager.ReportWriteCoordinatorFailure(trunk_read.error().code());
      }
      return std::unexpected(std::move(trunk_read.error()));
    }
    auto trunk = FreelistTrunkView::Parse(trunk_read->frame().bytes(), geometry);
    if (!trunk.has_value()) {
      if (mutated) {
        pager.ReportWriteCoordinatorFailure(trunk.error().code());
      }
      return std::unexpected(std::move(trunk.error()));
    }
    const std::size_t leaf_count = trunk->leaf_count();
    if (leaf_count > 0U) {
      auto leaf = trunk->leaf_page(leaf_count - 1U);
      if (!leaf.has_value()) {
        if (mutated) {
          pager.ReportWriteCoordinatorFailure(leaf.error().code());
        }
        return std::unexpected(std::move(leaf.error()));
      }
      if (leaf->value() < 2U || leaf->value() > page_count || *leaf == geometry.locking_page() ||
          *leaf == first_trunk || *leaf == root_page) {
        if (mutated) {
          pager.ReportWriteCoordinatorFailure(ErrorCode::Corruption);
        }
        return std::unexpected(
            Error::Create(ErrorCode::Corruption, "database freelist leaf reference is invalid"));
      }
      {
        auto trunk_write = pager.WritePage(std::move(*trunk_read));
        if (!trunk_write.has_value()) {
          if (mutated) {
            pager.ReportWriteCoordinatorFailure(trunk_write.error().code());
          }
          return std::unexpected(std::move(trunk_write.error()));
        }
        auto trunk_bytes = trunk_write->mutable_bytes();
        if (!trunk_bytes.has_value()) {
          if (mutated) {
            pager.ReportWriteCoordinatorFailure(trunk_bytes.error().code());
          }
          return std::unexpected(std::move(trunk_bytes.error()));
        }
        WriteU32Be(trunk_bytes->data() + 4U, static_cast<std::uint32_t>(leaf_count - 1U));
      }
      --free_count;
      freelist_dirty = true;
      mutated = true;
      auto page_write = pager.WritePage(*leaf);
      if (!page_write.has_value()) {
        pager.ReportWriteCoordinatorFailure(page_write.error().code());
        return std::unexpected(std::move(page_write.error()));
      }
      return page_write;
    }
    const PageNumber next_trunk = trunk->next_trunk().value_or(PageNumber{0U});
    if ((free_count == 1U && next_trunk.value() != 0U) ||
        (free_count > 1U && next_trunk.value() == 0U)) {
      if (mutated) {
        pager.ReportWriteCoordinatorFailure(ErrorCode::Corruption);
      }
      return std::unexpected(
          Error::Create(ErrorCode::Corruption, "database freelist trunk chain length disagrees"));
    }
    auto trunk_write = pager.WritePage(std::move(*trunk_read));
    if (!trunk_write.has_value()) {
      if (mutated) {
        pager.ReportWriteCoordinatorFailure(trunk_write.error().code());
      }
      return std::unexpected(std::move(trunk_write.error()));
    }
    first_trunk = next_trunk;
    --free_count;
    freelist_dirty = true;
    mutated = true;
    return trunk_write;
  }

  [[nodiscard]] Status FlushPageOneHeader() {
    if (!freelist_dirty && pager.page_count() == initial_page_count) {
      return {};
    }
    auto page_one = pager.WritePage(PageNumber{1U});
    if (!page_one.has_value()) {
      pager.ReportWriteCoordinatorFailure(page_one.error().code());
      return std::unexpected(std::move(page_one.error()));
    }
    auto p1_bytes = page_one->mutable_bytes();
    if (!p1_bytes.has_value()) {
      pager.ReportWriteCoordinatorFailure(p1_bytes.error().code());
      return std::unexpected(std::move(p1_bytes.error()));
    }
    WriteU32Be(p1_bytes->data() + 28U, pager.page_count());
    if (freelist_dirty) {
      WriteU32Be(p1_bytes->data() + 32U, first_trunk.value());
      WriteU32Be(p1_bytes->data() + 36U, free_count);
    }
    return {};
  }
};

template <typename Traits>
Result<bool> TryBulkBuildSortedIndexImpl(Pager& pager, PageNumber root_page,
                                         BtreePageGeometry geometry,
                                         std::span<const typename Traits::Pair> sorted_pairs) {
  const std::size_t usable_size = geometry.usable_size().value();
  const DatabaseHeader* const hdr = pager.header();
  if (hdr == nullptr || hdr->largest_root_page().value() != 0U || root_page.value() < 2U ||
      root_page == geometry.locking_page() || usable_size < 480U) {
    return false;
  }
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
    if (parsed->type() != BtreePageType::LeafIndex || parsed->cell_count() != 0U ||
        parsed->first_freeblock() != 0U || parsed->fragmented_free_bytes().value() != 0U) {
      return false;
    }
  }
  if (sorted_pairs.empty()) {
    return true;
  }

  // Height-1 fast path: all entries fit directly in root_page.
  const std::size_t total_count = sorted_pairs.size();
  const std::size_t max_leaf_cells = (usable_size - 8U) / (Traits::kMinLeafCellBytes + 2U);
  if (total_count <= max_leaf_cells) {
    std::size_t used = 8U;
    bool fits_single = true;
    for (const typename Traits::Pair& pair : sorted_pairs) {
      used += 2U + Traits::LeafCellSize(pair);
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
      WriteLeafIndexPageBytes<Traits>(*bytes, geometry, sorted_pairs);
      return true;
    }
  }

  BulkPageAllocator allocator{
      .pager = pager,
      .geometry = geometry,
      .root_page = root_page,
  };
  if (auto init = allocator.Init(); !init.has_value()) {
    return std::unexpected(std::move(init.error()));
  }

  try {
    using Entry = BulkInteriorEntry<Traits>;
    // Height >= 2: build leaf pages left-to-right, promoting separator entries into level.
    std::vector<Entry> level;
    level.reserve((total_count / 128U) + 4U);
    PageNumber rightmost_child{};

    std::size_t index = 0U;
    while (index < total_count) {
      std::size_t used = 8U;
      std::size_t end = index;
      while (end < total_count && (end - index) < max_leaf_cells) {
        const std::size_t add = 2U + Traits::LeafCellSize(sorted_pairs[end]);
        if (used + add > usable_size) {
          break;
        }
        used += add;
        ++end;
      }
      if (end == index) {
        if (allocator.mutated) {
          pager.ReportWriteCoordinatorFailure(ErrorCode::Internal);
          return std::unexpected(
              Error::Create(ErrorCode::Internal, "bulk index leaf cell packing failed"));
        }
        return false;
      }
      // Never promote the final pair as a separator (every leaf page must have >= 1 cell).
      if (end == total_count - 1U) {
        if (end - index < 2U) {
          if (allocator.mutated) {
            pager.ReportWriteCoordinatorFailure(ErrorCode::Internal);
            return std::unexpected(
                Error::Create(ErrorCode::Internal, "bulk index leaf separator packing failed"));
          }
          return false;
        }
        --end;
      }
      auto alloc = allocator.Allocate();
      if (!alloc.has_value()) {
        return std::unexpected(std::move(alloc.error()));
      }
      const PageNumber leaf_page = alloc->frame().page_number();
      auto bytes = alloc->mutable_bytes();
      if (!bytes.has_value()) {
        pager.ReportWriteCoordinatorFailure(bytes.error().code());
        return std::unexpected(std::move(bytes.error()));
      }
      WriteLeafIndexPageBytes<Traits>(*bytes, geometry, sorted_pairs.subspan(index, end - index));
      if (end < total_count) {
        level.push_back(Entry{.left_child = leaf_page, .pair = sorted_pairs[end]});
        index = end + 1U;
      } else {
        rightmost_child = leaf_page;
        index = total_count;
      }
    }

    // Build interior levels bottom-up until the top level fits in root_page.
    const std::size_t max_interior_cells =
        (usable_size - 12U) / (Traits::kMinInteriorCellBytes + 2U);
    while (true) {
      bool fits_root = level.size() <= max_interior_cells;
      if (fits_root) {
        std::size_t used = 12U;
        for (const Entry& entry : level) {
          used += 2U + Traits::InteriorCellSize(entry.pair);
          if (used > usable_size) {
            fits_root = false;
            break;
          }
        }
      }
      if (fits_root) {
        auto write_root = pager.WritePage(root_page);
        if (!write_root.has_value()) {
          pager.ReportWriteCoordinatorFailure(write_root.error().code());
          return std::unexpected(std::move(write_root.error()));
        }
        auto bytes = write_root->mutable_bytes();
        if (!bytes.has_value()) {
          pager.ReportWriteCoordinatorFailure(bytes.error().code());
          return std::unexpected(std::move(bytes.error()));
        }
        WriteInteriorIndexPageBytes<Traits>(*bytes, geometry, level, rightmost_child);
        if (auto flushed = allocator.FlushPageOneHeader(); !flushed.has_value()) {
          return std::unexpected(std::move(flushed.error()));
        }
        return true;
      }

      std::vector<Entry> next_level;
      next_level.reserve((level.size() / 64U) + 4U);
      PageNumber next_rightmost{};
      const std::size_t level_count = level.size();
      std::size_t pos = 0U;
      while (pos < level_count) {
        std::size_t used = 12U;
        std::size_t end = pos;
        while (end < level_count && (end - pos) < max_interior_cells) {
          const std::size_t add = 2U + Traits::InteriorCellSize(level[end].pair);
          if (used + add > usable_size) {
            break;
          }
          used += add;
          ++end;
        }
        if (end == pos) {
          pager.ReportWriteCoordinatorFailure(ErrorCode::Internal);
          return std::unexpected(
              Error::Create(ErrorCode::Internal, "bulk index interior packing failed"));
        }
        if (end == level_count - 1U) {
          if (end - pos < 2U) {
            pager.ReportWriteCoordinatorFailure(ErrorCode::Internal);
            return std::unexpected(
                Error::Create(ErrorCode::Internal, "bulk index interior separator failed"));
          }
          --end;
        }
        auto alloc = allocator.Allocate();
        if (!alloc.has_value()) {
          return std::unexpected(std::move(alloc.error()));
        }
        const PageNumber interior_page = alloc->frame().page_number();
        auto bytes = alloc->mutable_bytes();
        if (!bytes.has_value()) {
          pager.ReportWriteCoordinatorFailure(bytes.error().code());
          return std::unexpected(std::move(bytes.error()));
        }
        const PageNumber page_rightmost =
            (end < level_count) ? level[end].left_child : rightmost_child;
        WriteInteriorIndexPageBytes<Traits>(*bytes, geometry,
                                            std::span<const Entry>{level}.subspan(pos, end - pos),
                                            page_rightmost);
        if (end < level_count) {
          next_level.push_back(Entry{.left_child = interior_page, .pair = level[end].pair});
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
    if (allocator.mutated) {
      pager.ReportWriteCoordinatorFailure(ErrorCode::OutOfMemory);
    }
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    if (allocator.mutated) {
      pager.ReportWriteCoordinatorFailure(ErrorCode::OutOfMemory);
    }
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace

Result<bool> TryBulkBuildSortedInt64Index(Pager& pager, PageNumber root_page,
                                          BtreePageGeometry geometry,
                                          std::span<const BulkIndexInt64Pair> sorted_pairs) {
  return TryBulkBuildSortedIndexImpl<Int64IndexCellTraits>(pager, root_page, geometry,
                                                           sorted_pairs);
}

Result<bool> TryBulkBuildSortedRealIndex(Pager& pager, PageNumber root_page,
                                         BtreePageGeometry geometry,
                                         std::span<const BulkIndexRealPair> sorted_pairs) {
  return TryBulkBuildSortedIndexImpl<RealIndexCellTraits>(pager, root_page, geometry, sorted_pairs);
}

}  // namespace modern_sqlite::btree_internal
