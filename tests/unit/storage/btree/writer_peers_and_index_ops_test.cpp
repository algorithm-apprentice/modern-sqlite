#include "tests/unit/storage/btree/writer_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace btree_writer_test_support;

TEST(BtreeWriter, ExplicitPositioningDiscardsSavedTableWork) {
  enum class Position { First, Last, Seek, Clear };
  for (const auto position : {Position::First, Position::Last, Position::Seek, Position::Clear}) {
    SCOPED_TRACE(static_cast<int>(position));
    test::WritePagerFixedVfs vfs{false};
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    TableBtreeWriter table = TakeValue(session.CreateTableBtree());
    const ByteBuffer record = TakeValue(EncodeRecord(std::array{SqlValue::Integer(1)}));
    RequireStatus(table.Insert(1, record.view()));
    RequireStatus(table.Insert(3, record.view()));
    {
      TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database, table.root_page()));
      ASSERT_TRUE(TakeValue(cursor.First()));
      RequireStatus(table.Insert(2, record.view()));
      EXPECT_TRUE(cursor.HasMoved());
      switch (position) {
        case Position::First:
          ASSERT_TRUE(TakeValue(cursor.First()));
          EXPECT_EQ(1, TakeValue(cursor.rowid()));
          break;
        case Position::Last:
          ASSERT_TRUE(TakeValue(cursor.Last()));
          EXPECT_EQ(3, TakeValue(cursor.rowid()));
          break;
        case Position::Seek:
          ASSERT_TRUE(TakeValue(cursor.Seek(2, BtreeSeekMode::Equal)));
          EXPECT_EQ(2, TakeValue(cursor.rowid()));
          break;
        case Position::Clear: {
          RequireStatus(cursor.ClearPosition());
          EXPECT_FALSE(TakeValue(cursor.RestorePosition()));
          const auto invalid = cursor.Next();
          ASSERT_FALSE(invalid.has_value());
          EXPECT_EQ(ErrorCode::Misuse, invalid.error().code());
          break;
        }
      }
    }
    RequireStatus(pager.Rollback());
  }
}

TEST(BtreeWriter, ClearsTablesAfterSavingBothPhysicalPeerRoles) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());
  const ByteBuffer record = TakeValue(EncodeRecord(std::array{SqlValue::Integer(1)}));
  RequireStatus(table.Insert(1, record.view()));
  RequireStatus(table.Insert(3, record.view()));
  {
    TableBtreeCursor reader = TakeValue(TableBtreeCursor::Open(*database, table.root_page()));
    TableBtreeMutationCursor writer = TakeValue(table.OpenMutationCursor());
    ASSERT_TRUE(TakeValue(reader.First()));
    ASSERT_TRUE(TakeValue(writer.First()));

    EXPECT_EQ(2U, TakeValue(table.Clear()));

    EXPECT_EQ(0U, pager.cache_pin_count());
    EXPECT_TRUE(reader.HasMoved());
    EXPECT_TRUE(writer.HasMoved());
    EXPECT_FALSE(TakeValue(reader.Next()));
    EXPECT_FALSE(TakeValue(writer.Next()));
    EXPECT_FALSE(reader.HasPosition());
    EXPECT_FALSE(writer.HasPosition());
    RequireStatus(table.Insert(5, record.view()));
    ASSERT_TRUE(TakeValue(reader.First()));
    EXPECT_EQ(5, TakeValue(reader.rowid()));
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, RejectsRootDestructionWhileASavedPeerHasNoPins) {
  for (const bool writable_peer : {false, true}) {
    SCOPED_TRACE(writable_peer);
    test::WritePagerFixedVfs vfs{false};
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    TableBtreeWriter table = TakeValue(session.CreateTableBtree());
    const ByteBuffer record = TakeValue(EncodeRecord(std::array{SqlValue::Integer(1)}));
    RequireStatus(table.Insert(1, record.view()));
    {
      std::optional<TableBtreeCursor> reader;
      std::optional<TableBtreeMutationCursor> writer;
      if (writable_peer) {
        writer.emplace(TakeValue(table.OpenMutationCursor()));
      } else {
        reader.emplace(TakeValue(TableBtreeCursor::Open(*database, table.root_page())));
      }
      ASSERT_TRUE(TakeValue(writable_peer ? writer->First() : reader->First()));
      RequireStatus(table.Insert(3, record.view()));
      EXPECT_EQ(0U, pager.cache_pin_count());

      const auto rejected = table.Drop();

      ASSERT_FALSE(rejected.has_value());
      EXPECT_EQ(ErrorCode::Busy, rejected.error().code());
      EXPECT_FALSE(table.requires_rollback());
      ASSERT_TRUE(TakeValue(writable_peer ? writer->Next() : reader->Next()));
      EXPECT_EQ(3, writable_peer ? TakeValue(writer->row()).rowid : TakeValue(reader->rowid()));
    }
    TableBtreeWriter other = TakeValue(session.CreateTableBtree());
    RequireStatus(other.Insert(1, record.view()));
    {
      TableBtreeCursor unrelated = TakeValue(TableBtreeCursor::Open(*database, other.root_page()));
      ASSERT_TRUE(TakeValue(unrelated.First()));
      RequireStatus(table.Drop());
      EXPECT_FALSE(unrelated.HasMoved());
      EXPECT_EQ(1, TakeValue(unrelated.rowid()));
    }
    RequireStatus(pager.Rollback());
  }
}

TEST(BtreeWriter, ReleasesOperationHeaderBeforeUnrelatedOverflowAllocation) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter first = TakeValue(session.CreateTableBtree());
  TableBtreeWriter other = TakeValue(session.CreateTableBtree());
  const ByteBuffer small = TakeValue(EncodeRecord(std::array{SqlValue{}, SqlValue::Text("old")}));
  RequireStatus(first.Insert(1, small.view()));
  RequireStatus(other.Insert(1, small.view()));
  constexpr std::size_t kOverflowBytes = 8'000;
  ByteBuffer blob = FilledBuffer(kOverflowBytes, std::byte{0x5a});
  const ByteBuffer large =
      TakeValue(EncodeRecord(std::array{SqlValue{}, SqlValue::Blob(std::move(blob))}));
  {
    TableBtreeMutationCursor cursor = TakeValue(first.OpenMutationCursor());
    ASSERT_TRUE(TakeValue(cursor.First()));
    RequireStatus(cursor.ReplaceCurrent(large.view()));

    const auto inserted = other.Insert(2, large.view());

    ASSERT_TRUE(inserted.has_value());
    EXPECT_TRUE(cursor.valid());
    EXPECT_EQ(1, TakeValue(cursor.row()).rowid);
    EXPECT_EQ(1U, pager.cache_pin_count());
    EXPECT_FALSE(first.requires_rollback());
    EXPECT_FALSE(other.requires_rollback());
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, ReleasesFreelistHeaderAfterRetainedDeletion) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter first = TakeValue(session.CreateTableBtree());
  TableBtreeWriter other = TakeValue(session.CreateTableBtree());
  constexpr std::size_t kOverflowBytes = 8'000;
  const ByteBuffer large = TakeValue(EncodeRecord(
      std::array{SqlValue{}, SqlValue::Blob(FilledBuffer(kOverflowBytes, std::byte{0x5a}))}));
  RequireStatus(first.Insert(1, large.view()));
  RequireStatus(first.Insert(3, large.view()));
  {
    TableBtreeMutationCursor cursor = TakeValue(first.OpenMutationCursor());
    ASSERT_TRUE(TakeValue(cursor.First()));
    ASSERT_TRUE(TakeValue(cursor.DeleteAndNext()));
    RequireStatus(other.Insert(2, large.view()));
    EXPECT_TRUE(cursor.valid());
    EXPECT_EQ(3, TakeValue(cursor.row()).rowid);
    EXPECT_FALSE(first.requires_rollback());
    EXPECT_FALSE(other.requires_rollback());
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, SavesIndexReadPeersAndResumesAtTheInsertedSuccessor) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  const auto table = TakeValue(session.CreateTableBtree());
  const std::array columns{IndexColumnOrder{BinaryCollation()},
                           IndexColumnOrder{BinaryCollation()}};
  auto index = TakeValue(modern_sqlite::test::CreateIndexBtree(
      session, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  for (std::int64_t rowid = 1; rowid <= 3; ++rowid) {
    RequireStatus(index.Insert(std::array{SqlValue::Integer(rowid * 2), SqlValue::Integer(rowid)}));
  }
  {
    btree_internal::MutationPageOwner owner{pager};
    auto writable = TakeValue(btree_internal::WritableCursor::OpenIndex(
        *database, owner, index.root_page(), index.comparison_info(), {}));
    // BYTE_VECTOR_RESIZABLE_SCRATCH: the physical index payload reader resizes overflow storage.
    std::vector<std::byte> scratch;
    ASSERT_TRUE(TakeValue(writable.SeekIndex(std::array{SqlValue::Integer(2), SqlValue::Integer(1)},
                                             scratch))
                    .exact);
    auto reader = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database, index.root_page(), columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    ASSERT_TRUE(TakeValue(reader.First()));
    const auto inserted = index.Insert(std::array{SqlValue::Integer(3), SqlValue::Integer(4)});
    ASSERT_TRUE(inserted.has_value()) << inserted.error().ToString();
    EXPECT_FALSE(reader.valid());
    EXPECT_EQ(0U, pager.cache_pin_count());
    const auto dropped = index.Drop();
    ASSERT_FALSE(dropped.has_value());
    EXPECT_EQ(ErrorCode::Busy, dropped.error().code());
    const ByteBuffer original =
        TakeValue(EncodeRecord(std::array{SqlValue::Integer(2), SqlValue::Integer(1)}));
    const auto saved_cursors = BtreeDatabaseTestPeer::Cursors(*database);
    ASSERT_EQ(2U, saved_cursors.size());
    for (const auto& cursor : saved_cursors) {
      EXPECT_EQ(btree_internal::BtreeCursorPhase::RequireSeek, cursor.phase);
      const auto saved = BtreeDatabaseTestPeer::SavedIndexKey(*cursor.identity);
      ASSERT_TRUE(saved.has_value());
      ASSERT_EQ(original.size().value() + btree_internal::kSavedIndexKeyPadding, saved->size());
      EXPECT_TRUE(std::ranges::equal(original.view(), saved->first(original.size().value())));
      EXPECT_TRUE(std::ranges::all_of(saved->last(btree_internal::kSavedIndexKeyPadding),
                                      [](std::byte byte) { return byte == std::byte{0}; }));
    }
    auto relocated = std::move(writable);
    EXPECT_TRUE(TakeValue(relocated.RestorePosition()));
    auto moved_reader = std::move(reader);
    ASSERT_TRUE(TakeValue(moved_reader.Next()));
    const ByteBuffer payload = TakeValue(moved_reader.CopyPayload());
    const auto record = TakeValue(RecordView::Parse(payload.view()));
    EXPECT_EQ(3, TakeValue(record.field(0)).integer_value());
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, RestoresDeletedIndexGapsWithNativeDirectionalSkips) {
  struct Case {
    std::int64_t target;
    bool forward;
    std::optional<std::int64_t> next;
  };
  constexpr std::array cases{
      Case{.target = 4, .forward = true, .next = 6},
      Case{.target = 4, .forward = false, .next = 2},
      Case{.target = 2, .forward = true, .next = 4},
      Case{.target = 2, .forward = false, .next = std::nullopt},
      Case{.target = 6, .forward = true, .next = std::nullopt},
      Case{.target = 6, .forward = false, .next = 4},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(item.target);
    SCOPED_TRACE(item.forward);
    test::WritePagerFixedVfs vfs{false};
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    const std::array columns{IndexColumnOrder{}, IndexColumnOrder{}};
    auto index =
        TakeValue(session.CreateIndexBtree(TakeValue(IndexComparisonInfo::CopyOf(columns))));
    for (std::int64_t rowid = 1; rowid <= 3; ++rowid) {
      RequireStatus(
          index.Insert(std::array{SqlValue::Integer(rowid * 2), SqlValue::Integer(rowid)}));
    }
    {
      auto reader =
          TakeValue(IndexBtreeCursor::Open(*database, index.root_page(), index.comparison_info()));
      ASSERT_TRUE(
          TakeValue(reader.Seek(std::array{SqlValue::Integer(item.target)}, BtreeSeekMode::Equal)));
      EXPECT_TRUE(TakeValue(index.Delete(
          std::array{SqlValue::Integer(item.target), SqlValue::Integer(item.target / 2)})));
      EXPECT_TRUE(reader.HasMoved());
      EXPECT_FALSE(TakeValue(reader.RestorePosition()));
      EXPECT_TRUE(reader.HasPosition());
      const auto current = reader.CopyPayload();
      ASSERT_FALSE(current.has_value());
      EXPECT_EQ(ErrorCode::NotFound, current.error().code());
      const bool moved = TakeValue(item.forward ? reader.Next() : reader.Previous());
      ASSERT_EQ(item.next.has_value(), moved);
      if (item.next.has_value()) {
        const auto bytes = TakeValue(reader.CopyPayload());
        const auto record = TakeValue(RecordView::Parse(bytes.view()));
        EXPECT_EQ(item.next, TakeValue(record.field(0)).integer_value());
      }
    }
    RequireStatus(pager.Rollback());
  }
}

TEST(BtreeWriter, PreservesIndexSkipAcrossAnotherPeerSaveAndEndsAfterClear) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  auto session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  const std::array columns{IndexColumnOrder{}, IndexColumnOrder{}};
  auto index = TakeValue(session.CreateIndexBtree(TakeValue(IndexComparisonInfo::CopyOf(columns))));
  for (std::int64_t rowid = 1; rowid <= 3; ++rowid) {
    RequireStatus(index.Insert(std::array{SqlValue::Integer(rowid * 2), SqlValue::Integer(rowid)}));
  }
  {
    auto reader =
        TakeValue(IndexBtreeCursor::Open(*database, index.root_page(), index.comparison_info()));
    ASSERT_TRUE(TakeValue(reader.Seek(std::array{SqlValue::Integer(4)}, BtreeSeekMode::Equal)));
    EXPECT_TRUE(TakeValue(index.Delete(std::array{SqlValue::Integer(4), SqlValue::Integer(2)})));
    EXPECT_FALSE(TakeValue(reader.RestorePosition()));
    RequireStatus(index.Insert(std::array{SqlValue::Integer(5), SqlValue::Integer(4)}));
    EXPECT_FALSE(TakeValue(reader.RestorePosition()));
    ASSERT_TRUE(TakeValue(reader.Next()));
    const ByteBuffer bytes = TakeValue(reader.CopyPayload());
    EXPECT_EQ(6, TakeValue(TakeValue(RecordView::Parse(bytes.view())).field(0)).integer_value());
    EXPECT_EQ(3U, TakeValue(index.Clear()));
    EXPECT_FALSE(TakeValue(reader.Next()));
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, RestoresOnlyTheNativeWithoutRowidKeyPlusOneIdentity) {
  for (const std::size_t changed_field : {2U, 3U}) {
    SCOPED_TRACE(changed_field);
    test::WritePagerFixedVfs vfs{false};
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    const std::array orders{IndexColumnOrder{}, IndexColumnOrder{NoCaseCollation()}};
    auto index = TakeValue(session.CreateIndexBtree(TakeValue(IndexComparisonInfo::CopyOf(
        orders, IndexKeyShape{.key_field_count = 2U, .all_field_count = 4U}))));
    std::array first{SqlValue::Integer(1), SqlValue::Text("A"), SqlValue::Text("one"),
                     SqlValue::Text("tail")};
    const auto second = TakeValue(EncodeRecord(std::array{
        SqlValue::Integer(2),
        SqlValue::Text("B"),
        SqlValue::Text("two"),
        SqlValue::Text("tail"),
    }));
    RequireStatus(index.InsertEncoded(TakeValue(EncodeRecord(first)).view()));
    RequireStatus(index.InsertEncoded(second.view()));
    {
      auto reader =
          TakeValue(IndexBtreeCursor::Open(*database, index.root_page(), index.comparison_info()));
      ASSERT_TRUE(TakeValue(reader.First()));
      first[changed_field] = SqlValue::Text("changed");
      const auto replacement = TakeValue(EncodeRecord(first));
      RequireStatus(index.ReplaceEncoded(replacement.view()));
      const bool same = TakeValue(reader.RestorePosition());
      EXPECT_EQ(changed_field == 3U, same);
      if (same) {
        const auto bytes = TakeValue(reader.CopyPayload());
        const auto record = TakeValue(RecordView::Parse(bytes.view()));
        const auto tail = TakeValue(record.field(3)).text_value();
        ASSERT_TRUE(tail.has_value());
        EXPECT_EQ("changed", tail->bytes());
      }
      ASSERT_TRUE(TakeValue(reader.Next()));
      const auto bytes = TakeValue(reader.CopyPayload());
      const auto record = TakeValue(RecordView::Parse(bytes.view()));
      EXPECT_EQ(2, TakeValue(record.field(0)).integer_value());
      EXPECT_FALSE(TakeValue(reader.Next()));
    }
    RequireStatus(pager.Rollback());
  }
}

TEST(BtreeWriter, ReacquiresTheRightmostAppendPathAfterPeerInsertion) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  auto session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  const std::array orders{IndexColumnOrder{}, IndexColumnOrder{}};
  auto index = TakeValue(session.CreateIndexBtree(TakeValue(IndexComparisonInfo::CopyOf(orders))));
  const auto first =
      TakeValue(EncodeRecord(std::array{SqlValue::Integer(1), SqlValue::Integer(1)}));
  const auto third =
      TakeValue(EncodeRecord(std::array{SqlValue::Integer(3), SqlValue::Integer(3)}));
  {
    auto append = TakeValue(index.OpenAppendCursor());
    RequireStatus(append.AppendSorted(TakeValue(RecordView::Parse(first.view()))));
    auto reader =
        TakeValue(IndexBtreeCursor::Open(*database, index.root_page(), index.comparison_info()));
    ASSERT_TRUE(TakeValue(reader.First()));
    RequireStatus(index.Insert(std::array{SqlValue::Integer(2), SqlValue::Integer(2)}));
    RequireStatus(append.AppendSorted(TakeValue(RecordView::Parse(third.view()))));
    for (const std::int64_t expected : {2, 3}) {
      ASSERT_TRUE(TakeValue(reader.Next()));
      const auto bytes = TakeValue(reader.CopyPayload());
      const auto record = TakeValue(RecordView::Parse(bytes.view()));
      EXPECT_EQ(expected, TakeValue(record.field(0)).integer_value());
    }
    EXPECT_FALSE(TakeValue(reader.Next()));
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, ReleasesInteriorOverflowIndexPathsWithoutMovingAnUnrelatedRoot) {
  constexpr std::int64_t kEntryCount = 64;
  constexpr std::size_t kOverflowKeyBytes = 1'024;
  const auto key = [](std::int64_t value) {
    return std::array{SqlValue::Integer(value),
                      SqlValue::Blob(ByteBuffer{ByteCount{kOverflowKeyBytes}})};
  };
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  auto session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  const std::array orders{IndexColumnOrder{}, IndexColumnOrder{}};
  const auto info = TakeValue(IndexComparisonInfo::CopyOf(orders));
  auto index = TakeValue(session.CreateIndexBtree(info));
  auto other = TakeValue(session.CreateIndexBtree(info));
  for (std::int64_t value = 0; value < kEntryCount; ++value) {
    RequireStatus(index.Insert(key(value)));
  }
  RequireStatus(other.Insert(key(kEntryCount)));
  {
    auto unrelated = TakeValue(IndexBtreeCursor::Open(*database, other.root_page(), info));
    ASSERT_TRUE(TakeValue(unrelated.First()));
    const std::size_t unrelated_pins = pager.cache_pin_count();
    btree_internal::MutationPageOwner owner{pager};
    auto writable = TakeValue(
        btree_internal::WritableCursor::OpenIndex(*database, owner, index.root_page(), info, {}));
    // BYTE_VECTOR_RESIZABLE_SCRATCH: writable overflow comparisons reuse their bounded scratch.
    std::vector<std::byte> scratch;
    std::optional<std::int64_t> interior_key;
    for (std::int64_t value = 0; value < kEntryCount; ++value) {
      ASSERT_TRUE(TakeValue(writable.SeekIndex(key(value), scratch)).exact);
      if (!TakeValue(writable.CurrentPage()).is_leaf()) {
        interior_key = value;
        break;
      }
    }
    ASSERT_TRUE(interior_key.has_value());
    auto reader = TakeValue(IndexBtreeCursor::Open(*database, index.root_page(), info));
    ASSERT_TRUE(TakeValue(reader.Seek(key(*interior_key), BtreeSeekMode::Equal)));
    EXPECT_FALSE(TakeValue(reader.payload()).is_fully_local());
    RequireStatus(index.Insert(key(kEntryCount)));
    EXPECT_EQ(unrelated_pins, pager.cache_pin_count());
    EXPECT_FALSE(unrelated.HasMoved());
    EXPECT_TRUE(TakeValue(writable.RestorePosition()));
    EXPECT_TRUE(TakeValue(reader.RestorePosition()));
    const auto restored = TakeValue(reader.CopyPayload());
    const auto expected = TakeValue(EncodeRecord(key(*interior_key)));
    EXPECT_TRUE(std::ranges::equal(expected.view(), restored.view()));
    EXPECT_TRUE(TakeValue(index.Delete(key(*interior_key))));
    EXPECT_EQ(unrelated_pins, pager.cache_pin_count());
    EXPECT_FALSE(TakeValue(writable.RestorePosition()));
    ASSERT_TRUE(TakeValue(reader.Next()));
    const auto next = TakeValue(reader.CopyPayload());
    const auto next_record = TakeValue(RecordView::Parse(next.view()));
    EXPECT_EQ(*interior_key + 1, TakeValue(next_record.field(0)).integer_value());
    EXPECT_FALSE(unrelated.HasMoved());
    const auto untouched = TakeValue(unrelated.CopyPayload());
    const auto other_record = TakeValue(RecordView::Parse(untouched.view()));
    EXPECT_EQ(kEntryCount, TakeValue(other_record.field(0)).integer_value());
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, RestoresCollatedDescendingAndNullIndexKeysThroughTheSameComparator) {
  struct Case {
    std::optional<std::string_view> text;
    std::int64_t rowid;
    std::optional<std::int64_t> next_rowid;
  };
  constexpr std::array cases{
      Case{.text = "BETA", .rowid = 1, .next_rowid = 2},
      Case{.text = "aLPHa", .rowid = 2, .next_rowid = 3},
      Case{.text = std::nullopt, .rowid = 3, .next_rowid = std::nullopt},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(item.rowid);
    test::WritePagerFixedVfs vfs{false};
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    const std::array orders{
        IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending,
                         IndexNullPlacement::Last},
        IndexColumnOrder{},
    };
    auto index =
        TakeValue(session.CreateIndexBtree(TakeValue(IndexComparisonInfo::CopyOf(orders))));
    RequireStatus(index.Insert(std::array{SqlValue::Text("beta"), SqlValue::Integer(1)}));
    RequireStatus(index.Insert(std::array{SqlValue::Text("Alpha"), SqlValue::Integer(2)}));
    RequireStatus(index.Insert(std::array{SqlValue{}, SqlValue::Integer(3)}));
    {
      auto reader =
          TakeValue(IndexBtreeCursor::Open(*database, index.root_page(), index.comparison_info()));
      const std::array key{
          item.text.has_value() ? SqlValue::Text(std::string{*item.text}) : SqlValue{},
          SqlValue::Integer(item.rowid)};
      ASSERT_TRUE(TakeValue(reader.Seek(key, BtreeSeekMode::Equal)));
      RequireStatus(index.Insert(std::array{SqlValue::Text("gamma"), SqlValue::Integer(4)}));
      EXPECT_TRUE(TakeValue(reader.RestorePosition()));
      EXPECT_TRUE(TakeValue(index.Delete(key)));
      const bool next = TakeValue(reader.Next());
      ASSERT_EQ(item.next_rowid.has_value(), next);
      if (next) {
        const auto bytes = TakeValue(reader.CopyPayload());
        const auto record = TakeValue(RecordView::Parse(bytes.view()));
        EXPECT_EQ(item.next_rowid, TakeValue(record.field(1)).integer_value());
      }
    }
    RequireStatus(pager.Rollback());
  }
}

TEST(BtreeWriter, KeepsTheOriginalIndexPathWhenSavingAnOverflowKeyFails) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 1U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  const std::array orders{IndexColumnOrder{}, IndexColumnOrder{}};
  const auto info = TakeValue(IndexComparisonInfo::CopyOf(orders));
  const std::array key{SqlValue::Integer(1), SqlValue::Blob(ByteBuffer{ByteCount{2'000}})};
  const auto expected = TakeValue(EncodeRecord(key));
  PageNumber root;
  {
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    auto index = TakeValue(session.CreateIndexBtree(info));
    root = index.root_page();
    RequireStatus(index.Insert(key));
  }
  RequireStatus(pager.Commit());
  {
    auto reader = TakeValue(IndexBtreeCursor::Open(*database, root, info));
    ASSERT_TRUE(TakeValue(reader.First()));
    ASSERT_FALSE(TakeValue(reader.payload()).is_fully_local());
    const std::size_t reads = vfs.total_database_reads();
    vfs.FailDatabaseReadAfter(0U, ErrorCode::Io);
    const auto saved = BtreeDatabaseTestPeer::SaveCursors(*database, root);
    ASSERT_FALSE(saved.has_value());
    EXPECT_EQ(ErrorCode::Io, saved.error().code());
    EXPECT_TRUE(reader.valid());
    EXPECT_EQ(1U, pager.cache_pin_count());
    EXPECT_EQ(reads + 1U, vfs.total_database_reads());
    const auto cursors = BtreeDatabaseTestPeer::Cursors(*database);
    ASSERT_EQ(1U, cursors.size());
    EXPECT_FALSE(BtreeDatabaseTestPeer::SavedIndexKey(*cursors[0].identity).has_value());
    EXPECT_TRUE(TakeValue(reader.RestorePosition()));
    EXPECT_EQ(reads + 1U, vfs.total_database_reads());
    const auto original = TakeValue(reader.CopyPayload());
    EXPECT_TRUE(std::ranges::equal(expected.view(), original.view()));
    RequireStatus(BtreeDatabaseTestPeer::SaveCursors(*database, root));
    EXPECT_EQ(0U, pager.cache_pin_count());
    EXPECT_TRUE(TakeValue(reader.RestorePosition()));
    const auto restored = TakeValue(reader.CopyPayload());
    EXPECT_TRUE(std::ranges::equal(expected.view(), restored.view()));
  }
  RequireStatus(pager.EndRead());
}

TEST(BtreeWriter, RejectsAnEncodedRecordThatCannotBeRestoredWithItsOpenedMetadata) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  auto session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  const std::array orders{IndexColumnOrder{}};
  auto index = TakeValue(session.CreateIndexBtree(TakeValue(IndexComparisonInfo::CopyOf(orders))));
  {
    auto reader =
        TakeValue(IndexBtreeCursor::Open(*database, index.root_page(), index.comparison_info()));
    EXPECT_FALSE(TakeValue(reader.First()));
    const std::size_t pins = pager.cache_pin_count();
    const auto record =
        TakeValue(EncodeRecord(std::array{SqlValue::Integer(1), SqlValue::Integer(2)}));
    const auto rejected = index.InsertEncoded(record.view());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Misuse, rejected.error().code());
    EXPECT_FALSE(index.requires_rollback());
    EXPECT_EQ(pins, pager.cache_pin_count());
    EXPECT_EQ(0U, TakeValue(reader.CountEntries()));
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, RetainsAppendComparisonMetadataAfterTheWriterAndInputOrdersExpire) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  PageNumber root;
  {
    std::optional<IndexBtreeAppendCursor> append;
    {
      const std::array orders{IndexColumnOrder{NoCaseCollation()},
                              IndexColumnOrder{BinaryCollation()}};
      auto writer = TakeValue(modern_sqlite::test::CreateIndexBtree(
          session, orders,
          modern_sqlite::IndexKeyShape{.key_field_count = (orders).size(),
                                       .all_field_count = (orders).size()}));
      root = writer.root_page();
      append.emplace(TakeValue(writer.OpenAppendCursor()));
    }
    for (const auto text : {"A", "b"}) {
      const ByteBuffer encoded =
          TakeValue(EncodeRecord(std::array{SqlValue::Text(text), SqlValue::Integer(1)}));
      const auto record = TakeValue(RecordView::Parse(encoded.view()));
      RequireStatus(append->AppendSorted(record));
    }
  }
  {
    const std::array orders{IndexColumnOrder{NoCaseCollation()},
                            IndexColumnOrder{BinaryCollation()}};
    auto reader = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database, root, orders,
        modern_sqlite::IndexKeyShape{.key_field_count = (orders).size(),
                                     .all_field_count = (orders).size()}));
    ASSERT_TRUE(TakeValue(reader.First()));
    const ByteBuffer first = TakeValue(reader.CopyPayload());
    const auto first_record = TakeValue(DecodeRecord(first.view()));
    ASSERT_EQ(2U, first_record.size());
    ASSERT_TRUE(first_record[0].text_value().has_value());
    EXPECT_EQ("A", first_record[0].text_value()->bytes());
    ASSERT_TRUE(TakeValue(reader.Next()));
    const ByteBuffer second = TakeValue(reader.CopyPayload());
    const auto second_record = TakeValue(DecodeRecord(second.view()));
    ASSERT_EQ(2U, second_record.size());
    ASSERT_TRUE(second_record[0].text_value().has_value());
    EXPECT_EQ("b", second_record[0].text_value()->bytes());
    EXPECT_FALSE(TakeValue(reader.Next()));
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, ReleasesOperationHeaderBetweenRetainedOverflowAppends) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  const std::array columns{IndexColumnOrder{BinaryCollation()},
                           IndexColumnOrder{BinaryCollation()}};
  IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
      session, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  TableBtreeWriter other = TakeValue(session.CreateTableBtree());
  constexpr std::size_t kOverflowBytes = 8'000;
  {
    IndexBtreeAppendCursor cursor = TakeValue(index.OpenAppendCursor());
    for (std::int64_t rowid = 1; rowid <= 3; ++rowid) {
      const std::array values{
          SqlValue::Blob(FilledBuffer(kOverflowBytes, std::byte{0x5a})),
          SqlValue::Integer(rowid),
      };
      const ByteBuffer record = TakeValue(EncodeRecord(values));
      RequireStatus(cursor.AppendSorted(TakeValue(RecordView::Parse(record.view()))));
      RequireStatus(other.Insert(rowid, record.view()));
      IndexBtreeCursor reader = TakeValue(modern_sqlite::test::OpenIndexCursor(
          *database, index.root_page(), columns,
          modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                       .all_field_count = (columns).size()}));
      ASSERT_TRUE(TakeValue(reader.Last()));
      EXPECT_EQ(std::weak_ordering::equivalent, TakeValue(reader.CompareCurrent(values)));
    }
  }
  RequireStatus(pager.Commit());
  RequireStatus(pager.EndRead());
}

TEST(BtreeWriter, KeepsAHeaderReferenceThatBelongsToTheCursorPath) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter table = TakeValue(session.OpenTableBtree(PageNumber{1}));
  const ByteBuffer small = TakeValue(EncodeRecord(std::array{SqlValue{}, SqlValue::Text("old")}));
  RequireStatus(table.Insert(1, small.view()));
  constexpr std::size_t kOverflowBytes = 8'000;
  const ByteBuffer large = TakeValue(EncodeRecord(
      std::array{SqlValue{}, SqlValue::Blob(FilledBuffer(kOverflowBytes, std::byte{0x5a}))}));
  {
    TableBtreeMutationCursor cursor = TakeValue(table.OpenMutationCursor());
    ASSERT_TRUE(TakeValue(cursor.First()));
    RequireStatus(cursor.ReplaceCurrent(large.view()));
    EXPECT_TRUE(cursor.valid());
    EXPECT_EQ(1, TakeValue(cursor.row()).rowid);
    EXPECT_GT(pager.cache_pin_count(), 0U);
    const auto pinned = pager.Commit();
    ASSERT_FALSE(pinned.has_value());
    EXPECT_EQ(ErrorCode::Busy, pinned.error().code());
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, SharesCompletedRetainedWritesWithoutDroppingTablePosition) {
  constexpr std::int64_t kMultiPageRows = 24;
  constexpr std::size_t kPayloadBytes = 380;
  for (const std::int64_t row_count : {std::int64_t{1}, kMultiPageRows}) {
    SCOPED_TRACE(row_count);
    test::WritePagerFixedVfs vfs{false};
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    TableBtreeWriter table = TakeValue(session.CreateTableBtree());
    const ByteBuffer original = FilledBuffer(kPayloadBytes, std::byte{0x21});
    const ByteBuffer replacement = FilledBuffer(kPayloadBytes, std::byte{0x72});
    for (std::int64_t rowid = 1; rowid <= row_count; ++rowid) {
      RequireStatus(table.Insert(rowid, original.view()));
    }
    {
      TableBtreeMutationCursor cursor = TakeValue(table.OpenMutationCursor());
      ASSERT_TRUE(TakeValue(cursor.First()));
      RequireStatus(cursor.ReplaceCurrent(replacement.view()));
      {
        auto opened = TableBtreeCursor::Open(*database, table.root_page());
        ASSERT_TRUE(opened.has_value());
        TableBtreeCursor reader = std::move(*opened);
        ASSERT_TRUE(TakeValue(reader.First()));
        EXPECT_EQ(1, TakeValue(reader.rowid()));
        const ByteBuffer observed = TakeValue(reader.CopyPayload());
        EXPECT_TRUE(std::ranges::equal(replacement.view(), observed.view()));
      }
      ASSERT_TRUE(cursor.valid());
      EXPECT_EQ(1, TakeValue(cursor.row()).rowid);
      EXPECT_EQ(row_count > 1, TakeValue(cursor.DeleteAndNext()));
      {
        TableBtreeCursor reader = TakeValue(TableBtreeCursor::Open(*database, table.root_page()));
        EXPECT_EQ(row_count > 1, TakeValue(reader.First()));
        if (row_count > 1) {
          EXPECT_EQ(2, TakeValue(reader.rowid()));
        }
      }
      if (row_count > 1) {
        EXPECT_EQ(2, TakeValue(cursor.row()).rowid);
        ASSERT_TRUE(TakeValue(cursor.Next()));
        EXPECT_EQ(3, TakeValue(cursor.row()).rowid);
      }
    }
    RequireStatus(pager.Rollback());
  }
}

TEST(BtreeWriter, SharesCompletedAppendsAcrossRetainedMultiPagePaths) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  const std::array columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
      session, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  constexpr std::int64_t kRowCount = 24;
  constexpr std::size_t kTextBytes = 96;
  {
    IndexBtreeAppendCursor cursor = TakeValue(index.OpenAppendCursor());
    for (std::int64_t rowid = 1; rowid <= kRowCount; ++rowid) {
      const std::array values{
          SqlValue::Text(std::string(kTextBytes, 'x')),
          SqlValue::Integer(rowid),
      };
      const ByteBuffer encoded = TakeValue(EncodeRecord(values));
      RequireStatus(cursor.AppendSorted(TakeValue(RecordView::Parse(encoded.view()))));
      IndexBtreeCursor reader = TakeValue(modern_sqlite::test::OpenIndexCursor(
          *database, index.root_page(), columns,
          modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                       .all_field_count = (columns).size()}));
      ASSERT_TRUE(TakeValue(reader.Last()));
      EXPECT_EQ(std::weak_ordering::equivalent, TakeValue(reader.CompareCurrent(values)));
    }
    const ReadPagePin pin = TakeValue(pager.ReadPage(index.root_page()));
    const BtreePageGeometry geometry = TakeValue(
        BtreePageGeometry::Create(pager.header()->page_size(), pager.header()->usable_size()));
    const BtreePageView root =
        TakeValue(BtreePageView::Parse(pin.frame().bytes(), index.root_page(), geometry));
    EXPECT_FALSE(root.is_leaf());
  }
  RequireStatus(pager.Commit());
  RequireStatus(pager.EndRead());
}

TEST(BtreeWriter, OpensExistingRootsAndRejectsFreelistRootsOrWrongKinds) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  RequireStatus(test::InitializeEmptyBtreeImage(*pager));
  RequireStatus(pager->Commit());
  RequireStatus(pager->BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
  TableBtreeWriter page_one = TakeValue(session.OpenTableBtree(PageNumber{1}));
  const std::array payload{std::byte{0x41}};
  RequireStatus(page_one.Insert(1, payload));

  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  const auto wrong_kind = modern_sqlite::test::OpenIndexBtree(
      session, PageNumber{1}, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()});
  ASSERT_FALSE(wrong_kind.has_value());
  EXPECT_EQ(ErrorCode::Corruption, wrong_kind.error().code());

  TableBtreeWriter dropped = TakeValue(session.CreateTableBtree());
  const PageNumber dropped_root = dropped.root_page();
  RequireStatus(dropped.Drop());
  const auto freelist_root = session.OpenTableBtree(dropped_root);
  ASSERT_FALSE(freelist_root.has_value());
  EXPECT_EQ(ErrorCode::Corruption, freelist_root.error().code());

  RequireStatus(pager->Rollback());
}

TEST(BtreeWriter, CommitsAnInitializedDatabaseAndReopensItsRoots) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  PageNumber root_page;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    TableBtreeWriter table = TakeValue(session.CreateTableBtree());
    root_page = table.root_page();
    const std::array payload{std::byte{0x31}, std::byte{0x32}};
    RequireStatus(table.Insert(7, payload));
  }
  RequireStatus(pager->Commit());
  ASSERT_NE(nullptr, pager->header());
  EXPECT_EQ(1U, pager->header()->text_encoding());
  EXPECT_EQ(4U, pager->header()->schema_format());

  RequireStatus(pager->BeginWrite());
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    TableBtreeWriter table = TakeValue(session.OpenTableBtree(root_page));
    EXPECT_TRUE(TakeValue(table.Delete(7)));
    EXPECT_FALSE(TakeValue(table.Delete(7)));
  }
  RequireStatus(pager->Rollback());
}

TEST(BtreeWriter, ReportsRollbackRequiredAndRejectsStaleTransactionHandles) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  RequireStatus(test::InitializeEmptyBtreeImage(*pager));
  RequireStatus(pager->Commit());
  RequireStatus(pager->BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
  TableBtreeWriter table = TakeValue(session.OpenTableBtree(PageNumber{1}));
  pager->ReportWriteCoordinatorFailure(ErrorCode::Io);
  EXPECT_TRUE(session.requires_rollback());
  EXPECT_TRUE(table.requires_rollback());
  const std::array payload{std::byte{0x51}};
  const auto blocked = table.Insert(1, payload);
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(ErrorCode::Io, blocked.error().code());

  RequireStatus(pager->Rollback());
  RequireStatus(pager->BeginWrite());
  const auto stale = table.Insert(1, payload);
  ASSERT_FALSE(stale.has_value());
  EXPECT_EQ(ErrorCode::SchemaChanged, stale.error().code());
  RequireStatus(pager->Rollback());
}

TEST(BtreeWriter, RejectsRetainedHandlesAfterThePagerScratchOwnerIsDestroyed) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 4U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  RequireStatus(test::InitializeEmptyBtreeImage(pager));
  RequireStatus(pager.Commit());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  TableBtreeWriter table = TakeValue(session.OpenTableBtree(PageNumber{1}));
  ASSERT_EQ(0U, pager.cache_pin_count());

  database.reset();

  const std::array payload{std::byte{0x51}};
  const auto inserted = table.Insert(1, payload);
  ASSERT_FALSE(inserted.has_value());
  EXPECT_EQ(ErrorCode::SchemaChanged, inserted.error().code());
  const auto deleted = table.Delete(1);
  ASSERT_FALSE(deleted.has_value());
  EXPECT_EQ(ErrorCode::SchemaChanged, deleted.error().code());
  const auto created = session.CreateTableBtree();
  ASSERT_FALSE(created.has_value());
  EXPECT_EQ(ErrorCode::SchemaChanged, created.error().code());
}

TEST(BtreeWriter, RejectsUnsupportedOrMalformedDatabaseFormatsBeforeClaiming) {
  {
    test::WritePagerFixedVfs vfs{false};
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    RequireStatus(pager->BeginWrite());
    RequireStatus(test::InitializeEmptyBtreeImage(*pager));
    {
      auto page_one = TakeValue(pager->WritePage(PageNumber{1}));
      Store32(page_one.mutable_bytes().value(), 52U, 2U);
    }
    RequireStatus(pager->Commit());
    RequireStatus(pager->BeginWrite());
    const auto session = BtreeWriteSession::Open(*pager_database);
    ASSERT_FALSE(session.has_value());
    EXPECT_EQ(ErrorCode::Corruption, session.error().code());
    RequireStatus(pager->ClaimWriteCoordinator());
    RequireStatus(pager->Rollback());
  }
  {
    test::WritePagerFixedVfs vfs{false};
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    RequireStatus(pager->BeginWrite());
    RequireStatus(test::InitializeEmptyBtreeImage(*pager));
    {
      auto page_one = TakeValue(pager->WritePage(PageNumber{1}));
      Store32(page_one.mutable_bytes().value(), 56U, 2U);
    }
    RequireStatus(pager->Commit());
    RequireStatus(pager->BeginWrite());
    const auto session = BtreeWriteSession::Open(*pager_database);
    ASSERT_FALSE(session.has_value());
    EXPECT_EQ(ErrorCode::Protocol, session.error().code());
    RequireStatus(pager->ClaimWriteCoordinator());
    RequireStatus(pager->Rollback());
  }
  {
    test::WritePagerFixedVfs vfs{false};
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    RequireStatus(pager->BeginWrite());
    RequireStatus(test::InitializeEmptyBtreeImage(*pager));
    {
      auto page_one = TakeValue(pager->WritePage(PageNumber{1}));
      page_one.mutable_bytes().value()[100] = static_cast<std::byte>(BtreePageType::LeafIndex);
    }
    RequireStatus(pager->Commit());
    RequireStatus(pager->BeginWrite());
    const auto session = BtreeWriteSession::Open(*pager_database);
    ASSERT_FALSE(session.has_value());
    EXPECT_EQ(ErrorCode::Corruption, session.error().code());
    RequireStatus(pager->ClaimWriteCoordinator());
    RequireStatus(pager->Rollback());
  }
}

TEST(BtreeWriterCrash, EveryStructuralInsertCutRecoversOldOrCommittedRows) {
  const CrashFixture fixture = MakeCrashFixture(1U);
  auto committed = fixture.rows;
  committed.push_back(CrashFixture::Row{
      .rowid = 2,
      .payload_size = 380U,
      .fill = std::byte{0x02},
  });
  VerifyCrashCuts(fixture, CrashOperation::Insert, committed);
}

TEST(BtreeWriterCrash, EveryOverflowInsertCutRecoversOldOrCommittedRows) {
  const CrashFixture fixture = MakeCrashFixture(1U);
  auto committed = fixture.rows;
  committed.push_back(CrashFixture::Row{
      .rowid = 2,
      .payload_size = 2'000U,
      .fill = std::byte{0x02},
  });
  VerifyCrashCuts(fixture, CrashOperation::OverflowInsert, committed);
}
}  // namespace
}  // namespace modern_sqlite
