#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "writer_internal_helpers.hpp"

namespace modern_sqlite::btree_internal {
namespace {

struct FastLeafSpanParams {
  ByteView page;
  std::size_t usable_size;
  std::size_t ptr_array_offset;
  std::size_t content_offset;
  std::size_t max_local;
  bool is_table;
};

struct FastLeafCellSpan {
  std::uint32_t offset = 0;
  std::uint16_t size = 0;
};

[[nodiscard]] inline bool TryDecodeFastLeafCellSpan(const FastLeafSpanParams& params,
                                                    std::size_t cell_index,
                                                    FastLeafCellSpan& out) noexcept {
  std::uint16_t raw_off = 0U;
  std::memcpy(&raw_off, params.page.data() + params.ptr_array_offset + (cell_index * 2U),
              sizeof(raw_off));
  const std::size_t offset =
      std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
  if (offset < params.content_offset || offset > params.usable_size - 4U) [[unlikely]] {
    return false;
  }
  const std::byte* const ptr = params.page.data() + offset;
  const std::size_t avail = params.usable_size - offset;
  std::size_t payload_size = 0U;
  std::size_t cur = 0U;
  const auto b0 = std::to_integer<std::uint8_t>(ptr[0]);
  if (b0 < 0x80U) [[likely]] {
    payload_size = b0;
    cur = 1U;
  } else if (avail >= 2U && std::to_integer<std::uint8_t>(ptr[1]) < 0x80U) {
    payload_size = (static_cast<std::size_t>(b0 & 0x7FU) << 7U) |
                   static_cast<std::size_t>(std::to_integer<std::uint8_t>(ptr[1]));
    cur = 2U;
  } else {
    return false;
  }
  if (payload_size > params.max_local) [[unlikely]] {
    return false;
  }
  if (params.is_table) {
    if (cur >= avail) [[unlikely]] {
      return false;
    }
    const auto r0 = std::to_integer<std::uint8_t>(ptr[cur]);
    if (r0 < 0x80U) {
      cur += 1U;
    } else if (cur + 1U < avail && std::to_integer<std::uint8_t>(ptr[cur + 1U]) < 0x80U) {
      cur += 2U;
    } else if (cur + 2U < avail && std::to_integer<std::uint8_t>(ptr[cur + 2U]) < 0x80U) {
      cur += 3U;
    } else {
      return false;
    }
  }
  const std::size_t unpadded = cur + payload_size;
  const std::size_t encoded_size = unpadded < 4U ? 4U : unpadded;
  if (encoded_size > avail) [[unlikely]] {
    return false;
  }
  out.offset = static_cast<std::uint32_t>(offset);
  out.size = static_cast<std::uint16_t>(encoded_size);
  return true;
}

struct FastIndexLeafRange {
  std::size_t from = 0;
  std::size_t count = 0;
  std::uint8_t slot_val = 0;
};

[[nodiscard]] inline bool TryFillFastIndexLeafRange(const FastLeafSpanParams& params,
                                                    FastIndexLeafRange range,
                                                    CellLocator* out_base) noexcept {
  static_assert(sizeof(CellLocator) == 8U && offsetof(CellLocator, offset) == 0U &&
                offsetof(CellLocator, size) == 4U && offsetof(CellLocator, source_slot) == 6U &&
                offsetof(CellLocator, flags) == 7U);
  const std::byte* const base = params.page.data();
  const std::byte* const ptrs = base + params.ptr_array_offset + (range.from * 2U);
  const std::size_t count = range.count;
  const std::size_t content_off = params.content_offset;
  const std::size_t usable_sz = params.usable_size;
  const std::size_t max_off = usable_sz - 4U;
  if (count != 0U && max_off < content_off) [[unlikely]] {
    return false;
  }
  const std::size_t span = max_off - content_off;
  const std::size_t max_loc = params.max_local;
  const std::uint8_t slot_val = range.slot_val;
  const auto flags_borrowed = static_cast<std::uint8_t>(CellLocatorFlags::Borrowed);
  const std::uint64_t hi_bits = (static_cast<std::uint64_t>(slot_val) << 48U) |
                                (static_cast<std::uint64_t>(flags_borrowed) << 56U);
  for (std::size_t i = 0U; i < count; ++i) {
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, ptrs + (i * 2U), sizeof(raw_off));
    const std::size_t offset =
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
    if (offset - content_off <= span) [[likely]] {
      const std::byte* const ptr = base + offset;
      const std::size_t avail = usable_sz - offset;
      const auto b0 = std::to_integer<std::uint8_t>(ptr[0]);
      if (b0 < 0x80U && b0 <= max_loc) [[likely]] {
        const std::size_t unpadded = 1U + b0;
        const std::size_t encoded_size = unpadded < 4U ? 4U : unpadded;
        if (encoded_size <= avail) [[likely]] {
          if constexpr (std::endian::native == std::endian::little) {
            const std::uint64_t packed = static_cast<std::uint64_t>(offset) |
                                         (static_cast<std::uint64_t>(encoded_size) << 32U) |
                                         hi_bits;
            out_base[i] = std::bit_cast<CellLocator>(packed);
          } else {
            out_base[i] = CellLocator{
                .offset = static_cast<std::uint32_t>(offset),
                .size = static_cast<std::uint16_t>(encoded_size),
                .source_slot = slot_val,
                .flags = flags_borrowed,
            };
          }
          continue;
        }
      }
    }
    return false;
  }
  return true;
}

struct LazyPointerRange {
  const std::byte* ptrs = nullptr;
  std::size_t from = 0U;
  std::size_t count = 0U;
  std::size_t content_offset = 0U;
  std::size_t max_offset = 0U;
  std::uint8_t slot_val = 0U;
};

[[nodiscard]] inline bool FillLazyPointerRange(LazyPointerRange params,
                                               CellLocator* out_base) noexcept {
  static_assert(sizeof(CellLocator) == 8U && offsetof(CellLocator, offset) == 0U &&
                offsetof(CellLocator, size) == 4U && offsetof(CellLocator, source_slot) == 6U &&
                offsetof(CellLocator, flags) == 7U);
  const std::size_t count = params.count;
  if (count == 0U) {
    return true;
  }
  const std::size_t content_off = params.content_offset;
  const std::size_t max_off = params.max_offset;
  if (max_off < content_off || max_off > 65536U) [[unlikely]] {
    return false;
  }
  const auto content_off32 = static_cast<std::uint32_t>(content_off);
  const auto max_off32 = static_cast<std::uint32_t>(max_off);
  const std::byte* const ptrs = params.ptrs + (params.from * 2U);
  const std::uint8_t slot_val = params.slot_val;
  const auto flags_borrowed = static_cast<std::uint8_t>(CellLocatorFlags::Borrowed);
  const std::uint64_t hi_bits = (static_cast<std::uint64_t>(slot_val) << 48U) |
                                (static_cast<std::uint64_t>(flags_borrowed) << 56U);
  std::uint32_t bad_mask = 0U;
  std::size_t i = 0U;
  if constexpr (std::endian::native == std::endian::little) {
    for (; i + 4U <= count; i += 4U) {
      std::uint64_t w = 0U;
      std::memcpy(&w, ptrs + (i * 2U), sizeof(w));
      const std::uint64_t sw = std::byteswap(w);
      const auto o0 = static_cast<std::uint32_t>(sw >> 48U);
      const auto o1 = static_cast<std::uint32_t>((sw >> 32U) & 0xFFFFU);
      const auto o2 = static_cast<std::uint32_t>((sw >> 16U) & 0xFFFFU);
      const auto o3 = static_cast<std::uint32_t>(sw & 0xFFFFU);
      bad_mask |= (o0 - content_off32) | (max_off32 - o0) | (o1 - content_off32) |
                  (max_off32 - o1) | (o2 - content_off32) | (max_off32 - o2) |
                  (o3 - content_off32) | (max_off32 - o3);
      out_base[i] = std::bit_cast<CellLocator>(static_cast<std::uint64_t>(o0) | hi_bits);
      out_base[i + 1U] = std::bit_cast<CellLocator>(static_cast<std::uint64_t>(o1) | hi_bits);
      out_base[i + 2U] = std::bit_cast<CellLocator>(static_cast<std::uint64_t>(o2) | hi_bits);
      out_base[i + 3U] = std::bit_cast<CellLocator>(static_cast<std::uint64_t>(o3) | hi_bits);
    }
  }
  for (; i < count; ++i) {
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, ptrs + (i * 2U), sizeof(raw_off));
    const auto offset = static_cast<std::uint32_t>(
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off);
    bad_mask |= (offset - content_off32) | (max_off32 - offset);
    if constexpr (std::endian::native == std::endian::little) {
      out_base[i] = std::bit_cast<CellLocator>(static_cast<std::uint64_t>(offset) | hi_bits);
    } else {
      out_base[i] = CellLocator{
          .offset = offset,
          .size = 0U,
          .source_slot = slot_val,
          .flags = flags_borrowed,
      };
    }
  }
  return (bad_mask & 0x80000000U) == 0U;
}

}  // namespace

Result<CellArray> CellArray::Create(BtreePageGeometry geometry) {
  const std::size_t maximum_page_cells = (geometry.page_size().value() - 8U) / 6U;
  const std::size_t unaligned_maximum = 3U * (maximum_page_cells + kStagedCellSlots);
  const std::size_t maximum_cells = (unaligned_maximum + 3U) & ~std::size_t{3U};
  const std::size_t scratch_bytes =
      maximum_cells * sizeof(CellLocator) + geometry.page_size().value();
  if (scratch_bytes > 7U * geometry.page_size().value()) {
    return std::unexpected(
        Error::Corruption("CellArray exceeds SQLite's seven-page scratch bound"));
  }
  try {
    std::vector<CellLocator> cells(maximum_cells);
    ByteBuffer copied{geometry.page_size()};
    return CellArray{geometry, maximum_cells, std::move(cells), std::move(copied)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<CellArray> CellArray::CreateFromWorkspace(BtreePageGeometry geometry,
                                                 BtreeWriteWorkspace& workspace) {
  const std::size_t maximum_page_cells = (geometry.page_size().value() - 8U) / 6U;
  const std::size_t unaligned_maximum = 3U * (maximum_page_cells + kStagedCellSlots);
  const std::size_t maximum_cells = (unaligned_maximum + 3U) & ~std::size_t{3U};
  const std::size_t scratch_bytes =
      maximum_cells * sizeof(CellLocator) + geometry.page_size().value();
  if (scratch_bytes > 7U * geometry.page_size().value()) {
    return std::unexpected(
        Error::Corruption("CellArray exceeds SQLite's seven-page scratch bound"));
  }
  try {
    std::vector<CellLocator> cells = std::move(workspace.balance_cells_scratch());
    if (cells.size() < maximum_cells) {
      cells.resize(maximum_cells);
    }
    std::optional<ByteBuffer>& copied_slot = workspace.balance_copied_scratch();
    if (copied_slot.has_value() && copied_slot->size() == geometry.page_size()) {
      ByteBuffer copied = std::move(*copied_slot);
      copied_slot.reset();
      return CellArray{geometry, maximum_cells, std::move(cells), std::move(copied)};
    }
    ByteBuffer copied{geometry.page_size()};
    return CellArray{geometry, maximum_cells, std::move(cells), std::move(copied)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

CellArray::CellArray(BtreePageGeometry geometry, std::size_t maximum_cells,
                     std::vector<CellLocator> cells, ByteBuffer copied_cells) noexcept
    : geometry_(geometry),
      maximum_cells_(maximum_cells),
      cells_(std::move(cells)),
      copied_cells_(std::move(copied_cells)) {
  sources_[0] = copied_cells_.view();
  source_count_ = 1U;
}

Status CellArray::AppendPage(const MutableBtreePage& page) {
  if (page.geometry_.page_size() != geometry_.page_size() ||
      page.geometry_.usable_size() != geometry_.usable_size()) {
    return std::unexpected(Error::Misuse("CellArray page uses different page geometry"));
  }
  auto bytes = page.Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  auto view = BtreePageView::Parse(*bytes, page.page_number_, geometry_);
  if (!view.has_value()) {
    return std::unexpected(std::move(view.error()));
  }
  return AppendPage(page, *view);
}

Status CellArray::AppendPage(const MutableBtreePage& page, const BtreePageView& view) {
  if (page.geometry_.page_size() != geometry_.page_size() ||
      page.geometry_.usable_size() != geometry_.usable_size()) {
    return std::unexpected(Error::Misuse("CellArray page uses different page geometry"));
  }
  auto bytes = page.Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  auto source_slot = SourceSlot(*bytes);
  if (!source_slot.has_value()) {
    return std::unexpected(std::move(source_slot.error()));
  }
  std::size_t persisted = 0U;
  std::size_t staged = 0U;
  const std::size_t total = page.cell_count_ + page.staged_count_;
  if (total > maximum_cells_ - cell_count_) {
    return std::unexpected(Error::TooLarge("CellArray exceeded SQLite's bounded cell count"));
  }
  const bool is_leaf = view.is_leaf();
  const bool is_table = view.is_table();
  const FastLeafSpanParams fast_params{
      .page = *bytes,
      .usable_size = geometry_.usable_size().value(),
      .ptr_array_offset = (page.page_number_ == PageNumber{1} ? 100U : 0U) + (is_leaf ? 8U : 12U),
      .content_offset = view.cell_content_offset().value(),
      .max_local = is_table ? geometry_.maximum_table_leaf_local_payload().value()
                            : geometry_.maximum_index_local_payload().value(),
      .is_table = is_table,
  };
  const std::uint8_t slot_val = *source_slot;
  const bool can_fast_push = is_leaf && cells_.size() >= cell_count_ + total;
  if (can_fast_push && !is_table && page.staged_count_ <= 1U) [[likely]] {
    const std::size_t old_size = cell_count_;
    const std::size_t old_copied = copied_size_;
    const std::size_t old_staged_sources = staged_source_count_;
    const auto rollback_fast_push = [&]() {
      cell_count_ = old_size;
      copied_size_ = old_copied;
      for (std::size_t s = old_staged_sources; s < staged_source_count_; ++s) {
        staged_sources_[s] = {};
      }
      staged_source_count_ = old_staged_sources;
    };
    const std::optional<StagedCell>& first_staged = page.staged_cells_[0];
    const StagedCell* const staged0 =
        (page.staged_count_ == 1U && first_staged.has_value()) ? &*first_staged : nullptr;
    if (page.staged_count_ == 0U || (staged0 != nullptr && staged0->index <= page.cell_count_)) {
      const std::size_t staged_idx = staged0 != nullptr ? staged0->index : total;
      const std::size_t prefix = std::min(staged_idx, page.cell_count_);
      bool all_fast = TryFillFastIndexLeafRange(
          fast_params, FastIndexLeafRange{.from = 0U, .count = prefix, .slot_val = slot_val},
          cells_.data() + old_size);
      if (all_fast) {
        cell_count_ = old_size + prefix;
      }
      if (all_fast && staged0 != nullptr) {
        auto appended = AppendStaged(staged0->bytes);
        if (!appended.has_value()) {
          rollback_fast_push();
          return appended;
        }
        const std::size_t suffix = page.cell_count_ - staged_idx;
        const std::size_t suffix_start = cell_count_;
        all_fast = TryFillFastIndexLeafRange(
            fast_params,
            FastIndexLeafRange{.from = staged_idx, .count = suffix, .slot_val = slot_val},
            cells_.data() + suffix_start);
        if (all_fast) {
          cell_count_ = suffix_start + suffix;
        }
      }
      if (all_fast) [[likely]] {
        return {};
      }
      rollback_fast_push();
    }
  }
  for (std::size_t logical = 0U; logical < total; ++logical) {
    if (staged < page.staged_count_) {
      const std::optional<StagedCell>& candidate = page.staged_cells_[staged];
      if (!candidate.has_value()) {
        return std::unexpected(Error::Corruption("staged B-tree cell state is inconsistent"));
      }
      if (candidate->index == logical) {
        auto appended = AppendStaged(candidate->bytes);
        if (!appended.has_value()) {
          return appended;
        }
        ++staged;
        continue;
      }
      if (candidate->index < logical) {
        return std::unexpected(Error::Corruption("staged B-tree cells are unordered"));
      }
    }
    if (persisted >= page.cell_count_) {
      return std::unexpected(Error::Corruption("staged B-tree cell indexes exceed page contents"));
    }
    FastLeafCellSpan fast_span{};
    if (can_fast_push && TryDecodeFastLeafCellSpan(fast_params, persisted, fast_span)) [[likely]] {
      cells_[cell_count_++] = CellLocator{
          .offset = fast_span.offset,
          .size = fast_span.size,
          .source_slot = slot_val,
          .flags = static_cast<std::uint8_t>(CellLocatorFlags::Borrowed),
      };
    } else {
      auto span = view.cell_span(persisted);
      if (!span.has_value()) {
        return std::unexpected(std::move(span.error()));
      }
      auto appended = AppendLocator(slot_val, span->offset.value(), span->encoded_size.value(),
                                    CellLocatorFlags::Borrowed);
      if (!appended.has_value()) {
        return appended;
      }
    }
    ++persisted;
  }
  if (persisted != page.cell_count_ || staged != page.staged_count_) {
    return std::unexpected(Error::Corruption("B-tree page cells were not assembled completely"));
  }
  return {};
}

Status CellArray::AppendPage(ByteView page, PageNumber page_number) {
  if (page.size() != geometry_.page_size().value()) {
    return std::unexpected(Error::Misuse("CellArray page image uses different page geometry"));
  }
  auto view = BtreePageView::Parse(page, page_number, geometry_);
  if (!view.has_value()) {
    return std::unexpected(std::move(view.error()));
  }
  return AppendPage(page, page_number, *view);
}

Status CellArray::AppendPage(ByteView page, PageNumber page_number, const BtreePageView& view) {
  if (page.size() != geometry_.page_size().value()) {
    return std::unexpected(Error::Misuse("CellArray page image uses different page geometry"));
  }
  auto source_slot = SourceSlot(page);
  if (!source_slot.has_value()) {
    return std::unexpected(std::move(source_slot.error()));
  }
  const std::size_t count = view.cell_count();
  if (count > maximum_cells_ - cell_count_) {
    return std::unexpected(Error::TooLarge("CellArray exceeded SQLite's bounded cell count"));
  }
  const std::uint8_t slot_val = *source_slot;
  if (view.is_leaf() && cells_.size() >= cell_count_ + count) {
    const bool is_table = view.is_table();
    const FastLeafSpanParams fast_params{
        .page = page,
        .usable_size = geometry_.usable_size().value(),
        .ptr_array_offset = (page_number == PageNumber{1} ? 100U : 0U) + 8U,
        .content_offset = view.cell_content_offset().value(),
        .max_local = is_table ? geometry_.maximum_table_leaf_local_payload().value()
                              : geometry_.maximum_index_local_payload().value(),
        .is_table = is_table,
    };
    const std::size_t old_size = cell_count_;
    CellLocator* const out_base = cells_.data() + old_size;
    const auto flags_borrowed = static_cast<std::uint8_t>(CellLocatorFlags::Borrowed);
    if (!is_table) {
      if (TryFillFastIndexLeafRange(
              fast_params, FastIndexLeafRange{.from = 0U, .count = count, .slot_val = slot_val},
              out_base)) [[likely]] {
        cell_count_ = old_size + count;
        return {};
      }
      for (std::size_t rem = 0U; rem < count; ++rem) {
        auto span = view.cell_span(rem);
        if (!span.has_value()) {
          cell_count_ = old_size;
          return std::unexpected(std::move(span.error()));
        }
        auto appended = AppendLocator(slot_val, span->offset.value(), span->encoded_size.value(),
                                      CellLocatorFlags::Borrowed);
        if (!appended.has_value()) {
          cell_count_ = old_size;
          return appended;
        }
      }
      return {};
    }
    for (std::size_t index = 0U; index < count; ++index) {
      FastLeafCellSpan fast_span{};
      if (TryDecodeFastLeafCellSpan(fast_params, index, fast_span)) [[likely]] {
        out_base[index] = CellLocator{
            .offset = fast_span.offset,
            .size = fast_span.size,
            .source_slot = slot_val,
            .flags = flags_borrowed,
        };
      } else {
        cell_count_ = old_size + index;
        for (std::size_t rem = index; rem < count; ++rem) {
          auto span = view.cell_span(rem);
          if (!span.has_value()) {
            cell_count_ = old_size;
            return std::unexpected(std::move(span.error()));
          }
          auto appended = AppendLocator(slot_val, span->offset.value(), span->encoded_size.value(),
                                        CellLocatorFlags::Borrowed);
          if (!appended.has_value()) {
            cell_count_ = old_size;
            return appended;
          }
        }
        return {};
      }
    }
    cell_count_ = old_size + count;
    return {};
  }
  for (std::size_t index = 0U; index < count; ++index) {
    auto span = view.cell_span(index);
    if (!span.has_value()) {
      return std::unexpected(std::move(span.error()));
    }
    auto appended = AppendLocator(slot_val, span->offset.value(), span->encoded_size.value(),
                                  CellLocatorFlags::Borrowed);
    if (!appended.has_value()) {
      return appended;
    }
  }
  return {};
}

Status CellArray::AppendPageLazy(const MutableBtreePage& page, const BtreePageView& view) {
  if (page.geometry_.page_size() != geometry_.page_size() ||
      page.geometry_.usable_size() != geometry_.usable_size()) {
    return std::unexpected(Error::Misuse("CellArray page uses different page geometry"));
  }
  auto bytes = page.Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  auto source_slot = SourceSlot(*bytes);
  if (!source_slot.has_value()) {
    return std::unexpected(std::move(source_slot.error()));
  }
  const std::size_t total = page.cell_count_ + page.staged_count_;
  if (total > maximum_cells_ - cell_count_) {
    return std::unexpected(Error::TooLarge("CellArray exceeded SQLite's bounded cell count"));
  }
  if (cells_.size() < cell_count_ + total) {
    return AppendPage(page, view);
  }
  lazy_page_type_ = view.type();
  const bool is_leaf = view.is_leaf();
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t ptr_array_offset =
      (page.page_number_ == PageNumber{1} ? 100U : 0U) + (is_leaf ? 8U : 12U);
  const std::byte* const ptrs = bytes->data() + ptr_array_offset;
  const std::size_t content_offset = view.cell_content_offset().value();
  const std::size_t max_offset = usable_size - (is_leaf ? 4U : 5U);
  const std::uint8_t slot_val = *source_slot;

  if (page.staged_count_ == 0U) [[likely]] {
    if (!FillLazyPointerRange(LazyPointerRange{.ptrs = ptrs,
                                               .from = 0U,
                                               .count = page.cell_count_,
                                               .content_offset = content_offset,
                                               .max_offset = max_offset,
                                               .slot_val = slot_val},
                              cells_.data() + cell_count_)) [[unlikely]] {
      return std::unexpected(Error::Corruption("B-tree cell offset is outside the content area"));
    }
    cell_count_ += page.cell_count_;
    return {};
  }
  const std::optional<StagedCell>& first_staged = page.staged_cells_[0];
  if (page.staged_count_ == 1U && first_staged.has_value() &&
      first_staged->index <= page.cell_count_) [[likely]] {
    const std::size_t staged_idx = first_staged->index;
    const std::size_t old_size = cell_count_;
    const std::size_t old_staged_sources = staged_source_count_;
    const auto rollback = [&]() {
      cell_count_ = old_size;
      for (std::size_t s = old_staged_sources; s < staged_source_count_; ++s) {
        staged_sources_[s] = {};
      }
      staged_source_count_ = old_staged_sources;
    };
    if (!FillLazyPointerRange(LazyPointerRange{.ptrs = ptrs,
                                               .from = 0U,
                                               .count = staged_idx,
                                               .content_offset = content_offset,
                                               .max_offset = max_offset,
                                               .slot_val = slot_val},
                              cells_.data() + old_size)) [[unlikely]] {
      rollback();
      return std::unexpected(Error::Corruption("B-tree cell offset is outside the content area"));
    }
    cell_count_ = old_size + staged_idx;
    if (auto appended = AppendStaged(first_staged->bytes); !appended.has_value()) {
      rollback();
      return appended;
    }
    const std::size_t suffix = page.cell_count_ - staged_idx;
    const std::size_t suffix_start = cell_count_;
    if (!FillLazyPointerRange(LazyPointerRange{.ptrs = ptrs,
                                               .from = staged_idx,
                                               .count = suffix,
                                               .content_offset = content_offset,
                                               .max_offset = max_offset,
                                               .slot_val = slot_val},
                              cells_.data() + suffix_start)) [[unlikely]] {
      rollback();
      return std::unexpected(Error::Corruption("B-tree cell offset is outside the content area"));
    }
    cell_count_ = suffix_start + suffix;
    return {};
  }
  return AppendPage(page, view);
}

Status CellArray::AppendPageLazy(ByteView page, PageNumber page_number, const BtreePageView& view) {
  if (page.size() != geometry_.page_size().value()) {
    return std::unexpected(Error::Misuse("CellArray page image uses different page geometry"));
  }
  auto source_slot = SourceSlot(page);
  if (!source_slot.has_value()) {
    return std::unexpected(std::move(source_slot.error()));
  }
  const std::size_t count = view.cell_count();
  if (count > maximum_cells_ - cell_count_) {
    return std::unexpected(Error::TooLarge("CellArray exceeded SQLite's bounded cell count"));
  }
  if (cells_.size() < cell_count_ + count) {
    return AppendPage(page, page_number, view);
  }
  lazy_page_type_ = view.type();
  const bool is_leaf = view.is_leaf();
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t ptr_array_offset =
      (page_number == PageNumber{1} ? 100U : 0U) + (is_leaf ? 8U : 12U);
  const std::byte* const ptrs = page.data() + ptr_array_offset;
  const std::size_t content_offset = view.cell_content_offset().value();
  const std::size_t max_offset = usable_size - (is_leaf ? 4U : 5U);
  if (!FillLazyPointerRange(LazyPointerRange{.ptrs = ptrs,
                                             .from = 0U,
                                             .count = count,
                                             .content_offset = content_offset,
                                             .max_offset = max_offset,
                                             .slot_val = *source_slot},
                            cells_.data() + cell_count_)) [[unlikely]] {
    return std::unexpected(Error::Corruption("B-tree cell offset is outside the content area"));
  }
  cell_count_ += count;
  return {};
}

Status CellArray::AppendBorrowed(ByteView source, std::size_t offset, std::size_t size) {
  auto slot = SourceSlot(source);
  if (!slot.has_value()) {
    return std::unexpected(std::move(slot.error()));
  }
  return AppendLocator(*slot, offset, size, CellLocatorFlags::Borrowed);
}

Status CellArray::AppendCopied(ByteView cell) {
  if (cell.empty() || cell.size() > copied_cells_.size().value() - copied_size_) {
    return std::unexpected(Error::TooLarge("copied B-tree cells exceed divider scratch"));
  }
  std::memmove(copied_cells_.mutable_view().data() + static_cast<std::ptrdiff_t>(copied_size_),
               cell.data(), cell.size());
  auto appended = AppendLocator(0U, copied_size_, cell.size(), CellLocatorFlags::Copied);
  if (!appended.has_value()) {
    return appended;
  }
  copied_size_ += cell.size();
  return {};
}

Result<ByteView> CellArray::Cell(std::size_t index) const {
  if (index >= cell_count_) {
    return std::unexpected(Error::Misuse("CellArray index is out of range"));
  }
  const CellLocator& cell = cells_[index];
  ByteView source;
  if (cell.flags == static_cast<std::uint8_t>(CellLocatorFlags::Staged)) {
    if (cell.source_slot >= staged_source_count_) {
      return std::unexpected(Error::Corruption("CellArray staged source slot is invalid"));
    }
    source = staged_sources_[cell.source_slot];
  } else {
    if (cell.source_slot >= source_count_) {
      return std::unexpected(Error::Corruption("CellArray source slot is invalid"));
    }
    source = sources_[cell.source_slot];
  }
  if (cell.offset > source.size() || cell.size > source.size() - cell.offset) {
    return std::unexpected(Error::Corruption("CellArray cell exceeds its source"));
  }
  return source.subspan(cell.offset, cell.size);
}

Result<std::size_t> CellArray::ComputeAndCacheCellSize(std::size_t index) {
  const CellLocator& loc = cells_[index];
  if (loc.flags != static_cast<std::uint8_t>(CellLocatorFlags::Borrowed) ||
      loc.source_slot >= source_count_) {
    return std::unexpected(Error::Corruption("CellArray lazy locator is invalid"));
  }
  return ComputeAndCacheCellSizeFromBase(index, sources_[loc.source_slot]);
}

Result<std::size_t> CellArray::ComputeAndCacheCellSizeFromBase(std::size_t index, ByteView source) {
  CellLocator& loc = cells_[index];
  if (loc.flags != static_cast<std::uint8_t>(CellLocatorFlags::Borrowed) ||
      loc.source_slot >= source_count_) {
    return std::unexpected(Error::Corruption("CellArray lazy locator is invalid"));
  }
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t offset = loc.offset;
  if (offset >= usable_size || source.size() < usable_size) {
    return std::unexpected(Error::Corruption("B-tree cell offset is outside the content area"));
  }
  const std::byte* const ptr = source.data() + offset;
  const std::size_t avail = usable_size - offset;

  if (lazy_page_type_ == BtreePageType::LeafIndex) [[likely]] {
    const auto b0 = std::to_integer<std::uint8_t>(ptr[0]);
    const std::size_t max_local = geometry_.maximum_index_local_payload().value();
    if (b0 < 0x80U && b0 <= max_local) [[likely]] {
      const std::size_t sz = b0 < 3U ? 4U : (1U + static_cast<std::size_t>(b0));
      if (sz <= avail) [[likely]] {
        loc.size = static_cast<std::uint16_t>(sz);
        return sz;
      }
      return std::unexpected(Error::Corruption("B-tree cell body exceeds the usable page region"));
    }
  } else if (lazy_page_type_ == BtreePageType::LeafTable) {
    const std::size_t max_local = geometry_.maximum_table_leaf_local_payload().value();
    const auto b0 = std::to_integer<std::uint8_t>(ptr[0]);
    std::size_t payload_size = 0U;
    std::size_t cur = 0U;
    bool fast_ok = false;
    if (b0 < 0x80U) [[likely]] {
      payload_size = b0;
      cur = 1U;
      fast_ok = true;
    } else if (avail >= 2U && std::to_integer<std::uint8_t>(ptr[1]) < 0x80U) {
      payload_size = (static_cast<std::size_t>(b0 & 0x7FU) << 7U) |
                     static_cast<std::size_t>(std::to_integer<std::uint8_t>(ptr[1]));
      cur = 2U;
      fast_ok = true;
    }
    if (fast_ok && payload_size <= max_local && cur < avail) [[likely]] {
      const auto r0 = std::to_integer<std::uint8_t>(ptr[cur]);
      std::size_t rlen = 0U;
      if (r0 < 0x80U) {
        rlen = 1U;
      } else if (cur + 1U < avail && std::to_integer<std::uint8_t>(ptr[cur + 1U]) < 0x80U) {
        rlen = 2U;
      } else if (cur + 2U < avail && std::to_integer<std::uint8_t>(ptr[cur + 2U]) < 0x80U) {
        rlen = 3U;
      }
      if (rlen != 0U) {
        const std::size_t unpadded = cur + rlen + payload_size;
        const std::size_t sz = unpadded < 4U ? 4U : unpadded;
        if (sz <= avail) [[likely]] {
          loc.size = static_cast<std::uint16_t>(sz);
          return sz;
        }
        return std::unexpected(
            Error::Corruption("B-tree cell body exceeds the usable page region"));
      }
    }
  }

  const ByteView cell_bytes = source.subspan(offset, avail);
  const bool leaf =
      lazy_page_type_ == BtreePageType::LeafIndex || lazy_page_type_ == BtreePageType::LeafTable;
  std::size_t cursor = 0U;
  if (!leaf) {
    if (cell_bytes.size() < 4U) {
      return std::unexpected(Error::Corruption("B-tree interior cell is truncated"));
    }
    const PageNumber child{Load32(cell_bytes, 0U)};
    if (!IsValidPageReference(child, geometry_)) {
      return std::unexpected(Error::Corruption("B-tree interior cell has an invalid left child"));
    }
    cursor = 4U;
  }
  if (lazy_page_type_ == BtreePageType::InteriorTable) {
    const auto decoded_rowid = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
    if (!decoded_rowid.has_value()) {
      return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
    }
    cursor += decoded_rowid->bytes_consumed.value();
    loc.size = static_cast<std::uint16_t>(cursor);
    return cursor;
  }
  const auto decoded_payload = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
  if (!decoded_payload.has_value()) {
    return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
  }
  if (decoded_payload->value > kMaximumPayloadSize) {
    return std::unexpected(Error::Corruption("B-tree cell payload size exceeds SQLite's limit"));
  }
  cursor += decoded_payload->bytes_consumed.value();
  const auto payload_size = static_cast<std::size_t>(decoded_payload->value);
  if (lazy_page_type_ == BtreePageType::LeafTable) {
    if (cursor >= cell_bytes.size()) {
      return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
    }
    const auto decoded_rowid = DecodeSqliteVarintFast(cell_bytes.subspan(cursor));
    if (!decoded_rowid.has_value()) {
      return std::unexpected(Error::Corruption("B-tree cell varint is truncated"));
    }
    cursor += decoded_rowid->bytes_consumed.value();
  }
  const std::size_t max_local = lazy_page_type_ == BtreePageType::LeafTable
                                    ? geometry_.maximum_table_leaf_local_payload().value()
                                    : geometry_.maximum_index_local_payload().value();
  if (payload_size <= max_local) {
    if (cursor > cell_bytes.size() || payload_size > cell_bytes.size() - cursor) {
      return std::unexpected(Error::Corruption("B-tree cell body exceeds the usable page region"));
    }
    cursor += payload_size;
  } else {
    const std::size_t local_payload_size =
        LocalPayloadSize(geometry_, lazy_page_type_, payload_size);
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
    cursor = std::max(cursor, std::size_t{4U});
    if (cursor > cell_bytes.size()) {
      return std::unexpected(
          Error::Corruption("B-tree leaf cell does not contain its four-byte minimum"));
    }
  }
  loc.size = static_cast<std::uint16_t>(cursor);
  return cursor;
}

Result<ByteView> CellArray::CellEnsure(std::size_t index) {
  auto sz = EnsureCellSize(index);
  if (!sz.has_value()) {
    return std::unexpected(std::move(sz.error()));
  }
  return Cell(index);
}

Result<std::size_t> CellArray::PopulateCellSizes(std::size_t first, std::size_t count) {
  const std::size_t usable_size = geometry_.usable_size().value();
  std::size_t total_size = 0U;
  for (std::size_t index = 0U; index < count; ++index) {
    std::size_t sz_val = TryEnsureCellSizeFast(first + index);
    if (sz_val == 0U) [[unlikely]] {
      auto sz = EnsureCellSize(first + index);
      if (!sz.has_value()) {
        return std::unexpected(std::move(sz.error()));
      }
      sz_val = *sz;
    }
    if (sz_val > usable_size - total_size) {
      return std::unexpected(Error::Corruption("edited B-tree cells exceed the usable page"));
    }
    total_size += sz_val;
  }
  return total_size;
}

Result<std::optional<std::size_t>> CellArray::OffsetWithinTarget(std::size_t index,
                                                                 ByteView target) const {
  auto cell = Cell(index);
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  const CellLocator& locator = cells_[index];
  const ByteView source = locator.flags == static_cast<std::uint8_t>(CellLocatorFlags::Staged)
                              ? staged_sources_[locator.source_slot]
                              : sources_[locator.source_slot];
  if (source.data() == target.data() && source.size() == target.size()) {
    return std::optional<std::size_t>{locator.offset};
  }
  if (!cell->empty()) {
    const std::less<> before;
    const bool overlaps_target = before(cell->data(), target.data() + target.size()) &&
                                 before(target.data(), cell->data() + cell->size());
    if (overlaps_target) {
      return std::unexpected(
          Error::Corruption("CellArray source partially overlaps the edited page"));
    }
  }
  return std::optional<std::size_t>{};
}

Result<std::uint8_t> CellArray::SourceSlot(ByteView source) {
  for (std::size_t index = 0U; index < source_count_; ++index) {
    if (sources_[index].data() == source.data() && sources_[index].size() == source.size()) {
      return static_cast<std::uint8_t>(index);
    }
  }
  if (source_count_ >= sources_.size()) {
    return std::unexpected(Error::TooLarge("CellArray exceeded its bounded source count"));
  }
  sources_[source_count_] = source;
  return static_cast<std::uint8_t>(source_count_++);
}

Status CellArray::AppendStaged(ByteView cell) {
  if (cell.empty() || cell.size() > (std::numeric_limits<std::uint16_t>::max)()) {
    return std::unexpected(Error::Misuse("CellArray staged cell is not representable"));
  }
  if (staged_source_count_ >= staged_sources_.size()) {
    return std::unexpected(Error::TooLarge("CellArray exceeded SQLite's staged-cell bound"));
  }
  if (cell_count_ >= maximum_cells_ || cell_count_ >= cells_.size()) {
    return std::unexpected(Error::TooLarge("CellArray exceeded SQLite's bounded cell count"));
  }
  const auto source_slot = static_cast<std::uint8_t>(staged_source_count_);
  staged_sources_[staged_source_count_++] = cell;
  cells_[cell_count_++] = CellLocator{
      .offset = 0U,
      .size = static_cast<std::uint16_t>(cell.size()),
      .source_slot = source_slot,
      .flags = static_cast<std::uint8_t>(CellLocatorFlags::Staged),
  };
  return {};
}

Status CellArray::AppendLocator(std::uint8_t source_slot, std::size_t offset, std::size_t size,
                                CellLocatorFlags flags) {
  if (flags == CellLocatorFlags::Staged) {
    return std::unexpected(
        Error::Misuse("staged CellArray locators use dedicated bounded sources"));
  }
  if (source_slot >= source_count_ || size == 0U ||
      size > (std::numeric_limits<std::uint16_t>::max)() ||
      offset > (std::numeric_limits<std::uint32_t>::max)()) {
    return std::unexpected(Error::Misuse("CellArray locator is not representable"));
  }
  if (cell_count_ >= maximum_cells_ || cell_count_ >= cells_.size()) {
    return std::unexpected(Error::TooLarge("CellArray exceeded SQLite's bounded cell count"));
  }
  const ByteView source = sources_[source_slot];
  if (offset > source.size() || size > source.size() - offset) {
    return std::unexpected(Error::Corruption("CellArray locator exceeds its source"));
  }
  cells_[cell_count_++] = CellLocator{
      .offset = static_cast<std::uint32_t>(offset),
      .size = static_cast<std::uint16_t>(size),
      .source_slot = source_slot,
      .flags = static_cast<std::uint8_t>(flags),
  };
  return {};
}

Result<ByteView> CellArray::ResolveForTarget(std::size_t index, ByteView target,
                                             ByteView target_copy) const {
  if (target.size() != target_copy.size()) {
    return std::unexpected(Error::Misuse("CellArray target copy has the wrong size"));
  }
  auto offset = OffsetWithinTarget(index, target);
  if (!offset.has_value()) {
    return std::unexpected(std::move(offset.error()));
  }
  if (offset->has_value()) {
    return target_copy.subspan(**offset, cells_[index].size);
  }
  return Cell(index);
}

Status CellArray::PackBalanceRanges(BalancePackRequest req, std::span<std::size_t> new_cell_ends,
                                    std::span<std::int64_t> new_sizes,
                                    std::size_t& new_page_count_out) {
  if (new_cell_ends.size() < req.maximum_new_pages || new_sizes.size() < req.maximum_new_pages)
      [[unlikely]] {
    return std::unexpected(Error::Misuse("non-root balance pack buffers are too small"));
  }
  std::size_t* const ends = new_cell_ends.data();
  std::int64_t* const sizes = new_sizes.data();
  CellLocator* const locs = cells_.data();
  std::array<const std::byte*, kMaximumCellSources> src_ptr_buf{};
  for (std::size_t s = 0U; s < kMaximumCellSources; ++s) {
    src_ptr_buf[s] = sources_[s].data();
  }
  const std::byte* const* const src_ptrs = src_ptr_buf.data();
  const std::size_t total_cells = cell_count_;
  const std::size_t usable_sz = geometry_.usable_size().value();
  const std::size_t fast_max_b0 =
      std::min<std::size_t>(0x7FU, geometry_.maximum_index_local_payload().value());
  const bool is_leaf_idx = lazy_page_type_ == BtreePageType::LeafIndex;
  constexpr auto kFlagsBorrowed = static_cast<std::uint8_t>(CellLocatorFlags::Borrowed);

  const auto fast_size = [locs, src_ptrs, usable_sz, fast_max_b0,
                          is_leaf_idx](std::size_t idx) noexcept -> std::uint16_t {
    CellLocator& loc = locs[idx];
    if (loc.size != 0U) [[likely]] {
      return loc.size;
    }
    if (is_leaf_idx && loc.flags == kFlagsBorrowed && loc.offset < usable_sz) [[likely]] {
      const auto b0 = std::to_integer<std::uint8_t>(src_ptrs[loc.source_slot][loc.offset]);
      if (b0 <= fast_max_b0) [[likely]] {
        const std::size_t sz = b0 < 3U ? 4U : (1U + static_cast<std::size_t>(b0));
        if (loc.offset + sz <= usable_sz) [[likely]] {
          loc.size = static_cast<std::uint16_t>(sz);
          return loc.size;
        }
      }
    }
    return 0U;
  };

  std::size_t new_page_count = req.old_page_count;
  for (std::size_t index = 0U; index < new_page_count; ++index) {
    while (sizes[index] > req.signed_usable_space) {
      if (ends[index] == 0U) {
        return std::unexpected(
            Error::Corruption("non-root balance cannot move a cell from an empty page"));
      }
      if (index + 1U >= new_page_count) {
        if (new_page_count >= req.maximum_new_pages) {
          return std::unexpected(
              Error::Corruption("non-root balance requires too many output pages"));
        }
        sizes[new_page_count] = 0;
        ends[new_page_count] = total_cells;
        ++new_page_count;
      }
      const std::size_t rem_idx = ends[index] - 1U;
      std::size_t removed_val = fast_size(rem_idx);
      if (removed_val != 0U) [[likely]] {
        removed_val += 2U;
      } else {
        auto sz = EnsureCellSize(rem_idx);
        if (!sz.has_value()) {
          return std::unexpected(std::move(sz.error()));
        }
        removed_val = *sz + 2U;
      }
      const auto removed_size = static_cast<std::int64_t>(removed_val);
      if (removed_size > sizes[index]) {
        return std::unexpected(
            Error::Corruption("non-root balance page size accounting underflows"));
      }
      sizes[index] -= removed_size;
      std::size_t transferred = removed_val;
      if (!req.leaf_data) {
        if (ends[index] < total_cells) {
          const std::size_t div_idx = ends[index];
          std::size_t div_val = fast_size(div_idx);
          if (div_val != 0U) [[likely]] {
            div_val += 2U;
          } else {
            auto sz = EnsureCellSize(div_idx);
            if (!sz.has_value()) {
              return std::unexpected(std::move(sz.error()));
            }
            div_val = *sz + 2U;
          }
          transferred = div_val;
        } else {
          transferred = 0U;
        }
      }
      sizes[index + 1U] += static_cast<std::int64_t>(transferred);
      --ends[index];
    }

    while (ends[index] < total_cells) {
      const std::size_t add_idx = ends[index];
      std::size_t added_val = fast_size(add_idx);
      if (added_val != 0U) [[likely]] {
        added_val += 2U;
      } else {
        auto sz = EnsureCellSize(add_idx);
        if (!sz.has_value()) {
          return std::unexpected(std::move(sz.error()));
        }
        added_val = *sz + 2U;
      }
      const auto added_size = static_cast<std::int64_t>(added_val);
      if (sizes[index] + added_size > req.signed_usable_space) {
        break;
      }
      sizes[index] += added_size;
      ++ends[index];
      std::size_t transferred = added_val;
      if (!req.leaf_data) {
        if (ends[index] < total_cells) {
          const std::size_t div_idx = ends[index];
          std::size_t div_val = fast_size(div_idx);
          if (div_val != 0U) [[likely]] {
            div_val += 2U;
          } else {
            auto sz = EnsureCellSize(div_idx);
            if (!sz.has_value()) {
              return std::unexpected(std::move(sz.error()));
            }
            div_val = *sz + 2U;
          }
          transferred = div_val;
        } else {
          transferred = 0U;
        }
      }
      sizes[index + 1U] -= static_cast<std::int64_t>(transferred);
    }
    if (ends[index] >= total_cells) {
      new_page_count = index + 1U;
    } else if (ends[index] <= (index == 0U ? 0U : ends[index - 1U])) {
      return std::unexpected(
          Error::Corruption("non-root balance produced an empty interior sibling"));
    }
  }

  // The right-to-left adjustment is mandatory; without it the final sibling
  // may be empty even though the initial packing fits.
  for (std::size_t index = new_page_count; index > 1U; --index) {
    const std::size_t right_index = index - 1U;
    std::int64_t right_size = sizes[right_index];
    std::int64_t left_size = sizes[right_index - 1U];
    if (ends[right_index - 1U] == 0U) {
      return std::unexpected(
          Error::Corruption("non-root balance left sibling has no boundary cell"));
    }
    std::ptrdiff_t rightmost_left = static_cast<std::ptrdiff_t>(ends[right_index - 1U]) - 1;
    std::ptrdiff_t first_right =
        rightmost_left + 1 - static_cast<std::ptrdiff_t>(req.leaf_data ? 1U : 0U);
    const std::int64_t right_end_reserve = (right_index + 1U == new_page_count) ? 0 : 2;
    std::size_t cached_d_sz = 0U;
    if (!req.leaf_data && rightmost_left >= 0 && first_right >= 0 &&
        std::cmp_less(first_right, total_cells)) {
      const auto d_idx = static_cast<std::size_t>(first_right);
      cached_d_sz = fast_size(d_idx);
      if (cached_d_sz == 0U) [[unlikely]] {
        auto sz = EnsureCellSize(d_idx);
        if (!sz.has_value()) {
          return std::unexpected(std::move(sz.error()));
        }
        cached_d_sz = *sz;
      }
    }
    while (rightmost_left >= 0 && first_right >= 0 && std::cmp_less(first_right, total_cells)) {
      const auto r_idx = static_cast<std::size_t>(rightmost_left);
      std::size_t r_sz = fast_size(r_idx);
      if (r_sz == 0U) [[unlikely]] {
        auto sz = EnsureCellSize(r_idx);
        if (!sz.has_value()) {
          return std::unexpected(std::move(sz.error()));
        }
        r_sz = *sz;
      }
      const std::size_t d_sz = req.leaf_data ? r_sz : cached_d_sz;
      const auto rightmost_size = static_cast<std::int64_t>(r_sz);
      const auto divider_size = static_cast<std::int64_t>(d_sz);
      if (right_size != 0 &&
          (req.bulk_load ||
           right_size + divider_size + 2 > left_size - (rightmost_size + right_end_reserve))) {
        break;
      }
      right_size += divider_size + 2;
      left_size -= rightmost_size + 2;
      ends[right_index - 1U] = r_idx;
      cached_d_sz = r_sz;
      --rightmost_left;
      --first_right;
    }
    sizes[right_index] = right_size;
    sizes[right_index - 1U] = left_size;
    if (right_size < 0 || left_size < 0) {
      return std::unexpected(Error::Corruption("non-root balance produced a negative page size"));
    }
    if (ends[right_index - 1U] <= (right_index > 1U ? ends[right_index - 2U] : 0U)) {
      return std::unexpected(
          Error::Corruption("non-root balance right adjustment emptied a sibling"));
    }
  }

  new_page_count_out = new_page_count;
  return {};
}

}  // namespace modern_sqlite::btree_internal
