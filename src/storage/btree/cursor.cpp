#include "modern_sqlite/storage/btree/cursor.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "cursor_core.hpp"
#include "cursor_search.hpp"
#include "cursor_state.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite {
namespace {

using btree_internal::BtreeCursorPhase;
using btree_internal::CursorAccess;
using btree_internal::IsValidSeekMode;
using btree_internal::ParseCachedPage;
using btree_internal::PayloadReadExtent;
using btree_internal::PrefixResultFor;
using btree_internal::RecordOptionsFor;
using btree_internal::TryParseCachedPage;

[[nodiscard]] Error MakeError(ErrorCode code, std::string_view message) noexcept {
  return btree_internal::MakeCursorError(code, message);
}

[[nodiscard]] Error Misuse(std::string_view message) noexcept {
  return btree_internal::MakeCursorError(ErrorCode::Misuse, message);
}

[[nodiscard]] Error Corruption(std::string_view message) noexcept {
  return btree_internal::MakeCursorError(ErrorCode::Corruption, message);
}

[[nodiscard]] Error SchemaChanged(std::string_view message) noexcept {
  return btree_internal::MakeCursorError(ErrorCode::SchemaChanged, message);
}

using btree_internal::CursorCore;
using btree_internal::MovedFromCursor;

}  // namespace

namespace btree_internal {

Result<std::uint64_t> CursorCore::CountEntries() {
  DiscardSavedPosition();
  auto counted = CountEntriesImpl();
  InvalidatePosition();
  return counted;
}

Result<bool> CursorCore::First() {
  DiscardSavedPosition();
  auto ready = ResetToRoot();
  if (!ready.has_value()) {
    return FailMovement(std::move(ready.error()));
  }
  if (!*ready) {
    InvalidatePosition();
    return false;
  }
  auto descended = DescendLeftmost();
  if (!descended.has_value()) {
    return FailMovement(std::move(descended.error()));
  }
  state_ = BtreeCursorPhase::Valid;
  return true;
}

Result<bool> CursorCore::Last() {
  DiscardSavedPosition();
  auto ready = ResetToRoot();
  if (!ready.has_value()) {
    return FailMovement(std::move(ready.error()));
  }
  if (!*ready) {
    InvalidatePosition();
    return false;
  }
  auto descended = DescendRightmost();
  if (!descended.has_value()) {
    return FailMovement(std::move(descended.error()));
  }
  state_ = BtreeCursorPhase::Valid;
  return true;
}

void CursorCore::Close() noexcept {
  CloseForReuse();
  index_info_.reset();
  pager_ = nullptr;
}

void CursorCore::CloseForReuse() noexcept {
  if (frame_count_ != 0U || is_attached() || page_view_.has_value() ||
      root_page_view_.has_value() || cell_view_.has_value()) {
    if (state_ == BtreeCursorPhase::RequireSeek || state_ == BtreeCursorPhase::SkipNext) {
      DiscardSavedPosition();
    }
    ReleasePathPages();
    Detach();
  }
  empty_database_ = false;
}

Status CursorCore::ReopenRootCommon(BtreeDatabase& database, PageNumber root_page, bool table,
                                    RecordCodecOptions options) {
  Pager& pager = database.pager();
  if (!pager.in_read_transaction()) {
    return std::unexpected(Misuse("opening a B-tree cursor requires a read transaction"));
  }
  if (root_page.value() == 0) {
    return std::unexpected(Misuse("B-tree root page zero is invalid"));
  }
  pager_ = &pager;
  pager_id_ = pager.id();
  table_ = table;
  data_version_ = pager.data_version();
  record_options_ = options;
  if (pager.page_count() == 0) {
    if (!table) {
      return std::unexpected(Corruption("an empty database contains no index B-tree"));
    }
    if (root_page != PageNumber{1}) {
      return std::unexpected(
          Corruption("an empty database contains only an empty table root at page one"));
    }
    geometry_.reset();
    empty_database_ = true;
    Reattach(database, PageNumber{}, CursorAccess::Read);
    return {};
  }
  const DatabaseHeader* header = pager.header();
  if (header == nullptr) {
    return std::unexpected(Corruption("nonempty database is missing its header"));
  }
  if (!geometry_.has_value() || geometry_->page_size() != header->page_size() ||
      geometry_->usable_size() != header->usable_size()) {
    auto geometry = BtreePageGeometry::Create(header->page_size(), header->usable_size());
    if (!geometry.has_value()) {
      return std::unexpected(std::move(geometry.error()));
    }
    geometry_ = *geometry;
  }
  std::optional<ReadPagePin> pin = pager.TryReadCachedPage(root_page);
  if (!pin.has_value()) {
    auto read = pager.ReadPage(root_page);
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    pin.emplace(std::move(*read));
  }
  std::optional<BtreePageView> page = TryParseCachedPage(pin->frame(), root_page, *geometry_);
  if (!page.has_value()) {
    auto parsed = ParseCachedPage(pin->frame(), root_page, *geometry_);
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    page.emplace(*parsed);
  }
  const BtreePageView root_view = *page;
  if (root_view.is_table() != table) {
    return std::unexpected(Corruption("B-tree root has the wrong tree kind"));
  }
  if (root_view.cell_count() == 0 && !root_view.is_leaf() && root_page != PageNumber{1}) {
    return std::unexpected(Corruption("only page one may contain an empty interior B-tree root"));
  }
  empty_database_ = false;
  Reattach(database, root_page, CursorAccess::Read);
  frames_[0].emplace(std::move(*pin));
  frame_count_ = 1U;
  root_page_view_.emplace(root_view);
  page_view_.emplace(root_view);
  return {};
}

bool CursorCore::TryReopenFastCommon(BtreeDatabase& database, PageNumber root_page,
                                     bool table) noexcept {
  if (frame_count_ != 0U || is_attached() || !geometry_.has_value() || root_page.value() == 0U) {
    return false;
  }
  Pager& pager = database.pager();
  if (pager_id_ != pager.id() || !pager.in_read_transaction() || pager.page_count() == 0U ||
      pager.page_size() != geometry_->page_size()) {
    return false;
  }
  const std::uint64_t dv = pager.data_version();
  if (dv != data_version_) {
    const DatabaseHeader* const header = pager.header();
    if (header == nullptr || header->usable_size() != geometry_->usable_size() ||
        (!table && (header->schema_format() != 4U || header->text_encoding() != 1U ||
                    record_options_.schema_format != DatabaseSchemaFormat::Four))) {
      return false;
    }
  }
  std::optional<ReadPagePin> pin = pager.TryReadCachedPage(root_page);
  if (!pin.has_value()) {
    return false;
  }
  const auto page = TryParseCachedPage(pin->frame(), root_page, *geometry_);
  if (!page.has_value() || page->is_table() != table ||
      (page->cell_count() == 0U && !page->is_leaf() && root_page != PageNumber{1})) {
    return false;
  }
  pager_ = &pager;
  table_ = table;
  data_version_ = dv;
  empty_database_ = false;
  AttachFresh(database, root_page, CursorAccess::Read);
  frames_[0].emplace(std::move(*pin));
  frame_count_ = 1U;
  root_page_view_.emplace(*page);
  page_view_.emplace(*page);
  return true;
}

Status CursorCore::ReopenPreservingInfo(BtreeDatabase& database, PageNumber root_page,
                                        RecordCodecOptions options) {
  CloseForReuse();
  return ReopenRootCommon(database, root_page, false, options);
}

Status CursorCore::Reopen(BtreeDatabase& database, PageNumber root_page, bool table,
                          std::optional<IndexComparisonInfo> index_info,
                          RecordCodecOptions options) {
  Close();
  auto reopened = ReopenRootCommon(database, root_page, table, options);
  if (reopened.has_value() && !empty_database_) {
    index_info_ = std::move(index_info);
  }
  return reopened;
}

Result<bool> CursorCore::Next() {
  cell_view_.reset();
  if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() && page_view_->is_leaf() &&
      pager_->in_read_transaction() && pager_->data_version() == data_version_ &&
      frame_count_ > 0U) {
    if (auto& opt = frames_[frame_count_ - 1U]; opt.has_value()) {
      const std::size_t next_index = opt->index + 1U;
      if (next_index < page_view_->cell_count()) {
        InvalidateOverflowPages();
        opt->index = next_index;
        return true;
      }
    }
  }
  auto prepared = PrepareStep(true);
  if (!prepared.has_value()) {
    return FailMovement(std::move(prepared.error()));
  }
  if (prepared->has_value()) {
    return **prepared;
  }
  auto advanced = NextImpl();
  if (!advanced.has_value()) {
    return FailMovement(std::move(advanced.error()));
  }
  if (!*advanced) {
    InvalidatePosition();
  }
  return *advanced;
}

Result<bool> CursorCore::Previous() {
  cell_view_.reset();
  auto prepared = PrepareStep(false);
  if (!prepared.has_value()) {
    return FailMovement(std::move(prepared.error()));
  }
  if (prepared->has_value()) {
    return **prepared;
  }
  auto retreated = PreviousImpl();
  if (!retreated.has_value()) {
    return FailMovement(std::move(retreated.error()));
  }
  if (!*retreated) {
    InvalidatePosition();
  }
  return *retreated;
}

Result<const BtreeCellView*> CursorCore::CurrentCell() {
  if (state_ == BtreeCursorPhase::Valid && page_view_.has_value() &&
      pager_->in_read_transaction() && pager_->data_version() == data_version_ &&
      frame_count_ > 0U) {
    if (!cell_view_.has_value()) {
      auto cell = page_view_->cell(CurrentFrame().index);
      if (!cell.has_value()) {
        return std::unexpected(std::move(cell.error()));
      }
      cell_view_.emplace(*cell);
    }
    return &*cell_view_;
  }
  auto snapshot = CheckSnapshot();
  if (!snapshot.has_value()) {
    return std::unexpected(std::move(snapshot.error()));
  }
  if (state_ == BtreeCursorPhase::RequireSeek || state_ == BtreeCursorPhase::SkipNext) {
    auto restored = RestorePosition();
    if (!restored.has_value()) {
      return std::unexpected(std::move(restored.error()));
    }
    if (!*restored) {
      return std::unexpected(MakeError(ErrorCode::NotFound, "original B-tree entry was deleted"));
    }
  }
  return PositionedCell();
}

Result<FileOffset> CursorCore::CurrentPayloadOffset() {
  auto cell = CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  if (!geometry_.has_value()) {
    return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
  }
  const auto geometry = *geometry_;
  const auto& frame = CurrentFrame().pin.frame();
  return btree_internal::PayloadFileOffset(frame.page_number(), geometry, frame.bytes(), **cell);
}

Status CursorCore::ReadCellPayload(const BtreeCellView& cell, ByteOffset offset,
                                   MutableByteView destination, PayloadReadExtent extent) {
  auto snapshot = CheckSnapshot();
  if (!snapshot.has_value()) {
    return std::unexpected(std::move(snapshot.error()));
  }
  return CopyCellPayloadRange(cell, offset, destination, extent);
}
Status CursorCore::CopyCellPayloadRange(const BtreeCellView& cell, ByteOffset offset,
                                        MutableByteView destination, PayloadReadExtent extent) {
  if (!geometry_.has_value()) {
    return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
  }
  return ReadPayloadRange(cell, *geometry_, offset, destination, extent);
}
Status CursorCore::EnsureCompletePayloadPossible(const BtreeCellView& cell) {
  const std::size_t payload_size = cell.payload_size().value();
  const std::size_t local_size = cell.local_payload().size();
  if (payload_size <= local_size) {
    return {};
  }
  if (!geometry_.has_value()) {
    return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
  }
  const BtreePageGeometry geometry = geometry_.value();
  const std::size_t remaining = payload_size - local_size;
  const std::size_t capacity = geometry.overflow_payload_capacity().value();
  const std::size_t required = 1U + (remaining - 1U) / capacity;
  if (required > pager_->page_count()) {
    return std::unexpected(Corruption("B-tree payload cannot fit in the current snapshot"));
  }
  return {};
}

Result<ByteBuffer> CursorCore::CopyPayload() try {
  auto cell = CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  auto possible = EnsureCompletePayloadPossible(**cell);
  if (!possible.has_value()) {
    return std::unexpected(std::move(possible.error()));
  }
  ByteBuffer copied{(*cell)->payload_size()};
  auto read = ReadCellPayload(**cell, ByteOffset{0}, copied.mutable_view());
  if (!read.has_value()) {
    return std::unexpected(std::move(read.error()));
  }
  return copied;
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

Result<const BtreePageView*> CursorCore::CurrentPage() const {
  if (!page_view_.has_value()) {
    if (!geometry_.has_value()) {
      return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
    }
    const Frame& frame = CurrentFrame();
    auto page =
        ParseCachedPage(frame.pin.frame(), frame.pin.frame().page_number(), geometry_.value());
    if (!page.has_value()) {
      return std::unexpected(std::move(page.error()));
    }
    page_view_.emplace(*page);
  }
  return &*page_view_;
}

Result<const BtreeCellView*> CursorCore::PositionedCell() {
  if (state_ != BtreeCursorPhase::Valid) {
    return std::unexpected(Misuse("B-tree cursor is not positioned"));
  }
  if (!cell_view_.has_value()) {
    auto page = CurrentPage();
    if (!page.has_value()) {
      return std::unexpected(std::move(page.error()));
    }
    auto cell = (*page)->cell(CurrentFrame().index);
    if (!cell.has_value()) {
      return std::unexpected(std::move(cell.error()));
    }
    cell_view_.emplace(*cell);
  }
  return &*cell_view_;
}

Status CursorCore::CheckSnapshot() {
  if (state_ == BtreeCursorPhase::Fault) {
    auto tripped = CheckTripped();
    if (!tripped.has_value()) {
      return tripped;
    }
    return std::unexpected(SchemaChanged("B-tree cursor belongs to an obsolete pager snapshot"));
  }
  if (pager_ == nullptr || !pager_->in_read_transaction()) {
    return std::unexpected(Misuse("B-tree cursor requires an active read transaction"));
  }
  if (pager_->data_version() != data_version_) {
    state_ = BtreeCursorPhase::Fault;
    InvalidatePosition();
    return std::unexpected(SchemaChanged("B-tree cursor belongs to an obsolete pager snapshot"));
  }
  return {};
}

Result<btree_internal::CursorPositionData> CursorCore::CapturePositionKey() {
  auto cell = PositionedCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  if (table_) {
    const auto rowid = (*cell)->rowid();
    if (!rowid.has_value()) {
      return std::unexpected(Corruption("table B-tree cell is missing its rowid"));
    }
    return btree_internal::CursorPositionData{*rowid};
  }
  const std::size_t size = (*cell)->payload_size().value();
  if (size > std::numeric_limits<std::size_t>::max() - btree_internal::kSavedIndexKeyPadding) {
    return std::unexpected(MakeError(ErrorCode::TooLarge, "saved index key is too large"));
  }
  try {
    ByteBuffer key{ByteCount{size + btree_internal::kSavedIndexKeyPadding}};
    auto copied = CopyCellPayloadRange(**cell, ByteOffset{0}, key.mutable_view().first(size),
                                       PayloadReadExtent::CompletePayload);
    if (!copied.has_value()) {
      return std::unexpected(std::move(copied.error()));
    }
    std::ranges::fill(key.mutable_view().last(btree_internal::kSavedIndexKeyPadding), std::byte{0});
    return btree_internal::CursorPositionData{std::move(key)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<int> CursorCore::MoveToSavedKey(const btree_internal::CursorPositionData& key) {
  if (const auto* rowid = std::get_if<std::int64_t>(&key); rowid != nullptr) {
    return MoveToTableKey(*rowid);
  }
  const auto* bytes = std::get_if<ByteBuffer>(&key);
  if (table_ || !index_info_.has_value() || bytes == nullptr ||
      bytes->size().value() < btree_internal::kSavedIndexKeyPadding) {
    return std::unexpected(Corruption("saved index position is missing its encoded key"));
  }
  const IndexComparisonInfo& info = *index_info_;
  const ByteView encoded =
      bytes->view().first(bytes->size().value() - btree_internal::kSavedIndexKeyPadding);
  auto unpacked = UnpackedIndexRecord::Decode(encoded, info, record_options_);
  if (!unpacked.has_value()) {
    return std::unexpected(std::move(unpacked.error()));
  }
  ByteBuffer scratch;
  return MoveToIndexKey([this, &unpacked, &info, &scratch](const BtreeCellView& cell) {
    return CompareCell(cell, unpacked->fields(), info.all_columns(), EqualPrefixResult::Equivalent,
                       scratch);
  });
}

void CursorCore::InvalidatePositionMetadata() noexcept {
  InvalidateOverflowPages();
  cell_view_.reset();
  page_view_.reset();
  root_page_view_.reset();
}

void CursorCore::ReleasePathPages() noexcept {
  InvalidatePositionMetadata();
  for (std::size_t index = 0; index < frame_count_; ++index) {
    frames_[index].reset();
  }
  frame_count_ = 0;
  resume_seek_from_depth_ = false;
  resume_descend_child_ = false;
  resume_seek_from_leaf_advance_ = false;
}

void CursorCore::InvalidatePosition() noexcept {
  InvalidateOverflowPages();
  resume_seek_from_depth_ = false;
  resume_descend_child_ = false;
  resume_seek_from_leaf_advance_ = false;
  if (state_ != BtreeCursorPhase::Fault) {
    state_ = BtreeCursorPhase::Invalid;
  }
  cell_view_.reset();
  if (frame_count_ != 1U) {
    page_view_ = root_page_view_;
  }
  for (std::size_t index = 1; index < frame_count_; ++index) {
    frames_[index].reset();
  }
  if (auto& root = frames_[0]; root.has_value()) {
    frame_count_ = 1;
    root->index = 0;
  } else {
    frame_count_ = 0;
  }
}

Result<bool> CursorCore::FailMovement(Error error) {
  InvalidatePosition();
  return std::unexpected(std::move(error));
}

Result<bool> CursorCore::ResetToRoot() {
  cell_view_.reset();
  auto snapshot = CheckSnapshot();
  if (!snapshot.has_value()) {
    return std::unexpected(std::move(snapshot.error()));
  }
  InvalidatePosition();
  if (empty_database_) {
    return false;
  }
  if (frame_count_ == 0U) {
    if (!geometry_.has_value()) {
      return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
    }
    auto root = LoadRoot(*pager_, root_page_, *geometry_, table_);
    if (!root.has_value()) {
      return std::unexpected(std::move(root.error()));
    }
    frames_[0].emplace(std::move(root->pin));
    frame_count_ = 1;
    root_page_view_.emplace(root->view);
    page_view_.emplace(root->view);
  }

  auto current_page = CurrentPage();
  if (!current_page.has_value()) {
    return std::unexpected(std::move(current_page.error()));
  }
  const BtreePageView& root = **current_page;
  if (root.cell_count() > 0) {
    return true;
  }
  if (root.is_leaf()) {
    return false;
  }
  if (root_page_ != PageNumber{1}) {
    return std::unexpected(Corruption("only page one may contain an empty interior B-tree root"));
  }
  auto descended = DescendChild(0, root);
  if (!descended.has_value()) {
    return std::unexpected(std::move(descended.error()));
  }
  return true;
}

Result<PageNumber> CursorCore::ChildAt(const BtreePageView& page, std::size_t child_slot) const {
  if (page.is_leaf() || child_slot > page.cell_count()) {
    return std::unexpected(Corruption("B-tree child slot is invalid"));
  }
  if (child_slot == page.cell_count()) {
    if (!page.rightmost_child().has_value()) {
      return std::unexpected(Corruption("B-tree interior page is missing its rightmost child"));
    }
    return *page.rightmost_child();
  }
  auto cell = page.cell(child_slot);
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  if (!cell->left_child().has_value()) {
    return std::unexpected(Corruption("B-tree interior cell is missing its left child"));
  }
  return *cell->left_child();
}

Status CursorCore::DescendChild(std::size_t child_slot, const BtreePageView& parent) {
  if (frame_count_ >= kMaximumBtreeDepth) {
    return std::unexpected(Corruption("B-tree depth exceeds SQLite's cursor limit"));
  }
  PageNumber child_page_number{};
  if (!parent.TryReadInteriorChild(child_slot, child_page_number)) {
    auto checked_child = ChildAt(parent, child_slot);
    if (!checked_child.has_value()) {
      return std::unexpected(std::move(checked_child.error()));
    }
    child_page_number = *checked_child;
  }
  SetCurrentIndex(child_slot);

  std::optional<ReadPagePin> child_pin = pager_->TryReadCachedPage(child_page_number);
  if (!child_pin.has_value()) {
    auto read = pager_->ReadPage(child_page_number);
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    child_pin.emplace(std::move(*read));
  }
  if (!geometry_.has_value()) {
    return std::unexpected(Corruption("B-tree cursor is missing page geometry"));
  }
  std::optional<BtreePageView> child =
      TryParseCachedPage(child_pin->frame(), child_page_number, geometry_.value());
  if (!child.has_value()) {
    auto parsed = ParseCachedPage(child_pin->frame(), child_page_number, geometry_.value());
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    child.emplace(*parsed);
  }
  const BtreePageView child_view = *child;
  if (child_view.cell_count() == 0) {
    return std::unexpected(Corruption("non-root B-tree page is empty"));
  }
  if (child_view.is_table() != table_) {
    return std::unexpected(Corruption("B-tree child has the wrong tree kind"));
  }

  cell_view_.reset();
  page_view_.reset();
  frames_[frame_count_].emplace(std::move(*child_pin));
  ++frame_count_;
  page_view_.emplace(child_view);
  return {};
}

Status CursorCore::DescendLeftmost() {
  while (true) {
    auto current_page = CurrentPage();
    if (!current_page.has_value()) {
      return std::unexpected(std::move(current_page.error()));
    }
    const BtreePageView& page = **current_page;
    if (page.is_leaf()) {
      SetCurrentIndex(0);
      return {};
    }
    auto descended = DescendChild(0, page);
    if (!descended.has_value()) {
      return std::unexpected(std::move(descended.error()));
    }
  }
}

Status CursorCore::DescendRightmost() {
  while (true) {
    auto current_page = CurrentPage();
    if (!current_page.has_value()) {
      return std::unexpected(std::move(current_page.error()));
    }
    const BtreePageView& page = **current_page;
    if (page.is_leaf()) {
      SetCurrentIndex(page.cell_count() - 1U);
      return {};
    }
    auto descended = DescendChild(page.cell_count(), page);
    if (!descended.has_value()) {
      return std::unexpected(std::move(descended.error()));
    }
  }
}

void CursorCore::PopFrame() noexcept {
  assert(frame_count_ > 1);
  InvalidateOverflowPages();
  cell_view_.reset();
  page_view_.reset();
  frames_[frame_count_ - 1U].reset();
  --frame_count_;
}

Result<std::uint64_t> CursorCore::CountEntriesImpl() {
  return btree_internal::CountBtreeEntries(*this);
}

Result<bool> CursorCore::NextImpl() {
  auto current_page = CurrentPage();
  if (!current_page.has_value()) {
    return std::unexpected(std::move(current_page.error()));
  }
  const BtreePageView& page = **current_page;

  const std::size_t next_index = CurrentFrame().index + 1U;
  if (next_index < page.cell_count()) {
    SetCurrentIndex(next_index);
    if (page.is_leaf()) {
      return true;
    }
    auto descended = DescendChild(next_index, page);
    if (!descended.has_value()) {
      return std::unexpected(std::move(descended.error()));
    }
    auto leftmost = DescendLeftmost();
    if (!leftmost.has_value()) {
      return std::unexpected(std::move(leftmost.error()));
    }
    return true;
  }

  if (!page.is_leaf()) {
    auto descended = DescendChild(page.cell_count(), page);
    if (!descended.has_value()) {
      return std::unexpected(std::move(descended.error()));
    }
    auto leftmost = DescendLeftmost();
    if (!leftmost.has_value()) {
      return std::unexpected(std::move(leftmost.error()));
    }
    return true;
  }

  while (frame_count_ > 1U) {
    PopFrame();
    auto parent_page = CurrentPage();
    if (!parent_page.has_value()) {
      return std::unexpected(std::move(parent_page.error()));
    }
    const BtreePageView& parent = **parent_page;
    const std::size_t child_slot = CurrentFrame().index;
    if (child_slot >= parent.cell_count()) {
      continue;
    }
    if (!table_) {
      return true;
    }

    auto descended = DescendChild(child_slot + 1U, parent);
    if (!descended.has_value()) {
      return std::unexpected(std::move(descended.error()));
    }
    auto leftmost = DescendLeftmost();
    if (!leftmost.has_value()) {
      return std::unexpected(std::move(leftmost.error()));
    }
    return true;
  }
  return false;
}

Result<bool> CursorCore::PreviousImpl() {
  auto current_page = CurrentPage();
  if (!current_page.has_value()) {
    return std::unexpected(std::move(current_page.error()));
  }
  const BtreePageView& page = **current_page;

  if (!page.is_leaf()) {
    auto descended = DescendChild(CurrentFrame().index, page);
    if (!descended.has_value()) {
      return std::unexpected(std::move(descended.error()));
    }
    auto rightmost = DescendRightmost();
    if (!rightmost.has_value()) {
      return std::unexpected(std::move(rightmost.error()));
    }
    return true;
  }

  if (CurrentFrame().index > 0) {
    SetCurrentIndex(CurrentFrame().index - 1U);
    return true;
  }

  while (frame_count_ > 1U) {
    PopFrame();
    auto parent_page = CurrentPage();
    if (!parent_page.has_value()) {
      return std::unexpected(std::move(parent_page.error()));
    }
    const BtreePageView& parent = **parent_page;
    const std::size_t child_slot = CurrentFrame().index;
    if (child_slot == 0) {
      continue;
    }
    SetCurrentIndex(child_slot - 1U);
    if (!table_) {
      return true;
    }

    auto descended = DescendChild(child_slot - 1U, parent);
    if (!descended.has_value()) {
      return std::unexpected(std::move(descended.error()));
    }
    auto rightmost = DescendRightmost();
    if (!rightmost.has_value()) {
      return std::unexpected(std::move(rightmost.error()));
    }
    return true;
  }
  return false;
}

}  // namespace btree_internal

TableBtreeCursor::TableBtreeCursor(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

TableBtreeCursor::TableBtreeCursor(TableBtreeCursor&&) noexcept = default;

TableBtreeCursor& TableBtreeCursor::operator=(TableBtreeCursor&&) noexcept = default;

TableBtreeCursor::~TableBtreeCursor() = default;

Result<TableBtreeCursor> TableBtreeCursor::Open(BtreeDatabase& database, PageNumber root_page) try {
  auto impl = CursorCore::OpenInto<Impl>(database, root_page, true);
  if (!impl.has_value()) {
    return std::unexpected(std::move(impl.error()));
  }
  return TableBtreeCursor{std::move(*impl)};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

bool TableBtreeCursor::valid() const noexcept { return impl_ != nullptr && impl_->core.valid(); }

void TableBtreeCursor::Close() noexcept {
  if (impl_ != nullptr) {
    impl_->core.Close();
  }
}

Status TableBtreeCursor::Reopen(BtreeDatabase& database, PageNumber root_page) try {
  if (impl_ == nullptr) {
    auto opened = Open(database, root_page);
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    impl_ = std::move(opened->impl_);
    return {};
  }
  return impl_->core.Reopen(database, root_page, true);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

bool TableBtreeCursor::TryReopenFast(BtreeDatabase& database, PageNumber root_page) noexcept {
  return impl_ != nullptr && impl_->core.TryReopenFastCommon(database, root_page, true);
}

bool TableBtreeCursor::HasMoved() const noexcept {
  return impl_ != nullptr && impl_->core.HasMoved();
}

bool TableBtreeCursor::HasPosition() const noexcept {
  return impl_ != nullptr && impl_->core.HasPosition();
}

Result<bool> TableBtreeCursor::RestorePosition() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.RestorePosition();
}

Status TableBtreeCursor::ClearPosition() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  impl_->core.ClearPosition();
  return {};
}

void TableBtreeCursor::ParkPosition() noexcept {
  if (impl_ != nullptr) {
    impl_->core.ParkPosition();
  }
}

Result<std::uint64_t> TableBtreeCursor::CountEntries() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.CountEntries();
}

Result<bool> TableBtreeCursor::First() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.First();
}

Result<bool> TableBtreeCursor::Last() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Last();
}

Result<bool> TableBtreeCursor::Next() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Next();
}

bool TableBtreeCursor::TryNextLeafLocal(ByteView& local_payload_out,
                                        std::int64_t* rowid_out) noexcept {
  return impl_ != nullptr && impl_->core.TryNextLeafLocal(local_payload_out, rowid_out);
}

bool TableBtreeCursor::TryPreviousLeafLocal(ByteView& local_payload_out,
                                            std::int64_t* rowid_out) noexcept {
  return impl_ != nullptr && impl_->core.TryPreviousLeafLocal(local_payload_out, rowid_out);
}

bool TableBtreeCursor::TryBorrowLocalPayload(ByteView& local_payload_out,
                                             std::int64_t* rowid_out) const noexcept {
  return impl_ != nullptr && impl_->core.TryBorrowLocalPayload(local_payload_out, rowid_out);
}

bool TableBtreeCursor::TryBorrowLeafBatch(BtreeLeafBatch& out) const noexcept {
  return impl_ != nullptr && impl_->core.TryBorrowLeafBatch(out);
}

void TableBtreeCursor::CommitLeafIndex(std::size_t cell_index) noexcept {
  if (impl_ != nullptr) {
    impl_->core.CommitLeafIndex(cell_index);
  }
}

Result<bool> TableBtreeCursor::Previous() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Previous();
}

bool TableBtreeCursor::TryCurrentLeafPosition(PageNumber& leaf_page_out,
                                              std::size_t& cell_index_out) const noexcept {
  return impl_ != nullptr && impl_->core.TryCurrentLeafPosition(leaf_page_out, cell_index_out);
}

Result<std::int64_t> TableBtreeCursor::rowid() const {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  const std::optional<std::int64_t> rowid = (*cell)->rowid();
  if (!rowid.has_value()) {
    return std::unexpected(Corruption("table B-tree cell is missing its rowid"));
  }
  return *rowid;
}

Result<FileOffset> TableBtreeCursor::payload_offset() const {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.CurrentPayloadOffset();
}

Result<BtreePayloadView> TableBtreeCursor::payload() const {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return BtreePayloadView{(*cell)->payload_size(), (*cell)->local_payload()};
}

Status TableBtreeCursor::ReadPayload(ByteOffset offset, MutableByteView destination) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return impl_->core.ReadCellPayload(**cell, offset, destination);
}

Result<ByteBuffer> TableBtreeCursor::CopyPayload() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.CopyPayload();
}

IndexBtreeCursor::IndexBtreeCursor(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

IndexBtreeCursor::IndexBtreeCursor(IndexBtreeCursor&&) noexcept = default;

IndexBtreeCursor& IndexBtreeCursor::operator=(IndexBtreeCursor&&) noexcept = default;

IndexBtreeCursor::~IndexBtreeCursor() = default;

Result<IndexBtreeCursor> IndexBtreeCursor::Open(BtreeDatabase& database, PageNumber root_page,
                                                IndexComparisonInfo comparison_info) try {
  const Pager& pager = database.pager();
  if (!pager.in_read_transaction()) {
    return std::unexpected(Misuse("opening an index cursor requires a read transaction"));
  }
  if (root_page.value() == 0) {
    return std::unexpected(Misuse("B-tree root page zero is invalid"));
  }
  if (comparison_info.columns().empty()) {
    return std::unexpected(Misuse("index cursor requires comparison metadata"));
  }
  if (pager.page_count() == 0) {
    return std::unexpected(Corruption("an empty database contains no index B-tree"));
  }
  const DatabaseHeader* header = pager.header();
  if (header == nullptr) {
    return std::unexpected(Corruption("nonempty database is missing its header"));
  }
  auto options = RecordOptionsFor(*header);
  if (!options.has_value()) {
    return std::unexpected(std::move(options.error()));
  }
  auto impl =
      CursorCore::OpenInto<Impl>(database, root_page, false, std::move(comparison_info), *options);
  if (!impl.has_value()) {
    return std::unexpected(std::move(impl.error()));
  }

  return IndexBtreeCursor{std::move(*impl)};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

bool IndexBtreeCursor::valid() const noexcept { return impl_ != nullptr && impl_->core.valid(); }

void IndexBtreeCursor::Close() noexcept {
  if (impl_ != nullptr) {
    impl_->core.Close();
  }
}

void IndexBtreeCursor::CloseForReuse() noexcept {
  if (impl_ != nullptr) {
    impl_->core.CloseForReuse();
  }
}

Status IndexBtreeCursor::Reopen(BtreeDatabase& database, PageNumber root_page) try {
  if (impl_ == nullptr || !impl_->core.has_index_info()) {
    return std::unexpected(
        Misuse("reusing an index cursor requires preserved comparison metadata"));
  }
  const Pager& pager = database.pager();
  if (!pager.in_read_transaction()) {
    return std::unexpected(Misuse("opening an index cursor requires a read transaction"));
  }
  if (root_page.value() == 0) {
    return std::unexpected(Misuse("B-tree root page zero is invalid"));
  }
  if (pager.page_count() == 0) {
    return std::unexpected(Corruption("an empty database contains no index B-tree"));
  }
  const DatabaseHeader* header = pager.header();
  if (header == nullptr) {
    return std::unexpected(Corruption("nonempty database is missing its header"));
  }
  RecordCodecOptions options{};
  if (header->schema_format() == 4U && header->text_encoding() == 1U) {
    options.schema_format = DatabaseSchemaFormat::Four;
  } else {
    auto resolved = RecordOptionsFor(*header);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    options = *resolved;
  }
  return impl_->core.ReopenPreservingInfo(database, root_page, options);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

bool IndexBtreeCursor::TryReopenFast(BtreeDatabase& database, PageNumber root_page) noexcept {
  return impl_ != nullptr && impl_->core.has_index_info() &&
         impl_->core.TryReopenFastCommon(database, root_page, false);
}

bool IndexBtreeCursor::TryReopenFast(BtreeDatabase& database, PageNumber root_page,
                                     IndexComparisonInfo& comparison_info) noexcept {
  if (impl_ == nullptr || comparison_info.columns().empty() ||
      !impl_->core.TryReopenFastCommon(database, root_page, false)) {
    return false;
  }
  impl_->core.SetIndexInfo(std::move(comparison_info));
  return true;
}

Status IndexBtreeCursor::Reopen(BtreeDatabase& database, PageNumber root_page,
                                IndexComparisonInfo comparison_info) try {
  if (impl_ == nullptr) {
    auto opened = Open(database, root_page, std::move(comparison_info));
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    impl_ = std::move(opened->impl_);
    return {};
  }
  const Pager& pager = database.pager();
  if (!pager.in_read_transaction()) {
    return std::unexpected(Misuse("opening an index cursor requires a read transaction"));
  }
  if (root_page.value() == 0) {
    return std::unexpected(Misuse("B-tree root page zero is invalid"));
  }
  if (comparison_info.columns().empty()) {
    return std::unexpected(Misuse("index cursor requires comparison metadata"));
  }
  if (pager.page_count() == 0) {
    return std::unexpected(Corruption("an empty database contains no index B-tree"));
  }
  const DatabaseHeader* header = pager.header();
  if (header == nullptr) {
    return std::unexpected(Corruption("nonempty database is missing its header"));
  }
  auto options = RecordOptionsFor(*header);
  if (!options.has_value()) {
    return std::unexpected(std::move(options.error()));
  }
  return impl_->core.Reopen(database, root_page, false, std::move(comparison_info), *options);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

bool IndexBtreeCursor::HasMoved() const noexcept {
  return impl_ != nullptr && impl_->core.HasMoved();
}

bool IndexBtreeCursor::HasPosition() const noexcept {
  return impl_ != nullptr && impl_->core.HasPosition();
}

Result<bool> IndexBtreeCursor::RestorePosition() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.RestorePosition();
}

Status IndexBtreeCursor::ClearPosition() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  impl_->core.ClearPosition();
  return {};
}

void IndexBtreeCursor::ParkPosition() noexcept {
  if (impl_ != nullptr) {
    impl_->core.ParkPosition();
  }
}

Result<std::uint64_t> IndexBtreeCursor::CountEntries() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.CountEntries();
}

Result<bool> IndexBtreeCursor::First() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.First();
}

Result<bool> IndexBtreeCursor::Last() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Last();
}

Result<bool> IndexBtreeCursor::Next() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Next();
}

bool IndexBtreeCursor::TryNextLeafLocal(ByteView& local_payload_out) noexcept {
  return impl_ != nullptr && impl_->core.TryNextLeafLocal(local_payload_out, nullptr);
}

bool IndexBtreeCursor::TryPreviousLeafLocal(ByteView& local_payload_out) noexcept {
  return impl_ != nullptr && impl_->core.TryPreviousLeafLocal(local_payload_out, nullptr);
}

bool IndexBtreeCursor::TryBorrowLocalPayload(ByteView& local_payload_out) const noexcept {
  return impl_ != nullptr && impl_->core.TryBorrowLocalPayload(local_payload_out, nullptr);
}

bool IndexBtreeCursor::TryBorrowLeafBatch(BtreeLeafBatch& out) const noexcept {
  return impl_ != nullptr && impl_->core.TryBorrowLeafBatch(out);
}

void IndexBtreeCursor::CommitLeafIndex(std::size_t cell_index) noexcept {
  if (impl_ != nullptr) {
    impl_->core.CommitLeafIndex(cell_index);
  }
}

Result<bool> IndexBtreeCursor::Previous() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.Previous();
}

Result<BtreePayloadView> IndexBtreeCursor::payload() const {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return BtreePayloadView{(*cell)->payload_size(), (*cell)->local_payload()};
}

Status IndexBtreeCursor::ReadPayload(ByteOffset offset, MutableByteView destination) {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  auto cell = impl_->core.CurrentCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return impl_->core.ReadCellPayload(**cell, offset, destination);
}

Result<ByteBuffer> IndexBtreeCursor::CopyPayload() {
  if (impl_ == nullptr) {
    return std::unexpected(MovedFromCursor());
  }
  return impl_->core.CopyPayload();
}

}  // namespace modern_sqlite
