#ifndef MODERN_SQLITE_TESTS_UNIT_STORAGE_BTREE_WRITER_INTERNAL_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_STORAGE_BTREE_WRITER_INTERNAL_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <ranges>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "storage/btree/cursor_search.hpp"
#include "storage/btree/writer_index_search.hpp"
#include "storage/btree/writer_internal.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"
#include "tests/unit/storage/btree/database_test_support.hpp"

namespace modern_sqlite::btree_internal::writer_internal_test_support {

// BYTE_VECTOR_RESIZABLE_SCRATCH: WritableCursor grows decoded overflow keys in place.
using ResizablePayloadScratch = std::vector<std::byte>;

template <typename T>
[[nodiscard]] T TakeValue(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void RequireStatus(Status status);
void Store16(MutableByteView bytes, std::size_t offset, std::uint16_t value);
void Store32(MutableByteView bytes, std::size_t offset, std::uint32_t value);
[[nodiscard]] std::uint32_t Load32(ByteView bytes, std::size_t offset);
void WriteTableLeaf(MutableByteView bytes, bool page_one, std::int64_t rowid);
void WriteTableInterior(MutableByteView bytes, bool page_one, PageNumber left_child,
                        PageNumber right_child, std::int64_t separator);
void WriteIndexPage(MutableByteView bytes, BtreePageType type, ByteView record,
                    std::optional<PageNumber> left_child = std::nullopt,
                    std::optional<PageNumber> right_child = std::nullopt);
[[nodiscard]] std::size_t IndexLocalPayload(std::size_t payload_size, BtreePageGeometry geometry);
void WriteOverflowIndexLeaf(MutableByteView bytes, ByteView record, PageNumber first_overflow,
                            BtreePageGeometry geometry);
[[nodiscard]] ByteBuffer FilledBuffer(std::size_t size, std::byte value);
[[nodiscard]] ByteBuffer TableLeafCell(std::int64_t rowid, std::size_t payload_size);
struct TableLeafSpec {
  std::int64_t rowid;
  std::size_t payload_size;
};

[[nodiscard]] Status InsertTableLeafCell(MutableBtreePage& page, std::size_t index,
                                         TableLeafSpec spec, MutableByteView staged_copy,
                                         BtreeWriteWorkspace& workspace);
[[nodiscard]] Status AppendTableLeafCell(CellArray& cells, TableLeafSpec spec);
[[nodiscard]] ByteBuffer TableLeafCellWithRowid(ByteView encoded_rowid, std::size_t payload_size);
[[nodiscard]] ByteBuffer TableInteriorCell(PageNumber left_child, std::int64_t rowid);
[[nodiscard, maybe_unused]] ByteBuffer IndexCell(ByteView payload,
                                                 std::optional<PageNumber> left_child);
[[nodiscard]] ByteBuffer CellImagePage(ByteView cell, BtreePageType type,
                                       BtreePageGeometry geometry);
template <typename Database = Pager>
[[nodiscard]] std::unique_ptr<Database> OpenInitialized(test::WritePagerFixedVfs& vfs) {
  auto database = test::OpenWriteDatabase<Database>(vfs, 64U);
  if (database == nullptr) {
    return nullptr;
  }
  Pager& pager = [&]() -> Pager& {
    if constexpr (std::is_same_v<Database, Pager>) {
      return *database;
    } else {
      return database->pager();
    }
  }();
  if (!pager.BeginRead().has_value() || !pager.BeginWrite().has_value() ||
      !test::InitializeEmptyBtreeImage(pager).has_value() || !pager.Commit().has_value()) {
    return nullptr;
  }
  return database;
}

[[nodiscard]] ByteBuffer SnapshotPage(Pager& pager, const MutationPageOwner& owner,
                                      PageNumber page_number);
[[nodiscard]] ByteBuffer SnapshotPage(Pager& pager, PageNumber page_number);
void BuildTableChain(Pager& pager, std::size_t depth);

}  // namespace modern_sqlite::btree_internal::writer_internal_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_STORAGE_BTREE_WRITER_INTERNAL_TEST_SUPPORT_HPP
