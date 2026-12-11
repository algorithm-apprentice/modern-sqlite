#include "modern_sqlite/storage/btree/writer.hpp"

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

[[nodiscard]] Error NotFound(std::string_view message) noexcept { return Error::NotFound(message); }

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
  MutationPageOwner owner{*pager_, database_};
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
  MutationPageOwner owner{*pager_, database_};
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
  MutationPageOwner owner{*pager_, database_};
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
  }
}

void BtreeWriterCore::InvalidateRightmostHint(PageNumber root_page) noexcept {
  if (RootEntry* found = FindRootEntry(root_page); found != nullptr) {
    found->rightmost_leaf_valid = false;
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

using btree_internal::ValidateIndexWriterHandle;

bool IndexBtreeWriter::requires_rollback() const noexcept {
  return core_ != nullptr && core_->requires_rollback();
}

Result<std::optional<std::int64_t>> IndexBtreeWriter::FindPrefixRowId(
    std::span<const SqlValue> key) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  if (key.empty() || key.size() >= comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index prefix does not match comparison metadata"));
  }
  auto cursor = IndexBtreeCursor::Open(core_->database(), root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto found = cursor->Seek(key, BtreeSeekMode::GreaterOrEqual);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    return std::optional<std::int64_t>{};
  }
  auto comparison = cursor->CompareCurrent(key);
  if (!comparison.has_value()) {
    return std::unexpected(std::move(comparison.error()));
  }
  if (*comparison != std::weak_ordering::equivalent) {
    return std::optional<std::int64_t>{};
  }
  auto payload = cursor->CopyPayload();
  if (!payload.has_value()) {
    return std::unexpected(std::move(payload.error()));
  }
  auto record = RecordView::Parse(payload->view(), core_->record_options());
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  if (record->field_count() != comparison_info_.columns().size()) {
    return std::unexpected(Corruption("index record field count does not match metadata"));
  }
  auto field = record->field(record->field_count() - 1U);
  if (!field.has_value()) {
    return std::unexpected(std::move(field.error()));
  }
  const std::optional<std::int64_t> rowid = field->integer_value();
  if (!rowid.has_value()) {
    return std::unexpected(Corruption("index record rowid suffix is not an integer"));
  }
  return rowid;
}

Status IndexBtreeWriter::Insert(std::span<const SqlValue> values) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  if (values.size() == 2U && values[0].type() == SqlValueType::Integer &&
      values[1].type() == SqlValueType::Integer) {
    const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
    std::array<std::byte, 24> stack_rec{};
    const std::int64_t v0 = values[0].integer_value().value_or(0);
    const std::int64_t v1 = values[1].integer_value().value_or(0);
    const RecordIntSpec s0 = SelectRecordIntSpec(v0, allow_const);
    const RecordIntSpec s1 = SelectRecordIntSpec(v1, allow_const);
    EncodeRecordSignedInt(stack_rec.data() + 3U, v0, s0.byte_len);
    EncodeRecordSignedInt(stack_rec.data() + 3U + s0.byte_len, v1, s1.byte_len);
    stack_rec[0] = std::byte{3};
    stack_rec[1] = static_cast<std::byte>(s0.serial_type);
    stack_rec[2] = static_cast<std::byte>(s1.serial_type);
    const ByteView rec_view{stack_rec.data(), std::size_t{3U} + s0.byte_len + s1.byte_len};
    btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
    auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    std::vector<std::byte> scratch;
    return cursor->InsertIndex(rec_view, values, btree_internal::BtreeInsertMode::InsertOnly,
                               scratch, core_->workspace(), true);
  }
  auto record = EncodeRecord(values, core_->record_options());
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  return cursor->InsertIndex(record->view(), values, btree_internal::BtreeInsertMode::InsertOnly,
                             scratch, core_->workspace(), true);
}

Status IndexBtreeWriter::InsertEncoded(ByteView record) {
  auto inserted = InsertEncodedRecord(record, btree_internal::BtreeInsertMode::InsertOnly);
  return inserted.has_value() ? Status{} : Status{std::unexpected(std::move(inserted.error()))};
}

Result<bool> IndexBtreeWriter::InsertOrReplaceEncoded(ByteView record) {
  return InsertEncodedRecord(record, btree_internal::BtreeInsertMode::Replace);
}

Result<bool> IndexBtreeWriter::InsertIfAbsentEncoded(ByteView record) {
  return InsertEncodedRecord(record, btree_internal::BtreeInsertMode::KeepExisting);
}

Result<bool> IndexBtreeWriter::InsertEncodedRecord(ByteView record,
                                                   btree_internal::BtreeInsertMode mode) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;  // BYTE_VECTOR_RESIZABLE_SCRATCH
  return cursor->InsertIndexRecord(record, mode, scratch, core_->workspace());
}

class IndexBtreeAppendCursor::Impl final : public btree_internal::RetainedMutationCursorState {
 public:
  using RetainedMutationCursorState::RetainedMutationCursorState;

  [[nodiscard]] static Result<std::unique_ptr<Impl>> Create(
      std::shared_ptr<btree_internal::BtreeWriterCore> core, PageNumber root_page,
      btree_internal::BtreeWriterCore::RootValidation validation,
      IndexComparisonInfo comparison_info) {
    auto impl = RetainedMutationCursorState::Create<Impl>(std::move(core), root_page, validation,
                                                          std::move(comparison_info));
    if (!impl.has_value()) {
      return std::unexpected(std::move(impl.error()));
    }
    auto& cursor = (*impl)->cursor_;
    if (!cursor.has_value()) {
      return std::unexpected(Misuse("retained append cursor was not initialized"));
    }
    auto prepared = cursor->BeginIndexAppend();
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    return impl;
  }
};

Result<IndexBtreeAppendCursor> IndexBtreeWriter::OpenAppendCursor() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto impl = IndexBtreeAppendCursor::Impl::Create(
      core_, root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_},
      comparison_info_);
  if (!impl.has_value()) {
    return std::unexpected(std::move(impl.error()));
  }
  return IndexBtreeAppendCursor{std::move(*impl)};
}

IndexBtreeAppendCursor::IndexBtreeAppendCursor(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
IndexBtreeAppendCursor::IndexBtreeAppendCursor(IndexBtreeAppendCursor&&) noexcept = default;
IndexBtreeAppendCursor& IndexBtreeAppendCursor::operator=(IndexBtreeAppendCursor&&) noexcept =
    default;
IndexBtreeAppendCursor::~IndexBtreeAppendCursor() = default;

Status IndexBtreeAppendCursor::AppendSorted(const RecordView& record) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("index append cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return valid;
  }
  if (impl_->core_->record_options().schema_format == RecordSchemaFormat::Four) {
    if (record.field_count() != impl_->cursor_->IndexColumns().size()) {
      return std::unexpected(Misuse("index append record does not match its physical metadata"));
    }
    auto fast = impl_->cursor_->TryFastAppendIndexLeaf(record.encoded());
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (*fast) {
      return {};
    }
    return impl_->ApplyMutation([this, &record] {
      return impl_->cursor_->AppendIndexRecord(record, impl_->core_->workspace());
    });
  }
  auto checked = RecordView::Parse(record.encoded(), impl_->core_->record_options());
  if (!checked.has_value()) {
    return std::unexpected(std::move(checked.error()));
  }
  if (checked->field_count() != impl_->cursor_->IndexColumns().size()) {
    return std::unexpected(Misuse("index append record does not match its physical metadata"));
  }
  auto fast = impl_->cursor_->TryFastAppendIndexLeaf(checked->encoded());
  if (!fast.has_value()) {
    return std::unexpected(std::move(fast.error()));
  }
  if (*fast) {
    return {};
  }
  return impl_->ApplyMutation([this, &checked] {
    return impl_->cursor_->AppendIndexRecord(*checked, impl_->core_->workspace());
  });
}

Status IndexBtreeAppendCursor::AppendSortedEncoded(ByteView encoded,
                                                   std::size_t expected_field_count) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("index append cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return valid;
  }
  if (impl_->core_->record_options().schema_format == RecordSchemaFormat::Four &&
      expected_field_count == impl_->cursor_->IndexColumns().size()) {
    auto fast = impl_->cursor_->TryFastAppendIndexLeaf(encoded);
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (*fast) {
      return {};
    }
  }
  auto parsed = RecordView::Parse(encoded, impl_->core_->record_options());
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  return AppendSorted(*parsed);
}

Result<bool> IndexBtreeWriter::ContainsEncoded(ByteView key) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto key_view = RecordView::Parse(key, core_->record_options());
  if (!key_view.has_value()) {
    return std::unexpected(std::move(key_view.error()));
  }
  if (key_view->field_count() < comparison_info_.columns().size()) {
    return std::unexpected(
        Misuse("encoded index key has fewer fields than its comparison metadata"));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto seek = cursor->SeekIndexRecord(*key_view, scratch);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  return seek->exact;
}

Status IndexBtreeWriter::ReplaceEncoded(ByteView record) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  auto record_view = RecordView::Parse(record, core_->record_options());
  if (!record_view.has_value()) {
    return std::unexpected(std::move(record_view.error()));
  }
  if (record_view->field_count() < comparison_info_.columns().size()) {
    return std::unexpected(Misuse("encoded index record has fewer fields than its comparison key"));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto seek = cursor->SeekIndexRecord(*record_view, scratch);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  if (!seek->exact) {
    return std::unexpected(NotFound("encoded index key does not exist"));
  }
  auto replaced = cursor->InsertIndexRecord(record, btree_internal::BtreeInsertMode::Replace,
                                            scratch, core_->workspace());
  return replaced.has_value() ? Status{} : Status{std::unexpected(std::move(replaced.error()))};
}

Result<bool> IndexBtreeWriter::Delete(std::span<const SqlValue> values) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto deleted = cursor->DeleteIndex(values, scratch, core_->workspace());
  if (!deleted.has_value()) {
    return deleted.error().code() == ErrorCode::NotFound
               ? Result<bool>{false}
               : Result<bool>{std::unexpected(std::move(deleted.error()))};
  }
  return true;
}

Result<bool> IndexBtreeWriter::DeleteEncoded(ByteView record) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto deleted = cursor->DeleteIndexRecord(record, scratch, core_->workspace());
  if (!deleted.has_value()) {
    return deleted.error().code() == ErrorCode::NotFound
               ? Result<bool>{false}
               : Result<bool>{std::unexpected(std::move(deleted.error()))};
  }
  return true;
}

Result<bool> IndexBtreeWriter::DeleteLast() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  return cursor->DeleteLastIndex(core_->workspace());
}

Result<std::uint64_t> IndexBtreeWriter::Clear() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto geometry = core_->geometry();
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return core_->ClearRoot(root_page_, *geometry);
}

Status IndexBtreeWriter::Drop() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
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
