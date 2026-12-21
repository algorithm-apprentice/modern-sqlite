#include "tests/unit/storage/btree/cursor_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace cursor_test_support;

TEST_F(BtreeCursorCompatibilityTest, TraversesMultiLevelTableInBothDirections) {
  TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database_, PageNumber{2}));
  const std::vector<std::int64_t> expected = ReadExpectedRowids("table-rowids.txt");

  EXPECT_EQ(CollectTableForward(cursor), expected);
  std::vector<std::int64_t> reversed = expected;
  std::ranges::reverse(reversed);
  EXPECT_EQ(CollectTableReverse(cursor), reversed);
}

TEST_F(BtreeCursorCompatibilityTest, CountsTableAndIndexEntriesThroughNativePageWalk) {
  const auto expected = ReadExpectedRowids("table-rowids.txt");
  const auto count = static_cast<std::uint64_t>(expected.size());
  TableBtreeCursor table = TakeValue(TableBtreeCursor::Open(*database_, PageNumber{2}));
  ASSERT_TRUE(TakeValue(table.First()));
  EXPECT_EQ(count, TakeValue(table.CountEntries()));
  EXPECT_FALSE(table.valid());
  EXPECT_EQ(count, TakeValue(table.CountEntries()));
  EXPECT_EQ(expected, CollectTableForward(table));

  const auto columns = BinaryIndexColumns();
  IndexBtreeCursor index = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, PageNumber{76}, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  ASSERT_TRUE(TakeValue(index.First()));
  EXPECT_EQ(count, TakeValue(index.CountEntries()));
  EXPECT_FALSE(index.valid());
  EXPECT_EQ(expected.size(), CollectIndexForward(index).size());
}

TEST_F(BtreeCursorCompatibilityTest, BorrowsBoundedRecordPrefixesAndRetainsCallerScratchOnly) {
  const auto columns = BinaryIndexColumns();
  IndexBtreeCursor local = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, PageNumber{76}, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  ASSERT_TRUE(TakeValue(local.First()));
  const auto local_payload = TakeValue(local.payload());
  ASSERT_TRUE(local_payload.is_fully_local());
  ByteBuffer scratch;
  const auto prefix = TakeValue(local.ReadRecordPrefix(1, scratch, local_payload.size()));
  EXPECT_EQ(1U, prefix.field_count());
  EXPECT_EQ(2U, prefix.complete_field_count());
  EXPECT_EQ(local_payload.local_bytes().data(), prefix.encoded().data());
  EXPECT_TRUE(scratch.empty());
  const auto zero = local.ReadRecordPrefix(0, scratch, local_payload.size());
  ASSERT_FALSE(zero.has_value());
  EXPECT_EQ(ErrorCode::Misuse, zero.error().code());
  const auto limited = local.ReadRecordPrefix(1, scratch, ByteCount{0});
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, limited.error().code());
  RequireStatus(local.ClearPosition());
  const auto unpositioned = local.ReadRecordPrefix(1, scratch, local_payload.size());
  ASSERT_FALSE(unpositioned.has_value());
  EXPECT_EQ(ErrorCode::Misuse, unpositioned.error().code());

  IndexBtreeCursor overflow = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, PageNumber{102}, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  ASSERT_TRUE(TakeValue(overflow.First()));
  const auto overflow_payload = TakeValue(overflow.payload());
  ASSERT_FALSE(overflow_payload.is_fully_local());
  const auto complete = TakeValue(overflow.ReadRecordPrefix(2, scratch, overflow_payload.size()));
  EXPECT_EQ(2U, complete.field_count());
  EXPECT_EQ(2U, complete.complete_field_count());
  EXPECT_EQ(scratch.view().data(), complete.encoded().data());
  EXPECT_EQ(overflow_payload.size().value(), complete.encoded().size());
  const ByteBuffer expected = TakeValue(overflow.CopyPayload());
  EXPECT_TRUE(std::ranges::equal(expected.view(), complete.encoded()));
  const auto* storage = scratch.view().data();
  const auto shorter = TakeValue(overflow.ReadRecordPrefix(1, scratch, overflow_payload.size()));
  EXPECT_EQ(storage, scratch.view().data());
  EXPECT_LE(shorter.encoded().size(), scratch.size().value());
  EXPECT_EQ(1U, shorter.field_count());
  EXPECT_EQ(2U, shorter.complete_field_count());
}

TEST(BtreePayload, ReusesOverflowPageNumbersForRepeatedLateRanges) {
  constexpr std::size_t kCachePages = 4U;
  constexpr std::size_t kRangeBytes = 16U;
  constexpr std::size_t kReads = 4U;
  test::WritePagerFixedVfs vfs{false};
  const ByteBuffer fixture = ByteBuffer::CopyOf(ReadBytes(FixtureDatabasePath()));
  vfs.LoadDatabase(fixture.view());
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, kCachePages);
  ASSERT_NE(nullptr, database);
  RequireStatus(database->pager().BeginRead());
  {
    auto cursor = TakeValue(TableBtreeCursor::Open(*database, PageNumber{2}));
    ASSERT_TRUE(TakeValue(cursor.Seek(44, BtreeSeekMode::Equal)));
    const ByteBuffer warm = TakeValue(cursor.CopyPayload());
    ASSERT_GE(warm.size().value(), kRangeBytes);
    ByteBuffer bytes{ByteCount{kRangeBytes}};
    const auto reads = vfs.total_database_reads();
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    instrumentation::CounterCollection work;
    {
      const instrumentation::ScopedCounterCollection collect{work};
#endif
      for (std::size_t read = 0; read < kReads; ++read) {
        RequireStatus(cursor.ReadPayload(ByteOffset{warm.size().value() - kRangeBytes},
                                         bytes.mutable_view()));
        EXPECT_TRUE(std::ranges::equal(warm.view().last(kRangeBytes), bytes.view()));
      }
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    }
    EXPECT_EQ(kReads, work.Value(instrumentation::Counter::CacheHits) +
                          work.Value(instrumentation::Counter::CacheMisses));
#endif
    EXPECT_LE(vfs.total_database_reads() - reads, 1U);
  }
  RequireStatus(database->pager().EndRead());
}

TEST_F(BtreeCursorCompatibilityTest, RetainsTheLazyOverflowListAcrossMovementAndSave) {
  auto cursor = TakeValue(TableBtreeCursor::Open(*database_, PageNumber{2}));
  const auto cursors = BtreeDatabaseTestPeer::Cursors(*database_);
  ASSERT_EQ(1U, cursors.size());
  const auto& state = *cursors.front().identity;
  const auto list = [&] { return BtreeDatabaseTestPeer::OverflowPages(state); };
  std::array<std::byte, 1> byte{};
  ASSERT_TRUE(TakeValue(cursor.Seek(1, BtreeSeekMode::Equal)));
  RequireStatus(cursor.ReadPayload(ByteOffset{0}, byte));
  EXPECT_TRUE(list().pages.empty());
  EXPECT_EQ(0U, list().capacity);
  EXPECT_FALSE(list().valid);

  ASSERT_TRUE(TakeValue(cursor.Seek(44, BtreeSeekMode::Equal)));
  const auto payload = TakeValue(cursor.payload());
  RequireStatus(cursor.ReadPayload(ByteOffset{payload.size().value()}, {}));
  EXPECT_EQ(0U, list().capacity);
  RequireStatus(cursor.ReadPayload(ByteOffset{payload.local_bytes().size()}, byte));
  const auto geometry = TestGeometry();
  const std::size_t required = 1U + (payload.size().value() - payload.local_bytes().size() - 1U) /
                                        geometry.overflow_payload_capacity().value();
  EXPECT_EQ(required, list().pages.size());
  EXPECT_GE(list().capacity, required * 2U);
  EXPECT_TRUE(list().valid);
  EXPECT_NE(PageNumber{}, list().pages.front());
  EXPECT_TRUE(std::ranges::all_of(list().pages.subspan(1),
                                  [](PageNumber page) { return page == PageNumber{}; }));
  const PageNumber* const storage = list().pages.data();
  const std::size_t capacity = list().capacity;
  const ByteBuffer expected = TakeValue(cursor.CopyPayload());
  EXPECT_TRUE(
      std::ranges::none_of(list().pages, [](PageNumber page) { return page == PageNumber{}; }));

  RequireStatus(BtreeDatabaseTestPeer::SaveCursors(*database_, PageNumber{2}));
  EXPECT_FALSE(list().valid);
  EXPECT_EQ(storage, list().pages.data());
  EXPECT_EQ(capacity, list().capacity);
  EXPECT_EQ(0U, pager_->cache_pin_count());
  ASSERT_TRUE(TakeValue(cursor.RestorePosition()));
  EXPECT_FALSE(list().valid);
  EXPECT_TRUE(std::ranges::equal(expected.view(), TakeValue(cursor.CopyPayload()).view()));
  EXPECT_TRUE(list().valid);
  EXPECT_EQ(storage, list().pages.data());

  ASSERT_TRUE(TakeValue(cursor.Next()));
  EXPECT_FALSE(list().valid);
  ASSERT_TRUE(TakeValue(cursor.Previous()));
  EXPECT_FALSE(list().valid);
  EXPECT_TRUE(std::ranges::equal(expected.view(), TakeValue(cursor.CopyPayload()).view()));
  ASSERT_TRUE(TakeValue(cursor.Seek(44, BtreeSeekMode::Equal)));
  EXPECT_FALSE(list().valid);
  static_cast<void>(TakeValue(cursor.CopyPayload()));
  auto moved = std::move(cursor);
  EXPECT_TRUE(list().valid);
  EXPECT_EQ(storage, list().pages.data());
  RequireStatus(moved.ClearPosition());
  EXPECT_FALSE(list().valid);
  EXPECT_EQ(capacity, list().capacity);
}

TEST(BtreePayload, RetainsPartialPageNumbersAfterIoFailureWithoutRetryOrPins) {
  test::WritePagerFixedVfs vfs{false};
  const ByteBuffer fixture = ByteBuffer::CopyOf(ReadBytes(FixtureDatabasePath()));
  vfs.LoadDatabase(fixture.view());
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 4U);
  ASSERT_NE(nullptr, database);
  RequireStatus(database->pager().BeginRead());
  {
    auto cursor = TakeValue(TableBtreeCursor::Open(*database, PageNumber{2}));
    ASSERT_TRUE(TakeValue(cursor.Seek(44, BtreeSeekMode::Equal)));
    const auto payload = TakeValue(cursor.payload());
    const auto cursors = BtreeDatabaseTestPeer::Cursors(*database);
    ASSERT_EQ(1U, cursors.size());
    const auto& state = *cursors.front().identity;
    const auto pins = database->pager().cache_pin_count();
    const auto reads = vfs.total_database_reads();
    std::array<std::byte, 16> bytes{};
    vfs.FailDatabaseReadAfter(2U, ErrorCode::Io);
    const auto failed =
        cursor.ReadPayload(ByteOffset{payload.size().value() - bytes.size()}, bytes);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_TRUE(cursor.valid());
    EXPECT_EQ(reads + 3U, vfs.total_database_reads());
    EXPECT_EQ(pins, database->pager().cache_pin_count());
    const auto partial = BtreeDatabaseTestPeer::OverflowPages(state);
    EXPECT_TRUE(partial.valid);
    ASSERT_GT(partial.pages.size(), 3U);
    EXPECT_TRUE(std::ranges::none_of(partial.pages.first(3),
                                     [](PageNumber page) { return page == PageNumber{}; }));
    EXPECT_TRUE(std::ranges::all_of(partial.pages.subspan(3),
                                    [](PageNumber page) { return page == PageNumber{}; }));
    RequireStatus(cursor.ReadPayload(ByteOffset{payload.size().value() - bytes.size()}, bytes));
    EXPECT_TRUE(std::ranges::all_of(bytes, [](std::byte value) { return value == std::byte{0}; }));
    const auto after_retry = vfs.total_database_reads();
    RequireStatus(cursor.ReadPayload(ByteOffset{payload.size().value() - bytes.size()}, bytes));
    EXPECT_EQ(after_retry, vfs.total_database_reads());
    EXPECT_EQ(pins, database->pager().cache_pin_count());
  }
  RequireStatus(database->pager().EndRead());
}

TEST_F(BtreeCursorCompatibilityTest, InvalidatesOverflowListsForEachIndexSearchCandidate) {
  const auto columns = BinaryIndexColumns();
  auto cursor = TakeValue(test::OpenIndexCursor(
      *database_, PageNumber{102}, columns,
      IndexKeyShape{.key_field_count = columns.size(), .all_field_count = columns.size()}));
  const auto cursors = BtreeDatabaseTestPeer::Cursors(*database_);
  ASSERT_EQ(1U, cursors.size());
  const auto& state = *cursors.front().identity;
  const auto list = [&] { return BtreeDatabaseTestPeer::OverflowPages(state); };
  ASSERT_TRUE(TakeValue(cursor.First()));
  const ByteBuffer first = TakeValue(cursor.CopyPayload());
  const auto first_key = std::array{SqlValue::Text(CurrentIndexText(cursor)),
                                    SqlValue::Integer(CurrentIndexRowid(cursor))};
  EXPECT_TRUE(list().valid);
  EXPECT_EQ(42, CurrentIndexRowid(cursor));
  ASSERT_TRUE(TakeValue(cursor.Next()));
  EXPECT_FALSE(list().valid);
  const ByteBuffer second = TakeValue(cursor.CopyPayload());
  const auto second_key = std::array{SqlValue::Text(CurrentIndexText(cursor)),
                                     SqlValue::Integer(CurrentIndexRowid(cursor))};
  EXPECT_EQ(43, CurrentIndexRowid(cursor));
  EXPECT_TRUE(list().valid);
  for (const bool seek_first : {true, false, true}) {
    const auto& key = seek_first ? first_key : second_key;
    const auto& expected = seek_first ? first : second;
    ASSERT_TRUE(TakeValue(cursor.Seek(key, BtreeSeekMode::Equal)));
    EXPECT_FALSE(list().valid);
    EXPECT_TRUE(std::ranges::equal(expected.view(), TakeValue(cursor.CopyPayload()).view()));
    EXPECT_TRUE(list().valid);
  }
  ASSERT_TRUE(TakeValue(cursor.Next()));
  EXPECT_FALSE(list().valid);
  ASSERT_TRUE(TakeValue(cursor.Previous()));
  EXPECT_FALSE(list().valid);
  EXPECT_TRUE(std::ranges::equal(first.view(), TakeValue(cursor.CopyPayload()).view()));
}

TEST(BtreePayload, InvalidatesTheOverflowListWhenAdvancingFromALeafToAnInteriorKey) {
  constexpr std::size_t kEntries = 24U;
  constexpr std::size_t kKeyBytes = kPageSize * 3U;
  constexpr std::int64_t kFirstRowid = 1'000;
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  const auto info = TakeValue(IndexComparisonInfo::CopyOf(BinaryIndexColumns()));
  PageNumber root;
  {
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    auto index = TakeValue(session.CreateIndexBtree(info));
    root = index.root_page();
    for (std::size_t entry = 0; entry < kEntries; ++entry) {
      const auto character = static_cast<char>('a' + static_cast<int>(entry));
      RequireStatus(index.Insert(
          std::array{SqlValue::Text(std::string(kKeyBytes, character)),
                     SqlValue::Integer(kFirstRowid + static_cast<std::int64_t>(entry))}));
    }
  }
  RequireStatus(pager.Commit());
  char parent_character = 0;
  {
    const auto pin = TakeValue(pager.ReadPage(root));
    const auto page = TakeValue(BtreePageView::Parse(pin.frame().bytes(), root, TestGeometry()));
    ASSERT_FALSE(page.is_leaf());
    const auto cell = TakeValue(page.cell(0));
    ASSERT_FALSE(cell.local_payload().empty());
    parent_character = std::to_integer<char>(cell.local_payload().back());
  }
  ASSERT_GE(parent_character, 'a');
  ASSERT_LT(parent_character, 'a' + static_cast<int>(kEntries));
  const auto key = std::array{
      SqlValue::Text(std::string(kKeyBytes, parent_character)),
      SqlValue::Integer(kFirstRowid + static_cast<std::int64_t>(parent_character - 'a'))};
  const ByteBuffer expected = TakeValue(EncodeRecord(key));
  {
    auto cursor = TakeValue(IndexBtreeCursor::Open(*database, root, info));
    ASSERT_TRUE(TakeValue(cursor.Seek(key, BtreeSeekMode::Equal)));
    ASSERT_TRUE(TakeValue(cursor.Previous()));
    const ByteBuffer leaf = TakeValue(cursor.CopyPayload());
    ASSERT_EQ(expected.size(), leaf.size());
    const auto cursors = BtreeDatabaseTestPeer::Cursors(*database);
    ASSERT_EQ(1U, cursors.size());
    const auto& state = *cursors.front().identity;
    ASSERT_TRUE(BtreeDatabaseTestPeer::OverflowPages(state).valid);
    ASSERT_TRUE(TakeValue(cursor.Next()));
    EXPECT_FALSE(BtreeDatabaseTestPeer::OverflowPages(state).valid);
    std::array<std::byte, 16> tail{};
    RequireStatus(cursor.ReadPayload(ByteOffset{expected.size().value() - tail.size()}, tail));
    EXPECT_TRUE(std::ranges::equal(expected.view().last(tail.size()), tail));
    ASSERT_TRUE(TakeValue(cursor.Next()));
    static_cast<void>(TakeValue(cursor.CopyPayload()));
    ASSERT_TRUE(TakeValue(cursor.Previous()));
    EXPECT_FALSE(BtreeDatabaseTestPeer::OverflowPages(state).valid);
    RequireStatus(cursor.ReadPayload(ByteOffset{expected.size().value() - tail.size()}, tail));
    EXPECT_TRUE(std::ranges::equal(expected.view().last(tail.size()), tail));
  }
  RequireStatus(pager.EndRead());
}

TEST(BtreePayload, DirectOverflowReadsDoNotPopulateThePageCache) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixtureDatabasePath().string(),
                                                PagerOptions{.cache_capacity_pages = 4U}));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  {
    auto cursor = TakeValue(TableBtreeCursor::Open(*database, PageNumber{2}));
    ASSERT_TRUE(TakeValue(cursor.Seek(44, BtreeSeekMode::Equal)));
    const auto payload = TakeValue(cursor.payload());
    const auto before = pager.cache_page_count();
    const auto pins = pager.cache_pin_count();
    const ByteBuffer expected = TakeValue(cursor.CopyPayload());
    EXPECT_EQ(before, pager.cache_page_count());
    EXPECT_EQ(pins, pager.cache_pin_count());
    std::array<std::byte, 16> tail{};
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    instrumentation::CounterCollection work;
    {
      const instrumentation::ScopedCounterCollection collect{work};
#endif
      for (std::size_t read = 0; read < 4U; ++read) {
        RequireStatus(cursor.ReadPayload(ByteOffset{payload.size().value() - tail.size()}, tail));
        EXPECT_TRUE(std::ranges::equal(expected.view().last(tail.size()), tail));
      }
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    }
    EXPECT_EQ(3U, work.Value(instrumentation::Counter::CacheHits));
    EXPECT_EQ(1U, work.Value(instrumentation::Counter::CacheMisses));
#endif
  }
  RequireStatus(pager.EndRead());
}

TEST(BtreePayload, UsesNativePointerMapGuessesOnlyInAutoVacuumMode) {
  const auto path = FixtureDirectory().parent_path() / "storage_diagnostics" /
                    "sqlite-3.54.0-storage-autovacuum.db";
  const ByteBuffer original = ByteBuffer::CopyOf(ReadBytes(path));
  const auto geometry = TestGeometry();
  constexpr PageNumber kRoot{3};
  const auto root = TakeValue(BtreePageView::Parse(
      original.view().subspan((kRoot.value() - 1U) * kPageSize, kPageSize), kRoot, geometry));
  const auto cell = TakeValue(root.cell(0));
  ASSERT_EQ(3, cell.rowid());
  const auto first = TakeOptional(cell.first_overflow_page(), "missing native overflow chain");
  const auto first_offset = (first.value() - 1U) * kPageSize;
  const auto next = LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      original.view().data() + first_offset, sizeof(std::uint32_t)});
  const auto candidate = first.value() + 1U;
  const auto map = TakeValue(PointerMapPageFor(PageNumber{candidate}, geometry));
  const auto entry_offset = (map.value() - 1U) * kPageSize + (candidate - map.value() - 1U) * 5U;
  ByteBuffer sequential = ByteBuffer::CopyOf(original.view());
  std::ranges::copy(
      original.view().subspan((next - 1U) * kPageSize, kPageSize),
      sequential.mutable_view().subspan((candidate - 1U) * kPageSize, kPageSize).begin());
  Write32(sequential.mutable_view(), first_offset, candidate);
  sequential.mutable_view()[entry_offset] = static_cast<std::byte>(PointerMapType::LaterOverflow);
  Write32(sequential.mutable_view(), entry_offset + 1U, first.value());
  for (const bool auto_vacuum : {false, true}) {
    for (const bool malformed_map : {false, true}) {
      for (const auto parent : {first.value(), 0U, geometry.locking_page().value(),
                                std::numeric_limits<std::uint32_t>::max()}) {
        SCOPED_TRACE(auto_vacuum);
        SCOPED_TRACE(malformed_map);
        SCOPED_TRACE(parent);
        ByteBuffer image = ByteBuffer::CopyOf(sequential.view());
        if (!auto_vacuum) {
          Write32(image.mutable_view(), 52U, 0U);
        }
        Write32(image.mutable_view(), entry_offset + 1U, parent);
        const bool matching_map = !malformed_map && parent == first.value();
        if (malformed_map) {
          image.mutable_view()[entry_offset] = std::byte{0};
        } else if (matching_map) {
          Write32(image.mutable_view(), first_offset, 0U);
        }
        test::WritePagerFixedVfs vfs{false};
        vfs.LoadDatabase(image.view());
        auto database = TakeValue(BtreeDatabase::Open(vfs, test::kWritePagerInputPath));
        Pager& pager = database->pager();
        RequireStatus(pager.BeginRead());
        {
          auto cursor = TakeValue(TableBtreeCursor::Open(*database, kRoot));
          ASSERT_TRUE(TakeValue(cursor.Seek(3, BtreeSeekMode::Equal)));
          const auto payload = TakeValue(cursor.payload());
          std::array<std::byte, 16> tail{};
          const ByteOffset offset{payload.size().value() - tail.size()};
          if (auto_vacuum && matching_map) {
            const auto reads = vfs.total_database_reads();
            const auto pins = pager.cache_pin_count();
            vfs.FailDatabaseReadAfter(0U, ErrorCode::Io);
            const auto failed = cursor.ReadPayload(offset, tail);
            ASSERT_FALSE(failed.has_value());
            EXPECT_EQ(ErrorCode::Io, failed.error().code());
            EXPECT_EQ(reads + 1U, vfs.total_database_reads());
            EXPECT_EQ(pins, pager.cache_pin_count());
          }
          const auto result = cursor.ReadPayload(offset, tail);
          const bool expected = auto_vacuum ? !malformed_map : !matching_map;
          ASSERT_EQ(expected, result.has_value());
          if (expected) {
            EXPECT_TRUE(
                std::ranges::all_of(tail, [](std::byte value) { return value == std::byte{'m'}; }));
          } else {
            EXPECT_EQ(ErrorCode::Corruption, result.error().code());
          }
        }
        RequireStatus(pager.EndRead());
      }
    }
  }
}

TEST(BtreePayload, ChecksCandidatePageBoundsAndSkipsReservedPages) {
  const auto geometry = TestGeometry();
  EXPECT_EQ(std::optional{PageNumber{106}},
            TakeValue(btree_internal::OverflowPageCandidate(PageNumber{104}, geometry, 110U)));
  EXPECT_FALSE(TakeValue(btree_internal::OverflowPageCandidate(PageNumber{104}, geometry, 105U)));
  const auto locking = geometry.locking_page().value();
  EXPECT_EQ(std::optional{PageNumber{locking + 1U}},
            TakeValue(btree_internal::OverflowPageCandidate(PageNumber{locking - 1U}, geometry,
                                                            locking + 1U)));
  const auto displaced = TakeValue(BtreePageGeometry::Create(ByteCount{1024}, ByteCount{820}));
  const auto displaced_locking = displaced.locking_page().value();
  EXPECT_EQ(std::optional{PageNumber{displaced_locking + 2U}},
            TakeValue(btree_internal::OverflowPageCandidate(PageNumber{displaced_locking - 1U},
                                                            displaced, displaced_locking + 2U)));
  constexpr auto kLastPage = std::numeric_limits<std::uint32_t>::max() - 1U;
  EXPECT_FALSE(
      TakeValue(btree_internal::OverflowPageCandidate(PageNumber{kLastPage}, geometry, kLastPage)));
  const auto invalid = btree_internal::OverflowPageCandidate(PageNumber{}, geometry, 12U);
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid.error().code());
  const auto outside = btree_internal::OverflowPageCandidate(PageNumber{13}, geometry, 12U);
  ASSERT_FALSE(outside.has_value());
  EXPECT_EQ(ErrorCode::Corruption, outside.error().code());
}

TEST(BtreePayload, DirectReadCapabilityAndErrorsPreserveTheOutputPrefix) {
  const ByteBuffer fixture = ByteBuffer::CopyOf(ReadBytes(FixtureDatabasePath()));
  for (const bool capable : {false, true}) {
    for (const bool short_read : {false, true}) {
      SCOPED_TRACE(capable);
      SCOPED_TRACE(short_read);
      test::WritePagerFixedVfs vfs{false};
      vfs.LoadDatabase(fixture.view());
      if (capable) {
        vfs.SetDatabaseDeviceCharacteristics(
            DeviceCharacteristics{}.With(DeviceCapability::SubpageRead));
      }
      auto database = TakeValue(BtreeDatabase::Open(vfs, test::kWritePagerInputPath));
      Pager& pager = database->pager();
      RequireStatus(pager.BeginRead());
      {
        auto cursor = TakeValue(TableBtreeCursor::Open(*database, PageNumber{2}));
        ASSERT_TRUE(TakeValue(cursor.Seek(44, BtreeSeekMode::Equal)));
        const auto payload = TakeValue(cursor.payload());
        const ByteBuffer expected = TakeValue(cursor.CopyPayload());
        ByteBuffer output{payload.size()};
        std::ranges::fill(output.mutable_view(), std::byte{0x7f});
        const auto pins = pager.cache_pin_count();
        const auto pages = pager.cache_page_count();
        if (capable) {
          const auto reads = vfs.total_database_reads();
          if (short_read) {
            vfs.ShortDatabaseReadAfter(0U, ByteCount{sizeof(std::uint32_t)});
          } else {
            vfs.FailDatabaseReadAfter(0U, ErrorCode::Io);
          }
          const auto failed = cursor.ReadPayload(ByteOffset{0}, output.mutable_view());
          ASSERT_FALSE(failed.has_value());
          EXPECT_EQ(ErrorCode::Io, failed.error().code());
          EXPECT_EQ(short_read ? 522 : ToSqlitePrimaryCode(ErrorCode::Io),
                    failed.error().sqlite_code());
          EXPECT_TRUE(std::ranges::equal(expected.view().first(payload.local_bytes().size()),
                                         output.view().first(payload.local_bytes().size())));
          EXPECT_EQ(reads + 1U, vfs.total_database_reads());
          const auto request = vfs.last_database_read();
          ASSERT_TRUE(request.has_value());
          EXPECT_EQ(ByteCount{kPageSize}, request->second);
          EXPECT_EQ(pins, pager.cache_pin_count());
          EXPECT_EQ(pages, pager.cache_page_count());
        }
        RequireStatus(cursor.ReadPayload(ByteOffset{0}, output.mutable_view()));
        EXPECT_TRUE(std::ranges::equal(expected.view(), output.view()));
        if (capable) {
          EXPECT_EQ(pages, pager.cache_page_count());
        }
        EXPECT_EQ(pins, pager.cache_pin_count());
      }
      RequireStatus(pager.EndRead());
    }
  }
}

TEST(BtreePayload, DirectReadDoesNotUseBackingFileWhileTheCacheIsDirty) {
  test::WritePagerFixedVfs vfs{false};
  vfs.SetDatabaseDeviceCharacteristics(DeviceCharacteristics{}.With(DeviceCapability::SubpageRead));
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  {
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    auto table = TakeValue(session.CreateTableBtree());
    ByteBuffer bytes{ByteCount{kPageSize * 3U}};
    std::ranges::fill(bytes.mutable_view(), std::byte{0x5a});
    RequireStatus(table.Insert(1, bytes.view()));
    std::array<std::byte, 8> untouched{};
    std::ranges::fill(untouched, std::byte{0x7f});
    const auto reads = vfs.total_database_reads();
    EXPECT_FALSE(TakeValue(pager.ReadOverflowDirect(table.root_page(), untouched)));
    EXPECT_EQ(reads, vfs.total_database_reads());
    EXPECT_TRUE(
        std::ranges::all_of(untouched, [](std::byte byte) { return byte == std::byte{0x7f}; }));
    auto cursor = TakeValue(TableBtreeCursor::Open(*database, table.root_page()));
    ASSERT_TRUE(TakeValue(cursor.First()));
    EXPECT_TRUE(std::ranges::equal(bytes.view(), TakeValue(cursor.CopyPayload()).view()));
  }
  RequireStatus(pager.Rollback());
  RequireStatus(pager.EndRead());
}

TEST(BtreeCursor, CountsWithoutReadingOverflowPayloadAndRecoversPageIoFailures) {
  test::WritePagerFixedVfs vfs{false};
  const ByteBuffer fixture = ByteBuffer::CopyOf(ReadBytes(FixtureDatabasePath()));
  vfs.LoadDatabase(fixture.view());
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 256U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  {
    const auto columns = BinaryIndexColumns();
    auto cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *pager_database, PageNumber{102}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    vfs.FailDatabaseReadAfter(0, ErrorCode::Io);
    const auto failed = cursor.CountEntries();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_FALSE(cursor.valid());
    EXPECT_EQ(166U, TakeValue(cursor.CountEntries()));
    vfs.FailDatabaseReadAfter(0, ErrorCode::Io);
    EXPECT_EQ(166U, TakeValue(cursor.CountEntries()));
    EXPECT_FALSE(cursor.valid());
    ASSERT_TRUE(TakeValue(cursor.First()));
    const auto payload = cursor.CopyPayload();
    ASSERT_FALSE(payload.has_value());
    EXPECT_EQ(ErrorCode::Io, payload.error().code());
  }
  RequireStatus(pager->EndRead());
}

TEST_F(BtreeCursorCompatibilityTest, ClearsReadPositionsWithoutClosingOrRevivingCursors) {
  TableBtreeCursor table = TakeValue(TableBtreeCursor::Open(*database_, PageNumber{2}));
  ASSERT_TRUE(TakeValue(table.First()));
  const std::int64_t first_rowid = TakeValue(table.rowid());
  RequireStatus(table.ClearPosition());
  RequireStatus(table.ClearPosition());
  EXPECT_FALSE(table.valid());
  EXPECT_FALSE(table.rowid().has_value());
  ASSERT_TRUE(TakeValue(table.First()));
  EXPECT_EQ(first_rowid, TakeValue(table.rowid()));
  const auto columns = BinaryIndexColumns();
  IndexBtreeCursor index = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, PageNumber{76}, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  ASSERT_TRUE(TakeValue(index.First()));
  const ByteBuffer first_record = TakeValue(index.CopyPayload());
  RequireStatus(index.ClearPosition());
  EXPECT_FALSE(index.valid());
  EXPECT_FALSE(index.payload().has_value());
  ASSERT_TRUE(TakeValue(index.First()));
  const ByteBuffer restored = TakeValue(index.CopyPayload());
  EXPECT_TRUE(std::ranges::equal(first_record.view(), restored.view()));
  TableBtreeCursor moved_table = std::move(table);
  IndexBtreeCursor moved_index = std::move(index);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  const auto invalid_table = table.ClearPosition();
  const auto invalid_index = index.ClearPosition();
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(invalid_table.has_value());
  ASSERT_FALSE(invalid_index.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid_table.error().code());
  EXPECT_EQ(ErrorCode::Misuse, invalid_index.error().code());
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  const auto invalid_table_count = table.CountEntries();
  const auto invalid_index_count = index.CountEntries();
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(invalid_table_count.has_value());
  ASSERT_FALSE(invalid_index_count.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid_table_count.error().code());
  EXPECT_EQ(ErrorCode::Misuse, invalid_index_count.error().code());
  RequireStatus(moved_table.ClearPosition());
  RequireStatus(moved_index.ClearPosition());
}

TEST_F(BtreeCursorCompatibilityTest, ImplementsAllDirectionalTableSeekModes) {
  TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database_, PageNumber{2}));

  struct SeekCase {
    std::int64_t target;
    BtreeSeekMode mode;
    std::optional<std::int64_t> expected;
  };
  constexpr std::array<SeekCase, 16> kCases{{
      {
          .target = std::numeric_limits<std::int64_t>::min(),
          .mode = BtreeSeekMode::Equal,
          .expected = std::numeric_limits<std::int64_t>::min(),
      },
      {
          .target = std::numeric_limits<std::int64_t>::min(),
          .mode = BtreeSeekMode::Less,
          .expected = std::nullopt,
      },
      {.target = -999, .mode = BtreeSeekMode::Equal, .expected = std::nullopt},
      {.target = -999, .mode = BtreeSeekMode::GreaterOrEqual, .expected = -1},
      {.target = -999, .mode = BtreeSeekMode::Greater, .expected = -1},
      {.target = -999, .mode = BtreeSeekMode::LessOrEqual, .expected = -1000},
      {.target = -999, .mode = BtreeSeekMode::Less, .expected = -1000},
      {.target = 5, .mode = BtreeSeekMode::Equal, .expected = 5},
      {.target = 5, .mode = BtreeSeekMode::Greater, .expected = 6},
      {.target = 5, .mode = BtreeSeekMode::Less, .expected = 4},
      {
          .target = 161,
          .mode = BtreeSeekMode::GreaterOrEqual,
          .expected = 2147483648LL,
      },
      {.target = 161, .mode = BtreeSeekMode::LessOrEqual, .expected = 160},
      {
          .target = std::numeric_limits<std::int64_t>::max(),
          .mode = BtreeSeekMode::Greater,
          .expected = std::nullopt,
      },
      {
          .target = std::numeric_limits<std::int64_t>::max(),
          .mode = BtreeSeekMode::LessOrEqual,
          .expected = std::numeric_limits<std::int64_t>::max(),
      },
      {.target = 0, .mode = BtreeSeekMode::GreaterOrEqual, .expected = 0},
      {.target = 0, .mode = BtreeSeekMode::LessOrEqual, .expected = 0},
  }};

  for (const SeekCase& test : kCases) {
    SCOPED_TRACE(test.target);
    SCOPED_TRACE(static_cast<int>(test.mode));
    const bool found = TakeValue(cursor.Seek(test.target, test.mode));
    ASSERT_EQ(test.expected.has_value(), found);
    EXPECT_EQ(found, cursor.valid());
    if (found) {
      EXPECT_EQ(TakeOptional(test.expected, "seek case is missing its expected rowid"),
                TakeValue(cursor.rowid()));
    }
  }

  const auto invalid_mode =
      cursor.Seek(1, static_cast<BtreeSeekMode>(std::numeric_limits<std::uint8_t>::max()));
  ASSERT_FALSE(invalid_mode.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid_mode.error().code());
}

TEST_F(BtreeCursorCompatibilityTest, ReadsLocalAndOverflowTablePayloads) {
  TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database_, PageNumber{2}));

  ASSERT_TRUE(TakeValue(cursor.Seek(1, BtreeSeekMode::Equal)));
  const BtreePayloadView local = TakeValue(cursor.payload());
  EXPECT_TRUE(local.is_fully_local());
  EXPECT_EQ(local.size().value(), local.local_bytes().size());

  ASSERT_TRUE(TakeValue(cursor.Seek(44, BtreeSeekMode::Equal)));
  const BtreePayloadView overflow = TakeValue(cursor.payload());
  ASSERT_FALSE(overflow.is_fully_local());
  ASSERT_GT(overflow.local_bytes().size(), 8U);
  ASSERT_GT(overflow.size().value(), 3000U);

  const ByteBuffer complete = TakeValue(cursor.CopyPayload());
  const RecordView record = TakeValue(RecordView::Parse(complete.view()));
  const RecordFieldView blob = TakeValue(record.field(record.field_count() - 1U));
  ASSERT_TRUE(blob.blob_value().has_value());
  EXPECT_EQ(3000U, blob.blob_value()->size());
  EXPECT_TRUE(std::ranges::all_of(*blob.blob_value(),
                                  [](std::byte value) { return value == std::byte{0}; }));

  const std::size_t offset = overflow.local_bytes().size() - 8U;
  std::array<std::byte, 32> crossing{};
  RequireStatus(cursor.ReadPayload(ByteOffset{offset}, crossing));
  EXPECT_TRUE(std::ranges::equal(crossing, complete.view().subspan(offset, crossing.size())));

  std::array<std::byte, 1> unchanged{std::byte{0x7f}};
  const Status out_of_range = cursor.ReadPayload(ByteOffset{overflow.size().value()}, unchanged);
  ASSERT_FALSE(out_of_range.has_value());
  EXPECT_EQ(ErrorCode::OutOfRange, out_of_range.error().code());
  EXPECT_EQ(std::byte{0x7f}, unchanged[0]);

  RequireStatus(cursor.ReadPayload(ByteOffset{overflow.size().value()}, MutableByteView{}));
}

TEST_F(BtreeCursorCompatibilityTest, TraversesEveryIndexIncludingInteriorEntries) {
  struct IndexSpec {
    PageNumber root;
    std::string_view expected_file;
    std::vector<IndexColumnOrder> (*columns)();
  };
  constexpr std::array<IndexSpec, 5> kIndexes{{
      {
          .root = PageNumber{76},
          .expected_file = "idx-binary-rowids.txt",
          .columns = BinaryIndexColumns,
      },
      {
          .root = PageNumber{82},
          .expected_file = "idx-nocase-desc-rowids.txt",
          .columns = NoCaseDescendingIndexColumns,
      },
      {
          .root = PageNumber{89},
          .expected_file = "idx-rtrim-rowids.txt",
          .columns = RTrimIndexColumns,
      },
      {
          .root = PageNumber{96},
          .expected_file = "idx-mixed-rowids.txt",
          .columns = MixedIndexColumns,
      },
      {
          .root = PageNumber{102},
          .expected_file = "idx-overflow-rowids.txt",
          .columns = BinaryIndexColumns,
      },
  }};

  for (const IndexSpec& index : kIndexes) {
    SCOPED_TRACE(index.expected_file);
    const std::vector<IndexColumnOrder> columns = index.columns();
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database_, index.root, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    const std::vector<std::int64_t> expected = ReadExpectedRowids(index.expected_file);
    ASSERT_EQ(166U, expected.size());

    EXPECT_EQ(CollectIndexForward(cursor), expected);
    std::vector<std::int64_t> reversed = expected;
    std::ranges::reverse(reversed);
    EXPECT_EQ(CollectIndexReverse(cursor), reversed);
  }
}

TEST_F(BtreeCursorCompatibilityTest, SeeksDuplicatePrefixesWithIndexOrderingMetadata) {
  {
    const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database_, PageNumber{76}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    ExpectTextSeek(cursor, "bin-05", BtreeSeekMode::GreaterOrEqual, 5);
    ExpectTextSeek(cursor, "bin-05", BtreeSeekMode::Greater, 6);
    ExpectTextSeek(cursor, "bin-05", BtreeSeekMode::LessOrEqual, 148);
    ExpectTextSeek(cursor, "bin-05", BtreeSeekMode::Less, 160);

    std::array<SqlValue, 1> equal{SqlValue::Text("bin-05")};
    ASSERT_TRUE(TakeValue(cursor.Seek(equal, BtreeSeekMode::Equal)));
    EXPECT_EQ("bin-05", CurrentIndexText(cursor));
  }

  {
    const std::vector<IndexColumnOrder> columns = NoCaseDescendingIndexColumns();
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database_, PageNumber{82}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    ExpectTextSeek(cursor, "cAsE-03", BtreeSeekMode::GreaterOrEqual, 3);
    ExpectTextSeek(cursor, "cAsE-03", BtreeSeekMode::Greater, 2);
    ExpectTextSeek(cursor, "cAsE-03", BtreeSeekMode::LessOrEqual, 157);
    ExpectTextSeek(cursor, "cAsE-03", BtreeSeekMode::Less, 158);
  }

  {
    const std::vector<IndexColumnOrder> columns = RTrimIndexColumns();
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database_, PageNumber{89}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    ExpectTextSeek(cursor, "pad-04", BtreeSeekMode::GreaterOrEqual, 4);
    ExpectTextSeek(cursor, "pad-04", BtreeSeekMode::Greater, 5);
    ExpectTextSeek(cursor, "pad-04", BtreeSeekMode::LessOrEqual, 157);
    ExpectTextSeek(cursor, "pad-04", BtreeSeekMode::Less, 156);
  }
}

TEST_F(BtreeCursorCompatibilityTest, ComparesCurrentIndexPrefixesWithoutRepositioning) {
  const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, PageNumber{76}, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  std::array<SqlValue, 1> seek_key{SqlValue::Text("bin-05")};
  ASSERT_TRUE(TakeValue(cursor.Seek(seek_key, BtreeSeekMode::GreaterOrEqual)));
  EXPECT_EQ(5, CurrentIndexRowid(cursor));

  std::array<SqlValue, 1> lower{SqlValue::Text("bin-04")};
  std::array<SqlValue, 1> equal{SqlValue::Text("bin-05")};
  std::array<SqlValue, 1> upper{SqlValue::Text("bin-06")};
  EXPECT_TRUE(TakeValue(cursor.CompareCurrent(lower)) == std::weak_ordering::greater);
  EXPECT_TRUE(TakeValue(cursor.CompareCurrent(equal)) == std::weak_ordering::equivalent);
  EXPECT_TRUE(TakeValue(cursor.CompareCurrent(upper)) == std::weak_ordering::less);
  EXPECT_EQ(5, CurrentIndexRowid(cursor));

  std::array<SqlValue, 2> full_key{
      SqlValue::Text("bin-05"),
      SqlValue::Integer(5),
  };
  EXPECT_TRUE(TakeValue(cursor.CompareCurrent(full_key)) == std::weak_ordering::equivalent);

  const auto empty = cursor.CompareCurrent(std::span<const SqlValue>{});
  ASSERT_FALSE(empty.has_value());
  EXPECT_EQ(ErrorCode::Misuse, empty.error().code());
  EXPECT_TRUE(cursor.valid());

  std::array<SqlValue, 3> excessive{
      SqlValue::Text("bin-05"),
      SqlValue::Integer(5),
      SqlValue::Integer(0),
  };
  const auto too_long = cursor.CompareCurrent(excessive);
  ASSERT_FALSE(too_long.has_value());
  EXPECT_EQ(ErrorCode::Misuse, too_long.error().code());
  EXPECT_TRUE(cursor.valid());

  IndexBtreeCursor unpositioned = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, PageNumber{76}, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  const auto no_position = unpositioned.CompareCurrent(equal);
  ASSERT_FALSE(no_position.has_value());
  EXPECT_EQ(ErrorCode::Misuse, no_position.error().code());
}

TEST_F(BtreeCursorCompatibilityTest, ComparesOverflowBackedCurrentIndexPrefixes) {
  const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, PageNumber{102}, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  EXPECT_EQ(42, CurrentIndexRowid(cursor));

  std::array<SqlValue, 1> key{SqlValue::Text(std::string(3000, 'm'))};
  EXPECT_TRUE(TakeValue(cursor.CompareCurrent(key)) == std::weak_ordering::equivalent);
  EXPECT_EQ(42, CurrentIndexRowid(cursor));
}

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
TEST_F(BtreePrefixComparisonTest, CountsSearchAndBothCurrentComparisonPathsOnce) {
  const std::array fields{SqlValue::Integer(7), SqlValue::Text("payload")};
  const PageNumber root = CreateIndex(fields);
  auto cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, root, columns_,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns_).size(),
                                   .all_field_count = std::max(fields.size(), columns_.size())}));
  const std::array key{SqlValue::Integer(7)};
  const ByteBuffer encoded = TakeValue(EncodeRecord(key));
  const auto key_record = TakeValue(RecordView::Parse(encoded.view()));
  const auto measure = [](auto&& operation) {
    instrumentation::CounterCollection work;
    {
      const instrumentation::ScopedCounterCollection scope{work};
      std::forward<decltype(operation)>(operation)();
    }
    return work.Value(instrumentation::Counter::BtreeComparisons);
  };

  EXPECT_EQ(1U, measure([&] { EXPECT_TRUE(TakeValue(cursor.Seek(key, BtreeSeekMode::Equal))); }));
  EXPECT_EQ(1U, measure([&] {
              EXPECT_EQ(std::weak_ordering::equivalent, TakeValue(cursor.CompareCurrent(key)));
            }));
  EXPECT_EQ(1U, measure([&] {
              EXPECT_EQ(std::weak_ordering::equivalent,
                        TakeValue(cursor.CompareCurrentRecordPrefix(key_record, 1)));
            }));
}
#endif

TEST_F(BtreePrefixComparisonTest, DoesNotCopyUncomparedOverflowCoveringFields) {
  const std::array<SqlValue, 2> fields{
      SqlValue::Integer(7),
      SqlValue::Blob(ByteBuffer{ByteCount{8192}}),
  };
  const PageNumber root = CreateIndex(fields);
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, root, columns_,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns_).size(),
                                   .all_field_count = std::max(fields.size(), columns_.size())}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  EXPECT_FALSE(TakeValue(cursor.payload()).is_fully_local());

  const std::array<SqlValue, 1> key{SqlValue::Integer(7)};
  for (const bool seek : {false, true}) {
    SCOPED_TRACE(seek);
    ExpectCopyBound(seek ? "seek_bytes_copied" : "current_bytes_copied", 8U, [&] {
      if (seek) {
        EXPECT_TRUE(TakeValue(cursor.Seek(key, BtreeSeekMode::Equal)));
      } else {
        EXPECT_TRUE(TakeValue(cursor.CompareCurrent(key)) == std::weak_ordering::equivalent);
      }
    });
  }
}

TEST_F(BtreePrefixComparisonTest, ClosedIndexCursorReturnsMisuseInsteadOfTerminating) {
  const std::array fields{SqlValue::Integer(7), SqlValue::Text("payload")};
  const PageNumber root = CreateIndex(fields);
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, root, columns_,
      modern_sqlite::IndexKeyShape{.key_field_count = columns_.size(),
                                   .all_field_count = std::max(fields.size(), columns_.size())}));
  const std::array key{SqlValue::Integer(7)};
  const ByteBuffer encoded = TakeValue(EncodeRecord(key));
  const auto key_record = TakeValue(RecordView::Parse(encoded.view()));

  cursor.Close();

  const auto seek_res = cursor.Seek(key, BtreeSeekMode::Equal);
  ASSERT_FALSE(seek_res.has_value());
  EXPECT_EQ(seek_res.error().code(), ErrorCode::Misuse);

  const auto seek_local_res = cursor.SeekWithLocal(key, BtreeSeekMode::Equal);
  ASSERT_FALSE(seek_local_res.has_value());
  EXPECT_EQ(seek_local_res.error().code(), ErrorCode::Misuse);

  const auto cmp_res = cursor.CompareCurrent(key);
  ASSERT_FALSE(cmp_res.has_value());
  EXPECT_EQ(cmp_res.error().code(), ErrorCode::Misuse);

  const auto cmp_prefix_res = cursor.CompareCurrentRecordPrefix(key_record, 1U);
  ASSERT_FALSE(cmp_prefix_res.has_value());
  EXPECT_EQ(cmp_prefix_res.error().code(), ErrorCode::Misuse);
}

TEST(BtreeCursorNonDefaultNullPlacement, TextAndCompositeFastSeeksRespectNullsLastAndNullsFirst) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());

  // 1. ASC NULLS LAST on TEXT: [("alpha", 1), (NULL, 2), (NULL, 3)].
  const std::array<IndexColumnOrder, 2> cols1{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  const IndexComparisonInfo info1 = TakeValue(IndexComparisonInfo::CopyOf(cols1));
  IndexBtreeWriter writer1 = TakeValue(session.CreateIndexBtree(info1));
  RequireStatus(writer1.Insert(std::array{SqlValue::Text("alpha"), SqlValue::Integer(1)}));
  RequireStatus(writer1.Insert(std::array{SqlValue{}, SqlValue::Integer(2)}));
  RequireStatus(writer1.Insert(std::array{SqlValue{}, SqlValue::Integer(3)}));
  const PageNumber root1 = writer1.root_page();

  // 2. DESC NULLS FIRST on TEXT + (TEXT, INT64 ASC NULLS LAST):
  //    [(NULL, 1), ("zeta", 2), ("zeta", NULL), ("alpha", 3)].
  const std::array<IndexColumnOrder, 2> cols2{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                       IndexNullPlacement::First},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::Last},
  };
  const IndexComparisonInfo info2 = TakeValue(IndexComparisonInfo::CopyOf(cols2));
  IndexBtreeWriter writer2 = TakeValue(session.CreateIndexBtree(info2));
  RequireStatus(writer2.Insert(std::array{SqlValue{}, SqlValue::Integer(1)}));
  RequireStatus(writer2.Insert(std::array{SqlValue::Text("zeta"), SqlValue::Integer(2)}));
  RequireStatus(writer2.Insert(std::array{SqlValue::Text("zeta"), SqlValue{}}));
  RequireStatus(writer2.Insert(std::array{SqlValue::Text("alpha"), SqlValue::Integer(3)}));
  const PageNumber root2 = writer2.root_page();

  // 3. Default col 0 (TEXT ASC NULLS FIRST) + non-default col 1 (INT64 ASC NULLS LAST):
  //    [("beta", 1), ("beta", NULL), ("gamma", 2)].
  const std::array<IndexColumnOrder, 2> cols3{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::Last},
  };
  const IndexComparisonInfo info3 = TakeValue(IndexComparisonInfo::CopyOf(cols3));
  IndexBtreeWriter writer3 = TakeValue(session.CreateIndexBtree(info3));
  RequireStatus(writer3.Insert(std::array{SqlValue::Text("beta"), SqlValue::Integer(1)}));
  RequireStatus(writer3.Insert(std::array{SqlValue::Text("beta"), SqlValue{}}));
  RequireStatus(writer3.Insert(std::array{SqlValue::Text("gamma"), SqlValue::Integer(2)}));
  const PageNumber root3 = writer3.root_page();

  RequireStatus(pager.Commit());
  RequireStatus(pager.EndRead());

  RequireStatus(pager.BeginRead());
  {
    IndexBtreeCursor cursor = TakeValue(IndexBtreeCursor::Open(*database, root1, info1));
    const std::array zeta_key{SqlValue::Text("zeta")};
    BtreeSeekLocalResult fast_res{};
    // Non-default NULL placement must decline TrySeekGeLocalFast so slow path handles NULLS LAST.
    EXPECT_FALSE(cursor.TrySeekGeLocalFast(zeta_key, fast_res));
    const auto seek_local =
        TakeValue(cursor.SeekWithLocal(zeta_key, BtreeSeekMode::GreaterOrEqual));
    ASSERT_TRUE(seek_local.found);
    ASSERT_TRUE(seek_local.has_local);
    const auto parsed = TakeValue(RecordView::Parse(seek_local.local_payload));
    EXPECT_EQ(SqlValueType::Null, TakeValue(parsed.field(0)).type());
    EXPECT_EQ(2, *TakeValue(parsed.field(1)).integer_value());
    cursor.Close();
  }
  {
    IndexBtreeCursor cursor = TakeValue(IndexBtreeCursor::Open(*database, root2, info2));
    const std::array zzz_key{SqlValue::Text("zzz")};
    BtreeSeekLocalResult fast_res{};
    EXPECT_FALSE(cursor.TrySeekGeLocalFast(zzz_key, fast_res));
    const auto seek1 = TakeValue(cursor.SeekWithLocal(zzz_key, BtreeSeekMode::GreaterOrEqual));
    ASSERT_TRUE(seek1.found);
    const auto parsed1 = TakeValue(RecordView::Parse(seek1.local_payload));
    ASSERT_EQ(SqlValueType::Text, TakeValue(parsed1.field(0)).type());
    EXPECT_EQ("zeta", TakeValue(parsed1.field(0)).text_value()->bytes());
    EXPECT_EQ(2, *TakeValue(parsed1.field(1)).integer_value());

    const std::array comp_key{SqlValue::Text("zeta"), SqlValue::Integer(5)};
    EXPECT_FALSE(cursor.TrySeekGeLocalFast(comp_key, fast_res));
    const auto seek2 = TakeValue(cursor.SeekWithLocal(comp_key, BtreeSeekMode::GreaterOrEqual));
    ASSERT_TRUE(seek2.found);
    const auto parsed2 = TakeValue(RecordView::Parse(seek2.local_payload));
    EXPECT_EQ("zeta", TakeValue(parsed2.field(0)).text_value()->bytes());
    EXPECT_EQ(SqlValueType::Null, TakeValue(parsed2.field(1)).type());
    cursor.Close();
  }
  {
    IndexBtreeCursor cursor = TakeValue(IndexBtreeCursor::Open(*database, root3, info3));
    BtreeSeekLocalResult fast_res{};
    // 1-key seek on col 0 (default NULLS FIRST) uses fast path; 2-key seek declines (col 1 LAST).
    const std::array beta_key{SqlValue::Text("beta")};
    ASSERT_TRUE(cursor.TrySeekGeLocalFast(beta_key, fast_res));
    ASSERT_TRUE(fast_res.found);
    const std::array comp_key{SqlValue::Text("beta"), SqlValue::Integer(5)};
    EXPECT_FALSE(cursor.TrySeekGeLocalFast(comp_key, fast_res));
    const auto seek = TakeValue(cursor.SeekWithLocal(comp_key, BtreeSeekMode::GreaterOrEqual));
    ASSERT_TRUE(seek.found);
    const auto parsed = TakeValue(RecordView::Parse(seek.local_payload));
    EXPECT_EQ("beta", TakeValue(parsed.field(0)).text_value()->bytes());
    EXPECT_EQ(SqlValueType::Null, TakeValue(parsed.field(1)).type());
    cursor.Close();
  }
  RequireStatus(pager.EndRead());
}
}  // namespace
}  // namespace modern_sqlite
