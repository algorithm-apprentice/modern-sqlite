#include "tests/unit/storage/btree/writer_test_support.hpp"

namespace modern_sqlite::btree_writer_test_support {

void RequireStatus(Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

[[nodiscard]] ByteBuffer FilledBuffer(std::size_t size, std::byte value) {
  ByteBuffer buffer{ByteCount{size}};
  std::ranges::fill(buffer.mutable_view(), value);
  return buffer;
}

[[nodiscard]] std::byte ReplacementFill(std::int64_t rowid) {
  return static_cast<std::byte>(
      static_cast<std::uint8_t>(static_cast<std::uint64_t>(rowid) ^ 0xa5U));
}

[[nodiscard]] std::uint32_t Load32(ByteView bytes, std::size_t offset) {
  return LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint32_t)});
}

void Store32(MutableByteView bytes, std::size_t offset, std::uint32_t value) {
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{
          bytes.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint32_t)},
      value);
}

[[nodiscard]] OverflowFixture MakeOverflowFixture(BtreePageType type, std::size_t text_size) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error("failed to open overflow fixture pager");
  }
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  ByteBuffer record = TakeValue(
      EncodeRecord(std::array{SqlValue::Text(std::string(text_size, 'm')), SqlValue::Integer(7)}));
  PageNumber root;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    if (type == BtreePageType::LeafTable) {
      TableBtreeWriter table = TakeValue(session.CreateTableBtree());
      root = table.root_page();
      RequireStatus(table.Insert(7, record.view()));
    } else if (type == BtreePageType::LeafIndex) {
      IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
          session, columns,
          modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                       .all_field_count = (columns).size()}));
      root = index.root_page();
      RequireStatus(index.InsertEncoded(record.view()));
    } else {
      throw std::runtime_error("overflow fixture requires a table or index leaf");
    }
  }
  RequireStatus(pager->Commit());
  const BtreePageGeometry geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  std::vector<PageNumber> pages;
  {
    const auto pin = TakeValue(pager->ReadPage(root));
    const auto page = TakeValue(BtreePageView::Parse(pin.frame().bytes(), root, geometry));
    const auto cell = TakeValue(page.cell(0U));
    std::optional<PageNumber> next = cell.first_overflow_page();
    std::size_t remaining = cell.payload_size().value() - cell.local_payload().size();
    while (remaining != 0U) {
      if (!next.has_value()) {
        throw std::runtime_error("overflow fixture has a truncated payload");
      }
      pages.push_back(*next);
      const auto overflow_pin = TakeValue(pager->ReadPage(*next));
      const auto overflow =
          TakeValue(OverflowPageView::Parse(overflow_pin.frame().bytes(), geometry));
      remaining -= std::min(geometry.overflow_payload_capacity().value(), remaining);
      next = overflow.next_page();
    }
  }
  RequireStatus(pager->EndRead());
  return OverflowFixture{
      .image = ByteBuffer::CopyOf(vfs.database_bytes()),
      .record = std::move(record),
      .root_page = root,
      .overflow_pages = std::move(pages),
      .geometry = geometry,
  };
}

[[nodiscard]] ByteBuffer WithOverflowLink(const OverflowFixture& fixture, PageNumber page,
                                          std::uint32_t next) {
  ByteBuffer image = ByteBuffer::CopyOf(fixture.image.view());
  const std::size_t offset =
      static_cast<std::size_t>(page.value() - 1U) * fixture.geometry.page_size().value();
  Store32(image.mutable_view(), offset, next);
  return image;
}

[[nodiscard]] std::array<std::uint32_t, 5> UnusedOverflowLinks(const OverflowFixture& fixture) {
  return {
      0U,
      0xffffffffU,
      fixture.geometry.locking_page().value(),
      static_cast<std::uint32_t>(
          fixture.image.size().value() / fixture.geometry.page_size().value() + 1U),
      fixture.overflow_pages.back().value(),
  };
}

[[nodiscard]] CrashFixture MakeCrashFixture(std::size_t row_count) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error("failed to open crash fixture pager");
  }
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  PageNumber root_page;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    TableBtreeWriter table = TakeValue(session.CreateTableBtree());
    root_page = table.root_page();
    for (std::size_t index = 0U; index < row_count; ++index) {
      const auto rowid = static_cast<std::int64_t>(index) + 1;
      ByteBuffer payload{ByteCount{380}};
      std::ranges::fill(payload.mutable_view(),
                        static_cast<std::byte>(static_cast<std::uint8_t>(rowid)));
      RequireStatus(table.Insert(rowid, payload.view()));
    }
  }
  RequireStatus(pager->Commit());
  RequireStatus(pager->EndRead());
  std::vector<CrashFixture::Row> rows;
  for (std::size_t index = 0U; index < row_count; ++index) {
    const auto rowid = static_cast<std::int64_t>(index) + 1;
    rows.push_back(CrashFixture::Row{
        .rowid = rowid,
        .payload_size = 380U,
        .fill = static_cast<std::byte>(static_cast<std::uint8_t>(rowid)),
    });
  }
  return CrashFixture{
      .image = ByteBuffer::CopyOf(vfs.database_bytes()),
      .root_page = root_page,
      .rows = std::move(rows),
  };
}

[[nodiscard]] bool ApplyCrashOperation(test::WritePagerFixedVfs& vfs, PageNumber root_page,
                                       CrashOperation operation) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr || !pager->BeginRead().has_value() || !pager->BeginWrite().has_value()) {
    return false;
  }
  auto session = BtreeWriteSession::Open(*pager_database);
  if (!session.has_value()) {
    return false;
  }
  auto table = session->OpenTableBtree(root_page);
  if (!table.has_value()) {
    return false;
  }
  Status mutation;
  switch (operation) {
    case CrashOperation::Insert: {
      ByteBuffer payload{ByteCount{380}};
      std::ranges::fill(payload.mutable_view(), std::byte{0x02});
      mutation = table->Insert(2, payload.view());
      break;
    }
    case CrashOperation::OverflowInsert: {
      ByteBuffer payload{ByteCount{2'000}};
      std::ranges::fill(payload.mutable_view(), std::byte{0x02});
      mutation = table->Insert(2, payload.view());
      break;
    }
    case CrashOperation::AppendSeven: {
      ByteBuffer payload{ByteCount{380}};
      std::ranges::fill(payload.mutable_view(), std::byte{0x07});
      mutation = table->Insert(7, payload.view());
      break;
    }
    case CrashOperation::Delete: {
      auto deleted = table->Delete(2);
      mutation = deleted.has_value() && *deleted
                     ? Status{}
                     : Status{std::unexpected(
                           deleted.has_value()
                               ? Error::Create(ErrorCode::NotFound, "crash delete row is absent")
                               : std::move(deleted.error()))};
      break;
    }
    case CrashOperation::Clear: {
      auto cleared = table->Clear();
      mutation =
          cleared.has_value() ? Status{} : Status{std::unexpected(std::move(cleared.error()))};
      break;
    }
  }
  if (!mutation.has_value() || !pager->Commit().has_value()) {
    return false;
  }
  return pager->EndRead().has_value();
}

[[nodiscard]] std::vector<CrashFixture::Row> ReadCrashRows(test::WritePagerFixedVfs& vfs,
                                                           PageNumber root_page) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error("failed to reopen crashed pager");
  }
  RequireStatus(pager->BeginRead());
  std::vector<CrashFixture::Row> rows;
  {
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, root_page));
    if (TakeValue(cursor.First())) {
      do {
        const ByteBuffer payload = TakeValue(cursor.CopyPayload());
        const std::byte fill = payload.empty() ? std::byte{0} : payload.view()[0];
        if (!std::ranges::all_of(payload.view(),
                                 [fill](std::byte value) { return value == fill; })) {
          throw std::runtime_error("crash recovery produced a corrupt payload");
        }
        rows.push_back(CrashFixture::Row{
            .rowid = TakeValue(cursor.rowid()),
            .payload_size = payload.size().value(),
            .fill = fill,
        });
      } while (TakeValue(cursor.Next()));
    }
  }
  RequireStatus(pager->EndRead());
  return rows;
}

[[nodiscard]] RecoveredCrashState RecoverCrashState(test::WritePagerFixedVfs& vfs,
                                                    PageNumber root_page) {
  vfs.Crash();
  const std::vector<CrashFixture::Row> first = ReadCrashRows(vfs, root_page);
  vfs.Crash();
  const std::vector<CrashFixture::Row> second = ReadCrashRows(vfs, root_page);
  if (first != second) {
    throw std::runtime_error("hot recovery was not durable across a second crash");
  }
  return RecoveredCrashState{
      .image = ByteBuffer::CopyOf(vfs.database_bytes()),
      .rows = second,
  };
}

void VerifyCrashCuts(const CrashFixture& fixture, CrashOperation operation,
                     const std::vector<CrashFixture::Row>& committed_rows) {
  for (const bool writes_are_durable : {false, true}) {
    SCOPED_TRACE(writes_are_durable ? "durable-writes" : "sync-only");
    test::WritePagerFixedVfs baseline{false};
    baseline.LoadDatabase(fixture.image.view());
    baseline.SetDatabaseWritesDurable(writes_are_durable);
    baseline.ArmCrashCut(std::nullopt);
    ASSERT_TRUE(ApplyCrashOperation(baseline, fixture.root_page, operation));
    const std::size_t mutation_count = baseline.mutation_count();
    const ByteBuffer committed_image = ByteBuffer::CopyOf(baseline.database_bytes());
    ASSERT_GT(mutation_count, 0U);

    for (std::size_t cut = 1U; cut <= mutation_count; ++cut) {
      SCOPED_TRACE(cut);
      test::WritePagerFixedVfs vfs{false};
      vfs.LoadDatabase(fixture.image.view());
      vfs.SetDatabaseWritesDurable(writes_are_durable);
      vfs.ArmCrashCut(cut);
      static_cast<void>(ApplyCrashOperation(vfs, fixture.root_page, operation));
      const RecoveredCrashState recovered = RecoverCrashState(vfs, fixture.root_page);
      const bool old_state = recovered.rows == fixture.rows &&
                             std::ranges::equal(recovered.image.view(), fixture.image.view());
      const bool committed_state =
          recovered.rows == committed_rows &&
          std::ranges::equal(recovered.image.view(), committed_image.view());
      EXPECT_TRUE(old_state || committed_state);
    }
  }
}

}  // namespace modern_sqlite::btree_writer_test_support
