#include "modern_sqlite/storage/btree/writer.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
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
#include "writer_index_search.hpp"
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

using btree_internal::TryCountLocalRecordFields;
using btree_internal::TryEncodeIndexRecordStack;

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

IndexBtreeWriter::FastMutationStatus BtreeWriterCore::TryFastIndexLeafInsertBorrowOnly(
    PageNumber root_page, ByteView record, std::span<const SqlValue> values,
    const IndexComparisonInfo& info, std::optional<std::size_t> unique_key_count,
    const FastRootEntry* known_entry) noexcept {
  using StatusKind = IndexBtreeWriter::FastMutationStatus;
  if (!geometry_.has_value() || database_->HasCursorsFast(root_page) ||
      (info.fast_key_flags() & IndexComparisonInfo::kFastAllBuiltinCollations) == 0U) {
    return StatusKind::Fallback;
  }
  const BtreePageGeometry& geom = *geometry_;
  const std::size_t page_size = geom.page_size().value();
  const std::size_t usable_size = geom.usable_size().value();
  const std::size_t max_index_local = geom.maximum_index_local_payload().value();
  if (record.size() > max_index_local) {
    return StatusKind::Fallback;
  }
  std::array<std::byte, 9> payload_vbuf;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::size_t payload_vlen = 1U;
  if (record.size() < 0x80U) [[likely]] {
    payload_vbuf[0] = static_cast<std::byte>(record.size());
  } else {
    const auto payload_vlen_res = EncodeSqliteVarint(record.size(), MutableByteView{payload_vbuf});
    if (!payload_vlen_res.has_value()) {
      return StatusKind::Fallback;
    }
    payload_vlen = payload_vlen_res->value();
  }
  const std::size_t unpadded = payload_vlen + record.size();
  const std::size_t cell_size = unpadded < 4U ? 4U : unpadded;

  const auto columns = info.columns();
  const PreparedIndexKey prepared_key = PrepareIndexKey(values, info, record_options_, 0);
  const PageCache* const fast_cache = pager_->TryFastWriteCacheForPeek();
  const std::uint32_t page_count = pager_->page_count();
  const std::uint32_t locking_page = geom.locking_page().value();
  PageNumber cur_page = root_page;
  std::size_t start_depth = 0U;
  PageCache::BorrowableSlot matched_slot{};
  if (fast_cache != nullptr) [[likely]] {
    const FastRootEntry* const hint_entry =
        known_entry != nullptr ? known_entry : FindRootEntry(root_page);
    if (hint_entry != nullptr && hint_entry->last_index_leaf_valid &&
        hint_entry->last_index_desc0 == prepared_key.desc0) {
      if (prepared_key.kind == PreparedIndexKey::Kind::TwoInt64) {
        const std::int64_t kf = hint_entry->last_index_k_first;
        const std::int64_t kl = hint_entry->last_index_k_last;
        if (hint_entry->last_index_kind == 1U &&
            (!prepared_key.desc0 ? (prepared_key.target0 > kf && prepared_key.target0 < kl)
                                 : (prepared_key.target0 < kf && prepared_key.target0 > kl)) &&
            VerifyLastIndexLeafTwoInt64(root_page, geom, prepared_key, fast_cache, page_count,
                                        *hint_entry, cur_page, &matched_slot)) {
          start_depth = 1U;
        }
      } else if (prepared_key.kind == PreparedIndexKey::Kind::TextBinary &&
                 hint_entry->last_index_kind == 2U &&
                 TryMatchLastIndexLeaf(root_page, geom, prepared_key, fast_cache, page_count,
                                       cur_page, hint_entry, &matched_slot)) {
        start_depth = 1U;
      }
    }
  }
  for (std::size_t depth = start_depth; depth < kMaximumBtreeDepth; ++depth) {
    const std::uint32_t pg = cur_page.value();
    if (pg == 0U || pg > page_count || pg == locking_page) {
      return StatusKind::Fallback;
    }
    const PageCache::BorrowableSlot cur_slot =
        (depth == start_depth && matched_slot.valid())
            ? matched_slot
            : (fast_cache != nullptr ? fast_cache->TryPeekBorrowableSlotFast(cur_page)
                                     : PageCache::BorrowableSlot{});
    const PageFrame* const peek =
        cur_slot.valid() ? cur_slot.frame()
                         : (fast_cache != nullptr ? nullptr : pager_->TryPeekCachedFrame(cur_page));
    if (peek == nullptr) {
      return StatusKind::Fallback;
    }
    const ByteView ro = peek->bytes();
    const std::uint64_t hint_key = BtreePageView::HeaderHintKey(cur_page, geom);
    std::optional<BtreePageView> view;
    std::optional<std::size_t> cached_free;
    bool is_leaf = false;
    std::size_t cell_count = 0U;
    std::size_t content_offset = 0U;
    std::size_t first_fb = 0U;
    std::size_t updated_fragments = 0U;
    std::size_t ptr_array_off = 0U;
    bool has_rightmost = false;
    PageNumber rightmost_child{};
    BtreePageSearchResult search{};
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    bool searched_raw = false;
    const PageFrame::HeaderHint& hh = peek->header_hint();
    if (hh.key == hint_key && peek->page_number() == cur_page && ro.size() == page_size)
        [[likely]] {
      const auto ptype = static_cast<BtreePageType>(static_cast<std::uint8_t>(hh.word0 & 0xFFU));
      if (ptype == BtreePageType::LeafIndex || ptype == BtreePageType::InteriorIndex) [[likely]] {
        is_leaf = (ptype == BtreePageType::LeafIndex);
        updated_fragments = static_cast<std::size_t>((hh.word0 >> 8U) & 0xFFU);
        first_fb = static_cast<std::size_t>((hh.word0 >> 16U) & 0xFFFFU);
        cell_count = static_cast<std::size_t>((hh.word0 >> 32U) & 0xFFFFU);
        const auto raw_content = static_cast<std::size_t>((hh.word0 >> 48U) & 0xFFFFU);
        content_offset = raw_content == 0U ? 65536U : raw_content;
        ptr_array_off = static_cast<std::size_t>((hh.word1 >> 33U) & 0xFFFFU);
        has_rightmost = ((hh.word1 >> 32U) & 1U) != 0U;
        if (has_rightmost) {
          rightmost_child = PageNumber{static_cast<std::uint32_t>(hh.word1 & 0xFFFFFFFFU)};
        } else if ((hh.word1 & kLeafFreeBytesValidBit) != 0U) {
          cached_free = static_cast<std::size_t>(hh.word1 & kLeafFreeBytesMask);
        }
        if (cell_count == 0U && (!is_leaf || depth != 0U)) {
          return StatusKind::Fallback;
        }
        const RawIndexPageView raw_page{
            .page = ro,
            .cell_pointer_array_offset = ptr_array_off,
            .cell_count = cell_count,
            .cell_content_offset = content_offset,
            .usable_size = usable_size,
            .max_local = max_index_local,
            .locking_page = locking_page,
            .is_leaf = is_leaf,
        };
        searched_raw = TrySearchCachedIndexPageRaw(raw_page, prepared_key, *peek, hint_key, search);
      }
    }
#else
    (void)page_size;
    constexpr bool searched_raw = false;
#endif
    if (!searched_raw) {
      cached_free.reset();
      std::uint64_t parsed_hkey = hint_key;
      if (!TryParseCachedPage(*peek, cur_page, geom, view, &cached_free, &parsed_hkey)) {
        auto parsed = ParseCachedPage(*peek, cur_page, geom);
        if (!parsed.has_value()) {
          return StatusKind::Fallback;
        }
        view.emplace(*parsed);
      }
      if (!view.has_value()) {
        return StatusKind::Fallback;
      }
      const BtreePageView& page_view = *view;
      if (page_view.is_table()) {
        return StatusKind::Fallback;
      }
      is_leaf = page_view.is_leaf();
      cell_count = page_view.cell_count();
      if (cell_count == 0U && (!is_leaf || depth != 0U)) {
        return StatusKind::Fallback;
      }
      if (!TrySearchIndexPagePrepared(page_view, prepared_key, values, columns, record_options_,
                                      search, peek, hint_key)) {
        return StatusKind::Fallback;
      }
      content_offset = page_view.cell_content_offset().value();
      first_fb = page_view.first_freeblock();
      updated_fragments = page_view.fragmented_free_bytes().value();
      ptr_array_off = (cur_page == PageNumber{1} ? 100U : 0U) + (is_leaf ? 8U : 12U);
      if (const auto rm = page_view.rightmost_child(); rm.has_value()) {
        has_rightmost = true;
        rightmost_child = *rm;
      } else {
        has_rightmost = false;
      }
    }
    if (!is_leaf) {
      if (search.comparison == 0) {
        return StatusKind::Fallback;
      }
      if (search.insertion_index == cell_count) {
        if (!has_rightmost) {
          return StatusKind::Fallback;
        }
        cur_page = rightmost_child;
        continue;
      }
      std::uint16_t raw_off = 0U;
      std::memcpy(&raw_off, ro.data() + ptr_array_off + (search.insertion_index * 2U),
                  sizeof(raw_off));
      const std::size_t cell_off =
          std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
      if (cell_off < content_offset || cell_off > usable_size - 5U) [[unlikely]] {
        return StatusKind::Fallback;
      }
      std::uint32_t raw_child = 0U;
      std::memcpy(&raw_child, ro.data() + cell_off, sizeof(raw_child));
      const std::uint32_t child =
          std::endian::native == std::endian::little ? std::byteswap(raw_child) : raw_child;
      if (child == 0U || child > page_count || child == locking_page) [[unlikely]] {
        return StatusKind::Fallback;
      }
      cur_page = PageNumber{child};
      continue;
    }
    if (search.comparison == 0) {
      return StatusKind::Fallback;
    }
    if (unique_key_count.has_value()) {
      const std::size_t kcount = *unique_key_count;
      const std::span<const SqlValue> key_prefix = values.first(kcount);
      const bool has_null = std::ranges::any_of(
          key_prefix, [](const SqlValue& v) noexcept { return v.type() == SqlValueType::Null; });
      if (!has_null) {
        const bool is_root = (depth == 0U);
        if (!is_root && (search.insertion_index == 0U || search.insertion_index == cell_count)) {
          return StatusKind::Fallback;
        }
        if (!view.has_value()) {
          const PageFrame::HeaderHint& h = peek->header_hint();
          view.emplace(BtreePageView::FromCachedHeader(ro, cur_page, geom, h.word0, h.word1));
        }
        const BtreePageView& page_view = *view;
        const auto check_neighbor = [&](std::size_t idx) noexcept -> StatusKind {
          ByteView neighbor_local{};
          if (!page_view.TryDecodeIndexLocalCell(idx, neighbor_local)) {
            return StatusKind::Fallback;
          }
          auto cmp = CompareEncodedIndexRecord(neighbor_local, key_prefix, columns,
                                               EqualPrefixResult::Equivalent, record_options_);
          if (!cmp.has_value()) {
            return StatusKind::Fallback;
          }
          return cmp->ordering == std::weak_ordering::equivalent ? StatusKind::Duplicate
                                                                 : StatusKind::Done;
        };
        if (search.insertion_index > 0U) {
          const StatusKind st = check_neighbor(search.insertion_index - 1U);
          if (st != StatusKind::Done) {
            return st;
          }
        }
        if (search.insertion_index < cell_count) {
          const StatusKind st = check_neighbor(search.insertion_index);
          if (st != StatusKind::Done) {
            return st;
          }
        }
      }
    }

    const std::size_t hdr = cur_page == PageNumber{1} ? 100U : 0U;
    const std::size_t pointer_end = hdr + 8U + (cell_count * 2U);
    std::optional<std::size_t> updated_free =
        (cached_free.has_value() && *cached_free >= cell_size + 2U)
            ? std::optional<std::size_t>{*cached_free - (cell_size + 2U)}
            : std::nullopt;
    std::size_t new_offset = 0U;
    std::size_t updated_content_offset = 0U;
    std::size_t updated_first_fb = first_fb;
    bool direct_unallocated = false;
    LeafAllocPlan alloc{};
    if (first_fb == 0U && content_offset >= pointer_end &&
        cell_size + 2U <= content_offset - pointer_end) [[likely]] {
      direct_unallocated = true;
      new_offset = content_offset - cell_size;
      updated_content_offset = new_offset;
      updated_free = (content_offset - pointer_end) + updated_fragments - (cell_size + 2U);
    } else {
      if (!PlanLeafAllocateSpace(ro,
                                 LeafAllocRequest{
                                     .header_offset = hdr,
                                     .usable_size = usable_size,
                                     .cell_count = cell_count,
                                     .cell_size = cell_size,
                                     .adding_cell = true,
                                 },
                                 alloc)) {
        return StatusKind::Fallback;
      }
      new_offset = alloc.alloc_offset;
      updated_content_offset = alloc.updated_content_offset;
      updated_first_fb = alloc.updated_first_freeblock;
      updated_fragments = alloc.updated_fragments;
    }

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    bool keep_leaf_bounds = false;
    PageFrame::IndexPivotHint& leaf_hint = peek->index_pivot_hint();
    if (prepared_key.kind == PreparedIndexKey::Kind::TwoInt64) {
      const std::uint64_t pkey =
          hint_key ^ (prepared_key.desc0 ? 0x7000000000000001ULL : 0x7000000000000000ULL);
      keep_leaf_bounds =
          (leaf_hint.state == 7U && leaf_hint.key == pkey && leaf_hint.cell_count == cell_count);
    } else if (prepared_key.kind == PreparedIndexKey::Kind::TextBinary) {
      const std::uint64_t pkey =
          hint_key ^ (prepared_key.desc0 ? 0x8000000000000001ULL : 0x8000000000000000ULL);
      if (leaf_hint.state == 8U && leaf_hint.key == pkey && leaf_hint.cell_count == cell_count) {
        const bool interior_insert =
            search.insertion_index > 0U && search.insertion_index < cell_count;
        keep_leaf_bounds =
            interior_insert || (prepared_key.text.size() >= leaf_hint.prefix_len &&
                                (leaf_hint.prefix_len == 0U ||
                                 (prepared_key.text_w0 >> ((8U - leaf_hint.prefix_len) * 8U)) ==
                                     leaf_hint.prefix_word));
      }
    }
#else
    constexpr bool keep_leaf_bounds = false;
#endif
    const MutableByteView writable = pager_->TryBorrowUnpinnedWritableSlot(
        cur_slot, cur_page,
        keep_leaf_bounds ? Pager::UnpinnedWritableHintPolicy::PreserveHeaderAndPivot
                         : Pager::UnpinnedWritableHintPolicy::PreserveHeader);
    if (writable.empty()) {
      return StatusKind::Fallback;
    }
    if (direct_unallocated) [[likely]] {
      StoreBigEndian<std::uint16_t>(
          writable.subspan(hdr + 5U, 2U).first<2U>(),
          static_cast<std::uint16_t>(new_offset == 65536U ? 0U : new_offset));
    } else {
      ApplyLeafAllocateSpace(writable, hdr, alloc);
    }
    std::byte* const dst = writable.data();
    if (payload_vlen == 1U) [[likely]] {
      dst[new_offset] = payload_vbuf[0];
    } else {
      CopySmallCellBytes(dst + new_offset, payload_vbuf.data(), payload_vlen);
    }
    CopySmallCellBytes(dst + new_offset + payload_vlen, record.data(), record.size());
    if (unpadded < cell_size) {
      std::memset(dst + new_offset + unpadded, 0, cell_size - unpadded);
    }
    const std::size_t ptr_off = hdr + 8U + (search.insertion_index * 2U);
    if (search.insertion_index < cell_count) {
      std::memmove(dst + static_cast<std::ptrdiff_t>(ptr_off + 2U),
                   dst + static_cast<std::ptrdiff_t>(ptr_off),
                   2U * (cell_count - search.insertion_index));
    }
    StoreBigEndian<std::uint16_t>(writable.subspan(ptr_off, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(new_offset));
    StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 3U, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(cell_count + 1U));
    UpdateLeafHeaderHintWithKey(*peek, hint_key, BtreePageType::LeafIndex, hdr, cell_count + 1U,
                                updated_content_offset, updated_first_fb, updated_fragments,
                                updated_free);
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    if (keep_leaf_bounds) [[likely]] {
      if (leaf_hint.state == 7U) {
        if (search.insertion_index == 0U) {
          leaf_hint.pivots[0] = prepared_key.target0;
        } else if (search.insertion_index == cell_count) {
          leaf_hint.pivots[1] = prepared_key.target0;
        }
        RecordLastIndexLeaf(root_page, cur_page, leaf_hint.pivots[0], leaf_hint.pivots[1],
                            prepared_key.desc0, known_entry);
      } else if (leaf_hint.state == 8U) {
        const std::uint64_t inserted_w = PreparedTextWordAt(prepared_key, leaf_hint.prefix_len);
        if (search.insertion_index == 0U) {
          leaf_hint.pivots[0] = std::bit_cast<std::int64_t>(inserted_w);
        } else if (search.insertion_index == cell_count) {
          leaf_hint.pivots[1] = std::bit_cast<std::int64_t>(inserted_w);
        }
        if (leaf_hint.pivots[9] != 0) [[likely]] {
          UpdateTextLeafSamplesOnInsert(leaf_hint, search.insertion_index);
        } else if (leaf_hint.pivots[4] != 0) {
          const auto hlen =
              static_cast<std::size_t>(static_cast<std::uint64_t>(leaf_hint.pivots[4]) & 0xFFFFU);
          const bool same_text = prepared_key.has_second_int64 && !prepared_key.has_third_int64 &&
                                 prepared_key.text.size() == hlen &&
                                 inserted_w == std::bit_cast<std::uint64_t>(leaf_hint.pivots[0]) &&
                                 (leaf_hint.prefix_len == 0U ||
                                  (prepared_key.text_w0 >> ((8U - leaf_hint.prefix_len) * 8U)) ==
                                      leaf_hint.prefix_word);
          if (!same_text) {
            leaf_hint.pivots[4] = 0;
          } else if (search.insertion_index == 0U) {
            leaf_hint.pivots[2] = prepared_key.target1;
          } else if (search.insertion_index == cell_count) {
            leaf_hint.pivots[3] = prepared_key.target1;
          }
        }
        RecordLastIndexLeafText(root_page, cur_page, leaf_hint.prefix_len, leaf_hint.prefix_word,
                                std::bit_cast<std::uint64_t>(leaf_hint.pivots[0]),
                                std::bit_cast<std::uint64_t>(leaf_hint.pivots[1]),
                                prepared_key.desc0, known_entry);
      }
      leaf_hint.cell_count = static_cast<std::uint16_t>(cell_count + 1U);
    }
#endif
    return StatusKind::Done;
  }
  return StatusKind::Fallback;
}

IndexBtreeWriter::FastMutationStatus BtreeWriterCore::TryFastIndexLeafDeleteBorrowOnly(
    PageNumber root_page, std::span<const SqlValue> values, const IndexComparisonInfo& info,
    const FastRootEntry* known_entry) noexcept {
  using StatusKind = IndexBtreeWriter::FastMutationStatus;
  if (!geometry_.has_value() || database_->HasCursorsFast(root_page) ||
      (info.fast_key_flags() & IndexComparisonInfo::kFastAllBuiltinCollations) == 0U) {
    return StatusKind::Fallback;
  }
  const BtreePageGeometry& geom = *geometry_;
  const std::size_t page_size = geom.page_size().value();
  const std::size_t usable_size = geom.usable_size().value();
  const std::size_t max_index_local = geom.maximum_index_local_payload().value();
  const auto columns = info.columns();
  const PreparedIndexKey prepared_key = PrepareIndexKey(values, info, record_options_, 0);
  const PageCache* const fast_cache = pager_->TryFastWriteCacheForPeek();
  const std::uint32_t page_count = pager_->page_count();
  const std::uint32_t locking_page = geom.locking_page().value();
  PageNumber cur_page = root_page;
  std::size_t start_depth = 0U;
  PageCache::BorrowableSlot matched_slot{};
  if (fast_cache != nullptr) [[likely]] {
    const FastRootEntry* const hint_entry =
        known_entry != nullptr ? known_entry : FindRootEntry(root_page);
    if (hint_entry != nullptr && hint_entry->last_index_leaf_valid &&
        hint_entry->last_index_desc0 == prepared_key.desc0) {
      if (prepared_key.kind == PreparedIndexKey::Kind::TwoInt64) {
        const std::int64_t kf = hint_entry->last_index_k_first;
        const std::int64_t kl = hint_entry->last_index_k_last;
        if (hint_entry->last_index_kind == 1U &&
            (!prepared_key.desc0 ? (prepared_key.target0 > kf && prepared_key.target0 < kl)
                                 : (prepared_key.target0 < kf && prepared_key.target0 > kl)) &&
            VerifyLastIndexLeafTwoInt64(root_page, geom, prepared_key, fast_cache, page_count,
                                        *hint_entry, cur_page, &matched_slot)) {
          start_depth = 1U;
        }
      } else if (prepared_key.kind == PreparedIndexKey::Kind::TextBinary &&
                 hint_entry->last_index_kind == 2U &&
                 TryMatchLastIndexLeaf(root_page, geom, prepared_key, fast_cache, page_count,
                                       cur_page, hint_entry, &matched_slot)) {
        start_depth = 1U;
      }
    }
  }
  for (std::size_t depth = start_depth; depth < kMaximumBtreeDepth; ++depth) {
    const std::uint32_t pg = cur_page.value();
    if (pg == 0U || pg > page_count || pg == locking_page) {
      return StatusKind::Fallback;
    }
    const PageCache::BorrowableSlot cur_slot =
        (depth == start_depth && matched_slot.valid())
            ? matched_slot
            : (fast_cache != nullptr ? fast_cache->TryPeekBorrowableSlotFast(cur_page)
                                     : PageCache::BorrowableSlot{});
    const PageFrame* const peek =
        cur_slot.valid() ? cur_slot.frame()
                         : (fast_cache != nullptr ? nullptr : pager_->TryPeekCachedFrame(cur_page));
    if (peek == nullptr) {
      return StatusKind::Fallback;
    }
    const ByteView ro = peek->bytes();
    const std::uint64_t hint_key = BtreePageView::HeaderHintKey(cur_page, geom);
    std::optional<BtreePageView> view;
    std::optional<std::size_t> cached_free;
    bool is_leaf = false;
    std::size_t cell_count = 0U;
    std::size_t content_offset = 0U;
    std::size_t ptr_array_off = 0U;
    bool has_rightmost = false;
    PageNumber rightmost_child{};
    BtreePageSearchResult search{};
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    bool searched_raw = false;
    const PageFrame::HeaderHint& hh = peek->header_hint();
    if (hh.key == hint_key && peek->page_number() == cur_page && ro.size() == page_size)
        [[likely]] {
      const auto ptype = static_cast<BtreePageType>(static_cast<std::uint8_t>(hh.word0 & 0xFFU));
      if (ptype == BtreePageType::LeafIndex || ptype == BtreePageType::InteriorIndex) [[likely]] {
        is_leaf = (ptype == BtreePageType::LeafIndex);
        cell_count = static_cast<std::size_t>((hh.word0 >> 32U) & 0xFFFFU);
        const auto raw_content = static_cast<std::size_t>((hh.word0 >> 48U) & 0xFFFFU);
        content_offset = raw_content == 0U ? 65536U : raw_content;
        ptr_array_off = static_cast<std::size_t>((hh.word1 >> 33U) & 0xFFFFU);
        has_rightmost = ((hh.word1 >> 32U) & 1U) != 0U;
        if (has_rightmost) {
          rightmost_child = PageNumber{static_cast<std::uint32_t>(hh.word1 & 0xFFFFFFFFU)};
        } else if ((hh.word1 & kLeafFreeBytesValidBit) != 0U) {
          cached_free = static_cast<std::size_t>(hh.word1 & kLeafFreeBytesMask);
        }
        if (cell_count == 0U) {
          if (depth == 0U && is_leaf) {
            return StatusKind::NotFound;
          }
          return StatusKind::Fallback;
        }
        const RawIndexPageView raw_page{
            .page = ro,
            .cell_pointer_array_offset = ptr_array_off,
            .cell_count = cell_count,
            .cell_content_offset = content_offset,
            .usable_size = usable_size,
            .max_local = max_index_local,
            .locking_page = locking_page,
            .is_leaf = is_leaf,
        };
        searched_raw = TrySearchCachedIndexPageRaw(raw_page, prepared_key, *peek, hint_key, search);
      }
    }
#else
    (void)page_size;
    constexpr bool searched_raw = false;
#endif
    if (!searched_raw) {
      cached_free.reset();
      std::uint64_t parsed_hkey = hint_key;
      if (!TryParseCachedPage(*peek, cur_page, geom, view, &cached_free, &parsed_hkey)) {
        auto parsed = ParseCachedPage(*peek, cur_page, geom);
        if (!parsed.has_value()) {
          return StatusKind::Fallback;
        }
        view.emplace(*parsed);
      }
      if (!view.has_value()) {
        return StatusKind::Fallback;
      }
      const BtreePageView& page_view = *view;
      if (page_view.is_table()) {
        return StatusKind::Fallback;
      }
      is_leaf = page_view.is_leaf();
      cell_count = page_view.cell_count();
      if (cell_count == 0U) {
        if (depth == 0U && is_leaf) {
          return StatusKind::NotFound;
        }
        return StatusKind::Fallback;
      }
      if (!TrySearchIndexPagePrepared(page_view, prepared_key, values, columns, record_options_,
                                      search, peek, hint_key)) {
        return StatusKind::Fallback;
      }
      content_offset = page_view.cell_content_offset().value();
      ptr_array_off = (cur_page == PageNumber{1} ? 100U : 0U) + (is_leaf ? 8U : 12U);
      if (const auto rm = page_view.rightmost_child(); rm.has_value()) {
        has_rightmost = true;
        rightmost_child = *rm;
      } else {
        has_rightmost = false;
      }
    }
    if (!is_leaf) {
      if (search.comparison == 0) {
        return StatusKind::Fallback;
      }
      if (search.insertion_index == cell_count) {
        if (!has_rightmost) {
          return StatusKind::Fallback;
        }
        cur_page = rightmost_child;
        continue;
      }
      std::uint16_t raw_off = 0U;
      std::memcpy(&raw_off, ro.data() + ptr_array_off + (search.insertion_index * 2U),
                  sizeof(raw_off));
      const std::size_t cell_off =
          std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
      if (cell_off < content_offset || cell_off > usable_size - 5U) [[unlikely]] {
        return StatusKind::Fallback;
      }
      std::uint32_t raw_child = 0U;
      std::memcpy(&raw_child, ro.data() + cell_off, sizeof(raw_child));
      const std::uint32_t child =
          std::endian::native == std::endian::little ? std::byteswap(raw_child) : raw_child;
      if (child == 0U || child > page_count || child == locking_page) [[unlikely]] {
        return StatusKind::Fallback;
      }
      cur_page = PageNumber{child};
      continue;
    }
    if (search.comparison != 0) {
      return StatusKind::NotFound;
    }
    const std::size_t hdr = cur_page == PageNumber{1} ? 100U : 0U;
    const std::size_t ptr_off = hdr + 8U + (search.cell_index * 2U);
    if (ptr_off + 2U > ro.size()) {
      return StatusKind::Fallback;
    }
    const std::size_t cell_offset =
        LoadBigEndian<std::uint16_t>(ro.subspan(ptr_off, 2U).first<2U>());
    std::size_t cell_size = 0U;
    bool fast_cell_ok = false;
    if (values.size() == 2U && cell_offset >= content_offset && cell_offset + 4U <= usable_size)
        [[likely]] {
      const std::byte* const cp = ro.data() + cell_offset;
      const auto ps = std::to_integer<std::uint8_t>(cp[0]);
      if (ps < 0x80U && ps >= 3U && ps <= max_index_local && cell_offset + 1U + ps <= usable_size &&
          std::to_integer<std::uint8_t>(cp[1]) == 3U &&
          std::to_integer<std::uint8_t>(cp[2]) < 0x80U &&
          std::to_integer<std::uint8_t>(cp[3]) < 0x80U) [[likely]] {
        cell_size = std::max<std::size_t>(4U, 1U + static_cast<std::size_t>(ps));
        fast_cell_ok = true;
      }
    }
    if (!fast_cell_ok) {
      if (!view.has_value()) {
        const PageFrame::HeaderHint& h = peek->header_hint();
        view.emplace(BtreePageView::FromCachedHeader(ro, cur_page, geom, h.word0, h.word1));
      }
      ByteView local_payload{};
      if (!view->TryDecodeLeafLocalCell(search.cell_index, local_payload)) {
        return StatusKind::Fallback;
      }
      std::size_t field_count = 0U;
      if (!TryCountLocalRecordFields(local_payload, field_count) || field_count != values.size()) {
        return StatusKind::Fallback;
      }
      const std::size_t cell_end =
          static_cast<std::size_t>(local_payload.data() - ro.data()) + local_payload.size();
      if (cell_end < cell_offset || cell_end > usable_size) {
        return StatusKind::Fallback;
      }
      cell_size = std::max<std::size_t>(4U, cell_end - cell_offset);
    }
    LeafFreeSpacePlan plan{};
    if (!PlanLeafFreeSpace(ro,
                           LeafFreeSpaceRequest{
                               .header_offset = hdr,
                               .usable_size = usable_size,
                               .cell_offset = cell_offset,
                               .cell_size = cell_size,
                               .is_root = (depth == 0U),
                               .removing_cell = true,
                               .known_free_bytes = cached_free,
                           },
                           plan)) {
      return StatusKind::Fallback;
    }
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    bool keep_leaf_bounds = false;
    PageFrame::IndexPivotHint& leaf_hint = peek->index_pivot_hint();
    if (!plan.empties_root && search.cell_index > 0U && search.cell_index + 1U < plan.cell_count) {
      if (prepared_key.kind == PreparedIndexKey::Kind::TwoInt64) {
        const std::uint64_t pkey =
            hint_key ^ (prepared_key.desc0 ? 0x7000000000000001ULL : 0x7000000000000000ULL);
        keep_leaf_bounds = (leaf_hint.state == 7U && leaf_hint.key == pkey &&
                            leaf_hint.cell_count == plan.cell_count);
      } else if (prepared_key.kind == PreparedIndexKey::Kind::TextBinary) {
        const std::uint64_t pkey =
            hint_key ^ (prepared_key.desc0 ? 0x8000000000000001ULL : 0x8000000000000000ULL);
        keep_leaf_bounds = (leaf_hint.state == 8U && leaf_hint.key == pkey &&
                            leaf_hint.cell_count == plan.cell_count);
      }
    }
#else
    constexpr bool keep_leaf_bounds = false;
#endif
    const MutableByteView writable = pager_->TryBorrowUnpinnedWritableSlot(
        cur_slot, cur_page,
        keep_leaf_bounds ? Pager::UnpinnedWritableHintPolicy::PreserveHeaderAndPivot
                         : Pager::UnpinnedWritableHintPolicy::PreserveHeader);
    if (writable.empty()) {
      return StatusKind::Fallback;
    }
    if (plan.empties_root) {
      std::memset(writable.data() + static_cast<std::ptrdiff_t>(hdr + 1U), 0, 4U);
      writable[hdr + 7U] = std::byte{0};
      StoreBigEndian<std::uint16_t>(
          writable.subspan(hdr + 5U, 2U).first<2U>(),
          static_cast<std::uint16_t>(usable_size == 65536U ? 0U : usable_size));
      UpdateLeafHeaderHintWithKey(*peek, hint_key, BtreePageType::LeafIndex, hdr, 0U, usable_size,
                                  0U, 0U, usable_size - (hdr + 8U));
    } else {
      ApplyLeafFreeSpace(writable, hdr, plan);
      const std::size_t new_count = plan.cell_count - 1U;
      if (search.cell_index < new_count) {
        std::memmove(writable.data() + static_cast<std::ptrdiff_t>(ptr_off),
                     writable.data() + static_cast<std::ptrdiff_t>(ptr_off + 2U),
                     2U * (new_count - search.cell_index));
      }
      StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 3U, 2U).first<2U>(),
                                    static_cast<std::uint16_t>(new_count));
      UpdateLeafHeaderHintWithKey(*peek, hint_key, BtreePageType::LeafIndex, hdr, new_count,
                                  plan.updated_content_offset, plan.updated_first_freeblock,
                                  plan.new_fragments, plan.new_free_bytes);
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
      if (keep_leaf_bounds) [[likely]] {
        leaf_hint.cell_count = static_cast<std::uint16_t>(new_count);
        if (leaf_hint.state == 7U) {
          RecordLastIndexLeaf(root_page, cur_page, leaf_hint.pivots[0], leaf_hint.pivots[1],
                              prepared_key.desc0, known_entry);
        } else if (leaf_hint.state == 8U) {
          UpdateTextLeafSamplesOnDelete(leaf_hint, search.cell_index);
          RecordLastIndexLeafText(root_page, cur_page, leaf_hint.prefix_len, leaf_hint.prefix_word,
                                  std::bit_cast<std::uint64_t>(leaf_hint.pivots[0]),
                                  std::bit_cast<std::uint64_t>(leaf_hint.pivots[1]),
                                  prepared_key.desc0, known_entry);
        }
      } else if (prepared_key.kind == PreparedIndexKey::Kind::TwoInt64 ||
                 prepared_key.kind == PreparedIndexKey::Kind::TextBinary) {
        if (const RootEntry* const re =
                known_entry != nullptr ? known_entry : FindRootEntry(root_page);
            re != nullptr) {
          re->last_index_leaf_valid = false;
        }
      }
#endif
    }
    return StatusKind::Done;
  }
  return StatusKind::Fallback;
}

bool BtreeWriterCore::TryFastFindIndexPrefixRowId(
    PageNumber root_page, std::span<const SqlValue> key, const IndexComparisonInfo& info,
    std::optional<std::int64_t>& rowid_out) const noexcept {
  if (!geometry_.has_value()) {
    return false;
  }
  const BtreePageGeometry geom = *geometry_;
  const auto columns = info.columns();
  if (key.empty() || key.size() >= columns.size()) {
    return false;
  }
  const PreparedIndexKey prepared_key =
      PrepareIndexKey(key, info, record_options_, /*prefix_bias=*/1);
  PageNumber cur_page = root_page;
  std::optional<BtreePageView> best_interior_view;
  std::size_t best_interior_index = 0U;
  for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
    const PageFrame* const peek = pager_->TryPeekCachedFrame(cur_page);
    if (peek == nullptr) {
      return false;
    }
    std::optional<BtreePageView> view;
    std::uint64_t hint_key = 0U;
    if (!TryParseCachedPage(*peek, cur_page, geom, view, nullptr, &hint_key)) {
      auto parsed = ParseCachedPage(*peek, cur_page, geom);
      if (!parsed.has_value()) {
        return false;
      }
      hint_key = BtreePageView::HeaderHintKey(cur_page, geom);
      view.emplace(*parsed);
    }
    if (!view.has_value()) {
      return false;
    }
    const BtreePageView& page_view = *view;
    if (page_view.is_table()) {
      return false;
    }
    const std::size_t cell_count = page_view.cell_count();
    if (cell_count == 0U) {
      if (depth == 0U && page_view.is_leaf()) {
        rowid_out.reset();
        return true;
      }
      return false;
    }
    BtreePageSearchResult search{};
    if (!TrySearchIndexPagePrepared(page_view, prepared_key, key, columns, record_options_, search,
                                    peek, hint_key)) {
      return false;
    }
    if (!page_view.is_leaf()) {
      if (search.insertion_index < cell_count) {
        best_interior_view = page_view;
        best_interior_index = search.insertion_index;
      }
      PageNumber next_page{};
      if (!page_view.TryReadInteriorChild(search.insertion_index, next_page)) {
        return false;
      }
      cur_page = next_page;
      continue;
    }
    const BtreePageView* candidate_view = nullptr;
    std::size_t candidate_index = 0U;
    if (search.insertion_index < cell_count) {
      candidate_view = &page_view;
      candidate_index = search.insertion_index;
    } else if (best_interior_view.has_value()) {
      candidate_view = &(*best_interior_view);
      candidate_index = best_interior_index;
    } else {
      rowid_out.reset();
      return true;
    }
    ByteView local_payload{};
    if (!candidate_view->TryDecodeIndexLocalCell(candidate_index, local_payload)) {
      return false;
    }
    auto cmp = CompareEncodedIndexRecord(local_payload, key, columns, EqualPrefixResult::Equivalent,
                                         record_options_);
    if (!cmp.has_value()) {
      return false;
    }
    if (cmp->ordering != std::weak_ordering::equivalent) {
      rowid_out.reset();
      return true;
    }
    auto record = RecordView::Parse(local_payload, record_options_);
    if (!record.has_value() || record->field_count() != columns.size()) {
      return false;
    }
    auto field = record->field(record->field_count() - 1U);
    if (!field.has_value()) {
      return false;
    }
    const std::optional<std::int64_t> rid = field->integer_value();
    if (!rid.has_value()) {
      return false;
    }
    rowid_out = rid;
    return true;
  }
  return false;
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

IndexFastMutationStatus BtreeWriteSession::TryInsertIndexFast(
    const FastWriteRootHandle& handle, std::span<const SqlValue> values,
    const IndexComparisonInfo& info, std::optional<std::size_t> unique_key_count) noexcept {
  if (core_ == nullptr || values.size() != info.columns().size() ||
      (unique_key_count.has_value() && *unique_key_count > values.size()) ||
      !core_->TryValidateFastWriteRoot(handle, false)) {
    return IndexFastMutationStatus::Fallback;
  }
  const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
  const ByteView rec_view =
      TryEncodeIndexRecordStack(values, allow_const, core_->fast_index_record_buf());
  if (rec_view.empty()) {
    return IndexFastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafInsertBorrowOnly(handle.root_page_, rec_view, values, info,
                                                 unique_key_count, handle.entry_);
}

IndexFastMutationStatus BtreeWriteSession::TryDeleteIndexFast(
    const FastWriteRootHandle& handle, std::span<const SqlValue> values,
    const IndexComparisonInfo& info) noexcept {
  if (core_ == nullptr || values.size() != info.columns().size() ||
      !core_->TryValidateFastWriteRoot(handle, false)) {
    return IndexFastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafDeleteBorrowOnly(handle.root_page_, values, info, handle.entry_);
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

IndexFastMutationStatus BtreeWriteSession::TryInsertIndexFast(
    PageNumber root_page, std::span<const SqlValue> values, const IndexComparisonInfo& info,
    std::optional<std::size_t> unique_key_count) noexcept {
  if (core_ == nullptr || values.size() != info.columns().size() ||
      (unique_key_count.has_value() && *unique_key_count > values.size())) {
    return IndexFastMutationStatus::Fallback;
  }
  std::uint64_t incarnation = 0U;
  if (!core_->TryOpenRootFast(root_page, false, incarnation)) {
    return IndexFastMutationStatus::Fallback;
  }
  const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
  const ByteView rec_view =
      TryEncodeIndexRecordStack(values, allow_const, core_->fast_index_record_buf());
  if (rec_view.empty()) {
    return IndexFastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafInsertBorrowOnly(root_page, rec_view, values, info,
                                                 unique_key_count);
}

IndexFastMutationStatus BtreeWriteSession::TryDeleteIndexFast(
    PageNumber root_page, std::span<const SqlValue> values,
    const IndexComparisonInfo& info) noexcept {
  if (core_ == nullptr || values.size() != info.columns().size()) {
    return IndexFastMutationStatus::Fallback;
  }
  std::uint64_t incarnation = 0U;
  if (!core_->TryOpenRootFast(root_page, false, incarnation)) {
    return IndexFastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafDeleteBorrowOnly(root_page, values, info);
}

bool BtreeWriteSession::TryFindIndexPrefixRowIdFast(
    PageNumber root_page, std::span<const SqlValue> key, const IndexComparisonInfo& info,
    std::optional<std::int64_t>& rowid_out) noexcept {
  if (core_ == nullptr || key.empty() || key.size() >= info.columns().size()) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, false, incarnation) &&
         core_->TryFastFindIndexPrefixRowId(root_page, key, info, rowid_out);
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

using btree_internal::ValidateIndexWriterHandle;

bool IndexBtreeWriter::requires_rollback() const noexcept {
  return core_ != nullptr && core_->requires_rollback();
}

bool IndexBtreeWriter::TryFindPrefixRowIdFast(
    std::span<const SqlValue> key, std::optional<std::int64_t>& rowid_out) const noexcept {
  if (core_ == nullptr || key.empty() || key.size() >= comparison_info_.columns().size() ||
      !core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    return false;
  }
  return core_->TryFastFindIndexPrefixRowId(root_page_, key, comparison_info_, rowid_out);
}

Result<std::optional<std::int64_t>> IndexBtreeWriter::FindPrefixRowId(
    std::span<const SqlValue> key) {
  std::optional<std::int64_t> fast_rowid;
  if (TryFindPrefixRowIdFast(key, fast_rowid)) {
    return fast_rowid;
  }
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

IndexBtreeWriter::FastMutationStatus IndexBtreeWriter::TryInsertFast(
    std::span<const SqlValue> values, std::optional<std::size_t> unique_key_count) noexcept {
  if (core_ == nullptr || values.size() != comparison_info_.columns().size() ||
      (unique_key_count.has_value() && *unique_key_count > values.size()) ||
      !core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    return FastMutationStatus::Fallback;
  }
  const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
  const ByteView rec_view =
      TryEncodeIndexRecordStack(values, allow_const, core_->fast_index_record_buf());
  if (rec_view.empty()) {
    return FastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafInsertBorrowOnly(root_page_, rec_view, values, comparison_info_,
                                                 unique_key_count);
}

Status IndexBtreeWriter::Insert(std::span<const SqlValue> values) {
  if (core_ != nullptr && values.size() == comparison_info_.columns().size() &&
      core_->ValidateRootFast(root_page_,
                              {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
    const ByteView rec_view =
        TryEncodeIndexRecordStack(values, allow_const, core_->fast_index_record_buf());
    if (!rec_view.empty()) {
      if (core_->TryFastIndexLeafInsertBorrowOnly(root_page_, rec_view, values, comparison_info_,
                                                  std::nullopt) == FastMutationStatus::Done) {
        return {};
      }
      auto scoped_owner = core_->BorrowMutationPageOwner();
      btree_internal::MutationPageOwner& owner = scoped_owner.get();
      auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
      if (!cursor.has_value()) {
        return std::unexpected(std::move(cursor.error()));
      }
      std::vector<std::byte> scratch;
      return cursor->InsertIndex(rec_view, values, btree_internal::BtreeInsertMode::InsertOnly,
                                 scratch, core_->workspace(), true);
    }
  }
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  auto record = EncodeRecord(values, core_->record_options());
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  return cursor->InsertIndex(record->view(), values, btree_internal::BtreeInsertMode::InsertOnly,
                             scratch, core_->workspace(), true);
}

Status IndexBtreeWriter::InsertSlow(std::span<const SqlValue> values) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
  if (const ByteView rec_view =
          TryEncodeIndexRecordStack(values, allow_const, core_->fast_index_record_buf());
      !rec_view.empty()) {
    auto scoped_owner = core_->BorrowMutationPageOwner();
    btree_internal::MutationPageOwner& owner = scoped_owner.get();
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
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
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
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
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
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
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
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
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

IndexBtreeWriter::FastMutationStatus IndexBtreeWriter::TryDeleteFast(
    std::span<const SqlValue> values) noexcept {
  if (core_ == nullptr || values.size() != comparison_info_.columns().size() ||
      !core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    return FastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafDeleteBorrowOnly(root_page_, values, comparison_info_);
}

Result<bool> IndexBtreeWriter::Delete(std::span<const SqlValue> values) {
  const FastMutationStatus fast = TryDeleteFast(values);
  if (fast == FastMutationStatus::Done) {
    return true;
  }
  if (fast == FastMutationStatus::NotFound) {
    return false;
  }
  return DeleteSlow(values);
}

Result<bool> IndexBtreeWriter::DeleteSlow(std::span<const SqlValue> values) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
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
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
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
  auto scoped_owner = core_->BorrowMutationPageOwner();
  btree_internal::MutationPageOwner& owner = scoped_owner.get();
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
