#include "writer_internal_helpers.hpp"
#include "writer_ptrmap.hpp"

namespace modern_sqlite::btree_internal {

Status MutableBtreePage::BalanceQuick(MutableBtreePage& parent, MutableBtreePage& page,
                                      BtreeWriteWorkspace& workspace) {
  if (parent.owner_ == nullptr || page.owner_ == nullptr) {
    return std::unexpected(Misuse("quick balance requires live mutable B-tree pages"));
  }
  if (parent.owner_ != page.owner_ || parent.owner_slot_ == page.owner_slot_ ||
      parent.geometry_.page_size() != page.geometry_.page_size() ||
      parent.geometry_.usable_size() != page.geometry_.usable_size()) {
    return std::unexpected(Misuse("quick balance pages do not share one mutation owner"));
  }
  if (parent.page_number_ == PageNumber{1} || parent.type_ != BtreePageType::InteriorTable ||
      page.type_ != BtreePageType::LeafTable) {
    return std::unexpected(Misuse("quick balance requires a non-root table parent and leaf"));
  }
  if (parent.staged_count_ != 0U || page.cell_count_ == 0U || page.staged_count_ != 1U) {
    return std::unexpected(Corruption("quick balance staged-cell state is invalid"));
  }
  const StagedCell staged_cell =
      page.staged_cells_[0].value_or(StagedCell{.index = 0U, .bytes = {}, .writable_bytes = {}});
  if (staged_cell.bytes.empty() || staged_cell.index != page.cell_count_) {
    return std::unexpected(Corruption("quick balance staged-cell state is invalid"));
  }

  auto parent_bytes = parent.Bytes();
  if (!parent_bytes.has_value()) {
    return std::unexpected(std::move(parent_bytes.error()));
  }
  auto parent_view = BtreePageView::Parse(*parent_bytes, parent.page_number_, parent.geometry_);
  if (!parent_view.has_value()) {
    return std::unexpected(std::move(parent_view.error()));
  }
  if (parent_view->rightmost_child() != page.page_number_) {
    return std::unexpected(Corruption("quick balance leaf is not the parent's rightmost child"));
  }

  auto page_bytes = page.Bytes();
  if (!page_bytes.has_value()) {
    return std::unexpected(std::move(page_bytes.error()));
  }
  auto page_view = BtreePageView::Parse(*page_bytes, page.page_number_, page.geometry_);
  if (!page_view.has_value()) {
    return std::unexpected(std::move(page_view.error()));
  }
  auto last_offset = page_view->cell_offset(page.cell_count_ - 1U);
  auto last_cell = page_view->cell(page.cell_count_ - 1U);
  if (!last_offset.has_value()) {
    return std::unexpected(std::move(last_offset.error()));
  }
  if (!last_cell.has_value()) {
    return std::unexpected(std::move(last_cell.error()));
  }
  const ByteView last_bytes =
      page_bytes->subspan(last_offset->value(), last_cell->encoded_size().value());
  const ByteView staged_bytes = staged_cell.bytes;
  auto staged_valid = page.ValidateCellImage(staged_bytes, std::nullopt);
  if (!staged_valid.has_value()) {
    return staged_valid;
  }

  struct TableLeafKey {
    std::int64_t value;
    ByteView encoded;
  };
  const auto table_leaf_key = [](ByteView cell) -> Result<TableLeafKey> {
    const auto payload = DecodeSqliteVarint(cell);
    if (!payload.has_value() || payload->bytes_consumed.value() >= cell.size()) {
      return std::unexpected(Corruption("quick balance table payload header is invalid"));
    }
    const ByteView rowid_bytes = cell.subspan(payload->bytes_consumed.value());
    const auto rowid = DecodeSqliteVarint(rowid_bytes);
    if (!rowid.has_value()) {
      return std::unexpected(Corruption("quick balance table rowid is truncated"));
    }
    return TableLeafKey{
        .value = std::bit_cast<std::int64_t>(rowid->value),
        .encoded = rowid_bytes.first(rowid->bytes_consumed.value()),
    };
  };
  auto old_key = table_leaf_key(last_bytes);
  if (!old_key.has_value()) {
    return std::unexpected(std::move(old_key.error()));
  }
  auto new_key = table_leaf_key(staged_bytes);
  if (!new_key.has_value()) {
    return std::unexpected(std::move(new_key.error()));
  }
  if (new_key->value <= old_key->value) {
    return std::unexpected(Corruption("quick balance overflow cell is not the largest table key"));
  }

  const MutableByteView divider = workspace.cell_scratch_with_prefix();
  if (divider.size() < sizeof(std::uint32_t) + old_key->encoded.size()) {
    return std::unexpected(Misuse("quick balance divider scratch is too small"));
  }

  MutationPageOwner& owner = *page.owner_;
  const std::uint64_t checkpoint = owner.mutation_sequence();
  const auto fail = [&owner, checkpoint](Error error) -> Status {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  auto allocated = AllocateBtreePage(owner, page.geometry_);
  if (!allocated.has_value()) {
    return fail(std::move(allocated.error()));
  }
  const TemporaryOwnedPage new_page_lease{owner, allocated->page_number, true};
  auto new_page = MutableBtreePage::Initialize(owner, allocated->owner_slot, page.geometry_,
                                               BtreePageType::LeafTable);
  if (!new_page.has_value()) {
    return fail(std::move(new_page.error()));
  }
  auto placed = new_page->InsertCell(0U, staged_bytes, std::nullopt, {}, workspace);
  if (!placed.has_value()) {
    return fail(std::move(placed.error()));
  }

  Store32(divider, 0U, page.page_number_.value());
  std::ranges::copy(old_key->encoded,
                    divider.begin() + static_cast<std::ptrdiff_t>(sizeof(std::uint32_t)));
  const ByteView divider_cell =
      ByteView{divider}.first(sizeof(std::uint32_t) + old_key->encoded.size());
  auto inserted =
      parent.InsertCell(parent.cell_count_, divider_cell, page.page_number_, divider, workspace);
  auto rightmost = parent.SetRightmostChild(allocated->page_number);
  if (!inserted.has_value()) {
    return fail(std::move(inserted.error()));
  }
  if (!rightmost.has_value()) {
    return fail(std::move(rightmost.error()));
  }
  if (IsAutoVacuumActive(owner)) {
    auto new_bytes = new_page->Bytes();
    if (!new_bytes.has_value()) {
      return fail(std::move(new_bytes.error()));
    }
    if (auto pm =
            UpdatePageOwnedPointerMaps(owner, page.geometry_, allocated->page_number, *new_bytes);
        !pm.has_value()) {
      return fail(std::move(pm.error()));
    }
  }
  return {};
}

Status MutableBtreePage::BalanceNonroot(MutableBtreePage& parent, MutableBtreePage& page,
                                        std::size_t parent_child_index,
                                        MutableByteView parent_overflow,
                                        BtreeWriteWorkspace& workspace, bool parent_is_root,
                                        bool bulk_load) {
  constexpr std::size_t kNeighborCount = 1U;
  constexpr std::size_t kMaximumOldPages = kNeighborCount * 2U + 1U;
  constexpr std::size_t kMaximumNewPages = kMaximumOldPages + 2U;
  constexpr PageNumber kBulkNearbyPage{1};

  if (parent.owner_ == nullptr || page.owner_ == nullptr) {
    return std::unexpected(Misuse("non-root balance requires live mutable B-tree pages"));
  }
  if (parent.owner_ != page.owner_ || parent.owner_slot_ == page.owner_slot_ ||
      parent.geometry_.page_size() != page.geometry_.page_size() ||
      parent.geometry_.usable_size() != page.geometry_.usable_size()) {
    return std::unexpected(Misuse("non-root balance pages do not share one mutation owner"));
  }
  if (parent.is_leaf() || parent.type_ != (page.is_table() ? BtreePageType::InteriorTable
                                                           : BtreePageType::InteriorIndex)) {
    return std::unexpected(Misuse("non-root balance parent and child page kinds do not match"));
  }
  if (parent_overflow.size() != parent.geometry_.page_size().value()) {
    return std::unexpected(Misuse("non-root balance parent overflow storage has the wrong size"));
  }

  const std::size_t parent_cell_count = parent.cell_count_ + parent.staged_count_;
  if (parent_child_index > parent_cell_count) {
    return std::unexpected(Misuse("non-root balance child index is out of range"));
  }
  if (parent.staged_count_ > 1U) {
    return std::unexpected(Corruption("non-root balance parent has too many staged cells"));
  }
  if (parent.staged_count_ == 1U) {
    const std::optional<StagedCell>& staged = parent.staged_cells_[0];
    if (!staged.has_value() || staged->index != parent_child_index) {
      return std::unexpected(
          Corruption("non-root balance parent staged cell is at the wrong index"));
    }
  }

  auto parent_bytes = parent.Bytes();
  auto page_bytes = page.Bytes();
  if (!parent_bytes.has_value()) {
    return std::unexpected(std::move(parent_bytes.error()));
  }
  if (!page_bytes.has_value()) {
    return std::unexpected(std::move(page_bytes.error()));
  }
  const std::less<> before;
  const auto overlaps = [&before](ByteView left, ByteView right) noexcept {
    return !left.empty() && !right.empty() &&
           before(left.data(), right.data() + static_cast<std::ptrdiff_t>(right.size())) &&
           before(right.data(), left.data() + static_cast<std::ptrdiff_t>(left.size()));
  };
  if (overlaps(ByteView{parent_overflow}, *parent_bytes) ||
      overlaps(ByteView{parent_overflow}, *page_bytes)) {
    return std::unexpected(
        Misuse("non-root balance parent overflow storage aliases a balanced page"));
  }
  for (std::size_t index = 0U; index < parent.staged_count_; ++index) {
    const std::optional<StagedCell>& staged = parent.staged_cells_[index];
    if (!staged.has_value()) {
      return std::unexpected(Corruption("non-root balance parent staged state is inconsistent"));
    }
    if (overlaps(ByteView{parent_overflow}, staged->bytes)) {
      return std::unexpected(
          Misuse("non-root balance parent overflow storage aliases a staged divider"));
    }
  }
  for (std::size_t index = 0U; index < page.staged_count_; ++index) {
    const std::optional<StagedCell>& staged = page.staged_cells_[index];
    if (!staged.has_value()) {
      return std::unexpected(Corruption("non-root balance child staged state is inconsistent"));
    }
    if (overlaps(ByteView{parent_overflow}, staged->bytes)) {
      return std::unexpected(
          Misuse("non-root balance parent overflow storage aliases a staged child cell"));
    }
  }

  auto parent_view = BtreePageView::Parse(*parent_bytes, parent.page_number_, parent.geometry_);
  if (!parent_view.has_value()) {
    return std::unexpected(std::move(parent_view.error()));
  }

  const auto child_at = [&parent, &parent_view,
                         parent_cell_count](std::size_t child_index) -> Result<PageNumber> {
    if (child_index > parent_cell_count) {
      return std::unexpected(Misuse("non-root balance child slot is out of range"));
    }
    PageNumber child;
    if (child_index == parent_cell_count) {
      child = parent_view->rightmost_child().value_or(PageNumber{});
    } else {
      auto cell = parent.LogicalCell(child_index);
      if (!cell.has_value()) {
        return std::unexpected(std::move(cell.error()));
      }
      if (cell->size() < sizeof(std::uint32_t)) {
        return std::unexpected(Corruption("non-root balance parent divider is truncated"));
      }
      child = PageNumber{Load32(*cell, 0U)};
    }
    if (!IsValidPageReference(child, parent.geometry_) || child == parent.page_number_) {
      return std::unexpected(Corruption("non-root balance parent has an invalid child"));
    }
    return child;
  };

  auto current_child = child_at(parent_child_index);
  if (!current_child.has_value()) {
    return std::unexpected(std::move(current_child.error()));
  }
  if (*current_child != page.page_number_) {
    return std::unexpected(Corruption("non-root balance page is not the selected parent child"));
  }

  // SQLite's bulk hint selects two siblings instead of the ordinary three.
  std::size_t first_divider = 0U;
  std::size_t old_page_count = 0U;
  if (parent_cell_count < 2U) {
    old_page_count = parent_cell_count + 1U;
  } else {
    if (parent_child_index == 0U) {
      first_divider = 0U;
    } else if (parent_child_index == parent_cell_count) {
      first_divider = parent_cell_count - 2U + static_cast<std::size_t>(bulk_load);
    } else {
      first_divider = parent_child_index - 1U;
    }
    old_page_count = kMaximumOldPages - static_cast<std::size_t>(bulk_load);
  }
  if (old_page_count == 0U || old_page_count > kMaximumOldPages ||
      parent_child_index < first_divider || parent_child_index >= first_divider + old_page_count) {
    return std::unexpected(Corruption("non-root balance sibling selection is inconsistent"));
  }

  MutationPageOwner& owner = *parent.owner_;
  const std::uint64_t checkpoint = owner.mutation_sequence();
  const auto fail = [&owner, checkpoint](Error error) -> Status {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };

  class TemporarySlots final {
   public:
    explicit TemporarySlots(MutationPageOwner& owner) noexcept : owner_(&owner) {}
    TemporarySlots(const TemporarySlots&) = delete;
    TemporarySlots& operator=(const TemporarySlots&) = delete;
    ~TemporarySlots() {
      for (std::size_t index = count_; index > 0U; --index) {
        const std::size_t slot = slots_[index - 1U];
        if (owner_->Frame(slot).has_value()) {
          owner_->Release(slot);
        }
      }
    }

    [[nodiscard]] Status Add(std::size_t slot) {
      if (count_ >= slots_.size()) {
        return std::unexpected(
            TooLarge("non-root balance exceeded its temporary page ownership bound"));
      }
      slots_[count_++] = slot;
      return {};
    }

   private:
    MutationPageOwner* owner_;
    std::array<std::size_t, kMaximumNewPages> slots_{};
    std::size_t count_ = 0U;
  };
  TemporarySlots temporary_slots{owner};

  // Copy dividers before dropLogicalCell() reuses their first four bytes as
  // freeblock metadata. The caller buffer also retains any new parent overflow.
  std::array<std::size_t, kMaximumOldPages - 1U> divider_offsets{};
  std::array<std::size_t, kMaximumOldPages - 1U> divider_sizes{};
  std::size_t copied_divider_bytes = 0U;
  for (std::size_t index = 0U; index + 1U < old_page_count; ++index) {
    auto divider = parent.LogicalCell(first_divider + index);
    if (!divider.has_value()) {
      return fail(std::move(divider.error()));
    }
    if (divider->size() < sizeof(std::uint32_t) ||
        divider->size() > parent_overflow.size() - copied_divider_bytes) {
      return fail(Corruption("non-root balance divider copies exceed one page"));
    }
    divider_offsets[index] = copied_divider_bytes;
    divider_sizes[index] = divider->size();
    std::memmove(parent_overflow.data() + static_cast<std::ptrdiff_t>(copied_divider_bytes),
                 divider->data(), divider->size());
    copied_divider_bytes += divider->size();
  }

  std::array<PageNumber, kMaximumOldPages> old_page_numbers{};
  std::array<std::size_t, kMaximumOldPages> old_slots{};
  std::array<bool, kMaximumOldPages> old_is_current{};
  std::array<std::optional<BtreePageView>, kMaximumOldPages> old_views{};
  std::array<std::size_t, kMaximumOldPages> old_free_bytes{};
  std::size_t current_old_index = old_page_count;
  for (std::size_t index = old_page_count; index > 0U; --index) {
    const std::size_t old_index = index - 1U;
    auto child = child_at(first_divider + old_index);
    if (!child.has_value()) {
      return fail(std::move(child.error()));
    }
    old_page_numbers[old_index] = *child;
    if (*child == page.page_number_) {
      if (current_old_index != old_page_count) {
        return fail(Corruption("non-root balance selected the current page more than once"));
      }
      current_old_index = old_index;
      old_slots[old_index] = page.owner_slot_;
      old_is_current[old_index] = true;
    } else {
      if (owner.Find(*child).has_value()) {
        return fail(Corruption("non-root balance sibling aliases another mutation page"));
      }
      auto acquired = owner.AcquireRead(*child);
      if (!acquired.has_value()) {
        return fail(std::move(acquired.error()));
      }
      auto retained = temporary_slots.Add(*acquired);
      if (!retained.has_value()) {
        owner.Release(*acquired);
        return fail(std::move(retained.error()));
      }
      old_slots[old_index] = *acquired;
    }

    auto frame = owner.Frame(old_slots[old_index]);
    if (!frame.has_value()) {
      return fail(std::move(frame.error()));
    }
    std::optional<BtreePageView> view;
    std::optional<std::size_t> cached_free;
    if (!TryParseFrameHeaderCached(frame->get(), *child, parent.geometry_, view, &cached_free)) {
      auto parsed = BtreePageView::Parse(frame->get().bytes(), *child, parent.geometry_);
      if (!parsed.has_value()) {
        return fail(std::move(parsed.error()));
      }
      view.emplace(*parsed);
    }
    if (view->type() != page.type_ || child->value() == 1U) {
      return fail(Corruption("non-root balance siblings have inconsistent page kinds"));
    }
    if (cached_free.has_value()) {
      old_free_bytes[old_index] = *cached_free;
    } else if (view->first_freeblock() == 0U) {
      const std::size_t ptr_end = (view->is_leaf() ? 8U : 12U) + view->cell_count() * 2U;
      const std::size_t content_plus_frag =
          view->cell_content_offset().value() + view->fragmented_free_bytes().value();
      if (content_plus_frag > parent.geometry_.usable_size().value() ||
          content_plus_frag < ptr_end) {
        return fail(Corruption("B-tree free-space total is inconsistent"));
      }
      old_free_bytes[old_index] = content_plus_frag - ptr_end;
    } else {
      auto free_space = view->AnalyzeFreeSpace();
      if (!free_space.has_value()) {
        return fail(std::move(free_space.error()));
      }
      old_free_bytes[old_index] = free_space->total().value();
    }
    old_views[old_index] = *view;
  }
  if (current_old_index == old_page_count) {
    return fail(Corruption("non-root balance did not select the current page"));
  }

  std::optional<PageNumber> original_rightmost_child;
  if (!page.is_leaf()) {
    const std::optional<BtreePageView>& last_old_view = old_views[old_page_count - 1U];
    if (!last_old_view.has_value()) {
      return fail(Internal("non-root balance lost its final sibling view"));
    }
    original_rightmost_child = last_old_view->rightmost_child();
    if (!original_rightmost_child.has_value() ||
        !IsValidPageReference(*original_rightmost_child, page.geometry_)) {
      return fail(Corruption("non-root balance interior sibling has no rightmost child"));
    }
  }

  for (std::size_t index = old_page_count - 1U; index > 0U; --index) {
    auto dropped = parent.DropLogicalCell(first_divider + index - 1U);
    if (!dropped.has_value()) {
      return fail(std::move(dropped.error()));
    }
  }

  auto cells = CellArray::CreateFromWorkspace(page.geometry_, workspace);
  if (!cells.has_value()) {
    return fail(std::move(cells.error()));
  }
  const struct ReturnCellsGuard {
    CellArray& array;
    BtreeWriteWorkspace& ws;
    ~ReturnCellsGuard() { array.ReturnToWorkspace(ws); }
  } return_cells_guard{.array = *cells, .ws = workspace};
  const bool leaf_data = page.type_ == BtreePageType::LeafTable;
  const std::size_t leaf_correction = page.is_leaf() ? sizeof(std::uint32_t) : 0U;
  const std::size_t usable_space = page.geometry_.usable_size().value() - 12U + leaf_correction;
  const auto signed_usable_space = static_cast<std::int64_t>(usable_space);
  std::array<std::size_t, kMaximumNewPages> old_cell_ends{};
  std::array<std::size_t, kMaximumNewPages> new_cell_ends{};
  std::array<std::int64_t, kMaximumNewPages> new_sizes{};

  for (std::size_t index = 0U; index < old_page_count; ++index) {
    const std::optional<BtreePageView>& old_view = old_views[index];
    if (!old_view.has_value()) {
      return fail(Internal("non-root balance lost a sibling view"));
    }
    const std::size_t cells_before = cells->size();
    Status appended;
    if (old_is_current[index]) {
      appended = cells->AppendPage(page, *old_view);
    } else {
      auto frame = owner.Frame(old_slots[index]);
      if (!frame.has_value()) {
        return fail(std::move(frame.error()));
      }
      appended = cells->AppendPage(frame->get().bytes(), old_page_numbers[index], *old_view);
    }
    if (!appended.has_value()) {
      return fail(std::move(appended.error()));
    }
    const std::size_t logical_count =
        old_view->cell_count() + (old_is_current[index] ? page.staged_count_ : 0U);
    if (cells->size() - cells_before != logical_count) {
      return fail(Corruption("non-root balance assembled the wrong sibling cell count"));
    }
    old_cell_ends[index] = cells->size();
    new_cell_ends[index] = cells->size();
    if (old_free_bytes[index] > usable_space) {
      return fail(Corruption("non-root balance sibling free space exceeds its page"));
    }
    new_sizes[index] = static_cast<std::int64_t>(usable_space - old_free_bytes[index]);
    if (old_is_current[index]) {
      for (std::size_t staged_index = 0U; staged_index < page.staged_count_; ++staged_index) {
        const std::optional<StagedCell>& staged = page.staged_cells_[staged_index];
        if (!staged.has_value() ||
            staged->bytes.size() >
                static_cast<std::size_t>((std::numeric_limits<std::int64_t>::max)() - 2)) {
          return fail(Corruption("non-root balance staged cell size is inconsistent"));
        }
        new_sizes[index] += static_cast<std::int64_t>(staged->bytes.size() + 2U);
      }
    }

    if (index + 1U < old_page_count && !leaf_data) {
      const MutableByteView divider =
          parent_overflow.subspan(divider_offsets[index], divider_sizes[index]);
      if (page.is_leaf()) {
        if (divider.size() < sizeof(std::uint32_t)) {
          return fail(Corruption("non-root balance leaf divider is truncated"));
        }
        const std::size_t stripped_size = divider.size() - sizeof(std::uint32_t);
        const std::size_t leaf_size = std::max<std::size_t>(4U, stripped_size);
        Status copied;
        if (leaf_size == stripped_size) {
          copied = cells->AppendCopied(ByteView{divider}.subspan(sizeof(std::uint32_t)));
        } else {
          std::array<std::byte, 4> padded{};
          std::ranges::copy(ByteView{divider}.subspan(sizeof(std::uint32_t)), padded.begin());
          copied = cells->AppendCopied(padded);
        }
        if (!copied.has_value()) {
          return fail(std::move(copied.error()));
        }
      } else {
        const std::optional<PageNumber> rightmost = old_view->rightmost_child();
        if (!rightmost.has_value() || !IsValidPageReference(*rightmost, page.geometry_)) {
          return fail(Corruption("non-root balance interior sibling has no rightmost child"));
        }
        Store32(divider, 0U, rightmost->value());
        auto copied = cells->AppendCopied(ByteView{divider});
        if (!copied.has_value()) {
          return fail(std::move(copied.error()));
        }
      }
    }
  }

  const auto cell_cost = [&cells](std::size_t index) -> Result<std::size_t> {
    if (index >= cells->size()) {
      return std::unexpected(Corruption("non-root balance cell index is out of range"));
    }
    return static_cast<std::size_t>(cells->locator(index).size) + 2U;
  };

  // First reproduce SQLite's left-biased packing. Signed totals are required:
  // a page may temporarily lend more bytes than it originally contained.
  std::size_t new_page_count = old_page_count;
  for (std::size_t index = 0U; index < new_page_count; ++index) {
    while (new_sizes[index] > signed_usable_space) {
      if (new_cell_ends[index] == 0U) {
        return fail(Corruption("non-root balance cannot move a cell from an empty page"));
      }
      if (index + 1U >= new_page_count) {
        if (new_page_count >= kMaximumNewPages) {
          return fail(Corruption("non-root balance requires too many output pages"));
        }
        new_sizes[new_page_count] = 0;
        new_cell_ends[new_page_count] = cells->size();
        ++new_page_count;
      }
      auto removed = cell_cost(new_cell_ends[index] - 1U);
      if (!removed.has_value()) {
        return fail(std::move(removed.error()));
      }
      const auto removed_size = static_cast<std::int64_t>(*removed);
      if (removed_size > new_sizes[index]) {
        return fail(Corruption("non-root balance page size accounting underflows"));
      }
      new_sizes[index] -= removed_size;
      std::size_t transferred = *removed;
      if (!leaf_data) {
        if (new_cell_ends[index] < cells->size()) {
          auto divider = cell_cost(new_cell_ends[index]);
          if (!divider.has_value()) {
            return fail(std::move(divider.error()));
          }
          transferred = *divider;
        } else {
          transferred = 0U;
        }
      }
      new_sizes[index + 1U] += static_cast<std::int64_t>(transferred);
      --new_cell_ends[index];
    }

    while (new_cell_ends[index] < cells->size()) {
      auto added = cell_cost(new_cell_ends[index]);
      if (!added.has_value()) {
        return fail(std::move(added.error()));
      }
      const auto added_size = static_cast<std::int64_t>(*added);
      if (new_sizes[index] + added_size > signed_usable_space) {
        break;
      }
      new_sizes[index] += added_size;
      ++new_cell_ends[index];
      std::size_t transferred = *added;
      if (!leaf_data) {
        if (new_cell_ends[index] < cells->size()) {
          auto divider = cell_cost(new_cell_ends[index]);
          if (!divider.has_value()) {
            return fail(std::move(divider.error()));
          }
          transferred = *divider;
        } else {
          transferred = 0U;
        }
      }
      new_sizes[index + 1U] -= static_cast<std::int64_t>(transferred);
    }
    if (new_cell_ends[index] >= cells->size()) {
      new_page_count = index + 1U;
    } else if (new_cell_ends[index] <= (index == 0U ? 0U : new_cell_ends[index - 1U])) {
      return fail(Corruption("non-root balance produced an empty interior sibling"));
    }
  }

  // The right-to-left adjustment is mandatory; without it the final sibling
  // may be empty even though the initial packing fits.
  for (std::size_t index = new_page_count; index > 1U; --index) {
    const std::size_t right_index = index - 1U;
    std::int64_t right_size = new_sizes[right_index];
    std::int64_t left_size = new_sizes[right_index - 1U];
    if (new_cell_ends[right_index - 1U] == 0U) {
      return fail(Corruption("non-root balance left sibling has no boundary cell"));
    }
    std::ptrdiff_t rightmost_left =
        static_cast<std::ptrdiff_t>(new_cell_ends[right_index - 1U]) - 1;
    std::ptrdiff_t first_right =
        rightmost_left + 1 - static_cast<std::ptrdiff_t>(leaf_data ? 1U : 0U);
    while (rightmost_left >= 0 && first_right >= 0 &&
           static_cast<std::size_t>(first_right) < cells->size()) {
      auto rightmost_cost = cell_cost(static_cast<std::size_t>(rightmost_left));
      auto divider_cost = cell_cost(static_cast<std::size_t>(first_right));
      if (!rightmost_cost.has_value()) {
        return fail(std::move(rightmost_cost.error()));
      }
      if (!divider_cost.has_value()) {
        return fail(std::move(divider_cost.error()));
      }
      const auto rightmost_size = static_cast<std::int64_t>(*rightmost_cost - 2U);
      const auto divider_size = static_cast<std::int64_t>(*divider_cost - 2U);
      const std::int64_t left_reserve =
          rightmost_size + (right_index + 1U == new_page_count ? 0 : 2);
      if (right_size != 0 &&
          (bulk_load || right_size + divider_size + 2 > left_size - left_reserve)) {
        break;
      }
      right_size += divider_size + 2;
      left_size -= rightmost_size + 2;
      new_cell_ends[right_index - 1U] = static_cast<std::size_t>(rightmost_left);
      --rightmost_left;
      --first_right;
    }
    new_sizes[right_index] = right_size;
    new_sizes[right_index - 1U] = left_size;
    if (right_size < 0 || left_size < 0) {
      return fail(Corruption("non-root balance produced a negative page size"));
    }
    if (new_cell_ends[right_index - 1U] <=
        (right_index > 1U ? new_cell_ends[right_index - 2U] : 0U)) {
      return fail(Corruption("non-root balance right adjustment emptied a sibling"));
    }
  }

  if (new_cell_ends[0] == 0U &&
      !(parent.page_number_ == PageNumber{1} && parent_cell_count == 0U)) {
    return fail(Corruption("non-root balance produced an empty first sibling"));
  }

  // Reuse old pages first, allocate only the surplus, then assign ascending
  // page numbers through Pager's allocation-free permutation seam.
  std::array<std::size_t, kMaximumNewPages> new_slots{};
  for (std::size_t index = 0U; index < new_page_count; ++index) {
    if (index < old_page_count) {
      new_slots[index] = old_slots[index];
      auto promoted = owner.Promote(new_slots[index]);
      if (!promoted.has_value()) {
        return fail(std::move(promoted.error()));
      }
    } else {
      auto allocated = AllocateBtreePage(owner, page.geometry_,
                                         bulk_load ? std::optional{kBulkNearbyPage} : std::nullopt);
      if (!allocated.has_value()) {
        return fail(std::move(allocated.error()));
      }
      auto retained = temporary_slots.Add(allocated->owner_slot);
      if (!retained.has_value()) {
        owner.Release(allocated->owner_slot);
        return fail(std::move(retained.error()));
      }
      new_slots[index] = allocated->owner_slot;
      old_cell_ends[index] = cells->size();
    }
  }

  std::array<PageNumber, kMaximumNewPages> sorted_page_numbers{};
  std::array<MutationPageRekey, kMaximumNewPages> rekeys{};
  for (std::size_t index = 0U; index < new_page_count; ++index) {
    auto frame = owner.Frame(new_slots[index]);
    if (!frame.has_value()) {
      return fail(std::move(frame.error()));
    }
    sorted_page_numbers[index] = frame->get().page_number();
  }
  std::ranges::sort(std::span{sorted_page_numbers}.first(new_page_count));
  for (std::size_t index = 0U; index < new_page_count; ++index) {
    rekeys[index] = MutationPageRekey{
        .owner_slot = new_slots[index],
        .final_page = sorted_page_numbers[index],
    };
  }
  auto permuted = owner.PermutePageNumbers(std::span{rekeys}.first(new_page_count));
  if (!permuted.has_value()) {
    return fail(std::move(permuted.error()));
  }
  auto current_frame = owner.Frame(page.owner_slot_);
  if (!current_frame.has_value()) {
    return fail(std::move(current_frame.error()));
  }
  page.page_number_ = current_frame->get().page_number();

  std::array<std::optional<MutableBtreePage>, kMaximumNewPages> page_storage{};
  std::array<MutableBtreePage*, kMaximumNewPages> new_pages{};
  for (std::size_t index = 0U; index < new_page_count; ++index) {
    if (new_slots[index] == page.owner_slot_) {
      new_pages[index] = &page;
      continue;
    }
    Result<MutableBtreePage> opened =
        (index < old_page_count && old_views[index].has_value())
            ? MutableBtreePage::OpenParsed(owner, new_slots[index], page.geometry_,
                                           *old_views[index], old_free_bytes[index])
            : (index < old_page_count
                   ? MutableBtreePage::Open(owner, new_slots[index], page.geometry_)
                   : MutableBtreePage::Initialize(owner, new_slots[index], page.geometry_,
                                                  page.type_));
    if (!opened.has_value()) {
      return fail(std::move(opened.error()));
    }
    MutableBtreePage& stored = page_storage[index].emplace(std::move(*opened));
    new_pages[index] = &stored;
  }

  auto linked = parent.SetChildAt(first_divider, new_pages[new_page_count - 1U]->page_number_);
  if (!linked.has_value()) {
    return fail(std::move(linked.error()));
  }
  if (original_rightmost_child.has_value()) {
    auto rightmost = new_pages[new_page_count - 1U]->SetRightmostChild(*original_rightmost_child);
    if (!rightmost.has_value()) {
      return fail(std::move(rightmost.error()));
    }
  }

  const auto table_leaf_rowid = [](ByteView cell) -> Result<std::uint64_t> {
    const auto payload = DecodeSqliteVarint(cell);
    if (!payload.has_value() || payload->bytes_consumed.value() >= cell.size()) {
      return std::unexpected(Corruption("non-root balance table leaf header is invalid"));
    }
    const ByteView encoded = cell.subspan(payload->bytes_consumed.value());
    const auto rowid = DecodeSqliteVarint(encoded);
    if (!rowid.has_value()) {
      return std::unexpected(Corruption("non-root balance table rowid is truncated"));
    }
    return rowid->value;
  };
  // Rebuild parent dividers before editing siblings, while every CellArray
  // source is still intact.
  std::size_t output_offset = 0U;
  for (std::size_t index = 0U; index + 1U < new_page_count; ++index) {
    const std::size_t boundary = new_cell_ends[index];
    if (boundary >= cells->size()) {
      return fail(Corruption("non-root balance divider index is out of range"));
    }
    ByteView divider;
    if (!page.is_leaf()) {
      auto boundary_cell = cells->Cell(boundary);
      if (!boundary_cell.has_value() || boundary_cell->size() < sizeof(std::uint32_t)) {
        return fail(boundary_cell.has_value()
                        ? Corruption("non-root balance interior divider is truncated")
                        : std::move(boundary_cell.error()));
      }
      const PageNumber right_child{Load32(*boundary_cell, 0U)};
      auto rightmost = new_pages[index]->SetRightmostChild(right_child);
      if (!rightmost.has_value()) {
        return fail(std::move(rightmost.error()));
      }
      divider = *boundary_cell;
    } else if (leaf_data) {
      if (boundary == 0U) {
        return fail(Corruption("non-root balance table divider has no left cell"));
      }
      auto boundary_cell = cells->Cell(boundary - 1U);
      if (!boundary_cell.has_value()) {
        return fail(std::move(boundary_cell.error()));
      }
      auto rowid = table_leaf_rowid(*boundary_cell);
      if (!rowid.has_value()) {
        return fail(std::move(rowid.error()));
      }
      std::array<std::byte, 9> encoded_rowid{};
      auto encoded = EncodeSqliteVarint(*rowid, MutableByteView{encoded_rowid});
      if (!encoded.has_value()) {
        return fail(Internal("non-root balance table rowid could not be encoded"));
      }
      const std::size_t divider_size = sizeof(std::uint32_t) + encoded->value();
      if (divider_size > parent_overflow.size() - output_offset) {
        return fail(Corruption("non-root balance parent dividers exceed one page"));
      }
      const MutableByteView output = parent_overflow.subspan(output_offset, divider_size);
      Store32(output, 0U, new_pages[index]->page_number_.value());
      std::ranges::copy(std::span{encoded_rowid}.first(encoded->value()),
                        output.begin() + static_cast<std::ptrdiff_t>(sizeof(std::uint32_t)));
      divider = ByteView{output};
    } else {
      auto boundary_cell = cells->Cell(boundary);
      if (!boundary_cell.has_value()) {
        return fail(std::move(boundary_cell.error()));
      }
      auto unpadded_size = IndexLeafUnpaddedCellSize(*boundary_cell, page.geometry_);
      if (!unpadded_size.has_value()) {
        return fail(std::move(unpadded_size.error()));
      }
      const std::size_t divider_size = sizeof(std::uint32_t) + *unpadded_size;
      if (divider_size > parent_overflow.size() - output_offset) {
        return fail(Corruption("non-root balance parent dividers exceed one page"));
      }
      const MutableByteView output = parent_overflow.subspan(output_offset, divider_size);
      Store32(output, 0U, new_pages[index]->page_number_.value());
      std::ranges::copy(boundary_cell->first(*unpadded_size),
                        output.begin() + static_cast<std::ptrdiff_t>(sizeof(std::uint32_t)));
      divider = ByteView{output};
    }

    if (divider.size() > parent_overflow.size() - output_offset) {
      return fail(Corruption("non-root balance parent dividers exceed one page"));
    }
    const MutableByteView staged_copy = parent_overflow.subspan(output_offset, divider.size());
    auto inserted = parent.InsertCell(first_divider + index, divider,
                                      new_pages[index]->page_number_, staged_copy, workspace);
    if (!inserted.has_value()) {
      return fail(std::move(inserted.error()));
    }
    output_offset += divider.size();
  }

  // SQLite's down-then-up pass avoids overwriting a page that still supplies
  // cells to a neighbor.
  std::array<bool, kMaximumNewPages> edited{};
  const auto signed_page_count = static_cast<std::ptrdiff_t>(new_page_count);
  for (std::ptrdiff_t pass = 1 - signed_page_count; pass < signed_page_count; ++pass) {
    const auto page_index = static_cast<std::size_t>(pass < 0 ? -pass : pass);
    if (edited[page_index]) {
      continue;
    }
    const bool left_dependency_satisfied =
        page_index == 0U || old_cell_ends[page_index - 1U] >= new_cell_ends[page_index - 1U] ||
        edited[page_index - 1U];
    if (pass < 0 && !left_dependency_satisfied) {
      continue;
    }
    const bool right_dependency_satisfied =
        new_cell_ends[page_index] >= old_cell_ends[page_index] ||
        (page_index + 1U < new_page_count && edited[page_index + 1U]);
    if (!left_dependency_satisfied || !right_dependency_satisfied) {
      return fail(Corruption("non-root balance page edit dependency is inconsistent"));
    }

    const std::size_t old_first =
        page_index == 0U
            ? 0U
            : (page_index < old_page_count ? old_cell_ends[page_index - 1U] + (leaf_data ? 0U : 1U)
                                           : cells->size());
    const std::size_t new_first =
        page_index == 0U ? 0U : new_cell_ends[page_index - 1U] + (leaf_data ? 0U : 1U);
    if (new_cell_ends[page_index] < new_first) {
      return fail(Corruption("non-root balance page cell range is inverted"));
    }
    const std::size_t count = new_cell_ends[page_index] - new_first;
    auto edited_page =
        new_pages[page_index]->EditImpl(*cells, old_first, new_first, count, workspace, true);
    if (!edited_page.has_value()) {
      return fail(std::move(edited_page.error()));
    }
    edited[page_index] = true;
  }
  for (std::size_t index = 0U; index < new_page_count; ++index) {
    if (!edited[index]) {
      return fail(Corruption("non-root balance did not edit every output page"));
    }
  }

  // balance-shallower: defragment before copying because page 1 has a
  // 100-byte database-header prefix that ordinary child pages do not.
  bool balanced_shallower = false;
  if (parent_is_root && parent.cell_count_ + parent.staged_count_ == 0U &&
      parent.header_offset_ <= new_pages[0]->free_bytes_) {
    if (new_page_count != 1U) {
      return fail(Corruption("non-root balance empty root has multiple children"));
    }
    auto defragmented = new_pages[0]->Defragment(0U, workspace);
    if (!defragmented.has_value()) {
      return fail(std::move(defragmented.error()));
    }
    auto child_bytes = new_pages[0]->Bytes();
    auto target_bytes = parent.Bytes();
    if (!child_bytes.has_value()) {
      return fail(std::move(child_bytes.error()));
    }
    if (!target_bytes.has_value()) {
      return fail(std::move(target_bytes.error()));
    }
    std::size_t content = Load16(*child_bytes, new_pages[0]->header_offset_ + 5U);
    if (content == 0U && parent.geometry_.usable_size().value() == 65536U) {
      content = 65536U;
    }
    const std::size_t prefix = new_pages[0]->cell_pointer_offset_ + new_pages[0]->cell_count_ * 2U;
    if (content > parent.geometry_.usable_size().value() || prefix > content ||
        parent.header_offset_ > parent.geometry_.usable_size().value() - prefix) {
      return fail(Corruption("non-root balance child cannot be copied into the root"));
    }
    owner.NoteMutation();
    std::memmove(target_bytes->data() + static_cast<std::ptrdiff_t>(content),
                 child_bytes->data() + static_cast<std::ptrdiff_t>(content),
                 parent.geometry_.usable_size().value() - content);
    std::memmove(target_bytes->data() + static_cast<std::ptrdiff_t>(parent.header_offset_),
                 child_bytes->data() + static_cast<std::ptrdiff_t>(new_pages[0]->header_offset_),
                 prefix);
    auto root_view = BtreePageView::Parse(*target_bytes, parent.page_number_, parent.geometry_);
    if (!root_view.has_value()) {
      return fail(std::move(root_view.error()));
    }
    auto root_free = root_view->AnalyzeFreeSpace();
    if (!root_free.has_value()) {
      return fail(std::move(root_free.error()));
    }
    parent.type_ = root_view->type();
    parent.cell_pointer_offset_ = parent.header_offset_ + (root_view->is_leaf() ? 8U : 12U);
    parent.cell_count_ = root_view->cell_count();
    parent.free_bytes_ = root_free->total().value();
    parent.ClearStagedCells();
    if (IsAutoVacuumActive(owner)) {
      if (auto pm = UpdatePageOwnedPointerMaps(owner, parent.geometry_, parent.page_number_,
                                               *target_bytes);
          !pm.has_value()) {
        return fail(std::move(pm.error()));
      }
    }
    auto freed = FreeBtreePage(owner, parent.geometry_, new_pages[0]->page_number_);
    if (!freed.has_value()) {
      return fail(std::move(freed.error()));
    }
    balanced_shallower = true;
  } else if (IsAutoVacuumActive(owner)) {
    for (std::size_t index = 0U; index < new_page_count; ++index) {
      if (auto pm = PutPointerMapEntry(owner, parent.geometry_, new_pages[index]->page_number_,
                                       PointerMapType::BtreeChild, parent.page_number_);
          !pm.has_value()) {
        return fail(std::move(pm.error()));
      }
      auto np_bytes = new_pages[index]->Bytes();
      if (!np_bytes.has_value()) {
        return fail(std::move(np_bytes.error()));
      }
      if (auto pm = UpdatePageOwnedPointerMaps(owner, parent.geometry_,
                                               new_pages[index]->page_number_, *np_bytes);
          !pm.has_value()) {
        return fail(std::move(pm.error()));
      }
    }
    if (parent.type_ != BtreePageType::InteriorTable) {
      auto p_bytes = parent.Bytes();
      if (!p_bytes.has_value()) {
        return fail(std::move(p_bytes.error()));
      }
      if (auto pm =
              UpdatePageOwnedPointerMaps(owner, parent.geometry_, parent.page_number_, *p_bytes);
          !pm.has_value()) {
        return fail(std::move(pm.error()));
      }
    }
  }

  if (balanced_shallower) {
    if (parent.is_leaf()) {
      if (const auto root_frame = owner.Frame(parent.owner_slot_); root_frame.has_value()) {
        const ByteView rb = root_frame->get().bytes();
        const std::size_t rhdr = parent.header_offset_;
        std::size_t rcontent = Load16(rb, rhdr + 5U);
        if (rcontent == 0U && parent.geometry_.usable_size().value() == 65536U) {
          rcontent = 65536U;
        }
        UpdateLeafHeaderHint(root_frame->get(), parent.page_number_, parent.geometry_, parent.type_,
                             rhdr, parent.cell_count_, rcontent, Load16(rb, rhdr + 1U),
                             std::to_integer<std::uint8_t>(rb[rhdr + 7U]), parent.free_bytes_);
      }
    }
  } else if (page.is_leaf()) {
    for (std::size_t index = 0U; index < new_page_count; ++index) {
      const MutableBtreePage& edited_leaf = *new_pages[index];
      if (const auto leaf_frame = owner.Frame(edited_leaf.owner_slot_); leaf_frame.has_value()) {
        const ByteView lb = leaf_frame->get().bytes();
        const std::size_t lhdr = edited_leaf.header_offset_;
        std::size_t lcontent = Load16(lb, lhdr + 5U);
        if (lcontent == 0U && edited_leaf.geometry_.usable_size().value() == 65536U) {
          lcontent = 65536U;
        }
        UpdateLeafHeaderHint(leaf_frame->get(), edited_leaf.page_number_, edited_leaf.geometry_,
                             edited_leaf.type_, lhdr, edited_leaf.cell_count_, lcontent,
                             Load16(lb, lhdr + 1U), std::to_integer<std::uint8_t>(lb[lhdr + 7U]),
                             edited_leaf.free_bytes_);
      }
    }
  }

  for (std::size_t index = new_page_count; index < old_page_count; ++index) {
    auto frame = owner.Frame(old_slots[index]);
    if (!frame.has_value()) {
      return fail(std::move(frame.error()));
    }
    auto freed = FreeBtreePage(owner, parent.geometry_, frame->get().page_number());
    if (!freed.has_value()) {
      return fail(std::move(freed.error()));
    }
    if (old_is_current[index]) {
      page.ClearStagedCells();
    }
  }
  return {};
}

Result<MutableBtreePage> MutableBtreePage::BalanceDeeper(MutableBtreePage& root) {
  if (root.owner_ == nullptr) {
    return std::unexpected(Misuse("root deepening requires a live mutable B-tree page"));
  }
  if (root.staged_count_ == 0U) {
    return std::unexpected(Misuse("root deepening requires staged overflow cells"));
  }
  auto root_bytes = root.Bytes();
  if (!root_bytes.has_value()) {
    return std::unexpected(std::move(root_bytes.error()));
  }
  auto root_view = BtreePageView::Parse(*root_bytes, root.page_number_, root.geometry_);
  if (!root_view.has_value()) {
    return std::unexpected(std::move(root_view.error()));
  }
  auto root_free = root_view->AnalyzeFreeSpace();
  if (!root_free.has_value()) {
    return std::unexpected(std::move(root_free.error()));
  }

  std::optional<std::size_t> previous_staged_index;
  for (std::size_t index = 0U; index < root.staged_count_; ++index) {
    const StagedCell staged = root.staged_cells_[index].value_or(
        StagedCell{.index = 0U, .bytes = {}, .writable_bytes = {}});
    if (staged.bytes.empty() || staged.index > root.cell_count_ + index ||
        (previous_staged_index.has_value() && staged.index != *previous_staged_index + 1U)) {
      return std::unexpected(Corruption("root staged-cell state is inconsistent"));
    }
    std::optional<PageNumber> left_child;
    if (!root.is_leaf()) {
      if (staged.bytes.size() < sizeof(std::uint32_t)) {
        return std::unexpected(Corruption("root staged interior cell is truncated"));
      }
      left_child = PageNumber{Load32(staged.bytes, 0U)};
    }
    auto valid = root.ValidateCellImage(staged.bytes, left_child);
    if (!valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
    const std::less<> before;
    const bool overlaps_root =
        before(staged.bytes.data(), root_bytes->data() + root_bytes->size()) &&
        before(root_bytes->data(), staged.bytes.data() + staged.bytes.size());
    if (overlaps_root) {
      return std::unexpected(Corruption("root staged cell aliases bytes overwritten by deepening"));
    }
    previous_staged_index = staged.index;
  }

  std::size_t content = Load16(*root_bytes, root.header_offset_ + 5U);
  if (content == 0U && root.geometry_.usable_size().value() == 65536U) {
    content = 65536U;
  }
  const std::size_t copied_prefix_size = root.cell_pointer_offset_ + root.cell_count_ * 2U;
  if (content > root.geometry_.usable_size().value() || copied_prefix_size > content ||
      root.header_offset_ > root.geometry_.usable_size().value() - copied_prefix_size) {
    return std::unexpected(Corruption("root node cannot be copied into an ordinary child page"));
  }

  BtreePageType replacement_type = root.type_;
  if (replacement_type == BtreePageType::LeafIndex) {
    replacement_type = BtreePageType::InteriorIndex;
  } else if (replacement_type == BtreePageType::LeafTable) {
    replacement_type = BtreePageType::InteriorTable;
  }

  MutationPageOwner& owner = *root.owner_;
  const std::uint64_t checkpoint = owner.mutation_sequence();
  const auto fail = [&owner, checkpoint](Error error) -> Result<MutableBtreePage> {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  auto allocated = AllocateBtreePage(owner, root.geometry_);
  if (!allocated.has_value()) {
    return fail(std::move(allocated.error()));
  }
  TemporaryOwnedPage child_lease{owner, allocated->page_number, true};
  root_bytes = root.Bytes();
  if (!root_bytes.has_value()) {
    return fail(std::move(root_bytes.error()));
  }
  auto child_bytes = owner.MutableBytes(allocated->owner_slot);
  if (!child_bytes.has_value()) {
    return fail(std::move(child_bytes.error()));
  }

  owner.NoteMutation();
  std::memmove(child_bytes->data() + static_cast<std::ptrdiff_t>(content),
               root_bytes->data() + static_cast<std::ptrdiff_t>(content),
               root.geometry_.usable_size().value() - content);
  std::memmove(child_bytes->data(),
               root_bytes->data() + static_cast<std::ptrdiff_t>(root.header_offset_),
               copied_prefix_size);
  auto child_view = BtreePageView::Parse(*child_bytes, allocated->page_number, root.geometry_);
  if (!child_view.has_value()) {
    return fail(std::move(child_view.error()));
  }
  auto child_free = child_view->AnalyzeFreeSpace();
  if (!child_free.has_value()) {
    return fail(std::move(child_free.error()));
  }
  if (child_view->type() != root.type_ || child_view->cell_count() != root.cell_count_) {
    return fail(Corruption("deepened child does not match the copied root node"));
  }

  MutableBtreePage child{
      owner,
      allocated->owner_slot,
      root.geometry_,
      allocated->page_number,
      root.type_,
      Metadata{
          .header_offset = 0U,
          .cell_pointer_offset = child_view->is_leaf() ? 8U : 12U,
          .cell_count = child_view->cell_count(),
          .free_bytes = child_free->total().value(),
      },
  };
  child.staged_cells_ = root.staged_cells_;
  child.staged_count_ = root.staged_count_;

  auto zeroed = root.Zero(replacement_type);
  if (!zeroed.has_value()) {
    return fail(std::move(zeroed.error()));
  }
  auto rightmost = root.SetRightmostChild(allocated->page_number);
  if (!rightmost.has_value()) {
    return fail(std::move(rightmost.error()));
  }
  if (IsAutoVacuumActive(owner)) {
    if (auto pm =
            UpdatePageOwnedPointerMaps(owner, root.geometry_, allocated->page_number, *child_bytes);
        !pm.has_value()) {
      return fail(std::move(pm.error()));
    }
  }
  child_lease.Keep();
  return child;
}

Status MutableBtreePage::Edit(const CellArray& cells, std::size_t old_first, std::size_t new_first,
                              std::size_t count, BtreeWriteWorkspace& workspace) {
  return EditImpl(cells, old_first, new_first, count, workspace, false);
}

Status MutableBtreePage::EditImpl(const CellArray& cells, std::size_t old_first,
                                  std::size_t new_first, std::size_t count,
                                  BtreeWriteWorkspace& workspace, bool verified_cells) {
  if (cells.geometry_.page_size() != geometry_.page_size() ||
      cells.geometry_.usable_size() != geometry_.usable_size()) {
    return std::unexpected(Misuse("edited B-tree cells use different page geometry"));
  }
  const std::size_t old_count = cell_count_ + staged_count_;
  if (old_first > cells.size() || old_count > cells.size() - old_first ||
      new_first > cells.size() || count > cells.size() - new_first) {
    return std::unexpected(Misuse("edited B-tree cell range is invalid"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  const MutableByteView dst = *bytes;
  const MutableByteView page_copy = workspace.rebuild_scratch();
  if (page_copy.size() != dst.size()) {
    return std::unexpected(Misuse("B-tree rebuild scratch has the wrong size"));
  }
  if (!verified_cells) {
    std::memcpy(page_copy.data(), dst.data(), dst.size());
  }
  const ByteView target_copy{page_copy};
  const ByteView target{dst};

  if (!verified_cells) {
    auto original_page = BtreePageView::Parse(target_copy, page_number_, geometry_);
    if (!original_page.has_value()) {
      return std::unexpected(std::move(original_page.error()));
    }
    std::size_t persisted = 0U;
    std::size_t staged = 0U;
    for (std::size_t logical = 0U; logical < old_count; ++logical) {
      const std::size_t index = old_first + logical;
      auto listed = cells.Cell(index);
      if (!listed.has_value()) {
        return std::unexpected(std::move(listed.error()));
      }
      if (staged < staged_count_) {
        const std::optional<StagedCell>& candidate = staged_cells_[staged];
        if (!candidate.has_value()) {
          return std::unexpected(Corruption("staged B-tree cell state is inconsistent"));
        }
        if (candidate->index == logical) {
          if (cells.locator(index).flags != static_cast<std::uint8_t>(CellLocatorFlags::Staged) ||
              !std::ranges::equal(candidate->bytes, *listed)) {
            return std::unexpected(
                Corruption("CellArray staged cell does not match the edited page"));
          }
          ++staged;
          continue;
        }
        if (candidate->index < logical) {
          return std::unexpected(Corruption("staged B-tree cells are unordered"));
        }
      }
      if (persisted >= cell_count_) {
        return std::unexpected(Corruption("CellArray page range exceeds persisted page cells"));
      }
      auto expected_span = original_page->cell_span(persisted);
      auto listed_offset = cells.OffsetWithinTarget(index, target);
      if (!expected_span.has_value()) {
        return std::unexpected(std::move(expected_span.error()));
      }
      if (!listed_offset.has_value()) {
        return std::unexpected(std::move(listed_offset.error()));
      }
      if (!listed_offset->has_value() || **listed_offset != expected_span->offset.value() ||
          cells.locator(index).size != expected_span->encoded_size.value() ||
          cells.locator(index).flags != static_cast<std::uint8_t>(CellLocatorFlags::Borrowed)) {
        return std::unexpected(
            Corruption("CellArray persisted cell does not match the edited page"));
      }
      ++persisted;
    }
    if (persisted != cell_count_ || staged != staged_count_) {
      return std::unexpected(
          Corruption("CellArray does not contain the complete edited page range"));
    }
  }

  const std::size_t usable_size = geometry_.usable_size().value();
  const std::size_t pointer_end = cell_pointer_offset_ + count * 2U;
  std::size_t total_size = 0U;
  if (verified_cells) {
    for (std::size_t index = 0U; index < count; ++index) {
      const std::size_t cell_size = cells.locator(new_first + index).size;
      if (cell_size > usable_size - total_size) {
        return std::unexpected(Corruption("edited B-tree cells exceed the usable page"));
      }
      total_size += cell_size;
    }
  } else {
    for (std::size_t index = 0U; index < count; ++index) {
      auto resolved = cells.ResolveForTarget(new_first + index, target, target_copy);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      std::optional<PageNumber> left_child;
      if (!is_leaf()) {
        if (resolved->size() < sizeof(std::uint32_t)) {
          return std::unexpected(Corruption("edited interior B-tree cell is truncated"));
        }
        left_child = PageNumber{Load32(*resolved, 0U)};
      }
      auto valid = ValidateCellImage(*resolved, left_child);
      if (!valid.has_value()) {
        return valid;
      }
      if (resolved->size() > usable_size - total_size) {
        return std::unexpected(Corruption("edited B-tree cells exceed the usable page"));
      }
      total_size += resolved->size();
    }
  }
  if (pointer_end > usable_size || total_size > usable_size - pointer_end) {
    return std::unexpected(Corruption("edited B-tree cells do not fit on the page"));
  }

  const std::uint64_t checkpoint = owner_->mutation_sequence();
  const auto fail = [this, checkpoint](Error error) -> Status {
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  const auto rebuild = [this, &cells, new_first, count, old_count, dst, page_copy, target_copy,
                        verified_cells, total_size, &fail]() -> Status {
    if (verified_cells && old_count != 0U) {
      std::memcpy(page_copy.data(), dst.data(), dst.size());
    }
    auto rebuilt =
        RebuildFromSnapshot(cells, new_first, count, target_copy, verified_cells,
                            verified_cells ? std::optional<std::size_t>{total_size} : std::nullopt);
    if (!rebuilt.has_value()) {
      return fail(std::move(rebuilt.error()));
    }
    return {};
  };

  const std::size_t old_end = old_first + old_count;
  const std::size_t new_end = new_first + count;
  if (verified_cells && old_count > 0U) {
    const std::size_t prefix_freed = old_first < new_first ? (new_first - old_first) : 0U;
    const std::size_t suffix_freed = new_end < old_end ? (old_end - new_end) : 0U;
    // Avoid O(K^2) freeblock chain insertion & lookup when freeing scattered cells:
    // a single linear RebuildFromSnapshot is faster and leaves zero freeblocks/fragments.
    constexpr std::size_t kDirectRebuildFreedThreshold = 24U;
    if (prefix_freed + suffix_freed > kDirectRebuildFreedThreshold) {
      return rebuild();
    }
  }

  // Mirrors SQLite pageFreeArray(): batch adjacent target-resident cells
  // before returning their bytes to the page freeblock chain.
  const auto free_range = [this, &cells, dst, target, usable_size, verified_cells](
                              std::size_t first, std::size_t range_count) -> Result<std::size_t> {
    std::array<std::size_t, 10> starts{};
    std::array<std::size_t, 10> ends{};
    std::size_t pending = 0U;
    std::size_t freed = 0U;
    bool mutation_noted = false;
    const auto flush = [this, dst, &starts, &ends, &pending, &mutation_noted]() -> Status {
      if (pending == 0U) {
        return {};
      }
      if (!mutation_noted) {
        owner_->NoteMutation();
        mutation_noted = true;
      }
      for (std::size_t index = 0U; index < pending; ++index) {
        auto status = FreeSpaceInBytes(dst, starts[index], ends[index] - starts[index], false);
        if (!status.has_value()) {
          return status;
        }
      }
      pending = 0U;
      return {};
    };

    for (std::size_t index = first; index < first + range_count; ++index) {
      std::optional<std::size_t> offset;
      if (verified_cells) {
        offset = cells.OffsetWithinTargetVerified(index, target);
      } else {
        auto res = cells.OffsetWithinTarget(index, target);
        if (!res.has_value()) {
          return std::unexpected(std::move(res.error()));
        }
        offset = *res;
      }
      if (!offset.has_value()) {
        continue;
      }
      const std::size_t start = *offset;
      const std::size_t size = cells.locator(index).size;
      if (start < cell_pointer_offset_ || size > usable_size - start) {
        return std::unexpected(Corruption("edited B-tree cell range exceeds the target page"));
      }
      const std::size_t end = start + size;
      std::size_t adjacent = 0U;
      for (; adjacent < pending; ++adjacent) {
        if (starts[adjacent] == end) {
          starts[adjacent] = start;
          break;
        }
        if (ends[adjacent] == start) {
          ends[adjacent] = end;
          break;
        }
      }
      if (adjacent == pending) {
        if (pending == starts.size()) {
          auto flushed = flush();
          if (!flushed.has_value()) {
            return std::unexpected(std::move(flushed.error()));
          }
        }
        starts[pending] = start;
        ends[pending] = end;
        ++pending;
      }
      ++freed;
    }
    auto flushed = flush();
    if (!flushed.has_value()) {
      return std::unexpected(std::move(flushed.error()));
    }
    return freed;
  };

  // Mirrors SQLite pageInsertArray(). A false result selects rebuildPage()
  // after the in-place layout cannot accommodate the requested cells.
  const auto insert_range = [this, &cells, dst, target, target_copy, pointer_end, usable_size,
                             verified_cells](std::size_t pointer, std::size_t first,
                                             std::size_t range_count,
                                             std::size_t& content) -> Result<bool> {
    if (range_count == 0U) {
      return true;
    }
    owner_->NoteMutation();
    std::byte* const dst_data = dst.data();
    const bool has_freeblocks_initially = Load16(dst, header_offset_ + 1U) != 0U;
    if (verified_cells && !has_freeblocks_initially) {
      for (std::size_t index = 0U; index < range_count; ++index) {
        const ByteView cell = cells.ResolveVerifiedNonTarget(first + index);
        if (content < pointer_end || cell.size() > content - pointer_end) {
          return false;
        }
        content -= cell.size();
        std::memcpy(dst_data + static_cast<std::ptrdiff_t>(content), cell.data(), cell.size());
        Store16(dst, BigEndian16{.offset = pointer, .value = content});
        pointer += 2U;
      }
      return true;
    }
    for (std::size_t index = 0U; index < range_count; ++index) {
      ByteView cell{};
      if (verified_cells) {
        cell = cells.ResolveVerifiedNonTarget(first + index);
      } else {
        auto resolved = cells.ResolveForTarget(first + index, target, target_copy);
        if (!resolved.has_value()) {
          return std::unexpected(std::move(resolved.error()));
        }
        cell = *resolved;
      }
      std::optional<std::size_t> slot;
      if (has_freeblocks_initially && Load16(dst, header_offset_ + 1U) != 0U) {
        auto found = FindFreeblockInBytes(dst, cell.size(), false);
        if (!found.has_value()) {
          return std::unexpected(std::move(found.error()));
        }
        slot = *found;
      }
      if (slot.has_value() && *slot < pointer_end) {
        return std::unexpected(Corruption("edited B-tree freeblock overlaps the pointer array"));
      }
      if (!slot.has_value()) {
        if (content < pointer_end || cell.size() > content - pointer_end) {
          return false;
        }
        content -= cell.size();
        slot = content;
      }
      if (*slot > usable_size || cell.size() > usable_size - *slot || pointer > pointer_end ||
          2U > pointer_end - pointer) {
        return std::unexpected(Corruption("edited B-tree insertion range exceeds the page"));
      }
      std::memmove(dst_data + static_cast<std::ptrdiff_t>(*slot), cell.data(), cell.size());
      Store16(dst, BigEndian16{.offset = pointer, .value = *slot});
      pointer += 2U;
    }
    return true;
  };

  std::size_t stored_cells = cell_count_;
  if (old_first < new_first) {
    auto shifted = free_range(old_first, new_first - old_first);
    if (!shifted.has_value()) {
      return fail(std::move(shifted.error()));
    }
    if (*shifted > stored_cells) {
      return fail(Corruption("edited B-tree prefix exceeds stored cells"));
    }
    if (*shifted != 0U) {
      owner_->NoteMutation();
      std::memmove(dst.data() + static_cast<std::ptrdiff_t>(cell_pointer_offset_),
                   dst.data() + static_cast<std::ptrdiff_t>(cell_pointer_offset_ + *shifted * 2U),
                   (stored_cells - *shifted) * 2U);
      stored_cells -= *shifted;
    }
  }
  if (new_end < old_end) {
    auto tail = free_range(new_end, old_end - new_end);
    if (!tail.has_value()) {
      return fail(std::move(tail.error()));
    }
    if (*tail > stored_cells) {
      return fail(Corruption("edited B-tree suffix exceeds stored cells"));
    }
    stored_cells -= *tail;
  }

  std::size_t content = Load16(dst, header_offset_ + 5U);
  if (content == 0U && usable_size == 65536U) {
    content = 65536U;
  }
  if (content < pointer_end || content > usable_size) {
    return rebuild();
  }

  if (new_first < old_first) {
    const std::size_t add = std::min(count, old_first - new_first);
    if (stored_cells > count || add > count - stored_cells) {
      return fail(Corruption("edited B-tree prefix insertion is inconsistent"));
    }
    if (add != 0U) {
      owner_->NoteMutation();
      std::memmove(dst.data() + static_cast<std::ptrdiff_t>(cell_pointer_offset_ + add * 2U),
                   dst.data() + static_cast<std::ptrdiff_t>(cell_pointer_offset_),
                   stored_cells * 2U);
      auto inserted = insert_range(cell_pointer_offset_, new_first, add, content);
      if (!inserted.has_value()) {
        return fail(std::move(inserted.error()));
      }
      if (!*inserted) {
        return rebuild();
      }
      stored_cells += add;
    }
  }

  for (std::size_t index = 0U; index < staged_count_; ++index) {
    const std::optional<StagedCell>& staged_cell = staged_cells_[index];
    if (!staged_cell.has_value()) {
      return fail(Corruption("staged B-tree cell state is inconsistent"));
    }
    const std::size_t global = old_first + staged_cell->index;
    if (global < new_first || global >= new_end) {
      continue;
    }
    const std::size_t destination_index = global - new_first;
    if (destination_index > stored_cells || stored_cells >= count) {
      return fail(Corruption("staged B-tree cell destination is inconsistent"));
    }
    if (stored_cells > destination_index) {
      owner_->NoteMutation();
      std::memmove(
          dst.data() +
              static_cast<std::ptrdiff_t>(cell_pointer_offset_ + (destination_index + 1U) * 2U),
          dst.data() + static_cast<std::ptrdiff_t>(cell_pointer_offset_ + destination_index * 2U),
          (stored_cells - destination_index) * 2U);
    }
    auto inserted =
        insert_range(cell_pointer_offset_ + destination_index * 2U, global, 1U, content);
    if (!inserted.has_value()) {
      return fail(std::move(inserted.error()));
    }
    if (!*inserted) {
      return rebuild();
    }
    ++stored_cells;
  }

  if (stored_cells > count) {
    return fail(Corruption("edited B-tree page retained too many cells"));
  }
  auto appended = insert_range(cell_pointer_offset_ + stored_cells * 2U, new_first + stored_cells,
                               count - stored_cells, content);
  if (!appended.has_value()) {
    return fail(std::move(appended.error()));
  }
  if (!*appended) {
    return rebuild();
  }

  Store16(dst, BigEndian16{.offset = header_offset_ + 3U, .value = count});
  Store16(dst, BigEndian16{.offset = header_offset_ + 5U, .value = content});
  cell_count_ = count;
  free_bytes_ = usable_size - pointer_end - total_size;
  ClearStagedCells();
  return {};
}

void MutableBtreePage::ClearStagedCells() noexcept {
  if (owner_ == nullptr) {
    return;
  }
  staged_cells_.fill(std::nullopt);
  staged_count_ = 0;
}

bool MutableBtreePage::is_leaf() const noexcept {
  return type_ == BtreePageType::LeafIndex || type_ == BtreePageType::LeafTable;
}

bool MutableBtreePage::is_table() const noexcept {
  return type_ == BtreePageType::InteriorTable || type_ == BtreePageType::LeafTable;
}

std::optional<StagedCell> MutableBtreePage::staged_cell(std::size_t slot) const noexcept {
  return owner_ != nullptr && slot < staged_cells_.size() ? staged_cells_[slot] : std::nullopt;
}

MutableBtreePage::MutableBtreePage(MutationPageOwner& owner, std::size_t owner_slot,
                                   BtreePageGeometry geometry, PageNumber page_number,
                                   BtreePageType type, Metadata metadata) noexcept
    : owner_(&owner),
      owner_slot_(owner_slot),
      geometry_(geometry),
      page_number_(page_number),
      type_(type),
      header_offset_(metadata.header_offset),
      cell_pointer_offset_(metadata.cell_pointer_offset),
      cell_count_(metadata.cell_count),
      free_bytes_(metadata.free_bytes),
      staged_cells_(owner.pages_[owner_slot].staged_cells),
      staged_count_(owner.pages_[owner_slot].staged_count) {}

MutableBtreePage::MutableBtreePage(MutableBtreePage&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)),
      owner_slot_(other.owner_slot_),
      geometry_(other.geometry_),
      page_number_(other.page_number_),
      type_(other.type_),
      header_offset_(other.header_offset_),
      cell_pointer_offset_(other.cell_pointer_offset_),
      cell_count_(std::exchange(other.cell_count_, 0U)),
      free_bytes_(std::exchange(other.free_bytes_, 0U)),
      staged_cells_(other.staged_cells_),
      staged_count_(other.staged_count_) {}

Result<MutableByteView> MutableBtreePage::Bytes() {
  if (owner_ == nullptr) {
    return std::unexpected(Misuse("mutable B-tree page is moved from"));
  }
  return owner_->MutableBytes(owner_slot_);
}

Result<ByteView> MutableBtreePage::Bytes() const {
  if (owner_ == nullptr) {
    return std::unexpected(Misuse("mutable B-tree page is moved from"));
  }
  auto frame = owner_->Frame(owner_slot_);
  if (!frame.has_value()) {
    return std::unexpected(std::move(frame.error()));
  }
  return frame->get().bytes();
}

Result<ByteView> MutableBtreePage::LogicalCell(std::size_t index) const {
  if (index >= cell_count_ + staged_count_) {
    return std::unexpected(Misuse("logical B-tree cell index is out of range"));
  }
  std::size_t persisted_index = index;
  for (std::size_t staged_index = 0U; staged_index < staged_count_; ++staged_index) {
    const std::optional<StagedCell>& staged = staged_cells_[staged_index];
    if (!staged.has_value()) {
      return std::unexpected(Corruption("staged B-tree cell state is inconsistent"));
    }
    if (staged->index == index) {
      return staged->bytes;
    }
    if (staged->index < index) {
      if (persisted_index == 0U) {
        return std::unexpected(Corruption("staged B-tree cell indexes are inconsistent"));
      }
      --persisted_index;
    }
  }
  if (persisted_index >= cell_count_) {
    return std::unexpected(Corruption("logical B-tree cell does not map to persisted storage"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  auto page = BtreePageView::Parse(*bytes, page_number_, geometry_);
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  auto offset = page->cell_offset(persisted_index);
  auto cell = page->cell(persisted_index);
  if (!offset.has_value()) {
    return std::unexpected(std::move(offset.error()));
  }
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return bytes->subspan(offset->value(), cell->encoded_size().value());
}

Status MutableBtreePage::DropLogicalCell(std::size_t index) {
  if (index >= cell_count_ + staged_count_) {
    return std::unexpected(Misuse("dropped logical B-tree cell index is out of range"));
  }
  std::size_t persisted_index = index;
  for (std::size_t staged_index = 0U; staged_index < staged_count_; ++staged_index) {
    std::optional<StagedCell>& staged = staged_cells_[staged_index];
    if (!staged.has_value()) {
      return std::unexpected(Corruption("staged B-tree cell state is inconsistent"));
    }
    if (staged->index == index) {
      for (std::size_t move = staged_index; move + 1U < staged_count_; ++move) {
        staged_cells_[move] = staged_cells_[move + 1U];
        std::optional<StagedCell>& moved = staged_cells_[move];
        if (moved.has_value()) {
          --moved->index;
        }
      }
      staged_cells_[staged_count_ - 1U] = std::nullopt;
      --staged_count_;
      return {};
    }
    if (staged->index < index) {
      if (persisted_index == 0U) {
        return std::unexpected(Corruption("staged B-tree cell indexes are inconsistent"));
      }
      --persisted_index;
    }
  }
  auto dropped = DropCell(persisted_index);
  if (!dropped.has_value()) {
    return dropped;
  }
  for (std::size_t staged_index = 0U; staged_index < staged_count_; ++staged_index) {
    std::optional<StagedCell>& staged = staged_cells_[staged_index];
    if (!staged.has_value()) {
      return std::unexpected(Corruption("staged B-tree cell state is inconsistent"));
    }
    if (staged->index > index) {
      --staged->index;
    }
  }
  return {};
}

Status MutableBtreePage::SetChildAt(std::size_t child_index, PageNumber child) {
  if (is_leaf()) {
    return std::unexpected(Misuse("leaf B-tree pages have no child slots"));
  }
  if (!IsValidPageReference(child, geometry_)) {
    return std::unexpected(Corruption("B-tree page has an invalid child reference"));
  }
  const std::size_t logical_count = cell_count_ + staged_count_;
  if (child_index > logical_count) {
    return std::unexpected(Misuse("B-tree child slot is out of range"));
  }
  if (child_index == logical_count) {
    return SetRightmostChild(child);
  }

  std::size_t persisted_index = child_index;
  for (std::size_t staged_index = 0U; staged_index < staged_count_; ++staged_index) {
    std::optional<StagedCell>& staged = staged_cells_[staged_index];
    if (!staged.has_value()) {
      return std::unexpected(Corruption("staged B-tree cell state is inconsistent"));
    }
    if (staged->index == child_index) {
      if (staged->writable_bytes.size() < sizeof(std::uint32_t) ||
          staged->bytes.size() != staged->writable_bytes.size()) {
        return std::unexpected(
            Corruption("staged interior B-tree cell has no writable child prefix"));
      }
      Store32(staged->writable_bytes, 0U, child.value());
      return {};
    }
    if (staged->index < child_index) {
      if (persisted_index == 0U) {
        return std::unexpected(Corruption("staged B-tree cell indexes are inconsistent"));
      }
      --persisted_index;
    }
  }
  if (persisted_index >= cell_count_) {
    return std::unexpected(Corruption("B-tree child slot does not map to persisted storage"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  auto page = BtreePageView::Parse(*bytes, page_number_, geometry_);
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  auto offset = page->cell_offset(persisted_index);
  if (!offset.has_value()) {
    return std::unexpected(std::move(offset.error()));
  }
  owner_->NoteMutation();
  Store32(*bytes, offset->value(), child.value());
  return {};
}

Status MutableBtreePage::ValidateCellImage(ByteView cell,
                                           std::optional<PageNumber> left_child) const {
  if (cell.size() < 4U || cell.size() >= geometry_.usable_size().value() - 8U) {
    return std::unexpected(Corruption("B-tree cell image has an invalid size"));
  }
  if (is_leaf() == left_child.has_value()) {
    return std::unexpected(Misuse("B-tree cell child pointer does not match the page kind"));
  }
  if (left_child.has_value() && !IsValidPageReference(*left_child, geometry_)) {
    return std::unexpected(Corruption("B-tree cell has an invalid left child"));
  }

  std::size_t cursor = is_leaf() ? 0U : 4U;
  if (type_ == BtreePageType::InteriorTable) {
    const auto rowid = DecodeSqliteVarintFast(cell.subspan(cursor));
    if (!rowid.has_value()) {
      return std::unexpected(Corruption("table interior cell rowid is truncated"));
    }
    cursor += rowid->bytes_consumed.value();
    if (cursor != cell.size()) {
      return std::unexpected(Corruption("table interior cell size is inconsistent"));
    }
    return {};
  }

  const auto payload = DecodeSqliteVarintFast(cell.subspan(cursor));
  if (!payload.has_value() || payload->value > kMaximumPayloadSize) {
    return std::unexpected(Corruption("B-tree cell payload size is invalid"));
  }
  cursor += payload->bytes_consumed.value();
  if (type_ == BtreePageType::LeafTable) {
    const auto rowid = DecodeSqliteVarintFast(cell.subspan(cursor));
    if (!rowid.has_value()) {
      return std::unexpected(Corruption("table leaf cell rowid is truncated"));
    }
    cursor += rowid->bytes_consumed.value();
  }
  const auto payload_size = static_cast<std::size_t>(payload->value);
  const std::size_t local = LocalPayloadSize(geometry_, type_, payload_size);
  const bool overflow = local < payload_size;
  if (cursor > cell.size() || local > cell.size() - cursor ||
      (overflow ? 4U : 0U) > cell.size() - cursor - local) {
    return std::unexpected(Corruption("B-tree cell body is truncated"));
  }
  cursor += local;
  if (overflow) {
    const PageNumber first_overflow{
        LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
            cell.data() + static_cast<std::ptrdiff_t>(cursor), sizeof(std::uint32_t)})};
    if (!IsValidPageReference(first_overflow, geometry_)) {
      return std::unexpected(Corruption("B-tree cell has an invalid overflow page"));
    }
    cursor += 4U;
  }
  if (is_leaf()) {
    cursor = std::max<std::size_t>(cursor, 4U);
  }
  if (cursor != cell.size()) {
    return std::unexpected(Corruption("B-tree cell size is inconsistent"));
  }
  return {};
}

Result<std::optional<std::size_t>> MutableBtreePage::FindFreeblock(std::size_t size) {
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  return FindFreeblockInBytes(*bytes, size, true);
}

Result<std::optional<std::size_t>> MutableBtreePage::FindFreeblockInBytes(MutableByteView bytes,
                                                                          std::size_t size,
                                                                          bool note_mutation) {
  std::size_t pointer = header_offset_ + 1U;
  std::size_t block = Load16(bytes, pointer);
  const std::size_t maximum = geometry_.usable_size().value() - size;
  while (block <= maximum && block != 0U) {
    if (block > geometry_.usable_size().value() - 4U) {
      return std::unexpected(Corruption("B-tree freeblock header exceeds the usable region"));
    }
    const std::size_t block_size = Load16(bytes, block + 2U);
    if (block_size >= size) {
      const std::size_t excess = block_size - size;
      if (excess < 4U) {
        const std::size_t fragments = std::to_integer<std::uint8_t>(bytes[header_offset_ + 7U]);
        if (fragments > 57U) {
          return std::optional<std::size_t>{};
        }
        if (note_mutation) {
          owner_->NoteMutation();
        }
        Store16(bytes, BigEndian16{
                           .offset = pointer,
                           .value = Load16(bytes, block),
                       });
        bytes[header_offset_ + 7U] = static_cast<std::byte>(fragments + excess);
        return std::optional<std::size_t>{block};
      }
      if (excess + block > maximum) {
        return std::unexpected(Corruption("B-tree freeblock exceeds the usable region"));
      }
      if (note_mutation) {
        owner_->NoteMutation();
      }
      Store16(bytes, BigEndian16{.offset = block + 2U, .value = excess});
      return std::optional<std::size_t>{block + excess};
    }
    pointer = block;
    const std::size_t next = Load16(bytes, block);
    if (next <= pointer) {
      if (next != 0U) {
        return std::unexpected(Corruption("B-tree freeblock chain is unordered"));
      }
      return std::optional<std::size_t>{};
    }
    block = next;
  }
  if (block > maximum + size - 4U) {
    return std::unexpected(Corruption("B-tree freeblock chain exceeds the usable region"));
  }
  return std::optional<std::size_t>{};
}

Result<CellArray> CellArray::Create(BtreePageGeometry geometry) {
  const std::size_t maximum_page_cells = (geometry.page_size().value() - 8U) / 6U;
  const std::size_t unaligned_maximum = 3U * (maximum_page_cells + kStagedCellSlots);
  const std::size_t maximum_cells = (unaligned_maximum + 3U) & ~std::size_t{3U};
  const std::size_t scratch_bytes =
      maximum_cells * sizeof(CellLocator) + geometry.page_size().value();
  if (scratch_bytes > 7U * geometry.page_size().value()) {
    return std::unexpected(Corruption("CellArray exceeds SQLite's seven-page scratch bound"));
  }
  try {
    std::vector<CellLocator> cells;
    cells.reserve(maximum_cells);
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
    return std::unexpected(Corruption("CellArray exceeds SQLite's seven-page scratch bound"));
  }
  try {
    std::vector<CellLocator> cells = std::move(workspace.balance_cells_scratch());
    cells.clear();
    if (cells.capacity() < maximum_cells) {
      cells.reserve(maximum_cells);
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
  const std::byte* const base = params.page.data();
  const std::byte* const ptrs = base + params.ptr_array_offset;
  const std::size_t content_off = params.content_offset;
  const std::size_t usable_sz = params.usable_size;
  const std::size_t max_off = usable_sz - 4U;
  const std::size_t max_loc = params.max_local;
  const auto flags_borrowed = static_cast<std::uint8_t>(CellLocatorFlags::Borrowed);
  for (std::size_t i = 0U; i < range.count; ++i) {
    std::uint16_t raw_off = 0U;
    std::memcpy(&raw_off, ptrs + ((range.from + i) * 2U), sizeof(raw_off));
    const std::size_t offset =
        std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
    if (offset >= content_off && offset <= max_off) [[likely]] {
      const std::byte* const ptr = base + offset;
      const std::size_t avail = usable_sz - offset;
      const auto b0 = std::to_integer<std::uint8_t>(ptr[0]);
      if (b0 < 0x80U && b0 <= max_loc) [[likely]] {
        const std::size_t unpadded = 1U + b0;
        const std::size_t encoded_size = unpadded < 4U ? 4U : unpadded;
        if (encoded_size <= avail) [[likely]] {
          out_base[i] = CellLocator{
              .offset = static_cast<std::uint32_t>(offset),
              .size = static_cast<std::uint16_t>(encoded_size),
              .source_slot = range.slot_val,
              .flags = flags_borrowed,
          };
          continue;
        }
      }
    }
    return false;
  }
  return true;
}

}  // namespace

Status CellArray::AppendPage(const MutableBtreePage& page) {
  if (page.geometry_.page_size() != geometry_.page_size() ||
      page.geometry_.usable_size() != geometry_.usable_size()) {
    return std::unexpected(Misuse("CellArray page uses different page geometry"));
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
    return std::unexpected(Misuse("CellArray page uses different page geometry"));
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
  if (total > maximum_cells_ - cells_.size()) {
    return std::unexpected(TooLarge("CellArray exceeded SQLite's bounded cell count"));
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
  const bool can_fast_push = is_leaf && cells_.capacity() >= cells_.size() + total;
  if (can_fast_push && !is_table && page.staged_count_ <= 1U) [[likely]] {
    const std::size_t old_size = cells_.size();
    const std::size_t old_copied = copied_size_;
    const std::size_t old_staged_sources = staged_source_count_;
    const auto rollback_fast_push = [&]() noexcept {
      cells_.resize(old_size);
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
      cells_.resize(old_size + prefix);
      bool all_fast = TryFillFastIndexLeafRange(
          fast_params, FastIndexLeafRange{.from = 0U, .count = prefix, .slot_val = slot_val},
          cells_.data() + old_size);
      if (all_fast && staged0 != nullptr) {
        auto appended = AppendStaged(staged0->bytes);
        if (!appended.has_value()) {
          rollback_fast_push();
          return appended;
        }
        const std::size_t suffix = page.cell_count_ - staged_idx;
        const std::size_t suffix_start = cells_.size();
        cells_.resize(suffix_start + suffix);
        all_fast = TryFillFastIndexLeafRange(
            fast_params,
            FastIndexLeafRange{.from = staged_idx, .count = suffix, .slot_val = slot_val},
            cells_.data() + suffix_start);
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
        return std::unexpected(Corruption("staged B-tree cell state is inconsistent"));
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
        return std::unexpected(Corruption("staged B-tree cells are unordered"));
      }
    }
    if (persisted >= page.cell_count_) {
      return std::unexpected(Corruption("staged B-tree cell indexes exceed page contents"));
    }
    FastLeafCellSpan fast_span{};
    if (can_fast_push && TryDecodeFastLeafCellSpan(fast_params, persisted, fast_span)) [[likely]] {
      cells_.emplace_back(CellLocator{
          .offset = fast_span.offset,
          .size = fast_span.size,
          .source_slot = slot_val,
          .flags = static_cast<std::uint8_t>(CellLocatorFlags::Borrowed),
      });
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
    return std::unexpected(Corruption("B-tree page cells were not assembled completely"));
  }
  return {};
}

Status CellArray::AppendPage(ByteView page, PageNumber page_number) {
  if (page.size() != geometry_.page_size().value()) {
    return std::unexpected(Misuse("CellArray page image uses different page geometry"));
  }
  auto view = BtreePageView::Parse(page, page_number, geometry_);
  if (!view.has_value()) {
    return std::unexpected(std::move(view.error()));
  }
  return AppendPage(page, page_number, *view);
}

Status CellArray::AppendPage(ByteView page, PageNumber page_number, const BtreePageView& view) {
  if (page.size() != geometry_.page_size().value()) {
    return std::unexpected(Misuse("CellArray page image uses different page geometry"));
  }
  auto source_slot = SourceSlot(page);
  if (!source_slot.has_value()) {
    return std::unexpected(std::move(source_slot.error()));
  }
  const std::size_t count = view.cell_count();
  if (count > maximum_cells_ - cells_.size()) {
    return std::unexpected(TooLarge("CellArray exceeded SQLite's bounded cell count"));
  }
  const std::uint8_t slot_val = *source_slot;
  if (view.is_leaf() && cells_.capacity() >= cells_.size() + count) {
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
    const std::size_t old_size = cells_.size();
    cells_.resize(old_size + count);
    CellLocator* const out_base = cells_.data() + old_size;
    const auto flags_borrowed = static_cast<std::uint8_t>(CellLocatorFlags::Borrowed);
    if (!is_table) {
      if (TryFillFastIndexLeafRange(
              fast_params, FastIndexLeafRange{.from = 0U, .count = count, .slot_val = slot_val},
              out_base)) [[likely]] {
        return {};
      }
      cells_.resize(old_size);
      for (std::size_t rem = 0U; rem < count; ++rem) {
        auto span = view.cell_span(rem);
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
        cells_.resize(old_size + index);
        for (std::size_t rem = index; rem < count; ++rem) {
          auto span = view.cell_span(rem);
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
    }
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

Status CellArray::AppendBorrowed(ByteView source, std::size_t offset, std::size_t size) {
  auto slot = SourceSlot(source);
  if (!slot.has_value()) {
    return std::unexpected(std::move(slot.error()));
  }
  return AppendLocator(*slot, offset, size, CellLocatorFlags::Borrowed);
}

Status CellArray::AppendCopied(ByteView cell) {
  if (cell.empty() || cell.size() > copied_cells_.size().value() - copied_size_) {
    return std::unexpected(TooLarge("copied B-tree cells exceed divider scratch"));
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
  if (index >= cells_.size()) {
    return std::unexpected(Misuse("CellArray index is out of range"));
  }
  const CellLocator& cell = cells_[index];
  ByteView source;
  if (cell.flags == static_cast<std::uint8_t>(CellLocatorFlags::Staged)) {
    if (cell.source_slot >= staged_source_count_) {
      return std::unexpected(Corruption("CellArray staged source slot is invalid"));
    }
    source = staged_sources_[cell.source_slot];
  } else {
    if (cell.source_slot >= source_count_) {
      return std::unexpected(Corruption("CellArray source slot is invalid"));
    }
    source = sources_[cell.source_slot];
  }
  if (cell.offset > source.size() || cell.size > source.size() - cell.offset) {
    return std::unexpected(Corruption("CellArray cell exceeds its source"));
  }
  return source.subspan(cell.offset, cell.size);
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
      return std::unexpected(Corruption("CellArray source partially overlaps the edited page"));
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
    return std::unexpected(TooLarge("CellArray exceeded its bounded source count"));
  }
  sources_[source_count_] = source;
  return static_cast<std::uint8_t>(source_count_++);
}

Status CellArray::AppendStaged(ByteView cell) {
  if (cell.empty() || cell.size() > (std::numeric_limits<std::uint16_t>::max)()) {
    return std::unexpected(Misuse("CellArray staged cell is not representable"));
  }
  if (staged_source_count_ >= staged_sources_.size()) {
    return std::unexpected(TooLarge("CellArray exceeded SQLite's staged-cell bound"));
  }
  if (cells_.size() >= maximum_cells_) {
    return std::unexpected(TooLarge("CellArray exceeded SQLite's bounded cell count"));
  }
  const auto source_slot = static_cast<std::uint8_t>(staged_source_count_);
  staged_sources_[staged_source_count_++] = cell;
  try {
    cells_.push_back(CellLocator{
        .offset = 0U,
        .size = static_cast<std::uint16_t>(cell.size()),
        .source_slot = source_slot,
        .flags = static_cast<std::uint8_t>(CellLocatorFlags::Staged),
    });
    return {};
  } catch (const std::bad_alloc&) {
    --staged_source_count_;
    staged_sources_[staged_source_count_] = {};
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    --staged_source_count_;
    staged_sources_[staged_source_count_] = {};
    return std::unexpected(Error::OutOfMemory());
  }
}

Status CellArray::AppendLocator(std::uint8_t source_slot, std::size_t offset, std::size_t size,
                                CellLocatorFlags flags) {
  if (flags == CellLocatorFlags::Staged) {
    return std::unexpected(Misuse("staged CellArray locators use dedicated bounded sources"));
  }
  if (source_slot >= source_count_ || size == 0U ||
      size > (std::numeric_limits<std::uint16_t>::max)() ||
      offset > (std::numeric_limits<std::uint32_t>::max)()) {
    return std::unexpected(Misuse("CellArray locator is not representable"));
  }
  if (cells_.size() >= maximum_cells_) {
    return std::unexpected(TooLarge("CellArray exceeded SQLite's bounded cell count"));
  }
  const ByteView source = sources_[source_slot];
  if (offset > source.size() || size > source.size() - offset) {
    return std::unexpected(Corruption("CellArray locator exceeds its source"));
  }
  try {
    cells_.push_back(CellLocator{
        .offset = static_cast<std::uint32_t>(offset),
        .size = static_cast<std::uint16_t>(size),
        .source_slot = source_slot,
        .flags = static_cast<std::uint8_t>(flags),
    });
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<ByteView> CellArray::ResolveForTarget(std::size_t index, ByteView target,
                                             ByteView target_copy) const {
  if (target.size() != target_copy.size()) {
    return std::unexpected(Misuse("CellArray target copy has the wrong size"));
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

}  // namespace modern_sqlite::btree_internal
