#include "tests/unit/storage/btree/writer_internal_test_support.hpp"

namespace modern_sqlite::btree_internal {
namespace {

using namespace writer_internal_test_support;

TEST(BtreeInsert, BalancesLargeIndexRecordsInsertedOutOfOrder) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  PageNumber root_page;
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage root = TakeValue(AllocateBtreePage(owner, geometry));
    static_cast<void>(TakeValue(
        MutableBtreePage::Initialize(owner, root.owner_slot, geometry, BtreePageType::LeafIndex)));
    root_page = root.page_number;
  }
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  const auto make_key = [](std::uint8_t marker) {
    ByteBuffer blob{ByteCount{90}};
    std::ranges::fill(blob.mutable_view(), static_cast<std::byte>(marker));
    return std::array<SqlValue, 1>{SqlValue::Blob(std::move(blob))};
  };
  const auto insert = [&database, &pager, &workspace, &columns, &make_key, options,
                       root_page](std::uint8_t marker) {
    std::array<SqlValue, 1> key = make_key(marker);
    const ByteBuffer record = TakeValue(EncodeRecord(key, options));
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    return cursor.InsertIndex(record.view(), key, BtreeInsertMode::InsertOnly, scratch, workspace);
  };
  const std::array<std::uint8_t, 12> insertion_order{7U, 1U, 10U, 4U, 12U, 2U,
                                                     9U, 5U, 11U, 3U, 8U,  6U};
  for (const std::uint8_t marker : insertion_order) {
    RequireStatus(insert(marker));
  }

  EXPECT_GT(pager->page_count(), root_page.value());
  const ByteBuffer root_image = SnapshotPage(*pager, root_page);
  const BtreePageView root =
      TakeValue(BtreePageView::Parse(root_image.view(), root_page, geometry));
  EXPECT_EQ(BtreePageType::InteriorIndex, root.type());
  for (std::uint8_t marker = 1U; marker <= 12U; ++marker) {
    std::array<SqlValue, 1> key = make_key(marker);
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    EXPECT_TRUE(TakeValue(cursor.SeekIndex(key, scratch)).exact);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeInsert, ReplacesAnInteriorIndexRecordWithoutChangingItsLeftChild) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  const ByteBuffer ten = TakeValue(EncodeRecord(std::array{SqlValue::Integer(10)}, options));
  const ByteBuffer forty_two = TakeValue(EncodeRecord(std::array{SqlValue::Integer(42)}, options));
  const ByteBuffer seventy = TakeValue(EncodeRecord(std::array{SqlValue::Integer(70)}, options));
  const std::array<std::byte, 4> wide_forty_two{
      std::byte{0x02},
      std::byte{0x02},
      std::byte{0x00},
      std::byte{0x2a},
  };

  RequireStatus(pager->BeginWrite());
  for (std::uint32_t page = 2U; page <= 4U; ++page) {
    EXPECT_EQ(PageNumber{page}, TakeValue(pager->AllocatePage()).frame().page_number());
  }
  {
    auto root = TakeValue(pager->WritePage(PageNumber{2}));
    WriteIndexPage(root.mutable_bytes().value(), BtreePageType::InteriorIndex, forty_two.view(),
                   PageNumber{3}, PageNumber{4});
  }
  {
    auto left = TakeValue(pager->WritePage(PageNumber{3}));
    WriteIndexPage(left.mutable_bytes().value(), BtreePageType::LeafIndex, ten.view());
  }
  {
    auto right = TakeValue(pager->WritePage(PageNumber{4}));
    WriteIndexPage(right.mutable_bytes().value(), BtreePageType::LeafIndex, seventy.view());
  }
  {
    auto page_one = TakeValue(pager->WritePage(PageNumber{1}));
    Store32(page_one.mutable_bytes().value(), 28U, 4U);
  }
  RequireStatus(pager->Commit());
  RequireStatus(pager->BeginWrite());

  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  std::array<SqlValue, 1> key{SqlValue::Integer(42)};
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, PageNumber{2}, columns, options));
    ResizablePayloadScratch scratch;
    RequireStatus(
        cursor.InsertIndex(wide_forty_two, key, BtreeInsertMode::Replace, scratch, workspace));
  }

  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  const ByteBuffer root_image = SnapshotPage(*pager, PageNumber{2});
  const BtreePageView root =
      TakeValue(BtreePageView::Parse(root_image.view(), PageNumber{2}, geometry));
  ASSERT_EQ(1U, root.cell_count());
  const BtreeCellView cell = TakeValue(root.cell(0U));
  EXPECT_EQ(PageNumber{3}, cell.left_child().value_or(PageNumber{}));
  EXPECT_TRUE(std::ranges::equal(wide_forty_two, cell.local_payload()));
  EXPECT_EQ(PageNumber{4}, root.rightmost_child().value_or(PageNumber{}));
  RequireStatus(pager->Rollback());
}

TEST(BtreeInsert, GrowingInteriorIndexReplacementStagesAndBalances) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  PageNumber root_page;
  constexpr std::size_t kCellCount = 50U;
  constexpr std::int64_t kFirstMarker = 10;
  constexpr std::int64_t kTargetMarker = 26;
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage root_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage root = TakeValue(MutableBtreePage::Initialize(
        owner, root_allocation.owner_slot, geometry, BtreePageType::InteriorIndex));
    root_page = root.page_number();
    for (std::size_t index = 0U; index < kCellCount; ++index) {
      const ByteBuffer record = TakeValue(EncodeRecord(
          std::array{SqlValue::Integer(kFirstMarker + static_cast<std::int64_t>(index))}, options));
      const PageNumber child{static_cast<std::uint32_t>(100U + index)};
      const FormattedCell cell = TakeValue(FillIndexCell(owner, geometry, workspace, record.view(),
                                                         BtreePageType::InteriorIndex, child));
      ASSERT_EQ(8U, cell.bytes.size());
      RequireStatus(root.InsertCell(index, cell.bytes, child, {}, workspace));
    }
    RequireStatus(root.SetRightmostChild(PageNumber{500}));
    ASSERT_EQ(0U, root.free_bytes());
  }

  const std::array<std::byte, 10> replacement{
      std::byte{0x02}, std::byte{0x06}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
      std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x1a},
  };
  std::array<SqlValue, 1> key{SqlValue::Integer(kTargetMarker)};
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    RequireStatus(
        cursor.InsertIndex(replacement, key, BtreeInsertMode::Replace, scratch, workspace));
  }

  EXPECT_GT(pager->page_count(), root_page.value());
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    ASSERT_TRUE(TakeValue(cursor.SeekIndex(key, scratch)).exact);
    const BtreeCellView cell =
        TakeValue(TakeValue(cursor.CurrentPage()).cell(cursor.current_index()));
    EXPECT_TRUE(std::ranges::equal(replacement, cell.local_payload()));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeInsert, SameSizeIndexReplacementRetainsOverflowPages) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  PageNumber root_page;
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage root = TakeValue(AllocateBtreePage(owner, geometry));
    static_cast<void>(TakeValue(
        MutableBtreePage::Initialize(owner, root.owner_slot, geometry, BtreePageType::LeafIndex)));
    root_page = root.page_number;
  }
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  ByteBuffer blob{ByteCount{700}};
  std::ranges::fill(blob.mutable_view(), std::byte{0x5a});
  std::array<SqlValue, 1> key{SqlValue::Blob(std::move(blob))};
  const ByteBuffer record = TakeValue(EncodeRecord(key, options));
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    RequireStatus(
        cursor.InsertIndex(record.view(), key, BtreeInsertMode::InsertOnly, scratch, workspace));
  }

  PageNumber first_overflow;
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    ASSERT_TRUE(TakeValue(cursor.SeekIndex(key, scratch)).exact);
    first_overflow = TakeValue(TakeValue(cursor.CurrentPage()).cell(cursor.current_index()))
                         .first_overflow_page()
                         .value_or(PageNumber{});
    ASSERT_NE(PageNumber{}, first_overflow);
  }
  const std::uint32_t page_count_before = pager->page_count();
  const std::uint32_t free_count_before =
      Load32(TakeValue(pager->ReadPage(PageNumber{1})).frame().bytes(), 36U);
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    RequireStatus(
        cursor.InsertIndex(record.view(), key, BtreeInsertMode::Replace, scratch, workspace));
  }
  EXPECT_EQ(page_count_before, pager->page_count());
  EXPECT_EQ(free_count_before,
            Load32(TakeValue(pager->ReadPage(PageNumber{1})).frame().bytes(), 36U));
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    ASSERT_TRUE(TakeValue(cursor.SeekIndex(key, scratch)).exact);
    EXPECT_EQ(first_overflow,
              TakeValue(TakeValue(cursor.CurrentPage()).cell(cursor.current_index()))
                  .first_overflow_page()
                  .value_or(PageNumber{}));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeDelete, DeletesTableRowsAndRejectsMissingRowidsBeforeMutation) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  for (std::int64_t rowid = 1; rowid <= 5; ++rowid) {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    const std::array payload{static_cast<std::byte>(static_cast<std::uint8_t>(rowid))};
    RequireStatus(cursor.InsertTable(rowid, payload, BtreeInsertMode::InsertOnly, workspace));
  }

  const ByteBuffer before = SnapshotPage(*pager, PageNumber{1});
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    const auto missing = cursor.DeleteTable(99, workspace);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(ErrorCode::NotFound, missing.error().code());
  }
  EXPECT_TRUE(std::ranges::equal(before.view(), SnapshotPage(*pager, PageNumber{1}).view()));
  EXPECT_FALSE(pager->write_failure_code().has_value());

  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.DeleteTable(3, workspace));
  }
  for (std::int64_t rowid = 1; rowid <= 5; ++rowid) {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    EXPECT_EQ(rowid != 3, TakeValue(cursor.SeekTable(rowid)).exact);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeDelete, TableDeleteBalancesAndShallowsTheRoot) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  for (std::int64_t rowid = 1; rowid <= 2; ++rowid) {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    const ByteBuffer payload =
        FilledBuffer(380U, static_cast<std::byte>(static_cast<std::uint8_t>(rowid)));
    RequireStatus(
        cursor.InsertTable(rowid, payload.view(), BtreeInsertMode::InsertOnly, workspace));
  }
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.DeleteTable(2, workspace));
  }

  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  const ByteBuffer root_image = SnapshotPage(*pager, PageNumber{1});
  const BtreePageView root =
      TakeValue(BtreePageView::Parse(root_image.view(), PageNumber{1}, geometry));
  ASSERT_EQ(BtreePageType::LeafTable, root.type());
  ASSERT_EQ(1U, root.cell_count());
  EXPECT_EQ(1, TakeValue(root.cell(0U)).rowid());
  EXPECT_GT(Load32(root_image.view(), 36U), 0U);
  RequireStatus(pager->Rollback());
}

TEST(BtreeDelete, TableDeleteReleasesOverflowAndLeavesAnEmptyLeafRoot) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const ByteBuffer payload = FilledBuffer(2'000U, std::byte{0x5a});
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.InsertTable(7, payload.view(), BtreeInsertMode::InsertOnly, workspace));
  }
  const std::uint32_t free_before =
      Load32(TakeValue(pager->ReadPage(PageNumber{1})).frame().bytes(), 36U);
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.DeleteTable(7, workspace));
  }

  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  const ByteBuffer root_image = SnapshotPage(*pager, PageNumber{1});
  const BtreePageView root =
      TakeValue(BtreePageView::Parse(root_image.view(), PageNumber{1}, geometry));
  EXPECT_EQ(BtreePageType::LeafTable, root.type());
  EXPECT_EQ(0U, root.cell_count());
  EXPECT_GT(Load32(root_image.view(), 36U), free_before);
  RequireStatus(pager->Rollback());
}

TEST(BtreeDelete, DeletesIndexLeafRecordsAndRejectsMissingKeys) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  PageNumber root_page;
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage root = TakeValue(AllocateBtreePage(owner, geometry));
    static_cast<void>(TakeValue(
        MutableBtreePage::Initialize(owner, root.owner_slot, geometry, BtreePageType::LeafIndex)));
    root_page = root.page_number;
  }
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  for (std::int64_t value = 1; value <= 3; ++value) {
    std::array<SqlValue, 1> key{SqlValue::Integer(value)};
    const ByteBuffer record = TakeValue(EncodeRecord(key, options));
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    RequireStatus(
        cursor.InsertIndex(record.view(), key, BtreeInsertMode::InsertOnly, scratch, workspace));
  }

  {
    std::array<SqlValue, 1> key{SqlValue::Integer(9)};
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    const ByteBuffer before = SnapshotPage(*pager, root_page);
    const auto missing = cursor.DeleteIndex(key, scratch, workspace);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(ErrorCode::NotFound, missing.error().code());
    EXPECT_TRUE(std::ranges::equal(before.view(), SnapshotPage(*pager, root_page).view()));
  }
  {
    std::array<SqlValue, 1> key{SqlValue::Integer(2)};
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    RequireStatus(cursor.DeleteIndex(key, scratch, workspace));
  }
  for (std::int64_t value = 1; value <= 3; ++value) {
    std::array<SqlValue, 1> key{SqlValue::Integer(value)};
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    EXPECT_EQ(value != 2, TakeValue(cursor.SeekIndex(key, scratch)).exact);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeDelete, InteriorIndexDeleteMovesThePredecessorWithoutASecondSeek) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto make_record = [options](std::int64_t marker) {
    ByteBuffer blob{ByteCount{90}};
    std::ranges::fill(blob.mutable_view(), std::byte{0x5a});
    std::array<SqlValue, 2> values{
        SqlValue::Integer(marker),
        SqlValue::Blob(std::move(blob)),
    };
    return TakeValue(EncodeRecord(values, options));
  };

  PageNumber root_page;
  PageNumber left_page;
  PageNumber right_page;
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage root_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage root = TakeValue(MutableBtreePage::Initialize(
        owner, root_allocation.owner_slot, geometry, BtreePageType::InteriorIndex));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    root_page = root.page_number();
    left_page = left.page_number();
    right_page = right.page_number();
    const std::array<std::int64_t, 4> left_markers{10, 20, 30, 40};
    for (std::size_t index = 0U; index < left_markers.size(); ++index) {
      const ByteBuffer record = make_record(left_markers[index]);
      const FormattedCell cell = TakeValue(FillIndexCell(owner, geometry, workspace, record.view(),
                                                         BtreePageType::LeafIndex, std::nullopt));
      RequireStatus(left.InsertCell(index, cell.bytes, std::nullopt, {}, workspace));
    }
    const ByteBuffer seventy = make_record(70);
    const FormattedCell right_cell = TakeValue(FillIndexCell(
        owner, geometry, workspace, seventy.view(), BtreePageType::LeafIndex, std::nullopt));
    RequireStatus(right.InsertCell(0U, right_cell.bytes, std::nullopt, {}, workspace));
    const ByteBuffer fifty = make_record(50);
    const FormattedCell divider = TakeValue(FillIndexCell(owner, geometry, workspace, fifty.view(),
                                                          BtreePageType::InteriorIndex, left_page));
    RequireStatus(root.InsertCell(0U, divider.bytes, left_page, {}, workspace));
    RequireStatus(root.SetRightmostChild(right_page));
  }

  ByteBuffer target_blob{ByteCount{90}};
  std::ranges::fill(target_blob.mutable_view(), std::byte{0x5a});
  std::array<SqlValue, 2> key{
      SqlValue::Integer(50),
      SqlValue::Blob(std::move(target_blob)),
  };
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    RequireStatus(cursor.DeleteIndex(key, scratch, workspace));
  }

  const ByteBuffer root_image = SnapshotPage(*pager, root_page);
  const BtreePageView root =
      TakeValue(BtreePageView::Parse(root_image.view(), root_page, geometry));
  ASSERT_EQ(BtreePageType::InteriorIndex, root.type());
  ASSERT_EQ(1U, root.cell_count());
  const BtreeCellView divider = TakeValue(root.cell(0U));
  EXPECT_EQ(left_page, divider.left_child().value_or(PageNumber{}));
  EXPECT_TRUE(std::ranges::equal(make_record(40).view(), divider.local_payload()));
  EXPECT_EQ(right_page, root.rightmost_child().value_or(PageNumber{}));

  const ByteBuffer left_image = SnapshotPage(*pager, left_page);
  const BtreePageView left =
      TakeValue(BtreePageView::Parse(left_image.view(), left_page, geometry));
  ASSERT_EQ(3U, left.cell_count());
  const std::array<std::int64_t, 3> remaining{10, 20, 30};
  for (std::size_t index = 0U; index < remaining.size(); ++index) {
    EXPECT_TRUE(std::ranges::equal(make_record(remaining[index]).view(),
                                   TakeValue(left.cell(index)).local_payload()));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeDelete, InteriorIndexDeleteStripsTinyLeafPaddingFromThePredecessor) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  PageNumber root_page;
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage root_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage root = TakeValue(MutableBtreePage::Initialize(
        owner, root_allocation.owner_slot, geometry, BtreePageType::InteriorIndex));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    root_page = root.page_number();
    const ByteBuffer one = TakeValue(EncodeRecord(std::array{SqlValue::Integer(1)}, options));
    const FormattedCell one_cell = TakeValue(FillIndexCell(owner, geometry, workspace, one.view(),
                                                           BtreePageType::LeafIndex, std::nullopt));
    ASSERT_EQ(4U, one_cell.bytes.size());
    RequireStatus(left.InsertCell(0U, one_cell.bytes, std::nullopt, {}, workspace));
    const ByteBuffer three = TakeValue(EncodeRecord(std::array{SqlValue::Integer(3)}, options));
    const FormattedCell three_cell = TakeValue(FillIndexCell(
        owner, geometry, workspace, three.view(), BtreePageType::LeafIndex, std::nullopt));
    RequireStatus(right.InsertCell(0U, three_cell.bytes, std::nullopt, {}, workspace));
    const ByteBuffer two = TakeValue(EncodeRecord(std::array{SqlValue::Integer(2)}, options));
    const FormattedCell divider = TakeValue(FillIndexCell(
        owner, geometry, workspace, two.view(), BtreePageType::InteriorIndex, left.page_number()));
    ASSERT_EQ(8U, divider.bytes.size());
    RequireStatus(root.InsertCell(0U, divider.bytes, left.page_number(), {}, workspace));
    RequireStatus(root.SetRightmostChild(right.page_number()));
  }

  std::array<SqlValue, 1> key{SqlValue::Integer(2)};
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    RequireStatus(cursor.DeleteIndex(key, scratch, workspace));
  }
  for (std::int64_t value = 1; value <= 3; ++value) {
    std::array<SqlValue, 1> search{SqlValue::Integer(value)};
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    EXPECT_EQ(value != 2, TakeValue(cursor.SeekIndex(search, scratch)).exact);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeDelete, InteriorIndexDeleteTransfersPredecessorOverflowOwnership) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto make_record = [options](std::int64_t marker, std::size_t blob_size) {
    ByteBuffer blob{ByteCount{blob_size}};
    std::ranges::fill(blob.mutable_view(), std::byte{0x6b});
    std::array<SqlValue, 2> values{
        SqlValue::Integer(marker),
        SqlValue::Blob(std::move(blob)),
    };
    return TakeValue(EncodeRecord(values, options));
  };

  PageNumber root_page;
  PageNumber predecessor_overflow;
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage root_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage root = TakeValue(MutableBtreePage::Initialize(
        owner, root_allocation.owner_slot, geometry, BtreePageType::InteriorIndex));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    root_page = root.page_number();
    const ByteBuffer ten = make_record(10, 4U);
    const FormattedCell ten_cell = TakeValue(FillIndexCell(owner, geometry, workspace, ten.view(),
                                                           BtreePageType::LeafIndex, std::nullopt));
    RequireStatus(left.InsertCell(0U, ten_cell.bytes, std::nullopt, {}, workspace));
    const ByteBuffer forty = make_record(40, 700U);
    const FormattedCell forty_cell = TakeValue(FillIndexCell(
        owner, geometry, workspace, forty.view(), BtreePageType::LeafIndex, std::nullopt));
    predecessor_overflow = forty_cell.first_overflow_page.value_or(PageNumber{});
    ASSERT_NE(PageNumber{}, predecessor_overflow);
    RequireStatus(left.InsertCell(1U, forty_cell.bytes, std::nullopt, {}, workspace));
    const ByteBuffer seventy = make_record(70, 4U);
    const FormattedCell seventy_cell = TakeValue(FillIndexCell(
        owner, geometry, workspace, seventy.view(), BtreePageType::LeafIndex, std::nullopt));
    RequireStatus(right.InsertCell(0U, seventy_cell.bytes, std::nullopt, {}, workspace));
    const ByteBuffer fifty = make_record(50, 4U);
    const FormattedCell divider =
        TakeValue(FillIndexCell(owner, geometry, workspace, fifty.view(),
                                BtreePageType::InteriorIndex, left.page_number()));
    RequireStatus(root.InsertCell(0U, divider.bytes, left.page_number(), {}, workspace));
    RequireStatus(root.SetRightmostChild(right.page_number()));
  }

  ByteBuffer target_blob{ByteCount{4}};
  std::ranges::fill(target_blob.mutable_view(), std::byte{0x6b});
  std::array<SqlValue, 2> key{
      SqlValue::Integer(50),
      SqlValue::Blob(std::move(target_blob)),
  };
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    RequireStatus(cursor.DeleteIndex(key, scratch, workspace));
  }

  ByteBuffer predecessor_blob{ByteCount{700}};
  std::ranges::fill(predecessor_blob.mutable_view(), std::byte{0x6b});
  std::array<SqlValue, 2> predecessor_key{
      SqlValue::Integer(40),
      SqlValue::Blob(std::move(predecessor_blob)),
  };
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    ASSERT_TRUE(TakeValue(cursor.SeekIndex(predecessor_key, scratch)).exact);
    const BtreeCellView predecessor =
        TakeValue(TakeValue(cursor.CurrentPage()).cell(cursor.current_index()));
    EXPECT_EQ(predecessor_overflow, predecessor.first_overflow_page().value_or(PageNumber{}));
  }
  {
    const auto overflow_pin = TakeValue(pager->ReadPage(predecessor_overflow));
    const OverflowPageView overflow =
        TakeValue(OverflowPageView::Parse(overflow_pin.frame().bytes(), geometry));
    EXPECT_TRUE(std::ranges::all_of(overflow.payload(),
                                    [](std::byte value) { return value == std::byte{0x6b}; }));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeLifecycle, CreatesTableAndIndexRoots) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  {
    MutationPageOwner owner{*pager};
    const PageNumber table_root = TakeValue(CreateBtreeRoot(owner, geometry, true));
    const PageNumber index_root = TakeValue(CreateBtreeRoot(owner, geometry, false));
    EXPECT_EQ(PageNumber{2}, table_root);
    EXPECT_EQ(PageNumber{3}, index_root);
    const BtreePageView table = TakeValue(BtreePageView::Parse(
        TakeValue(owner.Frame(TakeValue(owner.Borrow(table_root)))).get().bytes(), table_root,
        geometry));
    const BtreePageView index = TakeValue(BtreePageView::Parse(
        TakeValue(owner.Frame(TakeValue(owner.Borrow(index_root)))).get().bytes(), index_root,
        geometry));
    EXPECT_EQ(BtreePageType::LeafTable, table.type());
    EXPECT_EQ(BtreePageType::LeafIndex, index.type());
    EXPECT_EQ(0U, table.cell_count());
    EXPECT_EQ(0U, index.cell_count());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeLifecycle, ClearsTableAndIndexTreesWhileRetainingTheirRoots) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  PageNumber table_root;
  PageNumber index_root;
  {
    MutationPageOwner owner{*pager};
    table_root = TakeValue(CreateBtreeRoot(owner, geometry, true));
    index_root = TakeValue(CreateBtreeRoot(owner, geometry, false));
  }
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  for (std::int64_t rowid = 1; rowid <= 6; ++rowid) {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, table_root));
    const ByteBuffer payload =
        FilledBuffer(380U, static_cast<std::byte>(static_cast<std::uint8_t>(rowid)));
    RequireStatus(
        cursor.InsertTable(rowid, payload.view(), BtreeInsertMode::InsertOnly, workspace));
  }
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  for (std::uint8_t marker = 1U; marker <= 12U; ++marker) {
    ByteBuffer blob{ByteCount{90}};
    std::ranges::fill(blob.mutable_view(), static_cast<std::byte>(marker));
    std::array<SqlValue, 1> key{SqlValue::Blob(std::move(blob))};
    const ByteBuffer record = TakeValue(EncodeRecord(key, options));
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, index_root, columns, options));
    ResizablePayloadScratch scratch;
    RequireStatus(
        cursor.InsertIndex(record.view(), key, BtreeInsertMode::InsertOnly, scratch, workspace));
  }

  {
    MutationPageOwner owner{*pager};
    EXPECT_EQ(6U, TakeValue(ClearBtree(owner, geometry, table_root)));
  }
  {
    MutationPageOwner owner{*pager};
    EXPECT_EQ(12U, TakeValue(ClearBtree(owner, geometry, index_root)));
  }
  const ByteBuffer table_image = SnapshotPage(*pager, table_root);
  const ByteBuffer index_image = SnapshotPage(*pager, index_root);
  const BtreePageView table =
      TakeValue(BtreePageView::Parse(table_image.view(), table_root, geometry));
  const BtreePageView index =
      TakeValue(BtreePageView::Parse(index_image.view(), index_root, geometry));
  EXPECT_EQ(BtreePageType::LeafTable, table.type());
  EXPECT_EQ(BtreePageType::LeafIndex, index.type());
  EXPECT_EQ(0U, table.cell_count());
  EXPECT_EQ(0U, index.cell_count());
  EXPECT_GT(Load32(SnapshotPage(*pager, PageNumber{1}).view(), 36U), 0U);
  RequireStatus(pager->Rollback());
}

TEST(BtreeLifecycle, DropsAndReusesANonPageOneRoot) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  PageNumber root_page;
  {
    MutationPageOwner owner{*pager};
    root_page = TakeValue(CreateBtreeRoot(owner, geometry, true));
  }
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  for (std::int64_t rowid = 1; rowid <= 2; ++rowid) {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, root_page));
    const ByteBuffer payload =
        FilledBuffer(380U, static_cast<std::byte>(static_cast<std::uint8_t>(rowid)));
    RequireStatus(
        cursor.InsertTable(rowid, payload.view(), BtreeInsertMode::InsertOnly, workspace));
  }

  {
    MutationPageOwner owner{*pager};
    RequireStatus(DropBtree(owner, geometry, root_page));
  }
  std::array<PageNumber, 3> reused_roots{};
  {
    MutationPageOwner owner{*pager};
    for (PageNumber& reused : reused_roots) {
      reused = TakeValue(CreateBtreeRoot(owner, geometry, false));
    }
  }
  EXPECT_NE(reused_roots.end(), std::ranges::find(reused_roots, root_page));
  const ByteBuffer root_image = SnapshotPage(*pager, root_page);
  const BtreePageView root =
      TakeValue(BtreePageView::Parse(root_image.view(), root_page, geometry));
  EXPECT_EQ(BtreePageType::LeafIndex, root.type());
  EXPECT_EQ(0U, root.cell_count());
  RequireStatus(pager->Rollback());
}

TEST(BtreeLifecycle, RejectsAChildCycleBeforeClearingTheRoot) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  PageNumber root_page;
  {
    MutationPageOwner owner{*pager};
    root_page = TakeValue(CreateBtreeRoot(owner, geometry, true));
    const std::size_t root_slot = TakeValue(owner.Borrow(root_page));
    MutableBtreePage root = TakeValue(MutableBtreePage::Open(owner, root_slot, geometry));
    RequireStatus(root.Zero(BtreePageType::InteriorTable));
    RequireStatus(root.SetRightmostChild(root_page));
  }
  const ByteBuffer before = SnapshotPage(*pager, root_page);
  {
    MutationPageOwner owner{*pager};
    const auto cleared = ClearBtree(owner, geometry, root_page);
    ASSERT_FALSE(cleared.has_value());
    EXPECT_EQ(ErrorCode::Corruption, cleared.error().code());
  }
  EXPECT_TRUE(std::ranges::equal(before.view(), SnapshotPage(*pager, root_page).view()));
  EXPECT_FALSE(pager->write_failure_code().has_value());
  RequireStatus(pager->Rollback());
}

TEST(BtreeLifecycle, RejectsDroppingAnExternallyPinnedRootBeforeFreelistMutation) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  PageNumber root_page;
  {
    MutationPageOwner owner{*pager};
    root_page = TakeValue(CreateBtreeRoot(owner, geometry, true));
    const AllocatedBtreePage spare = TakeValue(AllocateBtreePage(owner, geometry));
    RequireStatus(FreeBtreePage(owner, geometry, spare.page_number));
  }
  const ByteBuffer page_one_before = SnapshotPage(*pager, PageNumber{1});
  const ByteBuffer root_before = SnapshotPage(*pager, root_page);
  {
    const auto external = TakeValue(pager->ReadPage(root_page));
    MutationPageOwner owner{*pager};
    const auto dropped = DropBtree(owner, geometry, root_page);
    ASSERT_FALSE(dropped.has_value());
    EXPECT_EQ(ErrorCode::Busy, dropped.error().code());
    EXPECT_EQ(root_page, external.frame().page_number());
  }
  EXPECT_TRUE(
      std::ranges::equal(page_one_before.view(), SnapshotPage(*pager, PageNumber{1}).view()));
  EXPECT_TRUE(std::ranges::equal(root_before.view(), SnapshotPage(*pager, root_page).view()));
  EXPECT_FALSE(pager->write_failure_code().has_value());
  RequireStatus(pager->Rollback());
}

TEST(BtreeLifecycle, RejectsClearingAnExternallyPinnedOverflowPage) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  PageNumber root_page;
  {
    MutationPageOwner owner{*pager};
    root_page = TakeValue(CreateBtreeRoot(owner, geometry, true));
  }
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const ByteBuffer payload = FilledBuffer(2'000U, std::byte{0x5a});
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, root_page));
    RequireStatus(cursor.InsertTable(7, payload.view(), BtreeInsertMode::InsertOnly, workspace));
  }
  PageNumber overflow_page;
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, root_page));
    ASSERT_TRUE(TakeValue(cursor.SeekTable(7)).exact);
    overflow_page = TakeValue(TakeValue(cursor.CurrentPage()).cell(cursor.current_index()))
                        .first_overflow_page()
                        .value_or(PageNumber{});
    ASSERT_NE(PageNumber{}, overflow_page);
  }
  const ByteBuffer page_one_before = SnapshotPage(*pager, PageNumber{1});
  const ByteBuffer root_before = SnapshotPage(*pager, root_page);
  {
    const auto external = TakeValue(pager->ReadPage(overflow_page));
    MutationPageOwner owner{*pager};
    const auto cleared = ClearBtree(owner, geometry, root_page);
    ASSERT_FALSE(cleared.has_value());
    EXPECT_EQ(ErrorCode::Busy, cleared.error().code());
    EXPECT_EQ(overflow_page, external.frame().page_number());
  }
  EXPECT_TRUE(
      std::ranges::equal(page_one_before.view(), SnapshotPage(*pager, PageNumber{1}).view()));
  EXPECT_TRUE(std::ranges::equal(root_before.view(), SnapshotPage(*pager, root_page).view()));
  EXPECT_FALSE(pager->write_failure_code().has_value());
  RequireStatus(pager->Rollback());
}

TEST(WritableCursor, SeeksTableRowsAndRetainsThePath) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  BuildTableChain(*pager, 3U);
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));

    const TableSeekResult found = TakeValue(cursor.SeekTable(1));

    EXPECT_TRUE(found.exact);
    EXPECT_EQ(0, found.comparison);
    EXPECT_EQ(0U, found.insertion_index);
    EXPECT_EQ(3U, found.tree_depth);
    EXPECT_EQ(3U, cursor.depth());
    EXPECT_EQ(3U, owner.size());
    RequireStatus(cursor.PromoteCurrent());
    EXPECT_TRUE(owner.IsWritable(cursor.current_owner_slot()));
    RequireStatus(cursor.MoveToParent());
    EXPECT_EQ(2U, cursor.depth());
    EXPECT_EQ(2U, owner.size());
  }
  RequireStatus(pager->Rollback());
}

TEST(WritableCursor, AcceptsTwentyLevelsAndRejectsTwentyOne) {
  {
    test::WritePagerFixedVfs vfs{false};
    auto database = OpenInitialized<BtreeDatabase>(vfs);
    Pager* const pager = database == nullptr ? nullptr : &database->pager();
    ASSERT_NE(nullptr, pager);
    BuildTableChain(*pager, kMaximumBtreeDepth);
    RequireStatus(pager->BeginWrite());
    {
      MutationPageOwner owner{*pager};
      WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
      EXPECT_TRUE(TakeValue(cursor.SeekTable(1)).exact);
      EXPECT_EQ(kMaximumBtreeDepth, cursor.depth());
    }
    RequireStatus(pager->Rollback());
  }
  {
    test::WritePagerFixedVfs vfs{false};
    auto database = OpenInitialized<BtreeDatabase>(vfs);
    Pager* const pager = database == nullptr ? nullptr : &database->pager();
    ASSERT_NE(nullptr, pager);
    BuildTableChain(*pager, kMaximumBtreeDepth + 1U);
    RequireStatus(pager->BeginWrite());
    {
      MutationPageOwner owner{*pager};
      WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
      const auto too_deep = cursor.SeekTable(1);
      ASSERT_FALSE(too_deep.has_value());
      EXPECT_EQ(ErrorCode::Corruption, too_deep.error().code());
      EXPECT_EQ(BtreeCursorPhase::Fault, cursor.state());
    }
    RequireStatus(pager->Rollback());
  }
}

TEST(BtreeIndexSearch, PreservesNativeVisitOrderCandidateAndInsertionSlots) {
  constexpr std::array<std::int64_t, 3> keys{2, 4, 6};
  struct Search {
    std::int64_t key;
    std::size_t candidate;
    std::size_t insertion;
    int comparison;
    std::vector<std::size_t> visits;
  };
  const std::array cases{
      Search{1, 0, 0, 1, {1, 0}},  Search{2, 0, 0, 0, {1, 0}}, Search{3, 0, 1, -1, {1, 0}},
      Search{4, 1, 1, 0, {1}},     Search{5, 2, 2, 1, {1, 2}}, Search{6, 2, 2, 0, {1, 2}},
      Search{7, 2, 3, -1, {1, 2}},
  };
  for (const auto& expected : cases) {
    SCOPED_TRACE(expected.key);
    std::vector<std::size_t> visits;
    const auto found = TakeValue(
        SearchIndexCells(keys.size(), [&](std::size_t index) -> Result<std::weak_ordering> {
          visits.push_back(index);
          const auto comparison = keys[index] <=> expected.key;
          if (comparison < 0) {
            return std::weak_ordering::less;
          }
          if (comparison > 0) {
            return std::weak_ordering::greater;
          }
          return std::weak_ordering::equivalent;
        }));
    EXPECT_EQ(expected.candidate, found.cell_index);
    EXPECT_EQ(expected.insertion, found.insertion_index);
    EXPECT_EQ(expected.comparison, found.comparison);
    EXPECT_EQ(expected.visits, visits);
  }
}

TEST(BtreeIndexSearch, DoesNotCompareEmptyInputOrRetryAfterTheFirstError) {
  std::size_t comparisons = 0;
  const auto fail = [&](std::size_t) -> Result<std::weak_ordering> {
    ++comparisons;
    return std::unexpected(Error::Create(ErrorCode::Io, "injected index comparison failure"));
  };
  const auto empty = TakeValue(SearchIndexCells(0, fail));
  EXPECT_EQ(0U, comparisons);
  EXPECT_EQ(0U, empty.cell_index);
  EXPECT_EQ(0U, empty.insertion_index);
  EXPECT_EQ(-1, empty.comparison);
  const auto failed = SearchIndexCells(3, fail);
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_EQ("injected index comparison failure", failed.error().message());
  EXPECT_EQ(1U, comparisons);
}

TEST(BtreeIndexSearch, StartsAtTheNativeLowerMiddleForEvenCellCounts) {
  constexpr std::array<std::int64_t, 4> keys{2, 4, 6, 8};
  std::vector<std::size_t> visits;
  const auto found =
      TakeValue(SearchIndexCells(keys.size(), [&](std::size_t index) -> Result<std::weak_ordering> {
        visits.push_back(index);
        return keys[index] < 4   ? std::weak_ordering::less
               : keys[index] > 4 ? std::weak_ordering::greater
                                 : std::weak_ordering::equivalent;
      }));
  EXPECT_EQ((std::vector<std::size_t>{1}), visits);
  EXPECT_EQ(1U, found.cell_index);
  EXPECT_EQ(1U, found.insertion_index);
  EXPECT_EQ(0, found.comparison);
}

TEST(WritableCursor, RetainsOpenedIndexOrdersAndCodecAfterTheirInputOwnerExpires) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::One};
  ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  BtreeWriteWorkspace workspace = TakeValue(BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view()));
  PageNumber root_page;
  {
    MutationPageOwner owner{*pager};
    root_page = TakeValue(CreateBtreeRoot(owner, geometry, false));
  }
  {
    MutationPageOwner retained_owner{*pager};
    std::optional<WritableCursor> retained;
    {
      const std::array columns{
          IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending,
                           IndexNullPlacement::Last},
      };
      auto comparison_info = TakeValue(IndexComparisonInfo::CopyOf(columns));
      {
        MutationPageOwner owner{*pager};
        auto cursor = TakeValue(
            WritableCursor::OpenIndex(*database, owner, root_page, comparison_info, options));
        ResizablePayloadScratch scratch;
        for (const auto text : {"a", "c", "B"}) {
          const std::array key{SqlValue::Text(text)};
          const ByteBuffer record = TakeValue(EncodeRecord(key, options));
          RequireStatus(cursor.InsertIndex(record.view(), key, BtreeInsertMode::InsertOnly, scratch,
                                           workspace));
        }
      }
      retained.emplace(TakeValue(WritableCursor::OpenIndex(*database, retained_owner, root_page,
                                                           std::move(comparison_info), options)));
      const std::size_t pins = pager->cache_pin_count();
      const auto missing =
          WritableCursor::OpenIndex(*database, retained_owner, root_page, comparison_info, options);
      ASSERT_FALSE(missing.has_value());
      EXPECT_EQ(ErrorCode::Misuse, missing.error().code());
      EXPECT_EQ(pins, pager->cache_pin_count());
    }
    ASSERT_TRUE(retained.has_value());
    EXPECT_EQ(RecordSchemaFormat::One, retained->record_options().schema_format);
    const auto retained_columns = retained->IndexColumns();
    ASSERT_EQ(1U, retained_columns.size());
    ASSERT_NE(nullptr, retained_columns.data());
    EXPECT_EQ(&NoCaseCollation(), &retained_columns[0].collation());
    EXPECT_EQ(IndexSortDirection::Descending, retained_columns[0].direction());
    EXPECT_EQ(IndexNullPlacement::Last, retained_columns[0].null_placement());
    ResizablePayloadScratch scratch;
    const auto found = TakeValue(retained->SeekIndex(std::array{SqlValue::Text("b")}, scratch));
    EXPECT_TRUE(found.exact);
    EXPECT_EQ(0, found.comparison);
  }
  RequireStatus(pager->Rollback());
}

TEST(WritableCursor, UsesNativeColdIndexCandidateForAnAbsentKey) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  BtreeWriteWorkspace workspace = TakeValue(BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view()));
  PageNumber root_page;
  {
    MutationPageOwner owner{*pager};
    root_page = TakeValue(CreateBtreeRoot(owner, geometry, false));
    const std::size_t slot = TakeValue(owner.Borrow(root_page));
    MutableBtreePage root = TakeValue(MutableBtreePage::Open(owner, slot, geometry));
    for (std::size_t index = 0; index < 3U; ++index) {
      const auto rowid = static_cast<std::int64_t>(index + 1U);
      const ByteBuffer record = TakeValue(EncodeRecord(
          std::array{SqlValue::Integer(rowid * 2), SqlValue::Integer(rowid)}, options));
      const FormattedCell cell = TakeValue(FillIndexCell(owner, geometry, workspace, record.view(),
                                                         BtreePageType::LeafIndex, std::nullopt));
      RequireStatus(root.InsertCell(index, cell.bytes, std::nullopt, {}, workspace));
    }
  }
  {
    MutationPageOwner owner{*pager};
    const std::array columns{IndexColumnOrder{BinaryCollation()},
                             IndexColumnOrder{BinaryCollation()}};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    instrumentation::CounterCollection values_work;
#endif

    const auto sought = [&] {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
      const instrumentation::ScopedCounterCollection scope{values_work};
#endif
      return TakeValue(cursor.SeekIndex(std::array{SqlValue::Integer(3)}, scratch));
    }();

    EXPECT_FALSE(sought.exact);
    EXPECT_EQ(-1, sought.comparison);
    EXPECT_EQ(1U, sought.insertion_index);
    EXPECT_EQ(1U, sought.tree_depth);
    const auto cell = TakeValue(TakeValue(cursor.CurrentPage()).cell(cursor.current_index()));
    const auto record = TakeValue(RecordView::Parse(cell.local_payload(), options));
    EXPECT_EQ(2, TakeValue(record.field(0)).integer_value());
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    EXPECT_EQ(2U, values_work.Value(instrumentation::Counter::BtreeComparisons));
#endif
    const ByteBuffer encoded =
        TakeValue(EncodeRecord(std::array{SqlValue::Integer(3), SqlValue::Integer(4)}, options));
    const auto key = TakeValue(RecordView::Parse(encoded.view(), options));
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    instrumentation::CounterCollection record_work;
#endif
    const auto encoded_seek = [&] {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
      const instrumentation::ScopedCounterCollection scope{record_work};
#endif
      return TakeValue(cursor.SeekIndexRecord(key, scratch));
    }();
    EXPECT_FALSE(encoded_seek.exact);
    EXPECT_EQ(-1, encoded_seek.comparison);
    EXPECT_EQ(1U, encoded_seek.insertion_index);
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    EXPECT_EQ(2U, record_work.Value(instrumentation::Counter::BtreeComparisons));
#endif
  }
  RequireStatus(pager->Rollback());
}

TEST(WritableCursor, SeeksInteriorAndLeafIndexEntriesWithSharedRecordComparison) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  for (std::uint32_t page = 2U; page <= 4U; ++page) {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{page}, allocated.frame().page_number());
  }
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  const ByteBuffer ten = TakeValue(EncodeRecord(std::array{SqlValue::Integer(10)}, options));
  const ByteBuffer fifty = TakeValue(EncodeRecord(std::array{SqlValue::Integer(50)}, options));
  const ByteBuffer seventy = TakeValue(EncodeRecord(std::array{SqlValue::Integer(70)}, options));
  {
    auto root = TakeValue(pager->WritePage(PageNumber{2}));
    WriteIndexPage(root.mutable_bytes().value(), BtreePageType::InteriorIndex, fifty.view(),
                   PageNumber{3}, PageNumber{4});
  }
  {
    auto left = TakeValue(pager->WritePage(PageNumber{3}));
    WriteIndexPage(left.mutable_bytes().value(), BtreePageType::LeafIndex, ten.view());
  }
  {
    auto right = TakeValue(pager->WritePage(PageNumber{4}));
    WriteIndexPage(right.mutable_bytes().value(), BtreePageType::LeafIndex, seventy.view());
  }
  {
    auto page_one = TakeValue(pager->WritePage(PageNumber{1}));
    Store32(page_one.mutable_bytes().value(), 28U, 4U);
  }
  RequireStatus(pager->Commit());
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const std::array<IndexColumnOrder, 1> columns{
        IndexColumnOrder{BinaryCollation()},
    };
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, PageNumber{2}, columns, options));
    ResizablePayloadScratch scratch;

    const IndexSeekResult interior =
        TakeValue(cursor.SeekIndex(std::array{SqlValue::Integer(50)}, scratch));
    EXPECT_TRUE(interior.exact);
    EXPECT_EQ(1U, interior.tree_depth);

    const IndexSeekResult leaf =
        TakeValue(cursor.SeekIndex(std::array{SqlValue::Integer(70)}, scratch));
    EXPECT_TRUE(leaf.exact);
    EXPECT_EQ(2U, leaf.tree_depth);

    const IndexSeekResult gap =
        TakeValue(cursor.SeekIndex(std::array{SqlValue::Integer(55)}, scratch));
    EXPECT_FALSE(gap.exact);
    EXPECT_EQ(1, gap.comparison);
    EXPECT_EQ(0U, gap.insertion_index);
    EXPECT_EQ(2U, gap.tree_depth);
    EXPECT_EQ(2U, owner.size());
  }
  RequireStatus(pager->Rollback());
}

TEST(WritableCursor, SeeksOverflowIndexEntriesAndRejectsPathAliasing) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  const RecordCodecOptions options{.schema_format = RecordSchemaFormat::Four};
  ByteBuffer blob{ByteCount{700}};
  std::ranges::fill(blob.mutable_view(), std::byte{0x5a});
  std::array<SqlValue, 1> key{SqlValue::Blob(std::move(blob))};
  const ByteBuffer record = TakeValue(EncodeRecord(key, options));
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  const std::size_t local = IndexLocalPayload(record.size().value(), geometry);

  RequireStatus(pager->BeginWrite());
  for (std::uint32_t page = 2U; page <= 4U; ++page) {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{page}, allocated.frame().page_number());
  }
  {
    auto root = TakeValue(pager->WritePage(PageNumber{2}));
    WriteOverflowIndexLeaf(root.mutable_bytes().value(), record.view(), PageNumber{3}, geometry);
  }
  {
    auto first = TakeValue(pager->WritePage(PageNumber{3}));
    std::ranges::fill(first.mutable_bytes().value(), std::byte{0});
    Store32(first.mutable_bytes().value(), 0U, 4U);
    const std::size_t count =
        std::min(geometry.overflow_payload_capacity().value(), record.size().value() - local);
    std::ranges::copy(
        record.view().subspan(local, count),
        first.mutable_bytes().value().begin() + static_cast<std::ptrdiff_t>(sizeof(std::uint32_t)));
  }
  {
    auto second = TakeValue(pager->WritePage(PageNumber{4}));
    std::ranges::fill(second.mutable_bytes().value(), std::byte{0});
    const std::size_t first_count =
        std::min(geometry.overflow_payload_capacity().value(), record.size().value() - local);
    std::ranges::copy(record.view().subspan(local + first_count),
                      second.mutable_bytes().value().begin() +
                          static_cast<std::ptrdiff_t>(sizeof(std::uint32_t)));
  }
  {
    auto page_one = TakeValue(pager->WritePage(PageNumber{1}));
    Store32(page_one.mutable_bytes().value(), 28U, 4U);
  }
  RequireStatus(pager->Commit());

  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, PageNumber{2}, columns, options));
    ResizablePayloadScratch scratch;
    const IndexSeekResult found = TakeValue(cursor.SeekIndex(key, scratch));
    EXPECT_TRUE(found.exact);
    EXPECT_EQ(record.size().value(), scratch.size());
    EXPECT_EQ(1U, owner.size());
  }
  RequireStatus(pager->Rollback());

  RequireStatus(pager->BeginWrite());
  {
    auto root = TakeValue(pager->WritePage(PageNumber{2}));
    const auto parsed =
        TakeValue(BtreePageView::Parse(root.frame().bytes(), PageNumber{2}, geometry));
    const auto cell = TakeValue(parsed.cell(0));
    ASSERT_TRUE(cell.first_overflow_page().has_value());
    const std::size_t pointer_offset = TakeValue(parsed.cell_offset(0)).value() +
                                       cell.encoded_size().value() - sizeof(std::uint32_t);
    Store32(root.mutable_bytes().value(), pointer_offset, 2U);
  }
  RequireStatus(pager->Commit());
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, PageNumber{2}, columns, options));
    ResizablePayloadScratch scratch;
    const auto aliased = cursor.SeekIndex(key, scratch);
    ASSERT_FALSE(aliased.has_value());
    EXPECT_EQ(ErrorCode::Corruption, aliased.error().code());
    EXPECT_EQ(1U, owner.size());
  }
  RequireStatus(pager->Rollback());
}

TEST(WritableCursor, RejectsAnAncestorCycleWithoutAcquiringAnotherPin) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    auto root = TakeValue(pager->WritePage(PageNumber{1}));
    WriteTableInterior(root.mutable_bytes().value(), true, PageNumber{1}, PageNumber{1}, 100);
  }
  RequireStatus(pager->Commit());
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));

    const auto cycle = cursor.SeekTable(1);

    ASSERT_FALSE(cycle.has_value());
    EXPECT_EQ(ErrorCode::Corruption, cycle.error().code());
    EXPECT_EQ(1U, owner.size());
    EXPECT_EQ(BtreeCursorPhase::Fault, cursor.state());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceRejectsCorruptOverlappingCellPointersWithoutOob) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  ByteBuffer parent_overflow{geometry.page_size()};
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(InsertTableLeafCell(left, 0U, TableLeafSpec{.rowid = 1, .payload_size = 100U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(right, 0U, TableLeafSpec{.rowid = 2, .payload_size = 10U}, {},
                                      workspace));
    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), 1);
    RequireStatus(parent.InsertCell(0U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));

    // Corrupt `left` so 10 cell pointers all alias the single 100-byte cell while
    // keeping first_freeblock == 0 and a plausible header cell_content_offset.
    {
      MutableByteView lb = TakeValue(owner.MutableBytes(left_allocation.owner_slot));
      const std::uint16_t orig_ptr =
          LoadBigEndian<std::uint16_t>(std::span<const std::byte, 2>{lb.data() + 8U, 2U});
      Store16(lb, 3U, 10U);
      for (std::size_t i = 0U; i < 10U; ++i) {
        Store16(lb, 8U + i * 2U, orig_ptr);
      }
      TakeValue(owner.Frame(left_allocation.owner_slot)).get().SetHeaderHint({});
    }
    owner.Release(left_allocation.owner_slot);

    const Status status = MutableBtreePage::BalanceNonroot(
        parent, right, 1U, parent_overflow.mutable_view(), workspace, false);
    ASSERT_FALSE(status.has_value());
    EXPECT_EQ(ErrorCode::Corruption, status.error().code());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceShallowsNonEmptyChildWithoutPlantingHintOnFreedFreelistPage) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  ByteBuffer parent_overflow{geometry.page_size()};
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage root_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage child_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage root = TakeValue(MutableBtreePage::Initialize(
        owner, root_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage child = TakeValue(MutableBtreePage::Initialize(
        owner, child_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(InsertTableLeafCell(child, 0U, TableLeafSpec{.rowid = 1, .payload_size = 24U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(child, 1U, TableLeafSpec{.rowid = 2, .payload_size = 24U}, {},
                                      workspace));
    RequireStatus(root.SetRightmostChild(child.page_number()));

    RequireStatus(MutableBtreePage::BalanceNonroot(root, child, 0U, parent_overflow.mutable_view(),
                                                   workspace, true));

    // The freed child became a freelist trunk page and must NOT have a stale leaf HeaderHint.
    const auto freed_frame_ref = TakeValue(owner.Frame(child_allocation.owner_slot));
    const PageFrame& freed_frame = freed_frame_ref.get();
    EXPECT_EQ(0U, freed_frame.header_hint().key);
    // The shallowed root is now a 2-cell LeafTable with a valid HeaderHint.
    const auto root_frame_ref = TakeValue(owner.Frame(root_allocation.owner_slot));
    const PageFrame& root_frame = root_frame_ref.get();
    EXPECT_EQ(BtreePageView::HeaderHintKey(root.page_number(), geometry),
              root_frame.header_hint().key);
    const BtreePageView root_view =
        TakeValue(BtreePageView::Parse(root_frame.bytes(), root.page_number(), geometry));
    EXPECT_EQ(BtreePageType::LeafTable, root_view.type());
    EXPECT_EQ(2U, root_view.cell_count());
  }
  RequireStatus(pager->Rollback());
}

TEST(CellArray, LazyAppendComputesSizesOnDemandAndRejectsOutOfRangePointers) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage alloc = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage page = TakeValue(
        MutableBtreePage::Initialize(owner, alloc.owner_slot, geometry, BtreePageType::LeafIndex));
    for (std::size_t i = 0U; i < 6U; ++i) {
      std::array<std::byte, 12> cell{};
      cell[0] = std::byte{11};
      cell[1] = std::byte{3};
      cell[2] = std::byte{1};
      cell[3] = std::byte{1};
      cell[4] = static_cast<std::byte>(i + 1U);
      cell[5] = static_cast<std::byte>(i + 10U);
      RequireStatus(page.InsertCell(i, ByteView{cell}, std::nullopt, {}, workspace));
    }

    const ByteView bytes = TakeValue(owner.Frame(alloc.owner_slot)).get().bytes();
    const BtreePageView view = TakeValue(BtreePageView::Parse(bytes, page.page_number(), geometry));
    CellArray lazy = TakeValue(CellArray::CreateFromWorkspace(geometry, workspace));
    RequireStatus(lazy.AppendPageLazy(bytes, page.page_number(), view));
    ASSERT_EQ(6U, lazy.size());
    for (std::size_t i = 0U; i < 6U; ++i) {
      EXPECT_EQ(0U, lazy.locator(i).size);
    }
    EXPECT_EQ(12U, TakeValue(lazy.EnsureCellSize(3U)));
    EXPECT_EQ(12U, lazy.locator(3U).size);
    EXPECT_EQ(0U, lazy.locator(0U).size);
    EXPECT_EQ(72U, TakeValue(lazy.PopulateCellSizes(0U, 6U)));
    for (std::size_t i = 0U; i < 6U; ++i) {
      EXPECT_EQ(12U, lazy.locator(i).size);
    }
    lazy.ReturnToWorkspace(workspace);

    // Corrupt a cell pointer below cell_content_offset and confirm AppendPageLazy rejects it.
    MutableByteView bad = TakeValue(owner.MutableBytes(alloc.owner_slot));
    Store16(bad, 8U, 4U);
    CellArray lazy_bad = TakeValue(CellArray::CreateFromWorkspace(geometry, workspace));
    const Status bad_status = lazy_bad.AppendPageLazy(ByteView{bad}, page.page_number(), view);
    ASSERT_FALSE(bad_status.has_value());
    EXPECT_EQ(ErrorCode::Corruption, bad_status.error().code());
    lazy_bad.ReturnToWorkspace(workspace);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeWriterInternal, MutationPageOwnerReleaseAllPreservesRootMruAndResetsForReuse) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = test::OpenWriteDatabase<Pager>(vfs, 1U);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  RequireStatus(test::InitializeEmptyBtreeImage(*pager));
  RequireStatus(pager->Commit());
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));

  MutationPageOwner owner{*pager};
  const AllocatedBtreePage root_alloc = TakeValue(AllocateBtreePage(owner, geometry));
  const AllocatedBtreePage leaf_alloc = TakeValue(AllocateBtreePage(owner, geometry));
  static_cast<void>(TakeValue(MutableBtreePage::Initialize(owner, root_alloc.owner_slot, geometry,
                                                           BtreePageType::LeafTable)));
  static_cast<void>(TakeValue(MutableBtreePage::Initialize(owner, leaf_alloc.owner_slot, geometry,
                                                           BtreePageType::LeafTable)));
  ASSERT_EQ(3U, owner.size());
  owner.ReleaseAll();
  EXPECT_EQ(0U, owner.size());

  // Commit so both pages are clean on disk, then re-acquire them via ResetForReuse() and verify
  // ReleaseAll() unpins in reverse slot order so slot 0 (root_alloc) stays MRU in the 1-page cache.
  RequireStatus(pager->Commit());
  RequireStatus(pager->BeginWrite());
  owner.ResetForReuse(*pager, nullptr);
  EXPECT_EQ(0U, owner.size());
  const std::size_t slot0 = TakeValue(owner.AcquireRead(root_alloc.page_number));
  const std::size_t slot1 = TakeValue(owner.AcquireRead(leaf_alloc.page_number));
  EXPECT_EQ(0U, slot0);
  EXPECT_EQ(1U, slot1);
  EXPECT_EQ(2U, owner.size());
  owner.ReleaseAll();
  EXPECT_EQ(0U, owner.size());
  EXPECT_NE(nullptr, pager->TryPeekCachedFrame(root_alloc.page_number));
  EXPECT_EQ(nullptr, pager->TryPeekCachedFrame(leaf_alloc.page_number));

  const std::size_t reopened_slot = TakeValue(owner.AcquireWrite(root_alloc.page_number));
  EXPECT_EQ(1U, owner.size());
  EXPECT_TRUE(owner.IsWritable(reopened_slot));
  owner.ReleaseAll();
  EXPECT_EQ(0U, owner.size());
  RequireStatus(pager->Rollback());
}

TEST(BtreeLifecycle, FreeBtreePageRejectsDuplicateAndCorruptTrunkLeafEntries) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));

  PageNumber trunk_page{};
  PageNumber leaf_page{};
  PageNumber spare_page{};
  {
    MutationPageOwner owner{*pager};
    trunk_page = TakeValue(AllocateBtreePage(owner, geometry)).page_number;
    leaf_page = TakeValue(AllocateBtreePage(owner, geometry)).page_number;
    spare_page = TakeValue(AllocateBtreePage(owner, geometry)).page_number;
    RequireStatus(FreeBtreePage(owner, geometry, trunk_page));
    RequireStatus(FreeBtreePage(owner, geometry, leaf_page));

    const Status dup = FreeBtreePage(owner, geometry, leaf_page);
    ASSERT_FALSE(dup.has_value());
    EXPECT_EQ(ErrorCode::Corruption, dup.error().code());
  }
  RequireStatus(pager->Rollback());

  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    trunk_page = TakeValue(AllocateBtreePage(owner, geometry)).page_number;
    leaf_page = TakeValue(AllocateBtreePage(owner, geometry)).page_number;
    spare_page = TakeValue(AllocateBtreePage(owner, geometry)).page_number;
    RequireStatus(FreeBtreePage(owner, geometry, trunk_page));
    RequireStatus(FreeBtreePage(owner, geometry, leaf_page));
  }
  {
    MutationPageOwner owner{*pager};
    const std::size_t trunk_slot = TakeValue(owner.AcquireWrite(trunk_page));
    MutableByteView trunk_bytes = TakeValue(owner.MutableBytes(trunk_slot));
    StoreBigEndian<std::uint32_t>(trunk_bytes.subspan<8U, 4U>(), 0xFFFFFFFFU);
  }
  {
    MutationPageOwner owner{*pager};
    const Status bad_leaf = FreeBtreePage(owner, geometry, spare_page);
    ASSERT_FALSE(bad_leaf.has_value());
    EXPECT_EQ(ErrorCode::Corruption, bad_leaf.error().code());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeLifecycle, ClearBtreeFastLeafScanFreesOverflowAndRejectsCorruptCell) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer scratch{geometry.page_size()};
  BtreeWriteWorkspace workspace =
      TakeValue(BtreeWriteWorkspace::Create(geometry.page_size(), scratch.mutable_view()));

  PageNumber root_page{};
  const std::array<std::int64_t, 6> rowids{1, 200, 30'000, 3'000'000, 500'000'000LL, 500'000'001LL};
  {
    MutationPageOwner owner{*pager};
    root_page = TakeValue(CreateBtreeRoot(owner, geometry, true));
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, root_page));
    for (std::size_t i = 0U; i < rowids.size(); ++i) {
      const std::size_t len = (i == 2U) ? 140U : (i == 4U ? 1'600U : 24U);
      const ByteBuffer payload =
          FilledBuffer(len, static_cast<std::byte>(static_cast<std::uint8_t>(0x30U + i)));
      RequireStatus(
          cursor.InsertTable(rowids[i], payload.view(), BtreeInsertMode::InsertOnly, workspace));
    }
  }
  {
    MutationPageOwner owner{*pager};
    const std::uint64_t cleared = TakeValue(ClearBtree(owner, geometry, root_page));
    EXPECT_EQ(rowids.size(), cleared);
  }
  const ByteBuffer p1 = SnapshotPage(*pager, PageNumber{1});
  EXPECT_GT(LoadBigEndian<std::uint32_t>(p1.view().subspan<36U, 4U>()), 0U);
  RequireStatus(pager->Rollback());

  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    root_page = TakeValue(CreateBtreeRoot(owner, geometry, true));
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, root_page));
    const ByteBuffer payload = FilledBuffer(20U, std::byte{0x41});
    RequireStatus(cursor.InsertTable(1, payload.view(), BtreeInsertMode::InsertOnly, workspace));
  }
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(root_page));
    MutableByteView bytes = TakeValue(owner.MutableBytes(slot));
    const std::uint16_t off = LoadBigEndian<std::uint16_t>(bytes.subspan<8U, 2U>());
    bytes[off] = static_cast<std::byte>(0x7FU);
    const auto cleared = ClearBtree(owner, geometry, root_page);
    ASSERT_FALSE(cleared.has_value());
    EXPECT_EQ(ErrorCode::Corruption, cleared.error().code());
  }
  RequireStatus(pager->Rollback());
}

TEST(WriterInternalTest, SwarTextLeafSampleUpdatesMatchScalarReference) {
  auto pack7 = [](const std::array<std::uint16_t, 7>& v) {
    const std::uint64_t lo =
        static_cast<std::uint64_t>(v[0]) | (static_cast<std::uint64_t>(v[1]) << 16U) |
        (static_cast<std::uint64_t>(v[2]) << 32U) | (static_cast<std::uint64_t>(v[3]) << 48U);
    const std::uint64_t hi = static_cast<std::uint64_t>(v[4]) |
                             (static_cast<std::uint64_t>(v[5]) << 16U) |
                             (static_cast<std::uint64_t>(v[6]) << 32U);
    PageFrame::IndexPivotHint hint{};
    hint.cell_count = static_cast<std::uint16_t>(v[6] + 1U);
    hint.pivots[4] = 42;
    hint.pivots[9] = std::bit_cast<std::int64_t>(lo);
    hint.pivots[10] = std::bit_cast<std::int64_t>(hi);
    return hint;
  };
  const std::array<std::array<std::uint16_t, 7>, 3> kSampleSets = {{
      {1U, 2U, 3U, 4U, 5U, 6U, 7U},
      {10U, 25U, 40U, 55U, 70U, 85U, 100U},
      {1U, 512U, 2048U, 4096U, 6144U, 8192U, 10920U},
  }};
  for (const auto& samples : kSampleSets) {
    std::vector<std::size_t> probes = {0U,    1U,    2U,    3U,     4U,     5U,    6U,   7U,
                                       8U,    9U,    10U,   54U,    55U,    56U,   100U, 101U,
                                       4095U, 4096U, 4097U, 10919U, 10920U, 10921U};
    for (const std::uint16_t s : samples) {
      probes.push_back(s);
      if (s > 0U) {
        probes.push_back(s - 1U);
      }
      probes.push_back(s + 1U);
    }
    for (const std::size_t pos : probes) {
      // Insert reference vs SWAR
      PageFrame::IndexPivotHint ins_hint = pack7(samples);
      UpdateTextLeafSamplesOnInsert(ins_hint, pos);
      std::array<std::uint16_t, 7> exp_ins = samples;
      for (std::uint16_t& idx : exp_ins) {
        if (pos <= idx) {
          ++idx;
        }
      }
      const PageFrame::IndexPivotHint ref_ins = pack7(exp_ins);
      EXPECT_EQ(ref_ins.pivots[9], ins_hint.pivots[9]) << "insert pos=" << pos;
      EXPECT_EQ(ref_ins.pivots[10], ins_hint.pivots[10]) << "insert pos=" << pos;

      // Delete reference vs SWAR
      PageFrame::IndexPivotHint del_hint = pack7(samples);
      UpdateTextLeafSamplesOnDelete(del_hint, pos);
      bool hit_sample = false;
      std::array<std::uint16_t, 7> exp_del = samples;
      for (std::uint16_t& idx : exp_del) {
        if (pos == idx) {
          hit_sample = true;
          break;
        }
        if (pos < idx) {
          --idx;
        }
      }
      if (hit_sample) {
        EXPECT_EQ(0, del_hint.pivots[4]) << "delete hit pos=" << pos;
        EXPECT_EQ(0, del_hint.pivots[9]) << "delete hit pos=" << pos;
      } else {
        const PageFrame::IndexPivotHint ref_del = pack7(exp_del);
        EXPECT_EQ(42, del_hint.pivots[4]) << "delete pos=" << pos;
        EXPECT_EQ(ref_del.pivots[9], del_hint.pivots[9]) << "delete pos=" << pos;
        EXPECT_EQ(ref_del.pivots[10], del_hint.pivots[10]) << "delete pos=" << pos;
      }
    }
  }
  // Exercise UpdateTextLeafSamplesOnInsert scalar fallback boundary (cell_count >= 32767).
  {
    PageFrame::IndexPivotHint hi_hint = pack7({10U, 20U, 30U, 40U, 50U, 32765U, 32766U});
    hi_hint.cell_count = 32767U;
    UpdateTextLeafSamplesOnInsert(hi_hint, 30U);
    const PageFrame::IndexPivotHint ref_hi = pack7({10U, 20U, 31U, 41U, 51U, 32766U, 32767U});
    EXPECT_EQ(ref_hi.pivots[9], hi_hint.pivots[9]);
    EXPECT_EQ(ref_hi.pivots[10], hi_hint.pivots[10]);
  }
}

TEST(CellArrayLazyBoundsTest, AcceptsExactBoundsAndRejectsEveryLaneAndTailOutOfRange) {
  const BtreePageGeometry geometry =
      TakeValue(BtreePageGeometry::Create(ByteCount{512}, ByteCount{512}));
  const std::size_t usable = geometry.usable_size().value();
  const std::size_t max_off = usable - 4U;

  const auto make_leaf_page = [&](std::size_t cell_count, std::size_t content_off,
                                  std::span<const std::uint16_t> offsets) {
    ByteBuffer buf{ByteCount{512}};
    const MutableByteView bytes = buf.mutable_view();
    bytes[0] = static_cast<std::byte>(BtreePageType::LeafIndex);
    Store16(bytes, 1U, 0U);
    Store16(bytes, 3U, static_cast<std::uint16_t>(cell_count));
    Store16(bytes, 5U, static_cast<std::uint16_t>(content_off));
    bytes[7] = std::byte{0};
    for (std::size_t i = 0U; i < offsets.size(); ++i) {
      Store16(bytes, 8U + (i * 2U), offsets[i]);
    }
    return buf;
  };

  // Valid counts spanning empty, tail-only, exact 4-wide, and multi-chunk + tail, including
  // exact content_offset and exact max_offset boundaries.
  for (const std::size_t count : std::array<std::size_t, 7>{0U, 1U, 3U, 4U, 5U, 8U, 9U}) {
    const std::size_t content_off = count == 0U ? usable : 400U;
    std::vector<std::uint16_t> offsets(count);
    for (std::size_t i = 0U; i < count; ++i) {
      offsets[i] = i == 0U ? static_cast<std::uint16_t>(content_off)
                           : (i + 1U == count ? static_cast<std::uint16_t>(max_off)
                                              : static_cast<std::uint16_t>(content_off + (i * 8U)));
    }
    const ByteBuffer page = make_leaf_page(count, content_off, offsets);
    const BtreePageView view =
        TakeValue(BtreePageView::Parse(page.view(), PageNumber{2}, geometry));
    CellArray cells = TakeValue(CellArray::Create(geometry));
    RequireStatus(cells.AppendPageLazy(page.view(), PageNumber{2}, view));
    ASSERT_EQ(count, cells.size());
    for (std::size_t i = 0U; i < count; ++i) {
      EXPECT_EQ(offsets[i], cells.locator(i).offset) << "count=" << count << " i=" << i;
    }
  }

  // Corrupting any single lane (0..3 in 4-wide vector loop) or tail slot (4) below content_off or
  // above max_off must return Corruption.
  for (const std::size_t bad_pos : std::array<std::size_t, 5>{0U, 1U, 2U, 3U, 4U}) {
    for (const std::uint16_t bad_off : std::array<std::uint16_t, 3>{
             std::uint16_t{0U}, std::uint16_t{399U}, static_cast<std::uint16_t>(max_off + 1U)}) {
      std::array<std::uint16_t, 5> offsets{400U, 412U, 424U, 436U, 448U};
      offsets[bad_pos] = bad_off;
      const ByteBuffer page = make_leaf_page(offsets.size(), 400U, offsets);
      const BtreePageView view =
          TakeValue(BtreePageView::Parse(page.view(), PageNumber{2}, geometry));
      CellArray cells = TakeValue(CellArray::Create(geometry));
      const Status st = cells.AppendPageLazy(page.view(), PageNumber{2}, view);
      ASSERT_FALSE(st.has_value()) << "bad_pos=" << bad_pos << " bad_off=" << bad_off;
      EXPECT_EQ(ErrorCode::Corruption, st.error().code());
      EXPECT_EQ(0U, cells.size());
    }
  }
}
}  // namespace
}  // namespace modern_sqlite::btree_internal
