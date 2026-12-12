#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "storage/btree/writer_internal.hpp"
#include "tests/support/aligned_allocation.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"
#include "tests/unit/storage/btree/database_test_support.hpp"

namespace {

// BYTE_VECTOR_RESIZABLE_SCRATCH: WritableCursor grows decoded overflow keys in place.
using ResizablePayloadScratch = std::vector<std::byte>;

std::atomic<std::size_t> allocation_index = 0;
std::atomic<std::size_t> reconstruction_allocations = 0;
std::atomic<std::size_t> cell_allocations = 0;
std::optional<std::size_t> failing_allocation;

[[nodiscard]] std::size_t RecordAllocation(std::size_t size) noexcept {
  constexpr std::size_t kPageBytes = modern_sqlite::test::kWritePagerPageSize;
  constexpr std::size_t kBufferHeader = modern_sqlite::ByteBuffer::kAllocationHeaderBytes;
  if (size == kPageBytes || size == kPageBytes + kBufferHeader) {
    reconstruction_allocations.fetch_add(1, std::memory_order_relaxed);
  } else if (size == kPageBytes + 4U || size == kPageBytes + 4U + kBufferHeader) {
    cell_allocations.fetch_add(1, std::memory_order_relaxed);
  }
  return allocation_index.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] void* Allocate(std::size_t size) {
  const std::size_t index = RecordAllocation(size);
  if (failing_allocation == index) {
    throw std::bad_alloc{};
  }
  if (void* memory = std::malloc(size == 0U ? 1U : size); memory != nullptr) {
    return memory;
  }
  throw std::bad_alloc{};
}

[[nodiscard]] void* AllocateAligned(std::size_t size, std::size_t alignment) {
  const std::size_t index = RecordAllocation(size);
  if (failing_allocation == index) {
    throw std::bad_alloc{};
  }
  void* memory = nullptr;
  if (modern_sqlite::test_support::AllocateAligned(&memory, alignment,
                                                   size == 0U ? alignment : size) == 0) {
    return memory;
  }
  throw std::bad_alloc{};
}

void Arm(std::optional<std::size_t> failure) noexcept {
  allocation_index.store(0, std::memory_order_relaxed);
  reconstruction_allocations.store(0, std::memory_order_relaxed);
  cell_allocations.store(0, std::memory_order_relaxed);
  failing_allocation = failure;
}

[[nodiscard]] std::size_t Disarm() noexcept {
  failing_allocation.reset();
  return allocation_index.load(std::memory_order_relaxed);
}

struct Outcome {
  std::size_t allocations = 0;
  bool succeeded = false;
  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool invariant_holds = false;
};

[[nodiscard]] modern_sqlite::ByteBuffer FilledBuffer(std::size_t size, std::byte value) {
  modern_sqlite::ByteBuffer buffer{modern_sqlite::ByteCount{size}};
  std::ranges::fill(buffer.mutable_view(), value);
  return buffer;
}

[[nodiscard]] modern_sqlite::ByteBuffer TableDivider(modern_sqlite::PageNumber left_child,
                                                     std::int64_t rowid) {
  std::array<std::byte, 9> encoded_rowid{};
  const auto encoded = modern_sqlite::EncodeSqliteVarint(
      std::bit_cast<std::uint64_t>(rowid), modern_sqlite::MutableByteView{encoded_rowid});
  if (!encoded.has_value()) {
    return {};
  }
  modern_sqlite::ByteBuffer cell{
      modern_sqlite::ByteCount{sizeof(std::uint32_t) + encoded->value()}};
  modern_sqlite::StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{cell.mutable_view().data(),
                                                  sizeof(std::uint32_t)},
      left_child.value());
  std::ranges::copy(
      std::span{encoded_rowid}.first(encoded->value()),
      cell.mutable_view().begin() + static_cast<std::ptrdiff_t>(sizeof(std::uint32_t)));
  return cell;
}

template <typename Runner>
[[nodiscard]] bool ExhaustAllocations(Runner&& runner) {
  const Outcome baseline = runner(std::nullopt);
  if (!baseline.succeeded || !baseline.invariant_holds || baseline.allocations == 0U) {
    return false;
  }
  for (std::size_t failure = 0; failure < baseline.allocations; ++failure) {
    const Outcome outcome = runner(failure);
    if (outcome.succeeded || outcome.error != modern_sqlite::ErrorCode::OutOfMemory ||
        !outcome.invariant_holds) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] Outcome RunOverflowSeek(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }

  const std::array<modern_sqlite::IndexColumnOrder, 1> columns{
      modern_sqlite::IndexColumnOrder{modern_sqlite::BinaryCollation()},
  };
  const modern_sqlite::RecordCodecOptions options{.schema_format =
                                                      modern_sqlite::RecordSchemaFormat::Four};
  modern_sqlite::PageNumber root_page;
  std::array<modern_sqlite::SqlValue, 1> key{
      modern_sqlite::SqlValue::Blob(modern_sqlite::ByteBuffer{modern_sqlite::ByteCount{2'000}}),
  };
  if (!modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                   pager->header()->usable_size());
    modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
    auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
        pager->page_size(), workspace_reconstruction_scratch.mutable_view());
    if (!geometry.has_value() || !workspace.has_value()) {
      return {};
    }
    const auto root = modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    const auto record = modern_sqlite::EncodeRecord(key);
    if (!root.has_value() || !record.has_value()) {
      return {};
    }
    root_page = root->page_number;
    auto page = modern_sqlite::btree_internal::MutableBtreePage::Initialize(
        owner, root->owner_slot, *geometry, modern_sqlite::BtreePageType::LeafIndex);
    const auto cell = modern_sqlite::btree_internal::FillIndexCell(
        owner, *geometry, *workspace, record->view(), modern_sqlite::BtreePageType::LeafIndex,
        std::nullopt);
    if (!page.has_value() || !cell.has_value() ||
        !page->InsertCell(0U, cell->bytes, std::nullopt, {}, *workspace).has_value()) {
      return {};
    }
  }
  if (!pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  bool invariant = false;
  std::size_t allocations = 0;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor =
        modern_sqlite::test::OpenWritableIndexCursor(*database, owner, root_page, columns, options);
    if (!cursor.has_value()) {
      return {};
    }
    ResizablePayloadScratch scratch;
    Arm(failure);
    const auto found = cursor->SeekIndex(key, scratch);
    allocations = Disarm();
    succeeded = found.has_value();
    error = found.has_value() ? modern_sqlite::ErrorCode::Generic : found.error().code();
    invariant = found.has_value()
                    ? found->exact
                    : cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Fault &&
                          owner.size() == 1U;
  }
  invariant = invariant && pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = invariant,
  };
}

[[nodiscard]] Outcome RunOverflowFormat(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<modern_sqlite::Pager> pager = modern_sqlite::test::OpenWritePager(vfs, 64U);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  if (!modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{modern_sqlite::ByteCount{512}};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      modern_sqlite::ByteCount{512}, workspace_reconstruction_scratch.mutable_view());
  if (!workspace.has_value()) {
    return {};
  }
  const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                 pager->header()->usable_size());
  if (!geometry.has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer payload = FilledBuffer(2'000U, std::byte{0x6a});

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    Arm(failure);
    const auto formatted = modern_sqlite::btree_internal::FillTableLeafCell(
        owner, *geometry, *workspace, 7, payload.view());
    allocations = Disarm();
    succeeded = formatted.has_value();
    error = formatted.has_value() ? modern_sqlite::ErrorCode::Generic : formatted.error().code();
  }
  const bool rolled_back = pager->Rollback().has_value();
  const modern_sqlite::ByteView restored = vfs.database_bytes();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = rolled_back && std::ranges::equal(original.view(), restored),
  };
}

[[nodiscard]] Outcome RunFreelistLeafMark(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<modern_sqlite::Pager> pager = modern_sqlite::test::OpenWritePager(vfs, 64U);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  if (!modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                 pager->header()->usable_size());
  if (!geometry.has_value()) {
    return {};
  }

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  bool failure_latched = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto second = modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    auto third = modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    if (!second.has_value() || !third.has_value() ||
        !modern_sqlite::btree_internal::FreeBtreePage(owner, *geometry, second->page_number)
             .has_value()) {
      return {};
    }

    Arm(failure);
    const auto freed =
        modern_sqlite::btree_internal::FreeBtreePage(owner, *geometry, third->page_number);
    allocations = Disarm();
    succeeded = freed.has_value();
    error = freed.has_value() ? modern_sqlite::ErrorCode::Generic : freed.error().code();
    failure_latched =
        freed.has_value() || pager->write_failure_code() == modern_sqlite::ErrorCode::OutOfMemory;
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = failure_latched && rolled_back &&
                         std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] bool CellArrayPageEditingAllocatesNothing() {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<modern_sqlite::Pager> pager = modern_sqlite::test::OpenWritePager(vfs, 64U);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                 pager->header()->usable_size());
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!geometry.has_value() || !workspace.has_value()) {
    return false;
  }
  auto cells = modern_sqlite::btree_internal::CellArray::Create(*geometry);
  if (!cells.has_value()) {
    return false;
  }

  bool succeeded = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto slot = owner.AcquireWrite(modern_sqlite::PageNumber{1});
    if (!slot.has_value()) {
      return false;
    }
    auto page = modern_sqlite::btree_internal::MutableBtreePage::Open(owner, *slot, *geometry);
    const std::array<std::byte, 4> payload{
        std::byte{0x10},
        std::byte{0x20},
        std::byte{0x30},
        std::byte{0x40},
    };
    const auto formatted =
        modern_sqlite::btree_internal::FillTableLeafCell(owner, *geometry, *workspace, 1, payload);
    if (!page.has_value() || !formatted.has_value() ||
        !page->InsertCell(0U, formatted->bytes, std::nullopt, {}, *workspace).has_value()) {
      return false;
    }

    Arm(std::nullopt);
    const auto appended = cells->AppendPage(*page);
    bool edited = false;
    if (appended.has_value()) {
      edited = page->Edit(*cells, 0U, 0U, cells->size(), *workspace).has_value();
    }
    bool copied = false;
    if (edited) {
      copied = cells->AppendCopied(formatted->bytes).has_value();
    }
    bool rebuilt = false;
    if (copied) {
      rebuilt = page->Rebuild(*cells, 0U, cells->size(), *workspace).has_value();
    }
    allocations = Disarm();
    succeeded = appended.has_value() && copied && rebuilt && edited;
  }
  return succeeded && allocations == 0U && pager->Rollback().has_value();
}

[[nodiscard]] Outcome RunQuickBalance(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<modern_sqlite::Pager> pager = modern_sqlite::test::OpenWritePager(vfs, 64U);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                 pager->header()->usable_size());
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!geometry.has_value() || !workspace.has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer old_payload = FilledBuffer(477U, std::byte{0x31});
  const modern_sqlite::ByteBuffer new_payload = FilledBuffer(20U, std::byte{0x72});

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    const auto parent_allocation =
        modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    const auto leaf_allocation = modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    if (!parent_allocation.has_value() || !leaf_allocation.has_value()) {
      return {};
    }
    auto parent = modern_sqlite::btree_internal::MutableBtreePage::Initialize(
        owner, parent_allocation->owner_slot, *geometry,
        modern_sqlite::BtreePageType::InteriorTable);
    auto leaf = modern_sqlite::btree_internal::MutableBtreePage::Initialize(
        owner, leaf_allocation->owner_slot, *geometry, modern_sqlite::BtreePageType::LeafTable);
    if (!parent.has_value() || !leaf.has_value() ||
        !parent->SetRightmostChild(leaf->page_number()).has_value()) {
      return {};
    }
    const auto old_cell = modern_sqlite::btree_internal::FillTableLeafCell(
        owner, *geometry, *workspace, 1, old_payload.view());
    if (!old_cell.has_value() ||
        !leaf->InsertCell(0U, old_cell->bytes, std::nullopt, {}, *workspace).has_value()) {
      return {};
    }
    const auto new_cell = modern_sqlite::btree_internal::FillTableLeafCell(
        owner, *geometry, *workspace, 2, new_payload.view());
    std::array<std::byte, 32> staged_copy{};
    if (!new_cell.has_value() ||
        !leaf->InsertCell(1U, new_cell->bytes, std::nullopt,
                          modern_sqlite::MutableByteView{staged_copy}, *workspace)
             .has_value()) {
      return {};
    }

    Arm(failure);
    const auto balanced =
        modern_sqlite::btree_internal::MutableBtreePage::BalanceQuick(*parent, *leaf, *workspace);
    allocations = Disarm();
    succeeded = balanced.has_value();
    error = balanced.has_value() ? modern_sqlite::ErrorCode::Generic : balanced.error().code();
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = rolled_back && std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunNonrootBalance(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<modern_sqlite::Pager> pager = modern_sqlite::test::OpenWritePager(vfs, 64U);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                 pager->header()->usable_size());
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!geometry.has_value() || !workspace.has_value()) {
    return {};
  }
  modern_sqlite::ByteBuffer parent_overflow{geometry->page_size()};
  const modern_sqlite::ByteBuffer payload = FilledBuffer(160U, std::byte{0x3c});

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    const auto parent_allocation =
        modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    const auto left_allocation = modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    const auto middle_allocation =
        modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    const auto right_allocation =
        modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    if (!parent_allocation.has_value() || !left_allocation.has_value() ||
        !middle_allocation.has_value() || !right_allocation.has_value()) {
      return {};
    }
    auto parent = modern_sqlite::btree_internal::MutableBtreePage::Initialize(
        owner, parent_allocation->owner_slot, *geometry,
        modern_sqlite::BtreePageType::InteriorTable);
    auto left = modern_sqlite::btree_internal::MutableBtreePage::Initialize(
        owner, left_allocation->owner_slot, *geometry, modern_sqlite::BtreePageType::LeafTable);
    auto middle = modern_sqlite::btree_internal::MutableBtreePage::Initialize(
        owner, middle_allocation->owner_slot, *geometry, modern_sqlite::BtreePageType::LeafTable);
    auto right = modern_sqlite::btree_internal::MutableBtreePage::Initialize(
        owner, right_allocation->owner_slot, *geometry, modern_sqlite::BtreePageType::LeafTable);
    if (!parent.has_value() || !left.has_value() || !middle.has_value() || !right.has_value()) {
      return {};
    }
    struct CellSpec {
      std::size_t index;
      std::int64_t rowid;
    };
    const auto insert = [&](modern_sqlite::btree_internal::MutableBtreePage& target,
                            CellSpec spec) -> modern_sqlite::Status {
      const auto cell = modern_sqlite::btree_internal::FillTableLeafCell(
          owner, *geometry, *workspace, spec.rowid, payload.view());
      if (!cell.has_value()) {
        return std::unexpected(cell.error());
      }
      return target.InsertCell(spec.index, cell->bytes, std::nullopt, {}, *workspace);
    };
    if (!insert(*left, CellSpec{.index = 0U, .rowid = 1}).has_value() ||
        !insert(*left, CellSpec{.index = 1U, .rowid = 2}).has_value() ||
        !insert(*middle, CellSpec{.index = 0U, .rowid = 3}).has_value() ||
        !insert(*middle, CellSpec{.index = 1U, .rowid = 4}).has_value() ||
        !insert(*right, CellSpec{.index = 0U, .rowid = 5}).has_value() ||
        !insert(*right, CellSpec{.index = 1U, .rowid = 6}).has_value()) {
      return {};
    }
    const modern_sqlite::ByteBuffer left_divider = TableDivider(left->page_number(), 2);
    const modern_sqlite::ByteBuffer middle_divider = TableDivider(middle->page_number(), 4);
    if (left_divider.size().value() == 0U || middle_divider.size().value() == 0U ||
        !parent->InsertCell(0U, left_divider.view(), left->page_number(), {}, *workspace)
             .has_value() ||
        !parent->InsertCell(1U, middle_divider.view(), middle->page_number(), {}, *workspace)
             .has_value() ||
        !parent->SetRightmostChild(right->page_number()).has_value()) {
      return {};
    }
    owner.Release(left_allocation->owner_slot);
    owner.Release(right_allocation->owner_slot);

    Arm(failure);
    const auto balanced = modern_sqlite::btree_internal::MutableBtreePage::BalanceNonroot(
        *parent, *middle, 1U, parent_overflow.mutable_view(), *workspace, false);
    allocations = Disarm();
    succeeded = balanced.has_value();
    error = balanced.has_value() ? modern_sqlite::ErrorCode::Generic : balanced.error().code();
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = rolled_back && std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunCursorBalance(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                 pager->header()->usable_size());
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!geometry.has_value() || !workspace.has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer payload = FilledBuffer(380U, std::byte{0x4d});
  modern_sqlite::ByteBuffer staged_cell{geometry->page_size()};

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  bool cursor_state_valid = false;
  bool failure_latched = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor = modern_sqlite::btree_internal::WritableCursor::OpenTable(
        *database, owner, modern_sqlite::PageNumber{1});
    if (!cursor.has_value() || !cursor->PromoteCurrent().has_value()) {
      return {};
    }
    auto root = modern_sqlite::btree_internal::MutableBtreePage::Open(
        owner, cursor->current_owner_slot(), *geometry);
    const auto old_cell = modern_sqlite::btree_internal::FillTableLeafCell(
        owner, *geometry, *workspace, 1, payload.view());
    if (!root.has_value() || !old_cell.has_value() ||
        !root->InsertCell(0U, old_cell->bytes, std::nullopt, {}, *workspace).has_value()) {
      return {};
    }
    const auto new_cell = modern_sqlite::btree_internal::FillTableLeafCell(
        owner, *geometry, *workspace, 2, payload.view());
    if (!new_cell.has_value() ||
        !root->InsertCell(1U, new_cell->bytes, std::nullopt, staged_cell.mutable_view(), *workspace)
             .has_value()) {
      return {};
    }

    Arm(failure);
    const auto balanced = cursor->Balance(std::move(*root), *workspace);
    allocations = Disarm();
    succeeded = balanced.has_value();
    error = balanced.has_value() ? modern_sqlite::ErrorCode::Generic : balanced.error().code();
    cursor_state_valid =
        balanced.has_value()
            ? cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Invalid
            : cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Fault;
    failure_latched = balanced.has_value() ||
                      pager->write_failure_code() == modern_sqlite::ErrorCode::OutOfMemory;
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = cursor_state_valid && failure_latched && rolled_back &&
                         std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunTableInsert(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!workspace.has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer first_payload = FilledBuffer(380U, std::byte{0x31});
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor = modern_sqlite::btree_internal::WritableCursor::OpenTable(
        *database, owner, modern_sqlite::PageNumber{1});
    if (!cursor.has_value() ||
        !cursor
             ->InsertTable(1, first_payload.view(),
                           modern_sqlite::btree_internal::BtreeInsertMode::InsertOnly, *workspace)
             .has_value()) {
      return {};
    }
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer second_payload = FilledBuffer(380U, std::byte{0x72});

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  bool cursor_state_valid = false;
  bool failure_latched = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor = modern_sqlite::btree_internal::WritableCursor::OpenTable(
        *database, owner, modern_sqlite::PageNumber{1});
    if (!cursor.has_value()) {
      return {};
    }

    Arm(failure);
    const auto inserted =
        cursor->InsertTable(2, second_payload.view(),
                            modern_sqlite::btree_internal::BtreeInsertMode::InsertOnly, *workspace);
    allocations = Disarm();
    succeeded = inserted.has_value();
    error = inserted.has_value() ? modern_sqlite::ErrorCode::Generic : inserted.error().code();
    cursor_state_valid =
        inserted.has_value()
            ? cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Invalid
            : cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Fault;
    failure_latched = inserted.has_value() ||
                      owner.mutation_sequence() == owner.operation_checkpoint() ||
                      pager->write_failure_code() == modern_sqlite::ErrorCode::OutOfMemory;
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = cursor_state_valid && failure_latched && rolled_back &&
                         std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunPublicTableInsert(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer first_payload = FilledBuffer(380U, std::byte{0x31});
  {
    auto session = modern_sqlite::BtreeWriteSession::Open(*database);
    if (!session.has_value()) {
      return {};
    }
    auto table = session->OpenTableBtree(modern_sqlite::PageNumber{1});
    if (!table.has_value() || !table->Insert(1, first_payload.view()).has_value()) {
      return {};
    }
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  auto session = modern_sqlite::BtreeWriteSession::Open(*database);
  if (!session.has_value()) {
    return {};
  }
  auto table = session->OpenTableBtree(modern_sqlite::PageNumber{1});
  if (!table.has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer second_payload = FilledBuffer(380U, std::byte{0x72});

  Arm(failure);
  const auto inserted = table->Insert(2, second_payload.view());
  const std::size_t allocations = Disarm();
  const bool succeeded = inserted.has_value();
  const modern_sqlite::ErrorCode error =
      inserted.has_value() ? modern_sqlite::ErrorCode::Generic : inserted.error().code();
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = rolled_back && std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunPublicIndexInsert(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  const std::array<modern_sqlite::IndexColumnOrder, 1> columns{
      modern_sqlite::IndexColumnOrder{modern_sqlite::BinaryCollation()},
  };
  modern_sqlite::PageNumber root_page;
  {
    auto session = modern_sqlite::BtreeWriteSession::Open(*database);
    if (!session.has_value()) {
      return {};
    }
    auto index = modern_sqlite::test::CreateIndexBtree(
        *(session), columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()});
    if (!index.has_value()) {
      return {};
    }
    root_page = index->root_page();
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  auto session = modern_sqlite::BtreeWriteSession::Open(*database);
  if (!session.has_value()) {
    return {};
  }
  auto index = modern_sqlite::test::OpenIndexBtree(
      *(session), root_page, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()});
  if (!index.has_value()) {
    return {};
  }
  modern_sqlite::ByteBuffer blob{modern_sqlite::ByteCount{90}};
  std::ranges::fill(blob.mutable_view(), std::byte{0x5a});
  std::array<modern_sqlite::SqlValue, 1> key{
      modern_sqlite::SqlValue::Blob(std::move(blob)),
  };

  Arm(failure);
  const auto inserted = index->Insert(key);
  const std::size_t allocations = Disarm();
  const bool succeeded = inserted.has_value();
  const modern_sqlite::ErrorCode error =
      inserted.has_value() ? modern_sqlite::ErrorCode::Generic : inserted.error().code();
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = rolled_back && std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

enum class EncodedIndexInsertMode {
  point,
  append,
  ifAbsent,
  upsert,
};

[[nodiscard]] Outcome RunPublicEncodedIndexInsert(std::optional<std::size_t> failure,
                                                  EncodedIndexInsertMode mode) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  const std::array<modern_sqlite::IndexColumnOrder, 3> all_columns{
      modern_sqlite::IndexColumnOrder{modern_sqlite::BinaryCollation()},
      modern_sqlite::IndexColumnOrder{modern_sqlite::BinaryCollation()},
      modern_sqlite::IndexColumnOrder{modern_sqlite::BinaryCollation()},
  };
  const auto columns =
      std::span{all_columns}.first(mode == EncodedIndexInsertMode::append ? 3U : 1U);
  const std::size_t record_field_count =
      mode == EncodedIndexInsertMode::append ? all_columns.size() : all_columns.size() - 1U;
  modern_sqlite::PageNumber root_page;
  {
    auto session = modern_sqlite::BtreeWriteSession::Open(*database);
    if (!session.has_value()) {
      return {};
    }
    auto index = modern_sqlite::test::CreateIndexBtree(
        *(session), columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = record_field_count});
    if (!index.has_value()) {
      return {};
    }
    root_page = index->root_page();
    if (mode == EncodedIndexInsertMode::ifAbsent || mode == EncodedIndexInsertMode::upsert) {
      const std::array fields{
          mode == EncodedIndexInsertMode::upsert
              ? modern_sqlite::SqlValue::Blob(FilledBuffer(90U, std::byte{0x4b}))
              : modern_sqlite::SqlValue::Integer(1),
          modern_sqlite::SqlValue::Integer(1),
      };
      const auto seed = modern_sqlite::EncodeRecord(fields);
      if (!seed.has_value() || !index->InsertEncoded(seed->view()).has_value()) {
        return {};
      }
    }
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  auto session = modern_sqlite::BtreeWriteSession::Open(*database);
  if (!session.has_value()) {
    return {};
  }
  auto index = modern_sqlite::test::OpenIndexBtree(
      *(session), root_page, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = record_field_count});
  if (!index.has_value()) {
    return {};
  }
  modern_sqlite::ByteBuffer key_blob{modern_sqlite::ByteCount{90}};
  modern_sqlite::ByteBuffer payload{modern_sqlite::ByteCount{2'000}};
  std::ranges::fill(key_blob.mutable_view(), std::byte{0x4b});
  std::ranges::fill(payload.mutable_view(), std::byte{0x50});
  constexpr std::size_t kAppendRows = 12;
  const std::size_t count = mode == EncodedIndexInsertMode::append ? kAppendRows : 1U;
  std::vector<modern_sqlite::ByteBuffer> records;
  records.reserve(count);
  for (std::size_t ordinal = 0; ordinal < count; ++ordinal) {
    const std::array fields{
        modern_sqlite::SqlValue::Blob(key_blob.Clone()),
        modern_sqlite::SqlValue::Blob(payload.Clone()),
        modern_sqlite::SqlValue::Integer(static_cast<std::int64_t>(ordinal)),
    };
    auto record = modern_sqlite::EncodeRecord(std::span{fields}.first(record_field_count));
    if (!record.has_value()) {
      return {};
    }
    records.push_back(std::move(*record));
  }

  std::optional<modern_sqlite::IndexBtreeCursor> peer;
  if (mode == EncodedIndexInsertMode::ifAbsent || mode == EncodedIndexInsertMode::upsert) {
    auto opened = modern_sqlite::test::OpenIndexCursor(
        *database, root_page, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = columns.size(),
                                     .all_field_count = record_field_count});
    if (!opened.has_value()) {
      return {};
    }
    peer.emplace(std::move(*opened));
    const auto positioned = peer->First();
    if (!positioned.has_value() || !*positioned) {
      return {};
    }
  }

  Arm(failure);
  modern_sqlite::Status inserted;
  bool correct_outcome = true;
  if (mode == EncodedIndexInsertMode::append) {
    auto cursor = index->OpenAppendCursor();
    if (!cursor.has_value()) {
      inserted = std::unexpected(std::move(cursor.error()));
    } else {
      for (const auto& record : records) {
        const auto view = modern_sqlite::RecordView::Parse(record.view());
        if (!view.has_value()) {
          inserted = std::unexpected(view.error());
          break;
        }
        inserted = cursor->AppendSorted(*view);
        if (!inserted.has_value()) {
          break;
        }
      }
    }
  } else if (mode == EncodedIndexInsertMode::ifAbsent || mode == EncodedIndexInsertMode::upsert) {
    auto result = mode == EncodedIndexInsertMode::ifAbsent
                      ? index->InsertIfAbsentEncoded(records[0].view())
                      : index->InsertOrReplaceEncoded(records[0].view());
    correct_outcome = result.has_value() && *result == (mode == EncodedIndexInsertMode::ifAbsent);
    if (!result.has_value()) {
      inserted = std::unexpected(std::move(result.error()));
    }
  } else {
    inserted = index->InsertEncoded(records[0].view());
  }
  const std::size_t allocations = Disarm();
  const bool succeeded = inserted.has_value() && correct_outcome;
  const modern_sqlite::ErrorCode error =
      inserted.has_value() ? modern_sqlite::ErrorCode::Generic : inserted.error().code();
  const bool peer_saved = !peer.has_value() || !succeeded || peer->HasMoved();
  peer.reset();
  const bool pins_released = pager->cache_pin_count() == 0U;
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = peer_saved && pins_released && rolled_back &&
                         std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunPublicEncodedIndexDelete(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  const std::array<modern_sqlite::IndexColumnOrder, 1> columns{
      modern_sqlite::IndexColumnOrder{modern_sqlite::BinaryCollation()},
  };
  modern_sqlite::PageNumber root_page;
  modern_sqlite::ByteBuffer key_blob{modern_sqlite::ByteCount{90}};
  modern_sqlite::ByteBuffer payload{modern_sqlite::ByteCount{2'000}};
  std::ranges::fill(key_blob.mutable_view(), std::byte{0x4b});
  std::ranges::fill(payload.mutable_view(), std::byte{0x50});
  const auto record = modern_sqlite::EncodeRecord(std::array{
      modern_sqlite::SqlValue::Blob(std::move(key_blob)),
      modern_sqlite::SqlValue::Blob(std::move(payload)),
  });
  if (!record.has_value()) {
    return {};
  }
  {
    auto session = modern_sqlite::BtreeWriteSession::Open(*database);
    if (!session.has_value()) {
      return {};
    }
    auto index = modern_sqlite::test::CreateIndexBtree(
        *(session), columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(), .all_field_count = 2U});
    if (!index.has_value() || !index->InsertEncoded(record->view()).has_value()) {
      return {};
    }
    root_page = index->root_page();
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  auto session = modern_sqlite::BtreeWriteSession::Open(*database);
  if (!session.has_value()) {
    return {};
  }
  auto index = modern_sqlite::test::OpenIndexBtree(
      *(session), root_page, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(), .all_field_count = 2U});
  if (!index.has_value()) {
    return {};
  }
  modern_sqlite::ByteBuffer delete_key{modern_sqlite::ByteCount{90}};
  std::ranges::fill(delete_key.mutable_view(), std::byte{0x4b});
  const auto candidate = modern_sqlite::EncodeRecord(std::array{
      modern_sqlite::SqlValue::Blob(std::move(delete_key)),
      modern_sqlite::SqlValue::Blob(modern_sqlite::ByteBuffer{}),
  });
  if (!candidate.has_value()) {
    return {};
  }

  Arm(failure);
  const auto deleted = index->DeleteEncoded(candidate->view());
  const std::size_t allocations = Disarm();
  const bool succeeded = deleted.has_value() && *deleted;
  const modern_sqlite::ErrorCode error =
      deleted.has_value() ? modern_sqlite::ErrorCode::Generic : deleted.error().code();
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = rolled_back && std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunPublicMutationCursor(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer payload = FilledBuffer(2'000U, std::byte{0x51});
  const modern_sqlite::ByteBuffer replacement = FilledBuffer(2'500U, std::byte{0x72});
  {
    auto session = modern_sqlite::BtreeWriteSession::Open(*database);
    if (!session.has_value()) {
      return {};
    }
    auto table = session->OpenTableBtree(modern_sqlite::PageNumber{1});
    if (!table.has_value() || !table->Insert(1, payload.view()).has_value()) {
      return {};
    }
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  auto session = modern_sqlite::BtreeWriteSession::Open(*database);
  if (!session.has_value()) {
    return {};
  }
  auto table = session->OpenTableBtree(modern_sqlite::PageNumber{1});
  if (!table.has_value()) {
    return {};
  }

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  std::size_t allocations = 0U;
  {
    Arm(failure);
    auto cursor = table->OpenMutationCursor();
    if (!cursor.has_value()) {
      allocations = Disarm();
      error = cursor.error().code();
    } else {
      auto first = cursor->First();
      if (!first.has_value()) {
        allocations = Disarm();
        error = first.error().code();
      } else if (!*first) {
        allocations = Disarm();
      } else {
        auto row = cursor->row();
        if (!row.has_value()) {
          allocations = Disarm();
          error = row.error().code();
        } else {
          auto replaced = cursor->ReplaceCurrent(replacement.view());
          if (!replaced.has_value()) {
            allocations = Disarm();
            error = replaced.error().code();
          } else {
            auto replaced_row = cursor->row();
            if (!replaced_row.has_value()) {
              allocations = Disarm();
              error = replaced_row.error().code();
            } else {
              const bool replacement_matches =
                  replaced_row->rowid == 1 &&
                  replaced_row->payload.size() == replacement.size().value();
              auto deleted = cursor->DeleteAndNext();
              allocations = Disarm();
              succeeded = deleted.has_value() && !*deleted && replacement_matches;
              if (!deleted.has_value()) {
                error = deleted.error().code();
              }
            }
          }
        }
      }
    }
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = rolled_back && std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunTableReplace(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!workspace.has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original_payload = FilledBuffer(2'000U, std::byte{0x31});
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor = modern_sqlite::btree_internal::WritableCursor::OpenTable(
        *database, owner, modern_sqlite::PageNumber{1});
    if (!cursor.has_value() ||
        !cursor
             ->InsertTable(7, original_payload.view(),
                           modern_sqlite::btree_internal::BtreeInsertMode::InsertOnly, *workspace)
             .has_value()) {
      return {};
    }
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer replacement = FilledBuffer(2'500U, std::byte{0x72});

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  bool cursor_state_valid = false;
  bool failure_latched = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor = modern_sqlite::btree_internal::WritableCursor::OpenTable(
        *database, owner, modern_sqlite::PageNumber{1});
    if (!cursor.has_value()) {
      return {};
    }

    Arm(failure);
    const auto replaced = cursor->InsertTable(
        7, replacement.view(), modern_sqlite::btree_internal::BtreeInsertMode::Replace, *workspace);
    allocations = Disarm();
    succeeded = replaced.has_value();
    error = replaced.has_value() ? modern_sqlite::ErrorCode::Generic : replaced.error().code();
    cursor_state_valid =
        replaced.has_value()
            ? cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Invalid
            : cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Fault;
    failure_latched = replaced.has_value() ||
                      owner.mutation_sequence() == owner.operation_checkpoint() ||
                      pager->write_failure_code() == modern_sqlite::ErrorCode::OutOfMemory;
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = cursor_state_valid && failure_latched && rolled_back &&
                         std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunIndexInsert(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                 pager->header()->usable_size());
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!geometry.has_value() || !workspace.has_value()) {
    return {};
  }
  modern_sqlite::PageNumber root_page;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    const auto root = modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    if (!root.has_value() ||
        !modern_sqlite::btree_internal::MutableBtreePage::Initialize(
             owner, root->owner_slot, *geometry, modern_sqlite::BtreePageType::LeafIndex)
             .has_value()) {
      return {};
    }
    root_page = root->page_number;
  }
  const modern_sqlite::RecordCodecOptions options{
      .schema_format = modern_sqlite::RecordSchemaFormat::Four,
  };
  const std::array<modern_sqlite::IndexColumnOrder, 1> columns{
      modern_sqlite::IndexColumnOrder{modern_sqlite::BinaryCollation()},
  };
  const auto make_key = [](std::uint8_t marker) {
    modern_sqlite::ByteBuffer blob{modern_sqlite::ByteCount{90}};
    std::ranges::fill(blob.mutable_view(), static_cast<std::byte>(marker));
    return std::array<modern_sqlite::SqlValue, 1>{
        modern_sqlite::SqlValue::Blob(std::move(blob)),
    };
  };
  for (std::uint8_t marker = 1U; marker <= 5U; ++marker) {
    std::array<modern_sqlite::SqlValue, 1> key = make_key(marker);
    const auto record = modern_sqlite::EncodeRecord(key, options);
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor =
        modern_sqlite::test::OpenWritableIndexCursor(*database, owner, root_page, columns, options);
    ResizablePayloadScratch scratch;
    if (!record.has_value() || !cursor.has_value() ||
        !cursor
             ->InsertIndex(record->view(), key,
                           modern_sqlite::btree_internal::BtreeInsertMode::InsertOnly, scratch,
                           *workspace)
             .has_value()) {
      return {};
    }
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  std::array<modern_sqlite::SqlValue, 1> key = make_key(6U);
  const auto record = modern_sqlite::EncodeRecord(key, options);
  if (!record.has_value()) {
    return {};
  }

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  bool cursor_state_valid = false;
  bool failure_latched = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor =
        modern_sqlite::test::OpenWritableIndexCursor(*database, owner, root_page, columns, options);
    if (!cursor.has_value()) {
      return {};
    }
    ResizablePayloadScratch scratch;

    Arm(failure);
    const auto inserted = cursor->InsertIndex(
        record->view(), key, modern_sqlite::btree_internal::BtreeInsertMode::InsertOnly, scratch,
        *workspace);
    allocations = Disarm();
    succeeded = inserted.has_value();
    error = inserted.has_value() ? modern_sqlite::ErrorCode::Generic : inserted.error().code();
    cursor_state_valid =
        inserted.has_value()
            ? cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Invalid
            : cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Fault;
    failure_latched = inserted.has_value() ||
                      owner.mutation_sequence() == owner.operation_checkpoint() ||
                      pager->write_failure_code() == modern_sqlite::ErrorCode::OutOfMemory;
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = cursor_state_valid && failure_latched && rolled_back &&
                         std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunTableDelete(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!workspace.has_value()) {
    return {};
  }
  for (std::int64_t rowid = 1; rowid <= 2; ++rowid) {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor = modern_sqlite::btree_internal::WritableCursor::OpenTable(
        *database, owner, modern_sqlite::PageNumber{1});
    const modern_sqlite::ByteBuffer payload =
        FilledBuffer(380U, static_cast<std::byte>(static_cast<std::uint8_t>(rowid)));
    if (!cursor.has_value() ||
        !cursor
             ->InsertTable(rowid, payload.view(),
                           modern_sqlite::btree_internal::BtreeInsertMode::InsertOnly, *workspace)
             .has_value()) {
      return {};
    }
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  bool cursor_state_valid = false;
  bool failure_latched = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor = modern_sqlite::btree_internal::WritableCursor::OpenTable(
        *database, owner, modern_sqlite::PageNumber{1});
    if (!cursor.has_value()) {
      return {};
    }

    Arm(failure);
    const auto deleted = cursor->DeleteTable(2, *workspace);
    allocations = Disarm();
    succeeded = deleted.has_value();
    error = deleted.has_value() ? modern_sqlite::ErrorCode::Generic : deleted.error().code();
    cursor_state_valid =
        deleted.has_value()
            ? cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Invalid
            : cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Fault;
    failure_latched = deleted.has_value() ||
                      owner.mutation_sequence() == owner.operation_checkpoint() ||
                      pager->write_failure_code() == modern_sqlite::ErrorCode::OutOfMemory;
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = cursor_state_valid && failure_latched && rolled_back &&
                         std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunOverflowTableDelete(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!workspace.has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer payload = FilledBuffer(2'000U, std::byte{0x5a});
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor = modern_sqlite::btree_internal::WritableCursor::OpenTable(
        *database, owner, modern_sqlite::PageNumber{1});
    if (!cursor.has_value() ||
        !cursor
             ->InsertTable(7, payload.view(),
                           modern_sqlite::btree_internal::BtreeInsertMode::InsertOnly, *workspace)
             .has_value()) {
      return {};
    }
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  bool cursor_state_valid = false;
  bool failure_latched = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor = modern_sqlite::btree_internal::WritableCursor::OpenTable(
        *database, owner, modern_sqlite::PageNumber{1});
    if (!cursor.has_value()) {
      return {};
    }

    Arm(failure);
    const auto deleted = cursor->DeleteTable(7, *workspace);
    allocations = Disarm();
    succeeded = deleted.has_value();
    error = deleted.has_value() ? modern_sqlite::ErrorCode::Generic : deleted.error().code();
    cursor_state_valid =
        deleted.has_value()
            ? cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Invalid
            : cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Fault;
    failure_latched = deleted.has_value() ||
                      owner.mutation_sequence() == owner.operation_checkpoint() ||
                      pager->write_failure_code() == modern_sqlite::ErrorCode::OutOfMemory;
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = cursor_state_valid && failure_latched && rolled_back &&
                         std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunIndexDelete(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                 pager->header()->usable_size());
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!geometry.has_value() || !workspace.has_value()) {
    return {};
  }
  const modern_sqlite::RecordCodecOptions options{
      .schema_format = modern_sqlite::RecordSchemaFormat::Four,
  };
  modern_sqlite::PageNumber root_page;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    const auto root_allocation = modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    const auto left_allocation = modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    const auto right_allocation =
        modern_sqlite::btree_internal::AllocateBtreePage(owner, *geometry);
    if (!root_allocation.has_value() || !left_allocation.has_value() ||
        !right_allocation.has_value()) {
      return {};
    }
    auto root = modern_sqlite::btree_internal::MutableBtreePage::Initialize(
        owner, root_allocation->owner_slot, *geometry, modern_sqlite::BtreePageType::InteriorIndex);
    auto left = modern_sqlite::btree_internal::MutableBtreePage::Initialize(
        owner, left_allocation->owner_slot, *geometry, modern_sqlite::BtreePageType::LeafIndex);
    auto right = modern_sqlite::btree_internal::MutableBtreePage::Initialize(
        owner, right_allocation->owner_slot, *geometry, modern_sqlite::BtreePageType::LeafIndex);
    if (!root.has_value() || !left.has_value() || !right.has_value()) {
      return {};
    }
    root_page = root->page_number();
    struct CellSpec {
      std::size_t index;
      std::int64_t value;
    };
    const auto insert_leaf = [&](modern_sqlite::btree_internal::MutableBtreePage& page,
                                 CellSpec spec) {
      const auto record = modern_sqlite::EncodeRecord(
          std::array{modern_sqlite::SqlValue::Integer(spec.value)}, options);
      if (!record.has_value()) {
        return modern_sqlite::Status{std::unexpected(record.error())};
      }
      const auto cell = modern_sqlite::btree_internal::FillIndexCell(
          owner, *geometry, *workspace, record->view(), modern_sqlite::BtreePageType::LeafIndex,
          std::nullopt);
      return cell.has_value()
                 ? page.InsertCell(spec.index, cell->bytes, std::nullopt, {}, *workspace)
                 : modern_sqlite::Status{std::unexpected(cell.error())};
    };
    if (!insert_leaf(*left, CellSpec{.index = 0U, .value = 10}).has_value() ||
        !insert_leaf(*left, CellSpec{.index = 1U, .value = 40}).has_value() ||
        !insert_leaf(*right, CellSpec{.index = 0U, .value = 70}).has_value()) {
      return {};
    }
    const auto divider_record =
        modern_sqlite::EncodeRecord(std::array{modern_sqlite::SqlValue::Integer(50)}, options);
    if (!divider_record.has_value()) {
      return {};
    }
    const auto divider = modern_sqlite::btree_internal::FillIndexCell(
        owner, *geometry, *workspace, divider_record->view(),
        modern_sqlite::BtreePageType::InteriorIndex, left->page_number());
    if (!divider.has_value() ||
        !root->InsertCell(0U, divider->bytes, left->page_number(), {}, *workspace).has_value() ||
        !root->SetRightmostChild(right->page_number()).has_value()) {
      return {};
    }
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  const std::array<modern_sqlite::IndexColumnOrder, 1> columns{
      modern_sqlite::IndexColumnOrder{modern_sqlite::BinaryCollation()},
  };
  std::array<modern_sqlite::SqlValue, 1> key{modern_sqlite::SqlValue::Integer(50)};

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  bool cursor_state_valid = false;
  bool failure_latched = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor =
        modern_sqlite::test::OpenWritableIndexCursor(*database, owner, root_page, columns, options);
    if (!cursor.has_value()) {
      return {};
    }
    ResizablePayloadScratch scratch;

    Arm(failure);
    const auto deleted = cursor->DeleteIndex(key, scratch, *workspace);
    allocations = Disarm();
    succeeded = deleted.has_value();
    error = deleted.has_value() ? modern_sqlite::ErrorCode::Generic : deleted.error().code();
    cursor_state_valid =
        deleted.has_value()
            ? cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Invalid
            : cursor->state() == modern_sqlite::btree_internal::BtreeCursorPhase::Fault;
    failure_latched = deleted.has_value() ||
                      owner.mutation_sequence() == owner.operation_checkpoint() ||
                      pager->write_failure_code() == modern_sqlite::ErrorCode::OutOfMemory;
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = cursor_state_valid && failure_latched && rolled_back &&
                         std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunBtreeClear(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  auto database = modern_sqlite::test::OpenWriteDatabase<modern_sqlite::BtreeDatabase>(vfs, 64U);
  modern_sqlite::Pager* const pager = database == nullptr ? nullptr : &database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value() || !pager->BeginWrite().has_value()) {
    return {};
  }
  const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                 pager->header()->usable_size());
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!geometry.has_value() || !workspace.has_value()) {
    return {};
  }
  modern_sqlite::PageNumber root_page;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    const auto root = modern_sqlite::btree_internal::CreateBtreeRoot(owner, *geometry, true);
    if (!root.has_value()) {
      return {};
    }
    root_page = *root;
  }
  for (std::int64_t rowid = 1; rowid <= 6; ++rowid) {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto cursor =
        modern_sqlite::btree_internal::WritableCursor::OpenTable(*database, owner, root_page);
    const modern_sqlite::ByteBuffer payload =
        FilledBuffer(380U, static_cast<std::byte>(static_cast<std::uint8_t>(rowid)));
    if (!cursor.has_value() ||
        !cursor
             ->InsertTable(rowid, payload.view(),
                           modern_sqlite::btree_internal::BtreeInsertMode::InsertOnly, *workspace)
             .has_value()) {
      return {};
    }
  }
  if (!pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  std::vector<modern_sqlite::ByteBuffer> original_pages;
  original_pages.reserve(pager->page_count());
  for (std::uint32_t page = 1U; page <= pager->page_count(); ++page) {
    const auto pin = pager->ReadPage(modern_sqlite::PageNumber{page});
    if (!pin.has_value()) {
      return {};
    }
    original_pages.push_back(modern_sqlite::ByteBuffer::CopyOf(pin->frame().bytes()));
  }
  if (!pager->BeginWrite().has_value()) {
    return {};
  }

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  bool count_matches = false;
  bool failure_latched = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    Arm(failure);
    const auto cleared = modern_sqlite::btree_internal::ClearBtree(owner, *geometry, root_page);
    allocations = Disarm();
    succeeded = cleared.has_value();
    count_matches = !cleared.has_value() || *cleared == 6U;
    error = cleared.has_value() ? modern_sqlite::ErrorCode::Generic : cleared.error().code();
    failure_latched = cleared.has_value() ||
                      owner.mutation_sequence() == owner.operation_checkpoint() ||
                      pager->write_failure_code() == modern_sqlite::ErrorCode::OutOfMemory;
  }
  const bool rolled_back = pager->Rollback().has_value();
  bool cache_restored = rolled_back && pager->page_count() == original_pages.size();
  for (std::size_t index = 0U; cache_restored && index < original_pages.size(); ++index) {
    const auto pin =
        pager->ReadPage(modern_sqlite::PageNumber{static_cast<std::uint32_t>(index + 1U)});
    cache_restored =
        pin.has_value() && std::ranges::equal(original_pages[index].view(), pin->frame().bytes());
  }
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = count_matches && failure_latched && cache_restored &&
                         std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

[[nodiscard]] Outcome RunRootDeepening(std::optional<std::size_t> failure) {
  failing_allocation.reset();
  modern_sqlite::test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<modern_sqlite::Pager> pager = modern_sqlite::test::OpenWritePager(vfs, 64U);
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value() ||
      !modern_sqlite::test::InitializeEmptyBtreeImage(*pager).has_value() ||
      !pager->Commit().has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer original =
      modern_sqlite::ByteBuffer::CopyOf(vfs.database_bytes());
  if (!pager->BeginWrite().has_value()) {
    return {};
  }
  const auto geometry = modern_sqlite::BtreePageGeometry::Create(pager->header()->page_size(),
                                                                 pager->header()->usable_size());
  modern_sqlite::ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view());
  if (!geometry.has_value() || !workspace.has_value()) {
    return {};
  }
  const modern_sqlite::ByteBuffer old_payload = FilledBuffer(380U, std::byte{0x31});
  const modern_sqlite::ByteBuffer new_payload = FilledBuffer(20U, std::byte{0x72});

  modern_sqlite::ErrorCode error = modern_sqlite::ErrorCode::Generic;
  bool succeeded = false;
  std::size_t allocations = 0U;
  {
    modern_sqlite::btree_internal::MutationPageOwner owner{*pager};
    auto root_slot = owner.AcquireWrite(modern_sqlite::PageNumber{1});
    if (!root_slot.has_value()) {
      return {};
    }
    auto root = modern_sqlite::btree_internal::MutableBtreePage::Open(owner, *root_slot, *geometry);
    if (!root.has_value()) {
      return {};
    }
    const auto old_cell = modern_sqlite::btree_internal::FillTableLeafCell(
        owner, *geometry, *workspace, 1, old_payload.view());
    if (!old_cell.has_value() ||
        !root->InsertCell(0U, old_cell->bytes, std::nullopt, {}, *workspace).has_value()) {
      return {};
    }
    const auto new_cell = modern_sqlite::btree_internal::FillTableLeafCell(
        owner, *geometry, *workspace, 2, new_payload.view());
    std::array<std::byte, 32> staged_copy{};
    if (!new_cell.has_value() ||
        !root->InsertCell(1U, new_cell->bytes, std::nullopt,
                          modern_sqlite::MutableByteView{staged_copy}, *workspace)
             .has_value()) {
      return {};
    }

    Arm(failure);
    const auto deepened = modern_sqlite::btree_internal::MutableBtreePage::BalanceDeeper(*root);
    allocations = Disarm();
    succeeded = deepened.has_value();
    error = deepened.has_value() ? modern_sqlite::ErrorCode::Generic : deepened.error().code();
  }
  const bool rolled_back = pager->Rollback().has_value();
  return Outcome{
      .allocations = allocations,
      .succeeded = succeeded,
      .error = error,
      .invariant_holds = rolled_back && std::ranges::equal(original.view(), vfs.database_bytes()),
  };
}

}  // namespace

void* operator new(std::size_t size) { return Allocate(size); }
void* operator new[](std::size_t size) { return Allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete[](void* memory, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept {
  modern_sqlite::test_support::FreeAligned(memory);
}

int main() try {
  modern_sqlite::ByteBuffer reconstruction_scratch{
      modern_sqlite::ByteCount{modern_sqlite::test::kWritePagerPageSize}};
  Arm(std::nullopt);
  const auto baseline_workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
      reconstruction_scratch.size(), reconstruction_scratch.mutable_view());
  const std::size_t workspace_allocations = Disarm();
  if (!baseline_workspace.has_value() || workspace_allocations == 0U) {
    return 1;
  }
  if (reconstruction_allocations.load(std::memory_order_relaxed) != 0U) {
    return 30;
  }
  if (cell_allocations.load(std::memory_order_relaxed) == 0U) {
    return 31;
  }
  for (std::size_t failure = 0; failure < workspace_allocations; ++failure) {
    Arm(failure);
    const auto workspace = modern_sqlite::btree_internal::BtreeWriteWorkspace::Create(
        reconstruction_scratch.size(), reconstruction_scratch.mutable_view());
    (void)Disarm();
    if (workspace.has_value() ||
        workspace.error().code() != modern_sqlite::ErrorCode::OutOfMemory) {
      return 2;
    }
  }

  const auto geometry = modern_sqlite::BtreePageGeometry::Create(modern_sqlite::ByteCount{512},
                                                                 modern_sqlite::ByteCount{512});
  if (!geometry.has_value()) {
    return 3;
  }
  Arm(std::nullopt);
  const auto baseline_cells = modern_sqlite::btree_internal::CellArray::Create(*geometry);
  const std::size_t cell_array_allocations = Disarm();
  if (!baseline_cells.has_value() || cell_array_allocations == 0U) {
    return 4;
  }
  for (std::size_t failure = 0; failure < cell_array_allocations; ++failure) {
    Arm(failure);
    const auto cells = modern_sqlite::btree_internal::CellArray::Create(*geometry);
    (void)Disarm();
    if (cells.has_value() || cells.error().code() != modern_sqlite::ErrorCode::OutOfMemory) {
      return 5;
    }
  }
  if (!CellArrayPageEditingAllocatesNothing()) {
    return 6;
  }
  if (!ExhaustAllocations(RunQuickBalance)) {
    return 7;
  }
  if (!ExhaustAllocations(RunNonrootBalance)) {
    return 8;
  }
  if (!ExhaustAllocations(RunCursorBalance)) {
    return 9;
  }
  if (!ExhaustAllocations(RunTableInsert)) {
    return 10;
  }
  if (!ExhaustAllocations(RunPublicTableInsert)) {
    return 11;
  }
  if (!ExhaustAllocations(RunPublicIndexInsert)) {
    return 12;
  }
  if (!ExhaustAllocations([](std::optional<std::size_t> failure) {
        return RunPublicEncodedIndexInsert(failure, EncodedIndexInsertMode::point);
      })) {
    return 25;
  }
  if (!ExhaustAllocations([](std::optional<std::size_t> failure) {
        return RunPublicEncodedIndexInsert(failure, EncodedIndexInsertMode::append);
      })) {
    return 27;
  }
  if (!ExhaustAllocations([](std::optional<std::size_t> failure) {
        return RunPublicEncodedIndexInsert(failure, EncodedIndexInsertMode::ifAbsent);
      })) {
    return 28;
  }
  if (!ExhaustAllocations([](std::optional<std::size_t> failure) {
        return RunPublicEncodedIndexInsert(failure, EncodedIndexInsertMode::upsert);
      })) {
    return 29;
  }
  if (!ExhaustAllocations(RunPublicEncodedIndexDelete)) {
    return 26;
  }
  if (!ExhaustAllocations(RunTableReplace)) {
    return 13;
  }
  if (!ExhaustAllocations(RunIndexInsert)) {
    return 14;
  }
  if (!ExhaustAllocations(RunTableDelete)) {
    return 15;
  }
  if (!ExhaustAllocations(RunOverflowTableDelete)) {
    return 16;
  }
  if (!ExhaustAllocations(RunIndexDelete)) {
    return 17;
  }
  if (!ExhaustAllocations(RunBtreeClear)) {
    return 18;
  }
  if (!ExhaustAllocations(RunRootDeepening)) {
    return 19;
  }
  if (!ExhaustAllocations(RunOverflowSeek)) {
    return 20;
  }
  if (!ExhaustAllocations(RunOverflowFormat)) {
    return 21;
  }
  if (!ExhaustAllocations(RunFreelistLeafMark)) {
    return 22;
  }
  if (!ExhaustAllocations(RunPublicMutationCursor)) {
    return 23;
  }
  return 0;
} catch (...) {
  failing_allocation.reset();
  return 24;
}
