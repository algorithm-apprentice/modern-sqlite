#include "tests/unit/storage/btree/writer_internal_test_support.hpp"

namespace modern_sqlite::btree_internal::writer_internal_test_support {

void RequireStatus(Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

void Store16(MutableByteView bytes, std::size_t offset, std::uint16_t value) {
  StoreBigEndian<std::uint16_t>(
      std::span<std::byte, sizeof(value)>{bytes.data() + offset, sizeof(value)}, value);
}

void Store32(MutableByteView bytes, std::size_t offset, std::uint32_t value) {
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(value)>{bytes.data() + offset, sizeof(value)}, value);
}

[[nodiscard]] std::uint32_t Load32(ByteView bytes, std::size_t offset) {
  return LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes.data() + offset, sizeof(std::uint32_t)});
}

void WriteTableLeaf(MutableByteView bytes, bool page_one, std::int64_t rowid) {
  const std::size_t header = page_one ? 100U : 0U;
  std::ranges::fill(bytes.subspan(header), std::byte{0});
  bytes[header] = static_cast<std::byte>(BtreePageType::LeafTable);
  Store16(bytes, header + 3U, 1U);
  const std::size_t cell_offset = bytes.size() - 4U;
  Store16(bytes, header + 5U, static_cast<std::uint16_t>(cell_offset));
  Store16(bytes, header + 8U, static_cast<std::uint16_t>(cell_offset));
  bytes[cell_offset] = std::byte{0};
  std::array<std::byte, 9> encoded{};
  const auto size =
      EncodeSqliteVarint(std::bit_cast<std::uint64_t>(rowid), MutableByteView{encoded});
  ASSERT_TRUE(size.has_value());
  ASSERT_LE(size->value(), 3U);
  std::ranges::copy(std::span{encoded}.first(size->value()),
                    bytes.begin() + static_cast<std::ptrdiff_t>(cell_offset + 1U));
}

void WriteTableInterior(MutableByteView bytes, bool page_one, PageNumber left_child,
                        PageNumber right_child, std::int64_t separator) {
  const std::size_t header = page_one ? 100U : 0U;
  std::ranges::fill(bytes.subspan(header), std::byte{0});
  bytes[header] = static_cast<std::byte>(BtreePageType::InteriorTable);
  Store16(bytes, header + 3U, 1U);
  Store32(bytes, header + 8U, right_child.value());
  std::array<std::byte, 9> encoded{};
  const auto size =
      EncodeSqliteVarint(std::bit_cast<std::uint64_t>(separator), MutableByteView{encoded});
  ASSERT_TRUE(size.has_value());
  const std::size_t cell_size = 4U + size->value();
  const std::size_t cell_offset = bytes.size() - cell_size;
  Store16(bytes, header + 5U, static_cast<std::uint16_t>(cell_offset));
  Store16(bytes, header + 12U, static_cast<std::uint16_t>(cell_offset));
  Store32(bytes, cell_offset, left_child.value());
  std::ranges::copy(std::span{encoded}.first(size->value()),
                    bytes.begin() + static_cast<std::ptrdiff_t>(cell_offset + 4U));
}

void WriteIndexPage(MutableByteView bytes, BtreePageType type, ByteView record,
                    std::optional<PageNumber> left_child, std::optional<PageNumber> right_child) {
  std::ranges::fill(bytes, std::byte{0});
  bytes[0] = static_cast<std::byte>(type);
  Store16(bytes, 3U, 1U);
  const bool leaf = type == BtreePageType::LeafIndex;
  ASSERT_EQ(leaf, !left_child.has_value());
  if (!leaf) {
    ASSERT_TRUE(right_child.has_value());
    Store32(bytes, 8U, right_child->value());
  }
  std::array<std::byte, 9> encoded_size{};
  const auto size = EncodeSqliteVarint(record.size(), MutableByteView{encoded_size});
  ASSERT_TRUE(size.has_value());
  const std::size_t child_bytes = leaf ? 0U : sizeof(std::uint32_t);
  const std::size_t cell_size = child_bytes + size->value() + record.size();
  const std::size_t cell_offset = bytes.size() - cell_size;
  Store16(bytes, 5U, static_cast<std::uint16_t>(cell_offset));
  Store16(bytes, leaf ? 8U : 12U, static_cast<std::uint16_t>(cell_offset));
  if (left_child.has_value()) {
    Store32(bytes, cell_offset, left_child->value());
  }
  std::ranges::copy(std::span{encoded_size}.first(size->value()),
                    bytes.begin() + static_cast<std::ptrdiff_t>(cell_offset + child_bytes));
  std::ranges::copy(record, bytes.begin() + static_cast<std::ptrdiff_t>(cell_offset + child_bytes +
                                                                        size->value()));
}

[[nodiscard]] std::size_t IndexLocalPayload(std::size_t payload_size, BtreePageGeometry geometry) {
  const std::size_t minimum = geometry.minimum_local_payload().value();
  const std::size_t maximum = geometry.maximum_index_local_payload().value();
  if (payload_size <= maximum) {
    return payload_size;
  }
  const std::size_t candidate =
      minimum + (payload_size - minimum) % geometry.overflow_payload_capacity().value();
  return candidate <= maximum ? candidate : minimum;
}

void WriteOverflowIndexLeaf(MutableByteView bytes, ByteView record, PageNumber first_overflow,
                            BtreePageGeometry geometry) {
  std::ranges::fill(bytes, std::byte{0});
  bytes[0] = static_cast<std::byte>(BtreePageType::LeafIndex);
  Store16(bytes, 3U, 1U);
  std::array<std::byte, 9> encoded_size{};
  const auto size = EncodeSqliteVarint(record.size(), MutableByteView{encoded_size});
  ASSERT_TRUE(size.has_value());
  const std::size_t local = IndexLocalPayload(record.size(), geometry);
  ASSERT_LT(local, record.size());
  const std::size_t cell_size = size->value() + local + sizeof(std::uint32_t);
  const std::size_t cell_offset = bytes.size() - cell_size;
  Store16(bytes, 5U, static_cast<std::uint16_t>(cell_offset));
  Store16(bytes, 8U, static_cast<std::uint16_t>(cell_offset));
  std::ranges::copy(std::span{encoded_size}.first(size->value()),
                    bytes.begin() + static_cast<std::ptrdiff_t>(cell_offset));
  std::ranges::copy(record.first(local),
                    bytes.begin() + static_cast<std::ptrdiff_t>(cell_offset + size->value()));
  Store32(bytes, cell_offset + size->value() + local, first_overflow.value());
}

[[nodiscard]] ByteBuffer FilledBuffer(std::size_t size, std::byte value) {
  ByteBuffer buffer{ByteCount{size}};
  std::ranges::fill(buffer.mutable_view(), value);
  return buffer;
}

[[nodiscard]] ByteBuffer TableLeafCell(std::int64_t rowid, std::size_t payload_size) {
  std::array<std::byte, 9> encoded_payload{};
  std::array<std::byte, 9> encoded_rowid{};
  const auto payload_header = EncodeSqliteVarint(payload_size, MutableByteView{encoded_payload});
  const auto rowid_header =
      EncodeSqliteVarint(std::bit_cast<std::uint64_t>(rowid), MutableByteView{encoded_rowid});
  if (!payload_header.has_value() || !rowid_header.has_value()) {
    throw std::runtime_error("failed to encode test table cell");
  }
  const std::size_t encoded_size =
      std::max<std::size_t>(4U, payload_header->value() + rowid_header->value() + payload_size);
  ByteBuffer cell{ByteCount{encoded_size}};
  const MutableByteView bytes = cell.mutable_view();
  std::ranges::copy(std::span{encoded_payload}.first(payload_header->value()), bytes.begin());
  std::ranges::copy(std::span{encoded_rowid}.first(rowid_header->value()),
                    bytes.begin() + static_cast<std::ptrdiff_t>(payload_header->value()));
  std::ranges::fill(bytes.subspan(payload_header->value() + rowid_header->value(), payload_size),
                    static_cast<std::byte>(static_cast<std::uint64_t>(rowid) & 0xffU));
  return cell;
}

[[nodiscard]] Status InsertTableLeafCell(MutableBtreePage& page, std::size_t index,
                                         TableLeafSpec spec, MutableByteView staged_copy,
                                         BtreeWriteWorkspace& workspace) {
  const ByteBuffer cell = TableLeafCell(spec.rowid, spec.payload_size);
  return page.InsertCell(index, cell.view(), std::nullopt, staged_copy, workspace);
}

[[nodiscard]] Status AppendTableLeafCell(CellArray& cells, TableLeafSpec spec) {
  const ByteBuffer cell = TableLeafCell(spec.rowid, spec.payload_size);
  return cells.AppendCopied(cell.view());
}

[[nodiscard]] ByteBuffer TableLeafCellWithRowid(ByteView encoded_rowid, std::size_t payload_size) {
  std::array<std::byte, 9> encoded_payload{};
  const auto payload_header = EncodeSqliteVarint(payload_size, MutableByteView{encoded_payload});
  if (!payload_header.has_value() || encoded_rowid.empty()) {
    throw std::runtime_error("failed to encode test table cell");
  }
  const std::size_t encoded_size =
      std::max<std::size_t>(4U, payload_header->value() + encoded_rowid.size() + payload_size);
  ByteBuffer cell{ByteCount{encoded_size}};
  const MutableByteView bytes = cell.mutable_view();
  std::ranges::copy(std::span{encoded_payload}.first(payload_header->value()), bytes.begin());
  std::ranges::copy(encoded_rowid,
                    bytes.begin() + static_cast<std::ptrdiff_t>(payload_header->value()));
  std::ranges::fill(bytes.subspan(payload_header->value() + encoded_rowid.size(), payload_size),
                    std::byte{0x5a});
  return cell;
}

[[nodiscard]] ByteBuffer TableInteriorCell(PageNumber left_child, std::int64_t rowid) {
  std::array<std::byte, 9> encoded_rowid{};
  const auto rowid_header =
      EncodeSqliteVarint(std::bit_cast<std::uint64_t>(rowid), MutableByteView{encoded_rowid});
  if (!rowid_header.has_value()) {
    throw std::runtime_error("failed to encode test table divider");
  }
  ByteBuffer cell{ByteCount{sizeof(std::uint32_t) + rowid_header->value()}};
  const MutableByteView bytes = cell.mutable_view();
  Store32(bytes, 0U, left_child.value());
  std::ranges::copy(std::span{encoded_rowid}.first(rowid_header->value()),
                    bytes.begin() + static_cast<std::ptrdiff_t>(sizeof(std::uint32_t)));
  return cell;
}

[[nodiscard, maybe_unused]] ByteBuffer IndexCell(ByteView payload,
                                                 std::optional<PageNumber> left_child) {
  std::array<std::byte, 9> encoded_payload{};
  const auto payload_header = EncodeSqliteVarint(payload.size(), MutableByteView{encoded_payload});
  if (!payload_header.has_value()) {
    throw std::runtime_error("failed to encode test index cell");
  }
  const std::size_t child_bytes = left_child.has_value() ? sizeof(std::uint32_t) : 0U;
  const std::size_t encoded_size =
      std::max<std::size_t>(4U, child_bytes + payload_header->value() + payload.size());
  ByteBuffer cell{ByteCount{encoded_size}};
  const MutableByteView bytes = cell.mutable_view();
  std::ranges::fill(bytes, std::byte{0});
  if (left_child.has_value()) {
    Store32(bytes, 0U, left_child->value());
  }
  std::ranges::copy(std::span{encoded_payload}.first(payload_header->value()),
                    bytes.begin() + static_cast<std::ptrdiff_t>(child_bytes));
  std::ranges::copy(
      payload, bytes.begin() + static_cast<std::ptrdiff_t>(child_bytes + payload_header->value()));
  return cell;
}

[[nodiscard]] ByteBuffer CellImagePage(ByteView cell, BtreePageType type,
                                       BtreePageGeometry geometry) {
  ByteBuffer page{geometry.page_size()};
  const MutableByteView bytes = page.mutable_view();
  if (bytes.size() < 12U || cell.size() > geometry.usable_size().value() - 12U) {
    throw std::runtime_error("test cell image does not fit its page");
  }
  bytes[0] = static_cast<std::byte>(type);
  Store16(bytes, 3U, 1U);
  const bool leaf = type == BtreePageType::LeafIndex || type == BtreePageType::LeafTable;
  const std::size_t header_size = leaf ? 8U : 12U;
  if (!leaf) {
    Store32(bytes, 8U, 99U);
  }
  const std::size_t offset = geometry.usable_size().value() - cell.size();
  Store16(bytes, 5U, static_cast<std::uint16_t>(offset));
  Store16(bytes, header_size, static_cast<std::uint16_t>(offset));
  std::ranges::copy(cell, bytes.begin() + static_cast<std::ptrdiff_t>(offset));
  return page;
}

[[nodiscard]] ByteBuffer SnapshotPage(Pager& pager, const MutationPageOwner& owner,
                                      PageNumber page_number) {
  if (const std::optional<std::size_t> slot = owner.Find(page_number); slot.has_value()) {
    return ByteBuffer::CopyOf(TakeValue(owner.Frame(*slot)).get().bytes());
  }
  return ByteBuffer::CopyOf(TakeValue(pager.ReadPage(page_number)).frame().bytes());
}

[[nodiscard]] ByteBuffer SnapshotPage(Pager& pager, PageNumber page_number) {
  return ByteBuffer::CopyOf(TakeValue(pager.ReadPage(page_number)).frame().bytes());
}

void BuildTableChain(Pager& pager, std::size_t depth) {
  ASSERT_GE(depth, 1U);
  ASSERT_TRUE(pager.BeginWrite().has_value());
  for (std::size_t page = pager.page_count() + 1U; page <= depth; ++page) {
    const auto allocated = pager.AllocatePage();
    ASSERT_TRUE(allocated.has_value());
  }
  for (std::size_t page = 1U; page < depth; ++page) {
    auto pin = pager.WritePage(PageNumber{static_cast<std::uint32_t>(page)});
    ASSERT_TRUE(pin.has_value());
    const PageNumber child{static_cast<std::uint32_t>(page + 1U)};
    WriteTableInterior(pin->mutable_bytes().value(), page == 1U, child, child, 100);
  }
  {
    auto leaf = pager.WritePage(PageNumber{static_cast<std::uint32_t>(depth)});
    ASSERT_TRUE(leaf.has_value());
    WriteTableLeaf(leaf->mutable_bytes().value(), depth == 1U, 1);
  }
  {
    auto page_one = pager.WritePage(PageNumber{1});
    ASSERT_TRUE(page_one.has_value());
    Store32(page_one->mutable_bytes().value(), 28U, static_cast<std::uint32_t>(depth));
  }
  ASSERT_TRUE(pager.Commit().has_value());
}

}  // namespace modern_sqlite::btree_internal::writer_internal_test_support
