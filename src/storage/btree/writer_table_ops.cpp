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
                                                            std::int64_t rowid,
                                                            ByteView payload) noexcept {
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
  if (payload.size() >= 0x80U || payload.size() > geom.maximum_table_leaf_local_payload().value()) {
    return false;
  }
  const auto u_rowid = std::bit_cast<std::uint64_t>(rowid);
  if (u_rowid >= 0x200000U) {
    return false;
  }
  const std::size_t rowid_vlen = u_rowid < 0x80U ? 1U : (u_rowid < 0x4000U ? 2U : 3U);
  const std::size_t unpadded = 1U + rowid_vlen + payload.size();
  const std::size_t cell_size = unpadded < 4U ? 4U : unpadded;

  const PageNumber leaf_page = entry.rightmost_leaf;
  const PageFrame* const peek_frame = pager_->TryPeekCachedFrame(leaf_page);
  if (peek_frame == nullptr || !peek_frame->dirty()) {
    return false;
  }
  const ByteView ro = peek_frame->bytes();
  const std::size_t hdr = leaf_page == PageNumber{1} ? 100U : 0U;
  const std::size_t usable_size = geom.usable_size().value();
  if (ro.size() < usable_size || hdr + 8U > usable_size ||
      ro[hdr] != std::byte{static_cast<std::uint8_t>(BtreePageType::LeafTable)}) {
    return false;
  }
  const auto first_freeblock = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 1U, 2U).first<2U>());
  const std::size_t cell_count = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 3U, 2U).first<2U>());
  if (first_freeblock != 0U || cell_count == 0U) {
    return false;
  }
  std::size_t content_offset = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 5U, 2U).first<2U>());
  if (content_offset == 0U && usable_size == 65536U) {
    content_offset = 65536U;
  }
  const std::size_t pointer_end = hdr + 8U + (cell_count * 2U);
  if (content_offset < pointer_end || content_offset > usable_size ||
      cell_size + 2U > content_offset - pointer_end) {
    return false;
  }

  const std::size_t last_off =
      LoadBigEndian<std::uint16_t>(ro.subspan(pointer_end - 2U, 2U).first<2U>());
  if (last_off < content_offset || last_off >= usable_size) {
    return false;
  }
  const std::byte* const lp = ro.data() + last_off;
  const std::size_t lavail = usable_size - last_off;
  if (std::to_integer<std::uint8_t>(lp[0]) >= 0x80U || lavail < 2U) {
    return false;
  }
  const std::byte* const rp = lp + 1U;
  const std::size_t ravail = lavail - 1U;
  std::int64_t last_rowid_val = 0;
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
    return false;
  }
  if (last_rowid_val != entry.rightmost_max_rowid) {
    return false;
  }

  const MutableByteView writable = pager_->TryBorrowUnpinnedWritableBytes(leaf_page);
  if (writable.empty()) {
    return false;
  }
  const std::size_t new_offset = content_offset - cell_size;
  std::byte* const dst = writable.data();
  std::size_t pos = new_offset;
  dst[pos++] = static_cast<std::byte>(payload.size());
  if (u_rowid < 0x80U) {
    dst[pos++] = static_cast<std::byte>(u_rowid);
  } else if (u_rowid < 0x4000U) {
    dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
    dst[pos++] = static_cast<std::byte>(u_rowid & 0x7FU);
  } else {
    dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 14U) & 0x7FU));
    dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
    dst[pos++] = static_cast<std::byte>(u_rowid & 0x7FU);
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

bool BtreeWriterCore::TryFastTableReplaceInPlaceBorrowOnly(PageNumber root_page, std::int64_t rowid,
                                                           ByteView payload,
                                                           TableLeafHint hint) noexcept {
  if (!geometry_.has_value() || database_->HasCursors(root_page) || hint.leaf_page.value() == 0U ||
      hint.leaf_page.value() > pager_->page_count()) {
    return false;
  }
  const BtreePageGeometry geom = *geometry_;
  if (hint.leaf_page == geom.locking_page() ||
      payload.size() > geom.maximum_table_leaf_local_payload().value()) {
    return false;
  }
  std::optional<ReadPagePin> pin = pager_->TryReadCachedPage(hint.leaf_page);
  if (!pin.has_value() || !pin->frame().dirty()) {
    return false;
  }
  const ByteView page_bytes = pin->frame().bytes();
  std::optional<BtreePageView> view;
  if (!TryParseCachedPage(pin->frame(), hint.leaf_page, geom, view) || !view.has_value() ||
      !view->is_table() || !view->is_leaf() || hint.cell_index >= view->cell_count()) {
    return false;
  }
  ByteView existing_local{};
  std::int64_t existing_rowid = 0;
  if (!view->TryDecodeLeafLocalCell(hint.cell_index, existing_local, &existing_rowid) ||
      existing_rowid != rowid || existing_local.size() != payload.size()) {
    return false;
  }
  const auto found_offset = static_cast<std::size_t>(existing_local.data() - page_bytes.data());
  const MutableByteView fast_writable =
      pager_->TryBorrowAlreadyWritableBytes(*pin, /*preserve_header_hint=*/true);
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

bool BtreeWriterCore::TryParseCachedPage(const PageFrame& frame, PageNumber expected_page,
                                         BtreePageGeometry geometry,
                                         std::optional<BtreePageView>& out) noexcept {
  const ByteView bytes = frame.bytes();
  if (bytes.size() == geometry.page_size().value() && expected_page.value() != 0U &&
      frame.page_number() == expected_page) {
    const std::uint64_t key = BtreePageView::HeaderHintKey(expected_page, geometry);
    const PageFrame::HeaderHint& hint = frame.header_hint();
    if (hint.key == key) {
      MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
          instrumentation::BtreeReadWorkMetric::PageHeaderParse);
      out.emplace(
          BtreePageView::FromCachedHeader(bytes, expected_page, geometry, hint.word0, hint.word1));
      return true;
    }
  }
  return false;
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

}  // namespace btree_internal

using btree_internal::ValidateTableWriterHandle;

bool TableBtreeWriter::requires_rollback() const noexcept {
  return core_ != nullptr && core_->requires_rollback();
}

Result<bool> TableBtreeWriter::ContainsRowId(std::int64_t rowid) const {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return core_->ContainsTableRowId(root_page_, rowid);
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
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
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

bool TableBtreeWriter::TryUpdateExistingInPlaceFast(std::int64_t rowid, ByteView payload,
                                                    TableLeafHint leaf_hint) noexcept {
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
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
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
  auto inserted = cursor->InsertTable(rowid, payload, btree_internal::BtreeInsertMode::Replace,
                                      core_->workspace(), nullptr);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return true;
}

Result<bool> TableBtreeWriter::Delete(std::int64_t rowid) {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  core_->InvalidateRightmostHint(root_page_);
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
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
  return impl_->ApplyMutation([this, payload] {
    return impl_->cursor_->ReplaceCurrentTable(payload, impl_->core_->workspace());
  });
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
  return impl_->ApplyMutation(
      [this] { return impl_->cursor_->DeleteCurrentTableAndNext(impl_->core_->workspace()); });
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
