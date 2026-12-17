#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <utility>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "writer_core.hpp"
#include "writer_internal.hpp"

namespace modern_sqlite {
namespace {

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
struct RawTableLeafHdr {
  const std::byte* base = nullptr;
  std::uint64_t hint_key = 0U;
  std::size_t usable_size = 0U;
  std::size_t cell_count = 0U;
  std::size_t content_offset = 0U;
  std::size_t ptr_offset = 0U;
  std::size_t first_freeblock = 0U;
  std::size_t fragments = 0U;
  std::optional<std::size_t> cached_free;
};

[[nodiscard]] inline bool TryReadCachedTableLeafHeader(const PageFrame& frame, PageNumber page,
                                                       const BtreePageGeometry& geom,
                                                       RawTableLeafHdr& out) noexcept {
  const ByteView bytes = frame.bytes();
  if (bytes.size() != geom.page_size().value() || page.value() == 0U || frame.page_number() != page)
      [[unlikely]] {
    return false;
  }
  const std::uint64_t key = BtreePageView::HeaderHintKey(page, geom);
  const PageFrame::HeaderHint& hh = frame.header_hint();
  if (hh.key != key) [[unlikely]] {
    return false;
  }
  const auto ptype = static_cast<BtreePageType>(static_cast<std::uint8_t>(hh.word0 & 0xFFU));
  if (ptype != BtreePageType::LeafTable) [[unlikely]] {
    return false;
  }
  const auto raw_content = static_cast<std::size_t>((hh.word0 >> 48U) & 0xFFFFU);
  out.base = bytes.data();
  out.hint_key = key;
  out.usable_size = geom.usable_size().value();
  out.fragments = static_cast<std::size_t>((hh.word0 >> 8U) & 0xFFU);
  out.first_freeblock = static_cast<std::size_t>((hh.word0 >> 16U) & 0xFFFFU);
  out.cell_count = static_cast<std::size_t>((hh.word0 >> 32U) & 0xFFFFU);
  out.content_offset = raw_content == 0U ? 65536U : raw_content;
  out.ptr_offset = static_cast<std::size_t>((hh.word1 >> 33U) & 0xFFFFU);
  if (((hh.word1 >> 32U) & 1U) == 0U && (hh.word1 & btree_internal::kLeafFreeBytesValidBit) != 0U) {
    out.cached_free = static_cast<std::size_t>(hh.word1 & btree_internal::kLeafFreeBytesMask);
  }
  return true;
}

[[nodiscard]] inline bool TryDecodeRawTableLeafLocal(
    const RawTableLeafHdr& hdr, std::size_t index, ByteView& payload_out, std::int64_t* rowid_out,
    std::size_t* cell_offset_out = nullptr) noexcept {
  const std::size_t usable_size = hdr.usable_size;
  std::uint16_t raw_off = 0U;
  std::memcpy(&raw_off, hdr.base + hdr.ptr_offset + (index * 2U), sizeof(raw_off));
  const std::size_t offset =
      std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
  if (offset < hdr.content_offset || offset > usable_size - 4U) [[unlikely]] {
    return false;
  }
  const std::byte* const ptr = hdr.base + offset;
  const std::size_t avail = usable_size - offset;
  const auto payload_size = std::to_integer<std::uint8_t>(ptr[0]);
  if (payload_size >= 0x80U) [[unlikely]] {
    return false;
  }
  const auto r0 = std::to_integer<std::uint8_t>(ptr[1]);
  std::size_t cursor = 2U;
  std::uint64_t rid = r0;
  if (r0 >= 0x80U) {
    const auto r1 = std::to_integer<std::uint8_t>(ptr[2]);
    rid = (static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) | (r1 & 0x7FU);
    cursor = 3U;
    if (r1 >= 0x80U) {
      const auto r2 = std::to_integer<std::uint8_t>(ptr[3]);
      rid = (rid << 7U) | (r2 & 0x7FU);
      cursor = 4U;
      if (r2 >= 0x80U) {
        if (avail < 5U) [[unlikely]] {
          return false;
        }
        const auto r3 = std::to_integer<std::uint8_t>(ptr[4]);
        if (r3 >= 0x80U) [[unlikely]] {
          return false;
        }
        rid = (rid << 7U) | r3;
        cursor = 5U;
      }
    }
  }
  if (cursor + payload_size > avail) [[unlikely]] {
    return false;
  }
  if (rowid_out != nullptr) {
    *rowid_out = static_cast<std::int64_t>(rid);
  }
  if (cell_offset_out != nullptr) {
    *cell_offset_out = offset;
  }
  payload_out = ByteView{ptr + cursor, payload_size};
  return true;
}
#endif

}  // namespace

namespace btree_internal {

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
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  RawTableLeafHdr raw{};
  if (TryReadCachedTableLeafHeader(frame->get(), page_number, geometry_, raw) &&
      current_index_ < raw.cell_count &&
      TryDecodeRawTableLeafLocal(raw, current_index_, payload_out, rowid_out)) [[likely]] {
    return true;
  }
#endif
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
  const std::size_t next_index = current_index_ + 1U;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  RawTableLeafHdr raw{};
  if (TryReadCachedTableLeafHeader(frame->get(), page_number, geometry_, raw)) [[likely]] {
    if (next_index >= raw.cell_count) {
      return false;
    }
    if (TryDecodeRawTableLeafLocal(raw, next_index, payload_out, &rowid_out)) [[likely]] {
      SetCurrentIndex(next_index);
      frames_[frame_count_ - 1U].child_index = next_index;
      has_next_out = true;
      return true;
    }
  }
#endif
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
  const ByteView page_bytes = frame->get().bytes();
  const std::size_t usable_size = geometry_.usable_size().value();
  ByteView existing_local{};
  std::int64_t rowid = 0;
  std::optional<std::size_t> cached_free;
  std::uint64_t hint_key = 0U;
  std::size_t leaf_cell_count = 0U;
  std::size_t leaf_content_offset = 0U;
  std::size_t leaf_first_fb = 0U;
  std::size_t leaf_fragments = 0U;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  bool decoded_raw = false;
  RawTableLeafHdr raw{};
  if (TryReadCachedTableLeafHeader(frame->get(), leaf_page, geometry_, raw) &&
      current_index_ < raw.cell_count &&
      TryDecodeRawTableLeafLocal(raw, current_index_, existing_local, &rowid)) [[likely]] {
    cached_free = raw.cached_free;
    hint_key = raw.hint_key;
    leaf_cell_count = raw.cell_count;
    leaf_content_offset = raw.content_offset;
    leaf_first_fb = raw.first_freeblock;
    leaf_fragments = raw.fragments;
    decoded_raw = true;
  }
#else
  constexpr bool decoded_raw = false;
#endif
  if (!decoded_raw) {
    std::optional<BtreePageView> view;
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
    if (!view->TryDecodeLeafLocalCell(current_index_, existing_local, &rowid)) {
      return false;
    }
    leaf_cell_count = view->cell_count();
    leaf_content_offset = view->cell_content_offset().value();
    leaf_first_fb = view->first_freeblock();
    leaf_fragments = view->fragmented_free_bytes().value();
  }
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
      const std::size_t recorded_frags = leaf_fragments;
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
                                    leaf_cell_count, leaf_content_offset, leaf_first_fb,
                                    recorded_frags + diff, updated_free);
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
  const ByteView ro = frame->get().bytes();
  const std::size_t hdr = leaf_page == PageNumber{1} ? 100U : 0U;
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t ptr_off = hdr + 8U + (current_index_ * 2U);
  const bool is_root = (frame_count_ == 1U);
  std::optional<std::size_t> cached_free;
  std::uint64_t hint_key = 0U;
  ByteView local_payload{};
  std::size_t cell_offset = 0U;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  bool decoded_raw = false;
  RawTableLeafHdr raw{};
  if (TryReadCachedTableLeafHeader(frame->get(), leaf_page, geometry_, raw)) [[likely]] {
    if (current_index_ >= raw.cell_count) {
      return false;
    }
    if (current_index_ + 1U >= raw.cell_count && !(is_root && raw.cell_count == 1U)) {
      return false;
    }
    if (TryDecodeRawTableLeafLocal(raw, current_index_, local_payload, nullptr, &cell_offset))
        [[likely]] {
      cached_free = raw.cached_free;
      hint_key = raw.hint_key;
      decoded_raw = true;
    }
  }
#else
  constexpr bool decoded_raw = false;
#endif
  if (!decoded_raw) {
    std::optional<BtreePageView> view;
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
    // Only take the fast path when staying on this leaf (or emptying the root); leaf-end
    // transitions fall back cleanly to DeleteCurrentTableAndNext.
    if (current_index_ + 1U >= cell_count && !(is_root && cell_count == 1U)) {
      return false;
    }
    if (!view->TryDecodeLeafLocalCell(current_index_, local_payload)) {
      return false;
    }
    if (ptr_off + 2U > ro.size()) {
      return false;
    }
    cell_offset = LoadBigEndian<std::uint16_t>(ro.subspan(ptr_off, 2U).first<2U>());
  }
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
}  // namespace modern_sqlite
