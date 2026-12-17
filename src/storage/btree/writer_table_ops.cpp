#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "writer_core.hpp"
#include "writer_internal.hpp"
#include "writer_ptrmap.hpp"

namespace modern_sqlite {
namespace {

[[nodiscard]] Error Misuse(std::string_view message) noexcept { return Error::Misuse(message); }

[[nodiscard]] Error Corruption(std::string_view message) noexcept {
  return Error::Corruption(message);
}

}  // namespace

namespace btree_internal {

bool BtreeWriterCore::TryFastRightmostTableInsertBorrowOnly(PageNumber root_page,
                                                            std::int64_t rowid, ByteView payload,
                                                            FastRootEntry* known_entry) noexcept {
  const auto geom_opt = geometry_;
  if (!geom_opt.has_value() || database_->HasCursorsFast(root_page)) {
    return false;
  }
  RootEntry* const found = known_entry != nullptr ? known_entry : FindRootEntry(root_page);
  if (found == nullptr) {
    return false;
  }
  RootEntry& entry = *found;
  if (!entry.rightmost_leaf_valid || rowid <= entry.rightmost_max_rowid ||
      entry.rightmost_write_generation != pager_->write_transaction_generation()) {
    return false;
  }
  const BtreePageGeometry geom = *geom_opt;
  if (payload.size() > geom.maximum_table_leaf_local_payload().value()) {
    return false;
  }
  std::array<std::byte, 9> payload_vbuf;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::size_t payload_vlen = 1U;
  if (payload.size() < 0x80U) [[likely]] {
    payload_vbuf[0] = static_cast<std::byte>(payload.size());
  } else {
    const auto payload_vlen_res = EncodeSqliteVarint(payload.size(), MutableByteView{payload_vbuf});
    if (!payload_vlen_res.has_value()) {
      return false;
    }
    payload_vlen = payload_vlen_res->value();
  }
  std::array<std::byte, 9> rowid_vbuf;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::size_t rowid_vlen = 0U;
  const auto u_rowid = std::bit_cast<std::uint64_t>(rowid);
  if (u_rowid < 0x80U) {
    rowid_vbuf[0] = static_cast<std::byte>(u_rowid);
    rowid_vlen = 1U;
  } else if (u_rowid < 0x4000U) {
    rowid_vbuf[0] = static_cast<std::byte>(0x80U | (u_rowid >> 7U));
    rowid_vbuf[1] = static_cast<std::byte>(u_rowid & 0x7FU);
    rowid_vlen = 2U;
  } else if (u_rowid < 0x200000U) {
    rowid_vbuf[0] = static_cast<std::byte>(0x80U | (u_rowid >> 14U));
    rowid_vbuf[1] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
    rowid_vbuf[2] = static_cast<std::byte>(u_rowid & 0x7FU);
    rowid_vlen = 3U;
  } else {
    const auto rowid_vlen_res = EncodeSqliteVarint(u_rowid, MutableByteView{rowid_vbuf});
    if (!rowid_vlen_res.has_value()) {
      return false;
    }
    rowid_vlen = rowid_vlen_res->value();
  }
  const std::size_t unpadded = payload_vlen + rowid_vlen + payload.size();
  const std::size_t cell_size = unpadded < 4U ? 4U : unpadded;

  const PageNumber leaf_page = entry.rightmost_leaf;
  if (leaf_page.value() == 0U || leaf_page.value() > pager_->page_count() ||
      leaf_page == geom.locking_page()) {
    return false;
  }
  const PageCache* const fast_cache = pager_->TryFastWriteCacheForPeek();
  const PageCache::BorrowableSlot leaf_slot = fast_cache != nullptr
                                                  ? fast_cache->TryPeekBorrowableSlotFast(leaf_page)
                                                  : PageCache::BorrowableSlot{};
  const PageFrame* const peek_frame =
      fast_cache != nullptr ? leaf_slot.frame() : pager_->TryPeekCachedFrame(leaf_page);
  if (peek_frame == nullptr) {
    return false;
  }
  const ByteView ro = peek_frame->bytes();
  const std::size_t hdr = leaf_page == PageNumber{1} ? 100U : 0U;
  const std::size_t usable_size = geom.usable_size().value();
  if (ro.size() < usable_size || hdr + 8U > usable_size ||
      ro[hdr] != std::byte{static_cast<std::uint8_t>(BtreePageType::LeafTable)}) {
    return false;
  }
  const std::size_t cell_count = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 3U, 2U).first<2U>());
  if (cell_count == 0U) {
    return false;
  }
  std::size_t content_offset = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 5U, 2U).first<2U>());
  if (content_offset == 0U && usable_size == 65536U) {
    content_offset = 65536U;
  }
  const std::size_t pointer_end = hdr + 8U + (cell_count * 2U);
  if (content_offset < pointer_end || content_offset > usable_size) {
    return false;
  }
  LeafAllocPlan alloc{};
  if (!PlanLeafAllocateSpace(ro,
                             LeafAllocRequest{
                                 .header_offset = hdr,
                                 .usable_size = usable_size,
                                 .cell_count = cell_count,
                                 .cell_size = cell_size,
                                 .adding_cell = true,
                             },
                             alloc)) {
    return false;
  }

  const std::size_t last_off =
      LoadBigEndian<std::uint16_t>(ro.subspan(pointer_end - 2U, 2U).first<2U>());
  if (last_off < content_offset || last_off >= usable_size) {
    return false;
  }
  const std::byte* const lp = ro.data() + last_off;
  const std::size_t lavail = usable_size - last_off;
  std::int64_t last_rowid_val = 0;
  std::size_t lp_len = 0U;
  if (lavail >= 2U && std::to_integer<std::uint8_t>(lp[0]) < 0x80U) {
    lp_len = 1U;
  } else {
    auto pv = DecodeSqliteVarint(ByteView{lp, lavail});
    if (!pv.has_value()) {
      return false;
    }
    lp_len = pv->bytes_consumed.value();
  }
  if (lp_len >= lavail) {
    return false;
  }
  const std::byte* const rp = lp + lp_len;
  const std::size_t ravail = lavail - lp_len;
  const auto r0 = std::to_integer<std::uint8_t>(rp[0]);
  if (r0 < 0x80U) {
    last_rowid_val = static_cast<std::int64_t>(r0);
  } else if (ravail >= 2U && std::to_integer<std::uint8_t>(rp[1]) < 0x80U) {
    last_rowid_val =
        static_cast<std::int64_t>((static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) |
                                  static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[1])));
  } else if (ravail >= 3U && std::to_integer<std::uint8_t>(rp[2]) < 0x80U) {
    last_rowid_val = static_cast<std::int64_t>(
        (static_cast<std::uint64_t>(r0 & 0x7FU) << 14U) |
        (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[1]) & 0x7FU) << 7U) |
        static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[2])));
  } else {
    auto rv = DecodeSqliteVarint(ByteView{rp, ravail});
    if (!rv.has_value()) {
      return false;
    }
    last_rowid_val = std::bit_cast<std::int64_t>(rv->value);
  }
  if (last_rowid_val != entry.rightmost_max_rowid) {
    return false;
  }

  const std::uint64_t hint_key = BtreePageView::HeaderHintKey(leaf_page, geom);
  std::optional<std::size_t> cached_free;
  {
    const PageFrame::HeaderHint& hint = peek_frame->header_hint();
    if (hint.key == hint_key && ((hint.word1 >> 32U) & 1U) == 0U &&
        (hint.word1 & kLeafFreeBytesValidBit) != 0U) {
      cached_free = static_cast<std::size_t>(hint.word1 & kLeafFreeBytesMask);
    }
  }
  const std::optional<std::size_t> updated_free =
      (cached_free.has_value() && *cached_free >= cell_size + 2U)
          ? std::optional<std::size_t>{*cached_free - (cell_size + 2U)}
          : std::nullopt;
  const MutableByteView writable = pager_->TryBorrowUnpinnedWritableSlot(
      leaf_slot, leaf_page, Pager::UnpinnedWritableHintPolicy::PreserveHeader);
  if (writable.empty()) {
    return false;
  }
  ApplyLeafAllocateSpace(writable, hdr, alloc);
  const std::size_t new_offset = alloc.alloc_offset;
  std::byte* const dst = writable.data();
  std::size_t pos = new_offset;
  if (payload_vlen == 1U) [[likely]] {
    dst[pos++] = payload_vbuf[0];
  } else {
    CopySmallCellBytes(dst + pos, payload_vbuf.data(), payload_vlen);
    pos += payload_vlen;
  }
  CopySmallCellBytes(dst + pos, rowid_vbuf.data(), rowid_vlen);
  pos += rowid_vlen;
  CopySmallCellBytes(dst + pos, payload.data(), payload.size());
  if (unpadded < cell_size) {
    std::memset(dst + new_offset + unpadded, 0, cell_size - unpadded);
  }
  StoreBigEndian<std::uint16_t>(writable.subspan(pointer_end, 2U).first<2U>(),
                                static_cast<std::uint16_t>(new_offset));
  StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 3U, 2U).first<2U>(),
                                static_cast<std::uint16_t>(cell_count + 1U));
  UpdateLeafHeaderHintWithKey(*peek_frame, hint_key, BtreePageType::LeafTable, hdr, cell_count + 1U,
                              alloc.updated_content_offset, alloc.updated_first_freeblock,
                              alloc.updated_fragments, updated_free);
  entry.rightmost_max_rowid = rowid;
  return true;
}

bool BtreeWriterCore::TryFastTableReplaceInPlaceBorrowOnly(
    PageNumber root_page, std::int64_t rowid, ByteView payload,
    std::optional<TableLeafHint> hint) noexcept {
  if (!geometry_.has_value() || database_->HasCursorsFast(root_page)) {
    return false;
  }
  const BtreePageGeometry geom = *geometry_;
  if (payload.size() > geom.maximum_table_leaf_local_payload().value()) {
    return false;
  }
  const std::uint32_t page_count = pager_->page_count();
  PageNumber leaf_page{};
  std::size_t cell_index = 0U;
  PageCache::BorrowableSlot leaf_slot{};
  const PageFrame* leaf_frame = nullptr;
  std::optional<BtreePageView> leaf_view;
  ByteView existing_local{};
  bool found_cell = false;
  const PageCache* const fast_cache = pager_->TryFastWriteCacheForPeek();

  if (hint.has_value() && hint->leaf_page.value() != 0U && hint->leaf_page.value() <= page_count &&
      hint->leaf_page != geom.locking_page()) {
    const PageCache::BorrowableSlot hint_slot =
        fast_cache != nullptr ? fast_cache->TryPeekBorrowableSlotFast(hint->leaf_page)
                              : PageCache::BorrowableSlot{};
    if (const PageFrame* const peek =
            fast_cache != nullptr ? hint_slot.frame() : pager_->TryPeekCachedFrame(hint->leaf_page);
        peek != nullptr) {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
      const ByteView raw_bytes = peek->bytes();
      const std::uint64_t hkey = BtreePageView::HeaderHintKey(hint->leaf_page, geom);
      const PageFrame::HeaderHint& hh = peek->header_hint();
      if (hh.key == hkey && peek->page_number() == hint->leaf_page &&
          raw_bytes.size() == geom.page_size().value()) [[likely]] {
        const auto ptype = static_cast<BtreePageType>(static_cast<std::uint8_t>(hh.word0 & 0xFFU));
        const auto n_cells = static_cast<std::size_t>((hh.word0 >> 32U) & 0xFFFFU);
        const auto raw_content = static_cast<std::size_t>((hh.word0 >> 48U) & 0xFFFFU);
        const std::size_t content_off = raw_content == 0U ? 65536U : raw_content;
        const auto ptr_off = static_cast<std::size_t>((hh.word1 >> 33U) & 0xFFFFU);
        std::int64_t existing_rowid = 0;
        if (ptype == BtreePageType::LeafTable && hint->cell_index < n_cells &&
            BtreePageView::TryDecodeRawTableLeafLocalCell(
                raw_bytes, ptr_off, content_off, geom.usable_size().value(), hint->cell_index,
                existing_local, existing_rowid) &&
            existing_rowid == rowid && existing_local.size() == payload.size()) [[likely]] {
          const auto found_offset =
              static_cast<std::size_t>(existing_local.data() - raw_bytes.data());
          const MutableByteView fast_writable = pager_->TryBorrowUnpinnedWritableSlot(
              hint_slot, hint->leaf_page,
              Pager::UnpinnedWritableHintPolicy::PreserveHeaderAndPivot);
          if (fast_writable.empty() || found_offset > fast_writable.size() ||
              payload.size() > fast_writable.size() - found_offset) {
            return false;
          }
          if (payload.size() <= 16U) {
            CopySmallCellBytes(fast_writable.data() + static_cast<std::ptrdiff_t>(found_offset),
                               payload.data(), payload.size());
          } else {
            std::memmove(fast_writable.data() + static_cast<std::ptrdiff_t>(found_offset),
                         payload.data(), payload.size());
          }
          return true;
        }
      }
#endif
      std::optional<BtreePageView> view;
      if (!TryParseCachedPage(*peek, hint->leaf_page, geom, view)) {
        auto parsed = ParseCachedPage(*peek, hint->leaf_page, geom);
        if (parsed.has_value()) {
          view.emplace(*parsed);
        }
      }
      std::int64_t existing_rowid = 0;
      if (view.has_value() && view->is_table() && view->is_leaf() &&
          hint->cell_index < view->cell_count() &&
          view->TryDecodeTableLeafLocalCellFast(hint->cell_index, existing_local, existing_rowid) &&
          existing_rowid == rowid) {
        leaf_page = hint->leaf_page;
        cell_index = hint->cell_index;
        leaf_slot = hint_slot;
        leaf_frame = peek;
        leaf_view = *view;
        found_cell = true;
      }
    }
  }

  if (!found_cell) {
    PageNumber cur_page = root_page;
    for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
      if (cur_page.value() == 0U || cur_page.value() > page_count ||
          cur_page == geom.locking_page()) {
        return false;
      }
      const PageCache::BorrowableSlot cur_slot =
          fast_cache != nullptr ? fast_cache->TryPeekBorrowableSlotFast(cur_page)
                                : PageCache::BorrowableSlot{};
      const PageFrame* const peek =
          fast_cache != nullptr ? cur_slot.frame() : pager_->TryPeekCachedFrame(cur_page);
      if (peek == nullptr) {
        return false;
      }
      std::optional<BtreePageView> view;
      if (!TryParseCachedPage(*peek, cur_page, geom, view)) {
        auto parsed = ParseCachedPage(*peek, cur_page, geom);
        if (!parsed.has_value()) {
          return false;
        }
        view.emplace(*parsed);
      }
      if (!view.has_value()) {
        return false;
      }
      const BtreePageView& page_view = *view;
      if (!page_view.is_table() || page_view.cell_count() == 0U) {
        return false;
      }
      auto search = page_view.SearchRowid(rowid);
      if (!search.has_value()) {
        return false;
      }
      if (!page_view.is_leaf()) {
        PageNumber next_page{};
        if (!page_view.TryReadInteriorChild(search->insertion_index, next_page)) {
          return false;
        }
        cur_page = next_page;
        continue;
      }
      if (search->comparison != 0 ||
          !page_view.TryDecodeLeafLocalCell(search->cell_index, existing_local)) {
        return false;
      }
      leaf_page = cur_page;
      cell_index = search->cell_index;
      leaf_slot = cur_slot;
      leaf_frame = peek;
      leaf_view = page_view;
      found_cell = true;
      break;
    }
  }
  if (!found_cell || leaf_frame == nullptr || !leaf_view.has_value()) {
    return false;
  }
  const ByteView page_bytes = leaf_frame->bytes();
  if (existing_local.size() == payload.size()) {
    const auto found_offset = static_cast<std::size_t>(existing_local.data() - page_bytes.data());
    const MutableByteView fast_writable = pager_->TryBorrowUnpinnedWritableSlot(
        leaf_slot, leaf_page, Pager::UnpinnedWritableHintPolicy::PreserveHeaderAndPivot);
    if (fast_writable.empty() || found_offset > fast_writable.size() ||
        payload.size() > fast_writable.size() - found_offset) {
      return false;
    }
    if (!payload.empty()) {
      std::memmove(fast_writable.data() + static_cast<std::ptrdiff_t>(found_offset), payload.data(),
                   payload.size());
    }
    return true;
  }

  // Variable-size local cell replacement: free old cell into freeblock list and place new cell in
  // the unallocated gap without pinning or allocating.
  const std::size_t hdr = leaf_page == PageNumber{1} ? 100U : 0U;
  const std::size_t usable_size = geom.usable_size().value();
  const std::size_t ptr_off = hdr + 8U + (cell_index * 2U);
  if (ptr_off + 2U > page_bytes.size()) {
    return false;
  }
  const std::size_t old_cell_offset =
      LoadBigEndian<std::uint16_t>(page_bytes.subspan(ptr_off, 2U).first<2U>());
  const std::size_t old_cell_end =
      static_cast<std::size_t>(existing_local.data() - page_bytes.data()) + existing_local.size();
  if (old_cell_end < old_cell_offset || old_cell_end > usable_size) {
    return false;
  }
  const std::size_t old_cell_size = std::max<std::size_t>(4U, old_cell_end - old_cell_offset);
  std::array<std::byte, 9> payload_vbuf;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::size_t payload_vlen = 1U;
  if (payload.size() < 0x80U) [[likely]] {
    payload_vbuf[0] = static_cast<std::byte>(payload.size());
  } else {
    const auto payload_vlen_res = EncodeSqliteVarint(payload.size(), MutableByteView{payload_vbuf});
    if (!payload_vlen_res.has_value()) {
      return false;
    }
    payload_vlen = payload_vlen_res->value();
  }
  std::array<std::byte, 9> rowid_vbuf;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::size_t rowid_vlen = 0U;
  const auto u_rowid = std::bit_cast<std::uint64_t>(rowid);
  if (u_rowid < 0x80U) {
    rowid_vbuf[0] = static_cast<std::byte>(u_rowid);
    rowid_vlen = 1U;
  } else if (u_rowid < 0x4000U) {
    rowid_vbuf[0] = static_cast<std::byte>(0x80U | (u_rowid >> 7U));
    rowid_vbuf[1] = static_cast<std::byte>(u_rowid & 0x7FU);
    rowid_vlen = 2U;
  } else if (u_rowid < 0x200000U) {
    rowid_vbuf[0] = static_cast<std::byte>(0x80U | (u_rowid >> 14U));
    rowid_vbuf[1] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
    rowid_vbuf[2] = static_cast<std::byte>(u_rowid & 0x7FU);
    rowid_vlen = 3U;
  } else {
    const auto rowid_vlen_res = EncodeSqliteVarint(u_rowid, MutableByteView{rowid_vbuf});
    if (!rowid_vlen_res.has_value()) {
      return false;
    }
    rowid_vlen = rowid_vlen_res->value();
  }
  const std::size_t unpadded = payload_vlen + rowid_vlen + payload.size();
  const std::size_t new_cell_size = unpadded < 4U ? 4U : unpadded;

  const auto write_new_cell = [&](std::byte* dst, std::size_t off) noexcept {
    std::size_t pos = off;
    std::memcpy(dst + pos, payload_vbuf.data(), payload_vlen);
    pos += payload_vlen;
    std::memcpy(dst + pos, rowid_vbuf.data(), rowid_vlen);
    pos += rowid_vlen;
    if (!payload.empty()) {
      std::memmove(dst + pos, payload.data(), payload.size());
    }
    if (unpadded < new_cell_size) {
      std::memset(dst + off + unpadded, 0, new_cell_size - unpadded);
    }
  };

  const bool is_root = (leaf_page == root_page);
  const std::optional<std::size_t> cached_free =
      TryGetCachedLeafFreeBytes(*leaf_frame, leaf_page, geom);
  if (new_cell_size < old_cell_size) {
    const std::size_t diff = old_cell_size - new_cell_size;
    if (diff <= 3U) {
      const std::size_t recorded_frags = std::to_integer<std::uint8_t>(page_bytes[hdr + 7U]);
      if (recorded_frags + diff <= 60U) {
        const std::size_t first_fb =
            LoadBigEndian<std::uint16_t>(page_bytes.subspan(hdr + 1U, 2U).first<2U>());
        const std::size_t cell_count =
            LoadBigEndian<std::uint16_t>(page_bytes.subspan(hdr + 3U, 2U).first<2U>());
        std::size_t content_offset =
            LoadBigEndian<std::uint16_t>(page_bytes.subspan(hdr + 5U, 2U).first<2U>());
        if (content_offset == 0U && usable_size == 65536U) {
          content_offset = 65536U;
        }
        const MutableByteView writable = pager_->TryBorrowUnpinnedWritableSlot(
            leaf_slot, leaf_page, Pager::UnpinnedWritableHintPolicy::PreserveHeaderAndPivot);
        if (writable.empty()) {
          return false;
        }
        write_new_cell(writable.data(), old_cell_offset);
        writable[hdr + 7U] = static_cast<std::byte>(recorded_frags + diff);
        const std::optional<std::size_t> updated_free =
            cached_free.has_value() ? std::optional<std::size_t>{*cached_free + diff}
                                    : std::nullopt;
        UpdateLeafHeaderHint(*leaf_frame, leaf_page, geom, BtreePageType::LeafTable, hdr,
                             cell_count, content_offset, first_fb, recorded_frags + diff,
                             updated_free);
        return true;
      }
    } else {
      LeafFreeSpacePlan tail_plan{};
      if (PlanLeafFreeSpace(page_bytes,
                            LeafFreeSpaceRequest{
                                .header_offset = hdr,
                                .usable_size = usable_size,
                                .cell_offset = old_cell_offset + new_cell_size,
                                .cell_size = diff,
                                .is_root = is_root,
                                .removing_cell = false,
                                .known_free_bytes = cached_free,
                            },
                            tail_plan)) {
        const MutableByteView writable = pager_->TryBorrowUnpinnedWritableSlot(
            leaf_slot, leaf_page, Pager::UnpinnedWritableHintPolicy::PreserveHeaderAndPivot);
        if (writable.empty()) {
          return false;
        }
        write_new_cell(writable.data(), old_cell_offset);
        ApplyLeafFreeSpace(writable, hdr, tail_plan);
        UpdateLeafHeaderHint(*leaf_frame, leaf_page, geom, BtreePageType::LeafTable, hdr,
                             tail_plan.cell_count, tail_plan.updated_content_offset,
                             tail_plan.updated_first_freeblock, tail_plan.new_fragments,
                             tail_plan.new_free_bytes);
        return true;
      }
    }
  }

  LeafFreeSpacePlan plan{};
  if (!PlanLeafFreeSpace(page_bytes,
                         LeafFreeSpaceRequest{
                             .header_offset = hdr,
                             .usable_size = usable_size,
                             .cell_offset = old_cell_offset,
                             .cell_size = old_cell_size,
                             .is_root = is_root,
                             .removing_cell = false,
                             .known_free_bytes = cached_free,
                         },
                         plan)) {
    return false;
  }
  const std::optional<std::size_t> final_free =
      plan.new_free_bytes >= new_cell_size
          ? std::optional<std::size_t>{plan.new_free_bytes - new_cell_size}
          : std::nullopt;
  const std::size_t pointer_end = hdr + 8U + (plan.cell_count * 2U);
  if (plan.updated_content_offset >= pointer_end &&
      new_cell_size <= plan.updated_content_offset - pointer_end) {
    const MutableByteView writable = pager_->TryBorrowUnpinnedWritableSlot(
        leaf_slot, leaf_page, Pager::UnpinnedWritableHintPolicy::PreserveHeaderAndPivot);
    if (writable.empty()) {
      return false;
    }
    ApplyLeafFreeSpace(writable, hdr, plan);
    const std::size_t new_offset = plan.updated_content_offset - new_cell_size;
    write_new_cell(writable.data(), new_offset);
    StoreBigEndian<std::uint16_t>(writable.subspan(ptr_off, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(new_offset));
    StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 5U, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(new_offset));
    UpdateLeafHeaderHint(*leaf_frame, leaf_page, geom, BtreePageType::LeafTable, hdr,
                         plan.cell_count, new_offset, plan.updated_first_freeblock,
                         plan.new_fragments, final_free);
    return true;
  }

  if (!plan.merges_into_content && plan.end - plan.start >= new_cell_size + 4U) {
    LeafFreeSpacePlan shrunk = plan;
    shrunk.end = plan.end - new_cell_size;
    const std::size_t new_offset = shrunk.end;
    const MutableByteView writable = pager_->TryBorrowUnpinnedWritableSlot(
        leaf_slot, leaf_page, Pager::UnpinnedWritableHintPolicy::PreserveHeaderAndPivot);
    if (writable.empty()) {
      return false;
    }
    ApplyLeafFreeSpace(writable, hdr, shrunk);
    write_new_cell(writable.data(), new_offset);
    StoreBigEndian<std::uint16_t>(writable.subspan(ptr_off, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(new_offset));
    UpdateLeafHeaderHint(*leaf_frame, leaf_page, geom, BtreePageType::LeafTable, hdr,
                         shrunk.cell_count, shrunk.updated_content_offset,
                         shrunk.updated_first_freeblock, shrunk.new_fragments, final_free);
    return true;
  }

  LeafAllocPlan alloc{};
  if (PlanLeafAllocateSpace(page_bytes,
                            LeafAllocRequest{
                                .header_offset = hdr,
                                .usable_size = usable_size,
                                .cell_count = plan.cell_count,
                                .cell_size = new_cell_size,
                                .adding_cell = false,
                            },
                            alloc) &&
      alloc.from_freeblock &&
      (alloc.source_fb_offset + alloc.source_fb_size + 3U < old_cell_offset ||
       alloc.source_fb_offset > old_cell_offset + old_cell_size + 3U)) {
    const bool is_tail_split = (alloc.alloc_offset != alloc.source_fb_offset);
    const std::size_t orig_frags = std::to_integer<std::uint8_t>(page_bytes[hdr + 7U]);
    const std::size_t extra_frags =
        alloc.updated_fragments >= orig_frags ? (alloc.updated_fragments - orig_frags) : 0U;
    const std::size_t combined_frags = plan.new_fragments + extra_frags;
    const bool links_disjoint =
        is_tail_split ||
        (alloc.patch_offset != plan.prev_link && alloc.source_fb_offset != plan.prev_link &&
         alloc.source_fb_offset != plan.next_link && !plan.merges_into_content &&
         combined_frags <= 60U);
    if (links_disjoint) {
      const MutableByteView writable = pager_->TryBorrowUnpinnedWritableBytes(
          leaf_page, Pager::UnpinnedWritableHintPolicy::PreservePivotOnly);
      if (writable.empty()) {
        return false;
      }
      ApplyLeafFreeSpace(writable, hdr, plan);
      ApplyLeafAllocateSpace(writable, hdr, alloc);
      writable[hdr + 7U] = static_cast<std::byte>(combined_frags);
      write_new_cell(writable.data(), alloc.alloc_offset);
      StoreBigEndian<std::uint16_t>(writable.subspan(ptr_off, 2U).first<2U>(),
                                    static_cast<std::uint16_t>(alloc.alloc_offset));
      const std::size_t updated_first_fb = (!is_tail_split && alloc.patch_offset == hdr + 1U)
                                               ? alloc.updated_first_freeblock
                                               : plan.updated_first_freeblock;
      UpdateLeafHeaderHint(*leaf_frame, leaf_page, geom, BtreePageType::LeafTable, hdr,
                           plan.cell_count, plan.updated_content_offset, updated_first_fb,
                           combined_frags, final_free);
      return true;
    }
  }
  return false;
}

bool BtreeWriterCore::TryFastTableLeafDeleteBorrowOnly(PageNumber root_page, std::int64_t rowid,
                                                       bool& deleted_out,
                                                       std::optional<TableLeafHint> hint) noexcept {
  if (!geometry_.has_value() || database_->HasCursorsFast(root_page)) {
    return false;
  }
  const BtreePageGeometry geom = *geometry_;
  const std::uint32_t page_count = pager_->page_count();
  PageNumber leaf_page{};
  std::size_t cell_index = 0U;
  PageCache::BorrowableSlot leaf_slot{};
  const PageFrame* leaf_frame = nullptr;
  ByteView local_payload{};
  bool found_cell = false;
  const PageCache* const fast_cache = pager_->TryFastWriteCacheForPeek();

  if (hint.has_value() && hint->leaf_page.value() != 0U && hint->leaf_page.value() <= page_count &&
      hint->leaf_page != geom.locking_page()) {
    const PageCache::BorrowableSlot hint_slot =
        fast_cache != nullptr ? fast_cache->TryPeekBorrowableSlotFast(hint->leaf_page)
                              : PageCache::BorrowableSlot{};
    if (const PageFrame* const peek =
            fast_cache != nullptr ? hint_slot.frame() : pager_->TryPeekCachedFrame(hint->leaf_page);
        peek != nullptr) {
      std::optional<BtreePageView> view;
      if (!TryParseCachedPage(*peek, hint->leaf_page, geom, view)) {
        auto parsed = ParseCachedPage(*peek, hint->leaf_page, geom);
        if (parsed.has_value()) {
          view.emplace(*parsed);
        }
      }
      std::int64_t existing_rowid = 0;
      if (view.has_value() && view->is_table() && view->is_leaf() &&
          hint->cell_index < view->cell_count() &&
          view->TryDecodeLeafLocalCell(hint->cell_index, local_payload, &existing_rowid) &&
          existing_rowid == rowid) {
        leaf_page = hint->leaf_page;
        cell_index = hint->cell_index;
        leaf_slot = hint_slot;
        leaf_frame = peek;
        found_cell = true;
      }
    }
  }

  if (!found_cell) {
    PageNumber cur_page = root_page;
    for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
      if (cur_page.value() == 0U || cur_page.value() > page_count ||
          cur_page == geom.locking_page()) {
        return false;
      }
      const PageCache::BorrowableSlot cur_slot =
          fast_cache != nullptr ? fast_cache->TryPeekBorrowableSlotFast(cur_page)
                                : PageCache::BorrowableSlot{};
      const PageFrame* const peek =
          fast_cache != nullptr ? cur_slot.frame() : pager_->TryPeekCachedFrame(cur_page);
      if (peek == nullptr) {
        return false;
      }
      std::optional<BtreePageView> view;
      if (!TryParseCachedPage(*peek, cur_page, geom, view)) {
        auto parsed = ParseCachedPage(*peek, cur_page, geom);
        if (!parsed.has_value()) {
          return false;
        }
        view.emplace(*parsed);
      }
      if (!view.has_value()) {
        return false;
      }
      const BtreePageView& page_view = *view;
      if (!page_view.is_table()) {
        return false;
      }
      if (page_view.cell_count() == 0U) {
        if (depth == 0U && page_view.is_leaf()) {
          deleted_out = false;
          return true;
        }
        return false;
      }
      auto search = page_view.SearchRowid(rowid);
      if (!search.has_value()) {
        return false;
      }
      if (!page_view.is_leaf()) {
        PageNumber next_page{};
        if (!page_view.TryReadInteriorChild(search->insertion_index, next_page)) {
          return false;
        }
        cur_page = next_page;
        continue;
      }
      if (search->comparison != 0) {
        deleted_out = false;
        return true;
      }
      if (!page_view.TryDecodeLeafLocalCell(search->cell_index, local_payload)) {
        return false;
      }
      leaf_page = cur_page;
      cell_index = search->cell_index;
      leaf_slot = cur_slot;
      leaf_frame = peek;
      found_cell = true;
      break;
    }
  }
  if (!found_cell || leaf_frame == nullptr) {
    return false;
  }
  const ByteView ro = leaf_frame->bytes();
  const std::size_t hdr = leaf_page == PageNumber{1} ? 100U : 0U;
  const std::size_t usable_size = geom.usable_size().value();
  const std::size_t ptr_off = hdr + 8U + (cell_index * 2U);
  if (ptr_off + 2U > ro.size()) {
    return false;
  }
  const std::size_t cell_offset = LoadBigEndian<std::uint16_t>(ro.subspan(ptr_off, 2U).first<2U>());
  const std::size_t cell_end =
      static_cast<std::size_t>(local_payload.data() - ro.data()) + local_payload.size();
  if (cell_end < cell_offset || cell_end > usable_size) {
    return false;
  }
  const std::size_t cell_size = std::max<std::size_t>(4U, cell_end - cell_offset);
  const bool is_root = (leaf_page == root_page);
  const std::optional<std::size_t> cached_free =
      TryGetCachedLeafFreeBytes(*leaf_frame, leaf_page, geom);
  LeafFreeSpacePlan plan{};
  if (!PlanLeafFreeSpace(ro,
                         LeafFreeSpaceRequest{
                             .header_offset = hdr,
                             .usable_size = usable_size,
                             .cell_offset = cell_offset,
                             .cell_size = cell_size,
                             .is_root = is_root,
                             .removing_cell = true,
                             .known_free_bytes = cached_free,
                         },
                         plan)) {
    return false;
  }
  const MutableByteView writable = pager_->TryBorrowUnpinnedWritableSlot(
      leaf_slot, leaf_page, Pager::UnpinnedWritableHintPolicy::PreserveHeader);
  if (writable.empty()) {
    return false;
  }
  InvalidateRightmostHint(root_page);
  if (plan.empties_root) {
    std::memset(writable.data() + static_cast<std::ptrdiff_t>(hdr + 1U), 0, 4U);
    writable[hdr + 7U] = std::byte{0};
    StoreBigEndian<std::uint16_t>(
        writable.subspan(hdr + 5U, 2U).first<2U>(),
        static_cast<std::uint16_t>(usable_size == 65536U ? 0U : usable_size));
    UpdateLeafHeaderHint(*leaf_frame, leaf_page, geom, BtreePageType::LeafTable, hdr, 0U,
                         usable_size, 0U, 0U, usable_size - (hdr + 8U));
  } else {
    ApplyLeafFreeSpace(writable, hdr, plan);
    const std::size_t new_count = plan.cell_count - 1U;
    if (cell_index < new_count) {
      std::memmove(writable.data() + static_cast<std::ptrdiff_t>(ptr_off),
                   writable.data() + static_cast<std::ptrdiff_t>(ptr_off + 2U),
                   2U * (new_count - cell_index));
    }
    StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 3U, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(new_count));
    UpdateLeafHeaderHint(*leaf_frame, leaf_page, geom, BtreePageType::LeafTable, hdr, new_count,
                         plan.updated_content_offset, plan.updated_first_freeblock,
                         plan.new_fragments, plan.new_free_bytes);
  }
  deleted_out = true;
  return true;
}

bool BtreeWriterCore::TryContainsTableRowIdFast(PageNumber root_page, std::int64_t rowid,
                                                bool& found_out, TableLeafHint* hint_out,
                                                const FastRootEntry* known_entry) const noexcept {
  const std::uint64_t write_gen = pager_->write_transaction_generation();
  const RootEntry* const root_entry =
      known_entry != nullptr ? known_entry : FindRootEntry(root_page);
  if (root_entry != nullptr && root_entry->rightmost_leaf_valid &&
      root_entry->rightmost_write_generation == write_gen &&
      rowid > root_entry->rightmost_max_rowid) {
    found_out = false;
    return true;
  }
  if (!geometry_.has_value()) {
    return false;
  }
  const BtreePageGeometry geom = *geometry_;
  const PageCache* const fast_cache = pager_->TryFastWriteCacheForPeek();
  const std::uint32_t page_count = pager_->page_count();
  const std::uint32_t locking_page = geom.locking_page().value();

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  if (root_entry != nullptr && root_entry->last_lookup_leaf.value() != 0U &&
      root_entry->last_lookup_generation == write_gen) {
    const PageNumber last_leaf = root_entry->last_lookup_leaf;
    const std::uint32_t lpg = last_leaf.value();
    if (lpg <= page_count && lpg != locking_page) {
      const PageFrame* const lpeek = fast_cache != nullptr
                                         ? fast_cache->TryPeekCachedFrameFast(last_leaf)
                                         : pager_->TryPeekCachedFrame(last_leaf);
      if (lpeek != nullptr) {
        std::optional<BtreePageView> lview;
        std::uint64_t hkey = 0U;
        if (TryParseCachedPage(*lpeek, last_leaf, geom, lview, nullptr, &hkey) &&
            lview.has_value() && lview->type() == BtreePageType::LeafTable &&
            lview->cell_count() >= 4U) {
          const std::size_t ln = lview->cell_count();
          const PageFrame::IndexPivotHint& hint = lpeek->index_pivot_hint();
          if (hint.state == 5U && hint.key == hkey && hint.cell_count == ln &&
              rowid >= hint.pivots[0] && rowid <= hint.pivots[1]) [[likely]] {
            if (hint.prefix_len != 0U) [[likely]] {
              const auto exact = static_cast<std::size_t>(
                  static_cast<std::uint64_t>(rowid) - static_cast<std::uint64_t>(hint.pivots[0]));
              ByteView local_payload{};
              std::int64_t ekey = 0;
              if (lview->TryDecodeTableLeafLocalCellFast(exact, local_payload, ekey) &&
                  ekey == rowid) [[likely]] {
                found_out = true;
                if (hint_out != nullptr) {
                  const auto payload_off =
                      static_cast<std::uint32_t>(local_payload.data() - lpeek->bytes().data());
                  *hint_out = TableLeafHint{
                      .leaf_page = last_leaf,
                      .cell_index = exact,
                      .local_payload_offset = payload_off,
                      .local_payload_size = static_cast<std::uint32_t>(local_payload.size()),
                      .has_local_payload = true,
                  };
                }
                return true;
              }
            } else {
              BtreePageSearchResult search{};
              if (lview->TrySearchRowid(rowid, search)) {
                found_out = (search.comparison == 0);
                if (found_out && hint_out != nullptr) {
                  ByteView local_payload{};
                  const bool has_local =
                      lview->TryDecodeLeafLocalCell(search.cell_index, local_payload);
                  const std::uint32_t payload_off =
                      has_local
                          ? static_cast<std::uint32_t>(local_payload.data() - lpeek->bytes().data())
                          : 0U;
                  *hint_out = TableLeafHint{
                      .leaf_page = last_leaf,
                      .cell_index = search.cell_index,
                      .local_payload_offset = payload_off,
                      .local_payload_size =
                          has_local ? static_cast<std::uint32_t>(local_payload.size()) : 0U,
                      .has_local_payload = has_local,
                  };
                }
                return true;
              }
            }
          }
        }
      }
    }
  }
#endif

  PageNumber cur_page = root_page;
  for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
    const std::uint32_t pg = cur_page.value();
    if (pg == 0U || pg > page_count || pg == locking_page) {
      return false;
    }
    const PageFrame* const peek = fast_cache != nullptr
                                      ? fast_cache->TryPeekCachedFrameFast(cur_page)
                                      : pager_->TryPeekCachedFrame(cur_page);
    if (peek == nullptr) {
      return false;
    }
    std::optional<BtreePageView> view;
    std::uint64_t hkey = 0U;
    if (!TryParseCachedPage(*peek, cur_page, geom, view, nullptr, &hkey)) {
      auto parsed = ParseCachedPage(*peek, cur_page, geom);
      if (!parsed.has_value()) {
        return false;
      }
      hkey = BtreePageView::HeaderHintKey(cur_page, geom);
      view.emplace(*parsed);
    }
    if (!view.has_value()) {
      return false;
    }
    const BtreePageView& page_view = *view;
    if (!page_view.is_table()) {
      return false;
    }
    const std::size_t n = page_view.cell_count();
    if (n == 0U) {
      if (depth == 0U && page_view.is_leaf()) {
        found_out = false;
        return true;
      }
      return false;
    }
    if (page_view.is_leaf()) {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
      if (n >= 4U) [[likely]] {
        PageFrame::IndexPivotHint& hint = peek->index_pivot_hint();
        if (hint.state != 5U || hint.key != hkey || hint.cell_count != n) {
          if (hint.state != 3U || hint.key != hkey || hint.cell_count != n) {
            TableLeafRowidBounds bounds{};
            if (page_view.TryBuildTableLeafBounds(bounds)) {
              hint.key = hkey;
              hint.cell_count = static_cast<std::uint16_t>(n);
              hint.pivots[0] = bounds.k_first;
              hint.pivots[1] = bounds.k_last;
              hint.prefix_len = bounds.dense ? 1U : 0U;
              hint.state = 5U;
            } else {
              hint.key = hkey;
              hint.cell_count = static_cast<std::uint16_t>(n);
              hint.state = 3U;
            }
          }
        }
        if (hint.state == 5U) [[likely]] {
          if (root_entry != nullptr) {
            root_entry->last_lookup_leaf = cur_page;
            root_entry->last_lookup_generation = write_gen;
          }
          if (rowid < hint.pivots[0] || rowid > hint.pivots[1]) {
            found_out = false;
            return true;
          }
          if (hint.prefix_len != 0U) [[likely]] {
            const auto exact = static_cast<std::size_t>(static_cast<std::uint64_t>(rowid) -
                                                        static_cast<std::uint64_t>(hint.pivots[0]));
            ByteView local_payload{};
            std::int64_t ekey = 0;
            if (page_view.TryDecodeLeafLocalCell(exact, local_payload, &ekey) && ekey == rowid)
                [[likely]] {
              found_out = true;
              if (hint_out != nullptr) {
                const auto payload_off =
                    static_cast<std::uint32_t>(local_payload.data() - peek->bytes().data());
                *hint_out = TableLeafHint{
                    .leaf_page = cur_page,
                    .cell_index = exact,
                    .local_payload_offset = payload_off,
                    .local_payload_size = static_cast<std::uint32_t>(local_payload.size()),
                    .has_local_payload = true,
                };
              }
              return true;
            }
          }
        }
      }
#endif
      BtreePageSearchResult search{};
      if (!page_view.TrySearchRowid(rowid, search)) {
        const auto slow = page_view.SearchRowid(rowid);
        if (!slow.has_value()) {
          return false;
        }
        search = *slow;
      }
      found_out = (search.comparison == 0);
      if (found_out && hint_out != nullptr) {
        ByteView local_payload{};
        const bool has_local = page_view.TryDecodeLeafLocalCell(search.cell_index, local_payload);
        const std::uint32_t payload_off =
            has_local ? static_cast<std::uint32_t>(local_payload.data() - peek->bytes().data())
                      : 0U;
        *hint_out = TableLeafHint{
            .leaf_page = cur_page,
            .cell_index = search.cell_index,
            .local_payload_offset = payload_off,
            .local_payload_size = has_local ? static_cast<std::uint32_t>(local_payload.size()) : 0U,
            .has_local_payload = has_local,
        };
      }
      return true;
    }
    std::size_t child_slot = 0U;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    bool searched = false;
    if (n >= 16U) [[likely]] {
      PageFrame::IndexPivotHint& hint = peek->index_pivot_hint();
      if (hint.state != 6U || hint.key != hkey || hint.cell_count != n) {
        if (hint.state != 3U || hint.key != hkey || hint.cell_count != n) {
          if (page_view.TryBuildTableInteriorPivots(hint.pivots)) {
            hint.key = hkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.state = 6U;
          } else {
            hint.key = hkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.state = 3U;
          }
        }
      }
      if (hint.state == 6U) [[likely]] {
        const auto& piv = hint.pivots;
        std::size_t j = 0U;
        j += (piv[j + 7U] < rowid) ? 8U : 0U;
        j += (piv[j + 3U] < rowid) ? 4U : 0U;
        j += (piv[j + 1U] < rowid) ? 2U : 0U;
        j += (piv[j] < rowid) ? 1U : 0U;
        if (j < 15U && piv[j] == rowid) {
          child_slot = ((j + 1U) * n) / 16U;
          searched = true;
        } else {
          const std::size_t lo = (j == 0U) ? 0U : (((j * n) / 16U) + 1U);
          const std::size_t hi = (j == 15U) ? n : (((j + 1U) * n) / 16U);
          searched = page_view.TrySearchInteriorRowidRange(
              rowid, InteriorRowidRange{.lo = lo, .hi = hi}, child_slot);
        }
      }
    }
#else
    constexpr bool searched = false;
#endif
    if (!searched) {
      BtreePageSearchResult search{};
      if (!page_view.TrySearchRowid(rowid, search)) {
        const auto slow = page_view.SearchRowid(rowid);
        if (!slow.has_value()) {
          return false;
        }
        search = *slow;
      }
      child_slot = search.insertion_index;
    }
    PageNumber next_page{};
    if (!page_view.TryReadInteriorChild(child_slot, next_page)) {
      return false;
    }
    cur_page = next_page;
  }
  return false;
}

bool BtreeWriterCore::TryPeekTableRowFast(PageNumber root_page, std::int64_t rowid,
                                          std::optional<TableLeafHint> hint, bool& found_out,
                                          ByteView& local_payload_out,
                                          TableLeafHint* hint_out) const noexcept {
  if (!geometry_.has_value()) {
    return false;
  }
  const BtreePageGeometry geom = *geometry_;
  if (hint.has_value() && hint->leaf_page.value() != 0U &&
      hint->leaf_page.value() <= pager_->page_count() && hint->leaf_page != geom.locking_page()) {
    if (const PageFrame* const peek = pager_->TryPeekCachedFrame(hint->leaf_page);
        peek != nullptr) {
      std::optional<BtreePageView> view;
      if (!TryParseCachedPage(*peek, hint->leaf_page, geom, view)) {
        auto parsed = ParseCachedPage(*peek, hint->leaf_page, geom);
        if (parsed.has_value()) {
          view.emplace(*parsed);
        }
      }
      if (view.has_value() && view->is_table() && view->is_leaf() &&
          hint->cell_index < view->cell_count()) {
        ByteView local{};
        std::int64_t existing_rowid = 0;
        if (view->TryDecodeLeafLocalCell(hint->cell_index, local, &existing_rowid) &&
            existing_rowid == rowid) {
          found_out = true;
          local_payload_out = local;
          if (hint_out != nullptr) {
            *hint_out = *hint;
          }
          return true;
        }
      }
    }
  }
  PageNumber cur_page = root_page;
  for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
    const PageFrame* const peek = pager_->TryPeekCachedFrame(cur_page);
    if (peek == nullptr) {
      return false;
    }
    std::optional<BtreePageView> view;
    if (!TryParseCachedPage(*peek, cur_page, geom, view)) {
      auto parsed = ParseCachedPage(*peek, cur_page, geom);
      if (!parsed.has_value()) {
        return false;
      }
      view.emplace(*parsed);
    }
    if (!view.has_value()) {
      return false;
    }
    const BtreePageView& page_view = *view;
    if (!page_view.is_table()) {
      return false;
    }
    if (page_view.cell_count() == 0U) {
      if (depth == 0U && page_view.is_leaf()) {
        found_out = false;
        local_payload_out = {};
        return true;
      }
      return false;
    }
    auto search = page_view.SearchRowid(rowid);
    if (!search.has_value()) {
      return false;
    }
    if (page_view.is_leaf()) {
      if (search->comparison != 0) {
        found_out = false;
        local_payload_out = {};
        return true;
      }
      ByteView local{};
      if (!page_view.TryDecodeLeafLocalCell(search->cell_index, local)) {
        return false;
      }
      found_out = true;
      local_payload_out = local;
      if (hint_out != nullptr) {
        *hint_out = TableLeafHint{.leaf_page = cur_page, .cell_index = search->cell_index};
      }
      return true;
    }
    PageNumber next_page{};
    if (!page_view.TryReadInteriorChild(search->insertion_index, next_page)) {
      return false;
    }
    cur_page = next_page;
  }
  return false;
}

Result<bool> BtreeWriterCore::TryFastRightmostTableInsert(PageNumber root_page, std::int64_t rowid,
                                                          ByteView payload) {
  const auto geom_opt = geometry_;
  if (!geom_opt.has_value() || database_->HasCursors(root_page)) {
    return false;
  }
  RootEntry* const found = FindRootEntry(root_page);
  if (found == nullptr) {
    return false;
  }
  RootEntry& entry = *found;
  if (!entry.rightmost_leaf_valid || rowid <= entry.rightmost_max_rowid ||
      entry.rightmost_write_generation != pager_->write_transaction_generation()) {
    return false;
  }
  const BtreePageGeometry geom = *geom_opt;
  if (payload.size() > geom.maximum_table_leaf_local_payload().value()) {
    return false;
  }
  const std::size_t payload_vlen =
      payload.size() < 0x80U
          ? 1U
          : (payload.size() < 0x4000U ? 2U : SqliteVarintLength(payload.size()).value());
  const auto u_rowid = std::bit_cast<std::uint64_t>(rowid);
  const std::size_t rowid_vlen =
      u_rowid < 0x80U
          ? 1U
          : (u_rowid < 0x4000U ? 2U
                               : (u_rowid < 0x200000U ? 3U : SqliteVarintLength(u_rowid).value()));
  const std::size_t unpadded = payload_vlen + rowid_vlen + payload.size();
  const std::size_t cell_size = unpadded < 4U ? 4U : unpadded;

  const PageNumber leaf_page = entry.rightmost_leaf;
  std::optional<ReadPagePin> rpin = pager_->TryReadCachedPage(leaf_page);
  if (!rpin.has_value()) {
    auto read = pager_->ReadPage(leaf_page);
    if (!read.has_value()) {
      entry.rightmost_leaf_valid = false;
      return std::unexpected(std::move(read.error()));
    }
    rpin.emplace(std::move(*read));
  }
  const ByteView ro = rpin->frame().bytes();
  const std::size_t hdr = leaf_page == PageNumber{1} ? 100U : 0U;
  const std::size_t usable_size = geom.usable_size().value();
  if (ro.size() < usable_size || hdr + 8U > usable_size ||
      ro[hdr] != std::byte{static_cast<std::uint8_t>(BtreePageType::LeafTable)}) {
    entry.rightmost_leaf_valid = false;
    return false;
  }
  const auto first_freeblock = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 1U, 2U).first<2U>());
  const std::size_t cell_count = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 3U, 2U).first<2U>());
  if (first_freeblock != 0U || cell_count == 0U) {
    entry.rightmost_leaf_valid = false;
    return false;
  }
  std::size_t content_offset = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 5U, 2U).first<2U>());
  if (content_offset == 0U && usable_size == 65536U) {
    content_offset = 65536U;
  }
  const std::size_t pointer_end = hdr + 8U + (cell_count * 2U);
  if (content_offset < pointer_end || content_offset > usable_size ||
      cell_size + 2U > content_offset - pointer_end) {
    entry.rightmost_leaf_valid = false;
    return false;
  }

  // Verify last cell's rowid still equals entry.rightmost_max_rowid.
  const std::size_t last_off =
      LoadBigEndian<std::uint16_t>(ro.subspan(pointer_end - 2U, 2U).first<2U>());
  if (last_off < content_offset || last_off >= usable_size) {
    entry.rightmost_leaf_valid = false;
    return false;
  }
  const std::byte* const lp = ro.data() + last_off;
  const std::size_t lavail = usable_size - last_off;
  std::size_t lcur = 0U;
  if (std::to_integer<std::uint8_t>(lp[0]) < 0x80U) {
    lcur = 1U;
  } else {
    const auto last_ps = DecodeSqliteVarintFast(ByteView{lp, lavail});
    if (!last_ps.has_value()) {
      entry.rightmost_leaf_valid = false;
      return false;
    }
    lcur = last_ps->bytes_consumed.value();
  }
  if (lcur >= lavail) {
    entry.rightmost_leaf_valid = false;
    return false;
  }
  std::int64_t last_rowid_val = 0;
  const std::byte* const rp = lp + lcur;
  const std::size_t ravail = lavail - lcur;
  const auto r0 = std::to_integer<std::uint8_t>(rp[0]);
  if (r0 < 0x80U) {
    last_rowid_val = static_cast<std::int64_t>(r0);
  } else if (ravail >= 2U && std::to_integer<std::uint8_t>(rp[1]) < 0x80U) {
    last_rowid_val =
        static_cast<std::int64_t>((static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) |
                                  static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[1])));
  } else if (ravail >= 3U && std::to_integer<std::uint8_t>(rp[2]) < 0x80U) {
    last_rowid_val = static_cast<std::int64_t>(
        (static_cast<std::uint64_t>(r0 & 0x7FU) << 14U) |
        (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[1]) & 0x7FU) << 7U) |
        static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[2])));
  } else {
    const auto last_rid = DecodeSqliteVarintFast(ByteView{rp, ravail});
    if (!last_rid.has_value()) {
      entry.rightmost_leaf_valid = false;
      return false;
    }
    last_rowid_val = std::bit_cast<std::int64_t>(last_rid->value);
  }
  if (last_rowid_val != entry.rightmost_max_rowid) {
    entry.rightmost_leaf_valid = false;
    return false;
  }

  std::optional<WritePagePin> wpin_holder;
  MutableByteView writable = pager_->TryBorrowAlreadyWritableBytes(*rpin);
  if (writable.empty()) {
    auto wpin = pager_->WritePage(std::move(*rpin));
    if (!wpin.has_value()) {
      entry.rightmost_leaf_valid = false;
      return std::unexpected(std::move(wpin.error()));
    }
    auto bytes = wpin->mutable_bytes();
    if (!bytes.has_value()) {
      entry.rightmost_leaf_valid = false;
      return std::unexpected(std::move(bytes.error()));
    }
    writable = *bytes;
    wpin_holder.emplace(std::move(*wpin));
  }

  const std::size_t new_offset = content_offset - cell_size;
  std::byte* const dst = writable.data();
  std::size_t pos = new_offset;
  if (payload.size() < 0x80U) {
    dst[pos++] = static_cast<std::byte>(payload.size());
  } else {
    const auto enc = EncodeSqliteVarint(payload.size(), writable.subspan(pos, payload_vlen));
    if (!enc.has_value()) {
      entry.rightmost_leaf_valid = false;
      return false;
    }
    pos += payload_vlen;
  }
  if (u_rowid < 0x80U) {
    dst[pos++] = static_cast<std::byte>(u_rowid);
  } else if (u_rowid < 0x4000U) {
    dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
    dst[pos++] = static_cast<std::byte>(u_rowid & 0x7FU);
  } else if (u_rowid < 0x200000U) {
    dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 14U) & 0x7FU));
    dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
    dst[pos++] = static_cast<std::byte>(u_rowid & 0x7FU);
  } else {
    const auto enc = EncodeSqliteVarint(u_rowid, writable.subspan(pos, rowid_vlen));
    if (!enc.has_value()) {
      entry.rightmost_leaf_valid = false;
      return false;
    }
    pos += rowid_vlen;
  }
  if (!payload.empty()) {
    std::memcpy(dst + pos, payload.data(), payload.size());
  }
  if (unpadded < cell_size) {
    std::memset(dst + new_offset + unpadded, 0, cell_size - unpadded);
  }
  StoreBigEndian<std::uint16_t>(writable.subspan(pointer_end, 2U).first<2U>(),
                                static_cast<std::uint16_t>(new_offset));
  StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 3U, 2U).first<2U>(),
                                static_cast<std::uint16_t>(cell_count + 1U));
  StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 5U, 2U).first<2U>(),
                                static_cast<std::uint16_t>(new_offset));
  entry.rightmost_max_rowid = rowid;
  return true;
}

Result<BtreePageView> BtreeWriterCore::ParseCachedPage(const PageFrame& frame,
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
    if (parsed->is_leaf() && parsed->first_freeblock() == 0U) {
      const std::size_t hdr = expected_page == PageNumber{1} ? 100U : 0U;
      const std::size_t ptr_end = hdr + 8U + (parsed->cell_count() * 2U);
      const std::size_t content_plus_frag =
          parsed->cell_content_offset().value() + parsed->fragmented_free_bytes().value();
      if (content_plus_frag >= ptr_end && content_plus_frag <= geometry.usable_size().value()) {
        const std::size_t free_bytes = content_plus_frag - ptr_end;
        if (free_bytes <= 65536U) {
          w1 |= kLeafFreeBytesValidBit | static_cast<std::uint64_t>(free_bytes);
        }
      }
    }
    frame.SetHeaderHint(PageFrame::HeaderHint{.key = key, .word0 = w0, .word1 = w1});
    return *parsed;
  }
  return BtreePageView::Parse(bytes, expected_page, geometry);
}

Result<bool> BtreeWriterCore::ContainsTableRowId(PageNumber root_page, std::int64_t rowid) const {
  if (const RootEntry* const found = FindRootEntry(root_page);
      found != nullptr && found->rightmost_leaf_valid &&
      found->rightmost_write_generation == pager_->write_transaction_generation() &&
      rowid > found->rightmost_max_rowid) {
    return false;
  }
  const auto geom_opt = geometry_;
  if (!geom_opt.has_value()) {
    return std::unexpected(Misuse("database must be initialized before B-tree lookup"));
  }
  const BtreePageGeometry geom = *geom_opt;
  PageNumber cur_page = root_page;
  for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
    auto pin = pager_->ReadPage(cur_page);
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    auto view = ParseCachedPage(pin->frame(), cur_page, geom);
    if (!view.has_value()) {
      return std::unexpected(std::move(view.error()));
    }
    if (!view->is_table()) {
      return std::unexpected(Corruption("B-tree page has the wrong tree kind"));
    }
    if (view->cell_count() == 0U) {
      if (view->is_leaf()) {
        return false;
      }
      if (depth == 0U && cur_page == PageNumber{1}) {
        if (const auto rightmost = view->rightmost_child(); rightmost.has_value()) {
          cur_page = *rightmost;
          continue;
        }
      }
      return std::unexpected(Corruption("non-root B-tree page is empty"));
    }
    auto search = view->SearchRowid(rowid);
    if (!search.has_value()) {
      return std::unexpected(std::move(search.error()));
    }
    if (view->is_leaf()) {
      return search->comparison == 0;
    }
    PageNumber next_page{};
    if (!view->TryReadInteriorChild(search->insertion_index, next_page)) {
      if (search->insertion_index == view->cell_count()) {
        return std::unexpected(Corruption("B-tree interior page is missing its rightmost child"));
      }
      auto cell = view->cell(search->insertion_index);
      if (!cell.has_value()) {
        return std::unexpected(std::move(cell.error()));
      }
      if (!cell->left_child().has_value()) {
        return std::unexpected(Corruption("B-tree interior cell is missing its left child"));
      }
      next_page = *cell->left_child();
    }
    cur_page = next_page;
  }
  return std::unexpected(Corruption("B-tree depth exceeds SQLite's cursor limit"));
}

Result<std::optional<std::int64_t>> BtreeWriterCore::FindTableMaxRowId(PageNumber root_page) const {
  if (const RootEntry* const found = FindRootEntry(root_page);
      found != nullptr && found->rightmost_leaf_valid &&
      found->rightmost_write_generation == pager_->write_transaction_generation()) {
    return std::optional<std::int64_t>{found->rightmost_max_rowid};
  }
  const auto geom_opt = geometry_;
  if (!geom_opt.has_value()) {
    return std::unexpected(Misuse("database must be initialized before B-tree lookup"));
  }
  const BtreePageGeometry geom = *geom_opt;
  PageNumber cur_page = root_page;
  for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
    auto pin = pager_->ReadPage(cur_page);
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    auto view = ParseCachedPage(pin->frame(), cur_page, geom);
    if (!view.has_value()) {
      return std::unexpected(std::move(view.error()));
    }
    if (!view->is_table()) {
      return std::unexpected(Corruption("B-tree page has the wrong tree kind"));
    }
    if (view->is_leaf()) {
      if (view->cell_count() == 0U) {
        return std::optional<std::int64_t>{};
      }
      ByteView ignored_local{};
      std::int64_t max_rowid = 0;
      if (view->TryDecodeLeafLocalCell(view->cell_count() - 1U, ignored_local, &max_rowid)) {
        return std::optional<std::int64_t>{max_rowid};
      }
      auto cell = view->cell(view->cell_count() - 1U);
      if (!cell.has_value()) {
        return std::unexpected(std::move(cell.error()));
      }
      if (!cell->rowid().has_value()) {
        return std::unexpected(Corruption("table B-tree cell is missing its rowid"));
      }
      return cell->rowid();
    }
    const auto rightmost = view->rightmost_child();
    if (!rightmost.has_value()) {
      return std::unexpected(Corruption("B-tree interior page is missing its rightmost child"));
    }
    cur_page = *rightmost;
  }
  return std::unexpected(Corruption("B-tree depth exceeds SQLite's cursor limit"));
}

Result<BtreeWriterCore::FastReplaceResult> BtreeWriterCore::TryFastTableReplaceInPlace(
    PageNumber root_page, std::int64_t rowid, ByteView payload,
    std::optional<TableLeafHint> leaf_hint) {
  const auto geom_opt = geometry_;
  if (!geom_opt.has_value()) {
    return FastReplaceResult::Fallback;
  }
  const BtreePageGeometry geom = *geom_opt;
  if (payload.size() > geom.maximum_table_leaf_local_payload().value()) {
    return FastReplaceResult::Fallback;
  }
  PageNumber cur_page = root_page;
  std::optional<std::size_t> found_offset;
  std::optional<ReadPagePin> leaf_pin;
  if (leaf_hint.has_value() && leaf_hint->leaf_page.value() != 0U &&
      leaf_hint->leaf_page.value() <= pager_->page_count() &&
      leaf_hint->leaf_page != geom.locking_page()) {
    std::optional<ReadPagePin> pin = pager_->TryReadCachedPage(leaf_hint->leaf_page);
    if (!pin.has_value()) {
      auto read = pager_->ReadPage(leaf_hint->leaf_page);
      if (!read.has_value()) {
        return std::unexpected(std::move(read.error()));
      }
      pin.emplace(std::move(*read));
    }
    const ByteView page_bytes = pin->frame().bytes();
    std::optional<BtreePageView> view;
    if (!TryParseCachedPage(pin->frame(), leaf_hint->leaf_page, geom, view)) {
      auto parsed = ParseCachedPage(pin->frame(), leaf_hint->leaf_page, geom);
      if (parsed.has_value()) {
        view.emplace(*parsed);
      }
    }
    if (view.has_value() && view->is_table() && view->is_leaf() &&
        leaf_hint->cell_index < view->cell_count()) {
      ByteView existing_local{};
      std::int64_t existing_rowid = 0;
      if (view->TryDecodeLeafLocalCell(leaf_hint->cell_index, existing_local, &existing_rowid) &&
          existing_rowid == rowid) {
        if (existing_local.size() != payload.size()) {
          return FastReplaceResult::Fallback;
        }
        cur_page = leaf_hint->leaf_page;
        found_offset = static_cast<std::size_t>(existing_local.data() - page_bytes.data());
        leaf_pin.emplace(std::move(*pin));
      }
    }
  }
  if (!found_offset.has_value()) {
    for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
      auto pin = pager_->ReadPage(cur_page);
      if (!pin.has_value()) {
        return std::unexpected(std::move(pin.error()));
      }
      const ByteView page_bytes = pin->frame().bytes();
      auto view = ParseCachedPage(pin->frame(), cur_page, geom);
      if (!view.has_value()) {
        return std::unexpected(std::move(view.error()));
      }
      if (!view->is_table()) {
        return std::unexpected(Corruption("B-tree page has the wrong tree kind"));
      }
      if (view->cell_count() == 0U) {
        if (depth == 0U && view->is_leaf()) {
          return FastReplaceResult::NotFound;
        }
        return FastReplaceResult::Fallback;
      }
      auto search = view->SearchRowid(rowid);
      if (!search.has_value()) {
        return std::unexpected(std::move(search.error()));
      }
      if (!view->is_leaf()) {
        PageNumber next_page{};
        if (!view->TryReadInteriorChild(search->insertion_index, next_page)) {
          if (search->insertion_index == view->cell_count()) {
            return std::unexpected(
                Corruption("B-tree interior page is missing its rightmost child"));
          }
          auto cell = view->cell(search->insertion_index);
          if (!cell.has_value()) {
            return std::unexpected(std::move(cell.error()));
          }
          if (!cell->left_child().has_value()) {
            return std::unexpected(Corruption("B-tree interior cell is missing its left child"));
          }
          next_page = *cell->left_child();
        }
        cur_page = next_page;
        continue;
      }
      if (search->comparison != 0) {
        return FastReplaceResult::NotFound;
      }
      ByteView existing_local{};
      if (!view->TryDecodeLeafLocalCell(search->cell_index, existing_local) ||
          existing_local.size() != payload.size()) {
        return FastReplaceResult::Fallback;
      }
      found_offset = static_cast<std::size_t>(existing_local.data() - page_bytes.data());
      leaf_pin.emplace(std::move(*pin));
      break;
    }
  }
  if (!found_offset.has_value() || !leaf_pin.has_value()) {
    return std::unexpected(Corruption("B-tree depth exceeds SQLite's cursor limit"));
  }
  if (!database_->HasCursors(root_page)) {
    if (const MutableByteView fast_writable =
            pager_->TryBorrowAlreadyWritableBytes(*leaf_pin, /*preserve_header_hint=*/true);
        !fast_writable.empty()) {
      if (*found_offset > fast_writable.size() ||
          payload.size() > fast_writable.size() - *found_offset) {
        return std::unexpected(Corruption("B-tree local payload range is invalid"));
      }
      if (!payload.empty()) {
        std::memmove(fast_writable.data() + static_cast<std::ptrdiff_t>(*found_offset),
                     payload.data(), payload.size());
      }
      return FastReplaceResult::Replaced;
    }
  }
  auto wpin = [&]() -> Result<WritePagePin> {
    if (database_->HasCursors(root_page)) {
      leaf_pin.reset();
      auto saved = database_->SaveCursors(root_page, nullptr);
      if (!saved.has_value()) {
        return std::unexpected(std::move(saved.error()));
      }
      return pager_->WritePage(cur_page);
    }
    return pager_->WritePage(std::move(*leaf_pin));
  }();
  if (!wpin.has_value()) {
    return std::unexpected(std::move(wpin.error()));
  }
  auto writable = wpin->mutable_bytes();
  if (!writable.has_value()) {
    return std::unexpected(std::move(writable.error()));
  }
  if (*found_offset > writable->size() || payload.size() > writable->size() - *found_offset) {
    return std::unexpected(Corruption("B-tree local payload range is invalid"));
  }
  if (!payload.empty()) {
    std::memmove(writable->data() + static_cast<std::ptrdiff_t>(*found_offset), payload.data(),
                 payload.size());
  }
  return FastReplaceResult::Replaced;
}

bool WritableCursor::TryBorrowCurrentTableLocalFast(ByteView& payload_out,
                                                    std::int64_t* rowid_out) const noexcept {
  if (owner_ == nullptr || !table_ || state_ != BtreeCursorPhase::Valid || frame_count_ == 0U ||
      HasMoved()) {
    return false;
  }
  const std::size_t slot = frames_[frame_count_ - 1U].owner_slot;
  const auto frame = owner_->Frame(slot);
  if (!frame.has_value()) {
    return false;
  }
  const PageNumber page_number = frame->get().page_number();
  std::optional<BtreePageView> view;
  if (!TryParseFrameHeaderCached(frame->get(), page_number, geometry_, view)) {
    auto parsed = BtreeWriterCore::ParseCachedPage(frame->get(), page_number, geometry_);
    if (!parsed.has_value()) {
      return false;
    }
    view.emplace(*parsed);
  }
  if (!view.has_value() || !view->is_leaf() || !view->is_table() ||
      current_index_ >= view->cell_count()) {
    return false;
  }
  return view->TryDecodeLeafLocalCell(current_index_, payload_out, rowid_out);
}

bool WritableCursor::TryNextTableLocalFast(bool& has_next_out, ByteView& payload_out,
                                           std::int64_t& rowid_out) noexcept {
  if (owner_ == nullptr || !table_ || state_ != BtreeCursorPhase::Valid || frame_count_ == 0U ||
      HasMoved()) {
    return false;
  }
  const std::size_t slot = frames_[frame_count_ - 1U].owner_slot;
  const auto frame = owner_->Frame(slot);
  if (!frame.has_value()) {
    return false;
  }
  const PageNumber page_number = frame->get().page_number();
  std::optional<BtreePageView> view;
  if (!TryParseFrameHeaderCached(frame->get(), page_number, geometry_, view)) {
    auto parsed = BtreeWriterCore::ParseCachedPage(frame->get(), page_number, geometry_);
    if (!parsed.has_value()) {
      return false;
    }
    view.emplace(*parsed);
  }
  if (!view.has_value() || !view->is_leaf() || !view->is_table()) {
    return false;
  }
  const std::size_t next_index = current_index_ + 1U;
  if (next_index >= view->cell_count()) {
    return false;
  }
  if (!view->TryDecodeLeafLocalCell(next_index, payload_out, &rowid_out)) {
    return false;
  }
  SetCurrentIndex(next_index);
  frames_[frame_count_ - 1U].child_index = next_index;
  has_next_out = true;
  return true;
}

bool WritableCursor::TryFastReplaceCurrentTable(ByteView payload) noexcept {
  if (owner_ == nullptr || !table_ || state_ != BtreeCursorPhase::Valid || frame_count_ == 0U ||
      multiple() || HasMoved() ||
      payload.size() > geometry_.maximum_table_leaf_local_payload().value()) {
    return false;
  }
  const std::size_t slot = frames_[frame_count_ - 1U].owner_slot;
  const auto frame = owner_->Frame(slot);
  if (!frame.has_value()) {
    return false;
  }
  const PageNumber leaf_page = frame->get().page_number();
  std::optional<BtreePageView> view;
  std::optional<std::size_t> cached_free;
  std::uint64_t hint_key = 0U;
  if (!TryParseFrameHeaderCached(frame->get(), leaf_page, geometry_, view, &cached_free,
                                 &hint_key)) {
    auto parsed = BtreeWriterCore::ParseCachedPage(frame->get(), leaf_page, geometry_);
    if (!parsed.has_value()) {
      return false;
    }
    view.emplace(*parsed);
    cached_free = TryGetCachedLeafFreeBytes(frame->get(), leaf_page, geometry_);
    hint_key = BtreePageView::HeaderHintKey(leaf_page, geometry_);
  }
  if (!view.has_value() || !view->is_leaf() || !view->is_table() ||
      current_index_ >= view->cell_count()) {
    return false;
  }
  ByteView existing_local{};
  std::int64_t rowid = 0;
  if (!view->TryDecodeLeafLocalCell(current_index_, existing_local, &rowid)) {
    return false;
  }
  const ByteView page_bytes = frame->get().bytes();
  if (existing_local.size() == payload.size()) [[likely]] {
    const auto found_offset = static_cast<std::size_t>(existing_local.data() - page_bytes.data());
    const MutableByteView writable = owner_->TryBorrowFastWritable(slot, true);
    if (writable.empty() || found_offset > writable.size() ||
        payload.size() > writable.size() - found_offset) {
      return false;
    }
    owner_->NoteMutation();
    if (!payload.empty()) {
      std::memmove(writable.data() + static_cast<std::ptrdiff_t>(found_offset), payload.data(),
                   payload.size());
    }
    return true;
  }

  const std::size_t hdr = leaf_page == PageNumber{1} ? 100U : 0U;
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t ptr_off = hdr + 8U + (current_index_ * 2U);
  if (ptr_off + 2U > page_bytes.size()) {
    return false;
  }
  const std::size_t old_cell_offset =
      LoadBigEndian<std::uint16_t>(page_bytes.subspan(ptr_off, 2U).first<2U>());
  const std::size_t old_cell_end =
      static_cast<std::size_t>(existing_local.data() - page_bytes.data()) + existing_local.size();
  if (old_cell_end < old_cell_offset || old_cell_end > usable_size) {
    return false;
  }
  const std::size_t old_cell_size = std::max<std::size_t>(4U, old_cell_end - old_cell_offset);
  std::array<std::byte, 9> payload_vbuf;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::size_t payload_vlen = 1U;
  if (payload.size() < 0x80U) [[likely]] {
    payload_vbuf[0] = static_cast<std::byte>(payload.size());
  } else {
    const auto pv = EncodeSqliteVarint(payload.size(), MutableByteView{payload_vbuf});
    if (!pv.has_value()) {
      return false;
    }
    payload_vlen = pv->value();
  }
  std::array<std::byte, 9> rowid_vbuf;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::size_t rowid_vlen = 0U;
  const auto u_rowid = std::bit_cast<std::uint64_t>(rowid);
  if (u_rowid < 0x80U) {
    rowid_vbuf[0] = static_cast<std::byte>(u_rowid);
    rowid_vlen = 1U;
  } else if (u_rowid < 0x4000U) {
    rowid_vbuf[0] = static_cast<std::byte>(0x80U | (u_rowid >> 7U));
    rowid_vbuf[1] = static_cast<std::byte>(u_rowid & 0x7FU);
    rowid_vlen = 2U;
  } else if (u_rowid < 0x200000U) {
    rowid_vbuf[0] = static_cast<std::byte>(0x80U | (u_rowid >> 14U));
    rowid_vbuf[1] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
    rowid_vbuf[2] = static_cast<std::byte>(u_rowid & 0x7FU);
    rowid_vlen = 3U;
  } else {
    const auto rv = EncodeSqliteVarint(u_rowid, MutableByteView{rowid_vbuf});
    if (!rv.has_value()) {
      return false;
    }
    rowid_vlen = rv->value();
  }
  const std::size_t unpadded = payload_vlen + rowid_vlen + payload.size();
  const std::size_t new_cell_size = unpadded < 4U ? 4U : unpadded;
  const auto write_new_cell = [&](std::byte* dst, std::size_t off) noexcept {
    std::size_t pos = off;
    std::memcpy(dst + pos, payload_vbuf.data(), payload_vlen);
    pos += payload_vlen;
    std::memcpy(dst + pos, rowid_vbuf.data(), rowid_vlen);
    pos += rowid_vlen;
    if (!payload.empty()) {
      std::memmove(dst + pos, payload.data(), payload.size());
    }
    if (unpadded < new_cell_size) {
      std::memset(dst + off + unpadded, 0, new_cell_size - unpadded);
    }
  };

  const bool is_root = (frame_count_ == 1U);
  if (new_cell_size < old_cell_size) {
    const std::size_t diff = old_cell_size - new_cell_size;
    if (diff <= 3U) {
      const std::size_t recorded_frags = view->fragmented_free_bytes().value();
      if (recorded_frags + diff <= 60U) {
        const MutableByteView writable = owner_->TryBorrowFastWritable(slot, true);
        if (writable.empty()) {
          return false;
        }
        owner_->NoteMutation();
        write_new_cell(writable.data(), old_cell_offset);
        writable[hdr + 7U] = static_cast<std::byte>(recorded_frags + diff);
        const std::optional<std::size_t> updated_free =
            cached_free.has_value() ? std::optional<std::size_t>{*cached_free + diff}
                                    : std::nullopt;
        UpdateLeafHeaderHintWithKey(frame->get(), hint_key, BtreePageType::LeafTable, hdr,
                                    view->cell_count(), view->cell_content_offset().value(),
                                    view->first_freeblock(), recorded_frags + diff, updated_free);
        return true;
      }
    } else {
      LeafFreeSpacePlan tail_plan{};
      if (PlanLeafFreeSpace(page_bytes,
                            LeafFreeSpaceRequest{
                                .header_offset = hdr,
                                .usable_size = usable_size,
                                .cell_offset = old_cell_offset + new_cell_size,
                                .cell_size = diff,
                                .is_root = is_root,
                                .removing_cell = false,
                                .known_free_bytes = cached_free,
                            },
                            tail_plan)) {
        const MutableByteView writable = owner_->TryBorrowFastWritable(slot, true);
        if (writable.empty()) {
          return false;
        }
        owner_->NoteMutation();
        write_new_cell(writable.data(), old_cell_offset);
        ApplyLeafFreeSpace(writable, hdr, tail_plan);
        UpdateLeafHeaderHintWithKey(frame->get(), hint_key, BtreePageType::LeafTable, hdr,
                                    tail_plan.cell_count, tail_plan.updated_content_offset,
                                    tail_plan.updated_first_freeblock, tail_plan.new_fragments,
                                    tail_plan.new_free_bytes);
        return true;
      }
    }
    return false;
  }

  LeafFreeSpacePlan plan{};
  if (!PlanLeafFreeSpace(page_bytes,
                         LeafFreeSpaceRequest{
                             .header_offset = hdr,
                             .usable_size = usable_size,
                             .cell_offset = old_cell_offset,
                             .cell_size = old_cell_size,
                             .is_root = is_root,
                             .removing_cell = false,
                             .known_free_bytes = cached_free,
                         },
                         plan)) {
    return false;
  }
  const std::size_t pointer_end = hdr + 8U + (plan.cell_count * 2U);
  if (plan.updated_content_offset < pointer_end ||
      new_cell_size > plan.updated_content_offset - pointer_end) {
    return false;
  }
  const MutableByteView writable = owner_->TryBorrowFastWritable(slot, true);
  if (writable.empty()) {
    return false;
  }
  owner_->NoteMutation();
  ApplyLeafFreeSpace(writable, hdr, plan);
  const std::size_t new_offset = plan.updated_content_offset - new_cell_size;
  write_new_cell(writable.data(), new_offset);
  StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 5U, 2U).first<2U>(),
                                static_cast<std::uint16_t>(new_offset == 65536U ? 0U : new_offset));
  StoreBigEndian<std::uint16_t>(writable.subspan(ptr_off, 2U).first<2U>(),
                                static_cast<std::uint16_t>(new_offset));
  const std::optional<std::size_t> final_free =
      plan.new_free_bytes >= new_cell_size
          ? std::optional<std::size_t>{plan.new_free_bytes - new_cell_size}
          : std::nullopt;
  UpdateLeafHeaderHintWithKey(frame->get(), hint_key, BtreePageType::LeafTable, hdr,
                              plan.cell_count, new_offset, plan.updated_first_freeblock,
                              plan.new_fragments, final_free);
  return true;
}

bool WritableCursor::TryFastDeleteCurrentTableAndNext(bool& has_next_out) noexcept {
  if (owner_ == nullptr || !table_ || state_ != BtreeCursorPhase::Valid || frame_count_ == 0U ||
      multiple() || HasMoved()) {
    return false;
  }
  const std::size_t slot = frames_[frame_count_ - 1U].owner_slot;
  const auto frame = owner_->Frame(slot);
  if (!frame.has_value()) {
    return false;
  }
  const PageNumber leaf_page = frame->get().page_number();
  std::optional<BtreePageView> view;
  std::optional<std::size_t> cached_free;
  std::uint64_t hint_key = 0U;
  if (!TryParseFrameHeaderCached(frame->get(), leaf_page, geometry_, view, &cached_free,
                                 &hint_key)) {
    auto parsed = BtreeWriterCore::ParseCachedPage(frame->get(), leaf_page, geometry_);
    if (!parsed.has_value()) {
      return false;
    }
    view.emplace(*parsed);
    cached_free = TryGetCachedLeafFreeBytes(frame->get(), leaf_page, geometry_);
    hint_key = BtreePageView::HeaderHintKey(leaf_page, geometry_);
  }
  if (!view.has_value()) {
    return false;
  }
  const std::size_t cell_count = view->cell_count();
  if (!view->is_leaf() || !view->is_table() || current_index_ >= cell_count) {
    return false;
  }
  const bool is_root = (frame_count_ == 1U);
  // Only take the fast path when staying on this leaf (or emptying the root); leaf-end
  // transitions fall back cleanly to DeleteCurrentTableAndNext.
  if (current_index_ + 1U >= cell_count && !(is_root && cell_count == 1U)) {
    return false;
  }
  ByteView local_payload{};
  if (!view->TryDecodeLeafLocalCell(current_index_, local_payload)) {
    return false;
  }
  const ByteView ro = frame->get().bytes();
  const std::size_t hdr = leaf_page == PageNumber{1} ? 100U : 0U;
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t ptr_off = hdr + 8U + (current_index_ * 2U);
  if (ptr_off + 2U > ro.size()) {
    return false;
  }
  const std::size_t cell_offset = LoadBigEndian<std::uint16_t>(ro.subspan(ptr_off, 2U).first<2U>());
  const std::size_t cell_end =
      static_cast<std::size_t>(local_payload.data() - ro.data()) + local_payload.size();
  if (cell_end < cell_offset || cell_end > usable_size) {
    return false;
  }
  const std::size_t cell_size = std::max<std::size_t>(4U, cell_end - cell_offset);
  LeafFreeSpacePlan plan{};
  if (!PlanLeafFreeSpace(ro,
                         LeafFreeSpaceRequest{
                             .header_offset = hdr,
                             .usable_size = usable_size,
                             .cell_offset = cell_offset,
                             .cell_size = cell_size,
                             .is_root = is_root,
                             .removing_cell = true,
                             .known_free_bytes = cached_free,
                         },
                         plan)) {
    return false;
  }
  const MutableByteView writable = owner_->TryBorrowFastWritable(slot, true);
  if (writable.empty()) {
    return false;
  }
  owner_->NoteMutation();
  if (plan.empties_root) {
    std::memset(writable.data() + static_cast<std::ptrdiff_t>(hdr + 1U), 0, 4U);
    writable[hdr + 7U] = std::byte{0};
    StoreBigEndian<std::uint16_t>(
        writable.subspan(hdr + 5U, 2U).first<2U>(),
        static_cast<std::uint16_t>(usable_size == 65536U ? 0U : usable_size));
    UpdateLeafHeaderHintWithKey(frame->get(), hint_key, BtreePageType::LeafTable, hdr, 0U,
                                usable_size, 0U, 0U, usable_size - (hdr + 8U));
    InvalidatePosition();
    has_next_out = false;
    return true;
  }
  ApplyLeafFreeSpace(writable, hdr, plan);
  const std::size_t new_count = plan.cell_count - 1U;
  std::memmove(writable.data() + static_cast<std::ptrdiff_t>(ptr_off),
               writable.data() + static_cast<std::ptrdiff_t>(ptr_off + 2U),
               2U * (new_count - current_index_));
  StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 3U, 2U).first<2U>(),
                                static_cast<std::uint16_t>(new_count));
  UpdateLeafHeaderHintWithKey(frame->get(), hint_key, BtreePageType::LeafTable, hdr, new_count,
                              plan.updated_content_offset, plan.updated_first_freeblock,
                              plan.new_fragments, plan.new_free_bytes);
  frames_[frame_count_ - 1U].child_index = current_index_;
  has_next_out = true;
  return true;
}

}  // namespace btree_internal

using btree_internal::ValidateTableWriterHandle;

bool TableBtreeWriter::requires_rollback() const noexcept {
  return core_ != nullptr && core_->requires_rollback();
}

Result<bool> TableBtreeWriter::ContainsRowId(std::int64_t rowid) const {
  if (core_ != nullptr &&
      core_->ValidateRootFast(root_page_,
                              {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    bool found = false;
    if (core_->TryContainsTableRowIdFast(root_page_, rowid, found)) {
      return found;
    }
  }
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return core_->ContainsTableRowId(root_page_, rowid);
}

bool TableBtreeWriter::TryContainsRowIdFast(std::int64_t rowid, bool& found_out,
                                            TableLeafHint* hint_out) const noexcept {
  return core_ != nullptr &&
         core_->ValidateRootFast(
             root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_}) &&
         core_->TryContainsTableRowIdFast(root_page_, rowid, found_out, hint_out);
}

Result<std::optional<std::int64_t>> TableBtreeWriter::MaxRowId() const {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return core_->FindTableMaxRowId(root_page_);
}

Status TableBtreeWriter::Insert(std::int64_t rowid, ByteView payload, BtreeInsertMode mode) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("table B-tree writer is moved from"));
  }
  if (!core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    auto valid = core_->ValidateRoot(
        root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_});
    if (!valid.has_value()) {
      return valid;
    }
  }
  auto fast = core_->TryFastRightmostTableInsert(root_page_, rowid, payload);
  if (!fast.has_value()) {
    return std::unexpected(std::move(fast.error()));
  }
  if (*fast) {
    return {};
  }
  core_->InvalidateRightmostHint(root_page_);
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenTableCursor(owner, root_page_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  PageNumber rightmost_leaf{};
  auto inserted = cursor->InsertTable(rowid, payload,
                                      mode == BtreeInsertMode::InsertOnly
                                          ? btree_internal::BtreeInsertMode::InsertOnly
                                          : btree_internal::BtreeInsertMode::Replace,
                                      core_->workspace(), &rightmost_leaf);
  if (inserted.has_value() && rightmost_leaf.value() != 0U) {
    core_->UpdateRightmostHint({
        .root_page = root_page_,
        .leaf_page = rightmost_leaf,
        .max_rowid = rowid,
    });
  }
  return inserted;
}

bool TableBtreeWriter::TryInsertRightmostFast(std::int64_t rowid, ByteView payload) noexcept {
  return core_ != nullptr &&
         core_->ValidateRootFast(
             root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_}) &&
         core_->TryFastRightmostTableInsertBorrowOnly(root_page_, rowid, payload);
}

bool TableBtreeWriter::TryUpdateExistingInPlaceFast(
    std::int64_t rowid, ByteView payload, std::optional<TableLeafHint> leaf_hint) noexcept {
  return core_ != nullptr &&
         core_->ValidateRootFast(
             root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_}) &&
         core_->TryFastTableReplaceInPlaceBorrowOnly(root_page_, rowid, payload, leaf_hint);
}

Result<bool> TableBtreeWriter::UpdateExisting(std::int64_t rowid, ByteView payload,
                                              std::optional<TableLeafHint> leaf_hint) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("table B-tree writer is moved from"));
  }
  if (!core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    auto valid = core_->ValidateRoot(
        root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_});
    if (!valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
  }
  if (core_->TryFastTableReplaceInPlaceBorrowOnly(root_page_, rowid, payload, leaf_hint)) {
    return true;
  }
  auto fast = core_->TryFastTableReplaceInPlace(root_page_, rowid, payload, leaf_hint);
  if (!fast.has_value()) {
    return std::unexpected(std::move(fast.error()));
  }
  if (*fast == btree_internal::BtreeWriterCore::FastReplaceResult::Replaced) {
    return true;
  }
  if (*fast == btree_internal::BtreeWriterCore::FastReplaceResult::NotFound) {
    return false;
  }
  core_->InvalidateRightmostHint(root_page_);
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenTableCursor(owner, root_page_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto seek = cursor->SeekTable(rowid);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  if (!seek->exact) {
    return false;
  }
  auto replaced = cursor->ReplaceCurrentTable(payload, core_->workspace(), /*reseek_after=*/false);
  if (!replaced.has_value()) {
    return std::unexpected(std::move(replaced.error()));
  }
  return true;
}

bool TableBtreeWriter::TryDeleteFast(std::int64_t rowid, bool& deleted_out,
                                     std::optional<TableLeafHint> leaf_hint) noexcept {
  return core_ != nullptr &&
         core_->ValidateRootFast(
             root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_}) &&
         core_->TryFastTableLeafDeleteBorrowOnly(root_page_, rowid, deleted_out, leaf_hint);
}

Result<bool> TableBtreeWriter::Delete(std::int64_t rowid) {
  if (core_ != nullptr &&
      core_->ValidateRootFast(root_page_,
                              {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    bool deleted = false;
    if (core_->TryFastTableLeafDeleteBorrowOnly(root_page_, rowid, deleted)) {
      return deleted;
    }
  }
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  core_->InvalidateRightmostHint(root_page_);
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenTableCursor(owner, root_page_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto deleted = cursor->DeleteTable(rowid, core_->workspace());
  if (!deleted.has_value()) {
    return deleted.error().code() == ErrorCode::NotFound
               ? Result<bool>{false}
               : Result<bool>{std::unexpected(std::move(deleted.error()))};
  }
  return true;
}

class TableBtreeMutationCursor::Impl final : public btree_internal::RetainedMutationCursorState {
 public:
  using RetainedMutationCursorState::RetainedMutationCursorState;

  [[nodiscard]] static Result<std::unique_ptr<Impl>> Create(
      std::shared_ptr<btree_internal::BtreeWriterCore> core, PageNumber root_page,
      btree_internal::BtreeWriterCore::RootValidation validation) {
    return RetainedMutationCursorState::Create<Impl>(std::move(core), root_page, validation,
                                                     std::nullopt);
  }

  // BYTE_VECTOR_RESIZABLE_SCRATCH: table overflow reads resize this buffer.
  std::vector<std::byte> scratch_;
};

Result<TableBtreeMutationCursor> TableBtreeWriter::OpenMutationCursor() {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  core_->InvalidateRightmostHint(root_page_);
  auto impl = TableBtreeMutationCursor::Impl::Create(
      core_, root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_});
  if (!impl.has_value()) {
    return std::unexpected(std::move(impl.error()));
  }
  return TableBtreeMutationCursor{std::move(*impl)};
}

TableBtreeMutationCursor::TableBtreeMutationCursor(TableBtreeMutationCursor&&) noexcept = default;
TableBtreeMutationCursor::TableBtreeMutationCursor(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
TableBtreeMutationCursor& TableBtreeMutationCursor::operator=(TableBtreeMutationCursor&&) noexcept =
    default;
TableBtreeMutationCursor::~TableBtreeMutationCursor() = default;

bool TableBtreeMutationCursor::valid() const noexcept {
  return impl_ != nullptr && impl_->cursor_.has_value() &&
         impl_->cursor_->state() == btree_internal::BtreeCursorPhase::Valid;
}

bool TableBtreeMutationCursor::HasMoved() const noexcept {
  return impl_ != nullptr && impl_->cursor_.has_value() && impl_->cursor_->HasMoved();
}

bool TableBtreeMutationCursor::HasPosition() const noexcept {
  return impl_ != nullptr && impl_->cursor_.has_value() && impl_->cursor_->HasPosition();
}

Result<bool> TableBtreeMutationCursor::RestorePosition() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return impl_->cursor_->RestorePosition();
}

Result<bool> TableBtreeMutationCursor::First() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return impl_->cursor_->FirstTable();
}

Result<bool> TableBtreeMutationCursor::Seek(std::int64_t rowid, BtreeSeekMode mode) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return impl_->cursor_->SeekTableMode(rowid, mode);
}

Result<bool> TableBtreeMutationCursor::Next() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return impl_->cursor_->NextTable();
}

bool TableBtreeMutationCursor::TryBorrowLocalPayload(ByteView& payload_out,
                                                     std::int64_t* rowid_out) const noexcept {
  if (impl_ == nullptr || !impl_->cursor_.has_value() ||
      !impl_->core_->ValidateRootFast(impl_->root_page_, impl_->validation_)) {
    return false;
  }
  impl_->owner_.SyncTransactionGeneration();
  return impl_->cursor_->TryBorrowCurrentTableLocalFast(payload_out, rowid_out);
}

bool TableBtreeMutationCursor::TryNextLocalFast(bool& has_next_out, ByteView& payload_out,
                                                std::int64_t& rowid_out) noexcept {
  if (impl_ == nullptr || !impl_->cursor_.has_value() ||
      !impl_->core_->ValidateRootFast(impl_->root_page_, impl_->validation_)) {
    return false;
  }
  impl_->owner_.SyncTransactionGeneration();
  return impl_->cursor_->TryNextTableLocalFast(has_next_out, payload_out, rowid_out);
}

Result<std::int64_t> TableBtreeMutationCursor::rowid() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto& cursor = *impl_->cursor_;
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  auto cell = cursor.CurrentTableCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  const auto rowid = cell->rowid();
  if (!rowid.has_value()) {
    std::terminate();
  }
  return *rowid;
}

Result<FileOffset> TableBtreeMutationCursor::payload_offset() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto& cursor = *impl_->cursor_;
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  return cursor.CurrentTablePayloadOffset();
}

Result<BtreePayloadView> TableBtreeMutationCursor::payload() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto& cursor = *impl_->cursor_;
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  auto cell = cursor.CurrentTableCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return BtreePayloadView{cell->payload_size(), cell->local_payload()};
}

Status TableBtreeMutationCursor::ReadPayload(ByteOffset offset, MutableByteView destination) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto& cursor = *impl_->cursor_;
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  return cursor.ReadTablePayload(offset, destination);
}

Result<TableBtreeMutationRow> TableBtreeMutationCursor::row() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto& cursor = *impl_->cursor_;
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  auto row = cursor.CurrentTableRow(impl_->scratch_);
  if (!row.has_value()) {
    return std::unexpected(std::move(row.error()));
  }
  return TableBtreeMutationRow{
      .rowid = row->rowid,
      .payload = row->payload,
  };
}

Status TableBtreeMutationCursor::ReplaceCurrent(ByteView payload) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return positioned;
  }
  auto result = impl_->ApplyMutation([this, payload] {
    return impl_->cursor_->ReplaceCurrentTable(payload, impl_->core_->workspace());
  });
  impl_->core_->InvalidateRightmostHint(impl_->root_page_);
  return result;
}

bool TableBtreeMutationCursor::TryReplaceCurrentFast(ByteView payload) noexcept {
  if (impl_ == nullptr || !impl_->cursor_.has_value() ||
      !impl_->core_->ValidateRootFast(impl_->root_page_, impl_->validation_)) {
    return false;
  }
  impl_->owner_.SyncTransactionGeneration();
  return impl_->cursor_->TryFastReplaceCurrentTable(payload);
}

Result<bool> TableBtreeMutationCursor::DeleteAndNext() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  auto result = impl_->ApplyMutation(
      [this] { return impl_->cursor_->DeleteCurrentTableAndNext(impl_->core_->workspace()); });
  impl_->core_->InvalidateRightmostHint(impl_->root_page_);
  return result;
}

bool TableBtreeMutationCursor::TryDeleteAndNextFast(bool& has_next_out) noexcept {
  if (impl_ == nullptr || !impl_->cursor_.has_value() ||
      !impl_->core_->ValidateRootFast(impl_->root_page_, impl_->validation_)) {
    return false;
  }
  impl_->owner_.SyncTransactionGeneration();
  if (!impl_->cursor_->TryFastDeleteCurrentTableAndNext(has_next_out)) {
    return false;
  }
  impl_->core_->InvalidateRightmostHint(impl_->root_page_);
  return true;
}

Result<std::uint64_t> TableBtreeWriter::Clear() {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto geometry = core_->geometry();
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return core_->ClearRoot(root_page_, *geometry);
}

Status TableBtreeWriter::Drop() {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  auto geometry = core_->geometry();
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return core_->DropRoot(root_page_, *geometry);
}

}  // namespace modern_sqlite
