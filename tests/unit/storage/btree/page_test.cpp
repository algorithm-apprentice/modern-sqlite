#include "modern_sqlite/storage/btree/page.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite {
namespace {

static_assert(std::is_trivially_copyable_v<BtreePageGeometry>);
static_assert(std::is_trivially_copyable_v<BtreePageView>);
static_assert(std::is_trivially_copyable_v<BtreeCellView>);

constexpr std::size_t kDefaultPageSize = 512;

void Write16(MutableByteView bytes, std::size_t offset, std::uint16_t value) {
  const auto field = Slice(bytes, ByteOffset{offset}, ByteCount{sizeof(value)});
  ASSERT_TRUE(field.has_value());
  ASSERT_TRUE(WriteBigEndian<std::uint16_t>(*field, value).has_value());
}

void Write32(MutableByteView bytes, std::size_t offset, std::uint32_t value) {
  const auto field = Slice(bytes, ByteOffset{offset}, ByteCount{sizeof(value)});
  ASSERT_TRUE(field.has_value());
  ASSERT_TRUE(WriteBigEndian<std::uint32_t>(*field, value).has_value());
}

void AppendVarint(std::vector<std::byte>& output, std::uint64_t value) {
  std::array<std::byte, 9> encoded{};
  const auto size = EncodeSqliteVarint(value, encoded);
  ASSERT_TRUE(size.has_value());
  output.insert(output.end(), encoded.begin(),
                encoded.begin() + static_cast<std::ptrdiff_t>(size->value()));
}

[[nodiscard]] BtreePageGeometry Geometry(std::size_t page_size = kDefaultPageSize,
                                         std::size_t usable_size = kDefaultPageSize) {
  const auto geometry = BtreePageGeometry::Create(ByteCount{page_size}, ByteCount{usable_size});
  if (!geometry.has_value()) {
    std::terminate();
  }
  return *geometry;
}

[[nodiscard]] std::size_t HeaderOffset(PageNumber page_number) noexcept {
  return page_number == PageNumber{1} ? 100 : 0;
}

[[nodiscard]] std::size_t LocalPayloadSize(BtreePageGeometry geometry, BtreePageType type,
                                           std::size_t payload_size) {
  const std::size_t maximum = type == BtreePageType::LeafTable
                                  ? geometry.maximum_table_leaf_local_payload().value()
                                  : geometry.maximum_index_local_payload().value();
  if (payload_size <= maximum) {
    return payload_size;
  }
  const std::size_t minimum = geometry.minimum_local_payload().value();
  const std::size_t candidate =
      minimum + ((payload_size - minimum) % geometry.overflow_payload_capacity().value());
  return candidate <= maximum ? candidate : minimum;
}

[[nodiscard]] std::vector<std::byte> TableInteriorCell(PageNumber left_child, std::int64_t rowid) {
  std::vector<std::byte> cell(4);
  Write32(cell, 0, left_child.value());
  AppendVarint(cell, std::bit_cast<std::uint64_t>(rowid));
  return cell;
}

struct PayloadCellSpec {
  std::size_t payload_size;
  std::int64_t rowid = 0;
  PageNumber left_child{3};
  PageNumber first_overflow{99};
};

[[nodiscard]] std::vector<std::byte> PayloadCell(BtreePageGeometry geometry, BtreePageType type,
                                                 const PayloadCellSpec& spec) {
  std::vector<std::byte> cell;
  const bool interior = type == BtreePageType::InteriorIndex;
  const bool table_leaf = type == BtreePageType::LeafTable;
  if (interior) {
    cell.resize(4);
    Write32(cell, 0, spec.left_child.value());
  }
  AppendVarint(cell, spec.payload_size);
  if (table_leaf) {
    AppendVarint(cell, std::bit_cast<std::uint64_t>(spec.rowid));
  }

  const std::size_t local_size = LocalPayloadSize(geometry, type, spec.payload_size);
  for (std::size_t index = 0; index < local_size; ++index) {
    cell.push_back(static_cast<std::byte>((index * 17U + 3U) & 0xffU));
  }
  if (local_size < spec.payload_size) {
    const std::size_t pointer_offset = cell.size();
    cell.resize(pointer_offset + 4);
    Write32(cell, pointer_offset, spec.first_overflow.value());
  }
  if (cell.size() < 4) {
    cell.resize(4);
  }
  return cell;
}

[[nodiscard]] std::vector<std::byte> MakeBtreePage(
    BtreePageGeometry geometry, PageNumber page_number, BtreePageType type,
    const std::vector<std::vector<std::byte>>& cells = {},
    PageNumber rightmost_child = PageNumber{4}) {
  std::vector<std::byte> page(geometry.page_size().value());
  const std::size_t header_offset = HeaderOffset(page_number);
  const bool leaf = type == BtreePageType::LeafIndex || type == BtreePageType::LeafTable;
  const std::size_t header_size = leaf ? 8 : 12;
  page[header_offset] = static_cast<std::byte>(type);
  Write16(page, header_offset + 1, 0);
  Write16(page, header_offset + 3, static_cast<std::uint16_t>(cells.size()));
  page[header_offset + 7] = std::byte{0};
  if (!leaf) {
    Write32(page, header_offset + 8, rightmost_child.value());
  }

  std::vector<std::uint16_t> offsets(cells.size());
  std::size_t content_offset = geometry.usable_size().value();
  for (std::size_t reverse_index = cells.size(); reverse_index > 0; --reverse_index) {
    const std::size_t index = reverse_index - 1U;
    content_offset -= cells[index].size();
    std::ranges::copy(cells[index], page.begin() + static_cast<std::ptrdiff_t>(content_offset));
    offsets[index] = static_cast<std::uint16_t>(content_offset);
  }
  Write16(page, header_offset + 5,
          content_offset == 65536 ? 0 : static_cast<std::uint16_t>(content_offset));

  const std::size_t pointer_offset = header_offset + header_size;
  for (std::size_t index = 0; index < offsets.size(); ++index) {
    Write16(page, pointer_offset + index * 2U, offsets[index]);
  }
  return page;
}

void SetContentOffset(std::vector<std::byte>& page, PageNumber page_number,
                      std::size_t content_offset) {
  const std::size_t offset = HeaderOffset(page_number) + 5;
  Write16(page, offset, content_offset == 65536 ? 0 : static_cast<std::uint16_t>(content_offset));
}

void SetFirstFreeblock(std::vector<std::byte>& page, PageNumber page_number, std::uint16_t offset) {
  Write16(page, HeaderOffset(page_number) + 1, offset);
}

void SetFragments(std::vector<std::byte>& page, PageNumber page_number, std::uint8_t fragments) {
  page[HeaderOffset(page_number) + 7] = static_cast<std::byte>(fragments);
}

void WriteFreeblock(std::vector<std::byte>& page, std::size_t offset, std::uint16_t next,
                    std::uint16_t size) {
  Write16(page, offset, next);
  Write16(page, offset + 2, size);
}

[[nodiscard]] std::vector<std::byte> ReadFixture(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  const std::vector<char> characters{std::istreambuf_iterator<char>{stream},
                                     std::istreambuf_iterator<char>{}};
  std::vector<std::byte> bytes(characters.size());
  if (!characters.empty()) {
    std::memcpy(bytes.data(), characters.data(), characters.size());
  }
  return bytes;
}

[[nodiscard]] ByteView PageAt(const std::vector<std::byte>& database, std::size_t page_size,
                              PageNumber page_number) {
  const std::size_t offset = static_cast<std::size_t>(page_number.value() - 1U) * page_size;
  return ByteView{database}.subspan(offset, page_size);
}

TEST(BtreePageGeometry, ComputesSQLitePayloadThresholdsAndLockingPage) {
  const auto geometry = BtreePageGeometry::Create(ByteCount{512}, ByteCount{512});

  ASSERT_TRUE(geometry.has_value());
  EXPECT_EQ(ByteCount{512}, geometry->page_size());
  EXPECT_EQ(ByteCount{512}, geometry->usable_size());
  EXPECT_EQ(ByteCount{39}, geometry->minimum_local_payload());
  EXPECT_EQ(ByteCount{102}, geometry->maximum_index_local_payload());
  EXPECT_EQ(ByteCount{477}, geometry->maximum_table_leaf_local_payload());
  EXPECT_EQ(ByteCount{508}, geometry->overflow_payload_capacity());
  EXPECT_EQ(PageNumber{2'097'153}, geometry->locking_page());

  const auto maximum_reserved = BtreePageGeometry::Create(ByteCount{1024}, ByteCount{769});
  ASSERT_TRUE(maximum_reserved.has_value());
  const auto excessive_reserved = BtreePageGeometry::Create(ByteCount{1024}, ByteCount{768});
  ASSERT_FALSE(excessive_reserved.has_value());
  EXPECT_EQ(ErrorCode::Misuse, excessive_reserved.error().code());
}

TEST(BtreePageGeometry, RejectsInvalidPageAndUsableSizes) {
  constexpr std::array<std::pair<std::size_t, std::size_t>, 6> kInvalid{{
      {256, 256},
      {1000, 1000},
      {131072, 131072},
      {512, 479},
      {512, 513},
      {512, 256},
  }};
  for (const auto& [page_size, usable_size] : kInvalid) {
    SCOPED_TRACE(page_size);
    SCOPED_TRACE(usable_size);
    const auto geometry = BtreePageGeometry::Create(ByteCount{page_size}, ByteCount{usable_size});
    ASSERT_FALSE(geometry.has_value());
    EXPECT_EQ(ErrorCode::Misuse, geometry.error().code());
  }
}

TEST(BtreePage, DecodesAllFourPageAndCellKinds) {
  const BtreePageGeometry geometry = Geometry();

  const auto interior_table_bytes =
      MakeBtreePage(geometry, PageNumber{2}, BtreePageType::InteriorTable,
                    {TableInteriorCell(PageNumber{7}, -9)}, PageNumber{8});
  const auto interior_table = BtreePageView::Parse(interior_table_bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(interior_table.has_value());
  EXPECT_EQ(BtreePageType::InteriorTable, interior_table->type());
  EXPECT_FALSE(interior_table->is_leaf());
  EXPECT_TRUE(interior_table->is_table());
  EXPECT_EQ(PageNumber{8}, interior_table->rightmost_child());
  const auto table_separator = interior_table->cell(0);
  ASSERT_TRUE(table_separator.has_value());
  EXPECT_EQ(PageNumber{7}, table_separator->left_child());
  EXPECT_EQ(-9, table_separator->rowid());
  EXPECT_EQ(ByteCount{0}, table_separator->payload_size());
  EXPECT_TRUE(table_separator->local_payload().empty());
  EXPECT_FALSE(table_separator->first_overflow_page().has_value());

  const auto leaf_table_bytes = MakeBtreePage(
      geometry, PageNumber{3}, BtreePageType::LeafTable,
      {PayloadCell(geometry, BtreePageType::LeafTable, {.payload_size = 3, .rowid = -1})});
  const auto leaf_table = BtreePageView::Parse(leaf_table_bytes, PageNumber{3}, geometry);
  ASSERT_TRUE(leaf_table.has_value());
  EXPECT_TRUE(leaf_table->is_leaf());
  EXPECT_TRUE(leaf_table->is_table());
  const auto table_row = leaf_table->cell(0);
  ASSERT_TRUE(table_row.has_value());
  EXPECT_FALSE(table_row->left_child().has_value());
  EXPECT_EQ(-1, table_row->rowid());
  EXPECT_EQ(ByteCount{3}, table_row->payload_size());
  EXPECT_EQ(ByteCount{13}, table_row->encoded_size());

  const auto interior_index_bytes =
      MakeBtreePage(geometry, PageNumber{4}, BtreePageType::InteriorIndex,
                    {PayloadCell(geometry, BtreePageType::InteriorIndex,
                                 {.payload_size = 12, .left_child = PageNumber{9}})},
                    PageNumber{10});
  const auto interior_index = BtreePageView::Parse(interior_index_bytes, PageNumber{4}, geometry);
  ASSERT_TRUE(interior_index.has_value());
  EXPECT_FALSE(interior_index->is_leaf());
  EXPECT_FALSE(interior_index->is_table());
  const auto index_separator = interior_index->cell(0);
  ASSERT_TRUE(index_separator.has_value());
  EXPECT_EQ(PageNumber{9}, index_separator->left_child());
  EXPECT_FALSE(index_separator->rowid().has_value());
  EXPECT_EQ(ByteCount{12}, index_separator->payload_size());

  const auto leaf_index_bytes =
      MakeBtreePage(geometry, PageNumber{5}, BtreePageType::LeafIndex,
                    {PayloadCell(geometry, BtreePageType::LeafIndex, {.payload_size = 2})});
  const auto leaf_index = BtreePageView::Parse(leaf_index_bytes, PageNumber{5}, geometry);
  ASSERT_TRUE(leaf_index.has_value());
  EXPECT_TRUE(leaf_index->is_leaf());
  EXPECT_FALSE(leaf_index->is_table());
  const auto index_key = leaf_index->cell(0);
  ASSERT_TRUE(index_key.has_value());
  EXPECT_EQ(ByteCount{2}, index_key->payload_size());
  EXPECT_EQ(ByteCount{4}, index_key->encoded_size());
}

TEST(BtreePage, SearchesNativeNearestCellsAndIndependentInsertionSlots) {
  const BtreePageGeometry geometry = Geometry();
  struct Case {
    std::int64_t target;
    std::size_t cell;
    std::size_t insertion;
    int comparison;
  };
  constexpr std::array cases{
      Case{.target = std::numeric_limits<std::int64_t>::min(),
           .cell = 0,
           .insertion = 0,
           .comparison = 1},
      Case{.target = 1, .cell = 0, .insertion = 0, .comparison = 1},
      Case{.target = 2, .cell = 0, .insertion = 0, .comparison = 0},
      Case{.target = 3, .cell = 0, .insertion = 1, .comparison = -1},
      Case{.target = 4, .cell = 1, .insertion = 1, .comparison = 0},
      Case{.target = 5, .cell = 2, .insertion = 2, .comparison = 1},
      Case{.target = 6, .cell = 2, .insertion = 2, .comparison = 0},
      Case{.target = 7, .cell = 2, .insertion = 3, .comparison = -1},
      Case{.target = std::numeric_limits<std::int64_t>::max(),
           .cell = 2,
           .insertion = 3,
           .comparison = -1},
  };
  for (const BtreePageType type : {BtreePageType::LeafTable, BtreePageType::InteriorTable}) {
    const ByteBuffer bytes =
        type == BtreePageType::LeafTable
            ? ByteBuffer::CopyOf(
                  MakeBtreePage(geometry, PageNumber{2}, type,
                                {PayloadCell(geometry, type, {.payload_size = 0, .rowid = 2}),
                                 PayloadCell(geometry, type, {.payload_size = 0, .rowid = 4}),
                                 PayloadCell(geometry, type, {.payload_size = 0, .rowid = 6})}))
            : ByteBuffer::CopyOf(MakeBtreePage(
                  geometry, PageNumber{2}, type,
                  {TableInteriorCell(PageNumber{3}, 2), TableInteriorCell(PageNumber{4}, 4),
                   TableInteriorCell(PageNumber{5}, 6)},
                  PageNumber{6}));
    const auto page = BtreePageView::Parse(bytes.view(), PageNumber{2}, geometry);
    ASSERT_TRUE(page.has_value());
    for (const Case& test : cases) {
      SCOPED_TRACE(test.target);
      const auto found = page->SearchRowid(test.target);
      ASSERT_TRUE(found.has_value());
      EXPECT_EQ(test.cell, found->cell_index);
      EXPECT_EQ(test.insertion, found->insertion_index);
      EXPECT_EQ(test.comparison, found->comparison);
    }
  }
}

TEST(BtreePage, SearchesSignedRowidExtremaWithoutSubtractingKeys) {
  const BtreePageGeometry geometry = Geometry();
  const ByteBuffer bytes = ByteBuffer::CopyOf(MakeBtreePage(
      geometry, PageNumber{2}, BtreePageType::LeafTable,
      {PayloadCell(geometry, BtreePageType::LeafTable,
                   {.payload_size = 0, .rowid = std::numeric_limits<std::int64_t>::min()}),
       PayloadCell(geometry, BtreePageType::LeafTable, {.payload_size = 0, .rowid = 0}),
       PayloadCell(geometry, BtreePageType::LeafTable,
                   {.payload_size = 0, .rowid = std::numeric_limits<std::int64_t>::max()})}));
  const auto page = BtreePageView::Parse(bytes.view(), PageNumber{2}, geometry);
  ASSERT_TRUE(page.has_value());
  constexpr std::array keys{std::numeric_limits<std::int64_t>::min(), std::int64_t{0},
                            std::numeric_limits<std::int64_t>::max()};
  for (std::size_t index = 0; index < keys.size(); ++index) {
    const auto found = page->SearchRowid(keys[index]);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(index, found->cell_index);
    EXPECT_EQ(index, found->insertion_index);
    EXPECT_EQ(0, found->comparison);
  }
}

TEST(BtreePage, RejectsWrongSearchKindsAndMalformedKeysWithoutLosingEmptyTables) {
  const BtreePageGeometry geometry = Geometry();
  const ByteBuffer empty =
      ByteBuffer::CopyOf(MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafTable));
  const auto table = BtreePageView::Parse(empty.view(), PageNumber{2}, geometry);
  ASSERT_TRUE(table.has_value());
  const auto missing = table->SearchRowid(1);
  ASSERT_TRUE(missing.has_value());
  EXPECT_EQ(0U, missing->cell_index);
  EXPECT_EQ(0U, missing->insertion_index);
  EXPECT_EQ(-1, missing->comparison);

  const ByteBuffer index_bytes =
      ByteBuffer::CopyOf(MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafIndex));
  const auto index = BtreePageView::Parse(index_bytes.view(), PageNumber{2}, geometry);
  ASSERT_TRUE(index.has_value());
  const auto wrong_kind = index->SearchRowid(1);
  ASSERT_FALSE(wrong_kind.has_value());
  EXPECT_EQ(ErrorCode::Misuse, wrong_kind.error().code());

  ByteBuffer malformed = ByteBuffer::CopyOf(MakeBtreePage(
      geometry, PageNumber{2}, BtreePageType::LeafTable,
      {PayloadCell(geometry, BtreePageType::LeafTable, {.payload_size = 0, .rowid = 1})}));
  const std::size_t cell_offset = malformed.size().value() - 4U;
  std::ranges::fill(malformed.mutable_view().subspan(cell_offset + 1U), std::byte{0x80});
  const auto corrupt_page = BtreePageView::Parse(malformed.view(), PageNumber{2}, geometry);
  ASSERT_TRUE(corrupt_page.has_value());
  const auto corrupt_key = corrupt_page->SearchRowid(1);
  ASSERT_FALSE(corrupt_key.has_value());
  EXPECT_EQ(ErrorCode::Corruption, corrupt_key.error().code());
}

TEST(BtreePage, HandlesPageOneAndThe65536ContentOffsetEncoding) {
  const BtreePageGeometry ordinary_geometry = Geometry();
  const auto page_one_bytes =
      MakeBtreePage(ordinary_geometry, PageNumber{1}, BtreePageType::LeafTable);
  const auto page_one = BtreePageView::Parse(page_one_bytes, PageNumber{1}, ordinary_geometry);
  ASSERT_TRUE(page_one.has_value());
  EXPECT_EQ(ByteCount{512}, page_one->cell_content_offset());

  const auto invalid_page_one_bytes =
      MakeBtreePage(ordinary_geometry, PageNumber{1}, BtreePageType::LeafIndex);
  const auto invalid_page_one =
      BtreePageView::Parse(invalid_page_one_bytes, PageNumber{1}, ordinary_geometry);
  ASSERT_FALSE(invalid_page_one.has_value());
  EXPECT_EQ(ErrorCode::Corruption, invalid_page_one.error().code());

  const BtreePageGeometry large_geometry = Geometry(65536, 65536);
  const auto large_page_bytes =
      MakeBtreePage(large_geometry, PageNumber{2}, BtreePageType::LeafTable);
  const auto large_page = BtreePageView::Parse(large_page_bytes, PageNumber{2}, large_geometry);
  ASSERT_TRUE(large_page.has_value());
  EXPECT_EQ(ByteCount{65536}, large_page->cell_content_offset());
}

TEST(BtreePage, EnforcesCellCountPointerExtentFragmentsAndPageReferences) {
  const BtreePageGeometry geometry = Geometry();
  std::vector<std::byte> maximum = MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafTable);
  constexpr std::size_t kMaximumCells = (kDefaultPageSize - 8) / 6;
  Write16(maximum, 3, static_cast<std::uint16_t>(kMaximumCells));
  SetContentOffset(maximum, PageNumber{2}, 8 + kMaximumCells * 2);
  EXPECT_TRUE(BtreePageView::Parse(maximum, PageNumber{2}, geometry).has_value());

  std::vector<std::byte> too_many = maximum;
  Write16(too_many, 3, static_cast<std::uint16_t>(kMaximumCells + 1));
  const auto count_error = BtreePageView::Parse(too_many, PageNumber{2}, geometry);
  ASSERT_FALSE(count_error.has_value());
  EXPECT_EQ(ErrorCode::Corruption, count_error.error().code());

  std::vector<std::byte> crossed = maximum;
  SetContentOffset(crossed, PageNumber{2}, 8 + kMaximumCells * 2 - 1);
  EXPECT_FALSE(BtreePageView::Parse(crossed, PageNumber{2}, geometry).has_value());

  std::vector<std::byte> fragmented =
      MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafTable);
  SetFragments(fragmented, PageNumber{2}, 61);
  EXPECT_FALSE(BtreePageView::Parse(fragmented, PageNumber{2}, geometry).has_value());

  const auto zero_page = BtreePageView::Parse(maximum, PageNumber{0}, geometry);
  ASSERT_FALSE(zero_page.has_value());
  EXPECT_EQ(ErrorCode::Misuse, zero_page.error().code());
  const auto locking_page = BtreePageView::Parse(maximum, geometry.locking_page(), geometry);
  ASSERT_FALSE(locking_page.has_value());
  EXPECT_EQ(ErrorCode::Corruption, locking_page.error().code());
  const auto oversized_page = BtreePageView::Parse(
      maximum, PageNumber{std::numeric_limits<std::uint32_t>::max()}, geometry);
  ASSERT_FALSE(oversized_page.has_value());
  EXPECT_EQ(ErrorCode::Corruption, oversized_page.error().code());
}

TEST(BtreePage, AcceptsHeaderBoundariesAndRejectsInvalidHeaderValues) {
  const BtreePageGeometry geometry = Geometry();
  std::vector<std::byte> page_bytes =
      MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafTable);
  SetFragments(page_bytes, PageNumber{2}, 60);
  EXPECT_TRUE(BtreePageView::Parse(page_bytes, PageNumber{2}, geometry).has_value());

  std::vector<std::byte> zero_content_offset = page_bytes;
  Write16(zero_content_offset, 5, 0);
  EXPECT_FALSE(BtreePageView::Parse(zero_content_offset, PageNumber{2}, geometry).has_value());

  std::vector<std::byte> invalid_type = page_bytes;
  invalid_type.at(0) = std::byte{0x01};
  EXPECT_FALSE(BtreePageView::Parse(invalid_type, PageNumber{2}, geometry).has_value());

  std::vector<std::byte> invalid_rightmost =
      MakeBtreePage(geometry, PageNumber{2}, BtreePageType::InteriorTable);
  Write32(invalid_rightmost, 8, 0);
  EXPECT_FALSE(BtreePageView::Parse(invalid_rightmost, PageNumber{2}, geometry).has_value());

  const std::vector<std::byte> page_one =
      MakeBtreePage(geometry, PageNumber{1}, BtreePageType::InteriorTable, {}, PageNumber{3});
  EXPECT_TRUE(BtreePageView::Parse(page_one, PageNumber{1}, geometry).has_value());
}

TEST(BtreeCell, MatchesSQLiteLocalPayloadBoundaryFormula) {
  const BtreePageGeometry geometry = Geometry();
  struct Case {
    BtreePageType type;
    std::size_t payload_size;
    std::size_t local_size;
  };
  constexpr std::array<Case, 10> kCases{{
      {.type = BtreePageType::LeafIndex, .payload_size = 102, .local_size = 102},
      {.type = BtreePageType::LeafIndex, .payload_size = 103, .local_size = 39},
      {.type = BtreePageType::LeafIndex, .payload_size = 609, .local_size = 101},
      {.type = BtreePageType::LeafIndex, .payload_size = 610, .local_size = 102},
      {.type = BtreePageType::LeafIndex, .payload_size = 611, .local_size = 39},
      {.type = BtreePageType::LeafTable, .payload_size = 477, .local_size = 477},
      {.type = BtreePageType::LeafTable, .payload_size = 478, .local_size = 39},
      {.type = BtreePageType::LeafTable, .payload_size = 984, .local_size = 476},
      {.type = BtreePageType::LeafTable, .payload_size = 985, .local_size = 477},
      {.type = BtreePageType::LeafTable, .payload_size = 986, .local_size = 39},
  }};

  for (const Case& test : kCases) {
    SCOPED_TRACE(test.payload_size);
    const auto page_bytes = MakeBtreePage(
        geometry, PageNumber{2}, test.type,
        {PayloadCell(geometry, test.type, {.payload_size = test.payload_size, .rowid = 17})});
    const auto page = BtreePageView::Parse(page_bytes, PageNumber{2}, geometry);
    ASSERT_TRUE(page.has_value());
    const auto cell = page->cell(0);
    ASSERT_TRUE(cell.has_value());
    EXPECT_EQ(ByteCount{test.payload_size}, cell->payload_size());
    EXPECT_EQ(test.local_size, cell->local_payload().size());
    EXPECT_EQ(test.local_size < test.payload_size, cell->first_overflow_page().has_value());
  }
}

TEST(BtreeCell, AcceptsSQLiteCompatibleOverlongVarintsAndMaximumPayload) {
  const BtreePageGeometry geometry = Geometry();
  std::vector<std::byte> overlong_rowid(4);
  Write32(overlong_rowid, 0, 7);
  overlong_rowid.push_back(std::byte{0x80});
  overlong_rowid.push_back(std::byte{0x01});
  const auto rowid_page_bytes =
      MakeBtreePage(geometry, PageNumber{2}, BtreePageType::InteriorTable, {overlong_rowid});
  const auto rowid_page = BtreePageView::Parse(rowid_page_bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(rowid_page.has_value());
  const auto rowid_cell = rowid_page->cell(0);
  ASSERT_TRUE(rowid_cell.has_value());
  EXPECT_EQ(1, rowid_cell->rowid());
  EXPECT_EQ(ByteCount{6}, rowid_cell->encoded_size());

  constexpr std::size_t kMaximumPayload = 0x7fffffffU;
  const auto payload_page_bytes = MakeBtreePage(
      geometry, PageNumber{2}, BtreePageType::LeafIndex,
      {PayloadCell(geometry, BtreePageType::LeafIndex, {.payload_size = kMaximumPayload})});
  const auto payload_page = BtreePageView::Parse(payload_page_bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(payload_page.has_value());
  const auto payload_cell = payload_page->cell(0);
  ASSERT_TRUE(payload_cell.has_value());
  EXPECT_EQ(ByteCount{kMaximumPayload}, payload_cell->payload_size());
  EXPECT_TRUE(payload_cell->first_overflow_page().has_value());
}

TEST(BtreeCell, RejectsMalformedOffsetsVarintsPayloadsAndReferences) {
  const BtreePageGeometry geometry = Geometry();
  std::vector<std::byte> page_bytes =
      MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafIndex,
                    {PayloadCell(geometry, BtreePageType::LeafIndex, {.payload_size = 3})});
  const std::size_t pointer_offset = 8;

  std::vector<std::byte> before_pointer_array = page_bytes;
  Write16(before_pointer_array, pointer_offset, 9);
  auto page = BtreePageView::Parse(before_pointer_array, PageNumber{2}, geometry);
  ASSERT_TRUE(page.has_value());
  EXPECT_FALSE(page->cell(0).has_value());

  std::vector<std::byte> past_usable = page_bytes;
  Write16(past_usable, pointer_offset, 509);
  page = BtreePageView::Parse(past_usable, PageNumber{2}, geometry);
  ASSERT_TRUE(page.has_value());
  EXPECT_FALSE(page->cell(0).has_value());

  std::vector<std::byte> truncated = page_bytes;
  Write16(truncated, pointer_offset, 508);
  std::ranges::fill(truncated.begin() + 508, truncated.end(), std::byte{0x80});
  page = BtreePageView::Parse(truncated, PageNumber{2}, geometry);
  ASSERT_TRUE(page.has_value());
  EXPECT_FALSE(page->cell(0).has_value());

  std::vector<std::byte> excessive_payload =
      PayloadCell(geometry, BtreePageType::LeafIndex, {.payload_size = 1});
  excessive_payload.clear();
  AppendVarint(excessive_payload, std::uint64_t{1} << 31U);
  excessive_payload.resize(9);
  page_bytes =
      MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafIndex, {excessive_payload});
  page = BtreePageView::Parse(page_bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(page.has_value());
  EXPECT_FALSE(page->cell(0).has_value());

  std::vector<std::byte> missing_overflow;
  AppendVarint(missing_overflow, 103);
  missing_overflow.resize(missing_overflow.size() + 39);
  page_bytes = MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafIndex, {missing_overflow});
  page = BtreePageView::Parse(page_bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(page.has_value());
  EXPECT_FALSE(page->cell(0).has_value());

  page_bytes = MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafIndex,
                             {PayloadCell(geometry, BtreePageType::LeafIndex,
                                          {.payload_size = 103, .first_overflow = PageNumber{0}})});
  page = BtreePageView::Parse(page_bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(page.has_value());
  EXPECT_FALSE(page->cell(0).has_value());

  page_bytes = MakeBtreePage(geometry, PageNumber{2}, BtreePageType::InteriorTable,
                             {TableInteriorCell(PageNumber{0}, 1)});
  page = BtreePageView::Parse(page_bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(page.has_value());
  EXPECT_FALSE(page->cell(0).has_value());

  const auto valid_page_bytes = MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafTable);
  const auto valid_page = BtreePageView::Parse(valid_page_bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(valid_page.has_value());
  const auto missing_cell = valid_page->cell(0);
  ASSERT_FALSE(missing_cell.has_value());
  EXPECT_EQ(ErrorCode::OutOfRange, missing_cell.error().code());
}

TEST(BtreeFreeSpace, ValidatesAndIteratesFreeblocksLazily) {
  const BtreePageGeometry geometry = Geometry();
  std::vector<std::byte> page_bytes = MakeBtreePage(
      geometry, PageNumber{2}, BtreePageType::LeafTable,
      {PayloadCell(geometry, BtreePageType::LeafTable, {.payload_size = 0, .rowid = 1})});
  SetContentOffset(page_bytes, PageNumber{2}, 400);
  SetFirstFreeblock(page_bytes, PageNumber{2}, 420);
  SetFragments(page_bytes, PageNumber{2}, 3);
  WriteFreeblock(page_bytes, 420, 450, 10);
  WriteFreeblock(page_bytes, 450, 0, 8);

  const auto page = BtreePageView::Parse(page_bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(page.has_value());
  const auto space = page->AnalyzeFreeSpace();
  ASSERT_TRUE(space.has_value());
  EXPECT_EQ(ByteCount{411}, space->total());

  auto freeblocks = space->freeblocks();
  const auto first = freeblocks.Next();
  const auto second = freeblocks.Next();
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(ByteCount{420}, first->offset);
  EXPECT_EQ(ByteCount{10}, first->size);
  EXPECT_EQ(ByteCount{450}, second->offset);
  EXPECT_EQ(ByteCount{8}, second->size);
  EXPECT_FALSE(freeblocks.Next().has_value());
}

TEST(BtreeFreeSpace, RejectsMalformedFreeblockChainsAndTotals) {
  const BtreePageGeometry geometry = Geometry();
  const auto make_page = [&] {
    auto page = MakeBtreePage(
        geometry, PageNumber{2}, BtreePageType::LeafTable,
        {PayloadCell(geometry, BtreePageType::LeafTable, {.payload_size = 0, .rowid = 1})});
    SetContentOffset(page, PageNumber{2}, 400);
    return page;
  };
  const auto expect_corruption = [&](std::vector<std::byte> bytes) {
    const auto page = BtreePageView::Parse(bytes, PageNumber{2}, geometry);
    ASSERT_TRUE(page.has_value());
    const auto space = page->AnalyzeFreeSpace();
    ASSERT_FALSE(space.has_value());
    EXPECT_EQ(ErrorCode::Corruption, space.error().code());
  };

  std::vector<std::byte> before_content = make_page();
  SetFirstFreeblock(before_content, PageNumber{2}, 399);
  WriteFreeblock(before_content, 399, 0, 4);
  expect_corruption(std::move(before_content));

  std::vector<std::byte> too_small = make_page();
  SetFirstFreeblock(too_small, PageNumber{2}, 420);
  WriteFreeblock(too_small, 420, 0, 3);
  expect_corruption(std::move(too_small));

  std::vector<std::byte> overlapping = make_page();
  SetFirstFreeblock(overlapping, PageNumber{2}, 420);
  WriteFreeblock(overlapping, 420, 425, 10);
  WriteFreeblock(overlapping, 425, 0, 8);
  expect_corruption(std::move(overlapping));

  std::vector<std::byte> past_end = make_page();
  SetFirstFreeblock(past_end, PageNumber{2}, 500);
  WriteFreeblock(past_end, 500, 0, 13);
  expect_corruption(std::move(past_end));

  std::vector<std::byte> excessive_total = make_page();
  SetContentOffset(excessive_total, PageNumber{2}, 500);
  SetFirstFreeblock(excessive_total, PageNumber{2}, 500);
  SetFragments(excessive_total, PageNumber{2}, 20);
  WriteFreeblock(excessive_total, 500, 0, 12);
  expect_corruption(std::move(excessive_total));
}

TEST(OverflowPage, ExposesUsablePayloadAndValidatesNextPage) {
  const BtreePageGeometry geometry = Geometry(512, 500);
  std::vector<std::byte> bytes(512);
  Write32(bytes, 0, 9);
  bytes[4] = std::byte{0x42};
  bytes[499] = std::byte{0x7f};
  bytes[500] = std::byte{0x55};

  const auto page = OverflowPageView::Parse(bytes, geometry);

  ASSERT_TRUE(page.has_value());
  EXPECT_EQ(PageNumber{9}, page->next_page());
  ASSERT_EQ(496U, page->payload().size());
  EXPECT_EQ(std::byte{0x42}, page->payload().front());
  EXPECT_EQ(std::byte{0x7f}, page->payload().back());

  Write32(bytes, 0, 0);
  const auto final_page = OverflowPageView::Parse(bytes, geometry);
  ASSERT_TRUE(final_page.has_value());
  EXPECT_FALSE(final_page->next_page().has_value());

  Write32(bytes, 0, geometry.locking_page().value());
  EXPECT_FALSE(OverflowPageView::Parse(bytes, geometry).has_value());
}

TEST(FreelistTrunk, DecodesMaximumOccupancyAndRejectsMalformedEntries) {
  const BtreePageGeometry geometry = Geometry();
  constexpr std::size_t kMaximumLeaves = 126;
  std::vector<std::byte> bytes(512);
  Write32(bytes, 0, 9);
  Write32(bytes, 4, static_cast<std::uint32_t>(kMaximumLeaves));
  for (std::size_t index = 0; index < kMaximumLeaves; ++index) {
    Write32(bytes, 8 + index * 4, static_cast<std::uint32_t>(100 + index));
  }

  const auto trunk = FreelistTrunkView::Parse(bytes, geometry);

  ASSERT_TRUE(trunk.has_value());
  EXPECT_EQ(PageNumber{9}, trunk->next_trunk());
  EXPECT_EQ(kMaximumLeaves, trunk->leaf_count());
  EXPECT_EQ(PageNumber{100}, trunk->leaf_page(0));
  EXPECT_EQ(PageNumber{225}, trunk->leaf_page(kMaximumLeaves - 1));
  const auto out_of_range = trunk->leaf_page(kMaximumLeaves);
  ASSERT_FALSE(out_of_range.has_value());
  EXPECT_EQ(ErrorCode::OutOfRange, out_of_range.error().code());

  Write32(bytes, 4, static_cast<std::uint32_t>(kMaximumLeaves + 1));
  EXPECT_FALSE(FreelistTrunkView::Parse(bytes, geometry).has_value());

  Write32(bytes, 4, 1);
  Write32(bytes, 8, 0);
  EXPECT_FALSE(FreelistTrunkView::Parse(bytes, geometry).has_value());
}

TEST(PointerMap, ComputesPlacementIncludingLockingPageDisplacement) {
  const BtreePageGeometry geometry = Geometry();
  EXPECT_EQ(PageNumber{2}, PointerMapPageFor(PageNumber{3}, geometry));
  EXPECT_EQ(PageNumber{2}, PointerMapPageFor(PageNumber{104}, geometry));
  EXPECT_EQ(PageNumber{105}, PointerMapPageFor(PageNumber{105}, geometry));
  EXPECT_EQ(PageNumber{105}, PointerMapPageFor(PageNumber{106}, geometry));
  EXPECT_EQ(true, IsPointerMapPage(PageNumber{2}, geometry));
  EXPECT_EQ(true, IsPointerMapPage(PageNumber{105}, geometry));
  EXPECT_EQ(false, IsPointerMapPage(PageNumber{3}, geometry));

  const BtreePageGeometry displaced_geometry = Geometry(1024, 820);
  const PageNumber locking_page = displaced_geometry.locking_page();
  EXPECT_EQ(PageNumber{locking_page.value() + 1U},
            PointerMapPageFor(PageNumber{locking_page.value() + 1U}, displaced_geometry));
  EXPECT_EQ(true, IsPointerMapPage(PageNumber{locking_page.value() + 1U}, displaced_geometry));
  EXPECT_EQ(false, IsPointerMapPage(locking_page, displaced_geometry));
}

TEST(PointerMap, SharesRawEntryDecodingWithoutWeakeningStrictParentRules) {
  const auto geometry = Geometry();
  ByteBuffer bytes{geometry.page_size()};
  const auto map = PointerMapView::Parse(bytes.view(), PageNumber{2}, geometry);
  ASSERT_TRUE(map.has_value());
  for (const auto parent :
       {0U, geometry.locking_page().value(), std::numeric_limits<std::uint32_t>::max()}) {
    bytes.mutable_view()[0] = static_cast<std::byte>(PointerMapType::LaterOverflow);
    Write32(bytes.mutable_view(), 1U, parent);
    const auto raw = map->raw_entry(PageNumber{3});
    ASSERT_TRUE(raw.has_value());
    EXPECT_EQ(PointerMapType::LaterOverflow, raw->type);
    EXPECT_EQ(parent, raw->parent.value_or(PageNumber{}).value());
    EXPECT_FALSE(map->entry(PageNumber{3}).has_value());
  }
  bytes.mutable_view()[0] = static_cast<std::byte>(PointerMapType::RootPage);
  Write32(bytes.mutable_view(), 1U, 3U);
  EXPECT_TRUE(map->raw_entry(PageNumber{3}).has_value());
  EXPECT_FALSE(map->entry(PageNumber{3}).has_value());
  for (const auto type : {std::byte{0}, std::byte{6}}) {
    bytes.mutable_view()[0] = type;
    EXPECT_FALSE(map->raw_entry(PageNumber{3}).has_value());
    EXPECT_FALSE(map->entry(PageNumber{3}).has_value());
  }
  EXPECT_FALSE(map->raw_entry(PageNumber{106}).has_value());
}

TEST(PointerMap, DecodesAllEntryTypesAndParentRules) {
  const BtreePageGeometry geometry = Geometry();
  std::vector<std::byte> bytes(512);
  const auto write_entry = [&](PageNumber target, std::byte type, PageNumber parent) {
    const std::size_t offset = static_cast<std::size_t>(target.value() - 3U) * 5U;
    bytes[offset] = type;
    Write32(bytes, offset + 1, parent.value());
  };
  write_entry(PageNumber{3}, std::byte{1}, PageNumber{0});
  write_entry(PageNumber{4}, std::byte{2}, PageNumber{0});
  write_entry(PageNumber{5}, std::byte{3}, PageNumber{17});
  write_entry(PageNumber{6}, std::byte{4}, PageNumber{5});
  write_entry(PageNumber{7}, std::byte{5}, PageNumber{3});

  const auto map = PointerMapView::Parse(bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(map.has_value());
  const auto root = map->entry(PageNumber{3});
  const auto free = map->entry(PageNumber{4});
  const auto first_overflow = map->entry(PageNumber{5});
  const auto later_overflow = map->entry(PageNumber{6});
  const auto child = map->entry(PageNumber{7});
  ASSERT_TRUE(root.has_value());
  ASSERT_TRUE(free.has_value());
  ASSERT_TRUE(first_overflow.has_value());
  ASSERT_TRUE(later_overflow.has_value());
  ASSERT_TRUE(child.has_value());
  EXPECT_EQ(PointerMapType::RootPage, root->type);
  EXPECT_FALSE(root->parent.has_value());
  EXPECT_EQ(PointerMapType::FreePage, free->type);
  EXPECT_FALSE(free->parent.has_value());
  EXPECT_EQ(PointerMapType::FirstOverflow, first_overflow->type);
  EXPECT_EQ(PageNumber{17}, first_overflow->parent);
  EXPECT_EQ(PointerMapType::LaterOverflow, later_overflow->type);
  EXPECT_EQ(PageNumber{5}, later_overflow->parent);
  EXPECT_EQ(PointerMapType::BtreeChild, child->type);
  EXPECT_EQ(PageNumber{3}, child->parent);

  write_entry(PageNumber{3}, std::byte{0}, PageNumber{0});
  const auto invalid_type_map = PointerMapView::Parse(bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(invalid_type_map.has_value());
  EXPECT_FALSE(invalid_type_map->entry(PageNumber{3}).has_value());

  write_entry(PageNumber{3}, std::byte{1}, PageNumber{9});
  const auto invalid_root_map = PointerMapView::Parse(bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(invalid_root_map.has_value());
  EXPECT_FALSE(invalid_root_map->entry(PageNumber{3}).has_value());

  write_entry(PageNumber{3}, std::byte{3}, PageNumber{0});
  const auto invalid_parent_map = PointerMapView::Parse(bytes, PageNumber{2}, geometry);
  ASSERT_TRUE(invalid_parent_map.has_value());
  EXPECT_FALSE(invalid_parent_map->entry(PageNumber{3}).has_value());

  const auto page_one = map->entry(PageNumber{1});
  ASSERT_FALSE(page_one.has_value());
  EXPECT_EQ(ErrorCode::OutOfRange, page_one.error().code());
  const auto map_itself = map->entry(PageNumber{2});
  ASSERT_FALSE(map_itself.has_value());
  EXPECT_EQ(ErrorCode::OutOfRange, map_itself.error().code());
  const auto other_map = map->entry(PageNumber{106});
  ASSERT_FALSE(other_map.has_value());
  EXPECT_EQ(ErrorCode::OutOfRange, other_map.error().code());
}

TEST(BtreePage, RejectsIncorrectBufferSizesAcrossPageKinds) {
  const BtreePageGeometry geometry = Geometry();
  const std::vector<std::byte> short_page(511);

  const auto btree = BtreePageView::Parse(short_page, PageNumber{2}, geometry);
  const auto overflow = OverflowPageView::Parse(short_page, geometry);
  const auto freelist = FreelistTrunkView::Parse(short_page, geometry);
  const auto pointer_map = PointerMapView::Parse(short_page, PageNumber{2}, geometry);

  ASSERT_FALSE(btree.has_value());
  ASSERT_FALSE(overflow.has_value());
  ASSERT_FALSE(freelist.has_value());
  ASSERT_FALSE(pointer_map.has_value());
  EXPECT_EQ(ErrorCode::Misuse, btree.error().code());
  EXPECT_EQ(ErrorCode::Misuse, overflow.error().code());
  EXPECT_EQ(ErrorCode::Misuse, freelist.error().code());
  EXPECT_EQ(ErrorCode::Misuse, pointer_map.error().code());
}

TEST(BtreePage, ReadsPinnedSQLite354CompatibilityFixtures) {
  const std::filesystem::path fixture_directory =
      std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path().parent_path() /
      "fixtures" / "btree_page";
  const std::vector<std::byte> btree_database =
      ReadFixture(fixture_directory / "sqlite-3.54.0-btree-pages.db");
  ASSERT_EQ(59U * 512U, btree_database.size());
  const BtreePageGeometry geometry = Geometry();

  const auto schema =
      BtreePageView::Parse(PageAt(btree_database, 512, PageNumber{1}), PageNumber{1}, geometry);
  const auto table_interior =
      BtreePageView::Parse(PageAt(btree_database, 512, PageNumber{3}), PageNumber{3}, geometry);
  const auto index_interior =
      BtreePageView::Parse(PageAt(btree_database, 512, PageNumber{4}), PageNumber{4}, geometry);
  const auto table_leaf =
      BtreePageView::Parse(PageAt(btree_database, 512, PageNumber{5}), PageNumber{5}, geometry);
  const auto index_leaf =
      BtreePageView::Parse(PageAt(btree_database, 512, PageNumber{7}), PageNumber{7}, geometry);
  ASSERT_TRUE(schema.has_value());
  ASSERT_TRUE(table_interior.has_value());
  ASSERT_TRUE(index_interior.has_value());
  ASSERT_TRUE(table_leaf.has_value());
  ASSERT_TRUE(index_leaf.has_value());
  EXPECT_EQ(BtreePageType::LeafTable, schema->type());
  EXPECT_EQ(BtreePageType::InteriorTable, table_interior->type());
  EXPECT_EQ(BtreePageType::InteriorIndex, index_interior->type());
  EXPECT_EQ(BtreePageType::LeafTable, table_leaf->type());
  EXPECT_EQ(BtreePageType::LeafIndex, index_leaf->type());

  const auto overflow_leaf =
      BtreePageView::Parse(PageAt(btree_database, 512, PageNumber{59}), PageNumber{59}, geometry);
  ASSERT_TRUE(overflow_leaf.has_value());
  ASSERT_EQ(1U, overflow_leaf->cell_count());
  const auto overflow_cell = overflow_leaf->cell(0);
  ASSERT_TRUE(overflow_cell.has_value());
  EXPECT_EQ(1001, overflow_cell->rowid());
  EXPECT_EQ(ByteCount{3017}, overflow_cell->payload_size());
  EXPECT_EQ(477U, overflow_cell->local_payload().size());
  EXPECT_EQ(PageNumber{54}, overflow_cell->first_overflow_page());

  for (std::uint32_t page_number = 54; page_number <= 58; ++page_number) {
    const auto overflow =
        OverflowPageView::Parse(PageAt(btree_database, 512, PageNumber{page_number}), geometry);
    ASSERT_TRUE(overflow.has_value());
    if (page_number == 58) {
      EXPECT_FALSE(overflow->next_page().has_value());
    } else {
      EXPECT_EQ(PageNumber{page_number + 1U}, overflow->next_page());
    }
  }

  const auto pointer_map =
      PointerMapView::Parse(PageAt(btree_database, 512, PageNumber{2}), PageNumber{2}, geometry);
  ASSERT_TRUE(pointer_map.has_value());
  const auto root_entry = pointer_map->entry(PageNumber{3});
  const auto child_entry = pointer_map->entry(PageNumber{5});
  const auto overflow_entry = pointer_map->entry(PageNumber{54});
  ASSERT_TRUE(root_entry.has_value());
  ASSERT_TRUE(child_entry.has_value());
  ASSERT_TRUE(overflow_entry.has_value());
  EXPECT_EQ(PointerMapType::RootPage, root_entry->type);
  EXPECT_EQ(PointerMapType::BtreeChild, child_entry->type);
  EXPECT_EQ(PageNumber{3}, child_entry->parent);
  EXPECT_EQ(PointerMapType::FirstOverflow, overflow_entry->type);
  EXPECT_EQ(PageNumber{59}, overflow_entry->parent);

  const std::vector<std::byte> freelist_database =
      ReadFixture(fixture_directory / "sqlite-3.54.0-freelist.db");
  ASSERT_EQ(329U * 512U, freelist_database.size());
  const auto first_trunk =
      FreelistTrunkView::Parse(PageAt(freelist_database, 512, PageNumber{213}), geometry);
  const auto second_trunk =
      FreelistTrunkView::Parse(PageAt(freelist_database, 512, PageNumber{126}), geometry);
  const auto final_trunk =
      FreelistTrunkView::Parse(PageAt(freelist_database, 512, PageNumber{4}), geometry);
  ASSERT_TRUE(first_trunk.has_value());
  ASSERT_TRUE(second_trunk.has_value());
  ASSERT_TRUE(final_trunk.has_value());
  EXPECT_EQ(PageNumber{126}, first_trunk->next_trunk());
  EXPECT_EQ(84U, first_trunk->leaf_count());
  EXPECT_EQ(PageNumber{4}, second_trunk->next_trunk());
  EXPECT_EQ(120U, second_trunk->leaf_count());
  EXPECT_FALSE(final_trunk->next_trunk().has_value());
  EXPECT_EQ(120U, final_trunk->leaf_count());
}

TEST(BtreePage, DeterministicMutationSmokeCoversEveryDecoder) {
  const BtreePageGeometry geometry = Geometry();
  const std::vector<std::byte> base = MakeBtreePage(
      geometry, PageNumber{2}, BtreePageType::LeafTable,
      {PayloadCell(geometry, BtreePageType::LeafTable, {.payload_size = 80, .rowid = 7})});
  std::uint32_t state = 0x9e3779b9U;
  for (std::size_t iteration = 0; iteration < 2000; ++iteration) {
    state = state * 1'664'525U + 1'013'904'223U;
    std::vector<std::byte> mutated = base;
    const std::size_t offset = state % mutated.size();
    state = state * 1'664'525U + 1'013'904'223U;
    mutated[offset] ^= static_cast<std::byte>((state >> 24U) | 1U);

    const auto page = BtreePageView::Parse(mutated, PageNumber{2}, geometry);
    if (page.has_value()) {
      for (std::size_t index = 0; index < page->cell_count(); ++index) {
        [[maybe_unused]] const auto decoded_cell = page->cell(index);
      }
      [[maybe_unused]] const auto free_space = page->AnalyzeFreeSpace();
    }
    [[maybe_unused]] const auto overflow = OverflowPageView::Parse(mutated, geometry);
    [[maybe_unused]] const auto freelist = FreelistTrunkView::Parse(mutated, geometry);
    const auto pointer_map = PointerMapView::Parse(mutated, PageNumber{2}, geometry);
    if (pointer_map.has_value()) {
      [[maybe_unused]] const auto entry = pointer_map->entry(PageNumber{3});
    }
  }
}

TEST(BtreePage, TrySearchRowidMatchesSearchRowidAcrossDenseSparseAndSkewedLeaves) {
  const BtreePageGeometry geometry = Geometry(4096, 4096);
  const auto verify_keys = [&](const std::vector<std::int64_t>& keys,
                               const std::vector<std::int64_t>& probes) {
    std::vector<std::vector<std::byte>> cells;
    cells.reserve(keys.size());
    for (const std::int64_t key : keys) {
      cells.push_back(
          PayloadCell(geometry, BtreePageType::LeafTable, {.payload_size = 8, .rowid = key}));
    }
    const std::vector<std::byte> page_bytes =
        MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafTable, cells);
    const auto page = BtreePageView::Parse(page_bytes, PageNumber{2}, geometry);
    ASSERT_TRUE(page.has_value());
    for (const std::int64_t target : probes) {
      const auto slow = page->SearchRowid(target);
      ASSERT_TRUE(slow.has_value());
      BtreePageSearchResult fast{};
      ASSERT_TRUE(page->TrySearchRowid(target, fast));
      EXPECT_EQ(slow->insertion_index, fast.insertion_index) << "target=" << target;
      EXPECT_EQ(slow->comparison == 0, fast.comparison == 0) << "target=" << target;
      if (slow->comparison == 0) {
        EXPECT_EQ(slow->cell_index, fast.cell_index) << "target=" << target;
      }
    }
  };

  // Dense contiguous leaf (rowid 100..227).
  std::vector<std::int64_t> dense;
  for (std::int64_t k = 100; k <= 227; ++k) {
    dense.push_back(k);
  }
  verify_keys(dense, {1, 99, 100, 101, 142, 199, 226, 227, 228, 999});

  // Sparse leaf with gaps.
  std::vector<std::int64_t> sparse;
  sparse.reserve(64U);
  for (std::int64_t i = 0; i < 64; ++i) {
    sparse.push_back(10 + i * 7 + (i % 3));
  }
  verify_keys(sparse, {0, 9, 10, 11, 17, 18, 250, 251, sparse.back() - 1, sparse.back(),
                       sparse.back() + 1});

  // Skewed leaf (many tightly packed keys + a huge jump at the tail).
  std::vector<std::int64_t> skewed;
  for (std::int64_t i = 1; i <= 50; ++i) {
    skewed.push_back(i);
  }
  skewed.push_back(10000);
  skewed.push_back(100000);
  skewed.push_back(1000000);
  verify_keys(skewed,
              {0, 1, 2, 25, 49, 50, 51, 5000, 10000, 10001, 100000, 999999, 1000000, 1000001});
}

TEST(BtreePage, TryBuildIndexInt64PivotsAndRangeSearchMatchFullSearch) {
  const BtreePageGeometry geometry = Geometry(4096, 4096);
  const auto make_int_index_cell = [](std::int64_t key, std::int64_t rowid) {
    // 2-column SQLite record: header=3, st0=4 (int32), st1=4 (int32), payload=11 bytes.
    std::vector<std::byte> cell;
    cell.push_back(std::byte{11});  // payload_size varint
    cell.push_back(std::byte{3});   // header size
    cell.push_back(std::byte{4});   // st0 = 4-byte signed int
    cell.push_back(std::byte{4});   // st1 = 4-byte signed int
    const auto push_be32 = [&](std::int64_t v) {
      const auto u = static_cast<std::uint32_t>(static_cast<std::int32_t>(v));
      cell.push_back(static_cast<std::byte>((u >> 24U) & 0xFFU));
      cell.push_back(static_cast<std::byte>((u >> 16U) & 0xFFU));
      cell.push_back(static_cast<std::byte>((u >> 8U) & 0xFFU));
      cell.push_back(static_cast<std::byte>(u & 0xFFU));
    };
    push_be32(key);
    push_be32(rowid);
    return cell;
  };

  for (const bool descending : {false, true}) {
    std::vector<std::vector<std::byte>> cells;
    constexpr std::int64_t kCount = 96;
    for (std::int64_t i = 0; i < kCount; ++i) {
      // Include duplicates (every 5th key repeats) and non-uniform spacing.
      const std::int64_t idx = descending ? (kCount - 1 - i) : i;
      const std::int64_t key = (idx / 2) * 3 + (idx > 70 ? (idx - 70) * 40 : 0);
      cells.push_back(make_int_index_cell(key, i + 1));
    }
    const std::vector<std::byte> page_bytes =
        MakeBtreePage(geometry, PageNumber{3}, BtreePageType::LeafIndex, cells);
    const auto page = BtreePageView::Parse(page_bytes, PageNumber{3}, geometry);
    ASSERT_TRUE(page.has_value());

    std::array<std::int64_t, 15> pivots{};
    ASSERT_TRUE(page->TryBuildIndexInt64Pivots(true, descending, pivots));
    EXPECT_FALSE(page->TryBuildIndexInt64Pivots(true, !descending, pivots));

    const auto n = static_cast<std::uint32_t>(page->cell_count());
    for (const std::int64_t target :
         {-5LL, 0LL, 1LL, 3LL, 6LL, 42LL, 105LL, 106LL, 200LL, 1000LL, 2000LL}) {
      const IndexInt64ProbeOptions probe{
          .target = target,
          .prefix_bias = 1,
          .descending = descending,
          .allow_const_ints = true,
      };
      BtreePageSearchResult full{};
      ASSERT_TRUE(page->TrySearchIndexInt64(probe, full));

      std::uint32_t j = 0U;
      for (int step = 0; step < 4; ++step) {
        const bool gr = !descending ? (pivots[j] < target) : (pivots[j] > target);
        j = (j * 2U + 1U) + static_cast<std::uint32_t>(gr);
      }
      const std::uint32_t b = j - 15U;
      const std::uint32_t lo = (b == 0U) ? 0U : (((b * n) >> 4U) + 1U);
      const std::uint32_t hi = (b == 15U) ? n : (((b + 1U) * n) >> 4U);
      BtreePageSearchResult ranged{};
      ASSERT_TRUE(page->TrySearchIndexInt64Range(probe, lo, hi, ranged));
      EXPECT_EQ(full.insertion_index, ranged.insertion_index)
          << "desc=" << descending << " target=" << target;
    }
  }
}

TEST(BtreePageView, SearchesTwoInt64AndTextInt64IndexCellsAcrossDirectionsAndLengths) {
  const auto geom_res = BtreePageGeometry::Create(ByteCount{4096}, ByteCount{4096});
  ASSERT_TRUE(geom_res.has_value());
  const BtreePageGeometry geometry = *geom_res;

  const auto push_int = [](std::vector<std::byte>& hdr, std::vector<std::byte>& body,
                           std::int64_t v) {
    if (v == 0) {
      hdr.push_back(std::byte{8});
      return;
    }
    if (v == 1) {
      hdr.push_back(std::byte{9});
      return;
    }
    if (v >= -128 && v <= 127) {
      hdr.push_back(std::byte{1});
      body.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(v)));
      return;
    }
    if (v >= -32768 && v <= 32767) {
      hdr.push_back(std::byte{2});
      const auto u = static_cast<unsigned>(static_cast<std::uint16_t>(v));
      body.push_back(static_cast<std::byte>((u >> 8U) & 0xFFU));
      body.push_back(static_cast<std::byte>(u & 0xFFU));
      return;
    }
    if (v >= std::numeric_limits<std::int32_t>::min() &&
        v <= std::numeric_limits<std::int32_t>::max()) {
      hdr.push_back(std::byte{4});
      const auto u = static_cast<std::uint32_t>(static_cast<std::int32_t>(v));
      for (int s = 24; s >= 0; s -= 8) {
        body.push_back(static_cast<std::byte>((u >> static_cast<unsigned>(s)) & 0xFFU));
      }
      return;
    }
    hdr.push_back(std::byte{6});
    const auto u = std::bit_cast<std::uint64_t>(v);
    for (int s = 56; s >= 0; s -= 8) {
      body.push_back(static_cast<std::byte>((u >> static_cast<unsigned>(s)) & 0xFFU));
    }
  };

  const auto make_two_int_cell = [&](std::int64_t a, std::int64_t b) {
    std::vector<std::byte> hdr{std::byte{3}};
    std::vector<std::byte> body;
    push_int(hdr, body, a);
    push_int(hdr, body, b);
    std::vector<std::byte> cell;
    cell.push_back(static_cast<std::byte>(hdr.size() + body.size()));
    cell.insert(cell.end(), hdr.begin(), hdr.end());
    cell.insert(cell.end(), body.begin(), body.end());
    while (cell.size() < 4U) {
      cell.push_back(std::byte{0});
    }
    return cell;
  };

  const auto make_text_int_cell = [&](std::string_view text, std::int64_t rid) {
    std::vector<std::byte> hdr;
    std::vector<std::byte> body;
    const std::size_t st = 13U + (text.size() * 2U);
    if (st < 0x80U) {
      hdr.push_back(static_cast<std::byte>(st));
    } else {
      hdr.push_back(static_cast<std::byte>(0x80U | ((st >> 7U) & 0x7FU)));
      hdr.push_back(static_cast<std::byte>(st & 0x7FU));
    }
    for (const char ch : text) {
      body.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    push_int(hdr, body, rid);
    const std::size_t hdr_len = 1U + hdr.size();
    const std::size_t payload_len = hdr_len + body.size();
    std::vector<std::byte> cell;
    cell.push_back(static_cast<std::byte>(payload_len));
    cell.push_back(static_cast<std::byte>(hdr_len));
    cell.insert(cell.end(), hdr.begin(), hdr.end());
    cell.insert(cell.end(), body.begin(), body.end());
    while (cell.size() < 4U) {
      cell.push_back(std::byte{0});
    }
    return cell;
  };

  for (const bool desc0 : {false, true}) {
    for (const bool desc1 : {false, true}) {
      std::vector<std::pair<std::int64_t, std::int64_t>> keys{
          {std::numeric_limits<std::int64_t>::min(), 1},
          {-500, -10},
          {-500, 0},
          {-500, 1},
          {0, 0},
          {0, 1},
          {0, 100000},
          {1, -1},
          {1, 1},
          {42, 10},
          {42, 20},
          {42, 30},
          {std::numeric_limits<std::int64_t>::max(), 9999999999LL},
      };
      std::ranges::sort(keys, [&](const auto& a, const auto& b) {
        if (a.first != b.first) {
          return desc0 ? (a.first > b.first) : (a.first < b.first);
        }
        return desc1 ? (a.second > b.second) : (a.second < b.second);
      });
      std::vector<std::vector<std::byte>> cells;
      cells.reserve(keys.size());
      for (const auto& [k0, k1] : keys) {
        cells.push_back(make_two_int_cell(k0, k1));
      }
      const std::vector<std::byte> page_bytes =
          MakeBtreePage(geometry, PageNumber{4}, BtreePageType::LeafIndex, cells);
      const auto page = BtreePageView::Parse(page_bytes, PageNumber{4}, geometry);
      ASSERT_TRUE(page.has_value());

      for (std::size_t i = 0U; i < keys.size(); ++i) {
        BtreePageSearchResult exact{};
        ASSERT_TRUE(page->TrySearchIndexTwoInt64(
            IndexTwoInt64ProbeOptions{
                .target0 = keys[i].first,
                .target1 = keys[i].second,
                .prefix_bias = 0,
                .descending0 = desc0,
                .descending1 = desc1,
                .allow_const_ints = true,
            },
            exact));
        EXPECT_EQ(0, exact.comparison);
        EXPECT_EQ(i, exact.cell_index);
        EXPECT_EQ(i, exact.insertion_index);
      }
      BtreePageSearchResult miss{};
      ASSERT_TRUE(page->TrySearchIndexTwoInt64(
          IndexTwoInt64ProbeOptions{
              .target0 = 42,
              .target1 = 15,
              .prefix_bias = 0,
              .descending0 = desc0,
              .descending1 = desc1,
              .allow_const_ints = true,
          },
          miss));
      EXPECT_NE(0, miss.comparison);
    }
  }

  for (const bool desc_text : {false, true}) {
    for (const bool desc_int : {false, true}) {
      std::vector<std::pair<std::string, std::int64_t>> keys{
          {"", 0},
          {"a", -1},
          {"a", 1},
          {"tag_1", 5},
          {"tag_12", 10},
          {"tag_123", 1},
          {"tag_123", 2},
          {"tag_123", 100000},
          {"tag_124", 0},
          {"12345678", 7},
          {"a_very_long_index_key_exceeding_sixteen_bytes_A", 1},
          {"a_very_long_index_key_exceeding_sixteen_bytes_B", 2},
      };
      std::ranges::sort(keys, [&](const auto& a, const auto& b) {
        if (a.first != b.first) {
          return desc_text ? (a.first > b.first) : (a.first < b.first);
        }
        return desc_int ? (a.second > b.second) : (a.second < b.second);
      });
      std::vector<std::vector<std::byte>> cells;
      cells.reserve(keys.size());
      for (const auto& [txt, rid] : keys) {
        cells.push_back(make_text_int_cell(txt, rid));
      }
      const std::vector<std::byte> page_bytes =
          MakeBtreePage(geometry, PageNumber{5}, BtreePageType::LeafIndex, cells);
      const auto page = BtreePageView::Parse(page_bytes, PageNumber{5}, geometry);
      ASSERT_TRUE(page.has_value());

      for (std::size_t i = 0U; i < keys.size(); ++i) {
        BtreePageSearchResult exact{};
        ASSERT_TRUE(page->TrySearchIndexTextBinary(
            IndexTextProbeOptions{
                .target = keys[i].first,
                .prefix_bias = 0,
                .descending = desc_text,
                .allow_const_ints = true,
                .has_second_int64 = true,
                .target1 = keys[i].second,
                .descending1 = desc_int,
            },
            exact));
        EXPECT_EQ(0, exact.comparison);
        EXPECT_EQ(i, exact.cell_index);
        EXPECT_EQ(i, exact.insertion_index);
      }
      BtreePageSearchResult miss{};
      ASSERT_TRUE(page->TrySearchIndexTextBinary(
          IndexTextProbeOptions{
              .target = "tag_123",
              .prefix_bias = 0,
              .descending = desc_text,
              .allow_const_ints = true,
              .has_second_int64 = true,
              .target1 = 50,
              .descending1 = desc_int,
          },
          miss));
      EXPECT_NE(0, miss.comparison);
    }
  }
}

TEST(BtreePage, TableLeafBoundsAndInteriorPivotsMatchFullRowidSearch) {
  const BtreePageGeometry geometry = Geometry(4096, 4096);
  // 1. Dense & sparse leaf table pages via TryBuildTableLeafBounds + TryPeekLeafRowidWithBounds.
  for (const bool dense : {true, false}) {
    std::vector<std::int64_t> keys;
    keys.reserve(64U);
    for (std::int64_t i = 0; i < 64; ++i) {
      keys.push_back(dense ? (500 + i) : (500 + i * 3 + (i > 30 ? 17 : 0)));
    }
    std::vector<std::vector<std::byte>> cells;
    cells.reserve(keys.size());
    for (const std::int64_t key : keys) {
      cells.push_back(
          PayloadCell(geometry, BtreePageType::LeafTable, {.payload_size = 8, .rowid = key}));
    }
    const std::vector<std::byte> page_bytes =
        MakeBtreePage(geometry, PageNumber{2}, BtreePageType::LeafTable, cells);
    const auto page = BtreePageView::Parse(page_bytes, PageNumber{2}, geometry);
    ASSERT_TRUE(page.has_value());

    TableLeafRowidBounds bounds{};
    ASSERT_TRUE(page->TryBuildTableLeafBounds(bounds));
    EXPECT_EQ(keys.front(), bounds.k_first);
    EXPECT_EQ(keys.back(), bounds.k_last);
    EXPECT_EQ(dense, bounds.dense);

    for (const std::int64_t target : std::array<std::int64_t, 11>{
             0, 499, 500, 501, 530, 563, 564, 593, 650, keys.back(), keys.back() + 1}) {
      const auto slow = page->SearchRowid(target);
      ASSERT_TRUE(slow.has_value());
      bool found = false;
      ByteView local{};
      ASSERT_TRUE(page->TryPeekLeafRowidWithBounds(target, bounds, found, local));
      EXPECT_EQ(slow->comparison == 0, found) << "dense=" << dense << " target=" << target;
      if (found) {
        EXPECT_EQ(8U, local.size());
      }
    }
  }

  // 2. Interior table page 15-pivot Eytzinger narrowing vs full SearchRowid.
  std::vector<std::vector<std::byte>> interior_cells;
  interior_cells.reserve(64U);
  for (std::uint32_t i = 0; i < 64U; ++i) {
    std::vector<std::byte> cell(4U);
    Write32(cell, 0U, 10U + i);
    AppendVarint(cell, static_cast<std::uint64_t>(i + 1U) * 100U);
    interior_cells.push_back(std::move(cell));
  }
  const std::vector<std::byte> interior_bytes = MakeBtreePage(
      geometry, PageNumber{3}, BtreePageType::InteriorTable, interior_cells, PageNumber{99});
  const auto interior = BtreePageView::Parse(interior_bytes, PageNumber{3}, geometry);
  ASSERT_TRUE(interior.has_value());

  std::array<std::int64_t, 15> pivots{};
  ASSERT_TRUE(interior->TryBuildTableInteriorPivots(pivots));
  const std::size_t n = interior->cell_count();
  for (const std::int64_t target : std::array<std::int64_t, 12>{1, 99, 100, 101, 400, 1600, 3200,
                                                                3250, 6399, 6400, 6401, 99999}) {
    const auto slow = interior->SearchRowid(target);
    ASSERT_TRUE(slow.has_value());
    std::size_t j = 0U;
    j += (pivots[j + 7U] < target) ? 8U : 0U;
    j += (pivots[j + 3U] < target) ? 4U : 0U;
    j += (pivots[j + 1U] < target) ? 2U : 0U;
    j += (pivots[j] < target) ? 1U : 0U;
    std::size_t slot = 0U;
    if (j < 15U && pivots[j] == target) {
      slot = ((j + 1U) * n) / 16U;
    } else {
      const std::size_t lo = (j == 0U) ? 0U : (((j * n) / 16U) + 1U);
      const std::size_t hi = (j == 15U) ? n : (((j + 1U) * n) / 16U);
      ASSERT_TRUE(interior->TrySearchInteriorRowidRange(
          target, InteriorRowidRange{.lo = lo, .hi = hi}, slot));
    }
    EXPECT_EQ(slow->insertion_index, slot) << "target=" << target;
  }

  // 3. Large TwoInt64 leaf interpolation & narrowed range across duplicates + format-4 const ints.
  for (const bool desc0 : {false, true}) {
    for (const bool desc1 : {false, true}) {
      std::vector<std::pair<std::int64_t, std::int64_t>> pairs;
      pairs.reserve(120U);
      for (std::int64_t k0 = 0; k0 < 40; ++k0) {
        pairs.emplace_back(k0, 0);
        pairs.emplace_back(k0, 1);
        pairs.emplace_back(k0, 50 + k0 * 3);
      }
      std::ranges::sort(pairs, [&](const auto& a, const auto& b) {
        if (a.first != b.first) {
          return desc0 ? (a.first > b.first) : (a.first < b.first);
        }
        return desc1 ? (a.second > b.second) : (a.second < b.second);
      });
      const auto push_int = [](std::vector<std::byte>& hdr, std::vector<std::byte>& body,
                               std::int64_t v) {
        if (v == 0) {
          hdr.push_back(std::byte{8});
          return;
        }
        if (v == 1) {
          hdr.push_back(std::byte{9});
          return;
        }
        if (v >= -128 && v <= 127) {
          hdr.push_back(std::byte{1});
          body.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(v)));
          return;
        }
        hdr.push_back(std::byte{2});
        const auto u = static_cast<unsigned>(static_cast<std::uint16_t>(v));
        body.push_back(static_cast<std::byte>((u >> 8U) & 0xFFU));
        body.push_back(static_cast<std::byte>(u & 0xFFU));
      };
      std::vector<std::vector<std::byte>> idx_cells;
      idx_cells.reserve(pairs.size());
      for (const auto& [k0, k1] : pairs) {
        std::vector<std::byte> hdr{std::byte{3}};
        std::vector<std::byte> body;
        push_int(hdr, body, k0);
        push_int(hdr, body, k1);
        std::vector<std::byte> cell;
        AppendVarint(cell, hdr.size() + body.size());
        cell.insert(cell.end(), hdr.begin(), hdr.end());
        cell.insert(cell.end(), body.begin(), body.end());
        idx_cells.push_back(std::move(cell));
      }
      const std::vector<std::byte> idx_bytes =
          MakeBtreePage(geometry, PageNumber{6}, BtreePageType::LeafIndex, idx_cells);
      const auto idx_page = BtreePageView::Parse(idx_bytes, PageNumber{6}, geometry);
      ASSERT_TRUE(idx_page.has_value());
      for (std::size_t i = 0U; i < pairs.size(); ++i) {
        BtreePageSearchResult found{};
        ASSERT_TRUE(idx_page->TrySearchIndexTwoInt64(
            IndexTwoInt64ProbeOptions{
                .target0 = pairs[i].first,
                .target1 = pairs[i].second,
                .prefix_bias = 0,
                .descending0 = desc0,
                .descending1 = desc1,
                .allow_const_ints = true,
            },
            found));
        EXPECT_EQ(0, found.comparison);
        EXPECT_EQ(i, found.cell_index);
      }
      for (const auto& [m0, m1] : std::array<std::pair<std::int64_t, std::int64_t>, 4>{
               {{-5, 0}, {0, 2}, {19, 10}, {99, 0}}}) {
        BtreePageSearchResult miss{};
        ASSERT_TRUE(idx_page->TrySearchIndexTwoInt64(
            IndexTwoInt64ProbeOptions{
                .target0 = m0,
                .target1 = m1,
                .prefix_bias = 0,
                .descending0 = desc0,
                .descending1 = desc1,
                .allow_const_ints = true,
            },
            miss));
        EXPECT_NE(0, miss.comparison);
      }
    }
  }
}

TEST(BtreePageView, SearchesThreeColumnInt64AndTextCompositeIndexCells) {
  const BtreePageGeometry geometry = Geometry(4096, 4096);
  const auto push_int = [](std::vector<std::byte>& hdr, std::vector<std::byte>& body,
                           std::int64_t v) {
    if (v == 0) {
      hdr.push_back(std::byte{8});
      return;
    }
    if (v == 1) {
      hdr.push_back(std::byte{9});
      return;
    }
    if (v >= -128 && v <= 127) {
      hdr.push_back(std::byte{1});
      body.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(v)));
      return;
    }
    if (v >= -32768 && v <= 32767) {
      hdr.push_back(std::byte{2});
      const auto u = static_cast<unsigned>(static_cast<std::uint16_t>(v));
      body.push_back(static_cast<std::byte>((u >> 8U) & 0xFFU));
      body.push_back(static_cast<std::byte>(u & 0xFFU));
      return;
    }
    hdr.push_back(std::byte{4});
    const auto u = static_cast<std::uint32_t>(static_cast<std::int32_t>(v));
    for (int s = 24; s >= 0; s -= 8) {
      body.push_back(static_cast<std::byte>((u >> static_cast<unsigned>(s)) & 0xFFU));
    }
  };
  const auto make_three_int_cell = [&](std::int64_t a, std::int64_t b, std::int64_t c) {
    std::vector<std::byte> hdr{std::byte{4}};
    std::vector<std::byte> body;
    push_int(hdr, body, a);
    push_int(hdr, body, b);
    push_int(hdr, body, c);
    std::vector<std::byte> cell;
    cell.push_back(static_cast<std::byte>(hdr.size() + body.size()));
    cell.insert(cell.end(), hdr.begin(), hdr.end());
    cell.insert(cell.end(), body.begin(), body.end());
    while (cell.size() < 4U) {
      cell.push_back(std::byte{0});
    }
    return cell;
  };
  const auto make_text_two_int_cell = [&](std::string_view text, std::int64_t b, std::int64_t c) {
    std::vector<std::byte> hdr;
    std::vector<std::byte> body;
    const std::size_t st = 13U + (text.size() * 2U);
    if (st < 0x80U) {
      hdr.push_back(static_cast<std::byte>(st));
    } else {
      hdr.push_back(static_cast<std::byte>(0x80U | ((st >> 7U) & 0x7FU)));
      hdr.push_back(static_cast<std::byte>(st & 0x7FU));
    }
    for (const char ch : text) {
      body.push_back(static_cast<std::byte>(ch));
    }
    push_int(hdr, body, b);
    push_int(hdr, body, c);
    const std::size_t hdr_size = 1U + hdr.size();
    std::vector<std::byte> cell;
    cell.push_back(static_cast<std::byte>(hdr_size + body.size()));
    cell.push_back(static_cast<std::byte>(hdr_size));
    cell.insert(cell.end(), hdr.begin(), hdr.end());
    cell.insert(cell.end(), body.begin(), body.end());
    while (cell.size() < 4U) {
      cell.push_back(std::byte{0});
    }
    return cell;
  };

  // 1. 3-column (INT64, INT64, INT64) across ASC/DESC on all 3 columns + guess search + bias.
  for (const bool desc0 : {false, true}) {
    for (const bool desc2 : {false, true}) {
      struct Triple {
        std::int64_t a;
        std::int64_t b;
        std::int64_t c;
      };
      std::vector<Triple> keys;
      for (std::int64_t a : {0, 1, 7, 500}) {
        for (std::int64_t b : {0, 10, 100}) {
          for (std::int64_t c : {1, 5, 50000}) {
            keys.push_back(Triple{.a = a, .b = b, .c = c});
          }
        }
      }
      std::ranges::sort(keys, [&](const Triple& l, const Triple& r) {
        if (l.a != r.a) {
          return desc0 ? (l.a > r.a) : (l.a < r.a);
        }
        if (l.b != r.b) {
          return l.b < r.b;
        }
        return desc2 ? (l.c > r.c) : (l.c < r.c);
      });
      std::vector<std::vector<std::byte>> cells;
      cells.reserve(keys.size());
      for (const Triple& k : keys) {
        cells.push_back(make_three_int_cell(k.a, k.b, k.c));
      }
      const std::vector<std::byte> page_bytes =
          MakeBtreePage(geometry, PageNumber{6}, BtreePageType::LeafIndex, cells);
      const auto page = BtreePageView::Parse(page_bytes, PageNumber{6}, geometry);
      ASSERT_TRUE(page.has_value());
      for (std::size_t i = 0U; i < keys.size(); ++i) {
        const IndexTwoInt64ProbeOptions opts{
            .target0 = keys[i].a,
            .target1 = keys[i].b,
            .prefix_bias = 0,
            .descending0 = desc0,
            .descending1 = false,
            .allow_const_ints = true,
            .has_third_int64 = true,
            .target2 = keys[i].c,
            .descending2 = desc2,
        };
        BtreePageSearchResult exact{};
        ASSERT_TRUE(page->TrySearchIndexTwoInt64(opts, exact));
        EXPECT_EQ(0, exact.comparison);
        EXPECT_EQ(i, exact.cell_index);
        BtreePageSearchResult guessed{};
        ASSERT_TRUE(page->TrySearchIndexTwoInt64WithGuess(
            opts, static_cast<std::uint32_t>((i + 5U) % keys.size()), guessed));
        EXPECT_EQ(0, guessed.comparison);
        EXPECT_EQ(i, guessed.cell_index);
      }
      BtreePageSearchResult miss{};
      ASSERT_TRUE(page->TrySearchIndexTwoInt64(
          IndexTwoInt64ProbeOptions{
              .target0 = 7,
              .target1 = 10,
              .prefix_bias = 0,
              .descending0 = desc0,
              .descending1 = false,
              .allow_const_ints = true,
              .has_third_int64 = true,
              .target2 = 3,
              .descending2 = desc2,
          },
          miss));
      EXPECT_NE(0, miss.comparison);
    }
  }

  // 2. 3-column (TEXT BINARY, INT64, INT64) across short/long text and ASC/DESC on col 2.
  for (const bool desc_t : {false, true}) {
    for (const bool desc2 : {false, true}) {
      struct TextTriple {
        std::string t;
        std::int64_t b;
        std::int64_t c;
      };
      std::vector<TextTriple> keys{
          {"tag_1", 10, 1},
          {"tag_1", 10, 50},
          {"tag_1", 20, 1},
          {"tag_12", 10, 0},
          {"tag_12", 10, 99999},
          {"long_composite_text_key_exceeding_16_bytes", 0, 1},
          {"long_composite_text_key_exceeding_16_bytes", 0, 2},
      };
      std::ranges::sort(keys, [&](const TextTriple& l, const TextTriple& r) {
        if (l.t != r.t) {
          return desc_t ? (l.t > r.t) : (l.t < r.t);
        }
        if (l.b != r.b) {
          return l.b < r.b;
        }
        return desc2 ? (l.c > r.c) : (l.c < r.c);
      });
      std::vector<std::vector<std::byte>> cells;
      cells.reserve(keys.size());
      for (const TextTriple& k : keys) {
        cells.push_back(make_text_two_int_cell(k.t, k.b, k.c));
      }
      const std::vector<std::byte> page_bytes =
          MakeBtreePage(geometry, PageNumber{7}, BtreePageType::LeafIndex, cells);
      const auto page = BtreePageView::Parse(page_bytes, PageNumber{7}, geometry);
      ASSERT_TRUE(page.has_value());
      for (std::size_t i = 0U; i < keys.size(); ++i) {
        BtreePageSearchResult exact{};
        ASSERT_TRUE(page->TrySearchIndexTextBinary(
            IndexTextProbeOptions{
                .target = keys[i].t,
                .prefix_bias = 0,
                .descending = desc_t,
                .allow_const_ints = true,
                .has_second_int64 = true,
                .target1 = keys[i].b,
                .descending1 = false,
                .has_third_int64 = true,
                .target2 = keys[i].c,
                .descending2 = desc2,
            },
            exact));
        EXPECT_EQ(0, exact.comparison);
        EXPECT_EQ(i, exact.cell_index);
      }
      BtreePageSearchResult miss{};
      ASSERT_TRUE(page->TrySearchIndexTextBinary(
          IndexTextProbeOptions{
              .target = "tag_1",
              .prefix_bias = 0,
              .descending = desc_t,
              .allow_const_ints = true,
              .has_second_int64 = true,
              .target1 = 10,
              .descending1 = false,
              .has_third_int64 = true,
              .target2 = 25,
              .descending2 = desc2,
          },
          miss));
      EXPECT_NE(0, miss.comparison);
    }
  }

  // 3. 3-column NULL handling (col 1 & col 2), descending1, prefix_bias ±1, allow_const_ints=false,
  //    invalid option rejection, and direct InteriorIndex 3-column search.
  {
    const std::vector<std::vector<std::byte>> single_cell{make_text_two_int_cell("k", 1, 2)};
    const std::vector<std::byte> single_bytes =
        MakeBtreePage(geometry, PageNumber{8}, BtreePageType::LeafIndex, single_cell);
    const auto single_page = BtreePageView::Parse(single_bytes, PageNumber{8}, geometry);
    ASSERT_TRUE(single_page.has_value());
    BtreePageSearchResult invalid_res{};
    EXPECT_FALSE(single_page->TrySearchIndexTextBinary(
        IndexTextProbeOptions{
            .target = "k",
            .prefix_bias = 0,
            .descending = false,
            .allow_const_ints = true,
            .has_second_int64 = false,
            .target1 = 0,
            .descending1 = false,
            .has_third_int64 = true,
            .target2 = 2,
            .descending2 = false,
        },
        invalid_res));

    const std::vector<std::vector<std::byte>> fmt4_int_cells{make_three_int_cell(7, 0, 1)};
    const std::vector<std::byte> fmt4_int_bytes =
        MakeBtreePage(geometry, PageNumber{9}, BtreePageType::LeafIndex, fmt4_int_cells);
    const auto fmt4_int_page = BtreePageView::Parse(fmt4_int_bytes, PageNumber{9}, geometry);
    ASSERT_TRUE(fmt4_int_page.has_value());
    BtreePageSearchResult fmt1_res{};
    EXPECT_FALSE(fmt4_int_page->TrySearchIndexTwoInt64(
        IndexTwoInt64ProbeOptions{
            .target0 = 7,
            .target1 = 0,
            .prefix_bias = 0,
            .descending0 = false,
            .descending1 = false,
            .allow_const_ints = false,
            .has_third_int64 = true,
            .target2 = 1,
            .descending2 = false,
        },
        fmt1_res));
    EXPECT_FALSE(single_page->TrySearchIndexTextBinary(
        IndexTextProbeOptions{
            .target = "k",
            .prefix_bias = 0,
            .descending = false,
            .allow_const_ints = false,
            .has_second_int64 = true,
            .target1 = 1,
            .descending1 = false,
            .has_third_int64 = true,
            .target2 = 2,
            .descending2 = false,
        },
        fmt1_res));
    // Also exercise allow_const_ints = false specifically on col 2 (st2 = 9).
    const std::vector<std::vector<std::byte>> fmt4_col2_cells{make_text_two_int_cell("k", 5, 1)};
    const std::vector<std::byte> fmt4_col2_bytes =
        MakeBtreePage(geometry, PageNumber{14}, BtreePageType::LeafIndex, fmt4_col2_cells);
    const auto fmt4_col2_page = BtreePageView::Parse(fmt4_col2_bytes, PageNumber{14}, geometry);
    ASSERT_TRUE(fmt4_col2_page.has_value());
    EXPECT_FALSE(fmt4_col2_page->TrySearchIndexTextBinary(
        IndexTextProbeOptions{
            .target = "k",
            .prefix_bias = 0,
            .descending = false,
            .allow_const_ints = false,
            .has_second_int64 = true,
            .target1 = 5,
            .descending1 = false,
            .has_third_int64 = true,
            .target2 = 1,
            .descending2 = false,
        },
        fmt1_res));

    const auto make_opt_int3_cell = [&](std::int64_t a, std::optional<std::int64_t> b,
                                        std::optional<std::int64_t> c) {
      std::vector<std::byte> hdr{std::byte{4}};
      std::vector<std::byte> body;
      push_int(hdr, body, a);
      if (b.has_value()) {
        push_int(hdr, body, *b);
      } else {
        hdr.push_back(std::byte{0});
      }
      if (c.has_value()) {
        push_int(hdr, body, *c);
      } else {
        hdr.push_back(std::byte{0});
      }
      std::vector<std::byte> cell;
      cell.push_back(static_cast<std::byte>(hdr.size() + body.size()));
      cell.insert(cell.end(), hdr.begin(), hdr.end());
      cell.insert(cell.end(), body.begin(), body.end());
      while (cell.size() < 4U) {
        cell.push_back(std::byte{0});
      }
      return cell;
    };
    const auto make_opt_text3_cell = [&](std::string_view text, std::optional<std::int64_t> b,
                                         std::optional<std::int64_t> c) {
      std::vector<std::byte> hdr;
      std::vector<std::byte> body;
      hdr.push_back(static_cast<std::byte>(13U + (text.size() * 2U)));
      for (const char ch : text) {
        body.push_back(static_cast<std::byte>(ch));
      }
      if (b.has_value()) {
        push_int(hdr, body, *b);
      } else {
        hdr.push_back(std::byte{0});
      }
      if (c.has_value()) {
        push_int(hdr, body, *c);
      } else {
        hdr.push_back(std::byte{0});
      }
      const std::size_t hdr_size = 1U + hdr.size();
      std::vector<std::byte> cell;
      cell.push_back(static_cast<std::byte>(hdr_size + body.size()));
      cell.push_back(static_cast<std::byte>(hdr_size));
      cell.insert(cell.end(), hdr.begin(), hdr.end());
      cell.insert(cell.end(), body.begin(), body.end());
      while (cell.size() < 4U) {
        cell.push_back(std::byte{0});
      }
      return cell;
    };
    // TrySearchIndexTwoInt64 cleanly falls back (returns false) on NULL col 1 or col 2 cells.
    for (const auto& null_cell : std::array<std::vector<std::byte>, 2>{
             make_opt_int3_cell(5, std::nullopt, 1), make_opt_int3_cell(5, 10, std::nullopt)}) {
      const auto nbytes = MakeBtreePage(geometry, PageNumber{15}, BtreePageType::LeafIndex,
                                        std::vector<std::vector<std::byte>>{null_cell});
      const auto npage = BtreePageView::Parse(nbytes, PageNumber{15}, geometry);
      ASSERT_TRUE(npage.has_value());
      BtreePageSearchResult nres{};
      EXPECT_FALSE(npage->TrySearchIndexTwoInt64(
          IndexTwoInt64ProbeOptions{
              .target0 = 5,
              .target1 = 10,
              .prefix_bias = 0,
              .descending0 = false,
              .descending1 = false,
              .allow_const_ints = true,
              .has_third_int64 = true,
              .target2 = 20,
              .descending2 = false,
          },
          nres));
    }

    for (const bool desc1 : {false, true}) {
      for (const bool desc2 : {false, true}) {
        std::vector<std::vector<std::byte>> icells;
        std::vector<std::vector<std::byte>> tcells;
        if (!desc1) {
          icells.push_back(make_three_int_cell(5, 2, 1));
          tcells.push_back(make_opt_text3_cell("m", std::nullopt, 1));
          if (!desc2) {
            icells.push_back(make_three_int_cell(5, 10, 5));
            icells.push_back(make_three_int_cell(5, 10, 20));
            tcells.push_back(make_opt_text3_cell("m", 10, std::nullopt));
            tcells.push_back(make_opt_text3_cell("m", 10, 20));
          } else {
            icells.push_back(make_three_int_cell(5, 10, 20));
            icells.push_back(make_three_int_cell(5, 10, 5));
            tcells.push_back(make_opt_text3_cell("m", 10, 20));
            tcells.push_back(make_opt_text3_cell("m", 10, std::nullopt));
          }
        } else {
          if (!desc2) {
            icells.push_back(make_three_int_cell(5, 10, 5));
            icells.push_back(make_three_int_cell(5, 10, 20));
            tcells.push_back(make_opt_text3_cell("m", 10, std::nullopt));
            tcells.push_back(make_opt_text3_cell("m", 10, 20));
          } else {
            icells.push_back(make_three_int_cell(5, 10, 20));
            icells.push_back(make_three_int_cell(5, 10, 5));
            tcells.push_back(make_opt_text3_cell("m", 10, 20));
            tcells.push_back(make_opt_text3_cell("m", 10, std::nullopt));
          }
          icells.push_back(make_three_int_cell(5, 2, 1));
          tcells.push_back(make_opt_text3_cell("m", std::nullopt, 1));
        }
        const std::size_t expected_pos = (!desc1 ? 1U : 0U) + (!desc2 ? 1U : 0U);
        const auto ibytes =
            MakeBtreePage(geometry, PageNumber{10}, BtreePageType::LeafIndex, icells);
        const auto tbytes =
            MakeBtreePage(geometry, PageNumber{11}, BtreePageType::LeafIndex, tcells);
        const auto ipage = BtreePageView::Parse(ibytes, PageNumber{10}, geometry);
        const auto tpage = BtreePageView::Parse(tbytes, PageNumber{11}, geometry);
        ASSERT_TRUE(ipage.has_value());
        ASSERT_TRUE(tpage.has_value());

        BtreePageSearchResult ir{};
        ASSERT_TRUE(ipage->TrySearchIndexTwoInt64(
            IndexTwoInt64ProbeOptions{
                .target0 = 5,
                .target1 = 10,
                .prefix_bias = 0,
                .descending0 = false,
                .descending1 = desc1,
                .allow_const_ints = true,
                .has_third_int64 = true,
                .target2 = 20,
                .descending2 = desc2,
            },
            ir));
        EXPECT_EQ(0, ir.comparison);
        EXPECT_EQ(expected_pos, ir.cell_index);

        BtreePageSearchResult tr{};
        ASSERT_TRUE(tpage->TrySearchIndexTextBinary(
            IndexTextProbeOptions{
                .target = "m",
                .prefix_bias = 0,
                .descending = false,
                .allow_const_ints = true,
                .has_second_int64 = true,
                .target1 = 10,
                .descending1 = desc1,
                .has_third_int64 = true,
                .target2 = 20,
                .descending2 = desc2,
            },
            tr));
        EXPECT_EQ(0, tr.comparison);
        EXPECT_EQ(expected_pos, tr.cell_index);

        BtreePageSearchResult bias_gt{};
        ASSERT_TRUE(ipage->TrySearchIndexTwoInt64(
            IndexTwoInt64ProbeOptions{
                .target0 = 5,
                .target1 = 10,
                .prefix_bias = 1,
                .descending0 = false,
                .descending1 = desc1,
                .allow_const_ints = true,
                .has_third_int64 = true,
                .target2 = 20,
                .descending2 = desc2,
            },
            bias_gt));
        EXPECT_EQ(expected_pos, bias_gt.insertion_index);
        BtreePageSearchResult bias_lt{};
        ASSERT_TRUE(tpage->TrySearchIndexTextBinary(
            IndexTextProbeOptions{
                .target = "m",
                .prefix_bias = -1,
                .descending = false,
                .allow_const_ints = true,
                .has_second_int64 = true,
                .target1 = 10,
                .descending1 = desc1,
                .has_third_int64 = true,
                .target2 = 20,
                .descending2 = desc2,
            },
            bias_lt));
        EXPECT_EQ(expected_pos + 1U, bias_lt.insertion_index);
      }
    }

    const auto prepend_child = [](std::uint32_t child, std::vector<std::byte> leaf_cell) {
      std::vector<std::byte> out(4U + leaf_cell.size());
      Write32(out, 0U, child);
      std::ranges::copy(leaf_cell, out.begin() + 4);
      return out;
    };
    const std::vector<std::vector<std::byte>> int_interior_cells{
        prepend_child(20U, make_three_int_cell(1, 10, 100)),
        prepend_child(21U, make_three_int_cell(1, 20, 50)),
        prepend_child(22U, make_three_int_cell(2, 5, 10)),
    };
    const auto int_interior_bytes = MakeBtreePage(
        geometry, PageNumber{12}, BtreePageType::InteriorIndex, int_interior_cells, PageNumber{23});
    const auto int_interior = BtreePageView::Parse(int_interior_bytes, PageNumber{12}, geometry);
    ASSERT_TRUE(int_interior.has_value());
    BtreePageSearchResult iint_res{};
    ASSERT_TRUE(int_interior->TrySearchIndexTwoInt64(
        IndexTwoInt64ProbeOptions{
            .target0 = 1,
            .target1 = 20,
            .prefix_bias = 0,
            .descending0 = false,
            .descending1 = false,
            .allow_const_ints = true,
            .has_third_int64 = true,
            .target2 = 50,
            .descending2 = false,
        },
        iint_res));
    EXPECT_EQ(0, iint_res.comparison);
    EXPECT_EQ(1U, iint_res.cell_index);

    const std::vector<std::vector<std::byte>> txt_interior_cells{
        prepend_child(30U, make_text_two_int_cell("aa", 10, 100)),
        prepend_child(31U, make_text_two_int_cell("aa", 20, 50)),
        prepend_child(32U, make_text_two_int_cell("bb", 5, 10)),
    };
    const auto txt_interior_bytes = MakeBtreePage(
        geometry, PageNumber{13}, BtreePageType::InteriorIndex, txt_interior_cells, PageNumber{33});
    const auto txt_interior = BtreePageView::Parse(txt_interior_bytes, PageNumber{13}, geometry);
    ASSERT_TRUE(txt_interior.has_value());
    BtreePageSearchResult tint_res{};
    ASSERT_TRUE(txt_interior->TrySearchIndexTextBinary(
        IndexTextProbeOptions{
            .target = "aa",
            .prefix_bias = 0,
            .descending = false,
            .allow_const_ints = true,
            .has_second_int64 = true,
            .target1 = 20,
            .descending1 = false,
            .has_third_int64 = true,
            .target2 = 50,
            .descending2 = false,
        },
        tint_res));
    EXPECT_EQ(0, tint_res.comparison);
    EXPECT_EQ(1U, tint_res.cell_index);
  }
}

TEST(BtreePageView, BuildsTextLeafSamplePivotsAcrossDirectionsDuplicatesAndEmbeddedNul) {
  const BtreePageGeometry geometry = Geometry(4096, 4096);
  const auto make_text_int_cell = [](std::string_view text, std::int64_t rowid) {
    std::vector<std::byte> hdr;
    std::vector<std::byte> body;
    const std::size_t st = 13U + (text.size() * 2U);
    if (st < 0x80U) {
      hdr.push_back(static_cast<std::byte>(st));
    } else {
      hdr.push_back(static_cast<std::byte>(0x80U | ((st >> 7U) & 0x7FU)));
      hdr.push_back(static_cast<std::byte>(st & 0x7FU));
    }
    for (const char ch : text) {
      body.push_back(static_cast<std::byte>(ch));
    }
    hdr.push_back(std::byte{2});
    const auto u = static_cast<unsigned>(static_cast<std::uint16_t>(rowid));
    body.push_back(static_cast<std::byte>((u >> 8U) & 0xFFU));
    body.push_back(static_cast<std::byte>(u & 0xFFU));
    const std::size_t hdr_size = 1U + hdr.size();
    std::vector<std::byte> cell;
    cell.push_back(static_cast<std::byte>(hdr_size + body.size()));
    cell.push_back(static_cast<std::byte>(hdr_size));
    cell.insert(cell.end(), hdr.begin(), hdr.end());
    cell.insert(cell.end(), body.begin(), body.end());
    while (cell.size() < 4U) {
      cell.push_back(std::byte{0});
    }
    return cell;
  };
  const auto load_be8 = [](std::string_view sv, std::size_t off) -> std::uint64_t {
    std::uint64_t w = 0U;
    for (std::size_t i = 0U; i < 8U && off + i < sv.size(); ++i) {
      w |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(sv[off + i])) << ((7U - i) * 8U);
    }
    return w;
  };

  for (const bool desc : {false, true}) {
    std::vector<std::pair<std::string, std::int64_t>> keys;
    keys.reserve(48U);
    for (int i = 0; i < 16; ++i) {
      const std::string tag = std::string(i < 10 ? "tag_0" : "tag_") + std::to_string(i);
      keys.emplace_back(tag, static_cast<std::int64_t>(i * 10 + 1));
      keys.emplace_back(tag, static_cast<std::int64_t>(i * 10 + 2));
    }
    // Include embedded-NUL ordering ('tag_05' < 'tag_05\0' < 'tag_05\0b') and >16B long strings.
    keys.emplace_back(std::string("tag_05\0", 7U), 501);
    keys.emplace_back(std::string("tag_05\0b", 8U), 502);
    keys.emplace_back("tag_long_prefix_exceeding_16_bytes_a", 601);
    keys.emplace_back("tag_long_prefix_exceeding_16_bytes_b", 602);
    for (int i = 16; i < 24; ++i) {
      keys.emplace_back("tag_" + std::to_string(i), static_cast<std::int64_t>(i * 10));
    }
    std::ranges::sort(keys, [&](const auto& lhs, const auto& rhs) {
      if (lhs.first != rhs.first) {
        return desc ? (lhs.first > rhs.first) : (lhs.first < rhs.first);
      }
      return lhs.second < rhs.second;
    });

    std::vector<std::vector<std::byte>> cells;
    cells.reserve(keys.size());
    for (const auto& [text, rid] : keys) {
      cells.push_back(make_text_int_cell(text, rid));
    }
    const auto page_bytes =
        MakeBtreePage(geometry, PageNumber{16}, BtreePageType::LeafIndex, cells);
    const auto page = BtreePageView::Parse(page_bytes, PageNumber{16}, geometry);
    ASSERT_TRUE(page.has_value());

    IndexLeafTextBounds bounds{};
    ASSERT_TRUE(page->TryBuildIndexTextLeafBounds(true, desc, bounds));
    EXPECT_EQ(4U, bounds.prefix_len);
    EXPECT_FALSE(bounds.same_text_int64);
    ASSERT_TRUE(bounds.has_samples);
    for (std::size_t k = 0U; k < 7U; ++k) {
      EXPECT_GT(bounds.sample_indices[k], 0U);
      EXPECT_LT(bounds.sample_indices[k], keys.size());
      if (k > 0U) {
        EXPECT_GT(bounds.sample_indices[k], bounds.sample_indices[k - 1U]);
        if (!desc) {
          EXPECT_GE(bounds.sample_words[k], bounds.sample_words[k - 1U]);
        } else {
          EXPECT_LE(bounds.sample_words[k], bounds.sample_words[k - 1U]);
        }
      }
    }

    // Verify sample-narrowed range search matches full-page search on hits, misses, ties, and NULs.
    std::vector<std::pair<std::string, std::int64_t>> probes = keys;
    probes.emplace_back("tag_00", 0);
    probes.emplace_back("tag_05", 55);
    probes.emplace_back(std::string("tag_05\0a", 8U), 500);
    probes.emplace_back("tag_07a", 1);
    probes.emplace_back("tag_15z", 1);
    probes.emplace_back("tag_long_prefix_exceeding_16_bytes_ab", 1);
    probes.emplace_back("tag_99", 999);
    for (const auto& [probe_text, probe_rid] : probes) {
      const std::uint64_t tw = load_be8(probe_text, bounds.prefix_len);
      std::uint32_t lo = 0U;
      std::uint32_t hi = static_cast<std::uint32_t>(keys.size());
      for (std::size_t k = 0U; k < 7U; ++k) {
        if (!desc ? (bounds.sample_words[k] < tw) : (bounds.sample_words[k] > tw)) {
          lo = static_cast<std::uint32_t>(bounds.sample_indices[k]) + 1U;
        } else if (!desc ? (bounds.sample_words[k] > tw) : (bounds.sample_words[k] < tw)) {
          hi = static_cast<std::uint32_t>(bounds.sample_indices[k]);
          break;
        }
      }
      ASSERT_LE(lo, hi);
      const IndexTextProbeOptions opts{
          .target = probe_text,
          .prefix_bias = 0,
          .descending = desc,
          .allow_const_ints = true,
          .has_second_int64 = true,
          .target1 = probe_rid,
          .descending1 = false,
          .has_precomputed_words = true,
          .target_w0 = load_be8(probe_text, 0U),
          .target_w1 = probe_text.size() > 8U ? load_be8(probe_text, 8U) : 0U,
      };
      BtreePageSearchResult full{};
      BtreePageSearchResult narrowed{};
      ASSERT_TRUE(page->TrySearchIndexTextBinary(opts, full));
      ASSERT_TRUE(page->TrySearchIndexTextBinaryRange(opts, lo, hi, narrowed));
      EXPECT_EQ(full.comparison == 0, narrowed.comparison == 0);
      EXPECT_EQ(full.insertion_index, narrowed.insertion_index);
      if (full.comparison == 0) {
        EXPECT_EQ(full.cell_index, narrowed.cell_index);
      } else if (narrowed.comparison < 0) {
        EXPECT_EQ(narrowed.cell_index + 1U, narrowed.insertion_index);
      } else {
        EXPECT_EQ(narrowed.cell_index, narrowed.insertion_index);
      }
    }
  }
}

}  // namespace
}  // namespace modern_sqlite
