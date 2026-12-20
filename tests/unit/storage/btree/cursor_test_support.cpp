#include "tests/unit/storage/btree/cursor_test_support.hpp"

namespace modern_sqlite::cursor_test_support {

void RequireStatus(Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

[[nodiscard]] std::filesystem::path FixtureDirectory() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path().parent_path() /
         "fixtures" / "btree_read";
}

[[nodiscard]] std::filesystem::path FixtureDatabasePath() {
  return FixtureDirectory() / "sqlite-3.54.0-btree-read.db";
}

[[nodiscard]] std::vector<std::byte> ReadBytes(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    throw std::runtime_error("unable to open test fixture");
  }
  const std::vector<char> characters{std::istreambuf_iterator<char>{stream},
                                     std::istreambuf_iterator<char>{}};
  std::vector<std::byte> bytes(characters.size());
  if (!characters.empty()) {
    std::memcpy(bytes.data(), characters.data(), characters.size());
  }
  return bytes;
}

[[nodiscard]] std::vector<std::int64_t> ReadExpectedRowids(std::string_view name) {
  std::ifstream stream(FixtureDirectory() / name);
  if (!stream) {
    throw std::runtime_error("unable to open expected rowid fixture");
  }
  std::vector<std::int64_t> rowids;
  std::int64_t rowid = 0;
  while (stream >> rowid) {
    rowids.push_back(rowid);
  }
  return rowids;
}

void Write16(MutableByteView bytes, std::size_t offset, std::uint16_t value) {
  StoreBigEndian<std::uint16_t>(
      std::span<std::byte, sizeof(std::uint16_t)>{bytes.data() + offset, sizeof(std::uint16_t)},
      value);
}

void Write32(MutableByteView bytes, std::size_t offset, std::uint32_t value) {
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{bytes.data() + offset, sizeof(std::uint32_t)},
      value);
}

[[nodiscard]] std::uint32_t Read32(ByteView bytes, std::size_t offset) {
  return LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes.data() + offset, sizeof(std::uint32_t)});
}

void AppendVarint(std::vector<std::byte>& output, std::uint64_t value) {
  std::array<std::byte, 9> encoded{};
  const auto size = EncodeSqliteVarint(value, encoded);
  if (!size.has_value()) {
    throw std::runtime_error("failed to encode test varint");
  }
  output.insert(output.end(), encoded.begin(),
                encoded.begin() + static_cast<std::ptrdiff_t>(size->value()));
}

[[nodiscard]] ByteView PageAt(const std::vector<std::byte>& database, PageNumber page_number) {
  const std::size_t offset = static_cast<std::size_t>(page_number.value() - 1U) * kPageSize;
  return ByteView{database}.subspan(offset, kPageSize);
}

[[nodiscard]] MutableByteView MutablePageAt(std::vector<std::byte>& database,
                                            PageNumber page_number) {
  const std::size_t offset = static_cast<std::size_t>(page_number.value() - 1U) * kPageSize;
  return MutableByteView{database}.subspan(offset, kPageSize);
}

[[nodiscard]] BtreePageGeometry TestGeometry() {
  return TakeValue(BtreePageGeometry::Create(ByteCount{kPageSize}, ByteCount{kPageSize}));
}

void InitializeDatabaseHeader(std::vector<std::byte>& database, std::uint32_t page_count,
                              std::uint32_t schema_format, std::uint32_t text_encoding) {
  constexpr std::array<std::byte, 16> kMagic{
      std::byte{0x53}, std::byte{0x51}, std::byte{0x4c}, std::byte{0x69},
      std::byte{0x74}, std::byte{0x65}, std::byte{0x20}, std::byte{0x66},
      std::byte{0x6f}, std::byte{0x72}, std::byte{0x6d}, std::byte{0x61},
      std::byte{0x74}, std::byte{0x20}, std::byte{0x33}, std::byte{0x00},
  };
  std::ranges::copy(kMagic, database.begin());
  database[16] = std::byte{0x02};
  database[17] = std::byte{0x00};
  database[18] = std::byte{1};
  database[19] = std::byte{1};
  database[20] = std::byte{0};
  database[21] = std::byte{64};
  database[22] = std::byte{32};
  database[23] = std::byte{32};
  Write32(database, 24, 1);
  Write32(database, 28, page_count);
  Write32(database, 44, schema_format);
  Write32(database, 56, text_encoding);
  Write32(database, 92, 1);
  Write32(database, 96, kSqliteVersion);
}

void WriteBtreePage(std::vector<std::byte>& database, PageNumber page_number, BtreePageType type,
                    const std::vector<std::vector<std::byte>>& cells, PageNumber rightmost_child) {
  const MutableByteView page = MutablePageAt(database, page_number);
  const std::size_t header_offset = page_number == PageNumber{1} ? 100U : 0U;
  const bool leaf = type == BtreePageType::LeafIndex || type == BtreePageType::LeafTable;
  const std::size_t header_size = leaf ? 8U : 12U;
  page[header_offset] = static_cast<std::byte>(type);
  Write16(page, header_offset + 1U, 0);
  Write16(page, header_offset + 3U, static_cast<std::uint16_t>(cells.size()));
  page[header_offset + 7U] = std::byte{0};
  if (!leaf) {
    Write32(page, header_offset + 8U, rightmost_child.value());
  }

  std::size_t content_offset = kPageSize;
  std::vector<std::uint16_t> offsets(cells.size());
  for (std::size_t reverse = cells.size(); reverse > 0; --reverse) {
    const std::size_t index = reverse - 1U;
    content_offset -= cells[index].size();
    std::ranges::copy(cells[index], page.begin() + static_cast<std::ptrdiff_t>(content_offset));
    offsets[index] = static_cast<std::uint16_t>(content_offset);
  }
  Write16(page, header_offset + 5U, static_cast<std::uint16_t>(content_offset));
  for (std::size_t index = 0; index < offsets.size(); ++index) {
    Write16(page, header_offset + header_size + index * 2U, offsets[index]);
  }
}

[[nodiscard]] std::vector<std::byte> MakeVirtualRootDatabase() {
  std::vector<std::byte> database(2U * kPageSize);
  InitializeDatabaseHeader(database, 2);
  WriteBtreePage(database, PageNumber{1}, BtreePageType::InteriorTable, {}, PageNumber{2});

  std::vector<std::byte> cell;
  AppendVarint(cell, 0);
  AppendVarint(cell, 7);
  cell.resize(4);
  WriteBtreePage(database, PageNumber{2}, BtreePageType::LeafTable, {cell});
  return database;
}

[[nodiscard]] std::size_t LocalTablePayloadSize(std::size_t payload_size) {
  constexpr std::size_t kMinimum = ((kPageSize - 12U) * 32U / 255U) - 23U;
  constexpr std::size_t kMaximum = kPageSize - 35U;
  constexpr std::size_t kCapacity = kPageSize - 4U;
  if (payload_size <= kMaximum) {
    return payload_size;
  }
  const std::size_t candidate = kMinimum + ((payload_size - kMinimum) % kCapacity);
  return candidate <= kMaximum ? candidate : kMinimum;
}

[[nodiscard]] std::vector<std::byte> MakeImpossiblePayloadDatabase() {
  constexpr std::size_t kPayloadSize = 0x7fffffffU;
  std::vector<std::byte> database(3U * kPageSize);
  InitializeDatabaseHeader(database, 3);

  std::vector<std::byte> cell;
  AppendVarint(cell, kPayloadSize);
  AppendVarint(cell, 1);
  cell.resize(cell.size() + LocalTablePayloadSize(kPayloadSize), std::byte{0});
  const std::size_t overflow_offset = cell.size();
  cell.resize(overflow_offset + 4U);
  Write32(cell, overflow_offset, 2);
  WriteBtreePage(database, PageNumber{1}, BtreePageType::LeafTable, {cell});
  return database;
}

[[nodiscard]] LocatedTableCell LocateTableCell(const std::vector<std::byte>& database,
                                               PageNumber root_page, std::int64_t rowid) {
  const BtreePageGeometry geometry = TestGeometry();
  PageNumber page_number = root_page;
  for (std::size_t depth = 0; depth < kMaximumBtreeDepth; ++depth) {
    const BtreePageView page =
        TakeValue(BtreePageView::Parse(PageAt(database, page_number), page_number, geometry));
    if (!page.is_table()) {
      throw std::runtime_error("test fixture traversal entered an index page");
    }
    if (page.is_leaf()) {
      for (std::size_t index = 0; index < page.cell_count(); ++index) {
        const BtreeCellView cell = TakeValue(page.cell(index));
        if (cell.rowid() == rowid) {
          return LocatedTableCell{
              .page_number = page_number,
              .cell_index = index,
              .cell = cell,
          };
        }
      }
      throw std::runtime_error("test rowid was not found");
    }

    PageNumber child =
        TakeOptional(page.rightmost_child(), "interior test page is missing its rightmost child");
    for (std::size_t index = 0; index < page.cell_count(); ++index) {
      const BtreeCellView separator = TakeValue(page.cell(index));
      const std::int64_t separator_rowid =
          TakeOptional(separator.rowid(), "table separator is missing its rowid");
      if (rowid <= separator_rowid) {
        child = TakeOptional(separator.left_child(), "table separator is missing its left child");
        break;
      }
    }
    page_number = child;
  }
  throw std::runtime_error("test fixture exceeded the B-tree depth limit");
}

[[nodiscard]] std::vector<IndexColumnOrder> BinaryIndexColumns() {
  return {
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
}

[[nodiscard]] std::vector<IndexColumnOrder> NoCaseDescendingIndexColumns() {
  return {
      IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
}

[[nodiscard]] std::vector<IndexColumnOrder> RTrimIndexColumns() {
  return {
      IndexColumnOrder{RTrimCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
}

[[nodiscard]] std::vector<IndexColumnOrder> MixedIndexColumns() {
  return {
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
}

[[nodiscard]] std::int64_t CurrentIndexRowid(IndexBtreeCursor& cursor) {
  const ByteBuffer encoded = TakeValue(cursor.CopyPayload());
  const RecordView record = TakeValue(RecordView::Parse(encoded.view()));
  const RecordFieldView field = TakeValue(record.field(record.field_count() - 1U));
  const auto rowid = field.integer_value();
  if (!rowid.has_value()) {
    throw std::runtime_error("index record has a non-integer rowid tail");
  }
  return rowid.value();
}

[[nodiscard]] std::string CurrentIndexText(IndexBtreeCursor& cursor) {
  const ByteBuffer encoded = TakeValue(cursor.CopyPayload());
  const RecordView record = TakeValue(RecordView::Parse(encoded.view()));
  const RecordFieldView field = TakeValue(record.field(0));
  const auto text = field.text_value();
  if (!text.has_value()) {
    throw std::runtime_error("index record has a non-text leading field");
  }
  return std::string{text.value().bytes()};
}

[[nodiscard]] std::vector<std::int64_t> CollectTableForward(TableBtreeCursor& cursor) {
  std::vector<std::int64_t> rowids;
  bool positioned = TakeValue(cursor.First());
  while (positioned) {
    rowids.push_back(TakeValue(cursor.rowid()));
    positioned = TakeValue(cursor.Next());
  }
  return rowids;
}

[[nodiscard]] std::vector<std::int64_t> CollectTableReverse(TableBtreeCursor& cursor) {
  std::vector<std::int64_t> rowids;
  bool positioned = TakeValue(cursor.Last());
  while (positioned) {
    rowids.push_back(TakeValue(cursor.rowid()));
    positioned = TakeValue(cursor.Previous());
  }
  return rowids;
}

[[nodiscard]] std::vector<std::int64_t> CollectIndexForward(IndexBtreeCursor& cursor) {
  std::vector<std::int64_t> rowids;
  bool positioned = TakeValue(cursor.First());
  while (positioned) {
    rowids.push_back(CurrentIndexRowid(cursor));
    positioned = TakeValue(cursor.Next());
  }
  return rowids;
}

[[nodiscard]] std::vector<std::int64_t> CollectIndexReverse(IndexBtreeCursor& cursor) {
  std::vector<std::int64_t> rowids;
  bool positioned = TakeValue(cursor.Last());
  while (positioned) {
    rowids.push_back(CurrentIndexRowid(cursor));
    positioned = TakeValue(cursor.Previous());
  }
  return rowids;
}

void ExpectTextSeek(IndexBtreeCursor& cursor, std::string key, BtreeSeekMode mode,
                    std::optional<std::int64_t> expected) {
  std::array<SqlValue, 1> search{SqlValue::Text(std::move(key))};
  const bool found = TakeValue(cursor.Seek(search, mode));
  ASSERT_EQ(expected.has_value(), found);
  if (found) {
    EXPECT_EQ(TakeOptional(expected, "text seek is missing its expected rowid"),
              CurrentIndexRowid(cursor));
  }
}

}  // namespace modern_sqlite::cursor_test_support
