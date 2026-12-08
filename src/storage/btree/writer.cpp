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
#include "writer_internal.hpp"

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

class BtreeWriterCore final {
 public:
  struct RootValidation {
    std::uint64_t incarnation;
    std::uint64_t statement_epoch;
  };

  BtreeWriterCore(BtreeDatabase& database, std::uint64_t generation, BtreeWriteWorkspace workspace,
                  std::optional<BtreePageGeometry> geometry, RecordCodecOptions record_options,
                  bool managed)
      : database_(&database),
        pager_(&database.pager()),
        pager_lifetime_(database.pager().lifetime_token()),
        generation_(generation),
        workspace_(std::move(workspace)),
        geometry_(geometry),
        record_options_(record_options),
        managed_(managed),
        primary_statement_active_(!managed) {}

  [[nodiscard]] Status CheckTransaction() const {
    const Pager* const pager = LivePager();
    if (pager == nullptr || !pager->in_write_transaction() ||
        pager->write_transaction_generation() != generation_) {
      return std::unexpected(
          SchemaChanged("B-tree writer belongs to an obsolete write transaction"));
    }
    if (const auto failure = pager->write_failure_code(); failure.has_value()) {
      return std::unexpected(Error::Make(*failure, "B-tree writer requires transaction rollback"));
    }
    return {};
  }

  [[nodiscard]] bool HasActiveStatement() const noexcept {
    return !managed_ || primary_statement_active_ || !extra_statement_epochs_.empty();
  }

  [[nodiscard]] bool IsEpochActive(std::uint64_t epoch) const noexcept {
    if (!managed_) {
      return true;
    }
    if (primary_statement_active_ && primary_statement_epoch_ == epoch) {
      return true;
    }
    for (const std::uint64_t active : extra_statement_epochs_) {
      if (active == epoch) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool IsActiveFast() const noexcept {
    return pager_lifetime_ != nullptr && pager_lifetime_->pager == pager_ &&
           pager_->in_write_transaction() &&
           pager_->write_transaction_generation() == generation_ &&
           !pager_->write_failure_code().has_value() && HasActiveStatement();
  }

  [[nodiscard]] bool ValidateRootFast(PageNumber root_page,
                                      RootValidation validation) const noexcept {
    if (!IsActiveFast()) {
      return false;
    }
    if (!IsEpochActive(validation.statement_epoch)) {
      return false;
    }
    const RootEntry* const found = FindRootEntry(root_page);
    return found != nullptr && found->incarnation == validation.incarnation;
  }

  [[nodiscard]] Status CheckActive() const {
    auto transaction = CheckTransaction();
    if (!transaction.has_value()) {
      return transaction;
    }
    if (!HasActiveStatement()) {
      return std::unexpected(SchemaChanged("B-tree writer statement scope has ended"));
    }
    return {};
  }

  [[nodiscard]] bool TryBeginManagedStatementFast(std::uint64_t& epoch_out) noexcept {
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

  [[nodiscard]] Result<std::uint64_t> BeginManagedStatement() {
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

  void EndManagedStatement(std::uint64_t epoch) noexcept {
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

  [[nodiscard]] Status OnSavepointRollback() {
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

  [[nodiscard]] std::uint64_t statement_epoch() const noexcept { return primary_statement_epoch_; }

  [[nodiscard]] bool requires_rollback() const noexcept {
    const Pager* const pager = LivePager();
    return pager != nullptr && pager->write_failure_code().has_value();
  }

  [[nodiscard]] Result<BtreePageGeometry> geometry() const {
    auto active = CheckActive();
    if (!active.has_value()) {
      return std::unexpected(std::move(active.error()));
    }
    if (!geometry_.has_value()) {
      return std::unexpected(Misuse("database must be initialized before B-tree mutation"));
    }
    return *geometry_;
  }

  [[nodiscard]] Status InitializeDatabase(BtreeDatabaseOptions options) {
    auto active = CheckActive();
    if (!active.has_value()) {
      return active;
    }
    if (pager_->page_count() != 0U || pager_->header() != nullptr || geometry_.has_value()) {
      return std::unexpected(Misuse("database is already initialized"));
    }
    if (options.reserved_bytes.value() > 255U) {
      return std::unexpected(Misuse("database reserved-byte count exceeds SQLite's limit"));
    }
    const std::size_t page_size = pager_->page_size().value();
    if (page_size < 512U || page_size > 65536U || !std::has_single_bit(page_size) ||
        options.reserved_bytes.value() > page_size ||
        page_size - options.reserved_bytes.value() < 480U) {
      return std::unexpected(Misuse("database page geometry is invalid"));
    }
    switch (options.schema_format) {
      case DatabaseSchemaFormat::One:
      case DatabaseSchemaFormat::Two:
      case DatabaseSchemaFormat::Three:
      case DatabaseSchemaFormat::Four:
        break;
      default:
        return std::unexpected(Misuse("database schema format is invalid"));
    }
    if (options.text_encoding != DatabaseTextEncoding::Utf8) {
      return std::unexpected(Misuse("initial writable database requires UTF-8 encoding"));
    }
    auto next_geometry = BtreePageGeometry::Create(
        pager_->page_size(), ByteCount{page_size - options.reserved_bytes.value()});
    if (!next_geometry.has_value()) {
      return std::unexpected(std::move(next_geometry.error()));
    }

    auto page = pager_->AllocatePage();
    if (!page.has_value()) {
      return std::unexpected(std::move(page.error()));
    }
    if (page->frame().page_number() != PageNumber{1}) {
      pager_->ReportWriteCoordinatorFailure(ErrorCode::Corruption);
      return std::unexpected(Corruption("database initialization did not allocate page one"));
    }
    auto mutable_bytes = page->mutable_bytes();
    if (!mutable_bytes.has_value()) {
      return std::unexpected(std::move(mutable_bytes.error()));
    }
    const MutableByteView bytes = *mutable_bytes;
    std::ranges::fill(bytes, std::byte{0});
    static constexpr std::array<std::byte, 16> kMagic{
        std::byte{0x53}, std::byte{0x51}, std::byte{0x4c}, std::byte{0x69},
        std::byte{0x74}, std::byte{0x65}, std::byte{0x20}, std::byte{0x66},
        std::byte{0x6f}, std::byte{0x72}, std::byte{0x6d}, std::byte{0x61},
        std::byte{0x74}, std::byte{0x20}, std::byte{0x33}, std::byte{0x00},
    };
    std::ranges::copy(kMagic, bytes.begin());
    const auto encoded_page_size = static_cast<std::uint16_t>(page_size == 65536U ? 1U : page_size);
    StoreBigEndian<std::uint16_t>(std::span<std::byte, 2>{bytes.data() + 16U, 2U},
                                  encoded_page_size);
    bytes[18] = std::byte{1};
    bytes[19] = std::byte{1};
    bytes[20] = static_cast<std::byte>(options.reserved_bytes.value());
    bytes[21] = std::byte{64};
    bytes[22] = std::byte{32};
    bytes[23] = std::byte{32};
    StoreBigEndian<std::uint32_t>(std::span<std::byte, 4>{bytes.data() + 28U, 4U}, 1U);
    StoreBigEndian<std::uint32_t>(std::span<std::byte, 4>{bytes.data() + 44U, 4U},
                                  static_cast<std::uint32_t>(options.schema_format));
    StoreBigEndian<std::uint32_t>(std::span<std::byte, 4>{bytes.data() + 56U, 4U},
                                  static_cast<std::uint32_t>(options.text_encoding));
    StoreBigEndian<std::uint32_t>(std::span<std::byte, 4>{bytes.data() + 96U, 4U}, 3'054'000U);
    bytes[100] = static_cast<std::byte>(BtreePageType::LeafTable);
    StoreBigEndian<std::uint16_t>(
        std::span<std::byte, 2>{bytes.data() + 105U, 2U},
        static_cast<std::uint16_t>(next_geometry->usable_size().value() == 65536U
                                       ? 0U
                                       : next_geometry->usable_size().value()));
    auto header = ParseDatabaseHeader(bytes);
    if (!header.has_value()) {
      return std::unexpected(std::move(header.error()));
    }

    pager_->current_header_ = *header;
    geometry_ = *next_geometry;
    record_options_.schema_format = static_cast<RecordSchemaFormat>(options.schema_format);
    return {};
  }

  [[nodiscard]] Result<std::pair<PageNumber, std::uint64_t>> CreateRoot(bool table) {
    auto page_geometry = geometry();
    if (!page_geometry.has_value()) {
      return std::unexpected(std::move(page_geometry.error()));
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

  [[nodiscard]] bool TryOpenRootFast(PageNumber root_page, bool table,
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

  [[nodiscard]] Result<std::uint64_t> OpenRoot(PageNumber root_page, bool table) {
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

  [[nodiscard]] Result<std::uint64_t> ClearRoot(PageNumber root_page, BtreePageGeometry geometry) {
    InvalidateRightmostHint(root_page);
    auto saved = database_->SaveCursors(root_page, nullptr);
    if (!saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
    MutationPageOwner owner{*pager_, database_};
    return ClearBtree(owner, geometry, root_page);
  }

  [[nodiscard]] Status DropAnyRoot(PageNumber root_page) {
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
    return DropRoot(root_page, *page_geometry);
  }

  [[nodiscard]] Status DropRoot(PageNumber root_page, BtreePageGeometry geometry) {
    if (root_page.value() >= 2U && database_->HasCursors(root_page)) {
      return std::unexpected(Error::Make(ErrorCode::Busy, "B-tree root has open cursors"));
    }
    MutationPageOwner owner{*pager_, database_};
    auto dropped = DropBtree(owner, geometry, root_page);
    if (!dropped.has_value()) {
      return dropped;
    }
    InvalidateRoot(root_page);
    return {};
  }

  [[nodiscard]] Status ValidateRoot(PageNumber root_page, RootValidation validation) const {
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

  void InvalidateRoot(PageNumber root_page) noexcept {
    if (RootEntry* found = FindRootEntry(root_page); found != nullptr) {
      ++found->incarnation;
      found->verified = false;
      found->rightmost_leaf_valid = false;
    }
  }

  void InvalidateRightmostHint(PageNumber root_page) noexcept {
    if (RootEntry* found = FindRootEntry(root_page); found != nullptr) {
      found->rightmost_leaf_valid = false;
    }
  }

  struct RightmostHintUpdate {
    PageNumber root_page;
    PageNumber leaf_page;
    std::int64_t max_rowid;
  };

  void UpdateRightmostHint(RightmostHintUpdate update) noexcept {
    if (RootEntry* found = FindRootEntry(update.root_page); found != nullptr) {
      found->rightmost_leaf = update.leaf_page;
      found->rightmost_max_rowid = update.max_rowid;
      found->rightmost_write_generation = pager_->write_transaction_generation();
      found->rightmost_leaf_valid = true;
    }
  }

  [[nodiscard]] bool HasCursorsOnRoot(PageNumber root_page) const noexcept {
    return database_ != nullptr && database_->HasCursors(root_page);
  }

  [[nodiscard]] Result<bool> TryBulkBuildInt64Index(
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

  [[nodiscard]] bool TryFastRightmostTableInsertBorrowOnly(PageNumber root_page, std::int64_t rowid,
                                                           ByteView payload) noexcept {
    const auto geom_opt = geometry_;
    if (!geom_opt.has_value() || database_->HasCursors(root_page)) {
      return false;
    }
    RootEntry* const found = FindRootEntry(root_page);
    if (found == nullptr) {
      return false;
    }
    RootEntry& entry = *found;
    if (!entry.rightmost_leaf_valid || rowid <= entry.rightmost_max_rowid ||
        entry.rightmost_write_generation != pager_->write_transaction_generation()) {
      return false;
    }
    const BtreePageGeometry geom = *geom_opt;
    if (payload.size() >= 0x80U ||
        payload.size() > geom.maximum_table_leaf_local_payload().value()) {
      return false;
    }
    const auto u_rowid = std::bit_cast<std::uint64_t>(rowid);
    if (u_rowid >= 0x200000U) {
      return false;
    }
    const std::size_t rowid_vlen = u_rowid < 0x80U ? 1U : (u_rowid < 0x4000U ? 2U : 3U);
    const std::size_t unpadded = 1U + rowid_vlen + payload.size();
    const std::size_t cell_size = unpadded < 4U ? 4U : unpadded;

    const PageNumber leaf_page = entry.rightmost_leaf;
    const PageFrame* const peek_frame = pager_->TryPeekCachedFrame(leaf_page);
    if (peek_frame == nullptr || !peek_frame->dirty()) {
      return false;
    }
    const ByteView ro = peek_frame->bytes();
    const std::size_t hdr = leaf_page == PageNumber{1} ? 100U : 0U;
    const std::size_t usable_size = geom.usable_size().value();
    if (ro.size() < usable_size || hdr + 8U > usable_size ||
        ro[hdr] != std::byte{static_cast<std::uint8_t>(BtreePageType::LeafTable)}) {
      return false;
    }
    const auto first_freeblock = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 1U, 2U).first<2U>());
    const std::size_t cell_count =
        LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 3U, 2U).first<2U>());
    if (first_freeblock != 0U || cell_count == 0U) {
      return false;
    }
    std::size_t content_offset = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 5U, 2U).first<2U>());
    if (content_offset == 0U && usable_size == 65536U) {
      content_offset = 65536U;
    }
    const std::size_t pointer_end = hdr + 8U + (cell_count * 2U);
    if (content_offset < pointer_end || content_offset > usable_size ||
        cell_size + 2U > content_offset - pointer_end) {
      return false;
    }

    const std::size_t last_off =
        LoadBigEndian<std::uint16_t>(ro.subspan(pointer_end - 2U, 2U).first<2U>());
    if (last_off < content_offset || last_off >= usable_size) {
      return false;
    }
    const std::byte* const lp = ro.data() + last_off;
    const std::size_t lavail = usable_size - last_off;
    if (std::to_integer<std::uint8_t>(lp[0]) >= 0x80U || lavail < 2U) {
      return false;
    }
    const std::byte* const rp = lp + 1U;
    const std::size_t ravail = lavail - 1U;
    std::int64_t last_rowid_val = 0;
    const auto r0 = std::to_integer<std::uint8_t>(rp[0]);
    if (r0 < 0x80U) {
      last_rowid_val = static_cast<std::int64_t>(r0);
    } else if (ravail >= 2U && std::to_integer<std::uint8_t>(rp[1]) < 0x80U) {
      last_rowid_val = static_cast<std::int64_t>(
          (static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) |
          static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[1])));
    } else if (ravail >= 3U && std::to_integer<std::uint8_t>(rp[2]) < 0x80U) {
      last_rowid_val = static_cast<std::int64_t>(
          (static_cast<std::uint64_t>(r0 & 0x7FU) << 14U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[1]) & 0x7FU) << 7U) |
          static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[2])));
    } else {
      return false;
    }
    if (last_rowid_val != entry.rightmost_max_rowid) {
      return false;
    }

    const MutableByteView writable = pager_->TryBorrowUnpinnedWritableBytes(leaf_page);
    if (writable.empty()) {
      return false;
    }
    const std::size_t new_offset = content_offset - cell_size;
    std::byte* const dst = writable.data();
    std::size_t pos = new_offset;
    dst[pos++] = static_cast<std::byte>(payload.size());
    if (u_rowid < 0x80U) {
      dst[pos++] = static_cast<std::byte>(u_rowid);
    } else if (u_rowid < 0x4000U) {
      dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
      dst[pos++] = static_cast<std::byte>(u_rowid & 0x7FU);
    } else {
      dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 14U) & 0x7FU));
      dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
      dst[pos++] = static_cast<std::byte>(u_rowid & 0x7FU);
    }
    if (!payload.empty()) {
      std::memcpy(dst + pos, payload.data(), payload.size());
    }
    if (unpadded < cell_size) {
      std::memset(dst + new_offset + unpadded, 0, cell_size - unpadded);
    }
    StoreBigEndian<std::uint16_t>(writable.subspan(pointer_end, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(new_offset));
    StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 3U, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(cell_count + 1U));
    StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 5U, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(new_offset));
    entry.rightmost_max_rowid = rowid;
    return true;
  }

  [[nodiscard]] bool TryFastTableReplaceInPlaceBorrowOnly(PageNumber root_page, std::int64_t rowid,
                                                          ByteView payload,
                                                          TableLeafHint hint) noexcept {
    if (!geometry_.has_value() || database_->HasCursors(root_page) ||
        hint.leaf_page.value() == 0U || hint.leaf_page.value() > pager_->page_count()) {
      return false;
    }
    const BtreePageGeometry geom = *geometry_;
    if (hint.leaf_page == geom.locking_page() ||
        payload.size() > geom.maximum_table_leaf_local_payload().value()) {
      return false;
    }
    std::optional<ReadPagePin> pin = pager_->TryReadCachedPage(hint.leaf_page);
    if (!pin.has_value() || !pin->frame().dirty()) {
      return false;
    }
    const ByteView page_bytes = pin->frame().bytes();
    std::optional<BtreePageView> view;
    if (!TryParseCachedPage(pin->frame(), hint.leaf_page, geom, view) || !view.has_value() ||
        !view->is_table() || !view->is_leaf() || hint.cell_index >= view->cell_count()) {
      return false;
    }
    ByteView existing_local{};
    std::int64_t existing_rowid = 0;
    if (!view->TryDecodeLeafLocalCell(hint.cell_index, existing_local, &existing_rowid) ||
        existing_rowid != rowid || existing_local.size() != payload.size()) {
      return false;
    }
    const auto found_offset = static_cast<std::size_t>(existing_local.data() - page_bytes.data());
    const MutableByteView fast_writable =
        pager_->TryBorrowAlreadyWritableBytes(*pin, /*preserve_header_hint=*/true);
    if (fast_writable.empty() || found_offset > fast_writable.size() ||
        payload.size() > fast_writable.size() - found_offset) {
      return false;
    }
    if (!payload.empty()) {
      std::memmove(fast_writable.data() + static_cast<std::ptrdiff_t>(found_offset), payload.data(),
                   payload.size());
    }
    return true;
  }

  [[nodiscard]] Result<bool> TryFastRightmostTableInsert(PageNumber root_page, std::int64_t rowid,
                                                         ByteView payload) {
    const auto geom_opt = geometry_;
    if (!geom_opt.has_value() || database_->HasCursors(root_page)) {
      return false;
    }
    RootEntry* const found = FindRootEntry(root_page);
    if (found == nullptr) {
      return false;
    }
    RootEntry& entry = *found;
    if (!entry.rightmost_leaf_valid || rowid <= entry.rightmost_max_rowid ||
        entry.rightmost_write_generation != pager_->write_transaction_generation()) {
      return false;
    }
    const BtreePageGeometry geom = *geom_opt;
    if (payload.size() > geom.maximum_table_leaf_local_payload().value()) {
      return false;
    }
    const std::size_t payload_vlen =
        payload.size() < 0x80U
            ? 1U
            : (payload.size() < 0x4000U ? 2U : SqliteVarintLength(payload.size()).value());
    const auto u_rowid = std::bit_cast<std::uint64_t>(rowid);
    const std::size_t rowid_vlen =
        u_rowid < 0x80U ? 1U
                        : (u_rowid < 0x4000U
                               ? 2U
                               : (u_rowid < 0x200000U ? 3U : SqliteVarintLength(u_rowid).value()));
    const std::size_t unpadded = payload_vlen + rowid_vlen + payload.size();
    const std::size_t cell_size = unpadded < 4U ? 4U : unpadded;

    const PageNumber leaf_page = entry.rightmost_leaf;
    std::optional<ReadPagePin> rpin = pager_->TryReadCachedPage(leaf_page);
    if (!rpin.has_value()) {
      auto read = pager_->ReadPage(leaf_page);
      if (!read.has_value()) {
        entry.rightmost_leaf_valid = false;
        return std::unexpected(std::move(read.error()));
      }
      rpin.emplace(std::move(*read));
    }
    const ByteView ro = rpin->frame().bytes();
    const std::size_t hdr = leaf_page == PageNumber{1} ? 100U : 0U;
    const std::size_t usable_size = geom.usable_size().value();
    if (ro.size() < usable_size || hdr + 8U > usable_size ||
        ro[hdr] != std::byte{static_cast<std::uint8_t>(BtreePageType::LeafTable)}) {
      entry.rightmost_leaf_valid = false;
      return false;
    }
    const auto first_freeblock = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 1U, 2U).first<2U>());
    const std::size_t cell_count =
        LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 3U, 2U).first<2U>());
    if (first_freeblock != 0U || cell_count == 0U) {
      entry.rightmost_leaf_valid = false;
      return false;
    }
    std::size_t content_offset = LoadBigEndian<std::uint16_t>(ro.subspan(hdr + 5U, 2U).first<2U>());
    if (content_offset == 0U && usable_size == 65536U) {
      content_offset = 65536U;
    }
    const std::size_t pointer_end = hdr + 8U + (cell_count * 2U);
    if (content_offset < pointer_end || content_offset > usable_size ||
        cell_size + 2U > content_offset - pointer_end) {
      entry.rightmost_leaf_valid = false;
      return false;
    }

    // Verify last cell's rowid still equals entry.rightmost_max_rowid.
    const std::size_t last_off =
        LoadBigEndian<std::uint16_t>(ro.subspan(pointer_end - 2U, 2U).first<2U>());
    if (last_off < content_offset || last_off >= usable_size) {
      entry.rightmost_leaf_valid = false;
      return false;
    }
    const std::byte* const lp = ro.data() + last_off;
    const std::size_t lavail = usable_size - last_off;
    std::size_t lcur = 0U;
    if (std::to_integer<std::uint8_t>(lp[0]) < 0x80U) {
      lcur = 1U;
    } else {
      const auto last_ps = DecodeSqliteVarintFast(ByteView{lp, lavail});
      if (!last_ps.has_value()) {
        entry.rightmost_leaf_valid = false;
        return false;
      }
      lcur = last_ps->bytes_consumed.value();
    }
    if (lcur >= lavail) {
      entry.rightmost_leaf_valid = false;
      return false;
    }
    std::int64_t last_rowid_val = 0;
    const std::byte* const rp = lp + lcur;
    const std::size_t ravail = lavail - lcur;
    const auto r0 = std::to_integer<std::uint8_t>(rp[0]);
    if (r0 < 0x80U) {
      last_rowid_val = static_cast<std::int64_t>(r0);
    } else if (ravail >= 2U && std::to_integer<std::uint8_t>(rp[1]) < 0x80U) {
      last_rowid_val = static_cast<std::int64_t>(
          (static_cast<std::uint64_t>(r0 & 0x7FU) << 7U) |
          static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[1])));
    } else if (ravail >= 3U && std::to_integer<std::uint8_t>(rp[2]) < 0x80U) {
      last_rowid_val = static_cast<std::int64_t>(
          (static_cast<std::uint64_t>(r0 & 0x7FU) << 14U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[1]) & 0x7FU) << 7U) |
          static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(rp[2])));
    } else {
      const auto last_rid = DecodeSqliteVarintFast(ByteView{rp, ravail});
      if (!last_rid.has_value()) {
        entry.rightmost_leaf_valid = false;
        return false;
      }
      last_rowid_val = std::bit_cast<std::int64_t>(last_rid->value);
    }
    if (last_rowid_val != entry.rightmost_max_rowid) {
      entry.rightmost_leaf_valid = false;
      return false;
    }

    std::optional<WritePagePin> wpin_holder;
    MutableByteView writable = pager_->TryBorrowAlreadyWritableBytes(*rpin);
    if (writable.empty()) {
      auto wpin = pager_->WritePage(std::move(*rpin));
      if (!wpin.has_value()) {
        entry.rightmost_leaf_valid = false;
        return std::unexpected(std::move(wpin.error()));
      }
      auto bytes = wpin->mutable_bytes();
      if (!bytes.has_value()) {
        entry.rightmost_leaf_valid = false;
        return std::unexpected(std::move(bytes.error()));
      }
      writable = *bytes;
      wpin_holder.emplace(std::move(*wpin));
    }

    const std::size_t new_offset = content_offset - cell_size;
    std::byte* const dst = writable.data();
    std::size_t pos = new_offset;
    if (payload.size() < 0x80U) {
      dst[pos++] = static_cast<std::byte>(payload.size());
    } else {
      const auto enc = EncodeSqliteVarint(payload.size(), writable.subspan(pos, payload_vlen));
      if (!enc.has_value()) {
        entry.rightmost_leaf_valid = false;
        return false;
      }
      pos += payload_vlen;
    }
    if (u_rowid < 0x80U) {
      dst[pos++] = static_cast<std::byte>(u_rowid);
    } else if (u_rowid < 0x4000U) {
      dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
      dst[pos++] = static_cast<std::byte>(u_rowid & 0x7FU);
    } else if (u_rowid < 0x200000U) {
      dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 14U) & 0x7FU));
      dst[pos++] = static_cast<std::byte>(0x80U | ((u_rowid >> 7U) & 0x7FU));
      dst[pos++] = static_cast<std::byte>(u_rowid & 0x7FU);
    } else {
      const auto enc = EncodeSqliteVarint(u_rowid, writable.subspan(pos, rowid_vlen));
      if (!enc.has_value()) {
        entry.rightmost_leaf_valid = false;
        return false;
      }
      pos += rowid_vlen;
    }
    if (!payload.empty()) {
      std::memcpy(dst + pos, payload.data(), payload.size());
    }
    if (unpadded < cell_size) {
      std::memset(dst + new_offset + unpadded, 0, cell_size - unpadded);
    }
    StoreBigEndian<std::uint16_t>(writable.subspan(pointer_end, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(new_offset));
    StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 3U, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(cell_count + 1U));
    StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 5U, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(new_offset));
    entry.rightmost_max_rowid = rowid;
    return true;
  }

  enum class FastReplaceResult : std::uint8_t {
    Fallback,
    NotFound,
    Replaced,
  };

  [[nodiscard]] static bool TryParseCachedPage(const PageFrame& frame, PageNumber expected_page,
                                               BtreePageGeometry geometry,
                                               std::optional<BtreePageView>& out) noexcept {
    const ByteView bytes = frame.bytes();
    if (bytes.size() == geometry.page_size().value() && expected_page.value() != 0U &&
        frame.page_number() == expected_page) {
      const std::uint64_t key = BtreePageView::HeaderHintKey(expected_page, geometry);
      const PageFrame::HeaderHint& hint = frame.header_hint();
      if (hint.key == key) {
        MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
            instrumentation::BtreeReadWorkMetric::PageHeaderParse);
        out.emplace(BtreePageView::FromCachedHeader(bytes, expected_page, geometry, hint.word0,
                                                    hint.word1));
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] static Result<BtreePageView> ParseCachedPage(const PageFrame& frame,
                                                             PageNumber expected_page,
                                                             BtreePageGeometry geometry) {
    const ByteView bytes = frame.bytes();
    if (bytes.size() == geometry.page_size().value() && expected_page.value() != 0U &&
        frame.page_number() == expected_page) {
      const std::uint64_t key = BtreePageView::HeaderHintKey(expected_page, geometry);
      const PageFrame::HeaderHint& hint = frame.header_hint();
      if (hint.key == key) {
        MODERN_SQLITE_RECORD_BTREE_READ_OPERATION(
            instrumentation::BtreeReadWorkMetric::PageHeaderParse);
        return BtreePageView::FromCachedHeader(bytes, expected_page, geometry, hint.word0,
                                               hint.word1);
      }
      auto parsed = BtreePageView::Parse(bytes, expected_page, geometry);
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      std::uint64_t w0 = 0U;
      std::uint64_t w1 = 0U;
      parsed->EncodeHeaderHint(w0, w1);
      frame.SetHeaderHint(PageFrame::HeaderHint{.key = key, .word0 = w0, .word1 = w1});
      return *parsed;
    }
    return BtreePageView::Parse(bytes, expected_page, geometry);
  }

  [[nodiscard]] Result<bool> ContainsTableRowId(PageNumber root_page, std::int64_t rowid) const {
    if (const RootEntry* const found = FindRootEntry(root_page);
        found != nullptr && found->rightmost_leaf_valid &&
        found->rightmost_write_generation == pager_->write_transaction_generation() &&
        rowid > found->rightmost_max_rowid) {
      return false;
    }
    const auto geom_opt = geometry_;
    if (!geom_opt.has_value()) {
      return std::unexpected(Misuse("database must be initialized before B-tree lookup"));
    }
    const BtreePageGeometry geom = *geom_opt;
    PageNumber cur_page = root_page;
    for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
      auto pin = pager_->ReadPage(cur_page);
      if (!pin.has_value()) {
        return std::unexpected(std::move(pin.error()));
      }
      auto view = ParseCachedPage(pin->frame(), cur_page, geom);
      if (!view.has_value()) {
        return std::unexpected(std::move(view.error()));
      }
      if (!view->is_table()) {
        return std::unexpected(Corruption("B-tree page has the wrong tree kind"));
      }
      if (view->cell_count() == 0U) {
        if (view->is_leaf()) {
          return false;
        }
        if (depth == 0U && cur_page == PageNumber{1}) {
          if (const auto rightmost = view->rightmost_child(); rightmost.has_value()) {
            cur_page = *rightmost;
            continue;
          }
        }
        return std::unexpected(Corruption("non-root B-tree page is empty"));
      }
      auto search = view->SearchRowid(rowid);
      if (!search.has_value()) {
        return std::unexpected(std::move(search.error()));
      }
      if (view->is_leaf()) {
        return search->comparison == 0;
      }
      PageNumber next_page{};
      if (!view->TryReadInteriorChild(search->insertion_index, next_page)) {
        if (search->insertion_index == view->cell_count()) {
          return std::unexpected(Corruption("B-tree interior page is missing its rightmost child"));
        }
        auto cell = view->cell(search->insertion_index);
        if (!cell.has_value()) {
          return std::unexpected(std::move(cell.error()));
        }
        if (!cell->left_child().has_value()) {
          return std::unexpected(Corruption("B-tree interior cell is missing its left child"));
        }
        next_page = *cell->left_child();
      }
      cur_page = next_page;
    }
    return std::unexpected(Corruption("B-tree depth exceeds SQLite's cursor limit"));
  }

  [[nodiscard]] Result<std::optional<std::int64_t>> FindTableMaxRowId(PageNumber root_page) const {
    if (const RootEntry* const found = FindRootEntry(root_page);
        found != nullptr && found->rightmost_leaf_valid &&
        found->rightmost_write_generation == pager_->write_transaction_generation()) {
      return std::optional<std::int64_t>{found->rightmost_max_rowid};
    }
    const auto geom_opt = geometry_;
    if (!geom_opt.has_value()) {
      return std::unexpected(Misuse("database must be initialized before B-tree lookup"));
    }
    const BtreePageGeometry geom = *geom_opt;
    PageNumber cur_page = root_page;
    for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
      auto pin = pager_->ReadPage(cur_page);
      if (!pin.has_value()) {
        return std::unexpected(std::move(pin.error()));
      }
      auto view = ParseCachedPage(pin->frame(), cur_page, geom);
      if (!view.has_value()) {
        return std::unexpected(std::move(view.error()));
      }
      if (!view->is_table()) {
        return std::unexpected(Corruption("B-tree page has the wrong tree kind"));
      }
      if (view->is_leaf()) {
        if (view->cell_count() == 0U) {
          return std::optional<std::int64_t>{};
        }
        ByteView ignored_local{};
        std::int64_t max_rowid = 0;
        if (view->TryDecodeLeafLocalCell(view->cell_count() - 1U, ignored_local, &max_rowid)) {
          return std::optional<std::int64_t>{max_rowid};
        }
        auto cell = view->cell(view->cell_count() - 1U);
        if (!cell.has_value()) {
          return std::unexpected(std::move(cell.error()));
        }
        if (!cell->rowid().has_value()) {
          return std::unexpected(Corruption("table B-tree cell is missing its rowid"));
        }
        return cell->rowid();
      }
      const auto rightmost = view->rightmost_child();
      if (!rightmost.has_value()) {
        return std::unexpected(Corruption("B-tree interior page is missing its rightmost child"));
      }
      cur_page = *rightmost;
    }
    return std::unexpected(Corruption("B-tree depth exceeds SQLite's cursor limit"));
  }

  [[nodiscard]] Result<FastReplaceResult> TryFastTableReplaceInPlace(
      PageNumber root_page, std::int64_t rowid, ByteView payload,
      std::optional<TableLeafHint> leaf_hint = std::nullopt) {
    const auto geom_opt = geometry_;
    if (!geom_opt.has_value()) {
      return FastReplaceResult::Fallback;
    }
    const BtreePageGeometry geom = *geom_opt;
    if (payload.size() > geom.maximum_table_leaf_local_payload().value()) {
      return FastReplaceResult::Fallback;
    }
    PageNumber cur_page = root_page;
    std::optional<std::size_t> found_offset;
    std::optional<ReadPagePin> leaf_pin;
    if (leaf_hint.has_value() && leaf_hint->leaf_page.value() != 0U &&
        leaf_hint->leaf_page.value() <= pager_->page_count() &&
        leaf_hint->leaf_page != geom.locking_page()) {
      std::optional<ReadPagePin> pin = pager_->TryReadCachedPage(leaf_hint->leaf_page);
      if (!pin.has_value()) {
        auto read = pager_->ReadPage(leaf_hint->leaf_page);
        if (!read.has_value()) {
          return std::unexpected(std::move(read.error()));
        }
        pin.emplace(std::move(*read));
      }
      const ByteView page_bytes = pin->frame().bytes();
      std::optional<BtreePageView> view;
      if (!TryParseCachedPage(pin->frame(), leaf_hint->leaf_page, geom, view)) {
        auto parsed = ParseCachedPage(pin->frame(), leaf_hint->leaf_page, geom);
        if (parsed.has_value()) {
          view.emplace(*parsed);
        }
      }
      if (view.has_value() && view->is_table() && view->is_leaf() &&
          leaf_hint->cell_index < view->cell_count()) {
        ByteView existing_local{};
        std::int64_t existing_rowid = 0;
        if (view->TryDecodeLeafLocalCell(leaf_hint->cell_index, existing_local, &existing_rowid) &&
            existing_rowid == rowid) {
          if (existing_local.size() != payload.size()) {
            return FastReplaceResult::Fallback;
          }
          cur_page = leaf_hint->leaf_page;
          found_offset = static_cast<std::size_t>(existing_local.data() - page_bytes.data());
          leaf_pin.emplace(std::move(*pin));
        }
      }
    }
    if (!found_offset.has_value()) {
      for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
        auto pin = pager_->ReadPage(cur_page);
        if (!pin.has_value()) {
          return std::unexpected(std::move(pin.error()));
        }
        const ByteView page_bytes = pin->frame().bytes();
        auto view = ParseCachedPage(pin->frame(), cur_page, geom);
        if (!view.has_value()) {
          return std::unexpected(std::move(view.error()));
        }
        if (!view->is_table()) {
          return std::unexpected(Corruption("B-tree page has the wrong tree kind"));
        }
        if (view->cell_count() == 0U) {
          if (depth == 0U && view->is_leaf()) {
            return FastReplaceResult::NotFound;
          }
          return FastReplaceResult::Fallback;
        }
        auto search = view->SearchRowid(rowid);
        if (!search.has_value()) {
          return std::unexpected(std::move(search.error()));
        }
        if (!view->is_leaf()) {
          PageNumber next_page{};
          if (!view->TryReadInteriorChild(search->insertion_index, next_page)) {
            if (search->insertion_index == view->cell_count()) {
              return std::unexpected(
                  Corruption("B-tree interior page is missing its rightmost child"));
            }
            auto cell = view->cell(search->insertion_index);
            if (!cell.has_value()) {
              return std::unexpected(std::move(cell.error()));
            }
            if (!cell->left_child().has_value()) {
              return std::unexpected(Corruption("B-tree interior cell is missing its left child"));
            }
            next_page = *cell->left_child();
          }
          cur_page = next_page;
          continue;
        }
        if (search->comparison != 0) {
          return FastReplaceResult::NotFound;
        }
        ByteView existing_local{};
        if (!view->TryDecodeLeafLocalCell(search->cell_index, existing_local) ||
            existing_local.size() != payload.size()) {
          return FastReplaceResult::Fallback;
        }
        found_offset = static_cast<std::size_t>(existing_local.data() - page_bytes.data());
        leaf_pin.emplace(std::move(*pin));
        break;
      }
    }
    if (!found_offset.has_value() || !leaf_pin.has_value()) {
      return std::unexpected(Corruption("B-tree depth exceeds SQLite's cursor limit"));
    }
    if (!database_->HasCursors(root_page)) {
      if (const MutableByteView fast_writable =
              pager_->TryBorrowAlreadyWritableBytes(*leaf_pin, /*preserve_header_hint=*/true);
          !fast_writable.empty()) {
        if (*found_offset > fast_writable.size() ||
            payload.size() > fast_writable.size() - *found_offset) {
          return std::unexpected(Corruption("B-tree local payload range is invalid"));
        }
        if (!payload.empty()) {
          std::memmove(fast_writable.data() + static_cast<std::ptrdiff_t>(*found_offset),
                       payload.data(), payload.size());
        }
        return FastReplaceResult::Replaced;
      }
    }
    auto wpin = [&]() -> Result<WritePagePin> {
      if (database_->HasCursors(root_page)) {
        leaf_pin.reset();
        auto saved = database_->SaveCursors(root_page, nullptr);
        if (!saved.has_value()) {
          return std::unexpected(std::move(saved.error()));
        }
        return pager_->WritePage(cur_page);
      }
      return pager_->WritePage(std::move(*leaf_pin));
    }();
    if (!wpin.has_value()) {
      return std::unexpected(std::move(wpin.error()));
    }
    auto writable = wpin->mutable_bytes();
    if (!writable.has_value()) {
      return std::unexpected(std::move(writable.error()));
    }
    if (*found_offset > writable->size() || payload.size() > writable->size() - *found_offset) {
      return std::unexpected(Corruption("B-tree local payload range is invalid"));
    }
    if (!payload.empty()) {
      std::memmove(writable->data() + static_cast<std::ptrdiff_t>(*found_offset), payload.data(),
                   payload.size());
    }
    return FastReplaceResult::Replaced;
  }

  [[nodiscard]] Pager& pager() const noexcept { return *pager_; }
  [[nodiscard]] BtreeDatabase& database() const noexcept { return *database_; }
  [[nodiscard]] BtreeWriteWorkspace& workspace() noexcept { return workspace_; }
  [[nodiscard]] RecordCodecOptions record_options() const noexcept { return record_options_; }
  [[nodiscard]] Result<WritableCursor> OpenTableCursor(MutationPageOwner& owner,
                                                       PageNumber root_page) const {
    auto page_geometry = geometry();
    if (!page_geometry.has_value()) {
      return std::unexpected(std::move(page_geometry.error()));
    }
    return WritableCursor::OpenTable(*database_, owner, root_page, *page_geometry);
  }

  [[nodiscard]] Result<WritableCursor> OpenIndexCursor(MutationPageOwner& owner,
                                                       PageNumber root_page,
                                                       IndexComparisonInfo comparison_info) const {
    auto page_geometry = geometry();
    if (!page_geometry.has_value()) {
      return std::unexpected(std::move(page_geometry.error()));
    }
    return WritableCursor::OpenIndex(*database_, owner, root_page, std::move(comparison_info),
                                     record_options_, *page_geometry);
  }

 private:
  [[nodiscard]] Pager* LivePager() const noexcept {
    return pager_lifetime_ != nullptr && pager_lifetime_->pager == pager_ ? pager_ : nullptr;
  }

  struct RootEntry {
    std::uint64_t incarnation = 0;
    PageNumber rightmost_leaf{};
    std::int64_t rightmost_max_rowid = 0;
    std::uint64_t rightmost_write_generation = 0;
    bool verified = false;
    bool is_table = false;
    bool rightmost_leaf_valid = false;
  };

  [[nodiscard]] const RootEntry* FindRootEntry(PageNumber root_page) const noexcept {
    if (last_root_entry_ != nullptr && last_root_page_ == root_page) {
      return last_root_entry_;
    }
    const auto found = root_incarnations_.find(root_page.value());
    if (found == root_incarnations_.end()) {
      return nullptr;
    }
    return &found->second;
  }

  [[nodiscard]] RootEntry* FindRootEntry(PageNumber root_page) noexcept {
    if (last_root_entry_ != nullptr && last_root_page_ == root_page) {
      return last_root_entry_;
    }
    const auto found = root_incarnations_.find(root_page.value());
    if (found == root_incarnations_.end()) {
      return nullptr;
    }
    last_root_page_ = root_page;
    last_root_entry_ = &found->second;
    return last_root_entry_;
  }

  [[nodiscard]] Result<std::uint64_t> TrackRoot(PageNumber root_page, bool recreate, bool verified,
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

  [[nodiscard]] Result<bool> RootOnFreelist(PageNumber root_page,
                                            BtreePageGeometry geometry) const {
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

  BtreeDatabase* database_;
  Pager* pager_;
  std::shared_ptr<pager_internal::PagerLifetime> pager_lifetime_;
  std::uint64_t generation_;
  BtreeWriteWorkspace workspace_;
  std::optional<BtreePageGeometry> geometry_;
  RecordCodecOptions record_options_;
  std::unordered_map<std::uint32_t, RootEntry> root_incarnations_;
  PageNumber last_root_page_{};
  RootEntry* last_root_entry_ = nullptr;
  bool managed_ = false;
  bool primary_statement_active_ = true;
  std::uint64_t next_statement_epoch_ = 0;
  std::uint64_t primary_statement_epoch_ = 0;
  std::vector<std::uint64_t> extra_statement_epochs_;
};

class RetainedMutationCursorState {
 public:
  template <typename Impl, typename... Args>
  [[nodiscard]] static Result<std::unique_ptr<Impl>> Create(
      std::shared_ptr<BtreeWriterCore> core, PageNumber root_page,
      BtreeWriterCore::RootValidation validation,
      std::optional<IndexComparisonInfo> comparison_info, Args&&... args) {
    std::unique_ptr<Impl> impl;
    try {
      impl = std::make_unique<Impl>(std::move(core), root_page, validation,
                                    std::forward<Args>(args)...);
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      return std::unexpected(Error::OutOfMemory());
    }
    auto cursor =
        comparison_info.has_value()
            ? impl->core_->OpenIndexCursor(impl->owner_, root_page, std::move(*comparison_info))
            : impl->core_->OpenTableCursor(impl->owner_, root_page);
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    impl->cursor_.emplace(std::move(*cursor));
    return impl;
  }

  RetainedMutationCursorState(std::shared_ptr<BtreeWriterCore> core, PageNumber root_page,
                              BtreeWriterCore::RootValidation validation) noexcept
      : core_(std::move(core)),
        root_page_(root_page),
        validation_(validation),
        owner_(core_->pager(), &core_->database()) {}

  [[nodiscard]] Status Validate() const {
    if (cursor_.has_value()) {
      auto tripped = cursor_->CheckTripped();
      if (!tripped.has_value()) {
        return tripped;
      }
    }
    auto valid = core_->ValidateRoot(root_page_, validation_);
    if (!valid.has_value()) {
      return valid;
    }
    owner_.SyncTransactionGeneration();
    return {};
  }

  [[nodiscard]] Status RequireOriginalTableRow() {
    if (!cursor_.has_value()) {
      return std::unexpected(Misuse("table mutation cursor has no physical cursor"));
    }
    const bool saved = cursor_->state() == BtreeCursorPhase::RequireSeek ||
                       cursor_->state() == BtreeCursorPhase::SkipNext;
    auto restored = cursor_->RestorePosition();
    if (!restored.has_value()) {
      return std::unexpected(std::move(restored.error()));
    }
    if (!*restored) {
      return std::unexpected(
          Error::Make(saved ? ErrorCode::NotFound : ErrorCode::Misuse,
                      saved ? "original table row was deleted" : "table cursor is not positioned"));
    }
    return {};
  }

  template <typename Operation>
  [[nodiscard]] auto ApplyMutation(Operation&& operation) {
    const std::uint64_t checkpoint = owner_.mutation_sequence();
    const TemporaryOwnedPage header_lease{owner_, PageNumber{1},
                                          !owner_.Find(PageNumber{1}).has_value()};
    auto result = std::forward<Operation>(operation)();
    if (!result.has_value()) {
      return result;
    }
    auto handed_off = owner_.DemoteWrites(checkpoint);
    if (!handed_off.has_value()) {
      return decltype(result){std::unexpected(std::move(handed_off.error()))};
    }
    return result;
  }

  std::shared_ptr<BtreeWriterCore> core_;
  PageNumber root_page_;
  BtreeWriterCore::RootValidation validation_;
  MutationPageOwner owner_;
  std::optional<WritableCursor> cursor_;
};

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
    if (*encoding != DatabaseTextEncoding::Utf8 || header->largest_root_page().value() != 0U ||
        header->incremental_vacuum() != 0U) {
      return std::unexpected(
          Protocol("writable B-tree session does not support this database format"));
    }
    auto page_one = pager.ReadPage(PageNumber{1});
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
  return core_->DropAnyRoot(root_page);
}

namespace {

[[nodiscard]] Status ValidateWriterHandle(
    const std::shared_ptr<btree_internal::BtreeWriterCore>& core, PageNumber root_page,
    std::uint64_t incarnation, std::uint64_t statement_epoch, std::string_view moved_message) {
  if (core == nullptr) {
    return std::unexpected(Misuse(moved_message));
  }
  return core->ValidateRoot(root_page,
                            {.incarnation = incarnation, .statement_epoch = statement_epoch});
}

[[nodiscard]] Status ValidateTableWriterHandle(
    const std::shared_ptr<btree_internal::BtreeWriterCore>& core, PageNumber root_page,
    std::uint64_t incarnation, std::uint64_t statement_epoch) {
  return ValidateWriterHandle(core, root_page, incarnation, statement_epoch,
                              "table B-tree writer is moved from");
}

[[nodiscard]] Status ValidateIndexWriterHandle(
    const std::shared_ptr<btree_internal::BtreeWriterCore>& core, PageNumber root_page,
    std::uint64_t incarnation, std::uint64_t statement_epoch) {
  return ValidateWriterHandle(core, root_page, incarnation, statement_epoch,
                              "index B-tree writer is moved from");
}

}  // namespace

bool TableBtreeWriter::requires_rollback() const noexcept {
  return core_ != nullptr && core_->requires_rollback();
}

Result<bool> TableBtreeWriter::ContainsRowId(std::int64_t rowid) const {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return core_->ContainsTableRowId(root_page_, rowid);
}

Result<std::optional<std::int64_t>> TableBtreeWriter::MaxRowId() const {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return core_->FindTableMaxRowId(root_page_);
}

Status TableBtreeWriter::Insert(std::int64_t rowid, ByteView payload, BtreeInsertMode mode) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("table B-tree writer is moved from"));
  }
  if (!core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    auto valid = core_->ValidateRoot(
        root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_});
    if (!valid.has_value()) {
      return valid;
    }
  }
  auto fast = core_->TryFastRightmostTableInsert(root_page_, rowid, payload);
  if (!fast.has_value()) {
    return std::unexpected(std::move(fast.error()));
  }
  if (*fast) {
    return {};
  }
  core_->InvalidateRightmostHint(root_page_);
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenTableCursor(owner, root_page_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  PageNumber rightmost_leaf{};
  auto inserted = cursor->InsertTable(rowid, payload,
                                      mode == BtreeInsertMode::InsertOnly
                                          ? btree_internal::BtreeInsertMode::InsertOnly
                                          : btree_internal::BtreeInsertMode::Replace,
                                      core_->workspace(), &rightmost_leaf);
  if (inserted.has_value() && rightmost_leaf.value() != 0U) {
    core_->UpdateRightmostHint({
        .root_page = root_page_,
        .leaf_page = rightmost_leaf,
        .max_rowid = rowid,
    });
  }
  return inserted;
}

bool TableBtreeWriter::TryInsertRightmostFast(std::int64_t rowid, ByteView payload) noexcept {
  return core_ != nullptr &&
         core_->ValidateRootFast(
             root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_}) &&
         core_->TryFastRightmostTableInsertBorrowOnly(root_page_, rowid, payload);
}

bool TableBtreeWriter::TryUpdateExistingInPlaceFast(std::int64_t rowid, ByteView payload,
                                                    TableLeafHint leaf_hint) noexcept {
  return core_ != nullptr &&
         core_->ValidateRootFast(
             root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_}) &&
         core_->TryFastTableReplaceInPlaceBorrowOnly(root_page_, rowid, payload, leaf_hint);
}

Result<bool> TableBtreeWriter::UpdateExisting(std::int64_t rowid, ByteView payload,
                                              std::optional<TableLeafHint> leaf_hint) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("table B-tree writer is moved from"));
  }
  if (!core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    auto valid = core_->ValidateRoot(
        root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_});
    if (!valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
  }
  auto fast = core_->TryFastTableReplaceInPlace(root_page_, rowid, payload, leaf_hint);
  if (!fast.has_value()) {
    return std::unexpected(std::move(fast.error()));
  }
  if (*fast == btree_internal::BtreeWriterCore::FastReplaceResult::Replaced) {
    return true;
  }
  if (*fast == btree_internal::BtreeWriterCore::FastReplaceResult::NotFound) {
    return false;
  }
  core_->InvalidateRightmostHint(root_page_);
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenTableCursor(owner, root_page_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto seek = cursor->SeekTable(rowid);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  if (!seek->exact) {
    return false;
  }
  auto inserted = cursor->InsertTable(rowid, payload, btree_internal::BtreeInsertMode::Replace,
                                      core_->workspace(), nullptr);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return true;
}

Result<bool> TableBtreeWriter::Delete(std::int64_t rowid) {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  core_->InvalidateRightmostHint(root_page_);
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenTableCursor(owner, root_page_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto deleted = cursor->DeleteTable(rowid, core_->workspace());
  if (!deleted.has_value()) {
    return deleted.error().code() == ErrorCode::NotFound
               ? Result<bool>{false}
               : Result<bool>{std::unexpected(std::move(deleted.error()))};
  }
  return true;
}

class TableBtreeMutationCursor::Impl final : public btree_internal::RetainedMutationCursorState {
 public:
  using RetainedMutationCursorState::RetainedMutationCursorState;

  [[nodiscard]] static Result<std::unique_ptr<Impl>> Create(
      std::shared_ptr<btree_internal::BtreeWriterCore> core, PageNumber root_page,
      btree_internal::BtreeWriterCore::RootValidation validation) {
    return RetainedMutationCursorState::Create<Impl>(std::move(core), root_page, validation,
                                                     std::nullopt);
  }

  // BYTE_VECTOR_RESIZABLE_SCRATCH: table overflow reads resize this buffer.
  std::vector<std::byte> scratch_;
};

Result<TableBtreeMutationCursor> TableBtreeWriter::OpenMutationCursor() {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  core_->InvalidateRightmostHint(root_page_);
  auto impl = TableBtreeMutationCursor::Impl::Create(
      core_, root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_});
  if (!impl.has_value()) {
    return std::unexpected(std::move(impl.error()));
  }
  return TableBtreeMutationCursor{std::move(*impl)};
}

TableBtreeMutationCursor::TableBtreeMutationCursor(TableBtreeMutationCursor&&) noexcept = default;
TableBtreeMutationCursor::TableBtreeMutationCursor(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
TableBtreeMutationCursor& TableBtreeMutationCursor::operator=(TableBtreeMutationCursor&&) noexcept =
    default;
TableBtreeMutationCursor::~TableBtreeMutationCursor() = default;

bool TableBtreeMutationCursor::valid() const noexcept {
  return impl_ != nullptr && impl_->cursor_.has_value() &&
         impl_->cursor_->state() == btree_internal::BtreeCursorPhase::Valid;
}

bool TableBtreeMutationCursor::HasMoved() const noexcept {
  return impl_ != nullptr && impl_->cursor_.has_value() && impl_->cursor_->HasMoved();
}

bool TableBtreeMutationCursor::HasPosition() const noexcept {
  return impl_ != nullptr && impl_->cursor_.has_value() && impl_->cursor_->HasPosition();
}

Result<bool> TableBtreeMutationCursor::RestorePosition() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return impl_->cursor_->RestorePosition();
}

Result<bool> TableBtreeMutationCursor::First() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return impl_->cursor_->FirstTable();
}

Result<bool> TableBtreeMutationCursor::Next() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return impl_->cursor_->NextTable();
}

Result<std::int64_t> TableBtreeMutationCursor::rowid() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto& cursor = *impl_->cursor_;
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  auto cell = cursor.CurrentTableCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  const auto rowid = cell->rowid();
  if (!rowid.has_value()) {
    std::terminate();
  }
  return *rowid;
}

Result<FileOffset> TableBtreeMutationCursor::payload_offset() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto& cursor = *impl_->cursor_;
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  return cursor.CurrentTablePayloadOffset();
}

Result<BtreePayloadView> TableBtreeMutationCursor::payload() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto& cursor = *impl_->cursor_;
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  auto cell = cursor.CurrentTableCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return BtreePayloadView{cell->payload_size(), cell->local_payload()};
}

Status TableBtreeMutationCursor::ReadPayload(ByteOffset offset, MutableByteView destination) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto& cursor = *impl_->cursor_;
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  return cursor.ReadTablePayload(offset, destination);
}

Result<TableBtreeMutationRow> TableBtreeMutationCursor::row() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto& cursor = *impl_->cursor_;
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  auto row = cursor.CurrentTableRow(impl_->scratch_);
  if (!row.has_value()) {
    return std::unexpected(std::move(row.error()));
  }
  return TableBtreeMutationRow{
      .rowid = row->rowid,
      .payload = row->payload,
  };
}

Status TableBtreeMutationCursor::ReplaceCurrent(ByteView payload) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return positioned;
  }
  return impl_->ApplyMutation([this, payload] {
    return impl_->cursor_->ReplaceCurrentTable(payload, impl_->core_->workspace());
  });
}

Result<bool> TableBtreeMutationCursor::DeleteAndNext() {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("table mutation cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto positioned = impl_->RequireOriginalTableRow();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  return impl_->ApplyMutation(
      [this] { return impl_->cursor_->DeleteCurrentTableAndNext(impl_->core_->workspace()); });
}

Result<std::uint64_t> TableBtreeWriter::Clear() {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto geometry = core_->geometry();
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return core_->ClearRoot(root_page_, *geometry);
}

Status TableBtreeWriter::Drop() {
  if (auto valid = ValidateTableWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  auto geometry = core_->geometry();
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return core_->DropRoot(root_page_, *geometry);
}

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
