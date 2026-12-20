#include "tests/unit/storage/btree/cursor_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace cursor_test_support;

TEST_F(BtreePrefixComparisonTest, BorrowsPrefixWithoutCopyingUnrequestedOverflowFields) {
  const std::array fields{
      SqlValue::Integer(7),
      SqlValue::Blob(ByteBuffer{ByteCount{8192}}),
  };
  const PageNumber root = CreateIndex(fields);
  auto cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, root, columns_,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns_).size(),
                                   .all_field_count = std::max(fields.size(), columns_.size())}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  const auto payload = TakeValue(cursor.payload());
  ASSERT_FALSE(payload.is_fully_local());
  ByteBuffer scratch;
  const auto read_prefix = [&] {
    const auto prefix = TakeValue(cursor.ReadRecordPrefix(1, scratch, payload.size()));
    EXPECT_EQ(1U, prefix.field_count());
    EXPECT_EQ(2U, prefix.complete_field_count());
    auto record_cursor = prefix.cursor();
    const auto field = record_cursor.Next();
    ASSERT_TRUE(field.has_value());
    EXPECT_EQ(7, field->integer_value());
  };
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
  instrumentation::CounterCollection work;
  {
    const instrumentation::ScopedCounterCollection scope{work};
    read_prefix();
  }
  EXPECT_EQ(0U, work.Value(instrumentation::Counter::BytesCopied));
  EXPECT_EQ(0U, work.Value(instrumentation::Counter::BtreeComparisons));
#else
  read_prefix();
#endif
  EXPECT_TRUE(scratch.empty());
}

TEST_F(BtreePrefixComparisonTest, BoundsCopiedBytesWhenTheCompleteHeaderIsNotLocal) {
  std::vector<SqlValue> fields(200);
  fields.front() = SqlValue::Integer(7);
  fields.back() = SqlValue::Blob(ByteBuffer{ByteCount{8192}});
  const ByteBuffer encoded = TakeValue(EncodeRecord(fields));
  const RecordView complete = TakeValue(RecordView::Parse(encoded.view()));
  const PageNumber root = CreateIndex(fields);
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, root, columns_,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns_).size(),
                                   .all_field_count = std::max(fields.size(), columns_.size())}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  EXPECT_GT(complete.header_size().value(), TakeValue(cursor.payload()).local_bytes().size());

  const std::array<SqlValue, 1> key{SqlValue::Integer(7)};
  ExpectCopyBound("current_bytes_copied", 2U * complete.header_size().value() + 1U, [&] {
    EXPECT_TRUE(TakeValue(cursor.CompareCurrent(key)) == std::weak_ordering::equivalent);
  });
  EXPECT_TRUE(TakeValue(cursor.Seek(key, BtreeSeekMode::Equal)));
}

TEST_F(BtreePrefixComparisonTest, CopiesCompleteComparedTextWithoutTheCoveringSuffix) {
  const std::array<SqlValue, 2> fields{
      SqlValue::Text(std::string(1500, 'x')),
      SqlValue::Blob(ByteBuffer{ByteCount{8192}}),
  };
  const ByteBuffer encoded = TakeValue(EncodeRecord(fields));
  const RecordView complete = TakeValue(RecordView::Parse(encoded.view()));
  const PageNumber root = CreateIndex(fields);
  const std::array<IndexColumnOrder, 1> columns{IndexColumnOrder{NoCaseCollation()}};
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = std::max(fields.size(), columns.size())}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  const std::array<SqlValue, 1> key{SqlValue::Text(std::string(1500, 'X'))};
  for (const bool seek : {false, true}) {
    SCOPED_TRACE(seek);
    ExpectCopyBound(
        seek ? "seek_bytes_copied" : "current_bytes_copied", complete.header_size().value() + 1500U,
        [&] {
          if (seek) {
            EXPECT_TRUE(TakeValue(cursor.Seek(key, BtreeSeekMode::Equal)));
          } else {
            EXPECT_TRUE(TakeValue(cursor.CompareCurrent(key)) == std::weak_ordering::equivalent);
          }
        });
  }
  RequireStatus(cursor.ClearPosition());
  ASSERT_TRUE(TakeValue(cursor.First()));
  EXPECT_TRUE(TakeValue(cursor.CompareCurrent(key)) == std::weak_ordering::equivalent);
  RequireStatus(cursor.ClearPosition());
}

TEST_F(BtreePrefixComparisonTest, KeepsFullChainValidationSeparateFromOrdinaryRangeReads) {
  const std::array<SqlValue, 2> fields{
      SqlValue::Integer(7),
      SqlValue::Blob(ByteBuffer{ByteCount{8192}}),
  };
  const PageNumber root = CreateIndex(fields);
  const std::vector<PageNumber> pages = OverflowPages(root);
  ASSERT_GT(pages.size(), 3U);
  {
    WritePagePin page = TakeValue(pager_->WritePage(pages[pages.size() - 2U]));
    Write32(page.mutable_bytes().value(), 0, 0);
  }
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, root, columns_,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns_).size(),
                                   .all_field_count = std::max(fields.size(), columns_.size())}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  const BtreePayloadView payload = TakeValue(cursor.payload());
  std::array<std::byte, 1> first_byte{};
  const std::size_t reads_before = vfs_.total_pathless_reads();
  RequireStatus(cursor.ReadPayload(ByteOffset{0}, first_byte));
  RequireStatus(cursor.ReadPayload(ByteOffset{payload.size().value()}, {}));
  EXPECT_EQ(payload.local_bytes()[0], first_byte[0]);
  EXPECT_EQ(reads_before, vfs_.total_pathless_reads());

  const std::array<SqlValue, 1> key{SqlValue::Integer(7)};
  const auto comparison = cursor.CompareCurrent(key);
  ASSERT_FALSE(comparison.has_value());
  EXPECT_EQ(ErrorCode::Corruption, comparison.error().code());
  EXPECT_TRUE(cursor.valid());
  const auto copied = cursor.CopyPayload();
  ASSERT_FALSE(copied.has_value());
  EXPECT_EQ(ErrorCode::Corruption, copied.error().code());
  const auto seek = cursor.Seek(key, BtreeSeekMode::Equal);
  ASSERT_FALSE(seek.has_value());
  EXPECT_EQ(ErrorCode::Corruption, seek.error().code());
  EXPECT_FALSE(cursor.valid());
}

TEST_F(BtreePrefixComparisonTest, ReportsLateReadFailuresEvenWhenTheComparedKeyIsLocal) {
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
  const std::array<SqlValue, 1> key{SqlValue::Integer(7)};
  for (const bool seek : {false, true}) {
    SCOPED_TRACE(seek);
    const std::size_t reads_before = vfs_.total_pathless_reads();
    vfs_.FailPathlessReadAfter(2, ErrorCode::Io);
    if (seek) {
      const auto result = cursor.Seek(key, BtreeSeekMode::Equal);
      ASSERT_FALSE(result.has_value());
      EXPECT_EQ(ErrorCode::Io, result.error().code());
    } else {
      const auto result = cursor.CompareCurrent(key);
      ASSERT_FALSE(result.has_value());
      EXPECT_EQ(ErrorCode::Io, result.error().code());
    }
    EXPECT_EQ(reads_before + 3U, vfs_.total_pathless_reads());
    EXPECT_EQ(!seek, cursor.valid());
  }
}

TEST_F(BtreePrefixComparisonTest, PreservesPayloadCopyPositionAfterLateReadFailure) {
  const std::array fields{
      SqlValue::Integer(7),
      SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(std::string(8192, 'x')))),
  };
  const ByteBuffer expected = TakeValue(EncodeRecord(fields));
  const PageNumber root = CreateIndex(fields);
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, root, columns_,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns_).size(),
                                   .all_field_count = std::max(fields.size(), columns_.size())}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  const BtreePayloadView before = TakeValue(cursor.payload());
  const ByteBuffer local = ByteBuffer::CopyOf(before.local_bytes());
  const std::size_t reads_before = vfs_.total_pathless_reads();
  vfs_.FailPathlessReadAfter(2, ErrorCode::Io);
  const auto failed = cursor.CopyPayload();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_EQ(reads_before + 3U, vfs_.total_pathless_reads());
  EXPECT_TRUE(cursor.valid());
  const BtreePayloadView after = TakeValue(cursor.payload());
  EXPECT_EQ(before.local_bytes().data(), after.local_bytes().data());
  EXPECT_TRUE(std::ranges::equal(local.view(), after.local_bytes()));
  const ByteBuffer retry = TakeValue(cursor.CopyPayload());
  EXPECT_TRUE(std::ranges::equal(expected.view(), retry.view()));
}

TEST_F(BtreePrefixComparisonTest, PrioritizesLateReadFailuresOverStagedFormatErrors) {
  const std::array<SqlValue, 2> fields{
      SqlValue::Integer(7),
      SqlValue::Blob(ByteBuffer{ByteCount{8192}}),
  };
  const PageNumber root = CreateIndex(fields);
  ByteBuffer original;
  {
    const ReadPagePin pin = TakeValue(pager_->ReadPage(root));
    original = ByteBuffer::CopyOf(pin.frame().bytes());
  }
  const BtreePageView original_page =
      TakeValue(BtreePageView::Parse(original.view(), root, TestGeometry()));
  const BtreeCellView original_cell = TakeValue(original_page.cell(0));
  const auto payload_offset =
      static_cast<std::size_t>(original_cell.local_payload().data() - original.view().data());
  const std::array<SqlValue, 1> key{SqlValue::Integer(7)};
  const std::array<std::pair<std::size_t, std::byte>, 3> mutations{
      std::pair{0U, std::byte{0}},
      std::pair{1U, std::byte{0}},
      std::pair{2U, std::byte{10}},
  };
  for (const auto& [offset, replacement] : mutations) {
    SCOPED_TRACE(offset);
    {
      WritePagePin pin = TakeValue(pager_->WritePage(root));
      std::ranges::copy(original.view(), pin.mutable_bytes().value().begin());
      pin.mutable_bytes().value()[payload_offset + offset] = replacement;
    }
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database_, root, columns_,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns_).size(),
                                     .all_field_count = std::max(fields.size(), columns_.size())}));
    ASSERT_TRUE(TakeValue(cursor.First()));
    const auto malformed = cursor.CompareCurrent(key);
    ASSERT_FALSE(malformed.has_value());
    EXPECT_EQ(ErrorCode::Corruption, malformed.error().code());
    for (const bool seek : {false, true}) {
      SCOPED_TRACE(seek);
      const std::size_t reads_before = vfs_.total_pathless_reads();
      vfs_.FailPathlessReadAfter(2, ErrorCode::Io);
      if (seek) {
        const auto result = cursor.Seek(key, BtreeSeekMode::Equal);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(ErrorCode::Io, result.error().code());
      } else {
        const auto result = cursor.CompareCurrent(key);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(ErrorCode::Io, result.error().code());
      }
      EXPECT_EQ(reads_before + 3U, vfs_.total_pathless_reads());
      EXPECT_EQ(!seek, cursor.valid());
    }
  }
}

TEST_F(BtreePrefixComparisonTest, AcceptsInvalidAndCyclicUnusedFinalOverflowLinks) {
  const std::array<SqlValue, 2> fields{
      SqlValue::Integer(7),
      SqlValue::Blob(ByteBuffer{ByteCount{8192}}),
  };
  const PageNumber root = CreateIndex(fields);
  const std::vector<PageNumber> pages = OverflowPages(root);
  ASSERT_FALSE(pages.empty());
  const std::array<SqlValue, 1> key{SqlValue::Integer(7)};
  for (const std::uint32_t unused : {0xffffffffU, pages.front().value(), pages.back().value()}) {
    SCOPED_TRACE(unused);
    {
      WritePagePin pin = TakeValue(pager_->WritePage(pages.back()));
      Write32(pin.mutable_bytes().value(), 0, unused);
    }
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database_, root, columns_,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns_).size(),
                                     .all_field_count = std::max(fields.size(), columns_.size())}));
    ASSERT_TRUE(TakeValue(cursor.First()));
    EXPECT_TRUE(TakeValue(cursor.CompareCurrent(key)) == std::weak_ordering::equivalent);
    EXPECT_TRUE(TakeValue(cursor.Seek(key, BtreeSeekMode::Equal)));
  }
}

TEST_F(BtreePrefixComparisonTest, RejectsShortOverflowRecordsAsCorruption) {
  const std::array<SqlValue, 1> fields{SqlValue::Blob(ByteBuffer{ByteCount{8192}})};
  const PageNumber root = CreateIndex(fields);
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = std::max(fields.size(), columns.size())}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  const std::array<SqlValue, 2> key{
      SqlValue::Blob(ByteBuffer{ByteCount{8192}}),
      SqlValue::Integer(1),
  };
  const auto comparison = cursor.CompareCurrent(key);
  ASSERT_FALSE(comparison.has_value());
  EXPECT_EQ(ErrorCode::Corruption, comparison.error().code());
  EXPECT_TRUE(cursor.valid());
  const auto seek = cursor.Seek(key, BtreeSeekMode::Equal);
  ASSERT_FALSE(seek.has_value());
  EXPECT_EQ(ErrorCode::Corruption, seek.error().code());
  EXPECT_FALSE(cursor.valid());
}

TEST_F(BtreeCursorCompatibilityTest, ComparesCurrentPrefixesInPhysicalDescendingOrder) {
  const std::vector<IndexColumnOrder> columns = NoCaseDescendingIndexColumns();
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *database_, PageNumber{82}, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  std::array<SqlValue, 1> seek_key{SqlValue::Text("case-03")};
  ASSERT_TRUE(TakeValue(cursor.Seek(seek_key, BtreeSeekMode::GreaterOrEqual)));
  EXPECT_EQ(3, CurrentIndexRowid(cursor));

  std::array<SqlValue, 1> physical_lower{SqlValue::Text("case-02")};
  std::array<SqlValue, 1> equal{SqlValue::Text("cAsE-03")};
  std::array<SqlValue, 1> physical_upper{SqlValue::Text("case-04")};
  EXPECT_TRUE(TakeValue(cursor.CompareCurrent(physical_lower)) == std::weak_ordering::less);
  EXPECT_TRUE(TakeValue(cursor.CompareCurrent(equal)) == std::weak_ordering::equivalent);
  EXPECT_TRUE(TakeValue(cursor.CompareCurrent(physical_upper)) == std::weak_ordering::greater);
  EXPECT_EQ(3, CurrentIndexRowid(cursor));
}

TEST_F(BtreeCursorCompatibilityTest, SeeksDescendingNullsAndOverflowBackedIndexKeys) {
  {
    const std::vector<IndexColumnOrder> columns = MixedIndexColumns();
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database_, PageNumber{96}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));

    std::array<SqlValue, 1> three{SqlValue::Integer(3)};
    ASSERT_TRUE(TakeValue(cursor.Seek(three, BtreeSeekMode::GreaterOrEqual)));
    EXPECT_EQ(13, CurrentIndexRowid(cursor));
    ASSERT_TRUE(TakeValue(cursor.Seek(three, BtreeSeekMode::Greater)));
    EXPECT_EQ(52, CurrentIndexRowid(cursor));
    ASSERT_TRUE(TakeValue(cursor.Seek(three, BtreeSeekMode::LessOrEqual)));
    EXPECT_EQ(103, CurrentIndexRowid(cursor));
    ASSERT_TRUE(TakeValue(cursor.Seek(three, BtreeSeekMode::Less)));
    EXPECT_EQ(129, CurrentIndexRowid(cursor));

    std::array<SqlValue, 1> null_key{};
    ASSERT_TRUE(TakeValue(cursor.Seek(null_key, BtreeSeekMode::GreaterOrEqual)));
    EXPECT_EQ(143, CurrentIndexRowid(cursor));
    ASSERT_TRUE(TakeValue(cursor.Seek(null_key, BtreeSeekMode::LessOrEqual)));
    EXPECT_EQ(std::numeric_limits<std::int64_t>::min(), CurrentIndexRowid(cursor));
    ASSERT_TRUE(TakeValue(cursor.Seek(null_key, BtreeSeekMode::Less)));
    EXPECT_EQ(-1000, CurrentIndexRowid(cursor));
    EXPECT_FALSE(TakeValue(cursor.Seek(null_key, BtreeSeekMode::Greater)));
  }

  {
    const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database_, PageNumber{102}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    const std::string overflow_key(3000, 'm');
    ExpectTextSeek(cursor, overflow_key, BtreeSeekMode::GreaterOrEqual, 42);
    ExpectTextSeek(cursor, overflow_key, BtreeSeekMode::Greater, 43);
    ExpectTextSeek(cursor, overflow_key, BtreeSeekMode::LessOrEqual, 42);
    ExpectTextSeek(cursor, overflow_key, BtreeSeekMode::Less, std::nullopt);
  }
}

TEST_F(BtreeCursorCompatibilityTest, EnforcesTreeKindsMetadataPinsAndMovedFromState) {
  {
    const auto wrong_table = TableBtreeCursor::Open(*database_, PageNumber{76});
    ASSERT_FALSE(wrong_table.has_value());
    EXPECT_EQ(ErrorCode::Corruption, wrong_table.error().code());
  }
  {
    const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
    const auto wrong_index = modern_sqlite::test::OpenIndexCursor(
        *database_, PageNumber{2}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()});
    ASSERT_FALSE(wrong_index.has_value());
    EXPECT_EQ(ErrorCode::Corruption, wrong_index.error().code());
  }
  {
    const auto zero_root = TableBtreeCursor::Open(*database_, PageNumber{0});
    ASSERT_FALSE(zero_root.has_value());
    EXPECT_EQ(ErrorCode::Misuse, zero_root.error().code());
  }
  {
    const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
    const auto zero_root = modern_sqlite::test::OpenIndexCursor(
        *database_, PageNumber{0}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()});
    ASSERT_FALSE(zero_root.has_value());
    EXPECT_EQ(ErrorCode::Misuse, zero_root.error().code());
  }
  {
    const auto empty_metadata = modern_sqlite::test::OpenIndexCursor(
        *database_, PageNumber{76}, std::span<const IndexColumnOrder>{},
        modern_sqlite::IndexKeyShape{
            .key_field_count = (std::span<const IndexColumnOrder>{}).size(),
            .all_field_count = (std::span<const IndexColumnOrder>{}).size()});
    ASSERT_FALSE(empty_metadata.has_value());
    EXPECT_EQ(ErrorCode::Misuse, empty_metadata.error().code());
  }

  TableBtreeCursor original = TakeValue(TableBtreeCursor::Open(*database_, PageNumber{2}));
  TableBtreeCursor moved = std::move(original);
  // Moved-from behavior is part of the public cursor contract.
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(original.valid());
  const auto moved_from = original.First();
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(moved_from.has_value());
  EXPECT_EQ(ErrorCode::Misuse, moved_from.error().code());
  EXPECT_TRUE(TakeValue(moved.First()));

  const Status pinned_end = pager_->EndRead();
  ASSERT_FALSE(pinned_end.has_value());
  EXPECT_EQ(ErrorCode::Busy, pinned_end.error().code());
}

TEST_F(BtreeCursorCompatibilityTest, EnforcesInvalidPositionAndSeekInputTransitions) {
  {
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database_, PageNumber{2}));
    ASSERT_TRUE(TakeValue(cursor.First()));
    EXPECT_FALSE(TakeValue(cursor.Previous()));
    EXPECT_FALSE(cursor.valid());

    const auto repeated = cursor.Previous();
    ASSERT_FALSE(repeated.has_value());
    EXPECT_EQ(ErrorCode::Misuse, repeated.error().code());
    const auto invalid_rowid = cursor.rowid();
    ASSERT_FALSE(invalid_rowid.has_value());
    EXPECT_EQ(ErrorCode::Misuse, invalid_rowid.error().code());
    EXPECT_TRUE(TakeValue(cursor.Last()));
  }

  {
    const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database_, PageNumber{76}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    ASSERT_TRUE(TakeValue(cursor.First()));
    const auto empty_key = cursor.Seek(std::span<const SqlValue>{}, BtreeSeekMode::Equal);
    ASSERT_FALSE(empty_key.has_value());
    EXPECT_EQ(ErrorCode::Misuse, empty_key.error().code());
    EXPECT_FALSE(cursor.valid());

    std::array<SqlValue, 3> long_key{
        SqlValue::Text("bin-00"),
        SqlValue::Integer(1),
        SqlValue::Integer(2),
    };
    const auto excessive_key = cursor.Seek(long_key, BtreeSeekMode::GreaterOrEqual);
    ASSERT_FALSE(excessive_key.has_value());
    EXPECT_EQ(ErrorCode::Misuse, excessive_key.error().code());
    EXPECT_FALSE(cursor.valid());
  }
}

TEST(BtreeCursor, SupportsEmptyDatabasesVirtualRootsAndSnapshotInvalidation) {
  {
    TemporaryDatabase empty(std::vector<std::byte>{});
    NativeVfs vfs;
    std::unique_ptr<BtreeDatabase> pager_database =
        TakeValue(BtreeDatabase::Open(vfs, empty.path().string()));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{1}));
    EXPECT_EQ(0U, TakeValue(cursor.CountEntries()));
    EXPECT_FALSE(TakeValue(cursor.First()));
    EXPECT_FALSE(cursor.valid());

    const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
    const auto index = modern_sqlite::test::OpenIndexCursor(
        *pager_database, PageNumber{1}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()});
    ASSERT_FALSE(index.has_value());
    EXPECT_EQ(ErrorCode::Corruption, index.error().code());
    const auto zero_index = modern_sqlite::test::OpenIndexCursor(
        *pager_database, PageNumber{0}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()});
    ASSERT_FALSE(zero_index.has_value());
    EXPECT_EQ(ErrorCode::Misuse, zero_index.error().code());

    RequireStatus(pager->EndRead());
    empty.Rewrite(ReadBytes(FixtureDatabasePath()));
    RequireStatus(pager->BeginRead());
    const auto changed = cursor.First();
    ASSERT_FALSE(changed.has_value());
    EXPECT_EQ(ErrorCode::SchemaChanged, changed.error().code());
    const auto changed_count = cursor.CountEntries();
    ASSERT_FALSE(changed_count.has_value());
    EXPECT_EQ(ErrorCode::SchemaChanged, changed_count.error().code());
    RequireStatus(pager->EndRead());
  }

  {
    const TemporaryDatabase database(MakeVirtualRootDatabase());
    NativeVfs vfs;
    std::unique_ptr<BtreeDatabase> pager_database =
        TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    {
      TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{1}));
      EXPECT_EQ(1U, TakeValue(cursor.CountEntries()));
      EXPECT_FALSE(cursor.valid());
      ASSERT_TRUE(TakeValue(cursor.First()));
      EXPECT_EQ(7, TakeValue(cursor.rowid()));
      ASSERT_TRUE(TakeValue(cursor.Seek(7, BtreeSeekMode::Equal)));
      EXPECT_EQ(7, TakeValue(cursor.rowid()));
    }
    RequireStatus(pager->EndRead());
  }
}

TEST(BtreeCursor, RevalidatesReleasedChildPinsWithoutUnpinningTheRoot) {
  const TemporaryDatabase database(MakeVirtualRootDatabase());
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::OpenWritable(vfs, database.path().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  {
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{1}));
    ASSERT_TRUE(TakeValue(cursor.First()));
    EXPECT_EQ(7, TakeValue(cursor.rowid()));
    for (const PageNumber page : {PageNumber{1}, PageNumber{2}}) {
      const auto blocked = pager->WritePage(page);
      ASSERT_FALSE(blocked.has_value());
      EXPECT_EQ(ErrorCode::Busy, blocked.error().code());
    }

    RequireStatus(cursor.ClearPosition());
    EXPECT_FALSE(cursor.valid());
    const auto blocked_root = pager->WritePage(PageNumber{1});
    ASSERT_FALSE(blocked_root.has_value());
    EXPECT_EQ(ErrorCode::Busy, blocked_root.error().code());
    {
      WritePagePin child = TakeValue(pager->WritePage(PageNumber{2}));
      TakeValue(child.mutable_bytes())[0] = std::byte{0};
    }
    const auto malformed_header = cursor.First();
    ASSERT_FALSE(malformed_header.has_value());
    EXPECT_EQ(ErrorCode::Corruption, malformed_header.error().code());
    EXPECT_FALSE(cursor.valid());
    {
      WritePagePin child = TakeValue(pager->WritePage(PageNumber{2}));
      MutableByteView bytes = TakeValue(child.mutable_bytes());
      bytes[0] = static_cast<std::byte>(BtreePageType::LeafTable);
      Write16(bytes, 8, kPageSize - 1U);
    }
    ASSERT_TRUE(TakeValue(cursor.First()));
    const auto malformed_cell = cursor.rowid();
    ASSERT_FALSE(malformed_cell.has_value());
    EXPECT_EQ(ErrorCode::Corruption, malformed_cell.error().code());
    EXPECT_TRUE(cursor.valid());
    const auto malformed_payload = cursor.payload();
    ASSERT_FALSE(malformed_payload.has_value());
    EXPECT_EQ(ErrorCode::Corruption, malformed_payload.error().code());
    EXPECT_TRUE(cursor.valid());

    TableBtreeCursor moved = std::move(cursor);
    RequireStatus(moved.ClearPosition());
    {
      WritePagePin child = TakeValue(pager->WritePage(PageNumber{2}));
      Write16(TakeValue(child.mutable_bytes()), 8, kPageSize - 4U);
    }
    ASSERT_TRUE(TakeValue(moved.First()));
    EXPECT_EQ(7, TakeValue(moved.rowid()));
    EXPECT_EQ(ByteCount{0}, TakeValue(moved.payload()).size());
    EXPECT_EQ(1U, TakeValue(moved.CountEntries()));
    EXPECT_FALSE(moved.valid());
    ASSERT_TRUE(TakeValue(moved.Last()));
    EXPECT_EQ(7, TakeValue(moved.rowid()));
    EXPECT_FALSE(TakeValue(moved.Next()));
  }
  RequireStatus(pager->Rollback());
  RequireStatus(pager->EndRead());
}

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
TEST(BtreeCursor, ReusesOneHeaderPerPinnedCurrentFrame) {
  using instrumentation::BtreeReadWorkMetric;
  using instrumentation::ProbeCollectionKind;
  using instrumentation::ProbeCounterCollection;
  using instrumentation::ScopedProbeCounterCollection;

  const TemporaryDatabase database(MakeVirtualRootDatabase());
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  ProbeCounterCollection work{ProbeCollectionKind::BtreeReadWork};
  {
    const ScopedProbeCounterCollection scope{work};
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{1}));
    ASSERT_TRUE(TakeValue(cursor.First()));
    for (std::size_t repeat = 0; repeat < 3U; ++repeat) {
      EXPECT_EQ(7, TakeValue(cursor.rowid()));
      EXPECT_EQ(ByteCount{0}, TakeValue(cursor.payload()).size());
      RequireStatus(cursor.ReadPayload(ByteOffset{0}, MutableByteView{}));
    }
    EXPECT_EQ(2U, work.Value(BtreeReadWorkMetric::PageHeaderParse));
  }
  RequireStatus(pager->EndRead());
}

TEST(BtreeCursor, ReusesCurrentCellMetadataUntilRepositioned) {
  using instrumentation::BtreeReadWorkMetric;
  using instrumentation::ProbeCollectionKind;
  using instrumentation::ProbeCounterCollection;
  using instrumentation::ScopedProbeCounterCollection;

  const TemporaryDatabase database(MakeVirtualRootDatabase());
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  {
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{1}));
    const auto check_current = [&cursor] {
      ProbeCounterCollection work{ProbeCollectionKind::BtreeReadWork};
      const ScopedProbeCounterCollection scope{work};
      for (std::size_t repeat = 0; repeat < 3U; ++repeat) {
        EXPECT_EQ(7, TakeValue(cursor.rowid()));
        EXPECT_EQ(ByteCount{0}, TakeValue(cursor.payload()).size());
        RequireStatus(cursor.ReadPayload(ByteOffset{0}, MutableByteView{}));
      }
      EXPECT_EQ(1U, work.Value(BtreeReadWorkMetric::CellDecode));
    };

    ASSERT_TRUE(TakeValue(cursor.First()));
    check_current();
    ASSERT_TRUE(TakeValue(cursor.Last()));
    check_current();
    ASSERT_TRUE(TakeValue(cursor.Seek(7, BtreeSeekMode::Equal)));
    check_current();
    EXPECT_EQ(1U, TakeValue(cursor.CountEntries()));
    EXPECT_FALSE(cursor.valid());
    ASSERT_TRUE(TakeValue(cursor.First()));
    check_current();
    EXPECT_FALSE(TakeValue(cursor.Next()));
    ASSERT_TRUE(TakeValue(cursor.First()));
    check_current();
    EXPECT_FALSE(TakeValue(cursor.Previous()));
    ASSERT_TRUE(TakeValue(cursor.Last()));
    check_current();
    RequireStatus(cursor.ClearPosition());
    ASSERT_TRUE(TakeValue(cursor.First()));
    check_current();
  }
  RequireStatus(pager->EndRead());
}
#endif

TEST(BtreeCursor, RejectsInvalidChildLinksEmptyChildrenAndExcessiveDepth) {
  const std::vector<std::byte> fixture = ReadBytes(FixtureDatabasePath());
  const BtreePageGeometry geometry = TestGeometry();
  const BtreePageView root =
      TakeValue(BtreePageView::Parse(PageAt(fixture, PageNumber{2}), PageNumber{2}, geometry));
  const std::size_t first_cell_offset = TakeValue(root.cell_offset(0)).value();
  const PageNumber original_child = TakeOptional(TakeValue(root.cell(0)).left_child(),
                                                 "table root cell is missing its left child");

  const auto expect_corruption = [](std::vector<std::byte> bytes) {
    const TemporaryDatabase database(std::move(bytes));
    NativeVfs vfs;
    std::unique_ptr<BtreeDatabase> pager_database =
        TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    {
      TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{2}));
      const auto first = cursor.First();
      ASSERT_FALSE(first.has_value());
      EXPECT_EQ(ErrorCode::Corruption, first.error().code());
      EXPECT_FALSE(cursor.valid());
      const auto count = cursor.CountEntries();
      ASSERT_FALSE(count.has_value());
      EXPECT_EQ(ErrorCode::Corruption, count.error().code());
      EXPECT_FALSE(cursor.valid());
    }
    RequireStatus(pager->EndRead());
  };

  {
    std::vector<std::byte> bytes = fixture;
    Write32(MutablePageAt(bytes, PageNumber{2}), first_cell_offset, 121);
    expect_corruption(std::move(bytes));
  }
  {
    std::vector<std::byte> bytes = fixture;
    Write32(MutablePageAt(bytes, PageNumber{2}), first_cell_offset, 76);
    expect_corruption(std::move(bytes));
  }
  {
    std::vector<std::byte> bytes = fixture;
    Write32(MutablePageAt(bytes, PageNumber{2}), first_cell_offset, 2);
    expect_corruption(std::move(bytes));
  }
  {
    std::vector<std::byte> bytes = fixture;
    const MutableByteView child = MutablePageAt(bytes, original_child);
    child[0] = static_cast<std::byte>(BtreePageType::LeafTable);
    Write16(child, 1, 0);
    Write16(child, 3, 0);
    Write16(child, 5, kPageSize);
    child[7] = std::byte{0};
    expect_corruption(std::move(bytes));
  }
}

TEST(BtreeCursor, HandlesOverflowTerminationAndUnusedFinalLinksLikeSQLite) {
  const std::vector<std::byte> fixture = ReadBytes(FixtureDatabasePath());
  const LocatedTableCell located = LocateTableCell(fixture, PageNumber{2}, 44);
  const PageNumber first_overflow = TakeOptional(
      located.cell.first_overflow_page(), "overflow test cell is missing its first overflow page");

  {
    std::vector<std::byte> bytes = fixture;
    Write32(MutablePageAt(bytes, first_overflow), 0, 0);
    const TemporaryDatabase database(std::move(bytes));
    NativeVfs vfs;
    std::unique_ptr<BtreeDatabase> pager_database =
        TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    {
      TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{2}));
      ASSERT_TRUE(TakeValue(cursor.Seek(44, BtreeSeekMode::Equal)));
      const auto copied = cursor.CopyPayload();
      ASSERT_FALSE(copied.has_value());
      EXPECT_EQ(ErrorCode::Corruption, copied.error().code());
      EXPECT_TRUE(cursor.valid());
    }
    RequireStatus(pager->EndRead());
  }

  {
    std::vector<std::byte> bytes = fixture;
    std::size_t remaining =
        located.cell.payload_size().value() - located.cell.local_payload().size();
    PageNumber page_number = first_overflow;
    while (remaining > TestGeometry().overflow_payload_capacity().value()) {
      remaining -= TestGeometry().overflow_payload_capacity().value();
      page_number = PageNumber{Read32(PageAt(bytes, page_number), 0)};
    }
    Write32(MutablePageAt(bytes, page_number), 0, 0xffffffffU);

    const TemporaryDatabase database(std::move(bytes));
    NativeVfs vfs;
    std::unique_ptr<BtreeDatabase> pager_database =
        TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    {
      TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{2}));
      ASSERT_TRUE(TakeValue(cursor.Seek(44, BtreeSeekMode::Equal)));
      const ByteBuffer copied = TakeValue(cursor.CopyPayload());
      EXPECT_EQ(located.cell.payload_size(), copied.size());
    }
    RequireStatus(pager->EndRead());
  }
}

TEST(BtreeCursor, RejectsMalformedIndexRecordsAndUnsupportedHeaderPolicy) {
  const std::vector<std::byte> fixture = ReadBytes(FixtureDatabasePath());
  const BtreePageGeometry geometry = TestGeometry();

  {
    std::vector<std::byte> bytes = fixture;
    const BtreePageView root =
        TakeValue(BtreePageView::Parse(PageAt(bytes, PageNumber{76}), PageNumber{76}, geometry));
    const MutableByteView root_bytes = MutablePageAt(bytes, PageNumber{76});
    for (std::size_t index = 0; index < root.cell_count(); ++index) {
      const BtreeCellView cell = TakeValue(root.cell(index));
      const std::size_t payload_offset = static_cast<std::size_t>(
          cell.local_payload().data() - PageAt(bytes, PageNumber{76}).data());
      root_bytes[payload_offset] = std::byte{0};
    }

    const TemporaryDatabase database(std::move(bytes));
    NativeVfs vfs;
    std::unique_ptr<BtreeDatabase> pager_database =
        TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    {
      const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
      IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
          *pager_database, PageNumber{76}, columns,
          modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                       .all_field_count = (columns).size()}));
      std::array<SqlValue, 1> key{SqlValue::Text("bin-05")};
      const auto seek = cursor.Seek(key, BtreeSeekMode::GreaterOrEqual);
      ASSERT_FALSE(seek.has_value());
      EXPECT_EQ(ErrorCode::Corruption, seek.error().code());
      EXPECT_FALSE(cursor.valid());
    }
    RequireStatus(pager->EndRead());
  }

  const auto expect_open_error = [&fixture](std::size_t offset, std::uint32_t value,
                                            ErrorCode expected) {
    std::vector<std::byte> bytes = fixture;
    Write32(bytes, offset, value);
    const TemporaryDatabase database(std::move(bytes));
    NativeVfs vfs;
    std::unique_ptr<BtreeDatabase> pager_database =
        TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
    const auto cursor = modern_sqlite::test::OpenIndexCursor(
        *pager_database, PageNumber{76}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()});
    ASSERT_FALSE(cursor.has_value());
    EXPECT_EQ(expected, cursor.error().code());
    RequireStatus(pager->EndRead());
  };
  const auto expect_open_success = [&fixture](std::size_t offset, std::uint32_t value) {
    std::vector<std::byte> bytes = fixture;
    Write32(bytes, offset, value);
    const TemporaryDatabase database(std::move(bytes));
    NativeVfs vfs;
    std::unique_ptr<BtreeDatabase> pager_database =
        TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
    {
      const auto cursor = modern_sqlite::test::OpenIndexCursor(
          *pager_database, PageNumber{76}, columns,
          modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                       .all_field_count = (columns).size()});
      EXPECT_TRUE(cursor.has_value());
    }
    RequireStatus(pager->EndRead());
  };

  expect_open_success(44, 0);
  expect_open_error(44, 5, ErrorCode::NotDatabase);
  expect_open_error(56, 2, ErrorCode::Protocol);
  expect_open_success(56, 4);
  expect_open_success(56, 5);
}

TEST(BtreeCursor, RejectsImpossibleCompletePayloadBeforeAllocation) {
  const TemporaryDatabase database(MakeImpossiblePayloadDatabase());
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  {
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{1}));
    ASSERT_TRUE(TakeValue(cursor.Seek(1, BtreeSeekMode::Equal)));
    const BtreePayloadView payload = TakeValue(cursor.payload());
    EXPECT_EQ(ByteCount{0x7fffffffU}, payload.size());
    std::array<std::byte, 1> final_byte{};
    const Status impossible_range = cursor.ReadPayload(ByteOffset{0x7ffffffeU}, final_byte);
    ASSERT_FALSE(impossible_range.has_value());
    EXPECT_EQ(ErrorCode::Corruption, impossible_range.error().code());
    EXPECT_TRUE(cursor.valid());
    const auto copied = cursor.CopyPayload();
    ASSERT_FALSE(copied.has_value());
    EXPECT_EQ(ErrorCode::Corruption, copied.error().code());
  }
  RequireStatus(pager->EndRead());
}

TEST(BtreeCursor, RequiresAnActiveTransactionAtOpen) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixtureDatabasePath().string()));

  const auto table = TableBtreeCursor::Open(*pager_database, PageNumber{2});
  ASSERT_FALSE(table.has_value());
  EXPECT_EQ(ErrorCode::Misuse, table.error().code());

  const std::vector<IndexColumnOrder> columns = BinaryIndexColumns();
  const auto index = modern_sqlite::test::OpenIndexCursor(
      *pager_database, PageNumber{76}, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()});
  ASSERT_FALSE(index.has_value());
  EXPECT_EQ(ErrorCode::Misuse, index.error().code());
}

TEST(BtreeCursor, PeekEqualLocalFastMatchesTableSeekAndFallsBackOnOverflow) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 256U);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  PageNumber table_root{};
  {
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    auto table = TakeValue(session.CreateTableBtree());
    table_root = table.root_page();
    for (std::int64_t id = 1; id <= 500; ++id) {
      if (id == 250) {
        ByteBuffer big{ByteCount{kPageSize * 2U}};
        std::ranges::fill(big.mutable_view(), std::byte{0x42});
        RequireStatus(table.Insert(id, big.view()));
      } else {
        const std::array<SqlValue, 2> row{SqlValue::Integer(id),
                                          SqlValue::Text("row_" + std::to_string(id))};
        const ByteBuffer encoded = TakeValue(EncodeRecord(row));
        RequireStatus(table.Insert(id, encoded.view()));
      }
    }
  }
  RequireStatus(pager.Commit());
  RequireStatus(pager.EndRead());

  RequireStatus(pager.BeginRead());
  {
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database, table_root));
    // Warm all pages into the pager cache via full scan.
    ASSERT_TRUE(TakeValue(cursor.First()));
    while (TakeValue(cursor.Next())) {
    }
    ASSERT_TRUE(TakeValue(cursor.Seek(1, BtreeSeekMode::Equal)));
    const ByteBuffer expected_1 = TakeValue(cursor.CopyPayload());
    ASSERT_TRUE(TakeValue(cursor.Seek(400, BtreeSeekMode::Equal)));
    const ByteBuffer expected_400 = TakeValue(cursor.CopyPayload());
    RequireStatus(cursor.ClearPosition());

    BtreeSeekLocalResult peek{};
    ASSERT_TRUE(cursor.TryPeekEqualLocalFast(1, peek));
    EXPECT_TRUE(peek.found);
    EXPECT_TRUE(peek.has_local);
    EXPECT_EQ(1, peek.rowid);
    EXPECT_TRUE(std::ranges::equal(expected_1.view(), peek.local_payload));
    EXPECT_FALSE(cursor.valid());  // Zero-pin peek must not mutate cursor state.

    ASSERT_TRUE(cursor.TryPeekEqualLocalFast(400, peek));
    EXPECT_TRUE(peek.found);
    EXPECT_TRUE(peek.has_local);
    EXPECT_EQ(400, peek.rowid);
    EXPECT_TRUE(std::ranges::equal(expected_400.view(), peek.local_payload));

    ASSERT_TRUE(cursor.TryPeekEqualLocalFast(999999, peek));
    EXPECT_FALSE(peek.found);

    // Overflow row (rowid 250) must return false so caller falls back to full pinning seek.
    EXPECT_FALSE(cursor.TryPeekEqualLocalFast(250, peek));
  }
  RequireStatus(pager.EndRead());

  // Verify TryReopenFast refuses to reuse metadata across a different Pager instance even when
  // page_size and data_version match.
  test::WritePagerFixedVfs vfs2{false};
  std::unique_ptr<BtreeDatabase> database2 = test::OpenWriteDatabase<BtreeDatabase>(vfs2, 256U);
  Pager& pager2 = database2->pager();
  RequireStatus(pager2.BeginRead());
  RequireStatus(pager2.BeginWrite());
  PageNumber table_root2{};
  {
    auto session2 = TakeValue(BtreeWriteSession::Open(*database2));
    RequireStatus(session2.InitializeDatabase());
    auto table2 = TakeValue(session2.CreateTableBtree());
    table_root2 = table2.root_page();
    const std::array<SqlValue, 1> row{SqlValue::Integer(42)};
    RequireStatus(table2.Insert(1, TakeValue(EncodeRecord(row)).view()));
  }
  RequireStatus(pager2.Commit());
  RequireStatus(pager2.EndRead());

  RequireStatus(pager.BeginRead());
  RequireStatus(pager2.BeginRead());
  {
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database, table_root));
    ASSERT_TRUE(TakeValue(cursor.Seek(1, BtreeSeekMode::Equal)));
    cursor.Close();
    EXPECT_FALSE(cursor.TryReopenFast(*database2, table_root2));
    RequireStatus(cursor.Reopen(*database2, table_root2));
    ASSERT_TRUE(TakeValue(cursor.Seek(1, BtreeSeekMode::Equal)));
    EXPECT_EQ(1, TakeValue(cursor.rowid()));
  }
  RequireStatus(pager2.EndRead());
  RequireStatus(pager.EndRead());

  // Verify fallback to Seek() after a cache-miss TrySeekEqualLocalFast clears resume_* flags so
  // subsequent SeekWithLocal() calls do not inherit stale partial-descent state.
  {
    test::WritePagerFixedVfs small_vfs{false};
    small_vfs.LoadDatabase(vfs.database_bytes());
    std::unique_ptr<BtreeDatabase> small_db = test::OpenWriteDatabase<BtreeDatabase>(small_vfs, 4U);
    Pager& small_pager = small_db->pager();
    RequireStatus(small_pager.BeginRead());
    {
      TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*small_db, table_root));
      BtreeSeekLocalResult fast{};
      // Cold cache: child leaf is not cached yet, so TrySeekEqualLocalFast fails mid-descent.
      EXPECT_FALSE(cursor.TrySeekEqualLocalFast(400, fast));
      // Standard Seek() must clear resume_* flags cleanly.
      ASSERT_TRUE(TakeValue(cursor.Seek(1, BtreeSeekMode::Equal)));
      EXPECT_EQ(1, TakeValue(cursor.rowid()));
      // A subsequent SeekWithLocal() must seek rowid 300 accurately (not reuse stale state).
      const auto res = TakeValue(cursor.SeekWithLocal(300, BtreeSeekMode::Equal));
      EXPECT_TRUE(res.found);
      EXPECT_EQ(300, res.rowid);
    }
    RequireStatus(small_pager.EndRead());
  }
}

TEST(BtreeCursor, IndexInt64LeLocalFastMatchesStandardSeekOnThreeColumnIndexes) {
  for (const bool desc : {false, true}) {
    SCOPED_TRACE(desc ? "DESC" : "ASC");
    test::WritePagerFixedVfs vfs{false};
    std::unique_ptr<BtreeDatabase> database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 256U);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    PageNumber idx_root{};
    const std::array<IndexColumnOrder, 3> columns{
        IndexColumnOrder{BinaryCollation(),
                         desc ? IndexSortDirection::Descending : IndexSortDirection::Ascending},
        IndexColumnOrder{BinaryCollation()},
        IndexColumnOrder{BinaryCollation()},
    };
    {
      auto session = TakeValue(BtreeWriteSession::Open(*database));
      RequireStatus(session.InitializeDatabase());
      const auto info = TakeValue(IndexComparisonInfo::CopyOf(columns));
      auto index = TakeValue(session.CreateIndexBtree(info));
      idx_root = index.root_page();
      // Insert enough 3-column integer keys (hdr_size == 4) to create a multi-level index tree.
      for (std::int64_t k = 10; k <= 1000; k += 5) {
        for (std::int64_t sub = 1; sub <= 3; ++sub) {
          const std::array<SqlValue, 3> row{SqlValue::Integer(k), SqlValue::Integer(sub * 10),
                                            SqlValue::Integer(k * 10 + sub)};
          const ByteBuffer encoded = TakeValue(EncodeRecord(row));
          ASSERT_TRUE(TakeValue(index.InsertIfAbsentEncoded(encoded.view())));
        }
      }
    }
    RequireStatus(pager.Commit());
    RequireStatus(pager.EndRead());

    RequireStatus(pager.BeginRead());
    {
      IndexBtreeCursor fast_cur = TakeValue(modern_sqlite::test::OpenIndexCursor(
          *database, idx_root, columns,
          modern_sqlite::IndexKeyShape{.key_field_count = 3U, .all_field_count = 3U}));
      IndexBtreeCursor ref_cur = TakeValue(modern_sqlite::test::OpenIndexCursor(
          *database, idx_root, columns,
          modern_sqlite::IndexKeyShape{.key_field_count = 3U, .all_field_count = 3U}));

      // Warm all index pages in pager cache.
      ASSERT_TRUE(TakeValue(ref_cur.First()));
      while (TakeValue(ref_cur.Next())) {
      }

      for (const std::int64_t probe : {5, 10, 12, 250, 253, 500, 998, 1000, 1500}) {
        SCOPED_TRACE(probe);
        const std::array<SqlValue, 1> key{SqlValue::Integer(probe)};
        const bool ref_found = TakeValue(ref_cur.Seek(key, BtreeSeekMode::LessOrEqual));
        BtreeSeekLocalResult fast_res{};
        const bool fast_ok = fast_cur.TrySeekInt64LeLocalFast(probe, fast_res);
        if (fast_ok) {
          ASSERT_EQ(ref_found, fast_res.found);
          if (ref_found) {
            ASSERT_TRUE(fast_res.has_local);
            const ByteBuffer ref_payload = TakeValue(ref_cur.CopyPayload());
            EXPECT_TRUE(std::ranges::equal(ref_payload.view(), fast_res.local_payload));
          }
        } else {
          // Fallback must leave cursor reusable for standard Seek.
          const bool fb_found = TakeValue(fast_cur.Seek(key, BtreeSeekMode::LessOrEqual));
          EXPECT_EQ(ref_found, fb_found);
          if (ref_found) {
            EXPECT_TRUE(std::ranges::equal(TakeValue(ref_cur.CopyPayload()).view(),
                                           TakeValue(fast_cur.CopyPayload()).view()));
          }
        }
      }
    }
    RequireStatus(pager.EndRead());
  }
}

TEST(BtreeCursor, TryPreviousLeafLocalMatchesPreviousAcrossMultiLeafBoundariesAndOverflow) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 256U);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  PageNumber table_root{};
  PageNumber index_root{};
  const std::array<IndexColumnOrder, 2> columns{IndexColumnOrder{BinaryCollation()},
                                                IndexColumnOrder{BinaryCollation()}};
  const IndexComparisonInfo idx_info = TakeValue(IndexComparisonInfo::CopyOf(columns));
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    TableBtreeWriter table = TakeValue(session.CreateTableBtree());
    table_root = table.root_page();
    IndexBtreeWriter index = TakeValue(session.CreateIndexBtree(idx_info));
    index_root = index.root_page();
    for (std::int64_t i = 1; i <= 400; ++i) {
      // Mix normal inline payloads with periodic overflow payloads (> 4KB) so both fast leaf
      // stepping and overflow fallback are exercised on multi-leaf trees.
      const std::string text =
          (i % 97 == 0) ? std::string(5000U, 'x') : ("val_" + std::to_string(i));
      const std::array row{SqlValue::Integer(i), SqlValue::Text(text)};
      const ByteBuffer encoded = TakeValue(EncodeRecord(row));
      RequireStatus(table.Insert(i, encoded.view()));

      const std::array ikey{SqlValue::Integer(i), SqlValue::Integer(i * 3)};
      const ByteBuffer encoded_key = TakeValue(EncodeRecord(ikey));
      ASSERT_TRUE(TakeValue(index.InsertIfAbsentEncoded(encoded_key.view())));
    }
  }
  RequireStatus(pager.Commit());
  RequireStatus(pager.EndRead());

  RequireStatus(pager.BeginRead());
  {
    TableBtreeCursor tfast = TakeValue(TableBtreeCursor::Open(*database, table_root));
    TableBtreeCursor tref = TakeValue(TableBtreeCursor::Open(*database, table_root));
    ASSERT_TRUE(TakeValue(tfast.Last()));
    ASSERT_TRUE(TakeValue(tref.Last()));
    std::size_t fast_hits = 0U;
    std::size_t fallbacks = 0U;
    std::size_t seen = 1U;
    while (true) {
      const bool ref_prev = TakeValue(tref.Previous());
      ByteView local{};
      std::int64_t rid = 0;
      if (tfast.TryPreviousLeafLocal(local, &rid)) {
        ASSERT_TRUE(ref_prev);
        EXPECT_EQ(TakeValue(tref.rowid()), rid);
        EXPECT_TRUE(std::ranges::equal(TakeValue(tref.CopyPayload()).view(), local));
        ++fast_hits;
      } else {
        const bool fb_prev = TakeValue(tfast.Previous());
        ASSERT_EQ(ref_prev, fb_prev);
        if (!fb_prev) {
          break;
        }
        EXPECT_EQ(TakeValue(tref.rowid()), TakeValue(tfast.rowid()));
        EXPECT_TRUE(std::ranges::equal(TakeValue(tref.CopyPayload()).view(),
                                       TakeValue(tfast.CopyPayload()).view()));
        ++fallbacks;
      }
      ++seen;
    }
    EXPECT_EQ(400U, seen);
    EXPECT_GT(fast_hits, 350U);
    EXPECT_GT(fallbacks, 4U);  // Leaf boundaries + overflow rows must fall back cleanly.

    IndexBtreeCursor ifast = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database, index_root, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = 2U, .all_field_count = 2U}));
    IndexBtreeCursor iref = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database, index_root, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = 2U, .all_field_count = 2U}));
    ASSERT_TRUE(TakeValue(ifast.Last()));
    ASSERT_TRUE(TakeValue(iref.Last()));
    std::size_t idx_fast_hits = 0U;
    std::size_t idx_fallbacks = 0U;
    std::size_t idx_seen = 1U;
    while (true) {
      const bool ref_prev = TakeValue(iref.Previous());
      ByteView local{};
      if (ifast.TryPreviousLeafLocal(local)) {
        ASSERT_TRUE(ref_prev);
        EXPECT_TRUE(std::ranges::equal(TakeValue(iref.CopyPayload()).view(), local));
        ++idx_fast_hits;
      } else {
        const bool fb_prev = TakeValue(ifast.Previous());
        ASSERT_EQ(ref_prev, fb_prev);
        if (!fb_prev) {
          break;
        }
        EXPECT_TRUE(std::ranges::equal(TakeValue(iref.CopyPayload()).view(),
                                       TakeValue(ifast.CopyPayload()).view()));
        ++idx_fallbacks;
      }
      ++idx_seen;
    }
    EXPECT_EQ(400U, idx_seen);
    EXPECT_GT(idx_fast_hits, 350U);
    EXPECT_GT(idx_fallbacks, 0U);
  }
  RequireStatus(pager.EndRead());
}

}  // namespace
}  // namespace modern_sqlite
