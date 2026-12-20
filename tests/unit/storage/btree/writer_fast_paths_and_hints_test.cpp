#include "tests/unit/storage/btree/writer_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace btree_writer_test_support;

TEST(BtreeWriterCrash, EveryQuickBalanceCutRecoversOldOrCommittedRows) {
  const CrashFixture fixture = MakeCrashFixture(6U);
  auto committed = fixture.rows;
  committed.push_back(CrashFixture::Row{
      .rowid = 7,
      .payload_size = 380U,
      .fill = std::byte{0x07},
  });
  VerifyCrashCuts(fixture, CrashOperation::AppendSeven, committed);
}

TEST(BtreeWriterCrash, EveryDeleteCutRecoversOldOrCommittedRows) {
  const CrashFixture fixture = MakeCrashFixture(2U);
  VerifyCrashCuts(fixture, CrashOperation::Delete, {fixture.rows.front()});
}

TEST(BtreeWriterCrash, EveryClearCutRecoversOldOrCommittedRows) {
  const CrashFixture fixture = MakeCrashFixture(3U);
  VerifyCrashCuts(fixture, CrashOperation::Clear, {});
}

TEST(BtreeWriterModel, MixedTableAndIndexOperationsMatchReferenceContainers) {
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
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
      session, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  std::map<std::int64_t, std::byte> table_model;
  std::set<std::int64_t> index_model;

  for (std::size_t step = 0U; step < 300U; ++step) {
    const std::int64_t key = static_cast<std::int64_t>((step * 37U) % 97U) + 1;
    const auto value = static_cast<std::byte>(step & 0xffU);
    const std::array payload{value, value, value, value, value, value, value, value};
    switch (step % 4U) {
      case 0U:
        RequireStatus(table.Insert(key, payload, BtreeInsertMode::Replace));
        table_model.insert_or_assign(key, value);
        break;
      case 1U: {
        const auto inserted = table.Insert(key, payload, BtreeInsertMode::InsertOnly);
        const bool exists = table_model.contains(key);
        EXPECT_EQ(!exists, inserted.has_value());
        if (exists) {
          EXPECT_EQ(ErrorCode::Constraint, inserted.error().code());
        } else {
          table_model.emplace(key, value);
        }
        break;
      }
      case 2U:
        EXPECT_EQ(table_model.erase(key) != 0U, TakeValue(table.Delete(key)));
        break;
      case 3U:
        RequireStatus(table.Insert(key, payload, BtreeInsertMode::Replace));
        table_model.insert_or_assign(key, value);
        break;
      default:
        throw std::runtime_error("mixed table model selected an invalid operation");
    }

    std::array<SqlValue, 1> index_key{SqlValue::Integer(key)};
    if (step % 3U == 0U) {
      const auto inserted = index.Insert(index_key);
      const bool exists = index_model.contains(key);
      EXPECT_EQ(!exists, inserted.has_value());
      if (exists) {
        EXPECT_EQ(ErrorCode::Constraint, inserted.error().code());
      } else {
        index_model.insert(key);
      }
    } else if (step % 3U == 1U) {
      EXPECT_EQ(index_model.erase(key) != 0U, TakeValue(index.Delete(index_key)));
    }
  }

  {
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, table.root_page()));
    auto expected = table_model.begin();
    bool has_row = TakeValue(cursor.First());
    while (has_row) {
      ASSERT_NE(table_model.end(), expected);
      EXPECT_EQ(expected->first, TakeValue(cursor.rowid()));
      const ByteBuffer payload = TakeValue(cursor.CopyPayload());
      ASSERT_EQ(ByteCount{8}, payload.size());
      EXPECT_TRUE(std::ranges::all_of(
          payload.view(), [value = expected->second](std::byte byte) { return byte == value; }));
      ++expected;
      has_row = TakeValue(cursor.Next());
    }
    EXPECT_EQ(table_model.end(), expected);
  }
  {
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *pager_database, index.root_page(), columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    auto expected = index_model.begin();
    bool has_row = TakeValue(cursor.First());
    while (has_row) {
      ASSERT_NE(index_model.end(), expected);
      const ByteBuffer payload = TakeValue(cursor.CopyPayload());
      const RecordView record = TakeValue(RecordView::Parse(payload.view()));
      const RecordFieldView field = TakeValue(record.field(0U));
      EXPECT_EQ(*expected, field.integer_value().value_or(0));
      ++expected;
      has_row = TakeValue(cursor.Next());
    }
    EXPECT_EQ(index_model.end(), expected);
  }

  EXPECT_EQ(73U, table_model.size());
  EXPECT_EQ(32U, index_model.size());
  EXPECT_EQ(table_model.size(), TakeValue(table.Clear()));
  EXPECT_EQ(index_model.size(), TakeValue(index.Clear()));
  RequireStatus(pager->Rollback());
}

TEST(BtreeWriter, ZeroPinTableAndIndexFastPathsPreserveIntegrityAcrossFreeblocksAndRootCache) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 256U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());

  // Open >8 distinct index roots to exercise 8-slot root cache eviction + lookup.
  const std::array cols{IndexColumnOrder{BinaryCollation()}, IndexColumnOrder{BinaryCollation()}};
  const IndexComparisonInfo info = TakeValue(IndexComparisonInfo::CopyOf(cols));
  std::vector<PageNumber> extra_roots;
  for (int i = 0; i < 10; ++i) {
    auto created = TakeValue(session.CreateIndexBtree(info));
    extra_roots.push_back(created.root_page());
  }
  for (PageNumber root : extra_roots) {
    std::optional<IndexBtreeWriter> fast_opened;
    ASSERT_TRUE(session.TryOpenIndexBtreeFast(root, info, fast_opened));
    ASSERT_TRUE(fast_opened.has_value());
    EXPECT_EQ(root, fast_opened->root_page());
  }

  // Table zero-pin Contains / variable-size Update (shrink 1..3B, shrink >=4B, grow) / Delete.
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());
  for (std::int64_t r = 1; r <= 60; ++r) {
    const ByteBuffer rec =
        TakeValue(EncodeRecord(std::array{SqlValue::Integer(r), SqlValue::Text("payload_12345")}));
    RequireStatus(table.Insert(r, rec.view()));
  }
  bool exists = false;
  ASSERT_TRUE(table.TryContainsRowIdFast(30, exists));
  EXPECT_TRUE(exists);
  ASSERT_TRUE(table.TryContainsRowIdFast(999, exists));
  EXPECT_FALSE(exists);

  // Shrink by 2 bytes (fragment absorption), shrink by 10 bytes (tail freeblock), grow within the
  // coalesced freed block on the full 512B leaf, then grow beyond page capacity (fallback + split).
  const ByteBuffer rec_shrink2 =
      TakeValue(EncodeRecord(std::array{SqlValue::Integer(10), SqlValue::Text("payload_123")}));
  EXPECT_TRUE(table.TryUpdateExistingInPlaceFast(10, rec_shrink2.view()));
  const ByteBuffer rec_shrink10 =
      TakeValue(EncodeRecord(std::array{SqlValue::Integer(11), SqlValue::Text("pay")}));
  EXPECT_TRUE(table.TryUpdateExistingInPlaceFast(11, rec_shrink10.view()));
  const ByteBuffer rec_regrow_in_block =
      TakeValue(EncodeRecord(std::array{SqlValue::Integer(11), SqlValue::Text("payload_1")}));
  EXPECT_TRUE(table.TryUpdateExistingInPlaceFast(11, rec_regrow_in_block.view()));
  const ByteBuffer rec_grow_split = TakeValue(
      EncodeRecord(std::array{SqlValue::Integer(11), SqlValue::Text("payload_grown_longer_text")}));
  EXPECT_FALSE(table.TryUpdateExistingInPlaceFast(11, rec_grow_split.view()));
  EXPECT_TRUE(TakeValue(table.UpdateExisting(11, rec_grow_split.view())));
  const ByteBuffer rec_grow_gap = TakeValue(
      EncodeRecord(std::array{SqlValue::Integer(55), SqlValue::Text("payload_grown_in_gap")}));
  EXPECT_TRUE(table.TryUpdateExistingInPlaceFast(55, rec_grow_gap.view()));

  bool deleted = false;
  EXPECT_TRUE(table.TryDeleteFast(12, deleted));
  EXPECT_TRUE(deleted);
  EXPECT_TRUE(table.TryDeleteFast(12, deleted));
  EXPECT_FALSE(deleted);

  // Index zero-pin Insert, unique conflict check, FindPrefixRowId, Delete, and freeblock reuse.
  IndexBtreeWriter index = TakeValue(session.CreateIndexBtree(info));
  for (std::int64_t i = 1; i <= 400; ++i) {
    const std::string key = "tag_" + std::to_string(i);
    const std::array vals{SqlValue::Text(key), SqlValue::Integer(i)};
    const auto st = index.TryInsertFast(vals, 1U);
    if (st == IndexBtreeWriter::FastMutationStatus::Fallback) {
      RequireStatus(index.Insert(vals));
    } else {
      EXPECT_EQ(IndexBtreeWriter::FastMutationStatus::Done, st);
    }
  }
  // Duplicate unique prefix on interior slot must report Duplicate without inserting.
  const std::array dup{SqlValue::Text("tag_200"), SqlValue::Integer(9999)};
  const auto dup_st = index.TryInsertFast(dup, 1U);
  EXPECT_TRUE(dup_st == IndexBtreeWriter::FastMutationStatus::Duplicate ||
              dup_st == IndexBtreeWriter::FastMutationStatus::Fallback);
  std::optional<std::int64_t> prefix_rid;
  ASSERT_TRUE(index.TryFindPrefixRowIdFast(std::array{SqlValue::Text("tag_200")}, prefix_rid));
  EXPECT_EQ(std::optional<std::int64_t>{200}, prefix_rid);

  // Delete 150 entries to create freeblocks and reinsert to exercise PlanLeafAllocateSpace reuse.
  for (std::int64_t i = 50; i < 200; ++i) {
    const std::array vals{SqlValue::Text("tag_" + std::to_string(i)), SqlValue::Integer(i)};
    const auto dst = index.TryDeleteFast(vals);
    if (dst == IndexBtreeWriter::FastMutationStatus::Fallback) {
      EXPECT_TRUE(TakeValue(index.Delete(vals)));
    } else {
      EXPECT_EQ(IndexBtreeWriter::FastMutationStatus::Done, dst);
    }
  }
  for (std::int64_t i = 50; i < 200; ++i) {
    const std::array vals{SqlValue::Text("tag_" + std::to_string(i)), SqlValue::Integer(i + 1000)};
    const auto ist = index.TryInsertFast(vals, 1U);
    if (ist == IndexBtreeWriter::FastMutationStatus::Fallback) {
      RequireStatus(index.Insert(vals));
    } else {
      EXPECT_EQ(IndexBtreeWriter::FastMutationStatus::Done, ist);
    }
  }
  ASSERT_TRUE(index.TryFindPrefixRowIdFast(std::array{SqlValue::Text("tag_100")}, prefix_rid));
  EXPECT_EQ(std::optional<std::int64_t>{1100}, prefix_rid);

  // Delete all entries from a single-page root index to verify root emptying fast path.
  IndexBtreeWriter small_idx = TakeValue(session.CreateIndexBtree(info));
  RequireStatus(small_idx.Insert(std::array{SqlValue::Text("only"), SqlValue::Integer(1)}));
  EXPECT_EQ(IndexBtreeWriter::FastMutationStatus::Done,
            small_idx.TryDeleteFast(std::array{SqlValue::Text("only"), SqlValue::Integer(1)}));
  EXPECT_EQ(IndexBtreeWriter::FastMutationStatus::NotFound,
            small_idx.TryDeleteFast(std::array{SqlValue::Text("only"), SqlValue::Integer(1)}));

  // Non-default NULL placement (ASC NULLS LAST) must never misorder NULL vs Text keys.
  const std::array custom_null_cols{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  const IndexComparisonInfo custom_null_info =
      TakeValue(IndexComparisonInfo::CopyOf(custom_null_cols));
  IndexBtreeWriter custom_null_idx = TakeValue(session.CreateIndexBtree(custom_null_info));
  RequireStatus(custom_null_idx.Insert(std::array{SqlValue::Text("alpha"), SqlValue::Integer(1)}));
  RequireStatus(custom_null_idx.Insert(std::array{SqlValue{}, SqlValue::Integer(2)}));
  RequireStatus(custom_null_idx.Insert(std::array{SqlValue::Text("zeta"), SqlValue::Integer(3)}));
  EXPECT_EQ(std::optional<std::int64_t>{3},
            TakeValue(custom_null_idx.FindPrefixRowId(std::array{SqlValue::Text("zeta")})));
  EXPECT_TRUE(
      TakeValue(custom_null_idx.Delete(std::array{SqlValue::Text("zeta"), SqlValue::Integer(3)})));
  EXPECT_EQ(std::optional<std::int64_t>{2},
            TakeValue(custom_null_idx.FindPrefixRowId(std::array{SqlValue{}})));
  EXPECT_EQ(
      IndexBtreeWriter::FastMutationStatus::Fallback,
      custom_null_idx.TryInsertFast(std::array{SqlValue::Text("bad"), SqlValue::Integer(9)}, 99U));

  RequireStatus(pager.Commit());
  RequireStatus(pager.EndRead());
}

TEST(BtreeWriter, MutationCursorSeekFastReplaceDeleteAndPeekHintPreserveIntegrity) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 256U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());

  // Populate multi-page table so Seek / TryNextLocalFast / TryReplaceCurrentFast /
  // TryDeleteAndNextFast cross leaf boundaries and exercise both fast and slow paths.
  for (std::int64_t id = 1; id <= 400; ++id) {
    const std::string payload = "row_" + std::to_string(id) + "_payload_data_padding";
    RequireStatus(table.Insert(id, AsBytes(payload)));
  }

  // Verify TryContainsTableRowIdFast leaf hint + TryPeekTableRowFast O(1) hint hit & miss.
  bool found = false;
  TableLeafHint hint{};
  ASSERT_TRUE(session.TryContainsTableRowIdFast(table.root_page(), 75, found, &hint));
  EXPECT_TRUE(found);
  EXPECT_NE(0U, hint.leaf_page.value());
  ByteView peeked{};
  TableLeafHint peek_hint{};
  ASSERT_TRUE(session.TryPeekTableRowFast(table.root_page(), 75, hint, found, peeked, &peek_hint));
  EXPECT_TRUE(found);
  EXPECT_EQ("row_75_payload_data_padding",
            std::string_view(reinterpret_cast<const char*>(peeked.data()), peeked.size()));
  ASSERT_TRUE(session.TryPeekTableRowFast(table.root_page(), 9999, std::nullopt, found, peeked));
  EXPECT_FALSE(found);

  // Exercise TableBtreeMutationCursor::Seek across all five BtreeSeekMode values.
  {
    TableBtreeMutationCursor cursor = TakeValue(table.OpenMutationCursor());
    EXPECT_TRUE(TakeValue(cursor.Seek(50, BtreeSeekMode::Equal)));
    EXPECT_EQ(50, TakeValue(cursor.rowid()));
    EXPECT_FALSE(TakeValue(cursor.Seek(450, BtreeSeekMode::Equal)));
    EXPECT_TRUE(TakeValue(cursor.Seek(50, BtreeSeekMode::Greater)));
    EXPECT_EQ(51, TakeValue(cursor.rowid()));
    EXPECT_TRUE(TakeValue(cursor.Seek(50, BtreeSeekMode::GreaterOrEqual)));
    EXPECT_EQ(50, TakeValue(cursor.rowid()));
    EXPECT_TRUE(TakeValue(cursor.Seek(50, BtreeSeekMode::Less)));
    EXPECT_EQ(49, TakeValue(cursor.rowid()));
    EXPECT_TRUE(TakeValue(cursor.Seek(50, BtreeSeekMode::LessOrEqual)));
    EXPECT_EQ(50, TakeValue(cursor.rowid()));
    EXPECT_FALSE(TakeValue(cursor.Seek(1, BtreeSeekMode::Less)));
    EXPECT_FALSE(TakeValue(cursor.Seek(400, BtreeSeekMode::Greater)));

    // Exercise fast local borrow, fast next, and fast same-size / shrinking / growing replace.
    ASSERT_TRUE(TakeValue(cursor.Seek(20, BtreeSeekMode::GreaterOrEqual)));
    std::int64_t replaced_count = 0;
    while (true) {
      ByteView local{};
      std::int64_t rid = 0;
      if (!cursor.TryBorrowLocalPayload(local, &rid)) {
        rid = TakeValue(cursor.rowid());
      }
      if (rid > 220) {
        break;
      }
      std::string updated;
      if (rid % 3 == 0) {
        updated = "upd_" + std::to_string(rid) + "_payload_data_padding";  // same-size
      } else if (rid % 3 == 1) {
        updated = "s_" + std::to_string(rid);  // shrinking (> 4 bytes)
      } else {
        updated = "grow_" + std::to_string(rid) + "_payload_extended_bytes_extra";  // growing
      }
      if (!cursor.TryReplaceCurrentFast(AsBytes(updated))) {
        RequireStatus(cursor.ReplaceCurrent(AsBytes(updated)));
      }
      ++replaced_count;
      bool has_next = false;
      if (!cursor.TryNextLocalFast(has_next, local, rid)) {
        has_next = TakeValue(cursor.Next());
      }
      if (!has_next) {
        break;
      }
    }
    EXPECT_EQ(201, replaced_count);

    // Exercise TryDeleteAndNextFast across leaf boundaries & underflow merges (delete id > 200).
    ASSERT_TRUE(TakeValue(cursor.Seek(200, BtreeSeekMode::Greater)));
    std::int64_t deleted_count = 0;
    while (true) {
      bool has_next = false;
      if (!cursor.TryDeleteAndNextFast(has_next)) {
        has_next = TakeValue(cursor.DeleteAndNext());
      }
      ++deleted_count;
      if (!has_next) {
        break;
      }
    }
    EXPECT_EQ(200, deleted_count);
  }

  // Verify exact surviving rows [1..200] and their updated payloads.
  {
    TableBtreeCursor verify = TakeValue(TableBtreeCursor::Open(*database, table.root_page()));
    std::int64_t expected_id = 1;
    for (bool ok = TakeValue(verify.First()); ok; ok = TakeValue(verify.Next()), ++expected_id) {
      EXPECT_EQ(expected_id, TakeValue(verify.rowid()));
      const ByteBuffer got = TakeValue(verify.CopyPayload());
      const std::string_view sv(reinterpret_cast<const char*>(got.view().data()),
                                got.view().size());
      if (expected_id < 20) {
        EXPECT_EQ("row_" + std::to_string(expected_id) + "_payload_data_padding", sv);
      } else if (expected_id % 3 == 0) {
        EXPECT_EQ("upd_" + std::to_string(expected_id) + "_payload_data_padding", sv);
      } else if (expected_id % 3 == 1) {
        EXPECT_EQ("s_" + std::to_string(expected_id), sv);
      } else {
        EXPECT_EQ("grow_" + std::to_string(expected_id) + "_payload_extended_bytes_extra", sv);
      }
    }
    EXPECT_EQ(201, expected_id);
  }

  RequireStatus(pager.Commit());
  RequireStatus(pager.EndRead());
}

TEST(BtreeWriter, MutationCursorDeleteEmptyingRootInvalidatesMaxRowIdHint) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  auto opened = BtreeDatabase::OpenWritable(vfs, test::kWritePagerInputPath,
                                            WritablePagerOptions{
                                                .pager =
                                                    PagerOptions{
                                                        .empty_database_page_size = ByteCount{4096},
                                                        .cache_capacity_pages = 64U,
                                                    },
                                                .journal =
                                                    RollbackJournalOptions{
                                                        .legacy_page_size = ByteCount{4096},
                                                    },
                                            });
  ASSERT_TRUE(opened.has_value());
  auto database = std::move(*opened);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());
  const PageNumber root_page = table.root_page();
  RequireStatus(table.Insert(42, AsBytes("first")));
  RequireStatus(pager.Commit());
  RequireStatus(pager.BeginWrite());
  session = TakeValue(BtreeWriteSession::Open(*database));
  table = TakeValue(session.OpenTableBtree(root_page));
  EXPECT_EQ(std::optional<std::int64_t>{42}, TakeValue(table.MaxRowId()));

  {
    TableBtreeMutationCursor cursor = TakeValue(table.OpenMutationCursor());
    // Interleaved Insert journals the root leaf and re-populates rightmost_leaf hint to 43
    // while the mutation cursor is live.
    RequireStatus(table.Insert(43, AsBytes("second")));
    EXPECT_EQ(std::optional<std::int64_t>{43}, TakeValue(table.MaxRowId()));

    // Delete the rightmost row (43) via DeleteAndNext: must invalidate the stale 43 hint
    // and clear cursor's multiple_ flag now that no other cursor is open on root_page.
    ASSERT_TRUE(TakeValue(cursor.Seek(43, BtreeSeekMode::Equal)));
    EXPECT_FALSE(TakeValue(cursor.DeleteAndNext()));
    EXPECT_EQ(std::optional<std::int64_t>{42}, TakeValue(table.MaxRowId()));

    // Fast delete emptying the single-row root leaf must succeed on the fast path and
    // leave MaxRowId() empty.
    ASSERT_TRUE(TakeValue(cursor.Seek(42, BtreeSeekMode::Equal)));
    bool has_next = true;
    ASSERT_TRUE(cursor.TryDeleteAndNextFast(has_next));
    EXPECT_FALSE(has_next);
    EXPECT_EQ(std::nullopt, TakeValue(table.MaxRowId()));
  }

  RequireStatus(pager.Commit());
  RequireStatus(pager.EndRead());
}

TEST(BtreeWriter, Int64LeafFenceKeyInterpolationHandlesAscDescDuplicatesBoundariesAndSplits) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 256U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());

  for (const IndexSortDirection dir0 :
       {IndexSortDirection::Ascending, IndexSortDirection::Descending}) {
    const std::array cols{
        IndexColumnOrder{BinaryCollation(), dir0,
                         dir0 == IndexSortDirection::Descending ? IndexNullPlacement::Last
                                                                : IndexNullPlacement::First},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
    };
    const IndexComparisonInfo info = TakeValue(IndexComparisonInfo::CopyOf(cols));
    IndexBtreeWriter index = TakeValue(session.CreateIndexBtree(info));
    std::vector<std::pair<std::int64_t, std::int64_t>> expected;

    const auto insert_pair = [&](std::int64_t k0, std::int64_t k1) {
      const std::array vals{SqlValue::Integer(k0), SqlValue::Integer(k1)};
      const auto st = index.TryInsertFast(vals, std::nullopt);
      if (st == IndexBtreeWriter::FastMutationStatus::Fallback) {
        RequireStatus(index.Insert(vals));
      } else {
        EXPECT_EQ(IndexBtreeWriter::FastMutationStatus::Done, st);
      }
      expected.emplace_back(k0, k1);
    };

    // Uniformly spread keys across multiple leaf pages (triggers lazy BalanceNonroot splits).
    for (std::int64_t i = 1; i <= 500; ++i) {
      insert_pair((i * 37) % 1000, i);
    }
    // Extreme boundary inserts (< k_first and > k_last) updating leaf fence keys in-place.
    insert_pair(-100000, 1001);
    insert_pair(100000, 1002);
    // Heavy duplicate cluster exercising span == 0 fallback to binary search on second column.
    for (std::int64_t d = 1; d <= 120; ++d) {
      insert_pair(500, 2000 + d);
    }
    // Delete both interior and boundary entries (testing fence-key preserve & clear).
    for (const auto& victim : std::array<std::pair<std::int64_t, std::int64_t>, 4>{
             std::pair{-100000, 1001},
             std::pair{100000, 1002},
             std::pair{500, 2060},
             std::pair{(10 * 37) % 1000, 10},
         }) {
      const std::array vals{SqlValue::Integer(victim.first), SqlValue::Integer(victim.second)};
      const auto st = index.TryDeleteFast(vals);
      if (st == IndexBtreeWriter::FastMutationStatus::Fallback) {
        EXPECT_TRUE(TakeValue(index.Delete(vals)));
      } else {
        EXPECT_EQ(IndexBtreeWriter::FastMutationStatus::Done, st);
      }
      std::erase(expected, victim);
    }
    // Verify non-integer insertion cleanly clears int64 fence keys without misordering.
    RequireStatus(index.Insert(std::array{SqlValue{}, SqlValue::Integer(9999)}));

    std::sort(expected.begin(), expected.end(), [dir0](const auto& a, const auto& b) {
      if (a.first != b.first) {
        return dir0 == IndexSortDirection::Ascending ? (a.first < b.first) : (a.first > b.first);
      }
      return a.second < b.second;
    });

    IndexBtreeCursor scan = TakeValue(IndexBtreeCursor::Open(*database, index.root_page(), info));
    std::vector<std::pair<std::int64_t, std::int64_t>> actual;
    std::size_t null_count = 0U;
    for (bool ok = TakeValue(scan.First()); ok; ok = TakeValue(scan.Next())) {
      const ByteBuffer payload = TakeValue(scan.CopyPayload());
      const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
      const RecordFieldView f0 = TakeValue(rec.field(0U));
      const RecordFieldView f1 = TakeValue(rec.field(1U));
      if (f0.type() == SqlValueType::Null) {
        ++null_count;
      } else {
        actual.emplace_back(f0.integer_value().value(), f1.integer_value().value());
      }
    }
    EXPECT_EQ(1U, null_count);
    EXPECT_EQ(expected, actual);
  }

  RequireStatus(pager.Commit());
  RequireStatus(pager.EndRead());
}

TEST(BtreeWriter, TableLookupLeafCacheAndPayloadHintSurviveInPlaceReplaceAndInvalidateOnDelete) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 256U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());

  for (std::int64_t id = 1; id <= 300; ++id) {
    const std::string payload = "init_" + std::to_string(id) + "_padding_bytes";
    RequireStatus(table.Insert(id, AsBytes(payload)));
  }

  // Sequential contains + in-place update exercises last_lookup_leaf + TableLeafHint::local_payload
  // + PreserveHeaderAndPivot across both same-size and variable-size updates.
  for (std::int64_t id = 1; id <= 300; ++id) {
    bool found = false;
    TableLeafHint hint{};
    ASSERT_TRUE(session.TryContainsTableRowIdFast(table.root_page(), id, found, &hint));
    ASSERT_TRUE(found);
    ASSERT_TRUE(hint.has_local_payload);
    const std::string expected = "init_" + std::to_string(id) + "_padding_bytes";
    const PageFrame* const frame = pager.TryPeekCachedFrame(hint.leaf_page);
    ASSERT_NE(nullptr, frame);
    const ByteView payload_view =
        frame->bytes().subspan(hint.local_payload_offset, hint.local_payload_size);
    EXPECT_EQ(expected, std::string_view(reinterpret_cast<const char*>(payload_view.data()),
                                         payload_view.size()));
    const std::string updated = (id % 2 == 0) ? ("same_" + std::to_string(id) + "_padding_bytes")
                                              : ("short_" + std::to_string(id));
    if (!session.TryUpdateTableInPlaceFast(table.root_page(), id, AsBytes(updated), hint)) {
      EXPECT_TRUE(TakeValue(table.UpdateExisting(id, AsBytes(updated), hint)));
    }
  }

  // Structural delete must invalidate last_lookup_leaf cleanly so deleted rows are never falsely
  // reported present.
  for (std::int64_t id = 1; id <= 150; ++id) {
    EXPECT_TRUE(TakeValue(table.Delete(id)));
  }
  for (std::int64_t id = 1; id <= 150; ++id) {
    bool found = true;
    TableLeafHint hint{};
    ASSERT_TRUE(session.TryContainsTableRowIdFast(table.root_page(), id, found, &hint));
    EXPECT_FALSE(found);
  }
  for (std::int64_t id = 151; id <= 300; ++id) {
    bool found = false;
    TableLeafHint hint{};
    ASSERT_TRUE(session.TryContainsTableRowIdFast(table.root_page(), id, found, &hint));
    ASSERT_TRUE(found);
    ASSERT_TRUE(hint.has_local_payload);
    const std::string expected = (id % 2 == 0) ? ("same_" + std::to_string(id) + "_padding_bytes")
                                               : ("short_" + std::to_string(id));
    const PageFrame* const frame = pager.TryPeekCachedFrame(hint.leaf_page);
    ASSERT_NE(nullptr, frame);
    const ByteView payload_view =
        frame->bytes().subspan(hint.local_payload_offset, hint.local_payload_size);
    EXPECT_EQ(expected, std::string_view(reinterpret_cast<const char*>(payload_view.data()),
                                         payload_view.size()));
  }

  RequireStatus(pager.Commit());
  RequireStatus(pager.EndRead());
}

TEST(BtreeWriter, RawIndexFastPathLastLeafHintAndDefragmentPreserveMultiLeafParity) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 256U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());

  // 1. Multi-leaf TwoInt64 index with duplicate col0 keys across leaf boundaries.
  const std::array int_cols{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  const IndexComparisonInfo int_info = TakeValue(IndexComparisonInfo::CopyOf(int_cols));
  IndexBtreeWriter int_idx = TakeValue(session.CreateIndexBtree(int_info));
  std::set<std::pair<std::int64_t, std::int64_t>> expected_int;

  for (std::int64_t id = 1; id <= 1200; ++id) {
    const std::int64_t k = (id * 37) % 400;  // 3 duplicates per key across ~4 leaves
    const std::array vals{SqlValue::Integer(k), SqlValue::Integer(id)};
    const auto st = session.TryInsertIndexFast(int_idx.root_page(), vals, int_info, std::nullopt);
    if (st == IndexFastMutationStatus::Fallback) {
      RequireStatus(int_idx.Insert(vals));
    } else {
      EXPECT_EQ(IndexFastMutationStatus::Done, st);
    }
    expected_int.emplace(k, id);
  }

  // Adjacent delete+insert (k -> k + 1) exercises strict-interior last_index_leaf hits,
  // boundary key safety (k == k_first / k == k_last), and freeblock allocate/free reuse.
  for (std::int64_t id = 1; id <= 600; ++id) {
    const std::int64_t old_k = (id * 37) % 400;
    const std::int64_t new_k = old_k + 1;
    const std::array old_vals{SqlValue::Integer(old_k), SqlValue::Integer(id)};
    const auto dst = session.TryDeleteIndexFast(int_idx.root_page(), old_vals, int_info);
    if (dst == IndexFastMutationStatus::Fallback) {
      EXPECT_TRUE(TakeValue(int_idx.Delete(old_vals)));
    } else {
      EXPECT_EQ(IndexFastMutationStatus::Done, dst);
    }
    expected_int.erase({old_k, id});

    const std::array new_vals{SqlValue::Integer(new_k), SqlValue::Integer(id)};
    const auto ist =
        session.TryInsertIndexFast(int_idx.root_page(), new_vals, int_info, std::nullopt);
    if (ist == IndexFastMutationStatus::Fallback) {
      RequireStatus(int_idx.Insert(new_vals));
    } else {
      EXPECT_EQ(IndexFastMutationStatus::Done, ist);
    }
    expected_int.emplace(new_k, id);
  }

  // 2. Multi-leaf TextBinary index exercising short 1..16B cells, splits, and RebuildFromSnapshot.
  const IndexComparisonInfo text_info = TakeValue(IndexComparisonInfo::CopyOf(int_cols));
  IndexBtreeWriter text_idx = TakeValue(session.CreateIndexBtree(text_info));
  std::set<std::pair<std::string, std::int64_t>> expected_text;
  for (std::int64_t id = 1; id <= 800; ++id) {
    const std::string key = (id % 5 == 0) ? std::string(static_cast<std::size_t>(1 + (id % 15)),
                                                        static_cast<char>('a' + (id % 26)))
                                          : ("tag_" + std::to_string((id * 19) % 200));
    const std::array vals{SqlValue::Text(key), SqlValue::Integer(id)};
    const auto ist =
        session.TryInsertIndexFast(text_idx.root_page(), vals, text_info, std::nullopt);
    if (ist == IndexFastMutationStatus::Fallback) {
      RequireStatus(text_idx.Insert(vals));
    } else {
      EXPECT_EQ(IndexFastMutationStatus::Done, ist);
    }
    expected_text.emplace(key, id);
  }

  // 3. Same-size table in-place replace with TableLeafHint for lengths 1..24.
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());
  for (std::int64_t id = 1; id <= 24; ++id) {
    const std::string init(static_cast<std::size_t>(id), 'x');
    RequireStatus(table.Insert(id, AsBytes(init)));
    bool found = false;
    TableLeafHint hint{};
    ASSERT_TRUE(session.TryContainsTableRowIdFast(table.root_page(), id, found, &hint));
    ASSERT_TRUE(found);
    const std::string repl(static_cast<std::size_t>(id), 'y');
    ASSERT_TRUE(session.TryUpdateTableInPlaceFast(table.root_page(), id, AsBytes(repl), hint));
    ByteView peeked{};
    ASSERT_TRUE(session.TryPeekTableRowFast(table.root_page(), id, hint, found, peeked));
    ASSERT_TRUE(found);
    EXPECT_EQ(repl, AsStringView(peeked));
  }

  RequireStatus(pager.Commit());

  // Full cursor scan verification against exact std::set oracles.
  {
    IndexBtreeCursor cur =
        TakeValue(IndexBtreeCursor::Open(*database, int_idx.root_page(), int_info));
    std::vector<std::pair<std::int64_t, std::int64_t>> actual;
    for (bool ok = TakeValue(cur.First()); ok; ok = TakeValue(cur.Next())) {
      const ByteBuffer payload = TakeValue(cur.CopyPayload());
      const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
      actual.emplace_back(TakeValue(rec.field(0U)).integer_value().value(),
                          TakeValue(rec.field(1U)).integer_value().value());
    }
    EXPECT_EQ(expected_int.size(), actual.size());
    std::size_t idx = 0U;
    for (const auto& exp : expected_int) {
      ASSERT_LT(idx, actual.size());
      EXPECT_EQ(exp, actual[idx++]);
    }
  }
  {
    IndexBtreeCursor cur =
        TakeValue(IndexBtreeCursor::Open(*database, text_idx.root_page(), text_info));
    std::vector<std::pair<std::string, std::int64_t>> actual;
    for (bool ok = TakeValue(cur.First()); ok; ok = TakeValue(cur.Next())) {
      const ByteBuffer payload = TakeValue(cur.CopyPayload());
      const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
      actual.emplace_back(std::string{TakeValue(rec.field(0U)).text_value()->bytes()},
                          TakeValue(rec.field(1U)).integer_value().value());
    }
    EXPECT_EQ(expected_text.size(), actual.size());
    std::size_t idx = 0U;
    for (const auto& exp : expected_text) {
      ASSERT_LT(idx, actual.size());
      EXPECT_EQ(exp, actual[idx++]);
    }
  }

  RequireStatus(pager.EndRead());
}

TEST(BtreeWriter, LastIndexLeafHintInvalidatedOnRootReuseDescUnique8KAndSmallOverlapCopy) {
  // 1. CopySmallCellBytes overlap safety for all lengths 0..16 (forward & backward shifts).
  for (std::size_t len = 0U; len <= 16U; ++len) {
    for (int shift : {-2, -1, 0, 1, 2}) {
      std::array<std::byte, 32> actual{};
      std::array<std::byte, 32> expected{};
      for (std::size_t i = 0U; i < actual.size(); ++i) {
        actual[i] = static_cast<std::byte>(0x20U + i);
        expected[i] = actual[i];
      }
      const std::size_t src_off = 4U;
      const std::size_t dst_off = static_cast<std::size_t>(static_cast<int>(src_off) + shift);
      btree_internal::CopySmallCellBytes(actual.data() + dst_off, actual.data() + src_off, len);
      if (len > 0U) {
        std::memmove(expected.data() + dst_off, expected.data() + src_off, len);
      }
      EXPECT_EQ(expected, actual) << "len=" << len << " shift=" << shift;
    }
  }

  // 2. Ephemeral mode (MarkPageDontWrite is a no-op, matching WAL): DROP INDEX + CREATE INDEX
  //    root reuse in the same transaction must never route into stale freelist leaves, plus
  //    DESC + UNIQUE last_index_leaf and overlapping 2..3-byte TryUpdateTableInPlaceFast.
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  std::unique_ptr<BtreeDatabase> database = TakeValue(BtreeDatabase::OpenEphemeralMemory(
      vfs, PagerOptions{.empty_database_page_size = ByteCount{4096}, .cache_capacity_pages = 512}));
  Pager& db_pager = database->pager();
  RequireStatus(db_pager.BeginRead());
  RequireStatus(db_pager.BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());

  const std::array asc_cols{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  const IndexComparisonInfo asc_info = TakeValue(IndexComparisonInfo::CopyOf(asc_cols));
  TableBtreeWriter trunk_seed = TakeValue(session.CreateTableBtree());
  IndexBtreeWriter idx_a = TakeValue(session.CreateIndexBtree(asc_info));
  const PageNumber reused_root = idx_a.root_page();

  // Populate multi-leaf index A and trigger last_index_leaf caching on strict interior keys.
  for (std::int64_t id = 1; id <= 1200; ++id) {
    const std::array vals{SqlValue::Integer(id * 10), SqlValue::Integer(id)};
    const auto st = session.TryInsertIndexFast(reused_root, vals, asc_info, std::nullopt);
    if (st == IndexFastMutationStatus::Fallback) {
      RequireStatus(idx_a.Insert(vals));
    } else {
      EXPECT_EQ(IndexFastMutationStatus::Done, st);
    }
  }
  {
    const std::array probe{SqlValue::Integer(6005), SqlValue::Integer(1201)};
    const auto st = session.TryInsertIndexFast(reused_root, probe, asc_info, std::nullopt);
    if (st == IndexFastMutationStatus::Fallback) {
      RequireStatus(idx_a.Insert(probe));
    } else {
      EXPECT_EQ(IndexFastMutationStatus::Done, st);
    }
  }

  // Drop trunk_seed first so page 2 becomes the freelist trunk, then drop index A so its leaves
  // are pushed onto trunk 2 with reused_root last. Popping one filler swaps reused_root into slot
  // 0, so idx_b immediately reuses reused_root while idx_a's cached middle leaf remains untouched
  // on the freelist.
  RequireStatus(trunk_seed.Drop());
  RequireStatus(idx_a.Drop());
  [[maybe_unused]] TableBtreeWriter filler = TakeValue(session.CreateTableBtree());
  IndexBtreeWriter idx_b = TakeValue(session.CreateIndexBtree(asc_info));
  EXPECT_EQ(reused_root, idx_b.root_page());

  // Inserting a key strictly inside A's stale last_index_leaf must succeed on B's own root (not
  // hit stale Duplicate or silently write into freelist leaf L).
  const std::array b_key{SqlValue::Integer(6005), SqlValue::Integer(42)};
  const auto b_st = session.TryInsertIndexFast(idx_b.root_page(), b_key, asc_info, 1U);
  if (b_st == IndexFastMutationStatus::Fallback) {
    RequireStatus(idx_b.Insert(b_key));
  } else {
    EXPECT_EQ(IndexFastMutationStatus::Done, b_st);
  }
  {
    IndexBtreeCursor cur =
        TakeValue(IndexBtreeCursor::Open(*database, idx_b.root_page(), asc_info));
    ASSERT_TRUE(TakeValue(cur.First()));
    const ByteBuffer payload = TakeValue(cur.CopyPayload());
    const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
    EXPECT_EQ(6005, TakeValue(rec.field(0U)).integer_value().value());
    EXPECT_EQ(42, TakeValue(rec.field(1U)).integer_value().value());
    EXPECT_FALSE(TakeValue(cur.Next()));
  }

  // 3. DESC + UNIQUE index exercising strict-interior last_index_leaf and duplicate rejection.
  const std::array desc_cols{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  const IndexComparisonInfo desc_info = TakeValue(IndexComparisonInfo::CopyOf(desc_cols));
  IndexBtreeWriter desc_idx = TakeValue(session.CreateIndexBtree(desc_info));
  std::set<std::pair<std::int64_t, std::int64_t>> expected_desc;
  for (std::int64_t id = 1; id <= 900; ++id) {
    const std::int64_t k = id * 10;
    const std::array vals{SqlValue::Integer(k), SqlValue::Integer(id)};
    const auto st = session.TryInsertIndexFast(desc_idx.root_page(), vals, desc_info, 1U);
    if (st == IndexFastMutationStatus::Fallback) {
      RequireStatus(desc_idx.Insert(vals));
    } else {
      EXPECT_EQ(IndexFastMutationStatus::Done, st);
    }
    expected_desc.emplace(-k, id);
  }
  // Duplicate unique col0 inside cached last_index_leaf must be rejected.
  {
    const std::array dup{SqlValue::Integer(4500), SqlValue::Integer(9999)};
    const auto dup_st = session.TryInsertIndexFast(desc_idx.root_page(), dup, desc_info, 1U);
    EXPECT_EQ(IndexFastMutationStatus::Duplicate, dup_st);
  }
  // Distinct key inside cached last_index_leaf must insert and then delete cleanly.
  {
    const std::array mid{SqlValue::Integer(4505), SqlValue::Integer(901)};
    const auto ist = session.TryInsertIndexFast(desc_idx.root_page(), mid, desc_info, 1U);
    EXPECT_EQ(IndexFastMutationStatus::Done, ist);
    const auto dst = session.TryDeleteIndexFast(desc_idx.root_page(), mid, desc_info);
    EXPECT_EQ(IndexFastMutationStatus::Done, dst);
  }
  {
    IndexBtreeCursor cur =
        TakeValue(IndexBtreeCursor::Open(*database, desc_idx.root_page(), desc_info));
    std::size_t count = 0U;
    std::int64_t prev_k = std::numeric_limits<std::int64_t>::max();
    for (bool ok = TakeValue(cur.First()); ok; ok = TakeValue(cur.Next())) {
      const ByteBuffer payload = TakeValue(cur.CopyPayload());
      const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
      const std::int64_t k = TakeValue(rec.field(0U)).integer_value().value();
      EXPECT_LT(k, prev_k);
      prev_k = k;
      ++count;
    }
    EXPECT_EQ(expected_desc.size(), count);
  }

  // 4. Overlapping 2-byte and 3-byte TryUpdateTableInPlaceFast where payload aliases the frame.
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());
  for (const std::string& init : {std::string{"AB"}, std::string{"XYZ"}}) {
    const std::int64_t rowid = static_cast<std::int64_t>(init.size());
    RequireStatus(table.Insert(rowid, AsBytes(init)));
    bool found = false;
    TableLeafHint hint{};
    ASSERT_TRUE(session.TryContainsTableRowIdFast(table.root_page(), rowid, found, &hint));
    ASSERT_TRUE(found);
    ByteView aliased{};
    ASSERT_TRUE(session.TryPeekTableRowFast(table.root_page(), rowid, hint, found, aliased));
    ASSERT_TRUE(found);
    ASSERT_EQ(init.size(), aliased.size());
    ASSERT_TRUE(session.TryUpdateTableInPlaceFast(table.root_page(), rowid, aliased, hint));
    ByteView after{};
    ASSERT_TRUE(session.TryPeekTableRowFast(table.root_page(), rowid, hint, found, after));
    ASSERT_TRUE(found);
    EXPECT_EQ(init, AsStringView(after));
  }

  // 5. 16 KB page size with > 1,300 cells on a single leaf and delta ~ 4,000,000 (genuinely
  //    exercises the 32-bit overflow guard where delta * (n - 1) ≈ 5.2e9 > UINT32_MAX).
  std::unique_ptr<BtreeDatabase> db16k = TakeValue(BtreeDatabase::OpenEphemeralMemory(
      vfs,
      PagerOptions{.empty_database_page_size = ByteCount{16384}, .cache_capacity_pages = 512}));
  Pager& p16 = db16k->pager();
  RequireStatus(p16.BeginRead());
  RequireStatus(p16.BeginWrite());
  BtreeWriteSession sess16 = TakeValue(BtreeWriteSession::Open(*db16k));
  RequireStatus(sess16.InitializeDatabase());
  IndexBtreeWriter idx16 = TakeValue(sess16.CreateIndexBtree(asc_info));
  std::set<std::pair<std::int64_t, std::int64_t>> expected16;
  // Insert 1,300 keys spanning 3,800..4,940,000 (11 bytes/cell incl. pointer -> fits on 1 leaf).
  for (std::int64_t id = 1; id <= 1300; ++id) {
    const std::int64_t k = id * 3800;
    const std::array vals{SqlValue::Integer(k), SqlValue::Integer(id)};
    const auto st = sess16.TryInsertIndexFast(idx16.root_page(), vals, asc_info, std::nullopt);
    if (st == IndexFastMutationStatus::Fallback) {
      RequireStatus(idx16.Insert(vals));
    } else {
      EXPECT_EQ(IndexFastMutationStatus::Done, st);
    }
    expected16.emplace(k, id);
  }
  {
    const auto geom16 = TakeValue(BtreePageGeometry::Create(ByteCount{16384}, ByteCount{16384}));
    const auto pin = TakeValue(p16.ReadPage(idx16.root_page()));
    const auto root_view =
        TakeValue(BtreePageView::Parse(pin.frame().bytes(), idx16.root_page(), geom16));
    ASSERT_TRUE(root_view.is_leaf());
    ASSERT_GE(root_view.cell_count(), 1300U);
  }
  // Probe/insert keys around delta ~ 4,000,000 where delta * (n - 1) > UINT32_MAX.
  for (std::int64_t id = 1301; id <= 1320; ++id) {
    const std::int64_t k = 4'000'000 + (id - 1300) * 100;
    const std::array vals{SqlValue::Integer(k), SqlValue::Integer(id)};
    const auto st = sess16.TryInsertIndexFast(idx16.root_page(), vals, asc_info, std::nullopt);
    if (st == IndexFastMutationStatus::Fallback) {
      RequireStatus(idx16.Insert(vals));
    } else {
      EXPECT_EQ(IndexFastMutationStatus::Done, st);
    }
    expected16.emplace(k, id);
  }
  {
    IndexBtreeCursor cur = TakeValue(IndexBtreeCursor::Open(*db16k, idx16.root_page(), asc_info));
    std::vector<std::pair<std::int64_t, std::int64_t>> actual16;
    for (bool ok = TakeValue(cur.First()); ok; ok = TakeValue(cur.Next())) {
      const ByteBuffer payload = TakeValue(cur.CopyPayload());
      const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
      actual16.emplace_back(TakeValue(rec.field(0U)).integer_value().value(),
                            TakeValue(rec.field(1U)).integer_value().value());
    }
    ASSERT_EQ(expected16.size(), actual16.size());
    std::size_t idx = 0U;
    for (const auto& exp : expected16) {
      EXPECT_EQ(exp, actual16[idx++]);
    }
  }
}

TEST(BtreeWriter, FastThreeColumnCompositeIndexInsertAndDeletePreserveOrderAndIntegrity) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<BtreeDatabase> db = TakeValue(BtreeDatabase::OpenEphemeralMemory(
      vfs, PagerOptions{.empty_database_page_size = ByteCount{4096}, .cache_capacity_pages = 512}));
  Pager& pager = db->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*db));
  RequireStatus(session.InitializeDatabase());

  const std::array<IndexColumnOrder, 3> int3_cols{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  const std::array<IndexColumnOrder, 3> text3_cols{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
  };
  const IndexComparisonInfo int3_info = TakeValue(IndexComparisonInfo::CopyOf(int3_cols));
  const IndexComparisonInfo text3_info = TakeValue(IndexComparisonInfo::CopyOf(text3_cols));
  IndexBtreeWriter int3_idx = TakeValue(session.CreateIndexBtree(int3_info));
  IndexBtreeWriter text3_idx = TakeValue(session.CreateIndexBtree(text3_info));

  struct IntRow {
    std::int64_t a;
    std::int64_t b;
    std::int64_t c;
  };
  struct TextRow {
    std::string a;
    std::int64_t b;
    std::int64_t c;
  };
  std::vector<IntRow> int_rows;
  std::vector<TextRow> text_rows;
  for (std::int64_t id = 1; id <= 700; ++id) {
    const IntRow ir{.a = (id * 37) % 100, .b = (id * 13) % 25, .c = id};
    const TextRow tr{.a = "k_" + std::to_string(id % 40), .b = (id * 7) % 15, .c = id};
    const std::array ivals{SqlValue::Integer(ir.a), SqlValue::Integer(ir.b),
                           SqlValue::Integer(ir.c)};
    const std::array tvals{SqlValue::Text(tr.a), SqlValue::Integer(tr.b), SqlValue::Integer(tr.c)};
    if (session.TryInsertIndexFast(int3_idx.root_page(), ivals, int3_info, std::nullopt) ==
        IndexFastMutationStatus::Fallback) {
      RequireStatus(int3_idx.Insert(ivals));
    }
    if (session.TryInsertIndexFast(text3_idx.root_page(), tvals, text3_info, std::nullopt) ==
        IndexFastMutationStatus::Fallback) {
      RequireStatus(text3_idx.Insert(tvals));
    }
    int_rows.push_back(ir);
    text_rows.push_back(tr);
  }
  // Delete every 3rd row through the fast delete path (falling back on structural rebalance).
  std::vector<IntRow> kept_int;
  std::vector<TextRow> kept_text;
  for (std::size_t i = 0U; i < int_rows.size(); ++i) {
    if (i % 3U == 0U) {
      const std::array ivals{SqlValue::Integer(int_rows[i].a), SqlValue::Integer(int_rows[i].b),
                             SqlValue::Integer(int_rows[i].c)};
      const std::array tvals{SqlValue::Text(text_rows[i].a), SqlValue::Integer(text_rows[i].b),
                             SqlValue::Integer(text_rows[i].c)};
      if (session.TryDeleteIndexFast(int3_idx.root_page(), ivals, int3_info) ==
          IndexFastMutationStatus::Fallback) {
        ASSERT_TRUE(TakeValue(int3_idx.Delete(ivals)));
      }
      if (session.TryDeleteIndexFast(text3_idx.root_page(), tvals, text3_info) ==
          IndexFastMutationStatus::Fallback) {
        ASSERT_TRUE(TakeValue(text3_idx.Delete(tvals)));
      }
    } else {
      kept_int.push_back(int_rows[i]);
      kept_text.push_back(text_rows[i]);
    }
  }
  std::ranges::sort(kept_int, [](const IntRow& l, const IntRow& r) {
    if (l.a != r.a) {
      return l.a < r.a;
    }
    if (l.b != r.b) {
      return l.b > r.b;
    }
    return l.c < r.c;
  });
  std::ranges::sort(kept_text, [](const TextRow& l, const TextRow& r) {
    if (l.a != r.a) {
      return l.a < r.a;
    }
    if (l.b != r.b) {
      return l.b < r.b;
    }
    return l.c > r.c;
  });

  {
    IndexBtreeCursor cur = TakeValue(IndexBtreeCursor::Open(*db, int3_idx.root_page(), int3_info));
    std::size_t idx = 0U;
    for (bool ok = TakeValue(cur.First()); ok; ok = TakeValue(cur.Next()), ++idx) {
      ASSERT_LT(idx, kept_int.size());
      const ByteBuffer payload = TakeValue(cur.CopyPayload());
      const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
      EXPECT_EQ(kept_int[idx].a, TakeValue(rec.field(0U)).integer_value());
      EXPECT_EQ(kept_int[idx].b, TakeValue(rec.field(1U)).integer_value());
      EXPECT_EQ(kept_int[idx].c, TakeValue(rec.field(2U)).integer_value());
    }
    EXPECT_EQ(kept_int.size(), idx);
  }
  {
    IndexBtreeCursor cur =
        TakeValue(IndexBtreeCursor::Open(*db, text3_idx.root_page(), text3_info));
    std::size_t idx = 0U;
    for (bool ok = TakeValue(cur.First()); ok; ok = TakeValue(cur.Next()), ++idx) {
      ASSERT_LT(idx, kept_text.size());
      const ByteBuffer payload = TakeValue(cur.CopyPayload());
      const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
      EXPECT_EQ(kept_text[idx].a, TakeValue(rec.field(0U)).text_value()->bytes());
      EXPECT_EQ(kept_text[idx].b, TakeValue(rec.field(1U)).integer_value());
      EXPECT_EQ(kept_text[idx].c, TakeValue(rec.field(2U)).integer_value());
    }
    EXPECT_EQ(kept_text.size(), idx);
  }
}

TEST(BtreeWriter, FastWriteRootHandleValidatesLifecycleDropRollbackAndCrossTxnAba) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  std::unique_ptr<BtreeDatabase> db = TakeValue(BtreeDatabase::OpenWritable(
      vfs, test::kWritePagerInputPath,
      WritablePagerOptions{
          .pager = PagerOptions{.empty_database_page_size = ByteCount{4096},
                                .cache_capacity_pages = 128},
          .journal = RollbackJournalOptions{.legacy_page_size = ByteCount{4096}}}));
  Pager& pager = db->pager();
  PageNumber table_root{};
  PageNumber index_root{};
  const IndexComparisonInfo idx_info =
      TakeValue(IndexComparisonInfo::CopyOf(std::array{IndexColumnOrder{}, IndexColumnOrder{}}));

  FastWriteRootHandle stale_table_handle{};
  FastWriteRootHandle stale_index_handle{};
  {
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*db));
    RequireStatus(session.InitializeDatabase());
    TableBtreeWriter table = TakeValue(session.CreateTableBtree());
    IndexBtreeWriter index = TakeValue(session.CreateIndexBtree(idx_info));
    table_root = table.root_page();
    index_root = index.root_page();

    ASSERT_TRUE(session.TryOpenFastWriteRoot(table_root, true, stale_table_handle));
    ASSERT_TRUE(session.TryOpenFastWriteRoot(index_root, false, stale_index_handle));
    ASSERT_TRUE(stale_table_handle.valid());
    ASSERT_TRUE(stale_index_handle.valid());

    // Wrong-kind calls must cleanly reject the bound handle.
    bool found = false;
    EXPECT_FALSE(session.TryContainsTableRowIdFast(stale_index_handle, 1, found));
    const std::array key1{SqlValue::Integer(10), SqlValue::Integer(1)};
    EXPECT_EQ(IndexFastMutationStatus::Fallback,
              session.TryInsertIndexFast(stale_table_handle, key1, idx_info));

    // Seed row 1 via regular insert, then exercise bound fast table & index ops.
    const ByteBuffer rec1 = TakeValue(EncodeRecord(std::array{SqlValue::Integer(10)}));
    const ByteBuffer rec2 = TakeValue(EncodeRecord(std::array{SqlValue::Integer(20)}));
    const ByteBuffer rec2_upd = TakeValue(EncodeRecord(std::array{SqlValue::Integer(25)}));
    RequireStatus(table.Insert(1, rec1.view()));
    EXPECT_TRUE(session.TryContainsTableRowIdFast(stale_table_handle, 1, found));
    EXPECT_TRUE(found);
    EXPECT_TRUE(session.TryInsertTableRightmostFast(stale_table_handle, 2, rec2.view()));
    EXPECT_TRUE(session.TryUpdateTableInPlaceFast(stale_table_handle, 2, rec2_upd.view()));
    EXPECT_EQ(IndexFastMutationStatus::Done,
              session.TryInsertIndexFast(stale_index_handle, key1, idx_info));
    EXPECT_EQ(IndexFastMutationStatus::Done,
              session.TryDeleteIndexFast(stale_index_handle, key1, idx_info));

    // Dropping a root must immediately invalidate its bound handle.
    const TableBtreeWriter doomed = TakeValue(session.CreateTableBtree());
    FastWriteRootHandle doomed_handle{};
    ASSERT_TRUE(session.TryOpenFastWriteRoot(doomed.root_page(), true, doomed_handle));
    RequireStatus(session.DropBtree(doomed.root_page()));
    EXPECT_FALSE(session.TryContainsTableRowIdFast(doomed_handle, 1, found));
    EXPECT_FALSE(session.TryOpenFastWriteRoot(doomed.root_page(), true, doomed_handle));

    // Savepoint rollback must invalidate bound handles via write_transaction_generation mismatch.
    const JournalSavepointId sp = TakeValue(pager.CreateSavepoint());
    const std::array key2{SqlValue::Integer(20), SqlValue::Integer(2)};
    EXPECT_EQ(IndexFastMutationStatus::Fallback,
              session.TryInsertIndexFast(stale_index_handle, key2, idx_info));
    RequireStatus(index.Insert(key2));
    RequireStatus(db->RollbackToSavepoint(sp));
    EXPECT_FALSE(session.TryContainsTableRowIdFast(stale_table_handle, 2, found));
    EXPECT_EQ(IndexFastMutationStatus::Fallback,
              session.TryDeleteIndexFast(stale_index_handle, key2, idx_info));

    RequireStatus(pager.Commit());
    RequireStatus(pager.EndRead());
  }

  // Second write transaction creates a brand-new BtreeWriterCore (new instance_id).
  // Old handles from transaction 1 must be rejected without dereferencing stale pointers,
  // and TryOpenFastWriteRoot must re-bind cleanly once the roots are verified.
  {
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    BtreeWriteSession session2 = TakeValue(BtreeWriteSession::Open(*db));
    bool found = false;
    EXPECT_FALSE(session2.TryContainsTableRowIdFast(stale_table_handle, 1, found));
    const std::array key3{SqlValue::Integer(30), SqlValue::Integer(3)};
    EXPECT_EQ(IndexFastMutationStatus::Fallback,
              session2.TryInsertIndexFast(stale_index_handle, key3, idx_info));

    TableBtreeWriter tbl2 = TakeValue(session2.OpenTableBtree(table_root));
    IndexBtreeWriter idx2 = TakeValue(session2.OpenIndexBtree(index_root, idx_info));
    (void)tbl2;
    (void)idx2;
    ASSERT_TRUE(session2.TryOpenFastWriteRoot(table_root, true, stale_table_handle));
    ASSERT_TRUE(session2.TryOpenFastWriteRoot(index_root, false, stale_index_handle));
    EXPECT_TRUE(session2.TryContainsTableRowIdFast(stale_table_handle, 2, found));
    EXPECT_TRUE(found);
    // Clean-to-dirty transition in DELETE rollback mode must cleanly fall back to slow path.
    bool deleted = false;
    EXPECT_FALSE(session2.TryDeleteTableFast(stale_table_handle, 2, deleted));
    EXPECT_TRUE(TakeValue(tbl2.Delete(2)));
    // Once dirtied & captured in rollback journal, subsequent bound fast op succeeds.
    EXPECT_EQ(IndexFastMutationStatus::Fallback,
              session2.TryInsertIndexFast(stale_index_handle, key3, idx_info));
    RequireStatus(idx2.Insert(key3));
    const std::array key4{SqlValue::Integer(40), SqlValue::Integer(4)};
    EXPECT_EQ(IndexFastMutationStatus::Done,
              session2.TryInsertIndexFast(stale_index_handle, key4, idx_info));

    // Custom collations must always return Fallback from unpinned borrow-only index fast paths
    // so arbitrary re-entrant collation callbacks cannot invalidate borrowed PageCache slots.
    class CustomCollation final : public Collation {
     public:
      [[nodiscard]] std::string_view name() const noexcept override { return "custom_test"; }
      [[nodiscard]] std::weak_ordering Compare(Utf8View left,
                                               Utf8View right) const noexcept override {
        return BinaryCollation().Compare(left, right);
      }
    };
    const CustomCollation custom_collation{};
    const IndexComparisonInfo custom_info = TakeValue(IndexComparisonInfo::CopyOf(std::array{
        IndexColumnOrder{custom_collation},
        IndexColumnOrder{},
    }));
    EXPECT_EQ(0U, custom_info.fast_key_flags() & IndexComparisonInfo::kFastAllBuiltinCollations);
    IndexBtreeWriter custom_idx = TakeValue(session2.CreateIndexBtree(custom_info));
    FastWriteRootHandle custom_handle{};
    ASSERT_TRUE(session2.TryOpenFastWriteRoot(custom_idx.root_page(), false, custom_handle));
    const std::array custom_key{SqlValue::Text("alpha"), SqlValue::Integer(1)};
    EXPECT_EQ(IndexFastMutationStatus::Fallback,
              session2.TryInsertIndexFast(custom_handle, custom_key, custom_info));
    RequireStatus(custom_idx.Insert(custom_key));
    EXPECT_EQ(IndexFastMutationStatus::Fallback,
              session2.TryDeleteIndexFast(custom_handle, custom_key, custom_info));
    EXPECT_TRUE(TakeValue(custom_idx.Delete(custom_key)));

    RequireStatus(pager.Commit());
    RequireStatus(pager.EndRead());
  }
}

TEST(BtreeWriter, TextBinaryLeafBoundsHandlesEmbeddedNulsPrefixShiftsAndDescOrder) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<BtreeDatabase> db = TakeValue(BtreeDatabase::OpenEphemeralMemory(
      vfs, PagerOptions{.empty_database_page_size = ByteCount{512}, .cache_capacity_pages = 512}));
  Pager& pager = db->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*db));
  RequireStatus(session.InitializeDatabase());

  const IndexComparisonInfo asc_info =
      TakeValue(IndexComparisonInfo::CopyOf(std::array{IndexColumnOrder{}, IndexColumnOrder{}}));
  const IndexComparisonInfo desc_info = TakeValue(IndexComparisonInfo::CopyOf(std::array{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  }));
  IndexBtreeWriter asc_idx = TakeValue(session.CreateIndexBtree(asc_info));
  IndexBtreeWriter desc_idx = TakeValue(session.CreateIndexBtree(desc_info));
  FastWriteRootHandle asc_handle{};
  FastWriteRootHandle desc_handle{};
  ASSERT_TRUE(session.TryOpenFastWriteRoot(asc_idx.root_page(), false, asc_handle));
  ASSERT_TRUE(session.TryOpenFastWriteRoot(desc_idx.root_page(), false, desc_handle));

  std::vector<std::pair<std::string, std::int64_t>> rows;
  rows.reserve(256U);
  // Seed shared-prefix keys to populate state==8 leaf bounds + trigger multi-leaf BalanceNonroot.
  for (int i = 0; i < 240; ++i) {
    rows.emplace_back("tag_" + std::to_string(100 + ((i * 29) % 80)), static_cast<std::int64_t>(i));
  }
  // Add edge-case keys: empty string, embedded NULs, 1..8 byte lengths, prefix-breaking extremes,
  // and >60 byte long strings.
  rows.emplace_back(std::string(""), 1000);
  rows.emplace_back(std::string("a"), 1001);
  rows.emplace_back(std::string("a\0", 2U), 1002);
  rows.emplace_back(std::string("a\0a", 3U), 1003);
  rows.emplace_back(std::string("a\0b", 3U), 1004);
  rows.emplace_back(std::string("ab"), 1005);
  rows.emplace_back(std::string("tag_099"), 1006);   // prefix-matching new minimum
  rows.emplace_back(std::string("tag_999"), 1007);   // prefix-matching new maximum
  rows.emplace_back(std::string("000_min"), 1008);   // prefix-breaking new minimum
  rows.emplace_back(std::string("zzz_max"), 1009);   // prefix-breaking new maximum
  rows.emplace_back(std::string("12345678"), 1010);  // exact 8-byte key
  rows.emplace_back(std::string(64U, 'm'), 1011);    // >57-byte key

  for (const auto& [text, id] : rows) {
    const std::array vals{SqlValue::Text(text), SqlValue::Integer(id)};
    if (session.TryInsertIndexFast(asc_handle, vals, asc_info) ==
        IndexFastMutationStatus::Fallback) {
      RequireStatus(asc_idx.Insert(vals));
    }
    if (session.TryInsertIndexFast(desc_handle, vals, desc_info) ==
        IndexFastMutationStatus::Fallback) {
      RequireStatus(desc_idx.Insert(vals));
    }
  }

  // Delete a mix of boundary, interior, embedded-NUL, and long keys.
  std::vector<std::pair<std::string, std::int64_t>> kept;
  for (std::size_t i = 0U; i < rows.size(); ++i) {
    const bool erase = (i % 4U == 0U) || rows[i].second == 1002 || rows[i].second == 1008;
    if (erase) {
      const std::array vals{SqlValue::Text(rows[i].first), SqlValue::Integer(rows[i].second)};
      if (session.TryDeleteIndexFast(asc_handle, vals, asc_info) ==
          IndexFastMutationStatus::Fallback) {
        ASSERT_TRUE(TakeValue(asc_idx.Delete(vals)));
      }
      if (session.TryDeleteIndexFast(desc_handle, vals, desc_info) ==
          IndexFastMutationStatus::Fallback) {
        ASSERT_TRUE(TakeValue(desc_idx.Delete(vals)));
      }
    } else {
      kept.push_back(rows[i]);
    }
  }

  auto expected_asc = kept;
  std::ranges::sort(expected_asc, [](const auto& l, const auto& r) {
    return l.first != r.first ? l.first < r.first : l.second < r.second;
  });
  auto expected_desc = kept;
  std::ranges::sort(expected_desc, [](const auto& l, const auto& r) {
    return l.first != r.first ? l.first > r.first : l.second < r.second;
  });

  {
    IndexBtreeCursor cur = TakeValue(IndexBtreeCursor::Open(*db, asc_idx.root_page(), asc_info));
    std::size_t pos = 0U;
    for (bool ok = TakeValue(cur.First()); ok; ok = TakeValue(cur.Next()), ++pos) {
      ASSERT_LT(pos, expected_asc.size());
      const ByteBuffer payload = TakeValue(cur.CopyPayload());
      const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
      const auto text_opt = TakeValue(rec.field(0U)).text_value();
      ASSERT_TRUE(text_opt.has_value());
      EXPECT_EQ(expected_asc[pos].first, text_opt->bytes());
      EXPECT_EQ(expected_asc[pos].second, TakeValue(rec.field(1U)).integer_value());
    }
    EXPECT_EQ(expected_asc.size(), pos);
  }
  {
    IndexBtreeCursor cur = TakeValue(IndexBtreeCursor::Open(*db, desc_idx.root_page(), desc_info));
    std::size_t pos = 0U;
    for (bool ok = TakeValue(cur.First()); ok; ok = TakeValue(cur.Next()), ++pos) {
      ASSERT_LT(pos, expected_desc.size());
      const ByteBuffer payload = TakeValue(cur.CopyPayload());
      const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
      const auto text_opt = TakeValue(rec.field(0U)).text_value();
      ASSERT_TRUE(text_opt.has_value());
      EXPECT_EQ(expected_desc[pos].first, text_opt->bytes());
      EXPECT_EQ(expected_desc[pos].second, TakeValue(rec.field(1U)).integer_value());
    }
    EXPECT_EQ(expected_desc.size(), pos);
  }
}

TEST(BtreeWriter, FastIndexLeafHeadFreeblockReuseAndHeadDeletePreserveIntegrity) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> db = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, db);
  Pager& pager = db->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*db));
  RequireStatus(session.InitializeDatabase());

  const IndexComparisonInfo info =
      TakeValue(IndexComparisonInfo::CopyOf(std::array{IndexColumnOrder{}, IndexColumnOrder{}}));
  IndexBtreeWriter idx = TakeValue(session.CreateIndexBtree(info));
  FastWriteRootHandle handle{};
  ASSERT_TRUE(session.TryOpenFastWriteRoot(idx.root_page(), false, handle));

  std::vector<std::pair<std::string, std::int64_t>> live;
  auto do_insert = [&](const std::string& k, std::int64_t id) {
    const std::array vals{SqlValue::Text(k), SqlValue::Integer(id)};
    if (session.TryInsertIndexFast(handle, vals, info) == IndexFastMutationStatus::Fallback) {
      RequireStatus(idx.Insert(vals));
    }
    live.emplace_back(k, id);
  };
  auto do_delete = [&](std::size_t pos) {
    const auto [k, id] = live[pos];
    const std::array vals{SqlValue::Text(k), SqlValue::Integer(id)};
    if (session.TryDeleteIndexFast(handle, vals, info) == IndexFastMutationStatus::Fallback) {
      ASSERT_TRUE(TakeValue(idx.Delete(vals)));
    }
    live.erase(live.begin() + static_cast<std::ptrdiff_t>(pos));
  };

  // Seed a leaf with varying cell sizes (8..32 bytes).
  for (int i = 0; i < 60; ++i) {
    const std::size_t pad = static_cast<std::size_t>((i % 5) * 4);
    do_insert("k_" + std::to_string(100 + i) + std::string(pad, 'x'), i);
  }
  // Delete cells in varied order to exercise:
  // (a) first_fb == 0 non-merge & merge,
  // (b) cell_offset < first_fb non-coalesce & adjacent coalesce,
  // (c) cell_offset > first_fb fallback to PlanLeafFreeSpace.
  do_delete(10U);
  do_delete(40U);
  do_delete(41U);
  do_delete(2U);
  do_delete(55U);

  // Re-insert sizes that hit:
  // (a) HeadUnlink exact fit,
  // (b) HeadUnlink 1..3 byte fragment excess,
  // (c) HeadShrink >= 4 byte tail carve,
  // (d) Planned fallback when head freeblock is smaller than the inserted cell.
  do_insert("k_exact_001", 200);
  do_insert("k_frag_02", 201);
  do_insert("k_sm", 202);
  do_insert("k_large_payload_forcing_plan_" + std::string(24U, 'z'), 203);
  do_insert("k_exact_002", 204);

  // Commit and verify exact sorted order and clean page parse.
  RequireStatus(pager.Commit());
  std::ranges::sort(live);
  {
    IndexBtreeCursor cur = TakeValue(IndexBtreeCursor::Open(*db, idx.root_page(), info));
    std::size_t seen = 0U;
    for (bool ok = TakeValue(cur.First()); ok; ok = TakeValue(cur.Next()), ++seen) {
      ASSERT_LT(seen, live.size());
      const ByteBuffer payload = TakeValue(cur.CopyPayload());
      const RecordView rec = TakeValue(RecordView::Parse(payload.view()));
      ASSERT_TRUE(TakeValue(rec.field(0U)).text_value().has_value());
      EXPECT_EQ(live[seen].first, TakeValue(rec.field(0U)).text_value()->bytes());
      EXPECT_EQ(live[seen].second, TakeValue(rec.field(1U)).integer_value());
    }
    EXPECT_EQ(live.size(), seen);
  }
  RequireStatus(pager.EndRead());
}
}  // namespace
}  // namespace modern_sqlite
