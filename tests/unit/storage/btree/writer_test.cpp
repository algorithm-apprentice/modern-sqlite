#include "modern_sqlite/storage/btree/writer.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"
#include "tests/unit/storage/btree/database_test_support.hpp"

namespace modern_sqlite {
namespace {

template <typename T>
[[nodiscard]] T TakeValue(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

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

struct OverflowFixture {
  ByteBuffer image;
  ByteBuffer record;
  PageNumber root_page;
  std::vector<PageNumber> overflow_pages;
  BtreePageGeometry geometry;
};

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

enum class CrashOperation : std::uint8_t {
  Insert,
  OverflowInsert,
  AppendSeven,
  Delete,
  Clear,
};

struct CrashFixture {
  ByteBuffer image;
  PageNumber root_page;
  struct Row {
    std::int64_t rowid;
    std::size_t payload_size;
    std::byte fill;

    bool operator==(const Row&) const = default;
  };
  std::vector<Row> rows;
};

struct RecoveredCrashState {
  ByteBuffer image;
  std::vector<CrashFixture::Row> rows;
};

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

TEST(BtreeWriter, MutatesAndReadsAnEphemeralPagerWithoutDurabilityState) {
  test::WritePagerFixedVfs vfs{false};
  auto opened = BtreeDatabase::OpenEphemeral(
      vfs, PagerOptions{
               .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
               .cache_capacity_pages = 1,
           });
  ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
  std::unique_ptr<BtreeDatabase> pager_database = std::move(*opened);
  Pager* const pager = &pager_database->pager();
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());

  PageNumber root;
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        session, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    root = index.root_page();
    EXPECT_EQ(PageNumber{2}, root);
    for (std::int64_t value = 63; value >= 0; --value) {
      std::array<SqlValue, 1> key{SqlValue::Integer(value)};
      RequireStatus(index.Insert(key));
    }
  }

  {
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *pager_database, root, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    bool present = TakeValue(cursor.First());
    std::int64_t expected = 0;
    while (present) {
      const ByteBuffer record = TakeValue(cursor.CopyPayload());
      const std::vector<SqlValue> values = TakeValue(DecodeRecord(record.view()));
      ASSERT_EQ(1U, values.size());
      EXPECT_EQ(expected, values[0].integer_value());
      ++expected;
      present = TakeValue(cursor.Next());
    }
    EXPECT_EQ(64, expected);
  }

  EXPECT_GT(vfs.total_subjournal_writes(), 0U);
  EXPECT_FALSE(vfs.journal_present());
  EXPECT_EQ(DatabaseLock::None, vfs.database_lock());
  ASSERT_TRUE(vfs.pathless_file_present());
  pager_database.reset();
  EXPECT_FALSE(vfs.pathless_file_present());
}

TEST(BtreeWriter, StoresEncodedPayloadSuffixOutsideTheComparisonPrefix) {
  test::WritePagerFixedVfs vfs{false};
  auto opened = BtreeDatabase::OpenEphemeral(
      vfs, PagerOptions{
               .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
               .cache_capacity_pages = 4,
           });
  ASSERT_TRUE(opened.has_value());
  std::unique_ptr<BtreeDatabase> pager_database = std::move(*opened);
  Pager* const pager = &pager_database->pager();
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());

  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Ascending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                       IndexNullPlacement::First},
  };
  struct RecordSpec {
    std::optional<std::string_view> text;
    std::int64_t number;
    std::size_t payload_size;
    std::byte fill;
  };
  const auto make_record = [](RecordSpec spec) {
    ByteBuffer payload{ByteCount{spec.payload_size}};
    std::ranges::fill(payload.mutable_view(), spec.fill);
    std::array<SqlValue, 3> values{
        spec.text.has_value() ? SqlValue::Text(std::string{*spec.text}) : SqlValue{},
        SqlValue::Integer(spec.number),
        SqlValue::Blob(std::move(payload)),
    };
    return TakeValue(EncodeRecord(values));
  };

  PageNumber root;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        session, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(), .all_field_count = 3U}));
    root = index.root_page();
    const ByteBuffer incomplete = TakeValue(EncodeRecord(std::array{SqlValue::Integer(1)}));
    const auto incomplete_insert = index.InsertEncoded(incomplete.view());
    ASSERT_FALSE(incomplete_insert.has_value());
    EXPECT_EQ(ErrorCode::Misuse, incomplete_insert.error().code());
    const auto incomplete_delete = index.DeleteEncoded(incomplete.view());
    ASSERT_FALSE(incomplete_delete.has_value());
    EXPECT_EQ(ErrorCode::Misuse, incomplete_delete.error().code());
    const std::array records{
        make_record(
            RecordSpec{.text = "beta", .number = 2, .payload_size = 12U, .fill = std::byte{0x22}}),
        make_record(RecordSpec{
            .text = "Alpha", .number = 1, .payload_size = 900U, .fill = std::byte{0x11}}),
        make_record(
            RecordSpec{.text = "alpha", .number = 3, .payload_size = 24U, .fill = std::byte{0x33}}),
        make_record(RecordSpec{
            .text = std::nullopt, .number = 0, .payload_size = 8U, .fill = std::byte{0x44}}),
    };
    for (const ByteBuffer& record : records) {
      RequireStatus(index.InsertEncoded(record.view()));
    }

    const ByteBuffer duplicate = make_record(
        RecordSpec{.text = "ALPHA", .number = 3, .payload_size = 1U, .fill = std::byte{0x7f}});
    const auto rejected = index.InsertEncoded(duplicate.view());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Constraint, rejected.error().code());

    const ByteBuffer removed = make_record(
        RecordSpec{.text = "aLpHa", .number = 3, .payload_size = 0U, .fill = std::byte{}});
    EXPECT_TRUE(TakeValue(index.DeleteEncoded(removed.view())));
    EXPECT_FALSE(TakeValue(index.DeleteEncoded(removed.view())));
  }

  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *pager_database, root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(), .all_field_count = 3U}));
  std::vector<std::pair<std::optional<std::string>, std::int64_t>> actual;
  bool present = TakeValue(cursor.First());
  while (present) {
    const ByteBuffer encoded = TakeValue(cursor.CopyPayload());
    const std::vector<SqlValue> fields = TakeValue(DecodeRecord(encoded.view()));
    ASSERT_EQ(3U, fields.size());
    std::optional<std::string> text;
    if (fields[0].type() != SqlValueType::Null) {
      const std::optional<Utf8View> value = fields[0].text_value();
      ASSERT_TRUE(value.has_value());
      text = std::string{value->bytes()};
    }
    const std::optional<std::int64_t> number = fields[1].integer_value();
    ASSERT_TRUE(number.has_value());
    actual.emplace_back(std::move(text), *number);
    present = TakeValue(cursor.Next());
  }
  EXPECT_EQ((std::vector<std::pair<std::optional<std::string>, std::int64_t>>{
                {std::string{"Alpha"}, 1},
                {std::string{"beta"}, 2},
                {std::nullopt, 0},
            }),
            actual);
}

TEST(BtreeWriter, FindsAndReplacesComparatorEquivalentEncodedRecords) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = TakeValue(BtreeDatabase::OpenEphemeral(
      vfs, PagerOptions{
               .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
               .cache_capacity_pages = 4,
           }));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());

  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{NoCaseCollation()},
  };
  const auto record = [](std::string_view key, std::int64_t payload) {
    const std::array<SqlValue, 2> values{
        SqlValue::Text(std::string{key}),
        SqlValue::Integer(payload),
    };
    return TakeValue(EncodeRecord(values));
  };
  const auto key = [](std::string_view value) {
    const std::array<SqlValue, 1> fields{
        SqlValue::Text(std::string{value}),
    };
    return TakeValue(EncodeRecord(fields));
  };

  PageNumber root;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        session, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(), .all_field_count = 2U}));
    root = index.root_page();
    const ByteBuffer original = record("Alpha", 1);
    RequireStatus(index.InsertEncoded(original.view()));
    const ByteBuffer equivalent = key("aLPHa");
    const ByteBuffer missing = key("beta");
    EXPECT_TRUE(TakeValue(index.ContainsEncoded(equivalent.view())));
    EXPECT_FALSE(TakeValue(index.ContainsEncoded(missing.view())));
    const ByteBuffer replacement = record("ALPHA", 2);
    RequireStatus(index.ReplaceEncoded(replacement.view()));
  }

  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *pager_database, root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(), .all_field_count = 2U}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  const ByteBuffer encoded = TakeValue(cursor.CopyPayload());
  const std::vector<SqlValue> fields = TakeValue(DecodeRecord(encoded.view()));
  ASSERT_EQ(2U, fields.size());
  const std::optional<Utf8View> text = fields[0].text_value();
  ASSERT_TRUE(text.has_value());
  EXPECT_EQ("ALPHA", text->bytes());
  EXPECT_EQ(2, fields[1].integer_value());
  EXPECT_FALSE(TakeValue(cursor.Next()));
}

TEST(BtreeWriter, PublishesEncodedUpsertOutcomesAndRetainsLegacyContracts) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> database = TakeValue(BtreeDatabase::OpenEphemeral(
      vfs, PagerOptions{
               .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
               .cache_capacity_pages = 4,
           }));
  RequireStatus(database->pager().BeginRead());
  RequireStatus(database->pager().BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  const std::array columns{IndexColumnOrder{NoCaseCollation()}};
  IndexBtreeWriter index = TakeValue(test::CreateIndexBtree(
      session, columns, IndexKeyShape{.key_field_count = 1U, .all_field_count = 2U}));
  const auto record = [](std::string_view key, std::int64_t payload) {
    return TakeValue(
        EncodeRecord(std::array{SqlValue::Text(std::string{key}), SqlValue::Integer(payload)}));
  };
  const ByteBuffer original = record("Alpha", 1);
  const ByteBuffer replacement = record("ALPHA", 2);
  const ByteBuffer missing = record("beta", 3);
  EXPECT_TRUE(TakeValue(index.InsertOrReplaceEncoded(original.view())));
  {
    IndexBtreeCursor peer = TakeValue(
        test::OpenIndexCursor(*database, index.root_page(), columns,
                              IndexKeyShape{.key_field_count = 1U, .all_field_count = 2U}));
    ASSERT_TRUE(TakeValue(peer.First()));
    EXPECT_FALSE(TakeValue(index.InsertIfAbsentEncoded(replacement.view())));
    EXPECT_FALSE(peer.HasMoved());
    EXPECT_TRUE(std::ranges::equal(original.view(), TakeValue(peer.CopyPayload()).view()));
  }
  EXPECT_FALSE(TakeValue(index.InsertOrReplaceEncoded(replacement.view())));
  const auto duplicate = index.InsertEncoded(original.view());
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate.error().code());
  const auto absent = index.ReplaceEncoded(missing.view());
  ASSERT_FALSE(absent.has_value());
  EXPECT_EQ(ErrorCode::NotFound, absent.error().code());
  EXPECT_TRUE(TakeValue(index.InsertOrReplaceEncoded(missing.view())));
  const ByteBuffer additional = record("gamma", 4);
  EXPECT_TRUE(TakeValue(index.InsertIfAbsentEncoded(additional.view())));
  EXPECT_TRUE(TakeValue(index.DeleteEncoded(additional.view())));

  IndexBtreeCursor cursor =
      TakeValue(test::OpenIndexCursor(*database, index.root_page(), columns,
                                      IndexKeyShape{.key_field_count = 1U, .all_field_count = 2U}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  EXPECT_TRUE(std::ranges::equal(replacement.view(), TakeValue(cursor.CopyPayload()).view()));
  ASSERT_TRUE(TakeValue(cursor.Next()));
  EXPECT_TRUE(std::ranges::equal(missing.view(), TakeValue(cursor.CopyPayload()).view()));
  EXPECT_FALSE(TakeValue(cursor.Next()));
}

TEST(BtreeWriter, RejectsMalformedEncodedUpsertsAndObsoleteOwners) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  const std::array columns{IndexColumnOrder{BinaryCollation()},
                           IndexColumnOrder{BinaryCollation()}};
  IndexBtreeWriter index = TakeValue(test::CreateIndexBtree(
      session, columns, IndexKeyShape{.key_field_count = 2U, .all_field_count = 2U}));
  const std::array operations{&IndexBtreeWriter::InsertOrReplaceEncoded,
                              &IndexBtreeWriter::InsertIfAbsentEncoded};
  const std::array malformed{std::byte{0xff}};
  const ByteBuffer incomplete = TakeValue(EncodeRecord(std::array{SqlValue::Integer(1)}));
  const ByteBuffer excessive = TakeValue(
      EncodeRecord(std::array{SqlValue::Integer(1), SqlValue::Integer(2), SqlValue::Integer(3)}));
  for (const auto operation : operations) {
    const auto malformed_result = (index.*operation)(malformed);
    ASSERT_FALSE(malformed_result.has_value());
    EXPECT_EQ(ErrorCode::Corruption, malformed_result.error().code());
    const auto incomplete_result = (index.*operation)(incomplete.view());
    ASSERT_FALSE(incomplete_result.has_value());
    EXPECT_EQ(ErrorCode::Misuse, incomplete_result.error().code());
    const auto excessive_result = (index.*operation)(excessive.view());
    ASSERT_FALSE(excessive_result.has_value());
    EXPECT_EQ(ErrorCode::Misuse, excessive_result.error().code());
  }
  EXPECT_FALSE(session.requires_rollback());
  const ByteBuffer valid =
      TakeValue(EncodeRecord(std::array{SqlValue::Integer(1), SqlValue::Integer(2)}));
  IndexBtreeWriter moved = std::move(index);
  for (const auto operation : operations) {
    const auto moved_result = (index.*operation)(valid.view());
    ASSERT_FALSE(moved_result.has_value());
    EXPECT_EQ(ErrorCode::Misuse, moved_result.error().code());
  }
  EXPECT_TRUE(TakeValue(moved.InsertOrReplaceEncoded(valid.view())));
  EXPECT_FALSE(TakeValue(moved.InsertIfAbsentEncoded(valid.view())));
  RequireStatus(pager.Rollback());
  RequireStatus(pager.BeginWrite());
  for (const auto operation : operations) {
    const auto stale_result = (moved.*operation)(valid.view());
    ASSERT_FALSE(stale_result.has_value());
    EXPECT_EQ(ErrorCode::SchemaChanged, stale_result.error().code());
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, ComparesBorrowedPrefixesAndDeletesTheLastIndexRecord) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = TakeValue(BtreeDatabase::OpenEphemeral(
      vfs, PagerOptions{
               .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
               .cache_capacity_pages = 64,
           }));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());

  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  PageNumber root;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        session, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(), .all_field_count = 3U}));
    root = index.root_page();
    EXPECT_FALSE(TakeValue(index.DeleteLast()));
    for (std::int64_t key = 0; key < 256; ++key) {
      ByteBuffer payload{ByteCount{key % 17 == 0 ? 700U : 32U}};
      std::ranges::fill(payload.mutable_view(),
                        static_cast<std::byte>(static_cast<std::uint8_t>(key)));
      const ByteBuffer record = TakeValue(EncodeRecord(std::array{
          SqlValue::Integer(key),
          SqlValue::Integer(key),
          SqlValue::Blob(std::move(payload)),
      }));
      RequireStatus(index.InsertEncoded(record.view()));
    }

    {
      IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
          *pager_database, root, columns,
          modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                       .all_field_count = 3U}));
      ASSERT_TRUE(TakeValue(cursor.Last()));
      const ByteBuffer smaller = TakeValue(EncodeRecord(std::array{SqlValue::Integer(254)}));
      const ByteBuffer equal = TakeValue(EncodeRecord(std::array{SqlValue::Integer(255)}));
      EXPECT_EQ(std::weak_ordering::greater,
                TakeValue(cursor.CompareCurrentRecordPrefix(
                    TakeValue(RecordView::Parse(smaller.view())), 1U)));
      EXPECT_EQ(std::weak_ordering::equivalent,
                TakeValue(cursor.CompareCurrentRecordPrefix(
                    TakeValue(RecordView::Parse(equal.view())), 1U)));
    }

    for (std::int64_t key = 255; key >= 128; --key) {
      SCOPED_TRACE(key);
      EXPECT_TRUE(TakeValue(index.DeleteLast()));
    }
  }

  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *pager_database, root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(), .all_field_count = 3U}));
  ASSERT_TRUE(TakeValue(cursor.Last()));
  const ByteBuffer last = TakeValue(cursor.CopyPayload());
  const RecordView record = TakeValue(RecordView::Parse(last.view()));
  EXPECT_EQ(127, TakeValue(record.field(0U)).integer_value());
}

TEST(BtreeWriter, AppendsEncodedSortedKeysThroughRetainedBulkCursor) {
  class CountingBinary final : public Collation {
   public:
    [[nodiscard]] std::string_view name() const noexcept override { return "counting-binary"; }
    [[nodiscard]] std::weak_ordering Compare(Utf8View left,
                                             Utf8View right) const noexcept override {
      ++comparisons;
      return BinaryCollation().Compare(left, right);
    }
    mutable std::size_t comparisons = 0;
  };
  constexpr std::int64_t kRowCount = 1'024;
  constexpr std::int64_t kFirstRowid = -kRowCount / 2;
  constexpr std::int64_t kRowsPerKey = 4;
  constexpr std::size_t kKeyWidth = 4;
  const auto key_for = [](std::int64_t ordinal) {
    const std::string digits = std::to_string(ordinal / kRowsPerKey);
    return std::string{"key"} + std::string(kKeyWidth - digits.size(), '0') + digits;
  };
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  CountingBinary collation;
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{collation},
      IndexColumnOrder{BinaryCollation()},
  };
  PageNumber root;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        session, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    root = index.root_page();
    {
      auto append = TakeValue(index.OpenAppendCursor());
      for (std::int64_t ordinal = 0; ordinal < kRowCount; ++ordinal) {
        const ByteBuffer encoded = TakeValue(EncodeRecord(std::array{
            SqlValue::Text(key_for(ordinal)),
            SqlValue::Integer(kFirstRowid + ordinal),
        }));
        RequireStatus(append.AppendSorted(TakeValue(RecordView::Parse(encoded.view()))));
      }
      EXPECT_EQ(0U, collation.comparisons);
    }
  }
  RequireStatus(pager->Commit());
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *pager_database, root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  for (std::int64_t ordinal = 0; ordinal < kRowCount; ++ordinal) {
    const ByteBuffer encoded = TakeValue(cursor.CopyPayload());
    const RecordView record = TakeValue(RecordView::Parse(encoded.view()));
    const auto key = TakeValue(record.field(0U)).text_value();
    ASSERT_TRUE(key.has_value());
    EXPECT_EQ(key_for(ordinal), key->bytes());
    EXPECT_EQ(kFirstRowid + ordinal, TakeValue(record.field(1U)).integer_value());
    EXPECT_EQ(ordinal + 1 < kRowCount, TakeValue(cursor.Next()));
  }
  ASSERT_NE(nullptr, pager->header());
  const auto geometry = TakeValue(
      BtreePageGeometry::Create(pager->header()->page_size(), pager->header()->usable_size()));
  std::vector<std::size_t> leaf_cells;
  std::vector<std::size_t> interior_cells;
  const auto visit = [&](auto&& self, PageNumber number) -> void {
    const auto pin = TakeValue(pager->ReadPage(number));
    const auto page = TakeValue(BtreePageView::Parse(pin.frame().bytes(), number, geometry));
    if (page.is_leaf()) {
      leaf_cells.push_back(page.cell_count());
      return;
    }
    interior_cells.push_back(page.cell_count());
    for (std::size_t cell = 0; cell < page.cell_count(); ++cell) {
      const auto child = TakeValue(page.cell(cell)).left_child();
      ASSERT_TRUE(child.has_value());
      self(self, *child);
    }
    const auto right = page.rightmost_child();
    ASSERT_TRUE(right.has_value());
    self(self, *right);
  };
  visit(visit, root);
  EXPECT_EQ((std::vector<std::size_t>{1, 26, 2}), interior_cells);
  EXPECT_EQ((std::vector<std::size_t>{33, 33, 33, 33, 33, 33, 33, 33, 33, 33, 33, 35, 36, 36, 36,
                                      36, 36, 36, 34, 33, 33, 33, 33, 33, 33, 33, 33, 33, 32, 18}),
            leaf_cells);
}

TEST(BtreeWriter, ValidatesAppendShapeMovesAndEmptyRootAdmission) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
  RequireStatus(session.InitializeDatabase());
  const std::array columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
      session, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  const ByteBuffer invalid = TakeValue(EncodeRecord(std::array{SqlValue::Integer(1)}));
  const ByteBuffer valid =
      TakeValue(EncodeRecord(std::array{SqlValue::Integer(1), SqlValue::Integer(-1)}));
  {
    auto cursor = TakeValue(index.OpenAppendCursor());
    const auto rejected = cursor.AppendSorted(TakeValue(RecordView::Parse(invalid.view())));
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Misuse, rejected.error().code());
    EXPECT_FALSE(index.requires_rollback());
    auto moved = std::move(cursor);
    const auto moved_from = cursor.AppendSorted(TakeValue(RecordView::Parse(valid.view())));
    ASSERT_FALSE(moved_from.has_value());
    EXPECT_EQ(ErrorCode::Misuse, moved_from.error().code());
    RequireStatus(moved.AppendSorted(TakeValue(RecordView::Parse(valid.view()))));
  }
  const auto nonempty = index.OpenAppendCursor();
  ASSERT_FALSE(nonempty.has_value());
  EXPECT_EQ(ErrorCode::Misuse, nonempty.error().code());
}

TEST(BtreeWriter, RetainsAppendOwnershipUntilReleasedForCommit) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  std::optional<IndexBtreeAppendCursor> cursor;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    const std::array columns{IndexColumnOrder{BinaryCollation()}};
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        session, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    cursor.emplace(TakeValue(index.OpenAppendCursor()));
  }
  const ByteBuffer encoded = TakeValue(EncodeRecord(std::array{SqlValue::Integer(1)}));
  RequireStatus(cursor->AppendSorted(TakeValue(RecordView::Parse(encoded.view()))));
  const auto pinned = pager->Commit();
  ASSERT_FALSE(pinned.has_value());
  EXPECT_EQ(ErrorCode::Busy, pinned.error().code());
  cursor.reset();
  RequireStatus(pager->Commit());
}

TEST(BtreeWriter, AppendsBorrowedOverflowRecordsWithBoundedRetainedPins) {
  constexpr std::int64_t kRowCount = 24;
  constexpr std::size_t kPayloadSize = 1'400;
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 4U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  const std::array columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  PageNumber root;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        session, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    root = index.root_page();
    auto cursor = TakeValue(index.OpenAppendCursor());
    for (std::int64_t rowid = 0; rowid < kRowCount; ++rowid) {
      const ByteBuffer encoded = TakeValue(EncodeRecord(std::array{
          SqlValue::Blob(FilledBuffer(kPayloadSize, std::byte{0x41})),
          SqlValue::Integer(rowid),
      }));
      RequireStatus(cursor.AppendSorted(TakeValue(RecordView::Parse(encoded.view()))));
    }
  }
  RequireStatus(pager->Commit());
  IndexBtreeCursor reader = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *pager_database, root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  ASSERT_TRUE(TakeValue(reader.First()));
  for (std::int64_t rowid = 0; rowid < kRowCount; ++rowid) {
    const ByteBuffer encoded = TakeValue(reader.CopyPayload());
    const RecordView record = TakeValue(RecordView::Parse(encoded.view()));
    const auto payload = TakeValue(record.field(0U)).blob_value();
    ASSERT_TRUE(payload.has_value());
    ASSERT_EQ(kPayloadSize, payload->size());
    EXPECT_TRUE(std::ranges::all_of(*payload, [](std::byte b) { return b == std::byte{0x41}; }));
    EXPECT_EQ(rowid, TakeValue(record.field(1U)).integer_value());
    EXPECT_EQ(rowid + 1 < kRowCount, TakeValue(reader.Next()));
  }
}

TEST(BtreeWriter, IgnoresInvalidUnusedOverflowLinksInEncodedLookup) {
  for (const std::size_t size : {200U, 1'400U}) {
    const OverflowFixture fixture = MakeOverflowFixture(BtreePageType::LeafIndex, size);
    ASSERT_EQ(size == 200U, fixture.overflow_pages.size() == 1U);
    for (const std::uint32_t next : UnusedOverflowLinks(fixture)) {
      SCOPED_TRACE(size);
      SCOPED_TRACE(next);
      const ByteBuffer image = WithOverflowLink(fixture, fixture.overflow_pages.back(), next);
      test::WritePagerFixedVfs vfs{false};
      vfs.LoadDatabase(image.view());
      std::unique_ptr<BtreeDatabase> pager_database =
          test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
      Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
      ASSERT_NE(nullptr, pager);
      RequireStatus(pager->BeginRead());
      RequireStatus(pager->BeginWrite());
      const std::array<IndexColumnOrder, 2> columns{
          IndexColumnOrder{BinaryCollation()},
          IndexColumnOrder{BinaryCollation()},
      };
      const std::array key{SqlValue::Text(std::string(size, 'm'))};
      const ByteBuffer missing = TakeValue(
          EncodeRecord(std::array{SqlValue::Text(std::string(size, 'n')), SqlValue::Integer(7)}));
      {
        BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
        IndexBtreeWriter index = TakeValue(modern_sqlite::test::OpenIndexBtree(
            session, fixture.root_page, columns,
            modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                         .all_field_count = (columns).size()}));
        const std::size_t writes = vfs.total_database_writes();
        EXPECT_TRUE(TakeValue(index.ContainsEncoded(fixture.record.view())));
        EXPECT_FALSE(TakeValue(index.ContainsEncoded(missing.view())));
        EXPECT_EQ(std::optional<std::int64_t>{7}, TakeValue(index.FindPrefixRowId(key)));
        EXPECT_EQ(writes, vfs.total_database_writes());
        EXPECT_FALSE(index.requires_rollback());
        const auto duplicate = index.InsertEncoded(fixture.record.view());
        ASSERT_FALSE(duplicate.has_value());
        EXPECT_EQ(ErrorCode::Constraint, duplicate.error().code());
        EXPECT_FALSE(index.requires_rollback());
        RequireStatus(index.ReplaceEncoded(fixture.record.view()));
        EXPECT_EQ(std::optional<std::int64_t>{7}, TakeValue(index.FindPrefixRowId(key)));
        EXPECT_TRUE(TakeValue(index.DeleteEncoded(fixture.record.view())));
        EXPECT_FALSE(TakeValue(index.DeleteEncoded(fixture.record.view())));
        RequireStatus(index.InsertEncoded(fixture.record.view()));
        EXPECT_TRUE(TakeValue(index.ContainsEncoded(fixture.record.view())));
      }
      RequireStatus(pager->Rollback());
      EXPECT_TRUE(std::ranges::equal(image.view(), vfs.database_bytes()));
      RequireStatus(pager->EndRead());
    }
  }
}

TEST(BtreeWriter, ReadsAndMutatesRowsWithoutConsumingUnusedFinalOverflowLinks) {
  for (const std::size_t size : {600U, 1'400U}) {
    const OverflowFixture fixture = MakeOverflowFixture(BtreePageType::LeafTable, size);
    ASSERT_EQ(size == 600U, fixture.overflow_pages.size() == 1U);
    for (const std::uint32_t next : UnusedOverflowLinks(fixture)) {
      SCOPED_TRACE(next);
      const ByteBuffer image = WithOverflowLink(fixture, fixture.overflow_pages.back(), next);
      test::WritePagerFixedVfs vfs{false};
      vfs.LoadDatabase(image.view());
      std::unique_ptr<BtreeDatabase> pager_database =
          test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
      Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
      ASSERT_NE(nullptr, pager);
      RequireStatus(pager->BeginRead());
      RequireStatus(pager->BeginWrite());
      ByteBuffer replacement = ByteBuffer::CopyOf(fixture.record.view());
      replacement.mutable_view().back() = std::byte{8};
      {
        BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
        TableBtreeWriter table = TakeValue(session.OpenTableBtree(fixture.root_page));
        TableBtreeMutationCursor cursor = TakeValue(table.OpenMutationCursor());
        ASSERT_TRUE(TakeValue(cursor.First()));
        const std::size_t writes = vfs.total_database_writes();
        const TableBtreeMutationRow row = TakeValue(cursor.row());
        EXPECT_EQ(7, row.rowid);
        EXPECT_TRUE(std::ranges::equal(fixture.record.view(), row.payload));
        EXPECT_TRUE(std::ranges::equal(fixture.record.view(), TakeValue(cursor.row()).payload));
        EXPECT_EQ(writes, vfs.total_database_writes());
        EXPECT_FALSE(table.requires_rollback());
        RequireStatus(cursor.ReplaceCurrent(replacement.view()));
        EXPECT_TRUE(std::ranges::equal(replacement.view(), TakeValue(cursor.row()).payload));
        EXPECT_FALSE(TakeValue(cursor.DeleteAndNext()));
        EXPECT_FALSE(cursor.valid());
      }
      RequireStatus(pager->Rollback());
      EXPECT_TRUE(std::ranges::equal(image.view(), vfs.database_bytes()));
      RequireStatus(pager->EndRead());
    }
  }
}

TEST(BtreeWriter, RejectsConsumedInvalidOverflowLinksWithoutPoisoningTheTransaction) {
  for (const BtreePageType type : {BtreePageType::LeafIndex, BtreePageType::LeafTable}) {
    const OverflowFixture fixture = MakeOverflowFixture(type, 1'400U);
    ASSERT_GT(fixture.overflow_pages.size(), 1U);
    const std::array<std::uint32_t, 4> invalid{
        0U,
        0xffffffffU,
        fixture.geometry.locking_page().value(),
        static_cast<std::uint32_t>(
            fixture.image.size().value() / fixture.geometry.page_size().value() + 1U),
    };
    for (const std::uint32_t next : invalid) {
      SCOPED_TRACE(static_cast<std::uint8_t>(type));
      SCOPED_TRACE(next);
      const ByteBuffer image = WithOverflowLink(fixture, fixture.overflow_pages.front(), next);
      test::WritePagerFixedVfs vfs{false};
      vfs.LoadDatabase(image.view());
      std::unique_ptr<BtreeDatabase> pager_database =
          test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
      Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
      ASSERT_NE(nullptr, pager);
      RequireStatus(pager->BeginRead());
      RequireStatus(pager->BeginWrite());
      {
        BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
        if (type == BtreePageType::LeafIndex) {
          const std::array<IndexColumnOrder, 2> columns{
              IndexColumnOrder{BinaryCollation()},
              IndexColumnOrder{BinaryCollation()},
          };
          IndexBtreeWriter index = TakeValue(modern_sqlite::test::OpenIndexBtree(
              session, fixture.root_page, columns,
              modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                           .all_field_count = (columns).size()}));
          const auto found = index.ContainsEncoded(fixture.record.view());
          ASSERT_FALSE(found.has_value());
          EXPECT_EQ(ErrorCode::Corruption, found.error().code());
        } else {
          TableBtreeWriter table = TakeValue(session.OpenTableBtree(fixture.root_page));
          TableBtreeMutationCursor cursor = TakeValue(table.OpenMutationCursor());
          ASSERT_TRUE(TakeValue(cursor.First()));
          const auto row = cursor.row();
          ASSERT_FALSE(row.has_value());
          EXPECT_EQ(ErrorCode::Corruption, row.error().code());
          EXPECT_FALSE(cursor.valid());
        }
        EXPECT_FALSE(session.requires_rollback());
      }
      RequireStatus(pager->Rollback());
      EXPECT_TRUE(std::ranges::equal(image.view(), vfs.database_bytes()));
      RequireStatus(pager->EndRead());
    }
  }
}

TEST(BtreeWriter, ReturnsLateOverflowIoFailureAndReleasesPinsForRetry) {
  const OverflowFixture fixture = MakeOverflowFixture(BtreePageType::LeafIndex, 1'400U);
  ASSERT_GT(fixture.overflow_pages.size(), 1U);
  const ByteBuffer image = WithOverflowLink(fixture, fixture.overflow_pages.back(), 0xffffffffU);
  test::WritePagerFixedVfs vfs{false};
  vfs.LoadDatabase(image.view());
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    const std::array<IndexColumnOrder, 2> columns{
        IndexColumnOrder{BinaryCollation()},
        IndexColumnOrder{BinaryCollation()},
    };
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::OpenIndexBtree(
        session, fixture.root_page, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    static_cast<void>(TakeValue(pager->ReadPage(fixture.root_page)));
    vfs.FailDatabaseReadAfter(fixture.overflow_pages.size() - 1U, ErrorCode::Io);
    const auto failed = index.ContainsEncoded(fixture.record.view());
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_FALSE(index.requires_rollback());
    EXPECT_TRUE(TakeValue(index.ContainsEncoded(fixture.record.view())));
  }
  RequireStatus(pager->Rollback());
  EXPECT_TRUE(std::ranges::equal(image.view(), vfs.database_bytes()));
  RequireStatus(pager->EndRead());
}

TEST(BtreeWriter, SplitsRebalancesAndDeletesEncodedPrefixRecords) {
  test::WritePagerFixedVfs vfs{false};
  auto opened = BtreeDatabase::OpenEphemeral(
      vfs, PagerOptions{
               .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
               .cache_capacity_pages = 4,
           });
  ASSERT_TRUE(opened.has_value());
  std::unique_ptr<BtreeDatabase> pager_database = std::move(*opened);
  Pager* const pager = &pager_database->pager();
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());

  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  struct RecordSpec {
    std::int64_t key;
    std::size_t payload_size;
  };
  const auto make_record = [](RecordSpec spec) {
    ByteBuffer payload{ByteCount{spec.payload_size}};
    std::ranges::fill(payload.mutable_view(),
                      static_cast<std::byte>(static_cast<std::uint8_t>(spec.key)));
    std::array<SqlValue, 2> values{
        SqlValue::Integer(spec.key),
        SqlValue::Blob(std::move(payload)),
    };
    return TakeValue(EncodeRecord(values));
  };

  PageNumber root;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        session, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(), .all_field_count = 2U}));
    root = index.root_page();
    for (std::int64_t key = 127; key >= 0; --key) {
      const ByteBuffer record =
          make_record(RecordSpec{.key = key, .payload_size = key % 17 == 0 ? 700U : 80U});
      RequireStatus(index.InsertEncoded(record.view()));
    }
    for (std::int64_t key = 0; key < 128; ++key) {
      const ByteBuffer record =
          make_record(RecordSpec{.key = key, .payload_size = key % 11 == 0 ? 900U : 32U});
      EXPECT_FALSE(TakeValue(index.InsertOrReplaceEncoded(record.view())));
    }
    const ByteBuffer additional = make_record(RecordSpec{.key = 128, .payload_size = 700U});
    EXPECT_TRUE(TakeValue(index.InsertOrReplaceEncoded(additional.view())));
    EXPECT_TRUE(TakeValue(index.DeleteEncoded(additional.view())));
    for (std::int64_t key = 0; key < 128; key += 2) {
      const ByteBuffer key_only = make_record(RecordSpec{.key = key, .payload_size = 0U});
      EXPECT_TRUE(TakeValue(index.DeleteEncoded(key_only.view())));
    }
    const std::array malformed{std::byte{0xff}};
    EXPECT_FALSE(index.InsertEncoded(malformed).has_value());
    EXPECT_FALSE(index.DeleteEncoded(malformed).has_value());
  }

  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *pager_database, root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(), .all_field_count = 2U}));
  bool present = TakeValue(cursor.First());
  std::int64_t expected = 1;
  while (present) {
    const ByteBuffer encoded = TakeValue(cursor.CopyPayload());
    const std::vector<SqlValue> fields = TakeValue(DecodeRecord(encoded.view()));
    ASSERT_EQ(2U, fields.size());
    EXPECT_EQ(expected, fields[0].integer_value());
    expected += 2;
    present = TakeValue(cursor.Next());
  }
  EXPECT_EQ(129, expected);
}

TEST(BtreeWriter, InitializesDatabaseAndCoordinatesTypedWriters) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
  const auto duplicate_session = BtreeWriteSession::Open(*pager_database);
  ASSERT_FALSE(duplicate_session.has_value());
  EXPECT_EQ(ErrorCode::Locked, duplicate_session.error().code());
  RequireStatus(session.InitializeDatabase(BtreeDatabaseOptions{
      .reserved_bytes = ByteCount{8},
      .schema_format = DatabaseSchemaFormat::Four,
      .text_encoding = DatabaseTextEncoding::Utf8,
  }));

  {
    const auto page_one = TakeValue(pager->ReadPage(PageNumber{1}));
    const ByteView bytes = page_one.frame().bytes();
    EXPECT_EQ(std::byte{8}, bytes[20]);
    EXPECT_EQ(1U, Load32(bytes, 28U));
    EXPECT_EQ(4U, Load32(bytes, 44U));
    EXPECT_EQ(1U, Load32(bytes, 56U));
    const BtreePageGeometry geometry =
        TakeValue(BtreePageGeometry::Create(ByteCount{512}, ByteCount{504}));
    const BtreePageView root = TakeValue(BtreePageView::Parse(bytes, PageNumber{1}, geometry));
    EXPECT_EQ(BtreePageType::LeafTable, root.type());
  }

  TableBtreeWriter table = TakeValue(session.CreateTableBtree());
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  const std::uint32_t pages_before_invalid_metadata = pager->page_count();
  const auto invalid_index = modern_sqlite::test::CreateIndexBtree(
      session, std::span<const IndexColumnOrder>{},
      modern_sqlite::IndexKeyShape{
          .key_field_count = (std::span<const IndexColumnOrder>{}).size(),
          .all_field_count = (std::span<const IndexColumnOrder>{}).size()});
  ASSERT_FALSE(invalid_index.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid_index.error().code());
  EXPECT_EQ(pages_before_invalid_metadata, pager->page_count());
  IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
      session, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  const PageNumber table_root = table.root_page();
  const PageNumber index_root = index.root_page();

  const std::array payload_one{std::byte{0x11}, std::byte{0x12}};
  const std::array payload_two{std::byte{0x21}, std::byte{0x22}};
  RequireStatus(table.Insert(2, payload_two));
  RequireStatus(table.Insert(1, payload_one));
  EXPECT_TRUE(TakeValue(table.Delete(2)));
  EXPECT_FALSE(TakeValue(table.Delete(2)));

  std::array<SqlValue, 1> key_one{SqlValue::Integer(1)};
  std::array<SqlValue, 1> key_two{SqlValue::Integer(2)};
  RequireStatus(index.Insert(key_two));
  RequireStatus(index.Insert(key_one));
  const auto duplicate = index.Insert(key_one);
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate.error().code());
  EXPECT_TRUE(TakeValue(index.Delete(key_two)));
  EXPECT_FALSE(TakeValue(index.Delete(key_two)));

  EXPECT_EQ(1U, TakeValue(table.Clear()));
  EXPECT_EQ(1U, TakeValue(index.Clear()));
  EXPECT_FALSE(session.requires_rollback());
  EXPECT_FALSE(table.requires_rollback());
  EXPECT_FALSE(index.requires_rollback());

  TableBtreeWriter stale_table = TakeValue(session.OpenTableBtree(table_root));
  IndexBtreeWriter stale_index = TakeValue(modern_sqlite::test::OpenIndexBtree(
      session, index_root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  RequireStatus(table.Drop());
  RequireStatus(index.Drop());
  const auto stale_table_clear = stale_table.Clear();
  const auto stale_index_clear = stale_index.Clear();
  ASSERT_FALSE(stale_table_clear.has_value());
  ASSERT_FALSE(stale_index_clear.has_value());
  EXPECT_EQ(ErrorCode::SchemaChanged, stale_table_clear.error().code());
  EXPECT_EQ(ErrorCode::SchemaChanged, stale_index_clear.error().code());

  RequireStatus(pager->Rollback());
}

TEST(BtreeWriter, FindsIndexPrefixRowidsAndRejectsMalformedSuffixes) {
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 512U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
  RequireStatus(session.InitializeDatabase());

  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
      session, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  std::array<SqlValue, 2> first{SqlValue::Text("key"), SqlValue::Integer(7)};
  std::array<SqlValue, 2> second{SqlValue::Text("key"), SqlValue::Integer(9)};
  std::array<SqlValue, 2> other{SqlValue::Text("other"), SqlValue::Integer(5)};
  std::array<SqlValue, 2> malformed{SqlValue::Text("bad"), SqlValue::Text("rowid")};
  RequireStatus(index.Insert(first));
  RequireStatus(index.Insert(second));
  RequireStatus(index.Insert(other));
  RequireStatus(index.Insert(malformed));

  std::array<SqlValue, 1> key{SqlValue::Text("key")};
  EXPECT_EQ(std::optional<std::int64_t>{7}, TakeValue(index.FindPrefixRowId(key)));
  std::array<SqlValue, 1> missing{SqlValue::Text("missing")};
  EXPECT_FALSE(TakeValue(index.FindPrefixRowId(missing)).has_value());

  std::array<SqlValue, 1> bad{SqlValue::Text("bad")};
  const auto invalid = index.FindPrefixRowId(bad);
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ErrorCode::Corruption, invalid.error().code());
}

TEST(BtreeWriter, ReadsMutationPayloadRangesWithoutAssemblingCompleteRows) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 4U);
  ASSERT_NE(nullptr, database);
  RequireStatus(database->pager().BeginRead());
  RequireStatus(database->pager().BeginWrite());
  PageNumber root;
  const ByteBuffer bytes = FilledBuffer(3'000U, std::byte{0x5a});
  {
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    auto table = TakeValue(session.CreateTableBtree());
    root = table.root_page();
    RequireStatus(table.Insert(7, bytes.view()));
  }
  RequireStatus(database->pager().Commit());
  RequireStatus(database->pager().EndRead());
  database.reset();
  database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 4U);
  ASSERT_NE(nullptr, database);
  RequireStatus(database->pager().BeginRead());
  RequireStatus(database->pager().BeginWrite());
  {
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    auto table = TakeValue(session.OpenTableBtree(root));
    auto cursor = TakeValue(table.OpenMutationCursor());
    ASSERT_TRUE(TakeValue(cursor.First()));
    EXPECT_EQ(7, TakeValue(cursor.rowid()));
    const auto payload = TakeValue(cursor.payload());
    EXPECT_EQ(bytes.size(), payload.size());
    ASSERT_FALSE(payload.is_fully_local());
    {
      auto reader = TakeValue(TableBtreeCursor::Open(*database, root));
      ASSERT_TRUE(TakeValue(reader.First()));
      EXPECT_EQ(TakeValue(reader.payload_offset()), TakeValue(cursor.payload_offset()));
    }
    const auto reads = vfs.total_database_reads();
    const auto pins = database->pager().cache_pin_count();
    std::array<std::byte, 1> output{};
    vfs.FailDatabaseReadAfter(0U, ErrorCode::Io);
    const auto failed = cursor.ReadPayload(ByteOffset{payload.local_bytes().size()}, output);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_TRUE(cursor.valid());
    EXPECT_EQ(reads + 1U, vfs.total_database_reads());
    EXPECT_EQ(pins, database->pager().cache_pin_count());
    RequireStatus(cursor.ReadPayload(ByteOffset{payload.local_bytes().size()}, output));
    EXPECT_EQ(std::byte{0x5a}, output.front());
    const auto outside = cursor.ReadPayload(ByteOffset{bytes.size().value()}, output);
    ASSERT_FALSE(outside.has_value());
    EXPECT_EQ(ErrorCode::OutOfRange, outside.error().code());
    EXPECT_TRUE(cursor.valid());
    EXPECT_EQ(7, TakeValue(cursor.rowid()));
  }
  RequireStatus(database->pager().Rollback());
  RequireStatus(database->pager().EndRead());
}

TEST(BtreeWriter, OnePassCursorDeletesCurrentRowsWithoutSkippingSuccessors) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());
  for (std::int64_t rowid = 1; rowid <= 128; ++rowid) {
    ByteBuffer payload{ByteCount{380}};
    std::ranges::fill(payload.mutable_view(),
                      static_cast<std::byte>(static_cast<std::uint8_t>(rowid)));
    RequireStatus(table.Insert(rowid, payload.view()));
  }

  std::uint64_t deleted = 0;
  {
    TableBtreeMutationCursor opened = TakeValue(table.OpenMutationCursor());
    TableBtreeMutationCursor cursor = std::move(opened);
    // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    const auto moved_from = opened.First();
    // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    ASSERT_FALSE(moved_from.has_value());
    EXPECT_EQ(ErrorCode::Misuse, moved_from.error().code());
    ASSERT_TRUE(TakeValue(cursor.First()));
    while (cursor.valid()) {
      const TableBtreeMutationRow row = TakeValue(cursor.row());
      const auto expected_rowid = static_cast<std::int64_t>(deleted) + 1;
      EXPECT_EQ(expected_rowid, row.rowid);
      ASSERT_EQ(380U, row.payload.size());
      EXPECT_EQ(static_cast<std::byte>(static_cast<std::uint8_t>(expected_rowid)), row.payload[0]);
      ++deleted;
      const bool has_next = TakeValue(cursor.DeleteAndNext());
      EXPECT_EQ(deleted < 128U, has_next);
    }
  }
  EXPECT_EQ(128U, deleted);
  {
    TableBtreeMutationCursor empty = TakeValue(table.OpenMutationCursor());
    EXPECT_FALSE(TakeValue(empty.First()));
    const auto row = empty.row();
    const auto deleted_empty = empty.DeleteAndNext();
    ASSERT_FALSE(row.has_value());
    ASSERT_FALSE(deleted_empty.has_value());
    EXPECT_EQ(ErrorCode::Misuse, row.error().code());
    EXPECT_EQ(ErrorCode::Misuse, deleted_empty.error().code());
  }
  EXPECT_EQ(0U, TakeValue(table.Clear()));
  RequireStatus(pager->Rollback());
}

TEST(BtreeWriter, OnePassCursorReplacesCurrentRowsWithoutLosingPosition) {
  test::WritePagerMemoryVfs<test::kWritePagerFileCapacity> vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());

  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());
  const PageNumber root_page = table.root_page();
  constexpr std::int64_t kRowCount = 24;
  for (std::int64_t rowid = 1; rowid <= kRowCount; ++rowid) {
    const ByteBuffer payload = FilledBuffer(380U, std::byte{0x11});
    RequireStatus(table.Insert(rowid, payload.view()));
  }

  std::int64_t expected_rowid = 1;
  {
    TableBtreeMutationCursor cursor = TakeValue(table.OpenMutationCursor());
    ASSERT_TRUE(TakeValue(cursor.First()));
    while (cursor.valid()) {
      const TableBtreeMutationRow before = TakeValue(cursor.row());
      ASSERT_EQ(expected_rowid, before.rowid);
      const std::size_t size =
          expected_rowid % 3 == 0 ? 2'000U : (expected_rowid % 3 == 1 ? 380U : 32U);
      const auto fill = ReplacementFill(expected_rowid);
      const ByteBuffer replacement = FilledBuffer(size, fill);
      RequireStatus(cursor.ReplaceCurrent(replacement.view()));

      const TableBtreeMutationRow after = TakeValue(cursor.row());
      EXPECT_EQ(expected_rowid, after.rowid);
      ASSERT_EQ(size, after.payload.size());
      EXPECT_TRUE(
          std::ranges::all_of(after.payload, [fill](std::byte value) { return value == fill; }));
      ++expected_rowid;
      EXPECT_EQ(expected_rowid <= kRowCount, TakeValue(cursor.Next()));
    }
  }
  EXPECT_EQ(kRowCount + 1, expected_rowid);
  RequireStatus(pager->Commit());
  {
    TableBtreeCursor reader = TakeValue(TableBtreeCursor::Open(*pager_database, root_page));
    ASSERT_TRUE(TakeValue(reader.First()));
    expected_rowid = 1;
    do {
      EXPECT_EQ(expected_rowid, TakeValue(reader.rowid()));
      const std::size_t size =
          expected_rowid % 3 == 0 ? 2'000U : (expected_rowid % 3 == 1 ? 380U : 32U);
      const auto fill = ReplacementFill(expected_rowid);
      const ByteBuffer payload = TakeValue(reader.CopyPayload());
      ASSERT_EQ(size, payload.size().value());
      EXPECT_TRUE(
          std::ranges::all_of(payload.view(), [fill](std::byte value) { return value == fill; }));
      ++expected_rowid;
    } while (TakeValue(reader.Next()));
  }
  EXPECT_EQ(kRowCount + 1, expected_rowid);
  RequireStatus(pager->EndRead());
}

TEST(BtreeWriter, SavesReadAndWritableTablePeersBeforeInsertionAndResumesAtSuccessor) {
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
    RequireStatus(table.Insert(3, record.view()));
    if (writable_peer) {
      TableBtreeMutationCursor cursor = TakeValue(table.OpenMutationCursor());
      ASSERT_TRUE(TakeValue(cursor.First()));

      const auto inserted = table.Insert(2, record.view());

      ASSERT_TRUE(inserted.has_value());
      EXPECT_EQ(0U, pager.cache_pin_count());
      ASSERT_TRUE(TakeValue(cursor.Next()));
      EXPECT_EQ(2, TakeValue(cursor.row()).rowid);
    } else {
      TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database, table.root_page()));
      ASSERT_TRUE(TakeValue(cursor.First()));

      const auto inserted = table.Insert(2, record.view());

      ASSERT_TRUE(inserted.has_value());
      EXPECT_EQ(0U, pager.cache_pin_count());
      ASSERT_TRUE(TakeValue(cursor.Next()));
      EXPECT_EQ(2, TakeValue(cursor.rowid()));
    }
    RequireStatus(pager.Rollback());
  }
}

TEST(BtreeWriter, RestoresDeletedTablePeersWithNativeDirectionalAndRepeatedSkips) {
  struct Deletion {
    std::int64_t rowid;
    std::optional<std::int64_t> next;
    std::optional<std::int64_t> previous;
  };
  constexpr std::array cases{
      Deletion{1, 3, std::nullopt},
      Deletion{3, 5, 1},
      Deletion{5, 7, 3},
  };
  for (const auto& deletion : cases) {
    SCOPED_TRACE(deletion.rowid);
    for (const bool reverse : {false, true}) {
      SCOPED_TRACE(reverse);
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
      for (const std::int64_t rowid : {1, 3, 5}) {
        RequireStatus(table.Insert(rowid, record.view()));
      }
      {
        TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database, table.root_page()));
        ASSERT_TRUE(TakeValue(cursor.Seek(deletion.rowid, BtreeSeekMode::Equal)));
        std::optional<TableBtreeMutationCursor> writable;
        if (!reverse) {
          writable.emplace(TakeValue(table.OpenMutationCursor()));
          ASSERT_TRUE(TakeValue(writable->First()));
          while (TakeValue(writable->row()).rowid != deletion.rowid) {
            ASSERT_TRUE(TakeValue(writable->Next()));
          }
        }
        ASSERT_TRUE(TakeValue(table.Delete(deletion.rowid)));
        EXPECT_TRUE(cursor.HasMoved());
        EXPECT_FALSE(TakeValue(cursor.RestorePosition()));
        EXPECT_TRUE(cursor.HasPosition());
        if (writable.has_value()) {
          EXPECT_TRUE(writable->HasMoved());
          EXPECT_FALSE(TakeValue(writable->RestorePosition()));
          EXPECT_TRUE(writable->HasPosition());
        }
        RequireStatus(table.Insert(7, record.view()));
        EXPECT_TRUE(cursor.HasMoved());
        const auto expected = reverse ? deletion.previous : deletion.next;
        const bool positioned = TakeValue(reverse ? cursor.Previous() : cursor.Next());
        ASSERT_EQ(expected.has_value(), positioned);
        if (expected.has_value()) {
          EXPECT_EQ(*expected, TakeValue(cursor.rowid()));
        }
        if (writable.has_value()) {
          ASSERT_TRUE(TakeValue(writable->Next()));
          EXPECT_EQ(*deletion.next, TakeValue(writable->row()).rowid);
        }
      }
      RequireStatus(pager.Rollback());
    }
  }
}

TEST(BtreeWriter, RestoresSavedPageOneBeforeRetainedMutationHeaderSnapshot) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter table = TakeValue(session.OpenTableBtree(PageNumber{1}));
  const ByteBuffer record = TakeValue(EncodeRecord(std::array{SqlValue::Integer(1)}));
  RequireStatus(table.Insert(1, record.view()));
  RequireStatus(table.Insert(3, record.view()));
  {
    TableBtreeMutationCursor cursor = TakeValue(table.OpenMutationCursor());
    ASSERT_TRUE(TakeValue(cursor.First()));
    RequireStatus(table.Insert(2, record.view()));
    EXPECT_TRUE(cursor.HasMoved());
    RequireStatus(cursor.ReplaceCurrent(record.view()));
    EXPECT_TRUE(cursor.valid());
    EXPECT_EQ(1, TakeValue(cursor.row()).rowid);
    EXPECT_GT(pager.cache_pin_count(), 0U);
    RequireStatus(table.Insert(4, record.view()));
    EXPECT_TRUE(cursor.HasMoved());
    ASSERT_TRUE(TakeValue(cursor.DeleteAndNext()));
    EXPECT_EQ(2, TakeValue(cursor.row()).rowid);
    EXPECT_GT(pager.cache_pin_count(), 0U);
    const auto root_drop = table.Drop();
    ASSERT_FALSE(root_drop.has_value());
    EXPECT_EQ(ErrorCode::Misuse, root_drop.error().code());
    EXPECT_FALSE(table.requires_rollback());
    const auto pinned = pager.Commit();
    ASSERT_FALSE(pinned.has_value());
    EXPECT_EQ(ErrorCode::Busy, pinned.error().code());
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, DoesNotReplaceTheNeighborOfADeletedSavedRow) {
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
    TableBtreeMutationCursor cursor = TakeValue(table.OpenMutationCursor());
    ASSERT_TRUE(TakeValue(cursor.First()));
    ASSERT_TRUE(TakeValue(table.Delete(1)));
    const auto replaced = cursor.ReplaceCurrent(record.view());
    ASSERT_FALSE(replaced.has_value());
    EXPECT_EQ(ErrorCode::NotFound, replaced.error().code());
    ASSERT_TRUE(TakeValue(cursor.Next()));
    EXPECT_EQ(3, TakeValue(cursor.row()).rowid);
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, ReleasesEveryPeerPathPageWithoutMovingUnrelatedRoots) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());
  TableBtreeWriter other = TakeValue(session.CreateTableBtree());
  const ByteBuffer record =
      TakeValue(EncodeRecord(std::array{SqlValue::Text(std::string(32, 'p'))}));
  constexpr std::int64_t kLastRowid = 399;
  for (std::int64_t rowid = 1; rowid <= kLastRowid; rowid += 2) {
    RequireStatus(table.Insert(rowid, record.view()));
  }
  RequireStatus(other.Insert(1, record.view()));
  {
    TableBtreeCursor unrelated = TakeValue(TableBtreeCursor::Open(*database, other.root_page()));
    ASSERT_TRUE(TakeValue(unrelated.First()));
    const std::size_t unrelated_pins = pager.cache_pin_count();
    TableBtreeCursor reader = TakeValue(TableBtreeCursor::Open(*database, table.root_page()));
    TableBtreeMutationCursor writer = TakeValue(table.OpenMutationCursor());
    ASSERT_TRUE(TakeValue(reader.First()));
    ASSERT_TRUE(TakeValue(writer.First()));
    EXPECT_GT(pager.cache_pin_count(), unrelated_pins + 2U);

    RequireStatus(table.Insert(2, record.view()));

    EXPECT_EQ(unrelated_pins, pager.cache_pin_count());
    EXPECT_FALSE(unrelated.HasMoved());
    EXPECT_EQ(1, TakeValue(unrelated.rowid()));
    ASSERT_TRUE(TakeValue(reader.Next()));
    ASSERT_TRUE(TakeValue(writer.Next()));
    EXPECT_EQ(2, TakeValue(reader.rowid()));
    EXPECT_EQ(2, TakeValue(writer.row()).rowid);
  }
  RequireStatus(pager.Rollback());
}

TEST(BtreeWriter, RestoresDeletedSignedExtremaAndEndsAnEmptySavedScan) {
  for (const bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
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
    constexpr auto kMinimum = std::numeric_limits<std::int64_t>::min();
    constexpr auto kMaximum = std::numeric_limits<std::int64_t>::max();
    RequireStatus(table.Insert(kMinimum, record.view()));
    RequireStatus(table.Insert(0, record.view()));
    RequireStatus(table.Insert(kMaximum, record.view()));
    {
      TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database, table.root_page()));
      ASSERT_TRUE(TakeValue(cursor.Seek(reverse ? kMaximum : kMinimum, BtreeSeekMode::Equal)));
      ASSERT_TRUE(TakeValue(table.Delete(reverse ? kMaximum : kMinimum)));
      ASSERT_TRUE(TakeValue(reverse ? cursor.Previous() : cursor.Next()));
      EXPECT_EQ(0, TakeValue(cursor.rowid()));
      ASSERT_TRUE(TakeValue(table.Delete(reverse ? kMinimum : kMaximum)));
      ASSERT_TRUE(TakeValue(table.Delete(0)));
      EXPECT_FALSE(TakeValue(reverse ? cursor.Previous() : cursor.Next()));
      EXPECT_FALSE(cursor.HasPosition());
    }
    RequireStatus(pager.Rollback());
  }
}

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
