#include <bit>

#include "writer_internal_helpers.hpp"
#include "writer_ptrmap.hpp"

namespace modern_sqlite::btree_internal {
namespace {

[[nodiscard]] Result<std::optional<PageNumber>> WriteOverflowPayload(MutationPageOwner& owner,
                                                                     BtreePageGeometry geometry,
                                                                     MutableByteView first_pointer,
                                                                     ByteView payload) {
  if (payload.empty()) {
    return std::optional<PageNumber>{};
  }
  const std::uint64_t checkpoint = owner.mutation_sequence();
  const auto fail = [&owner, checkpoint](Error error) -> Result<std::optional<PageNumber>> {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };

  std::optional<PageNumber> first_page;
  std::optional<PageNumber> previous_page;
  std::optional<std::size_t> previous_slot;
  MutableByteView previous_pointer = first_pointer;
  ByteView remaining = payload;
  while (!remaining.empty()) {
    auto allocated = AllocateBtreePage(owner, geometry);
    if (!allocated.has_value()) {
      if (previous_slot.has_value()) {
        owner.Release(*previous_slot);
      }
      return fail(std::move(allocated.error()));
    }
    auto bytes = owner.MutableBytes(allocated->owner_slot);
    if (!bytes.has_value()) {
      owner.Release(allocated->owner_slot);
      if (previous_slot.has_value()) {
        owner.Release(*previous_slot);
      }
      return fail(std::move(bytes.error()));
    }
    const std::size_t count =
        std::min(geometry.overflow_payload_capacity().value(), remaining.size());
    owner.NoteMutation();
    Store32(*bytes, 0U, 0U);
    std::ranges::copy(remaining.first(count),
                      bytes->begin() + static_cast<std::ptrdiff_t>(sizeof(std::uint32_t)));
    Store32(previous_pointer, 0U, allocated->page_number.value());
    if (previous_page.has_value()) {
      if (auto pm = PutPointerMapEntry(owner, geometry, allocated->page_number,
                                       PointerMapType::LaterOverflow, *previous_page);
          !pm.has_value()) {
        owner.Release(allocated->owner_slot);
        if (previous_slot.has_value()) {
          owner.Release(*previous_slot);
        }
        return fail(std::move(pm.error()));
      }
    }
    if (!first_page.has_value()) {
      first_page = allocated->page_number;
    }
    if (previous_slot.has_value()) {
      owner.Release(*previous_slot);
    }
    previous_page = allocated->page_number;
    previous_slot = allocated->owner_slot;
    previous_pointer = bytes->first(sizeof(std::uint32_t));
    remaining = remaining.subspan(count);
  }
  if (previous_slot.has_value()) {
    owner.Release(*previous_slot);
  }
  return first_page;
}

}  // namespace

MutationPageOwner::MutationPageOwner(Pager& pager, BtreeDatabase* database) noexcept
    : pager_(&pager), database_(database), generation_(pager.write_transaction_generation()) {}

Status MutationPageOwner::CheckActiveSlow() const {
  if (pager_ == nullptr || !pager_->in_write_transaction() ||
      pager_->state() == PagerState::WriterFinished ||
      pager_->write_transaction_generation() != generation_) {
    return std::unexpected(
        Error::SchemaChanged("mutation page owner belongs to an obsolete write transaction"));
  }
  if (const auto failure = pager_->write_failure_code(); failure.has_value()) {
    return std::unexpected(
        Error::Make(*failure, "mutation page owner requires transaction rollback"));
  }
  return {};
}

Result<std::size_t> MutationPageOwner::AcquireRead(PageNumber page_number) {
  if (!IsActiveFast()) [[unlikely]] {
    auto active = CheckActive();
    if (!active.has_value()) {
      return std::unexpected(std::move(active.error()));
    }
  }
  if (Find(page_number).has_value()) {
    return std::unexpected(
        Error::Corruption("mutation operation acquired one page more than once"));
  }
  auto slot = EmptySlot();
  if (!slot.has_value()) {
    return std::unexpected(std::move(slot.error()));
  }
  auto pin = pager_->ReadPage(page_number);
  if (!pin.has_value()) {
    return std::unexpected(std::move(pin.error()));
  }
  OwnedPage& page = pages_[*slot];
  page.page_number = page_number;
  page.pin.emplace<ReadPagePin>(std::move(*pin));
  if (page.staged_count != 0U) {
    page.staged_cells.fill(std::nullopt);
    page.staged_count = 0U;
  }
  occupied_mask_ |= (std::uint32_t{1} << *slot);
  ++size_;
  return *slot;
}

Result<std::size_t> MutationPageOwner::AcquireWrite(PageNumber page_number) {
  if (!IsActiveFast()) [[unlikely]] {
    auto active = CheckActive();
    if (!active.has_value()) {
      return std::unexpected(std::move(active.error()));
    }
  }
  if (Find(page_number).has_value()) {
    return std::unexpected(
        Error::Corruption("mutation operation acquired one page more than once"));
  }
  auto slot = EmptySlot();
  if (!slot.has_value()) {
    return std::unexpected(std::move(slot.error()));
  }
  if (page_number == PageNumber{1} && database_ != nullptr) {
    auto saved = database_->SaveCursorsOnRoot(PageNumber{1});
    if (!saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
  }
  auto pin = pager_->WritePage(page_number);
  if (!pin.has_value()) {
    return std::unexpected(std::move(pin.error()));
  }
  OwnedPage& page = pages_[*slot];
  page.page_number = page_number;
  page.pin.emplace<WritePagePin>(std::move(*pin));
  if (page.staged_count != 0U) {
    page.staged_cells.fill(std::nullopt);
    page.staged_count = 0U;
  }
  occupied_mask_ |= (std::uint32_t{1} << *slot);
  ++size_;
  return *slot;
}

Status MutationPageOwner::DemoteWrites(std::uint64_t mutation_checkpoint) {
  const auto fail = [this, mutation_checkpoint](Error error) -> Status {
    MarkRollbackRequiredAfter(error.code(), mutation_checkpoint);
    return std::unexpected(std::move(error));
  };
  auto active = CheckActive();
  if (!active.has_value()) {
    return fail(std::move(active.error()));
  }
  for (std::uint32_t mask = occupied_mask_; mask != 0U; mask &= mask - 1U) {
    const auto slot = static_cast<std::size_t>(std::countr_zero(mask));
    const OwnedPage& page = pages_[slot];
    if (page.staged_count != 0U) {
      return fail(Error::Misuse("write handoff requires all staged cells to be consumed"));
    }
    if (const auto* write = std::get_if<WritePagePin>(&page.pin);
        write != nullptr && !write->sole()) {
      return fail(Error::Misuse("write handoff requires live exclusive page pins"));
    }
  }
  for (std::uint32_t mask = occupied_mask_; mask != 0U; mask &= mask - 1U) {
    const auto slot = static_cast<std::size_t>(std::countr_zero(mask));
    OwnedPage& page = pages_[slot];
    auto* write = std::get_if<WritePagePin>(&page.pin);
    if (write == nullptr) {
      continue;
    }
    auto read = pager_->ReadPage(std::move(*write));
    if (!read.has_value()) {
      page.pin.emplace<std::monostate>();
      page.page_number = PageNumber{};
      occupied_mask_ &= ~(std::uint32_t{1} << slot);
      --size_;
      return fail(std::move(read.error()));
    }
    page.pin.emplace<ReadPagePin>(std::move(*read));
  }
  return {};
}

Status MutationPageOwner::DemoteSlot(SlotDemotion request) {
  const std::size_t slot = request.slot;
  const std::uint64_t mutation_checkpoint = request.mutation_checkpoint;
  const auto fail = [this, mutation_checkpoint](Error error) -> Status {
    MarkRollbackRequiredAfter(error.code(), mutation_checkpoint);
    return std::unexpected(std::move(error));
  };
  if (slot >= pages_.size()) {
    return fail(Error::Misuse("mutation page slot is out of range"));
  }
  OwnedPage& page = pages_[slot];
  if (page.staged_count != 0U) {
    return fail(Error::Misuse("write handoff requires all staged cells to be consumed"));
  }
  auto* write = std::get_if<WritePagePin>(&page.pin);
  if (write == nullptr) {
    return {};
  }
  if (!write->sole()) {
    return fail(Error::Misuse("write handoff requires live exclusive page pins"));
  }
  auto read = pager_->ReadPage(std::move(*write));
  if (!read.has_value()) {
    page.pin.emplace<std::monostate>();
    page.page_number = PageNumber{};
    occupied_mask_ &= ~(std::uint32_t{1} << slot);
    --size_;
    return fail(std::move(read.error()));
  }
  page.pin.emplace<ReadPagePin>(std::move(*read));
  return {};
}

Result<std::size_t> MutationPageOwner::AllocatePage() {
  auto active = CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  auto slot = EmptySlot();
  if (!slot.has_value()) {
    return std::unexpected(std::move(slot.error()));
  }
  auto pin = pager_->AllocatePage();
  if (!pin.has_value()) {
    return std::unexpected(std::move(pin.error()));
  }
  OwnedPage& page = pages_[*slot];
  page.page_number = pin->frame().page_number();
  page.pin.emplace<WritePagePin>(std::move(*pin));
  if (page.staged_count != 0U) {
    page.staged_cells.fill(std::nullopt);
    page.staged_count = 0U;
  }
  occupied_mask_ |= (std::uint32_t{1} << *slot);
  ++size_;
  return *slot;
}

Result<std::size_t> MutationPageOwner::Borrow(PageNumber page_number) const {
  auto active = CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  const std::optional<std::size_t> slot = Find(page_number);
  if (!slot.has_value()) {
    return std::unexpected(Error::Misuse("mutation operation does not own the borrowed page"));
  }
  return *slot;
}

Status MutationPageOwner::Promote(std::size_t slot) {
  if (!IsActiveFast()) [[unlikely]] {
    auto active = CheckActive();
    if (!active.has_value()) {
      return active;
    }
  }
  if (slot >= pages_.size()) {
    return std::unexpected(Error::Misuse("mutation page slot is out of range"));
  }
  OwnedPage& page = pages_[slot];
  if (auto* write = std::get_if<WritePagePin>(&page.pin); write != nullptr) {
    return pager_->WritePage(*write);
  }
  auto* read = std::get_if<ReadPagePin>(&page.pin);
  if (read == nullptr) {
    return std::unexpected(Error::Misuse("mutation page slot is empty"));
  }

  const PageNumber page_number = page.page_number;
  ReadPagePin read_pin = std::move(*read);
  page.pin.emplace<std::monostate>();
  page.page_number = PageNumber{};
  if (page.staged_count != 0U) {
    page.staged_cells.fill(std::nullopt);
    page.staged_count = 0U;
  }
  occupied_mask_ &= ~(std::uint32_t{1} << slot);
  --size_;

  auto promoted = pager_->WritePage(std::move(read_pin));
  if (!promoted.has_value()) {
    return std::unexpected(std::move(promoted.error()));
  }
  page.page_number = page_number;
  page.pin.emplace<WritePagePin>(std::move(*promoted));
  occupied_mask_ |= (std::uint32_t{1} << slot);
  ++size_;
  return {};
}

MutableByteView MutationPageOwner::TryBorrowFastWritable(std::size_t slot,
                                                         bool preserve_header_hint) noexcept {
  if (pager_ == nullptr || !pager_->in_write_transaction() ||
      pager_->write_failure_code().has_value() ||
      pager_->write_transaction_generation() != generation_ || slot >= pages_.size()) {
    return {};
  }
  const OwnedPage& page = pages_[slot];
  if (page.staged_count != 0U) {
    return {};
  }
  const auto* read = std::get_if<ReadPagePin>(&page.pin);
  if (read == nullptr) {
    return {};
  }
  return pager_->TryBorrowAlreadyWritableBytes(*read, preserve_header_hint);
}

Status MutationPageOwner::MarkDontWrite(PageNumber page_number) {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  return pager_->MarkPageDontWrite(page_number);
}

Status MutationPageOwner::RequireSolePin(std::size_t slot) const {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (slot >= pages_.size()) {
    return std::unexpected(Error::Misuse("mutation page slot is out of range"));
  }
  const OwnedPage& page = pages_[slot];
  if (const auto* read = std::get_if<ReadPagePin>(&page.pin); read != nullptr) {
    return read->sole()
               ? Status{}
               : Status{std::unexpected(Error::Busy("B-tree mutation requires the sole page pin"))};
  }
  if (const auto* write = std::get_if<WritePagePin>(&page.pin); write != nullptr) {
    return write->sole()
               ? Status{}
               : Status{std::unexpected(Error::Busy("B-tree mutation requires the sole page pin"))};
  }
  return std::unexpected(Error::Misuse("mutation page slot is empty"));
}

Status MutationPageOwner::PermutePageNumbers(std::span<const MutationPageRekey> pages) {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (pages.size() > 5U) {
    return std::unexpected(Error::Misuse("mutation page permutation supports at most five pages"));
  }

  std::array<PageNumberRekey, 5> pager_rekeys{};
  bool changes_page_number = false;
  for (std::size_t index = 0U; index < pages.size(); ++index) {
    const MutationPageRekey& rekey = pages[index];
    if (rekey.owner_slot >= pages_.size()) {
      return std::unexpected(Error::Misuse("mutation page permutation slot is out of range"));
    }
    auto* pin = std::get_if<WritePagePin>(&pages_[rekey.owner_slot].pin);
    if (pin == nullptr) {
      return std::unexpected(
          Error::Misuse("mutation page permutation requires writable owned pages"));
    }
    for (std::size_t prior = 0U; prior < index; ++prior) {
      if (pages[prior].owner_slot == rekey.owner_slot) {
        return std::unexpected(Error::Misuse("mutation page permutation contains duplicate slots"));
      }
    }
    pager_rekeys[index] = PageNumberRekey{
        .pin = pin,
        .final_page = rekey.final_page,
    };
    changes_page_number = changes_page_number || pin->frame().page_number() != rekey.final_page;
  }

  if (!changes_page_number) {
    return {};
  }

  auto permuted = pager_->PermutePageNumbers(std::span{pager_rekeys}.first(pages.size()));
  if (!permuted.has_value()) {
    return permuted;
  }
  for (const MutationPageRekey& rekey : pages) {
    const auto* pin = std::get_if<WritePagePin>(&pages_[rekey.owner_slot].pin);
    if (pin == nullptr) {
      return std::unexpected(Error::Internal("mutation page permutation lost a writable pin"));
    }
    pages_[rekey.owner_slot].page_number = pin->frame().page_number();
  }
  NoteMutation();
  return {};
}

void MutationPageOwner::Release(std::size_t slot) noexcept {
  assert(slot < pages_.size());
  OwnedPage& page = pages_[slot];
  assert(!std::holds_alternative<std::monostate>(page.pin));
  assert(size_ > 0U);
  if (page.staged_count != 0U) {
    page.staged_cells.fill(std::nullopt);
    page.staged_count = 0U;
  }
  page.pin = std::monostate{};
  page.page_number = PageNumber{};
  occupied_mask_ &= ~(std::uint32_t{1} << slot);
  --size_;
}

void MutationPageOwner::ReleaseAll() noexcept {
  while (occupied_mask_ != 0U) {
    // Release in reverse slot order (matching ~MutationPageOwner's std::array destruction order)
    // so shallower/root pages remain MRU in the pager cache.
    const std::size_t slot = 31U - static_cast<std::size_t>(std::countl_zero(occupied_mask_));
    Release(slot);
  }
}

void MutationPageOwner::ResetForReuse(Pager& pager, BtreeDatabase* database) noexcept {
  ReleaseAll();
  pager_ = &pager;
  database_ = database;
  generation_ = pager.write_transaction_generation();
  operation_checkpoint_ = 0U;
  mutation_sequence_ = 0U;
}

void MutationPageOwner::MarkRollbackRequiredAfter(ErrorCode code,
                                                  std::uint64_t checkpoint) noexcept {
  if (mutation_sequence_ != checkpoint) {
    pager_->ReportWriteCoordinatorFailure(code);
  }
}

Result<std::size_t> MutationPageOwner::EmptySlot() const {
  if (occupied_mask_ == 0xffffffffU) {
    return std::unexpected(
        Error::TooLarge("mutation operation exceeded its bounded page ownership"));
  }
  return static_cast<std::size_t>(std::countr_one(occupied_mask_));
}

Result<AllocatedBtreePage> AllocateBtreePage(MutationPageOwner& owner, BtreePageGeometry geometry,
                                             std::optional<PageNumber> nearby) {
  if (nearby.has_value() && nearby->value() == 0U) {
    return std::unexpected(Error::Misuse("B-tree allocation nearby page is invalid"));
  }
  const std::uint64_t checkpoint = owner.mutation_sequence();
  const auto fail = [&owner, checkpoint](Error error) -> Result<AllocatedBtreePage> {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  auto page_one_slot = OwnWrite(owner, PageNumber{1});
  if (!page_one_slot.has_value()) {
    return std::unexpected(std::move(page_one_slot.error()));
  }
  auto page_one = owner.MutableBytes(*page_one_slot);
  if (!page_one.has_value()) {
    return std::unexpected(std::move(page_one.error()));
  }

  const std::uint32_t page_count = owner.pager().page_count();
  const std::uint32_t free_count = Load32(*page_one, 36U);
  if (free_count >= page_count) {
    return std::unexpected(Error::Corruption("database freelist count exceeds its page count"));
  }

  if (free_count != 0U) {
    owner.NoteMutation();
    Store32(*page_one, 36U, free_count - 1U);
    const PageNumber trunk_page{Load32(*page_one, 32U)};
    if (trunk_page.value() < 2U || trunk_page.value() > page_count ||
        trunk_page == geometry.locking_page()) {
      return fail(Error::Corruption("database freelist trunk reference is invalid"));
    }
    const bool trunk_already_owned = owner.Find(trunk_page).has_value();
    auto trunk_slot = OwnRead(owner, trunk_page);
    if (!trunk_slot.has_value()) {
      return fail(std::move(trunk_slot.error()));
    }
    TemporaryOwnedPage trunk_lease{owner, trunk_page, !trunk_already_owned};
    auto trunk_frame = owner.Frame(*trunk_slot);
    if (!trunk_frame.has_value()) {
      return fail(std::move(trunk_frame.error()));
    }
    auto trunk = FreelistTrunkView::Parse(trunk_frame->get().bytes(), geometry);
    if (!trunk.has_value()) {
      return fail(std::move(trunk.error()));
    }

    if (trunk->leaf_count() == 0U) {
      auto promoted = owner.Promote(*trunk_slot);
      if (!promoted.has_value()) {
        return fail(std::move(promoted.error()));
      }
      page_one = owner.MutableBytes(*page_one_slot);
      if (!page_one.has_value()) {
        return fail(std::move(page_one.error()));
      }
      Store32(*page_one, 32U, trunk->next_trunk().has_value() ? trunk->next_trunk()->value() : 0U);
      trunk_lease.Keep();
      return AllocatedBtreePage{
          .page_number = trunk_page,
          .owner_slot = *trunk_slot,
          .reused_freelist = true,
      };
    }

    std::size_t selected_leaf = 0U;
    if (nearby.has_value()) {
      std::uint32_t closest = std::numeric_limits<std::uint32_t>::max();
      for (std::size_t index = 0U; index < trunk->leaf_count(); ++index) {
        auto candidate = trunk->leaf_page(index);
        if (!candidate.has_value()) {
          return fail(std::move(candidate.error()));
        }
        const std::uint32_t page = candidate->value();
        const std::uint32_t distance =
            page >= nearby->value() ? page - nearby->value() : nearby->value() - page;
        if (distance < closest) {
          closest = distance;
          selected_leaf = index;
        }
      }
    }
    auto allocated_page = trunk->leaf_page(selected_leaf);
    if (!allocated_page.has_value()) {
      return fail(std::move(allocated_page.error()));
    }
    if (allocated_page->value() < 2U || allocated_page->value() > page_count ||
        *allocated_page == geometry.locking_page() || *allocated_page == trunk_page) {
      return fail(Error::Corruption("database freelist leaf reference is invalid"));
    }
    auto last_page = trunk->leaf_page(trunk->leaf_count() - 1U);
    if (!last_page.has_value()) {
      return fail(std::move(last_page.error()));
    }
    auto promoted = owner.Promote(*trunk_slot);
    if (!promoted.has_value()) {
      return fail(std::move(promoted.error()));
    }
    auto trunk_bytes = owner.MutableBytes(*trunk_slot);
    if (!trunk_bytes.has_value()) {
      return fail(std::move(trunk_bytes.error()));
    }
    if (selected_leaf + 1U < trunk->leaf_count()) {
      Store32(*trunk_bytes, 8U + selected_leaf * sizeof(std::uint32_t), last_page->value());
    }
    Store32(*trunk_bytes, 4U, static_cast<std::uint32_t>(trunk->leaf_count() - 1U));

    auto allocated_slot = owner.AcquireWrite(*allocated_page);
    if (!allocated_slot.has_value()) {
      return fail(std::move(allocated_slot.error()));
    }
    return AllocatedBtreePage{
        .page_number = *allocated_page,
        .owner_slot = *allocated_slot,
        .reused_freelist = true,
    };
  }

  while (true) {
    if (owner.pager().page_count() >= kMaximumPageNumber) {
      return fail(Error::TooLarge("database page-number space is exhausted"));
    }
    auto allocated_slot = owner.AllocatePage();
    if (!allocated_slot.has_value()) {
      return fail(std::move(allocated_slot.error()));
    }
    owner.NoteMutation();
    auto allocated_frame = owner.Frame(*allocated_slot);
    if (!allocated_frame.has_value()) {
      return fail(std::move(allocated_frame.error()));
    }
    const PageNumber allocated_page = allocated_frame->get().page_number();
    page_one = owner.MutableBytes(*page_one_slot);
    if (!page_one.has_value()) {
      return fail(std::move(page_one.error()));
    }
    Store32(*page_one, 28U, owner.pager().page_count());
    if (IsAutoVacuumActive(owner)) {
      auto is_pm = IsPointerMapPage(allocated_page, geometry);
      if (!is_pm.has_value()) {
        owner.Release(*allocated_slot);
        return fail(std::move(is_pm.error()));
      }
      if (*is_pm) {
        auto pm_bytes = owner.MutableBytes(*allocated_slot);
        if (!pm_bytes.has_value()) {
          owner.Release(*allocated_slot);
          return fail(std::move(pm_bytes.error()));
        }
        std::ranges::fill(*pm_bytes, std::byte{0});
        owner.Release(*allocated_slot);
        continue;
      }
    }
    return AllocatedBtreePage{
        .page_number = allocated_page,
        .owner_slot = *allocated_slot,
        .reused_freelist = false,
    };
  }
}

Status FreeBtreePage(MutationPageOwner& owner, BtreePageGeometry geometry, PageNumber page_number) {
  const std::uint64_t checkpoint = owner.mutation_sequence();
  const auto fail = [&owner, checkpoint](Error error) -> Status {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  const std::uint32_t page_count = owner.pager().page_count();
  if (page_number.value() < 2U || page_number.value() > page_count ||
      page_number == geometry.locking_page()) {
    return std::unexpected(Error::Corruption("attempted to free an invalid B-tree page"));
  }

  auto page_one_slot = OwnWrite(owner, PageNumber{1});
  if (!page_one_slot.has_value()) {
    return std::unexpected(std::move(page_one_slot.error()));
  }
  auto page_one = owner.MutableBytes(*page_one_slot);
  if (!page_one.has_value()) {
    return std::unexpected(std::move(page_one.error()));
  }
  const std::uint32_t free_count = Load32(*page_one, 36U);
  if (free_count == (std::numeric_limits<std::uint32_t>::max)()) {
    return std::unexpected(Error::Corruption("database freelist count overflows"));
  }
  owner.NoteMutation();
  Store32(*page_one, 36U, free_count + 1U);

  PageNumber first_trunk;
  std::size_t leaf_count = 0U;
  std::optional<std::size_t> trunk_slot;
  if (free_count != 0U) {
    first_trunk = PageNumber{Load32(*page_one, 32U)};
    if (first_trunk.value() < 2U || first_trunk.value() > page_count ||
        first_trunk == geometry.locking_page() || first_trunk == page_number) {
      return fail(Error::Corruption("database freelist trunk reference is invalid"));
    }
    const bool trunk_already_owned = owner.Find(first_trunk).has_value();
    auto owned_trunk = OwnRead(owner, first_trunk);
    if (!owned_trunk.has_value()) {
      return fail(std::move(owned_trunk.error()));
    }
    const TemporaryOwnedPage trunk_lease{owner, first_trunk, !trunk_already_owned};
    trunk_slot = *owned_trunk;
    auto trunk_frame = owner.Frame(*trunk_slot);
    if (!trunk_frame.has_value()) {
      return fail(std::move(trunk_frame.error()));
    }
    const ByteView trunk_ro = trunk_frame->get().bytes();
    if (trunk_ro.size() != geometry.page_size().value()) {
      return fail(Error::Misuse("freelist trunk page image has the wrong size"));
    }
    const std::uint32_t raw_next_trunk = Load32(trunk_ro, 0U);
    if (raw_next_trunk != 0U && !IsValidPageReference(PageNumber{raw_next_trunk}, geometry)) {
      return fail(Error::Corruption("freelist trunk has an invalid next-trunk reference"));
    }
    const std::uint32_t raw_leaf_count = Load32(trunk_ro, 4U);
    const std::size_t maximum_leaf_count = geometry.usable_size().value() / 4U - 2U;
    if (raw_leaf_count > maximum_leaf_count) {
      return fail(Error::Corruption("freelist trunk leaf count exceeds the usable region"));
    }
    leaf_count = raw_leaf_count;
    const std::uint32_t target_be = std::endian::native == std::endian::little
                                        ? std::byteswap(page_number.value())
                                        : page_number.value();
    const std::uint32_t locking_be = std::endian::native == std::endian::little
                                         ? std::byteswap(geometry.locking_page().value())
                                         : geometry.locking_page().value();
    const std::byte* const leaf_ptr = trunk_ro.data() + 8U;
    for (std::size_t index = 0U; index < leaf_count; ++index) {
      std::uint32_t raw_be = 0U;
      std::memcpy(&raw_be, leaf_ptr + (index * 4U), sizeof(raw_be));
      if (raw_be == 0U || raw_be == 0xFFFFFFFFU || raw_be == locking_be) [[unlikely]] {
        return fail(Error::Corruption("freelist trunk has an invalid leaf-page reference"));
      }
      if (raw_be == target_be) [[unlikely]] {
        return fail(Error::Corruption("database page is already on the freelist"));
      }
    }
    const std::size_t compatible_capacity = geometry.usable_size().value() / 4U - 8U;
    if (leaf_count < compatible_capacity) {
      auto promoted = owner.Promote(*trunk_slot);
      if (!promoted.has_value()) {
        return fail(std::move(promoted.error()));
      }
      auto trunk_bytes = owner.MutableBytes(*trunk_slot);
      if (!trunk_bytes.has_value()) {
        return fail(std::move(trunk_bytes.error()));
      }
      Store32(*trunk_bytes, 4U, static_cast<std::uint32_t>(leaf_count + 1U));
      Store32(*trunk_bytes, 8U + leaf_count * 4U, page_number.value());
      auto marked = owner.pager().MarkPageContentRequired(page_number);
      if (!marked.has_value()) {
        return fail(std::move(marked.error()));
      }
      auto skipped = owner.MarkDontWrite(page_number);
      if (!skipped.has_value()) {
        return fail(std::move(skipped.error()));
      }
      if (auto pm = PutPointerMapEntry(owner, geometry, page_number, PointerMapType::FreePage,
                                       PageNumber{0U});
          !pm.has_value()) {
        return fail(std::move(pm.error()));
      }
      return {};
    }
  }

  auto freed_slot = OwnWrite(owner, page_number);
  if (!freed_slot.has_value()) {
    return fail(std::move(freed_slot.error()));
  }
  auto freed = owner.MutableBytes(*freed_slot);
  if (!freed.has_value()) {
    return fail(std::move(freed.error()));
  }
  Store32(*freed, 0U, first_trunk.value());
  Store32(*freed, 4U, 0U);
  page_one = owner.MutableBytes(*page_one_slot);
  if (!page_one.has_value()) {
    return fail(std::move(page_one.error()));
  }
  Store32(*page_one, 32U, page_number.value());
  if (auto pm = PutPointerMapEntry(owner, geometry, page_number, PointerMapType::FreePage,
                                   PageNumber{0U});
      !pm.has_value()) {
    return fail(std::move(pm.error()));
  }
  return {};
}

Result<PageNumber> CreateBtreeRoot(MutationPageOwner& owner, BtreePageGeometry geometry,
                                   bool table) {
  if (IsAutoVacuumActive(owner)) {
    return CreateAutoVacuumBtreeRoot(owner, geometry, table);
  }
  const std::uint64_t checkpoint = owner.operation_checkpoint();
  const auto fail = [&owner, checkpoint](Error error) -> Result<PageNumber> {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  auto allocated = AllocateBtreePage(owner, geometry);
  if (!allocated.has_value()) {
    return fail(std::move(allocated.error()));
  }
  auto root =
      MutableBtreePage::Initialize(owner, allocated->owner_slot, geometry,
                                   table ? BtreePageType::LeafTable : BtreePageType::LeafIndex);
  if (!root.has_value()) {
    owner.Release(allocated->owner_slot);
    return fail(std::move(root.error()));
  }
  return allocated->page_number;
}

Result<FormattedCell> FillTableLeafCell(MutationPageOwner& owner, BtreePageGeometry geometry,
                                        BtreeWriteWorkspace& workspace, std::int64_t rowid,
                                        ByteView payload) {
  if (payload.size() > kMaximumPayloadSize) {
    return std::unexpected(Error::TooLarge("table payload exceeds SQLite's limit"));
  }
  std::array<std::byte, 9> payload_size_varint{};
  auto payload_size = EncodeSqliteVarint(payload.size(), MutableByteView{payload_size_varint});
  if (!payload_size.has_value()) {
    return std::unexpected(Error::Misuse("table payload size cannot be encoded"));
  }
  std::array<std::byte, 9> rowid_varint{};
  auto encoded_rowid =
      EncodeSqliteVarint(std::bit_cast<std::uint64_t>(rowid), MutableByteView{rowid_varint});
  if (!encoded_rowid.has_value()) {
    return std::unexpected(Error::Misuse("table rowid cannot be encoded"));
  }

  const std::size_t local = LocalPayloadSize(geometry, BtreePageType::LeafTable, payload.size());
  const bool overflow = local < payload.size();
  const std::size_t unpadded_size = payload_size->value() + encoded_rowid->value() + local +
                                    (overflow ? sizeof(std::uint32_t) : 0U);
  const std::size_t encoded_size = std::max<std::size_t>(4U, unpadded_size);
  MutableByteView output = workspace.cell_scratch();
  if (encoded_size > output.size()) {
    return std::unexpected(Error::Corruption("formatted table cell exceeds SQLite's scratch page"));
  }
  output = output.first(encoded_size);
  std::ranges::fill(output, std::byte{0});
  std::size_t offset = 0U;
  std::ranges::copy(std::span{payload_size_varint}.first(payload_size->value()), output.begin());
  offset += payload_size->value();
  std::ranges::copy(std::span{rowid_varint}.first(encoded_rowid->value()),
                    output.begin() + static_cast<std::ptrdiff_t>(offset));
  offset += encoded_rowid->value();
  std::ranges::copy(payload.first(local), output.begin() + static_cast<std::ptrdiff_t>(offset));
  offset += local;

  std::optional<PageNumber> first_overflow;
  if (overflow) {
    auto written = WriteOverflowPayload(
        owner, geometry, output.subspan(offset, sizeof(std::uint32_t)), payload.subspan(local));
    if (!written.has_value()) {
      return std::unexpected(std::move(written.error()));
    }
    first_overflow = *written;
  }
  return FormattedCell{
      .bytes = ByteView{output},
      .payload_size = payload.size(),
      .first_overflow_page = first_overflow,
  };
}

Result<FormattedCell> FillIndexCell(MutationPageOwner& owner, BtreePageGeometry geometry,
                                    BtreeWriteWorkspace& workspace, ByteView payload,
                                    BtreePageType type, std::optional<PageNumber> left_child) {
  const bool interior = type == BtreePageType::InteriorIndex;
  if ((type != BtreePageType::LeafIndex && !interior) || interior != left_child.has_value()) {
    return std::unexpected(Error::Misuse("index cell kind and child metadata do not match"));
  }
  if (left_child.has_value() && !IsValidPageReference(*left_child, geometry)) {
    return std::unexpected(Error::Corruption("index cell has an invalid left child"));
  }
  if (payload.size() > kMaximumPayloadSize) {
    return std::unexpected(Error::TooLarge("index payload exceeds SQLite's limit"));
  }
  std::array<std::byte, 9> payload_size_varint{};
  auto payload_size = EncodeSqliteVarint(payload.size(), MutableByteView{payload_size_varint});
  if (!payload_size.has_value()) {
    return std::unexpected(Error::Misuse("index payload size cannot be encoded"));
  }

  const std::size_t local = LocalPayloadSize(geometry, type, payload.size());
  const bool overflow = local < payload.size();
  const std::size_t prefix = interior ? sizeof(std::uint32_t) : 0U;
  const std::size_t unpadded_size =
      prefix + payload_size->value() + local + (overflow ? sizeof(std::uint32_t) : 0U);
  const std::size_t encoded_size =
      interior ? unpadded_size : std::max<std::size_t>(4U, unpadded_size);
  MutableByteView output =
      interior ? workspace.cell_scratch_with_prefix() : workspace.cell_scratch();
  if (encoded_size > output.size()) {
    return std::unexpected(Error::Corruption("formatted index cell exceeds SQLite's scratch page"));
  }
  output = output.first(encoded_size);
  std::ranges::fill(output, std::byte{0});
  std::size_t offset = 0U;
  if (left_child.has_value()) {
    Store32(output, 0U, left_child->value());
    offset += sizeof(std::uint32_t);
  }
  std::ranges::copy(std::span{payload_size_varint}.first(payload_size->value()),
                    output.begin() + static_cast<std::ptrdiff_t>(offset));
  offset += payload_size->value();
  std::ranges::copy(payload.first(local), output.begin() + static_cast<std::ptrdiff_t>(offset));
  offset += local;

  std::optional<PageNumber> first_overflow;
  if (overflow) {
    auto written = WriteOverflowPayload(
        owner, geometry, output.subspan(offset, sizeof(std::uint32_t)), payload.subspan(local));
    if (!written.has_value()) {
      return std::unexpected(std::move(written.error()));
    }
    first_overflow = *written;
  }
  return FormattedCell{
      .bytes = ByteView{output},
      .payload_size = payload.size(),
      .first_overflow_page = first_overflow,
  };
}

Status ClearCellOverflow(MutationPageOwner& owner, BtreePageGeometry geometry,
                         const BtreeCellView& cell) {
  if (!cell.first_overflow_page().has_value()) {
    return cell.local_payload().size() == cell.payload_size().value()
               ? Status{}
               : Status{std::unexpected(
                     Error::Corruption("B-tree cell is missing its overflow chain"))};
  }
  if (cell.local_payload().size() >= cell.payload_size().value()) {
    return std::unexpected(Error::Corruption("B-tree cell has an unexpected overflow reference"));
  }
  const std::size_t remaining = cell.payload_size().value() - cell.local_payload().size();
  const std::size_t capacity = geometry.overflow_payload_capacity().value();
  const std::size_t expected_pages = 1U + (remaining - 1U) / capacity;
  if (expected_pages > owner.pager().page_count()) {
    return std::unexpected(Error::Corruption("B-tree overflow chain cannot fit in the database"));
  }

  const std::uint64_t checkpoint = owner.mutation_sequence();
  const auto fail = [&owner, checkpoint](Error error) -> Status {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  PageNumber current = *cell.first_overflow_page();
  for (std::size_t index = 0U; index < expected_pages; ++index) {
    if (owner.Find(current).has_value()) {
      return fail(Error::Corruption("overflow page aliases another mutation page"));
    }
    auto slot = owner.AcquireRead(current);
    if (!slot.has_value()) {
      return fail(std::move(slot.error()));
    }
    auto sole = owner.RequireSolePin(*slot);
    if (!sole.has_value()) {
      owner.Release(*slot);
      return fail(std::move(sole.error()));
    }
    auto frame = owner.Frame(*slot);
    if (!frame.has_value()) {
      owner.Release(*slot);
      return fail(std::move(frame.error()));
    }
    std::optional<PageNumber> next;
    if (index + 1U < expected_pages) {
      auto overflow = OverflowPageView::Parse(frame->get().bytes(), geometry);
      if (!overflow.has_value()) {
        owner.Release(*slot);
        return fail(std::move(overflow.error()));
      }
      next = overflow->next_page();
      if (!next.has_value()) {
        owner.Release(*slot);
        return fail(Error::Corruption("B-tree overflow chain ends prematurely"));
      }
    }

    auto freed = FreeBtreePage(owner, geometry, current);
    if (!freed.has_value()) {
      owner.Release(*slot);
      return fail(std::move(freed.error()));
    }
    owner.Release(*slot);
    if (next.has_value()) {
      current = *next;
    }
  }
  return {};
}

namespace {

[[nodiscard]] Result<std::uint64_t> ClearBtreePage(MutationPageOwner& owner,
                                                   BtreePageGeometry geometry,
                                                   PageNumber page_number, std::size_t depth,
                                                   bool free_page) {
  if (depth >= kMaximumBtreeDepth || page_number.value() == 0U ||
      page_number.value() > owner.pager().page_count() || page_number == geometry.locking_page() ||
      (free_page && page_number == PageNumber{1})) {
    return std::unexpected(Error::Corruption("cleared B-tree page or depth is invalid"));
  }
  const bool already_owned = owner.Find(page_number).has_value();
  if (depth != 0U && already_owned) {
    return std::unexpected(Error::Corruption("cleared B-tree child aliases its ancestor path"));
  }
  auto slot = already_owned ? owner.Borrow(page_number) : owner.AcquireRead(page_number);
  if (!slot.has_value()) {
    return std::unexpected(std::move(slot.error()));
  }
  const TemporaryOwnedPage lease{owner, page_number, !already_owned};
  auto sole = owner.RequireSolePin(*slot);
  if (!sole.has_value()) {
    return std::unexpected(std::move(sole.error()));
  }
  auto frame = owner.Frame(*slot);
  if (!frame.has_value()) {
    return std::unexpected(std::move(frame.error()));
  }
  std::optional<BtreePageView> page;
  if (!TryParseFrameHeaderCached(frame->get(), page_number, geometry, page)) {
    auto parsed = BtreePageView::Parse(frame->get().bytes(), page_number, geometry);
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    page.emplace(*parsed);
  }
  if (!page.has_value()) {
    return std::unexpected(Error::Internal("cached B-tree header parse yielded no page view"));
  }
  const BtreePageView& page_view = *page;

  const std::size_t cell_count = page_view.cell_count();
  std::uint64_t cleared =
      page_view.is_table() && !page_view.is_leaf() ? 0U : static_cast<std::uint64_t>(cell_count);
  if (page_view.is_leaf()) {
    const ByteView page_bytes = frame->get().bytes();
    const std::byte* const base = page_bytes.data();
    const std::size_t ptr_off = (page_number == PageNumber{1} ? 100U : 0U) + 8U;
    const std::byte* const ptr_base = base + ptr_off;
    const std::size_t content_off = page_view.cell_content_offset().value();
    const std::size_t usable_size = geometry.usable_size().value();
    const std::size_t max_off = usable_size - 4U;
    const bool is_table = page_view.is_table();
    const std::size_t max_local = is_table ? geometry.maximum_table_leaf_local_payload().value()
                                           : geometry.maximum_index_local_payload().value();
    const std::size_t fast_max_b0 = std::min<std::size_t>(0x7FU, max_local);
    for (std::size_t index = 0U; index < cell_count; ++index) {
      std::uint16_t raw_off = 0U;
      std::memcpy(&raw_off, ptr_base + (index * 2U), sizeof(raw_off));
      const std::size_t offset =
          std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
      if (offset >= content_off && offset <= max_off) [[likely]] {
        const std::byte* const ptr = base + offset;
        const std::size_t avail = usable_size - offset;
        const auto b0 = std::to_integer<std::uint8_t>(ptr[0]);
        if (b0 <= fast_max_b0) [[likely]] {
          if (!is_table) {
            if (1U + static_cast<std::size_t>(b0) <= avail) [[likely]] {
              continue;
            }
          } else {
            std::size_t cursor = 2U;
            const auto r0 = std::to_integer<std::uint8_t>(ptr[1]);
            bool rid_ok = true;
            if (r0 >= 0x80U) {
              const auto r1 = std::to_integer<std::uint8_t>(ptr[2]);
              cursor = 3U;
              if (r1 >= 0x80U) {
                const auto r2 = std::to_integer<std::uint8_t>(ptr[3]);
                cursor = 4U;
                if (r2 >= 0x80U) {
                  rid_ok = (avail >= 5U && std::to_integer<std::uint8_t>(ptr[4]) < 0x80U);
                  cursor = 5U;
                }
              }
            }
            if (rid_ok && cursor + static_cast<std::size_t>(b0) <= avail) [[likely]] {
              continue;
            }
          }
        }
      }
      auto cell = page_view.cell(index);
      if (!cell.has_value()) {
        return std::unexpected(std::move(cell.error()));
      }
      auto overflow = ClearCellOverflow(owner, geometry, *cell);
      if (!overflow.has_value()) {
        return std::unexpected(std::move(overflow.error()));
      }
    }
  } else {
    const bool is_table = page_view.is_table();
    for (std::size_t index = 0U; index < cell_count; ++index) {
      PageNumber left_child{};
      if (is_table && page_view.TryReadInteriorChild(index, left_child)) [[likely]] {
        auto child = ClearBtreePage(owner, geometry, left_child, depth + 1U, true);
        if (!child.has_value()) {
          return std::unexpected(std::move(child.error()));
        }
        if (*child > (std::numeric_limits<std::uint64_t>::max)() - cleared) {
          return std::unexpected(Error::Corruption("cleared B-tree entry count overflows"));
        }
        cleared += *child;
        continue;
      }
      auto cell = page_view.cell(index);
      if (!cell.has_value()) {
        return std::unexpected(std::move(cell.error()));
      }
      if (!cell->left_child().has_value()) {
        return std::unexpected(Error::Corruption("cleared interior B-tree cell has no child"));
      }
      auto child = ClearBtreePage(owner, geometry, *cell->left_child(), depth + 1U, true);
      if (!child.has_value()) {
        return std::unexpected(std::move(child.error()));
      }
      if (*child > (std::numeric_limits<std::uint64_t>::max)() - cleared) {
        return std::unexpected(Error::Corruption("cleared B-tree entry count overflows"));
      }
      cleared += *child;
      auto overflow = ClearCellOverflow(owner, geometry, *cell);
      if (!overflow.has_value()) {
        return std::unexpected(std::move(overflow.error()));
      }
    }
  }
  if (!page_view.is_leaf()) {
    if (!page_view.rightmost_child().has_value()) {
      return std::unexpected(
          Error::Corruption("cleared interior B-tree page has no rightmost child"));
    }
    auto child = ClearBtreePage(owner, geometry, *page_view.rightmost_child(), depth + 1U, true);
    if (!child.has_value()) {
      return std::unexpected(std::move(child.error()));
    }
    if (*child > (std::numeric_limits<std::uint64_t>::max)() - cleared) {
      return std::unexpected(Error::Corruption("cleared B-tree entry count overflows"));
    }
    cleared += *child;
  }

  if (free_page) {
    auto freed = FreeBtreePage(owner, geometry, page_number);
    if (!freed.has_value()) {
      return std::unexpected(std::move(freed.error()));
    }
  } else {
    auto promoted = owner.Promote(*slot);
    if (!promoted.has_value()) {
      return std::unexpected(std::move(promoted.error()));
    }
    auto root = MutableBtreePage::Open(owner, *slot, geometry);
    if (!root.has_value()) {
      return std::unexpected(std::move(root.error()));
    }
    auto zeroed =
        root->Zero(page_view.is_table() ? BtreePageType::LeafTable : BtreePageType::LeafIndex);
    if (!zeroed.has_value()) {
      return std::unexpected(std::move(zeroed.error()));
    }
  }
  return cleared;
}

}  // namespace

Result<std::uint64_t> ClearBtree(MutationPageOwner& owner, BtreePageGeometry geometry,
                                 PageNumber root_page) {
  const std::uint64_t checkpoint = owner.operation_checkpoint();
  auto cleared = ClearBtreePage(owner, geometry, root_page, 0U, false);
  if (!cleared.has_value()) {
    owner.MarkRollbackRequiredAfter(cleared.error().code(), checkpoint);
  }
  return cleared;
}

Status DropBtree(MutationPageOwner& owner, BtreePageGeometry geometry, PageNumber root_page) {
  if (root_page.value() < 2U) {
    return std::unexpected(Error::Misuse("page one B-tree root cannot be dropped"));
  }
  const std::uint64_t checkpoint = owner.operation_checkpoint();
  auto cleared = ClearBtreePage(owner, geometry, root_page, 0U, true);
  if (!cleared.has_value()) {
    owner.MarkRollbackRequiredAfter(cleared.error().code(), checkpoint);
    return std::unexpected(std::move(cleared.error()));
  }
  return {};
}

Result<BtreeWriteWorkspace> BtreeWriteWorkspace::Create(ByteCount page_size,
                                                        MutableByteView rebuild_scratch) {
  if (page_size.value() < 512U || page_size.value() > 65536U ||
      !std::has_single_bit(page_size.value())) {
    return std::unexpected(
        Error::Misuse("B-tree workspace page size must be a power of two from 512 through 65536"));
  }
  if (rebuild_scratch.size() != page_size.value()) {
    return std::unexpected(
        Error::Misuse("B-tree workspace requires one borrowed reconstruction page"));
  }
  try {
    ByteBuffer cell_scratch{ByteCount{page_size.value() + 4U}};
    std::ranges::fill(cell_scratch.mutable_view().first(4U), std::byte{0});
    return BtreeWriteWorkspace{std::move(cell_scratch), rebuild_scratch};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

BtreeWriteWorkspace::BtreeWriteWorkspace(ByteBuffer cell_scratch,
                                         MutableByteView rebuild_scratch) noexcept
    : cell_scratch_(std::move(cell_scratch)), rebuild_scratch_(rebuild_scratch) {}

Result<MutableByteView> BtreeWriteWorkspace::AcquireBalanceParentOverflow(std::size_t slot,
                                                                          ByteCount page_size) {
  if (slot >= balance_parent_overflow_scratch_.size()) {
    return std::unexpected(Error::Misuse("balance parent overflow scratch slot is out of range"));
  }
  std::optional<ByteBuffer>& buffer = balance_parent_overflow_scratch_[slot];
  if (!buffer.has_value() || buffer->size() != page_size) {
    try {
      buffer.emplace(page_size);
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }
  return buffer->mutable_view();
}

}  // namespace modern_sqlite::btree_internal
