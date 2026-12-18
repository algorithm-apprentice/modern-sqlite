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

Status MutationPageOwner::CheckActive() const {
  if (pager_ == nullptr || !pager_->in_write_transaction() ||
      pager_->state() == PagerState::WriterFinished ||
      pager_->write_transaction_generation() != generation_) {
    return std::unexpected(
        SchemaChanged("mutation page owner belongs to an obsolete write transaction"));
  }
  if (const auto failure = pager_->write_failure_code(); failure.has_value()) {
    return std::unexpected(
        MakeError(*failure, "mutation page owner requires transaction rollback"));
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
    return std::unexpected(Corruption("mutation operation acquired one page more than once"));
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
    return std::unexpected(Corruption("mutation operation acquired one page more than once"));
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
      return fail(Misuse("write handoff requires all staged cells to be consumed"));
    }
    if (const auto* write = std::get_if<WritePagePin>(&page.pin);
        write != nullptr && !write->sole()) {
      return fail(Misuse("write handoff requires live exclusive page pins"));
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
    return fail(Misuse("mutation page slot is out of range"));
  }
  OwnedPage& page = pages_[slot];
  if (page.staged_count != 0U) {
    return fail(Misuse("write handoff requires all staged cells to be consumed"));
  }
  auto* write = std::get_if<WritePagePin>(&page.pin);
  if (write == nullptr) {
    return {};
  }
  if (!write->sole()) {
    return fail(Misuse("write handoff requires live exclusive page pins"));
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
    return std::unexpected(Misuse("mutation operation does not own the borrowed page"));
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
    return std::unexpected(Misuse("mutation page slot is out of range"));
  }
  OwnedPage& page = pages_[slot];
  if (auto* write = std::get_if<WritePagePin>(&page.pin); write != nullptr) {
    return pager_->WritePage(*write);
  }
  auto* read = std::get_if<ReadPagePin>(&page.pin);
  if (read == nullptr) {
    return std::unexpected(Misuse("mutation page slot is empty"));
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
    return std::unexpected(Misuse("mutation page slot is out of range"));
  }
  const OwnedPage& page = pages_[slot];
  if (const auto* read = std::get_if<ReadPagePin>(&page.pin); read != nullptr) {
    return read->sole()
               ? Status{}
               : Status{std::unexpected(Busy("B-tree mutation requires the sole page pin"))};
  }
  if (const auto* write = std::get_if<WritePagePin>(&page.pin); write != nullptr) {
    return write->sole()
               ? Status{}
               : Status{std::unexpected(Busy("B-tree mutation requires the sole page pin"))};
  }
  return std::unexpected(Misuse("mutation page slot is empty"));
}

Status MutationPageOwner::PermutePageNumbers(std::span<const MutationPageRekey> pages) {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (pages.size() > 5U) {
    return std::unexpected(Misuse("mutation page permutation supports at most five pages"));
  }

  std::array<PageNumberRekey, 5> pager_rekeys{};
  bool changes_page_number = false;
  for (std::size_t index = 0U; index < pages.size(); ++index) {
    const MutationPageRekey& rekey = pages[index];
    if (rekey.owner_slot >= pages_.size()) {
      return std::unexpected(Misuse("mutation page permutation slot is out of range"));
    }
    auto* pin = std::get_if<WritePagePin>(&pages_[rekey.owner_slot].pin);
    if (pin == nullptr) {
      return std::unexpected(Misuse("mutation page permutation requires writable owned pages"));
    }
    for (std::size_t prior = 0U; prior < index; ++prior) {
      if (pages[prior].owner_slot == rekey.owner_slot) {
        return std::unexpected(Misuse("mutation page permutation contains duplicate slots"));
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
      return std::unexpected(Internal("mutation page permutation lost a writable pin"));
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

Result<std::reference_wrapper<const PageFrame>> MutationPageOwner::Frame(std::size_t slot) const {
  if (slot >= pages_.size()) {
    return std::unexpected(Misuse("mutation page slot is out of range"));
  }
  const OwnedPage& page = pages_[slot];
  if (const auto* read = std::get_if<ReadPagePin>(&page.pin); read != nullptr) {
    return std::cref(read->frame());
  }
  if (const auto* write = std::get_if<WritePagePin>(&page.pin); write != nullptr) {
    return std::cref(write->frame());
  }
  return std::unexpected(Misuse("mutation page slot is empty"));
}

Result<MutableByteView> MutationPageOwner::MutableBytes(std::size_t slot) {
  if (!IsActiveFast()) [[unlikely]] {
    auto active = CheckActive();
    if (!active.has_value()) {
      return std::unexpected(std::move(active.error()));
    }
  }
  if (slot >= pages_.size()) {
    return std::unexpected(Misuse("mutation page slot is out of range"));
  }
  auto* write = std::get_if<WritePagePin>(&pages_[slot].pin);
  if (write == nullptr) {
    return std::unexpected(Misuse("mutation page is not writable"));
  }
  return write->mutable_bytes();
}

std::optional<std::size_t> MutationPageOwner::Find(PageNumber page_number) const noexcept {
  for (std::uint32_t mask = occupied_mask_; mask != 0U; mask &= mask - 1U) {
    const auto slot = static_cast<std::size_t>(std::countr_zero(mask));
    if (pages_[slot].page_number == page_number) {
      return slot;
    }
  }
  return std::nullopt;
}

bool MutationPageOwner::IsWritable(std::size_t slot) const noexcept {
  return slot < pages_.size() && std::holds_alternative<WritePagePin>(pages_[slot].pin);
}

void MutationPageOwner::MarkRollbackRequiredAfter(ErrorCode code,
                                                  std::uint64_t checkpoint) noexcept {
  if (mutation_sequence_ != checkpoint) {
    pager_->ReportWriteCoordinatorFailure(code);
  }
}

Result<std::size_t> MutationPageOwner::EmptySlot() const {
  if (occupied_mask_ == 0xffffffffU) {
    return std::unexpected(TooLarge("mutation operation exceeded its bounded page ownership"));
  }
  return static_cast<std::size_t>(std::countr_one(occupied_mask_));
}

Result<AllocatedBtreePage> AllocateBtreePage(MutationPageOwner& owner, BtreePageGeometry geometry,
                                             std::optional<PageNumber> nearby) {
  if (nearby.has_value() && nearby->value() == 0U) {
    return std::unexpected(Misuse("B-tree allocation nearby page is invalid"));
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
    return std::unexpected(Corruption("database freelist count exceeds its page count"));
  }

  if (free_count != 0U) {
    owner.NoteMutation();
    Store32(*page_one, 36U, free_count - 1U);
    const PageNumber trunk_page{Load32(*page_one, 32U)};
    if (trunk_page.value() < 2U || trunk_page.value() > page_count ||
        trunk_page == geometry.locking_page()) {
      return fail(Corruption("database freelist trunk reference is invalid"));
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
      return fail(Corruption("database freelist leaf reference is invalid"));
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
      return fail(TooLarge("database page-number space is exhausted"));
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
    return std::unexpected(Corruption("attempted to free an invalid B-tree page"));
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
    return std::unexpected(Corruption("database freelist count overflows"));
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
      return fail(Corruption("database freelist trunk reference is invalid"));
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
      return fail(Misuse("freelist trunk page image has the wrong size"));
    }
    const std::uint32_t raw_next_trunk = Load32(trunk_ro, 0U);
    if (raw_next_trunk != 0U && !IsValidPageReference(PageNumber{raw_next_trunk}, geometry)) {
      return fail(Corruption("freelist trunk has an invalid next-trunk reference"));
    }
    const std::uint32_t raw_leaf_count = Load32(trunk_ro, 4U);
    const std::size_t maximum_leaf_count = geometry.usable_size().value() / 4U - 2U;
    if (raw_leaf_count > maximum_leaf_count) {
      return fail(Corruption("freelist trunk leaf count exceeds the usable region"));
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
        return fail(Corruption("freelist trunk has an invalid leaf-page reference"));
      }
      if (raw_be == target_be) [[unlikely]] {
        return fail(Corruption("database page is already on the freelist"));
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
    return std::unexpected(TooLarge("table payload exceeds SQLite's limit"));
  }
  std::array<std::byte, 9> payload_size_varint{};
  auto payload_size = EncodeSqliteVarint(payload.size(), MutableByteView{payload_size_varint});
  if (!payload_size.has_value()) {
    return std::unexpected(Misuse("table payload size cannot be encoded"));
  }
  std::array<std::byte, 9> rowid_varint{};
  auto encoded_rowid =
      EncodeSqliteVarint(std::bit_cast<std::uint64_t>(rowid), MutableByteView{rowid_varint});
  if (!encoded_rowid.has_value()) {
    return std::unexpected(Misuse("table rowid cannot be encoded"));
  }

  const std::size_t local = LocalPayloadSize(geometry, BtreePageType::LeafTable, payload.size());
  const bool overflow = local < payload.size();
  const std::size_t unpadded_size = payload_size->value() + encoded_rowid->value() + local +
                                    (overflow ? sizeof(std::uint32_t) : 0U);
  const std::size_t encoded_size = std::max<std::size_t>(4U, unpadded_size);
  MutableByteView output = workspace.cell_scratch();
  if (encoded_size > output.size()) {
    return std::unexpected(Corruption("formatted table cell exceeds SQLite's scratch page"));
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
    return std::unexpected(Misuse("index cell kind and child metadata do not match"));
  }
  if (left_child.has_value() && !IsValidPageReference(*left_child, geometry)) {
    return std::unexpected(Corruption("index cell has an invalid left child"));
  }
  if (payload.size() > kMaximumPayloadSize) {
    return std::unexpected(TooLarge("index payload exceeds SQLite's limit"));
  }
  std::array<std::byte, 9> payload_size_varint{};
  auto payload_size = EncodeSqliteVarint(payload.size(), MutableByteView{payload_size_varint});
  if (!payload_size.has_value()) {
    return std::unexpected(Misuse("index payload size cannot be encoded"));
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
    return std::unexpected(Corruption("formatted index cell exceeds SQLite's scratch page"));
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
               : Status{std::unexpected(Corruption("B-tree cell is missing its overflow chain"))};
  }
  if (cell.local_payload().size() >= cell.payload_size().value()) {
    return std::unexpected(Corruption("B-tree cell has an unexpected overflow reference"));
  }
  const std::size_t remaining = cell.payload_size().value() - cell.local_payload().size();
  const std::size_t capacity = geometry.overflow_payload_capacity().value();
  const std::size_t expected_pages = 1U + (remaining - 1U) / capacity;
  if (expected_pages > owner.pager().page_count()) {
    return std::unexpected(Corruption("B-tree overflow chain cannot fit in the database"));
  }

  const std::uint64_t checkpoint = owner.mutation_sequence();
  const auto fail = [&owner, checkpoint](Error error) -> Status {
    owner.MarkRollbackRequiredAfter(error.code(), checkpoint);
    return std::unexpected(std::move(error));
  };
  PageNumber current = *cell.first_overflow_page();
  for (std::size_t index = 0U; index < expected_pages; ++index) {
    if (owner.Find(current).has_value()) {
      return fail(Corruption("overflow page aliases another mutation page"));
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
        return fail(Corruption("B-tree overflow chain ends prematurely"));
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
    return std::unexpected(Corruption("cleared B-tree page or depth is invalid"));
  }
  const bool already_owned = owner.Find(page_number).has_value();
  if (depth != 0U && already_owned) {
    return std::unexpected(Corruption("cleared B-tree child aliases its ancestor path"));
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
    return std::unexpected(Internal("cached B-tree header parse yielded no page view"));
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
          return std::unexpected(Corruption("cleared B-tree entry count overflows"));
        }
        cleared += *child;
        continue;
      }
      auto cell = page_view.cell(index);
      if (!cell.has_value()) {
        return std::unexpected(std::move(cell.error()));
      }
      if (!cell->left_child().has_value()) {
        return std::unexpected(Corruption("cleared interior B-tree cell has no child"));
      }
      auto child = ClearBtreePage(owner, geometry, *cell->left_child(), depth + 1U, true);
      if (!child.has_value()) {
        return std::unexpected(std::move(child.error()));
      }
      if (*child > (std::numeric_limits<std::uint64_t>::max)() - cleared) {
        return std::unexpected(Corruption("cleared B-tree entry count overflows"));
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
      return std::unexpected(Corruption("cleared interior B-tree page has no rightmost child"));
    }
    auto child = ClearBtreePage(owner, geometry, *page_view.rightmost_child(), depth + 1U, true);
    if (!child.has_value()) {
      return std::unexpected(std::move(child.error()));
    }
    if (*child > (std::numeric_limits<std::uint64_t>::max)() - cleared) {
      return std::unexpected(Corruption("cleared B-tree entry count overflows"));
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
    return std::unexpected(Misuse("page one B-tree root cannot be dropped"));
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
        Misuse("B-tree workspace page size must be a power of two from 512 through 65536"));
  }
  if (rebuild_scratch.size() != page_size.value()) {
    return std::unexpected(Misuse("B-tree workspace requires one borrowed reconstruction page"));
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

MutableByteView BtreeWriteWorkspace::cell_scratch_with_prefix() noexcept {
  return cell_scratch_.mutable_view();
}

MutableByteView BtreeWriteWorkspace::cell_scratch() noexcept {
  return cell_scratch_.mutable_view().subspan(4U);
}

MutableByteView BtreeWriteWorkspace::rebuild_scratch() noexcept { return rebuild_scratch_; }

Result<MutableByteView> BtreeWriteWorkspace::AcquireBalanceParentOverflow(std::size_t slot,
                                                                          ByteCount page_size) {
  if (slot >= balance_parent_overflow_scratch_.size()) {
    return std::unexpected(Misuse("balance parent overflow scratch slot is out of range"));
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

Result<MutableBtreePage> MutableBtreePage::Open(MutationPageOwner& owner, std::size_t owner_slot,
                                                BtreePageGeometry geometry) {
  auto active = owner.CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (!owner.IsWritable(owner_slot)) {
    return std::unexpected(Misuse("mutable B-tree page requires a writable owned page"));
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
    return std::unexpected(Internal("cached B-tree header parse yielded no page view"));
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
      return std::unexpected(Corruption("B-tree free-space accounting is inconsistent"));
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
    return std::unexpected(Misuse("mutable B-tree page requires a writable owned page"));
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
    return std::unexpected(Misuse("mutable B-tree page requires a writable owned page"));
  }
  auto frame = owner.Frame(owner_slot);
  if (!frame.has_value()) {
    return std::unexpected(std::move(frame.error()));
  }
  if (frame->get().bytes().size() != geometry.page_size().value()) {
    return std::unexpected(Misuse("mutable B-tree page has the wrong page size"));
  }
  if (frame->get().page_number() == PageNumber{1} && type != BtreePageType::LeafTable &&
      type != BtreePageType::InteriorTable) {
    return std::unexpected(Corruption("database page one must contain a table B-tree"));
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
    return std::unexpected(Corruption("database page one must contain a table B-tree"));
  }
  const bool leaf = type == BtreePageType::LeafIndex || type == BtreePageType::LeafTable;
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  const std::size_t header_size = leaf ? 8U : 12U;
  if (header_offset_ + header_size > geometry_.usable_size().value()) {
    return std::unexpected(Corruption("B-tree page header exceeds the usable region"));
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
    return std::unexpected(Misuse("B-tree page with staged cells cannot be defragmented"));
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
      return std::unexpected(Corruption("B-tree freeblock exceeds the usable region"));
    }
    if (first_freeblock != 0U) {
      const std::size_t second_freeblock = Load16(*bytes, first_freeblock);
      if (second_freeblock > usable_size - 4U) {
        return std::unexpected(Corruption("B-tree freeblock exceeds the usable region"));
      }
      if (second_freeblock == 0U || Load16(*bytes, second_freeblock) == 0U) {
        std::size_t second_size = 0U;
        std::size_t combined_size = Load16(*bytes, first_freeblock + 2U);
        std::size_t top = Load16(*bytes, header_offset_ + 5U);
        if (top == 0U && usable_size == 65536U) {
          top = 65536U;
        }
        if (top >= first_freeblock) {
          return std::unexpected(Corruption("B-tree freeblock precedes its content area"));
        }
        if (second_freeblock != 0U) {
          if (first_freeblock + combined_size > second_freeblock) {
            return std::unexpected(Corruption("B-tree freeblocks overlap"));
          }
          second_size = Load16(*bytes, second_freeblock + 2U);
          if (second_freeblock + second_size > usable_size) {
            return std::unexpected(Corruption("B-tree freeblock exceeds the usable region"));
          }
          std::memmove(bytes->data() + static_cast<std::ptrdiff_t>(first_freeblock + combined_size +
                                                                   second_size),
                       bytes->data() + static_cast<std::ptrdiff_t>(first_freeblock + combined_size),
                       second_freeblock - (first_freeblock + combined_size));
          combined_size += second_size;
        } else if (first_freeblock + combined_size > usable_size) {
          return std::unexpected(Corruption("B-tree freeblock exceeds the usable region"));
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
              Corruption("B-tree free-space total changed during defragmentation"));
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
    return std::unexpected(Misuse("B-tree rebuild scratch has the wrong size"));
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
      return std::unexpected(Corruption("B-tree cell cannot be defragmented safely"));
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
    return std::unexpected(Corruption("B-tree free-space total changed during defragmentation"));
  }
  Store16(*bytes, BigEndian16{.offset = header_offset_ + 1U, .value = 0U});
  Store16(*bytes, BigEndian16{.offset = header_offset_ + 5U, .value = content});
  (*bytes)[header_offset_ + 7U] = std::byte{0};
  std::ranges::fill(bytes->subspan(pointer_end, content - pointer_end), std::byte{0});
  if (maximum_fragments < std::to_integer<std::uint8_t>((*bytes)[header_offset_ + 7U])) {
    return std::unexpected(Corruption("B-tree defragmentation left too many fragments"));
  }
  return {};
}

Result<std::size_t> MutableBtreePage::AllocateSpace(std::size_t size,
                                                    BtreeWriteWorkspace& workspace) {
  if (size < 4U || size >= geometry_.usable_size().value() - 8U) {
    return std::unexpected(Misuse("B-tree cell size is outside SQLite's page-local range"));
  }
  if (staged_count_ != 0U) {
    return std::unexpected(Misuse("B-tree page with staged cells cannot allocate local space"));
  }
  if (size + 2U > free_bytes_) {
    return std::unexpected(Misuse("B-tree page does not have enough free space"));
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
    return std::unexpected(Corruption("B-tree unallocated region is malformed"));
  }

  if (Load16(*bytes, header_offset_ + 1U) != 0U && gap + 2U <= top) {
    auto freeblock = FindFreeblock(size);
    if (!freeblock.has_value()) {
      return std::unexpected(std::move(freeblock.error()));
    }
    if (freeblock->has_value()) {
      if (**freeblock <= gap) {
        return std::unexpected(Corruption("B-tree freeblock overlaps the pointer array"));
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
      return std::unexpected(Corruption("B-tree defragmentation did not create enough space"));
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
    return std::unexpected(Corruption("freed B-tree cell range is invalid"));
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
        return std::unexpected(Corruption("B-tree freeblock chain is unordered"));
      }
      pointer = next;
    }
    if (next > geometry_.usable_size().value() - 4U) {
      return std::unexpected(Corruption("B-tree freeblock exceeds the usable region"));
    }
    if (next != 0U && end + 3U >= next) {
      fragments = next - end;
      if (end > next) {
        return std::unexpected(Corruption("B-tree freeblocks overlap"));
      }
      const std::size_t next_size = Load16(bytes, next + 2U);
      if (next_size > geometry_.usable_size().value() - next) {
        return std::unexpected(Corruption("B-tree freeblock size is invalid"));
      }
      end = next + next_size;
      size = end - start;
      next = Load16(bytes, next);
    }
    if (pointer > header_offset_ + 1U) {
      const std::size_t pointer_size = Load16(bytes, pointer + 2U);
      if (pointer_size > geometry_.usable_size().value() - pointer) {
        return std::unexpected(Corruption("B-tree freeblock size is invalid"));
      }
      const std::size_t pointer_end = pointer + pointer_size;
      if (pointer_end + 3U >= start) {
        if (pointer_end > start) {
          return std::unexpected(Corruption("B-tree freeblocks overlap"));
        }
        fragments += start - pointer_end;
        size = end - pointer;
        start = pointer;
      }
    }
    const std::size_t recorded_fragments =
        std::to_integer<std::uint8_t>(bytes[header_offset_ + 7U]);
    if (fragments > recorded_fragments) {
      return std::unexpected(Corruption("B-tree fragment count is inconsistent"));
    }
    bytes[header_offset_ + 7U] = static_cast<std::byte>(recorded_fragments - fragments);
  }

  std::size_t content = Load16(bytes, header_offset_ + 5U);
  if (content == 0U && geometry_.usable_size().value() == 65536U) {
    content = 65536U;
  }
  if (start <= content) {
    if (start != content || pointer != header_offset_ + 1U) {
      return std::unexpected(Corruption("B-tree free range overlaps the unallocated region"));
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
    return std::unexpected(Misuse("dropped B-tree cell index is out of range"));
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
    return std::unexpected(Misuse("overwritten B-tree cell index is out of range"));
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
    return std::unexpected(Misuse("B-tree payload overwrite requires the same logical size"));
  }
  if (!payload.empty()) {
    const std::less<> before;
    const bool aliases_page = before(payload.data(), bytes->data() + bytes->size()) &&
                              before(bytes->data(), payload.data() + payload.size());
    if (aliases_page) {
      const MutableByteView scratch = workspace.cell_scratch();
      if (scratch.size() < payload.size()) {
        return std::unexpected(Misuse("aliased B-tree payload exceeds retained scratch"));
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
    return std::unexpected(Corruption("B-tree payload size metadata is inconsistent"));
  }
  payload_offset += encoded_payload_size->bytes_consumed.value();
  if (type_ == BtreePageType::LeafTable) {
    const auto rowid = DecodeSqliteVarint(bytes->subspan(payload_offset));
    if (!rowid.has_value()) {
      return std::unexpected(Corruption("table leaf rowid is truncated"));
    }
    payload_offset += rowid->bytes_consumed.value();
  }

  const std::size_t local = cell->local_payload().size();
  if (payload_offset > bytes->size() || local > bytes->size() - payload_offset) {
    return std::unexpected(Corruption("B-tree local payload range is invalid"));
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
      return fail(Corruption("B-tree overflow chain is missing or aliases a mutation page"));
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
        return fail(Corruption("B-tree overflow chain ends prematurely"));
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
    return std::unexpected(Misuse("inserted B-tree cell index is out of range"));
  }
  if (!cell_trusted) {
    auto valid = ValidateCellImage(cell, left_child);
    if (!valid.has_value()) {
      return valid;
    }
  }

  if (staged_count_ != 0U || cell.size() + 2U > free_bytes_) {
    if (staged_count_ >= kStagedCellSlots - 1U) {
      return std::unexpected(TooLarge("B-tree page exceeded SQLite's staged-cell bound"));
    }
    ByteView staged = cell;
    MutableByteView writable_staged;
    if (!staged_copy.empty()) {
      if (staged_copy.size() < cell.size()) {
        return std::unexpected(Misuse("staged B-tree cell buffer is too small"));
      }
      std::memmove(staged_copy.data(), cell.data(), cell.size());
      writable_staged = staged_copy.first(cell.size());
      staged = ByteView{writable_staged};
    }
    if (left_child.has_value()) {
      if (staged_copy.empty()) {
        return std::unexpected(
            Misuse("staged interior B-tree cell requires writable copied storage"));
      }
      Store32(staged_copy, 0U, left_child->value());
    }
    if (staged_count_ != 0U) {
      const StagedCell prior = staged_cells_[staged_count_ - 1U].value_or(
          StagedCell{.index = 0U, .bytes = {}, .writable_bytes = {}});
      if (prior.bytes.empty()) {
        return std::unexpected(Corruption("staged B-tree cell state is inconsistent"));
      }
      if (index != prior.index + 1U) {
        return std::unexpected(Corruption("staged B-tree cells are not adjacent and ordered"));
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
    return std::unexpected(Misuse("leaf B-tree pages have no rightmost child"));
  }
  if (!IsValidPageReference(child, geometry_)) {
    return std::unexpected(Corruption("B-tree page has an invalid rightmost child"));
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
    return std::unexpected(Misuse("rebuilt B-tree cells use different page geometry"));
  }
  if (first > cells.size() || count > cells.size() - first) {
    return std::unexpected(Misuse("rebuilt B-tree cell range is invalid"));
  }
  const std::size_t maximum_cells = (geometry_.page_size().value() - 8U) / 6U;
  if (count > maximum_cells) {
    return std::unexpected(Corruption("rebuilt B-tree page has too many cells"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  const MutableByteView scratch = workspace.rebuild_scratch();
  if (scratch.size() != bytes->size()) {
    return std::unexpected(Misuse("B-tree rebuild scratch has the wrong size"));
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
    return std::unexpected(Misuse("rebuilt B-tree cells use different page geometry"));
  }
  if (first > cells.size() || count > cells.size() - first) {
    return std::unexpected(Misuse("rebuilt B-tree cell range is invalid"));
  }
  const std::size_t maximum_cells = (geometry_.page_size().value() - 8U) / 6U;
  if (count > maximum_cells) {
    return std::unexpected(Corruption("rebuilt B-tree page has too many cells"));
  }
  auto bytes = Bytes();
  if (!bytes.has_value()) {
    return std::unexpected(std::move(bytes.error()));
  }
  if (target_copy.size() != bytes->size()) {
    return std::unexpected(Misuse("B-tree rebuild snapshot has the wrong size"));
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
          return std::unexpected(Corruption("rebuilt B-tree cells exceed the usable page"));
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
          return std::unexpected(Corruption("rebuilt interior B-tree cell is truncated"));
        }
        left_child = PageNumber{Load32(*resolved, 0U)};
      }
      auto valid = ValidateCellImage(*resolved, left_child);
      if (!valid.has_value()) {
        return valid;
      }
      if (resolved->size() > geometry_.usable_size().value() - total_size) {
        return std::unexpected(Corruption("rebuilt B-tree cells exceed the usable page"));
      }
      total_size += resolved->size();
    }
  }
  if (pointer_end > geometry_.usable_size().value() ||
      total_size > geometry_.usable_size().value() - pointer_end) {
    return std::unexpected(Corruption("rebuilt B-tree cells do not fit on the page"));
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
          return std::unexpected(Corruption("rebuilt B-tree cells exceed the usable page"));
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
          return std::unexpected(Corruption("rebuilt B-tree cells exceed the usable page"));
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
        return std::unexpected(Corruption("rebuilt B-tree cells exceed the usable page"));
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
    return std::unexpected(Corruption("rebuilt B-tree cell sizes disagree with page free space"));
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
    return std::unexpected(Corruption("B-tree cell content offset is invalid"));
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
      return std::unexpected(Corruption("B-tree freeblock chain is invalid"));
    }
    const std::size_t fb_sz = Load16(dst, fb + 2U);
    if (fb_sz < 4U || fb_sz > usable_size - fb) {
      return std::unexpected(Corruption("B-tree freeblock size is invalid"));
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
        return std::unexpected(Corruption("edited B-tree cell range exceeds the target page"));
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
      return std::unexpected(Corruption("B-tree freeblocks overlap"));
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
    return std::unexpected(Corruption("B-tree fragment count is inconsistent"));
  }
  dst[header_offset_ + 7U] = static_cast<std::byte>(recorded_frags - absorbed_frags);

  std::size_t fb_begin = 0U;
  const std::size_t first_s = intervals[0] >> 16U;
  const std::size_t first_sz = intervals[0] & 0xFFFFU;
  if (first_s <= content) {
    if (first_s < content) {
      return std::unexpected(Corruption("B-tree free range overlaps the unallocated region"));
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
