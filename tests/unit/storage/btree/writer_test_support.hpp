#ifndef MODERN_SQLITE_TESTS_UNIT_STORAGE_BTREE_WRITER_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_STORAGE_BTREE_WRITER_TEST_SUPPORT_HPP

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
#include "modern_sqlite/storage/btree/writer.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"
#include "tests/unit/storage/btree/database_test_support.hpp"

namespace modern_sqlite::btree_writer_test_support {

template <typename T>
[[nodiscard]] T TakeValue(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void RequireStatus(Status status);
[[nodiscard]] ByteBuffer FilledBuffer(std::size_t size, std::byte value);
[[nodiscard]] std::byte ReplacementFill(std::int64_t rowid);
[[nodiscard]] std::uint32_t Load32(ByteView bytes, std::size_t offset);
void Store32(MutableByteView bytes, std::size_t offset, std::uint32_t value);
struct OverflowFixture {
  ByteBuffer image;
  ByteBuffer record;
  PageNumber root_page;
  std::vector<PageNumber> overflow_pages;
  BtreePageGeometry geometry;
};

[[nodiscard]] OverflowFixture MakeOverflowFixture(BtreePageType type, std::size_t text_size);
[[nodiscard]] ByteBuffer WithOverflowLink(const OverflowFixture& fixture, PageNumber page,
                                          std::uint32_t next);
[[nodiscard]] std::array<std::uint32_t, 5> UnusedOverflowLinks(const OverflowFixture& fixture);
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

[[nodiscard]] CrashFixture MakeCrashFixture(std::size_t row_count);
[[nodiscard]] bool ApplyCrashOperation(test::WritePagerFixedVfs& vfs, PageNumber root_page,
                                       CrashOperation operation);
[[nodiscard]] std::vector<CrashFixture::Row> ReadCrashRows(test::WritePagerFixedVfs& vfs,
                                                           PageNumber root_page);
[[nodiscard]] RecoveredCrashState RecoverCrashState(test::WritePagerFixedVfs& vfs,
                                                    PageNumber root_page);
void VerifyCrashCuts(const CrashFixture& fixture, CrashOperation operation,
                     const std::vector<CrashFixture::Row>& committed_rows);

}  // namespace modern_sqlite::btree_writer_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_STORAGE_BTREE_WRITER_TEST_SUPPORT_HPP
