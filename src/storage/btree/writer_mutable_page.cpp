#include "writer_internal_helpers.hpp"
#include "writer_ptrmap.hpp"

namespace modern_sqlite::btree_internal {

Result<MutableBtreePage> MutableBtreePage::Open(MutationPageOwner& owner, std::size_t owner_slot,
                                                BtreePageGeometry geometry) {
  auto active = owner.CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (!owner.IsWritable(owner_slot)) {
    return std::unexpected(Error::Misuse("mutable B-tree page requires a writable owned page"));
  }
  auto frame = owner.Frame(owner_slot);
  if (!frame.has_value()) {
    return std::unexpected(std::move(frame.error()));
  }
  std::optional<BtreePageView> cached_view;
  std::optional<std::size_t> cached_free;
  const PageNumber page_number = frame->get().page_number();
  if (!TryParseFrameHeaderCached(frame->get(), page_number, geometry, cached_view, &cached_free)) {
    auto parsed = BtreePageView::Parse(frame->get().bytes(), page_number, geometry);
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    cached_view.emplace(*parsed);
  }
  if (!cached_view.has_value()) {
    return std::unexpected(Error::Internal("cached B-tree header parse yielded no page view"));
  }
  const BtreePageView& page = *cached_view;
  const std::size_t header_offset = page_number == PageNumber{1} ? 100U : 0U;
  const std::size_t cell_pointer_offset = header_offset + (page.is_leaf() ? 8U : 12U);
  std::size_t total_free = 0U;
  if (cached_free.has_value()) {
    total_free = *cached_free;
  } else if (page.first_freeblock() == 0U) {
    const std::size_t pointer_end = cell_pointer_offset + page.cell_count() * 2U;
    const std::size_t content_plus_frag =
        page.cell_content_offset().value() + page.fragmented_free_bytes().value();
    if (content_plus_frag > geometry.usable_size().value() || content_plus_frag < pointer_end) {
      return std::unexpected(Error::Corruption("B-tree free-space accounting is inconsistent"));
    }
    total_free = content_plus_frag - pointer_end;
  } else {
    auto free = page.AnalyzeFreeSpace();
    if (!free.has_value()) {
      return std::unexpected(std::move(free.error()));
    }
    total_free = free->total().value();
  }
  return MutableBtreePage{
      owner,
      owner_slot,
      geometry,
      page_number,
      page.type(),
      Metadata{
          .header_offset = header_offset,
          .cell_pointer_offset = cell_pointer_offset,
          .cell_count = page.cell_count(),
          .free_bytes = total_free,
      },
  };
}

Result<MutableBtreePage> MutableBtreePage::OpenParsed(MutationPageOwner& owner,
                                                      std::size_t owner_slot,
                                                      BtreePageGeometry geometry,
                                                      const BtreePageView& view,
                                                      std::size_t free_bytes) {
  auto active = owner.CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (!owner.IsWritable(owner_slot)) {
    return std::unexpected(Error::Misuse("mutable B-tree page requires a writable owned page"));
  }
  auto frame = owner.Frame(owner_slot);
  if (!frame.has_value()) {
    return std::unexpected(std::move(frame.error()));
  }
  const PageNumber page_number = frame->get().page_number();
  const std::size_t header_offset = page_number == PageNumber{1} ? 100U : 0U;
  const std::size_t cell_pointer_offset = header_offset + (view.is_leaf() ? 8U : 12U);
  return MutableBtreePage{
      owner,
      owner_slot,
      geometry,
      page_number,
      view.type(),
      Metadata{
          .header_offset = header_offset,
          .cell_pointer_offset = cell_pointer_offset,
          .cell_count = view.cell_count(),
          .free_bytes = free_bytes,
      },
  };
}

Result<MutableBtreePage> MutableBtreePage::Initialize(MutationPageOwner& owner,
                                                      std::size_t owner_slot,
                                                      BtreePageGeometry geometry,
                                                      BtreePageType type) {
  auto active = owner.CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (!owner.IsWritable(owner_slot)) {
    return std::unexpected(Error::Misuse("mutable B-tree page requires a writable owned page"));
  }
  auto frame = owner.Frame(owner_slot);
  if (!frame.has_value()) {
    return std::unexpected(std::move(frame.error()));
  }
  if (frame->get().bytes().size() != geometry.page_size().value()) {
    return std::unexpected(Error::Misuse("mutable B-tree page has the wrong page size"));
  }
  if (frame->get().page_number() == PageNumber{1} && type != BtreePageType::LeafTable &&
      type != BtreePageType::InteriorTable) {
    return std::unexpected(Error::Corruption("database page one must contain a table B-tree"));
  }
  const std::size_t header_offset = frame->get().page_number() == PageNumber{1} ? 100U : 0U;
  const bool leaf = type == BtreePageType::LeafIndex || type == BtreePageType::LeafTable;
  MutableBtreePage page{
      owner,
      owner_slot,
      geometry,
      frame->get().page_number(),
      type,
      Metadata{
          .header_offset = header_offset,
          .cell_pointer_offset = header_offset + (leaf ? 8U : 12U),
          .cell_count = 0U,
          .free_bytes = 0U,
      },
  };
  auto zeroed = page.Zero(type);
  if (!zeroed.has_value()) {
    return std::unexpected(std::move(zeroed.error()));
  }
  return page;
}

Status MutableBtreePage::Zero(BtreePageType type) {
  if (page_number_ == PageNumber{1} && type != BtreePageType::LeafTable &&
      type != BtreePageType::InteriorTable) {
    return std::unexpected(Error::Corruption("database page one must contain a table B-tree"));
  }
  const bool leaf = type == BtreePageType::LeafIndex || type == BtreePageType::LeafTable;
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  const std::size_t header_size = leaf ? 8U : 12U;
  if (header_offset_ + header_size > geometry_.usable_size().value()) {
    return std::unexpected(Error::Corruption("B-tree page header exceeds the usable region"));
  }
  owner_->NoteMutation();
  (*bytes)[header_offset_] = static_cast<std::byte>(type);
  std::ranges::fill(bytes->subspan(header_offset_ + 1U, 4U), std::byte{0});
  Store16(*bytes, BigEndian16{
                      .offset = header_offset_ + 5U,
                      .value = geometry_.usable_size().value(),
                  });
  (*bytes)[header_offset_ + 7U] = std::byte{0};

  type_ = type;
  cell_pointer_offset_ = header_offset_ + header_size;
  cell_count_ = 0U;
  free_bytes_ = geometry_.usable_size().value() - cell_pointer_offset_;
  ClearStagedCells();
  return {};
}

Status MutableBtreePage::Defragment(std::size_t maximum_fragments, BtreeWriteWorkspace& workspace) {
  if (staged_count_ != 0U) {
    return std::unexpected(Error::Misuse("B-tree page with staged cells cannot be defragmented"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  const std::size_t pointer_end = cell_pointer_offset_ + cell_count_ * 2U;
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t fragments = std::to_integer<std::uint8_t>((*bytes)[header_offset_ + 7U]);

  if (fragments <= maximum_fragments) {
    const std::size_t first_freeblock = Load16(*bytes, header_offset_ + 1U);
    if (first_freeblock > usable_size - 4U) {
      return std::unexpected(Error::Corruption("B-tree freeblock exceeds the usable region"));
    }
    if (first_freeblock != 0U) {
      const std::size_t second_freeblock = Load16(*bytes, first_freeblock);
      if (second_freeblock > usable_size - 4U) {
        return std::unexpected(Error::Corruption("B-tree freeblock exceeds the usable region"));
      }
      if (second_freeblock == 0U || Load16(*bytes, second_freeblock) == 0U) {
        std::size_t second_size = 0U;
        std::size_t combined_size = Load16(*bytes, first_freeblock + 2U);
        std::size_t top = Load16(*bytes, header_offset_ + 5U);
        if (top == 0U && usable_size == 65536U) {
          top = 65536U;
        }
        if (top >= first_freeblock) {
          return std::unexpected(Error::Corruption("B-tree freeblock precedes its content area"));
        }
        if (second_freeblock != 0U) {
          if (first_freeblock + combined_size > second_freeblock) {
            return std::unexpected(Error::Corruption("B-tree freeblocks overlap"));
          }
          second_size = Load16(*bytes, second_freeblock + 2U);
          if (second_freeblock + second_size > usable_size) {
            return std::unexpected(Error::Corruption("B-tree freeblock exceeds the usable region"));
          }
          std::memmove(bytes->data() + static_cast<std::ptrdiff_t>(first_freeblock + combined_size +
                                                                   second_size),
                       bytes->data() + static_cast<std::ptrdiff_t>(first_freeblock + combined_size),
                       second_freeblock - (first_freeblock + combined_size));
          combined_size += second_size;
        } else if (first_freeblock + combined_size > usable_size) {
          return std::unexpected(Error::Corruption("B-tree freeblock exceeds the usable region"));
        }

        owner_->NoteMutation();
        const std::size_t content = top + combined_size;
        std::memmove(bytes->data() + static_cast<std::ptrdiff_t>(content),
                     bytes->data() + static_cast<std::ptrdiff_t>(top), first_freeblock - top);
        for (std::size_t pointer = cell_pointer_offset_; pointer < pointer_end; pointer += 2U) {
          std::size_t cell_offset = Load16(*bytes, pointer);
          if (cell_offset < first_freeblock) {
            cell_offset += combined_size;
          } else if (cell_offset < second_freeblock) {
            cell_offset += second_size;
          }
          Store16(*bytes, BigEndian16{.offset = pointer, .value = cell_offset});
        }
        if (fragments + content - pointer_end != free_bytes_) {
          return std::unexpected(
              Error::Corruption("B-tree free-space total changed during defragmentation"));
        }
        Store16(*bytes, BigEndian16{.offset = header_offset_ + 5U, .value = content});
        Store16(*bytes, BigEndian16{.offset = header_offset_ + 1U, .value = 0U});
        std::ranges::fill(bytes->subspan(pointer_end, content - pointer_end), std::byte{0});
        return {};
      }
    }
  }

  const MutableByteView scratch = workspace.rebuild_scratch();
  if (scratch.size() != bytes->size()) {
    return std::unexpected(Error::Misuse("B-tree rebuild scratch has the wrong size"));
  }
  std::ranges::copy(*bytes, scratch.begin());
  const ByteView source{scratch};
  auto source_page = BtreePageView::Parse(source, page_number_, geometry_);
  if (!source_page.has_value()) {
    return std::unexpected(std::move(source_page.error()));
  }

  const std::size_t original_start = source_page->cell_content_offset().value();
  const std::size_t max_idx_local = geometry_.maximum_index_local_payload().value();
  const bool is_leaf_idx = (type_ == BtreePageType::LeafIndex);
  const std::byte* const src_base = source.data();
  std::byte* const dst_base = bytes->data();
  std::size_t content = usable_size;
  owner_->NoteMutation();
  for (std::size_t index = 0; index < cell_count_; ++index) {
    std::size_t cell_off = 0U;
    std::size_t size = 0U;
    bool fast_ok = false;
    if (is_leaf_idx) [[likely]] {
      std::uint16_t raw_off = 0U;
      std::memcpy(&raw_off, src_base + cell_pointer_offset_ + (index * 2U), sizeof(raw_off));
      cell_off = std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
      if (cell_off >= original_start && cell_off <= usable_size - 4U) [[likely]] {
        const auto b0 = std::to_integer<std::uint8_t>(src_base[cell_off]);
        if (b0 < 0x80U && b0 <= max_idx_local) [[likely]] {
          const std::size_t s = b0 < 3U ? 4U : (1U + static_cast<std::size_t>(b0));
          if (s <= usable_size - cell_off) [[likely]] {
            size = s;
            fast_ok = true;
          }
        }
      }
    }
    if (!fast_ok) {
      auto offset = source_page->cell_offset(index);
      auto cell = source_page->cell(index);
      if (!offset.has_value()) {
        return std::unexpected(std::move(offset.error()));
      }
      if (!cell.has_value()) {
        return std::unexpected(std::move(cell.error()));
      }
      cell_off = offset->value();
      size = cell->encoded_size().value();
    }
    if (size > content || content - size < original_start || cell_off > usable_size - size) {
      return std::unexpected(Error::Corruption("B-tree cell cannot be defragmented safely"));
    }
    content -= size;
    Store16(*bytes, BigEndian16{
                        .offset = cell_pointer_offset_ + index * 2U,
                        .value = content,
                    });
    CopySmallCellBytes(dst_base + static_cast<std::ptrdiff_t>(content),
                       src_base + static_cast<std::ptrdiff_t>(cell_off), size);
  }
  if (content < pointer_end || content - pointer_end != free_bytes_) {
    return std::unexpected(
        Error::Corruption("B-tree free-space total changed during defragmentation"));
  }
  Store16(*bytes, BigEndian16{.offset = header_offset_ + 1U, .value = 0U});
  Store16(*bytes, BigEndian16{.offset = header_offset_ + 5U, .value = content});
  (*bytes)[header_offset_ + 7U] = std::byte{0};
  std::ranges::fill(bytes->subspan(pointer_end, content - pointer_end), std::byte{0});
  if (maximum_fragments < std::to_integer<std::uint8_t>((*bytes)[header_offset_ + 7U])) {
    return std::unexpected(Error::Corruption("B-tree defragmentation left too many fragments"));
  }
  return {};
}

Result<std::size_t> MutableBtreePage::AllocateSpace(std::size_t size,
                                                    BtreeWriteWorkspace& workspace) {
  if (size < 4U || size >= geometry_.usable_size().value() - 8U) {
    return std::unexpected(Error::Misuse("B-tree cell size is outside SQLite's page-local range"));
  }
  if (staged_count_ != 0U) {
    return std::unexpected(
        Error::Misuse("B-tree page with staged cells cannot allocate local space"));
  }
  if (size + 2U > free_bytes_) {
    return std::unexpected(Error::Misuse("B-tree page does not have enough free space"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }

  const std::size_t gap = cell_pointer_offset_ + 2U * cell_count_;
  std::size_t top = Load16(*bytes, header_offset_ + 5U);
  if (top == 0U && geometry_.usable_size().value() == 65536U) {
    top = 65536U;
  }
  if (gap > top || top > geometry_.usable_size().value()) {
    return std::unexpected(Error::Corruption("B-tree unallocated region is malformed"));
  }

  if (Load16(*bytes, header_offset_ + 1U) != 0U && gap + 2U <= top) {
    auto freeblock = FindFreeblock(size);
    if (!freeblock.has_value()) {
      return std::unexpected(std::move(freeblock.error()));
    }
    if (freeblock->has_value()) {
      if (**freeblock <= gap) {
        return std::unexpected(Error::Corruption("B-tree freeblock overlaps the pointer array"));
      }
      return **freeblock;
    }
  }

  if (gap + 2U + size > top) {
    const std::size_t available_fragments = free_bytes_ - (2U + size);
    auto defragmented = Defragment(std::min<std::size_t>(4U, available_fragments), workspace);
    if (!defragmented.has_value()) {
      return std::unexpected(std::move(defragmented.error()));
    }
    bytes = Bytes();
    if (!bytes.has_value()) {
      return std::unexpected(std::move(bytes.error()));
    }
    top = Load16(*bytes, header_offset_ + 5U);
    if (top == 0U && geometry_.usable_size().value() == 65536U) {
      top = 65536U;
    }
    if (gap + 2U + size > top) {
      return std::unexpected(
          Error::Corruption("B-tree defragmentation did not create enough space"));
    }
  }

  top -= size;
  owner_->NoteMutation();
  Store16(*bytes, BigEndian16{.offset = header_offset_ + 5U, .value = top});
  return top;
}

Status MutableBtreePage::FreeSpace(std::size_t offset, std::size_t size) {
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  return FreeSpaceInBytes(*bytes, offset, size, true);
}

Status MutableBtreePage::FreeSpaceInBytes(MutableByteView bytes, std::size_t offset,
                                          std::size_t size, bool note_mutation) {
  if (size < 4U || offset < header_offset_ + 6U + (is_leaf() ? 0U : 4U) ||
      offset > geometry_.usable_size().value() - 4U ||
      size > geometry_.usable_size().value() - offset) {
    return std::unexpected(Error::Corruption("freed B-tree cell range is invalid"));
  }

  const std::size_t original_size = size;
  std::size_t start = offset;
  std::size_t end = start + size;
  std::size_t pointer = header_offset_ + 1U;
  std::size_t next = 0U;
  std::size_t fragments = 0U;
  if (note_mutation) {
    owner_->NoteMutation();
  }
  if (Load16(bytes, pointer) != 0U) {
    while ((next = Load16(bytes, pointer)) < start) {
      if (next <= pointer) {
        if (next == 0U) {
          break;
        }
        return std::unexpected(Error::Corruption("B-tree freeblock chain is unordered"));
      }
      pointer = next;
    }
    if (next > geometry_.usable_size().value() - 4U) {
      return std::unexpected(Error::Corruption("B-tree freeblock exceeds the usable region"));
    }
    if (next != 0U && end + 3U >= next) {
      fragments = next - end;
      if (end > next) {
        return std::unexpected(Error::Corruption("B-tree freeblocks overlap"));
      }
      const std::size_t next_size = Load16(bytes, next + 2U);
      if (next_size > geometry_.usable_size().value() - next) {
        return std::unexpected(Error::Corruption("B-tree freeblock size is invalid"));
      }
      end = next + next_size;
      size = end - start;
      next = Load16(bytes, next);
    }
    if (pointer > header_offset_ + 1U) {
      const std::size_t pointer_size = Load16(bytes, pointer + 2U);
      if (pointer_size > geometry_.usable_size().value() - pointer) {
        return std::unexpected(Error::Corruption("B-tree freeblock size is invalid"));
      }
      const std::size_t pointer_end = pointer + pointer_size;
      if (pointer_end + 3U >= start) {
        if (pointer_end > start) {
          return std::unexpected(Error::Corruption("B-tree freeblocks overlap"));
        }
        fragments += start - pointer_end;
        size = end - pointer;
        start = pointer;
      }
    }
    const std::size_t recorded_fragments =
        std::to_integer<std::uint8_t>(bytes[header_offset_ + 7U]);
    if (fragments > recorded_fragments) {
      return std::unexpected(Error::Corruption("B-tree fragment count is inconsistent"));
    }
    bytes[header_offset_ + 7U] = static_cast<std::byte>(recorded_fragments - fragments);
  }

  std::size_t content = Load16(bytes, header_offset_ + 5U);
  if (content == 0U && geometry_.usable_size().value() == 65536U) {
    content = 65536U;
  }
  if (start <= content) {
    if (start != content || pointer != header_offset_ + 1U) {
      return std::unexpected(
          Error::Corruption("B-tree free range overlaps the unallocated region"));
    }
    Store16(bytes, BigEndian16{.offset = header_offset_ + 1U, .value = next});
    Store16(bytes, BigEndian16{.offset = header_offset_ + 5U, .value = end});
  } else {
    Store16(bytes, BigEndian16{.offset = pointer, .value = start});
    Store16(bytes, BigEndian16{.offset = start, .value = next});
    Store16(bytes, BigEndian16{.offset = start + 2U, .value = size});
  }
  free_bytes_ += original_size;
  return {};
}

Status MutableBtreePage::DropCell(std::size_t index) {
  if (index >= cell_count_) {
    return std::unexpected(Error::Misuse("dropped B-tree cell index is out of range"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  auto page = BtreePageView::Parse(*bytes, page_number_, geometry_);
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  auto span = page->cell_span(index);
  if (!span.has_value()) {
    return std::unexpected(std::move(span.error()));
  }
  auto freed = FreeSpace(span->offset.value(), span->encoded_size.value());
  if (!freed.has_value()) {
    return freed;
  }

  bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  const std::size_t pointer = cell_pointer_offset_ + index * 2U;
  --cell_count_;
  if (cell_count_ == 0U) {
    std::ranges::fill(bytes->subspan(header_offset_ + 1U, 4U), std::byte{0});
    (*bytes)[header_offset_ + 7U] = std::byte{0};
    Store16(*bytes, BigEndian16{
                        .offset = header_offset_ + 5U,
                        .value = geometry_.usable_size().value(),
                    });
    free_bytes_ = geometry_.usable_size().value() - cell_pointer_offset_;
  } else {
    std::memmove(bytes->data() + static_cast<std::ptrdiff_t>(pointer),
                 bytes->data() + static_cast<std::ptrdiff_t>(pointer + 2U),
                 2U * (cell_count_ - index));
    Store16(*bytes, BigEndian16{.offset = header_offset_ + 3U, .value = cell_count_});
    free_bytes_ += 2U;
  }
  return {};
}

Status MutableBtreePage::OverwritePayload(std::size_t index, ByteView payload,
                                          BtreeWriteWorkspace& workspace) {
  if (index >= cell_count_) {
    return std::unexpected(Error::Misuse("overwritten B-tree cell index is out of range"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  auto page = BtreePageView::Parse(*bytes, page_number_, geometry_);
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  auto cell_offset = page->cell_offset(index);
  auto cell = page->cell(index);
  if (!cell_offset.has_value()) {
    return std::unexpected(std::move(cell_offset.error()));
  }
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  if (payload.size() != cell->payload_size().value()) {
    return std::unexpected(
        Error::Misuse("B-tree payload overwrite requires the same logical size"));
  }
  if (!payload.empty()) {
    const std::less<> before;
    const bool aliases_page = before(payload.data(), bytes->data() + bytes->size()) &&
                              before(bytes->data(), payload.data() + payload.size());
    if (aliases_page) {
      const MutableByteView scratch = workspace.cell_scratch();
      if (scratch.size() < payload.size()) {
        return std::unexpected(Error::Misuse("aliased B-tree payload exceeds retained scratch"));
      }
      std::memmove(scratch.data(), payload.data(), payload.size());
      payload = ByteView{scratch.first(payload.size())};
    }
  }

  const std::uint64_t checkpoint = owner_->mutation_sequence();
  const auto fail = [this, checkpoint](Error error) -> Status {
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  std::size_t payload_offset = cell_offset->value();
  if (!is_leaf()) {
    payload_offset += sizeof(std::uint32_t);
  }
  const auto encoded_payload_size = DecodeSqliteVarint(bytes->subspan(payload_offset));
  if (!encoded_payload_size.has_value() || encoded_payload_size->value != payload.size()) {
    return std::unexpected(Error::Corruption("B-tree payload size metadata is inconsistent"));
  }
  payload_offset += encoded_payload_size->bytes_consumed.value();
  if (type_ == BtreePageType::LeafTable) {
    const auto rowid = DecodeSqliteVarint(bytes->subspan(payload_offset));
    if (!rowid.has_value()) {
      return std::unexpected(Error::Corruption("table leaf rowid is truncated"));
    }
    payload_offset += rowid->bytes_consumed.value();
  }

  const std::size_t local = cell->local_payload().size();
  if (payload_offset > bytes->size() || local > bytes->size() - payload_offset) {
    return std::unexpected(Error::Corruption("B-tree local payload range is invalid"));
  }
  owner_->NoteMutation();
  if (local != 0U) {
    std::memmove(bytes->data() + static_cast<std::ptrdiff_t>(payload_offset), payload.data(),
                 local);
  }

  std::size_t offset = local;
  std::optional<PageNumber> overflow_page = cell->first_overflow_page();
  while (offset < payload.size()) {
    if (!overflow_page.has_value() || owner_->Find(*overflow_page).has_value()) {
      return fail(Error::Corruption("B-tree overflow chain is missing or aliases a mutation page"));
    }
    auto slot = owner_->AcquireRead(*overflow_page);
    if (!slot.has_value()) {
      return fail(std::move(slot.error()));
    }
    auto frame = owner_->Frame(*slot);
    if (!frame.has_value()) {
      owner_->Release(*slot);
      return fail(std::move(frame.error()));
    }
    std::optional<PageNumber> next;
    const std::size_t count =
        std::min(geometry_.overflow_payload_capacity().value(), payload.size() - offset);
    if (offset + count < payload.size()) {
      auto overflow = OverflowPageView::Parse(frame->get().bytes(), geometry_);
      if (!overflow.has_value()) {
        owner_->Release(*slot);
        return fail(std::move(overflow.error()));
      }
      next = overflow->next_page();
      if (!next.has_value()) {
        owner_->Release(*slot);
        return fail(Error::Corruption("B-tree overflow chain ends prematurely"));
      }
    }
    auto promoted = owner_->Promote(*slot);
    if (!promoted.has_value()) {
      return fail(std::move(promoted.error()));
    }
    auto overflow_bytes = owner_->MutableBytes(*slot);
    if (!overflow_bytes.has_value()) {
      owner_->Release(*slot);
      return fail(std::move(overflow_bytes.error()));
    }
    owner_->NoteMutation();
    std::memmove(overflow_bytes->data() + static_cast<std::ptrdiff_t>(sizeof(std::uint32_t)),
                 payload.data() + static_cast<std::ptrdiff_t>(offset), count);
    owner_->Release(*slot);
    offset += count;
    overflow_page = next;
  }
  return {};
}

Status MutableBtreePage::InsertCell(std::size_t index, ByteView cell,
                                    std::optional<PageNumber> left_child,
                                    MutableByteView staged_copy, BtreeWriteWorkspace& workspace,
                                    bool cell_trusted) {
  if (index > cell_count_ + staged_count_) {
    return std::unexpected(Error::Misuse("inserted B-tree cell index is out of range"));
  }
  if (!cell_trusted) {
    auto valid = ValidateCellImage(cell, left_child);
    if (!valid.has_value()) {
      return valid;
    }
  }

  if (staged_count_ != 0U || cell.size() + 2U > free_bytes_) {
    if (staged_count_ >= kStagedCellSlots - 1U) {
      return std::unexpected(Error::TooLarge("B-tree page exceeded SQLite's staged-cell bound"));
    }
    ByteView staged = cell;
    MutableByteView writable_staged;
    if (!staged_copy.empty()) {
      if (staged_copy.size() < cell.size()) {
        return std::unexpected(Error::Misuse("staged B-tree cell buffer is too small"));
      }
      std::memmove(staged_copy.data(), cell.data(), cell.size());
      writable_staged = staged_copy.first(cell.size());
      staged = ByteView{writable_staged};
    }
    if (left_child.has_value()) {
      if (staged_copy.empty()) {
        return std::unexpected(
            Error::Misuse("staged interior B-tree cell requires writable copied storage"));
      }
      Store32(staged_copy, 0U, left_child->value());
    }
    if (staged_count_ != 0U) {
      const StagedCell prior = staged_cells_[staged_count_ - 1U].value_or(
          StagedCell{.index = 0U, .bytes = {}, .writable_bytes = {}});
      if (prior.bytes.empty()) {
        return std::unexpected(Error::Corruption("staged B-tree cell state is inconsistent"));
      }
      if (index != prior.index + 1U) {
        return std::unexpected(
            Error::Corruption("staged B-tree cells are not adjacent and ordered"));
      }
    }
    staged_cells_[staged_count_] = StagedCell{
        .index = index,
        .bytes = staged,
        .writable_bytes = writable_staged,
    };
    ++staged_count_;
    return {};
  }

  auto offset = AllocateSpace(cell.size(), workspace);
  if (!offset.has_value()) {
    return std::unexpected(std::move(offset.error()));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  if (left_child.has_value()) {
    std::memmove(bytes->data() + static_cast<std::ptrdiff_t>(*offset + 4U), cell.data() + 4U,
                 cell.size() - 4U);
    Store32(*bytes, *offset, left_child->value());
  } else {
    std::memmove(bytes->data() + static_cast<std::ptrdiff_t>(*offset), cell.data(), cell.size());
  }
  const std::size_t pointer = cell_pointer_offset_ + index * 2U;
  std::memmove(bytes->data() + static_cast<std::ptrdiff_t>(pointer + 2U),
               bytes->data() + static_cast<std::ptrdiff_t>(pointer), 2U * (cell_count_ - index));
  Store16(*bytes, BigEndian16{.offset = pointer, .value = *offset});
  ++cell_count_;
  Store16(*bytes, BigEndian16{.offset = header_offset_ + 3U, .value = cell_count_});
  free_bytes_ -= cell.size() + 2U;
  if (IsAutoVacuumActive(*owner_)) {
    if (left_child.has_value()) {
      if (auto pm = PutPointerMapEntry(*owner_, geometry_, *left_child, PointerMapType::BtreeChild,
                                       page_number_);
          !pm.has_value()) {
        return pm;
      }
    }
    if (type_ != BtreePageType::InteriorTable) {
      if (auto pm = UpdateCellOverflowPointerMap(*owner_, geometry_, page_number_, type_, cell);
          !pm.has_value()) {
        return pm;
      }
    }
  }
  return {};
}

Status MutableBtreePage::SetRightmostChild(PageNumber child) {
  if (is_leaf()) {
    return std::unexpected(Error::Misuse("leaf B-tree pages have no rightmost child"));
  }
  if (!IsValidPageReference(child, geometry_)) {
    return std::unexpected(Error::Corruption("B-tree page has an invalid rightmost child"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  owner_->NoteMutation();
  Store32(*bytes, header_offset_ + 8U, child.value());
  if (IsAutoVacuumActive(*owner_)) {
    if (auto pm =
            PutPointerMapEntry(*owner_, geometry_, child, PointerMapType::BtreeChild, page_number_);
        !pm.has_value()) {
      return pm;
    }
  }
  return {};
}

Status MutableBtreePage::Rebuild(const CellArray& cells, std::size_t first, std::size_t count,
                                 BtreeWriteWorkspace& workspace) {
  if (cells.geometry_.page_size() != geometry_.page_size() ||
      cells.geometry_.usable_size() != geometry_.usable_size()) {
    return std::unexpected(Error::Misuse("rebuilt B-tree cells use different page geometry"));
  }
  if (first > cells.size() || count > cells.size() - first) {
    return std::unexpected(Error::Misuse("rebuilt B-tree cell range is invalid"));
  }
  const std::size_t maximum_cells = (geometry_.page_size().value() - 8U) / 6U;
  if (count > maximum_cells) {
    return std::unexpected(Error::Corruption("rebuilt B-tree page has too many cells"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  const MutableByteView scratch = workspace.rebuild_scratch();
  if (scratch.size() != bytes->size()) {
    return std::unexpected(Error::Misuse("B-tree rebuild scratch has the wrong size"));
  }
  std::ranges::copy(*bytes, scratch.begin());
  return RebuildFromSnapshot(cells, first, count, ByteView{scratch});
}

Status MutableBtreePage::RebuildFromSnapshot(const CellArray& cells, std::size_t first,
                                             std::size_t count, ByteView target_copy,
                                             bool verified_cells,
                                             std::optional<std::size_t> known_total_bytes,
                                             CellArray* mutable_cells) {
  if (cells.geometry_.page_size() != geometry_.page_size() ||
      cells.geometry_.usable_size() != geometry_.usable_size()) {
    return std::unexpected(Error::Misuse("rebuilt B-tree cells use different page geometry"));
  }
  if (first > cells.size() || count > cells.size() - first) {
    return std::unexpected(Error::Misuse("rebuilt B-tree cell range is invalid"));
  }
  const std::size_t maximum_cells = (geometry_.page_size().value() - 8U) / 6U;
  if (count > maximum_cells) {
    return std::unexpected(Error::Corruption("rebuilt B-tree page has too many cells"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  if (target_copy.size() != bytes->size()) {
    return std::unexpected(Error::Misuse("B-tree rebuild snapshot has the wrong size"));
  }
  const ByteView target{*bytes};
  const std::size_t pointer_end = cell_pointer_offset_ + count * 2U;
  std::size_t total_size = 0U;
  if (verified_cells) {
    if (known_total_bytes.has_value()) {
      total_size = *known_total_bytes;
    } else if (mutable_cells != nullptr) {
      auto populated = mutable_cells->PopulateCellSizes(first, count);
      if (!populated.has_value()) {
        return std::unexpected(std::move(populated.error()));
      }
      total_size = *populated;
    } else {
      for (std::size_t index = 0U; index < count; ++index) {
        const std::size_t cell_size = cells.locator(first + index).size;
        if (cell_size > geometry_.usable_size().value() - total_size) {
          return std::unexpected(Error::Corruption("rebuilt B-tree cells exceed the usable page"));
        }
        total_size += cell_size;
      }
    }
  } else {
    for (std::size_t index = 0U; index < count; ++index) {
      auto resolved = cells.ResolveForTarget(first + index, target, target_copy);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      std::optional<PageNumber> left_child;
      if (!is_leaf()) {
        if (resolved->size() < sizeof(std::uint32_t)) {
          return std::unexpected(Error::Corruption("rebuilt interior B-tree cell is truncated"));
        }
        left_child = PageNumber{Load32(*resolved, 0U)};
      }
      auto valid = ValidateCellImage(*resolved, left_child);
      if (!valid.has_value()) {
        return valid;
      }
      if (resolved->size() > geometry_.usable_size().value() - total_size) {
        return std::unexpected(Error::Corruption("rebuilt B-tree cells exceed the usable page"));
      }
      total_size += resolved->size();
    }
  }
  if (pointer_end > geometry_.usable_size().value() ||
      total_size > geometry_.usable_size().value() - pointer_end) {
    return std::unexpected(Error::Corruption("rebuilt B-tree cells do not fit on the page"));
  }

  owner_->NoteMutation();
  std::size_t content = geometry_.usable_size().value();
  std::byte* const dst_data = bytes->data();
  if (verified_cells) {
    if (mutable_cells != nullptr) {
      const std::size_t usable_sz = geometry_.usable_size().value();
      const std::size_t max_idx_local = geometry_.maximum_index_local_payload().value();
      const std::size_t fast_max_b0 = std::min<std::size_t>(0x7FU, max_idx_local);
      const bool is_leaf_idx = mutable_cells->lazy_page_type_ == BtreePageType::LeafIndex;
      const std::byte* const target_ptr = target.data();
      const std::size_t target_sz = target.size();
      const std::byte* const copy_ptr = target_copy.data();
      std::array<const std::byte*, kMaximumCellSources> resolved_bases{};
      const ByteView* const sources_ptr = mutable_cells->sources_.data();
      const ByteView* const staged_ptr = mutable_cells->staged_sources_.data();
      const std::byte** const rb_ptr = resolved_bases.data();
      for (std::size_t slot = 0U; slot < kMaximumCellSources; ++slot) {
        const ByteView src = sources_ptr[slot];
        rb_ptr[slot] =
            (src.data() == target_ptr && src.size() == target_sz) ? copy_ptr : src.data();
      }
      const std::byte* const* const bases = resolved_bases.data();
      const CellLocator* const loc_base = mutable_cells->cells_.data() + first;
      std::byte* ptr_out = dst_data + static_cast<std::ptrdiff_t>(cell_pointer_offset_);
      for (std::size_t index = 0U; index < count; ++index) {
        const CellLocator& loc = loc_base[index];
        const std::byte* src_ptr = nullptr;
        std::size_t cell_sz = 0U;
        if (loc.flags == static_cast<std::uint8_t>(CellLocatorFlags::Staged)) [[unlikely]] {
          const ByteView staged = staged_ptr[loc.source_slot];
          src_ptr = staged.data();
          cell_sz = staged.size();
        } else {
          const std::byte* const base = bases[loc.source_slot];
          std::size_t sz = loc.size;
          if (sz == 0U) {
            if (is_leaf_idx && loc.offset < usable_sz) [[likely]] {
              const auto b0 = std::to_integer<std::uint8_t>(base[loc.offset]);
              if (b0 <= fast_max_b0) [[likely]] {
                const std::size_t s = b0 < 3U ? 4U : (1U + static_cast<std::size_t>(b0));
                if (loc.offset + s <= usable_sz) [[likely]] {
                  sz = s;
                }
              }
            }
            if (sz == 0U) [[unlikely]] {
              const ByteView src = sources_ptr[loc.source_slot];
              const bool from_target = (src.data() == target_ptr && src.size() == target_sz);
              auto slow_sz = mutable_cells->ComputeAndCacheCellSizeFromBase(
                  first + index, from_target ? target_copy : src);
              if (!slow_sz.has_value()) {
                return std::unexpected(std::move(slow_sz.error()));
              }
              sz = *slow_sz;
            }
          }
          src_ptr = base + loc.offset;
          cell_sz = sz;
        }
        if (cell_sz > content - pointer_end) [[unlikely]] {
          return std::unexpected(Error::Corruption("rebuilt B-tree cells exceed the usable page"));
        }
        content -= cell_sz;
        const auto be_off = std::endian::native == std::endian::little
                                ? std::byteswap(static_cast<std::uint16_t>(content))
                                : static_cast<std::uint16_t>(content);
        std::memcpy(ptr_out, &be_off, sizeof(be_off));
        ptr_out += 2U;
        std::byte* const cell_dst = dst_data + static_cast<std::ptrdiff_t>(content);
        if (cell_sz >= 8U && cell_sz <= 16U) [[likely]] {
          std::uint64_t lo = 0U;
          std::uint64_t hi = 0U;
          std::memcpy(&lo, src_ptr, 8U);
          std::memcpy(&hi, src_ptr + (cell_sz - 8U), 8U);
          std::memcpy(cell_dst, &lo, 8U);
          std::memcpy(cell_dst + (cell_sz - 8U), &hi, 8U);
        } else if (cell_sz >= 4U && cell_sz < 8U) {
          std::uint32_t lo = 0U;
          std::uint32_t hi = 0U;
          std::memcpy(&lo, src_ptr, 4U);
          std::memcpy(&hi, src_ptr + (cell_sz - 4U), 4U);
          std::memcpy(cell_dst, &lo, 4U);
          std::memcpy(cell_dst + (cell_sz - 4U), &hi, 4U);
        } else {
          std::memcpy(cell_dst, src_ptr, cell_sz);
        }
      }
    } else {
      for (std::size_t index = 0U; index < count; ++index) {
        const ByteView resolved =
            cells.ResolveVerifiedForTarget(first + index, target, target_copy);
        if (resolved.size() > content || content - resolved.size() < pointer_end) {
          return std::unexpected(Error::Corruption("rebuilt B-tree cells exceed the usable page"));
        }
        content -= resolved.size();
        Store16(*bytes, BigEndian16{
                            .offset = cell_pointer_offset_ + index * 2U,
                            .value = content,
                        });
        CopySmallCellBytes(dst_data + static_cast<std::ptrdiff_t>(content), resolved.data(),
                           resolved.size());
      }
    }
  } else {
    for (std::size_t index = 0U; index < count; ++index) {
      auto resolved = cells.ResolveForTarget(first + index, target, target_copy);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      if (resolved->size() > content || content - resolved->size() < pointer_end) {
        return std::unexpected(Error::Corruption("rebuilt B-tree cells exceed the usable page"));
      }
      content -= resolved->size();
      Store16(*bytes, BigEndian16{
                          .offset = cell_pointer_offset_ + index * 2U,
                          .value = content,
                      });
      std::memmove(dst_data + static_cast<std::ptrdiff_t>(content), resolved->data(),
                   resolved->size());
    }
  }
  if (verified_cells && known_total_bytes.has_value() &&
      content != geometry_.usable_size().value() - total_size) {
    return std::unexpected(
        Error::Corruption("rebuilt B-tree cell sizes disagree with page free space"));
  }
  Store16(*bytes, BigEndian16{.offset = header_offset_ + 1U, .value = 0U});
  Store16(*bytes, BigEndian16{.offset = header_offset_ + 3U, .value = count});
  Store16(*bytes, BigEndian16{.offset = header_offset_ + 5U, .value = content});
  (*bytes)[header_offset_ + 7U] = std::byte{0};
  cell_count_ = count;
  free_bytes_ = content - pointer_end;
  ClearStagedCells();
  if (is_leaf()) {
    if (const auto frame = owner_->Frame(owner_slot_); frame.has_value()) {
      UpdateLeafHeaderHint(frame->get(), page_number_, geometry_, type_, header_offset_, count,
                           content, 0U, 0U, free_bytes_);
    }
  }
  return {};
}

Result<MutableBtreePage::FreeSortedResult> MutableBtreePage::FreeSpaceSortedInBytes(
    MutableByteView dst, CellArray& cells, FreeSortedRanges ranges) {
  FreeSortedResult result{};
  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t first_fb = Load16(dst, header_offset_ + 1U);
  std::size_t content = Load16(dst, header_offset_ + 5U);
  if (content == 0U && usable_size == 65536U) {
    content = 65536U;
  }
  const std::size_t recorded_frags = std::to_integer<std::uint8_t>(dst[header_offset_ + 7U]);
  if (content < cell_pointer_offset_ || content > usable_size) {
    return std::unexpected(Error::Corruption("B-tree cell content offset is invalid"));
  }

  std::array<std::uint32_t, 512> intervals{};
  std::size_t icount = 0U;
  std::size_t fb = first_fb;
  std::size_t prev_end = 0U;
  while (fb != 0U) {
    if (icount >= intervals.size()) {
      result.overflowed_stack = true;
      return result;
    }
    if (fb < content || fb > usable_size - 4U || (prev_end != 0U && fb < prev_end + 4U)) {
      return std::unexpected(Error::Corruption("B-tree freeblock chain is invalid"));
    }
    const std::size_t fb_sz = Load16(dst, fb + 2U);
    if (fb_sz < 4U || fb_sz > usable_size - fb) {
      return std::unexpected(Error::Corruption("B-tree freeblock size is invalid"));
    }
    intervals[icount++] =
        (static_cast<std::uint32_t>(fb) << 16U) | static_cast<std::uint32_t>(fb_sz);
    prev_end = fb + fb_sz;
    fb = Load16(dst, fb);
  }

  const ByteView target{dst};
  const auto collect_range = [&](std::size_t first, std::size_t count,
                                 std::size_t& freed_counter) -> Status {
    for (std::size_t index = first; index < first + count; ++index) {
      const std::optional<std::size_t> offset = cells.OffsetWithinTargetVerified(index, target);
      if (!offset.has_value()) {
        continue;
      }
      std::size_t size = cells.TryEnsureCellSizeFast(index);
      if (size == 0U) [[unlikely]] {
        auto cell_size = cells.EnsureCellSize(index);
        if (!cell_size.has_value()) {
          return std::unexpected(std::move(cell_size.error()));
        }
        size = *cell_size;
      }
      const std::size_t start = *offset;
      if (start < cell_pointer_offset_ || size < 4U || start > usable_size - 4U ||
          size > usable_size - start) {
        return std::unexpected(
            Error::Corruption("edited B-tree cell range exceeds the target page"));
      }
      if (icount >= intervals.size()) {
        result.overflowed_stack = true;
        return {};
      }
      intervals[icount++] =
          (static_cast<std::uint32_t>(start) << 16U) | static_cast<std::uint32_t>(size);
      ++freed_counter;
    }
    return {};
  };

  if (auto st = collect_range(ranges.prefix_first, ranges.prefix_count, result.prefix_freed);
      !st.has_value()) {
    return std::unexpected(std::move(st.error()));
  }
  if (result.overflowed_stack) {
    return result;
  }
  if (auto st = collect_range(ranges.suffix_first, ranges.suffix_count, result.suffix_freed);
      !st.has_value()) {
    return std::unexpected(std::move(st.error()));
  }
  if (result.overflowed_stack || result.prefix_freed + result.suffix_freed == 0U) {
    return result;
  }

  owner_->NoteMutation();
  std::sort(intervals.begin(), intervals.begin() + static_cast<std::ptrdiff_t>(icount));

  std::size_t mcount = 0U;
  std::size_t absorbed_frags = 0U;
  std::size_t cur_s = intervals[0] >> 16U;
  std::size_t cur_e = cur_s + (intervals[0] & 0xFFFFU);
  for (std::size_t i = 1U; i < icount; ++i) {
    const std::size_t next_s = intervals[i] >> 16U;
    const std::size_t next_e = next_s + (intervals[i] & 0xFFFFU);
    if (next_s < cur_e) {
      return std::unexpected(Error::Corruption("B-tree freeblocks overlap"));
    }
    if (cur_e + 3U >= next_s) {
      absorbed_frags += next_s - cur_e;
      cur_e = next_e;
    } else {
      intervals[mcount++] =
          (static_cast<std::uint32_t>(cur_s) << 16U) | static_cast<std::uint32_t>(cur_e - cur_s);
      cur_s = next_s;
      cur_e = next_e;
    }
  }
  intervals[mcount++] =
      (static_cast<std::uint32_t>(cur_s) << 16U) | static_cast<std::uint32_t>(cur_e - cur_s);
  if (absorbed_frags > recorded_frags) {
    return std::unexpected(Error::Corruption("B-tree fragment count is inconsistent"));
  }
  dst[header_offset_ + 7U] = static_cast<std::byte>(recorded_frags - absorbed_frags);

  std::size_t fb_begin = 0U;
  const std::size_t first_s = intervals[0] >> 16U;
  const std::size_t first_sz = intervals[0] & 0xFFFFU;
  if (first_s <= content) {
    if (first_s < content) {
      return std::unexpected(
          Error::Corruption("B-tree free range overlaps the unallocated region"));
    }
    content = first_s + first_sz;
    Store16(dst, BigEndian16{.offset = header_offset_ + 5U, .value = content});
    fb_begin = 1U;
  }
  if (fb_begin == mcount) {
    Store16(dst, BigEndian16{.offset = header_offset_ + 1U, .value = 0U});
  } else {
    Store16(dst, BigEndian16{.offset = header_offset_ + 1U, .value = intervals[fb_begin] >> 16U});
    for (std::size_t i = fb_begin; i < mcount; ++i) {
      const std::size_t s = intervals[i] >> 16U;
      const std::size_t sz = intervals[i] & 0xFFFFU;
      const std::size_t nxt = (i + 1U < mcount) ? (intervals[i + 1U] >> 16U) : 0U;
      Store16(dst, BigEndian16{.offset = s, .value = nxt});
      Store16(dst, BigEndian16{.offset = s + 2U, .value = sz});
    }
  }
  result.freeblock_count = mcount - fb_begin;
  return result;
}

}  // namespace modern_sqlite::btree_internal
