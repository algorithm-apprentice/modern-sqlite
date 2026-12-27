#include "writer_internal_helpers.hpp"
#include "writer_ptrmap.hpp"

namespace modern_sqlite::btree_internal {

Result<WritableCursor> WritableCursor::OpenTable(BtreeDatabase& database, MutationPageOwner& owner,
                                                 PageNumber root_page) {
  const DatabaseHeader* header = owner.pager().header();
  if (header == nullptr) {
    return std::unexpected(Error::Misuse("writable cursor requires an initialized database"));
  }
  auto geometry = BtreePageGeometry::Create(header->page_size(), header->usable_size());
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return OpenTable(database, owner, root_page, *geometry);
}

Result<WritableCursor> WritableCursor::OpenTable(BtreeDatabase& database, MutationPageOwner& owner,
                                                 PageNumber root_page, BtreePageGeometry geometry) {
  return OpenWith(database, owner, root_page, true, geometry, std::nullopt, {});
}

Result<WritableCursor> WritableCursor::OpenIndex(BtreeDatabase& database, MutationPageOwner& owner,
                                                 PageNumber root_page,
                                                 IndexComparisonInfo comparison_info,
                                                 RecordCodecOptions options) {
  const DatabaseHeader* header = owner.pager().header();
  if (header == nullptr) {
    return std::unexpected(Error::Misuse("writable cursor requires an initialized database"));
  }
  auto geometry = BtreePageGeometry::Create(header->page_size(), header->usable_size());
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return OpenIndex(database, owner, root_page, std::move(comparison_info), options, *geometry);
}

Result<WritableCursor> WritableCursor::OpenIndex(BtreeDatabase& database, MutationPageOwner& owner,
                                                 PageNumber root_page,
                                                 IndexComparisonInfo comparison_info,
                                                 RecordCodecOptions options,
                                                 BtreePageGeometry geometry) {
  if (comparison_info.columns().empty()) {
    return std::unexpected(Error::Misuse("writable index cursor requires comparison metadata"));
  }
  return OpenWith(database, owner, root_page, false, geometry, std::move(comparison_info), options);
}

Result<WritableCursor> WritableCursor::OpenWith(BtreeDatabase& database, MutationPageOwner& owner,
                                                PageNumber root_page, bool table,
                                                BtreePageGeometry geometry,
                                                std::optional<IndexComparisonInfo> comparison_info,
                                                RecordCodecOptions options) {
  if (&owner.pager() != &database.pager()) {
    return std::unexpected(Error::Misuse("writable cursor page owner belongs to another database"));
  }
  auto active = owner.CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (root_page.value() == 0U) {
    return std::unexpected(Error::Misuse("writable cursor root page zero is invalid"));
  }
  auto root_slot = LoadRootSlot(owner, root_page, table, geometry);
  if (!root_slot.has_value()) {
    return std::unexpected(std::move(root_slot.error()));
  }
  return WritableCursor{
      database, owner, root_page, table, geometry, *root_slot, std::move(comparison_info), options};
}

Result<std::size_t> WritableCursor::LoadRootSlot(MutationPageOwner& owner, PageNumber root_page,
                                                 bool table, BtreePageGeometry geometry) {
  const bool root_already_owned = owner.Find(root_page).has_value();
  auto root_slot = root_already_owned ? owner.Borrow(root_page) : owner.AcquireRead(root_page);
  if (!root_slot.has_value()) {
    return std::unexpected(std::move(root_slot.error()));
  }
  auto frame = owner.Frame(*root_slot);
  if (!frame.has_value()) {
    if (!root_already_owned) {
      owner.Release(*root_slot);
    }
    return std::unexpected(std::move(frame.error()));
  }
  auto root = BtreePageView::Parse(frame->get().bytes(), root_page, geometry);
  if (!root.has_value()) {
    if (!root_already_owned) {
      owner.Release(*root_slot);
    }
    return std::unexpected(std::move(root.error()));
  }
  if (root->is_table() != table) {
    if (!root_already_owned) {
      owner.Release(*root_slot);
    }
    return std::unexpected(Error::Corruption("writable cursor root has the wrong tree kind"));
  }
  if (!root->is_leaf() && root->cell_count() == 0U && root_page != PageNumber{1}) {
    if (!root_already_owned) {
      owner.Release(*root_slot);
    }
    return std::unexpected(
        Error::Corruption("only page one may contain an empty interior B-tree root"));
  }
  return *root_slot;
}

WritableCursor::WritableCursor(WritableCursor&& other) noexcept
    : CursorState(std::move(static_cast<CursorState&>(other))),
      owner_(std::exchange(other.owner_, nullptr)),
      table_(other.table_),
      bulk_load_(other.bulk_load_),
      geometry_(other.geometry_),
      comparison_info_(std::move(other.comparison_info_)),
      record_options_(other.record_options_),
      frames_(other.frames_),
      frame_count_(std::exchange(other.frame_count_, 0)),
      current_index_(other.current_index_) {}

WritableCursor::~WritableCursor() { Detach(); }

Status WritableCursor::CheckActive() const {
  if (owner_ == nullptr) {
    return std::unexpected(Error::Misuse("writable cursor is moved from"));
  }
  if (state_ == BtreeCursorPhase::Fault) {
    auto tripped = CheckTripped();
    if (!tripped.has_value()) {
      return tripped;
    }
    return std::unexpected(Error::Corruption("writable cursor is faulted"));
  }
  return owner_->CheckActive();
}

Result<TableSeekResult> WritableCursor::SeekTable(std::int64_t rowid) {
  if (!table_) {
    return std::unexpected(Error::Misuse("table seek requires a table B-tree cursor"));
  }
  DiscardSavedPosition();
  return SeekTableImpl(rowid);
}

Result<bool> WritableCursor::SeekTableMode(std::int64_t rowid, BtreeSeekMode mode) {
  auto sought = SeekTable(rowid);
  if (!sought.has_value()) {
    return std::unexpected(std::move(sought.error()));
  }
  if (state_ != BtreeCursorPhase::Valid) {
    return false;
  }
  switch (mode) {
    case BtreeSeekMode::Equal:
      if (sought->exact) {
        return true;
      }
      InvalidatePosition();
      return false;
    case BtreeSeekMode::GreaterOrEqual:
      return sought->comparison >= 0 ? Result<bool>{true} : NextTable();
    case BtreeSeekMode::Greater:
      return sought->comparison > 0 ? Result<bool>{true} : NextTable();
    case BtreeSeekMode::LessOrEqual:
      if (sought->comparison <= 0) {
        return true;
      }
      if (current_index_ > 0U) {
        SetCurrentIndex(current_index_ - 1U);
        frames_[frame_count_ - 1U].child_index = current_index_;
        return true;
      }
      break;
    case BtreeSeekMode::Less:
      if (sought->comparison < 0) {
        return true;
      }
      if (current_index_ > 0U) {
        SetCurrentIndex(current_index_ - 1U);
        frames_[frame_count_ - 1U].child_index = current_index_;
        return true;
      }
      break;
  }
  while (frame_count_ > 1U) {
    auto moved = MoveToParent();
    if (!moved.has_value()) {
      EnterFault();
      return std::unexpected(std::move(moved.error()));
    }
    auto parent = CurrentPage();
    if (!parent.has_value()) {
      EnterFault();
      return std::unexpected(std::move(parent.error()));
    }
    if (current_index_ == 0U) {
      continue;
    }
    auto descended = Descend(current_index_ - 1U, *parent);
    if (!descended.has_value()) {
      EnterFault();
      return std::unexpected(std::move(descended.error()));
    }
    auto rightmost = DescendRightmost();
    if (!rightmost.has_value()) {
      EnterFault();
      return std::unexpected(std::move(rightmost.error()));
    }
    return true;
  }
  InvalidatePosition();
  return false;
}

Result<TableSeekResult> WritableCursor::SeekTableImpl(std::int64_t rowid) {
  auto reset = ResetToRoot();
  if (!reset.has_value()) {
    EnterFault();
    return std::unexpected(std::move(reset.error()));
  }

  bool rightmost = true;
  while (true) {
    auto page = CurrentPage();
    if (!page.has_value()) {
      EnterFault();
      return std::unexpected(std::move(page.error()));
    }

    auto search = page->SearchRowid(rowid);
    if (!search.has_value()) {
      EnterFault();
      return std::unexpected(std::move(search.error()));
    }

    if (!page->is_leaf()) {
      if (search->insertion_index != page->cell_count()) {
        rightmost = false;
      }
      auto descended = Descend(search->insertion_index, *page);
      if (!descended.has_value()) {
        EnterFault();
        return std::unexpected(std::move(descended.error()));
      }
      continue;
    }

    const std::size_t count = page->cell_count();
    if (count == 0U) {
      SetCurrentIndex(0U);
      state_ = BtreeCursorPhase::Invalid;
      return TableSeekResult{
          .insertion_index = 0U,
          .comparison = -1,
          .exact = false,
          .tree_depth = frame_count_,
          .rightmost = rightmost,
      };
    }

    SetCurrentIndex(search->cell_index);
    frames_[frame_count_ - 1U].child_index = current_index_;
    state_ = BtreeCursorPhase::Valid;
    return TableSeekResult{
        .insertion_index = search->insertion_index,
        .comparison = search->comparison,
        .exact = search->comparison == 0,
        .tree_depth = frame_count_,
        .rightmost = rightmost && search->insertion_index == count,
    };
  }
}

Result<bool> WritableCursor::FirstTable() {
  if (!table_) {
    return std::unexpected(Error::Misuse("table first requires a table B-tree cursor"));
  }
  DiscardSavedPosition();
  auto reset = ResetToRoot();
  if (!reset.has_value()) {
    EnterFault();
    return std::unexpected(std::move(reset.error()));
  }
  if (state_ == BtreeCursorPhase::Invalid) {
    return false;
  }
  auto descended = DescendLeftmost();
  if (!descended.has_value()) {
    EnterFault();
    return std::unexpected(std::move(descended.error()));
  }
  return true;
}

Result<bool> WritableCursor::NextTable() {
  if (!table_) {
    return std::unexpected(Error::Misuse("table next requires a table B-tree cursor"));
  }
  auto prepared = PrepareStep(true);
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (prepared->has_value()) {
    return **prepared;
  }
  auto page = CurrentPage();
  if (!page.has_value()) {
    EnterFault();
    return std::unexpected(std::move(page.error()));
  }
  if (!page->is_leaf()) {
    EnterFault();
    return std::unexpected(Error::Corruption("positioned table cursor is not on a leaf page"));
  }
  if (current_index_ + 1U < page->cell_count()) {
    SetCurrentIndex(current_index_ + 1U);
    frames_[frame_count_ - 1U].child_index = current_index_;
    return true;
  }

  while (frame_count_ > 1U) {
    auto moved = MoveToParent();
    if (!moved.has_value()) {
      EnterFault();
      return std::unexpected(std::move(moved.error()));
    }
    auto parent = CurrentPage();
    if (!parent.has_value()) {
      EnterFault();
      return std::unexpected(std::move(parent.error()));
    }
    const std::size_t child_slot = current_index_;
    if (child_slot >= parent->cell_count()) {
      continue;
    }
    auto descended = Descend(child_slot + 1U, *parent);
    if (!descended.has_value()) {
      EnterFault();
      return std::unexpected(std::move(descended.error()));
    }
    auto leftmost = DescendLeftmost();
    if (!leftmost.has_value()) {
      EnterFault();
      return std::unexpected(std::move(leftmost.error()));
    }
    return true;
  }
  InvalidatePosition();
  return false;
}

Result<BtreeCellView> WritableCursor::CurrentTableCell() {
  if (!table_) {
    return std::unexpected(Error::Misuse("current table row requires a table B-tree cursor"));
  }
  auto active = CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (state_ != BtreeCursorPhase::Valid) {
    return std::unexpected(Error::Misuse("current table row requires a valid writable cursor"));
  }
  auto page = CurrentPage();
  if (!page.has_value()) {
    EnterFault();
    return std::unexpected(std::move(page.error()));
  }
  if (!page->is_leaf() || current_index_ >= page->cell_count()) {
    EnterFault();
    return std::unexpected(Error::Corruption("current table row position is invalid"));
  }
  auto cell = page->cell(current_index_);
  if (!cell.has_value()) {
    EnterFault();
    return std::unexpected(std::move(cell.error()));
  }
  if (!cell->rowid().has_value()) {
    EnterFault();
    return std::unexpected(Error::Corruption("current table row has no rowid"));
  }
  return *cell;
}

Result<FileOffset> WritableCursor::CurrentTablePayloadOffset() {
  auto cell = CurrentTableCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  auto frame = owner_->Frame(frames_[frame_count_ - 1U].owner_slot);
  if (!frame.has_value()) {
    return std::unexpected(std::move(frame.error()));
  }
  return PayloadFileOffset(frame->get().page_number(), geometry_, frame->get().bytes(), *cell);
}

Status WritableCursor::ReadTablePayload(ByteOffset offset, MutableByteView destination) {
  auto cell = CurrentTableCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  return ReadPayloadRange(*cell, geometry_, offset, destination);
}

Result<WritableTableRow> WritableCursor::CurrentTableRow(std::vector<std::byte>& scratch) {
  auto cell = CurrentTableCell();
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  auto payload = ReadCellPayload(*cell, scratch);
  if (!payload.has_value()) {
    EnterFault();
    return std::unexpected(std::move(payload.error()));
  }
  const auto rowid = cell->rowid();
  if (!rowid.has_value()) {
    std::terminate();
  }
  return WritableTableRow{
      .rowid = *rowid,
      .payload = *payload,
  };
}

template <typename Compare>
Result<IndexSeekResult> WritableCursor::SeekIndexWith(std::vector<std::byte>& scratch,
                                                      Compare&& compare) {
  if (table_) {
    return std::unexpected(Error::Misuse("index seek requires an index B-tree cursor"));
  }
  auto reset = ResetToRoot();
  if (!reset.has_value()) {
    EnterFault();
    return std::unexpected(std::move(reset.error()));
  }

  while (true) {
    auto page = CurrentPage();
    if (!page.has_value()) {
      EnterFault();
      return std::unexpected(std::move(page.error()));
    }

    auto search =
        SearchIndexCells(page->cell_count(), [&](std::size_t index) -> Result<std::weak_ordering> {
          SetCurrentIndex(index);
          auto cell = page->cell(index);
          if (!cell.has_value()) {
            return std::unexpected(std::move(cell.error()));
          }
          auto encoded = ReadCellPayload(*cell, scratch);
          InvalidateOverflowPages();
          if (!encoded.has_value()) {
            return std::unexpected(std::move(encoded.error()));
          }
          auto record = RecordView::Parse(*encoded, record_options_);
          if (!record.has_value()) {
            return std::unexpected(std::move(record.error()));
          }
          return compare(*record);
        });
    if (!search.has_value()) {
      EnterFault();
      return std::unexpected(std::move(search.error()));
    }

    if (!page->is_leaf() && search->comparison != 0) {
      auto descended = Descend(search->insertion_index, *page);
      if (!descended.has_value()) {
        EnterFault();
        return std::unexpected(std::move(descended.error()));
      }
      continue;
    }

    const std::size_t count = page->cell_count();
    if (count == 0U) {
      SetCurrentIndex(0U);
      state_ = BtreeCursorPhase::Invalid;
      return IndexSeekResult{
          .insertion_index = 0U,
          .comparison = -1,
          .exact = false,
          .tree_depth = frame_count_,
      };
    }
    SetCurrentIndex(search->cell_index);
    frames_[frame_count_ - 1U].child_index = current_index_;
    state_ = BtreeCursorPhase::Valid;
    return IndexSeekResult{
        .insertion_index = search->insertion_index,
        .comparison = search->comparison,
        .exact = search->comparison == 0,
        .tree_depth = frame_count_,
    };
  }
}

Result<IndexSeekResult> WritableCursor::SeekIndex(std::span<const SqlValue> key,
                                                  std::vector<std::byte>& scratch) {
  if (table_) {
    return std::unexpected(Error::Misuse("index seek requires an index B-tree cursor"));
  }
  DiscardSavedPosition();
  const auto columns = IndexColumns();
  if (key.empty() || key.size() > columns.size()) {
    return std::unexpected(Error::Misuse("index seek key does not match its comparison metadata"));
  }
  auto reset = ResetToRoot();
  if (!reset.has_value()) {
    EnterFault();
    return std::unexpected(std::move(reset.error()));
  }
  const auto has_default_null_placement = [](const IndexColumnOrder& col) noexcept {
    return col.null_placement() == (col.direction() == IndexSortDirection::Descending
                                        ? IndexNullPlacement::Last
                                        : IndexNullPlacement::First);
  };
  const bool fast_int_key = key.size() == 1U && key[0].type() == SqlValueType::Integer &&
                            has_default_null_placement(columns[0]) &&
                            (columns[0].direction() == IndexSortDirection::Ascending ||
                             columns[0].direction() == IndexSortDirection::Descending);
  const bool fast_two_int_key = key.size() == 2U && key[0].type() == SqlValueType::Integer &&
                                key[1].type() == SqlValueType::Integer &&
                                has_default_null_placement(columns[0]) &&
                                has_default_null_placement(columns[1]) &&
                                (columns[0].direction() == IndexSortDirection::Ascending ||
                                 columns[0].direction() == IndexSortDirection::Descending) &&
                                (columns[1].direction() == IndexSortDirection::Ascending ||
                                 columns[1].direction() == IndexSortDirection::Descending);
  const bool fast_text_key =
      (key.size() == 1U || (key.size() == 2U && key[1].type() == SqlValueType::Integer &&
                            has_default_null_placement(columns[1]) &&
                            (columns[1].direction() == IndexSortDirection::Ascending ||
                             columns[1].direction() == IndexSortDirection::Descending))) &&
      key[0].type() == SqlValueType::Text && &columns[0].collation() == &BinaryCollation() &&
      has_default_null_placement(columns[0]) &&
      (columns[0].direction() == IndexSortDirection::Ascending ||
       columns[0].direction() == IndexSortDirection::Descending);
  const auto target_text_opt = fast_text_key ? key[0].text_value() : std::optional<Utf8View>{};
  const std::string_view target_text =
      target_text_opt.has_value() ? target_text_opt->bytes() : std::string_view{};
  const std::int64_t target_int =
      (fast_int_key || fast_two_int_key) ? key[0].integer_value().value_or(0) : 0;
  const std::int64_t target_int1 = (fast_two_int_key || (fast_text_key && key.size() == 2U))
                                       ? key[1].integer_value().value_or(0)
                                       : 0;
  const bool descending = (fast_int_key || fast_two_int_key || fast_text_key) &&
                          columns[0].direction() == IndexSortDirection::Descending;
  const bool descending1 = (fast_two_int_key || (fast_text_key && key.size() == 2U)) &&
                           columns[1].direction() == IndexSortDirection::Descending;
  const bool allow_const_ints = record_options_.schema_format >= DatabaseSchemaFormat::Four;
  while (true) {
    auto page = CurrentPage();
    if (!page.has_value()) {
      EnterFault();
      return std::unexpected(std::move(page.error()));
    }
    BtreePageSearchResult found_pos{};
    const bool fast_hit = (fast_int_key && page->TrySearchIndexInt64(
                                               IndexInt64ProbeOptions{
                                                   .target = target_int,
                                                   .prefix_bias = 0,
                                                   .descending = descending,
                                                   .allow_const_ints = allow_const_ints,
                                               },
                                               found_pos)) ||
                          (fast_two_int_key && page->TrySearchIndexTwoInt64(
                                                   IndexTwoInt64ProbeOptions{
                                                       .target0 = target_int,
                                                       .target1 = target_int1,
                                                       .descending0 = descending,
                                                       .descending1 = descending1,
                                                       .allow_const_ints = allow_const_ints,
                                                   },
                                                   found_pos)) ||
                          (fast_text_key && page->TrySearchIndexTextBinary(
                                                IndexTextProbeOptions{
                                                    .target = target_text,
                                                    .prefix_bias = 0,
                                                    .descending = descending,
                                                    .allow_const_ints = allow_const_ints,
                                                    .has_second_int64 = key.size() == 2U,
                                                    .target1 = target_int1,
                                                    .descending1 = descending1,
                                                },
                                                found_pos));
    if (!fast_hit) {
      auto search = SearchIndexCells(
          page->cell_count(), [&](std::size_t index) -> Result<std::weak_ordering> {
            ByteView local_payload{};
            if (page->TryDecodeIndexLocalCell(index, local_payload)) {
              auto comparison = CompareEncodedIndexRecord(
                  local_payload, key, columns, EqualPrefixResult::Equivalent, record_options_);
              if (!comparison.has_value()) {
                return std::unexpected(std::move(comparison.error()));
              }
              return comparison->ordering;
            }
            SetCurrentIndex(index);
            auto cell = page->cell(index);
            if (!cell.has_value()) {
              return std::unexpected(std::move(cell.error()));
            }
            auto encoded = ReadCellPayload(*cell, scratch);
            InvalidateOverflowPages();
            if (!encoded.has_value()) {
              return std::unexpected(std::move(encoded.error()));
            }
            auto record = RecordView::Parse(*encoded, record_options_);
            if (!record.has_value()) {
              return std::unexpected(std::move(record.error()));
            }
            auto comparison = CompareIndexRecord(*record, key, columns);
            if (!comparison.has_value()) {
              return std::unexpected(std::move(comparison.error()));
            }
            return comparison->ordering;
          });
      if (!search.has_value()) {
        EnterFault();
        return std::unexpected(std::move(search.error()));
      }
      found_pos = *search;
    }
    if (!page->is_leaf() && found_pos.comparison != 0) {
      auto descended = Descend(found_pos.insertion_index, *page);
      if (!descended.has_value()) {
        EnterFault();
        return std::unexpected(std::move(descended.error()));
      }
      continue;
    }
    const std::size_t count = page->cell_count();
    if (count == 0U) {
      SetCurrentIndex(0U);
      state_ = BtreeCursorPhase::Invalid;
      return IndexSeekResult{
          .insertion_index = 0U,
          .comparison = -1,
          .exact = false,
          .tree_depth = frame_count_,
      };
    }
    SetCurrentIndex(found_pos.cell_index);
    frames_[frame_count_ - 1U].child_index = current_index_;
    state_ = BtreeCursorPhase::Valid;
    return IndexSeekResult{
        .insertion_index = found_pos.insertion_index,
        .comparison = found_pos.comparison,
        .exact = found_pos.comparison == 0,
        .tree_depth = frame_count_,
    };
  }
}

Result<IndexSeekResult> WritableCursor::SeekIndexRecord(const RecordView& key,
                                                        std::vector<std::byte>& scratch) {
  if (table_) {
    return std::unexpected(Error::Misuse("index seek requires an index B-tree cursor"));
  }
  DiscardSavedPosition();
  const auto columns = IndexColumns();
  if (columns.empty() || key.field_count() < columns.size()) {
    return std::unexpected(
        Error::Misuse("encoded index seek record does not contain its complete comparison key"));
  }
  constexpr std::size_t kStackKeyLimit = 16;
  if (columns.size() <= kStackKeyLimit) {
    std::array<RecordFieldView, kStackKeyLimit> key_fields{};
    RecordCursor cursor = key.cursor();
    std::size_t unpacked = 0U;
    for (; unpacked < columns.size(); ++unpacked) {
      const auto field = cursor.Next();
      if (!field.has_value()) {
        break;
      }
      key_fields[unpacked] = *field;
    }
    if (unpacked == columns.size()) {
      const std::span<const RecordFieldView> key_span{key_fields.data(), unpacked};
      return SeekIndexWith(scratch, [&](const RecordView& record) -> Result<std::weak_ordering> {
        auto comparison = CompareIndexRecord(record, key_span, columns);
        if (!comparison.has_value()) {
          return std::unexpected(std::move(comparison.error()));
        }
        return comparison->ordering;
      });
    }
  }
  return SeekIndexWith(scratch, [&](const RecordView& record) {
    return CompareRecordPrefixes(record, key, columns);
  });
}

Result<BtreePageView> WritableCursor::CurrentPage() const {
  auto active = CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  return CurrentPathPage();
}

Result<BtreePageView> WritableCursor::CurrentPathPage() const {
  if (frame_count_ == 0U) {
    return std::unexpected(Error::Misuse("writable cursor has no page"));
  }
  auto frame = owner_->Frame(frames_[frame_count_ - 1U].owner_slot);
  if (!frame.has_value()) {
    return std::unexpected(std::move(frame.error()));
  }
  return BtreePageView::Parse(frame->get().bytes(), frame->get().page_number(), geometry_);
}

Status WritableCursor::PromoteCurrent() {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (frame_count_ == 0U) {
    return std::unexpected(Error::Misuse("writable cursor has no current page"));
  }
  auto promoted = owner_->Promote(frames_[frame_count_ - 1U].owner_slot);
  if (!promoted.has_value()) {
    EnterFault();
    return promoted;
  }
  return {};
}

Status WritableCursor::Balance(MutableBtreePage page, BtreeWriteWorkspace& workspace,
                               PageNumber* quick_rightmost_leaf_out) {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (frame_count_ == 0U || page.owner_ != owner_ ||
      page.owner_slot_ != frames_[frame_count_ - 1U].owner_slot ||
      page.geometry_.page_size() != geometry_.page_size() ||
      page.geometry_.usable_size() != geometry_.usable_size() || page.is_table() != table_) {
    return std::unexpected(Error::Misuse("balanced page does not match the writable cursor"));
  }
  auto current_frame = owner_->Frame(page.owner_slot_);
  if (!current_frame.has_value()) {
    return std::unexpected(std::move(current_frame.error()));
  }
  if (current_frame->get().page_number() != page.page_number_ ||
      !owner_->IsWritable(page.owner_slot_)) {
    return std::unexpected(Error::Misuse("balanced page is not the cursor's writable page"));
  }

  std::size_t overflow_slot = 0U;
  std::optional<MutableBtreePage> current;
  current.emplace(std::move(page));
  bool quick_called = false;
  bool deeper_called = false;
  const std::uint64_t checkpoint = owner_->operation_checkpoint();
  const auto fail = [this, &current, checkpoint](Error error) -> Status {
    if (current.has_value()) {
      current->ClearStagedCells();
    }
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    EnterFault();
    return std::unexpected(std::move(error));
  };

  while (true) {
    if (!current.has_value()) {
      return fail(Error::Internal("writable cursor balance lost its current page"));
    }
    if (current->staged_count_ == 0U &&
        current->free_bytes_ * 3U <= geometry_.usable_size().value() * 2U) {
      break;
    }

    if (frame_count_ == 1U) {
      if (current->staged_count_ == 0U) {
        break;
      }
      if (deeper_called) {
        return fail(Error::Corruption("writable cursor deepened its root more than once"));
      }
      auto child = MutableBtreePage::BalanceDeeper(*current);
      if (!child.has_value()) {
        return fail(std::move(child.error()));
      }
      deeper_called = true;
      frames_[0].child_index = 0U;
      frames_[1] = Frame{
          .owner_slot = child->owner_slot_,
          .child_index = 0U,
      };
      frame_count_ = 2U;
      SetCurrentIndex(0U);
      current.reset();
      current.emplace(std::move(*child));
      continue;
    }

    const std::size_t parent_frame_index = frame_count_ - 2U;
    const std::size_t parent_slot = frames_[parent_frame_index].owner_slot;
    const std::size_t child_index = frames_[parent_frame_index].child_index;
    auto promoted = owner_->Promote(parent_slot);
    if (!promoted.has_value()) {
      return fail(std::move(promoted.error()));
    }
    auto opened_parent = MutableBtreePage::Open(*owner_, parent_slot, geometry_);
    if (!opened_parent.has_value()) {
      return fail(std::move(opened_parent.error()));
    }
    MutableBtreePage parent = std::move(*opened_parent);

    const std::optional<StagedCell>& first_staged = current->staged_cells_[0];
    const bool quick = current->type_ == BtreePageType::LeafTable && current->staged_count_ == 1U &&
                       first_staged.has_value() && first_staged->index == current->cell_count_ &&
                       parent.page_number_ != PageNumber{1} && parent.staged_count_ == 0U &&
                       parent.cell_count_ == child_index;
    Status balanced;
    bool used_parent_overflow = false;
    if (quick) {
      if (quick_called) {
        parent.ClearStagedCells();
        return fail(Error::Corruption("writable cursor used quick balance more than once"));
      }
      quick_called = true;
      balanced = MutableBtreePage::BalanceQuick(parent, *current, workspace);
      if (balanced.has_value() && quick_rightmost_leaf_out != nullptr) {
        if (const auto pframe = owner_->Frame(parent.owner_slot_); pframe.has_value()) {
          const ByteView pb = pframe->get().bytes();
          const std::size_t phdr = parent.page_number_ == PageNumber{1} ? 100U : 0U;
          if (pb.size() >= phdr + 12U) {
            *quick_rightmost_leaf_out =
                PageNumber{LoadBigEndian<std::uint32_t>(pb.subspan(phdr + 8U, 4U).first<4U>())};
          }
        }
      }
    } else {
      auto next_parent_overflow =
          workspace.AcquireBalanceParentOverflow(overflow_slot, geometry_.page_size());
      if (!next_parent_overflow.has_value()) {
        parent.ClearStagedCells();
        return fail(std::move(next_parent_overflow.error()));
      }
      used_parent_overflow = true;
      balanced =
          MutableBtreePage::BalanceNonroot(parent, *current, child_index, *next_parent_overflow,
                                           workspace, frame_count_ == 2U, bulk_load_);
    }
    if (!balanced.has_value()) {
      parent.ClearStagedCells();
      return fail(std::move(balanced.error()));
    }

    current->ClearStagedCells();
    current.reset();
    owner_->Release(frames_[frame_count_ - 1U].owner_slot);
    --frame_count_;
    SetCurrentIndex(frames_[frame_count_ - 1U].child_index);
    current.emplace(std::move(parent));

    if (used_parent_overflow) {
      overflow_slot ^= 1U;
    }
  }

  current->ClearStagedCells();
  SetCurrentIndex(0U);
  state_ = BtreeCursorPhase::Invalid;
  return {};
}

Status WritableCursor::InsertTable(std::int64_t rowid, ByteView payload, BtreeInsertMode mode,
                                   BtreeWriteWorkspace& workspace, PageNumber* rightmost_leaf_out) {
  if (!table_) {
    return std::unexpected(Error::Misuse("table insertion requires a table B-tree cursor"));
  }
  auto peers = SavePeers();
  if (!peers.has_value()) {
    return peers;
  }
  auto seek = SeekTable(rowid);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  if (seek->exact && mode == BtreeInsertMode::InsertOnly) {
    return std::unexpected(Error::Constraint("table rowid already exists"));
  }

  auto promoted = PromoteCurrent();
  if (!promoted.has_value()) {
    return promoted;
  }
  auto opened = MutableBtreePage::Open(*owner_, current_owner_slot(), geometry_);
  if (!opened.has_value()) {
    EnterFault();
    return std::unexpected(std::move(opened.error()));
  }
  MutableBtreePage page = std::move(*opened);
  const std::uint64_t checkpoint = owner_->operation_checkpoint();
  const auto fail = [this, &page, checkpoint](Error error) -> Status {
    page.ClearStagedCells();
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    EnterFault();
    return std::unexpected(std::move(error));
  };

  if (seek->exact) {
    auto view = CurrentPage();
    if (!view.has_value()) {
      return fail(std::move(view.error()));
    }
    auto old_cell = view->cell(seek->insertion_index);
    if (!old_cell.has_value()) {
      return fail(std::move(old_cell.error()));
    }
    if (old_cell->payload_size().value() == payload.size()) {
      auto overwritten = page.OverwritePayload(seek->insertion_index, payload, workspace);
      if (!overwritten.has_value()) {
        return fail(std::move(overwritten.error()));
      }
      SetCurrentIndex(0U);
      state_ = BtreeCursorPhase::Invalid;
      return {};
    }
  }

  auto formatted = FillTableLeafCell(*owner_, geometry_, workspace, rowid, payload);
  if (!formatted.has_value()) {
    return fail(std::move(formatted.error()));
  }
  const PageNumber leaf_page = page.page_number_;
  const bool can_cache_rightmost =
      rightmost_leaf_out != nullptr && seek->rightmost && !seek->exact &&
      formatted->bytes.size() + 2U <= page.free_bytes_ && page.staged_count_ == 0U;
  PageNumber quick_leaf{};
  auto inserted = InsertFormattedCell(
      std::move(page), seek->insertion_index, seek->exact, formatted->bytes, std::nullopt,
      workspace,
      (rightmost_leaf_out != nullptr && seek->rightmost && !seek->exact) ? &quick_leaf : nullptr);
  if (inserted.has_value() && rightmost_leaf_out != nullptr && seek->rightmost && !seek->exact) {
    if (can_cache_rightmost) {
      *rightmost_leaf_out = leaf_page;
    } else if (quick_leaf.value() != 0U) {
      *rightmost_leaf_out = quick_leaf;
    }
  }
  return inserted;
}

Status WritableCursor::ReplaceCurrentTable(ByteView payload, BtreeWriteWorkspace& workspace,
                                           bool reseek_after) {
  if (!table_) {
    return std::unexpected(
        Error::Misuse("current table replacement requires a table B-tree cursor"));
  }
  auto peers = SavePeers();
  if (!peers.has_value()) {
    return peers;
  }
  auto current_page = CurrentPage();
  if (!current_page.has_value()) {
    EnterFault();
    return std::unexpected(std::move(current_page.error()));
  }
  if (state_ != BtreeCursorPhase::Valid || !current_page->is_leaf() ||
      current_index_ >= current_page->cell_count()) {
    return std::unexpected(Error::Misuse("current table replacement requires a valid row"));
  }
  auto current_cell = current_page->cell(current_index_);
  if (!current_cell.has_value()) {
    EnterFault();
    return std::unexpected(std::move(current_cell.error()));
  }
  if (!current_cell->rowid().has_value()) {
    EnterFault();
    return std::unexpected(Error::Corruption("current table replacement row has no rowid"));
  }
  const std::int64_t rowid = *current_cell->rowid();
  const std::size_t index = current_index_;
  const std::size_t old_payload_size = current_cell->payload_size().value();

  auto promoted = PromoteCurrent();
  if (!promoted.has_value()) {
    return promoted;
  }
  auto opened = MutableBtreePage::Open(*owner_, current_owner_slot(), geometry_);
  if (!opened.has_value()) {
    EnterFault();
    return std::unexpected(std::move(opened.error()));
  }
  MutableBtreePage page = std::move(*opened);
  const std::uint64_t checkpoint = owner_->operation_checkpoint();
  const auto fail = [this, &page, checkpoint](Error error) -> Status {
    page.ClearStagedCells();
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    EnterFault();
    return std::unexpected(std::move(error));
  };

  if (old_payload_size == payload.size()) {
    auto overwritten = page.OverwritePayload(index, payload, workspace);
    if (!overwritten.has_value()) {
      return fail(std::move(overwritten.error()));
    }
    return {};
  }

  auto formatted = FillTableLeafCell(*owner_, geometry_, workspace, rowid, payload);
  if (!formatted.has_value()) {
    return fail(std::move(formatted.error()));
  }
  auto inserted =
      InsertFormattedCell(std::move(page), index, true, formatted->bytes, std::nullopt, workspace);
  if (!inserted.has_value()) {
    return inserted;
  }
  if (!reseek_after) {
    return {};
  }
  auto sought = SeekTable(rowid);
  if (!sought.has_value()) {
    owner_->MarkRollbackRequiredAfter(sought.error().code(), checkpoint);
    return std::unexpected(std::move(sought.error()));
  }
  if (!sought->exact) {
    Error error = Error::Corruption("replaced table rowid is missing");
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    EnterFault();
    return std::unexpected(std::move(error));
  }
  return {};
}

Status WritableCursor::InsertIndex(ByteView record, std::span<const SqlValue> key,
                                   BtreeInsertMode mode, std::vector<std::byte>& seek_scratch,
                                   BtreeWriteWorkspace& workspace, bool verified_encoding) {
  if (table_) {
    return std::unexpected(Error::Misuse("index insertion requires an index B-tree cursor"));
  }
  const auto columns = IndexColumns();
  if (key.empty() || key.size() != columns.size()) {
    return std::unexpected(Error::Misuse("index insertion requires a complete comparison key"));
  }
  if (!verified_encoding) {
    auto record_view = RecordView::Parse(record, record_options_);
    if (!record_view.has_value()) {
      return std::unexpected(std::move(record_view.error()));
    }
    if (record_view->field_count() != key.size()) {
      return std::unexpected(
          Error::Misuse("index record field count does not match its complete key"));
    }
    auto stored_comparison = CompareIndexRecord(*record_view, key, columns);
    if (!stored_comparison.has_value()) {
      return std::unexpected(std::move(stored_comparison.error()));
    }
    if (stored_comparison->ordering != std::weak_ordering::equivalent) {
      return std::unexpected(Error::Misuse("index record does not match its comparison key"));
    }
  }

  auto peers = SavePeers();
  if (!peers.has_value()) {
    return peers;
  }
  auto seek = SeekIndex(key, seek_scratch);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  return InsertIndexAt(record, *seek, mode, workspace);
}

Result<bool> WritableCursor::InsertIndexRecord(ByteView record, BtreeInsertMode mode,
                                               std::vector<std::byte>& seek_scratch,
                                               BtreeWriteWorkspace& workspace) {
  if (table_) {
    return std::unexpected(
        Error::Misuse("encoded index insertion requires an index B-tree cursor"));
  }
  if (!comparison_info_.has_value() || comparison_info_->columns().empty()) {
    return std::unexpected(Error::Misuse("encoded index insertion requires comparison metadata"));
  }
  const IndexComparisonInfo& info = *comparison_info_;
  const auto columns = info.columns();
  auto record_view = RecordView::Parse(record, record_options_);
  if (!record_view.has_value()) {
    return std::unexpected(std::move(record_view.error()));
  }
  if (record_view->field_count() < columns.size()) {
    return std::unexpected(
        Error::Misuse("encoded index record has fewer fields than its comparison key"));
  }
  if (std::min(record_view->field_count(), info.key_field_count() + 1U) > info.all_field_count()) {
    return std::unexpected(
        Error::Misuse("encoded index record exceeds its native restore metadata"));
  }
  if (mode != BtreeInsertMode::KeepExisting) {
    auto peers = SavePeers();
    if (!peers.has_value()) {
      return std::unexpected(std::move(peers.error()));
    }
  }
  auto seek = SeekIndexRecord(*record_view, seek_scratch);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  if (mode == BtreeInsertMode::KeepExisting) {
    if (seek->exact) {
      return false;
    }
    auto peers = SavePeers();
    if (!peers.has_value()) {
      return std::unexpected(std::move(peers.error()));
    }
  }
  auto inserted = InsertIndexAt(
      record, *seek, mode == BtreeInsertMode::KeepExisting ? BtreeInsertMode::InsertOnly : mode,
      workspace);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return !seek->exact;
}

Status WritableCursor::BeginIndexAppend() {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (table_ || bulk_load_ || frame_count_ != 1U) {
    return std::unexpected(Error::Misuse("index append requires a new index cursor"));
  }
  auto page = CurrentPage();
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  if (!page->is_leaf() || page->cell_count() != 0U) {
    return std::unexpected(Error::Misuse("index append requires an empty root"));
  }
  bulk_load_ = true;
  return {};
}

Result<bool> WritableCursor::TryFastAppendIndexLeaf(ByteView record) {
  if (owner_ == nullptr || table_ || !bulk_load_ || state_ != BtreeCursorPhase::Valid ||
      frame_count_ == 0U || multiple()) {
    return false;
  }
  if (record.size() > geometry_.maximum_index_local_payload().value()) {
    return false;
  }
  const std::size_t slot = frames_[frame_count_ - 1U].owner_slot;
  auto frame = owner_->Frame(slot);
  if (!frame.has_value()) {
    return false;
  }
  const PageNumber page_number = frame->get().page_number();
  const ByteView ro_bytes = frame->get().bytes();
  const std::size_t hdr = page_number == PageNumber{1} ? 100U : 0U;
  const std::size_t usable_size = geometry_.usable_size().value();
  if (ro_bytes.size() < usable_size || hdr + 8U > usable_size ||
      ro_bytes[hdr] != std::byte{static_cast<std::uint8_t>(BtreePageType::LeafIndex)}) {
    return false;
  }
  if (Load16(ro_bytes, hdr + 1U) != 0U) {
    return false;
  }
  const std::size_t cell_count = Load16(ro_bytes, hdr + 3U);
  std::size_t content_offset = Load16(ro_bytes, hdr + 5U);
  if (content_offset == 0U && usable_size == 65536U) {
    content_offset = 65536U;
  }
  const std::size_t pointer_end = hdr + 8U + (cell_count * 2U);
  if (content_offset < pointer_end || content_offset > usable_size) {
    return false;
  }
  const std::size_t varint_len =
      record.size() < 0x80U ? 1U : SqliteVarintLength(record.size()).value();
  const std::size_t unpadded = varint_len + record.size();
  const std::size_t cell_size = unpadded < 4U ? 4U : unpadded;
  if (cell_size + 2U > content_offset - pointer_end) {
    return false;
  }

  const std::uint64_t checkpoint = owner_->mutation_sequence();
  MutableByteView writable = owner_->TryBorrowFastWritable(slot);
  const bool fast_borrowed = !writable.empty();
  if (!fast_borrowed) {
    auto promoted = owner_->Promote(slot);
    if (!promoted.has_value()) {
      return std::unexpected(std::move(promoted.error()));
    }
    auto mutable_res = owner_->MutableBytes(slot);
    if (!mutable_res.has_value()) {
      owner_->MarkRollbackRequiredAfter(mutable_res.error().code(), checkpoint);
      EnterFault();
      return std::unexpected(std::move(mutable_res.error()));
    }
    writable = *mutable_res;
  }
  const std::size_t new_offset = content_offset - cell_size;
  std::byte* const dst = writable.data();
  if (record.size() < 0x80U) {
    dst[new_offset] = static_cast<std::byte>(record.size());
  } else {
    const auto encoded =
        EncodeSqliteVarint(record.size(), writable.subspan(new_offset, varint_len));
    if (!encoded.has_value()) {
      owner_->MarkRollbackRequiredAfter(ErrorCode::Misuse, checkpoint);
      EnterFault();
      return std::unexpected(Error::Misuse("index payload size cannot be encoded"));
    }
  }
  if (!record.empty()) {
    std::memcpy(dst + new_offset + varint_len, record.data(), record.size());
  }
  if (unpadded < cell_size) {
    std::memset(dst + new_offset + unpadded, 0, cell_size - unpadded);
  }
  Store16(writable, BigEndian16{.offset = pointer_end, .value = new_offset});
  Store16(writable, BigEndian16{.offset = hdr + 3U, .value = cell_count + 1U});
  Store16(writable, BigEndian16{.offset = hdr + 5U, .value = new_offset});
  owner_->NoteMutation();
  SetCurrentIndex(cell_count);
  frames_[frame_count_ - 1U].child_index = cell_count;

  if (!fast_borrowed) {
    auto demoted = owner_->DemoteSlot({.slot = slot, .mutation_checkpoint = checkpoint});
    if (!demoted.has_value()) {
      EnterFault();
      return std::unexpected(std::move(demoted.error()));
    }
  }
  return true;
}

Status WritableCursor::AppendIndexRecord(const RecordView& record, BtreeWriteWorkspace& workspace) {
  constexpr int kAppendSeekResult = -1;
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (table_ || !bulk_load_) {
    return std::unexpected(Error::Misuse("index append cursor is not initialized"));
  }
  auto peers = SavePeers();
  if (!peers.has_value()) {
    return peers;
  }
  if (state_ != BtreeCursorPhase::Valid) {
    DiscardSavedPosition();
    auto reset = ResetToRoot();
    if (!reset.has_value()) {
      EnterFault();
      return reset;
    }
    auto root = CurrentPage();
    if (!root.has_value()) {
      EnterFault();
      return std::unexpected(std::move(root.error()));
    }
    if (!root->is_leaf() || root->cell_count() != 0U) {
      auto last = DescendRightmost();
      if (!last.has_value()) {
        EnterFault();
        return last;
      }
    }
  }
  auto page = CurrentPage();
  if (!page.has_value()) {
    EnterFault();
    return std::unexpected(std::move(page.error()));
  }
  if (!page->is_leaf()) {
    EnterFault();
    return std::unexpected(Error::Corruption("index append did not reach a leaf"));
  }
  return InsertIndexAt(record.encoded(),
                       IndexSeekResult{.insertion_index = page->cell_count(),
                                       .comparison = kAppendSeekResult,
                                       .exact = false,
                                       .tree_depth = frame_count_},
                       BtreeInsertMode::InsertOnly, workspace);
}

Status WritableCursor::InsertIndexAt(ByteView record, const IndexSeekResult& seek,
                                     BtreeInsertMode mode, BtreeWriteWorkspace& workspace) {
  if (seek.exact && mode == BtreeInsertMode::InsertOnly) {
    return std::unexpected(Error::Constraint("index key already exists"));
  }

  auto promoted = PromoteCurrent();
  if (!promoted.has_value()) {
    return promoted;
  }
  auto opened = MutableBtreePage::Open(*owner_, current_owner_slot(), geometry_);
  if (!opened.has_value()) {
    EnterFault();
    return std::unexpected(std::move(opened.error()));
  }
  MutableBtreePage page = std::move(*opened);
  const std::uint64_t checkpoint = owner_->operation_checkpoint();
  const auto fail = [this, &page, checkpoint](Error error) -> Status {
    page.ClearStagedCells();
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    EnterFault();
    return std::unexpected(std::move(error));
  };

  std::optional<PageNumber> left_child;
  if (seek.exact) {
    auto view = CurrentPage();
    if (!view.has_value()) {
      return fail(std::move(view.error()));
    }
    auto old_cell = view->cell(seek.insertion_index);
    if (!old_cell.has_value()) {
      return fail(std::move(old_cell.error()));
    }
    left_child = old_cell->left_child();
    if (old_cell->payload_size().value() == record.size()) {
      auto overwritten = page.OverwritePayload(seek.insertion_index, record, workspace);
      if (!overwritten.has_value()) {
        return fail(std::move(overwritten.error()));
      }
      SetCurrentIndex(0U);
      state_ = BtreeCursorPhase::Invalid;
      return {};
    }
  } else if (!page.is_leaf()) {
    return fail(Error::Corruption("new index entry did not resolve to a leaf page"));
  }

  auto formatted = FillIndexCell(*owner_, geometry_, workspace, record, page.type_, left_child);
  if (!formatted.has_value()) {
    return fail(std::move(formatted.error()));
  }
  return InsertFormattedCell(std::move(page), seek.insertion_index, seek.exact, formatted->bytes,
                             left_child, workspace);
}

Status WritableCursor::DeleteTable(std::int64_t rowid, BtreeWriteWorkspace& workspace) {
  if (!table_) {
    return std::unexpected(Error::Misuse("table deletion requires a table B-tree cursor"));
  }
  auto seek = SeekTable(rowid);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  if (!seek->exact) {
    return std::unexpected(Error::NotFound("table rowid does not exist"));
  }
  auto peers = SavePeers();
  if (!peers.has_value()) {
    return peers;
  }

  auto promoted = PromoteCurrent();
  if (!promoted.has_value()) {
    return promoted;
  }
  auto opened = MutableBtreePage::Open(*owner_, current_owner_slot(), geometry_);
  if (!opened.has_value()) {
    EnterFault();
    return std::unexpected(std::move(opened.error()));
  }
  MutableBtreePage page = std::move(*opened);
  const std::uint64_t checkpoint = owner_->operation_checkpoint();
  const auto fail = [this, &page, checkpoint](Error error) -> Status {
    page.ClearStagedCells();
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    EnterFault();
    return std::unexpected(std::move(error));
  };

  auto view = CurrentPage();
  if (!view.has_value()) {
    return fail(std::move(view.error()));
  }
  auto cell = view->cell(seek->insertion_index);
  if (!cell.has_value()) {
    return fail(std::move(cell.error()));
  }
  auto cleared = ClearCellOverflow(*owner_, geometry_, *cell);
  if (!cleared.has_value()) {
    return fail(std::move(cleared.error()));
  }
  auto dropped = page.DropCell(seek->insertion_index);
  if (!dropped.has_value()) {
    return fail(std::move(dropped.error()));
  }
  return Balance(std::move(page), workspace);
}

Result<bool> WritableCursor::DeleteCurrentTableAndNext(BtreeWriteWorkspace& workspace) {
  if (!table_) {
    return std::unexpected(Error::Misuse("current table deletion requires a table B-tree cursor"));
  }
  auto current_page = CurrentPage();
  if (!current_page.has_value()) {
    EnterFault();
    return std::unexpected(std::move(current_page.error()));
  }
  if (state_ != BtreeCursorPhase::Valid || !current_page->is_leaf() ||
      current_index_ >= current_page->cell_count()) {
    return std::unexpected(Error::Misuse("current table deletion requires a valid row"));
  }
  auto current_cell = current_page->cell(current_index_);
  if (!current_cell.has_value()) {
    EnterFault();
    return std::unexpected(std::move(current_cell.error()));
  }
  if (!current_cell->rowid().has_value()) {
    EnterFault();
    return std::unexpected(Error::Corruption("current table deletion row has no rowid"));
  }
  const std::int64_t deleted_rowid = *current_cell->rowid();
  auto peers = SavePeers();
  if (!peers.has_value()) {
    return std::unexpected(std::move(peers.error()));
  }

  auto promoted = PromoteCurrent();
  if (!promoted.has_value()) {
    return std::unexpected(std::move(promoted.error()));
  }
  auto opened = MutableBtreePage::Open(*owner_, current_owner_slot(), geometry_);
  if (!opened.has_value()) {
    EnterFault();
    return std::unexpected(std::move(opened.error()));
  }
  MutableBtreePage page = std::move(*opened);
  const std::uint64_t checkpoint = owner_->operation_checkpoint();
  const auto fail = [this, &page, checkpoint](Error error) -> Result<bool> {
    page.ClearStagedCells();
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    EnterFault();
    return std::unexpected(std::move(error));
  };

  auto view = CurrentPage();
  if (!view.has_value()) {
    return fail(std::move(view.error()));
  }
  auto cell = view->cell(current_index_);
  if (!cell.has_value()) {
    return fail(std::move(cell.error()));
  }
  auto cleared = ClearCellOverflow(*owner_, geometry_, *cell);
  if (!cleared.has_value()) {
    return fail(std::move(cleared.error()));
  }
  auto dropped = page.DropCell(current_index_);
  if (!dropped.has_value()) {
    return fail(std::move(dropped.error()));
  }
  auto balanced = Balance(std::move(page), workspace);
  if (!balanced.has_value()) {
    return std::unexpected(std::move(balanced.error()));
  }

  auto sought = SeekTable(deleted_rowid);
  if (!sought.has_value()) {
    return std::unexpected(std::move(sought.error()));
  }
  if (sought->exact) {
    EnterFault();
    return std::unexpected(Error::Corruption("deleted table rowid remains present"));
  }
  if (state_ == BtreeCursorPhase::Invalid) {
    return false;
  }
  if (sought->comparison > 0) {
    return true;
  }
  return NextTable();
}

Status WritableCursor::DeleteIndex(std::span<const SqlValue> key,
                                   std::vector<std::byte>& seek_scratch,
                                   BtreeWriteWorkspace& workspace) {
  if (table_) {
    return std::unexpected(Error::Misuse("index deletion requires an index B-tree cursor"));
  }
  const auto columns = IndexColumns();
  if (key.empty() || key.size() != columns.size()) {
    return std::unexpected(Error::Misuse("index deletion requires a complete comparison key"));
  }
  auto seek = SeekIndex(key, seek_scratch);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  if (!seek->exact) {
    return std::unexpected(Error::NotFound("index key does not exist"));
  }
  auto matched_page = CurrentPage();
  if (!matched_page.has_value()) {
    EnterFault();
    return std::unexpected(std::move(matched_page.error()));
  }
  auto matched_cell = matched_page->cell(seek->insertion_index);
  if (!matched_cell.has_value()) {
    EnterFault();
    return std::unexpected(std::move(matched_cell.error()));
  }
  auto matched_payload = ReadCellPayload(*matched_cell, seek_scratch);
  if (!matched_payload.has_value()) {
    EnterFault();
    return std::unexpected(std::move(matched_payload.error()));
  }
  auto matched_record = RecordView::Parse(*matched_payload, record_options_);
  if (!matched_record.has_value()) {
    EnterFault();
    return std::unexpected(std::move(matched_record.error()));
  }
  if (matched_record->field_count() != key.size()) {
    return std::unexpected(Error::Misuse("index deletion key does not identify a complete record"));
  }
  return DeleteIndexAt(*seek, workspace);
}

Status WritableCursor::DeleteIndexRecord(ByteView record, std::vector<std::byte>& seek_scratch,
                                         BtreeWriteWorkspace& workspace) {
  if (table_) {
    return std::unexpected(Error::Misuse("encoded index deletion requires an index B-tree cursor"));
  }
  const auto columns = IndexColumns();
  if (columns.empty()) {
    return std::unexpected(Error::Misuse("encoded index deletion requires comparison metadata"));
  }
  auto record_view = RecordView::Parse(record, record_options_);
  if (!record_view.has_value()) {
    return std::unexpected(std::move(record_view.error()));
  }
  if (record_view->field_count() < columns.size()) {
    return std::unexpected(
        Error::Misuse("encoded index record has fewer fields than its comparison key"));
  }
  auto seek = SeekIndexRecord(*record_view, seek_scratch);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  if (!seek->exact) {
    return std::unexpected(Error::NotFound("encoded index key does not exist"));
  }
  return DeleteIndexAt(*seek, workspace);
}

Result<bool> WritableCursor::DeleteLastIndex(BtreeWriteWorkspace& workspace) {
  if (table_) {
    return std::unexpected(Error::Misuse("last index deletion requires an index B-tree cursor"));
  }
  DiscardSavedPosition();
  auto reset = ResetToRoot();
  if (!reset.has_value()) {
    EnterFault();
    return std::unexpected(std::move(reset.error()));
  }
  if (state_ == BtreeCursorPhase::Invalid) {
    return false;
  }
  auto descended = DescendRightmost();
  if (!descended.has_value()) {
    EnterFault();
    return std::unexpected(std::move(descended.error()));
  }
  auto deleted = DeleteIndexAt(
      IndexSeekResult{
          .insertion_index = current_index_,
          .comparison = 0,
          .exact = true,
          .tree_depth = frame_count_,
      },
      workspace);
  if (!deleted.has_value()) {
    return std::unexpected(std::move(deleted.error()));
  }
  return true;
}

Status WritableCursor::DeleteIndexAt(const IndexSeekResult& seek, BtreeWriteWorkspace& workspace) {
  const std::size_t original_depth = frame_count_;
  const std::size_t original_index = seek.insertion_index;
  const std::size_t original_slot = current_owner_slot();
  const auto fail_preflight = [this](Error error) -> Status {
    EnterFault();
    return std::unexpected(std::move(error));
  };
  auto original_view = CurrentPage();
  if (!original_view.has_value()) {
    return fail_preflight(std::move(original_view.error()));
  }
  auto original_cell = original_view->cell(original_index);
  if (!original_cell.has_value()) {
    return fail_preflight(std::move(original_cell.error()));
  }
  const bool original_leaf = original_view->is_leaf();
  std::optional<PageNumber> preserved_child;
  if (!original_leaf) {
    preserved_child = original_cell->left_child();
    if (!preserved_child.has_value()) {
      return fail_preflight(Error::Corruption("interior index cell has no left child"));
    }
    auto descended = Descend(original_index, *original_view);
    if (!descended.has_value()) {
      return fail_preflight(std::move(descended.error()));
    }
    while (true) {
      auto page = CurrentPage();
      if (!page.has_value()) {
        return fail_preflight(std::move(page.error()));
      }
      if (page->is_leaf()) {
        break;
      }
      descended = Descend(page->cell_count(), *page);
      if (!descended.has_value()) {
        return fail_preflight(std::move(descended.error()));
      }
    }
  }

  auto peers = SavePeers();
  if (!peers.has_value()) {
    return peers;
  }
  auto promoted = owner_->Promote(original_slot);
  if (!promoted.has_value()) {
    return fail_preflight(std::move(promoted.error()));
  }
  auto opened = MutableBtreePage::Open(*owner_, original_slot, geometry_);
  if (!opened.has_value()) {
    return fail_preflight(std::move(opened.error()));
  }
  MutableBtreePage original_page = std::move(*opened);
  std::optional<MutableBtreePage> leaf_page;
  const std::uint64_t checkpoint = owner_->operation_checkpoint();
  const auto fail = [this, &original_page, &leaf_page, original_slot,
                     checkpoint](Error error) -> Status {
    auto original_frame = owner_->Frame(original_slot);
    if (original_frame.has_value() &&
        original_frame->get().page_number() == original_page.page_number_) {
      original_page.ClearStagedCells();
    }
    if (leaf_page.has_value()) {
      leaf_page->ClearStagedCells();
    }
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    EnterFault();
    return std::unexpected(std::move(error));
  };
  if (original_leaf) {
    auto cleared = ClearCellOverflow(*owner_, geometry_, *original_cell);
    if (!cleared.has_value()) {
      return fail(std::move(cleared.error()));
    }
    auto dropped = original_page.DropCell(original_index);
    if (!dropped.has_value()) {
      return fail(std::move(dropped.error()));
    }
    return Balance(std::move(original_page), workspace);
  }

  auto leaf_view = CurrentPage();
  if (!leaf_view.has_value()) {
    return fail(std::move(leaf_view.error()));
  }
  if (leaf_view->cell_count() == 0U) {
    return fail(Error::Corruption("index predecessor leaf is empty"));
  }
  const std::size_t predecessor_index = leaf_view->cell_count() - 1U;
  auto predecessor_offset = leaf_view->cell_offset(predecessor_index);
  auto predecessor_cell = leaf_view->cell(predecessor_index);
  if (!predecessor_offset.has_value()) {
    return fail(std::move(predecessor_offset.error()));
  }
  if (!predecessor_cell.has_value()) {
    return fail(std::move(predecessor_cell.error()));
  }
  auto predecessor_frame = owner_->Frame(current_owner_slot());
  if (!predecessor_frame.has_value()) {
    return fail(std::move(predecessor_frame.error()));
  }
  const ByteView predecessor_bytes = predecessor_frame->get().bytes().subspan(
      predecessor_offset->value(), predecessor_cell->encoded_size().value());
  auto predecessor_size = IndexLeafUnpaddedCellSize(predecessor_bytes, geometry_);
  if (!predecessor_size.has_value()) {
    return fail(std::move(predecessor_size.error()));
  }
  const MutableByteView replacement_scratch = workspace.cell_scratch_with_prefix();
  const std::size_t replacement_size = sizeof(std::uint32_t) + *predecessor_size;
  if (replacement_size > replacement_scratch.size()) {
    return fail(Error::Corruption("index predecessor cell exceeds retained scratch"));
  }
  Store32(replacement_scratch, 0U, preserved_child->value());
  std::memmove(replacement_scratch.data() + static_cast<std::ptrdiff_t>(sizeof(std::uint32_t)),
               predecessor_bytes.data(), *predecessor_size);
  const MutableByteView replacement = replacement_scratch.first(replacement_size);

  auto cleared = ClearCellOverflow(*owner_, geometry_, *original_cell);
  if (!cleared.has_value()) {
    return fail(std::move(cleared.error()));
  }
  auto dropped = original_page.DropCell(original_index);
  if (!dropped.has_value()) {
    return fail(std::move(dropped.error()));
  }
  auto inserted = original_page.InsertCell(original_index, ByteView{replacement}, preserved_child,
                                           replacement, workspace);
  if (!inserted.has_value()) {
    return fail(std::move(inserted.error()));
  }

  promoted = PromoteCurrent();
  if (!promoted.has_value()) {
    return fail(std::move(promoted.error()));
  }
  auto opened_leaf = MutableBtreePage::Open(*owner_, current_owner_slot(), geometry_);
  if (!opened_leaf.has_value()) {
    return fail(std::move(opened_leaf.error()));
  }
  leaf_page.emplace(std::move(*opened_leaf));
  auto leaf_dropped = leaf_page->DropCell(predecessor_index);
  if (!leaf_dropped.has_value()) {
    return fail(std::move(leaf_dropped.error()));
  }
  SetCurrentIndex(predecessor_index);
  frames_[frame_count_ - 1U].child_index = predecessor_index;

  auto balanced = Balance(std::move(*leaf_page), workspace);
  if (!balanced.has_value()) {
    return fail(std::move(balanced.error()));
  }
  if (frame_count_ > original_depth) {
    while (frame_count_ > original_depth) {
      auto moved = MoveToParent();
      if (!moved.has_value()) {
        return fail(std::move(moved.error()));
      }
    }
    if (current_owner_slot() != original_slot) {
      return fail(Error::Corruption("index delete lost the original cursor level"));
    }
    balanced = Balance(std::move(original_page), workspace);
    if (!balanced.has_value()) {
      return fail(std::move(balanced.error()));
    }
  }
  return {};
}

Status WritableCursor::InsertFormattedCell(MutableBtreePage page, std::size_t insertion_index,
                                           bool replacing, ByteView cell,
                                           std::optional<PageNumber> left_child,
                                           BtreeWriteWorkspace& workspace,
                                           PageNumber* quick_rightmost_leaf_out) {
  const std::uint64_t checkpoint = owner_->operation_checkpoint();
  const auto fail = [this, &page, checkpoint](Error error) -> Status {
    page.ClearStagedCells();
    owner_->MarkRollbackRequiredAfter(error.code(), checkpoint);
    EnterFault();
    return std::unexpected(std::move(error));
  };

  if (replacing) {
    auto bytes = page.Bytes();
    if (!bytes.has_value()) {
      return fail(std::move(bytes.error()));
    }
    auto view = BtreePageView::Parse(*bytes, page.page_number_, geometry_);
    if (!view.has_value()) {
      return fail(std::move(view.error()));
    }
    auto old_offset = view->cell_offset(insertion_index);
    auto old_cell = view->cell(insertion_index);
    if (!old_offset.has_value()) {
      return fail(std::move(old_offset.error()));
    }
    if (!old_cell.has_value()) {
      return fail(std::move(old_cell.error()));
    }

    if (old_cell->encoded_size().value() == cell.size() &&
        old_cell->local_payload().size() == old_cell->payload_size().value()) {
      auto valid = page.ValidateCellImage(cell, left_child);
      if (!valid.has_value()) {
        return fail(std::move(valid.error()));
      }
      owner_->NoteMutation();
      std::memmove(bytes->data() + static_cast<std::ptrdiff_t>(old_offset->value()), cell.data(),
                   cell.size());
      if (IsAutoVacuumActive(*owner_)) {
        if (auto pm = UpdateCellOverflowPointerMap(*owner_, geometry_, page.page_number(),
                                                   page.type(), cell);
            !pm.has_value()) {
          return fail(std::move(pm.error()));
        }
      }
      SetCurrentIndex(0U);
      state_ = BtreeCursorPhase::Invalid;
      return {};
    }

    auto cleared = ClearCellOverflow(*owner_, geometry_, *old_cell);
    if (!cleared.has_value()) {
      return fail(std::move(cleared.error()));
    }
    auto dropped = page.DropCell(insertion_index);
    if (!dropped.has_value()) {
      return fail(std::move(dropped.error()));
    }
  }

  MutableByteView staged_copy;
  if (left_child.has_value()) {
    const MutableByteView scratch = workspace.cell_scratch_with_prefix();
    if (cell.data() != scratch.data() || cell.size() > scratch.size()) {
      return fail(Error::Misuse("staged interior index cell is not retained in writable scratch"));
    }
    staged_copy = scratch.first(cell.size());
  }
  auto inserted = page.InsertCell(insertion_index, cell, left_child, staged_copy, workspace, true);
  if (!inserted.has_value()) {
    return fail(std::move(inserted.error()));
  }
  if (page.staged_count_ != 0U) {
    return Balance(std::move(page), workspace, quick_rightmost_leaf_out);
  }

  SetCurrentIndex(bulk_load_ && !replacing ? insertion_index : 0U);
  state_ = bulk_load_ && !replacing ? BtreeCursorPhase::Valid : BtreeCursorPhase::Invalid;
  if (state_ == BtreeCursorPhase::Valid) {
    frames_[frame_count_ - 1U].child_index = current_index_;
  }
  return {};
}

Status WritableCursor::MoveToParent() {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (frame_count_ <= 1U) {
    return std::unexpected(Error::Misuse("writable cursor is already at its root"));
  }
  owner_->Release(frames_[frame_count_ - 1U].owner_slot);
  --frame_count_;
  SetCurrentIndex(frames_[frame_count_ - 1U].child_index);
  state_ = BtreeCursorPhase::Valid;
  return {};
}

Status WritableCursor::ResetToRoot() {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  ReleaseDescendants();
  SetCurrentIndex(0U);
  state_ = BtreeCursorPhase::Invalid;
  if (frame_count_ == 0U) {
    auto slot = LoadRootSlot(*owner_, root_page_, table_, geometry_);
    if (!slot.has_value()) {
      return std::unexpected(std::move(slot.error()));
    }
    frames_[0].owner_slot = *slot;
    frames_[0].child_index = 0U;
    frame_count_ = 1;
  }

  auto root = CurrentPage();
  if (!root.has_value()) {
    return std::unexpected(std::move(root.error()));
  }
  if (root->cell_count() != 0U) {
    state_ = BtreeCursorPhase::Valid;
    return {};
  }
  if (root->is_leaf()) {
    return {};
  }
  if (root_page_ != PageNumber{1}) {
    return std::unexpected(Error::Corruption("only page one may contain an empty interior root"));
  }
  auto descended = Descend(0U, *root);
  if (!descended.has_value()) {
    return descended;
  }
  state_ = BtreeCursorPhase::Valid;
  return {};
}

std::size_t WritableCursor::current_index() const noexcept { return current_index_; }

std::size_t WritableCursor::current_owner_slot() const noexcept {
  return frame_count_ == 0 ? 0 : frames_[frame_count_ - 1U].owner_slot;
}

WritableCursor::WritableCursor(BtreeDatabase& database, MutationPageOwner& owner,
                               PageNumber root_page, bool table, BtreePageGeometry geometry,
                               std::size_t root_slot,
                               std::optional<IndexComparisonInfo> comparison_info,
                               RecordCodecOptions options) noexcept
    : CursorState(database, root_page, CursorAccess::Write),
      owner_(&owner),
      table_(table),
      geometry_(geometry),
      comparison_info_(std::move(comparison_info)),
      record_options_(options),
      frame_count_(1) {
  frames_[0].owner_slot = root_slot;
}

Result<PageNumber> WritableCursor::ChildAt(const BtreePageView& page,
                                           std::size_t child_index) const {
  PageNumber fast_child{};
  if (page.TryReadInteriorChild(child_index, fast_child)) [[likely]] {
    return fast_child;
  }
  if (page.is_leaf() || child_index > page.cell_count()) {
    return std::unexpected(Error::Corruption("writable cursor child slot is invalid"));
  }
  if (child_index == page.cell_count()) {
    if (!page.rightmost_child().has_value()) {
      return std::unexpected(Error::Corruption("interior B-tree page has no rightmost child"));
    }
    return *page.rightmost_child();
  }
  auto cell = page.cell(child_index);
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  if (!cell->left_child().has_value()) {
    return std::unexpected(Error::Corruption("interior B-tree cell has no left child"));
  }
  return *cell->left_child();
}

Status WritableCursor::CheckPayloadShape(const BtreeCellView& cell) const {
  if (!cell.first_overflow_page().has_value()) {
    if (cell.local_payload().size() != cell.payload_size().value()) {
      return std::unexpected(Error::Corruption("local B-tree payload has the wrong size"));
    }
    return {};
  }

  const std::size_t payload_size = cell.payload_size().value();
  const std::size_t local_size = cell.local_payload().size();
  if (local_size >= payload_size || geometry_.overflow_payload_capacity().value() == 0U) {
    return std::unexpected(Error::Corruption("overflow-backed B-tree payload is malformed"));
  }
  const std::size_t remaining = payload_size - local_size;
  const std::size_t overflow_capacity = geometry_.overflow_payload_capacity().value();
  const std::size_t required_pages = 1U + (remaining - 1U) / overflow_capacity;
  if (required_pages > owner_->pager().page_count()) {
    return std::unexpected(Error::Corruption("B-tree payload requires too many overflow pages"));
  }
  return {};
}

Result<ByteView> WritableCursor::ReadCellPayload(const BtreeCellView& cell,
                                                 std::vector<std::byte>& scratch) {
  auto shape = CheckPayloadShape(cell);
  if (!shape.has_value()) {
    return std::unexpected(std::move(shape.error()));
  }
  if (!cell.first_overflow_page().has_value()) {
    return cell.local_payload();
  }
  try {
    scratch.resize(cell.payload_size().value());
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
  auto copied = ReadCellPayloadInto(cell, MutableByteView{scratch});
  if (!copied.has_value()) {
    return std::unexpected(std::move(copied.error()));
  }
  return ByteView{scratch};
}

Status WritableCursor::ReadCellPayloadInto(const BtreeCellView& cell, MutableByteView destination) {
  auto shape = CheckPayloadShape(cell);
  if (!shape.has_value()) {
    return shape;
  }
  const std::size_t payload_size = cell.payload_size().value();
  if (destination.size() != payload_size) {
    return std::unexpected(Error::Misuse("B-tree payload destination has the wrong size"));
  }
  return ReadPayloadRange(cell, geometry_, ByteOffset{0}, destination);
}

Status WritableCursor::Descend(std::size_t child_index, const BtreePageView& parent) {
  if (frame_count_ >= kMaximumBtreeDepth) {
    return std::unexpected(Error::Corruption("B-tree depth exceeds SQLite's cursor limit"));
  }
  auto child_page = ChildAt(parent, child_index);
  if (!child_page.has_value()) {
    return std::unexpected(std::move(child_page.error()));
  }
  auto child_slot = owner_->AcquireRead(*child_page);
  if (!child_slot.has_value()) {
    return std::unexpected(std::move(child_slot.error()));
  }
  auto frame = owner_->Frame(*child_slot);
  if (!frame.has_value()) {
    owner_->Release(*child_slot);
    return std::unexpected(std::move(frame.error()));
  }
  auto child = BtreePageView::Parse(frame->get().bytes(), *child_page, geometry_);
  if (!child.has_value()) {
    owner_->Release(*child_slot);
    return std::unexpected(std::move(child.error()));
  }
  if (child->cell_count() == 0U) {
    owner_->Release(*child_slot);
    return std::unexpected(Error::Corruption("non-root B-tree page is empty"));
  }
  if (child->is_table() != table_) {
    owner_->Release(*child_slot);
    return std::unexpected(Error::Corruption("B-tree child has the wrong tree kind"));
  }

  frames_[frame_count_ - 1U].child_index = child_index;
  frames_[frame_count_] = Frame{
      .owner_slot = *child_slot,
      .child_index = 0U,
  };
  ++frame_count_;
  SetCurrentIndex(0U);
  state_ = BtreeCursorPhase::Valid;
  return {};
}

Status WritableCursor::DescendLeftmost() {
  while (true) {
    auto page = CurrentPage();
    if (!page.has_value()) {
      return std::unexpected(std::move(page.error()));
    }
    if (page->is_leaf()) {
      if (page->cell_count() == 0U) {
        return std::unexpected(Error::Corruption("nonempty table cursor reached an empty leaf"));
      }
      SetCurrentIndex(0U);
      frames_[frame_count_ - 1U].child_index = 0U;
      state_ = BtreeCursorPhase::Valid;
      return {};
    }
    auto descended = Descend(0U, *page);
    if (!descended.has_value()) {
      return descended;
    }
  }
}

Status WritableCursor::DescendRightmost() {
  while (true) {
    auto page = CurrentPage();
    if (!page.has_value()) {
      return std::unexpected(std::move(page.error()));
    }
    if (page->is_leaf()) {
      if (page->cell_count() == 0U) {
        return std::unexpected(Error::Corruption("nonempty index cursor reached an empty leaf"));
      }
      SetCurrentIndex(page->cell_count() - 1U);
      frames_[frame_count_ - 1U].child_index = current_index_;
      state_ = BtreeCursorPhase::Valid;
      return {};
    }
    auto descended = Descend(page->cell_count(), *page);
    if (!descended.has_value()) {
      return descended;
    }
  }
}

void WritableCursor::InvalidatePosition() noexcept {
  ReleaseDescendants();
  SetCurrentIndex(0U);
  state_ = BtreeCursorPhase::Invalid;
}

void WritableCursor::SetCurrentIndex(std::size_t index) noexcept {
  InvalidateOverflowPages();
  current_index_ = index;
}

void WritableCursor::ReleaseDescendants() noexcept {
  while (frame_count_ > 1U) {
    owner_->Release(frames_[frame_count_ - 1U].owner_slot);
    --frame_count_;
  }
}

void WritableCursor::EnterFault() noexcept { state_ = BtreeCursorPhase::Fault; }

Result<CursorPositionData> WritableCursor::CapturePositionKey() {
  auto page = CurrentPathPage();
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  auto cell = page->cell(current_index_);
  if (!cell.has_value()) {
    return std::unexpected(std::move(cell.error()));
  }
  if (table_) {
    const auto rowid = cell->rowid();
    if (!rowid.has_value()) {
      return std::unexpected(Error::Corruption("table B-tree cell is missing its rowid"));
    }
    return CursorPositionData{*rowid};
  }
  const std::size_t size = cell->payload_size().value();
  if (size > std::numeric_limits<std::size_t>::max() - kSavedIndexKeyPadding) {
    return std::unexpected(Error::TooLarge("saved index key is too large"));
  }
  try {
    ByteBuffer key{ByteCount{size + kSavedIndexKeyPadding}};
    auto copied = ReadCellPayloadInto(*cell, key.mutable_view().first(size));
    if (!copied.has_value()) {
      return std::unexpected(std::move(copied.error()));
    }
    std::ranges::fill(key.mutable_view().last(kSavedIndexKeyPadding), std::byte{0});
    return CursorPositionData{std::move(key)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

void WritableCursor::ReleasePathPages() noexcept {
  while (frame_count_ != 0U) {
    --frame_count_;
    owner_->Release(frames_[frame_count_].owner_slot);
  }
  SetCurrentIndex(0U);
}

Result<int> WritableCursor::MoveToSavedKey(const CursorPositionData& key) {
  if (const auto* rowid = std::get_if<std::int64_t>(&key); rowid != nullptr) {
    if (!table_) {
      return std::unexpected(Error::Misuse("rowid positioning requires a table B-tree cursor"));
    }
    auto moved = SeekTableImpl(*rowid);
    if (!moved.has_value()) {
      return std::unexpected(std::move(moved.error()));
    }
    return moved->comparison;
  }
  const auto* bytes = std::get_if<ByteBuffer>(&key);
  if (table_ || !comparison_info_.has_value() || bytes == nullptr ||
      bytes->size().value() < kSavedIndexKeyPadding) {
    return std::unexpected(Error::Corruption("saved index position is missing its encoded key"));
  }
  const IndexComparisonInfo& info = *comparison_info_;
  auto unpacked = UnpackedIndexRecord::Decode(
      bytes->view().first(bytes->size().value() - kSavedIndexKeyPadding), info, record_options_);
  if (!unpacked.has_value()) {
    return std::unexpected(std::move(unpacked.error()));
  }
  // BYTE_VECTOR_RESIZABLE_SCRATCH: the physical index payload reader resizes overflow storage.
  std::vector<std::byte> scratch;
  auto moved = SeekIndexWith(
      scratch, [&unpacked, &info](const RecordView& record) -> Result<std::weak_ordering> {
        auto compared = CompareIndexRecord(record, unpacked->fields(), info.all_columns());
        if (!compared.has_value()) {
          return std::unexpected(std::move(compared.error()));
        }
        return compared->ordering;
      });
  if (!moved.has_value()) {
    return std::unexpected(std::move(moved.error()));
  }
  return moved->comparison;
}

}  // namespace modern_sqlite::btree_internal
