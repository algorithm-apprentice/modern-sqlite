#include "tests/unit/storage/btree/writer_internal_test_support.hpp"

namespace modern_sqlite::btree_internal {
namespace {

using namespace writer_internal_test_support;

TEST(BtreeBalance, NonrootBalanceRedistributesThreeTableLeavesAndFreesTheSurplusPage) {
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
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    ASSERT_EQ(PageNumber{2}, parent_allocation.page_number);
    ASSERT_EQ(PageNumber{3}, left_allocation.page_number);
    ASSERT_EQ(PageNumber{4}, middle_allocation.page_number);
    ASSERT_EQ(PageNumber{5}, right_allocation.page_number);

    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafTable));

    RequireStatus(InsertTableLeafCell(left, 0U, TableLeafSpec{.rowid = 1, .payload_size = 160U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(left, 1U, TableLeafSpec{.rowid = 2, .payload_size = 160U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(middle, 0U, TableLeafSpec{.rowid = 3, .payload_size = 160U},
                                      {}, workspace));
    RequireStatus(InsertTableLeafCell(middle, 1U, TableLeafSpec{.rowid = 4, .payload_size = 160U},
                                      {}, workspace));
    RequireStatus(InsertTableLeafCell(right, 0U, TableLeafSpec{.rowid = 5, .payload_size = 160U},
                                      {}, workspace));
    RequireStatus(InsertTableLeafCell(right, 1U, TableLeafSpec{.rowid = 6, .payload_size = 160U},
                                      {}, workspace));

    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), 2);
    const ByteBuffer middle_divider = TableInteriorCell(middle.page_number(), 4);
    RequireStatus(parent.InsertCell(0U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(
        parent.InsertCell(1U, middle_divider.view(), middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 1U, parent_overflow.mutable_view(), workspace, false));

    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    ASSERT_EQ(1U, parent_view.cell_count());
    const BtreeCellView divider = TakeValue(parent_view.cell(0U));
    EXPECT_EQ(PageNumber{3}, divider.left_child().value_or(PageNumber{}));
    EXPECT_EQ(3, divider.rowid());
    EXPECT_EQ(PageNumber{4}, parent_view.rightmost_child().value_or(PageNumber{}));

    for (std::uint32_t page_number = 3U; page_number <= 4U; ++page_number) {
      ByteBuffer page_image;
      if (const std::optional<std::size_t> slot = owner.Find(PageNumber{page_number});
          slot.has_value()) {
        page_image = ByteBuffer::CopyOf(TakeValue(owner.Frame(*slot)).get().bytes());
      } else {
        page_image =
            ByteBuffer::CopyOf(TakeValue(pager->ReadPage(PageNumber{page_number})).frame().bytes());
      }
      const BtreePageView page =
          TakeValue(BtreePageView::Parse(page_image.view(), PageNumber{page_number}, geometry));
      ASSERT_EQ(3U, page.cell_count());
      for (std::size_t index = 0U; index < page.cell_count(); ++index) {
        const auto expected =
            static_cast<std::int64_t>(page_number - 3U) * 3 + static_cast<std::int64_t>(index) + 1;
        EXPECT_EQ(expected, TakeValue(page.cell(index)).rowid());
      }
    }

    const ByteView page_one =
        TakeValue(owner.Frame(TakeValue(owner.Borrow(PageNumber{1})))).get().bytes();
    EXPECT_EQ(1U, Load32(page_one, 36U));
    EXPECT_EQ(PageNumber{5}, PageNumber{Load32(page_one, 32U)});
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceKeepsThreeFullTableLeafSiblings) {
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
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(InsertTableLeafCell(left, 0U, TableLeafSpec{.rowid = 1, .payload_size = 477U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(middle, 0U, TableLeafSpec{.rowid = 2, .payload_size = 477U},
                                      {}, workspace));
    RequireStatus(InsertTableLeafCell(right, 0U, TableLeafSpec{.rowid = 3, .payload_size = 477U},
                                      {}, workspace));
    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), 1);
    const ByteBuffer middle_divider = TableInteriorCell(middle.page_number(), 2);
    RequireStatus(parent.InsertCell(0U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(
        parent.InsertCell(1U, middle_divider.view(), middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 1U, parent_overflow.mutable_view(), workspace, false));

    EXPECT_EQ(5U, pager->page_count());
    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    ASSERT_EQ(2U, parent_view.cell_count());
    EXPECT_EQ(PageNumber{5}, parent_view.rightmost_child().value_or(PageNumber{}));
    for (std::uint32_t page_number = 3U; page_number <= 5U; ++page_number) {
      const ByteBuffer page_image = SnapshotPage(*pager, owner, PageNumber{page_number});
      const BtreePageView leaf =
          TakeValue(BtreePageView::Parse(page_image.view(), PageNumber{page_number}, geometry));
      ASSERT_EQ(1U, leaf.cell_count());
      EXPECT_EQ(static_cast<std::int64_t>(page_number - 2U), TakeValue(leaf.cell(0U)).rowid());
    }
    const ByteView page_one =
        TakeValue(owner.Frame(TakeValue(owner.Borrow(PageNumber{1})))).get().bytes();
    EXPECT_EQ(0U, Load32(page_one, 36U));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceCanonicalizesTableDividerRowids) {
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
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    const std::array<std::byte, 9> overlong_rowid{
        std::byte{0x80}, std::byte{0x80}, std::byte{0x80}, std::byte{0x80}, std::byte{0x80},
        std::byte{0x80}, std::byte{0x80}, std::byte{0x80}, std::byte{0x01},
    };
    const ByteBuffer left_cell = TableLeafCellWithRowid(overlong_rowid, 468U);
    RequireStatus(left.InsertCell(0U, left_cell.view(), std::nullopt, {}, workspace));
    RequireStatus(InsertTableLeafCell(middle, 0U, TableLeafSpec{.rowid = 2, .payload_size = 477U},
                                      {}, workspace));
    RequireStatus(InsertTableLeafCell(right, 0U, TableLeafSpec{.rowid = 3, .payload_size = 477U},
                                      {}, workspace));
    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), 1);
    const ByteBuffer middle_divider = TableInteriorCell(middle.page_number(), 2);
    RequireStatus(parent.InsertCell(0U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(
        parent.InsertCell(1U, middle_divider.view(), middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 1U, parent_overflow.mutable_view(), workspace, false));

    const ByteView parent_bytes =
        TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes();
    const BtreePageView parent_view =
        TakeValue(BtreePageView::Parse(parent_bytes, parent.page_number(), geometry));
    ASSERT_EQ(2U, parent_view.cell_count());
    const BtreeCellView divider = TakeValue(parent_view.cell(0U));
    ASSERT_EQ(ByteCount{5}, divider.encoded_size());
    EXPECT_EQ(1, divider.rowid());
    const std::size_t divider_offset = TakeValue(parent_view.cell_offset(0U)).value();
    EXPECT_EQ(std::byte{0x01}, parent_bytes[divider_offset + sizeof(std::uint32_t)]);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceSelectsLeftMiddleAndRightThreeSiblingWindows) {
  struct Case {
    std::size_t selected_child;
    PageNumber combined_page;
    std::array<std::int64_t, 2> parent_rowids;
    std::array<PageNumber, 2> parent_left_children;
    PageNumber parent_right_child;
    std::array<std::int64_t, 3> combined_rowids;
  };
  const std::array cases{
      Case{
          .selected_child = 0U,
          .combined_page = PageNumber{3},
          .parent_rowids = {30, 40},
          .parent_left_children = {PageNumber{3}, PageNumber{6}},
          .parent_right_child = PageNumber{7},
          .combined_rowids = {10, 20, 30},
      },
      Case{
          .selected_child = 2U,
          .combined_page = PageNumber{4},
          .parent_rowids = {10, 40},
          .parent_left_children = {PageNumber{3}, PageNumber{4}},
          .parent_right_child = PageNumber{7},
          .combined_rowids = {20, 30, 40},
      },
      Case{
          .selected_child = 4U,
          .combined_page = PageNumber{5},
          .parent_rowids = {10, 20},
          .parent_left_children = {PageNumber{3}, PageNumber{4}},
          .parent_right_child = PageNumber{5},
          .combined_rowids = {30, 40, 50},
      },
  };

  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.selected_child);
    test::WritePagerFixedVfs vfs{false};
    std::unique_ptr<Pager> pager = OpenInitialized(vfs);
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginWrite());
    const BtreePageGeometry geometry = TakeValue(
        BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
    ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
    BtreeWriteWorkspace workspace = TakeValue(BtreeWriteWorkspace::Create(
        ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
    ByteBuffer parent_overflow{geometry.page_size()};
    {
      MutationPageOwner owner{*pager};
      const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
      MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
          owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
      std::array<AllocatedBtreePage, 5> allocations{};
      std::array<std::optional<MutableBtreePage>, 5> leaves{};
      for (std::size_t index = 0U; index < leaves.size(); ++index) {
        allocations[index] = TakeValue(AllocateBtreePage(owner, geometry));
        leaves[index].emplace(TakeValue(MutableBtreePage::Initialize(
            owner, allocations[index].owner_slot, geometry, BtreePageType::LeafTable)));
        RequireStatus(
            InsertTableLeafCell(*leaves[index], 0U,
                                TableLeafSpec{
                                    .rowid = static_cast<std::int64_t>((index + 1U) * 10U),
                                    .payload_size = 0U,
                                },
                                {}, workspace));
      }
      for (std::size_t index = 0U; index + 1U < leaves.size(); ++index) {
        const auto rowid = static_cast<std::int64_t>(index + 1U) * 10;
        const ByteBuffer divider = TableInteriorCell(leaves[index]->page_number(), rowid);
        RequireStatus(
            parent.InsertCell(index, divider.view(), leaves[index]->page_number(), {}, workspace));
      }
      RequireStatus(parent.SetRightmostChild(leaves.back()->page_number()));
      for (std::size_t index = 0U; index < leaves.size(); ++index) {
        if (index != test_case.selected_child) {
          owner.Release(allocations[index].owner_slot);
        }
      }

      RequireStatus(MutableBtreePage::BalanceNonroot(
          parent, *leaves[test_case.selected_child], test_case.selected_child,
          parent_overflow.mutable_view(), workspace, false));

      const BtreePageView parent_view = TakeValue(
          BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                               parent.page_number(), geometry));
      ASSERT_EQ(2U, parent_view.cell_count());
      for (std::size_t index = 0U; index < parent_view.cell_count(); ++index) {
        const BtreeCellView divider = TakeValue(parent_view.cell(index));
        EXPECT_EQ(test_case.parent_rowids[index], divider.rowid());
        EXPECT_EQ(test_case.parent_left_children[index],
                  divider.left_child().value_or(PageNumber{}));
      }
      EXPECT_EQ(test_case.parent_right_child, parent_view.rightmost_child().value_or(PageNumber{}));

      const ByteBuffer combined_image = SnapshotPage(*pager, owner, test_case.combined_page);
      const BtreePageView combined =
          TakeValue(BtreePageView::Parse(combined_image.view(), test_case.combined_page, geometry));
      ASSERT_EQ(3U, combined.cell_count());
      for (std::size_t index = 0U; index < combined.cell_count(); ++index) {
        EXPECT_EQ(test_case.combined_rowids[index], TakeValue(combined.cell(index)).rowid());
      }
    }
    RequireStatus(pager->Rollback());
  }
}

TEST(BtreeBalance, NonrootBalanceRejectsMismatchedSiblingKindsBeforeMutation) {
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
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    RequireStatus(InsertTableLeafCell(left, 0U, TableLeafSpec{.rowid = 1, .payload_size = 0U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(middle, 0U, TableLeafSpec{.rowid = 2, .payload_size = 0U}, {},
                                      workspace));
    const std::array<std::byte, 2> record{std::byte{0x02}, std::byte{0x08}};
    const ByteBuffer index_cell = IndexCell(record, std::nullopt);
    RequireStatus(right.InsertCell(0U, index_cell.view(), std::nullopt, {}, workspace));
    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), 1);
    const ByteBuffer middle_divider = TableInteriorCell(middle.page_number(), 2);
    RequireStatus(parent.InsertCell(0U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(
        parent.InsertCell(1U, middle_divider.view(), middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    const ByteBuffer parent_before =
        ByteBuffer::CopyOf(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes());
    const ByteBuffer middle_before =
        ByteBuffer::CopyOf(TakeValue(owner.Frame(middle_allocation.owner_slot)).get().bytes());
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    const auto balanced = MutableBtreePage::BalanceNonroot(
        parent, middle, 1U, parent_overflow.mutable_view(), workspace, false);

    ASSERT_FALSE(balanced.has_value());
    EXPECT_EQ(ErrorCode::Corruption, balanced.error().code());
    EXPECT_TRUE(std::ranges::equal(
        parent_before.view(), TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes()));
    EXPECT_TRUE(std::ranges::equal(
        middle_before.view(), TakeValue(owner.Frame(middle_allocation.owner_slot)).get().bytes()));
    EXPECT_FALSE(pager->write_failure_code().has_value());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceConsumesAParentDividerStagedAtTheSelectedChild) {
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
  ByteBuffer prior_parent_overflow{geometry.page_size()};
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(InsertTableLeafCell(left, 0U, TableLeafSpec{.rowid = 1, .payload_size = 0U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(middle, 0U, TableLeafSpec{.rowid = 2, .payload_size = 0U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(right, 0U, TableLeafSpec{.rowid = 3, .payload_size = 0U}, {},
                                      workspace));

    const ByteBuffer large_divider = TableInteriorCell(PageNumber{100}, -1);
    ASSERT_EQ(ByteCount{13}, large_divider.size());
    for (std::size_t index = 0U; index < 32U; ++index) {
      RequireStatus(parent.InsertCell(index, large_divider.view(), PageNumber{100}, {}, workspace));
    }
    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), -1);
    RequireStatus(parent.InsertCell(32U, left_divider.view(), left.page_number(), {}, workspace));
    const ByteBuffer staged_divider = TableInteriorCell(middle.page_number(), 1);
    RequireStatus(parent.InsertCell(33U, staged_divider.view(), middle.page_number(),
                                    prior_parent_overflow.mutable_view(), workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    ASSERT_EQ(33U, parent.cell_count());
    ASSERT_EQ(1U, parent.staged_count());
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 33U, parent_overflow.mutable_view(), workspace, false));

    EXPECT_EQ(32U, parent.cell_count());
    EXPECT_EQ(0U, parent.staged_count());
    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    EXPECT_EQ(PageNumber{3}, parent_view.rightmost_child().value_or(PageNumber{}));
    const ByteBuffer combined_image = SnapshotPage(*pager, owner, PageNumber{3});
    const BtreePageView combined =
        TakeValue(BtreePageView::Parse(combined_image.view(), PageNumber{3}, geometry));
    ASSERT_EQ(3U, combined.cell_count());
    for (std::size_t index = 0U; index < combined.cell_count(); ++index) {
      EXPECT_EQ(static_cast<std::int64_t>(index + 1U), TakeValue(combined.cell(index)).rowid());
    }
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceRetainsAStagedParentDividerInCallerStorage) {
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
  ByteBuffer staged_cell{geometry.page_size()};
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(InsertTableLeafCell(left, 0U, TableLeafSpec{.rowid = -4, .payload_size = 477U},
                                      {}, workspace));
    RequireStatus(InsertTableLeafCell(middle, 0U, TableLeafSpec{.rowid = -3, .payload_size = 477U},
                                      {}, workspace));
    RequireStatus(InsertTableLeafCell(middle, 1U, TableLeafSpec{.rowid = -2, .payload_size = 477U},
                                      staged_cell.mutable_view(), workspace));
    RequireStatus(InsertTableLeafCell(right, 0U, TableLeafSpec{.rowid = -1, .payload_size = 477U},
                                      {}, workspace));

    const ByteBuffer large_divider = TableInteriorCell(PageNumber{100}, -1);
    for (std::size_t index = 0U; index < 31U; ++index) {
      RequireStatus(parent.InsertCell(index, large_divider.view(), PageNumber{100}, {}, workspace));
    }
    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), -4);
    const ByteBuffer middle_divider = TableInteriorCell(middle.page_number(), -3);
    RequireStatus(parent.InsertCell(31U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(
        parent.InsertCell(32U, middle_divider.view(), middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    ASSERT_EQ(33U, parent.cell_count());
    ASSERT_EQ(5U, parent.free_bytes());
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 32U, parent_overflow.mutable_view(), workspace, false));

    EXPECT_EQ(33U, parent.cell_count());
    ASSERT_EQ(1U, parent.staged_count());
    const std::optional<StagedCell> staged = parent.staged_cell(0U);
    ASSERT_TRUE(staged.has_value());
    EXPECT_EQ(33U, staged->index);
    const ByteBuffer staged_page =
        CellImagePage(staged->bytes, BtreePageType::InteriorTable, geometry);
    const BtreeCellView divider = TakeValue(
        TakeValue(BtreePageView::Parse(staged_page.view(), PageNumber{98}, geometry)).cell(0U));
    EXPECT_EQ(PageNumber{5}, divider.left_child().value_or(PageNumber{}));
    EXPECT_EQ(-2, divider.rowid());
    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    EXPECT_EQ(PageNumber{6}, parent_view.rightmost_child().value_or(PageNumber{}));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceAllocatesAndRekeysAscendingPagesForAStagedTableCell) {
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
  ByteBuffer staged_cell{geometry.page_size()};
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafTable));

    RequireStatus(InsertTableLeafCell(left, 0U, TableLeafSpec{.rowid = 1, .payload_size = 477U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(middle, 0U, TableLeafSpec{.rowid = 2, .payload_size = 477U},
                                      {}, workspace));
    RequireStatus(InsertTableLeafCell(middle, 1U, TableLeafSpec{.rowid = 3, .payload_size = 477U},
                                      staged_cell.mutable_view(), workspace));
    RequireStatus(InsertTableLeafCell(right, 0U, TableLeafSpec{.rowid = 4, .payload_size = 477U},
                                      {}, workspace));
    ASSERT_EQ(1U, middle.staged_count());

    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), 1);
    const ByteBuffer middle_divider = TableInteriorCell(middle.page_number(), 2);
    RequireStatus(parent.InsertCell(0U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(
        parent.InsertCell(1U, middle_divider.view(), middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 1U, parent_overflow.mutable_view(), workspace, false));

    EXPECT_EQ(6U, pager->page_count());
    EXPECT_EQ(PageNumber{4}, middle.page_number());
    EXPECT_EQ(0U, middle.staged_count());
    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    ASSERT_EQ(3U, parent_view.cell_count());
    for (std::size_t index = 0U; index < parent_view.cell_count(); ++index) {
      const BtreeCellView divider = TakeValue(parent_view.cell(index));
      EXPECT_EQ(PageNumber{static_cast<std::uint32_t>(index + 3U)},
                divider.left_child().value_or(PageNumber{}));
      EXPECT_EQ(static_cast<std::int64_t>(index + 1U), divider.rowid());
    }
    EXPECT_EQ(PageNumber{6}, parent_view.rightmost_child().value_or(PageNumber{}));

    for (std::uint32_t page_number = 3U; page_number <= 6U; ++page_number) {
      const ByteBuffer page_image = SnapshotPage(*pager, owner, PageNumber{page_number});
      const BtreePageView leaf =
          TakeValue(BtreePageView::Parse(page_image.view(), PageNumber{page_number}, geometry));
      ASSERT_EQ(1U, leaf.cell_count());
      EXPECT_EQ(static_cast<std::int64_t>(page_number - 2U), TakeValue(leaf.cell(0U)).rowid());
    }
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceProducesFiveSiblingsAtTheReferenceBound) {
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
  ByteBuffer staged_cells{geometry.page_size()};
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafTable));

    for (std::size_t index = 0U; index < 84U; ++index) {
      RequireStatus(InsertTableLeafCell(left, index,
                                        TableLeafSpec{
                                            .rowid = static_cast<std::int64_t>(index + 1U),
                                            .payload_size = 1U,
                                        },
                                        {}, workspace));
      RequireStatus(InsertTableLeafCell(middle, index,
                                        TableLeafSpec{
                                            .rowid = static_cast<std::int64_t>(index + 85U),
                                            .payload_size = 1U,
                                        },
                                        {}, workspace));
      RequireStatus(InsertTableLeafCell(right, index,
                                        TableLeafSpec{
                                            .rowid = static_cast<std::int64_t>(index + 171U),
                                            .payload_size = 1U,
                                        },
                                        {}, workspace));
    }
    ASSERT_EQ(0U, left.free_bytes());
    ASSERT_EQ(0U, middle.free_bytes());
    ASSERT_EQ(0U, right.free_bytes());
    RequireStatus(InsertTableLeafCell(middle, 84U,
                                      TableLeafSpec{.rowid = 169, .payload_size = 252U},
                                      staged_cells.mutable_view().first(256U), workspace));
    RequireStatus(InsertTableLeafCell(middle, 85U,
                                      TableLeafSpec{.rowid = 170, .payload_size = 252U},
                                      staged_cells.mutable_view().subspan(256U, 256U), workspace));
    ASSERT_EQ(2U, middle.staged_count());

    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), 84);
    const ByteBuffer middle_divider = TableInteriorCell(middle.page_number(), 168);
    RequireStatus(parent.InsertCell(0U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(
        parent.InsertCell(1U, middle_divider.view(), middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 1U, parent_overflow.mutable_view(), workspace, false));

    EXPECT_EQ(7U, pager->page_count());
    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    ASSERT_EQ(4U, parent_view.cell_count());
    EXPECT_EQ(PageNumber{7}, parent_view.rightmost_child().value_or(PageNumber{}));

    std::int64_t expected_rowid = 1;
    std::size_t total_cells = 0U;
    for (std::uint32_t page_number = 3U; page_number <= 7U; ++page_number) {
      const ByteBuffer page_image = SnapshotPage(*pager, owner, PageNumber{page_number});
      const BtreePageView leaf =
          TakeValue(BtreePageView::Parse(page_image.view(), PageNumber{page_number}, geometry));
      ASSERT_EQ(BtreePageType::LeafTable, leaf.type());
      ASSERT_GT(leaf.cell_count(), 0U);
      total_cells += leaf.cell_count();
      for (std::size_t index = 0U; index < leaf.cell_count(); ++index) {
        EXPECT_EQ(expected_rowid, TakeValue(leaf.cell(index)).rowid());
        ++expected_rowid;
      }
    }
    EXPECT_EQ(254U, total_cells);
    EXPECT_EQ(255, expected_rowid);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceOrdersInteriorTableCellsAndPreservesTheFinalChild) {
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
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::InteriorTable));

    const auto insert = [&workspace](MutableBtreePage& target, std::size_t index, PageNumber child,
                                     std::int64_t rowid) {
      const ByteBuffer cell = TableInteriorCell(child, rowid);
      return target.InsertCell(index, cell.view(), child, {}, workspace);
    };
    RequireStatus(insert(left, 0U, PageNumber{10}, 1));
    RequireStatus(insert(left, 1U, PageNumber{11}, 2));
    RequireStatus(left.SetRightmostChild(PageNumber{12}));
    RequireStatus(insert(middle, 0U, PageNumber{20}, 4));
    RequireStatus(insert(middle, 1U, PageNumber{21}, 5));
    RequireStatus(middle.SetRightmostChild(PageNumber{22}));
    RequireStatus(insert(right, 0U, PageNumber{30}, 7));
    RequireStatus(insert(right, 1U, PageNumber{31}, 8));
    RequireStatus(right.SetRightmostChild(PageNumber{32}));

    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), 3);
    const ByteBuffer middle_divider = TableInteriorCell(middle.page_number(), 6);
    RequireStatus(parent.InsertCell(0U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(
        parent.InsertCell(1U, middle_divider.view(), middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 1U, parent_overflow.mutable_view(), workspace, false));

    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    EXPECT_EQ(0U, parent_view.cell_count());
    EXPECT_EQ(PageNumber{3}, parent_view.rightmost_child().value_or(PageNumber{}));

    const ByteBuffer page_image = SnapshotPage(*pager, owner, PageNumber{3});
    const BtreePageView combined =
        TakeValue(BtreePageView::Parse(page_image.view(), PageNumber{3}, geometry));
    ASSERT_EQ(BtreePageType::InteriorTable, combined.type());
    ASSERT_EQ(8U, combined.cell_count());
    const std::array<PageNumber, 8> expected_children{
        PageNumber{10}, PageNumber{11}, PageNumber{12}, PageNumber{20},
        PageNumber{21}, PageNumber{22}, PageNumber{30}, PageNumber{31},
    };
    for (std::size_t index = 0U; index < combined.cell_count(); ++index) {
      const BtreeCellView cell = TakeValue(combined.cell(index));
      EXPECT_EQ(static_cast<std::int64_t>(index + 1U), cell.rowid());
      EXPECT_EQ(expected_children[index], cell.left_child().value_or(PageNumber{}));
    }
    EXPECT_EQ(PageNumber{32}, combined.rightmost_child().value_or(PageNumber{}));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalancePadsTinyIndexLeafDividersWithoutChangingTheirParentSize) {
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
  const std::array<std::byte, 2> record{std::byte{0x02}, std::byte{0x08}};
  const ByteBuffer leaf_cell = IndexCell(record, std::nullopt);
  ASSERT_EQ(ByteCount{4}, leaf_cell.size());
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorIndex));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafIndex));

    for (std::size_t index = 0U; index < 30U; ++index) {
      RequireStatus(left.InsertCell(index, leaf_cell.view(), std::nullopt, {}, workspace));
      RequireStatus(middle.InsertCell(index, leaf_cell.view(), std::nullopt, {}, workspace));
      RequireStatus(right.InsertCell(index, leaf_cell.view(), std::nullopt, {}, workspace));
    }
    const ByteBuffer left_divider = IndexCell(record, left.page_number());
    const ByteBuffer middle_divider = IndexCell(record, middle.page_number());
    ASSERT_EQ(ByteCount{7}, left_divider.size());
    RequireStatus(parent.InsertCell(0U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(
        parent.InsertCell(1U, middle_divider.view(), middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 1U, parent_overflow.mutable_view(), workspace, false));

    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    ASSERT_EQ(1U, parent_view.cell_count());
    const BtreeCellView divider = TakeValue(parent_view.cell(0U));
    EXPECT_EQ(ByteCount{7}, divider.encoded_size());
    EXPECT_EQ(ByteCount{2}, divider.payload_size());
    EXPECT_EQ(PageNumber{3}, divider.left_child().value_or(PageNumber{}));
    EXPECT_EQ(PageNumber{4}, parent_view.rightmost_child().value_or(PageNumber{}));

    std::size_t leaf_cells = 0U;
    for (std::uint32_t page_number = 3U; page_number <= 4U; ++page_number) {
      const ByteBuffer page_image = SnapshotPage(*pager, owner, PageNumber{page_number});
      const BtreePageView leaf =
          TakeValue(BtreePageView::Parse(page_image.view(), PageNumber{page_number}, geometry));
      ASSERT_EQ(BtreePageType::LeafIndex, leaf.type());
      leaf_cells += leaf.cell_count();
      for (std::size_t index = 0U; index < leaf.cell_count(); ++index) {
        EXPECT_EQ(ByteCount{4}, TakeValue(leaf.cell(index)).encoded_size());
      }
    }
    EXPECT_EQ(92U, leaf_cells + parent_view.cell_count());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceKeepsStagedIndexCellsOutsideDividerScratch) {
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
  ByteBuffer staged_cells{geometry.page_size()};
  const ByteBuffer payload = FilledBuffer(610U, std::byte{0x5a});
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorIndex));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::LeafIndex));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafIndex));

    const auto insert_leaf = [&](MutableBtreePage& target, std::size_t index,
                                 MutableByteView staged_copy) {
      const FormattedCell cell = TakeValue(FillIndexCell(owner, geometry, workspace, payload.view(),
                                                         BtreePageType::LeafIndex, std::nullopt));
      EXPECT_EQ(108U, cell.bytes.size());
      return target.InsertCell(index, cell.bytes, std::nullopt, staged_copy, workspace);
    };
    for (std::size_t index = 0U; index < 4U; ++index) {
      RequireStatus(insert_leaf(left, index, {}));
      RequireStatus(insert_leaf(middle, index, {}));
      RequireStatus(insert_leaf(right, index, {}));
    }
    for (std::size_t index = 0U; index < 3U; ++index) {
      RequireStatus(
          insert_leaf(middle, index + 4U, staged_cells.mutable_view().subspan(index * 108U, 108U)));
    }
    ASSERT_EQ(3U, middle.staged_count());

    const auto divider = [&](PageNumber child) {
      return TakeValue(FillIndexCell(owner, geometry, workspace, payload.view(),
                                     BtreePageType::InteriorIndex, child));
    };
    const FormattedCell left_divider = divider(left.page_number());
    ASSERT_EQ(112U, left_divider.bytes.size());
    RequireStatus(parent.InsertCell(0U, left_divider.bytes, left.page_number(), {}, workspace));
    const FormattedCell middle_divider = divider(middle.page_number());
    ASSERT_EQ(112U, middle_divider.bytes.size());
    RequireStatus(parent.InsertCell(1U, middle_divider.bytes, middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 1U, parent_overflow.mutable_view(), workspace, false));

    EXPECT_EQ(0U, middle.staged_count());
    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    ASSERT_EQ(3U, parent_view.cell_count());
    std::array<PageNumber, 4> child_pages{};
    for (std::size_t index = 0U; index < parent_view.cell_count(); ++index) {
      child_pages[index] = TakeValue(parent_view.cell(index)).left_child().value_or(PageNumber{});
    }
    child_pages.back() = parent_view.rightmost_child().value_or(PageNumber{});

    std::size_t leaf_cells = 0U;
    for (const PageNumber child : child_pages) {
      const ByteBuffer page_image = SnapshotPage(*pager, owner, child);
      const BtreePageView leaf =
          TakeValue(BtreePageView::Parse(page_image.view(), child, geometry));
      ASSERT_EQ(BtreePageType::LeafIndex, leaf.type());
      leaf_cells += leaf.cell_count();
    }
    EXPECT_EQ(17U, leaf_cells + parent_view.cell_count());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceOrdersInteriorIndexCellsAndPreservesTheFinalChild) {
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
    const AllocatedBtreePage middle_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorIndex));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::InteriorIndex));
    MutableBtreePage middle = TakeValue(MutableBtreePage::Initialize(
        owner, middle_allocation.owner_slot, geometry, BtreePageType::InteriorIndex));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::InteriorIndex));

    const auto insert = [&workspace](MutableBtreePage& target, std::size_t index, PageNumber child,
                                     std::uint8_t marker) {
      const std::array<std::byte, 1> record{static_cast<std::byte>(marker)};
      const ByteBuffer cell = IndexCell(record, child);
      return target.InsertCell(index, cell.view(), child, {}, workspace);
    };
    RequireStatus(insert(left, 0U, PageNumber{10}, 1U));
    RequireStatus(insert(left, 1U, PageNumber{11}, 2U));
    RequireStatus(left.SetRightmostChild(PageNumber{12}));
    RequireStatus(insert(middle, 0U, PageNumber{20}, 4U));
    RequireStatus(insert(middle, 1U, PageNumber{21}, 5U));
    RequireStatus(middle.SetRightmostChild(PageNumber{22}));
    RequireStatus(insert(right, 0U, PageNumber{30}, 7U));
    RequireStatus(insert(right, 1U, PageNumber{31}, 8U));
    RequireStatus(right.SetRightmostChild(PageNumber{32}));

    const std::array<std::byte, 1> left_marker{std::byte{3}};
    const std::array<std::byte, 1> middle_marker{std::byte{6}};
    const ByteBuffer left_divider = IndexCell(left_marker, left.page_number());
    const ByteBuffer middle_divider = IndexCell(middle_marker, middle.page_number());
    RequireStatus(parent.InsertCell(0U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(
        parent.InsertCell(1U, middle_divider.view(), middle.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(right.page_number()));
    owner.Release(left_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);

    RequireStatus(MutableBtreePage::BalanceNonroot(
        parent, middle, 1U, parent_overflow.mutable_view(), workspace, false));

    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    EXPECT_EQ(0U, parent_view.cell_count());
    EXPECT_EQ(PageNumber{3}, parent_view.rightmost_child().value_or(PageNumber{}));

    const ByteBuffer page_image = SnapshotPage(*pager, owner, PageNumber{3});
    const BtreePageView combined =
        TakeValue(BtreePageView::Parse(page_image.view(), PageNumber{3}, geometry));
    ASSERT_EQ(BtreePageType::InteriorIndex, combined.type());
    ASSERT_EQ(8U, combined.cell_count());
    const std::array<PageNumber, 8> expected_children{
        PageNumber{10}, PageNumber{11}, PageNumber{12}, PageNumber{20},
        PageNumber{21}, PageNumber{22}, PageNumber{30}, PageNumber{31},
    };
    for (std::size_t index = 0U; index < combined.cell_count(); ++index) {
      const BtreeCellView cell = TakeValue(combined.cell(index));
      ASSERT_EQ(1U, cell.local_payload().size());
      EXPECT_EQ(static_cast<std::byte>(index + 1U), cell.local_payload()[0]);
      EXPECT_EQ(expected_children[index], cell.left_child().value_or(PageNumber{}));
    }
    EXPECT_EQ(PageNumber{32}, combined.rightmost_child().value_or(PageNumber{}));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, NonrootBalanceShallowsAnEmptyPageOneRoot) {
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
    const AllocatedBtreePage child_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    ASSERT_EQ(PageNumber{2}, child_allocation.page_number);
    const std::size_t root_slot = TakeValue(owner.Borrow(PageNumber{1}));
    MutableBtreePage root = TakeValue(MutableBtreePage::Open(owner, root_slot, geometry));
    RequireStatus(root.Zero(BtreePageType::InteriorTable));
    MutableBtreePage child = TakeValue(MutableBtreePage::Initialize(
        owner, child_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(root.SetRightmostChild(child.page_number()));
    const ByteBuffer header_before =
        ByteBuffer::CopyOf(TakeValue(owner.Frame(root_slot)).get().bytes().first(100U));

    RequireStatus(MutableBtreePage::BalanceNonroot(root, child, 0U, parent_overflow.mutable_view(),
                                                   workspace, true));

    const ByteView root_bytes = TakeValue(owner.Frame(root_slot)).get().bytes();
    EXPECT_TRUE(std::ranges::equal(header_before.view().first(28U), root_bytes.first(28U)));
    EXPECT_TRUE(
        std::ranges::equal(header_before.view().subspan(40U), root_bytes.subspan(40U, 60U)));
    EXPECT_EQ(2U, Load32(root_bytes, 28U));
    EXPECT_EQ(PageNumber{2}, PageNumber{Load32(root_bytes, 32U)});
    EXPECT_EQ(1U, Load32(root_bytes, 36U));
    const BtreePageView root_view =
        TakeValue(BtreePageView::Parse(root_bytes, PageNumber{1}, geometry));
    EXPECT_EQ(BtreePageType::LeafTable, root_view.type());
    EXPECT_EQ(0U, root_view.cell_count());
    EXPECT_FALSE(root_view.rightmost_child().has_value());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, CursorBalanceDeepensAndSplitsAnOverfullRoot) {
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
  ByteBuffer staged_cell{geometry.page_size()};
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.PromoteCurrent());
    MutableBtreePage root =
        TakeValue(MutableBtreePage::Open(owner, cursor.current_owner_slot(), geometry));
    RequireStatus(InsertTableLeafCell(root, 0U, TableLeafSpec{.rowid = 1, .payload_size = 380U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(root, 1U, TableLeafSpec{.rowid = 2, .payload_size = 380U},
                                      staged_cell.mutable_view(), workspace));
    ASSERT_EQ(1U, root.staged_count());

    RequireStatus(cursor.Balance(std::move(root), workspace));

    EXPECT_EQ(BtreeCursorPhase::Invalid, cursor.state());
    EXPECT_EQ(1U, cursor.depth());
    EXPECT_EQ(3U, pager->page_count());
    const ByteView root_bytes =
        TakeValue(owner.Frame(TakeValue(owner.Borrow(PageNumber{1})))).get().bytes();
    const BtreePageView root_view =
        TakeValue(BtreePageView::Parse(root_bytes, PageNumber{1}, geometry));
    ASSERT_EQ(BtreePageType::InteriorTable, root_view.type());
    ASSERT_EQ(1U, root_view.cell_count());
    const BtreeCellView divider = TakeValue(root_view.cell(0U));
    EXPECT_EQ(PageNumber{2}, divider.left_child().value_or(PageNumber{}));
    EXPECT_EQ(1, divider.rowid());
    EXPECT_EQ(PageNumber{3}, root_view.rightmost_child().value_or(PageNumber{}));
    for (std::uint32_t page_number = 2U; page_number <= 3U; ++page_number) {
      const ByteBuffer page_image = SnapshotPage(*pager, owner, PageNumber{page_number});
      const BtreePageView leaf =
          TakeValue(BtreePageView::Parse(page_image.view(), PageNumber{page_number}, geometry));
      ASSERT_EQ(1U, leaf.cell_count());
      EXPECT_EQ(static_cast<std::int64_t>(page_number - 1U), TakeValue(leaf.cell(0U)).rowid());
    }
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, CursorBalancePropagatesQuickBalanceIntoTheRoot) {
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
  std::array<std::byte, 32> staged_cell{};
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage leaf_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const std::size_t root_slot = TakeValue(owner.Borrow(PageNumber{1}));
    MutableBtreePage root = TakeValue(MutableBtreePage::Open(owner, root_slot, geometry));
    RequireStatus(root.Zero(BtreePageType::InteriorTable));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage leaf = TakeValue(MutableBtreePage::Initialize(
        owner, leaf_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(root.SetRightmostChild(parent.page_number()));
    const ByteBuffer large_divider = TableInteriorCell(PageNumber{100}, -1);
    for (std::size_t index = 0U; index < 33U; ++index) {
      RequireStatus(parent.InsertCell(index, large_divider.view(), PageNumber{100}, {}, workspace));
    }
    RequireStatus(parent.SetRightmostChild(leaf.page_number()));
    RequireStatus(InsertTableLeafCell(leaf, 0U, TableLeafSpec{.rowid = 1, .payload_size = 477U}, {},
                                      workspace));
    owner.Release(parent_allocation.owner_slot);
    owner.Release(leaf_allocation.owner_slot);

    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    const TableSeekResult found = TakeValue(cursor.SeekTable(2));
    ASSERT_EQ(3U, found.tree_depth);
    RequireStatus(cursor.PromoteCurrent());
    MutableBtreePage current =
        TakeValue(MutableBtreePage::Open(owner, cursor.current_owner_slot(), geometry));
    RequireStatus(InsertTableLeafCell(current, 1U, TableLeafSpec{.rowid = 2, .payload_size = 20U},
                                      MutableByteView{staged_cell}, workspace));

    RequireStatus(cursor.Balance(std::move(current), workspace));

    EXPECT_EQ(BtreeCursorPhase::Invalid, cursor.state());
    EXPECT_EQ(1U, cursor.depth());
    EXPECT_EQ(5U, pager->page_count());
    const ByteView root_bytes = TakeValue(owner.Frame(root_slot)).get().bytes();
    const BtreePageView root_view =
        TakeValue(BtreePageView::Parse(root_bytes, PageNumber{1}, geometry));
    ASSERT_EQ(BtreePageType::InteriorTable, root_view.type());
    ASSERT_EQ(1U, root_view.cell_count());
    EXPECT_EQ(PageNumber{2}, TakeValue(root_view.cell(0U)).left_child().value_or(PageNumber{}));
    EXPECT_EQ(PageNumber{5}, root_view.rightmost_child().value_or(PageNumber{}));

    for (std::uint32_t page_number = 3U; page_number <= 4U; ++page_number) {
      const ByteBuffer page_image = SnapshotPage(*pager, owner, PageNumber{page_number});
      const BtreePageView leaf_view =
          TakeValue(BtreePageView::Parse(page_image.view(), PageNumber{page_number}, geometry));
      ASSERT_EQ(BtreePageType::LeafTable, leaf_view.type());
      ASSERT_EQ(1U, leaf_view.cell_count());
      EXPECT_EQ(static_cast<std::int64_t>(page_number - 2U), TakeValue(leaf_view.cell(0U)).rowid());
    }
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, CursorBalancePreservesAStagedAncestorDivider) {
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
  ByteBuffer staged_divider_storage{geometry.page_size()};
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage current_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage right_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage left_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const std::size_t root_slot = TakeValue(owner.Borrow(PageNumber{1}));
    MutableBtreePage root = TakeValue(MutableBtreePage::Open(owner, root_slot, geometry));
    RequireStatus(root.Zero(BtreePageType::InteriorTable));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage current = TakeValue(MutableBtreePage::Initialize(
        owner, current_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage right = TakeValue(MutableBtreePage::Initialize(
        owner, right_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    MutableBtreePage left = TakeValue(MutableBtreePage::Initialize(
        owner, left_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(root.SetRightmostChild(parent.page_number()));
    const ByteBuffer large_divider = TableInteriorCell(PageNumber{100}, -1);
    for (std::size_t index = 0U; index < 32U; ++index) {
      RequireStatus(parent.InsertCell(index, large_divider.view(), PageNumber{100}, {}, workspace));
    }
    const ByteBuffer left_divider = TableInteriorCell(left.page_number(), -1);
    RequireStatus(parent.InsertCell(32U, left_divider.view(), left.page_number(), {}, workspace));
    RequireStatus(parent.SetRightmostChild(current.page_number()));
    RequireStatus(InsertTableLeafCell(left, 0U, TableLeafSpec{.rowid = 1, .payload_size = 0U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(current, 0U, TableLeafSpec{.rowid = 2, .payload_size = 0U},
                                      {}, workspace));
    RequireStatus(InsertTableLeafCell(right, 0U, TableLeafSpec{.rowid = 3, .payload_size = 0U}, {},
                                      workspace));
    owner.Release(parent_allocation.owner_slot);
    owner.Release(current_allocation.owner_slot);
    owner.Release(right_allocation.owner_slot);
    owner.Release(left_allocation.owner_slot);

    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    const TableSeekResult found = TakeValue(cursor.SeekTable(2));
    ASSERT_EQ(3U, found.tree_depth);
    RequireStatus(cursor.PromoteCurrent());
    const std::size_t parent_slot = TakeValue(owner.Borrow(parent_allocation.page_number));
    RequireStatus(owner.Promote(parent_slot));
    MutableBtreePage live_parent = TakeValue(MutableBtreePage::Open(owner, parent_slot, geometry));
    const ByteBuffer staged_divider = TableInteriorCell(current_allocation.page_number, 1);
    RequireStatus(live_parent.InsertCell(33U, staged_divider.view(), current_allocation.page_number,
                                         staged_divider_storage.mutable_view(), workspace));
    RequireStatus(live_parent.SetRightmostChild(right_allocation.page_number));
    ASSERT_EQ(1U, live_parent.staged_count());
    MutableBtreePage live_current =
        TakeValue(MutableBtreePage::Open(owner, cursor.current_owner_slot(), geometry));

    RequireStatus(cursor.Balance(std::move(live_current), workspace));

    EXPECT_EQ(BtreeCursorPhase::Invalid, cursor.state());
    EXPECT_EQ(2U, cursor.depth());
    const ByteBuffer parent_image = SnapshotPage(*pager, owner, parent_allocation.page_number);
    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(parent_image.view(), parent_allocation.page_number, geometry));
    EXPECT_EQ(32U, parent_view.cell_count());
    EXPECT_EQ(left_allocation.page_number, parent_view.rightmost_child().value_or(PageNumber{}));
    const ByteBuffer combined_image = SnapshotPage(*pager, owner, left_allocation.page_number);
    const BtreePageView combined = TakeValue(
        BtreePageView::Parse(combined_image.view(), left_allocation.page_number, geometry));
    ASSERT_EQ(3U, combined.cell_count());
    for (std::size_t index = 0U; index < combined.cell_count(); ++index) {
      EXPECT_EQ(static_cast<std::int64_t>(index + 1U), TakeValue(combined.cell(index)).rowid());
    }
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, CursorBalanceShallowsAnUnderfullRootChild) {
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
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage child_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const std::size_t root_slot = TakeValue(owner.Borrow(PageNumber{1}));
    MutableBtreePage root = TakeValue(MutableBtreePage::Open(owner, root_slot, geometry));
    RequireStatus(root.Zero(BtreePageType::InteriorTable));
    MutableBtreePage child = TakeValue(MutableBtreePage::Initialize(
        owner, child_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(root.SetRightmostChild(child.page_number()));
    RequireStatus(InsertTableLeafCell(child, 0U, TableLeafSpec{.rowid = 1, .payload_size = 0U}, {},
                                      workspace));
    owner.Release(child_allocation.owner_slot);

    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    const TableSeekResult found = TakeValue(cursor.SeekTable(1));
    ASSERT_EQ(2U, found.tree_depth);
    RequireStatus(cursor.PromoteCurrent());
    MutableBtreePage current =
        TakeValue(MutableBtreePage::Open(owner, cursor.current_owner_slot(), geometry));

    RequireStatus(cursor.Balance(std::move(current), workspace));

    EXPECT_EQ(BtreeCursorPhase::Invalid, cursor.state());
    EXPECT_EQ(1U, cursor.depth());
    const ByteView root_bytes = TakeValue(owner.Frame(root_slot)).get().bytes();
    const BtreePageView root_view =
        TakeValue(BtreePageView::Parse(root_bytes, PageNumber{1}, geometry));
    ASSERT_EQ(BtreePageType::LeafTable, root_view.type());
    ASSERT_EQ(1U, root_view.cell_count());
    EXPECT_EQ(1, TakeValue(root_view.cell(0U)).rowid());
    EXPECT_EQ(PageNumber{2}, PageNumber{Load32(root_bytes, 32U)});
    EXPECT_EQ(1U, Load32(root_bytes, 36U));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, CursorBalanceStopsAtTheReferenceFreeSpaceThreshold) {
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
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage child_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const std::size_t root_slot = TakeValue(owner.Borrow(PageNumber{1}));
    MutableBtreePage root = TakeValue(MutableBtreePage::Open(owner, root_slot, geometry));
    RequireStatus(root.Zero(BtreePageType::InteriorTable));
    MutableBtreePage child = TakeValue(MutableBtreePage::Initialize(
        owner, child_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(root.SetRightmostChild(child.page_number()));
    RequireStatus(InsertTableLeafCell(child, 0U, TableLeafSpec{.rowid = 1, .payload_size = 200U},
                                      {}, workspace));
    owner.Release(child_allocation.owner_slot);

    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    const TableSeekResult found = TakeValue(cursor.SeekTable(1));
    ASSERT_EQ(2U, found.tree_depth);
    RequireStatus(cursor.PromoteCurrent());
    MutableBtreePage current =
        TakeValue(MutableBtreePage::Open(owner, cursor.current_owner_slot(), geometry));
    const ByteBuffer root_before =
        ByteBuffer::CopyOf(TakeValue(owner.Frame(root_slot)).get().bytes());
    const ByteBuffer child_before =
        ByteBuffer::CopyOf(TakeValue(owner.Frame(cursor.current_owner_slot())).get().bytes());

    RequireStatus(cursor.Balance(std::move(current), workspace));

    EXPECT_EQ(BtreeCursorPhase::Invalid, cursor.state());
    EXPECT_EQ(2U, cursor.depth());
    EXPECT_TRUE(
        std::ranges::equal(root_before.view(), TakeValue(owner.Frame(root_slot)).get().bytes()));
    EXPECT_TRUE(std::ranges::equal(
        child_before.view(), TakeValue(owner.Frame(cursor.current_owner_slot())).get().bytes()));
    EXPECT_EQ(0U, Load32(TakeValue(owner.Frame(root_slot)).get().bytes(), 36U));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, DeepensAnOverfullLeafRootAndTransfersItsStagedCell) {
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
    const std::size_t root_slot = TakeValue(owner.AcquireWrite(PageNumber{1}));
    MutableBtreePage root = TakeValue(MutableBtreePage::Open(owner, root_slot, geometry));
    RequireStatus(InsertTableLeafCell(root, 0U, TableLeafSpec{.rowid = 1, .payload_size = 380U}, {},
                                      workspace));
    std::array<std::byte, 32> staged_copy{};
    RequireStatus(InsertTableLeafCell(root, 1U, TableLeafSpec{.rowid = 2, .payload_size = 20U},
                                      MutableByteView{staged_copy}, workspace));
    const ByteView root_before = TakeValue(owner.Frame(root_slot)).get().bytes();
    const BtreePageView root_before_view =
        TakeValue(BtreePageView::Parse(root_before, PageNumber{1}, geometry));
    const std::size_t copied_prefix_size = 108U + root_before_view.cell_count() * 2U;
    const ByteBuffer copied_prefix =
        ByteBuffer::CopyOf(root_before.subspan(100U, copied_prefix_size));
    const ByteBuffer cell_content =
        ByteBuffer::CopyOf(root_before.subspan(root_before_view.cell_content_offset().value()));
    std::array<std::byte, 100> expected_header{};
    std::ranges::copy(root_before.first<100>(), expected_header.begin());
    Store32(MutableByteView{expected_header}, 28U, 2U);

    const MutableBtreePage child = TakeValue(MutableBtreePage::BalanceDeeper(root));

    EXPECT_EQ(PageNumber{2}, child.page_number());
    EXPECT_EQ(2U, owner.size());
    EXPECT_EQ(0U, root.staged_count());
    const ByteView root_bytes = TakeValue(owner.Frame(root_slot)).get().bytes();
    EXPECT_TRUE(std::ranges::equal(expected_header, root_bytes.first<100>()));
    const BtreePageView root_view =
        TakeValue(BtreePageView::Parse(root_bytes, PageNumber{1}, geometry));
    EXPECT_EQ(BtreePageType::InteriorTable, root_view.type());
    EXPECT_EQ(0U, root_view.cell_count());
    EXPECT_EQ(child.page_number(), root_view.rightmost_child().value_or(PageNumber{}));

    const BtreePageView child_view = TakeValue(BtreePageView::Parse(
        TakeValue(owner.Frame(TakeValue(owner.Borrow(child.page_number())))).get().bytes(),
        child.page_number(), geometry));
    EXPECT_EQ(BtreePageType::LeafTable, child_view.type());
    ASSERT_EQ(1U, child_view.cell_count());
    EXPECT_EQ(1, TakeValue(child_view.cell(0U)).rowid());
    const ByteView child_bytes =
        TakeValue(owner.Frame(TakeValue(owner.Borrow(child.page_number())))).get().bytes();
    EXPECT_TRUE(
        std::ranges::equal(copied_prefix.view(), child_bytes.first(copied_prefix.size().value())));
    EXPECT_TRUE(std::ranges::equal(cell_content.view(),
                                   child_bytes.subspan(child_view.cell_content_offset().value())));
    ASSERT_EQ(1U, child.staged_count());
    const std::optional<StagedCell> staged = child.staged_cell(0U);
    ASSERT_TRUE(staged.has_value());
    EXPECT_EQ(1U, staged->index);
    const ByteBuffer staged_page = CellImagePage(staged->bytes, BtreePageType::LeafTable, geometry);
    EXPECT_EQ(
        2,
        TakeValue(
            TakeValue(BtreePageView::Parse(staged_page.view(), PageNumber{98}, geometry)).cell(0U))
            .rowid());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, DeepensAnInteriorRootWithoutChangingTheChildPageKind) {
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
    const AllocatedBtreePage root_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage existing_child = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage root = TakeValue(MutableBtreePage::Initialize(
        owner, root_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    RequireStatus(root.SetRightmostChild(existing_child.page_number));
    const ByteBuffer large_divider = TableInteriorCell(existing_child.page_number, -1);
    for (std::size_t index = 0U; index < 33U; ++index) {
      RequireStatus(
          root.InsertCell(index, large_divider.view(), existing_child.page_number, {}, workspace));
    }
    std::array<std::byte, 16> staged_copy{};
    const ByteBuffer staged_divider = TableInteriorCell(existing_child.page_number, 1);
    RequireStatus(root.InsertCell(33U, staged_divider.view(), existing_child.page_number,
                                  MutableByteView{staged_copy}, workspace));
    ASSERT_EQ(1U, root.staged_count());

    const MutableBtreePage child = TakeValue(MutableBtreePage::BalanceDeeper(root));

    EXPECT_EQ(BtreePageType::InteriorTable, root.type());
    EXPECT_EQ(BtreePageType::InteriorTable, child.type());
    EXPECT_EQ(0U, root.cell_count());
    EXPECT_EQ(0U, root.staged_count());
    EXPECT_EQ(33U, child.cell_count());
    EXPECT_EQ(1U, child.staged_count());
    const BtreePageView root_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(root_allocation.owner_slot)).get().bytes(),
                             root.page_number(), geometry));
    EXPECT_EQ(child.page_number(), root_view.rightmost_child().value_or(PageNumber{}));
    const BtreePageView child_view = TakeValue(BtreePageView::Parse(
        TakeValue(owner.Frame(TakeValue(owner.Borrow(child.page_number())))).get().bytes(),
        child.page_number(), geometry));
    EXPECT_EQ(existing_child.page_number, child_view.rightmost_child().value_or(PageNumber{}));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, RejectsRootDeepeningWhenAStagedCellAliasesTheRootPage) {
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
    const std::size_t root_slot = TakeValue(owner.AcquireWrite(PageNumber{1}));
    MutableBtreePage root = TakeValue(MutableBtreePage::Open(owner, root_slot, geometry));
    RequireStatus(InsertTableLeafCell(root, 0U, TableLeafSpec{.rowid = 1, .payload_size = 380U}, {},
                                      workspace));
    const ByteView root_bytes = TakeValue(owner.Frame(root_slot)).get().bytes();
    const BtreePageView root_view =
        TakeValue(BtreePageView::Parse(root_bytes, PageNumber{1}, geometry));
    const std::size_t cell_offset = TakeValue(root_view.cell_offset(0U)).value();
    const std::size_t cell_size = TakeValue(root_view.cell(0U)).encoded_size().value();
    RequireStatus(root.InsertCell(1U, root_bytes.subspan(cell_offset, cell_size), std::nullopt, {},
                                  workspace));
    ASSERT_EQ(1U, root.staged_count());
    const ByteBuffer before = ByteBuffer::CopyOf(root_bytes);

    const auto deepened = MutableBtreePage::BalanceDeeper(root);

    ASSERT_FALSE(deepened.has_value());
    EXPECT_EQ(ErrorCode::Corruption, deepened.error().code());
    EXPECT_EQ(1U, pager->page_count());
    EXPECT_TRUE(std::ranges::equal(before.view(), TakeValue(owner.Frame(root_slot)).get().bytes()));
    EXPECT_FALSE(pager->write_failure_code().has_value());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeInsert, InsertsTableRowsInOrderAndRejectsInsertOnlyDuplicates) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const auto insert = [&database, &pager, &workspace](std::int64_t rowid, std::byte value,
                                                      BtreeInsertMode mode) {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    const std::array payload{value};
    return cursor.InsertTable(rowid, payload, mode, workspace);
  };

  RequireStatus(insert(2, std::byte{0x22}, BtreeInsertMode::InsertOnly));
  RequireStatus(insert(1, std::byte{0x11}, BtreeInsertMode::InsertOnly));
  RequireStatus(insert(3, std::byte{0x33}, BtreeInsertMode::InsertOnly));

  const ByteBuffer before =
      ByteBuffer::CopyOf(TakeValue(pager->ReadPage(PageNumber{1})).frame().bytes());
  const auto duplicate = insert(2, std::byte{0x7f}, BtreeInsertMode::InsertOnly);
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate.error().code());
  EXPECT_TRUE(
      std::ranges::equal(before.view(), TakeValue(pager->ReadPage(PageNumber{1})).frame().bytes()));
  EXPECT_FALSE(pager->write_failure_code().has_value());

  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  const ByteBuffer root_image = SnapshotPage(*pager, PageNumber{1});
  const BtreePageView root =
      TakeValue(BtreePageView::Parse(root_image.view(), PageNumber{1}, geometry));
  ASSERT_EQ(BtreePageType::LeafTable, root.type());
  ASSERT_EQ(3U, root.cell_count());
  for (std::size_t index = 0U; index < root.cell_count(); ++index) {
    const BtreeCellView cell = TakeValue(root.cell(index));
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), cell.rowid());
    ASSERT_EQ(1U, cell.local_payload().size());
    EXPECT_EQ(static_cast<std::byte>((index + 1U) * 0x11U), cell.local_payload()[0]);
  }
  RequireStatus(pager->Rollback());
}

TEST(WritableCursor, MatchesNativeNearestPredecessorInsteadOfAlwaysChoosingSuccessor) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginWrite());
  ByteBuffer workspace_reconstruction_scratch{pager.page_size()};
  BtreeWriteWorkspace workspace = TakeValue(BtreeWriteWorkspace::Create(
      pager.page_size(), workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    constexpr std::array payload{std::byte{0x41}};
    for (const std::int64_t rowid : {2, 4, 6}) {
      RequireStatus(cursor.InsertTable(rowid, payload, BtreeInsertMode::InsertOnly, workspace));
    }

    const TableSeekResult nearest = TakeValue(cursor.SeekTable(3));

    EXPECT_FALSE(nearest.exact);
    EXPECT_EQ(-1, nearest.comparison);
    EXPECT_EQ(1U, nearest.insertion_index);
    EXPECT_EQ(0U, cursor.current_index());
    const BtreePageView page = TakeValue(cursor.CurrentPage());
    EXPECT_EQ(2, TakeValue(page.cell(cursor.current_index())).rowid());
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeInsert, BalancesASequenceOfLargeTableRows) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const std::array<std::int64_t, 6> insertion_order{3, 1, 5, 2, 4, 6};
  for (const std::int64_t rowid : insertion_order) {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    const ByteBuffer payload =
        FilledBuffer(380U, static_cast<std::byte>(static_cast<std::uint8_t>(rowid)));
    RequireStatus(
        cursor.InsertTable(rowid, payload.view(), BtreeInsertMode::InsertOnly, workspace));
  }

  EXPECT_GT(pager->page_count(), 1U);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  const ByteBuffer root_image = SnapshotPage(*pager, PageNumber{1});
  const BtreePageView root =
      TakeValue(BtreePageView::Parse(root_image.view(), PageNumber{1}, geometry));
  EXPECT_EQ(BtreePageType::InteriorTable, root.type());
  for (std::int64_t rowid = 1; rowid <= 6; ++rowid) {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    const TableSeekResult found = TakeValue(cursor.SeekTable(rowid));
    ASSERT_TRUE(found.exact);
    const BtreePageView page = TakeValue(cursor.CurrentPage());
    const BtreeCellView cell = TakeValue(page.cell(cursor.current_index()));
    ASSERT_EQ(380U, cell.local_payload().size());
    EXPECT_EQ(static_cast<std::byte>(static_cast<std::uint8_t>(rowid)), cell.local_payload()[0]);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeInsert, SameSizeReplacementRetainsOverflowPages) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const ByteBuffer original = FilledBuffer(2'000U, std::byte{0x11});
  const ByteBuffer replacement = FilledBuffer(2'000U, std::byte{0x22});
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.InsertTable(7, original.view(), BtreeInsertMode::InsertOnly, workspace));
  }

  PageNumber first_overflow;
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    ASSERT_TRUE(TakeValue(cursor.SeekTable(7)).exact);
    const BtreeCellView cell =
        TakeValue(TakeValue(cursor.CurrentPage()).cell(cursor.current_index()));
    first_overflow = cell.first_overflow_page().value_or(PageNumber{});
    ASSERT_NE(PageNumber{}, first_overflow);
  }
  const std::uint32_t page_count_before = pager->page_count();
  const std::uint32_t free_count_before =
      Load32(TakeValue(pager->ReadPage(PageNumber{1})).frame().bytes(), 36U);

  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.InsertTable(7, replacement.view(), BtreeInsertMode::Replace, workspace));
  }

  EXPECT_EQ(page_count_before, pager->page_count());
  EXPECT_EQ(free_count_before,
            Load32(TakeValue(pager->ReadPage(PageNumber{1})).frame().bytes(), 36U));
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    ASSERT_TRUE(TakeValue(cursor.SeekTable(7)).exact);
    const BtreeCellView cell =
        TakeValue(TakeValue(cursor.CurrentPage()).cell(cursor.current_index()));
    EXPECT_EQ(first_overflow, cell.first_overflow_page().value_or(PageNumber{}));
    EXPECT_TRUE(std::ranges::all_of(cell.local_payload(),
                                    [](std::byte value) { return value == std::byte{0x22}; }));
  }
  {
    const auto overflow_pin = TakeValue(pager->ReadPage(first_overflow));
    const OverflowPageView overflow = TakeValue(OverflowPageView::Parse(
        overflow_pin.frame().bytes(),
        TakeValue(BtreePageGeometry::Create(pager->header()->page_size(),
                                            pager->header()->usable_size()))));
    EXPECT_TRUE(std::ranges::all_of(overflow.payload(),
                                    [](std::byte value) { return value == std::byte{0x22}; }));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeInsert, DifferentSizeReplacementReleasesTheOldOverflowChain) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const ByteBuffer original = FilledBuffer(2'000U, std::byte{0x11});
  const ByteBuffer replacement = FilledBuffer(10U, std::byte{0x33});
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.InsertTable(9, original.view(), BtreeInsertMode::InsertOnly, workspace));
  }
  const std::uint32_t free_count_before =
      Load32(TakeValue(pager->ReadPage(PageNumber{1})).frame().bytes(), 36U);

  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.InsertTable(9, replacement.view(), BtreeInsertMode::Replace, workspace));
  }

  EXPECT_GT(Load32(TakeValue(pager->ReadPage(PageNumber{1})).frame().bytes(), 36U),
            free_count_before);
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    ASSERT_TRUE(TakeValue(cursor.SeekTable(9)).exact);
    const BtreeCellView cell =
        TakeValue(TakeValue(cursor.CurrentPage()).cell(cursor.current_index()));
    EXPECT_EQ(ByteCount{10}, cell.payload_size());
    EXPECT_FALSE(cell.first_overflow_page().has_value());
    EXPECT_TRUE(std::ranges::all_of(cell.local_payload(),
                                    [](std::byte value) { return value == std::byte{0x33}; }));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeInsert, SameLocalCellSizeReplacementKeepsTheCellOffset) {
  test::WritePagerFixedVfs vfs{false};
  auto database = OpenInitialized<BtreeDatabase>(vfs);
  Pager* const pager = database == nullptr ? nullptr : &database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.InsertTable(1, {}, BtreeInsertMode::InsertOnly, workspace));
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  const ByteBuffer before_image = SnapshotPage(*pager, PageNumber{1});
  const BtreePageView before =
      TakeValue(BtreePageView::Parse(before_image.view(), PageNumber{1}, geometry));
  const ByteCount offset_before = TakeValue(before.cell_offset(0U));
  const ByteCount free_before = TakeValue(before.AnalyzeFreeSpace()).total();

  const std::array payload{std::byte{0x44}};
  {
    MutationPageOwner owner{*pager};
    WritableCursor cursor = TakeValue(WritableCursor::OpenTable(*database, owner, PageNumber{1}));
    RequireStatus(cursor.InsertTable(1, payload, BtreeInsertMode::Replace, workspace));
  }

  const ByteBuffer after_image = SnapshotPage(*pager, PageNumber{1});
  const BtreePageView after =
      TakeValue(BtreePageView::Parse(after_image.view(), PageNumber{1}, geometry));
  EXPECT_EQ(offset_before, TakeValue(after.cell_offset(0U)));
  EXPECT_EQ(free_before, TakeValue(after.AnalyzeFreeSpace()).total());
  const BtreeCellView cell = TakeValue(after.cell(0U));
  EXPECT_EQ(ByteCount{1}, cell.payload_size());
  ASSERT_EQ(1U, cell.local_payload().size());
  EXPECT_EQ(std::byte{0x44}, cell.local_payload()[0]);
  RequireStatus(pager->Rollback());
}

TEST(BtreeInsert, InsertsIndexRecordsInOrderAndRejectsDuplicates) {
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
  const auto insert = [&database, &pager, &workspace, &columns, options, root_page](
                          std::int64_t value, BtreeInsertMode mode) {
    std::array<SqlValue, 1> key{SqlValue::Integer(value)};
    const ByteBuffer record = TakeValue(EncodeRecord(key, options));
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    return cursor.InsertIndex(record.view(), key, mode, scratch, workspace);
  };

  RequireStatus(insert(2, BtreeInsertMode::InsertOnly));
  RequireStatus(insert(1, BtreeInsertMode::InsertOnly));
  RequireStatus(insert(3, BtreeInsertMode::InsertOnly));
  const ByteBuffer before = SnapshotPage(*pager, root_page);
  const auto duplicate = insert(2, BtreeInsertMode::InsertOnly);
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate.error().code());
  EXPECT_TRUE(std::ranges::equal(before.view(), SnapshotPage(*pager, root_page).view()));
  EXPECT_FALSE(pager->write_failure_code().has_value());
  {
    std::array<SqlValue, 1> stored_key{SqlValue::Integer(1)};
    const ByteBuffer mismatched_record = TakeValue(EncodeRecord(stored_key, options));
    std::array<SqlValue, 1> comparison_key{SqlValue::Integer(9)};
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, columns, options));
    ResizablePayloadScratch scratch;
    const auto mismatched = cursor.InsertIndex(mismatched_record.view(), comparison_key,
                                               BtreeInsertMode::InsertOnly, scratch, workspace);
    ASSERT_FALSE(mismatched.has_value());
    EXPECT_EQ(ErrorCode::Misuse, mismatched.error().code());
  }
  EXPECT_TRUE(std::ranges::equal(before.view(), SnapshotPage(*pager, root_page).view()));
  {
    std::array<SqlValue, 2> stored_key{SqlValue::Integer(4), SqlValue::Integer(5)};
    const ByteBuffer record = TakeValue(EncodeRecord(stored_key, options));
    std::array<SqlValue, 1> prefix{SqlValue::Integer(4)};
    const std::array<IndexColumnOrder, 2> two_columns{
        IndexColumnOrder{BinaryCollation()},
        IndexColumnOrder{BinaryCollation()},
    };
    MutationPageOwner owner{*pager};
    WritableCursor cursor =
        TakeValue(test::OpenWritableIndexCursor(*database, owner, root_page, two_columns, options));
    ResizablePayloadScratch scratch;
    const auto incomplete =
        cursor.InsertIndex(record.view(), prefix, BtreeInsertMode::InsertOnly, scratch, workspace);
    ASSERT_FALSE(incomplete.has_value());
    EXPECT_EQ(ErrorCode::Misuse, incomplete.error().code());
  }
  EXPECT_TRUE(std::ranges::equal(before.view(), SnapshotPage(*pager, root_page).view()));

  const ByteBuffer root_image = SnapshotPage(*pager, root_page);
  const BtreePageView root =
      TakeValue(BtreePageView::Parse(root_image.view(), root_page, geometry));
  ASSERT_EQ(BtreePageType::LeafIndex, root.type());
  ASSERT_EQ(3U, root.cell_count());
  for (std::size_t index = 0U; index < root.cell_count(); ++index) {
    const std::array<SqlValue, 1> key{
        SqlValue::Integer(static_cast<std::int64_t>(index) + 1),
    };
    const ByteBuffer expected = TakeValue(EncodeRecord(key, options));
    EXPECT_TRUE(std::ranges::equal(expected.view(), TakeValue(root.cell(index)).local_payload()));
  }
  RequireStatus(pager->Rollback());
}
}  // namespace
}  // namespace modern_sqlite::btree_internal
