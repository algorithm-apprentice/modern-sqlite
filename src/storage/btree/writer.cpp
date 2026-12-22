#include "modern_sqlite/storage/btree/writer.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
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

[[nodiscard]] Error SchemaChanged(std::string_view message) noexcept {
  return Error::SchemaChanged(message);
}

[[nodiscard]] Error Protocol(std::string_view message) noexcept { return Error::Protocol(message); }

[[nodiscard]] Error TooLarge(std::string_view message) noexcept { return Error::TooLarge(message); }

}  // namespace

namespace btree_internal {

Status BtreeWriterCore::CheckTransaction() const {
  const Pager* const pager = LivePager();
  if (pager == nullptr || !pager->in_write_transaction() ||
      pager->write_transaction_generation() != generation_) {
    return std::unexpected(SchemaChanged("B-tree writer belongs to an obsolete write transaction"));
  }
  if (const auto failure = pager->write_failure_code(); failure.has_value()) {
    return std::unexpected(Error::Make(*failure, "B-tree writer requires transaction rollback"));
  }
  return {};
}

Status BtreeWriterCore::CheckActive() const {
  auto transaction = CheckTransaction();
  if (!transaction.has_value()) {
    return transaction;
  }
  if (!HasActiveStatement()) {
    return std::unexpected(SchemaChanged("B-tree writer statement scope has ended"));
  }
  return {};
}

bool BtreeWriterCore::TryBeginManagedStatementFast(std::uint64_t& epoch_out) noexcept {
  if (pager_lifetime_ != nullptr && pager_lifetime_->pager == pager_ &&
      pager_->in_write_transaction() && pager_->write_transaction_generation() == generation_ &&
      !pager_->write_failure_code().has_value() && managed_ && !primary_statement_active_ &&
      extra_statement_epochs_.empty() &&
      next_statement_epoch_ != std::numeric_limits<std::uint64_t>::max()) {
    ++next_statement_epoch_;
    primary_statement_epoch_ = next_statement_epoch_;
    primary_statement_active_ = true;
    epoch_out = primary_statement_epoch_;
    return true;
  }
  return false;
}

Result<std::uint64_t> BtreeWriterCore::BeginManagedStatement() {
  std::uint64_t fast_epoch = 0U;
  if (TryBeginManagedStatementFast(fast_epoch)) {
    return fast_epoch;
  }
  auto transaction = CheckTransaction();
  if (!transaction.has_value()) {
    return std::unexpected(std::move(transaction.error()));
  }
  if (!managed_) {
    return std::unexpected(Misuse("B-tree writer session is not transaction-managed"));
  }
  if (next_statement_epoch_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(TooLarge("B-tree writer statement generation is exhausted"));
  }
  const std::uint64_t assigned = next_statement_epoch_ + 1U;
  if (!primary_statement_active_) {
    next_statement_epoch_ = assigned;
    primary_statement_epoch_ = assigned;
    primary_statement_active_ = true;
    return assigned;
  }
  try {
    extra_statement_epochs_.push_back(assigned);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
  next_statement_epoch_ = assigned;
  return assigned;
}

void BtreeWriterCore::EndManagedStatement(std::uint64_t epoch) noexcept {
  if (!managed_) {
    return;
  }
  if (primary_statement_active_ && primary_statement_epoch_ == epoch) {
    if (!extra_statement_epochs_.empty()) {
      primary_statement_epoch_ = extra_statement_epochs_.back();
      extra_statement_epochs_.pop_back();
    } else {
      primary_statement_active_ = false;
    }
    return;
  }
  for (std::size_t i = 0U; i < extra_statement_epochs_.size(); ++i) {
    if (extra_statement_epochs_[i] == epoch) {
      extra_statement_epochs_[i] = extra_statement_epochs_.back();
      extra_statement_epochs_.pop_back();
      return;
    }
  }
}

Status BtreeWriterCore::OnSavepointRollback() {
  const Pager* const pager = LivePager();
  if (pager == nullptr || !pager->in_write_transaction()) {
    return std::unexpected(
        SchemaChanged("B-tree writer savepoint rollback lost write transaction"));
  }
  auto claimed = pager_->ClaimWriteCoordinator();
  if (!claimed.has_value()) {
    return claimed;
  }
  generation_ = pager_->write_transaction_generation();
  for (auto& [page, entry] : root_incarnations_) {
    entry.verified = false;
    entry.rightmost_leaf_valid = false;
    entry.last_index_leaf_valid = false;
    entry.last_lookup_leaf = PageNumber{};
  }
  if (const DatabaseHeader* const header = pager_->header(); header != nullptr) {
    auto next_geometry = BtreePageGeometry::Create(header->page_size(), header->usable_size());
    if (!next_geometry.has_value()) {
      return std::unexpected(std::move(next_geometry.error()));
    }
    auto schema = NormalizeSchemaFormat(header->schema_format());
    if (!schema.has_value()) {
      return std::unexpected(std::move(schema.error()));
    }
    geometry_ = *next_geometry;
    record_options_.schema_format = static_cast<RecordSchemaFormat>(*schema);
  } else {
    geometry_.reset();
  }
  return {};
}

Result<BtreePageGeometry> BtreeWriterCore::geometry() const {
  auto active = CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (!geometry_.has_value()) {
    return std::unexpected(Misuse("database must be initialized before B-tree mutation"));
  }
  return *geometry_;
}

Status BtreeWriterCore::InitializeDatabase(BtreeDatabaseOptions options) {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (pager_->page_count() != 0U || pager_->header() != nullptr || geometry_.has_value()) {
    return std::unexpected(Misuse("database is already initialized"));
  }
  auto initialized = btree_internal::InitializeBtreeDatabasePageOne(*pager_, options);
  if (!initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  pager_->current_header_ = initialized->header;
  geometry_ = initialized->geometry;
  record_options_ = initialized->record_options;
  return {};
}

void BtreeWriterCore::InvalidateAllRightmostHints() noexcept {
  for (auto& [page, entry] : root_incarnations_) {
    entry.rightmost_leaf_valid = false;
    entry.last_index_leaf_valid = false;
    entry.last_lookup_leaf = PageNumber{};
  }
}

Result<std::pair<PageNumber, std::uint64_t>> BtreeWriterCore::CreateRoot(bool table) {
  auto page_geometry = geometry();
  if (!page_geometry.has_value()) {
    return std::unexpected(std::move(page_geometry.error()));
  }
  if (pager_->header() != nullptr && pager_->header()->largest_root_page().value() != 0U) {
    InvalidateAllRightmostHints();
    if (auto saved = database_->SaveAllCursors(); !saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
  }
  auto scoped_owner = BorrowMutationPageOwner();
  MutationPageOwner& owner = scoped_owner.get();
  auto root = CreateBtreeRoot(owner, *page_geometry, table);
  if (!root.has_value()) {
    return std::unexpected(std::move(root.error()));
  }
  auto incarnation = TrackRoot(*root, true, true, table);
  if (!incarnation.has_value()) {
    owner.MarkRollbackRequiredAfter(incarnation.error().code(), owner.operation_checkpoint());
    return std::unexpected(std::move(incarnation.error()));
  }
  return std::pair{*root, *incarnation};
}

bool BtreeWriterCore::TryOpenRootFast(PageNumber root_page, bool table,
                                      std::uint64_t& incarnation_out) const noexcept {
  if (!IsActiveFast() || !geometry_.has_value() || root_page.value() == 0U ||
      root_page.value() > pager_->page_count() || root_page == geometry_->locking_page()) {
    return false;
  }
  const RootEntry* const cached = FindRootEntry(root_page);
  if (cached == nullptr || !cached->verified || cached->is_table != table) {
    return false;
  }
  incarnation_out = cached->incarnation;
  return true;
}

Result<std::uint64_t> BtreeWriterCore::OpenRoot(PageNumber root_page, bool table) {
  if (IsActiveFast() && geometry_.has_value()) {
    if (root_page.value() != 0U && root_page.value() <= pager_->page_count() &&
        root_page != geometry_->locking_page()) {
      if (const RootEntry* const cached = FindRootEntry(root_page);
          cached != nullptr && cached->verified && cached->is_table == table) {
        return cached->incarnation;
      }
    }
  }
  auto page_geometry = geometry();
  if (!page_geometry.has_value()) {
    return std::unexpected(std::move(page_geometry.error()));
  }
  if (root_page.value() == 0U || root_page.value() > pager_->page_count() ||
      root_page == page_geometry->locking_page()) {
    return std::unexpected(Corruption("B-tree root page is invalid"));
  }
  if (const RootEntry* const cached = FindRootEntry(root_page);
      cached != nullptr && cached->verified) {
    if (cached->is_table != table) {
      return std::unexpected(Corruption("B-tree root has the wrong kind"));
    }
    return cached->incarnation;
  }
  auto free = RootOnFreelist(root_page, *page_geometry);
  if (!free.has_value()) {
    return std::unexpected(std::move(free.error()));
  }
  if (*free) {
    return std::unexpected(Corruption("B-tree root page is on the freelist"));
  }
  auto pin = pager_->ReadPage(root_page);
  if (!pin.has_value()) {
    return std::unexpected(std::move(pin.error()));
  }
  auto page = BtreePageView::Parse(pin->frame().bytes(), root_page, *page_geometry);
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  if (page->is_table() != table) {
    return std::unexpected(Corruption("B-tree root has the wrong kind"));
  }
  return TrackRoot(root_page, false, true, table);
}

Result<std::uint64_t> BtreeWriterCore::ClearRoot(PageNumber root_page, BtreePageGeometry geometry) {
  InvalidateRightmostHint(root_page);
  auto saved = database_->SaveCursors(root_page, nullptr);
  if (!saved.has_value()) {
    return std::unexpected(std::move(saved.error()));
  }
  auto scoped_owner = BorrowMutationPageOwner();
  MutationPageOwner& owner = scoped_owner.get();
  return ClearBtree(owner, geometry, root_page);
}

Result<std::optional<BtreeRelocatedRoot>> BtreeWriterCore::DropAnyRoot(
    PageNumber root_page, bool allow_relocate_largest) {
  auto page_geometry = geometry();
  if (!page_geometry.has_value()) {
    return std::unexpected(std::move(page_geometry.error()));
  }
  if (root_page.value() < 2U || root_page.value() > pager_->page_count() ||
      root_page == page_geometry->locking_page()) {
    return std::unexpected(Corruption("B-tree root page is invalid"));
  }
  auto free = RootOnFreelist(root_page, *page_geometry);
  if (!free.has_value()) {
    return std::unexpected(std::move(free.error()));
  }
  if (*free) {
    return std::unexpected(Corruption("B-tree root page is on the freelist"));
  }
  {
    auto pin = pager_->ReadPage(root_page);
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    auto page = BtreePageView::Parse(pin->frame().bytes(), root_page, *page_geometry);
    if (!page.has_value()) {
      return std::unexpected(std::move(page.error()));
    }
  }
  return DropRootCompact(root_page, *page_geometry, allow_relocate_largest);
}

Status BtreeWriterCore::DropRoot(PageNumber root_page, BtreePageGeometry geometry) {
  auto res = DropRootCompact(root_page, geometry, false);
  if (!res.has_value()) {
    return std::unexpected(std::move(res.error()));
  }
  return {};
}

Result<std::optional<BtreeRelocatedRoot>> BtreeWriterCore::DropRootCompact(
    PageNumber root_page, BtreePageGeometry geometry, bool allow_relocate_largest) {
  if (root_page.value() >= 2U && database_->HasCursors(root_page)) {
    return std::unexpected(Error::Make(ErrorCode::Busy, "B-tree root has open cursors"));
  }
  if (allow_relocate_largest && pager_->header() != nullptr &&
      pager_->header()->largest_root_page().value() != 0U) {
    InvalidateAllRightmostHints();
    if (auto saved = database_->SaveAllCursors(); !saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
  }
  auto scoped_owner = BorrowMutationPageOwner();
  MutationPageOwner& owner = scoped_owner.get();
  auto dropped =
      btree_internal::DropBtreeAndCompactRoot(owner, geometry, root_page, allow_relocate_largest);
  if (!dropped.has_value()) {
    return std::unexpected(std::move(dropped.error()));
  }
  InvalidateRoot(root_page);
  if (dropped->has_value()) {
    InvalidateRoot((*dropped)->from);
    InvalidateRoot((*dropped)->to);
  }
  return *dropped;
}

Result<std::uint32_t> BtreeWriterCore::RunIncrementalVacuum(std::uint32_t max_pages) {
  auto tx = CheckTransaction();
  if (!tx.has_value()) {
    return std::unexpected(std::move(tx.error()));
  }
  const std::optional<BtreePageGeometry> geom = geometry_;
  if (!geom.has_value()) {
    return std::uint32_t{0U};
  }
  InvalidateAllRightmostHints();
  if (auto saved = database_->SaveAllCursors(); !saved.has_value()) {
    return std::unexpected(std::move(saved.error()));
  }
  return btree_internal::RunIncrementalVacuumPages(*pager_, database_, *geom, max_pages);
}

Status BtreeWriterCore::ValidateRoot(PageNumber root_page, RootValidation validation) const {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (!IsEpochActive(validation.statement_epoch)) {
    return std::unexpected(SchemaChanged("B-tree writer handle belongs to an ended statement"));
  }
  const RootEntry* found = FindRootEntry(root_page);
  if (found == nullptr || found->incarnation != validation.incarnation) {
    return std::unexpected(SchemaChanged("B-tree root handle is stale"));
  }
  return {};
}

void BtreeWriterCore::InvalidateRoot(PageNumber root_page) noexcept {
  if (RootEntry* found = FindRootEntry(root_page); found != nullptr) {
    ++found->incarnation;
    found->verified = false;
    found->rightmost_leaf_valid = false;
    found->last_index_leaf_valid = false;
    found->last_lookup_leaf = PageNumber{};
  }
}

void BtreeWriterCore::InvalidateRightmostHint(PageNumber root_page) noexcept {
  if (RootEntry* found = FindRootEntry(root_page); found != nullptr) {
    found->rightmost_leaf_valid = false;
    found->last_index_leaf_valid = false;
    found->last_lookup_leaf = PageNumber{};
  }
}

void BtreeWriterCore::UpdateRightmostHint(RightmostHintUpdate update) noexcept {
  if (RootEntry* found = FindRootEntry(update.root_page); found != nullptr) {
    found->rightmost_leaf = update.leaf_page;
    found->rightmost_max_rowid = update.max_rowid;
    found->rightmost_write_generation = pager_->write_transaction_generation();
    found->rightmost_leaf_valid = true;
  }
}

Result<bool> BtreeWriterCore::TryBulkBuildInt64Index(
    PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs) {
  auto active = CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (!geometry_.has_value() || database_->HasCursors(root_page) ||
      record_options_.schema_format != RecordSchemaFormat::Four) {
    return false;
  }
  if (database_->HasCursors(PageNumber{1})) {
    auto saved = database_->SaveCursors(PageNumber{1}, nullptr);
    if (!saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
  }
  const DatabaseHeader* const hdr = pager_->header();
  if (hdr == nullptr || hdr->largest_root_page().value() != 0U) {
    return false;
  }
  auto built =
      btree_internal::TryBulkBuildSortedInt64Index(*pager_, root_page, *geometry_, sorted_pairs);
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  if (*built) {
    InvalidateRightmostHint(root_page);
  }
  return *built;
}

Result<bool> BtreeWriterCore::TryBulkBuildRealIndex(
    PageNumber root_page, std::span<const BulkIndexRealPair> sorted_pairs) {
  auto active = CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (!geometry_.has_value() || database_->HasCursors(root_page) ||
      record_options_.schema_format != RecordSchemaFormat::Four) {
    return false;
  }
  if (database_->HasCursors(PageNumber{1})) {
    auto saved = database_->SaveCursors(PageNumber{1}, nullptr);
    if (!saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
  }
  const DatabaseHeader* const hdr = pager_->header();
  if (hdr == nullptr || hdr->largest_root_page().value() != 0U) {
    return false;
  }
  auto built =
      btree_internal::TryBulkBuildSortedRealIndex(*pager_, root_page, *geometry_, sorted_pairs);
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  if (*built) {
    InvalidateRightmostHint(root_page);
  }
  return *built;
}

Result<WritableCursor> BtreeWriterCore::OpenTableCursor(MutationPageOwner& owner,
                                                        PageNumber root_page) const {
  auto page_geometry = geometry();
  if (!page_geometry.has_value()) {
    return std::unexpected(std::move(page_geometry.error()));
  }
  return WritableCursor::OpenTable(*database_, owner, root_page, *page_geometry);
}

Result<WritableCursor> BtreeWriterCore::OpenIndexCursor(MutationPageOwner& owner,
                                                        PageNumber root_page,
                                                        IndexComparisonInfo comparison_info) const {
  if (const RootEntry* const found = FindRootEntry(root_page); found != nullptr) {
    found->last_index_leaf_valid = false;
  }
  auto page_geometry = geometry();
  if (!page_geometry.has_value()) {
    return std::unexpected(std::move(page_geometry.error()));
  }
  return WritableCursor::OpenIndex(*database_, owner, root_page, std::move(comparison_info),
                                   record_options_, *page_geometry);
}

Result<std::uint64_t> BtreeWriterCore::TrackRoot(PageNumber root_page, bool recreate, bool verified,
                                                 bool is_table) {
  try {
    auto [entry, inserted] = root_incarnations_.try_emplace(
        root_page.value(),
        RootEntry{.incarnation = 0U, .verified = verified, .is_table = is_table});
    if (!inserted) {
      if (recreate) {
        ++entry->second.incarnation;
        entry->second.rightmost_leaf_valid = false;
        entry->second.last_index_leaf_valid = false;
        entry->second.last_lookup_leaf = PageNumber{};
      }
      entry->second.verified = verified;
      entry->second.is_table = is_table;
    }
    return entry->second.incarnation;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> BtreeWriterCore::RootOnFreelist(PageNumber root_page,
                                             BtreePageGeometry geometry) const {
  // In WAL concurrent write mode pages never spill clean to disk/WAL mid-transaction, so a
  // clean Page 1 guarantees pager_->header() still matches the snapshot freelist state.
  if (const DatabaseHeader* const hdr = pager_->header();
      hdr != nullptr && pager_->wal_concurrent_write() && !pager_->IsPageDirty(PageNumber{1}) &&
      hdr->freelist_page_count() == 0U && hdr->first_freelist_trunk().value() == 0U) {
    return false;
  }
  auto page_one = pager_->ReadPage(PageNumber{1});
  if (!page_one.has_value()) {
    return std::unexpected(std::move(page_one.error()));
  }
  const ByteView header = page_one->frame().bytes();
  const auto declared_count = LoadBigEndian<std::uint32_t>(header.subspan<36U, 4U>());
  PageNumber trunk{LoadBigEndian<std::uint32_t>(header.subspan<32U, 4U>())};
  if ((declared_count == 0U) != (trunk.value() == 0U)) {
    return std::unexpected(Corruption("freelist header count and trunk disagree"));
  }
  std::uint32_t remaining = declared_count;
  while (trunk.value() != 0U) {
    if (remaining == 0U || trunk.value() > pager_->page_count() ||
        trunk == geometry.locking_page()) {
      return std::unexpected(Corruption("freelist trunk chain is invalid"));
    }
    if (trunk == root_page) {
      return true;
    }
    auto pin = pager_->ReadPage(trunk);
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    auto view = FreelistTrunkView::Parse(pin->frame().bytes(), geometry);
    if (!view.has_value()) {
      return std::unexpected(std::move(view.error()));
    }
    if (view->leaf_count() > remaining - 1U) {
      return std::unexpected(Corruption("freelist contains more pages than declared"));
    }
    --remaining;
    for (std::size_t index = 0U; index < view->leaf_count(); ++index) {
      auto leaf = view->leaf_page(index);
      if (!leaf.has_value()) {
        return std::unexpected(std::move(leaf.error()));
      }
      if (*leaf == root_page) {
        return true;
      }
      --remaining;
    }
    trunk = view->next_trunk().value_or(PageNumber{});
  }
  if (remaining != 0U) {
    return std::unexpected(Corruption("freelist contains fewer pages than declared"));
  }
  return false;
}

Result<ReadPagePin> BtreeWriterCore::ReadPage1ForValidation(Pager& pager) {
  return pager.ReadPage1WithoutConcurrentSchemaMark();
}

}  // namespace btree_internal

namespace {

[[nodiscard]] Result<std::shared_ptr<btree_internal::BtreeWriterCore>> OpenWriterCore(
    BtreeDatabase& database, bool managed, MutableByteView page_scratch) {
  Pager& pager = database.pager();
  if (!pager.in_write_transaction() || pager.state() == PagerState::WriterFinished) {
    return std::unexpected(Misuse("B-tree write session requires an active write transaction"));
  }
  if (const auto failure = pager.write_failure_code(); failure.has_value()) {
    return std::unexpected(
        Error::Make(*failure, "B-tree write session requires transaction rollback"));
  }
  std::optional<BtreePageGeometry> geometry;
  RecordCodecOptions record_options;
  if (const DatabaseHeader* header = pager.header(); header != nullptr) {
    auto parsed = BtreePageGeometry::Create(header->page_size(), header->usable_size());
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    geometry = *parsed;
    auto schema = NormalizeSchemaFormat(header->schema_format());
    if (!schema.has_value()) {
      return std::unexpected(std::move(schema.error()));
    }
    record_options.schema_format = static_cast<RecordSchemaFormat>(*schema);
    auto encoding = NormalizeTextEncoding(header->text_encoding());
    if (!encoding.has_value()) {
      return std::unexpected(std::move(encoding.error()));
    }
    if (*encoding != DatabaseTextEncoding::Utf8) {
      return std::unexpected(
          Protocol("writable B-tree session does not support this database format"));
    }
    if (auto valid_hdr = btree_internal::ValidateWritableDatabaseHeader(pager, *header, *geometry);
        !valid_hdr.has_value()) {
      return std::unexpected(std::move(valid_hdr.error()));
    }
    auto page_one = btree_internal::BtreeWriterCore::ReadPage1ForValidation(pager);
    if (!page_one.has_value()) {
      return std::unexpected(std::move(page_one.error()));
    }
    auto root = BtreePageView::Parse(page_one->frame().bytes(), PageNumber{1}, *geometry);
    if (!root.has_value()) {
      return std::unexpected(std::move(root.error()));
    }
    if (!root->is_table()) {
      return std::unexpected(Corruption("page one is not a table B-tree root"));
    }
  } else if (pager.page_count() != 0U) {
    return std::unexpected(Corruption("nonempty writable pager has no database header"));
  }
  assert(page_scratch.size() == pager.page_size().value() + 8U);
  auto workspace = btree_internal::BtreeWriteWorkspace::Create(
      pager.page_size(), page_scratch.first(pager.page_size().value()));
  if (!workspace.has_value()) {
    return std::unexpected(std::move(workspace.error()));
  }
  std::shared_ptr<btree_internal::BtreeWriterCore> core;
  try {
    core = std::make_shared<btree_internal::BtreeWriterCore>(
        database, pager.write_transaction_generation(), std::move(*workspace), geometry,
        record_options, managed);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
  auto claimed = pager.ClaimWriteCoordinator();
  if (!claimed.has_value()) {
    return std::unexpected(std::move(claimed.error()));
  }
  return core;
}

}  // namespace

Result<BtreeWriteSession> BtreeWriteSession::Open(BtreeDatabase& database) {
  auto core = OpenWriterCore(database, false, database.pager().page_scratch_bytes());
  if (!core.has_value()) {
    return std::unexpected(std::move(core.error()));
  }
  return BtreeWriteSession{std::move(*core)};
}

Result<BtreeWriteSession> BtreeWriteSession::OpenManaged(BtreeDatabase& database) {
  auto core = OpenWriterCore(database, true, database.pager().page_scratch_bytes());
  if (!core.has_value()) {
    return std::unexpected(std::move(core.error()));
  }
  return BtreeWriteSession{std::move(*core)};
}

Result<std::uint64_t> BtreeWriteSession::BeginManagedStatement() {
  return core_ != nullptr
             ? core_->BeginManagedStatement()
             : Result<std::uint64_t>{std::unexpected(Misuse("B-tree write session is moved from"))};
}

bool BtreeWriteSession::TryBeginManagedStatementFast(std::uint64_t& epoch_out) noexcept {
  return core_ != nullptr && core_->TryBeginManagedStatementFast(epoch_out);
}

void BtreeWriteSession::EndManagedStatement(std::uint64_t epoch) noexcept {
  if (core_ != nullptr) {
    core_->EndManagedStatement(epoch);
  }
}

Status BtreeWriteSession::OnSavepointRollback() {
  return core_ != nullptr ? core_->OnSavepointRollback()
                          : Status{std::unexpected(Misuse("B-tree write session is moved from"))};
}

bool BtreeWriteSession::requires_rollback() const noexcept {
  return core_ != nullptr && core_->requires_rollback();
}

Status BtreeWriteSession::InitializeDatabase(BtreeDatabaseOptions options) {
  return core_ != nullptr ? core_->InitializeDatabase(options)
                          : Status{std::unexpected(Misuse("B-tree write session is moved from"))};
}

Result<TableBtreeWriter> BtreeWriteSession::CreateTableBtreeForEpoch(
    std::uint64_t statement_epoch) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  auto created = core_->CreateRoot(true);
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  return TableBtreeWriter{core_, created->first, created->second, statement_epoch};
}

Result<TableBtreeWriter> BtreeWriteSession::CreateTableBtree() {
  return core_ != nullptr ? CreateTableBtreeForEpoch(core_->statement_epoch())
                          : Result<TableBtreeWriter>{
                                std::unexpected(Misuse("B-tree write session is moved from"))};
}

Result<IndexBtreeWriter> BtreeWriteSession::CreateIndexBtreeForEpoch(
    IndexComparisonInfo comparison_info, std::uint64_t statement_epoch) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  if (comparison_info.columns().empty()) {
    return std::unexpected(Misuse("index B-tree requires comparison metadata"));
  }
  auto created = core_->CreateRoot(false);
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  return IndexBtreeWriter{core_, created->first, created->second, statement_epoch,
                          std::move(comparison_info)};
}

Result<IndexBtreeWriter> BtreeWriteSession::CreateIndexBtree(IndexComparisonInfo comparison_info) {
  return core_ != nullptr
             ? CreateIndexBtreeForEpoch(std::move(comparison_info), core_->statement_epoch())
             : Result<IndexBtreeWriter>{
                   std::unexpected(Misuse("B-tree write session is moved from"))};
}

Result<TableBtreeWriter> BtreeWriteSession::OpenTableBtreeForEpoch(PageNumber root_page,
                                                                   std::uint64_t statement_epoch) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  auto incarnation = core_->OpenRoot(root_page, true);
  if (!incarnation.has_value()) {
    return std::unexpected(std::move(incarnation.error()));
  }
  return TableBtreeWriter{core_, root_page, *incarnation, statement_epoch};
}

Result<TableBtreeWriter> BtreeWriteSession::OpenTableBtree(PageNumber root_page) {
  return core_ != nullptr ? OpenTableBtreeForEpoch(root_page, core_->statement_epoch())
                          : Result<TableBtreeWriter>{
                                std::unexpected(Misuse("B-tree write session is moved from"))};
}

bool BtreeWriteSession::TryOpenTableBtreeFastForEpoch(
    PageNumber root_page, std::uint64_t statement_epoch,
    std::optional<TableBtreeWriter>& out) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  if (!core_->TryOpenRootFast(root_page, true, incarnation)) {
    return false;
  }
  out.emplace(TableBtreeWriter{core_, root_page, incarnation, statement_epoch});
  return true;
}

bool BtreeWriteSession::TryOpenTableBtreeFast(PageNumber root_page,
                                              std::optional<TableBtreeWriter>& out) noexcept {
  return core_ != nullptr &&
         TryOpenTableBtreeFastForEpoch(root_page, core_->statement_epoch(), out);
}

bool BtreeWriteSession::TryInsertTableRightmostFast(PageNumber root_page, std::int64_t rowid,
                                                    ByteView payload) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         core_->TryFastRightmostTableInsertBorrowOnly(root_page, rowid, payload);
}

bool BtreeWriteSession::TryValidateTableWriteRootFast(PageNumber root_page) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         !core_->HasCursorsOnRoot(root_page);
}

bool BtreeWriteSession::TryOpenWriteRootFast(PageNumber root_page, bool is_table) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, is_table, incarnation);
}

bool BtreeWriteSession::TryOpenFastWriteRoot(PageNumber root_page, bool is_table,
                                             FastWriteRootHandle& handle) noexcept {
  return core_ != nullptr && core_->TryBindFastWriteRoot(root_page, is_table, handle);
}

bool BtreeWriteSession::TryContainsTableRowIdFast(const FastWriteRootHandle& handle,
                                                  std::int64_t rowid, bool& found_out,
                                                  TableLeafHint* hint_out) noexcept {
  return core_ != nullptr && core_->TryValidateFastWriteRoot(handle, true) &&
         core_->TryContainsTableRowIdFast(handle.root_page_, rowid, found_out, hint_out,
                                          handle.entry_);
}

bool BtreeWriteSession::TryPeekTableRowFast(const FastWriteRootHandle& handle, std::int64_t rowid,
                                            std::optional<TableLeafHint> hint, bool& found_out,
                                            ByteView& local_payload_out,
                                            TableLeafHint* hint_out) noexcept {
  return core_ != nullptr && core_->TryValidateFastWriteRoot(handle, true) &&
         core_->TryPeekTableRowFast(handle.root_page_, rowid, hint, found_out, local_payload_out,
                                    hint_out, handle.entry_);
}

bool BtreeWriteSession::TryInsertTableRightmostFast(const FastWriteRootHandle& handle,
                                                    std::int64_t rowid, ByteView payload) noexcept {
  return core_ != nullptr && core_->TryValidateFastWriteRoot(handle, true) &&
         core_->TryFastRightmostTableInsertBorrowOnly(handle.root_page_, rowid, payload,
                                                      handle.entry_);
}

bool BtreeWriteSession::TryUpdateTableInPlaceFast(const FastWriteRootHandle& handle,
                                                  std::int64_t rowid, ByteView payload,
                                                  std::optional<TableLeafHint> hint) noexcept {
  return core_ != nullptr && core_->TryValidateFastWriteRoot(handle, true) &&
         core_->TryFastTableReplaceInPlaceBorrowOnly(handle.root_page_, rowid, payload, hint);
}

bool BtreeWriteSession::TryDeleteTableFast(const FastWriteRootHandle& handle, std::int64_t rowid,
                                           bool& deleted_out,
                                           std::optional<TableLeafHint> hint) noexcept {
  return core_ != nullptr && core_->TryValidateFastWriteRoot(handle, true) &&
         core_->TryFastTableLeafDeleteBorrowOnly(handle.root_page_, rowid, deleted_out, hint);
}

bool BtreeWriteSession::TryContainsTableRowIdFast(PageNumber root_page, std::int64_t rowid,
                                                  bool& found_out,
                                                  TableLeafHint* hint_out) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         core_->TryContainsTableRowIdFast(root_page, rowid, found_out, hint_out);
}

bool BtreeWriteSession::TryPeekTableRowFast(PageNumber root_page, std::int64_t rowid,
                                            std::optional<TableLeafHint> hint, bool& found_out,
                                            ByteView& local_payload_out,
                                            TableLeafHint* hint_out) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         core_->TryPeekTableRowFast(root_page, rowid, hint, found_out, local_payload_out, hint_out);
}

bool BtreeWriteSession::TryUpdateTableInPlaceFast(PageNumber root_page, std::int64_t rowid,
                                                  ByteView payload,
                                                  std::optional<TableLeafHint> hint) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         core_->TryFastTableReplaceInPlaceBorrowOnly(root_page, rowid, payload, hint);
}

bool BtreeWriteSession::TryDeleteTableFast(PageNumber root_page, std::int64_t rowid,
                                           bool& deleted_out,
                                           std::optional<TableLeafHint> hint) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         core_->TryFastTableLeafDeleteBorrowOnly(root_page, rowid, deleted_out, hint);
}

Result<bool> BtreeWriteSession::TryBulkBuildInt64Index(
    PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  return core_->TryBulkBuildInt64Index(root_page, sorted_pairs);
}

Result<bool> BtreeWriteSession::TryBulkBuildRealIndex(
    PageNumber root_page, std::span<const BulkIndexRealPair> sorted_pairs) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  return core_->TryBulkBuildRealIndex(root_page, sorted_pairs);
}

Result<IndexBtreeWriter> BtreeWriteSession::OpenIndexBtreeForEpoch(
    PageNumber root_page, IndexComparisonInfo comparison_info, std::uint64_t statement_epoch) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  if (comparison_info.columns().empty()) {
    return std::unexpected(Misuse("index B-tree requires comparison metadata"));
  }
  auto incarnation = core_->OpenRoot(root_page, false);
  if (!incarnation.has_value()) {
    return std::unexpected(std::move(incarnation.error()));
  }
  return IndexBtreeWriter{core_, root_page, *incarnation, statement_epoch,
                          std::move(comparison_info)};
}

Result<IndexBtreeWriter> BtreeWriteSession::OpenIndexBtree(PageNumber root_page,
                                                           IndexComparisonInfo comparison_info) {
  return core_ != nullptr ? OpenIndexBtreeForEpoch(root_page, std::move(comparison_info),
                                                   core_->statement_epoch())
                          : Result<IndexBtreeWriter>{
                                std::unexpected(Misuse("B-tree write session is moved from"))};
}

bool BtreeWriteSession::TryOpenIndexBtreeFastForEpoch(
    PageNumber root_page, const IndexComparisonInfo& comparison_info, std::uint64_t statement_epoch,
    std::optional<IndexBtreeWriter>& out) noexcept {
  if (core_ == nullptr || comparison_info.columns().empty()) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  if (!core_->TryOpenRootFast(root_page, false, incarnation)) {
    return false;
  }
  out.emplace(IndexBtreeWriter{core_, root_page, incarnation, statement_epoch, comparison_info});
  return true;
}

bool BtreeWriteSession::TryOpenIndexBtreeFast(PageNumber root_page,
                                              const IndexComparisonInfo& comparison_info,
                                              std::optional<IndexBtreeWriter>& out) noexcept {
  return core_ != nullptr &&
         TryOpenIndexBtreeFastForEpoch(root_page, comparison_info, core_->statement_epoch(), out);
}

Status BtreeWriteSession::DropBtree(PageNumber root_page) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  auto res = core_->DropAnyRoot(root_page, false);
  return res.has_value() ? Status{} : Status{std::unexpected(std::move(res.error()))};
}

Result<std::optional<BtreeRelocatedRoot>> BtreeWriteSession::DropBtreeAndCompactRoot(
    PageNumber root_page) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  return core_->DropAnyRoot(root_page, true);
}

Result<std::uint32_t> BtreeWriteSession::RunIncrementalVacuum(std::uint32_t max_pages) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  return core_->RunIncrementalVacuum(max_pages);
}

Result<std::uint32_t> BtreeWriteSession::RunAutoVacuumOnCommit(BtreeDatabase& database) {
  return btree_internal::RunAutoVacuumOnCommitImpl(database);
}

}  // namespace modern_sqlite
