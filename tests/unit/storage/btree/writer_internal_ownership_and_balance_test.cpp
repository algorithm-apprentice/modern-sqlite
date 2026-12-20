#include "tests/unit/storage/btree/writer_internal_test_support.hpp"

namespace modern_sqlite::btree_internal {
namespace {

using namespace writer_internal_test_support;

TEST(MutationPageOwner, BorrowsExplicitlyAndRejectsStructuralAliases) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<Pager> pager = test::OpenWritePager(vfs, 4U);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  MutationPageOwner owner{*pager};

  const std::size_t slot = TakeValue(owner.AcquireRead(PageNumber{2}));
  EXPECT_EQ(slot, TakeValue(owner.Borrow(PageNumber{2})));
  const auto duplicate = owner.AcquireRead(PageNumber{2});
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::Corruption, duplicate.error().code());
  EXPECT_EQ(1U, owner.size());

  owner.Release(slot);
  EXPECT_EQ(0U, owner.size());
  RequireStatus(pager->Rollback());
}

TEST(MutationPageOwner, PromotesInPlaceAndRejectsAnExternalAlias) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<Pager> pager = test::OpenWritePager(vfs, 4U);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  MutationPageOwner owner{*pager};
  {
    const auto external = TakeValue(pager->ReadPage(PageNumber{2}));
    const std::size_t aliased_slot = TakeValue(owner.AcquireRead(PageNumber{2}));

    const auto busy = owner.Promote(aliased_slot);
    ASSERT_FALSE(busy.has_value());
    EXPECT_EQ(ErrorCode::Busy, busy.error().code());
    EXPECT_EQ(0U, owner.size());
  }

  const std::size_t slot = TakeValue(owner.AcquireRead(PageNumber{2}));
  const PageFrame* const frame = &TakeValue(owner.Frame(slot)).get();
  RequireStatus(owner.Promote(slot));
  EXPECT_TRUE(owner.IsWritable(slot));
  EXPECT_EQ(frame, &TakeValue(owner.Frame(slot)).get());
  TakeValue(owner.MutableBytes(slot))[100] = std::byte{0x55};
  owner.Release(slot);
  RequireStatus(pager->Rollback());
}

TEST(MutationPageOwner, HandsOffEveryWriteSlotWithoutChangingPhysicalOwnership) {
  test::WritePagerFixedVfs vfs;
  auto pager = test::OpenWritePager(vfs, 4U);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const std::array slots{
        TakeValue(owner.AcquireWrite(PageNumber{1})),
        TakeValue(owner.AcquireWrite(PageNumber{2})),
    };
    const std::array frames{
        &TakeValue(owner.Frame(slots[0])).get(),
        &TakeValue(owner.Frame(slots[1])).get(),
    };
    const std::size_t pins = pager->cache_pin_count();
    ASSERT_EQ(2U, pins);
    RequireStatus(owner.DemoteWrites(owner.mutation_sequence()));
    EXPECT_EQ(2U, owner.size());
    EXPECT_EQ(pins, pager->cache_pin_count());
    for (std::size_t slot = 0; slot < kMaximumMutationPages; ++slot) {
      EXPECT_FALSE(owner.IsWritable(slot));
    }
    for (std::size_t index = 0; index < slots.size(); ++index) {
      EXPECT_EQ(frames[index], &TakeValue(owner.Frame(slots[index])).get());
      auto peer = pager->ReadPage(PageNumber{static_cast<std::uint32_t>(index + 1U)});
      ASSERT_TRUE(peer.has_value());
      EXPECT_EQ(frames[index], &peer->frame());
    }
    EXPECT_EQ(pins, pager->cache_pin_count());
  }
  EXPECT_EQ(0U, pager->cache_pin_count());
  RequireStatus(pager->Rollback());
}

TEST(MutationPageOwner, PreflightsAllWriteHandoffsAndLatchesPostMutationFailure) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const ByteBuffer original = ByteBuffer::CopyOf(vfs.database_bytes());
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    ASSERT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  BtreeWriteWorkspace workspace = TakeValue(BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t first = TakeValue(owner.AcquireWrite(PageNumber{1}));
    const std::size_t second = TakeValue(owner.AcquireWrite(PageNumber{2}));
    const std::uint64_t checkpoint = owner.mutation_sequence();
    std::array<std::byte, 32> staged_copy{};
    {
      MutableBtreePage page = TakeValue(
          MutableBtreePage::Initialize(owner, second, geometry, BtreePageType::LeafTable));
      const ByteBuffer one = TableLeafCell(1, 230U);
      const ByteBuffer two = TableLeafCell(2, 11U);
      const ByteBuffer three = TableLeafCell(3, 250U);
      RequireStatus(page.InsertCell(0U, one.view(), std::nullopt, {}, workspace));
      RequireStatus(page.InsertCell(1U, three.view(), std::nullopt, {}, workspace));
      RequireStatus(
          page.InsertCell(1U, two.view(), std::nullopt, MutableByteView{staged_copy}, workspace));
      ASSERT_EQ(1U, page.staged_count());
    }
    ASSERT_GT(owner.mutation_sequence(), checkpoint);

    const auto handed_off = owner.DemoteWrites(checkpoint);

    ASSERT_FALSE(handed_off.has_value());
    EXPECT_EQ(ErrorCode::Misuse, handed_off.error().code());
    EXPECT_TRUE(owner.IsWritable(first));
    EXPECT_TRUE(owner.IsWritable(second));
    EXPECT_EQ(2U, owner.size());
    EXPECT_EQ(ErrorCode::Misuse, pager->write_failure_code());
  }
  const auto committed = pager->Commit();
  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(ErrorCode::Misuse, committed.error().code());
  RequireStatus(pager->Rollback());
  EXPECT_TRUE(std::ranges::equal(original.view(), vfs.database_bytes()));
}

TEST(MutationPageOwner, TemporaryLeaseKeepsCallerReferencesAndUnwindsForeignExceptions) {
  struct LeaseException {};
  for (const bool preowned : {false, true}) {
    SCOPED_TRACE(preowned);
    test::WritePagerFixedVfs vfs;
    auto pager = test::OpenWritePager(vfs, 4U);
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    RequireStatus(pager->BeginWrite());
    {
      MutationPageOwner owner{*pager};
      if (preowned) {
        static_cast<void>(TakeValue(owner.AcquireRead(PageNumber{1})));
      }
      const bool already_owned = owner.Find(PageNumber{1}).has_value();
      bool caught = false;
      try {
        const TemporaryOwnedPage lease{owner, PageNumber{1}, !already_owned};
        if (!already_owned) {
          static_cast<void>(TakeValue(owner.AcquireRead(PageNumber{1})));
        }
        ASSERT_EQ(1U, owner.size());
        throw LeaseException{};
      } catch (const LeaseException&) {
        caught = true;
      }
      EXPECT_TRUE(caught);
      EXPECT_EQ(preowned ? 1U : 0U, owner.size());
      EXPECT_EQ(preowned, owner.Find(PageNumber{1}).has_value());
    }
    EXPECT_EQ(0U, pager->cache_pin_count());
    RequireStatus(pager->Rollback());
  }
}

TEST(MutationPageOwner, RejectsUseAfterWriteGenerationChanges) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<Pager> pager = test::OpenWritePager(vfs, 4U);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  MutationPageOwner owner{*pager};
  const std::size_t slot = TakeValue(owner.AcquireRead(PageNumber{2}));
  owner.Release(slot);
  RequireStatus(pager->Rollback());
  RequireStatus(pager->BeginWrite());

  const auto stale = owner.AcquireRead(PageNumber{2});
  ASSERT_FALSE(stale.has_value());
  EXPECT_EQ(ErrorCode::SchemaChanged, stale.error().code());
  RequireStatus(pager->Rollback());
}

TEST(BtreeFreelist, AppendsThenReusesAnEmptyTrunk) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage appended = TakeValue(AllocateBtreePage(owner, geometry));
    EXPECT_EQ(PageNumber{2}, appended.page_number);
    EXPECT_FALSE(appended.reused_freelist);
    const ByteView page_one =
        TakeValue(owner.Frame(TakeValue(owner.Borrow(PageNumber{1})))).get().bytes();
    EXPECT_EQ(2U, LoadBigEndian<std::uint32_t>(page_one.subspan<28U, 4U>()));
    EXPECT_EQ(0U, LoadBigEndian<std::uint32_t>(page_one.subspan<36U, 4U>()));
  }
  RequireStatus(pager->Commit());

  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    RequireStatus(FreeBtreePage(owner, geometry, PageNumber{2}));
    const std::size_t page_one_slot = TakeValue(owner.Borrow(PageNumber{1}));
    const ByteView page_one = TakeValue(owner.Frame(page_one_slot)).get().bytes();
    EXPECT_EQ(2U, LoadBigEndian<std::uint32_t>(page_one.subspan<32U, 4U>()));
    EXPECT_EQ(1U, LoadBigEndian<std::uint32_t>(page_one.subspan<36U, 4U>()));
    const std::size_t trunk_slot = TakeValue(owner.Borrow(PageNumber{2}));
    const ByteView trunk = TakeValue(owner.Frame(trunk_slot)).get().bytes();
    EXPECT_EQ(0U, LoadBigEndian<std::uint32_t>(trunk.first<4U>()));
    EXPECT_EQ(0U, LoadBigEndian<std::uint32_t>(trunk.subspan<4U, 4U>()));
  }
  RequireStatus(pager->Commit());

  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage reused = TakeValue(AllocateBtreePage(owner, geometry));
    EXPECT_EQ(PageNumber{2}, reused.page_number);
    EXPECT_TRUE(reused.reused_freelist);
    const ByteView page_one =
        TakeValue(owner.Frame(TakeValue(owner.Borrow(PageNumber{1})))).get().bytes();
    EXPECT_EQ(0U, LoadBigEndian<std::uint32_t>(page_one.subspan<32U, 4U>()));
    EXPECT_EQ(0U, LoadBigEndian<std::uint32_t>(page_one.subspan<36U, 4U>()));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeFreelist, AppendsAndExtractsLeavesInSQLiteOrder) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    EXPECT_EQ(PageNumber{2}, TakeValue(AllocateBtreePage(owner, geometry)).page_number);
    EXPECT_EQ(PageNumber{3}, TakeValue(AllocateBtreePage(owner, geometry)).page_number);
  }
  RequireStatus(pager->Commit());

  const std::size_t writes_before_free = vfs.total_database_writes();
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    RequireStatus(FreeBtreePage(owner, geometry, PageNumber{2}));
    const std::size_t page_three_slot = TakeValue(owner.AcquireWrite(PageNumber{3}));
    TakeValue(owner.MutableBytes(page_three_slot))[100] = std::byte{0x7f};
  }
  {
    MutationPageOwner owner{*pager};
    RequireStatus(FreeBtreePage(owner, geometry, PageNumber{3}));
    EXPECT_TRUE(pager->PageContentRequired(PageNumber{3}));
    const ByteView trunk =
        TakeValue(owner.Frame(TakeValue(owner.AcquireRead(PageNumber{2})))).get().bytes();
    EXPECT_EQ(1U, LoadBigEndian<std::uint32_t>(trunk.subspan<4U, 4U>()));
    EXPECT_EQ(3U, LoadBigEndian<std::uint32_t>(trunk.subspan<8U, 4U>()));
  }
  RequireStatus(pager->Commit());
  EXPECT_EQ(writes_before_free + 2U, vfs.total_database_writes());

  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage leaf = TakeValue(AllocateBtreePage(owner, geometry));
    EXPECT_EQ(PageNumber{3}, leaf.page_number);
    EXPECT_TRUE(leaf.reused_freelist);
    EXPECT_FALSE(owner.Find(PageNumber{2}).has_value());
    {
      const auto trunk = TakeValue(pager->ReadPage(PageNumber{2}));
      EXPECT_EQ(0U, LoadBigEndian<std::uint32_t>(trunk.frame().bytes().subspan<4U, 4U>()));
    }
    const AllocatedBtreePage trunk_page = TakeValue(AllocateBtreePage(owner, geometry));
    EXPECT_EQ(PageNumber{2}, trunk_page.page_number);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeFreelist, SelectsNativeBulkNearbyLeafWithoutChangingDefaultOrder) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    for (std::uint32_t page = 2U; page <= 5U; ++page) {
      EXPECT_EQ(PageNumber{page}, TakeValue(AllocateBtreePage(owner, geometry)).page_number);
    }
  }
  RequireStatus(pager->Commit());
  RequireStatus(pager->BeginWrite());
  for (const PageNumber page : {PageNumber{2}, PageNumber{5}, PageNumber{3}, PageNumber{4}}) {
    MutationPageOwner owner{*pager};
    RequireStatus(FreeBtreePage(owner, geometry, page));
  }
  RequireStatus(pager->Commit());
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    EXPECT_EQ(PageNumber{3},
              TakeValue(AllocateBtreePage(owner, geometry, PageNumber{1})).page_number);
    EXPECT_EQ(PageNumber{5}, TakeValue(AllocateBtreePage(owner, geometry)).page_number);
    EXPECT_EQ(PageNumber{4},
              TakeValue(AllocateBtreePage(owner, geometry, PageNumber{4})).page_number);
    EXPECT_EQ(PageNumber{2}, TakeValue(AllocateBtreePage(owner, geometry)).page_number);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeFreelist, DontWriteGrowthStillCommitsTheExactPhysicalImageSize) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage trunk = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage leaf = TakeValue(AllocateBtreePage(owner, geometry));
    ASSERT_EQ(PageNumber{2}, trunk.page_number);
    ASSERT_EQ(PageNumber{3}, leaf.page_number);
    RequireStatus(FreeBtreePage(owner, geometry, trunk.page_number));
    RequireStatus(FreeBtreePage(owner, geometry, leaf.page_number));
    EXPECT_FALSE(owner.MutableBytes(leaf.owner_slot).has_value());
  }

  RequireStatus(pager->Commit());

  EXPECT_EQ(3U * test::kWritePagerPageSize, vfs.database_bytes().size());
  RequireStatus(pager->EndRead());
  pager.reset();
  pager = test::OpenWritePager(vfs, 64U);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  EXPECT_EQ(3U, pager->page_count());
  EXPECT_TRUE(pager->ReadPage(PageNumber{3}).has_value());
}

TEST(BtreeFreelist, UsesTheHistoricalTrunkLeafLimit) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  constexpr std::uint32_t kLeafCount = 512U / 4U - 8U;
  RequireStatus(pager->BeginWrite());
  {
    for (std::uint32_t page = 2U; page <= kLeafCount + 3U; ++page) {
      const auto allocated = TakeValue(pager->AllocatePage());
      EXPECT_EQ(PageNumber{page}, allocated.frame().page_number());
    }
    auto page_one = TakeValue(pager->WritePage(PageNumber{1}));
    Store32(page_one.mutable_bytes().value(), 28U, kLeafCount + 3U);
    Store32(page_one.mutable_bytes().value(), 32U, 2U);
    Store32(page_one.mutable_bytes().value(), 36U, kLeafCount + 1U);
    auto trunk = TakeValue(pager->WritePage(PageNumber{2}));
    Store32(trunk.mutable_bytes().value(), 0U, 0U);
    Store32(trunk.mutable_bytes().value(), 4U, kLeafCount);
    for (std::uint32_t index = 0U; index < kLeafCount; ++index) {
      Store32(trunk.mutable_bytes().value(), 8U + index * 4U, 3U + index);
    }
  }
  RequireStatus(pager->Commit());

  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const PageNumber freed{kLeafCount + 3U};
    RequireStatus(FreeBtreePage(owner, geometry, freed));
    const ByteView page_one =
        TakeValue(owner.Frame(TakeValue(owner.Borrow(PageNumber{1})))).get().bytes();
    EXPECT_EQ(freed.value(), LoadBigEndian<std::uint32_t>(page_one.subspan<32U, 4U>()));
    const ByteView new_trunk = TakeValue(owner.Frame(TakeValue(owner.Borrow(freed)))).get().bytes();
    EXPECT_EQ(2U, LoadBigEndian<std::uint32_t>(new_trunk.first<4U>()));
    EXPECT_EQ(0U, LoadBigEndian<std::uint32_t>(new_trunk.subspan<4U, 4U>()));
    EXPECT_FALSE(owner.Find(PageNumber{2}).has_value());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeFreelist, RejectsImpossibleHeaderCountsBeforeMutation) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  RequireStatus(pager->BeginWrite());
  {
    auto page_one = TakeValue(pager->WritePage(PageNumber{1}));
    Store32(page_one.mutable_bytes().value(), 32U, 1U);
    Store32(page_one.mutable_bytes().value(), 36U, 1U);
  }
  ByteBuffer before;
  {
    const auto page_one = TakeValue(pager->ReadPage(PageNumber{1}));
    before = ByteBuffer::CopyOf(page_one.frame().bytes());
  }
  {
    MutationPageOwner owner{*pager};
    const auto allocated = AllocateBtreePage(owner, geometry);
    ASSERT_FALSE(allocated.has_value());
    EXPECT_EQ(ErrorCode::Corruption, allocated.error().code());
  }
  {
    const auto after = TakeValue(pager->ReadPage(PageNumber{1}));
    EXPECT_TRUE(std::ranges::equal(before.view(), after.frame().bytes()));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeFreelist, RejectsAppendBeyondSqlitesMaximumPageNumber) {
  test::WritePagerFixedVfs vfs;
  vfs.SetReportedPageCount(0xfffffffeU);
  std::unique_ptr<Pager> pager = test::OpenWritePager(vfs, 4U);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  const auto geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  {
    MutationPageOwner owner{*pager};
    const auto appended = AllocateBtreePage(owner, geometry);
    ASSERT_FALSE(appended.has_value());
    EXPECT_EQ(ErrorCode::TooLarge, appended.error().code());
    EXPECT_EQ(0xfffffffeU, pager->page_count());
    EXPECT_EQ(0U, owner.mutation_sequence());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeFreelist, LatchesRollbackAfterPostHeaderCorruption) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  {
    auto page_one = TakeValue(pager->WritePage(PageNumber{1}));
    Store32(page_one.mutable_bytes().value(), 28U, 2U);
    Store32(page_one.mutable_bytes().value(), 32U, 2U);
    Store32(page_one.mutable_bytes().value(), 36U, 1U);
  }
  {
    auto trunk = TakeValue(pager->WritePage(PageNumber{2}));
    Store32(trunk.mutable_bytes().value(), 0U, 0U);
    Store32(trunk.mutable_bytes().value(), 4U, 127U);
  }
  RequireStatus(pager->Commit());

  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const auto allocated = AllocateBtreePage(owner, geometry);
    ASSERT_FALSE(allocated.has_value());
    EXPECT_EQ(ErrorCode::Corruption, allocated.error().code());
  }
  ASSERT_EQ(ErrorCode::Corruption, pager->write_failure_code());
  const auto blocked = pager->AllocatePage();
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::Corruption, blocked.error().code());
  RequireStatus(pager->Rollback());
}

TEST(BtreeFreelist, ContentHistorySurvivesIntegratedSavepointRollback) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    EXPECT_EQ(PageNumber{2}, TakeValue(AllocateBtreePage(owner, geometry)).page_number);
    EXPECT_EQ(PageNumber{3}, TakeValue(AllocateBtreePage(owner, geometry)).page_number);
  }
  RequireStatus(pager->Commit());
  const ByteBuffer original = ByteBuffer::CopyOf(vfs.database_bytes());

  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    RequireStatus(FreeBtreePage(owner, geometry, PageNumber{2}));
    RequireStatus(FreeBtreePage(owner, geometry, PageNumber{3}));
  }
  const auto savepoint = TakeValue(pager->CreateSavepoint());
  {
    MutationPageOwner owner{*pager};
    EXPECT_EQ(PageNumber{3}, TakeValue(AllocateBtreePage(owner, geometry)).page_number);
  }
  RequireStatus(pager->RollbackToSavepoint(savepoint));
  EXPECT_TRUE(pager->PageContentRequired(PageNumber{3}));
  RequireStatus(pager->Rollback());
  EXPECT_TRUE(std::ranges::equal(original.view(), vfs.database_bytes()));
}

TEST(BtreeOverflow, FormatsLocalTableAndInteriorIndexCellsInRetainedScratch) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const std::array<std::byte, 3> payload{
        std::byte{0x11},
        std::byte{0x22},
        std::byte{0x33},
    };
    const FormattedCell table =
        TakeValue(FillTableLeafCell(owner, geometry, workspace, -7, payload));
    EXPECT_EQ(0U, table.first_overflow_page.has_value());
    EXPECT_GE(table.bytes.size(), 4U);
    const ByteBuffer table_page = CellImagePage(table.bytes, BtreePageType::LeafTable, geometry);
    const auto parsed_table =
        TakeValue(BtreePageView::Parse(table_page.view(), PageNumber{98}, geometry));
    const BtreeCellView table_cell = TakeValue(parsed_table.cell(0U));
    EXPECT_EQ(-7, table_cell.rowid().value_or(0));
    EXPECT_TRUE(std::ranges::equal(payload, table_cell.local_payload()));

    const ByteBuffer record = TakeValue(EncodeRecord(std::array{SqlValue::Integer(42)}));
    const FormattedCell index = TakeValue(FillIndexCell(
        owner, geometry, workspace, record.view(), BtreePageType::InteriorIndex, PageNumber{7}));
    const ByteBuffer index_page =
        CellImagePage(index.bytes, BtreePageType::InteriorIndex, geometry);
    const auto parsed_index =
        TakeValue(BtreePageView::Parse(index_page.view(), PageNumber{98}, geometry));
    const BtreeCellView index_cell = TakeValue(parsed_index.cell(0U));
    EXPECT_EQ(PageNumber{7}, index_cell.left_child().value_or(PageNumber{}));
    EXPECT_TRUE(std::ranges::equal(record.view(), index_cell.local_payload()));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeOverflow, WritesAndClearsAReferenceOrderedOverflowChain) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  ByteBuffer payload = FilledBuffer(2'000U, std::byte{0x6a});
  payload.mutable_view().front() = std::byte{0x11};
  payload.mutable_view().back() = std::byte{0x22};

  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const FormattedCell formatted =
        TakeValue(FillTableLeafCell(owner, geometry, workspace, 9, payload.view()));
    ASSERT_TRUE(formatted.first_overflow_page.has_value());
    const ByteBuffer cell_page = CellImagePage(formatted.bytes, BtreePageType::LeafTable, geometry);
    const auto parsed_cell =
        TakeValue(BtreePageView::Parse(cell_page.view(), PageNumber{98}, geometry));
    const BtreeCellView cell = TakeValue(parsed_cell.cell(0U));
    ASSERT_TRUE(cell.first_overflow_page().has_value());
    EXPECT_EQ(payload.size().value(), cell.payload_size().value());
    EXPECT_TRUE(std::ranges::equal(payload.view().first(cell.local_payload().size()),
                                   cell.local_payload()));

    std::size_t offset = cell.local_payload().size();
    std::optional<PageNumber> current = cell.first_overflow_page();
    while (offset < payload.size().value()) {
      ASSERT_TRUE(current.has_value());
      const auto pin = TakeValue(pager->ReadPage(*current));
      const auto overflow = TakeValue(OverflowPageView::Parse(pin.frame().bytes(), geometry));
      const std::size_t count =
          std::min(overflow.payload().size(), payload.size().value() - offset);
      EXPECT_TRUE(std::ranges::equal(payload.view().subspan(offset, count),
                                     overflow.payload().first(count)));
      offset += count;
      current = overflow.next_page();
    }
    EXPECT_FALSE(current.has_value());

    RequireStatus(ClearCellOverflow(owner, geometry, cell));
    const ByteView page_one =
        TakeValue(owner.Frame(TakeValue(owner.Borrow(PageNumber{1})))).get().bytes();
    EXPECT_EQ(pager->page_count() - 1U, LoadBigEndian<std::uint32_t>(page_one.subspan<36U, 4U>()));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeOverflow, ClearsMoreThanThirtyFreelistTrunksWithBoundedPins) {
  auto vfs = std::make_unique<test::WritePagerMemoryVfs<std::size_t{4U} * 1024U * 1024U>>(false);
  std::unique_ptr<Pager> pager = test::OpenWritePager(*vfs, 64U);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  RequireStatus(test::InitializeEmptyBtreeImage(*pager));
  RequireStatus(pager->Commit());
  const auto geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{pager->page_size()};
  BtreeWriteWorkspace workspace = TakeValue(BtreeWriteWorkspace::Create(
      pager->page_size(), workspace_reconstruction_scratch.mutable_view()));
  const ByteBuffer payload = FilledBuffer(std::size_t{2U} * 1024U * 1024U, std::byte{0x6a});
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const auto formatted =
        TakeValue(FillTableLeafCell(owner, geometry, workspace, 1, payload.view()));
    const ByteBuffer cell_page = CellImagePage(formatted.bytes, BtreePageType::LeafTable, geometry);
    const auto parsed = TakeValue(BtreePageView::Parse(cell_page.view(), PageNumber{98}, geometry));
    const auto cell = TakeValue(parsed.cell(0U));

    RequireStatus(ClearCellOverflow(owner, geometry, cell));

    EXPECT_EQ(1U, owner.size());
    const ByteView page_one =
        TakeValue(owner.Frame(TakeValue(owner.Borrow(PageNumber{1})))).get().bytes();
    EXPECT_EQ(pager->page_count() - 1U, LoadBigEndian<std::uint32_t>(page_one.subspan<36U, 4U>()));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeOverflow, OverwritesEqualPayloadsWithoutChangingOverflowOwnership) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  const ByteBuffer original = FilledBuffer(2'000U, std::byte{0x31});
  ByteBuffer replacement = FilledBuffer(2'000U, std::byte{0x72});
  replacement.mutable_view().front() = std::byte{0x11};
  replacement.mutable_view().back() = std::byte{0x22};

  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const FormattedCell formatted =
        TakeValue(FillTableLeafCell(owner, geometry, workspace, 12, original.view()));
    const AllocatedBtreePage table_page = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage page = TakeValue(MutableBtreePage::Initialize(
        owner, table_page.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(page.InsertCell(0U, formatted.bytes, std::nullopt, {}, workspace));
    const std::uint32_t page_count = pager->page_count();
    const ByteView before = TakeValue(owner.Frame(table_page.owner_slot)).get().bytes();
    const auto parsed = TakeValue(BtreePageView::Parse(before, table_page.page_number, geometry));
    const BtreeCellView cell = TakeValue(parsed.cell(0U));
    ASSERT_TRUE(cell.first_overflow_page().has_value());
    std::vector<PageNumber> overflow_pages;
    std::optional<PageNumber> current = cell.first_overflow_page();
    std::size_t remaining = replacement.size().value() - cell.local_payload().size();
    while (remaining != 0U) {
      ASSERT_TRUE(current.has_value());
      overflow_pages.push_back(*current);
      const auto pin = TakeValue(pager->ReadPage(*current));
      const auto overflow = TakeValue(OverflowPageView::Parse(pin.frame().bytes(), geometry));
      const std::size_t count = std::min(geometry.overflow_payload_capacity().value(), remaining);
      remaining -= count;
      current = overflow.next_page();
    }

    RequireStatus(page.OverwritePayload(0U, replacement.view(), workspace));

    EXPECT_EQ(page_count, pager->page_count());
    const auto rewritten =
        TakeValue(BtreePageView::Parse(TakeValue(owner.Frame(table_page.owner_slot)).get().bytes(),
                                       table_page.page_number, geometry));
    const BtreeCellView rewritten_cell = TakeValue(rewritten.cell(0U));
    EXPECT_EQ(cell.first_overflow_page(), rewritten_cell.first_overflow_page());
    EXPECT_TRUE(std::ranges::equal(replacement.view().first(rewritten_cell.local_payload().size()),
                                   rewritten_cell.local_payload()));
    EXPECT_EQ(0U, pager->header()->freelist_page_count());
    EXPECT_FALSE(overflow_pages.empty());
    std::size_t offset = rewritten_cell.local_payload().size();
    for (std::size_t index = 0U; index < overflow_pages.size(); ++index) {
      const auto pin = TakeValue(pager->ReadPage(overflow_pages[index]));
      const auto overflow = TakeValue(OverflowPageView::Parse(pin.frame().bytes(), geometry));
      const std::size_t count =
          std::min(overflow.payload().size(), replacement.size().value() - offset);
      EXPECT_TRUE(std::ranges::equal(replacement.view().subspan(offset, count),
                                     overflow.payload().first(count)));
      offset += count;
      if (index + 1U < overflow_pages.size()) {
        EXPECT_EQ(overflow_pages[index + 1U], overflow.next_page().value_or(PageNumber{}));
      } else {
        EXPECT_FALSE(overflow.next_page().has_value());
      }
    }
    EXPECT_EQ(replacement.size().value(), offset);
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeOverflow, OverwritesAnOverlappingLocalPayloadSafely) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage table_page = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage page = TakeValue(MutableBtreePage::Initialize(
        owner, table_page.owner_slot, geometry, BtreePageType::LeafTable));
    const std::array<std::byte, 5> payload{
        std::byte{0x10}, std::byte{0x20}, std::byte{0x30}, std::byte{0x40}, std::byte{0x50},
    };
    const FormattedCell formatted =
        TakeValue(FillTableLeafCell(owner, geometry, workspace, 1, payload));
    RequireStatus(page.InsertCell(0U, formatted.bytes, std::nullopt, {}, workspace));
    const ByteView bytes = TakeValue(owner.Frame(table_page.owner_slot)).get().bytes();
    const auto parsed = TakeValue(BtreePageView::Parse(bytes, table_page.page_number, geometry));
    const BtreeCellView cell = TakeValue(parsed.cell(0U));
    const auto offset = static_cast<std::size_t>(cell.local_payload().data() - bytes.data());
    ASSERT_GT(offset, 0U);
    const ByteView overlapping = bytes.subspan(offset - 1U, payload.size());
    std::array<std::byte, 5> expected{};
    std::ranges::copy(overlapping, expected.begin());

    RequireStatus(page.OverwritePayload(0U, overlapping, workspace));

    const auto rewritten =
        TakeValue(BtreePageView::Parse(TakeValue(owner.Frame(table_page.owner_slot)).get().bytes(),
                                       table_page.page_number, geometry));
    EXPECT_TRUE(std::ranges::equal(expected, TakeValue(rewritten.cell(0U)).local_payload()));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeOverflow, StagesPageAliasedOverflowPayloadBeforeTheFirstCopy) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  RequireStatus(pager->BeginWrite());
  {
    MutationPageOwner owner{*pager};
    const AllocatedBtreePage table_page = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage page = TakeValue(MutableBtreePage::Initialize(
        owner, table_page.owner_slot, geometry, BtreePageType::LeafTable));
    const ByteBuffer initial = FilledBuffer(500U, std::byte{0x6a});
    const FormattedCell formatted =
        TakeValue(FillTableLeafCell(owner, geometry, workspace, 1, initial.view()));
    RequireStatus(page.InsertCell(0U, formatted.bytes, std::nullopt, {}, workspace));
    const ByteView aliased =
        TakeValue(owner.Frame(table_page.owner_slot)).get().bytes().first(initial.size().value());
    const ByteBuffer expected = ByteBuffer::CopyOf(aliased);

    RequireStatus(page.OverwritePayload(0U, aliased, workspace));

    const auto rewritten =
        TakeValue(BtreePageView::Parse(TakeValue(owner.Frame(table_page.owner_slot)).get().bytes(),
                                       table_page.page_number, geometry));
    const BtreeCellView cell = TakeValue(rewritten.cell(0U));
    ASSERT_TRUE(cell.first_overflow_page().has_value());
    EXPECT_TRUE(std::ranges::equal(expected.view().first(cell.local_payload().size()),
                                   cell.local_payload()));
    const auto overflow_pin = TakeValue(pager->ReadPage(*cell.first_overflow_page()));
    const auto overflow =
        TakeValue(OverflowPageView::Parse(overflow_pin.frame().bytes(), geometry));
    const auto remaining = expected.view().subspan(cell.local_payload().size());
    EXPECT_TRUE(std::ranges::equal(remaining, overflow.payload().first(remaining.size())));
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, AllocatesRetainedSQLiteScratchWithTheFourBytePrefix) {
  static_assert(!std::is_copy_constructible_v<MutableBtreePage>);
  static_assert(!std::is_copy_assignable_v<MutableBtreePage>);

  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));

  ASSERT_EQ(516U, workspace.cell_scratch_with_prefix().size());
  ASSERT_EQ(512U, workspace.cell_scratch().size());
  ASSERT_EQ(512U, workspace.rebuild_scratch().size());
  EXPECT_EQ(workspace_reconstruction_scratch.mutable_view().data(),
            workspace.rebuild_scratch().data());
  EXPECT_EQ(workspace.cell_scratch_with_prefix().data() + 4U, workspace.cell_scratch().data());
  EXPECT_TRUE(std::ranges::all_of(workspace.cell_scratch_with_prefix().first(4U),
                                  [](std::byte value) { return value == std::byte{0}; }));
}

TEST(BtreeWriteWorkspace, BorrowsTheExactReconstructionPageWithoutOwningItsLifetime) {
  for (const std::size_t page_size : {512U, 4096U, 65536U}) {
    ByteBuffer reconstruction{ByteCount{page_size}};
    std::ranges::fill(reconstruction.mutable_view(), std::byte{0x5a});
    {
      BtreeWriteWorkspace workspace = TakeValue(
          BtreeWriteWorkspace::Create(ByteCount{page_size}, reconstruction.mutable_view()));
      EXPECT_EQ(reconstruction.mutable_view().data(), workspace.rebuild_scratch().data());
      EXPECT_EQ(page_size, workspace.rebuild_scratch().size());
      EXPECT_EQ(page_size + 4U, workspace.cell_scratch_with_prefix().size());
      EXPECT_NE(reconstruction.mutable_view().data(), workspace.cell_scratch().data());
      EXPECT_TRUE(std::ranges::all_of(workspace.rebuild_scratch(),
                                      [](std::byte value) { return value == std::byte{0x5a}; }));
      workspace.rebuild_scratch().back() = std::byte{0x27};
    }
    EXPECT_EQ(std::byte{0x27}, reconstruction.view().back());
  }
}

TEST(BtreeWriteWorkspace, RejectsInvalidGeometryAndNonPageSizedReconstructionViews) {
  ByteBuffer reconstruction{ByteCount{512}};
  for (const std::size_t page_size : {0U, 511U, 513U, 131072U}) {
    const auto workspace =
        BtreeWriteWorkspace::Create(ByteCount{page_size}, reconstruction.mutable_view());
    ASSERT_FALSE(workspace.has_value());
    EXPECT_EQ(ErrorCode::Misuse, workspace.error().code());
  }
  for (const std::size_t size : {0U, 511U, 513U, 520U}) {
    ByteBuffer invalid{ByteCount{size}};
    const auto workspace = BtreeWriteWorkspace::Create(ByteCount{512}, invalid.mutable_view());
    ASSERT_FALSE(workspace.has_value());
    EXPECT_EQ(ErrorCode::Misuse, workspace.error().code());
  }
}

TEST(CellArray, EnforcesTheReferenceMaximumWithoutGrowingAfterCreation) {
  static_assert(sizeof(CellLocator) == 8U);
  static_assert(!std::is_copy_constructible_v<CellArray>);
  static_assert(!std::is_copy_assignable_v<CellArray>);
  static_assert(std::is_nothrow_move_constructible_v<CellArray>);

  const BtreePageGeometry geometry =
      TakeValue(BtreePageGeometry::Create(ByteCount{512}, ByteCount{512}));
  CellArray cells = TakeValue(CellArray::Create(geometry));
  const ByteBuffer cell = TableLeafCell(1, 0U);
  const std::size_t maximum_page_cells = (geometry.page_size().value() - 8U) / 6U;
  const std::size_t maximum_cells =
      (3U * (maximum_page_cells + kStagedCellSlots) + 3U) & ~std::size_t{3U};

  for (std::size_t index = 0U; index < maximum_cells; ++index) {
    RequireStatus(cells.AppendBorrowed(cell.view(), 0U, cell.size().value()));
  }

  const auto overflow = cells.AppendBorrowed(cell.view(), 0U, cell.size().value());
  ASSERT_FALSE(overflow.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, overflow.error().code());
  EXPECT_EQ(maximum_cells, cells.size());
}

TEST(MutableBtreePage, RejectsRebuildCellsFromDifferentPageGeometryWithoutMutation) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  const BtreePageGeometry page_geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  const BtreePageGeometry other_geometry =
      TakeValue(BtreePageGeometry::Create(ByteCount{1024}, ByteCount{1024}));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{1}));
    MutableBtreePage page = TakeValue(MutableBtreePage::Open(owner, slot, page_geometry));
    CellArray cells = TakeValue(CellArray::Create(other_geometry));
    const ByteBuffer cell = TableLeafCell(1, 0U);
    RequireStatus(cells.AppendCopied(cell.view()));
    const ByteBuffer before = ByteBuffer::CopyOf(TakeValue(owner.Frame(slot)).get().bytes());

    const auto rebuilt = page.Rebuild(cells, 0U, 1U, workspace);

    ASSERT_FALSE(rebuilt.has_value());
    EXPECT_EQ(ErrorCode::Misuse, rebuilt.error().code());
    EXPECT_TRUE(std::ranges::equal(before.view(), TakeValue(owner.Frame(slot)).get().bytes()));
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, RebuildsAliasedPageOneCellsWithoutChangingTheDatabaseHeader) {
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
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{1}));
    MutableBtreePage page = TakeValue(MutableBtreePage::Open(owner, slot, geometry));
    const ByteBuffer one = TableLeafCell(1, 20U);
    const ByteBuffer two = TableLeafCell(2, 24U);
    const ByteBuffer three = TableLeafCell(3, 28U);
    RequireStatus(page.InsertCell(0U, one.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(1U, three.view(), std::nullopt, {}, workspace));

    const ByteView before = TakeValue(owner.Frame(slot)).get().bytes();
    std::array<std::byte, 100> database_header{};
    std::ranges::copy(before.first(database_header.size()), database_header.begin());
    const BtreePageView parsed = TakeValue(BtreePageView::Parse(before, PageNumber{1}, geometry));
    const ByteCount first_offset = TakeValue(parsed.cell_offset(0U));
    const ByteCount third_offset = TakeValue(parsed.cell_offset(1U));
    const BtreeCellView first_cell = TakeValue(parsed.cell(0U));
    const BtreeCellView third_cell = TakeValue(parsed.cell(1U));
    CellArray cells = TakeValue(CellArray::Create(geometry));
    RequireStatus(
        cells.AppendBorrowed(before, first_offset.value(), first_cell.encoded_size().value()));
    RequireStatus(cells.AppendCopied(two.view()));
    RequireStatus(
        cells.AppendBorrowed(before, third_offset.value(), third_cell.encoded_size().value()));

    RequireStatus(page.Rebuild(cells, 0U, 3U, workspace));

    const ByteView rebuilt = TakeValue(owner.Frame(slot)).get().bytes();
    EXPECT_TRUE(std::ranges::equal(database_header, rebuilt.first(database_header.size())));
    const BtreePageView result = TakeValue(BtreePageView::Parse(rebuilt, PageNumber{1}, geometry));
    ASSERT_EQ(3U, result.cell_count());
    EXPECT_EQ(1, TakeValue(result.cell(0U)).rowid());
    EXPECT_EQ(2, TakeValue(result.cell(1U)).rowid());
    EXPECT_EQ(3, TakeValue(result.cell(2U)).rowid());
    EXPECT_EQ(ByteCount{0}, result.fragmented_free_bytes());
    EXPECT_FALSE(TakeValue(result.AnalyzeFreeSpace()).freeblocks().Next().has_value());
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, RejectsPartiallyOverlappingRebuildSourcesWithoutMutation) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    RequireStatus(InsertTableLeafCell(page, 0U, TableLeafSpec{.rowid = 1, .payload_size = 20U}, {},
                                      workspace));
    const ByteView bytes = TakeValue(owner.Frame(slot)).get().bytes();
    const BtreePageView parsed = TakeValue(BtreePageView::Parse(bytes, PageNumber{2}, geometry));
    const std::size_t offset = TakeValue(parsed.cell_offset(0U)).value();
    const std::size_t size = TakeValue(parsed.cell(0U)).encoded_size().value();
    ASSERT_GT(offset, 0U);
    ASSERT_LE(offset + size, bytes.size());
    CellArray cells = TakeValue(CellArray::Create(geometry));
    RequireStatus(cells.AppendBorrowed(bytes.subspan(offset - 1U, size + 1U), 1U, size));
    const ByteBuffer before = ByteBuffer::CopyOf(bytes);

    const auto rebuilt = page.Rebuild(cells, 0U, 1U, workspace);

    ASSERT_FALSE(rebuilt.has_value());
    EXPECT_EQ(ErrorCode::Corruption, rebuilt.error().code());
    EXPECT_TRUE(std::ranges::equal(before.view(), TakeValue(owner.Frame(slot)).get().bytes()));
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, RebuildsPaddedFourByteLeafIndexCells) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafIndex));
    const std::array<std::byte, 4> tiny_cell{
        std::byte{0x02},
        std::byte{0x11},
        std::byte{0x22},
        std::byte{0x00},
    };
    CellArray cells = TakeValue(CellArray::Create(geometry));
    RequireStatus(cells.AppendCopied(tiny_cell));

    RequireStatus(page.Rebuild(cells, 0U, 1U, workspace));

    const BtreePageView result = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    const BtreeCellView cell = TakeValue(result.cell(0U));
    EXPECT_EQ(ByteCount{2}, cell.payload_size());
    EXPECT_EQ(ByteCount{4}, cell.encoded_size());
    EXPECT_TRUE(std::ranges::equal(std::span{tiny_cell}.subspan<1U, 2U>(), cell.local_payload()));
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, EditsAnOverfullPageByMaterializingAStagedCell) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    const ByteBuffer one = TableLeafCell(1, 230U);
    const ByteBuffer two = TableLeafCell(2, 11U);
    const ByteBuffer three = TableLeafCell(3, 250U);
    std::array<std::byte, 32> staged_copy{};
    RequireStatus(page.InsertCell(0U, one.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(1U, three.view(), std::nullopt, {}, workspace));
    RequireStatus(
        page.InsertCell(1U, two.view(), std::nullopt, MutableByteView{staged_copy}, workspace));
    ASSERT_EQ(1U, page.staged_count());

    CellArray cells = TakeValue(CellArray::Create(geometry));
    RequireStatus(cells.AppendPage(page));
    ASSERT_EQ(3U, cells.size());

    RequireStatus(page.Edit(cells, 0U, 0U, 2U, workspace));

    EXPECT_EQ(0U, page.staged_count());
    const BtreePageView result = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    ASSERT_EQ(2U, result.cell_count());
    EXPECT_EQ(1, TakeValue(result.cell(0U)).rowid());
    EXPECT_EQ(2, TakeValue(result.cell(1U)).rowid());
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, PrependsCellsThroughTheEditFastPath) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    RequireStatus(InsertTableLeafCell(page, 0U, TableLeafSpec{.rowid = 2, .payload_size = 20U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(page, 1U, TableLeafSpec{.rowid = 3, .payload_size = 24U}, {},
                                      workspace));
    CellArray cells = TakeValue(CellArray::Create(geometry));
    RequireStatus(AppendTableLeafCell(cells, TableLeafSpec{.rowid = 1, .payload_size = 16U}));
    RequireStatus(cells.AppendPage(page));

    RequireStatus(page.Edit(cells, 1U, 0U, 3U, workspace));

    const BtreePageView result = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    ASSERT_EQ(3U, result.cell_count());
    EXPECT_EQ(1, TakeValue(result.cell(0U)).rowid());
    EXPECT_EQ(2, TakeValue(result.cell(1U)).rowid());
    EXPECT_EQ(3, TakeValue(result.cell(2U)).rowid());
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, DropsPrefixCellsThroughTheEditFastPath) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    RequireStatus(InsertTableLeafCell(page, 0U, TableLeafSpec{.rowid = 1, .payload_size = 16U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(page, 1U, TableLeafSpec{.rowid = 2, .payload_size = 20U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(page, 2U, TableLeafSpec{.rowid = 3, .payload_size = 24U}, {},
                                      workspace));
    CellArray cells = TakeValue(CellArray::Create(geometry));
    RequireStatus(cells.AppendPage(page));

    RequireStatus(page.Edit(cells, 0U, 1U, 2U, workspace));

    const BtreePageView result = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    ASSERT_EQ(2U, result.cell_count());
    EXPECT_EQ(2, TakeValue(result.cell(0U)).rowid());
    EXPECT_EQ(3, TakeValue(result.cell(1U)).rowid());
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, PreservesTheEditFastPathByteForByteWhenTheRangeIsUnchanged) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    const ByteBuffer one = TableLeafCell(1, 80U);
    const ByteBuffer two = TableLeafCell(2, 60U);
    const ByteBuffer three = TableLeafCell(3, 40U);
    RequireStatus(page.InsertCell(0U, one.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(1U, two.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(2U, three.view(), std::nullopt, {}, workspace));
    RequireStatus(page.DropCell(1U));
    const BtreePageView fragmented = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    EXPECT_TRUE(TakeValue(fragmented.AnalyzeFreeSpace()).freeblocks().Next().has_value());
    CellArray cells = TakeValue(CellArray::Create(geometry));
    RequireStatus(cells.AppendPage(page));
    const ByteBuffer before = ByteBuffer::CopyOf(TakeValue(owner.Frame(slot)).get().bytes());

    RequireStatus(page.Edit(cells, 0U, 0U, cells.size(), workspace));

    EXPECT_TRUE(std::ranges::equal(before.view(), TakeValue(owner.Frame(slot)).get().bytes()));
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, RebuildsWhenTheEditFastPathCannotExtendThePointerArray) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    RequireStatus(InsertTableLeafCell(page, 0U, TableLeafSpec{.rowid = 1, .payload_size = 170U}, {},
                                      workspace));
    RequireStatus(InsertTableLeafCell(page, 1U, TableLeafSpec{.rowid = 2, .payload_size = 170U}, {},
                                      workspace));
    CellArray cells = TakeValue(CellArray::Create(geometry));
    RequireStatus(cells.AppendPage(page));
    constexpr std::size_t kNewCellCount = 80U;
    for (std::int64_t rowid = 10; rowid < 90; ++rowid) {
      RequireStatus(AppendTableLeafCell(cells, TableLeafSpec{.rowid = rowid, .payload_size = 0U}));
    }

    RequireStatus(page.Edit(cells, 0U, 2U, kNewCellCount, workspace));

    const BtreePageView result = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    ASSERT_EQ(kNewCellCount, result.cell_count());
    EXPECT_EQ(10, TakeValue(result.cell(0U)).rowid());
    EXPECT_EQ(89, TakeValue(result.cell(kNewCellCount - 1U)).rowid());
    EXPECT_EQ(ByteCount{0}, result.fragmented_free_bytes());
    EXPECT_FALSE(TakeValue(result.AnalyzeFreeSpace()).freeblocks().Next().has_value());
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, PreservesFragmentsAcrossTheFastDefragmentPath) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    const ByteBuffer larger = TableLeafCell(1, 20U);
    const ByteBuffer smaller = TableLeafCell(1, 18U);
    const ByteBuffer middle = TableLeafCell(2, 30U);
    const ByteBuffer tail = TableLeafCell(3, 30U);
    RequireStatus(page.InsertCell(0U, larger.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(1U, middle.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(2U, tail.view(), std::nullopt, {}, workspace));
    RequireStatus(page.DropCell(0U));
    RequireStatus(page.InsertCell(0U, smaller.view(), std::nullopt, {}, workspace));
    RequireStatus(page.DropCell(1U));
    const std::size_t free_before = page.free_bytes();

    RequireStatus(page.Defragment(2U, workspace));

    const auto parsed = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    EXPECT_EQ(ByteCount{2}, parsed.fragmented_free_bytes());
    EXPECT_EQ(free_before, TakeValue(parsed.AnalyzeFreeSpace()).total().value());
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, MovesWithoutDuplicatingTheFacade) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage source =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    const MutableBtreePage destination{std::move(source)};
    EXPECT_EQ(BtreePageType::LeafTable, destination.type());
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, InitializesAndZerosOrdinaryAndPageOneHeaders) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t page_two_slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    const MutableBtreePage page = TakeValue(
        MutableBtreePage::Initialize(owner, page_two_slot, geometry, BtreePageType::LeafIndex));
    EXPECT_EQ(BtreePageType::LeafIndex, page.type());
    EXPECT_EQ(0U, page.header_offset());
    EXPECT_EQ(8U, page.cell_pointer_offset());
    EXPECT_EQ(504U, page.free_bytes());
    const auto parsed = TakeValue(BtreePageView::Parse(
        TakeValue(owner.Frame(page_two_slot)).get().bytes(), PageNumber{2}, geometry));
    EXPECT_EQ(BtreePageType::LeafIndex, parsed.type());

    const std::size_t page_one_slot = TakeValue(owner.AcquireWrite(PageNumber{1}));
    const ByteView before = TakeValue(owner.Frame(page_one_slot)).get().bytes();
    std::array<std::byte, 100> header{};
    std::ranges::copy(before.first(header.size()), header.begin());
    MutableBtreePage page_one = TakeValue(MutableBtreePage::Open(owner, page_one_slot, geometry));
    RequireStatus(page_one.Zero(BtreePageType::LeafTable));
    EXPECT_EQ(100U, page_one.header_offset());
    EXPECT_TRUE(std::ranges::equal(
        header, TakeValue(owner.Frame(page_one_slot)).get().bytes().first<100>()));
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, InsertsDropsCoalescesAndResetsAnEmptyLeaf) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    const ByteBuffer one = TableLeafCell(1, 20U);
    const ByteBuffer two = TableLeafCell(2, 24U);
    const ByteBuffer three = TableLeafCell(3, 28U);
    RequireStatus(page.InsertCell(0U, one.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(1U, two.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(2U, three.view(), std::nullopt, {}, workspace));
    EXPECT_EQ(3U, page.cell_count());
    auto parsed = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    const std::size_t freed_offset = TakeValue(parsed.cell_offset(1U)).value();

    RequireStatus(page.DropCell(1U));
    EXPECT_EQ(2U, page.cell_count());
    parsed = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    const auto free = TakeValue(parsed.AnalyzeFreeSpace());
    EXPECT_TRUE(free.freeblocks().Next().has_value());
    EXPECT_EQ(1, TakeValue(parsed.cell(0)).rowid());
    EXPECT_EQ(3, TakeValue(parsed.cell(1)).rowid());

    RequireStatus(page.InsertCell(1U, two.view(), std::nullopt, {}, workspace));
    parsed = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    EXPECT_EQ(freed_offset, TakeValue(parsed.cell_offset(1U)).value());
    EXPECT_EQ(2, TakeValue(parsed.cell(1U)).rowid());

    RequireStatus(page.DropCell(2U));
    RequireStatus(page.DropCell(1U));
    RequireStatus(page.DropCell(0U));
    EXPECT_EQ(0U, page.cell_count());
    EXPECT_EQ(geometry.usable_size().value() - 8U, page.free_bytes());
    parsed = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    EXPECT_EQ(geometry.usable_size(), parsed.cell_content_offset());
    EXPECT_FALSE(TakeValue(parsed.AnalyzeFreeSpace()).freeblocks().Next().has_value());
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, DefragmentsFreeblocksIntoOneUnallocatedRegion) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    const ByteBuffer one = TableLeafCell(1, 90U);
    const ByteBuffer two = TableLeafCell(2, 90U);
    const ByteBuffer three = TableLeafCell(3, 90U);
    RequireStatus(page.InsertCell(0U, one.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(1U, two.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(2U, three.view(), std::nullopt, {}, workspace));
    RequireStatus(page.DropCell(1U));
    RequireStatus(page.Defragment(0U, workspace));

    const auto parsed = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(slot)).get().bytes(), PageNumber{2}, geometry));
    EXPECT_FALSE(TakeValue(parsed.AnalyzeFreeSpace()).freeblocks().Next().has_value());
    EXPECT_EQ(ByteCount{0}, parsed.fragmented_free_bytes());
    EXPECT_EQ(1, TakeValue(parsed.cell(0)).rowid());
    EXPECT_EQ(3, TakeValue(parsed.cell(1)).rowid());
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, StagesThreeSequentialOverflowCellsAndProtectsTheFourthSlot) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  ByteBuffer workspace_reconstruction_scratch{ByteCount{512}};
  BtreeWriteWorkspace workspace = TakeValue(
      BtreeWriteWorkspace::Create(ByteCount{512}, workspace_reconstruction_scratch.mutable_view()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    MutableBtreePage page =
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable));
    const ByteBuffer first = TableLeafCell(1, 230U);
    const ByteBuffer second = TableLeafCell(2, 250U);
    RequireStatus(page.InsertCell(0U, first.view(), std::nullopt, {}, workspace));
    RequireStatus(page.InsertCell(1U, second.view(), std::nullopt, {}, workspace));
    const ByteBuffer staged = TableLeafCell(3, 11U);
    std::array<std::array<std::byte, 16>, 4> copies{};
    const ByteBuffer before = ByteBuffer::CopyOf(TakeValue(owner.Frame(slot)).get().bytes());
    for (std::size_t index = 0; index < 3U; ++index) {
      RequireStatus(page.InsertCell(2U + index, staged.view(), std::nullopt,
                                    MutableByteView{copies[index]}, workspace));
    }
    const auto fourth =
        page.InsertCell(5U, staged.view(), std::nullopt, MutableByteView{copies[3]}, workspace);
    ASSERT_FALSE(fourth.has_value());
    EXPECT_EQ(ErrorCode::TooLarge, fourth.error().code());
    EXPECT_EQ(3U, page.staged_count());
    EXPECT_EQ(2U, page.cell_count());
    EXPECT_TRUE(std::ranges::equal(before.view(), TakeValue(owner.Frame(slot)).get().bytes()));
    for (std::size_t index = 0; index < 3U; ++index) {
      const auto cell = page.staged_cell(index);
      ASSERT_TRUE(cell.has_value());
      EXPECT_EQ(2U + index, cell->index);
      EXPECT_TRUE(std::ranges::equal(staged.view(), cell->bytes));
    }
    page.ClearStagedCells();
    EXPECT_EQ(0U, page.staged_count());
  }
  RequireStatus(pager->Rollback());
}

TEST(MutableBtreePage, RejectsMalformedFreeblocksWithoutMutation) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<Pager> pager = OpenInitialized(vfs);
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginWrite());
  {
    const auto allocated = TakeValue(pager->AllocatePage());
    EXPECT_EQ(PageNumber{2}, allocated.frame().page_number());
  }
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  {
    MutationPageOwner owner{*pager};
    const std::size_t slot = TakeValue(owner.AcquireWrite(PageNumber{2}));
    static_cast<void>(
        TakeValue(MutableBtreePage::Initialize(owner, slot, geometry, BtreePageType::LeafTable)));
    const MutableByteView bytes = TakeValue(owner.MutableBytes(slot));
    Store16(bytes, 1U, 200U);
    const ByteBuffer before = ByteBuffer::CopyOf(bytes);

    const auto malformed = MutableBtreePage::Open(owner, slot, geometry);

    ASSERT_FALSE(malformed.has_value());
    EXPECT_EQ(ErrorCode::Corruption, malformed.error().code());
    EXPECT_TRUE(std::ranges::equal(before.view(), TakeValue(owner.Frame(slot)).get().bytes()));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, QuickBalanceMovesTheRightmostOverflowCellToANewSibling) {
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
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage leaf_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    ASSERT_EQ(PageNumber{2}, parent_allocation.page_number);
    ASSERT_EQ(PageNumber{3}, leaf_allocation.page_number);
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage leaf = TakeValue(MutableBtreePage::Initialize(
        owner, leaf_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(parent.SetRightmostChild(leaf.page_number()));
    RequireStatus(InsertTableLeafCell(leaf, 0U, TableLeafSpec{.rowid = 1, .payload_size = 477U}, {},
                                      workspace));
    std::array<std::byte, 32> staged_copy{};
    RequireStatus(InsertTableLeafCell(leaf, 1U, TableLeafSpec{.rowid = 2, .payload_size = 20U},
                                      MutableByteView{staged_copy}, workspace));
    ASSERT_EQ(1U, leaf.staged_count());

    RequireStatus(MutableBtreePage::BalanceQuick(parent, leaf, workspace));

    EXPECT_EQ(4U, pager->page_count());
    EXPECT_EQ(1U, leaf.cell_count());
    EXPECT_EQ(1U, leaf.staged_count());
    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    ASSERT_EQ(1U, parent_view.cell_count());
    EXPECT_EQ(PageNumber{4}, parent_view.rightmost_child().value_or(PageNumber{}));
    const BtreeCellView divider = TakeValue(parent_view.cell(0U));
    EXPECT_EQ(leaf.page_number(), divider.left_child().value_or(PageNumber{}));
    EXPECT_EQ(1, divider.rowid());
    const auto new_page_pin = TakeValue(pager->ReadPage(PageNumber{4}));
    const BtreePageView new_page =
        TakeValue(BtreePageView::Parse(new_page_pin.frame().bytes(), PageNumber{4}, geometry));
    ASSERT_EQ(BtreePageType::LeafTable, new_page.type());
    ASSERT_EQ(1U, new_page.cell_count());
    EXPECT_EQ(2, TakeValue(new_page.cell(0U)).rowid());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, QuickBalancePreservesTheRawDividerRowidEncoding) {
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
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage leaf_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage leaf = TakeValue(MutableBtreePage::Initialize(
        owner, leaf_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(parent.SetRightmostChild(leaf.page_number()));
    const std::array<std::byte, 9> overlong_rowid{
        std::byte{0x80}, std::byte{0x80}, std::byte{0x80}, std::byte{0x80}, std::byte{0x80},
        std::byte{0x80}, std::byte{0x80}, std::byte{0x80}, std::byte{0x01},
    };
    const ByteBuffer old_cell = TableLeafCellWithRowid(overlong_rowid, 468U);
    RequireStatus(leaf.InsertCell(0U, old_cell.view(), std::nullopt, {}, workspace));
    std::array<std::byte, 32> staged_copy{};
    RequireStatus(InsertTableLeafCell(leaf, 1U, TableLeafSpec{.rowid = 2, .payload_size = 20U},
                                      MutableByteView{staged_copy}, workspace));

    RequireStatus(MutableBtreePage::BalanceQuick(parent, leaf, workspace));

    const ByteView parent_bytes =
        TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes();
    const BtreePageView parent_view =
        TakeValue(BtreePageView::Parse(parent_bytes, parent.page_number(), geometry));
    const std::size_t divider_offset = TakeValue(parent_view.cell_offset(0U)).value();
    const BtreeCellView divider = TakeValue(parent_view.cell(0U));
    ASSERT_EQ(13U, divider.encoded_size().value());
    EXPECT_EQ(1, divider.rowid());
    EXPECT_TRUE(std::ranges::equal(
        overlong_rowid,
        parent_bytes.subspan(divider_offset + sizeof(std::uint32_t), overlong_rowid.size())));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, QuickBalanceStagesAParentDividerForTheNextUpwardBalance) {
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
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage leaf_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage leaf = TakeValue(MutableBtreePage::Initialize(
        owner, leaf_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(parent.SetRightmostChild(leaf.page_number()));
    const ByteBuffer large_divider = TableInteriorCell(leaf.page_number(), -1);
    ASSERT_EQ(ByteCount{13}, large_divider.size());
    for (std::size_t index = 0U; index < 33U; ++index) {
      RequireStatus(
          parent.InsertCell(index, large_divider.view(), leaf.page_number(), {}, workspace));
    }
    ASSERT_EQ(5U, parent.free_bytes());
    RequireStatus(InsertTableLeafCell(leaf, 0U, TableLeafSpec{.rowid = 1, .payload_size = 477U}, {},
                                      workspace));
    std::array<std::byte, 32> staged_copy{};
    RequireStatus(InsertTableLeafCell(leaf, 1U, TableLeafSpec{.rowid = 2, .payload_size = 20U},
                                      MutableByteView{staged_copy}, workspace));

    RequireStatus(MutableBtreePage::BalanceQuick(parent, leaf, workspace));

    EXPECT_EQ(33U, parent.cell_count());
    ASSERT_EQ(1U, parent.staged_count());
    const std::optional<StagedCell> staged = parent.staged_cell(0U);
    ASSERT_TRUE(staged.has_value());
    EXPECT_EQ(33U, staged->index);
    const ByteBuffer divider_page =
        CellImagePage(staged->bytes, BtreePageType::InteriorTable, geometry);
    const BtreeCellView divider = TakeValue(
        TakeValue(BtreePageView::Parse(divider_page.view(), PageNumber{98}, geometry)).cell(0U));
    EXPECT_EQ(leaf.page_number(), divider.left_child().value_or(PageNumber{}));
    EXPECT_EQ(1, divider.rowid());
    const BtreePageView parent_view = TakeValue(
        BtreePageView::Parse(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes(),
                             parent.page_number(), geometry));
    EXPECT_EQ(PageNumber{4}, parent_view.rightmost_child().value_or(PageNumber{}));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, QuickBalanceRejectsANonIncreasingOverflowBeforeAllocation) {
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
    const AllocatedBtreePage parent_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const AllocatedBtreePage leaf_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Initialize(
        owner, parent_allocation.owner_slot, geometry, BtreePageType::InteriorTable));
    MutableBtreePage leaf = TakeValue(MutableBtreePage::Initialize(
        owner, leaf_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(parent.SetRightmostChild(leaf.page_number()));
    RequireStatus(InsertTableLeafCell(leaf, 0U, TableLeafSpec{.rowid = 2, .payload_size = 477U}, {},
                                      workspace));
    std::array<std::byte, 32> staged_copy{};
    RequireStatus(InsertTableLeafCell(leaf, 1U, TableLeafSpec{.rowid = 1, .payload_size = 20U},
                                      MutableByteView{staged_copy}, workspace));
    const ByteBuffer parent_before =
        ByteBuffer::CopyOf(TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes());
    const ByteBuffer leaf_before =
        ByteBuffer::CopyOf(TakeValue(owner.Frame(leaf_allocation.owner_slot)).get().bytes());

    const auto balanced = MutableBtreePage::BalanceQuick(parent, leaf, workspace);

    ASSERT_FALSE(balanced.has_value());
    EXPECT_EQ(ErrorCode::Corruption, balanced.error().code());
    EXPECT_EQ(3U, pager->page_count());
    EXPECT_TRUE(std::ranges::equal(
        parent_before.view(), TakeValue(owner.Frame(parent_allocation.owner_slot)).get().bytes()));
    EXPECT_TRUE(std::ranges::equal(
        leaf_before.view(), TakeValue(owner.Frame(leaf_allocation.owner_slot)).get().bytes()));
    EXPECT_FALSE(pager->write_failure_code().has_value());
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeBalance, QuickBalanceRejectsPageOneAsTheParent) {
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
    const AllocatedBtreePage leaf_allocation = TakeValue(AllocateBtreePage(owner, geometry));
    const std::size_t parent_slot = TakeValue(owner.Borrow(PageNumber{1}));
    MutableBtreePage parent = TakeValue(MutableBtreePage::Open(owner, parent_slot, geometry));
    RequireStatus(parent.Zero(BtreePageType::InteriorTable));
    MutableBtreePage leaf = TakeValue(MutableBtreePage::Initialize(
        owner, leaf_allocation.owner_slot, geometry, BtreePageType::LeafTable));
    RequireStatus(parent.SetRightmostChild(leaf.page_number()));
    RequireStatus(InsertTableLeafCell(leaf, 0U, TableLeafSpec{.rowid = 1, .payload_size = 477U}, {},
                                      workspace));
    std::array<std::byte, 32> staged_copy{};
    RequireStatus(InsertTableLeafCell(leaf, 1U, TableLeafSpec{.rowid = 2, .payload_size = 20U},
                                      MutableByteView{staged_copy}, workspace));

    const auto balanced = MutableBtreePage::BalanceQuick(parent, leaf, workspace);

    ASSERT_FALSE(balanced.has_value());
    EXPECT_EQ(ErrorCode::Misuse, balanced.error().code());
    EXPECT_EQ(2U, pager->page_count());
  }
  RequireStatus(pager->Rollback());
}
}  // namespace
}  // namespace modern_sqlite::btree_internal
