#ifndef MODERN_SQLITE_TESTS_UNIT_STORAGE_BTREE_CURSOR_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_STORAGE_BTREE_CURSOR_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"
#include "tests/unit/storage/btree/database_test_support.hpp"

namespace modern_sqlite::cursor_test_support {

static_assert(!std::is_copy_constructible_v<TableBtreeCursor>);
static_assert(!std::is_copy_assignable_v<TableBtreeCursor>);
static_assert(std::is_nothrow_move_constructible_v<TableBtreeCursor>);
static_assert(std::is_nothrow_move_assignable_v<TableBtreeCursor>);
static_assert(!std::is_copy_constructible_v<IndexBtreeCursor>);
static_assert(!std::is_copy_assignable_v<IndexBtreeCursor>);
static_assert(std::is_nothrow_move_constructible_v<IndexBtreeCursor>);
static_assert(std::is_nothrow_move_assignable_v<IndexBtreeCursor>);
static_assert(kMaximumBtreeDepth == 20);

inline constexpr std::size_t kPageSize = 512;
inline constexpr std::uint32_t kSqliteVersion = 3'054'000;

template <typename T>
[[nodiscard]] T TakeValue(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

template <typename T>
[[nodiscard]] T TakeOptional(std::optional<T> value, std::string_view message) {
  if (!value.has_value()) {
    throw std::runtime_error(std::string{message});
  }
  return std::move(value).value();
}

void RequireStatus(Status status);
[[nodiscard]] std::filesystem::path FixtureDirectory();
[[nodiscard]] std::filesystem::path FixtureDatabasePath();
[[nodiscard]] std::vector<std::byte> ReadBytes(const std::filesystem::path& path);
[[nodiscard]] std::vector<std::int64_t> ReadExpectedRowids(std::string_view name);
void Write16(MutableByteView bytes, std::size_t offset, std::uint16_t value);
void Write32(MutableByteView bytes, std::size_t offset, std::uint32_t value);
[[nodiscard]] std::uint32_t Read32(ByteView bytes, std::size_t offset);
void AppendVarint(std::vector<std::byte>& output, std::uint64_t value);
[[nodiscard]] ByteView PageAt(const std::vector<std::byte>& database, PageNumber page_number);
[[nodiscard]] MutableByteView MutablePageAt(std::vector<std::byte>& database,
                                            PageNumber page_number);
[[nodiscard]] BtreePageGeometry TestGeometry();
void InitializeDatabaseHeader(std::vector<std::byte>& database, std::uint32_t page_count,
                              std::uint32_t schema_format = 4, std::uint32_t text_encoding = 1);
void WriteBtreePage(std::vector<std::byte>& database, PageNumber page_number, BtreePageType type,
                    const std::vector<std::vector<std::byte>>& cells,
                    PageNumber rightmost_child = PageNumber{0});
[[nodiscard]] std::vector<std::byte> MakeVirtualRootDatabase();
[[nodiscard]] std::size_t LocalTablePayloadSize(std::size_t payload_size);
[[nodiscard]] std::vector<std::byte> MakeImpossiblePayloadDatabase();
class TemporaryDatabase final {
 public:
  explicit TemporaryDatabase(std::vector<std::byte> bytes) {
    static std::atomic<std::uint64_t> sequence{0};
    const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("modern-sqlite-btree-read-" + std::to_string(timestamp) + "-" +
             std::to_string(sequence.fetch_add(1)) + ".db");
    Rewrite(bytes);
  }

  TemporaryDatabase(const TemporaryDatabase&) = delete;
  TemporaryDatabase& operator=(const TemporaryDatabase&) = delete;

  // The error-code overloads are used for best-effort test cleanup.
  // NOLINTNEXTLINE(bugprone-exception-escape)
  ~TemporaryDatabase() {
    std::error_code error;
    std::filesystem::remove(path_, error);
    std::filesystem::remove(path_.string() + "-journal", error);
    std::filesystem::remove(path_.string() + "-wal", error);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  void Rewrite(ByteView bytes) {
    std::ofstream stream(path_, std::ios::binary | std::ios::trunc);
    if (!stream) {
      throw std::runtime_error("unable to create temporary database");
    }
    if (!bytes.empty()) {
      stream.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
    }
    if (!stream) {
      throw std::runtime_error("unable to write temporary database");
    }
  }

 private:
  std::filesystem::path path_;
};

struct LocatedTableCell {
  PageNumber page_number;
  std::size_t cell_index;
  BtreeCellView cell;
};

[[nodiscard]] LocatedTableCell LocateTableCell(const std::vector<std::byte>& database,
                                               PageNumber root_page, std::int64_t rowid);
[[nodiscard]] std::vector<IndexColumnOrder> BinaryIndexColumns();
[[nodiscard]] std::vector<IndexColumnOrder> NoCaseDescendingIndexColumns();
[[nodiscard]] std::vector<IndexColumnOrder> RTrimIndexColumns();
[[nodiscard]] std::vector<IndexColumnOrder> MixedIndexColumns();
[[nodiscard]] std::int64_t CurrentIndexRowid(IndexBtreeCursor& cursor);
[[nodiscard]] std::string CurrentIndexText(IndexBtreeCursor& cursor);
[[nodiscard]] std::vector<std::int64_t> CollectTableForward(TableBtreeCursor& cursor);
[[nodiscard]] std::vector<std::int64_t> CollectTableReverse(TableBtreeCursor& cursor);
[[nodiscard]] std::vector<std::int64_t> CollectIndexForward(IndexBtreeCursor& cursor);
[[nodiscard]] std::vector<std::int64_t> CollectIndexReverse(IndexBtreeCursor& cursor);
class BtreeCursorCompatibilityTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto opened = BtreeDatabase::Open(vfs_, FixtureDatabasePath().string(),
                                      PagerOptions{.cache_capacity_pages = 256});
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    database_ = std::move(*opened);
    pager_ = &database_->pager();
    const Status begun = pager_->BeginRead();
    ASSERT_TRUE(begun.has_value()) << begun.error().ToString();
  }

  void TearDown() override {
    if (pager_ != nullptr && pager_->in_read_transaction()) {
      const Status ended = pager_->EndRead();
      EXPECT_TRUE(ended.has_value()) << ended.error().ToString();
    }
  }

  NativeVfs vfs_;
  std::unique_ptr<BtreeDatabase> database_;
  Pager* pager_ = nullptr;
};

void ExpectTextSeek(IndexBtreeCursor& cursor, std::string key, BtreeSeekMode mode,
                    std::optional<std::int64_t> expected);
class BtreePrefixComparisonTest : public ::testing::Test {
 protected:
  void SetUp() override {
    database_ = TakeValue(
        BtreeDatabase::OpenEphemeral(vfs_, PagerOptions{
                                               .empty_database_page_size = ByteCount{kPageSize},
                                               .cache_capacity_pages = 4,
                                           }));
    pager_ = &database_->pager();
    RequireStatus(pager_->BeginRead());
    RequireStatus(pager_->BeginWrite());
  }

  [[nodiscard]] PageNumber CreateIndex(std::span<const SqlValue> fields) {
    const ByteBuffer record = TakeValue(EncodeRecord(fields));
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database_));
    RequireStatus(session.InitializeDatabase());
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        session, columns_,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns_).size(),
                                     .all_field_count = std::max(fields.size(), columns_.size())}));
    RequireStatus(index.InsertEncoded(record.view()));
    return index.root_page();
  }

  [[nodiscard]] std::vector<PageNumber> OverflowPages(PageNumber root) {
    std::optional<PageNumber> next;
    std::size_t remaining = 0;
    {
      const ReadPagePin pin = TakeValue(pager_->ReadPage(root));
      const BtreePageView page =
          TakeValue(BtreePageView::Parse(pin.frame().bytes(), root, TestGeometry()));
      const BtreeCellView cell = TakeValue(page.cell(0));
      next = cell.first_overflow_page();
      remaining = cell.payload_size().value() - cell.local_payload().size();
    }
    std::vector<PageNumber> pages;
    const std::size_t capacity = TestGeometry().overflow_payload_capacity().value();
    while (remaining > 0) {
      const PageNumber page = TakeOptional(next, "test overflow chain ended early");
      pages.push_back(page);
      remaining -= std::min(remaining, capacity);
      if (remaining > 0) {
        const ReadPagePin pin = TakeValue(pager_->ReadPage(page));
        next = TakeValue(OverflowPageView::Parse(pin.frame().bytes(), TestGeometry())).next_page();
      }
    }
    return pages;
  }

  template <typename Operation>
  void ExpectCopyBound([[maybe_unused]] std::string_view property,
                       [[maybe_unused]] std::uint64_t maximum, Operation&& operation) {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    instrumentation::CounterCollection work;
    {
      const instrumentation::ScopedCounterCollection scope{work};
      std::forward<Operation>(operation)();
    }
    const std::uint64_t copied = work.Value(instrumentation::Counter::BytesCopied);
    RecordProperty(std::string{property}, std::to_string(copied));
    EXPECT_LE(copied, maximum);
    EXPECT_GT(work.Value(instrumentation::Counter::BtreeComparisons), 0U);
#else
    std::forward<Operation>(operation)();
#endif
  }

  test::WritePagerFixedVfs vfs_{false};
  std::unique_ptr<BtreeDatabase> database_;
  Pager* pager_ = nullptr;
  const std::array<IndexColumnOrder, 1> columns_{IndexColumnOrder{BinaryCollation()}};
};

}  // namespace modern_sqlite::cursor_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_STORAGE_BTREE_CURSOR_TEST_SUPPORT_HPP
